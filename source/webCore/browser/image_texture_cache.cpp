// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file image_texture_cache.cpp
 * @brief Decoded page images with a GPU memory budget (see image_texture_cache.h)
 */

#include "image_texture_cache.h"

#include <cmath>

namespace ZepraBrowser {

namespace {
void addOwner(ImageCacheEntry& entry, int tabId) {
    if (tabId < 0) return;
    if (std::find(entry.owners.begin(), entry.owners.end(), tabId) == entry.owners.end()) entry.owners.push_back(tabId);
    entry.orphaned = false;
}
}  // namespace

ImageCacheEntry* ImageTextureCache::use(const std::string& url, int tabId) {
    auto it = entries_.find(url);
    if (it == entries_.end()) return nullptr;
    it->second.lastUse = ++clock_;
    addOwner(it->second, tabId);
    return &it->second;
}

ImageCacheEntry* ImageTextureCache::peek(const std::string& url) {
    auto it = entries_.find(url);
    return it == entries_.end() ? nullptr : &it->second;
}

std::vector<uint32_t> ImageTextureCache::put(const std::string& url, ImageCacheEntry entry, int tabId) {
    std::vector<uint32_t> dropped;
    if (entry.textures.empty() && entry.textureId) entry.textures.push_back(entry.textureId);
    auto it = entries_.find(url);
    if (it != entries_.end()) {
        for (uint32_t texture : it->second.textures) {
            if (std::find(entry.textures.begin(), entry.textures.end(), texture) == entry.textures.end())
                dropped.push_back(texture);
        }
        entry.owners = std::move(it->second.owners);
        bytes_ -= it->second.bytes;
        entries_.erase(it);
    }
    entry.lastUse = ++clock_;
    entry.orphaned = false;
    addOwner(entry, tabId);
    bytes_ += entry.bytes;
    entries_.emplace(url, std::move(entry));
    return dropped;
}

void ImageTextureCache::nobodyWaits(const std::string& url) {
    auto it = entries_.find(url);
    if (it != entries_.end() && it->second.owners.empty()) it->second.orphaned = true;
}

void ImageTextureCache::releaseTab(int tabId) {
    for (auto& [url, entry] : entries_) {
        auto owner = std::find(entry.owners.begin(), entry.owners.end(), tabId);
        if (owner == entry.owners.end()) continue;
        entry.owners.erase(owner);
        if (entry.owners.empty()) entry.orphaned = true;
    }
}

std::vector<ImageTextureCache::Evicted> ImageTextureCache::evict(const std::function<bool(uint32_t)>& isLive,
                                                                 bool dropOrphans, bool toBudget) {
    std::vector<Evicted> out;
    auto live = [&](const ImageCacheEntry& entry) { return entry.textureId && isLive && isLive(entry.textureId); };
    auto remove = [&](std::unordered_map<std::string, ImageCacheEntry>::iterator it) {
        Evicted evicted;
        evicted.url = it->first;
        evicted.textureId = it->second.textureId;
        evicted.textures = std::move(it->second.textures);
        evicted.animated = it->second.animated;
        bytes_ -= it->second.bytes;
        out.push_back(std::move(evicted));
        return entries_.erase(it);
    };
    if (dropOrphans) {
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (it->second.orphaned && !live(it->second)) it = remove(it);
            else ++it;
        }
    }
    if (!toBudget || bytes_ <= budget_) return out;
    std::vector<std::pair<uint64_t, std::string>> order;
    order.reserve(entries_.size());
    for (const auto& [url, entry] : entries_) {
        if (!live(entry)) order.emplace_back(entry.lastUse, url);
    }
    std::sort(order.begin(), order.end());
    for (const auto& candidate : order) {
        if (bytes_ <= budget_) break;
        auto it = entries_.find(candidate.second);
        if (it != entries_.end()) remove(it);
    }
    return out;
}

bool downscaleTarget(int natW, int natH, float boxW, float boxH, int& outW, int& outH) {
    outW = natW;
    outH = natH;
    if (natW <= 0 || natH <= 0) return false;
    constexpr float kHeadroom = 2.0f;
    float scale = 0;
    if (boxW > 0) scale = std::max(scale, kHeadroom * boxW / (float)natW);
    if (boxH > 0) scale = std::max(scale, kHeadroom * boxH / (float)natH);
    if (scale <= 0 || scale >= 1.0f) return false;
    outW = std::max(1, (int)std::lround(natW * scale));
    outH = std::max(1, (int)std::lround(natH * scale));
    return outW < natW && outH < natH;
}

void downscaleRgba(const uint8_t* src, int sw, int sh, int dw, int dh, std::vector<uint8_t>& out) {
    out.assign((size_t)dw * dh * 4, 0);
    if (!src || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    // Per destination column, the source columns it covers
    std::vector<int> x0(dw), x1(dw);
    for (int dx = 0; dx < dw; dx++) {
        x0[dx] = (int)((int64_t)dx * sw / dw);
        x1[dx] = std::max(x0[dx] + 1, (int)((int64_t)(dx + 1) * sw / dw));
    }
    std::vector<uint64_t> acc((size_t)dw * 4);
    std::vector<uint32_t> count(dw);
    for (int dy = 0; dy < dh; dy++) {
        const int y0 = (int)((int64_t)dy * sh / dh);
        const int y1 = std::max(y0 + 1, (int)((int64_t)(dy + 1) * sh / dh));
        std::fill(acc.begin(), acc.end(), 0);
        std::fill(count.begin(), count.end(), 0);
        for (int sy = y0; sy < y1; sy++) {
            const uint8_t* row = src + (size_t)sy * sw * 4;
            for (int dx = 0; dx < dw; dx++) {
                uint64_t* a = &acc[(size_t)dx * 4];
                for (int sx = x0[dx]; sx < x1[dx]; sx++) {
                    const uint8_t* p = row + (size_t)sx * 4;
                    const uint32_t alpha = p[3];
                    a[0] += (uint64_t)p[0] * alpha;
                    a[1] += (uint64_t)p[1] * alpha;
                    a[2] += (uint64_t)p[2] * alpha;
                    a[3] += alpha;
                }
                count[dx] += (uint32_t)(x1[dx] - x0[dx]);
            }
        }
        uint8_t* outRow = out.data() + (size_t)dy * dw * 4;
        for (int dx = 0; dx < dw; dx++) {
            const uint64_t* a = &acc[(size_t)dx * 4];
            uint8_t* p = outRow + (size_t)dx * 4;
            if (a[3] == 0 || count[dx] == 0) continue;   // fully transparent
            p[0] = (uint8_t)((a[0] + a[3] / 2) / a[3]);
            p[1] = (uint8_t)((a[1] + a[3] / 2) / a[3]);
            p[2] = (uint8_t)((a[2] + a[3] / 2) / a[3]);
            p[3] = (uint8_t)((a[3] + count[dx] / 2) / count[dx]);
        }
    }
}

}  // namespace ZepraBrowser
