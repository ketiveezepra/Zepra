// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// A 5x7 ASCII bitmap font, the fallback text path of the software renderer
// on systems with no font rasteriser (NeolyxOS before FreeType is ported).
// Glyphs are 5 columns of 7 bits (bit 0 = top row); the cell is 6x8 with
// one column and one row of spacing. Characters outside 0x20..0x7E draw as
// a hollow box.

#pragma once

#include <cstdint>

namespace NXRender::Soft {

constexpr int kGlyphCols = 5;
constexpr int kGlyphRows = 7;
constexpr int kCellWidth = 6;
constexpr int kCellHeight = 8;

/// The 5 column bytes of the glyph for c
const uint8_t* bitmapGlyph(unsigned char c);

} // namespace NXRender::Soft
