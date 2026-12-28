// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file canvas_fonts.hpp
 * @brief Gives canvas text and SVG text the page's web fonts and every
 *        installed family: NXRender knows only a few files by itself.
 */

#pragma once

namespace Zepra::Fonts {

/// Connects NXRender's canvas text to the FontManager (once; cheap to repeat)
void connectCanvasFonts();

} // namespace Zepra::Fonts
