// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "rendering/canvas_fonts.hpp"
#include "rendering/font_manager.hpp"

#include "nxgfx/canvas2d/canvas_context.h"

#include <memory>

namespace Zepra::Fonts {

void connectCanvasFonts() {
    static bool connected = false;
    if (connected) return;
    connected = true;

    NXRender::Canvas2D::FontResolver resolver;
    // (the pages of frames have web fonts of their own)
    resolver.generation = [] {
        const FontManager& fonts = FontManager::instance();
        return fonts.webFontGeneration() ^ (fonts.webFontSet() << 40);
    };
    resolver.find = [](const std::string& family, int weight, bool italic, float size) {
        NXRender::Canvas2D::FontFile file;
        const RegisteredFont* font = FontManager::instance().match("\"" + family + "\"", weight, italic);
        if (!font) return file;
        // (canvas text keeps the bytes of a face open while the page's set of
        // fonts may already be another)
        if (font->data) file.data = font->data;
        else file.path = font->path;
        file.variations = fontVariationsFor(*font, weight, italic, nullptr, size);
        return file;
    };
    NXRender::Canvas2D::setFontResolver(std::move(resolver));
}

} // namespace Zepra::Fonts
