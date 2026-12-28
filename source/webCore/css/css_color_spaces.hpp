// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file css_color_spaces.hpp
 * @brief The colour forms of CSS Color 5 and the ones of CSS Color 4 that
 *        need more than 8-bit sRGB to compute: color-mix() in every
 *        interpolation space, the relative colour syntax ("rgb(from red r g b
 *        / 50%)"), math functions in a colour function's channels, and the
 *        wide-gamut RGB spaces of color().
 */

#pragma once

#include <string>

namespace Zepra::WebCore {

struct CSSColor;

enum class ColorLevel5 {
    NotThisForm,  ///< some other colour syntax: the caller's own parser reads it
    Invalid,      ///< one of these forms, written wrongly
    Ok,
};

/**
 * Reads `text` (lower case, trimmed) when it is color-mix(), a colour
 * function with a "from <color>" origin, a colour function with a math
 * function or a nested colour among its arguments, or color() in a98-rgb,
 * prophoto-rgb or rec2020. Colours are computed in floating point in the
 * space the function names (CSS Color 4 §10 to §12, CSS Color 5 §3 and §4)
 * and only the result is clipped to 8-bit sRGB.
 *
 * currentcolor has no value here and reads as black: the style resolver
 * replaces it by the element's colour before the value is parsed.
 */
ColorLevel5 parseColorLevel5(const std::string& text, CSSColor& out);

}  // namespace Zepra::WebCore
