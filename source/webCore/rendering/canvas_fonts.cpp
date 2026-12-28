// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "rendering/canvas_fonts.hpp"
#include "rendering/font_manager.hpp"

#include "nxgfx/canvas2d/canvas_context.h"

#include <map>
#include <memory>

namespace Zepra::Fonts {

void connectCanvasFonts() {
    static bool connected = false;
    if (connected) return;
    connected = true;

    // The bytes of the web fonts in use, one copy each: canvas text keeps a
    // face open while the page's set of fonts may already be another
    struct Bytes {
        uint64_t generation = 0;
        std::map<const RegisteredFont*, std::shared_ptr<const std::vector<uint8_t>>> of;
    };
    auto bytes = std::make_shared<Bytes>();
    NXRender::Canvas2D::FontResolver resolver;
    resolver.generation = [] { return FontManager::instance().webFontGeneration(); };
    resolver.find = [bytes](const std::string& family, bool bold, bool italic) {
        NXRender::Canvas2D::FontFile file;
        FontManager& manager = FontManager::instance();
        const RegisteredFont* font = manager.match("\"" + family + "\"", bold ? 700 : 400, italic);
        if (!font) return file;
        if (font->data.empty()) {
            file.path = font->path;
            return file;
        }
        if (bytes->generation != manager.webFontGeneration()) {
            bytes->of.clear();
            bytes->generation = manager.webFontGeneration();
        }
        auto& copy = bytes->of[font];
        if (!copy) copy = std::make_shared<const std::vector<uint8_t>>(font->data);
        file.data = copy;
        return file;
    };
    NXRender::Canvas2D::setFontResolver(std::move(resolver));
}

} // namespace Zepra::Fonts
