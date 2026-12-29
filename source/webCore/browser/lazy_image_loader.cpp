// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file lazy_image_loader.cpp
 * @brief Deferred image loading (see lazy_image_loader.h)
 */

#include "browser/user_agent.hpp"
#include "lazy_image_loader.h"
#include "data_url.hpp"
#include "layout_engine.h"
#include "svg_raster.h"
#include "web/paint/image_loader.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
// HTTP client for an embedder that installs no fetcher
#include "http_client.hpp"
#include "network_recorder.hpp"
#include "network_recorder_http.hpp"

// Image decoding (stb_image is compiled into the browser; declared here)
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

LazyImageLoader g_lazyImageLoader;

LazyImageLoader::~LazyImageLoader() {
    stop();
}

int LazyImageLoader::defaultThreadCount() {
    const unsigned cores = std::thread::hardware_concurrency();
    return std::clamp((int)(cores / 2), 2, 4);
}

void LazyImageLoader::start(int numThreads) {
    if (running_) return;
    running_ = true;
    for (int i = 0; i < std::max(1, numThreads); i++) {
        workers_.emplace_back(&LazyImageLoader::workerThread, this);
    }
}

void LazyImageLoader::stop() {
    if (!running_) return;
    running_ = false;
    {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        while (!pendingQueue_.empty()) pendingQueue_.pop();
        decodeQueue_.clear();
    }
    pendingReady_.notify_all();
    for (auto& worker : workers_) {
        if (worker.joinable()) worker.join();
    }
    workers_.clear();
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
    box->naturalRatioOnly = !svgData.empty() && SvgRaster::hasOnlyRatio(svgData);
    box->text = "";
    box->hasBgColor = false;  // drop the loading placeholder's grey box
    box->isImage = true;
}

// ---------------------------------------------------------------------------
// Generations: which waiting boxes still exist
// ---------------------------------------------------------------------------

uint64_t LazyImageLoader::tabGeneration(int tabId) {
    std::lock_guard<std::mutex> lock(tabGenMutex_);
    return tabGenerations_[tabId];
}

uint64_t LazyImageLoader::treeGeneration(int tabId) {
    std::lock_guard<std::mutex> lock(tabGenMutex_);
    return treeGenerations_[tabId];
}

bool LazyImageLoader::waiterAlive(const Waiter& waiter) {
    if (waiter.generation != generation_.load()) return false;
    std::lock_guard<std::mutex> lock(tabGenMutex_);
    return waiter.tabGeneration == tabGenerations_[waiter.tabId] &&
           waiter.treeGeneration == treeGenerations_[waiter.tabId];
}

bool LazyImageLoader::anyWaiterAlive(const std::string& url) {
    std::lock_guard<std::mutex> lock(waitingMutex_);
    auto it = waiting_.find(url);
    if (it == waiting_.end()) return false;
    for (const Waiter& waiter : it->second.waiters) {
        if (waiterAlive(waiter)) return true;
    }
    return false;
}

void LazyImageLoader::cancelTab(int tabId) {
    std::lock_guard<std::mutex> lock(tabGenMutex_);
    ++tabGenerations_[tabId];
    // Queued URLs nobody waits for any more are skipped by the decoder threads
}

void LazyImageLoader::layoutTreeReplaced(int tabId) {
    std::lock_guard<std::mutex> lock(tabGenMutex_);
    ++treeGenerations_[tabId];
}

void LazyImageLoader::cancelAll() {
    ++generation_;
    int dropped = 0;
    {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        dropped = (int)pendingQueue_.size();
        while (!pendingQueue_.empty()) pendingQueue_.pop();
    }
    pendingCount_ -= dropped;
    // Fetches under way still finish (into the cache); new requests start afresh
    std::lock_guard<std::mutex> lock(waitingMutex_);
    waiting_.clear();
}

// ---------------------------------------------------------------------------
// Requests (main thread)
// ---------------------------------------------------------------------------

bool LazyImageLoader::findCached(const std::string& url, int tabId, float boxW, float boxH, ImageCacheEntry& out,
                                 bool& refetch) {
    std::lock_guard<std::mutex> lock(cacheMutex_);
    ImageCacheEntry* entry = cache_.use(url, tabId);
    if (!entry) return false;
    // An animated GIF's frames can't be replaced in place; it stays cached
    const uint64_t epoch = loadEpoch_.load();
    refetch = Zepra::WebCore::cacheDisabled() && entry->loadEpoch != epoch && !entry->animated;
    if (refetch) entry->loadEpoch = epoch;   // later layouts of this load use it as is
    // Decoded smaller for another box than this one needs: decode it again
    // (the HTTP cache has the bytes); the small copy shows meanwhile
    if (!refetch && entry->textureId && !entry->animated && entry->textureWidth < entry->width) {
        int needW = entry->width, needH = entry->height;
        downscaleTarget(entry->width, entry->height, boxW, boxH, needW, needH);
        refetch = needW > entry->textureWidth + 1;
    }
    out = *entry;
    return true;
}

bool LazyImageLoader::naturalSize(const std::string& url, int& width, int& height) {
    std::lock_guard<std::mutex> lock(cacheMutex_);
    const ImageCacheEntry* entry = cache_.peek(url);
    if (!entry || entry->width <= 0 || entry->height <= 0) return false;
    width = entry->width;
    height = entry->height;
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

void LazyImageLoader::enqueue(LayoutBox* box, const std::string& url, int priority, int tabId,
                              const std::string& pageUrl, bool background, bool mask, float boxW, float boxH) {
    Waiter waiter;
    waiter.box = box;
    waiter.pageUrl = pageUrl;
    waiter.background = background;
    waiter.mask = mask;
    waiter.tabId = tabId;
    waiter.generation = generation_.load();
    waiter.tabGeneration = tabGeneration(tabId);
    waiter.treeGeneration = treeGeneration(tabId);
    bool push = false;
    {
        std::lock_guard<std::mutex> lock(waitingMutex_);
        Waiting& waiting = waiting_[url];
        // A page that rebuilds its boxes often leaves dead waiters behind
        if (waiting.waiters.size() >= 16) {
            waiting.waiters.erase(std::remove_if(waiting.waiters.begin(), waiting.waiters.end(),
                                                 [this](const Waiter& w) { return !waiterAlive(w); }),
                                  waiting.waiters.end());
        }
        waiting.waiters.push_back(waiter);
        if (background || mask || (boxW <= 0 && boxH <= 0)) {
            waiting.fullSize = true;   // backgrounds tile and scale from their natural size
        } else {
            waiting.boxW = std::max(waiting.boxW, boxW);
            waiting.boxH = std::max(waiting.boxH, boxH);
        }
        if (!waiting.queued) {
            waiting.queued = true;
            push = true;
        }
    }
    if (!push) return;
    {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        PendingImage pending;
        pending.url = url;
        pending.priority = priority;
        pending.tabId = tabId;
        pending.pageUrl = pageUrl;
        pending.sequence = nextSequence_++;
        pendingQueue_.push(std::move(pending));
        pendingCount_++;
    }
    pendingReady_.notify_one();
}

void LazyImageLoader::queueBackground(LayoutBox* box, const std::string& url, int tabId, const std::string& pageUrl) {
    if (!box || url.empty()) return;
    ImageCacheEntry cached;
    bool refetch = false;
    if (findCached(url, tabId, 0, 0, cached, refetch)) {
        applyImage(box, true, cached.textureId, cached.svgData, cached.width, cached.height);
        if (!refetch) return;
    }
    if (FailedImage failed; findFailed(url, failed)) return;   // a background shows nothing
    enqueue(box, url, 0, tabId, pageUrl, true, false, 0, 0);
}

void LazyImageLoader::queueMask(LayoutBox* box, const std::string& url, int tabId, const std::string& pageUrl) {
    if (!box || url.empty()) return;
    ImageCacheEntry cached;
    bool refetch = false;
    if (findCached(url, tabId, 0, 0, cached, refetch)) {
        applyImage(box, true, cached.textureId, cached.svgData, cached.width, cached.height, true);
        if (!refetch) return;
    }
    if (FailedImage failed; findFailed(url, failed)) return;   // the box paints unmasked
    enqueue(box, url, 0, tabId, pageUrl, true, true, 0, 0);
}

void LazyImageLoader::queueImage(LayoutBox* box, const std::string& url, int priority, int tabId,
                                 const std::string& pageUrl, float boxW, float boxH) {
    if (!box || url.empty()) return;
    ImageCacheEntry cached;
    bool refetch = false;
    if (findCached(url, tabId, boxW, boxH, cached, refetch)) {
        applyImage(box, false, cached.textureId, cached.svgData, cached.width, cached.height);
        invalidateIntrinsicWidths();
        if (!refetch) return;
        enqueue(box, url, priority, tabId, pageUrl, false, false, boxW, boxH);
        return;
    }
    if (FailedImage failed; findFailed(url, failed)) {
        invalidateIntrinsicWidths();  // table columns measured the placeholder
        box->text = failed.text;
        return;
    }
    enqueue(box, url, priority, tabId, pageUrl, false, false, boxW, boxH);
    box->text = "[IMG: Loading...]";
}

void LazyImageLoader::queueImageWithViewport(LayoutBox* box, const std::string& url, bool inViewport, int tabId,
                                             const std::string& pageUrl) {
    queueImage(box, url, inViewport ? 100 : 0, tabId, pageUrl);
}

// ---------------------------------------------------------------------------
// Results (main thread)
// ---------------------------------------------------------------------------

int LazyImageLoader::pollCompleted() {
    std::vector<RawImage> arrived;
    {
        std::lock_guard<std::mutex> lock(rawMutex_);
        arrived.swap(rawImages_);
    }
    int boxesChanged = 0;
    for (RawImage& raw : arrived) {
        // The boxes waiting for it; the ones replaced since are skipped, but
        // the image still goes into the cache (the new layout asks for it)
        std::vector<Waiter> waiters;
        {
            std::lock_guard<std::mutex> lock(waitingMutex_);
            auto it = waiting_.find(raw.url);
            if (it != waiting_.end()) {
                for (const Waiter& waiter : it->second.waiters) {
                    if (waiterAlive(waiter)) waiters.push_back(waiter);
                }
                waiting_.erase(it);
            }
        }
        if (!raw.errorText.empty()) {
            rememberFailure(raw.url, raw.errorText, raw.errorColor);
            for (const Waiter& waiter : waiters) {
                if (waiter.background || waiter.mask) continue;
                invalidateIntrinsicWidths();  // table columns measured the placeholder
                waiter.box->text = raw.errorText;
                boxesChanged++;
            }
            continue;
        }

        ImageCacheEntry previous;
        bool hadPrevious = false;
        {
            std::lock_guard<std::mutex> lock(cacheMutex_);
            if (ImageCacheEntry* found = cache_.peek(raw.url)) {
                previous = *found;
                hadPrevious = true;
            }
        }
        ImageCacheEntry entry;
        entry.loadEpoch = loadEpoch_.load();
        entry.width = raw.width;
        entry.height = raw.height;
        entry.textureWidth = raw.textureWidth;
        entry.textureHeight = raw.textureHeight;
        if (raw.svg) {
            // Painted by the main thread at box size
            entry.svgData.assign(raw.pixels.begin(), raw.pixels.end());
            if (svgRewriter_) entry.svgData = svgRewriter_(entry.svgData);
            entry.bytes = entry.svgData.size();
        } else if (hadPrevious && previous.textureId && !previous.animated && raw.delaysMs.size() <= 1 &&
                   textureUpdater_ && !raw.pixels.empty()) {
            // Fetched again: the same texture gets the new pixels
            textureUpdater_(previous.textureId, raw.textureWidth, raw.textureHeight, raw.pixels.data());
            entry.textureId = previous.textureId;
            entry.textures = {previous.textureId};
            entry.bytes = ImageTextureCache::textureBytes(raw.textureWidth, raw.textureHeight);
        } else if (textureCreator_ && !raw.pixels.empty()) {
            // One texture, or one per frame for an animated GIF
            entry.textureId = textureCreator_(raw.textureWidth, raw.textureHeight, raw.pixels.data());
            if (entry.textureId) entry.textures.push_back(entry.textureId);
            if (entry.textureId && raw.delaysMs.size() > 1) {
                Animation anim;
                const size_t frameBytes = (size_t)raw.textureWidth * raw.textureHeight * 4;
                int end = 0;
                for (size_t f = 0; f < raw.delaysMs.size(); f++) {
                    uint32_t tex = f == 0 ? entry.textureId
                                          : textureCreator_(raw.textureWidth, raw.textureHeight,
                                                            raw.pixels.data() + f * frameBytes);
                    if (!tex) break;
                    if (f > 0) entry.textures.push_back(tex);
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
            entry.bytes = ImageTextureCache::textureBytes(raw.textureWidth, raw.textureHeight, entry.textures.size());
            if (!entry.textureId) {
                rememberFailure(raw.url, "[IMG: GPU Error]", 0xFF0000);
                for (const Waiter& waiter : waiters) {
                    if (waiter.background || waiter.mask) continue;
                    waiter.box->text = "[IMG: GPU Error]";
                    boxesChanged++;
                }
                continue;
            }
        } else {
            continue;
        }

        std::vector<uint32_t> dropped;
        {
            std::lock_guard<std::mutex> lock(cacheMutex_);
            dropped = cache_.put(raw.url, entry, waiters.empty() ? -1 : waiters.front().tabId);
            for (const Waiter& waiter : waiters) cache_.use(raw.url, waiter.tabId);
        }
        if (hadPrevious && previous.animated && previous.textureId != entry.textureId)
            animations_.erase(previous.textureId);
        if (textureDestroyer_) {
            for (uint32_t texture : dropped) textureDestroyer_(texture);
        }

        for (const Waiter& waiter : waiters) {
            if (!waiter.background && !waiter.mask) invalidateIntrinsicWidths();  // sizes change
            applyImage(waiter.box, waiter.background, entry.textureId, entry.svgData, entry.width, entry.height,
                       waiter.mask);
            boxesChanged++;
        }
    }
    return boxesChanged;
}

uint32_t LazyImageLoader::currentFrame(uint32_t textureId) const {
    auto it = animations_.find(textureId);
    if (it == animations_.end()) return textureId;
    animationPainted_ = true;
    const Animation& anim = it->second;
    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    int64_t t = (now - anim.startMs) % anim.endsMs.back();
    size_t f = std::upper_bound(anim.endsMs.begin(), anim.endsMs.end(), (int)t) - anim.endsMs.begin();
    return anim.frames[std::min(f, anim.frames.size() - 1)];
}

// ---------------------------------------------------------------------------
// Texture budget (main thread)
// ---------------------------------------------------------------------------

void LazyImageLoader::releaseTab(int tabId) {
    std::lock_guard<std::mutex> lock(cacheMutex_);
    cache_.releaseTab(tabId);
}

size_t LazyImageLoader::destroyEvicted(std::vector<ImageTextureCache::Evicted> evicted) {
    for (const auto& gone : evicted) {
        if (gone.animated) animations_.erase(gone.textureId);
        if (textureDestroyer_) {
            for (uint32_t texture : gone.textures) textureDestroyer_(texture);
        }
    }
    return evicted.size();
}

size_t LazyImageLoader::trimTextures(const std::function<bool(uint32_t)>& isLive, bool dropOrphans) {
    std::vector<ImageTextureCache::Evicted> evicted;
    size_t before, after;
    {
        std::lock_guard<std::mutex> lock(cacheMutex_);
        before = cache_.bytes();
        evicted = cache_.evict(isLive, dropOrphans);
        after = cache_.bytes();
    }
    destroyEvicted(std::move(evicted));
    return before - after;
}

size_t LazyImageLoader::dropUnused() {
    std::vector<ImageTextureCache::Evicted> evicted;
    {
        std::lock_guard<std::mutex> lock(cacheMutex_);
        // Every page that asked for them is gone: no box shows them
        evicted = cache_.evict(nullptr, true, false);
    }
    return destroyEvicted(std::move(evicted));
}

bool LazyImageLoader::texturesOverBudget() const {
    std::lock_guard<std::mutex> lock(cacheMutex_);
    return cache_.overBudget();
}

size_t LazyImageLoader::textureBytes() const {
    std::lock_guard<std::mutex> lock(cacheMutex_);
    return cache_.bytes();
}

// ---------------------------------------------------------------------------
// Decoder threads
// ---------------------------------------------------------------------------

void LazyImageLoader::workerThread() {
    while (running_) {
        PendingImage pending;
        DecodeJob job;
        bool hasPending = false, hasJob = false;
        {
            std::unique_lock<std::mutex> lock(pendingMutex_);
            pendingReady_.wait(lock, [this] { return !running_ || !decodeQueue_.empty() || !pendingQueue_.empty(); });
            if (!running_) break;
            // Fetched bytes first: they are the furthest along
            if (!decodeQueue_.empty()) {
                job = std::move(decodeQueue_.front());
                decodeQueue_.pop_front();
                hasJob = true;
            } else if (!pendingQueue_.empty()) {
                pending = pendingQueue_.top();
                pendingQueue_.pop();
                hasPending = true;
            }
        }
        try {
            if (hasJob) {
                if (job.fetch.cancelled) {
                    // Skipped as unwanted; a box may have asked again meanwhile
                    bool again = false;
                    int retryTab = -1;
                    {
                        std::lock_guard<std::mutex> lock(waitingMutex_);
                        auto it = waiting_.find(job.url);
                        if (it != waiting_.end()) {
                            for (const Waiter& waiter : it->second.waiters) {
                                if (again || !waiterAlive(waiter)) continue;
                                again = true;
                                retryTab = waiter.tabId;   // the request shows in that tab's Network panel
                            }
                            if (!again) waiting_.erase(it);
                        }
                    }
                    if (again) {
                        std::lock_guard<std::mutex> lock(pendingMutex_);
                        PendingImage retry;
                        retry.url = job.url;
                        retry.tabId = retryTab;
                        retry.sequence = nextSequence_++;
                        pendingQueue_.push(std::move(retry));
                        pendingReady_.notify_one();
                    } else {
                        pendingCount_--;
                    }
                } else if (!job.fetch.error.empty()) {
                    finishError(job.url, job.fetch.error, "[IMG: Load Failed]", 0xFF6600);
                } else if (job.fetch.status < 200 || job.fetch.status >= 300) {
                    finishError(job.url, "HTTP " + std::to_string(job.fetch.status), "[IMG: Load Failed]", 0xFF6600);
                } else {
                    decode(job.url, reinterpret_cast<const uint8_t*>(job.fetch.body.data()), job.fetch.body.size(),
                           job.fetch.contentType);
                }
            } else if (hasPending) {
                loadPending(pending);
            }
        } catch (const std::exception& e) {
            finishError(hasJob ? job.url : pending.url, e.what(), "[IMG: Error]", 0xFF0000);
        }
    }
}

void LazyImageLoader::finishRaw(RawImage raw) {
    {
        std::lock_guard<std::mutex> lock(rawMutex_);
        rawImages_.push_back(std::move(raw));
    }
    pendingCount_--;
    // The main loop may be asleep: it applies the image on its next frame
    if (auto notify = resultNotifier_.load()) notify();
}

void LazyImageLoader::finishError(const std::string& url, const std::string& error, const char* text,
                                  uint32_t color) {
    std::cerr << "[LazyImageLoader] " << error << ": " << url.substr(0, 120) << std::endl;
    RawImage raw;
    raw.url = url;
    raw.errorText = text;
    raw.errorColor = color;
    finishRaw(std::move(raw));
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

void LazyImageLoader::loadPending(const PendingImage& pending) {
    // Nobody waits for it any more (navigated away, tab closed): skip it
    {
        std::lock_guard<std::mutex> lock(waitingMutex_);
        auto it = waiting_.find(pending.url);
        bool wanted = false;
        if (it != waiting_.end()) {
            for (const Waiter& waiter : it->second.waiters) wanted = wanted || waiterAlive(waiter);
            if (!wanted) waiting_.erase(it);
        }
        if (!wanted) {
            pendingCount_--;
            return;
        }
    }
    const std::string& url = pending.url;
    if (url.compare(0, 5, "data:") != 0) fetchCount_++;
    if (url.compare(0, 5, "data:") == 0) {
        std::vector<uint8_t> data;
        std::string contentType;
        if (!decodeDataUrl(url, data, contentType)) {
            finishError(url, "Bad data: URL", "[IMG: Decode Failed]", 0xFF0000);
            return;
        }
        decode(url, data.data(), data.size(), contentType);
        return;
    }
    if (url.compare(0, 7, "file://") == 0) {
        // The scheme gate: a web page's <img src="file:///..."> reads nothing
        if (!localFileCheck_ || !localFileCheck_(url, pending.tabId)) {
            finishError(url, "Not allowed to load local resource", "[IMG: Blocked]", 0xFF6600);
            return;
        }
        std::string filePath = percentDecode(url.substr(7));
        std::ifstream file(filePath, std::ios::binary);
        if (!file.is_open()) {
            finishError(url, "File not found", "[IMG: Not Found]", 0xFF6600);
            return;
        }
        std::vector<uint8_t> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        decode(url, data.data(), data.size(), "");
        return;
    }
    if (url.compare(0, 7, "http://") != 0 && url.compare(0, 8, "https://") != 0) {
        finishError(url, "Unsupported image URL", "[IMG: Load Failed]", 0xFF6600);
        return;
    }
    if (fetcher_) {
        // The browser fetches it (fetch pool, HTTP cache, Network panel); the
        // bytes come back to a decoder thread
        fetcher_(url, pending.tabId, pending.pageUrl, pending.priority >= 100, [this, url] { return anyWaiterAlive(url); },
                 [this, url](ImageFetch fetch) {
                     {
                         std::lock_guard<std::mutex> lock(pendingMutex_);
                         if (!running_) return;
                         decodeQueue_.push_back({url, std::move(fetch)});
                     }
                     pendingReady_.notify_one();
                 });
        return;
    }
    // No fetcher: fetch here, certificates verified like page loads
    Zepra::Networking::HttpClientConfig config;
    config.connectTimeoutMs = 10000;
    config.readTimeoutMs = 30000;
    config.followRedirects = true;
    config.maxRedirects = 10;
    config.verifySsl = true;
    // The page's cookies (a bot check's pass among them) go with it
    config.useCookies = true;
    config.cookieContext.initiator = pending.pageUrl;
    config.userAgent = Zepra::Networking::kUserAgent;
    Zepra::Networking::HttpClient client(config);
    Zepra::Networking::HttpRequest request(Zepra::Networking::HttpMethod::GET, url);
    request.setHeader("Accept", Zepra::Networking::kImageAccept);
    if (Zepra::WebCore::cacheDisabled()) {
        request.setHeader("Cache-Control", "no-cache");
        request.setHeader("Pragma", "no-cache");
    }
    Zepra::WebCore::NetworkRecorder* recorder = Zepra::WebCore::networkRecorder();
    uint64_t recordId = 0;
    if (recorder) {
        Zepra::WebCore::ResourceRequestInfo info;
        info.tabId = pending.tabId;
        info.url = url;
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
        finishError(url, response.error().empty() ? "HTTP " + std::to_string(response.statusCode()) : response.error(),
                    "[IMG: Load Failed]", 0xFF6600);
        return;
    }
    const auto& body = response.body();
    decode(url, body.data(), body.size(), response.header("Content-Type"));
}

void LazyImageLoader::decode(const std::string& url, const uint8_t* bytes, size_t size,
                             const std::string& contentType) {
    if (!bytes || size == 0) {
        finishError(url, "Empty response", "[IMG: Load Failed]", 0xFF6600);
        return;
    }
    if (size > (size_t)std::numeric_limits<int>::max()) {
        finishError(url, "Image too large", "[IMG: Decode Failed]", 0xFF0000);
        return;
    }
    const std::vector<uint8_t> head(bytes, bytes + std::min<size_t>(size, 4096));
    // Format: the bytes first (servers and file names get it wrong), then
    // Content-Type / data: media type, then the URL's extension
    std::string format = sniffFormat(head);
    if (format.empty()) format = formatFromType(contentType);
    if (format.empty()) format = formatFromExtension(url);

    RawImage raw;
    raw.url = url;
    if (format == "svg") {
        std::string svg(reinterpret_cast<const char*>(bytes), size);
        float svgW = 0, svgH = 0;
        if (!SvgRaster::intrinsicSize(svg, svgW, svgH)) {
            finishError(url, "Not an SVG document", "[IMG: Decode Failed]", 0xFF0000);
            return;
        }
        raw.svg = true;
        raw.width = std::max(1, (int)std::lround(svgW));
        raw.height = std::max(1, (int)std::lround(svgH));
        raw.pixels.assign(svg.begin(), svg.end());
        finishRaw(std::move(raw));
        return;
    }
    if (format.empty()) {
        finishError(url, "Unknown image format (" + (contentType.empty() ? std::string("no type") : contentType) + ")",
                    "[IMG: Unknown]", 0xFF6600);
        return;
    }

    // WebP through libwebp (NXRender's WebPDecoder); PNG, JPEG, GIF (all
    // frames) and BMP through stb_image
    int w = 0, h = 0;
    std::vector<uint8_t> rgba;
    std::vector<int> delaysMs;
    if (format == "webp") {
        NXRender::WebPDecoder decoder;
        NXRender::DecodedImage image = decoder.decode(bytes, size);
        if (!image.valid()) {
            finishError(url, "WebP decode failed", "[IMG: Decode Failed]", 0xFF0000);
            return;
        }
        w = image.width;
        h = image.height;
        // An animated WebP plays like a GIF: every composited frame,
        // within the same 64 MB
        std::vector<NXRender::AnimationFrame> frames = decoder.decodeAnimation(bytes, size, size_t(64) << 20);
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
        unsigned char* pixels = stbi_load_gif_from_memory(bytes, (int)size, &delays, &w, &h, &frames, &channels, 4);
        if (!pixels) {
            finishError(url, stbi_failure_reason(), "[IMG: Decode Failed]", 0xFF0000);
            return;
        }
        // Keep at most 64 MB of frames; a longer animation stops early
        const size_t frameBytes = (size_t)w * h * 4;
        const int kept = std::max(1, std::min(frames, (int)((64u << 20) / std::max<size_t>(frameBytes, 1))));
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
        unsigned char* pixels = stbi_load_from_memory(bytes, (int)size, &w, &h, &channels, 4);
        if (!pixels) {
            finishError(url, stbi_failure_reason(), "[IMG: Decode Failed]", 0xFF0000);
            return;
        }
        rgba.assign(pixels, pixels + (size_t)w * h * 4);
        stbi_image_free(pixels);
    }
    raw.width = w;
    raw.height = h;
    raw.textureWidth = w;
    raw.textureHeight = h;

    // A still image much larger than every box that shows it is decoded
    // smaller (animations keep their frames as they are)
    if (delaysMs.size() <= 1) {
        float boxW = 0, boxH = 0;
        bool fullSize = true;
        {
            std::lock_guard<std::mutex> lock(waitingMutex_);
            auto it = waiting_.find(url);
            if (it != waiting_.end()) {
                fullSize = it->second.fullSize;
                boxW = it->second.boxW;
                boxH = it->second.boxH;
            }
        }
        int tw = w, th = h;
        if (!fullSize && downscaleTarget(w, h, boxW, boxH, tw, th)) {
            std::vector<uint8_t> small;
            downscaleRgba(rgba.data(), w, h, tw, th, small);
            rgba.swap(small);
            raw.textureWidth = tw;
            raw.textureHeight = th;
        }
    }
    raw.pixels = std::move(rgba);
    raw.delaysMs = std::move(delaysMs);
    finishRaw(std::move(raw));
}

} // namespace ZepraBrowser
