// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file border_raster.h
 * @brief Borders (CSS Backgrounds 3 §4, §5) that rectangles alone cannot
 *        draw: sides of their own colour, width and style, meeting at a
 *        mitre, around corners that may be ellipses.
 *
 * A border is what lies between the rounded border box and the rounded
 * padding box. Each point belongs to the side it is nearest to in units of
 * that side's width, which puts the seam between two sides on the line from
 * the outer to the inner corner. Drawn on the CPU into RGBA tiles, which
 * the caller keeps as textures.
 */

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ZepraBrowser {

/// The sides in CSS order: top, right, bottom, left. The corners too:
/// top-left, top-right, bottom-right, bottom-left. Styles are the values of
/// Zepra::WebCore::BorderStyle.
struct BorderSpec {
    enum Style { Solid = 2, Dashed = 3, Dotted = 4, Double = 5, Groove = 6, Ridge = 7, Inset = 8, Outset = 9 };
    float width = 0, height = 0;  ///< the border box
    float widths[4] = {0, 0, 0, 0};
    int styles[4] = {Solid, Solid, Solid, Solid};
    uint32_t colors[4] = {0, 0, 0, 0};
    uint8_t alphas[4] = {255, 255, 255, 255};
    float radiusX[4] = {0, 0, 0, 0}, radiusY[4] = {0, 0, 0, 0};  ///< used radii (fitted to the box)

    bool rounded() const;
};

/// One straight piece of a side: a rectangle of one colour, relative to the
/// border box
struct BorderBand {
    float x = 0, y = 0, width = 0, height = 0;
    uint32_t color = 0;
    uint8_t alpha = 255;
};

/// The bands `side` is made of (one for solid; two for double, groove and
/// ridge) between `from` and `to` along it, as if its ends were cut
/// straight. None for a dashed or dotted side.
void borderBands(const BorderSpec& spec, int side, float from, float to, std::vector<BorderBand>& out);

/// Draws the part of the border in the rectangle (x, y, width, height), in
/// border-box coordinates, a pixel to a CSS px (straight alpha). False when
/// nothing of it is there.
bool rasterizeBorder(const BorderSpec& spec, int x, int y, int width, int height, float opacity,
                     std::vector<uint8_t>& rgba);

/// A cache key for a tile: the same key draws the same pixels
std::string borderKey(const BorderSpec& spec, int x, int y, int width, int height, float opacity);

/// The colour the dark (top and left of inset) and light sides of a 3D
/// border style take, as browsers derive them from the border colour
uint32_t borderShade(uint32_t color, bool dark);

/// How long a dash is and the gap after it, so that a whole number of them
/// fills `length` (`closed`: the line ends where it starts). `dash` and
/// `gap` hold the wanted lengths and receive the ones to use.
void fitDashes(float length, bool closed, float dash, float& gap);
/// The wanted dash and gap of a dashed line of that thickness
void dashLengths(float thickness, float& dash, float& gap);

/// How much of a pixel at (x, y) lies in the rounded rectangle (0, 0,
/// width, height): 0 to 1, straight edges soft too. `scale`: pixels in a unit.
float roundedRectCoverage(float x, float y, float width, float height, const float radiusX[4], const float radiusY[4],
                          float scale = 1);

} // namespace ZepraBrowser
