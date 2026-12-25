// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * text_decoration.h - Where the lines of text-decoration go, and how the
 * styled ones are drawn (CSS Text Decoration 4 §2). The positions are the
 * ones Chrome paints.
 */

#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace ZepraBrowser {

/// The lines one element puts on its text, its descendants' included
struct TextDecorationLines {
    enum : uint8_t { Underline = 1, Overline = 2, LineThrough = 4 };
    enum Style : uint8_t { Solid, Double, Dotted, Dashed, Wavy };
    uint8_t lines = 0;
    uint8_t style = Solid;
    uint32_t color = 0;
    uint8_t alpha = 255;
    float thickness = 1;         ///< px, before rounding (auto is a tenth of the font size)
    bool hasOffset = false;      ///< text-underline-offset is a length
    float offset = 0;
};

/// One line of a decoration, relative to the text's baseline: its top (for
/// a wave, the middle of it) and thickness
struct DecorationStroke {
    float y = 0;
    float thickness = 1;
};

/// The strokes of one kind of line (Underline, Overline or LineThrough): two
/// for double. `ascent` is the font's, over the baseline.
std::vector<DecorationStroke> decorationStrokes(const TextDecorationLines& decoration, uint8_t line, float ascent);

/// The marks of a dotted or dashed line `length` long, as [from, to) along
/// it, their gaps fitted so that it starts and ends with a mark
std::vector<std::pair<float, float>> decorationMarks(uint8_t style, float thickness, float length);

/// How far a wave's ink is from its middle
float waveExtent(float thickness);
/// Draws a wave over width x height px (its middle halfway down) as straight
/// RGBA. It leaves the left edge going down.
bool rasterizeWave(float thickness, uint32_t color, uint8_t alpha, int width, int height, std::vector<uint8_t>& rgba);

}  // namespace ZepraBrowser
