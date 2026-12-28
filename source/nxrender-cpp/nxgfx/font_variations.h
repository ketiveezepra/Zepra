// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file font_variations.h
 * @brief Values for the axes of a variable font (OpenType fvar). They are set
 *        with font_variations_freetype.h.
 */

#pragma once

#include <cstdint>
#include <vector>

namespace NXRender {

/// The tag of an axis from its four letters ("wght")
constexpr uint32_t fontAxisTag(const char* letters) {
    return (static_cast<uint32_t>(static_cast<unsigned char>(letters[0])) << 24) |
           (static_cast<uint32_t>(static_cast<unsigned char>(letters[1])) << 16) |
           (static_cast<uint32_t>(static_cast<unsigned char>(letters[2])) << 8) |
           static_cast<uint32_t>(static_cast<unsigned char>(letters[3]));
}

/// A value for an axis; one the font does not have is passed over
struct FontVariation {
    uint32_t tag = 0;
    float value = 0;
    bool operator==(const FontVariation& o) const { return tag == o.tag && value == o.value; }
};
using FontVariations = std::vector<FontVariation>;

/// What setFontVariations() found in the face
struct FontAxisInfo {
    bool variable = false;   ///< it has axes, and they are set
    bool weight = false;     ///< one of them is wght
    float weightMax = 0;     ///< its largest value
};

} // namespace NXRender
