// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * page_fonts_tests.cpp - The fonts page text is drawn with: font-family lists
 * that come to the same face share one loaded font, and a font makes no glyph
 * textures before text needs them.
 *
 * There is no GL context here, so nothing is measured or drawn. The tests use
 * the DejaVu family, which Linux CI images ship; they are skipped without it.
 */

#include <gtest/gtest.h>

#include "nxfont.h"

#include <string>

// Viewport size the layout engine reads (zepra_browser.cpp defines these)
int g_width = 1280;
int g_height = 800;

namespace {

using WebFace = Zepra::Fonts::WebFontFaceInfo;

nxfont::FontManager& fonts() { return nxfont::FontManager::instance(); }
Zepra::Fonts::FontManager& registry() { return Zepra::Fonts::FontManager::instance(); }

class PageFonts : public testing::Test {
protected:
    void SetUp() override {
        const auto* sans = registry().match("DejaVu Sans", 400, false);
        if (!sans || sans->family != "dejavu sans") GTEST_SKIP() << "DejaVu fonts are not installed";
        file_ = sans->path;
        freeAll();
    }
    void TearDown() override {
        registry().clearWebFonts();
        freeAll();
    }
    static void freeAll() {
        fonts().markFonts();
        fonts().dropUnusedFonts();
    }
    std::string file_;
};

}  // namespace

TEST_F(PageFonts, FamilyListsOfOneFaceShareAFont) {
    nxfont::Font* font = fonts().getFontFor("DejaVu Sans", 400, false, 20);
    ASSERT_NE(font, nullptr);
    for (int i = 0; i < 50; i++) {
        const std::string probe = "'No Such Font " + std::to_string(i) + "', DejaVu Sans";
        EXPECT_EQ(fonts().getFontFor(probe, 400, false, 20), font);
    }
    EXPECT_EQ(fonts().styledFaces(), 1u);
    // Another size, weight or style is another font
    EXPECT_NE(fonts().getFontFor("DejaVu Sans", 400, false, 21), font);
    EXPECT_NE(fonts().getFontFor("DejaVu Sans", 700, false, 20), font);
    EXPECT_NE(fonts().getFontFor("DejaVu Sans", 400, true, 20), font);
    EXPECT_EQ(fonts().styledFaces(), 4u);
}

TEST_F(PageFonts, SyntheticStylesOfOneFileAreApart) {
    WebFace face;
    face.family = "One";
    ASSERT_TRUE(registry().registerWebFont(face, {}, file_));
    face.family = "Two";
    ASSERT_TRUE(registry().registerWebFont(face, {}, file_));
    // The rules state weight 400 only: bold and italic are made from the same file
    nxfont::Font* plain = fonts().getFontFor("One", 400, false, 20);
    nxfont::Font* bold = fonts().getFontFor("One", 700, false, 20);
    nxfont::Font* italic = fonts().getFontFor("One", 400, true, 20);
    nxfont::Font* both = fonts().getFontFor("One", 700, true, 20);
    ASSERT_TRUE(plain && bold && italic && both);
    EXPECT_EQ(fonts().styledFaces(), 4u);
    EXPECT_NE(plain, bold);
    EXPECT_NE(plain, italic);
    EXPECT_NE(bold, both);
    EXPECT_NE(italic, both);
    EXPECT_EQ(fonts().getFontFor("Two", 700, false, 20), bold);
    EXPECT_EQ(fonts().getFontFor("Two", 400, true, 20), italic);
    EXPECT_EQ(fonts().styledFaces(), 4u);
}

TEST_F(PageFonts, ASharedFontStaysWhileAnyListUsesIt) {
    nxfont::Font* font = fonts().getFontFor("Closed Page Font, DejaVu Sans", 400, false, 20);
    ASSERT_NE(font, nullptr);
    ASSERT_EQ(fonts().getFontFor("Open Page Font, DejaVu Sans", 400, false, 20), font);
    fonts().markFonts();
    EXPECT_EQ(fonts().getFontFor("Open Page Font, DejaVu Sans", 400, false, 20), font);
    EXPECT_EQ(fonts().dropUnusedFonts(), 1u);
    EXPECT_EQ(fonts().styledFaces(), 1u);
    EXPECT_EQ(font->getSize(), 20);
    EXPECT_EQ(fonts().getFontFor("Closed Page Font, DejaVu Sans", 400, false, 20), font);
    // Nobody asks for it any more
    freeAll();
    EXPECT_EQ(fonts().styledFaces(), 0u);
}

TEST_F(PageFonts, LoadingRendersNoGlyphs) {
    nxfont::Font* font = fonts().getFontFor("DejaVu Sans", 400, false, 1200);
    ASSERT_NE(font, nullptr);
    EXPECT_EQ(font->renderedGlyphs(), 0u);
}
