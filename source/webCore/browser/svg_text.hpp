// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file svg_text.hpp
 * @brief SVG text (SVG 2 §11) as glyph outlines: where each piece of a <text>
 *        and its <tspan>s stands, for painting (the rasterizer draws paths
 *        only) and for the text measurements scripts ask for.
 *
 * Done: x, y, dx and dy lists, text-anchor, dominant-baseline, letter- and
 * word-spacing, the font of each <tspan>, white space.
 * Not done: textPath, rotate, textLength, vertical and right-to-left text.
 */

#pragma once

#include "browser/svg_geometry.hpp"

#include <string>
#include <vector>

namespace Zepra::WebCore::SvgGeometry {

/// Characters of one element that are drawn in one go, from (x, y) on
struct TextRun {
    const DOMElement* element = nullptr;  ///< the <text>, <tspan> or <a> they are in
    double x = 0, y = 0;                  ///< of the pen, on the baseline, in the <text>'s user units
    std::string path;                     ///< the glyphs, relative to (x, y); "" for spaces
    double width = 0, ascent = 0, descent = 0;
    size_t characters = 0;
};

/// The runs of a <text>; `viewport` is what percentages are of
std::vector<TextRun> layoutText(const DOMElement* text, const StyleLookup& styles, const Box& viewport);

/// The <text> an element is in (itself when it is one); null outside of any
const DOMElement* textRoot(const DOMElement* element);

/// The box, the advance and the number of characters of a <text> or of an
/// element in one; false when it has none
bool textExtent(const DOMElement* element, const StyleLookup& styles, const Box& viewport, Box& box, double& advance,
                size_t& characters);

}  // namespace Zepra::WebCore::SvgGeometry
