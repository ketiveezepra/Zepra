// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
// SVG DOM Extraction — Extracts embedded <svg> elements from HTML DOM
// for rendering via nxsvg. Uses DOMElement::outerHTML() for serialization.

#pragma once

#include <string>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include "browser/dom.hpp"

namespace ZepraBrowser::UI {

using namespace Zepra::WebCore;

// The natural size of an inline <svg>: its width and height attributes when
// they are px lengths, a missing one taken from the other through the
// viewBox's aspect ratio, the viewBox's own size when there is neither, and
// 300x150 (the default object size, CSS Images 3 §4.3) with nothing to go by.
// Sizes in other units (1em, 100%) are the box's CSS size (the presentation
// hints carry them); here only the ratio matters for those.
struct SvgDimensions {
    float width = 300;
    float height = 150;
    bool ratioOnly = false;  // a viewBox without a width or height: only the ratio counts
};

inline SvgDimensions getSvgDimensions(const DOMElement* svgElement) {
    SvgDimensions dim;

    // A bare number or a px length; -1 otherwise
    auto px = [](const std::string& text) -> float {
        if (text.empty()) return -1;
        char* end = nullptr;
        float v = std::strtof(text.c_str(), &end);
        if (end == text.c_str() || !(v >= 0)) return -1;
        while (*end == ' ') end++;
        if (*end && !((end[0] == 'p' || end[0] == 'P') && (end[1] == 'x' || end[1] == 'X') && !end[2])) return -1;
        return v;
    };
    float w = px(svgElement->getAttribute("width"));
    float h = px(svgElement->getAttribute("height"));
    // (viewbox: an element made before the parser kept SVG's case)
    std::string vb = svgElement->getAttribute("viewBox");
    if (vb.empty()) vb = svgElement->getAttribute("viewbox");
    for (char& c : vb) if (c == ',') c = ' ';
    float vx = 0, vy = 0, vw = 0, vh = 0;
    const bool ratio = !vb.empty() && sscanf(vb.c_str(), "%f %f %f %f", &vx, &vy, &vw, &vh) == 4 && vw > 0 && vh > 0;

    if (w >= 0 && h >= 0) {
        dim.width = w;
        dim.height = h;
    } else if (ratio) {
        if (w >= 0) { dim.width = w; dim.height = w * vh / vw; }
        else if (h >= 0) { dim.height = h; dim.width = h * vw / vh; }
        else { dim.width = vw; dim.height = vh; dim.ratioOnly = true; }
    } else {
        if (w >= 0) dim.width = w;
        if (h >= 0) dim.height = h;
    }
    return dim;
}

// Serialize an <svg> element subtree to an XML string for nxsvg.
// The HTML tokenizer lowercased the attribute names; SVG's mixed-case ones
// get their case back (HTML "adjust SVG attributes", §13.2.6.3)
inline std::string extractSvgString(const DOMElement* svgElement) {
    if (!svgElement) return "";
    std::string svg = svgElement->outerHTML();
    static const char* const kMixedCase[] = {
        "viewBox", "preserveAspectRatio", "gradientUnits", "gradientTransform", "patternUnits",
        "patternContentUnits", "patternTransform", "clipPathUnits", "maskUnits", "maskContentUnits",
        "markerWidth", "markerHeight", "markerUnits", "refX", "refY", "stdDeviation", "textLength",
        "lengthAdjust", "startOffset", "spreadMethod", "pathLength", "baseFrequency", "numOctaves"};
    for (const char* name : kMixedCase) {
        std::string lower(name);
        for (char& c : lower) c = (char)std::tolower((unsigned char)c);
        std::string from = " " + lower + "=\"", to = std::string(" ") + name + "=\"";
        for (size_t pos = svg.find(from); pos != std::string::npos; pos = svg.find(from, pos + to.size()))
            svg.replace(pos, from.size(), to);
    }
    return svg;
}

} // namespace ZepraBrowser::UI
