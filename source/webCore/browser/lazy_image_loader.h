// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file lazy_image_loader.h
 * @brief Deferred image loading for ZepraBrowser
 * 
 * Instead of blocking page render while loading all images,
 * this queues images for background loading and updates
 * LayoutBoxes when images are ready.
 */

#pragma once

#include <string>
#include <vector>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <unordered_set>

namespace ZepraBrowser {

// Forward declaration
struct LayoutBox;

/**
 * @brief Entry for a pending image load
 */
struct PendingImage {
    LayoutBox* box;           // Target box to update
    std::string url;          // Image URL
    int priority;             // Higher = load first (viewport images get higher priority)
    int tabId;                // Tab that requested this image
    std::string pageUrl;      // Page that requested it (which cookies go with it)
    uint64_t generation = 0;  // Loader generation when queued (see cancelAll)
    uint64_t tabGeneration = 0;  // The tab's generation when queued (see cancelTab)
    bool background = false;  // background-image: fills box->bg*, no placeholder
    bool mask = false;        // mask-image: fills box->mask* (SVG only)
    uint64_t sequence = 0;    // queue order: equal priorities load first come, first served
    
    bool operator<(const PendingImage& other) const {
        // Lower priority = later in queue; then later-queued = later
        if (priority != other.priority) return priority < other.priority;
        return sequence > other.sequence;
    }
};

/**
 * @brief Result of loading an image
 */
struct ImageResult {
    LayoutBox* box;
    uint32_t textureId;
    int width;
    int height;
    bool success;
    std::string error;
};

/**
 * @brief Lazy image loader with priority queue and viewport awareness
 * 
 * Images are loaded in background threads and results are polled
 * during the render loop to update LayoutBoxes.
 */
class LazyImageLoader {
public:
    LazyImageLoader();
    ~LazyImageLoader();
    
    /**
     * @brief Queue an image for loading
     * @param box Target LayoutBox to update when loaded
     * @param url Image URL
     * @param priority Higher = load first
     * @param tabId Tab ID for cancellation
     * @param pageUrl The page showing the image: another site's image gets no SameSite cookies
     */
    void queueImage(LayoutBox* box, const std::string& url, int priority = 0, int tabId = -1,
                    const std::string& pageUrl = {});

    /**
     * @brief Queue a CSS background-image for a box (bgTextureId / bgSvgData);
     * no placeholder text, and a failed load leaves the box as it is
     */
    void queueBackground(LayoutBox* box, const std::string& url, int tabId = -1, const std::string& pageUrl = {});
    /// mask-image: url(...) for a box (maskSvgData; raster masks are not used)
    void queueMask(LayoutBox* box, const std::string& url, int tabId = -1, const std::string& pageUrl = {});
    
    /**
     * @brief Queue image with viewport priority
     * @param box Target box
     * @param url Image URL
     * @param inViewport True if image is currently visible
     * @param tabId Tab ID
     */
    void queueImageWithViewport(LayoutBox* box, const std::string& url, 
                                 bool inViewport, int tabId = -1, const std::string& pageUrl = {});
    
    /**
     * @brief Cancel all pending images for a tab (e.g., on navigation)
     */
    void cancelTab(int tabId);
    
    /**
     * @brief The tab's page is gone (closed, unloaded, or replaced by another):
     * it no longer uses the images it asked for. They stay cached until
     * dropUnused(), so the tab's next page can still take them over.
     */
    void releaseTab(int tabId);

    /// Destroys the cached images no open page asked for. Returns how many.
    size_t dropUnused();

    /**
     * @brief Cancel all pending images
     */
    void cancelAll();

    /**
     * @brief A new page load starts. While DevTools' "Disable cache" is on
     * (cacheDisabled()), images cached by an earlier load are fetched again
     * the first time this load asks for them (the cached one shows meanwhile).
     */
    void newPageLoad() { ++loadEpoch_; }

    /// Fetches started so far (http(s) and file:// URLs; data: URLs are decoded
    /// in place and not counted). A URL already being fetched is not fetched
    /// again: its later requests wait for that fetch.
    uint64_t fetchCount() const { return fetchCount_.load(); }
    
    /**
     * @brief Get completed images (call from main/render thread)
     * @param results Output vector for completed images
     * @param maxResults Maximum results to return (0 = all)
     * @return How many layout boxes took an image (or an error placeholder):
     *         their sizes may have changed, so the page needs a layout pass
     */
    int pollCompleted(std::vector<ImageResult>& results, int maxResults = 10);

    /**
     * @brief Called on a worker thread whenever an image is ready for the main
     * thread (the browser wakes its main loop with it)
     */
    void setResultNotifier(void (*notify)()) { resultNotifier_ = notify; }

    /**
     * @brief Whether currentFrame() was asked for an animated image since the
     * last call (one was painted, so its next frame needs a repaint); resets
     */
    bool takeAnimationPainted() { bool painted = animationPainted_; animationPainted_ = false; return painted; }
    
    /**
     * @brief Check if there are pending images
     */
    bool hasPending() const { return pendingCount_ > 0; }
    
    /**
     * @brief Get count of pending images
     */
    int pendingCount() const { return pendingCount_; }
    
    /**
     * @brief Start background loading threads
     */
    void start(int numThreads = 2);
    
    /**
     * @brief Stop background loading
     */
    void stop();
    
    /**
     * @brief Set callback for GPU texture creation (must be called from main thread)
     */
    using TextureCreator = std::function<uint32_t(int width, int height, const uint8_t* pixels)>;
    void setTextureCreator(TextureCreator creator) { textureCreator_ = creator; }

    /**
     * @brief Set callback that replaces a texture's pixels (and size) in place; an
     * image fetched again then reuses its texture, so boxes that show it follow
     */
    using TextureUpdater = std::function<void(uint32_t textureId, int width, int height, const uint8_t* pixels)>;
    void setTextureUpdater(TextureUpdater updater) { textureUpdater_ = updater; }

    /// Set callback that frees a texture (dropUnused; main thread)
    using TextureDestroyer = std::function<void(uint32_t textureId)>;
    void setTextureDestroyer(TextureDestroyer destroyer) { textureDestroyer_ = destroyer; }

    /**
     * @brief The texture to draw now for an image texture (main thread). For an
     * animated GIF, textureId is its first frame and the result follows the
     * frame delays, looping; any other texture comes back unchanged.
     */
    uint32_t currentFrame(uint32_t textureId) const;
    
private:
    void workerThread();
    ImageResult loadImage(const PendingImage& pending);
    
    // Thread-safe queues
    std::priority_queue<PendingImage> pendingQueue_;
    std::mutex pendingMutex_;
    std::condition_variable pendingReady_;   // a queue push wakes a worker
    std::atomic<void (*)()> resultNotifier_{nullptr};
    mutable bool animationPainted_ = false;   // main thread (see takeAnimationPainted)
    uint64_t nextSequence_ = 0;  // guarded by pendingMutex_
    
    std::vector<ImageResult> completedQueue_;
    std::mutex completedMutex_;
    
    // Raw image data waiting for texture creation (main thread only)
    struct RawImage {
        LayoutBox* box;
        std::vector<uint8_t> pixels;
        int width;
        int height;
        uint64_t generation = 0;
        int tabId = -1;
        uint64_t tabGeneration = 0;
        std::string url;           // key for textureCache_
        std::vector<int> delaysMs; // animated GIF: one per frame; pixels holds the frames back to back
        bool background = false;   // see PendingImage::background
        bool mask = false;         // see PendingImage::mask
        std::string errorText;     // non-empty: show this placeholder instead
        uint32_t errorColor = 0;
    };
    std::vector<RawImage> rawImages_;
    std::mutex rawMutex_;

    // Bumped by cancelAll(): results queued under an older generation refer
    // to layout boxes that may have been destroyed, and are dropped.
    std::atomic<uint64_t> generation_{0};

    // Per-tab generations, bumped by cancelTab() the same way
    std::unordered_map<int, uint64_t> tabGenerations_;
    std::mutex tabGenMutex_;
    uint64_t tabGeneration(int tabId);

    // Hands a failure placeholder to the main thread (workers never touch boxes)
    void queueError(const PendingImage& pending, const char* text, uint32_t color);

    // One fetch per URL at a time. A request for a URL in flight waits in
    // waiting_; when the fetch ends its waiters move to settled_ and the main
    // thread gives them the cached image (or the failure) in pollCompleted.
    std::unordered_set<std::string> inFlight_;
    std::unordered_map<std::string, std::vector<PendingImage>> waiting_;
    std::vector<PendingImage> settled_;
    // URLs fetched in a page load (loadEpoch_): a request that reaches a worker
    // after the fetch ended, before its image is cached, waits for that image
    std::unordered_map<std::string, uint64_t> fetched_;
    std::mutex flightMutex_;
    std::atomic<uint64_t> fetchCount_{0};

    // URLs that failed in this page load (loadEpoch_): later requests get the
    // placeholder at once instead of fetching again on every relayout
    struct FailedImage {
        std::string text;
        uint32_t color = 0;
        uint64_t loadEpoch = 0;
    };
    std::unordered_map<std::string, FailedImage> failed_;   // guarded by cacheMutex_
    void rememberFailure(const std::string& url, const std::string& text, uint32_t color);
    /// The placeholder for a URL that failed in this page load, if it did
    bool findFailed(const std::string& url, FailedImage& out);
    /// The box `pending` was queued for still exists (see cancelAll, cancelTab)
    bool boxAlive(const PendingImage& pending);
    /// Puts a finished image (or its failure) on a box queued for it
    static void showFailure(LayoutBox* box, bool background, bool mask, const std::string& text, uint32_t color);
    
    // Worker threads
    std::vector<std::thread> workers_;
    std::atomic<bool> running_{false};
    std::atomic<int> pendingCount_{0};
    
    // Texture creator and updater (main thread callbacks)
    TextureCreator textureCreator_;
    TextureUpdater textureUpdater_;
    TextureDestroyer textureDestroyer_;

    // Bumped by newPageLoad()
    std::atomic<uint64_t> loadEpoch_{0};
    
    // URL cache to avoid duplicate loads, filled when an image arrives (also when
    // its box was replaced by a relayout in the meantime, so the next layout hits it)
    struct CachedTexture {
        uint32_t textureId = 0;
        int width = 0;
        int height = 0;
        std::string svgData;       // SVG images: the document (textureId stays 0)
        bool animated = false;     // a GIF with frames in animations_
        uint64_t loadEpoch = 0;    // the page load that fetched (or refetched) it
    };
    /// The cached image for `url`, if any; `refetch` is set (once per page load)
    /// when "Disable cache" wants it fetched again
    bool findCached(const std::string& url, CachedTexture& out, bool& refetch);
    std::unordered_map<std::string, CachedTexture> textureCache_;
    std::mutex cacheMutex_;

    // Who asked for an image: the tab and which of its pages (pageOf_, bumped
    // by releaseTab). Main thread only, like the queue functions that fill it.
    void noteUse(const std::string& url, int tabId);
    std::unordered_map<std::string, std::unordered_map<int, uint64_t>> usedBy_;
    std::unordered_map<int, uint64_t> pageOf_;

    // Animated GIFs by first-frame texture (main thread only)
    struct Animation {
        std::vector<uint32_t> frames;
        std::vector<int> endsMs;  // frame i shows until endsMs[i] into each loop
        int64_t startMs = 0;
    };
    std::unordered_map<uint32_t, Animation> animations_;
};

// Global instance
extern LazyImageLoader g_lazyImageLoader;

} // namespace ZepraBrowser
