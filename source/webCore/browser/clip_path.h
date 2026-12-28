// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * clip_path.h - the basic shapes of `clip-path` (CSS Masking 1 §5, CSS
 * Shapes 1 §3) on a box: inset(), xywh(), rect(), circle(), ellipse(),
 * polygon() and path(). A url() reference to a <clipPath> of the page comes
 * here as the path() of its outline (SvgGeometry::clipPathOutline), with
 * box-path() for one in fractions of the box.
 */

#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace ZepraBrowser {

/// A shape in CSS px from the border box's top left
struct ClipShape {
    /// A plain rectangle (x0, y0)-(x1, y1): a scissor clip does
    bool rectangle = false;
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;   ///< its bounds, for every shape
    /// The outline of any other shape, curves as short lines
    std::vector<std::pair<float, float>> points;
    /// path() may have several outlines: where each after the first starts
    /// in `points`, in order
    std::vector<size_t> starts;
    bool evenOdd = false;
};

/// Reads the shape of a width x height box. False for none and for values
/// that are not one of the shapes above (the box is then not clipped).
bool parseClipPath(const std::string& value, float width, float height, float fontSize, ClipShape& out);

/// How much of each cell of a columns x rows grid over the shape's bounds
/// the shape covers (0 to 255), top row first
std::vector<uint8_t> clipShapeCoverage(const ClipShape& shape, int columns, int rows);

/// Whether the point (from the border box's top left) is inside the shape
bool clipShapeContains(const ClipShape& shape, float x, float y);

/// Rewrites two clip-path values of the same function so that their arguments
/// match one for one, for interpolation: inset(0) and inset(0 100% 0 0 round
/// 8px), circle(0%) and circle(75% at center top). False (and both left as
/// they are) when they are not of one of these functions.
bool matchClipPaths(std::string& a, std::string& b);

}  // namespace ZepraBrowser
