// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file svg_geometry.hpp
 * @brief The geometry of the elements inside an <svg> (SVG 2): the outline of
 *        a shape, its length and the points on it, the bounding box of an
 *        element, its transform, and the coordinate systems viewBox makes.
 *
 * Scripts read it (getTotalLength, getPointAtLength, getBBox, getCTM,
 * getBoundingClientRect) and the inline <svg> is painted with it: CSS
 * transforms and CSS geometry properties (cx, r, ...) are written out as the
 * attributes the rasterizer knows (svg_inline.hpp).
 *
 * Text is measured in svg_text.hpp. Not done: markers.
 */

#pragma once

#include "browser/box_transform.h"

#include <functional>
#include <string>
#include <vector>

namespace Zepra::WebCore {

class DOMElement;
class CSSComputedStyle;

namespace SvgGeometry {

using ZepraBrowser::Affine;

struct Point {
    double x = 0, y = 0;
};

struct Box {
    double x = 0, y = 0, width = 0, height = 0;
};

/// A piece of an outline: a cubic Bézier curve, or a straight line
struct Segment {
    Point from, control1, control2, to;
    bool line = true;
};

/// What an element computes to; null when nothing is known
using StyleLookup = std::function<const CSSComputedStyle*(const DOMElement*)>;

/// The value of a path's d (SVG 2 §9.3) as segments, up to the first error
std::vector<Segment> parsePath(const std::string& d);

/// The outline of a path, rect, circle, ellipse, line, polyline or polygon in
/// its own user units; false for any other element. `viewport` is what
/// percentages are of.
bool outlineOf(const DOMElement* element, const CSSComputedStyle* style, const Box& viewport,
               std::vector<Segment>& out);

/// What a <clipPath> element lets through as a clip-path value that
/// ZepraBrowser::parseClipPath reads: path("...") in px of the clipped box, or
/// box-path("...") in fractions of it (clipPathUnits="objectBoundingBox").
/// Shapes, <use> of a shape and their transforms; text in it is not read.
std::string clipPathOutline(const DOMElement* clipPath, const StyleLookup& styles);

double totalLength(const std::vector<Segment>& outline);
/// The point `distance` along the outline (clamped to its ends)
Point pointAtLength(const std::vector<Segment>& outline, double distance);

/// The transform attribute (SVG syntax: no units, optional commas)
bool parseTransformAttribute(const std::string& text, Affine& out);

/// The element's own transform: the CSS one (about its transform-origin, in
/// its transform-box) when it has one, else the transform attribute
Affine ownTransform(const DOMElement* element, const StyleLookup& styles, const Box& viewport);
/// Whether CSS gives the element a transform
bool hasCssTransform(const CSSComputedStyle* style);

/// From an <svg>'s user units to its width x height box: its viewBox and
/// preserveAspectRatio (the identity without a viewBox)
Affine viewBoxTransform(const DOMElement* svg, double width, double height);

/// The nearest <svg> around the element; null when it is the outermost one
const DOMElement* viewportElement(const DOMElement* element);
/// The user-unit rectangle percentages inside `svg` are of. `rootSize` is the
/// content box of the outermost <svg>.
Box viewportOf(const DOMElement* svg, const Box& rootSize);

/// getBBox: the fill box of the element and its content in the element's own
/// user units; false when it has none
bool boundingBox(const DOMElement* element, const StyleLookup& styles, const Box& viewport, Box& out);

/// From the element's user units to the outermost <svg>'s content box
Affine toRoot(const DOMElement* element, const StyleLookup& styles, const Box& rootSize);
/// getCTM: to the coordinates of the nearest <svg>
Affine toViewport(const DOMElement* element, const StyleLookup& styles, const Box& rootSize);

}  // namespace SvgGeometry
}  // namespace Zepra::WebCore
