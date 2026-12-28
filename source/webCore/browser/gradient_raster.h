// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file gradient_raster.h
 * @brief CSS gradient backgrounds drawn on the CPU into an RGBA bitmap.
 *
 * Covers linear-, radial- and conic-gradient() and their repeating-
 * forms (CSS Images 3 §3, CSS Images 4 §3.3 for conic), with colour stops,
 * double-position stops and transition hints, interpolated premultiplied in
 * sRGB or in the colour space the gradient names ("in oklab", "in oklch
 * longer hue"; Oklab when a stop is written as oklch(), lab() ...). Several
 * layers are composited bottom to top over the background colour with their
 * own background-size, -position, -repeat, -origin and -clip (CSS
 * Backgrounds 3 §3), and the result is clipped to the border box's corners.
 */

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ZepraBrowser {

/// What a box's gradient background needs to be drawn
struct GradientBackground {
    std::string image;     ///< background-image: one or more comma-separated layers
    std::string size;      ///< background-size (comma list, "" = auto)
    std::string position;  ///< background-position (comma list, "" = 0% 0%)
    std::string repeat;    ///< background-repeat (comma list, "" = repeat)
    float width = 0, height = 0;  ///< border box, CSS px
    float borderTop = 0, borderRight = 0, borderBottom = 0, borderLeft = 0;
    float radius = 0;      ///< uniform border radius
    /// The four corner radii (top-left, top-right, bottom-right,
    /// bottom-left) when they differ: used instead of `radius` when
    /// radii[0] >= 0
    float radii[4] = {-1, -1, -1, -1};
    /// The vertical radii of the same corners when they are ellipses:
    /// radii[] are then the horizontal ones. Used when radiiY[0] >= 0
    float radiiY[4] = {-1, -1, -1, -1};
    /// A uniform border-radius in percent (0: none), used instead of both: the
    /// corners are ellipses, so many percent of the width and of the height
    float radiusPercent = 0;
    float fontSize = 16;   ///< what em lengths of size and position are taken against
    float opacity = 1;     ///< multiplies the alpha of everything drawn (the box's opacity)
    /// background-color, painted under the layers inside the last layer's
    /// background-clip box (straight alpha); not painted when colorA is 0
    uint8_t colorR = 0, colorG = 0, colorB = 0, colorA = 0;
    std::string clip;      ///< background-clip (comma list, "" = border-box)
    std::string origin;    ///< background-origin (comma list, "" = padding-box)
    float paddingTop = 0, paddingRight = 0, paddingBottom = 0, paddingLeft = 0;  ///< for content-box
};

/// The layers of a background-image (or any comma list of a background
/// property), split at commas outside parentheses and trimmed
std::vector<std::string> backgroundLayers(const std::string& list);

/// The entry of a comma list of a background property for layer `index`;
/// a shorter list repeats (CSS Backgrounds 3 §2.2). "" for an empty list.
std::string backgroundListItem(const std::string& list, size_t index);

/// True when the layer is a gradient function this rasterizer draws
bool isGradientLayer(const std::string& layer);

/**
 * Where one layer's image goes (CSS Backgrounds 3 §3.6, §3.9): the tile's
 * size from background-size (`size`: "", auto, cover, contain, one or two
 * lengths or percentages) and the image's natural size (0: it has none and
 * fills the area), and its offset in the positioning area from
 * background-position (`position`: one to four values, edge offsets
 * included: "right .75rem center"). Lengths take px, em (`fontSize`), rem,
 * pt, vw, vh and the math functions.
 */
void backgroundTile(const std::string& size, const std::string& position, float areaWidth, float areaHeight,
                    float naturalWidth, float naturalHeight, float fontSize, float& tileWidth, float& tileHeight,
                    float& offsetX, float& offsetY);

/// Used radii of a box's corners (top-left, top-right, bottom-right,
/// bottom-left): each at least 0, and all scaled down by one factor when
/// two of them would overlap along a side (CSS Backgrounds 3 §5.5)
void fitCornerRadii(float width, float height, float radii[4]);

/// The same for elliptical corners (horizontal and vertical radii)
void fitCornerRadii(float width, float height, float radiusX[4], float radiusY[4]);

/// How much of the pixel centred at (x, y) lies in the width x height box
/// with those corner radii (0..1, a one pixel soft edge)
float cornerCoverage(float x, float y, float width, float height, const float radii[4]);
float cornerCoverage(float x, float y, float width, float height, const float radiusX[4], const float radiusY[4]);

/// True when every layer of `image` is a gradient this rasterizer draws
/// (no url() layers)
bool isGradientBackground(const std::string& image);

/// The bitmap size for a box: its size, scaled down to a pixel budget for
/// very large boxes (gradients stay smooth when stretched)
void gradientPixelSize(float width, float height, int& pixelWidth, int& pixelHeight);

/// Draws the background into `rgba` (straight alpha, row-major, top row
/// first) at pixelWidth x pixelHeight; the box is scaled to fit. Layers it
/// cannot read are skipped. False when nothing could be drawn.
bool rasterizeGradientBackground(const GradientBackground& bg, int pixelWidth, int pixelHeight,
                                 std::vector<uint8_t>& rgba);

/// A cache key: the same key draws the same pixels
std::string gradientBackgroundKey(const GradientBackground& bg, int pixelWidth, int pixelHeight);

} // namespace ZepraBrowser
