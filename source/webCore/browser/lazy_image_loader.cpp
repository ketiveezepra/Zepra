// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file lazy_image_loader.cpp
 * @brief Deferred image loading (see lazy_image_loader.h)
 */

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
#include <iostream>
#include <limits>
#include "network_recorder.hpp"   // cacheDisabled()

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

bool LazyImageLoader::anyWaiterAlive(const std::string& key) {
    std::lock_guard<std::mutex> lock(waitingMutex_);
    auto it = waiting_.find(key);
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

bool LazyImageLoader::findCached(const ImageRequest& request, int tabId, float boxW, float boxH,
                                 ImageCacheEntry& out, Refetch& refetch) {
    std::lock_guard<std::mutex> lock(cacheMutex_);
    ImageCacheEntry* entry = cache_.use(request.cacheKey(), tabId);
    if (!entry) return false;
    // An animated GIF's frames can't be replaced in place; it stays cached
    const uint64_t epoch = loadEpoch_.load();
    refetch = Refetch::No;
    if (Zepra::WebCore::cacheDisabled() && entry->loadEpoch != epoch && !entry->animated) {
        refetch = Refetch::Refresh;
        entry->loadEpoch = epoch;   // later layouts of this load use it as is
    }
    // Decoded smaller for another box than this one needs: decode it again
    // (the HTTP cache has the bytes); the small copy shows meanwhile
    if (refetch == Refetch::No && entry->textureId && !entry->animated && !entry->noLargerCopy &&
        entry->textureWidth < entry->width) {
        int needW = entry->width, needH = entry->height;
        downscaleTarget(entry->width, entry->height, boxW, boxH, needW, needH);
        if (needW > entry->textureWidth + 1) refetch = Refetch::Larger;
    }
    out = *entry;
    return true;
}

bool LazyImageLoader::naturalSize(const std::string& url, const ImageRequester& by, int& width, int& height) {
    std::lock_guard<std::mutex> lock(cacheMutex_);
    const ImageCacheEntry* entry = cache_.peek(ImageRequest{url, by}.cacheKey());
    if (!entry || entry->width <= 0 || entry->height <= 0) return false;
    width = entry->width;
    height = entry->height;
    return true;
}

void LazyImageLoader::rememberFailure(const ImageRequest& request, const std::string& text, uint32_t color) {
    if (request.url.empty()) return;
    std::lock_guard<std::mutex> lock(cacheMutex_);
    failed_[request.key()] = FailedImage{text, color, loadEpoch_.load()};
}

bool LazyImageLoader::findFailed(const ImageRequest& request, FailedImage& out) {
    std::lock_guard<std::mutex> lock(cacheMutex_);
    auto it = failed_.find(request.key());
    if (it == failed_.end()) return false;
    // A new page load tries again (the server may have it now)
    if (it->second.loadEpoch != loadEpoch_.load()) {
        failed_.erase(it);
        return false;
    }
    out = it->second;
    return true;
}

void LazyImageLoader::enqueue(LayoutBox* box, ImageRequest request, int priority, int tabId, bool background,
                              bool mask, float boxW, float boxH, Refetch refetch) {
    Waiter waiter;
    waiter.box = box;
    waiter.background = background;
    waiter.mask = mask;
    waiter.tabId = tabId;
    waiter.generation = generation_.load();
    waiter.tabGeneration = tabGeneration(tabId);
    waiter.treeGeneration = treeGeneration(tabId);
    bool push = false;
    {
        std::lock_guard<std::mutex> lock(waitingMutex_);
        Waiting& waiting = waiting_[request.key()];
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
        waiting.refresh = waiting.refresh || refetch == Refetch::Refresh;
        waiting.larger = waiting.larger || refetch == Refetch::Larger;
        if (!waiting.queued) {
            waiting.queued = true;
            push = true;
        }
    }
    if (!push) return;
    {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        PendingImage pending;
        pending.request = std::move(request);
        pending.priority = priority;
        pending.tabId = tabId;
        pending.sequence = nextSequence_++;
        pendingQueue_.push(std::move(pending));
        pendingCount_++;
    }
    pendingReady_.notify_one();
}

void LazyImageLoader::queueBackground(LayoutBox* box, const std::string& url, int tabId, const ImageRequester& by) {
    if (!box || url.empty()) return;
    const ImageRequest request{url, by};
    ImageCacheEntry cached;
    Refetch refetch = Refetch::No;
    if (findCached(request, tabId, 0, 0, cached, refetch)) {
        applyImage(box, true, cached.textureId, cached.svgData, cached.width, cached.height);
        if (refetch == Refetch::No) return;
    }
    if (FailedImage failed; findFailed(request, failed)) return;   // a background shows nothing
    enqueue(box, request, 0, tabId, true, false, 0, 0, refetch);
}

void LazyImageLoader::queueMask(LayoutBox* box, const std::string& url, int tabId, const ImageRequester& by) {
    if (!box || url.empty()) return;
    const ImageRequest request{url, by};
    ImageCacheEntry cached;
    Refetch refetch = Refetch::No;
    if (findCached(request, tabId, 0, 0, cached, refetch)) {
        applyImage(box, true, cached.textureId, cached.svgData, cached.width, cached.height, true);
        if (refetch == Refetch::No) return;
    }
    if (FailedImage failed; findFailed(request, failed)) return;   // the box paints unmasked
    enqueue(box, request, 0, tabId, true, true, 0, 0, refetch);
}

void LazyImageLoader::queueImage(LayoutBox* box, const std::string& url, int priority, int tabId,
                                 const ImageRequester& by, float boxW, float boxH) {
    if (!box || url.empty()) return;
    const ImageRequest request{url, by};
    ImageCacheEntry cached;
    Refetch refetch = Refetch::No;
    if (findCached(request, tabId, boxW, boxH, cached, refetch)) {
        applyImage(box, false, cached.textureId, cached.svgData, cached.width, cached.height);
        invalidateIntrinsicWidths();
        if (refetch == Refetch::No) return;
        if (refetch == Refetch::Refresh && (boxW > 0 || boxH > 0)) {
            // Its texture may be another box's too, a larger one: not smaller than it was
            boxW = std::max(boxW, cached.textureWidth / 2.0f);
            boxH = std::max(boxH, cached.textureHeight / 2.0f);
        }
        enqueue(box, request, priority, tabId, false, false, boxW, boxH, refetch);
        return;
    }
    if (FailedImage failed; findFailed(request, failed)) {
        invalidateIntrinsicWidths();  // table columns measured the placeholder
        box->text = failed.text;
        return;
    }
    enqueue(box, request, priority, tabId, false, false, boxW, boxH);
    box->text = "[IMG: Loading...]";
}

void LazyImageLoader::queueImageWithViewport(LayoutBox* box, const std::string& url, bool inViewport, int tabId,
                                             const ImageRequester& by) {
    queueImage(box, url, inViewport ? 100 : 0, tabId, by);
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
        bool refresh = false, larger = false;
        {
            std::lock_guard<std::mutex> lock(waitingMutex_);
            auto it = waiting_.find(raw.request.key());
            if (it != waiting_.end()) {
                refresh = it->second.refresh;
                larger = it->second.larger;
                for (const Waiter& waiter : it->second.waiters) {
                    if (waiterAlive(waiter)) waiters.push_back(waiter);
                }
                waiting_.erase(it);
            }
        }
        ImageCacheEntry previous;
        bool hadPrevious = false;
        {
            std::lock_guard<std::mutex> lock(cacheMutex_);
            if (ImageCacheEntry* found = cache_.peek(raw.request.cacheKey())) {
                previous = *found;
                hadPrevious = true;
            }
        }
        const bool failed = !raw.errorText.empty();
        const bool stillBefore = hadPrevious && previous.textureId && !previous.animated;
        const bool stillNow = !failed && !raw.svg && raw.delaysMs.size() <= 1;
        // What is cached is on screen somewhere: only a refresh replaces it, or
        // a larger copy of the same picture. Another document's own load of it
        // that arrives now does not; its boxes take the cached one.
        const bool replaces = !failed && !(hadPrevious && previous.animated) &&
                              (!hadPrevious || refresh ||
                               (stillBefore && stillNow && raw.textureWidth > previous.textureWidth &&
                                (larger || (raw.width == previous.width && raw.height == previous.height))));
        if (hadPrevious && !replaces && (!failed || refresh || larger)) {
            {
                std::lock_guard<std::mutex> lock(cacheMutex_);
                for (const Waiter& waiter : waiters) cache_.use(raw.request.cacheKey(), waiter.tabId);
                if (ImageCacheEntry* kept = cache_.peek(raw.request.cacheKey()); kept && larger) kept->noLargerCopy = true;
            }
            for (const Waiter& waiter : waiters) {
                if (!waiter.background && !waiter.mask) invalidateIntrinsicWidths();
                applyImage(waiter.box, waiter.background, previous.textureId, previous.svgData, previous.width,
                           previous.height, waiter.mask);
                boxesChanged++;
            }
            continue;
        }
        if (failed) {
            rememberFailure(raw.request, raw.errorText, raw.errorColor);
            for (const Waiter& waiter : waiters) {
                if (waiter.background || waiter.mask) continue;
                invalidateIntrinsicWidths();  // table columns measured the placeholder
                waiter.box->text = raw.errorText;
                boxesChanged++;
            }
            continue;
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
        } else if (stillBefore && stillNow && textureUpdater_ && !raw.pixels.empty()) {
            // The same texture gets the new pixels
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
                rememberFailure(raw.request, "[IMG: GPU Error]", 0xFF0000);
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

        {
            std::lock_guard<std::mutex> lock(cacheMutex_);
            const std::vector<uint32_t> dropped =
                cache_.put(raw.request.cacheKey(), entry, waiters.empty() ? -1 : waiters.front().tabId);
            for (const Waiter& waiter : waiters) cache_.use(raw.request.cacheKey(), waiter.tabId);
            if (waiters.empty()) cache_.nobodyWaits(raw.request.cacheKey());
            // A texture that could not take the new picture stays until no box
            // shows it (trimTextures) or its pages are gone (dropUnused). No
            // URL finds it: this is not an image's key.
            if (!dropped.empty()) {
                const std::string name = "replaced " + std::to_string(++replaced_);
                const bool unowned = previous.owners.empty();
                cache_.put(name, std::move(previous), -1);
                cache_.peek(name)->orphaned = unowned;
            }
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
                        auto it = waiting_.find(job.request.key());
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
                        retry.request = job.request;
                        retry.tabId = retryTab;
                        retry.sequence = nextSequence_++;
                        pendingQueue_.push(std::move(retry));
                        pendingReady_.notify_one();
                    } else {
                        pendingCount_--;
                    }
                } else if (!job.fetch.error.empty()) {
                    finishError(job.request, job.fetch.error, "[IMG: Load Failed]", 0xFF6600);
                } else if (job.fetch.status < 200 || job.fetch.status >= 300) {
                    finishError(job.request, "HTTP " + std::to_string(job.fetch.status), "[IMG: Load Failed]", 0xFF6600);
                } else {
                    decode(job.request, reinterpret_cast<const uint8_t*>(job.fetch.body.data()), job.fetch.body.size(),
                           job.fetch.contentType);
                }
            } else if (hasPending) {
                loadPending(pending);
            }
        } catch (const std::exception& e) {
            finishError(hasJob ? job.request : pending.request, e.what(), "[IMG: Error]", 0xFF0000);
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

void LazyImageLoader::finishError(const ImageRequest& request, const std::string& error, const char* text,
                                  uint32_t color) {
    std::cerr << "[LazyImageLoader] " << error << ": " << request.url.substr(0, 120) << std::endl;
    RawImage raw;
    raw.request = request;
    raw.errorText = text;
    raw.errorColor = color;
    finishRaw(std::move(raw));
}

namespace {

using Zepra::WebCore::decodeDataUrl;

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
        auto it = waiting_.find(pending.request.key());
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
    const ImageRequest& request = pending.request;
    if (request.isData()) {
        std::vector<uint8_t> data;
        std::string contentType;
        if (!decodeDataUrl(request.url, data, contentType)) {
            finishError(request, "Bad data: URL", "[IMG: Decode Failed]", 0xFF0000);
            return;
        }
        decode(request, data.data(), data.size(), contentType);
        return;
    }
    fetchCount_++;
    if (!fetcher_) {
        finishError(request, "No fetcher for images", "[IMG: Load Failed]", 0xFF6600);
        return;
    }
    // The browser fetches it (its rules, fetch pool, HTTP cache, Network
    // panel); the bytes come back to a decoder thread
    fetcher_(request.url, pending.tabId, request.by.document, pending.priority >= 100,
             [this, key = request.key()] { return anyWaiterAlive(key); },
             [this, request](ImageFetch fetch) {
                 {
                     std::lock_guard<std::mutex> lock(pendingMutex_);
                     if (!running_) return;
                     decodeQueue_.push_back({request, std::move(fetch)});
                 }
                 pendingReady_.notify_one();
             });
}

void LazyImageLoader::decode(const ImageRequest& request, const uint8_t* bytes, size_t size,
                             const std::string& contentType) {
    if (!bytes || size == 0) {
        finishError(request, "Empty response", "[IMG: Load Failed]", 0xFF6600);
        return;
    }
    if (size > (size_t)std::numeric_limits<int>::max()) {
        finishError(request, "Image too large", "[IMG: Decode Failed]", 0xFF0000);
        return;
    }
    const std::vector<uint8_t> head(bytes, bytes + std::min<size_t>(size, 4096));
    // Format: the bytes first (servers and file names get it wrong), then
    // Content-Type / data: media type, then the URL's extension
    std::string format = sniffFormat(head);
    if (format.empty()) format = formatFromType(contentType);
    if (format.empty()) format = formatFromExtension(request.url);

    RawImage raw;
    raw.request = request;
    if (format == "svg") {
        std::string svg(reinterpret_cast<const char*>(bytes), size);
        float svgW = 0, svgH = 0;
        if (!SvgRaster::intrinsicSize(svg, svgW, svgH)) {
            finishError(request, "Not an SVG document", "[IMG: Decode Failed]", 0xFF0000);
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
        finishError(request, "Unknown image format (" + (contentType.empty() ? std::string("no type") : contentType) + ")",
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
            finishError(request, "WebP decode failed", "[IMG: Decode Failed]", 0xFF0000);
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
            finishError(request, stbi_failure_reason(), "[IMG: Decode Failed]", 0xFF0000);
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
            finishError(request, stbi_failure_reason(), "[IMG: Decode Failed]", 0xFF0000);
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
            auto it = waiting_.find(request.key());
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
