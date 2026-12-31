// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file image_texture_cache.h
 * @brief Decoded page images by URL, with a GPU memory budget
 *
 * LazyImageLoader keeps every image it turned into a texture here, so a
 * relayout or another page of the site shows it without fetching it again.
 * The cache counts the texture bytes (width x height x 4 per frame) and,
 * over its budget (256 MB), gives back the least recently used entries that
 * no layout box shows any more; the loader destroys their textures. The
 * entries only one tab used go when that tab closes.
 *
 * Main thread only (the loader serialises access); no GPU calls here.
 */

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace ZepraBrowser {

struct ImageCacheEntry {
    uint32_t textureId = 0;          // the texture boxes hold (an animation's first frame); 0 for SVG
    std::vector<uint32_t> textures;  // every texture of the entry (all frames), destroyed with it
    int width = 0;                   // natural size, CSS px
    int height = 0;
    int textureWidth = 0;            // pixels in the texture: smaller when decoded downscaled
    int textureHeight = 0;
    std::string svgData;             // SVG images: the document (no texture)
    bool animated = false;           // a GIF with several frames
    bool noLargerCopy = false;       // a larger copy was asked for and none came: not asked for again
    uint64_t loadEpoch = 0;          // the page load that fetched it (see LazyImageLoader::newPageLoad)
    size_t bytes = 0;                // GPU bytes (or the SVG text's size)
    // Kept by the cache
    uint64_t lastUse = 0;
    std::vector<int> owners;         // tabs whose pages used it
    bool orphaned = false;           // its last owner closed
};

class ImageTextureCache {
public:
    static constexpr size_t kDefaultBudget = size_t(256) << 20;

    explicit ImageTextureCache(size_t budgetBytes = kDefaultBudget) : budget_(budgetBytes) {}

    /// The entry for `url`, or null; `tabId` >= 0 becomes one of its owners
    ImageCacheEntry* use(const std::string& url, int tabId);
    /// The entry for `url` without marking it used
    ImageCacheEntry* peek(const std::string& url);

    /// Stores `entry` for `url` (replacing what was there) and returns the
    /// textures of the old entry that the new one does not keep
    std::vector<uint32_t> put(const std::string& url, ImageCacheEntry entry, int tabId);

    /// The picture came when no box waited for it any more: unless a page asks
    /// for it after all, it goes with the orphaned ones
    void nobodyWaits(const std::string& url);

    /// `tabId` closed: it owns nothing any more; entries it alone used are orphaned
    void releaseTab(int tabId);

    struct Evicted {
        std::string url;
        uint32_t textureId = 0;
        std::vector<uint32_t> textures;
        bool animated = false;
    };
    /// Removes entries no live box shows (isLive(textureId) false): orphaned
    /// ones when `dropOrphans`, then the least recently used until the cache
    /// is within its budget (unless `toBudget` is false). SVG entries (no
    /// texture) are never live.
    std::vector<Evicted> evict(const std::function<bool(uint32_t)>& isLive, bool dropOrphans, bool toBudget = true);

    bool overBudget() const { return bytes_ > budget_; }
    size_t bytes() const { return bytes_; }
    size_t size() const { return entries_.size(); }
    size_t budget() const { return budget_; }
    void setBudget(size_t bytes) { budget_ = bytes; }

    /// GPU bytes of an image with these texture sizes and frames
    static size_t textureBytes(int width, int height, size_t frames = 1) {
        return (size_t)std::max(width, 0) * (size_t)std::max(height, 0) * 4 * std::max<size_t>(frames, 1);
    }

private:
    std::unordered_map<std::string, ImageCacheEntry> entries_;
    size_t bytes_ = 0;
    size_t budget_;
    uint64_t clock_ = 0;
};

/// The texture size to decode an image of natural size natW x natH to when
/// its box is at most boxW x boxH CSS px (0: not known). An image more than
/// twice the box is reduced to twice the box (headroom for zoom), keeping
/// its aspect ratio. Returns false when it stays at its natural size.
bool downscaleTarget(int natW, int natH, float boxW, float boxH, int& outW, int& outH);

/// Area-average reduction of RGBA pixels (alpha-weighted, so transparent
/// pixels do not darken edges). dw <= sw and dh <= sh.
void downscaleRgba(const uint8_t* src, int sw, int sh, int dw, int dh, std::vector<uint8_t>& out);

}  // namespace ZepraBrowser
