// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * svg_raster_tests.cpp - SVG documents rasterized through SvgRaster (nanosvg
 * plus the rewrite pass), checked pixel by pixel. The cases follow
 * test/imagetest/svg/*.svg, whose pages compare the browser with Chrome.
 */

#include <gtest/gtest.h>

#include "browser/svg_raster.h"

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace ZepraBrowser;

namespace {

struct Pixel {
    int r, g, b, a;
};

struct Image {
    int width = 0, height = 0;
    std::vector<uint8_t> rgba;
    Pixel at(int x, int y) const {
        const uint8_t* p = &rgba[((size_t)y * width + x) * 4];
        return {p[0], p[1], p[2], p[3]};
    }
};

Image raster(const std::string& svg, int w, int h, uint32_t currentColor = 0, bool tint = false) {
    Image img;
    img.width = w;
    img.height = h;
    SvgRaster::Options options;
    options.currentColor = currentColor;
    options.whiteIsCurrentColor = tint;
    EXPECT_TRUE(SvgRaster::rasterize(svg, w, h, options, img.rgba));
    if (img.rgba.size() != (size_t)w * h * 4) img.rgba.assign((size_t)w * h * 4, 0);
    return img;
}

// Opaque colour within 'tolerance' per channel
void expectColor(const Pixel& p, int r, int g, int b, int a = 255, int tolerance = 3) {
    EXPECT_NEAR(p.r, r, tolerance);
    EXPECT_NEAR(p.g, g, tolerance);
    EXPECT_NEAR(p.b, b, tolerance);
    EXPECT_NEAR(p.a, a, tolerance);
}

std::string square(const std::string& fill) {
    return "<svg xmlns='http://www.w3.org/2000/svg' width='10' height='10'><rect width='10' height='10' fill='" +
           fill + "'/></svg>";
}

} // namespace

TEST(SvgColors, CurrentColorComesFromTheElement) {
    expectColor(raster(square("currentColor"), 10, 10, 0x00AA77).at(5, 5), 0x00, 0xAA, 0x77);
    // The color attribute changes it for the subtree
    std::string svg = "<svg width='10' height='10' color='#f00'><g color='#00f'>"
                      "<rect width='10' height='10' fill='currentColor'/></g></svg>";
    expectColor(raster(svg, 10, 10, 0x00FF00).at(5, 5), 0, 0, 255);
}

TEST(SvgColors, FunctionalAndHexForms) {
    expectColor(raster(square("hsl(240, 100%, 50%)"), 10, 10).at(5, 5), 0, 0, 255);
    expectColor(raster(square("rgb(50%, 20%, 80%)"), 10, 10).at(5, 5), 128, 51, 204);
    expectColor(raster(square("rgb(255 128 0)"), 10, 10).at(5, 5), 255, 128, 0);
    expectColor(raster(square("rebeccapurple"), 10, 10).at(5, 5), 102, 51, 153);
    expectColor(raster(square("cornflowerblue"), 10, 10).at(5, 5), 100, 149, 237);
    // Colours with alpha: straight RGB, alpha in the alpha channel
    expectColor(raster(square("rgba(255, 0, 0, 0.5)"), 10, 10).at(5, 5), 255, 0, 0, 127);
    expectColor(raster(square("hsla(120, 100%, 25%, 0.5)"), 10, 10).at(5, 5), 0, 128, 0, 127);
    expectColor(raster(square("#11aa3380"), 10, 10).at(5, 5), 0x11, 0xAA, 0x33, 128);
    expectColor(raster(square("#f008"), 10, 10).at(5, 5), 255, 0, 0, 136);
    EXPECT_EQ(raster(square("transparent"), 10, 10).at(5, 5).a, 0);
}

TEST(SvgColors, NestedOpacityMultiplies) {
    std::string svg = "<svg width='10' height='10'><g opacity='0.5'>"
                      "<rect width='10' height='10' fill='#000' opacity='0.5'/></g></svg>";
    EXPECT_NEAR(raster(svg, 10, 10).at(5, 5).a, 64, 2);
}

TEST(SvgGradients, BoundingBoxNumbersAreFractions) {
    // y2="1" is the bottom of the shape, not 1px
    std::string svg = "<svg width='10' height='100'><defs><linearGradient id='v' x1='0' y1='0' x2='0' y2='1'>"
                      "<stop offset='0' stop-color='#00f'/><stop offset='1' stop-color='#f00'/></linearGradient></defs>"
                      "<rect width='10' height='100' fill='url(#v)'/></svg>";
    Image img = raster(svg, 10, 100);
    EXPECT_GT(img.at(5, 2).b, 230);
    EXPECT_GT(img.at(5, 97).r, 230);
    Pixel mid = img.at(5, 50);
    EXPECT_NEAR(mid.r, 128, 12);
    EXPECT_NEAR(mid.b, 128, 12);
}

TEST(SvgGradients, StopStyleAndStopOpacity) {
    std::string svg = "<svg width='100' height='10'><defs><linearGradient id='h'>"
                      "<stop offset='0%' style='stop-color:#0c0'/>"
                      "<stop offset='100%' style='stop-color:#000;stop-opacity:0.2'/></linearGradient></defs>"
                      "<rect width='100' height='10' fill='url(#h)'/></svg>";
    Image img = raster(svg, 100, 10);
    expectColor(img.at(0, 5), 0, 0xCC, 0, 255, 8);
    EXPECT_NEAR(img.at(99, 5).a, 51, 8);
}

TEST(SvgGradients, GradientTransformRotatesInTheBox) {
    // Rotated 90 degrees about the centre: the gradient runs top to bottom
    std::string svg = "<svg width='100' height='100'><defs><linearGradient id='g' "
                      "gradientTransform='rotate(90 0.5 0.5)'><stop offset='0' stop-color='#00f'/>"
                      "<stop offset='1' stop-color='#f00'/></linearGradient></defs>"
                      "<rect width='100' height='100' fill='url(#g)'/></svg>";
    Image img = raster(svg, 100, 100);
    EXPECT_GT(img.at(50, 2).b, 230);
    EXPECT_GT(img.at(50, 97).r, 230);
    EXPECT_NEAR(img.at(2, 50).r, img.at(97, 50).r, 6);
}

TEST(SvgGradients, RadialFocalPoint) {
    // The first stop sits at the focus (30%, 30%), not at the centre
    std::string svg = "<svg width='100' height='100'><defs><radialGradient id='r' fx='0.3' fy='0.3'>"
                      "<stop offset='0' stop-color='#fff'/><stop offset='1' stop-color='#000'/></radialGradient></defs>"
                      "<rect width='100' height='100' fill='url(#r)'/></svg>";
    Image img = raster(svg, 100, 100);
    EXPECT_GT(img.at(30, 30).r, 240);
    EXPECT_LT(img.at(50, 50).r, 200);
    EXPECT_GT(img.at(40, 40).r, img.at(60, 60).r);
}

TEST(SvgStructure, GroupTransformsNest) {
    std::string svg = "<svg width='20' height='20'><g transform='translate(10 0)'><g transform='scale(0.5)'>"
                      "<rect width='20' height='20' fill='#f00'/></g></g></svg>";
    Image img = raster(svg, 20, 20);
    EXPECT_EQ(img.at(5, 5).a, 0);
    expectColor(img.at(15, 5), 255, 0, 0);
    EXPECT_EQ(img.at(15, 15).a, 0);
}

TEST(SvgStructure, UseCopiesTheElementAndInheritsFill) {
    std::string svg = "<svg xmlns:xlink='http://www.w3.org/1999/xlink' width='30' height='10'>"
                      "<defs><rect id='r' width='10' height='10'/></defs>"
                      "<use href='#r' fill='#f00'/><use xlink:href='#r' x='20' fill='#00f'/></svg>";
    Image img = raster(svg, 30, 10);
    expectColor(img.at(5, 5), 255, 0, 0);
    EXPECT_EQ(img.at(15, 5).a, 0);  // the <defs> original is not drawn
    expectColor(img.at(25, 5), 0, 0, 255);
}

TEST(SvgStructure, NestedUseBombIsRefused) {
    // Ten <use> of the level below on each of 8 levels: 10^8 copies asked for
    std::string svg = "<svg width='10' height='10'><defs><rect id='l0' width='1' height='1'/>";
    for (int level = 1; level <= 8; ++level) {
        svg += "<g id='l" + std::to_string(level) + "'>";
        for (int i = 0; i < 10; ++i) svg += "<use href='#l" + std::to_string(level - 1) + "'/>";
        svg += "</g>";
    }
    svg += "</defs><use href='#l8'/></svg>";
    SvgRaster::Options options;
    std::vector<uint8_t> rgba;
    EXPECT_FALSE(SvgRaster::rasterize(svg, 10, 10, options, rgba));
    EXPECT_TRUE(SvgRaster::prepare(svg, options).empty());
}

TEST(SvgStructure, UseOfItsOwnAncestorIsSkipped) {
    std::string svg = "<svg width='10' height='10'><g id='a' fill='#f00'><rect width='10' height='10'/>"
                      "<use href='#a'/></g></svg>";
    Image img = raster(svg, 10, 10);
    expectColor(img.at(5, 5), 255, 0, 0);
    const std::string prepared = SvgRaster::prepare(svg, SvgRaster::Options());
    EXPECT_EQ(prepared.find("<rect", prepared.find("<rect") + 1), std::string::npos) << prepared;
}

TEST(SvgStructure, SymbolViewBoxMapsOntoTheUseSize) {
    std::string svg = "<svg width='40' height='40'><symbol id='s' viewBox='0 0 2 2'>"
                      "<rect width='1' height='1' fill='#0f0'/></symbol>"
                      "<use href='#s' x='0' y='0' width='40' height='40'/></svg>";
    Image img = raster(svg, 40, 40);
    expectColor(img.at(10, 10), 0, 255, 0);
    EXPECT_EQ(img.at(30, 30).a, 0);
}

// A <use> of a <symbol> without a size is 100% of the viewport (SVG 2 §5.6):
// the sprite icon fills the <svg> that uses it, whatever the symbol's viewBox
TEST(SvgStructure, SymbolWithoutAUseSizeFillsTheViewport) {
    const std::string symbol = "<symbol id='s' viewBox='0 0 2 2'><rect width='2' height='2' fill='#0f0'/></symbol>";
    Image sized = raster("<svg width='40' height='40'>" + symbol + "<use href='#s'/></svg>", 40, 40);
    expectColor(sized.at(4, 4), 0, 255, 0);
    expectColor(sized.at(35, 35), 0, 255, 0);
    Image boxed = raster("<svg viewBox='0 0 20 20'>" + symbol + "<use href='#s'/></svg>", 40, 40);
    expectColor(boxed.at(35, 35), 0, 255, 0);
    // A percentage is of the viewport too
    Image half = raster("<svg width='40' height='40'>" + symbol + "<use href='#s' width='50%' height='50%'/></svg>", 40, 40);
    expectColor(half.at(10, 10), 0, 255, 0);
    EXPECT_EQ(half.at(30, 30).a, 0);
}

// An inline <svg> without a viewBox: its user units are the CSS px of its
// box (Options::viewportWidth/Height), also when CSS sized the box and the
// attributes say something else. An image keeps scaling to its box.
TEST(SvgInline, WithoutAViewBoxUserUnitsAreBoxPixels) {
    auto draw = [](const std::string& svg, int w, int h, float boxW, float boxH) {
        Image img;
        img.width = w;
        img.height = h;
        SvgRaster::Options options;
        options.viewportWidth = boxW;
        options.viewportHeight = boxH;
        EXPECT_TRUE(SvgRaster::rasterize(svg, w, h, options, img.rgba));
        if (img.rgba.size() != (size_t)w * h * 4) img.rgba.assign((size_t)w * h * 4, 0);
        return img;
    };
    const std::string content = "<rect width='8' height='8' fill='#f00'/></svg>";
    // A 16px box of an <svg width=100 height=100>: the 8 unit square is 8px
    Image inlineSvg = draw("<svg data-zepra-inline='1' width='100' height='100'>" + content, 16, 16, 16, 16);
    expectColor(inlineSvg.at(4, 4), 255, 0, 0);
    EXPECT_EQ(inlineSvg.at(12, 12).a, 0);
    // At 200% zoom the box is 32 device px
    Image zoomed = draw("<svg data-zepra-inline='1'>" + content, 32, 32, 16, 16);
    expectColor(zoomed.at(12, 12), 255, 0, 0);
    EXPECT_EQ(zoomed.at(24, 24).a, 0);
    // With a viewBox the viewBox is mapped onto the box, as before
    Image boxed = draw("<svg data-zepra-inline='1' viewBox='0 0 8 8'>" + content, 16, 16, 16, 16);
    expectColor(boxed.at(12, 12), 255, 0, 0);
    // Not an inline <svg> (an <img>): the 100x100 document is scaled into the box
    Image image = draw("<svg width='100' height='100'>" + content, 20, 20, 20, 20);
    EXPECT_EQ(image.at(4, 4).a, 0);
    // The marker is not part of the document nanosvg sees
    SvgRaster::Options options;
    EXPECT_EQ(SvgRaster::prepare("<svg data-zepra-inline='1' width='4' height='4'/>", options).find("data-zepra"),
              std::string::npos);
}

TEST(SvgStructure, StyleSheetClassesAndIds) {
    std::string svg = "<svg width='30' height='10'><style><![CDATA[ .a { fill: #00f } #b { fill: #f00 } "
                      "rect.c { fill: #0f0 } ]]></style>"
                      "<rect class='a' width='10' height='10' fill='#000'/>"
                      "<rect id='b' x='10' width='10' height='10'/>"
                      "<rect class='c' x='20' width='10' height='10' style='fill:#ff0'/></svg>";
    Image img = raster(svg, 30, 10);
    expectColor(img.at(5, 5), 0, 0, 255);    // CSS beats the presentation attribute
    expectColor(img.at(15, 5), 255, 0, 0);
    expectColor(img.at(25, 5), 255, 255, 0); // inline style beats CSS
}

TEST(SvgStructure, HtmlParserOutput) {
    // What an inline <svg> looks like after the HTML parser: lowercased names,
    // and the siblings of a "/>" element nested inside it
    std::string svg = "<svg width='20' height='10' viewbox='0 0 20 10'><defs><lineargradient id='g'>"
                      "<stop offset='0' stop-color='#f00'><stop offset='1' stop-color='#f00'></stop></stop>"
                      "</lineargradient><rect id='r' width='10' height='10'></rect></defs>"
                      "<use href='#r' fill='url(#g)'><use href='#r' x='10' fill='#00f'></use></use></svg>";
    Image img = raster(svg, 20, 10);
    expectColor(img.at(5, 5), 255, 0, 0);
    expectColor(img.at(15, 5), 0, 0, 255);
}

// An inline <svg> takes the fill its root computes to in the page (CSS fill
// is inherited): YouTube wraps each icon in <div style="fill: currentcolor">,
// and without that its dark theme drew black icons on a black page.
TEST(SvgInline, RootTakesThePagesFill) {
    const std::string icon = "<svg xmlns='http://www.w3.org/2000/svg' height='10' viewbox='0 0 20 10' width='20' "
                             "style='pointer-events: none; display: inherit; width: 100%; height: 100%;'>"
                             "<path d='M0 0h10v10H0z'></path><path d='M10 0h10v10H10z' fill='#FF0033'></path></svg>";
    // Nothing declares a fill: the text is untouched, the shape black
    EXPECT_EQ(SvgRaster::withRootFill(icon, ""), icon);
    expectColor(raster(icon, 20, 10, 0xF1F1F1).at(5, 5), 0, 0, 0);

    // fill: currentcolor from the page: the element's color; a shape's own fill stays
    Image light = raster(SvgRaster::withRootFill(icon, "currentcolor"), 20, 10, 0xF1F1F1);
    expectColor(light.at(5, 5), 0xF1, 0xF1, 0xF1);
    expectColor(light.at(15, 5), 0xFF, 0x00, 0x33);

    // A colour, and none
    expectColor(raster(SvgRaster::withRootFill(icon, "rgb(0, 128, 255)"), 20, 10).at(5, 5), 0, 128, 255);
    Image none = raster(SvgRaster::withRootFill(icon, "none"), 20, 10);
    EXPECT_EQ(none.at(5, 5).a, 0);
    expectColor(none.at(15, 5), 0xFF, 0x00, 0x33);
}

TEST(SvgInline, ComputedFillStandsForTheRootsOwn) {
    // The computed value already counts the root's fill attribute and style
    // (the cascade read them), so it replaces both
    const std::string svg = "<svg width='10' height='10' fill='none' style='fill:#00f'>"
                            "<rect width='10' height='10'/></svg>";
    expectColor(raster(svg, 10, 10).at(5, 5), 0, 0, 255);
    expectColor(raster(SvgRaster::withRootFill(svg, "#0f0"), 10, 10).at(5, 5), 0, 255, 0);
    // A value that cannot be written into the markup is left out
    EXPECT_EQ(SvgRaster::withRootFill(svg, "red;<"), svg);
    // No <svg> element: unchanged
    EXPECT_EQ(SvgRaster::withRootFill("<p>text</p>", "red"), "<p>text</p>");
}

TEST(SvgStructure, UnpaintedElementsAreDropped) {
    std::string svg = "<svg width='10' height='10'><clipPath id='c'><rect width='10' height='10'/></clipPath>"
                      "<mask id='m'><rect width='10' height='10' fill='#fff'/></mask></svg>";
    EXPECT_EQ(raster(svg, 10, 10).at(5, 5).a, 0);
}

TEST(SvgIcons, WhitePaintTakesTheTint) {
    std::string svg = "<svg width='10' height='10' fill='none'><rect width='5' height='10' fill='white'/>"
                      "<rect x='5' width='5' height='10' fill='#271C1C'/></svg>";
    Image img = raster(svg, 10, 10, 0x3366CC, true);
    expectColor(img.at(2, 5), 0x33, 0x66, 0xCC);
    expectColor(img.at(7, 5), 0x27, 0x1C, 0x1C);
}

// Only a ratio: such an image fills its container
TEST(SvgSize, OnlyARatio) {
    EXPECT_TRUE(SvgRaster::hasOnlyRatio("<?xml version='1.0'?><!-- <svg width='1'> --><svg viewBox='0 0 24 24'/>"));
    EXPECT_TRUE(SvgRaster::hasOnlyRatio("<svg width='100%' viewBox='0 0 24 24'></svg>"));
    EXPECT_FALSE(SvgRaster::hasOnlyRatio("<svg width='24' viewBox='0 0 24 24'></svg>"));
    EXPECT_FALSE(SvgRaster::hasOnlyRatio("<svg data-a='>' height='24' viewBox='0 0 24 24'></svg>"));
    EXPECT_FALSE(SvgRaster::hasOnlyRatio("<svg></svg>"));
    EXPECT_FALSE(SvgRaster::hasOnlyRatio("not an image"));
}

TEST(SvgSize, IntrinsicSize) {
    float w = 0, h = 0;
    ASSERT_TRUE(SvgRaster::intrinsicSize("<svg width='120' height='60' viewBox='0 0 20 10'/>", w, h));
    EXPECT_FLOAT_EQ(w, 120);
    EXPECT_FLOAT_EQ(h, 60);
    // viewBox only: fitted into 300x150
    ASSERT_TRUE(SvgRaster::intrinsicSize("<?xml version='1.0'?><svg viewBox='0 0 120 18'/>", w, h));
    EXPECT_FLOAT_EQ(w, 300);
    EXPECT_FLOAT_EQ(h, 45);
    ASSERT_TRUE(SvgRaster::intrinsicSize("<svg viewBox='0 0 24 24'/>", w, h));
    EXPECT_FLOAT_EQ(w, 150);
    EXPECT_FLOAT_EQ(h, 150);
    ASSERT_TRUE(SvgRaster::intrinsicSize("<svg width='48' viewBox='0 0 24 12'/>", w, h));
    EXPECT_FLOAT_EQ(h, 24);
    ASSERT_TRUE(SvgRaster::intrinsicSize("<svg width='0.5in' height='12pt'/>", w, h));
    EXPECT_FLOAT_EQ(w, 48);
    EXPECT_FLOAT_EQ(h, 16);
    ASSERT_TRUE(SvgRaster::intrinsicSize("<svg/>", w, h));
    EXPECT_FLOAT_EQ(w, 300);
    EXPECT_FLOAT_EQ(h, 150);
    EXPECT_FALSE(SvgRaster::intrinsicSize("<html></html>", w, h));
}

TEST(SvgSize, ScaledUniformlyAndCentred) {
    // A 20x10 document in a 20x20 box: drawn 20x10, centred vertically
    std::string svg = "<svg width='20' height='10'><rect width='20' height='10' fill='#f00'/></svg>";
    Image img = raster(svg, 20, 20);
    EXPECT_EQ(img.at(10, 2).a, 0);
    expectColor(img.at(10, 10), 255, 0, 0);
    EXPECT_EQ(img.at(10, 17).a, 0);
}

// Without preserveAspectRatio the viewBox keeps its ratio, centred (xMidYMid meet)
TEST(SvgSize, ViewBoxOfAnotherRatioIsNotStretched) {
    const std::string rest = "><rect width='32' height='16' fill='#f00'/></svg>";
    const std::string svg = "<svg width='32' height='32' viewBox='0 0 32 16'";
    Image img = raster(svg + rest, 32, 32);
    EXPECT_EQ(img.at(16, 4).a, 0);
    expectColor(img.at(16, 16), 255, 0, 0);
    EXPECT_EQ(img.at(16, 28).a, 0);
    // What the document asks for is kept
    expectColor(raster(svg + " preserveAspectRatio='none'" + rest, 32, 32).at(16, 2), 255, 0, 0);
    Image top = raster(svg + " preserveAspectRatio='xMidYMin meet'" + rest, 32, 32);
    expectColor(top.at(16, 2), 255, 0, 0);
    EXPECT_EQ(top.at(16, 20).a, 0);
}

// -- The browser's own icons ----------------------------------------------------

namespace {
std::string readFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}
}  // namespace

// Every icon the UI code names is in resources/icons, draws something, is not
// a solid block, and (the ui- set) takes the colour it is drawn in.
TEST(BrowserIcons, EveryIconTheUiNamesDraws) {
    const std::filesystem::path root = ZEPRA_SOURCE_DIR;
    std::vector<std::filesystem::path> sources = {root / "source/integration/zepra_browser.cpp"};
    for (const auto& entry : std::filesystem::directory_iterator(root / "UI/browser")) {
        if (entry.path().extension() == ".hpp") sources.push_back(entry.path());
    }
    std::set<std::string> names = {"ui-star-filled.svg"};
    const std::regex named("\"([A-Za-z0-9-]+\\.svg)\"");
    for (const auto& path : sources) {
        const std::string code = readFile(path);
        for (std::sregex_iterator it(code.begin(), code.end(), named), end; it != end; ++it) names.insert((*it)[1]);
    }
    ASSERT_GT(names.size(), 30u);
    for (const std::string& name : names) {
        SCOPED_TRACE(name);
        const std::string svg = readFile(root / "resources/icons" / name);
        if (svg.empty()) {
            ADD_FAILURE() << "not in resources/icons";
            continue;
        }
        const int size = 24;
        const Image img = raster(svg, size, size, 0x7C4DEB, true);
        ASSERT_EQ(img.rgba.size(), (size_t)size * size * 4);
        int drawn = 0;
        for (int y = 0; y < size; y++) {
            for (int x = 0; x < size; x++) {
                const Pixel p = img.at(x, y);
                if (p.a < 128) continue;
                drawn++;
                if (name.rfind("ui-", 0) == 0 && p.a == 255) {
                    EXPECT_NEAR(p.r, 0x7C, 2);
                    EXPECT_NEAR(p.g, 0x4D, 2);
                    EXPECT_NEAR(p.b, 0xEB, 2);
                }
            }
        }
        EXPECT_GT(drawn, 15);
        EXPECT_LT(drawn, size * size * 8 / 10);
    }
}
