// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#pragma once

/**
 * @file webgl_pixels.hpp
 * @brief Pixel data between page memory and WebGL
 *
 * Everything a page uploads is copied here into tightly packed rows, with its
 * unpack parameters (alignment, row length, skips, flip, premultiply) applied,
 * and readPixels goes the other way. The sizes and offsets come from the page:
 * they are added up without overflow and compared with the memory the page
 * gave before anything is touched.
 */

#include "builtins/typed_array.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace Zepra::WebCore {

/// The UNPACK_* or PACK_* parameters
struct WebGLPixelStore {
    uint32_t alignment = 4;
    uint32_t rowLength = 0, imageHeight = 0;  // 0: as wide and high as the image
    uint32_t skipPixels = 0, skipRows = 0, skipImages = 0;
};

/// Where the rows of an image lie in page memory
struct WebGLPixelLayout {
    bool valid = false;       // false: the skips and the row length don't fit the image
    uint64_t rowBytes = 0;    // of the image itself
    uint64_t rowStride = 0, imageStride = 0;
    uint64_t start = 0;       // first byte of the image
    uint64_t required = 0;    // bytes the memory must have; the largest value when that overflows
};

inline uint64_t webglMultiply(uint64_t a, uint64_t b) { return b && a > UINT64_MAX / b ? UINT64_MAX : a * b; }
inline uint64_t webglAdd(uint64_t a, uint64_t b) { return a > UINT64_MAX - b ? UINT64_MAX : a + b; }

inline WebGLPixelLayout webglPixelLayout(const WebGLPixelStore& store, uint32_t width, uint32_t height, uint32_t depth,
                                         size_t bytesPerPixel) {
    WebGLPixelLayout l;
    const uint64_t row = store.rowLength ? store.rowLength : width;
    const uint64_t rows = store.imageHeight ? store.imageHeight : height;
    // The skipped pixels and rows must not run into the next row or image
    if (row < uint64_t(store.skipPixels) + width) return l;
    if (store.imageHeight && rows < uint64_t(store.skipRows) + height) return l;
    l.valid = true;
    l.rowBytes = webglMultiply(width, bytesPerPixel);
    const uint64_t align = store.alignment ? store.alignment : 1;
    const uint64_t bytes = webglMultiply(row, bytesPerPixel);
    l.rowStride = webglMultiply(webglAdd(bytes, align - 1) / align, align);
    l.imageStride = webglMultiply(l.rowStride, rows);
    l.start = webglAdd(webglAdd(webglMultiply(store.skipImages, l.imageStride), webglMultiply(store.skipRows, l.rowStride)),
                       webglMultiply(store.skipPixels, bytesPerPixel));
    if (width == 0 || height == 0 || depth == 0) return l;  // reads nothing
    l.required = webglAdd(webglAdd(webglAdd(l.start, webglMultiply(depth - 1, l.imageStride)),
                                   webglMultiply(height - 1, l.rowStride)), l.rowBytes);
    return l;
}

/// The image in page memory as tightly packed rows. The caller compared layout.required with the memory's size.
inline std::vector<uint8_t> webglUnpack(const uint8_t* memory, const WebGLPixelLayout& layout, uint32_t height, uint32_t depth) {
    std::vector<uint8_t> out(static_cast<size_t>(layout.required ? layout.rowBytes * height * depth : 0));
    uint8_t* to = out.data();
    if (out.empty()) return out;
    for (uint32_t z = 0; z < depth; ++z) {
        for (uint32_t y = 0; y < height; ++y, to += layout.rowBytes) {
            std::memcpy(to, memory + layout.start + z * layout.imageStride + y * layout.rowStride,
                        static_cast<size_t>(layout.rowBytes));
        }
    }
    return out;
}

/// UNPACK_FLIP_Y_WEBGL: the last row first
inline void webglFlipRows(std::vector<uint8_t>& pixels, size_t rowBytes, uint32_t height) {
    if (pixels.size() < rowBytes * height) return;
    for (uint32_t y = 0; y < height / 2; ++y) {
        std::swap_ranges(pixels.begin() + y * rowBytes, pixels.begin() + (y + 1) * rowBytes,
                         pixels.begin() + (height - 1 - y) * rowBytes);
    }
}

inline uint8_t webglMultiply8(uint32_t value, uint32_t alpha) { return static_cast<uint8_t>((value * alpha + 127) / 255); }

/// UNPACK_PREMULTIPLY_ALPHA_WEBGL for data the page gave itself (formats with alpha, bytes and floats)
inline void webglPremultiply(std::vector<uint8_t>& pixels, uint32_t format, uint32_t type) {
    const bool rgba = format == 0x1908 || format == 0x8C42, pair = format == 0x190A;  // RGBA, SRGB_ALPHA; LUMINANCE_ALPHA
    if (!rgba && !pair) return;
    const size_t channels = rgba ? 4 : 2;
    if (type == 0x1401) {
        for (size_t i = 0; i + channels <= pixels.size(); i += channels) {
            const uint32_t alpha = pixels[i + channels - 1];
            for (size_t c = 0; c + 1 < channels; ++c) pixels[i + c] = webglMultiply8(pixels[i + c], alpha);
        }
    } else if (type == 0x1406) {
        for (size_t i = 0; i + channels * 4 <= pixels.size(); i += channels * 4) {
            float v[4];
            std::memcpy(v, pixels.data() + i, channels * 4);
            for (size_t c = 0; c + 1 < channels; ++c) v[c] *= v[channels - 1];
            std::memcpy(pixels.data() + i, v, channels * 4);
        }
    }
}

/// An image, canvas or ImageData (RGBA bytes, straight alpha) as texture data of a
/// format/type pair, tightly packed. False for a pair images can't be uploaded as.
inline bool webglConvertImage(const uint8_t* rgba, size_t pixelCount, uint32_t format, uint32_t type, bool premultiply,
                              std::vector<uint8_t>& out) {
    size_t channels = 0;
    switch (format) {
        case 0x1908: case 0x8C42: channels = 4; break;               // RGBA, SRGB_ALPHA_EXT
        case 0x1907: case 0x8C40: channels = 3; break;               // RGB, SRGB_EXT
        case 0x190A: case 0x8227: channels = 2; break;               // LUMINANCE_ALPHA, RG
        case 0x1909: case 0x1906: case 0x1903: channels = 1; break;  // LUMINANCE, ALPHA, RED
        default: return false;
    }
    const bool bytes = type == 0x1401, floats = type == 0x1406, half = type == 0x140B || type == 0x8D61;
    const bool packed = (type == 0x8363 && channels == 3) || ((type == 0x8033 || type == 0x8034) && channels == 4);
    if (!bytes && !floats && !half && !packed) return false;
    uint16_t halves[256];
    if (half) {
        for (int i = 0; i < 256; ++i) halves[i] = Builtins::doubleToFloat16Bits(i / 255.0);
    }
    const size_t size = packed ? 2 : channels * (bytes ? 1 : floats ? 4 : 2);
    out.resize(pixelCount * size);
    uint8_t* to = out.data();
    for (size_t i = 0; i < pixelCount; ++i, to += size) {
        const uint8_t* p = rgba + i * 4;
        uint8_t c[4] = {p[0], p[1], p[2], p[3]};
        if (premultiply) {
            for (int k = 0; k < 3; ++k) c[k] = webglMultiply8(c[k], c[3]);
        }
        if (packed) {
            uint16_t v = 0;
            if (type == 0x8363) v = static_cast<uint16_t>((c[0] >> 3) << 11 | (c[1] >> 2) << 5 | c[2] >> 3);
            else if (type == 0x8033) v = static_cast<uint16_t>((c[0] >> 4) << 12 | (c[1] >> 4) << 8 | (c[2] >> 4) << 4 | c[3] >> 4);
            else v = static_cast<uint16_t>((c[0] >> 3) << 11 | (c[1] >> 3) << 6 | (c[2] >> 3) << 1 | c[3] >> 7);
            std::memcpy(to, &v, 2);
            continue;
        }
        // LUMINANCE and RED take the red channel, ALPHA and the second one of LUMINANCE_ALPHA the alpha
        uint8_t v[4] = {c[0], c[1], c[2], c[3]};
        if (format == 0x190A) v[1] = c[3];
        if (format == 0x1906) v[0] = c[3];
        for (size_t k = 0; k < channels; ++k) {
            if (bytes) {
                to[k] = v[k];
            } else if (floats) {
                const float f = v[k] / 255.0f;
                std::memcpy(to + k * 4, &f, 4);
            } else {
                std::memcpy(to + k * 2, &halves[v[k]], 2);
            }
        }
    }
    return true;
}

} // namespace Zepra::WebCore
