// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// A CPU pixel buffer handed from the software renderer to a platform that
// presents it (NeolyxOS window buffer, headless PPM writer, X11 XPutImage).
//
// Pixels are 32-bit words 0x00RRGGBB in native (little-endian) order, which
// is NeolyxOS's XRGB8888 and X11's 24-bit TrueColor layout: in memory the
// bytes are B, G, R, X. The X byte is 0.

#pragma once

#include <cstdint>
#include <vector>

namespace NXRender::Soft {

struct IntRect {
    int x = 0, y = 0, w = 0, h = 0;
    bool empty() const { return w <= 0 || h <= 0; }
    IntRect intersect(const IntRect& o) const {
        int x0 = x > o.x ? x : o.x, y0 = y > o.y ? y : o.y;
        int x1 = (x + w) < (o.x + o.w) ? (x + w) : (o.x + o.w);
        int y1 = (y + h) < (o.y + o.h) ? (y + h) : (o.y + o.h);
        return {x0, y0, x1 > x0 ? x1 - x0 : 0, y1 > y0 ? y1 - y0 : 0};
    }
    IntRect unite(const IntRect& o) const {
        if (empty()) return o;
        if (o.empty()) return *this;
        int x0 = x < o.x ? x : o.x, y0 = y < o.y ? y : o.y;
        int x1 = (x + w) > (o.x + o.w) ? (x + w) : (o.x + o.w);
        int y1 = (y + h) > (o.y + o.h) ? (y + h) : (o.y + o.h);
        return {x0, y0, x1 - x0, y1 - y0};
    }
    long long area() const { return empty() ? 0 : static_cast<long long>(w) * h; }
};

struct Framebuffer {
    const uint32_t* pixels = nullptr;  // row r starts at pixels + r * (strideBytes / 4)
    int width = 0;
    int height = 0;
    int strideBytes = 0;

    uint32_t at(int x, int y) const { return pixels[static_cast<size_t>(y) * (strideBytes / 4) + x]; }
};

inline uint8_t redOf(uint32_t px) { return static_cast<uint8_t>(px >> 16); }
inline uint8_t greenOf(uint32_t px) { return static_cast<uint8_t>(px >> 8); }
inline uint8_t blueOf(uint32_t px) { return static_cast<uint8_t>(px); }

/// Merges damage rectangles until at most maxCount remain, joining the pair
/// whose union adds the least area each time (NeolyxOS takes 16 per commit)
void mergeDamage(std::vector<IntRect>& rects, size_t maxCount);

/// Writes fb as a binary PPM (P6); false on I/O failure
bool writePpm(const Framebuffer& fb, const char* path);

} // namespace NXRender::Soft
