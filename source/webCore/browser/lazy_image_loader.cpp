// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file lazy_image_loader.cpp
 * @brief Implementation of deferred image loading
 */

#include "browser/user_agent.hpp"
#include "lazy_image_loader.h"
#include "data_url.hpp"
#include "layout_engine.h"
#include "svg_raster.h"
#include "web/paint/image_loader.h"
#include <iostream>
#include <chrono>
#include <cstring>
#include <algorithm>
#include <fstream>
#include <iterator>
#include <cctype>
#include <cmath>
#include <cstdlib>
// HTTP client for fetching images
#include "http_client.hpp"
#include "network_recorder.hpp"
#include "network_recorder_http.hpp"

// Image decoding (stb_image is already included in main file, just declare here)
extern "C" {
    unsigned char* stbi_load_from_memory(const unsigned char* buffer, int len, 
                                          int* x, int* y, int* channels_in_file, 
                                          int desired_channels);
    unsigned char* stbi_load_gif_from_memory(const unsigned char* buffer, int len, int** delays,
                                             int* x, int* y, int* z, int* comp, int req_comp);
    void stbi_image_free(void* retval_from_stbi_load);
    const char* stbi_failure_reason(void);
}

namespace ZepraBrowser {

// Global instance
LazyImageLoader g_lazyImageLoader;

LazyImageLoader::LazyImageLoader() {
    std::cout << "[LazyImageLoader] Initialized" << std::endl;
}

LazyImageLoader::~LazyImageLoader() {
    stop();
}

void LazyImageLoader::start(int numThreads) {
    if (running_) return;
    
    running_ = true;
    
    for (int i = 0; i < numThreads; i++) {
        workers_.emplace_back(&LazyImageLoader::workerThread, this);
    }
    
    std::cout << "[LazyImageLoader] Started " << numThreads << " worker threads" << std::endl;
}

void LazyImageLoader::stop() {
    if (!running_) return;
    
    running_ = false;
    
    // Wake up all workers
    {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        // Clear queue
        while (!pendingQueue_.empty()) pendingQueue_.pop();
    }
    
    for (auto& worker : workers_) {
        if (worker.joinable()) {
            worker.join();
        }
    }
    workers_.clear();
    
    std::cout << "[LazyImageLoader] Stopped" << std::endl;
}

// The loaded image on its box: the <img> itself, or the box's background
static void applyImage(LayoutBox* box, bool background, uint32_t textureId, const std::string& svgData,
                       int width, int height, bool mask = false) {
    if (mask) {
        box->maskSvgData = svgData;   // a raster mask is not drawn: the box paints as before
        box->maskNaturalWidth = (float)width;
        box->maskNaturalHeight = (float)height;
        return;
    }
    if (background) {
        box->bgTextureId = textureId;
        box->bgSvgData = svgData;
        box->bgNaturalWidth = (float)width;
        box->bgNaturalHeight = (float)height;
        return;
    }
    box->textureId = textureId;
    box->svgData = svgData;
    box->color = 0x000000;  // an SVG image is its own document: currentColor starts black
    box->naturalWidth = (float)width;
    box->naturalHeight = (float)height;
    box->text = "";
    box->hasBgColor = false;  // drop the loading placeholder's grey box
    box->isImage = true;
}

void LazyImageLoader::addUser(CachedTexture& entry, int tabId) {
    if (std::find(entry.tabs.begin(), entry.tabs.end(), tabId) == entry.tabs.end()) entry.tabs.push_back(tabId);
}

bool LazyImageLoader::findCached(const std::string& url, CachedTexture& out, bool& refetch, int tabId) {
    std::lock_guard<std::mutex> lock(cacheMutex_);
    auto it = textureCache_.find(url);
    if (it == textureCache_.end()) return false;
    addUser(it->second, tabId);
    // An animated GIF's frames can't be replaced in place; it stays cached
    uint64_t epoch = loadEpoch_.load();
    refetch = Zepra::WebCore::cacheDisabled() && it->second.loadEpoch != epoch && !it->second.animated;
    if (refetch) it->second.loadEpoch = epoch;   // later layouts of this load use it as is
    out = it->second;
    return true;
}

void LazyImageLoader::rememberFailure(const std::string& url, const std::string& text, uint32_t color) {
    if (url.empty()) return;
    std::lock_guard<std::mutex> lock(cacheMutex_);
    failed_[url] = FailedImage{text, color, loadEpoch_.load()};
}

bool LazyImageLoader::findFailed(const std::string& url, FailedImage& out) {
    std::lock_guard<std::mutex> lock(cacheMutex_);
    auto it = failed_.find(url);
    if (it == failed_.end()) return false;
    // A new page load tries again (the server may have it now)
    if (it->second.loadEpoch != loadEpoch_.load()) {
        failed_.erase(it);
        return false;
    }
    out = it->second;
    return true;
}

bool LazyImageLoader::boxAlive(const PendingImage& pending) {
    return pending.box && pending.generation == generation_.load() &&
           pending.tabGeneration == tabGeneration(pending.tabId);
}

void LazyImageLoader::showFailure(LayoutBox* box, bool background, bool mask, const std::string& text,
                                  uint32_t color) {
    if (background || mask) return;   // a background or mask that failed paints nothing
    invalidateIntrinsicWidths();      // table columns measured the placeholder
    box->text = text;
    box->color = color;
}

void LazyImageLoader::queueBackground(LayoutBox* box, const std::string& url, int tabId) {
    if (!box || url.empty()) return;
    CachedTexture cached;
    bool refetch = false;
    if (findCached(url, cached, refetch, tabId)) {
        applyImage(box, true, cached.textureId, cached.svgData, cached.width, cached.height);
        if (!refetch) return;
    }
    if (FailedImage failed; findFailed(url, failed)) return;   // a background shows nothing
    PendingImage pending;
    pending.box = box;
    pending.url = url;
    pending.priority = 0;
    pending.tabId = tabId;
    pending.generation = generation_.load();
    pending.tabGeneration = tabGeneration(tabId);
    pending.background = true;
    std::lock_guard<std::mutex> lock(pendingMutex_);
    pending.sequence = nextSequence_++;
    pendingQueue_.push(pending);
    pendingCount_++;
}

void LazyImageLoader::queueMask(LayoutBox* box, const std::string& url, int tabId) {
    if (!box || url.empty()) return;
    CachedTexture cached;
    bool refetch = false;
    if (findCached(url, cached, refetch, tabId)) {
        applyImage(box, true, cached.textureId, cached.svgData, cached.width, cached.height, true);
        if (!refetch) return;
    }
    if (FailedImage failed; findFailed(url, failed)) return;   // the box paints unmasked
    PendingImage pending;
    pending.box = box;
    pending.url = url;
    pending.priority = 0;
    pending.tabId = tabId;
    pending.generation = generation_.load();
    pending.tabGeneration = tabGeneration(tabId);
    pending.background = true;
    pending.mask = true;
    std::lock_guard<std::mutex> lock(pendingMutex_);
    pending.sequence = nextSequence_++;
    pendingQueue_.push(pending);
    pendingCount_++;
}

void LazyImageLoader::queueImage(LayoutBox* box, const std::string& url, 
                                  int priority, int tabId) {
    if (!box || url.empty()) return;
    
    // Check cache first
    CachedTexture cached;
    bool refetch = false;
    if (findCached(url, cached, refetch, tabId)) {
        // Already loaded - update box directly
        applyImage(box, false, cached.textureId, cached.svgData, cached.width, cached.height);
        invalidateIntrinsicWidths();
        if (!refetch) return;
    }
    if (FailedImage failed; findFailed(url, failed)) {
        showFailure(box, false, false, failed.text, failed.color);
        return;
    }
    
    PendingImage pending;
    pending.box = box;
    pending.url = url;
    pending.priority = priority;
    pending.tabId = tabId;
    pending.generation = generation_.load();
    pending.tabGeneration = tabGeneration(tabId);
    
    {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        pending.sequence = nextSequence_++;
    pendingQueue_.push(pending);
        pendingCount_++;
    }
    
    // Set placeholder
    box->text = "[IMG: Loading...]";
    box->color = 0xAAAAAA;
}

void LazyImageLoader::queueImageWithViewport(LayoutBox* box, const std::string& url, 
                                              bool inViewport, int tabId) {
    // Viewport images get priority 100, others get 0
    int priority = inViewport ? 100 : 0;
    queueImage(box, url, priority, tabId);
}

uint64_t LazyImageLoader::tabGeneration(int tabId) {
    std::lock_guard<std::mutex> lock(tabGenMutex_);
    return tabGenerations_[tabId];
}

void LazyImageLoader::cancelTab(int tabId) {
    {
        std::lock_guard<std::mutex> lock(tabGenMutex_);
        ++tabGenerations_[tabId];
    }
    // Drop the tab's queued loads; ones a worker already took are dropped in pollCompleted
    std::lock_guard<std::mutex> lock(pendingMutex_);
    std::priority_queue<PendingImage> kept;
    while (!pendingQueue_.empty()) {
        if (pendingQueue_.top().tabId != tabId) kept.push(pendingQueue_.top());
        pendingQueue_.pop();
    }
    pendingQueue_.swap(kept);
    pendingCount_ = (int)pendingQueue_.size();
}

std::vector<uint32_t> LazyImageLoader::releaseTab(int tabId) {
    std::vector<uint32_t> released;
    if (tabId < 0) return released;
    std::unordered_set<std::string> urls;
    {
    std::lock_guard<std::mutex> lock(cacheMutex_);
    for (auto it = textureCache_.begin(); it != textureCache_.end();) {
        auto& tabs = it->second.tabs;
        auto user = std::find(tabs.begin(), tabs.end(), tabId);
        if (user == tabs.end()) { ++it; continue; }
        tabs.erase(user);
        if (!tabs.empty()) { ++it; continue; }
        const uint32_t texture = it->second.textureId;
        if (texture) {
            auto animation = animations_.find(texture);
            if (animation != animations_.end()) {
                released.insert(released.end(), animation->second.frames.begin(), animation->second.frames.end());
                animations_.erase(animation);
            } else {
                released.push_back(texture);
            }
        }
        urls.insert(it->first);
        it = textureCache_.erase(it);
    }
    }
    if (urls.empty()) return released;
    // Fetched in this page load no longer means cached: a request for one of
    // these fetches it again, and one already waiting for its image goes back
    // to the queue
    std::vector<PendingImage> again;
    {
        std::lock_guard<std::mutex> lock(flightMutex_);
        for (const std::string& url : urls) fetched_.erase(url);
        auto waiting = std::stable_partition(settled_.begin(), settled_.end(),
                                             [&](const PendingImage& p) { return !urls.count(p.url); });
        again.assign(waiting, settled_.end());
        settled_.erase(waiting, settled_.end());
    }
    if (!again.empty()) {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        for (PendingImage& pending : again) {
            pending.sequence = nextSequence_++;
            pendingQueue_.push(pending);
            pendingCount_++;
        }
    }
    return released;
}

void LazyImageLoader::cancelAll() {
    std::lock_guard<std::mutex> lock(pendingMutex_);
    while (!pendingQueue_.empty()) {
        pendingQueue_.pop();
    }
    pendingCount_ = 0;
    // Images already taken by a worker still point at the old boxes
    ++generation_;
    {
        std::lock_guard<std::mutex> rawLock(rawMutex_);
        rawImages_.clear();
    }
    std::cout << "[LazyImageLoader] All pending images cancelled" << std::endl;
}

void LazyImageLoader::pollCompleted(std::vector<ImageResult>& results, int maxResults) {
    // First, process raw images that need texture creation (main thread only)
    {
        std::lock_guard<std::mutex> lock(rawMutex_);
        const uint64_t currentGeneration = generation_.load();
        for (auto& raw : rawImages_) {
            // A box replaced by a relayout (or a closed tab) is gone, but the image
            // still goes into the cache: the new layout asks for the same URL
            bool boxAlive = raw.box && raw.generation == currentGeneration &&
                            raw.tabGeneration == tabGeneration(raw.tabId);
            if (!raw.errorText.empty()) {
                if (boxAlive) showFailure(raw.box, raw.background, raw.mask, raw.errorText, raw.errorColor);
                continue;
            }

            CachedTexture entry;
            entry.loadEpoch = loadEpoch_.load();
            CachedTexture previous;
            bool hadPrevious = false;
            if (!raw.url.empty()) {
                std::lock_guard<std::mutex> cacheLock(cacheMutex_);
                auto it = textureCache_.find(raw.url);
                if (it != textureCache_.end()) { previous = it->second; hadPrevious = true; }
            }
            if (raw.width >= 0 && hadPrevious && previous.textureId && !previous.animated &&
                raw.delaysMs.size() <= 1 && textureUpdater_ && !raw.pixels.empty()) {
                // Fetched again (or twice at once): the same texture gets the new pixels
                textureUpdater_(previous.textureId, raw.width, raw.height, raw.pixels.data());
                entry.textureId = previous.textureId;
                entry.width = raw.width;
                entry.height = raw.height;
            } else if (raw.width < 0) {
                // SVG data (tagged with negative width); painted by the main thread at box size
                entry.svgData = std::string(raw.pixels.begin(), raw.pixels.end());
                entry.width = -raw.width;
                entry.height = raw.height;
            } else if (textureCreator_ && !raw.pixels.empty()) {
                // Raster image — create GPU texture (one per frame for an animated GIF)
                entry.textureId = textureCreator_(raw.width, raw.height, raw.pixels.data());
                entry.width = raw.width;
                entry.height = raw.height;
                if (entry.textureId && raw.delaysMs.size() > 1) {
                    Animation anim;
                    size_t frameBytes = (size_t)raw.width * raw.height * 4;
                    int end = 0;
                    for (size_t f = 0; f < raw.delaysMs.size(); f++) {
                        uint32_t tex = f == 0 ? entry.textureId
                                              : textureCreator_(raw.width, raw.height, raw.pixels.data() + f * frameBytes);
                        if (!tex) break;
                        anim.frames.push_back(tex);
                        end += raw.delaysMs[f];
                        anim.endsMs.push_back(end);
                    }
                    anim.startMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count();
                    if (anim.frames.size() > 1) {
                        animations_[entry.textureId] = std::move(anim);
                        entry.animated = true;
                    }
                }
                if (!entry.textureId) {
                    rememberFailure(raw.url, "[IMG: GPU Error]", 0xFF0000);
                    if (boxAlive) showFailure(raw.box, raw.background, raw.mask, "[IMG: GPU Error]", 0xFF0000);
                    continue;
                }
            } else {
                rememberFailure(raw.url, "[IMG: Decode Failed]", 0xFF0000);
                continue;
            }
            if (!raw.url.empty()) {
                std::lock_guard<std::mutex> cacheLock(cacheMutex_);
                // Who used it before stays (a refetch, or a second fetch at once)
                auto now = textureCache_.find(raw.url);
                if (now != textureCache_.end()) entry.tabs = now->second.tabs;
                addUser(entry, raw.tabId);
                textureCache_[raw.url] = entry;
            }
            if (!boxAlive) continue;
            if (!raw.background && !raw.mask) invalidateIntrinsicWidths();  // sizes change; table columns measured the placeholder
            applyImage(raw.box, raw.background, entry.textureId, entry.svgData, entry.width, entry.height, raw.mask);
        }

        rawImages_.clear();
    }

    // Requests that waited for another request's fetch of the same URL
    std::vector<PendingImage> settled;
    {
        std::lock_guard<std::mutex> lock(flightMutex_);
        settled.swap(settled_);
    }
    std::vector<PendingImage> notYet;
    for (const PendingImage& pending : settled) {
        if (!boxAlive(pending)) continue;
        CachedTexture cached;
        FailedImage failed;
        bool cachedNow = false;
        {
            std::lock_guard<std::mutex> cacheLock(cacheMutex_);
            auto it = textureCache_.find(pending.url);
            if (it != textureCache_.end()) {
                addUser(it->second, pending.tabId);
                cached = it->second;
                cachedNow = true;
            }
        }
        if (cachedNow) {
            if (!pending.background && !pending.mask) invalidateIntrinsicWidths();
            applyImage(pending.box, pending.background, cached.textureId, cached.svgData, cached.width,
                       cached.height, pending.mask);
        } else if (findFailed(pending.url, failed)) {
            showFailure(pending.box, pending.background, pending.mask, failed.text, failed.color);
        } else {
            notYet.push_back(pending);   // its fetch's image is still on the way to rawImages_
        }
    }
    if (!notYet.empty()) {
        std::lock_guard<std::mutex> lock(flightMutex_);
        settled_.insert(settled_.end(), notYet.begin(), notYet.end());
    }

    // Then return completed results
    std::lock_guard<std::mutex> lock(completedMutex_);
    int count = maxResults > 0 ? std::min(maxResults, (int)completedQueue_.size()) 
                               : (int)completedQueue_.size();
    
    for (int i = 0; i < count; i++) {
        results.push_back(completedQueue_.back());
        completedQueue_.pop_back();
    }
}

uint32_t LazyImageLoader::currentFrame(uint32_t textureId) const {
    auto it = animations_.find(textureId);
    if (it == animations_.end()) return textureId;
    const Animation& anim = it->second;
    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    int64_t t = (now - anim.startMs) % anim.endsMs.back();
    size_t f = std::upper_bound(anim.endsMs.begin(), anim.endsMs.end(), (int)t) - anim.endsMs.begin();
    return anim.frames[std::min(f, anim.frames.size() - 1)];
}

void LazyImageLoader::workerThread() {
    std::cout << "[LazyImageLoader] Worker thread started" << std::endl;
    
    while (running_) {
        PendingImage pending;
        bool hasPending = false;
        
        // Get next image from queue
        {
            std::lock_guard<std::mutex> lock(pendingMutex_);
            if (!pendingQueue_.empty()) {
                pending = pendingQueue_.top();
                pendingQueue_.pop();
                pendingCount_--;
                hasPending = true;
            }
        }
        
        if (hasPending) {
            // A URL already being fetched is not fetched twice: this request
            // waits for that fetch (data: URLs are decoded in place)
            const bool shared = pending.url.compare(0, 5, "data:") != 0;
            if (shared) {
                std::lock_guard<std::mutex> lock(flightMutex_);
                if (inFlight_.count(pending.url)) {
                    waiting_[pending.url].push_back(pending);
                    continue;
                }
                auto done = fetched_.find(pending.url);
                if (done != fetched_.end() && done->second == loadEpoch_.load()) {
                    settled_.push_back(pending);
                    continue;
                }
                inFlight_.insert(pending.url);
                fetchCount_++;
            }
            const uint64_t epoch = loadEpoch_.load();

            // Load the image
            ImageResult result = loadImage(pending);
            if (shared) {
                std::lock_guard<std::mutex> lock(flightMutex_);
                inFlight_.erase(pending.url);
                fetched_[pending.url] = epoch;
                auto waiters = waiting_.find(pending.url);
                if (waiters != waiting_.end()) {
                    settled_.insert(settled_.end(), waiters->second.begin(), waiters->second.end());
                    waiting_.erase(waiters);
                }
            }
            
            // Add to completed queue
            {
                std::lock_guard<std::mutex> lock(completedMutex_);
                completedQueue_.push_back(result);
            }
        } else {
            // No work - sleep briefly
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
    
    std::cout << "[LazyImageLoader] Worker thread stopped" << std::endl;
}

void LazyImageLoader::queueError(const PendingImage& pending, const char* text, uint32_t color) {
    if (!pending.box) return;
    std::lock_guard<std::mutex> lock(rawMutex_);
    RawImage raw;
    raw.box = pending.box;
    raw.width = 0;
    raw.height = 0;
    raw.generation = pending.generation;
    raw.tabId = pending.tabId;
    raw.tabGeneration = pending.tabGeneration;
    raw.background = pending.background;
    raw.mask = pending.mask;
    raw.errorText = text;

    raw.errorColor = color;
    rawImages_.push_back(std::move(raw));
    rememberFailure(pending.url, text, color);
}

namespace {

using Zepra::WebCore::decodeDataUrl;
using Zepra::WebCore::percentDecode;

// The format from the first bytes; "" when they say nothing
std::string sniffFormat(const std::vector<uint8_t>& data) {
    const uint8_t* b = data.data();
    size_t n = data.size();
    if (n >= 8 && b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G') return "png";
    if (n >= 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF) return "jpeg";
    if (n >= 6 && std::memcmp(b, "GIF8", 4) == 0) return "gif";
    if (n >= 12 && std::memcmp(b, "RIFF", 4) == 0 && std::memcmp(b + 8, "WEBP", 4) == 0) return "webp";
    if (n >= 2 && b[0] == 'B' && b[1] == 'M') return "bmp";
    // SVG: text whose first element (after a BOM, <?xml?>, comments, doctype) is <svg
    std::string head((const char*)b, std::min(n, (size_t)4096));
    size_t i = (head.size() >= 3 && (uint8_t)head[0] == 0xEF && (uint8_t)head[1] == 0xBB &&
                (uint8_t)head[2] == 0xBF) ? 3 : 0;
    while (i < head.size()) {
        while (i < head.size() && std::isspace((unsigned char)head[i])) i++;
        if (head.compare(i, 4, "<svg") == 0) return "svg";
        if (head.compare(i, 4, "<!--") == 0) {
            size_t e = head.find("-->", i);
            if (e == std::string::npos) break;
            i = e + 3;
        } else if (head.compare(i, 2, "<?") == 0 || head.compare(i, 2, "<!") == 0) {
            size_t e = head.find('>', i);
            if (e == std::string::npos) break;
            i = e + 1;
        } else {
            break;
        }
    }
    return "";
}

std::string formatFromType(std::string type) {
    std::transform(type.begin(), type.end(), type.begin(), ::tolower);
    if (type.find("svg") != std::string::npos) return "svg";
    if (type.find("image/") != std::string::npos) return "raster";
    return "";
}

std::string formatFromExtension(std::string url) {
    std::transform(url.begin(), url.end(), url.begin(), ::tolower);
    url = url.substr(0, url.find_first_of("?#"));
    auto ends = [&](const char* ext) {
        size_t len = std::strlen(ext);
        return url.size() >= len && url.compare(url.size() - len, len, ext) == 0;
    };
    if (ends(".svg")) return "svg";
    if (ends(".png") || ends(".jpg") || ends(".jpeg") || ends(".gif") || ends(".webp") || ends(".bmp"))
        return "raster";
    return "";
}

} // namespace

ImageResult LazyImageLoader::loadImage(const PendingImage& pending) {
    ImageResult result;
    result.box = pending.box;
    result.success = false;
    result.textureId = 0;
    result.width = 0;
    result.height = 0;

    // Guard against stale box pointer (can happen after page navigation/repaint)
    if (!pending.box) {
        result.error = "Box pointer is null";
        return result;
    }
    // Every failure leaves a placeholder, never a box stuck on "Loading..."
    auto fail = [&](const std::string& error, const char* text, uint32_t color) {
        result.error = error;
        std::cout << "[LazyImageLoader] " << error << ": " << pending.url.substr(0, 120) << std::endl;
        queueError(pending, text, color);
        return result;
    };

    try {
        std::vector<uint8_t> data;
        std::string contentType;

        if (pending.url.compare(0, 5, "data:") == 0) {
            if (!decodeDataUrl(pending.url, data, contentType))
                return fail("Bad data: URL", "[IMG: Decode Failed]", 0xFF0000);
        } else if (pending.url.substr(0, 7) == "file://") {
            // Handle file:// URLs — read from local filesystem
            std::string filePath = percentDecode(pending.url.substr(7));
            std::ifstream file(filePath, std::ios::binary);
            if (!file.is_open()) {
                // Try stripping leading slash if present
                if (!filePath.empty() && filePath[0] == '/') {
                    file.open(filePath.substr(1), std::ios::binary);
                }
            }
            if (!file.is_open()) return fail("File not found", "[IMG: Not Found]", 0xFF6600);
            data = std::vector<uint8_t>((std::istreambuf_iterator<char>(file)),
                                         std::istreambuf_iterator<char>());
        } else {
            // HTTP fetch; certificates are verified like page loads (#14)
            Zepra::Networking::HttpClientConfig config;
            config.connectTimeoutMs = 10000;
            config.readTimeoutMs = 30000;
            config.followRedirects = true;
            config.maxRedirects = 10;
            config.verifySsl = true;
            // The page's cookies (a bot check's pass among them) go with it
            config.useCookies = true;
            config.userAgent = Zepra::Networking::kUserAgent;

            Zepra::Networking::HttpClient client(config);
            Zepra::Networking::HttpRequest request(Zepra::Networking::HttpMethod::GET, pending.url);
            request.setHeader("Accept", Zepra::Networking::kImageAccept);
            if (Zepra::WebCore::cacheDisabled()) {
                request.setHeader("Cache-Control", "no-cache");
                request.setHeader("Pragma", "no-cache");
            }

            // The Network panel sees the request from this thread (the recorder locks)
            Zepra::WebCore::NetworkRecorder* recorder = Zepra::WebCore::networkRecorder();
            uint64_t recordId = 0;
            if (recorder) {
                Zepra::WebCore::ResourceRequestInfo info;
                info.tabId = pending.tabId;
                info.url = pending.url;
                info.kind = Zepra::WebCore::ResourceKind::Image;
                recordId = recorder->willSendRequest(info);
            }
            auto response = client.send(request);
            if (recorder && recordId) {
                Zepra::WebCore::ResourceResponseInfo info;
                info.status = response.statusCode();
                info.statusText = response.statusMessage();
                info.mimeType = response.header("Content-Type");
                info.bodySize = response.body().size();
                info.transferredBytes = response.bytesReceived();
                info.error = response.error();
                Zepra::WebCore::fillResponseDetails(info, response);
                recorder->didFinishRequest(recordId, info);
            }
            if (!response.isSuccess()) {
                std::string error = response.error().empty()
                    ? "HTTP " + std::to_string(response.statusCode()) : response.error();
                return fail(error, "[IMG: Load Failed]", 0xFF6600);
            }
            data = response.body();
            contentType = response.header("Content-Type");
            // A body shorter than its Content-Length (NXNet's TLS reader can stop
            // early) is still decoded: a cut GIF or JPEG shows its top part
            std::string length = response.header("Content-Length");
            if (!length.empty() && data.size() < std::strtoull(length.c_str(), nullptr, 10)) {
                std::cout << "[LazyImageLoader] Truncated (" << data.size() << " of " << length
                          << " bytes): " << pending.url.substr(0, 120) << std::endl;
            }

        }

        if (data.empty()) return fail("Empty response", "[IMG: Load Failed]", 0xFF6600);

        // Format: the bytes first (servers and file names get it wrong), then
        // Content-Type / data: media type, then the URL's extension
        std::string format = sniffFormat(data);
        if (format.empty()) format = formatFromType(contentType);
        if (format.empty()) format = formatFromExtension(pending.url);

        // Handle SVG — queue data for main-thread processing (never write box from worker)
        if (format == "svg") {
            std::string svgStr(data.begin(), data.end());
            float svgW = 0, svgH = 0;
            if (!SvgRaster::intrinsicSize(svgStr, svgW, svgH))
                return fail("Not an SVG document", "[IMG: Decode Failed]", 0xFF0000);
            int w = std::max(1, (int)std::lround(svgW)), h = std::max(1, (int)std::lround(svgH));

            // Queue SVG data for main thread (do NOT write to box here)
            {
                std::lock_guard<std::mutex> lock(rawMutex_);
                RawImage raw;
                raw.box = pending.box;
                raw.generation = pending.generation;
                raw.tabId = pending.tabId;
                raw.tabGeneration = pending.tabGeneration;
                raw.background = pending.background;
    raw.mask = pending.mask;
                raw.url = pending.url;
                // Store SVG XML as pixel data marker; negative width = SVG flag
                raw.pixels.assign(data.begin(), data.end());
                raw.width = -w;
                raw.height = h;
                rawImages_.push_back(std::move(raw));
            }

            result.success = true;
            result.width = w;
            result.height = h;
            return result;
        }

        // Unknown format - show warning instead of trying to decode
        if (format.empty()) {
            return fail("Unknown image format (" + (contentType.empty() ? std::string("no type") : contentType) + ")",
                        "[IMG: Unknown]", 0xFF6600);  // Orange for warnings
        }

        // Decode raster image: WebP through libwebp (NXRender's WebPDecoder),
        // PNG, JPEG, GIF (all frames) and BMP through stb_image
        int w = 0, h = 0;
        std::vector<uint8_t> rgba;
        std::vector<int> delaysMs;  // animated GIF frames
        if (format == "webp") {
            NXRender::WebPDecoder decoder;
            NXRender::DecodedImage image = decoder.decode(data.data(), data.size());
            if (!image.valid()) return fail("WebP decode failed", "[IMG: Decode Failed]", 0xFF0000);
            w = image.width;
            h = image.height;
            // An animated WebP plays like a GIF: every composited frame,
            // within the same 64 MB
            std::vector<NXRender::AnimationFrame> frames =
                decoder.decodeAnimation(data.data(), data.size(), size_t(64) << 20);
            if (frames.size() > 1) {
                rgba.reserve((size_t)w * h * 4 * frames.size());
                for (const NXRender::AnimationFrame& frame : frames) {
                    if (frame.image.width != w || frame.image.height != h) break;
                    rgba.insert(rgba.end(), frame.image.pixels.begin(), frame.image.pixels.end());
                    int d = (int)std::lround(frame.delay * 1000);
                    delaysMs.push_back(d <= 10 ? 100 : d);
                }
                if (delaysMs.size() < 2) {
                    rgba.resize((size_t)w * h * 4);
                    delaysMs.clear();
                }
            } else {
                rgba = std::move(image.pixels);
            }
        } else if (format == "gif") {
            // Every frame, composited by stb (disposal and transparency applied)
            int frames = 0, channels;
            int* delays = nullptr;
            unsigned char* pixels = stbi_load_gif_from_memory(data.data(), (int)data.size(), &delays,
                                                              &w, &h, &frames, &channels, 4);
            if (!pixels) return fail(stbi_failure_reason(), "[IMG: Decode Failed]", 0xFF0000);
            // Keep at most 64 MB of frames; a longer animation stops early
            size_t frameBytes = (size_t)w * h * 4;
            int kept = std::max(1, std::min(frames, (int)((64u << 20) / std::max<size_t>(frameBytes, 1))));
            rgba.assign(pixels, pixels + frameBytes * kept);
            if (kept > 1) {
                for (int f = 0; f < kept; f++) {
                    // As in other browsers, delays of 10 ms or less play at 100 ms
                    int d = delays ? delays[f] : 100;
                    delaysMs.push_back(d <= 10 ? 100 : d);
                }
            }
            stbi_image_free(pixels);
            if (delays) stbi_image_free(delays);
        } else {
            int channels;
            unsigned char* pixels = stbi_load_from_memory(data.data(), (int)data.size(),
                                                           &w, &h, &channels, 4); // Force RGBA
            if (!pixels) return fail(stbi_failure_reason(), "[IMG: Decode Failed]", 0xFF0000);
            rgba.assign(pixels, pixels + (size_t)w * h * 4);
            stbi_image_free(pixels);
        }

        result.width = w;
        result.height = h;
        result.success = true;

        // Queue raw pixels for main thread texture creation
        {
            std::lock_guard<std::mutex> lock(rawMutex_);
            RawImage raw;
            raw.box = pending.box;
            raw.generation = pending.generation;
            raw.tabId = pending.tabId;
            raw.tabGeneration = pending.tabGeneration;
            raw.background = pending.background;
    raw.mask = pending.mask;
            raw.url = pending.url;
            raw.width = w;
            raw.height = h;
            raw.pixels = std::move(rgba);
            raw.delaysMs = std::move(delaysMs);
            rawImages_.push_back(std::move(raw));
        }

    } catch (const std::exception& e) {
        result.error = e.what();
        queueError(pending, "[IMG: Error]", 0xFF0000);
    }

    return result;
}

} // namespace ZepraBrowser
