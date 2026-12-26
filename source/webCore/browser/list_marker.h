// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * list_marker.h - List item markers (CSS Lists 3, CSS Counter Styles 3 §6)
 */

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ZepraBrowser {

/// How a marker is shown: written, or one of the bullets that are drawn
enum class MarkerSymbol : uint8_t { Text, Disc, Circle, Square };

/// The bullet of a list-style-type name, Text for a counter
MarkerSymbol markerSymbolOf(const std::string& listStyleType);

/// `value` in a counter style ("iv", "c", "12"), without the suffix. A name
/// that is not known counts in decimal, as does a value the style has no
/// text for (roman 0)
std::string counterText(const std::string& style, int value);

/// Where a bullet goes, for a font with this ascent (whole px): its size,
/// how far its top is under the ascent line, and, outside the box, how far
/// its start is before the content edge (the sizes Chrome draws)
struct BulletBox {
    float size = 0, top = 0, outside = 0;
};
BulletBox bulletBox(float ascent);

/// Draws a bullet `size` px wide into a square of size + 2 as straight RGBA
bool rasterizeBullet(MarkerSymbol symbol, float size, uint32_t color, uint8_t alpha, std::vector<uint8_t>& rgba);

/// Between an image marker and the content
constexpr float kMarkerImageGap = 7;

}  // namespace ZepraBrowser
