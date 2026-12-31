// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file utf8.hpp
 * @brief Whether bytes are UTF-8, for text that goes to and comes from the network
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace Zepra::WebCore {

/// Whether `text` is well-formed UTF-8 (no surrogates, no overlong forms)
inline bool isValidUtf8(const std::string& text) {
    const auto* p = reinterpret_cast<const uint8_t*>(text.data());
    const size_t n = text.size();
    size_t i = 0;
    while (i < n) {
        const uint8_t c = p[i];
        if (c < 0x80) {
            ++i;
            continue;
        }
        size_t extra = 0;
        uint8_t lowest = 0x80, highest = 0xBF;   // bounds of the first continuation byte
        if (c >= 0xC2 && c <= 0xDF) {
            extra = 1;
        } else if (c >= 0xE0 && c <= 0xEF) {
            extra = 2;
            if (c == 0xE0) lowest = 0xA0;         // no overlong forms
            if (c == 0xED) highest = 0x9F;        // no surrogates
        } else if (c >= 0xF0 && c <= 0xF4) {
            extra = 3;
            if (c == 0xF0) lowest = 0x90;
            if (c == 0xF4) highest = 0x8F;        // nothing above U+10FFFF
        } else {
            return false;
        }
        if (i + extra >= n) return false;
        if (p[i + 1] < lowest || p[i + 1] > highest) return false;
        for (size_t k = 2; k <= extra; ++k) {
            if (p[i + k] < 0x80 || p[i + k] > 0xBF) return false;
        }
        i += extra + 1;
    }
    return true;
}

} // namespace Zepra::WebCore
