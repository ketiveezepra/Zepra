// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file lazy_image_loader.h
 * @brief Deferred image loading for ZepraBrowser
 *
 * Layout asks for an image by URL for a box; the page renders without it
 * and the box takes the image once it has arrived and been decoded.
 *
 *  - Requests for a URL already under way only add the box to the boxes
 *    waiting for it: a relayout's new boxes take over the loads of the boxes
 *    they replace instead of starting them again.
 *  - Images are fetched through the browser's fetcher only (setFetcher: its
 *    rules, fetch pool, HTTP cache, cookies and Network panel); data: URLs are
 *    read on the decoder threads, which also decode everything.
 *  - What arrived for one document answers no other: an image under way or
 *    failed is one document's, a decoded one that of its ImageRequester::partition.
 *    Two of these may load the same image at once: the one that arrives second
 *    takes over the first's texture, which other boxes show already.
 *  - Decoded images become GPU textures on the main thread and stay in an
 *    ImageTextureCache with a byte budget; textures no box shows go when
 *    the cache is over budget (trimTextures) or their tab closes.
 *  - An <img> whose box is much smaller than the image is decoded at twice
 *    the box size instead of its full size.
 *  - A URL that failed is not fetched again in the same page load: later
 *    requests get its placeholder at once.
 */

#pragma once

#include "image_texture_cache.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace ZepraBrowser {

struct LayoutBox;

/**
 * @brief Who asks for an image. The browser gives both; the loader only
 * compares them and hands `document` to the fetcher.
 */
struct ImageRequester {
    uint64_t document = 0;     // names the document to the browser (its frame token)
    std::string partition;     // documents with the same one share decoded images
};

/// An image as one document asks for it
struct ImageRequest {
    std::string url;
    ImageRequester by;

    /// What the loads under way and the failures are kept by. (A data: URL is
    /// the same image for everyone.)
    std::string key() const { return isData() ? url : std::to_string(by.document) + "\n" + url; }
    /// What the decoded image is kept by
    std::string cacheKey() const { return isData() ? url : by.partition + "\n" + url; }
    bool isData() const { return url.compare(0, 5, "data:") == 0; }
};

/**
 * @brief An image waiting for a decoder thread
 */
struct PendingImage {
    ImageRequest request;
    int priority = 0;          // higher loads first (viewport images)
    int tabId = -1;            // the tab that asked first
    uint64_t sequence = 0;     // queue order: equal priorities load first come, first served

    bool operator<(const PendingImage& other) const {
        if (priority != other.priority) return priority < other.priority;
        return sequence > other.sequence;
    }
};

/**
 * @brief What the browser's fetcher hands back for an image URL
 */
struct ImageFetch {
    int status = 0;            // HTTP status, 0 when no response arrived
    std::string body;
    std::string contentType;
    std::string error;         // non-empty: no response
    bool cancelled = false;    // nobody wanted it any more; nothing was fetched
};

class LazyImageLoader {
public:
    LazyImageLoader() = default;
    ~LazyImageLoader();

    /// An <img> for `box`. `by`: the document showing it. `boxW`/`boxH`: the most CSS px the box
    /// will be, when its style fixes it (0: not known), for decoding a smaller copy.
    void queueImage(LayoutBox* box, const std::string& url, int priority = 0, int tabId = -1,
                    const ImageRequester& by = {}, float boxW = 0, float boxH = 0);
    /// A CSS background-image for a box (bgTextureId / bgSvgData); no
    /// placeholder, and a failed load leaves the box as it is
    void queueBackground(LayoutBox* box, const std::string& url, int tabId = -1, const ImageRequester& by = {});
    /// mask-image: url(...) for a box (maskSvgData; raster masks are not used)
    void queueMask(LayoutBox* box, const std::string& url, int tabId = -1, const ImageRequester& by = {});
    void queueImageWithViewport(LayoutBox* box, const std::string& url, bool inViewport, int tabId = -1,
                                const ImageRequester& by = {});

    /// The tab navigated or closed: its boxes are gone and its loads not wanted
    void cancelTab(int tabId);
    /// The tab's box tree was rebuilt (same page): its old boxes are gone, but
    /// loads under way go on for the new boxes that ask for the same URLs
    void layoutTreeReplaced(int tabId);
    /// Everything is dropped (all boxes are gone)
    void cancelAll();

    /**
     * @brief A new page load starts. While DevTools' "Disable cache" is on
     * (cacheDisabled()), images cached by an earlier load are fetched again
     * the first time this load asks for them (the cached one shows meanwhile).
     */
    void newPageLoad() { ++loadEpoch_; }

    /// Fetches started so far (data: URLs are decoded
    /// in place and not counted). A URL already being fetched is not fetched
    /// again: its later requests wait for that fetch.
    uint64_t fetchCount() const { return fetchCount_.load(); }

    /**
     * @brief Applies the images that arrived (main thread): creates their
     * textures and fills the boxes waiting for them.
     * @return How many boxes took an image (or an error placeholder): their
     *         sizes may have changed, so the page needs a layout pass
     */
    int pollCompleted();

    /// Called on a worker thread whenever an image is ready for the main
    /// thread (the browser wakes its main loop with it)
    void setResultNotifier(void (*notify)()) { resultNotifier_ = notify; }

    /// Whether currentFrame() was asked for an animated image since the last
    /// call (one was painted, so its next frame needs a repaint); resets
    bool takeAnimationPainted() { bool painted = animationPainted_; animationPainted_ = false; return painted; }

    /// The natural size of the image of `url` when it is here for `by`; false when not
    bool naturalSize(const std::string& url, const ImageRequester& by, int& width, int& height);

    /// URLs waiting for a thread, being fetched or being decoded
    bool hasPending() const { return pendingCount_ > 0; }
    int pendingCount() const { return pendingCount_; }

    /// Starts the decoder threads
    void start(int numThreads = 2);
    void stop();

    /// The decoder thread count for this machine: half its cores, 2 to 4
    static int defaultThreadCount();

    /**
     * @brief Fetches an image for `document` (ImageRequester) and calls `done`
     * once, from any thread. What that document may load, and which cookies go
     * with it, is the fetcher's to decide. Without one every image fails.
     * `visible`: the image is in the viewport (fetch it sooner). `wanted`
     * says whether any box still waits for it; a fetch that has not started
     * may skip the request when it says no.
     */
    using Fetcher = std::function<void(const std::string& url, int tabId, uint64_t document, bool visible,
                                       std::function<bool()> wanted, std::function<void(ImageFetch)> done)>;
    void setFetcher(Fetcher fetcher) { fetcher_ = std::move(fetcher); }

    /// GPU texture callbacks (main thread)
    using TextureCreator = std::function<uint32_t(int width, int height, const uint8_t* pixels)>;
    void setTextureCreator(TextureCreator creator) { textureCreator_ = std::move(creator); }
    /// Replaces a texture's pixels (and size) in place; an image fetched again
    /// then reuses its texture, so boxes that show it follow
    using TextureUpdater = std::function<void(uint32_t textureId, int width, int height, const uint8_t* pixels)>;
    void setTextureUpdater(TextureUpdater updater) { textureUpdater_ = std::move(updater); }
    using TextureDestroyer = std::function<void(uint32_t textureId)>;
    void setTextureDestroyer(TextureDestroyer destroyer) { textureDestroyer_ = std::move(destroyer); }

    /// Rewrites an SVG image once, on the main thread, before it is kept and
    /// drawn (its text as paths: SvgInline::withTextAsPaths)
    void setSvgRewriter(std::string (*rewrite)(const std::string& svg)) { svgRewriter_ = rewrite; }

    /// The texture to draw now for an image texture (main thread). For an
    /// animated GIF, textureId is its first frame and the result follows the
    /// frame delays, looping; any other texture comes back unchanged.
    uint32_t currentFrame(uint32_t textureId) const;

    /**
     * @brief The tab's page is gone (closed, unloaded, or replaced by another):
     * it no longer uses the images it asked for. They stay cached until
     * dropUnused() or trimTextures(), so the tab's next page can still take
     * them over.
     */
    void releaseTab(int tabId);
    /// Destroys the cached images no open page asked for. Returns how many.
    size_t dropUnused();
    /// Frees the textures of cached images no box shows: the ones of closed
    /// tabs when `dropOrphans`, and the least recently used while the cache is
    /// over its budget. `isLive` says whether a box shows a texture.
    /// @return the bytes freed
    size_t trimTextures(const std::function<bool(uint32_t)>& isLive, bool dropOrphans);
    bool texturesOverBudget() const;
    size_t textureBytes() const;

private:
    std::string (*svgRewriter_)(const std::string& svg) = nullptr;
    // A box waiting for an image
    struct Waiter {
        LayoutBox* box = nullptr;
        bool background = false;   // fills box->bg*, no placeholder
        bool mask = false;         // fills box->mask* (SVG only)
        int tabId = -1;
        uint64_t generation = 0;      // cancelAll
        uint64_t tabGeneration = 0;   // cancelTab
        uint64_t treeGeneration = 0;  // layoutTreeReplaced
    };
    struct Waiting {
        std::vector<Waiter> waiters;
        float boxW = 0, boxH = 0;  // the largest box size asked for (0 with fullSize)
        bool fullSize = false;     // some box has no known size: decode at natural size
        bool queued = false;       // a PendingImage or fetch is under way
        bool refresh = false;      // asked for although cached: the new one takes the cached one's place
        bool larger = false;       // the cached copy is too small for some box
    };
    // An image decoded on a worker, waiting for the main thread
    struct RawImage {
        ImageRequest request;
        std::vector<uint8_t> pixels;   // RGBA, frames back to back; SVG: the document
        int width = 0, height = 0;     // natural size
        int textureWidth = 0, textureHeight = 0;
        bool svg = false;
        std::vector<int> delaysMs;     // animated GIF: one per frame
        std::string errorText;         // non-empty: show this placeholder instead
        uint32_t errorColor = 0;
    };
    // Fetched bytes waiting for a decoder thread
    struct DecodeJob {
        ImageRequest request;
        ImageFetch fetch;
    };

    /// Why an image that is cached is fetched all the same
    enum class Refetch { No, Refresh, Larger };
    void enqueue(LayoutBox* box, ImageRequest request, int priority, int tabId, bool background, bool mask,
                 float boxW, float boxH, Refetch refetch = Refetch::No);
    size_t destroyEvicted(std::vector<ImageTextureCache::Evicted> evicted);

    // Images that failed in this page load (loadEpoch_), by ImageRequest::key(): later requests get the
    // placeholder at once instead of fetching again on every relayout
    struct FailedImage {
        std::string text;
        uint32_t color = 0;
        uint64_t loadEpoch = 0;
    };
    std::unordered_map<std::string, FailedImage> failed_;   // guarded by cacheMutex_
    void rememberFailure(const ImageRequest& request, const std::string& text, uint32_t color);
    /// The placeholder for an image that failed in this page load, if it did
    bool findFailed(const ImageRequest& request, FailedImage& out);
    std::atomic<uint64_t> fetchCount_{0};
    bool findCached(const ImageRequest& request, int tabId, float boxW, float boxH, ImageCacheEntry& out, Refetch& refetch);
    bool waiterAlive(const Waiter& waiter);
    bool anyWaiterAlive(const std::string& key);
    void workerThread();
    void loadPending(const PendingImage& pending);
    void decode(const ImageRequest& request, const uint8_t* data, size_t size, const std::string& contentType);
    void finishRaw(RawImage raw);
    void finishError(const ImageRequest& request, const std::string& error, const char* text, uint32_t color);
    uint64_t tabGeneration(int tabId);
    uint64_t treeGeneration(int tabId);

    std::priority_queue<PendingImage> pendingQueue_;
    std::deque<DecodeJob> decodeQueue_;
    std::mutex pendingMutex_;
    std::condition_variable pendingReady_;
    uint64_t nextSequence_ = 0;   // guarded by pendingMutex_
    std::atomic<int> pendingCount_{0};
    std::atomic<void (*)()> resultNotifier_{nullptr};
    mutable bool animationPainted_ = false;   // main thread

    uint64_t replaced_ = 0;   // main thread: names the cache entries of replaced textures
    std::unordered_map<std::string, Waiting> waiting_;   // by ImageRequest::key()
    std::mutex waitingMutex_;

    std::vector<RawImage> rawImages_;
    std::mutex rawMutex_;

    std::atomic<uint64_t> generation_{0};
    std::unordered_map<int, uint64_t> tabGenerations_;
    std::unordered_map<int, uint64_t> treeGenerations_;
    std::mutex tabGenMutex_;

    std::vector<std::thread> workers_;
    std::atomic<bool> running_{false};

    Fetcher fetcher_;
    TextureCreator textureCreator_;
    TextureUpdater textureUpdater_;
    TextureDestroyer textureDestroyer_;

    std::atomic<uint64_t> loadEpoch_{0};

    ImageTextureCache cache_;
    mutable std::mutex cacheMutex_;

    // Animated GIFs by first-frame texture (main thread only)
    struct Animation {
        std::vector<uint32_t> frames;
        std::vector<int> endsMs;  // frame i shows until endsMs[i] into each loop
        int64_t startMs = 0;
    };
    std::unordered_map<uint32_t, Animation> animations_;
};

extern LazyImageLoader g_lazyImageLoader;

}  // namespace ZepraBrowser
