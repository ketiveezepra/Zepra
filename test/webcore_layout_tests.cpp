// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * webcore_layout_tests.cpp - Default styles, presentational hints, cascade
 * fixes and table layout, without a window.
 *
 * Layout runs with the layout engine's fallback text measurement
 * (0.5 x font size per byte), so widths below are exact.
 */

#include <gtest/gtest.h>
#include <functional>

#include <algorithm>

#include <array>

#include "browser/border_raster.h"
#include "browser/css_utils.h"
#include "browser/blend_modes.h"
#include "browser/dom.hpp"
#include "browser/box_shadow.h"
#include "browser/box_transform.h"
#include "browser/gradient_raster.h"
#include "browser/bidi.h"
#include "browser/css_filter.h"
#include "browser/layout_engine.h"
#include "css/css_engine.hpp"
#include "css/presentational_hints.hpp"
#include "css/ua_stylesheet.h"
#include "html/html_parser.hpp"
#include "browser/svg_inline.hpp"
#include "browser/svg_raster.h"
#include "../UI/browser/svg_extract.h"

#include <cmath>
#include <memory>
#include <string>
#include <vector>

// Viewport size the layout engine reads (zepra_browser.cpp defines these)
int g_width = 1280;
int g_height = 800;

using namespace Zepra::WebCore;
using ZepraBrowser::LayoutBox;
using ZepraBrowser::LayoutType;

namespace {

struct StyledDoc {
    std::unique_ptr<DOMDocument> doc;
    std::unique_ptr<CSSEngine> css;

    explicit StyledDoc(const std::string& html, const std::string& authorCss = "") {
        HTMLParser parser;
        doc = parser.parse(html);
        css = std::make_unique<CSSEngine>();
        css->initialize(doc.get());
        css->addStyleSheet(ZepraUAStylesheet::getStylesheet(), StyleOrigin::UserAgent);
        if (doc->quirksMode()) css->addStyleSheet(ZepraUAStylesheet::getQuirksStylesheet(), StyleOrigin::UserAgent);
        if (!authorCss.empty()) css->addStyleSheet(authorCss, StyleOrigin::Author);
    }
    const CSSComputedStyle* style(const std::string& id) {
        return css->getComputedStyle(doc->getElementById(id));
    }
};

LayoutBox& addBox(LayoutBox& parent, LayoutType type) {
    parent.children.emplace_back();
    parent.children.back().type = type;
    return parent.children.back();
}

// A cell holding one text run; text width is 8px per character at 16px
LayoutBox& addCell(LayoutBox& row, const std::string& text, int colSpan = 1, int rowSpan = 1) {
    LayoutBox& cell = addBox(row, LayoutType::TableCell);
    cell.colSpan = colSpan;
    cell.rowSpan = rowSpan;
    LayoutBox& run = addBox(cell, LayoutType::Inline);
    run.text = text;
    return cell;
}

LayoutBox makeTable(float spacing = 0) {
    LayoutBox table;
    table.type = LayoutType::Table;
    table.boxSizing = 1;
    table.borderSpacingH = table.borderSpacingV = spacing;
    return table;
}

LayoutBox* child(LayoutBox& box, size_t index) {
    auto it = box.children.begin();
    std::advance(it, index);
    return &*it;
}

} // namespace

// ---------------------------------------------------------------------------
// Presentational hint parsers (HTML Standard)
// ---------------------------------------------------------------------------

TEST(LegacyColor, HexNamesAndJunk) {
    EXPECT_EQ(parseLegacyColor("#ff6600"), "#ff6600");
    EXPECT_EQ(parseLegacyColor("ff6600"), "#ff6600");
    EXPECT_EQ(parseLegacyColor("#f60"), "#ff6600");
    EXPECT_EQ(parseLegacyColor("Red"), "red");
    EXPECT_EQ(parseLegacyColor("chucknorris"), "#c00000");
    EXPECT_EQ(parseLegacyColor("transparent"), "");
    EXPECT_EQ(parseLegacyColor("  "), "");
}

TEST(LegacyFontSize, AbsoluteAndRelative) {
    EXPECT_EQ(parseLegacyFontSize("3"), 3);
    EXPECT_EQ(parseLegacyFontSize("+2"), 5);
    EXPECT_EQ(parseLegacyFontSize("-1"), 2);
    EXPECT_EQ(parseLegacyFontSize("9"), 7);
    EXPECT_EQ(parseLegacyFontSize("x"), 0);
}

// ---------------------------------------------------------------------------
// Default styles and hints through the cascade
// ---------------------------------------------------------------------------

TEST(DefaultStyles, TablePartsGetTableDisplay) {
    StyledDoc d("<!doctype html><table id=t><thead id=h><tr id=r><th id=th>a</th><td id=td>b</td></tr></thead></table>");
    EXPECT_EQ(d.style("t")->display, DisplayValue::Table);
    EXPECT_EQ(d.style("h")->display, DisplayValue::TableHeaderGroup);
    EXPECT_EQ(d.style("r")->display, DisplayValue::TableRow);
    EXPECT_EQ(d.style("td")->display, DisplayValue::TableCell);
    EXPECT_EQ(d.style("th")->display, DisplayValue::TableCell);
    EXPECT_FLOAT_EQ(d.style("t")->borderSpacingH, 2.0f);
    EXPECT_EQ(d.style("td")->verticalAlign, "middle");   // inherited from the row group
    EXPECT_GE(d.style("th")->fontWeight, FontWeight::Bold);
    EXPECT_EQ(d.style("th")->textAlign, TextAlign::Center);
}

TEST(DefaultStyles, HeadingMarginsResolveEm) {
    StyledDoc d("<!doctype html><h1 id=a>x</h1><p id=p>y</p>");
    EXPECT_FLOAT_EQ(d.style("a")->fontSize, 32.0f);
    EXPECT_EQ(d.style("a")->marginTop.unit, CSSLength::Unit::Px);
    EXPECT_NEAR(d.style("a")->marginTop.value, 21.44f, 0.01f);
    EXPECT_FLOAT_EQ(d.style("p")->marginTop.value, 16.0f);
}

TEST(PresentationalHints, TableAndCellAttributes) {
    StyledDoc d("<!doctype html><table id=t width=85% bgcolor=ff6600 cellspacing=0 cellpadding=3 border=1>"
                "<tr><td id=c align=right valign=top nowrap width=40>x</td></tr></table>");
    const CSSComputedStyle* t = d.style("t");
    EXPECT_EQ(t->width.unit, CSSLength::Unit::Percent);
    EXPECT_FLOAT_EQ(t->width.value, 85.0f);
    EXPECT_EQ(t->backgroundColor.r, 0xff);
    EXPECT_EQ(t->backgroundColor.g, 0x66);
    EXPECT_FLOAT_EQ(t->borderSpacingH, 0.0f);
    EXPECT_FLOAT_EQ(t->borderTopWidth, 1.0f);
    const CSSComputedStyle* c = d.style("c");
    EXPECT_EQ(c->textAlign, TextAlign::Right);
    EXPECT_EQ(c->verticalAlign, "top");
    EXPECT_EQ(c->whiteSpace, "nowrap");
    EXPECT_FLOAT_EQ(c->width.value, 40.0f);
    EXPECT_FLOAT_EQ(c->paddingLeft.value, 3.0f);   // cellpadding
    EXPECT_FLOAT_EQ(c->borderTopWidth, 1.0f);      // table border=1
}

TEST(PresentationalHints, CaptionAlignBottomIsCaptionSide) {
    StyledDoc d("<!doctype html><table id=t><caption id=a align=bottom>x</caption><caption id=b align=right>y</caption>"
                "</table><table id=u><caption id=c>z</caption><caption id=e align=top>w</caption></table>",
                "#u { caption-side: bottom; caption-side: left } #u { caption-side: left }");
    EXPECT_FALSE(d.style("e")->captionAtBottom);  // wins over what it inherits
    EXPECT_TRUE(d.style("a")->captionAtBottom);
    EXPECT_FALSE(d.style("b")->captionAtBottom);
    EXPECT_EQ(d.style("b")->textAlign, TextAlign::Right);
    EXPECT_FALSE(d.style("t")->captionAtBottom);
    EXPECT_TRUE(d.style("c")->captionAtBottom);  // inherited; "left" is not a value
}

TEST(PresentationalHints, AuthorRulesWinOverHints) {
    StyledDoc d("<!doctype html><table><tr><td id=c bgcolor=red>x</td></tr></table>",
                "td { background-color: #0000ff; }");
    EXPECT_EQ(d.style("c")->backgroundColor.b, 0xff);
    EXPECT_EQ(d.style("c")->backgroundColor.r, 0x00);
}

// CSS fill (SVG 2 §13.4) is inherited, from HTML elements too: icons are
// coloured by fill: currentcolor on a wrapper around the <svg>. The fill
// attribute is a presentational hint: under any rule, over the inherited value.
TEST(SvgFill, InheritedIntoInlineSvgAndFillAttributeIsAHint) {
    StyledDoc d("<!doctype html><div id=wrap style='fill: currentcolor'><svg id=icon><path id=shape></path>"
                "<path id=red fill='#ff0033'></path></svg></div>"
                "<svg id=plain><path id=blank></path></svg>"
                "<div class=tint><svg id=outline fill=none><g id=group></g></svg></div>"
                "<svg id=ruled fill=none><g id=inner></g></svg>"
                "<p id=html fill=red>x</p>"
                "<div style='fill: red'><div id=bad style='fill: 12px'></div>"
                "<svg id=clock><animate id=anim fill=freeze></animate></svg></div>",
                ".tint { fill: blue; } #ruled { fill: green; } #inner { fill: initial; }");
    EXPECT_EQ(d.style("wrap")->fill, "currentcolor");
    EXPECT_EQ(d.style("icon")->fill, "currentcolor");
    EXPECT_EQ(d.style("shape")->fill, "currentcolor");
    // A colour computes to the colour
    EXPECT_EQ(d.style("red")->fill, "rgb(255, 0, 51)");
    // Nothing declared: empty (the initial value, black)
    EXPECT_EQ(d.style("plain")->fill, "");
    EXPECT_EQ(d.style("blank")->fill, "");
    // The attribute beats what is inherited, and is inherited in turn
    EXPECT_EQ(d.style("outline")->fill, "none");
    EXPECT_EQ(d.style("group")->fill, "none");
    // A rule beats the attribute; initial clears it
    EXPECT_EQ(d.style("ruled")->fill, "rgb(0, 128, 0)");
    EXPECT_EQ(d.style("inner")->fill, "");
    // fill="" means nothing on an HTML element
    EXPECT_EQ(d.style("html")->fill, "");
    // A value that is no paint is passed over, and so is fill="freeze" on an
    // animation element (not a presentation attribute there)
    EXPECT_EQ(d.style("bad")->fill, "rgb(255, 0, 0)");
    EXPECT_EQ(d.style("clock")->fill, "rgb(255, 0, 0)");
    EXPECT_EQ(d.style("anim")->fill, "rgb(255, 0, 0)");
}

// The other SVG painting properties are CSS properties as well: a rule aimed
// at a shape inside an inline <svg> applies to it, the presentation
// attributes are hints below every rule, and all of them inherit (icon sets
// put fill="none" stroke="currentColor" stroke-width="2" on the <svg>).
TEST(SvgPaint, RulesAttributesAndInheritance) {
    StyledDoc d("<!doctype html><div class=btn>"
                "<svg id=s class=icon fill=none stroke=green stroke-width=2 stroke-linejoin=round>"
                "<path id=p /><circle id=c /><g id=g stroke-width=3><rect id=r class=dash fill='#00f'/></g></svg></div>"
                "<p id=out stroke=red>x</p>",
                ".icon path { fill: red } svg circle { stroke: currentColor; stroke-width: 4 } "
                ".btn { color: rgb(0, 0, 255) } "
                ".dash { stroke-dasharray: 4 2; stroke-linecap: ROUND; fill-opacity: 50%; fill-rule: evenodd; "
                "stroke-width: -1; stroke-opacity: .25; stroke-miterlimit: 2; stroke-dashoffset: 1.5px }");
    // "/>" closes an SVG element: the shapes are siblings
    EXPECT_EQ(d.doc->getElementById("c")->parentNode(), d.doc->getElementById("s"));
    EXPECT_EQ(d.doc->getElementById("g")->parentNode(), d.doc->getElementById("s"));

    const CSSComputedStyle* path = d.style("p");
    ASSERT_NE(path->svgPaint, nullptr);
    EXPECT_EQ(path->fill, "rgb(255, 0, 0)");              // the rule, over the inherited fill="none"
    EXPECT_EQ(path->svgPaint->stroke, "rgb(0, 128, 0)");  // inherited from the root's attribute
    EXPECT_EQ(path->svgPaint->strokeWidth, "2");
    EXPECT_EQ(path->svgPaint->strokeLinejoin, "round");

    const CSSComputedStyle* circle = d.style("c");
    ASSERT_NE(circle->svgPaint, nullptr);
    EXPECT_EQ(circle->fill, "none");
    EXPECT_EQ(circle->svgPaint->stroke, "currentcolor");
    EXPECT_EQ(circle->svgPaint->strokeWidth, "4");
    EXPECT_EQ(circle->color.b, 0xff);

    const CSSComputedStyle* rect = d.style("r");
    ASSERT_NE(rect->svgPaint, nullptr);
    EXPECT_EQ(rect->fill, "rgb(0, 0, 255)");
    EXPECT_EQ(rect->svgPaint->strokeWidth, "3");          // -1 is invalid: the group's value stays
    EXPECT_EQ(rect->svgPaint->strokeDasharray, "4 2");
    EXPECT_EQ(rect->svgPaint->strokeLinecap, "round");
    EXPECT_EQ(rect->svgPaint->strokeLinejoin, "round");
    EXPECT_EQ(rect->svgPaint->fillOpacity, "0.5");
    EXPECT_EQ(rect->svgPaint->strokeOpacity, "0.25");
    EXPECT_EQ(rect->svgPaint->strokeMiterlimit, "2");
    EXPECT_EQ(rect->svgPaint->strokeDashoffset, "1.5px");
    EXPECT_EQ(rect->svgPaint->fillRule, "evenodd");

    // stroke="" means nothing on an HTML element
    const CSSComputedStyle* html = d.style("out");
    EXPECT_TRUE(!html->svgPaint || html->svgPaint->stroke.empty());
}

namespace {

struct SvgPixel {
    int r, g, b, a;
};

// The inline <svg> as the browser draws it: serialized with the computed
// painting properties, rasterized into a width x height box of CSS px
struct InlineSvgImage {
    std::string text;
    int width = 0, height = 0;
    std::vector<uint8_t> rgba;

    InlineSvgImage(StyledDoc& d, const std::string& id, int w, int h, uint32_t currentColor = 0) : width(w), height(h) {
        DOMDocument* doc = d.doc.get();
        text = SvgInline::serialize(doc->getElementById(id), d.css.get(),
                                    [doc](const std::string& name) -> const DOMElement* { return doc->getElementById(name); });
        ZepraBrowser::SvgRaster::Options options;
        options.currentColor = currentColor;
        options.viewportWidth = (float)w;
        options.viewportHeight = (float)h;
        EXPECT_TRUE(ZepraBrowser::SvgRaster::rasterize(text, w, h, options, rgba)) << text;
        if (rgba.size() != (size_t)w * h * 4) rgba.assign((size_t)w * h * 4, 0);
    }
    SvgPixel at(int x, int y) const {
        const uint8_t* p = &rgba[((size_t)y * width + x) * 4];
        return {p[0], p[1], p[2], p[3]};
    }
};

void expectSvgColor(const SvgPixel& p, int r, int g, int b, const std::string& text) {
    EXPECT_NEAR(p.r, r, 3) << text;
    EXPECT_NEAR(p.g, g, 3) << text;
    EXPECT_NEAR(p.b, b, 3) << text;
    EXPECT_NEAR(p.a, 255, 3) << text;
}

}  // namespace

// What reaches the rasterizer: each shape with the values it computes to
// (.icon path { fill }, a stroke in currentColor of the button around the
// icon, a group's fill attribute, display: none on one shape)
TEST(SvgInline, ShapesAreDrawnWithWhatTheyComputeTo) {
    StyledDoc d("<!doctype html><div class=tool><svg id=s class=icon width=30 height=10 viewBox='0 0 30 10'>"
                "<path d='M0 0h10v10H0z'/><rect class=ring x=12 y=2 width=6 height=6 />"
                "<g fill='#0f0'><rect x=20 width=10 height=10 /><rect class=hide x=20 width=10 height=10 fill='#000'/></g>"
                "</svg></div>",
                ".icon path { fill: #f00 } .ring { stroke: currentColor; stroke-width: 4; fill: none } "
                ".tool { color: #00f } .hide { display: none }");
    InlineSvgImage img(d, "s", 30, 10);
    EXPECT_NE(img.text.find("viewBox=\"0 0 30 10\""), std::string::npos) << img.text;
    expectSvgColor(img.at(5, 5), 255, 0, 0, img.text);     // the rule's fill
    expectSvgColor(img.at(12, 5), 0, 0, 255, img.text);    // the ring's stroke: the button's color
    EXPECT_EQ(img.at(15, 5).a, 0) << img.text;             // fill: none inside the ring
    expectSvgColor(img.at(25, 5), 0, 255, 0, img.text);    // the group's fill; the hidden rect is not drawn
}

// CSS moves and sizes shapes: transform (once, not again from the style
// attribute), geometry properties, and dashes measured in pathLength
TEST(SvgInline, CssTransformsAndGeometryPropertiesAreDrawn) {
    StyledDoc d("<!doctype html><svg id=s width=40 height=20 viewBox='0 0 40 20'>"
                "<rect id=r width=10 height=10 fill=red style='transform: translate(20px, 5px)' transform='translate(0 10)'/>"
                "<circle class=dot cx=2 cy=2 r=1 fill=blue />"
                "<path id=p d='M0 19H40' stroke=lime stroke-width=2 pathLength=1 stroke-dasharray='0.5 1'/></svg>",
                ".dot { cx: 5px; cy: 5px; r: 4px }");
    InlineSvgImage image(d, "s", 40, 20);
    expectSvgColor(image.at(25, 10), 255, 0, 0, image.text);
    EXPECT_EQ(image.at(35, 10).a, 0) << image.text;
    EXPECT_EQ(image.at(15, 12).a, 0) << image.text;
    expectSvgColor(image.at(7, 5), 0, 0, 255, image.text);
    expectSvgColor(image.at(10, 18), 0, 255, 0, image.text);
    EXPECT_EQ(image.at(30, 18).a, 0) << image.text;
}

// <text> is drawn: placed by x, y, dy and text-anchor, in the font size and
// the fill of its presentation attributes and rules
TEST(SvgInline, TextIsDrawnAsOutlines) {
    StyledDoc d("<!doctype html><svg id=s width=120 height=60 viewBox='0 0 120 60'>"
                "<g fill=none font-size=20 font-family=sans-serif text-anchor=middle>"
                "<text id=t fill=red x=60 y=20 dy='0.5em'>HHH<tspan id=u x=20 class=b>\n HH </tspan></text></g></svg>",
                ".b { fill: #00f }");
    const std::vector<SvgGeometry::TextRun> runs = SvgGeometry::layoutText(
        d.doc->getElementById("t"), [&d](const DOMElement* e) { return d.css->getComputedStyle(const_cast<DOMElement*>(e)); },
        {0, 0, 120, 60});
    ASSERT_EQ(runs.size(), 2u);
    EXPECT_NEAR(runs[0].x + runs[0].width / 2, 60, 0.01);
    EXPECT_NEAR(runs[0].y, 30, 0.01);
    EXPECT_NEAR(runs[1].x + runs[1].width / 2, 20, 6);   // (its leading space is part of the chunk)
    if (runs[0].path.empty()) GTEST_SKIP() << "no system font";
    InlineSvgImage image(d, "s", 120, 60);
    int red = 0, blue = 0, outside = 0;
    for (int y = 0; y < 60; y++) {
        for (int x = 0; x < 120; x++) {
            const SvgPixel p = image.at(x, y);
            if (p.a < 200) continue;
            if (y < 14 || y > 31) outside++;
            else if (p.r > 200 && x > 35 && x < 85) red++;
            else if (p.b > 200 && x < 40) blue++;
        }
    }
    EXPECT_GT(red, 60) << image.text;
    EXPECT_GT(blue, 40) << image.text;
    EXPECT_EQ(outside, 0) << image.text;
}

// An icon from a sprite: <use> names a <symbol> in another <svg> of the
// page, the <svg> is sized by CSS alone and has no viewBox. The symbol fills
// the box and takes the colour around the <use>.
TEST(SvgInline, UseTakesASymbolFromAnotherSvgOfThePage) {
    StyledDoc d("<!doctype html><svg style='display:none'><symbol id=sq viewBox='0 0 10 10'>"
                "<rect width=10 height=10 fill=currentColor /></symbol></svg>"
                "<span class=a><svg id=one class=i><use href='#sq'/></svg></span>",
                ".a { color: #f00 } .i { width: 20px; height: 20px }");
    InlineSvgImage img(d, "one", 20, 20, 0xFF0000);
    EXPECT_NE(img.text.find("<symbol"), std::string::npos) << img.text;
    expectSvgColor(img.at(3, 3), 255, 0, 0, img.text);
    expectSvgColor(img.at(16, 16), 255, 0, 0, img.text);
}

// width and height of the outermost <svg> size its box, in any CSS unit
// (react-icons: width="1em" height="1em")
TEST(PresentationalHints, SvgWidthAndHeightAreTheBoxSize) {
    StyledDoc d("<!doctype html><svg id=em width=1em height=1.5em viewBox='0 0 24 24'></svg>"
                "<svg id=pct width=100% height=30></svg>"
                "<svg id=outer width=40 height=20><svg id=nested width=7 height=8></svg></svg>"
                "<svg id=bad width=auto height=-4></svg>");
    auto hint = [&](const char* id) { return presentationalHintStyle(d.doc->getElementById(id)); };
    EXPECT_NE(hint("em").find("width: 1em;"), std::string::npos) << hint("em");
    EXPECT_NE(hint("em").find("height: 1.5em;"), std::string::npos) << hint("em");
    EXPECT_NE(hint("pct").find("width: 100%;"), std::string::npos) << hint("pct");
    EXPECT_NE(hint("pct").find("height: 30px;"), std::string::npos) << hint("pct");
    EXPECT_NE(hint("outer").find("width: 40px;"), std::string::npos) << hint("outer");
    // A nested <svg>'s size is not a box's; auto and negative sizes are no lengths
    EXPECT_EQ(hint("nested"), "");
    EXPECT_EQ(hint("bad"), "");
}

// The natural size of an inline <svg>: a missing side follows the viewBox's
// ratio, sizes that are not px leave the ratio, nothing at all is 300x150
TEST(SvgSize, InlineNaturalSize) {
    HTMLParser parser;
    auto doc = parser.parse("<!doctype html><svg id=a width=30 viewBox='0 0 48 24'></svg>"
                            "<svg id=b height=30 viewBox='0,0,48,24'></svg><svg id=c viewBox='0 0 48 24'></svg>"
                            "<svg id=d width=1em height=1em viewBox='0 0 24 12'></svg><svg id=e></svg>"
                            "<svg id=f width=40 height=20 viewBox='0 0 24 24'></svg><svg id=g width=16px></svg>");
    auto size = [&](const char* id) { return ZepraBrowser::UI::getSvgDimensions(doc->getElementById(id)); };
    EXPECT_FLOAT_EQ(size("a").width, 30);
    EXPECT_FLOAT_EQ(size("a").height, 15);
    EXPECT_FLOAT_EQ(size("b").width, 60);
    EXPECT_FLOAT_EQ(size("b").height, 30);
    EXPECT_FLOAT_EQ(size("c").width, 48);
    EXPECT_FLOAT_EQ(size("c").height, 24);
    EXPECT_FLOAT_EQ(size("d").width, 24);
    EXPECT_FLOAT_EQ(size("d").height, 12);
    EXPECT_FLOAT_EQ(size("e").width, 300);
    EXPECT_FLOAT_EQ(size("e").height, 150);
    EXPECT_FLOAT_EQ(size("f").width, 40);
    EXPECT_FLOAT_EQ(size("f").height, 20);
    EXPECT_FLOAT_EQ(size("g").width, 16);
    EXPECT_FLOAT_EQ(size("g").height, 150);
}

TEST(PresentationalHints, FontAndCenter) {
    StyledDoc d("<!doctype html><center id=ce><font id=f size=5 color=#123456>x</font></center>");
    EXPECT_EQ(d.style("ce")->textAlign, TextAlign::Center);
    EXPECT_EQ(d.style("ce")->legacyAlign, 2);
    EXPECT_FLOAT_EQ(d.style("f")->fontSize, 24.0f);
    EXPECT_EQ(d.style("f")->color.b, 0x56);
    EXPECT_EQ(d.style("f")->display, DisplayValue::Inline);
}

TEST(Quirks, TablesResetTextAlign) {
    const char* body = "<div style='text-align:center'><table><tr><td id=c>x</td></tr></table></div>";
    StyledDoc quirks(body);
    EXPECT_TRUE(quirks.doc->quirksMode());
    EXPECT_NE(quirks.style("c")->textAlign, TextAlign::Center);
    StyledDoc standards(std::string("<!doctype html>") + body);
    EXPECT_FALSE(standards.doc->quirksMode());
    EXPECT_EQ(standards.style("c")->textAlign, TextAlign::Center);
}

TEST(DefaultStyles, CenterStopsAtTables) {
    StyledDoc d("<!doctype html><center><div id=d>x</div><table><tr><td id=c>x</td>"
                "<td id=a align=center>y</td></tr></table></center>");
    EXPECT_EQ(d.style("d")->textAlign, TextAlign::Center);
    EXPECT_NE(d.style("c")->textAlign, TextAlign::Center);
    EXPECT_EQ(d.style("a")->textAlign, TextAlign::Center);
}

// ---------------------------------------------------------------------------
// Cascade fixes found on the way
// ---------------------------------------------------------------------------

TEST(Cascade, EverySelectorOfAListMatches) {
    StyledDoc d("<!doctype html><p id=a>x</p><span id=b>y</span>", "p, span { color: #00ff00; }");
    EXPECT_EQ(d.style("a")->color.g, 0xff);
    EXPECT_EQ(d.style("b")->color.g, 0xff);
}

// An empty :is() or :where() matches nothing, and an empty :not() is
// invalid (GitHub's Primer CSS has ":is(){...position:absolute;width:100%}")
TEST(Cascade, EmptyFunctionalPseudoClassesMatchNothing) {
    StyledDoc d("<!doctype html><p id=a class=k>x</p>",
                ":is() { font-size: 40px; } :where( ) { color: #ff0000; } p:not() { font-size: 30px; }"
                ":is(.k, ) { color: #00ff00; } :where(p) { font-style: italic; }");
    EXPECT_FLOAT_EQ(d.style("a")->fontSize, 16.0f);
    EXPECT_EQ(d.style("a")->color.r, 0x00);
    EXPECT_EQ(d.style("a")->color.g, 0xff);
}

// clip: rect() (CSS 2.1 §11.1.2): Bing hides its skip links with
// clip: rect(1px, 1px, 1px, 1px) until they have focus
TEST(Cascade, ClipRectParses) {
    StyledDoc d("<!doctype html><a id=a>x</a><a id=b>y</a><a id=c>z</a>",
                "#a { position: absolute; clip: rect(1px, 1px, 1px, 1px); }"
                "#b { position: absolute; clip: rect(0 10px auto 2px); } #c { clip: auto; }");
    ASSERT_TRUE(d.style("a")->hasClipRect);
    EXPECT_FLOAT_EQ(d.style("a")->clipTop.value, 1.0f);
    EXPECT_FLOAT_EQ(d.style("a")->clipLeft.value, 1.0f);
    ASSERT_TRUE(d.style("b")->hasClipRect);
    EXPECT_FLOAT_EQ(d.style("b")->clipRight.value, 10.0f);
    EXPECT_TRUE(d.style("b")->clipBottom.isAuto());
    EXPECT_FLOAT_EQ(d.style("b")->clipLeft.value, 2.0f);
    EXPECT_FALSE(d.style("c")->hasClipRect);
}

TEST(Cascade, BorderShorthandReadsTheWidth) {
    StyledDoc d("<!doctype html><div id=a>x</div>", "#a { border: 2px solid #888; }");
    EXPECT_FLOAT_EQ(d.style("a")->borderTopWidth, 2.0f);
    EXPECT_EQ(d.style("a")->borderTopColor.r, 0x88);
}

TEST(Cascade, PseudoElementRulesSkipTheElement) {
    StyledDoc d("<!doctype html><div id=a>x</div>", "div::before { font-size: 4px; } div:after { color: red; }");
    EXPECT_FLOAT_EQ(d.style("a")->fontSize, 16.0f);
}

// The rule index and the ancestor filter (a restyle of Wikipedia took 400 ms)

TEST(Cascade, DescendantAndChildSelectorsNeedTheirAncestors) {
    StyledDoc d("<!doctype html><nav class='menu x'><ul><li><a id=in>x</a></li></ul></nav>"
                "<div><ul><li><a id=out>y</a></li></ul></div>",
                ".menu a { color: #00ff00; } nav > ul a { font-size: 20px; }");
    EXPECT_EQ(d.style("in")->color.g, 0xff);
    EXPECT_FLOAT_EQ(d.style("in")->fontSize, 20.0f);
    EXPECT_NE(d.style("out")->color.g, 0xff);
    EXPECT_FLOAT_EQ(d.style("out")->fontSize, 16.0f);
}

TEST(Cascade, SiblingThenDescendantSelectors) {
    // .a is the sibling of an ancestor, not an ancestor itself
    StyledDoc d("<!doctype html><div class=a></div><div class=b><span id=s class=c>x</span></div>"
                "<div class=b><span id=t class=c>y</span></div>",
                ".a + .b .c { color: #00ff00; }");
    EXPECT_EQ(d.style("s")->color.g, 0xff);
    EXPECT_NE(d.style("t")->color.g, 0xff);
}

TEST(Cascade, AncestorChecksFollowDomChanges) {
    StyledDoc d("<!doctype html><div id=p><span id=s>x</span></div>", ".on span { color: #00ff00; }");
    EXPECT_NE(d.style("s")->color.g, 0xff);
    d.doc->getElementById("p")->setAttribute("class", "on");
    d.css->invalidate();
    EXPECT_EQ(d.style("s")->color.g, 0xff);
}

TEST(Cascade, ARuleTakesItsMostSpecificMatchingGroup) {
    // "span, #s" is found through span; #s is the group that counts, and
    // it beats the later .k
    StyledDoc d("<!doctype html><span id=s class=k>x</span>",
                "span, #s { color: #00ff00; } .k { color: #ff0000; }");
    EXPECT_EQ(d.style("s")->color.g, 0xff);
    EXPECT_EQ(d.style("s")->color.r, 0x00);
}

TEST(Cascade, ARuleFoundThroughItsClassStillNeedsItsTag) {
    StyledDoc d("<!doctype html><a id=a class=ext>x</a><span id=b class=ext>y</span>", "a.ext { color: #00ff00; }");
    EXPECT_EQ(d.style("a")->color.g, 0xff);
    EXPECT_NE(d.style("b")->color.g, 0xff);
}

TEST(Cascade, NonAsciiNamesMatch) {
    StyledDoc d("<!doctype html><p id=a class='café'>x</p><div id='über'><b id=b>y</b></div>",
                ".café { color: #00ff00; } #über b { font-size: 20px; }");
    EXPECT_EQ(d.style("a")->color.g, 0xff);
    EXPECT_FLOAT_EQ(d.style("b")->fontSize, 20.0f);
}

TEST(Cascade, PseudoElementRulesStyleThePseudoElement) {
    StyledDoc d("<!doctype html><p id=a class=x>x</p><p id=b>y</p>",
                ".x::before { content: 'a'; color: #00ff00; } ::after { content: 'b'; font-size: 20px; }");
    DOMElement* a = d.doc->getElementById("a");
    EXPECT_EQ(d.css->getPseudoElementStyle(a, "before")->color.g, 0xff);
    EXPECT_NE(d.style("a")->color.g, 0xff);
    EXPECT_EQ(d.css->getPseudoElementStyle(d.doc->getElementById("b"), "before")->content, "none");
    EXPECT_FLOAT_EQ(d.css->getPseudoElementStyle(a, "after")->fontSize, 20.0f);
}

// ---------------------------------------------------------------------------
// Math functions and logical properties (Tailwind v4 output)
// ---------------------------------------------------------------------------

TEST(Cascade, RemFollowsTheRootFontSizeAndBodyInheritsIt) {
    // YouTube's html { font-size: 62.5% }: 1rem is 10px, and the body (which
    // the UA sheet gives no font of its own) inherits the root's font
    StyledDoc d("<!doctype html><html id=r><body id=y><div id=a>x</div></body></html>",
                "html { font-size: 62.5%; font-family: Roboto, Arial, sans-serif; width: 2rem; }"
                "#a { font-size: 1.4rem; width: 20rem; padding-left: 1rem; height: calc(2rem + 4px); }");
    EXPECT_FLOAT_EQ(d.style("r")->fontSize, 10.0f);
    EXPECT_FLOAT_EQ(d.style("r")->width.value, 32.0f) << "the root's own rem is the initial 16px";
    EXPECT_FLOAT_EQ(d.style("y")->fontSize, 10.0f);
    EXPECT_EQ(d.style("y")->fontFamily, "Roboto, Arial, sans-serif");
    const CSSComputedStyle* a = d.style("a");
    EXPECT_FLOAT_EQ(a->fontSize, 14.0f);
    EXPECT_FLOAT_EQ(a->width.value, 200.0f);
    EXPECT_EQ(a->width.unit, CSSLength::Unit::Px);
    EXPECT_FLOAT_EQ(a->paddingLeft.value, 10.0f);
    EXPECT_FLOAT_EQ(a->height.toPx(14, 10, 1280, 800, 0), 24.0f);
}

TEST(Cascade, FlexShorthand) {
    StyledDoc d("<!doctype html><div id=a></div><div id=b></div><div id=c></div><div id=d></div>"
                "<div id=e></div><div id=f></div><div id=g></div>",
                "#a { flex: 0 1 732px; } #b { flex: 1; } #c { flex: 2 3; } #d { flex: 300px; }"
                "#e { flex: none; } #f { flex: 1 1 0; } #g { flex: 0 1 40%; }");
    auto check = [&](const char* id, float grow, float shrink, CSSLength::Unit unit, float basis) {
        const CSSComputedStyle* s = d.style(id);
        EXPECT_FLOAT_EQ(s->flexGrow, grow) << id;
        EXPECT_FLOAT_EQ(s->flexShrink, shrink) << id;
        EXPECT_EQ(s->flexBasis.unit, unit) << id;
        if (unit != CSSLength::Unit::Auto) EXPECT_FLOAT_EQ(s->flexBasis.value, basis) << id;
    };
    check("a", 0, 1, CSSLength::Unit::Px, 732);
    // (an omitted basis is 0%, as in browsers)
    check("b", 1, 1, CSSLength::Unit::Percent, 0);
    check("c", 2, 3, CSSLength::Unit::Percent, 0);
    check("d", 1, 1, CSSLength::Unit::Px, 300);
    check("e", 0, 0, CSSLength::Unit::Auto, 0);
    check("f", 1, 1, CSSLength::Unit::Px, 0);
    check("g", 0, 1, CSSLength::Unit::Percent, 40);
}

TEST(Cascade, DisplayInitialValueAndBlockification) {
    StyledDoc d("<!doctype html><div id=f style='display:flex'><span id=i>a</span><x-y id=c>b</x-y></div>"
                "<x-z id=u>c</x-z><span id=p style='position:fixed'>d</span><em id=l style='float:left'>e</em>"
                "<span id=t style='display:inline-flex;position:absolute'>f</span><br id=b>",
                "");
    EXPECT_EQ(d.style("u")->display, DisplayValue::Inline) << "unknown and custom elements are inline";
    EXPECT_EQ(d.style("i")->display, DisplayValue::Block) << "flex items are blockified";
    EXPECT_EQ(d.style("c")->display, DisplayValue::Block);
    EXPECT_EQ(d.style("p")->display, DisplayValue::Block) << "position: fixed";
    EXPECT_EQ(d.style("l")->display, DisplayValue::Block) << "float";
    EXPECT_EQ(d.style("t")->display, DisplayValue::Flex);
    EXPECT_EQ(d.style("b")->display, DisplayValue::Inline);
    EXPECT_EQ(d.style("f")->display, DisplayValue::Flex);
}

TEST(MathFunctions, CalcKeepsAUniformUnitAndMixesTheRest) {
    // Tailwind's spacing scale: --spacing times a number
    StyledDoc d("<!doctype html><div id=a><p id=b>x</p></div>",
                ":root, :host { --spacing: .25rem; }"
                "#a { height: calc(var(--spacing) * 6); padding-inline: calc(var(--spacing) * 6);"
                "     width: calc(100% - 20px); margin-top: calc(1rem + 4px); }"
                "#b { padding: calc(1px + 1px) 0; line-height: calc(2 / 1.5); }");
    const CSSComputedStyle* a = d.style("a");
    // rem is absolute once the root's font size is known: computed as px
    EXPECT_EQ(a->height.unit, CSSLength::Unit::Px);
    EXPECT_FLOAT_EQ(a->height.value, 24.0f);
    // Font-relative paddings are resolved against the element's font size
    EXPECT_EQ(a->paddingLeft.unit, CSSLength::Unit::Px);
    EXPECT_FLOAT_EQ(a->paddingLeft.value, 24.0f);
    EXPECT_FLOAT_EQ(a->paddingRight.value, 24.0f);
    // A percentage with a px part keeps both
    EXPECT_EQ(a->width.unit, CSSLength::Unit::Percent);
    EXPECT_FLOAT_EQ(a->width.value, 100.0f);
    EXPECT_FLOAT_EQ(a->width.pxOffset, -20.0f);
    EXPECT_FLOAT_EQ(a->width.toPx(16, 16, 1280, 800, 500), 480.0f);
    EXPECT_FLOAT_EQ(a->marginTop.value, 20.0f);
    // A function's spaces don't split a shorthand
    const CSSComputedStyle* b = d.style("b");
    EXPECT_FLOAT_EQ(b->paddingTop.value, 2.0f);
    EXPECT_FLOAT_EQ(b->paddingRight.value, 0.0f);
    EXPECT_NEAR(b->lineHeight, 1.3333f, 0.001f);
}

TEST(MathFunctions, ClampMinMaxCompareInPx) {
    // 10vw of the 1280px media environment is 128px, between 4rem and 9.5rem
    StyledDoc d("<!doctype html><h1 id=a>x</h1><div id=b>y</div>",
                "#a { font-size: clamp(4rem, 10vw, 9.5rem); }"
                "#b { width: max(10px, 1rem); min-width: min(5px, 1em); height: min(10%, 20px); }");
    EXPECT_FLOAT_EQ(d.style("a")->fontSize, 128.0f);
    EXPECT_FLOAT_EQ(d.style("b")->width.value, 16.0f);
    EXPECT_EQ(d.style("b")->width.unit, CSSLength::Unit::Px);
    EXPECT_FLOAT_EQ(d.style("b")->minWidth.value, 5.0f);
    // A percentage is compared with a length once its base is known
    EXPECT_FALSE(d.style("b")->height.isAuto());
    EXPECT_FLOAT_EQ(d.style("b")->height.toPx(16, 16, 1280, 800, 100), 10.0f);
    EXPECT_FLOAT_EQ(d.style("b")->height.toPx(16, 16, 1280, 800, 500), 20.0f);
}

// An invalid declaration is dropped: the value before it, or the initial one, stays
TEST(MathFunctions, InvalidExpressionsFallBack) {
    StyledDoc d("<!doctype html><div id=a>x</div>",
                "#a { width: calc(1px + 2); height: calc(1px * 2px); margin-top: calc(10px / 0); "
                "     padding-top: calc(1px +); }");
    EXPECT_TRUE(d.style("a")->width.isAuto());
    EXPECT_TRUE(d.style("a")->height.isAuto());
    EXPECT_FLOAT_EQ(d.style("a")->marginTop.value, 0);
    EXPECT_FALSE(d.style("a")->marginTop.isAuto());
    EXPECT_FLOAT_EQ(d.style("a")->paddingTop.value, 0);
    EXPECT_FALSE(d.style("a")->paddingTop.isAuto());
}

TEST(Lengths, ScientificNotationAndHugeValuesAreClamped) {
    // Tailwind's rounded-full; 1e99 used to throw out of std::stof
    StyledDoc d("<!doctype html><div id=a>x</div><div id=b>y</div>",
                "#a { border-radius: 3.40282e38px; width: 1e2px; }"
                "#b { height: 1e99px; width: 2.5E1px; }");
    EXPECT_FLOAT_EQ(d.style("a")->borderTopLeftRadius, 16777216.0f);
    EXPECT_FLOAT_EQ(d.style("a")->width.value, 100.0f);
    EXPECT_FLOAT_EQ(d.style("b")->height.value, 16777216.0f);
    EXPECT_FLOAT_EQ(d.style("b")->width.value, 25.0f);
}

TEST(LogicalProperties, MapToPhysicalSidesForHorizontalLtr) {
    StyledDoc d("<!doctype html><nav id=a>x</nav><div id=b>y</div>",
                "#a { padding-inline: 24px; padding-block: 20px 4px; margin-inline: auto; "
                "     inset-inline-start: 3px; border-inline: 2px solid #888; inline-size: 50%; }"
                "#b { margin-block-start: 7px; border-block-end-width: 5px; border-block-end-style: solid;"
                "     max-block-size: 10px; margin-inline: 1px 2px; }");
    const CSSComputedStyle* a = d.style("a");
    EXPECT_FLOAT_EQ(a->paddingLeft.value, 24.0f);
    EXPECT_FLOAT_EQ(a->paddingRight.value, 24.0f);
    EXPECT_FLOAT_EQ(a->paddingTop.value, 20.0f);
    EXPECT_FLOAT_EQ(a->paddingBottom.value, 4.0f);
    EXPECT_TRUE(a->marginLeft.isAuto());
    EXPECT_TRUE(a->marginRight.isAuto());
    EXPECT_FLOAT_EQ(a->left.value, 3.0f);
    EXPECT_FLOAT_EQ(a->borderLeftWidth, 2.0f);
    EXPECT_FLOAT_EQ(a->borderRightWidth, 2.0f);
    EXPECT_EQ(a->borderLeftStyle, BorderStyle::Solid);
    EXPECT_FLOAT_EQ(a->borderTopWidth, 0.0f);
    EXPECT_EQ(a->width.unit, CSSLength::Unit::Percent);
    const CSSComputedStyle* b = d.style("b");
    EXPECT_FLOAT_EQ(b->marginTop.value, 7.0f);
    EXPECT_FLOAT_EQ(b->borderBottomWidth, 5.0f);
    EXPECT_FLOAT_EQ(b->maxHeight.value, 10.0f);
    EXPECT_FLOAT_EQ(b->marginLeft.value, 1.0f);
    EXPECT_FLOAT_EQ(b->marginRight.value, 2.0f);
}

// ---------------------------------------------------------------------------
// Table layout (CSS 2.1 §17)
// ---------------------------------------------------------------------------

TEST(TableLayout, AutoWidthShrinksToContent) {
    LayoutBox table = makeTable(2);
    LayoutBox& row = addBox(table, LayoutType::TableRow);
    addCell(row, "abcd");      // 32px
    addCell(row, "abcdefgh");  // 64px
    ZepraBrowser::layoutBlock(table, 1000, 0);
    EXPECT_FLOAT_EQ(table.width, 32 + 64 + 3 * 2);
    EXPECT_FLOAT_EQ(child(row, 0)->width, 32);
    EXPECT_FLOAT_EQ(child(row, 1)->x, 2 + 32 + 2 - 2);  // relative to the row, which starts at the first column
}

// A table with a 5px border around one 100 x 30 cell, and a caption
LayoutBox makeCaptioned(const std::string& text, bool bottom) {
    LayoutBox table = makeTable(0);
    table.borderTop = table.borderRight = table.borderBottom = table.borderLeft = 5;
    LayoutBox& cap = addBox(table, LayoutType::TableCaption);
    cap.captionAtBottom = bottom;
    if (!text.empty()) addBox(cap, LayoutType::Inline).text = text;
    LayoutBox& cell = addBox(addBox(table, LayoutType::TableRow), LayoutType::TableCell);
    LayoutBox& block = addBox(cell, LayoutType::Block);
    block.cssWidth = ZepraBrowser::LayoutLength::px(100);
    block.cssHeight = ZepraBrowser::LayoutLength::px(30);
    return table;
}

// The numbers in these are Chrome's
TEST(TableLayout, CaptionsAreOutsideTheBorder) {
    for (bool bottom : {false, true}) {
        LayoutBox table = makeCaptioned("", bottom);
        LayoutBox& cap = *child(table, 0);
        cap.cssHeight = ZepraBrowser::LayoutLength::px(20);
        ZepraBrowser::layoutBlock(table, 400, 0);
        EXPECT_FLOAT_EQ(table.width, 110);
        EXPECT_FLOAT_EQ(table.height, 60);
        EXPECT_FLOAT_EQ(cap.x, 0);
        EXPECT_FLOAT_EQ(cap.y, bottom ? 40 : 0);
        EXPECT_FLOAT_EQ(cap.width, 110);
        EXPECT_FLOAT_EQ(cap.height, 20);
        EXPECT_FLOAT_EQ(child(table, 1)->y, bottom ? 5 : 25);
        EXPECT_FLOAT_EQ(table.captionTop, bottom ? 0 : 20);
        EXPECT_FLOAT_EQ(table.captionBottom, bottom ? 20 : 0);
        EXPECT_EQ(cap.type, LayoutType::TableCaption);
    }
}

TEST(TableLayout, CaptionWrapsToTheTableButKeepsItsLongestWord) {
    LayoutBox wraps = makeCaptioned("some long words that wrap here inside", true);
    ZepraBrowser::layoutBlock(wraps, 400, 0);
    EXPECT_FLOAT_EQ(wraps.width, 110);
    EXPECT_GT(child(wraps, 0)->height, 40);

    const std::string word(25, 'x');  // 200px
    LayoutBox wide = makeCaptioned(word, false);
    ZepraBrowser::layoutBlock(wide, 400, 0);
    EXPECT_FLOAT_EQ(wide.width, 200);

    LayoutBox given = makeCaptioned(word, false);  // also wider than a given width
    given.cssWidth = ZepraBrowser::LayoutLength::px(120);
    given.tableLayoutFixed = true;
    ZepraBrowser::layoutBlock(given, 400, 0);
    EXPECT_FLOAT_EQ(given.width, 200);
}

TEST(TableLayout, CaptionsKeepTheirPlaceInATableSizedByItsContainer) {
    using ZepraBrowser::LayoutLength;
    auto captioned = [](float height) {
        LayoutBox table = makeCaptioned("", true);
        child(table, 0)->cssHeight = LayoutLength::px(20);
        if (height > 0) table.cssHeight = LayoutLength::px(height);
        return table;
    };
    // Stretched in a row, and grown in a column
    for (bool column : {false, true}) {
        LayoutBox flex;
        flex.type = LayoutType::Flex;
        flex.flexDirection = column ? 1 : 0;
        flex.cssHeight = LayoutLength::px(150);
        flex.children.push_back(captioned(0));
        LayoutBox& table = flex.children.back();
        if (column) table.flexGrow = 1;
        ZepraBrowser::layoutBlock(flex, 400, 0);
        EXPECT_FLOAT_EQ(table.height, 150) << column;
        EXPECT_FLOAT_EQ(child(table, 0)->y, 130) << column;
    }
    // A height is the grid's; one from the container is the whole table's
    LayoutBox column;
    column.type = LayoutType::Flex;
    column.flexDirection = 1;
    column.children.push_back(captioned(80));
    ZepraBrowser::layoutBlock(column, 400, 0);
    EXPECT_FLOAT_EQ(column.children.back().height, 100);
    EXPECT_FLOAT_EQ(child(column.children.back(), 0)->y, 80);
    // No lower than its content
    LayoutBox low = captioned(0);
    ZepraBrowser::layoutBoxAtSize(low, 110, 30);
    EXPECT_FLOAT_EQ(low.height, 60);
    EXPECT_FLOAT_EQ(child(low, 0)->y, 40);
    // The caption's longest word holds a float open past its width
    LayoutBox given = makeCaptioned(std::string(25, 'x'), false);
    given.cssWidth = LayoutLength::px(120);
    ZepraBrowser::layoutAtomicInline(given, 400);
    EXPECT_FLOAT_EQ(given.width, 200);
}

TEST(TableLayout, NegativeCaptionMarginsAndRightToLeft) {
    using ZepraBrowser::LayoutLength;
    LayoutBox hidden = makeCaptioned("", false);
    LayoutBox& cap = *child(hidden, 0);
    cap.cssWidth = cap.cssHeight = LayoutLength::px(1);
    cap.marginTop = cap.marginRight = cap.marginBottom = cap.marginLeft = -1;
    ZepraBrowser::layoutBlock(hidden, 400, 0);
    EXPECT_FLOAT_EQ(hidden.height, 39);
    EXPECT_FLOAT_EQ(child(hidden, 1)->y, 4);

    LayoutBox rtl = makeCaptioned("", false);
    rtl.rtl = true;
    child(rtl, 0)->cssWidth = LayoutLength::px(50);
    child(rtl, 0)->cssHeight = LayoutLength::px(20);
    ZepraBrowser::layoutBlock(rtl, 400, 0);
    EXPECT_FLOAT_EQ(child(rtl, 0)->x, 60);

    LayoutBox percent = makeCaptioned("ab", false);
    child(percent, 0)->cssMargin[1] = child(percent, 0)->cssMargin[3] = LayoutLength::pct(10);
    ZepraBrowser::layoutBlock(percent, 1000, 0);
    EXPECT_FLOAT_EQ(percent.width, 110);
    EXPECT_FLOAT_EQ(child(percent, 0)->x, 11);
}

TEST(TableLayout, CaptionMarginsWidthAndTheTablesHeight) {
    LayoutBox table = makeCaptioned("", false);
    LayoutBox& cap = *child(table, 0);
    cap.cssHeight = ZepraBrowser::LayoutLength::px(20);
    cap.marginTop = 3; cap.marginRight = 7; cap.marginBottom = 9; cap.marginLeft = 7;
    ZepraBrowser::layoutBlock(table, 400, 0);
    EXPECT_FLOAT_EQ(cap.x, 7);
    EXPECT_FLOAT_EQ(cap.y, 3);
    EXPECT_FLOAT_EQ(cap.width, 96);
    EXPECT_FLOAT_EQ(child(table, 1)->y, 37);
    EXPECT_FLOAT_EQ(table.height, 72);

    LayoutBox high = makeCaptioned("", false);
    child(high, 0)->cssHeight = ZepraBrowser::LayoutLength::px(20);
    child(high, 0)->cssWidth = ZepraBrowser::LayoutLength::px(50);
    high.cssHeight = ZepraBrowser::LayoutLength::px(80);  // the grid's: the caption comes on top
    ZepraBrowser::layoutBlock(high, 400, 0);
    EXPECT_FLOAT_EQ(child(high, 0)->width, 50);
    EXPECT_FLOAT_EQ(high.height, 100);
}

TEST(TableLayout, ColumnsAlignAcrossRows) {
    LayoutBox table = makeTable(0);
    LayoutBox& r1 = addBox(table, LayoutType::TableRow);
    addCell(r1, "1.");
    addCell(r1, "A long title here");
    LayoutBox& r2 = addBox(table, LayoutType::TableRow);
    addCell(r2, "10.");
    addCell(r2, "short");
    ZepraBrowser::layoutBlock(table, 1000, 0);
    EXPECT_FLOAT_EQ(child(r1, 1)->x, child(r2, 1)->x);
    EXPECT_FLOAT_EQ(child(r1, 0)->width, 24);  // widest rank, "10."
    EXPECT_FLOAT_EQ(r2.y, r1.y + r1.height);
}

TEST(TableLayout, SpecifiedWidthSpreadsToAutoColumns) {
    LayoutBox table = makeTable(0);
    table.cssWidth = ZepraBrowser::LayoutLength::pct(50);
    LayoutBox& row = addBox(table, LayoutType::TableRow);
    LayoutBox& fixed = addCell(row, "ab");
    fixed.cssWidth = ZepraBrowser::LayoutLength::px(100);
    addCell(row, "x");
    ZepraBrowser::layoutBlock(table, 800, 0);
    EXPECT_FLOAT_EQ(table.width, 400);
    EXPECT_FLOAT_EQ(child(row, 0)->width, 100);
    EXPECT_FLOAT_EQ(child(row, 1)->width, 300);
}

TEST(TableLayout, ColspanAndRowspan) {
    LayoutBox table = makeTable(0);
    LayoutBox& group = addBox(table, LayoutType::TableRowGroup);
    LayoutBox& r1 = addBox(group, LayoutType::TableRow);
    addCell(r1, "header spanning two", 2);
    LayoutBox& r2 = addBox(group, LayoutType::TableRow);
    LayoutBox& tall = addCell(r2, "tall", 1, 2);
    addCell(r2, "b1");
    LayoutBox& r3 = addBox(group, LayoutType::TableRow);
    LayoutBox& b2 = addCell(r3, "b2");
    ZepraBrowser::layoutBlock(table, 1000, 0);
    // The spanning header sets the table width; the rowspan cell covers both rows
    EXPECT_FLOAT_EQ(table.width, 19 * 8);
    EXPECT_FLOAT_EQ(tall.height, r2.height + r3.height);
    // b2 lands in the second column, beside the rowspan cell
    EXPECT_FLOAT_EQ(b2.x, child(r2, 1)->x);
}

TEST(TableLayout, VerticalAlignMiddle) {
    LayoutBox table = makeTable(0);
    LayoutBox& row = addBox(table, LayoutType::TableRow);
    row.cssHeight = ZepraBrowser::LayoutLength::px(60);
    LayoutBox& cell = addCell(row, "mid");
    cell.verticalAlign = 2;
    ZepraBrowser::layoutBlock(table, 1000, 0);
    EXPECT_FLOAT_EQ(row.height, 60);
    float textH = 16 + 4;
    EXPECT_FLOAT_EQ(cell.children.front().y, (60 - textH) / 2);
}

TEST(TableLayout, FixedLayoutUsesFirstRow) {
    LayoutBox table = makeTable(0);
    table.tableLayoutFixed = true;
    table.cssWidth = ZepraBrowser::LayoutLength::px(300);
    LayoutBox& row = addBox(table, LayoutType::TableRow);
    LayoutBox& first = addCell(row, "a very long first cell that would be wide");
    first.cssWidth = ZepraBrowser::LayoutLength::px(60);
    addCell(row, "b");
    addCell(row, "c");
    ZepraBrowser::layoutBlock(table, 1000, 0);
    EXPECT_FLOAT_EQ(child(row, 0)->width, 60);
    EXPECT_FLOAT_EQ(child(row, 1)->width, 120);
    EXPECT_FLOAT_EQ(child(row, 2)->width, 120);
}

TEST(TableLayout, EmptyRowKeepsItsHeight) {
    LayoutBox table = makeTable(0);
    LayoutBox& spacer = addBox(table, LayoutType::TableRow);
    spacer.cssHeight = ZepraBrowser::LayoutLength::px(10);
    LayoutBox& row = addBox(table, LayoutType::TableRow);
    addCell(row, "x");
    ZepraBrowser::layoutBlock(table, 1000, 0);
    EXPECT_FLOAT_EQ(row.y, 10);
}

// ---------------------------------------------------------------------------
// Flex alignment, image sizing and repeatable layout
// ---------------------------------------------------------------------------

using ZepraBrowser::LayoutLength;

LayoutBox makeFlex(int direction, int alignItems) {
    LayoutBox flex;
    flex.type = LayoutType::Flex;
    flex.flexDirection = direction;
    flex.alignItems = alignItems;
    flex.boxSizing = 1;
    return flex;
}

// border-box sizes never go below the padding and borders (CSS Sizing 3
// §3.3): the pointers drawn with the borders of a 0 x 0 box
TEST(BoxSizing, BorderBoxKeepsItsPaddingAndBorders) {
    LayoutBox root;
    LayoutBox& pointer = addBox(root, LayoutType::Block);
    pointer.boxSizing = 1;
    pointer.cssWidth = pointer.cssHeight = LayoutLength::px(0);
    pointer.borderLeft = pointer.borderRight = pointer.borderBottom = 5;
    LayoutBox& button = addBox(root, LayoutType::Block);
    button.boxSizing = 1;
    button.cssHeight = LayoutLength::px(50);
    button.cssMaxHeight = LayoutLength::px(4);
    button.paddingTop = button.paddingBottom = 10;
    ZepraBrowser::layoutBlock(root, 800, 0);
    EXPECT_FLOAT_EQ(child(root, 0)->width, 10);
    EXPECT_FLOAT_EQ(child(root, 0)->height, 5);
    EXPECT_FLOAT_EQ(child(root, 1)->y, 5);
    EXPECT_FLOAT_EQ(child(root, 1)->height, 20);
}

LayoutBox& addImage(LayoutBox& parent, float naturalW, float naturalH) {
    LayoutBox& img = addBox(parent, LayoutType::InlineBlock);
    img.isImage = true;
    img.naturalWidth = naturalW;
    img.naturalHeight = naturalH;
    return img;
}

// A percentage height in a flex container is of its height, for a picture as
// for any item, and its aspect-ratio does not override it
TEST(FlexPercentHeights, PictureTakesTheContainersHeight) {
    for (int direction : {0, 1}) {
        LayoutBox flex = makeFlex(direction, 0);
        flex.cssHeight = LayoutLength::px(187);
        LayoutBox& img = addImage(flex, 300, 400);
        img.cssWidth = img.cssHeight = LayoutLength::pct(100);
        img.aspectRatio = 0.75f;
        ZepraBrowser::layoutBlock(flex, 276, 0);
        EXPECT_FLOAT_EQ(child(flex, 0)->width, 276) << direction;
        EXPECT_FLOAT_EQ(child(flex, 0)->height, 187) << direction;
        // Its width follows from that height when it is auto
        LayoutBox row = makeFlex(direction, 2);
        row.cssHeight = LayoutLength::px(80);
        addImage(row, 300, 400).cssHeight = LayoutLength::pct(50);
        ZepraBrowser::layoutBlock(row, 276, 0);
        EXPECT_FLOAT_EQ(child(row, 0)->height, 40) << direction;
        EXPECT_FLOAT_EQ(child(row, 0)->width, 30) << direction;
        // Of an auto height it is auto
        LayoutBox open = makeFlex(direction, 2);
        addImage(open, 30, 40).cssHeight = LayoutLength::pct(100);
        ZepraBrowser::layoutBlock(open, 276, 0);
        EXPECT_FLOAT_EQ(child(open, 0)->height, 40) << direction;
    }
}

// height: 100% of an auto height is auto: what is inside keeps the height of
// its content instead of sharing a height out
TEST(FlexPercentHeights, OfAnAutoHeightIsNotDefinite) {
    LayoutBox outer = makeFlex(1, 0);
    LayoutBox& full = addBox(outer, LayoutType::Flex);
    full.flexDirection = 1;
    full.boxSizing = 1;
    full.cssHeight = LayoutLength::pct(100);
    for (float h : {187.0f, 44.0f}) {
        LayoutBox& part = addBox(full, LayoutType::Block);
        part.flexGrow = 1;
        part.flexBasis = LayoutLength::pct(0);
        part.cssMinHeight = LayoutLength::px(0);
        addBox(part, LayoutType::Block).cssHeight = LayoutLength::px(h);
    }
    ZepraBrowser::layoutBlock(outer, 276, 0);
    LayoutBox& laid = *child(outer, 0);
    EXPECT_FLOAT_EQ(laid.height, 231);
    EXPECT_FLOAT_EQ(child(laid, 0)->height, 187);
    EXPECT_FLOAT_EQ(child(laid, 1)->height, 44);
}

// height: 100% on an image or canvas that stands in a line (CSS 2.1 §10.5)
TEST(ReplacedLayout, PercentageHeightOfAnInlineImage) {
    LayoutBox block;
    block.type = LayoutType::Block;
    block.cssWidth = LayoutLength::px(200);
    block.cssHeight = LayoutLength::px(300);
    LayoutBox& image = addImage(block, 300, 150);
    image.cssWidth = LayoutLength::pct(100);
    image.cssHeight = LayoutLength::pct(100);
    ZepraBrowser::layoutBlock(block, 800, 0);
    EXPECT_FLOAT_EQ(image.width, 200);
    EXPECT_FLOAT_EQ(image.height, 300);
    EXPECT_TRUE(image.cssHeight.isPercent());

    // Without a height to take it of, it is auto
    LayoutBox open;
    open.type = LayoutType::Block;
    open.cssWidth = LayoutLength::px(200);
    LayoutBox& other = addImage(open, 300, 150);
    other.cssWidth = LayoutLength::pct(100);
    other.cssHeight = LayoutLength::pct(100);
    ZepraBrowser::layoutBlock(open, 800, 0);
    EXPECT_FLOAT_EQ(other.height, 100);
}

TEST(AbsoluteLayout, InsetsStretchAnAutoSizedBox) {
    LayoutBox parent;
    parent.type = LayoutType::Block;
    parent.positionType = 1;
    parent.cssWidth = LayoutLength::px(120);
    parent.cssHeight = LayoutLength::px(80);
    parent.borderLeft = parent.borderTop = 2;
    parent.paddingLeft = parent.paddingTop = 10;
    parent.boxSizing = 1;
    LayoutBox& cover = addBox(parent, LayoutType::Block);
    cover.positionType = 2;
    cover.cssTop = cover.cssRight = cover.cssBottom = cover.cssLeft = LayoutLength::px(0);
    LayoutBox& inset = addBox(parent, LayoutType::Block);
    inset.positionType = 2;
    inset.cssTop = LayoutLength::px(5);
    inset.cssBottom = LayoutLength::px(15);
    inset.cssLeft = LayoutLength::px(4);
    inset.cssRight = LayoutLength::px(6);
    inset.paddingLeft = 3;  // content-box: the padding stays inside the stretched size
    ZepraBrowser::layoutBlock(parent, 1000, 0);
    // inset: 0 covers the padding box (inside the border, over the padding)
    EXPECT_FLOAT_EQ(cover.x, 2);
    EXPECT_FLOAT_EQ(cover.y, 2);
    EXPECT_FLOAT_EQ(cover.width, 118);
    EXPECT_FLOAT_EQ(cover.height, 78);
    EXPECT_FLOAT_EQ(inset.x, 6);
    EXPECT_FLOAT_EQ(inset.y, 7);
    EXPECT_FLOAT_EQ(inset.width, 108);
    EXPECT_FLOAT_EQ(inset.height, 58);
    // The specified (auto) sizes are kept for the next layout pass
    EXPECT_FALSE(cover.cssWidth.isSet() && !cover.cssWidth.isAuto());
}

TEST(FlexLayout, IndefiniteColumnLeavesNoFreeSpace) {
    // A column with an auto height is as tall as its items: flex-grow and
    // justify-content: center have nothing to distribute (it used a
    // 999999px placeholder height for that, so items grew to ~1e6 px)
    LayoutBox flex = makeFlex(1, 0);
    flex.justifyContent = 2;
    LayoutBox& fixed = addBox(flex, LayoutType::Block);
    fixed.cssHeight = LayoutLength::px(30);
    LayoutBox& grow = addBox(flex, LayoutType::Block);
    grow.flexGrow = 1;
    grow.flexBasis = LayoutLength::px(0);
    addBox(grow, LayoutType::Inline).text = "x";
    ZepraBrowser::layoutBlock(flex, 600, 0);
    EXPECT_FLOAT_EQ(fixed.y, 0);
    EXPECT_FLOAT_EQ(grow.y, 30);
    EXPECT_LT(grow.height, 40) << "keeps its content height";
    EXPECT_LT(flex.height, 80);
}

// CSS Flexbox §7.2.3: a percentage basis is of the container's height, and
// `content` when that is auto, whatever the item's own height
TEST(FlexLayout, PercentageBasisInAColumn) {
    LayoutBox flex = makeFlex(1, 0);
    LayoutBox& item = addBox(flex, LayoutType::Block);
    item.flexGrow = 1;
    item.flexBasis = LayoutLength::pct(0);
    item.cssHeight = LayoutLength::px(187);
    addBox(item, LayoutType::Block).cssHeight = LayoutLength::px(300);
    LayoutBox& clipped = addBox(flex, LayoutType::Block);   // min-height: 0
    clipped.flexGrow = 1;
    clipped.flexBasis = LayoutLength::pct(0);
    clipped.cssMinHeight = LayoutLength::px(0);
    addBox(clipped, LayoutType::Block).cssHeight = LayoutLength::px(40);
    ZepraBrowser::layoutBlock(flex, 200, 0);
    EXPECT_FLOAT_EQ(item.height, 300);
    EXPECT_FLOAT_EQ(clipped.height, 40);
    EXPECT_FLOAT_EQ(flex.height, 340);
    flex.cssHeight = LayoutLength::px(800);
    ZepraBrowser::layoutBlock(flex, 200, 0);
    EXPECT_FLOAT_EQ(item.height, 400);
    EXPECT_FLOAT_EQ(clipped.height, 400);
}

TEST(FlexLayout, FlexedColumnItemIsDefiniteForItsChildren) {
    // height: 400px column > empty spacer + flex: 1 column > header + flex: 1
    LayoutBox outer = makeFlex(1, 0);
    outer.cssHeight = LayoutLength::px(400);
    LayoutBox& spacer = addBox(outer, LayoutType::Block);
    LayoutBox& middle = addBox(outer, LayoutType::Flex);
    middle.flexDirection = 1;
    middle.flexGrow = 1;
    middle.flexBasis = LayoutLength::px(0);
    LayoutBox& head = addBox(middle, LayoutType::Block);
    head.cssHeight = LayoutLength::px(20);
    LayoutBox& inner = addBox(middle, LayoutType::Block);
    inner.flexGrow = 1;
    inner.flexBasis = LayoutLength::px(0);
    inner.overflowY = 2;
    ZepraBrowser::layoutBlock(outer, 300, 0);
    EXPECT_FLOAT_EQ(spacer.height, 0) << "an empty item takes no space";
    EXPECT_FLOAT_EQ(middle.height, 400);
    EXPECT_FLOAT_EQ(inner.y, 20);
    EXPECT_FLOAT_EQ(inner.height, 380);
}

TEST(AbsoluteLayout, PercentageHeightsResolveAgainstDefiniteContainingBlocks) {
    // position: relative; height: 300px > absolute top/bottom > height: 100%
    LayoutBox parent;
    parent.type = LayoutType::Block;
    parent.positionType = 1;
    parent.cssHeight = LayoutLength::px(300);
    LayoutBox& abs = addBox(parent, LayoutType::Block);
    abs.positionType = 2;
    abs.cssTop = LayoutLength::px(10);
    abs.cssBottom = LayoutLength::px(20);
    LayoutBox& full = addBox(abs, LayoutType::Block);
    full.cssHeight = LayoutLength::pct(100);
    LayoutBox& half = addBox(parent, LayoutType::Block);
    half.cssHeight = LayoutLength::pct(50);
    LayoutBox& autoParent = addBox(parent, LayoutType::Block);
    LayoutBox& indefinite = addBox(autoParent, LayoutType::Block);
    indefinite.cssHeight = LayoutLength::pct(50);
    addBox(indefinite, LayoutType::Inline).text = "x";
    ZepraBrowser::layoutBlock(parent, 400, 0);
    EXPECT_FLOAT_EQ(abs.height, 270);
    EXPECT_FLOAT_EQ(full.height, 270);
    EXPECT_FLOAT_EQ(half.height, 150);
    EXPECT_GT(indefinite.height, 0) << "a percentage of an auto height behaves as auto";
    EXPECT_TRUE(half.cssHeight.isPercent()) << "the specified percentage is kept for the next pass";
}

TEST(AbsoluteLayout, FixedInsetHeightReachesAbsoluteChildren) {
    // YouTube's guide drawer: fixed top/bottom > absolute top:0;bottom:0
    ZepraBrowser::setLayoutViewport(1000, 600);
    LayoutBox root;
    root.type = LayoutType::Block;
    LayoutBox& fixed = addBox(root, LayoutType::Block);
    fixed.positionType = 3;
    fixed.cssTop = LayoutLength::px(56);
    fixed.cssBottom = LayoutLength::px(0);
    fixed.cssWidth = LayoutLength::px(240);
    LayoutBox& inner = addBox(fixed, LayoutType::Block);
    inner.positionType = 2;
    inner.cssTop = inner.cssBottom = LayoutLength::px(0);
    ZepraBrowser::layoutBlock(root, 1000, 0);
    EXPECT_FLOAT_EQ(fixed.height, 544);
    EXPECT_FLOAT_EQ(inner.height, 544);
    EXPECT_FALSE(fixed.cssHeight.isSet() && !fixed.cssHeight.isAuto()) << "the auto height is kept";
    ZepraBrowser::setLayoutViewport(0, 0);
}

TEST(FlexLayout, TextAlignDoesNotMoveCentredItemsAgain) {
    // display: flex; justify-content: center; text-align: center
    LayoutBox flex = makeFlex(0, 3);
    flex.justifyContent = 2;
    flex.textAlign = 1;
    flex.cssWidth = LayoutLength::px(110);
    LayoutBox& run = addBox(flex, LayoutType::Inline);
    run.text = "1px red";  // 7 bytes: 28px at 8px per byte
    run.fontSize = 8;
    ZepraBrowser::layoutBlock(flex, 1000, 0);
    EXPECT_FLOAT_EQ(run.x, (110 - 28) / 2.0f);
}

TEST(FlexLayout, ColumnAlignCenterCentresHorizontally) {
    LayoutBox flex = makeFlex(1, 3);
    LayoutBox& item = addBox(flex, LayoutType::Block);
    addBox(item, LayoutType::Inline).text = "abcdefghij";  // 80px
    ZepraBrowser::layoutBlock(flex, 1000, 0);
    EXPECT_FLOAT_EQ(item.width, 80);
    EXPECT_FLOAT_EQ(item.x, (1000 - 80) / 2.0f);
}

TEST(FlexLayout, ColumnStretchFillsTheWidth) {
    LayoutBox flex = makeFlex(1, 0);
    LayoutBox& item = addBox(flex, LayoutType::Block);
    addBox(item, LayoutType::Inline).text = "abcdefghij";
    ZepraBrowser::layoutBlock(flex, 1000, 0);
    EXPECT_FLOAT_EQ(item.width, 1000);
    EXPECT_FLOAT_EQ(item.x, 0);
}

TEST(FlexLayout, RowAlignCenterUsesTheMinHeight) {
    LayoutBox flex = makeFlex(0, 3);
    flex.cssMinHeight = LayoutLength::px(48);
    flex.paddingTop = flex.paddingBottom = 8;
    LayoutBox& item = addBox(flex, LayoutType::Block);
    item.cssWidth = item.cssHeight = LayoutLength::px(24);
    ZepraBrowser::layoutBlock(flex, 600, 0);
    EXPECT_FLOAT_EQ(flex.height, 48);
    EXPECT_FLOAT_EQ(item.y, 8 + (32 - 24) / 2.0f);
}

TEST(FlexLayout, GrownItemLaysOutItsContentAtItsWidth) {
    LayoutBox flex = makeFlex(0, 3);
    LayoutBox& grow = addBox(flex, LayoutType::Block);
    grow.flexGrow = 1;
    grow.textAlign = 1;
    LayoutBox& run = addBox(grow, LayoutType::Inline);
    run.text = "centre";  // 48px
    addImage(flex, 24, 24);
    ZepraBrowser::layoutBlock(flex, 400, 0);
    EXPECT_FLOAT_EQ(grow.width, 376);
    EXPECT_FLOAT_EQ(run.x, (376 - 48) / 2.0f);
}

TEST(ImageLayout, CssWidthKeepsTheAspectRatio) {
    LayoutBox block;
    LayoutBox& img = addImage(block, 24, 12);
    img.cssWidth = LayoutLength::px(96);
    ZepraBrowser::layoutBlock(block, 500, 0);
    EXPECT_FLOAT_EQ(img.width, 96);
    EXPECT_FLOAT_EQ(img.height, 48);
}

TEST(ImageLayout, MaxWidthScalesDown) {
    LayoutBox block;
    LayoutBox& img = addImage(block, 400, 200);
    img.cssMaxWidth = LayoutLength::pct(50);
    ZepraBrowser::layoutBlock(block, 300, 0);
    EXPECT_FLOAT_EQ(img.width, 150);
    EXPECT_FLOAT_EQ(img.height, 75);
}

TEST(ImageLayout, CssSizeAndMarginsInAFlexRow) {
    LayoutBox flex = makeFlex(0, 1);
    flex.gap = 10;
    LayoutBox& img = addImage(flex, 24, 24);
    img.cssWidth = img.cssHeight = LayoutLength::px(48);
    img.marginLeft = 4;
    img.marginTop = 6;
    LayoutBox& next = addImage(flex, 24, 24);
    ZepraBrowser::layoutBlock(flex, 600, 0);
    EXPECT_FLOAT_EQ(img.width, 48);
    EXPECT_FLOAT_EQ(img.height, 48);
    EXPECT_FLOAT_EQ(img.x, 4);
    EXPECT_FLOAT_EQ(img.y, 6);
    EXPECT_FLOAT_EQ(next.x, 4 + 48 + 10);
    EXPECT_FLOAT_EQ(next.width, 24);
}

TEST(ImageLayout, PlaceholderUntilLoaded) {
    LayoutBox block;
    LayoutBox& img = addImage(block, 0, 0);
    img.text = "[IMG]";
    ZepraBrowser::layoutBlock(block, 500, 0);
    EXPECT_FLOAT_EQ(img.width, 0);   // no room is taken before the picture is there (as in Chrome)
    img.cssWidth = img.cssHeight = LayoutLength::px(30);
    ZepraBrowser::layoutBlock(block, 500, 0);
    EXPECT_FLOAT_EQ(img.width, 30);
    EXPECT_FLOAT_EQ(img.height, 30);
}

void collectGeometry(const LayoutBox& box, std::vector<float>& out) {
    out.insert(out.end(), {box.x, box.y, box.width, box.height, box.marginLeft, box.marginTop});
    for (const auto& c : box.children) collectGeometry(c, out);
}

TEST(RepeatableLayout, SecondPassMatchesTheFirst) {
    ZepraBrowser::setLayoutViewport(1000, 600);
    LayoutBox root = makeFlex(1, 3);
    root.justifyContent = 2;
    root.cssMinHeight = {100, LayoutLength::Unit::Vh};
    LayoutBox& logo = addBox(root, LayoutType::Flex);
    logo.justifyContent = 2;
    logo.marginBottom = 40;
    addImage(logo, 104, 113);
    LayoutBox& pill = addBox(root, LayoutType::Flex);
    pill.alignItems = 3;
    pill.boxSizing = 1;
    pill.cssWidth = LayoutLength::px(400);
    pill.cssMinHeight = LayoutLength::px(48);
    pill.marginLeftAuto = pill.marginRightAuto = true;
    LayoutBox& grow = addBox(pill, LayoutType::Block);
    grow.flexGrow = 1;
    addBox(grow, LayoutType::Inline).text = "search";
    addImage(pill, 24, 24);

    ZepraBrowser::layoutBlock(root, 1000, 0);
    std::vector<float> first, second;
    collectGeometry(root, first);
    ZepraBrowser::layoutBlock(root, 1000, 0);
    collectGeometry(root, second);
    EXPECT_EQ(first, second);
    EXPECT_FLOAT_EQ(root.height, 600);
    EXPECT_FLOAT_EQ(pill.x, 300);
    // Column content (113 + 40 + 48) centred in the 600px viewport
    EXPECT_FLOAT_EQ(logo.y, (600 - (113 + 40 + 48)) / 2.0f);
    ZepraBrowser::setLayoutViewport(0, 0);
}

TEST(Cascade, CheckboxesAndRadiosHaveNoUABox) {
    // The browser draws them itself; appearance: none leaves only the page's
    // own border and background (as Chrome's UA sheet does)
    StyledDoc d("<!doctype html><input id=t><input id=c type=checkbox><input id=r type=radio>"
                "<input id=s type=checkbox>",
                "#s { appearance: none; border: 2px solid red; background-color: #00f; }");
    EXPECT_FLOAT_EQ(d.style("t")->borderTopWidth, 1.0f);
    EXPECT_FALSE(d.style("t")->backgroundColor.isTransparent());
    for (const char* id : {"c", "r"}) {
        EXPECT_FLOAT_EQ(d.style(id)->borderTopWidth, 0.0f) << id;
        EXPECT_TRUE(d.style(id)->backgroundColor.isTransparent()) << id;
        EXPECT_FLOAT_EQ(d.style(id)->paddingLeft.value, 0.0f) << id;
    }
    EXPECT_EQ(d.style("s")->appearance, "none");
    EXPECT_FLOAT_EQ(d.style("s")->borderTopWidth, 2.0f);
    EXPECT_EQ(d.style("s")->backgroundColor.b, 0xff);
}

TEST(Cascade, AlignSelfDefaultsToAuto) {
    StyledDoc d("<!doctype html><div id=a></div><div id=b></div>", "#b { align-self: auto; }");
    EXPECT_EQ(d.style("a")->alignSelf, JustifyAlign::Auto);
    EXPECT_EQ(d.style("b")->alignSelf, JustifyAlign::Auto);
}

// ---------------------------------------------------------------------------
// Gradient backgrounds (painted through recording callbacks)
// ---------------------------------------------------------------------------

struct GradientPiece {
    float x, y, w, h;
    uint32_t c1, c2;
    bool horizontal;
};
std::vector<GradientPiece> g_pieces;

std::vector<GradientPiece> paintGradientBox(const std::string& css, float w, float h) {
    g_pieces.clear();
    ZepraBrowser::setLayoutCallbacks(
        [](float, float, float, float, uint32_t) {}, [](float, float, float, float, uint32_t, float) {},
        nullptr, nullptr, nullptr, nullptr);
    ZepraBrowser::setLayoutCallbacks2(
        nullptr,
        [](float x, float y, float w, float h, uint32_t a, uint32_t b) { g_pieces.push_back({x, y, w, h, a, b, false}); },
        nullptr,
        [](float x, float y, float w, float h, uint32_t a, uint32_t b) { g_pieces.push_back({x, y, w, h, a, b, true}); });
    LayoutBox box;
    box.width = w;
    box.height = h;
    box.hasBgColor = true;
    box.backgroundImage = css;
    ZepraBrowser::paintBox(box, 0, 0, 10000, 0);
    ZepraBrowser::setLayoutCallbacks(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    ZepraBrowser::setLayoutCallbacks2(nullptr, nullptr, nullptr, nullptr);
    return g_pieces;
}

// ---------------------------------------------------------------------------
// Painting content that overflows the root box
// ---------------------------------------------------------------------------

struct FilledRect { float x, y, w, h; uint32_t color; };
std::vector<FilledRect> g_filled;

TEST(TablePaint, CaptionIsOutsideTheBackgroundAndBorder) {
    g_filled.clear();
    ZepraBrowser::setLayoutCallbacks(
        [](float x, float y, float w, float h, uint32_t c) { g_filled.push_back({x, y, w, h, c}); },
        [](float, float, float, float, uint32_t, float) {}, nullptr, nullptr, nullptr, nullptr);
    LayoutBox table = makeCaptioned("", false);
    LayoutBox& top = *child(table, 0);
    top.cssHeight = ZepraBrowser::LayoutLength::px(20);
    LayoutBox& under = addBox(table, LayoutType::TableCaption);
    under.captionAtBottom = true;
    under.cssHeight = ZepraBrowser::LayoutLength::px(10);
    table.hasBgColor = true;
    table.bgColor = 0xFFFF00;
    ZepraBrowser::layoutBlock(table, 400, 0);
    ZepraBrowser::paintBox(table, 0, 0, 10000, 0);
    ZepraBrowser::setLayoutCallbacks(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    EXPECT_FLOAT_EQ(under.y, 60);
    EXPECT_FLOAT_EQ(table.height, 70);  // whole again after painting
    ASSERT_FALSE(g_filled.empty());
    EXPECT_FLOAT_EQ(g_filled[0].y, 20);
    EXPECT_FLOAT_EQ(g_filled[0].h, 40);
    EXPECT_EQ(g_filled[0].color, 0xFFFF00u);
}

TEST(PaintCulling, ContentPastAViewportHighRootPaintsWhenScrolledTo) {
    // html, body { height: 100% }: body (the root box) is 680px tall, its
    // content runs to 3400px. Scrolled to 3000 the root is off screen, but
    // its content is the page the viewport shows
    g_filled.clear();
    ZepraBrowser::setLayoutCallbacks(
        [](float x, float y, float w, float h, uint32_t c) { g_filled.push_back({x, y, w, h, c}); },
        [](float, float, float, float, uint32_t, float) {}, nullptr, nullptr, nullptr, nullptr);
    ZepraBrowser::setLayoutCallbacks2(
        [](float x, float y, float w, float h, float, uint32_t c, uint8_t) { g_filled.push_back({x, y, w, h, c}); },
        nullptr, nullptr, nullptr);
    LayoutBox root;
    root.width = 1000;
    root.height = 680;
    root.children.emplace_back();
    LayoutBox& end = root.children.back();
    end.y = 3000;
    end.width = 1000;
    end.height = 400;
    end.hasBgColor = true;
    end.bgColor = 0x22AA77;
    end.bgAlpha = 255;
    ZepraBrowser::paintBox(root, 0, 0, 700, 3000);
    ZepraBrowser::setLayoutCallbacks(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    ZepraBrowser::setLayoutCallbacks2(nullptr, nullptr, nullptr, nullptr);
    bool painted = std::any_of(g_filled.begin(), g_filled.end(),
                               [](const FilledRect& r) { return r.color == 0x22AA77u && r.y == 0; });
    EXPECT_TRUE(painted);
}

TEST(Gradients, ThreeStopsStackTopToBottom) {
    auto pieces = paintGradientBox("linear-gradient(#ff0000, #00ff00, #0000ff)", 100, 200);
    ASSERT_EQ(pieces.size(), 2u);
    EXPECT_FALSE(pieces[0].horizontal);
    EXPECT_FLOAT_EQ(pieces[0].y, 0);
    EXPECT_FLOAT_EQ(pieces[1].y, 100);
    EXPECT_EQ(pieces[0].c1, 0xFF0000u);
    EXPECT_EQ(pieces[0].c2, 0x00FF00u);
    EXPECT_EQ(pieces[1].c2, 0x0000FFu);
}

TEST(Gradients, ToRightWithAPosition) {
    auto pieces = paintGradientBox("linear-gradient(to right, #ff0000, #00ff00 25%, #0000ff)", 200, 50);
    ASSERT_EQ(pieces.size(), 2u);
    EXPECT_TRUE(pieces[0].horizontal);
    EXPECT_FLOAT_EQ(pieces[1].x, 50);
    EXPECT_EQ(pieces[1].c1, 0x00FF00u);
}

TEST(Gradients, ToTopRunsBottomToTop) {
    auto pieces = paintGradientBox("linear-gradient(0deg, #000000, #ffffff)", 100, 100);
    ASSERT_EQ(pieces.size(), 1u);
    // Drawn top to bottom, so the top edge has the end colour
    EXPECT_EQ(pieces[0].c1, 0xFFFFFFu);
    EXPECT_EQ(pieces[0].c2, 0x000000u);
}

TEST(Gradients, DiagonalIsDrawnInRows) {
    auto pieces = paintGradientBox("linear-gradient(135deg, #000000, #ffffff)", 100, 100);
    ASSERT_GT(pieces.size(), 10u);
    // The top-left corner starts black, the bottom-right ends white
    EXPECT_EQ(pieces.front().c1 & 0xFF, pieces.front().c1 >> 16);
    EXPECT_LT(pieces.front().c1 & 0xFF, 0x10u);
    EXPECT_GT(pieces.back().c2 & 0xFF, 0xF0u);
}

TEST(Gradients, OnlyTheTopLayerAndRadialShapes) {
    auto layered = paintGradientBox("linear-gradient(#ff0000, #00ff00), linear-gradient(#0000ff, #ffffff)", 100, 100);
    ASSERT_EQ(layered.size(), 1u);
    EXPECT_EQ(layered[0].c2, 0x00FF00u);
    // Radial gradients are drawn as their first colour, not the shape keyword
    g_pieces.clear();
    uint32_t solid = 0;
    ZepraBrowser::setLayoutCallbacks(
        [](float, float, float, float, uint32_t c) { g_pieces.push_back({0, 0, 0, 0, c, c, false}); },
        [](float, float, float, float, uint32_t, float) {}, nullptr, nullptr, nullptr, nullptr);
    ZepraBrowser::setLayoutCallbacks2(nullptr, [](float, float, float, float, uint32_t, uint32_t) {});
    LayoutBox box;
    box.width = box.height = 10;
    box.hasBgColor = true;
    box.backgroundImage = "radial-gradient(circle, #ff6b6b, #4ecdc4)";
    ZepraBrowser::paintBox(box, 0, 0, 10000, 0);
    if (!g_pieces.empty()) solid = g_pieces[0].c1;
    ZepraBrowser::setLayoutCallbacks(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    ZepraBrowser::setLayoutCallbacks2(nullptr, nullptr);
    EXPECT_EQ(solid, 0xFF6B6Bu);
}

// ---------------------------------------------------------------------------
// Gradient backgrounds drawn on the CPU (gradient_raster.cpp)
// ---------------------------------------------------------------------------

struct Raster {
    int w = 0, h = 0;
    std::vector<uint8_t> px;
    std::array<int, 4> at(int x, int y) const {
        const uint8_t* p = &px[((size_t)y * w + x) * 4];
        return {p[0], p[1], p[2], p[3]};
    }
};

Raster raster(const std::string& image, float w, float h, const std::string& size = "",
              const std::string& position = "", const std::string& repeat = "", float radius = 0) {
    ZepraBrowser::GradientBackground bg;
    bg.image = image;
    bg.size = size;
    bg.position = position;
    bg.repeat = repeat;
    bg.width = w;
    bg.height = h;
    bg.radius = radius;
    Raster r;
    ZepraBrowser::gradientPixelSize(w, h, r.w, r.h);
    EXPECT_TRUE(ZepraBrowser::rasterizeGradientBackground(bg, r.w, r.h, r.px)) << image;
    if (r.px.empty()) r.px.assign((size_t)r.w * r.h * 4, 0);
    return r;
}

using RGBA = std::array<int, 4>;

::testing::AssertionResult near(const RGBA& actual, const RGBA& expected, int tolerance) {
    for (int i = 0; i < 4; i++) {
        if (std::abs(actual[i] - expected[i]) > tolerance) {
            return ::testing::AssertionFailure() << "(" << actual[0] << "," << actual[1] << "," << actual[2] << ","
                                                 << actual[3] << ") is not within " << tolerance << " of ("
                                                 << expected[0] << "," << expected[1] << "," << expected[2] << ","
                                                 << expected[3] << ")";
        }
    }
    return ::testing::AssertionSuccess();
}

using RGBA = std::array<int, 4>;

// "in oklab" and friends (CSS Images 4) are not a colour stop: Tailwind writes
// every gradient as "to bottom in oklab, ..."
TEST(GradientRaster, InterpolationColorSpaceIsNotAStop) {
    // (half a pixel from its end an Oklab mix of red and blue already has a little green)
    for (const char* image : {"linear-gradient(to right in oklab, #f00, #00f)",
                              "linear-gradient(in oklab to right, #f00, #00f)",
                              "linear-gradient(to right in hsl longer hue, #f00, #00f)",
                              "linear-gradient(90deg in srgb, #f00 0%, #00f 100%)"}) {
        Raster r = raster(image, 100, 10);
        EXPECT_TRUE(near(r.at(0, 5), RGBA{254, 0, 1, 255}, 12)) << image;
        EXPECT_TRUE(near(r.at(99, 5), RGBA{1, 0, 254, 255}, 12)) << image;
    }
    // A position right after the colour's ')'
    Raster tight = raster("linear-gradient(to right,rgb(255,0,0)0%,rgb(0,0,255)100%)", 100, 10);
    EXPECT_TRUE(near(tight.at(0, 5), RGBA{254, 0, 1, 255}, 12));
    EXPECT_TRUE(near(tight.at(99, 5), RGBA{1, 0, 254, 255}, 12));
    // Alone it leaves the default direction, top to bottom
    Raster down = raster("linear-gradient(in oklab, #f00, #00f)", 10, 100);
    EXPECT_TRUE(near(down.at(5, 0), RGBA{254, 0, 1, 255}, 12));
    EXPECT_TRUE(near(down.at(5, 99), RGBA{1, 0, 254, 255}, 12));
    Raster radial = raster("radial-gradient(circle at center in oklab, #f00, #00f)", 100, 100);
    EXPECT_TRUE(near(radial.at(50, 50), RGBA{254, 0, 1, 255}, 18));
}

TEST(GradientRaster, LinearRunsAlongItsAngle) {
    Raster r = raster("linear-gradient(to right, #000, #fff)", 100, 10);
    EXPECT_TRUE(near(r.at(0, 5), RGBA{1, 1, 1, 255}, 4));
    EXPECT_TRUE(near(r.at(50, 5), RGBA{129, 129, 129, 255}, 4));
    EXPECT_TRUE(near(r.at(99, 5), RGBA{254, 254, 254, 255}, 4));
    // to top right: the bottom-left corner starts, the top-right corner ends
    Raster corner = raster("linear-gradient(to top right, #f00, #00f)", 200, 50);
    EXPECT_TRUE(near(corner.at(0, 49), RGBA{253, 0, 2, 255}, 6));
    EXPECT_TRUE(near(corner.at(199, 0), RGBA{2, 0, 253, 255}, 6));
}

TEST(GradientRaster, TransparentStopsFadeWithoutDarkening) {
    // Premultiplied interpolation: half way is red at half alpha, not grey
    Raster r = raster("linear-gradient(to right, red, transparent)", 101, 1);
    RGBA mid = r.at(50, 0);
    EXPECT_EQ(mid[0], 255);
    EXPECT_NEAR(mid[3], 128, 4);
}

TEST(GradientRaster, RadialCircleAndEllipse) {
    Raster r = raster("radial-gradient(circle closest-side, #fff, #000)", 100, 60);
    EXPECT_TRUE(near(r.at(50, 30), RGBA{253, 253, 253, 255}, 6));
    // closest-side is 30px: 30px right of the centre is the end colour
    EXPECT_TRUE(near(r.at(81, 30), RGBA{0, 0, 0, 255}, 6));
    // An ellipse reaches its end at each side (farthest-side here)
    Raster e = raster("radial-gradient(farthest-side at 0 0, #fff, #000)", 100, 40);
    EXPECT_TRUE(near(e.at(99, 0), RGBA{0, 0, 0, 255}, 8));
    EXPECT_TRUE(near(e.at(0, 39), RGBA{0, 0, 0, 255}, 8));
    EXPECT_TRUE(near(e.at(49, 0), RGBA{128, 128, 128, 255}, 8));
}

TEST(GradientRaster, ConicTurnsClockwiseFromItsStart) {
    Raster r = raster("conic-gradient(#f00 0 25%, #0f0 0 50%, #00f 0 75%, #ff0 0)", 100, 100);
    EXPECT_TRUE(near(r.at(80, 20), RGBA{255, 0, 0, 255}, 0));    // top right
    EXPECT_TRUE(near(r.at(80, 80), RGBA{0, 255, 0, 255}, 0));    // bottom right
    EXPECT_TRUE(near(r.at(20, 80), RGBA{0, 0, 255, 255}, 0));    // bottom left
    EXPECT_TRUE(near(r.at(20, 20), RGBA{255, 255, 0, 255}, 0));  // top left
    Raster from = raster("conic-gradient(from 90deg, #f00 0 50%, #00f 0)", 100, 100);
    EXPECT_TRUE(near(from.at(50, 90), RGBA{255, 0, 0, 255}, 0));  // right half turns to the bottom
    EXPECT_TRUE(near(from.at(50, 10), RGBA{0, 0, 255, 255}, 0));
}

TEST(GradientRaster, RepeatingStripes) {
    Raster r = raster("repeating-linear-gradient(to right, #000 0 10px, #fff 10px 20px)", 60, 1);
    EXPECT_EQ(r.at(5, 0)[0], 0);
    EXPECT_EQ(r.at(15, 0)[0], 255);
    EXPECT_EQ(r.at(45, 0)[0], 0);
    EXPECT_EQ(r.at(55, 0)[0], 255);
}

TEST(GradientRaster, LayersWithSizePositionAndRepeat) {
    // The checkerboard of zepracolor.html: four layers, 16px tiles
    Raster r = raster("linear-gradient(45deg, #333 25%, transparent 25%),"
                      "linear-gradient(-45deg, #333 25%, transparent 25%),"
                      "linear-gradient(45deg, transparent 75%, #333 75%),"
                      "linear-gradient(-45deg, transparent 75%, #333 75%)",
                      64, 32, "16px 16px", "0 0, 0 8px, 8px -8px, -8px 0px");
    // Alternating 8px squares, the top-left one clear, and no gaps on the
    // diagonals where two layers' triangles meet
    for (int y = 0; y < 32; y++) {
        for (int x = 0; x < 64; x++) {
            bool filled = ((x / 8) + (y / 8)) % 2 == 1;
            ASSERT_EQ(r.at(x, y)[3], filled ? 255 : 0) << x << "," << y;
            if (filled) ASSERT_TRUE(near(r.at(x, y), RGBA{0x33, 0x33, 0x33, 255}, 0));
        }
    }
    // The first layer is on top; no-repeat leaves the rest of the box empty
    Raster top = raster("linear-gradient(#f00, #f00), linear-gradient(#00f, #00f)", 40, 10, "10px 10px, auto",
                        "right center, 0 0", "no-repeat");
    EXPECT_TRUE(near(top.at(35, 5), RGBA{255, 0, 0, 255}, 0));
    EXPECT_TRUE(near(top.at(5, 5), RGBA{0, 0, 255, 255}, 0));
}

TEST(GradientRaster, RoundedCornersAreClipped) {
    Raster r = raster("linear-gradient(#f00, #f00)", 40, 40, "", "", "", 10);
    EXPECT_EQ(r.at(0, 0)[3], 0);
    EXPECT_EQ(r.at(20, 20)[3], 255);
    EXPECT_EQ(r.at(20, 0)[3], 255);
}

TEST(GradientRaster, OnlyGradientLayersAreDrawn) {
    EXPECT_TRUE(ZepraBrowser::isGradientBackground("radial-gradient(red, blue)"));
    EXPECT_FALSE(ZepraBrowser::isGradientBackground("url(a.png), linear-gradient(red, blue)"));
    EXPECT_FALSE(ZepraBrowser::isGradientBackground("none"));
    int w = 0, h = 0;
    ZepraBrowser::gradientPixelSize(4000, 4000, w, h);
    EXPECT_LE((double)w * h, 2.6e6);
    EXPECT_EQ(w, h);
}

// ---------------------------------------------------------------------------
// Background colour alpha
// ---------------------------------------------------------------------------

struct FillCall {
    uint32_t color;
    int alpha;  // -1: an opaque rectangle (no alpha argument)
};
std::vector<FillCall> g_fills;

std::vector<FillCall> paintFilledBox(uint8_t bgAlpha, float opacity) {
    g_fills.clear();
    ZepraBrowser::setLayoutCallbacks(
        [](float, float, float, float, uint32_t c) { g_fills.push_back({c, -1}); },
        [](float, float, float, float, uint32_t, float) {}, nullptr, nullptr, nullptr, nullptr);
    ZepraBrowser::setLayoutCallbacks2(
        [](float, float, float, float, float, uint32_t c, uint8_t a) { g_fills.push_back({c, a}); }, nullptr);
    LayoutBox box;
    box.width = box.height = 10;
    box.hasBgColor = true;
    box.bgColor = 0xFF0000;
    box.bgAlpha = bgAlpha;
    box.opacity = opacity;
    ZepraBrowser::paintBox(box, 0, 0, 10000, 0);
    ZepraBrowser::setLayoutCallbacks(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    ZepraBrowser::setLayoutCallbacks2(nullptr, nullptr);
    return g_fills;
}

TEST(Backgrounds, ColorAlphaAndOpacityReachTheFill) {
    auto opaque = paintFilledBox(255, 1.0f);
    ASSERT_EQ(opaque.size(), 1u);
    EXPECT_EQ(opaque[0].alpha, -1);
    // rgba(255, 0, 0, 0.5)
    auto half = paintFilledBox(128, 1.0f);
    ASSERT_EQ(half.size(), 1u);
    EXPECT_EQ(half[0].color, 0xFF0000u);
    EXPECT_EQ(half[0].alpha, 128);
    // opacity multiplies the colour's own alpha
    auto both = paintFilledBox(128, 0.5f);
    ASSERT_EQ(both.size(), 1u);
    EXPECT_EQ(both[0].alpha, 64);
}

// ---------------------------------------------------------------------------
// text-transform
// ---------------------------------------------------------------------------

TEST(TextTransform, UpperLowerAndCapitalize) {
    using ZepraBrowser::applyTextTransform;
    EXPECT_EQ(applyTextTransform("1 · Grayscale (0% → 100%)", "uppercase"), "1 · GRAYSCALE (0% → 100%)");
    EXPECT_EQ(applyTextTransform("straße äöü αβγ жук", "uppercase"), "STRASSE ÄÖÜ ΑΒΓ ЖУК");
    EXPECT_EQ(applyTextTransform("ÉCOLE ΣΟΦΙΑ ЖУК", "lowercase"), "école σοφια жук");
    EXPECT_EQ(applyTextTransform("hello wide world 3d", "capitalize"), "Hello Wide World 3d");
    EXPECT_EQ(applyTextTransform("Mixed Case", "none"), "Mixed Case");
}

// ---------------------------------------------------------------------------
// mix-blend-mode (blend_modes.cpp)
// ---------------------------------------------------------------------------

TEST(BlendModes, SeparableAndNonSeparable) {
    using ZepraBrowser::BlendMode;
    using ZepraBrowser::blendPixel;
    EXPECT_EQ(ZepraBrowser::parseBlendMode("Color-Dodge"), BlendMode::ColorDodge);
    EXPECT_EQ(ZepraBrowser::parseBlendMode("bogus"), BlendMode::Normal);
    // Opaque source: B(Cb, Cs) itself
    EXPECT_EQ(blendPixel(BlendMode::Normal, 0x102030, 0x806040, 255), 0x806040u);
    EXPECT_EQ(blendPixel(BlendMode::Multiply, 0xFF8000, 0x808080, 255), 0x804000u);
    EXPECT_EQ(blendPixel(BlendMode::Screen, 0x000000, 0x336699, 255), 0x336699u);
    EXPECT_EQ(blendPixel(BlendMode::Difference, 0xFFFFFF, 0x336699, 255), 0xCC9966u);
    EXPECT_EQ(blendPixel(BlendMode::Darken, 0x20F020, 0x808080, 255), 0x208020u);
    EXPECT_EQ(blendPixel(BlendMode::Exclusion, 0x000000, 0x123456, 255), 0x123456u);
    // Luminosity of grey over a colour keeps the hue but takes the grey's light
    uint32_t lum = blendPixel(BlendMode::Luminosity, 0xFF0000, 0x808080, 255);
    EXPECT_GT((lum >> 16) & 0xFF, (lum >> 8) & 0xFF);
    // Colour over grey: the grey's lightness, the source's hue
    uint32_t col = blendPixel(BlendMode::Color, 0x808080, 0x0000FF, 255);
    EXPECT_GT(col & 0xFF, (col >> 16) & 0xFF);
    // Alpha mixes the result with the backdrop
    EXPECT_EQ(blendPixel(BlendMode::Multiply, 0xFFFFFF, 0x000000, 128), 0x7F7F7Fu);
}

// ---------------------------------------------------------------------------
// background-clip: text
// ---------------------------------------------------------------------------

struct GlyphCall {
    std::string text;
    uint32_t color;
};
std::vector<GlyphCall> g_glyphs;
int g_clipTextFills = 0;

TEST(ClipText, TextShowsTheGradientAndTheBoxDoesNot) {
    g_glyphs.clear();
    g_clipTextFills = 0;
    ZepraBrowser::setLayoutCallbacks(
        [](float, float, float, float, uint32_t) { g_clipTextFills++; }, [](float, float, float, float, uint32_t, float) {},
        [](const std::string& t, float, float, uint32_t c, float, const LayoutBox*) { g_glyphs.push_back({t, c}); },
        [](const std::string& t, float size, const LayoutBox*) { return t.size() * size * 0.5f; }, nullptr, nullptr);
    LayoutBox box;
    box.width = 200;
    box.height = 20;
    box.bgClipText = true;
    box.hasBgGradient = true;
    box.backgroundImage = "linear-gradient(to right, #ff0000, #0000ff)";
    LayoutBox& run = addBox(box, LayoutType::Inline);
    run.text = "ab";
    run.fontSize = 20;
    run.width = 20;
    run.height = 20;
    run.textFillTransparent = true;
    ZepraBrowser::paintBox(box, 0, 0, 10000, 0);
    ZepraBrowser::setLayoutCallbacks(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    EXPECT_EQ(g_clipTextFills, 0);  // no background rectangle
    ASSERT_EQ(g_glyphs.size(), 2u);  // one call per character, in the gradient's colour there
    EXPECT_EQ(g_glyphs[0].text, "a");
    EXPECT_GT(g_glyphs[0].color >> 16, 0xE0u);
    EXPECT_LT(g_glyphs[0].color & 0xFF, 0x20u);
}

TEST(ClipText, TransparentTextWithoutABackgroundIsNotDrawn) {
    g_glyphs.clear();
    ZepraBrowser::setLayoutCallbacks(
        [](float, float, float, float, uint32_t) {}, [](float, float, float, float, uint32_t, float) {},
        [](const std::string& t, float, float, uint32_t c, float, const LayoutBox*) { g_glyphs.push_back({t, c}); },
        [](const std::string& t, float size, const LayoutBox*) { return t.size() * size * 0.5f; }, nullptr, nullptr);
    LayoutBox run;
    run.type = LayoutType::Inline;
    run.text = "hidden";
    run.width = 60;
    run.height = 16;
    run.textFillTransparent = true;
    ZepraBrowser::paintBox(run, 0, 0, 10000, 0);
    ZepraBrowser::setLayoutCallbacks(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    EXPECT_TRUE(g_glyphs.empty());
}

// ---------------------------------------------------------------------------
// box-shadow (box_shadow.cpp)
// ---------------------------------------------------------------------------

TEST(BoxShadow, ParsesLayersLengthsAndColours) {
    auto shadows = ZepraBrowser::parseBoxShadow("0 4px 16px rgba(255,100,0,0.7), inset 1px 2px #7c3aed", 0x123456);
    ASSERT_EQ(shadows.size(), 2u);
    EXPECT_FALSE(shadows[0].inset);
    EXPECT_FLOAT_EQ(shadows[0].offsetY, 4);
    EXPECT_FLOAT_EQ(shadows[0].blur, 16);
    EXPECT_EQ(shadows[0].r, 255);
    EXPECT_NEAR(shadows[0].a, 178, 1);
    EXPECT_TRUE(shadows[1].inset);
    EXPECT_FLOAT_EQ(shadows[1].blur, 0);
    EXPECT_EQ(shadows[1].b, 0xED);
    // No colour: currentColor
    auto plain = ZepraBrowser::parseBoxShadow("2px 2px 3px 1px", 0x123456);
    ASSERT_EQ(plain.size(), 1u);
    EXPECT_EQ(plain[0].r, 0x12);
    EXPECT_FLOAT_EQ(plain[0].spread, 1);
    EXPECT_TRUE(ZepraBrowser::parseBoxShadow("none", 0).empty());
    EXPECT_TRUE(ZepraBrowser::parseBoxShadow("4px red", 0).empty());  // one length: invalid
}

struct ShadowBitmap {
    ZepraBrowser::ShadowRect rect;
    int w = 0, h = 0;
    std::vector<uint8_t> px;
    // Alpha at a point in border-box coordinates
    int alphaAt(float x, float y) const {
        int i = (int)((x - rect.x) * w / rect.width), j = (int)((y - rect.y) * h / rect.height);
        if (i < 0 || j < 0 || i >= w || j >= h) return 0;
        return px[((size_t)j * w + i) * 4 + 3];
    }
};

ShadowBitmap drawShadow(const std::string& css, float bw, float bh, float border = 0) {
    ZepraBrowser::ShadowBox box;
    box.width = bw;
    box.height = bh;
    box.borderTop = box.borderRight = box.borderBottom = box.borderLeft = border;
    auto shadows = ZepraBrowser::parseBoxShadow(css, 0);
    ShadowBitmap out;
    if (shadows.empty()) return out;
    out.rect = ZepraBrowser::shadowRect(box, shadows[0]);
    ZepraBrowser::shadowPixelSize(out.rect, out.w, out.h);
    ZepraBrowser::rasterizeShadow(box, shadows[0], out.w, out.h, out.px);
    if (out.px.empty()) out.px.assign((size_t)out.w * out.h * 4, 0);
    return out;
}

TEST(BoxShadow, OuterShadowIsOffsetAndNotUnderTheBox) {
    ShadowBitmap s = drawShadow("10px 10px #000", 100, 50);
    EXPECT_EQ(s.alphaAt(105, 55), 255);   // below-right of the box, inside the moved copy
    EXPECT_EQ(s.alphaAt(50, 25), 0);      // under the box itself
    EXPECT_EQ(s.alphaAt(5, 55), 0);       // left of the moved copy
}

TEST(BoxShadow, BlurFadesAcrossTheEdge) {
    ShadowBitmap s = drawShadow("0 0 20px #000", 100, 100);
    int atEdge = s.alphaAt(100.5f, 50), near = s.alphaAt(104, 50), far = s.alphaAt(118, 50);
    EXPECT_NEAR(atEdge, 128, 30);
    EXPECT_GT(near, far);
    EXPECT_LT(far, 20);
}

TEST(BoxShadow, InsetShadowIsInsideThePaddingBox) {
    ShadowBitmap s = drawShadow("inset 0 0 0 6px #000", 100, 60, 2);
    EXPECT_EQ(s.alphaAt(1, 30), 0);       // on the border: not drawn
    EXPECT_EQ(s.alphaAt(4, 30), 255);     // in the 6px band inside the border
    EXPECT_EQ(s.alphaAt(50, 30), 0);      // the middle is clear
}

// ---------------------------------------------------------------------------
// Outlines
// ---------------------------------------------------------------------------

struct RectCall {
    float x, y, w, h;
    uint32_t color;
};
std::vector<RectCall> g_outlineRects;

TEST(Outlines, DrawnOutsideTheBorderBoxAtTheirOffset) {
    g_outlineRects.clear();
    ZepraBrowser::setLayoutCallbacks([](float x, float y, float w, float h, uint32_t c) { g_outlineRects.push_back({x, y, w, h, c}); },
                                     [](float, float, float, float, uint32_t, float) {}, nullptr, nullptr, nullptr,
                                     nullptr);
    LayoutBox box;
    box.x = 10;
    box.y = 20;
    box.width = 100;
    box.height = 50;
    box.outlineWidth = 2;
    box.outlineOffset = 3;
    box.outlineColor = 0xFF00FF;
    ZepraBrowser::paintBox(box, 0, 0, 10000, 0);
    ZepraBrowser::setLayoutCallbacks(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    ASSERT_EQ(g_outlineRects.size(), 4u);
    // Top side: 5px out from the box on every side, 2px thick
    EXPECT_FLOAT_EQ(g_outlineRects[0].x, 5);
    EXPECT_FLOAT_EQ(g_outlineRects[0].y, 15);
    EXPECT_FLOAT_EQ(g_outlineRects[0].w, 110);
    EXPECT_FLOAT_EQ(g_outlineRects[0].h, 2);
    EXPECT_EQ(g_outlineRects[0].color, 0xFF00FFu);
    // Right side
    EXPECT_FLOAT_EQ(g_outlineRects[3].x, 113);
}

// ---------------------------------------------------------------------------
// Percentage border radius
// ---------------------------------------------------------------------------

float g_paintedRadius = -1;

TEST(Backgrounds, PercentRadiusResolvesAgainstTheBox) {
    g_paintedRadius = -1;
    ZepraBrowser::setLayoutCallbacks([](float, float, float, float, uint32_t) {},
                                     [](float, float, float, float, uint32_t, float) {}, nullptr, nullptr, nullptr,
                                     nullptr);
    ZepraBrowser::setLayoutCallbacks2(
        [](float, float, float, float, float r, uint32_t, uint8_t) { g_paintedRadius = r; }, nullptr);
    LayoutBox box;
    box.width = 56;
    box.height = 40;
    box.hasBgColor = true;
    box.borderRadiusPercent = 50;
    ZepraBrowser::paintBox(box, 0, 0, 10000, 0);
    ZepraBrowser::setLayoutCallbacks(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    ZepraBrowser::setLayoutCallbacks2(nullptr, nullptr);
    // Corners are circular here: half the smaller side
    EXPECT_FLOAT_EQ(g_paintedRadius, 20);
}

// ---------------------------------------------------------------------------
// Rounded overflow clips
// ---------------------------------------------------------------------------

std::vector<std::array<float, 5>> g_savedCorners;
int g_restoredCorners = 0;

TEST(RoundedClip, ContentIsClippedToTheInnerCurve) {
    g_savedCorners.clear();
    g_restoredCorners = 0;
    ZepraBrowser::setLayoutCallbacks([](float, float, float, float, uint32_t) {},
                                     [](float, float, float, float, uint32_t, float) {}, nullptr, nullptr, nullptr,
                                     nullptr);
    ZepraBrowser::setRoundedClipCallbacks(
        [](float x, float y, float w, float h, float r) {
            g_savedCorners.push_back({x, y, w, h, r});
            return (int)g_savedCorners.size() - 1;
        },
        [](int) { g_restoredCorners++; });
    StyledDoc d("<!doctype html><div id=clip></div>");
    LayoutBox box;
    box.domElement = d.doc->getElementById("clip");
    box.width = 120;
    box.height = 80;
    box.borderRadius = 10;
    box.borderTop = box.borderRight = box.borderBottom = box.borderLeft = 2;
    box.overflowX = box.overflowY = ZepraBrowser::kOverflowHidden;
    box.overflowHidden = true;
    LayoutBox& inner = addBox(box, LayoutType::Block);
    inner.x = 2;
    inner.y = 2;
    inner.width = 116;
    inner.height = 76;
    inner.hasBgColor = true;
    ZepraBrowser::paintBox(box, 0, 0, 10000, 0);
    ZepraBrowser::setRoundedClipCallbacks(nullptr, nullptr);
    ZepraBrowser::setLayoutCallbacks(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    ASSERT_EQ(g_savedCorners.size(), 1u);
    EXPECT_EQ(g_restoredCorners, 1);
    // The padding box, with the radius less the border width
    EXPECT_FLOAT_EQ(g_savedCorners[0][0], 2);
    EXPECT_FLOAT_EQ(g_savedCorners[0][2], 116);
    EXPECT_FLOAT_EQ(g_savedCorners[0][4], 8);
}

// ---------------------------------------------------------------------------
// Serialization (inline <svg> is drawn from its outerHTML)
// ---------------------------------------------------------------------------

TEST(Serialization, OuterAndInnerHTML) {
    StyledDoc d("<!doctype html><div id=a>x &amp; y<br><span title='say \"hi\"'>z</span></div>");
    DOMElement* div = d.doc->getElementById("a");
    ASSERT_NE(div, nullptr);
    EXPECT_EQ(div->innerHTML(), "x &amp; y<br><span title=\"say &quot;hi&quot;\">z</span>");
    EXPECT_EQ(div->outerHTML(), "<div id=\"a\">" + div->innerHTML() + "</div>");
}

// ---------------------------------------------------------------------------
// Background images: the shorthand, and the tiles painted for url() images
// ---------------------------------------------------------------------------

TEST(Cascade, BackgroundShorthandSplitsItsParts) {
    StyledDoc d("<!doctype html><div id=a></div><div id=b></div><div id=c></div>",
                "#a { background: #ddd url('img/x.svg') no-repeat center / contain }"
                "#b { background: linear-gradient(to right, red, blue) }"
                "#c { background: url(a.png); background-color: #f00 }");
    const CSSComputedStyle* a = d.style("a");
    ASSERT_NE(a, nullptr);
    EXPECT_EQ(a->backgroundImage, "url('img/x.svg')");
    EXPECT_EQ(a->backgroundColor.r, 0xDD);
    EXPECT_EQ(a->backgroundColor.a, 255);
    EXPECT_EQ(a->backgroundRepeat, "no-repeat");
    EXPECT_EQ(a->backgroundPosition, "center");
    EXPECT_EQ(a->backgroundSize, "contain");
    EXPECT_EQ(d.style("b")->backgroundImage, "linear-gradient(to right, red, blue)");
    EXPECT_TRUE(d.style("b")->backgroundColor.isTransparent());
    EXPECT_EQ(d.style("c")->backgroundColor.r, 0xFF);
    EXPECT_EQ(ZepraBrowser::cssUrl(a->backgroundImage), "img/x.svg");
}

// CSS Syntax 3 §4.3.5-4.3.7: the token ends at its own quote or parenthesis,
// not at an escaped one, and the escapes are decoded
TEST(CssUrl, EscapesAreDecoded) {
    using ZepraBrowser::cssUrl;
    EXPECT_EQ(cssUrl(R"(url("data:image/svg+xml;utf8,<svg fill=\"red\" d='a(1)'/>") no-repeat)"),
              R"(data:image/svg+xml;utf8,<svg fill="red" d='a(1)'/>)");
    EXPECT_EQ(cssUrl(R"(url('it\'s.png'))"), "it's.png");
    EXPECT_EQ(cssUrl(R"(url( a\)b\20 c.png ))"), "a)b c.png");
    EXPECT_EQ(cssUrl(R"(url("\0000e9t\e9 .png"))"), "\xC3\xA9t\xC3\xA9.png");
    EXPECT_EQ(cssUrl("url(\"a\\\nb.png\")"), "ab.png");
    EXPECT_EQ(cssUrl(R"(url(\#clip))"), "#clip");
    EXPECT_EQ(cssUrl("url('x.png'"), "x.png");
    EXPECT_EQ(cssUrl(R"(url("a.png\")"), "");
    EXPECT_EQ(cssUrl("none"), "");
}

// The style pass keeps the escapes as written, so the picture's own quotes
// are still told from the ones around it
TEST(CssUrl, EscapedQuotesInASheet) {
    StyledDoc d("<!doctype html><div id=a></div>",
                R"(#a { mask-image: url("data:image/svg+xml;utf8,<svg xmlns=\"http://www.w3.org/2000/svg\"/>");)"
                R"( list-style-image: url("a\"b.png"); clip-path: url("#a\62 ") })");
    const CSSComputedStyle* a = d.style("a");
    EXPECT_EQ(ZepraBrowser::cssUrl(a->maskImage), R"(data:image/svg+xml;utf8,<svg xmlns="http://www.w3.org/2000/svg"/>)");
    EXPECT_EQ(ZepraBrowser::cssUrl(a->listStyleImage), "a\"b.png");
    ASSERT_TRUE(a->effects);
    EXPECT_EQ(ZepraBrowser::cssUrl(a->effects->clipPath), "#ab");
}

struct Tile {
    float x, y, w, h;
};
std::vector<Tile> g_tiles;
std::vector<Tile> g_clips;

std::vector<Tile> paintBackgroundTiles(float w, float h, float nw, float nh, const std::string& repeat,
                                       const std::string& size, const std::string& position) {
    g_tiles.clear();
    g_clips.clear();
    ZepraBrowser::setLayoutCallbacks(
        [](float, float, float, float, uint32_t) {}, [](float, float, float, float, uint32_t, float) {},
        nullptr, nullptr, nullptr,
        [](float x, float y, float w, float h, uint32_t) { g_tiles.push_back({x, y, w, h}); });
    ZepraBrowser::setLayoutClipCallbacks([](float x, float y, float w, float h) { g_clips.push_back({x, y, w, h}); },
                                         [] {});
    LayoutBox box;
    box.width = w;
    box.height = h;
    box.bgTextureId = 7;
    box.bgNaturalWidth = nw;
    box.bgNaturalHeight = nh;
    box.bgRepeat = repeat;
    box.bgSize = size;
    box.bgPosition = position;
    ZepraBrowser::paintBox(box, 0, 0, 10000, 0);
    ZepraBrowser::setLayoutCallbacks(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    ZepraBrowser::setLayoutClipCallbacks(nullptr, nullptr);
    return g_tiles;
}

TEST(BackgroundImage, RepeatTilesTheBox) {
    auto tiles = paintBackgroundTiles(100, 50, 40, 20, "repeat", "", "");
    ASSERT_EQ(tiles.size(), 9u);  // 3 across (0, 40, 80) x 3 down (0, 20, 40)
    EXPECT_FLOAT_EQ(tiles[1].x, 40);
    EXPECT_FLOAT_EQ(tiles[3].y, 20);
    ASSERT_EQ(g_clips.size(), 1u);  // clipped to the box
    EXPECT_FLOAT_EQ(g_clips[0].w, 100);
}

TEST(BackgroundImage, RepeatXWithAPercentPosition) {
    auto tiles = paintBackgroundTiles(100, 50, 40, 20, "repeat-x", "", "0 50%");
    ASSERT_EQ(tiles.size(), 3u);
    EXPECT_FLOAT_EQ(tiles[0].y, 15);  // (50 - 20) * 50%
}

TEST(BackgroundImage, NoRepeatCentredAndContained) {
    auto tiles = paintBackgroundTiles(200, 80, 40, 20, "no-repeat", "contain", "center");
    ASSERT_EQ(tiles.size(), 1u);
    EXPECT_FLOAT_EQ(tiles[0].w, 160);
    EXPECT_FLOAT_EQ(tiles[0].h, 80);
    EXPECT_FLOAT_EQ(tiles[0].x, 20);
}

TEST(BackgroundImage, CoverAndLengthSizes) {
    auto cover = paintBackgroundTiles(100, 100, 40, 20, "no-repeat", "cover", "center");
    ASSERT_EQ(cover.size(), 1u);
    EXPECT_FLOAT_EQ(cover[0].w, 200);
    EXPECT_FLOAT_EQ(cover[0].x, -50);
    auto sized = paintBackgroundTiles(100, 100, 40, 20, "no-repeat", "32px", "right bottom");
    ASSERT_EQ(sized.size(), 1u);
    EXPECT_FLOAT_EQ(sized[0].h, 16);
    EXPECT_FLOAT_EQ(sized[0].x, 68);
    EXPECT_FLOAT_EQ(sized[0].y, 84);
}

// ---------------------------------------------------------------------------
// Borders paint inside the border box
// ---------------------------------------------------------------------------

struct Stroke {
    float x, y, w, h, thickness;
};
std::vector<Tile> g_rects;
std::vector<Stroke> g_strokes;

/// Paints one box at (10, 20) and returns the rectangles drawn (the
/// background first, when it has one)
void paintBorderBox(LayoutBox& box) {
    g_rects.clear();
    g_strokes.clear();
    ZepraBrowser::setLayoutCallbacks(
        [](float x, float y, float w, float h, uint32_t) { g_rects.push_back({x, y, w, h}); },
        [](float x, float y, float w, float h, uint32_t, float t) { g_strokes.push_back({x, y, w, h, t}); },
        nullptr, nullptr, nullptr, nullptr);
    ZepraBrowser::setLayoutCallbacks2(
        [](float x, float y, float w, float h, float, uint32_t, uint8_t) { g_rects.push_back({x, y, w, h}); },
        nullptr);
    ZepraBrowser::paintBox(box, 10, 20, 10000, 0);
    ZepraBrowser::setLayoutCallbacks(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    ZepraBrowser::setLayoutCallbacks2(nullptr, nullptr);
}

/// Whether every rectangle stays inside [x, x+w] x [y, y+h]
bool allInside(const std::vector<Tile>& rects, float x, float y, float w, float h) {
    for (const auto& r : rects) {
        if (r.x < x || r.y < y || r.x + r.w > x + w || r.y + r.h > y + h) return false;
    }
    return true;
}

TEST(Borders, UniformBorderStaysInsideTheBox) {
    LayoutBox box;
    box.width = 100;
    box.height = 50;
    box.borderTop = box.borderRight = box.borderBottom = box.borderLeft = 4;
    paintBorderBox(box);
    EXPECT_TRUE(g_strokes.empty());  // no centered stroke spilling 2px outside
    ASSERT_EQ(g_rects.size(), 4u);
    EXPECT_TRUE(allInside(g_rects, 10, 20, 100, 50));
    // Top and bottom span the width; the sides fill the height between them
    EXPECT_FLOAT_EQ(g_rects[0].x, 10);
    EXPECT_FLOAT_EQ(g_rects[0].y, 20);
    EXPECT_FLOAT_EQ(g_rects[0].w, 100);
    EXPECT_FLOAT_EQ(g_rects[0].h, 4);
    EXPECT_FLOAT_EQ(g_rects[1].y, 66);
    EXPECT_FLOAT_EQ(g_rects[2].x, 10);
    EXPECT_FLOAT_EQ(g_rects[2].y, 24);
    EXPECT_FLOAT_EQ(g_rects[2].w, 4);
    EXPECT_FLOAT_EQ(g_rects[2].h, 42);
    EXPECT_FLOAT_EQ(g_rects[3].x, 106);
    // The four pieces cover the border area exactly once: 2 * 100 * 4 + 2 * 42 * 4
    float area = 0;
    for (const auto& r : g_rects) area += r.w * r.h;
    EXPECT_FLOAT_EQ(area, 1136);
}

TEST(Borders, MixedWidthsAndOneSide) {
    LayoutBox box;
    box.width = 80;
    box.height = 30;
    box.borderTop = 1;
    box.borderLeft = 6;
    paintBorderBox(box);
    ASSERT_EQ(g_rects.size(), 2u);
    EXPECT_TRUE(allInside(g_rects, 10, 20, 80, 30));
    EXPECT_FLOAT_EQ(g_rects[1].w, 6);
    EXPECT_FLOAT_EQ(g_rects[1].h, 29);
}

TEST(Borders, BorderWiderThanTheBoxIsClamped) {
    LayoutBox box;
    box.width = 6;
    box.height = 6;
    box.borderTop = box.borderRight = box.borderBottom = box.borderLeft = 5;
    paintBorderBox(box);
    EXPECT_TRUE(allInside(g_rects, 10, 20, 6, 6));
}

TEST(Borders, RoundedBorderStrokeIsInsetByHalfItsWidth) {
    LayoutBox box;
    box.width = 100;
    box.height = 50;
    box.borderRadius = 8;
    box.borderTop = box.borderRight = box.borderBottom = box.borderLeft = 4;
    paintBorderBox(box);
    ASSERT_EQ(g_strokes.size(), 1u);
    const Stroke& s = g_strokes[0];
    EXPECT_FLOAT_EQ(s.thickness, 4);
    // The stroke's outer edge is the border box edge
    EXPECT_FLOAT_EQ(s.x - s.thickness / 2, 10);
    EXPECT_FLOAT_EQ(s.y - s.thickness / 2, 20);
    EXPECT_FLOAT_EQ(s.x + s.w + s.thickness / 2, 110);
    EXPECT_FLOAT_EQ(s.y + s.h + s.thickness / 2, 70);
}

TEST(Borders, TransparentBorderPaintsNothing) {
    LayoutBox box;
    box.width = 40;
    box.height = 40;
    box.borderTop = box.borderRight = box.borderBottom = box.borderLeft = 3;
    box.borderVisible = false;
    paintBorderBox(box);
    EXPECT_TRUE(g_rects.empty());
    EXPECT_TRUE(g_strokes.empty());
}

// ---------------------------------------------------------------------------
// Overflow: clipping, scrolled painting, floats, the overflow shorthand
// ---------------------------------------------------------------------------

std::vector<Tile> g_pushedClips;
int g_poppedClips = 0;
std::vector<Tile> g_links;

/// The first rectangle of that size (h < 0: any height)
const Tile* findRect(const std::vector<Tile>& rects, float w, float h) {
    for (const Tile& r : rects) {
        if (r.w == w && (h < 0 || r.h == h)) return &r;
    }
    return nullptr;
}

struct ClippedPaint {
    std::vector<Tile> rects, clips, links;
};

ClippedPaint paintClipped(LayoutBox& box) {
    g_rects.clear();
    g_pushedClips.clear();
    g_poppedClips = 0;
    g_links.clear();
    ZepraBrowser::setLayoutCallbacks(
        [](float x, float y, float w, float h, uint32_t) { g_rects.push_back({x, y, w, h}); },
        [](float, float, float, float, uint32_t, float) {}, nullptr, nullptr,
        [](float x, float y, float w, float h, const std::string&, const std::string&) { g_links.push_back({x, y, w, h}); },
        nullptr);
    ZepraBrowser::setLayoutClipCallbacks([](float x, float y, float w, float h) { g_pushedClips.push_back({x, y, w, h}); },
                                         [] { g_poppedClips++; });
    ZepraBrowser::paintBox(box, 0, 0, 10000, 0);
    ZepraBrowser::setLayoutCallbacks(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    ZepraBrowser::setLayoutClipCallbacks(nullptr, nullptr);
    return {g_rects, g_pushedClips, g_links};
}

/// A 100 x 50 scroller (2px border) at (10, 10) holding a 100px-tall
/// coloured child and a link scrolled above it
struct Scroller {
    std::unique_ptr<DOMDocument> doc;
    LayoutBox root;
    LayoutBox* box = nullptr;
    LayoutBox* child = nullptr;
    LayoutBox* link = nullptr;

    explicit Scroller(int overflow) {
        ZepraBrowser::elementScrollOffsets().clear();
        HTMLParser parser;
        doc = parser.parse("<!doctype html><div id=s><p id=c>c</p><a id=l href=x>l</a></div>");
        root.children.emplace_back();
        box = &root.children.back();
        box->domElement = doc->getElementById("s");
        box->x = 10; box->y = 10; box->width = 100; box->height = 50;
        box->borderTop = box->borderRight = box->borderBottom = box->borderLeft = 2;
        box->overflowX = box->overflowY = overflow;
        box->children.emplace_back();
        child = &box->children.back();
        child->domElement = doc->getElementById("c");
        child->x = 2; child->y = 2; child->width = 96; child->height = 100;
        child->hasBgColor = true;
        child->bgColor = 0x112233;
        box->children.emplace_back();
        link = &box->children.back();
        link->domElement = doc->getElementById("l");
        link->type = LayoutType::Inline;
        link->x = 2; link->y = 2; link->width = 30; link->height = 16;
        link->text = "l";
        link->isLink = true;
        link->href = "x";
    }
    ~Scroller() { ZepraBrowser::elementScrollOffsets().clear(); }
};

TEST(Overflow, ScrollerClipsToItsPaddingBoxAndPaintsScrolled) {
    Scroller s(ZepraBrowser::kOverflowAuto);
    ZepraBrowser::scrollContainerTo(*s.box, 0, 30);
    ClippedPaint p = paintClipped(s.root);
    ASSERT_EQ(p.clips.size(), 1u);
    EXPECT_FLOAT_EQ(p.clips[0].x, 12);
    EXPECT_FLOAT_EQ(p.clips[0].y, 12);
    EXPECT_FLOAT_EQ(p.clips[0].w, 96);
    EXPECT_FLOAT_EQ(p.clips[0].h, 46);
    EXPECT_EQ(g_poppedClips, 1);
    // The child's background moved up by the scroll position
    const Tile* bg = findRect(p.rects, 96, 100);
    ASSERT_NE(bg, nullptr);
    EXPECT_FLOAT_EQ(bg->y, 10 + 2 - 30);
    EXPECT_FLOAT_EQ(s.child->screenY, 10 + 2 - 30);
    // A scroll thumb on the right, inside the padding box
    const Tile* thumb = findRect(p.rects, 6, -1);
    ASSERT_NE(thumb, nullptr);
    EXPECT_GE(thumb->x, 12);
    EXPECT_LE(thumb->x + thumb->w, 108);
    EXPECT_GT(thumb->y, 12);  // scrolled 30 of 56: the thumb is off the top
    // The link (scrolled to 10 + 2 - 30 = -18 .. -2, above the scrollport) is not clickable
    EXPECT_TRUE(p.links.empty());
}

// scrollbar-width: none (CSS Scrollbars 1 §3): it still scrolls
TEST(Overflow, HiddenScrollbarPaintsNoThumb) {
    Scroller s(ZepraBrowser::kOverflowAuto);
    s.box->hideScrollbarY = true;
    ZepraBrowser::scrollContainerTo(*s.box, 0, 30);
    ClippedPaint p = paintClipped(s.root);
    EXPECT_EQ(findRect(p.rects, 6, -1), nullptr);
    const Tile* bg = findRect(p.rects, 96, 100);
    ASSERT_NE(bg, nullptr);
    EXPECT_FLOAT_EQ(bg->y, 10 + 2 - 30);
}

// The arrow is the native look's: appearance: none has none
TEST(SelectPainting, ArrowOnlyWithTheNativeLook) {
    LayoutBox select;
    select.type = LayoutType::InlineBlock;
    select.isSelect = true;
    select.width = 100;
    select.height = 30;
    EXPECT_NE(findRect(paintClipped(select).rects, 8, 1), nullptr);
    select.selectArrow = false;
    EXPECT_EQ(findRect(paintClipped(select).rects, 8, 1), nullptr);
}

TEST(Overflow, PartlyVisibleLinkIsClickableOnlyInsideTheScrollport) {
    Scroller s(ZepraBrowser::kOverflowAuto);
    ZepraBrowser::scrollContainerTo(*s.box, 0, 10);
    ClippedPaint p = paintClipped(s.root);
    ASSERT_EQ(p.links.size(), 1u);
    // At 10 + 2 - 10 = 2 .. 18 on screen: the part above the padding edge
    // (12) is cut off
    EXPECT_FLOAT_EQ(p.links[0].y, 12);
    EXPECT_FLOAT_EQ(p.links[0].h, 6);
}

TEST(Overflow, HiddenClipsWithoutAThumbAndVisibleDoesNotClip) {
    Scroller hidden(ZepraBrowser::kOverflowHidden);
    ClippedPaint p = paintClipped(hidden.root);
    EXPECT_EQ(p.clips.size(), 1u);
    EXPECT_EQ(findRect(p.rects, 6, -1), nullptr);  // no thumb
    EXPECT_EQ(p.links.size(), 1u);

    Scroller visible(ZepraBrowser::kOverflowVisible);
    p = paintClipped(visible.root);
    EXPECT_TRUE(p.clips.empty());
    EXPECT_EQ(findRect(p.rects, 6, -1), nullptr);
}

TEST(Overflow, ClippingBoxContainsItsFloats) {
    LayoutBox outer;
    outer.domElement = reinterpret_cast<Zepra::WebCore::DOMElement*>(&outer);  // any element
    LayoutBox& f = addBox(outer, LayoutType::Block);
    f.floatType = 1;
    f.cssWidth = ZepraBrowser::LayoutLength::px(50);
    f.cssHeight = ZepraBrowser::LayoutLength::px(80);
    LayoutBox page;
    page.children.push_back(outer);
    ZepraBrowser::layoutBlock(page, 400, 0);
    EXPECT_FLOAT_EQ(page.children.front().height, 0);  // floats hang out of an ordinary block
    EXPECT_FLOAT_EQ(page.height, 80);                  // and the page's root contains them
    outer.overflowY = ZepraBrowser::kOverflowHidden;
    ZepraBrowser::layoutBlock(outer, 400, 0);
    EXPECT_FLOAT_EQ(outer.height, 80);
}

TEST(Cascade, OverflowShorthandTakesOneOrTwoValues) {
    StyledDoc d("<!doctype html><div id=a></div><div id=b></div><div id=c></div><div id=d></div>",
                "#a { overflow: auto } #b { overflow: hidden scroll } #c { overflow-y: clip } #d { overflow: overlay }");
    EXPECT_EQ(d.style("a")->overflowX, OverflowValue::Auto);
    EXPECT_EQ(d.style("a")->overflowY, OverflowValue::Auto);
    EXPECT_EQ(d.style("b")->overflowX, OverflowValue::Hidden);
    EXPECT_EQ(d.style("b")->overflowY, OverflowValue::Scroll);
    EXPECT_EQ(d.style("c")->overflowX, OverflowValue::Visible);
    EXPECT_EQ(d.style("c")->overflowY, OverflowValue::Clip);
    EXPECT_EQ(d.style("d")->overflowY, OverflowValue::Auto);
}

// ---------------------------------------------------------------------------
// position: fixed and sticky, and z-index paint order
// ---------------------------------------------------------------------------

namespace {

struct PaintedRect {
    float x, y, w, h;
    uint32_t color;
};
std::vector<PaintedRect> g_rects;

// Paints `root` at (0, 0) in a 1280x800 viewport and returns its background
// rectangles in the order they were drawn
std::vector<PaintedRect> paintRects(const LayoutBox& root, float scrollY = 0) {
    g_rects.clear();
    ZepraBrowser::setLayoutCallbacks(
        [](float x, float y, float w, float h, uint32_t c) { g_rects.push_back({x, y, w, h, c}); },
        [](float, float, float, float, uint32_t, float) {}, nullptr, nullptr, nullptr, nullptr);
    ZepraBrowser::paintBox(root, 0, 0, 800, scrollY);
    ZepraBrowser::setLayoutCallbacks(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    return g_rects;
}

std::vector<uint32_t> colors(const std::vector<PaintedRect>& rects) {
    std::vector<uint32_t> out;
    for (const auto& r : rects) out.push_back(r.color);
    return out;
}

const PaintedRect* rectOf(const std::vector<PaintedRect>& rects, uint32_t color) {
    for (const auto& r : rects)
        if (r.color == color) return &r;
    return nullptr;
}

LayoutBox& coloured(LayoutBox& parent, uint32_t color, float height, int position = 0) {
    LayoutBox& b = addBox(parent, LayoutType::Block);
    b.hasBgColor = true;
    b.bgColor = color;
    b.cssHeight = LayoutLength{height, LayoutLength::Unit::Px};
    b.height = height;
    b.positionType = position;
    return b;
}

LayoutLength px(float v) { return LayoutLength{v, LayoutLength::Unit::Px}; }

} // namespace

TEST(FixedPosition, LaidOutAgainstTheViewport) {
    LayoutBox root;
    root.type = LayoutType::Block;
    root.paddingLeft = root.paddingTop = 30;
    LayoutBox& wrapper = addBox(root, LayoutType::Block);
    wrapper.marginTop = 200;
    LayoutBox& header = coloured(wrapper, 0x1111, 50, 3);  // top: 0; left: 0; right: 0
    header.cssTop = px(0);
    header.cssLeft = px(0);
    header.cssRight = px(0);
    LayoutBox& fab = addBox(wrapper, LayoutType::Block);  // right: 20px; bottom: 10px
    fab.positionType = 3;
    fab.cssRight = px(20);
    fab.cssBottom = px(10);
    addBox(fab, LayoutType::Inline).text = "abcdefghij";  // 80px wide
    LayoutBox& overlay = addBox(wrapper, LayoutType::Block);  // inset: 0
    overlay.positionType = 3;
    overlay.cssTop = overlay.cssRight = overlay.cssBottom = overlay.cssLeft = px(0);
    coloured(wrapper, 0x2222, 40);  // in flow
    ZepraBrowser::layoutBlock(root, 1280, 0);

    EXPECT_FLOAT_EQ(header.x, 0);
    EXPECT_FLOAT_EQ(header.y, 0);
    EXPECT_FLOAT_EQ(header.width, 1280);
    EXPECT_FLOAT_EQ(fab.width, 80);  // shrinks to its content
    EXPECT_FLOAT_EQ(fab.x, 1280 - 20 - 80);
    EXPECT_FLOAT_EQ(fab.y, 800 - 10 - fab.height);
    EXPECT_FLOAT_EQ(overlay.width, 1280);
    EXPECT_FLOAT_EQ(overlay.height, 800);
    // Out of flow: the in-flow box is the wrapper's first child as far as layout goes
    EXPECT_FLOAT_EQ(child(wrapper, 3)->y, 0);
    EXPECT_FLOAT_EQ(wrapper.height, 40);
}

TEST(FixedPosition, PaintedLastAtTheViewportWhateverTheScroll) {
    LayoutBox root;
    root.type = LayoutType::Block;
    LayoutBox& header = coloured(root, 0xAAAA, 50, 3);
    header.cssTop = px(0);
    header.cssLeft = px(0);
    header.cssRight = px(0);
    coloured(root, 0xBBBB, 2000);
    ZepraBrowser::layoutBlock(root, 1280, 0);

    for (float scroll : {0.0f, 700.0f}) {
        auto rects = paintRects(root, scroll);
        ASSERT_EQ(colors(rects), (std::vector<uint32_t>{0xBBBB, 0xAAAA})) << scroll;
        EXPECT_FLOAT_EQ(rectOf(rects, 0xAAAA)->y, 0) << scroll;
        EXPECT_FLOAT_EQ(rectOf(rects, 0xBBBB)->y, -scroll) << scroll;
    }
    auto fixed = ZepraBrowser::fixedBoxesInPaintOrder(root);
    ASSERT_EQ(fixed.size(), 1u);
    EXPECT_EQ(fixed[0], &header);
}

TEST(ZIndex, PositionedBoxesPaintByZIndex) {
    LayoutBox root;
    root.type = LayoutType::Block;
    LayoutBox& a = coloured(root, 0xA, 10, 1);
    a.zIndex = 2;
    a.zIndexAuto = false;
    LayoutBox& b = coloured(root, 0xB, 10, 1);
    b.zIndex = 1;
    b.zIndexAuto = false;
    coloured(root, 0xC, 10, 1);  // z-index: auto
    coloured(root, 0xD, 10);     // in flow
    ZepraBrowser::layoutBlock(root, 1280, 0);
    EXPECT_EQ(colors(paintRects(root)), (std::vector<uint32_t>{0xD, 0xC, 0xB, 0xA}));
}

TEST(ZIndex, NegativeZIndexGoesUnderInFlowContentThroughAutoAncestors) {
    // <div style="position: relative">       (z-index: auto: no stacking context)
    //   <div style="position: absolute; z-index: -1">grey</div>
    // </div>
    // <div>blue</div>                          grey paints under blue
    LayoutBox root;
    root.type = LayoutType::Block;
    LayoutBox& stack = coloured(root, 0x5, 10, 1);
    LayoutBox& grey = coloured(stack, 0x6, 10, 2);
    grey.zIndex = -1;
    grey.zIndexAuto = false;
    coloured(root, 0x7, 10);
    ZepraBrowser::layoutBlock(root, 1280, 0);
    EXPECT_EQ(colors(paintRects(root)), (std::vector<uint32_t>{0x6, 0x7, 0x5}));

    // A z-index on the wrapper makes it a stacking context: grey stays inside it
    stack.zIndex = 0;
    stack.zIndexAuto = false;
    EXPECT_EQ(colors(paintRects(root)), (std::vector<uint32_t>{0x7, 0x5, 0x6}));
}

TEST(ZIndex, FlexItemsUseZIndexWithoutPositioning) {
    LayoutBox flex = makeFlex(0, 0);
    LayoutBox& first = coloured(flex, 0x1, 10);
    first.zIndex = 1;
    first.zIndexAuto = false;
    coloured(flex, 0x2, 10);
    ZepraBrowser::layoutBlock(flex, 1280, 0);
    EXPECT_EQ(colors(paintRects(flex)), (std::vector<uint32_t>{0x2, 0x1}));
}

// isolation: isolate, will-change and the like start a stacking context, and
// what starts one paints at z-index 0, over the content in flow
TEST(ZIndex, AnIsolatedBoxHoldsItsLayers) {
    LayoutBox root;
    root.type = LayoutType::Block;
    LayoutBox& card = coloured(root, 0x1, 50);
    LayoutBox& button = coloured(card, 0x2, 20);
    LayoutBox& circle = coloured(button, 0x3, 10, 2);
    circle.zIndex = -1;
    circle.zIndexAuto = false;
    coloured(root, 0x4, 10);
    ZepraBrowser::layoutBlock(root, 1280, 0);
    EXPECT_EQ(colors(paintRects(root)), (std::vector<uint32_t>{0x3, 0x1, 0x2, 0x4}));
    button.isolates = true;
    EXPECT_EQ(colors(paintRects(root)), (std::vector<uint32_t>{0x1, 0x4, 0x2, 0x3}));
    EXPECT_FALSE(ZepraBrowser::isAbsoluteContainer(button));
}

TEST(HitTesting, ATranslucentBoxIsOverTheContentInFlow) {
    LayoutBox root;
    root.type = LayoutType::Block;
    LayoutBox& veil = coloured(root, 0x1, 40);
    LayoutBox& next = coloured(root, 0x2, 40);
    next.marginTop = -20;
    ZepraBrowser::layoutBlock(root, 1280, 0);
    paintRects(root);
    EXPECT_EQ(ZepraBrowser::boxAtPoint(root, 50, 30), &next);
    veil.opacity = 0.5f;
    paintRects(root);
    EXPECT_EQ(ZepraBrowser::boxAtPoint(root, 50, 30), &veil);
}

TEST(StickyPosition, SticksUntilItsParentEnds) {
    LayoutBox root;
    root.type = LayoutType::Block;
    coloured(root, 0x1, 300);  // spacer
    LayoutBox& section = coloured(root, 0x2, 500);
    LayoutBox& title = coloured(section, 0x3, 40, 4);
    title.cssTop = px(10);
    coloured(root, 0x4, 2000);  // more page
    ZepraBrowser::layoutBlock(root, 1280, 0);

    auto titleY = [&](float scroll) { return rectOf(paintRects(root, scroll), 0x3)->y; };
    EXPECT_FLOAT_EQ(titleY(0), 300);      // in flow
    EXPECT_FLOAT_EQ(titleY(200), 100);    // still in flow
    EXPECT_FLOAT_EQ(titleY(400), 10);     // stuck 10px from the top
    EXPECT_FLOAT_EQ(titleY(700), 10);
    EXPECT_FLOAT_EQ(titleY(780), -20);    // pushed out with the section's end (800 - 780 - 40)
}

// ---------------------------------------------------------------------------
// CSS Grid
// ---------------------------------------------------------------------------

namespace {

LayoutBox makeGrid(const std::string& columns, const std::string& rows = "", float gap = 0) {
    LayoutBox grid;
    grid.type = LayoutType::Grid;
    grid.gridTemplateColumns = columns;
    grid.gridTemplateRows = rows;
    grid.rowGap = grid.columnGap = grid.gap = gap;
    return grid;
}

LayoutBox& addItem(LayoutBox& grid, float height = 0, const std::string& text = "") {
    LayoutBox& item = addBox(grid, LayoutType::Block);
    if (height > 0) item.cssHeight = LayoutLength::px(height);
    if (!text.empty()) addBox(item, LayoutType::Inline).text = text;
    return item;
}

} // namespace

TEST(GridLayout, FixedAndFlexibleColumnsShareTheWidthAfterGaps) {
    LayoutBox grid = makeGrid("100px 1fr 2fr", "", 20);
    LayoutBox& a = addItem(grid, 10);
    LayoutBox& b = addItem(grid, 10);
    LayoutBox& c = addItem(grid, 10);
    ZepraBrowser::layoutBlock(grid, 700, 0);
    EXPECT_FLOAT_EQ(a.x, 0);
    EXPECT_FLOAT_EQ(a.width, 100);
    EXPECT_FLOAT_EQ(b.x, 120);
    EXPECT_NEAR(b.width, 560 / 3.0f, 0.01);
    EXPECT_NEAR(c.x, 140 + 560 / 3.0f, 0.01);
    EXPECT_NEAR(c.width, 1120 / 3.0f, 0.01);
}

TEST(GridLayout, AutoPlacementFillsRowsAndRowsTakeTheTallestItem) {
    LayoutBox grid = makeGrid("1fr 1fr", "", 10);
    LayoutBox& a = addItem(grid, 40);
    LayoutBox& b = addItem(grid, 60);
    LayoutBox& c = addItem(grid, 30);
    LayoutBox& d = addItem(grid);  // auto height: stretched to its row
    ZepraBrowser::layoutBlock(grid, 410, 0);
    EXPECT_FLOAT_EQ(b.x, 210);
    EXPECT_FLOAT_EQ(a.y, 0);
    EXPECT_FLOAT_EQ(a.height, 40);  // a fixed height is not stretched
    EXPECT_FLOAT_EQ(c.y, 70);
    EXPECT_FLOAT_EQ(d.y, 70);
    EXPECT_FLOAT_EQ(d.height, 30);
    EXPECT_FLOAT_EQ(grid.height, 100);
}

TEST(GridLayout, LinesSpansAndNegativeLinesPlaceItems) {
    LayoutBox grid = makeGrid("repeat(4, 50px)");
    LayoutBox& wide = addItem(grid, 20);
    wide.gridColumnStart = "2";
    wide.gridColumnEnd = "span 2";
    LayoutBox& last = addItem(grid, 20);
    last.gridColumnStart = "-2";
    last.gridColumnEnd = "-1";
    last.gridRowStart = "1";
    LayoutBox& next = addItem(grid, 20);  // auto: the first free cell after the cursor
    ZepraBrowser::layoutBlock(grid, 400, 0);
    EXPECT_FLOAT_EQ(wide.x, 50);
    EXPECT_FLOAT_EQ(wide.width, 100);
    EXPECT_FLOAT_EQ(last.x, 150);
    EXPECT_FLOAT_EQ(last.y, 0);
    EXPECT_FLOAT_EQ(next.x, 0);
    EXPECT_FLOAT_EQ(next.y, 20);
}

TEST(GridLayout, TemplateAreasPlaceNamedItems) {
    LayoutBox grid = makeGrid("120px 1fr", "50px auto");
    grid.gridTemplateAreas = "\"head head\" \"side main\"";
    LayoutBox& main = addItem(grid, 0, "main");
    main.gridRowStart = main.gridRowEnd = main.gridColumnStart = main.gridColumnEnd = "main";
    LayoutBox& head = addItem(grid);
    head.gridRowStart = head.gridRowEnd = head.gridColumnStart = head.gridColumnEnd = "head";
    LayoutBox& side = addItem(grid, 80);
    side.gridRowStart = side.gridRowEnd = side.gridColumnStart = side.gridColumnEnd = "side";
    ZepraBrowser::layoutBlock(grid, 620, 0);
    EXPECT_FLOAT_EQ(head.y, 0);
    EXPECT_FLOAT_EQ(head.width, 620);
    EXPECT_FLOAT_EQ(head.height, 50);
    EXPECT_FLOAT_EQ(side.y, 50);
    EXPECT_FLOAT_EQ(main.x, 120);
    EXPECT_FLOAT_EQ(main.y, 50);
    EXPECT_FLOAT_EQ(main.width, 500);
    EXPECT_FLOAT_EQ(main.height, 80);  // stretched to the row the 80px side sets
}

TEST(GridLayout, AutoFillRepeatsAsManyTracksAsFit) {
    LayoutBox grid = makeGrid("repeat(auto-fill, minmax(200px, 1fr))", "", 10);
    for (int i = 0; i < 4; ++i) addItem(grid, 20);
    ZepraBrowser::layoutBlock(grid, 700, 0);
    // floor((700 + 10) / 210) = 3 columns of (700 - 20) / 3
    auto it = grid.children.begin();
    EXPECT_NEAR(it->width, 680 / 3.0f, 0.01);
    std::advance(it, 3);
    EXPECT_FLOAT_EQ(it->x, 0);
    EXPECT_FLOAT_EQ(it->y, 30);
}

TEST(GridLayout, AutoFitCollapsesEmptyRepeatedTracks) {
    LayoutBox grid = makeGrid("repeat(auto-fit, minmax(100px, 1fr))");
    LayoutBox& a = addItem(grid, 20);
    LayoutBox& b = addItem(grid, 20);
    ZepraBrowser::layoutBlock(grid, 500, 0);
    EXPECT_FLOAT_EQ(a.width, 250);
    EXPECT_FLOAT_EQ(b.x, 250);
    EXPECT_FLOAT_EQ(b.width, 250);
}

TEST(GridLayout, AutoTracksFitContentThenStretchUnlessJustifyStart) {
    LayoutBox grid = makeGrid("auto auto");
    LayoutBox& a = addItem(grid, 0, "abc");       // 24px
    LayoutBox& b = addItem(grid, 0, "abcdefgh");  // 64px
    ZepraBrowser::layoutBlock(grid, 488, 0);
    EXPECT_FLOAT_EQ(a.width, 24 + 200);
    EXPECT_FLOAT_EQ(b.x, 224);
    EXPECT_FLOAT_EQ(b.width, 64 + 200);

    LayoutBox start = makeGrid("auto auto");
    start.justifyContent = 6;  // start
    LayoutBox& c = addItem(start, 0, "abc");
    LayoutBox& d = addItem(start, 0, "abcdefgh");
    ZepraBrowser::layoutBlock(start, 488, 0);
    EXPECT_FLOAT_EQ(c.width, 24);
    EXPECT_FLOAT_EQ(d.x, 24);
    EXPECT_FLOAT_EQ(d.width, 64);
}

TEST(GridLayout, ItemsAlignInTheirAreas) {
    LayoutBox grid = makeGrid("200px", "100px");
    grid.justifyItems = 3;  // center
    grid.alignItems = 2;    // end
    LayoutBox& a = addItem(grid, 0, "abcde");  // 40px wide
    ZepraBrowser::layoutBlock(grid, 500, 0);
    EXPECT_FLOAT_EQ(a.width, 40);
    EXPECT_FLOAT_EQ(a.x, 80);
    EXPECT_FLOAT_EQ(a.y, 100 - a.height);

    LayoutBox self = makeGrid("200px", "100px");
    LayoutBox& b = addItem(self, 0, "abcde");
    b.justifySelf = 2;  // end
    b.alignSelf = 3;    // center
    ZepraBrowser::layoutBlock(self, 500, 0);
    EXPECT_FLOAT_EQ(b.x, 160);
    EXPECT_FLOAT_EQ(b.y, (100 - b.height) / 2);
}

TEST(GridLayout, ColumnFlowFillsColumnsFirst) {
    LayoutBox grid = makeGrid("100px 100px", "30px 30px");
    grid.gridAutoFlowColumn = true;
    LayoutBox& a = addItem(grid);
    LayoutBox& b = addItem(grid);
    LayoutBox& c = addItem(grid);
    ZepraBrowser::layoutBlock(grid, 400, 0);
    EXPECT_FLOAT_EQ(a.x, 0);
    EXPECT_FLOAT_EQ(b.x, 0);
    EXPECT_FLOAT_EQ(b.y, 30);
    EXPECT_FLOAT_EQ(c.x, 100);
    EXPECT_FLOAT_EQ(c.y, 0);
}

TEST(GridLayout, IntrinsicWidthSumsTheTracks) {
    LayoutBox grid = makeGrid("100px auto", "", 10);
    addItem(grid);
    addItem(grid, 0, "abcdefghij");  // 80px
    float minW, maxW;
    ZepraBrowser::intrinsicWidths(grid, minW, maxW);
    EXPECT_FLOAT_EQ(maxW, 190);
    EXPECT_FLOAT_EQ(minW, 190);  // one unbreakable word
}

TEST(GridLayout, DensePackingGoesBackToFillHoles) {
    for (bool dense : {false, true}) {
        LayoutBox grid = makeGrid("repeat(3, 40px)", "", 5);
        grid.gridAutoFlowDense = dense;
        addItem(grid, 30).gridColumnEnd = "span 2";
        LayoutBox& wide = addItem(grid, 30);
        wide.gridColumnEnd = "span 2";
        LayoutBox& c = addItem(grid, 30);
        LayoutBox& d = addItem(grid, 30);
        ZepraBrowser::layoutBlock(grid, 340, 0);
        EXPECT_FLOAT_EQ(wide.y, 35);
        EXPECT_FLOAT_EQ(c.x, 90);
        EXPECT_FLOAT_EQ(c.y, dense ? 0 : 35);
        EXPECT_FLOAT_EQ(d.x, dense ? 90 : 0);
        EXPECT_FLOAT_EQ(d.y, dense ? 35 : 70);
    }
}

TEST(GridLayout, ItemsLockedToARowGrowTheImplicitColumns) {
    LayoutBox grid = makeGrid("50px");
    grid.gridAutoColumns = "30px";
    LayoutBox& a = addItem(grid, 10);
    LayoutBox& b = addItem(grid, 10);
    a.gridRowStart = b.gridRowStart = "1";
    ZepraBrowser::layoutBlock(grid, 300, 0);
    EXPECT_FLOAT_EQ(a.x, 0);
    EXPECT_FLOAT_EQ(b.x, 50);
    EXPECT_FLOAT_EQ(b.y, 0);
    EXPECT_FLOAT_EQ(b.width, 30);
}

TEST(GridLayout, StretchedHeightIsDefiniteInsideTheItem) {
    LayoutBox grid = makeGrid("100px 100px 100px");
    addItem(grid, 90);
    LayoutBox& column = addBox(grid, LayoutType::Flex);
    column.flexDirection = 1;
    column.justifyContent = 1;  // flex-end
    LayoutBox& last = addItem(column, 30);
    LayoutBox& block = addItem(grid);
    block.gridRowStart = "1";
    LayoutBox& half = addBox(block, LayoutType::Block);
    half.cssHeight = ZepraBrowser::LayoutLength::pct(50);
    ZepraBrowser::layoutBlock(grid, 400, 0);
    EXPECT_FLOAT_EQ(column.height, 90);
    EXPECT_FLOAT_EQ(last.y, 60);
    EXPECT_FLOAT_EQ(half.height, 45);
}

TEST(GridLayout, PercentageHeightIsOfTheArea) {
    LayoutBox grid = makeGrid("100px", "80px 40px");
    grid.cssHeight = ZepraBrowser::LayoutLength::px(300);
    addItem(grid);
    LayoutBox& item = addItem(grid);
    item.cssHeight = ZepraBrowser::LayoutLength::pct(50);
    ZepraBrowser::layoutBlock(grid, 100, 0);
    EXPECT_FLOAT_EQ(item.y, 80);
    EXPECT_FLOAT_EQ(item.height, 20);
}

// An item that is not stretched has its percentage limits of its area (§6.2)
TEST(GridLayout, PercentageHeightLimitsAreOfTheArea) {
    auto heightOf = [](float content, LayoutLength minimum, LayoutLength maximum) {
        LayoutBox grid = makeGrid("100px", "36px minmax(0, 1fr)");
        grid.cssHeight = LayoutLength::px(300);
        addItem(grid);
        LayoutBox& item = addItem(grid);
        item.alignSelf = 1;
        item.overflowY = ZepraBrowser::kOverflowAuto;
        item.cssMinHeight = minimum;
        item.cssMaxHeight = maximum;
        addItem(item, content);
        ZepraBrowser::layoutBlock(grid, 100, 0);
        return item.height;
    };
    EXPECT_FLOAT_EQ(heightOf(50, LayoutLength::px(0), LayoutLength::pct(100)), 50);
    EXPECT_FLOAT_EQ(heightOf(400, LayoutLength::px(0), LayoutLength::pct(100)), 264);
    EXPECT_FLOAT_EQ(heightOf(50, LayoutLength::pct(50), LayoutLength::none()), 132);

    // A picture keeps its ratio
    LayoutBox grid = makeGrid("400px", "200px");
    LayoutBox& image = addImage(grid, 400, 800);
    image.cssMaxHeight = LayoutLength::pct(100);
    ZepraBrowser::layoutBlock(grid, 400, 0);
    EXPECT_FLOAT_EQ(image.height, 200);
    EXPECT_FLOAT_EQ(image.width, 100);
}

TEST(GridLayout, MinHeightGivesFlexibleRowsTheirSpace) {
    LayoutBox grid = makeGrid("1fr", "auto 1fr auto");
    grid.cssMinHeight = ZepraBrowser::LayoutLength::px(500);
    LayoutBox& head = addItem(grid, 50);
    LayoutBox& main = addItem(grid);
    LayoutBox& foot = addItem(grid, 30);
    ZepraBrowser::layoutBlock(grid, 400, 0);
    EXPECT_FLOAT_EQ(head.height, 50);
    EXPECT_FLOAT_EQ(main.height, 420);
    EXPECT_FLOAT_EQ(foot.y, 470);
    EXPECT_FLOAT_EQ(grid.height, 500);
}

TEST(GridLayout, AutoMarginsTakeTheFreeSpaceOfTheArea) {
    LayoutBox grid = makeGrid("200px", "100px");
    LayoutBox& item = addItem(grid, 40, "abcde");  // 40px wide
    item.marginLeftAuto = item.marginRightAuto = item.marginTopAuto = true;
    ZepraBrowser::layoutBlock(grid, 200, 0);
    EXPECT_FLOAT_EQ(item.width, 40);
    EXPECT_FLOAT_EQ(item.x, 80);
    EXPECT_FLOAT_EQ(item.y, 60);
}

TEST(GridLayout, MaxWidthLimitsAStretchedItem) {
    LayoutBox grid = makeGrid("1fr");
    LayoutBox& item = addItem(grid, 10);
    item.cssMaxWidth = ZepraBrowser::LayoutLength::px(150);
    ZepraBrowser::layoutBlock(grid, 400, 0);
    EXPECT_FLOAT_EQ(item.width, 150);
}

TEST(GridLayout, ZeroMinWidthOrOverflowLetsAFlexibleTrackShrink) {
    // min-width: auto keeps the track as wide as the longest word (160px)
    for (int kind : {0, 1, 2}) {
        LayoutBox grid = makeGrid("1fr 60px");
        LayoutBox& item = addItem(grid, 0, "abcdefghijklmnopqrst");
        if (kind == 1) item.cssMinWidth = ZepraBrowser::LayoutLength::px(0);
        if (kind == 2) item.overflowX = item.overflowY = ZepraBrowser::kOverflowHidden;
        LayoutBox& side = addItem(grid, 10);
        DOMElement element("div");
        item.domElement = &element;
        ZepraBrowser::layoutBlock(grid, 160, 0);
        EXPECT_FLOAT_EQ(side.x, kind == 0 ? 160 : 100) << kind;
    }
}

TEST(GridLayout, ItemsSpanningAFlexibleTrackDoNotWidenIt) {
    LayoutBox grid = makeGrid("50px 1fr 1fr");
    LayoutBox& wide = addItem(grid, 0, "abcdefghijklmnopqrst");  // 160px
    wide.gridColumnEnd = "span 2";
    LayoutBox& last = addItem(grid, 10);
    ZepraBrowser::layoutBlock(grid, 150, 0);
    EXPECT_FLOAT_EQ(last.x, 100);
}

TEST(GridLayout, MathFunctionsAndPercentagesInTrackLists) {
    LayoutBox grid = makeGrid("calc(50% - 20px) minmax(min(100%, 90px), 1fr)");
    LayoutBox& a = addItem(grid, 10);
    LayoutBox& b = addItem(grid, 10);
    ZepraBrowser::layoutBlock(grid, 400, 0);
    EXPECT_FLOAT_EQ(a.width, 180);
    EXPECT_FLOAT_EQ(b.width, 220);

    LayoutBox fill = makeGrid("repeat(auto-fill, minmax(min(100%, 90px), 1fr))");
    LayoutBox& first = addItem(fill, 10);
    ZepraBrowser::layoutBlock(fill, 200, 0);
    EXPECT_FLOAT_EQ(first.width, 100);
}

TEST(GridLayout, FitContentStopsAtItsLimit) {
    LayoutBox grid = makeGrid("fit-content(50%) fit-content(100px) 1fr");
    LayoutBox& a = addItem(grid, 0, "abcde");              // 40px
    LayoutBox& b = addItem(grid, 0, "aaaa bbbb cccc dddd");  // 152px, words 32px
    LayoutBox& c = addItem(grid, 10);
    ZepraBrowser::layoutBlock(grid, 400, 0);
    EXPECT_FLOAT_EQ(a.width, 40);
    EXPECT_FLOAT_EQ(b.width, 100);
    EXPECT_FLOAT_EQ(c.x, 140);
}

TEST(GridLayout, MinContentWidthOfFlexibleTracksIsTheirOwnContents) {
    LayoutBox grid = makeGrid("1fr 1fr");
    addItem(grid, 0, "abcdefghij");  // 80px
    addItem(grid, 0, "ab");          // 16px
    float minW, maxW;
    ZepraBrowser::intrinsicWidths(grid, minW, maxW);
    EXPECT_FLOAT_EQ(minW, 96);
    EXPECT_FLOAT_EQ(maxW, 160);  // both frs as wide as the widest needs
}

TEST(GridLayout, ImagesThatFollowTheirContainerDoNotWidenTracks) {
    LayoutBox grid = makeGrid("1fr 100px");
    LayoutBox& image = addItem(grid);
    image.isImage = true;
    image.naturalWidth = 1000;
    image.naturalHeight = 500;
    image.cssMaxWidth = ZepraBrowser::LayoutLength::pct(100);
    LayoutBox& side = addItem(grid, 10);
    ZepraBrowser::layoutBlock(grid, 300, 0);
    EXPECT_FLOAT_EQ(image.width, 200);
    EXPECT_FLOAT_EQ(image.height, 100);
    EXPECT_FLOAT_EQ(side.x, 200);
}

TEST(Cascade, GridPlacementShorthands) {
    StyledDoc d("<!doctype html><div id=g><p id=a></p><p id=b></p><p id=c></p></div>",
                "#g { display: grid; gap: 4px 12px; grid-template: \"x y\" 40px / 1fr 2fr; place-items: center start }"
                " #a { grid-area: y } #b { grid-column: 1 / span 2; grid-row: 2 } #c { grid-area: 1 / 2 / 3 / 4;"
                " place-self: end }");
    const CSSComputedStyle* g = d.style("g");
    EXPECT_EQ(g->rowGap.value, 4);
    EXPECT_EQ(g->columnGap.value, 12);
    EXPECT_EQ(g->gridTemplateAreas, "\"x y\"");
    EXPECT_EQ(g->gridTemplateRows, "40px");
    EXPECT_EQ(g->gridTemplateColumns, "1fr 2fr");
    EXPECT_EQ(g->alignItems, JustifyAlign::Center);
    EXPECT_EQ(g->justifyItems, JustifyAlign::Start);
    const CSSComputedStyle* a = d.style("a");
    EXPECT_EQ(a->gridRowStart, "y");
    EXPECT_EQ(a->gridColumnEnd, "y");
    const CSSComputedStyle* b = d.style("b");
    EXPECT_EQ(b->gridColumnStart, "1");
    EXPECT_EQ(b->gridColumnEnd, "span 2");
    EXPECT_EQ(b->gridRowStart, "2");
    EXPECT_EQ(b->gridRowEnd, "auto");
    const CSSComputedStyle* c = d.style("c");
    EXPECT_EQ(c->gridRowStart, "1");
    EXPECT_EQ(c->gridColumnStart, "2");
    EXPECT_EQ(c->gridRowEnd, "3");
    EXPECT_EQ(c->gridColumnEnd, "4");
    EXPECT_EQ(c->alignSelf, JustifyAlign::End);
    EXPECT_EQ(c->justifySelf, JustifyAlign::End);
}

// ---------------------------------------------------------------------------
// Line breaking inside text runs (8px per character, spaces included)
// ---------------------------------------------------------------------------

namespace {

LayoutBox& addRun(LayoutBox& parent, const std::string& text) {
    LayoutBox& run = addBox(parent, LayoutType::Inline);
    run.text = text;
    return run;
}

std::vector<std::string> lineTexts(const LayoutBox& run) {
    std::vector<std::string> out;
    for (const auto& line : run.textLines) out.push_back(run.text.substr(line.start, line.length));
    return out;
}

} // namespace

TEST(TextWrap, LongRunBreaksAtSpacesToFitTheWidth) {
    LayoutBox block;
    LayoutBox& run = addRun(block, "aaaa bbbb cccc dddd");
    ZepraBrowser::layoutBlock(block, 100, 0);
    EXPECT_EQ(lineTexts(run), (std::vector<std::string>{"aaaa bbbb", "cccc dddd"}));
    EXPECT_FLOAT_EQ(run.textLines[1].y, 20);
    EXPECT_FLOAT_EQ(run.height, 40);
    EXPECT_FLOAT_EQ(block.height, 40);
}

TEST(TextWrap, RunStartsOnTheLineItJoins) {
    LayoutBox block;
    addRun(block, "xxxxxxx").spaceAfter = true;  // 56px, then a space (8px)
    LayoutBox& run = addRun(block, "aaaa bbbb cccc");
    run.spaceAfter = true;
    LayoutBox& after = addRun(block, "zz");
    ZepraBrowser::layoutBlock(block, 100, 0);
    EXPECT_EQ(lineTexts(run), (std::vector<std::string>{"aaaa", "bbbb cccc"}));
    EXPECT_FLOAT_EQ(run.x, 0);
    EXPECT_FLOAT_EQ(run.textLines[0].x, 64);
    EXPECT_FLOAT_EQ(run.textLines[1].x, 0);
    // The next run follows the last line, after the space
    EXPECT_FLOAT_EQ(after.x, 72 + 8);
    EXPECT_FLOAT_EQ(after.y, 20);
}

TEST(TextWrap, InlineBoxesAreSeparatedOnlyByTheirWhiteSpace) {
    // "ab<b>cd</b> ef" + "gh": a space only where the source had white space
    LayoutBox block;
    LayoutBox& a = addRun(block, "ab");
    LayoutBox& b = addBox(block, LayoutType::Inline);
    addRun(b, "cd").spaceAfter = true;
    LayoutBox& c = addRun(block, "ef");
    LayoutBox& d = addRun(block, "gh");
    ZepraBrowser::layoutBlock(block, 400, 0);
    EXPECT_FLOAT_EQ(a.x, 0);
    EXPECT_FLOAT_EQ(b.x, 16);       // no space: "abcd"
    EXPECT_FLOAT_EQ(c.x, 32 + 8);   // the space at the end of <b>'s text
    EXPECT_FLOAT_EQ(d.x, 56);       // runs that touch stay together
}

TEST(TextWrap, RunMovesToANewLineWhenItsFirstWordDoesNotFit) {
    LayoutBox block;
    addRun(block, "xxxxxxxxxx").spaceAfter = true;  // 80px
    LayoutBox& run = addRun(block, "aaaa bbbb cccc dddd eeee");
    ZepraBrowser::layoutBlock(block, 100, 0);
    EXPECT_EQ(lineTexts(run), (std::vector<std::string>{"aaaa bbbb", "cccc dddd", "eeee"}));
    EXPECT_FLOAT_EQ(run.y, 20);
    EXPECT_FLOAT_EQ(run.textLines[0].x, 0);
    EXPECT_FLOAT_EQ(block.height, 80);
}

TEST(TextWrap, WordWiderThanTheLineGetsALineOfItsOwn) {
    LayoutBox block;
    LayoutBox& run = addRun(block, "a bbbbbbbbbbbbbbb c");
    ZepraBrowser::layoutBlock(block, 100, 0);
    EXPECT_EQ(lineTexts(run), (std::vector<std::string>{"a", "bbbbbbbbbbbbbbb", "c"}));
}

TEST(TextWrap, TextAlignCentresEachLine) {
    LayoutBox block;
    block.textAlign = 1;
    LayoutBox& run = addRun(block, "aaaa bbbb cccc");
    ZepraBrowser::layoutBlock(block, 100, 0);
    ASSERT_EQ(run.textLines.size(), 2u);
    EXPECT_FLOAT_EQ(run.textLines[0].x, (100 - 72) / 2.0f);
    EXPECT_FLOAT_EQ(run.textLines[1].x, (100 - 32) / 2.0f);
}

TEST(TextAlign, JustifyWidensTheSpacesOfWrappedLines) {
    LayoutBox block;
    block.textAlign = 3;
    LayoutBox& run = addRun(block, "aa bb cc dddd");
    run.spaceAfter = true;
    LayoutBox& bold = addBox(block, LayoutType::Inline);
    LayoutBox& inner = addRun(bold, "ee");
    LayoutBox& rest = addRun(block, "fffffff");
    rest.spaceBefore = true;
    ZepraBrowser::layoutBlock(block, 100, 0);
    // "aa bb cc" is 64px: 18px more for each of its two spaces
    ASSERT_EQ(lineTexts(run), (std::vector<std::string>{"aa bb cc", "dddd"}));
    EXPECT_FLOAT_EQ(run.textLines[0].wordSpacing, 18);
    EXPECT_FLOAT_EQ(run.textLines[0].width, 100);
    // "dddd ee": the <b> ends the second line
    EXPECT_FLOAT_EQ(bold.x, 84);
    EXPECT_FLOAT_EQ(inner.y, 0);
    // The last line keeps its spaces
    EXPECT_FLOAT_EQ(rest.x, 0);
    EXPECT_TRUE(rest.textLines.empty());
}

TEST(TextAlign, JustifyLeavesALineBeforeABreakAlone) {
    LayoutBox block;
    block.textAlign = 3;
    LayoutBox& run = addRun(block, "aa bb");
    addBox(block, LayoutType::Inline).lineBreak = 1;
    addRun(block, "cc");
    ZepraBrowser::layoutBlock(block, 100, 0);
    EXPECT_FLOAT_EQ(run.width, 40);
}

TEST(TextIndent, MovesOnlyTheFirstLineOfTheBlock) {
    LayoutBox block;
    block.textIndent = ZepraBrowser::LayoutLength::px(40);
    LayoutBox& run = addRun(block, "aaaa bbbb cccc");
    ZepraBrowser::layoutBlock(block, 100, 0);
    ASSERT_EQ(lineTexts(run), (std::vector<std::string>{"aaaa", "bbbb cccc"}));
    EXPECT_FLOAT_EQ(run.textLines[0].x, 40);
    EXPECT_FLOAT_EQ(run.textLines[1].x, 0);
    float minW, maxW;
    ZepraBrowser::intrinsicWidths(block, minW, maxW);
    EXPECT_FLOAT_EQ(minW, 72);
    EXPECT_FLOAT_EQ(maxW, 152);

    // Text after a block in the box is not its first line; a percentage is
    // of the content width
    LayoutBox outer;
    outer.textIndent = ZepraBrowser::LayoutLength::pct(10);
    LayoutBox& before = addRun(outer, "aa");
    addBox(outer, LayoutType::Block).height = 10;
    LayoutBox& after = addRun(outer, "bb");
    ZepraBrowser::layoutBlock(outer, 200, 0);
    EXPECT_FLOAT_EQ(before.x, 20);
    EXPECT_FLOAT_EQ(after.x, 0);
}

TEST(PreservedText, SpacesTabsAndNewlinesAreKept) {
    LayoutBox pre;
    pre.noWrap = true;
    LayoutBox& a = addRun(pre, "a\t");
    LayoutBox& bold = addBox(pre, LayoutType::Inline);
    LayoutBox& b = addRun(bold, "b");
    LayoutBox& rest = addRun(pre, "\n  two  x\n\n\tend\n");
    for (LayoutBox* run : {&a, &b, &rest}) {
        run->preserveSpaces = 1;
        run->noWrap = true;
        run->tabSize = 4;
    }
    ZepraBrowser::layoutBlock(pre, 400, 0);
    EXPECT_FLOAT_EQ(bold.x, 32);  // the tab ends at 4 spaces
    ASSERT_EQ(lineTexts(rest), (std::vector<std::string>{"  two  x", "\t", "end"}));
    EXPECT_FLOAT_EQ(rest.textLines[0].width, 64);
    EXPECT_FLOAT_EQ(rest.textLines[2].x, 32);
    // Four lines: one is empty, and the newline at the end starts none
    EXPECT_FLOAT_EQ(rest.y + rest.textLines[2].y, 60);
    EXPECT_FLOAT_EQ(pre.height, 80);
    float minW, maxW;
    ZepraBrowser::intrinsicWidths(pre, minW, maxW);
    EXPECT_FLOAT_EQ(maxW, 64);
    EXPECT_FLOAT_EQ(minW, 64);
}

TEST(PreservedText, PreWrapHangsTheSpacesAtTheLineEnd) {
    LayoutBox block;
    LayoutBox& run = addRun(block, "aaaa  bbbb    cccc");
    run.preserveSpaces = 1;
    ZepraBrowser::layoutBlock(block, 90, 0);
    // "aaaa  bbbb" is 80px; its four spaces go past the edge
    ASSERT_EQ(lineTexts(run), (std::vector<std::string>{"aaaa  bbbb    ", "cccc"}));
    EXPECT_FLOAT_EQ(run.textLines[1].x, 0);
}

TEST(IntrinsicWidths, ABreakEndsTheLine) {
    LayoutBox block;
    addRun(block, "aaaa");
    LayoutBox& span = addBox(block, LayoutType::Inline);
    addRun(span, "bb");
    addBox(span, LayoutType::Inline).lineBreak = 1;
    addRun(span, "ccc");
    float minW, maxW;
    ZepraBrowser::intrinsicWidths(block, minW, maxW);
    EXPECT_FLOAT_EQ(maxW, 48);
}

TEST(TextOverflow, EllipsisReplacesWhatDoesNotFit) {
    StyledDoc d("<!doctype html><div id=clip></div>");
    LayoutBox block;
    block.domElement = d.doc->getElementById("clip");
    block.overflowX = block.overflowY = 1;
    block.textOverflowEllipsis = true;
    LayoutBox& run = addRun(block, "aaaa bbbb");
    run.spaceAfter = true;
    LayoutBox& more = addRun(block, "cccc");
    run.noWrap = more.noWrap = true;
    ZepraBrowser::layoutBlock(block, 100, 0);
    // The ellipsis is 24px here (three bytes): 76px of text fit before it
    ASSERT_EQ(run.textLines.size(), 1u);
    EXPECT_EQ(run.textLines[0].shown, 9u);
    EXPECT_TRUE(run.textLines[0].ellipsis);
    ASSERT_EQ(more.textLines.size(), 1u);
    EXPECT_EQ(more.textLines[0].shown, 0u);
    EXPECT_FALSE(more.textLines[0].ellipsis);
    EXPECT_FLOAT_EQ(more.x, 80);  // the boxes stay where they are
    EXPECT_FLOAT_EQ(more.width, 32);

    ZepraBrowser::layoutBlock(block, 200, 0);  // it all fits
    EXPECT_TRUE(run.textLines.empty());
}

TEST(LineClamp, EndsTheBoxAfterItsLinesWithAnEllipsis) {
    LayoutBox root;
    LayoutBox& block = addBox(root, LayoutType::Block);
    block.flowRoot = true;
    block.lineClamp = 2;
    block.paddingBottom = 5;
    LayoutBox& run = addRun(block, "aaaa bbbb cccc dddd eeee");
    ZepraBrowser::layoutBlock(root, 100, 0);
    EXPECT_FLOAT_EQ(block.height, 45);
    ASSERT_EQ(run.textLines.size(), 3u);
    EXPECT_FALSE(run.textLines[0].ellipsis);
    EXPECT_TRUE(run.textLines[1].ellipsis);
    EXPECT_EQ(run.textLines[1].shown, 9u);  // 72px and the 24px ellipsis fit in 100px

    // The lines of the blocks in it count too; as many as fit need no ellipsis
    LayoutBox outer;
    LayoutBox& clamped = addBox(outer, LayoutType::Block);
    clamped.flowRoot = true;
    clamped.lineClamp = 2;
    LayoutBox& first = addRun(addBox(clamped, LayoutType::Block), "aaaa");
    LayoutBox& second = addRun(addBox(clamped, LayoutType::Block), "bbbb");
    ZepraBrowser::layoutBlock(outer, 100, 0);
    EXPECT_FLOAT_EQ(clamped.height, 40);
    EXPECT_TRUE(second.textLines.empty());
    clamped.lineClamp = 1;
    ZepraBrowser::layoutBlock(outer, 100, 0);
    EXPECT_FLOAT_EQ(clamped.height, 20);
    ASSERT_EQ(first.textLines.size(), 1u);
    EXPECT_TRUE(first.textLines[0].ellipsis);
}

TEST(InlineFlex, SitsOnItsFirstItemsBaseline) {
    LayoutBox block;
    block.lineHeight = 0.001f;
    LayoutBox& flex = addBox(block, LayoutType::Flex);
    flex.inlineLevel = true;
    flex.paddingTop = flex.paddingBottom = 5;
    LayoutBox& item = addBox(flex, LayoutType::Block);
    item.cssWidth = ZepraBrowser::LayoutLength::px(40);
    item.cssHeight = ZepraBrowser::LayoutLength::px(30);
    LayoutBox& other = addBox(block, LayoutType::InlineBlock);
    other.cssWidth = ZepraBrowser::LayoutLength::px(40);
    other.cssHeight = ZepraBrowser::LayoutLength::px(30);
    ZepraBrowser::layoutBlock(block, 400, 0);
    // An item without text: its bottom edge, not the container's
    EXPECT_FLOAT_EQ(flex.firstBaseline, 35);
    EXPECT_FLOAT_EQ(other.y + other.height, flex.y + 35);
}

TEST(InlineFlex, ClippingKeepsItsBaseline) {
    StyledDoc d("<!doctype html><div id=clip></div>");
    LayoutBox block;
    block.lineHeight = 0.001f;
    LayoutBox& flex = addBox(block, LayoutType::Flex);
    flex.inlineLevel = true;
    flex.domElement = d.doc->getElementById("clip");
    flex.overflowX = flex.overflowY = ZepraBrowser::kOverflowHidden;
    ASSERT_TRUE(ZepraBrowser::clipsContent(flex));
    flex.paddingTop = flex.paddingBottom = 5;
    LayoutBox& item = addBox(flex, LayoutType::Block);
    item.cssWidth = ZepraBrowser::LayoutLength::px(40);
    item.cssHeight = ZepraBrowser::LayoutLength::px(30);
    LayoutBox& other = addBox(block, LayoutType::InlineBlock);
    other.cssWidth = ZepraBrowser::LayoutLength::px(40);
    other.cssHeight = ZepraBrowser::LayoutLength::px(30);
    ZepraBrowser::layoutBlock(block, 400, 0);
    EXPECT_FLOAT_EQ(flex.firstBaseline, 35);
    EXPECT_FLOAT_EQ(other.y + other.height, flex.y + 35);
}

TEST(TextWrap, NoWrapKeepsOneLine) {
    LayoutBox block;
    LayoutBox& run = addRun(block, "aaaa bbbb cccc dddd");
    run.noWrap = true;
    ZepraBrowser::layoutBlock(block, 100, 0);
    EXPECT_TRUE(run.textLines.empty());
    EXPECT_FLOAT_EQ(run.width, 152);
}

TEST(TextWrap, MinContentIsTheWidestWord) {
    LayoutBox block;
    addRun(block, "aa bbbbbb c");
    float minW, maxW;
    ZepraBrowser::intrinsicWidths(block, minW, maxW);
    EXPECT_FLOAT_EQ(minW, 48);
    EXPECT_FLOAT_EQ(maxW, 88);
}

TEST(TextWrap, GridColumnWrapsItsText) {
    LayoutBox grid;
    grid.type = LayoutType::Grid;
    grid.gridTemplateColumns = "100px 1fr";
    LayoutBox& item = addBox(grid, LayoutType::Block);
    addRun(item, "aaaa bbbb cccc dddd");
    addBox(grid, LayoutType::Block);
    ZepraBrowser::layoutBlock(grid, 600, 0);
    EXPECT_FLOAT_EQ(item.width, 100);
    EXPECT_FLOAT_EQ(item.height, 40);
}

namespace {
struct DrawnText {
    std::string text;
    float x, y;
};
std::vector<DrawnText> g_drawn;
}

TEST(TextWrap, EachLineIsPaintedAtItsPosition) {
    g_drawn.clear();
    ZepraBrowser::setLayoutCallbacks(
        [](float, float, float, float, uint32_t) {}, [](float, float, float, float, uint32_t, float) {},
        [](const std::string& t, float x, float y, uint32_t, float, const LayoutBox*) { g_drawn.push_back({t, x, y}); },
        [](const std::string& t, float size, const LayoutBox*) { return t.size() * size * 0.5f; }, nullptr, nullptr);
    LayoutBox block;
    LayoutBox& run = addRun(block, "aaaa bbbb cccc dddd");
    ZepraBrowser::layoutBlock(block, 100, 0);
    ZepraBrowser::paintBox(block, 10, 50, 10000, 0);
    ZepraBrowser::setLayoutCallbacks(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    ASSERT_EQ(run.textLines.size(), 2u);
    ASSERT_EQ(g_drawn.size(), 2u);
    EXPECT_EQ(g_drawn[0].text, "aaaa bbbb");
    EXPECT_EQ(g_drawn[1].text, "cccc dddd");
    EXPECT_FLOAT_EQ(g_drawn[0].x, 10);
    EXPECT_FLOAT_EQ(g_drawn[1].y - g_drawn[0].y, 20);
}

// ---------------------------------------------------------------------------
// Web components: <template> contents, custom element names, shadow trees
// ---------------------------------------------------------------------------

TEST(TemplateContents, ParserPutsChildrenInTheContentFragment) {
    HTMLParser parser;
    auto doc = parser.parse("<!doctype html><template id=t><p id=inner>x</p><!--c--></template>");
    DOMElement* t = doc->getElementById("t");
    ASSERT_NE(t, nullptr);
    EXPECT_FALSE(t->hasChildNodes());
    DOMDocumentFragment* content = t->templateContent();
    ASSERT_NE(content, nullptr);
    EXPECT_EQ(content->childNodes().size(), 2u);
    EXPECT_EQ(content->templateHost(), t);
    EXPECT_EQ(doc->getElementById("inner"), nullptr);  // inert: not in the document
    EXPECT_EQ(t->innerHTML(), "<p id=\"inner\">x</p><!--c-->");
    auto clone = t->cloneNode(true);
    EXPECT_EQ(static_cast<DOMElement*>(clone.get())->templateContent()->childNodes().size(), 2u);
}

TEST(CustomElementNames, ValidAndReserved) {
    EXPECT_TRUE(isValidCustomElementName("x-foo"));
    EXPECT_TRUE(isValidCustomElementName("ytd-app"));
    EXPECT_FALSE(isValidCustomElementName("div"));
    EXPECT_FALSE(isValidCustomElementName("X-foo"));
    EXPECT_FALSE(isValidCustomElementName("1-a"));
    EXPECT_FALSE(isValidCustomElementName("font-face"));
    EXPECT_EQ(DOMElement("x-a").customElementState(), CustomElementState::Undefined);
    EXPECT_EQ(DOMElement("div").customElementState(), CustomElementState::Uncustomized);
}

TEST(CustomElements, DefinedPseudoClass) {
    StyledDoc d("<!doctype html><x-a id=a>x</x-a><x-b id=b>y</x-b>", "x-a:not(:defined) { display: none; } :defined { padding-left: 3px; }");
    EXPECT_EQ(d.style("a")->display, DisplayValue::None);
    EXPECT_FLOAT_EQ(d.style("b")->paddingLeft.value, 0.0f);
    d.doc->getElementById("a")->setCustomElementState(CustomElementState::Custom);
    d.css->invalidate();
    EXPECT_NE(d.style("a")->display, DisplayValue::None);
    EXPECT_FLOAT_EQ(d.style("a")->paddingLeft.value, 3.0f);
}

TEST(ShadowTrees, FlatTreeSlotsAndScopedStyles) {
    StyledDoc d("<!doctype html><div id=host><span id=named slot=s>n</span><b id=plain>p</b></div>",
                "span { color: #ff0000; } i { font-size: 30px; } div { border-top: 1px solid #000; }");
    DOMElement* host = d.doc->getElementById("host");
    DOMShadowRoot* root = host->attachShadow(true);
    HTMLParser parser;
    for (auto& n : parser.parseFragmentNodes(
             "<style>:host { border-top: 5px solid #000; padding-left: 7px; } i { color: #00ff00; } :host > p { font-size: 12px; } .x span { color: #00ff00; }</style>"
             "<p id=top class=x><slot name=s></slot></p><i id=em><slot>fallback</slot></i>", "div")) {
        root->appendChild(std::move(n));
    }
    // Flat tree: the shadow tree's children, slots replaced by what they get
    std::vector<DOMNode*> kids = flatTreeChildren(host);
    ASSERT_EQ(kids.size(), 3u);  // <style>, <p>, <i>
    auto* p = static_cast<DOMElement*>(kids[1]);
    std::vector<DOMNode*> pKids = flatTreeChildren(p);
    ASSERT_EQ(pKids.size(), 1u);
    EXPECT_EQ(pKids[0], d.doc->getElementById("named"));
    std::vector<DOMNode*> iKids = flatTreeChildren(kids[2]);
    ASSERT_EQ(iKids.size(), 1u);
    EXPECT_EQ(iKids[0], d.doc->getElementById("plain"));
    EXPECT_EQ(assignedSlot(d.doc->getElementById("plain"))->getAttribute("name"), "");
    EXPECT_EQ(flatTreeParentElement(p), host);
    EXPECT_EQ(shadowIncludingRoot(p), d.doc.get());

    d.css->syncShadowStyles(d.doc.get());
    d.css->invalidate();
    DOMElement* em = static_cast<DOMElement*>(kids[2]);
    // The shadow tree's sheet applies inside; the document's does not
    EXPECT_EQ(d.css->getComputedStyle(em)->color.g, 0xff);
    EXPECT_FLOAT_EQ(d.css->getComputedStyle(em)->fontSize, 16.0f);
    EXPECT_FLOAT_EQ(d.css->getComputedStyle(p)->fontSize, 12.0f);
    // The document's rules win over :host for the host
    EXPECT_FLOAT_EQ(d.css->getComputedStyle(host)->borderTopWidth, 1.0f);
    EXPECT_FLOAT_EQ(d.css->getComputedStyle(host)->paddingLeft.value, 7.0f);
    // A slotted element keeps the document's rules (the tree has no ::slotted())
    EXPECT_EQ(d.css->getComputedStyle(d.doc->getElementById("named"))->color.r, 0xff);
}

// ::slotted() reaches a slot's nodes from inside, ::part() a tree's parts
// from outside; the outer tree wins in both (CSS Scoping §3.3)
TEST(ShadowTrees, SlottedAndPart) {
    StyledDoc d("<!doctype html><div id=host><span id=a class=x>n</span><span id=b>p</span></div>",
                "#b { font-size: 11px; } #host::part(label):not(:hover) { } #host::part(label) { padding-left: 9px; } "
                "#host::part(label big) { color: #00ff00; } i { padding-left: 1px; }");
    DOMElement* host = d.doc->getElementById("host");
    DOMShadowRoot* root = host->attachShadow(true);
    HTMLParser parser;
    for (auto& n : parser.parseFragmentNodes(
             "<style>::slotted(span) { font-size: 30px; } slot::slotted(.x) { padding-left: 4px; } i { padding-left: 2px; }"
             "::slotted(b) { padding-left: 50px; }</style><i part='label small'></i><slot></slot>", "div")) {
        root->appendChild(std::move(n));
    }
    d.css->syncShadowStyles(d.doc.get());
    d.css->invalidate();
    EXPECT_FLOAT_EQ(d.style("a")->fontSize, 30.0f);
    EXPECT_FLOAT_EQ(d.style("a")->paddingLeft.value, 4.0f);
    EXPECT_FLOAT_EQ(d.style("b")->fontSize, 11.0f);   // the document's rule wins
    EXPECT_FLOAT_EQ(d.style("b")->paddingLeft.value, 0.0f);
    auto* part = static_cast<DOMElement*>(flatTreeChildren(host)[1]);
    EXPECT_FLOAT_EQ(d.css->getComputedStyle(part)->paddingLeft.value, 9.0f);
    EXPECT_NE(d.css->getComputedStyle(part)->color.g, 0xff);   // it has only one of the two names
}

// ---------------------------------------------------------------------------
// Tailwind v4 cascade: layers, selector lists, color-mix(), line-height
// ---------------------------------------------------------------------------

TEST(CascadeLayers, LaterLayersAndUnlayeredRulesWin) {
    // Preflight's "*,:after,:before" zeroes padding in the base layer; the
    // utilities layer comes later and wins whatever the specificity
    StyledDoc d("<!doctype html><div id=a class=p6>x</div><div id=b class=p6 data-x>y</div>"
                "<div id=c class=imp>z</div>",
                "@layer theme, base, components, utilities;"
                "@layer utilities { .p6 { padding-left: 24px; } }"
                "@layer base { *, :after, :before { padding: 0; } [data-x] { padding-left: 1px; } }"
                "#b { padding-left: 5px; }"
                "@layer base { .imp { color: #00ff00 !important; } }"
                "@layer utilities { .imp { color: #0000ff !important; } }");
    EXPECT_FLOAT_EQ(d.style("a")->paddingLeft.value, 24.0f);
    // Unlayered beats every layer
    EXPECT_FLOAT_EQ(d.style("b")->paddingLeft.value, 5.0f);
    // !important reverses the layer order: the earlier layer wins
    EXPECT_EQ(d.style("c")->color.g, 0xff);
    EXPECT_EQ(d.style("c")->color.b, 0);
}

TEST(Cascade, SelectorListUsesTheMatchingSelectorsSpecificity) {
    // "*, :before, :after" is (0,0,0) for an element: :before and :after
    // are pseudo-elements, and a list counts only the selector that matches
    StyledDoc d("<!doctype html><div id=a class=p>x</div>",
                ".p { margin-left: 8px; } *, :before, :after { margin: 0; } #z, div { margin-top: 3px; }");
    EXPECT_FLOAT_EQ(d.style("a")->marginLeft.value, 8.0f);
    EXPECT_FLOAT_EQ(d.style("a")->marginTop.value, 3.0f);
}

TEST(Colors, ColorMixWithTransparentKeepsTheHue) {
    StyledDoc d("<!doctype html><div id=a>x</div><div id=b>y</div>",
                ":root { --ink: #0a0a0b; }"
                "#a { background-color: color-mix(in oklab, var(--ink) 70%, transparent); }"
                "#b { background-color: color-mix(in srgb, #ff0000, #0000ff); }");
    CSSColor a = d.style("a")->backgroundColor;
    EXPECT_EQ(a.r, 0x0a);
    EXPECT_EQ(a.b, 0x0b);
    EXPECT_EQ(a.a, 179);  // 70% of 255
    CSSColor b = d.style("b")->backgroundColor;
    EXPECT_EQ(b.r, 128);
    EXPECT_EQ(b.b, 128);
    EXPECT_EQ(b.a, 255);
}

TEST(Cascade, TextDecorationInheritDropsTheLinkUnderline) {
    StyledDoc d("<!doctype html><p><a id=a href=x>x</a></p><u><a id=b href=y>y</a></u>",
                "a { text-decoration: inherit; }");
    EXPECT_EQ(d.style("a")->textDecoration, "none");
    EXPECT_NE(d.style("b")->textDecoration.find("underline"), std::string::npos);
}

TEST(LineHeight, NumbersScaleAndLengthsInheritAsPx) {
    StyledDoc d("<!doctype html><div id=a><h1 id=b>x</h1></div><div id=c><h1 id=e>y</h1></div><p id=f>z</p>",
                "#a { line-height: 1.5; } #b { font-size: 40px; } #c { line-height: 20px; } #e { font-size: 40px; }");
    EXPECT_FLOAT_EQ(d.style("b")->usedLineHeight(), 60.0f);  // 1.5 x 40px
    EXPECT_FLOAT_EQ(d.style("e")->usedLineHeight(), 20.0f);  // 20px, inherited as is
    EXPECT_FLOAT_EQ(d.style("f")->usedLineHeight(), 0.0f);   // normal
}

TEST(LineHeight, SetsTheTextLineBoxHeight) {
    LayoutBox block;
    block.type = LayoutType::Block;
    LayoutBox& run = addBox(block, LayoutType::Inline);
    run.text = "aaaa bbbb cccc";
    run.lineHeight = 30;
    ZepraBrowser::layoutBlock(block, 80, 0);  // 2 lines at 8px per byte
    EXPECT_FLOAT_EQ(run.textLines[1].y, 30);
    EXPECT_FLOAT_EQ(block.height, 60);
}

TEST(FontShorthand, SetsTheLonghandsAndResetsTheRest) {
    StyledDoc d("<!doctype html><div id=a>x</div><div id=b>y</div><div id=c>z</div><div id=e>w</div>",
                "div { font-style: italic; line-height: 3; }"
                "#a { font: 16px/20px \"Liberation Sans\", Arial, sans-serif; }"
                "#b { font: italic bold 12px Georgia, serif; }"
                "#c { font: small-caps 600 2em/1.5 monospace; }"
                "#e { font: 20px; }");  // no family: invalid, ignored
    const auto* a = d.style("a");
    EXPECT_FLOAT_EQ(a->fontSize, 16);
    EXPECT_FLOAT_EQ(a->usedLineHeight(), 20);
    EXPECT_EQ(a->fontFamily, "\"Liberation Sans\", Arial, sans-serif");
    EXPECT_EQ(a->fontStyle, FontStyle::Normal);  // reset by the shorthand
    const auto* b = d.style("b");
    EXPECT_EQ(b->fontStyle, FontStyle::Italic);
    EXPECT_EQ(b->fontWeight, FontWeight::Bold);
    EXPECT_FLOAT_EQ(b->fontSize, 12);
    EXPECT_FLOAT_EQ(b->usedLineHeight(), 0);  // reset to normal
    EXPECT_EQ(b->fontFamily, "Georgia, serif");
    const auto* c = d.style("c");
    EXPECT_EQ(c->fontWeight, FontWeight::W600);
    EXPECT_FLOAT_EQ(c->fontSize, 32);
    EXPECT_FLOAT_EQ(c->usedLineHeight(), 48);
    const auto* e = d.style("e");
    EXPECT_FLOAT_EQ(e->fontSize, 16);
    EXPECT_FLOAT_EQ(e->usedLineHeight(), 48);  // line-height: 3 still applies
}

TEST(FontSize, KeywordsAndPercentages) {
    StyledDoc d("<!doctype html><div id=p><span id=a>a</span><span id=b>b</span><span id=c>c</span>"
                "<span id=e>e</span></div>",
                "#p { font-size: 20px; } #a { font-size: small; } #b { font-size: xx-large; }"
                "#c { font-size: 150%; } #e { font-size: larger; }");
    EXPECT_FLOAT_EQ(d.style("a")->fontSize, 13);
    EXPECT_FLOAT_EQ(d.style("b")->fontSize, 32);
    EXPECT_FLOAT_EQ(d.style("c")->fontSize, 30);
    EXPECT_FLOAT_EQ(d.style("e")->fontSize, 24);
}

namespace {
// A font with ascent 14, descent 3 and line gap 1 at 16px (Liberation Sans)
bool sixteenPxMetrics(const LayoutBox& box, float& ascent, float& descent, float& gap) {
    if (box.fontSize != 16) return false;
    ascent = 14;
    descent = 3;
    gap = 1;
    return true;
}
} // namespace

TEST(FontMetrics, NormalLineHeightAndInlineBoxesComeFromTheFont) {
    ZepraBrowser::setFontMetricsCallback(sixteenPxMetrics);
    LayoutBox block;
    block.type = LayoutType::Block;
    LayoutBox& run = addBox(block, LayoutType::Inline);
    run.text = "aaaa";
    ZepraBrowser::layoutBlock(block, 400, 0);
    EXPECT_FLOAT_EQ(block.height, 18);  // ascent + descent + line gap

    // line-height 20: the span's box is its content area (17), its top one
    // pixel down (half the 3px leading, rounded down)
    LayoutBox block2;
    block2.type = LayoutType::Block;
    block2.lineHeight = 20;
    LayoutBox& span = addBox(block2, LayoutType::Inline);
    span.lineHeight = 20;
    span.bgColor = 0xff0000;
    span.hasBgColor = true;
    LayoutBox& text = addBox(span, LayoutType::Inline);
    text.text = "aaaa";
    text.lineHeight = 20;
    ZepraBrowser::layoutBlock(block2, 400, 0);
    ZepraBrowser::setFontMetricsCallback(nullptr);
    EXPECT_FLOAT_EQ(block2.height, 20);
    EXPECT_FLOAT_EQ(span.y, 1);
    EXPECT_FLOAT_EQ(span.height, 17);
}

TEST(FlexLayout, ColumnItemsDoNotShrinkBelowTheirContent) {
    // body { min-height: 100vh; display: flex; flex-direction: column }
    // main { flex: 1 } holding more than the viewport: main and the column
    // grow to the content (min-height: auto, CSS Flexbox §4.5)
    LayoutBox flex = makeFlex(1, 0);
    flex.cssMinHeight = LayoutLength::px(100);
    LayoutBox& main = addBox(flex, LayoutType::Block);
    main.flexGrow = 1;
    main.flexBasis = LayoutLength::px(0);
    LayoutBox& content = addBox(main, LayoutType::Block);
    content.cssHeight = LayoutLength::px(300);
    LayoutBox& footer = addBox(flex, LayoutType::Block);
    footer.cssHeight = LayoutLength::px(20);
    ZepraBrowser::layoutBlock(flex, 500, 0);
    EXPECT_FLOAT_EQ(main.height, 300);
    EXPECT_FLOAT_EQ(footer.y, 300);
    EXPECT_FLOAT_EQ(flex.height, 320);
}

TEST(FlexLayout, NonShrinkingRowItemKeepsItsMaxContentWidth) {
    // A shrink-0 track wider than the line keeps its items on one line each
    LayoutBox flex = makeFlex(0, 0);
    LayoutBox& track = addBox(flex, LayoutType::Flex);
    track.flexShrink = 0;
    for (int i = 0; i < 3; i++) {
        LayoutBox& item = addBox(track, LayoutType::Inline);
        item.flexShrink = 0;
        LayoutBox& run = addBox(item, LayoutType::Inline);
        run.text = "aaaa bbbb";  // 72px
    }
    ZepraBrowser::layoutBlock(flex, 100, 0);
    EXPECT_FLOAT_EQ(track.width, 216);
    for (const auto& item : track.children) EXPECT_FLOAT_EQ(item.height, 20);
}

TEST(FixedLayout, ContainingBlockLeavesOutThePageScrollbar) {
    ZepraBrowser::setLayoutViewport(1000, 600, 0, 0, 15);
    LayoutBox root;
    root.type = LayoutType::Block;
    LayoutBox& nav = addBox(root, LayoutType::Flex);
    nav.positionType = 3;
    nav.cssTop = nav.cssLeft = nav.cssRight = LayoutLength::px(0);
    nav.paddingLeft = nav.paddingRight = 48;
    nav.justifyContent = 3;  // space-between
    LayoutBox& a = addBox(nav, LayoutType::Block);
    a.cssWidth = a.cssHeight = LayoutLength::px(20);
    LayoutBox& b = addBox(nav, LayoutType::Block);
    b.cssWidth = b.cssHeight = LayoutLength::px(20);
    ZepraBrowser::layoutBlock(root, 985, 0);
    EXPECT_FLOAT_EQ(nav.x, 0);
    EXPECT_FLOAT_EQ(nav.width, 985);
    EXPECT_FLOAT_EQ(b.x + b.width, 985 - 48);
    ZepraBrowser::setLayoutViewport(0, 0);
}

TEST(TextWrap, PreservedNewlinesBreakTheRun) {
    // white-space: pre-line keeps "\n" in the run
    LayoutBox block;
    block.type = LayoutType::Block;
    LayoutBox& run = addBox(block, LayoutType::Inline);
    run.text = "ab cd\nefg";
    ZepraBrowser::layoutBlock(block, 1000, 0);
    EXPECT_EQ(lineTexts(run), (std::vector<std::string>{"ab cd", "efg"}));
    EXPECT_FLOAT_EQ(run.width, 40);
    EXPECT_FLOAT_EQ(block.height, 40);
}

TEST(TextWrap, InlineElementAroundOneRunBreaksAcrossLines) {
    // "xxxxxx <em>aaaa bbbb cccc</em>" in 100px: <em> starts on the first line
    LayoutBox block;
    block.type = LayoutType::Block;
    addRun(block, "xxxxxx").spaceAfter = true;  // 48px + 8px space
    LayoutBox& em = addBox(block, LayoutType::Inline);
    LayoutBox& run = addRun(em, "aaaa bbbb cccc");
    ZepraBrowser::layoutBlock(block, 100, 0);
    EXPECT_EQ(lineTexts(run), (std::vector<std::string>{"aaaa", "bbbb cccc"}));
    EXPECT_FLOAT_EQ(run.textLines[0].x, 56);
    EXPECT_FLOAT_EQ(em.x, 0);
    EXPECT_FLOAT_EQ(em.height, 40);
}

// ---------------------------------------------------------------------------
// Opacity multiplies down the painted tree (text runs have none of their own)
// ---------------------------------------------------------------------------

namespace {
std::vector<std::pair<std::string, float>> g_textOpacity;
}

TEST(PaintOpacity, TextTakesTheProductOfItsAncestorsOpacity) {
    g_textOpacity.clear();
    ZepraBrowser::setLayoutCallbacks(
        [](float, float, float, float, uint32_t) {}, [](float, float, float, float, uint32_t, float) {},
        [](const std::string& text, float, float, uint32_t, float, const LayoutBox* box) {
            g_textOpacity.push_back({text, box ? box->paintOpacity : -1.0f});
        },
        nullptr, nullptr, nullptr);
    LayoutBox root;
    root.width = 400; root.height = 200;
    LayoutBox outer;
    outer.type = LayoutType::Block; outer.width = 400; outer.height = 100; outer.opacity = 0.5f;
    LayoutBox inner;
    inner.type = LayoutType::Block; inner.width = 400; inner.height = 50; inner.opacity = 0.5f;
    LayoutBox run;
    run.type = LayoutType::Text; run.text = "quarter"; run.width = 100; run.height = 20;
    inner.children.push_back(run);
    outer.children.push_back(inner);
    LayoutBox hidden;
    hidden.type = LayoutType::Block; hidden.y = 100; hidden.width = 400; hidden.height = 50; hidden.opacity = 0.0f;
    LayoutBox hiddenRun = run;
    hiddenRun.text = "hidden";
    hidden.children.push_back(hiddenRun);
    LayoutBox plain = run;
    plain.y = 150;
    plain.text = "full";
    root.children.push_back(outer);
    root.children.push_back(hidden);
    root.children.push_back(plain);
    ZepraBrowser::paintBox(root, 0, 0, 10000, 0);
    ZepraBrowser::setLayoutCallbacks(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    ASSERT_EQ(g_textOpacity.size(), 2u);
    // A translucent box paints at the z-index 0 level, after the content in flow (CSS Color 4, 3.2)
    EXPECT_EQ(g_textOpacity[0].first, "full");
    EXPECT_FLOAT_EQ(g_textOpacity[0].second, 1.0f);
    EXPECT_EQ(g_textOpacity[1].first, "quarter");
    EXPECT_FLOAT_EQ(g_textOpacity[1].second, 0.25f);
}

// ---------------------------------------------------------------------------
// CSS transforms: parsing, painting through the matrix, stacking, hit testing
// ---------------------------------------------------------------------------

namespace {

bool near(float a, float b) { return std::fabs(a - b) < 1e-3f; }

struct PaintRecord {
    std::vector<std::array<float, 6>> pushes;
    int pops = 0;
    std::vector<std::array<float, 4>> clips;
    std::vector<std::string> texts;
    std::vector<std::pair<float, float>> textAt;
};
PaintRecord g_paint;

void installRecorder() {
    g_paint = {};
    ZepraBrowser::setLayoutCallbacks(
        [](float, float, float, float, uint32_t) {}, [](float, float, float, float, uint32_t, float) {},
        [](const std::string& text, float x, float y, uint32_t, float, const LayoutBox*) {
            g_paint.texts.push_back(text);
            g_paint.textAt.push_back({x, y});
        },
        nullptr, nullptr, nullptr);
    ZepraBrowser::setTransformCallbacks(
        [](const float m[6]) { g_paint.pushes.push_back({m[0], m[1], m[2], m[3], m[4], m[5]}); },
        [] { g_paint.pops++; });
    ZepraBrowser::setLayoutClipCallbacks(
        [](float x, float y, float w, float h) { g_paint.clips.push_back({x, y, w, h}); }, [] {});
}

void removeRecorder() {
    ZepraBrowser::setLayoutCallbacks(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    ZepraBrowser::setTransformCallbacks(nullptr, nullptr);
    ZepraBrowser::setLayoutClipCallbacks(nullptr, nullptr);
}

LayoutBox& textBox(LayoutBox& parent, const std::string& text, float x, float y, float w, float h) {
    LayoutBox& b = addBox(parent, LayoutType::Block);
    b.x = x; b.y = y; b.width = w; b.height = h;
    LayoutBox& run = addBox(b, LayoutType::Text);
    run.text = text;
    run.width = w; run.height = 20;
    return b;
}

}  // namespace

TEST(BoxTransform, ParsesTheTransformFunctions) {
    using ZepraBrowser::Affine;
    Affine m;
    ASSERT_TRUE(ZepraBrowser::parseTransformList("translate(10px, 50%)", 200, 100, 16, m));
    EXPECT_TRUE(near(m.e, 10) && near(m.f, 50) && m.isTranslation());
    // Tailwind's -translate-x-1/2: calc(calc(1 / 2 * 100%) * -1)
    ASSERT_TRUE(ZepraBrowser::parseTransformList("translateX(calc(calc(1 / 2 * 100%) * -1))", 200, 100, 16, m));
    EXPECT_TRUE(near(m.e, -100));
    ASSERT_TRUE(ZepraBrowser::parseTransformList("translate3d(0px, -2em, 5px) scale(2)", 0, 0, 10, m));
    EXPECT_TRUE(near(m.a, 2) && near(m.d, 2) && near(m.f, -20));
    ASSERT_TRUE(ZepraBrowser::parseTransformList("rotate(90deg)", 0, 0, 16, m));
    EXPECT_TRUE(near(m.a, 0) && near(m.b, 1) && near(m.c, -1) && near(m.d, 0));
    ASSERT_TRUE(ZepraBrowser::parseTransformList("rotate(0.25turn) translateX(10px)", 0, 0, 16, m));
    EXPECT_TRUE(near(m.e, 0) && near(m.f, 10));  // the translation turns with the box
    ASSERT_TRUE(ZepraBrowser::parseTransformList("skewX(45deg)", 0, 0, 16, m));
    EXPECT_TRUE(near(m.c, 1));
    ASSERT_TRUE(ZepraBrowser::parseTransformList("matrix(1, 0.5, 0, 1, 7, 8)", 0, 0, 16, m));
    EXPECT_TRUE(near(m.b, 0.5f) && near(m.e, 7) && near(m.f, 8));
    ASSERT_TRUE(ZepraBrowser::parseTransformList("none", 0, 0, 16, m));
    EXPECT_TRUE(m.isIdentity());
    // Invalid lists are no transform
    EXPECT_FALSE(ZepraBrowser::parseTransformList("translate(10px", 0, 0, 16, m));
    EXPECT_FALSE(ZepraBrowser::parseTransformList("wobble(3)", 0, 0, 16, m));
    EXPECT_FALSE(ZepraBrowser::parseTransformList("translateX(5)", 0, 0, 16, m));
}

TEST(BoxTransform, IndividualPropertiesOriginAndResolvedValue) {
    EXPECT_EQ(ZepraBrowser::individualTransformFunctions("0 100%", "none", ""), "translate(0, 100%)");
    EXPECT_EQ(ZepraBrowser::individualTransformFunctions("10px", "45deg", "1.5"),
              "translate(10px) rotate(45deg) scale(1.5)");
    EXPECT_EQ(ZepraBrowser::individualTransformFunctions("", "x 30deg", "none"), "rotateX(30deg)");
    float x = 0, y = 0;
    ZepraBrowser::parseTransformOrigin("", 200, 100, 16, x, y);
    EXPECT_TRUE(near(x, 100) && near(y, 50));
    ZepraBrowser::parseTransformOrigin("left top", 200, 100, 16, x, y);
    EXPECT_TRUE(near(x, 0) && near(y, 0));
    ZepraBrowser::parseTransformOrigin("bottom right", 200, 100, 16, x, y);
    EXPECT_TRUE(near(x, 200) && near(y, 100));
    ZepraBrowser::parseTransformOrigin("25% 10px", 200, 100, 16, x, y);
    EXPECT_TRUE(near(x, 50) && near(y, 10));
    EXPECT_EQ(ZepraBrowser::resolvedTransformValue("translateY(100%)", 50, 40, 16), "matrix(1, 0, 0, 1, 0, 40)");
    EXPECT_EQ(ZepraBrowser::resolvedTransformValue("none", 50, 40, 16), "none");
    EXPECT_EQ(ZepraBrowser::resolvedTransformValue("bogus(", 50, 40, 16), "none");
}

TEST(PaintTransform, ATransformedBoxPaintsItsSubtreeThroughItsMatrix) {
    installRecorder();
    LayoutBox root;
    root.width = 800; root.height = 600;
    LayoutBox& box = textBox(root, "moved", 100, 50, 200, 100);
    box.transform = "rotate(90deg)";   // about the centre (200, 100)
    textBox(root, "plain", 0, 300, 100, 20);
    ZepraBrowser::paintBox(root, 0, 0, 10000, 0);
    removeRecorder();
    ASSERT_EQ(g_paint.pushes.size(), 1u);
    EXPECT_EQ(g_paint.pops, 1);
    const auto& m = g_paint.pushes[0];
    // rotate(90deg) about (200, 100): x' = -y + 300, y' = x - 100
    EXPECT_TRUE(near(m[0], 0) && near(m[1], 1) && near(m[2], -1) && near(m[3], 0));
    EXPECT_TRUE(near(m[4], 300) && near(m[5], -100));
    // Inside, the box draws where it was laid out; the matrix moves it
    ASSERT_EQ(g_paint.texts.size(), 2u);
    // A transformed box is a stacking context painted after in-flow content
    EXPECT_EQ(g_paint.texts[0], "plain");
    EXPECT_EQ(g_paint.texts[1], "moved");
    EXPECT_TRUE(near(g_paint.textAt[1].first, 100));
}

TEST(PaintTransform, ClipsInsideATransformAreMappedToTheScreen) {
    installRecorder();
    LayoutBox root;
    root.width = 800; root.height = 600;
    LayoutBox& box = textBox(root, "x", 100, 100, 200, 100);
    box.transform = "translate(50px, 20px)";
    box.overflowX = box.overflowY = ZepraBrowser::kOverflowHidden;
    box.overflowHidden = true;
    HTMLParser parser;
    auto doc = parser.parse("<div id=clip></div>");
    box.domElement = doc->getElementById("clip");   // a clipping box is an element's
    ZepraBrowser::paintBox(root, 0, 0, 10000, 0);
    removeRecorder();
    ASSERT_FALSE(g_paint.clips.empty());
    // The clip is where the box appears: its padding box moved by the transform
    const auto& c = g_paint.clips[0];
    EXPECT_TRUE(near(c[0], 150) && near(c[1], 120) && near(c[2], 200) && near(c[3], 100));
    // Scale(0) flattens the box: nothing of it is painted
    installRecorder();
    LayoutBox root2;
    root2.width = 800; root2.height = 600;
    textBox(root2, "flat", 0, 0, 100, 100).transform = "scale(0)";
    ZepraBrowser::paintBox(root2, 0, 0, 10000, 0);
    removeRecorder();
    EXPECT_TRUE(g_paint.texts.empty());
}

TEST(PaintTransform, FixedNavPaintsOverAZIndexedSectionWithATransformedChild) {
    // Tailwind sites: <nav class="fixed z-[100]"> and <section class="relative
    // z-10"> whose .reveal child GSAP translates
    installRecorder();
    LayoutBox root;
    root.width = 800; root.height = 2000;
    LayoutBox& section = addBox(root, LayoutType::Block);
    section.width = 800; section.height = 400;
    section.positionType = 1;
    section.zIndex = 10;
    section.zIndexAuto = false;
    textBox(section, "heading", 0, 0, 800, 50).transform = "translate(0px, 10px)";
    LayoutBox& nav = textBox(root, "nav", 0, 0, 800, 60);
    nav.positionType = 3;
    nav.zIndex = 100;
    nav.zIndexAuto = false;
    ZepraBrowser::paintBox(root, 0, 0, 10000, 0);
    removeRecorder();
    ASSERT_EQ(g_paint.texts.size(), 2u);
    EXPECT_EQ(g_paint.texts[0], "heading");
    EXPECT_EQ(g_paint.texts[1], "nav");
}

TEST(PaintTransform, HitTestingMapsThePointIntoTheBox) {
    LayoutBox box;
    box.width = 100; box.height = 50;
    box.screenX = 10; box.screenY = 10;
    box.transform = "translateX(200px)";
    float x = 250, y = 30;
    ASSERT_TRUE(ZepraBrowser::toBoxSpace(box, x, y));
    EXPECT_TRUE(near(x, 50) && near(y, 30));
    box.transform = "scale(2)";   // about (60, 35)
    x = 60 + 2 * 30; y = 35;
    ASSERT_TRUE(ZepraBrowser::toBoxSpace(box, x, y));
    EXPECT_TRUE(near(x, 90) && near(y, 35));
    box.transform = "scale(0)";
    EXPECT_FALSE(ZepraBrowser::toBoxSpace(box, x, y));
}

// 3D functions multiply before they are flattened, and perspective() sizes
TEST(PaintTransform, ThreeDimensionalListsFlattenAsAWhole) {
    ZepraBrowser::Affine m;
    ASSERT_TRUE(ZepraBrowser::parseTransformList("rotateX(60deg) rotateX(-60deg)", 0, 0, 16, m));
    EXPECT_TRUE(near(m.a, 1) && near(m.d, 1));
    ASSERT_TRUE(ZepraBrowser::parseTransformList("rotateY(60deg)", 0, 0, 16, m));
    EXPECT_TRUE(near(m.a, 0.5f) && near(m.d, 1));
    ASSERT_TRUE(ZepraBrowser::parseTransformList("perspective(100px) translateZ(50px)", 0, 0, 16, m));
    EXPECT_TRUE(near(m.a, 2) && near(m.d, 2) && near(m.e, 0));
    EXPECT_FALSE(ZepraBrowser::parseTransformList("perspective(-1px)", 0, 0, 16, m));
    ZepraBrowser::Matrix4 turned, mirrored;
    ASSERT_TRUE(ZepraBrowser::parseTransformList("rotateY(180deg)", 0, 0, 16, turned));
    ASSERT_TRUE(ZepraBrowser::parseTransformList("scaleX(-1)", 0, 0, 16, mirrored));
    EXPECT_TRUE(turned.showsBack());
    EXPECT_FALSE((turned * turned).showsBack());
    EXPECT_FALSE(mirrored.showsBack());
}

// A flip card: the face turned away is not there for the pointer
TEST(HitTesting, AHiddenBackFaceIsNotHit) {
    LayoutBox root, card, front, back;
    for (LayoutBox* b : {&root, &card, &front, &back}) { b->type = LayoutType::Block; b->width = 100; b->height = 100; }
    card.preserve3d = true;
    front.backfaceHidden = back.backfaceHidden = true;
    back.transform = "rotateY(180deg)";
    card.children.push_back(front);
    card.children.push_back(back);
    root.children.push_back(card);
    const LayoutBox* hit = ZepraBrowser::boxAtPoint(root, 50, 50);
    EXPECT_EQ(hit, &root.children.front().children.front());
    root.children.front().transform = "rotateY(180deg)";
    hit = ZepraBrowser::boxAtPoint(root, 50, 50);
    EXPECT_EQ(hit, &root.children.front().children.back());
}

TEST(HitTesting, PointerEventsNoneLetsPressesThrough) {
    LayoutBox box;
    box.width = 100; box.height = 50;
    box.screenX = 10; box.screenY = 10;
    EXPECT_TRUE(ZepraBrowser::takesPointerAt(box, 10, 10));
    EXPECT_FALSE(ZepraBrowser::takesPointerAt(box, 110, 10));
    box.pointerEventsNone = true;
    EXPECT_FALSE(ZepraBrowser::takesPointerAt(box, 10, 10));
}

TEST(HitTesting, FollowsThePaintOrder) {
    // A picker that opens over the field after it: the field is later in the
    // tree, but the picker's z-index puts it on top
    LayoutBox root;
    root.type = LayoutType::Block;
    LayoutBox& row = coloured(root, 0x1, 20, 1);    // position: relative
    LayoutBox& picker = coloured(row, 0x2, 100, 2);
    picker.cssTop = px(20);
    picker.zIndex = 50;
    picker.zIndexAuto = false;
    LayoutBox& field = coloured(root, 0x3, 60);
    LayoutBox& under = coloured(root, 0x4, 10, 2);
    under.cssTop = px(150);
    under.zIndex = -1;
    under.zIndexAuto = false;
    ZepraBrowser::layoutBlock(root, 1280, 0);
    for (LayoutBox* box : {&picker, &under}) box->width = 200;
    root.height = 300;
    paintRects(root);
    EXPECT_EQ(ZepraBrowser::boxAtPoint(root, 50, 40), &picker);
    EXPECT_EQ(ZepraBrowser::boxAtPoint(root, 500, 40), &field);
    EXPECT_EQ(ZepraBrowser::boxAtPoint(root, 50, 10), &row);
    EXPECT_EQ(ZepraBrowser::boxAtPoint(root, 50, 155), &under);
    EXPECT_EQ(ZepraBrowser::boxAtPoint(root, 500, 250), &root);
    EXPECT_EQ(ZepraBrowser::boxAtPoint(root, 50, 400), nullptr);

    // Closed (visibility: hidden) or let through, the field gets the press
    picker.visibilityHidden = true;
    EXPECT_EQ(ZepraBrowser::boxAtPoint(root, 50, 40), &field);
    picker.visibilityHidden = false;
    picker.pointerEventsNone = true;
    EXPECT_EQ(ZepraBrowser::boxAtPoint(root, 50, 40), &field);
}

TEST(HitTesting, FixedBoxesAndClips) {
    LayoutBox root;
    root.type = LayoutType::Block;
    // A full-page layer that lets presses through, with a toast that does not
    LayoutBox& layer = coloured(root, 0x1, 300, 3);
    layer.cssTop = px(0);
    layer.cssLeft = px(0);
    layer.pointerEventsNone = true;
    LayoutBox& toast = coloured(layer, 0x2, 30);
    LayoutBox& clip = coloured(root, 0x3, 100);
    DOMElement owner("div");
    clip.domElement = &owner;
    clip.overflowX = clip.overflowY = ZepraBrowser::kOverflowHidden;
    LayoutBox& tall = coloured(clip, 0x4, 200);
    clip.cssHeight = px(100);
    ZepraBrowser::layoutBlock(root, 1280, 0);
    layer.width = toast.width = 1280;   // fixed boxes shrink to fit
    paintRects(root);
    EXPECT_EQ(ZepraBrowser::boxAtPoint(root, 50, 10), &toast);
    EXPECT_EQ(ZepraBrowser::boxAtPoint(root, 50, 60), &tall);
    EXPECT_NE(ZepraBrowser::boxAtPoint(root, 50, 150), &tall);   // clipped away
}

// ---------------------------------------------------------------------------
// clear, escaping floats, shrink-to-fit floats, percentages through inlines
// ---------------------------------------------------------------------------

TEST(Floats, ClearMovesABlockBelowTheFloats) {
    LayoutBox root;
    LayoutBox& f = addBox(root, LayoutType::Block);
    f.floatType = 1;
    f.cssWidth = ZepraBrowser::LayoutLength::px(100);
    f.cssHeight = ZepraBrowser::LayoutLength::px(150);
    LayoutBox& plain = addBox(root, LayoutType::Block);
    plain.cssHeight = ZepraBrowser::LayoutLength::px(10);
    LayoutBox& cleared = addBox(root, LayoutType::Block);
    cleared.clearType = 3;
    cleared.cssHeight = ZepraBrowser::LayoutLength::px(20);
    ZepraBrowser::layoutBlock(root, 400, 0);
    EXPECT_FLOAT_EQ(plain.y, 0);      // beside the float
    EXPECT_FLOAT_EQ(cleared.y, 150);  // below it
}

TEST(Floats, ClearOnOneSideIgnoresTheOther) {
    LayoutBox root;
    LayoutBox& f = addBox(root, LayoutType::Block);
    f.floatType = 2;   // right
    f.cssWidth = ZepraBrowser::LayoutLength::px(100);
    f.cssHeight = ZepraBrowser::LayoutLength::px(150);
    LayoutBox& clearLeft = addBox(root, LayoutType::Block);
    clearLeft.clearType = 1;
    LayoutBox& clearRight = addBox(root, LayoutType::Block);
    clearRight.clearType = 2;
    ZepraBrowser::layoutBlock(root, 400, 0);
    EXPECT_FLOAT_EQ(clearLeft.y, 0);
    EXPECT_FLOAT_EQ(clearRight.y, 150);
}

TEST(Floats, FloatsEscapeAPlainBlockAndALaterSiblingClearsThem) {
    // <div id=layout><float 600px/></div><footer style="clear: both">
    LayoutBox root;
    LayoutBox& layout = addBox(root, LayoutType::Block);
    LayoutBox& f = addBox(layout, LayoutType::Block);
    f.floatType = 1;
    f.cssWidth = ZepraBrowser::LayoutLength::px(100);
    f.cssHeight = ZepraBrowser::LayoutLength::px(600);
    LayoutBox& footer = addBox(root, LayoutType::Block);
    footer.clearType = 3;
    footer.cssHeight = ZepraBrowser::LayoutLength::px(60);
    ZepraBrowser::layoutBlock(root, 400, 0);
    EXPECT_FLOAT_EQ(layout.height, 0);   // the float hangs out of it
    EXPECT_FLOAT_EQ(footer.y, 600);
}

TEST(Floats, ClearfixChildMakesTheParentContainItsFloats) {
    // .clearfix::after { content: ""; display: table; clear: both }
    LayoutBox root;
    LayoutBox& layout = addBox(root, LayoutType::Block);
    LayoutBox& f = addBox(layout, LayoutType::Block);
    f.floatType = 1;
    f.cssWidth = ZepraBrowser::LayoutLength::px(100);
    f.cssHeight = ZepraBrowser::LayoutLength::px(300);
    LayoutBox& after = addBox(layout, LayoutType::Block);
    after.clearType = 3;
    ZepraBrowser::layoutBlock(root, 400, 0);
    EXPECT_FLOAT_EQ(layout.height, 300);
}

TEST(Floats, AutoWidthFloatShrinksToItsContent) {
    LayoutBox root;
    LayoutBox& empty = addBox(root, LayoutType::Block);
    empty.floatType = 1;
    LayoutBox& sized = addBox(root, LayoutType::Block);
    sized.floatType = 1;
    LayoutBox& inner = addBox(sized, LayoutType::Block);
    inner.cssWidth = ZepraBrowser::LayoutLength::px(70);
    inner.cssHeight = ZepraBrowser::LayoutLength::px(10);
    ZepraBrowser::layoutBlock(root, 400, 0);
    EXPECT_FLOAT_EQ(empty.width, 0);
    EXPECT_FLOAT_EQ(sized.width, 70);
    EXPECT_FLOAT_EQ(sized.x, 0);   // after the 0-wide float, not past the line
}

TEST(PercentHeight, ResolvesThroughAnInlineBox) {
    // <div style="height: 100px"><label><div style="height: 100%">
    LayoutBox root;
    LayoutBox& outer = addBox(root, LayoutType::Block);
    outer.cssHeight = ZepraBrowser::LayoutLength::px(100);
    LayoutBox& label = addBox(outer, LayoutType::Inline);
    LayoutBox& inner = addBox(label, LayoutType::Block);
    inner.cssHeight = ZepraBrowser::LayoutLength::pct(100);
    ZepraBrowser::layoutBlock(root, 400, 0);
    EXPECT_FLOAT_EQ(inner.height, 100);
}

// CSS 2.1 §10.7: min-height and max-height in percent are of the containing
// block's height when that is definite; else they are 0 and none
TEST(PercentHeight, MinimumAndMaximum) {
    LayoutBox block;
    block.type = LayoutType::Block;
    block.cssHeight = LayoutLength::px(200);
    auto add = [](LayoutBox& parent, LayoutLength minimum, LayoutLength maximum, float content) -> LayoutBox& {
        LayoutBox& box = addBox(parent, LayoutType::Block);
        box.cssMinHeight = minimum;
        box.cssMaxHeight = maximum;
        addBox(box, LayoutType::Block).cssHeight = LayoutLength::px(content);
        return box;
    };
    const LayoutLength none = LayoutLength::none();
    LayoutBox& fits = add(block, none, LayoutLength::pct(100), 50);
    LayoutBox& cut = add(block, none, LayoutLength::pct(50), 300);
    LayoutBox& grown = add(block, LayoutLength::pct(50), none, 30);
    LayoutBox& open = addBox(block, LayoutType::Block);   // height: auto
    LayoutBox& free = add(open, LayoutLength::pct(50), LayoutLength::pct(10), 70);
    ZepraBrowser::layoutBlock(block, 400, 0);
    EXPECT_FLOAT_EQ(fits.height, 50);
    EXPECT_FLOAT_EQ(cut.height, 100);
    EXPECT_FLOAT_EQ(grown.height, 100);
    EXPECT_FLOAT_EQ(free.height, 70);
    EXPECT_TRUE(cut.cssMaxHeight.isPercent()) << "kept for the next pass";
    EXPECT_TRUE(grown.cssMinHeight.isPercent());

    // Of the containing block, not the parent, for an absolute box
    LayoutBox page;
    page.type = LayoutType::Block;
    page.positionType = 1;
    page.cssHeight = LayoutLength::px(200);
    LayoutBox& around = addBox(page, LayoutType::Block);
    LayoutBox& popup = add(around, none, LayoutLength::pct(50), 40);
    LayoutBox& tall = add(around, none, LayoutLength::pct(50), 300);
    popup.positionType = tall.positionType = 2;
    ZepraBrowser::layoutBlock(page, 400, 0);
    EXPECT_FLOAT_EQ(popup.height, 40);
    EXPECT_FLOAT_EQ(tall.height, 100);
}

// A column as tall as its container at least, with its footer at the bottom
TEST(PercentHeight, MinimumOfAFlexColumn) {
    LayoutBox block;
    block.type = LayoutType::Block;
    block.cssHeight = LayoutLength::px(300);
    block.children.push_back(makeFlex(1, 0));
    LayoutBox& column = block.children.back();
    column.cssMinHeight = LayoutLength::pct(100);
    addBox(column, LayoutType::Block).cssHeight = LayoutLength::px(20);
    LayoutBox& foot = addBox(column, LayoutType::Block);
    foot.cssHeight = LayoutLength::px(10);
    foot.marginTopAuto = true;
    ZepraBrowser::layoutBlock(block, 200, 0);
    EXPECT_FLOAT_EQ(column.height, 300);
    EXPECT_FLOAT_EQ(foot.y, 290);
}

// One that is of no definite height keeps no margins apart
TEST(PercentHeight, AnIndefiniteMinimumLetsMarginsCollapse) {
    LayoutBox root;
    root.type = LayoutType::Block;
    LayoutBox& first = addBox(root, LayoutType::Block);
    first.cssMinHeight = LayoutLength::pct(50);
    LayoutBox& inner = addBox(first, LayoutType::Block);
    inner.cssHeight = LayoutLength::px(10);
    inner.marginBottom = 20;
    LayoutBox& second = addBox(root, LayoutType::Block);
    second.cssHeight = LayoutLength::px(10);
    second.marginTop = 5;
    LayoutBox& empty = addBox(root, LayoutType::Block);
    empty.cssMinHeight = LayoutLength::pct(50);
    empty.marginTop = empty.marginBottom = 10;
    LayoutBox& last = addBox(root, LayoutType::Block);
    last.cssHeight = LayoutLength::px(10);
    ZepraBrowser::layoutBlock(root, 400, 0);
    EXPECT_FLOAT_EQ(first.height, 10);
    EXPECT_FLOAT_EQ(second.y, 30);
    EXPECT_FLOAT_EQ(last.y, 50);
}

TEST(PercentBoxModel, PaddingAndMarginResolveAgainstContainingWidth) {
    // <div style="width: 400px; padding: 10px"><div style="padding: 5% 10%; margin-top: 25%">
    LayoutBox root;
    LayoutBox& outer = addBox(root, LayoutType::Block);
    outer.cssWidth = ZepraBrowser::LayoutLength::px(400);
    outer.paddingLeft = outer.paddingRight = 10;
    LayoutBox& inner = addBox(outer, LayoutType::Block);
    inner.cssPadding[0] = inner.cssPadding[2] = ZepraBrowser::LayoutLength::pct(5);
    inner.cssPadding[1] = inner.cssPadding[3] = ZepraBrowser::LayoutLength::pct(10);
    inner.cssMargin[0] = ZepraBrowser::LayoutLength::pct(25);
    ZepraBrowser::layoutBlock(root, 800, 0);
    // Every side takes the containing block's width (400), even top/bottom
    EXPECT_FLOAT_EQ(inner.paddingTop, 20);
    EXPECT_FLOAT_EQ(inner.paddingBottom, 20);
    EXPECT_FLOAT_EQ(inner.paddingLeft, 40);
    EXPECT_FLOAT_EQ(inner.paddingRight, 40);
    EXPECT_FLOAT_EQ(inner.marginTop, 100);
    EXPECT_FLOAT_EQ(inner.width, 400);
    EXPECT_FLOAT_EQ(inner.height, 40);  // no content: just the padding

    // A second pass (a relayout) gives the same values
    ZepraBrowser::layoutBlock(root, 800, 0);
    EXPECT_FLOAT_EQ(inner.marginTop, 100);
    EXPECT_FLOAT_EQ(inner.paddingLeft, 40);
}

TEST(InlineBlock, SpecifiedWidthDoesNotShrinkToContent) {
    // <div style="width: 600px"><span style="display: inline-block; width: 40%">short</span>
    //   <span style="display: inline-block">short</span>
    LayoutBox root;
    LayoutBox& outer = addBox(root, LayoutType::Block);
    outer.cssWidth = ZepraBrowser::LayoutLength::px(600);
    LayoutBox& sized = addBox(outer, LayoutType::InlineBlock);
    sized.cssWidth = ZepraBrowser::LayoutLength::pct(40);
    LayoutBox& sizedText = addBox(sized, LayoutType::Text);
    sizedText.text = "short";
    LayoutBox& autoBox = addBox(outer, LayoutType::InlineBlock);
    LayoutBox& autoText = addBox(autoBox, LayoutType::Text);
    autoText.text = "short";
    ZepraBrowser::layoutBlock(root, 800, 0);
    EXPECT_FLOAT_EQ(sized.width, 240);
    EXPECT_LT(autoBox.width, 240);
    EXPECT_GT(autoBox.width, 0);
}

TEST(PercentBoxModel, PaddingTopRatioBoxThroughAnInlineBox) {
    // The aspect-ratio trick: <div style="width: 300px"><a><div style="padding-top: 50%">
    LayoutBox root;
    LayoutBox& outer = addBox(root, LayoutType::Block);
    outer.cssWidth = ZepraBrowser::LayoutLength::px(300);
    LayoutBox& link = addBox(outer, LayoutType::Inline);
    LayoutBox& ratio = addBox(link, LayoutType::Block);
    ratio.cssPadding[0] = ZepraBrowser::LayoutLength::pct(50);
    ZepraBrowser::layoutBlock(root, 800, 0);
    EXPECT_FLOAT_EQ(ratio.paddingTop, 150);
}

TEST(Cascade, ClearIsParsed) {
    StyledDoc d("<!doctype html><p id=a></p><p id=b></p><p id=c></p><p id=d></p><p id=e></p>",
                "#a { clear: both } #b { clear: left } #c { clear: right } #d { clear: none } #e { clear: inline-end }");
    EXPECT_EQ(d.style("a")->cssClear, 3);
    EXPECT_EQ(d.style("b")->cssClear, 1);
    EXPECT_EQ(d.style("c")->cssClear, 2);
    EXPECT_EQ(d.style("d")->cssClear, 0);
    EXPECT_EQ(d.style("e")->cssClear, 2);
}

// ---------------------------------------------------------------------------
// :nth-child(An+B), :nth-last-child, the *-of-type pseudo-classes
// ---------------------------------------------------------------------------

namespace {
// Which of the ids a..h end up floated left by `css`
std::string floatedIds(const std::string& html, const std::string& css) {
    StyledDoc d(html, css);
    std::string out;
    for (char c = 'a'; c <= 'h'; c++) {
        auto* el = d.doc->getElementById(std::string(1, c));
        if (el && d.css->getComputedStyle(el)->cssFloat == 1) out += c;
    }
    return out;
}
const char* kSixItems = "<!doctype html><ul><li id=a><li id=b><li id=c><li id=d><li id=e><li id=f></ul>";
}  // namespace

TEST(Selectors, NthChildTakesAnPlusB) {
    EXPECT_EQ(floatedIds(kSixItems, "li:nth-child(2n) { float: left }"), "bdf");
    EXPECT_EQ(floatedIds(kSixItems, "li:nth-child(2n+1) { float: left }"), "ace");
    EXPECT_EQ(floatedIds(kSixItems, "li:nth-child(3n + 1) { float: left }"), "ad");
    EXPECT_EQ(floatedIds(kSixItems, "li:nth-child(-n+2) { float: left }"), "ab");
    EXPECT_EQ(floatedIds(kSixItems, "li:nth-child(n+5) { float: left }"), "ef");
    EXPECT_EQ(floatedIds(kSixItems, "li:nth-child(even) { float: left }"), "bdf");
    EXPECT_EQ(floatedIds(kSixItems, "li:nth-child(4) { float: left }"), "d");
    EXPECT_EQ(floatedIds(kSixItems, "li:nth-child(2x) { float: left }"), "");   // not An+B: invalid
}

TEST(Selectors, NthLastChildCountsFromTheEnd) {
    EXPECT_EQ(floatedIds(kSixItems, "li:nth-last-child(1) { float: left }"), "f");
    EXPECT_EQ(floatedIds(kSixItems, "li:nth-last-child(-n+2) { float: left }"), "ef");
}

TEST(Selectors, NthChildOfASelector) {
    const char* html = "<!doctype html><ul><li id=a class=k><li id=b><li id=c class=k><li id=d class=k></ul>";
    EXPECT_EQ(floatedIds(html, "li:nth-child(2 of .k) { float: left }"), "c");
    EXPECT_EQ(floatedIds(html, "li:nth-child(odd of .k) { float: left }"), "ad");
}

TEST(Selectors, OfTypePseudoClassesCountTheSameTag) {
    const char* html = "<!doctype html><div><h2 id=a></h2><p id=b></p><span id=c></span><p id=d></p>"
                       "<p id=e></p><em id=f></em></div>";
    EXPECT_EQ(floatedIds(html, "p:first-of-type { float: left }"), "b");
    EXPECT_EQ(floatedIds(html, "p:last-of-type { float: left }"), "e");
    EXPECT_EQ(floatedIds(html, "p:nth-of-type(2) { float: left }"), "d");
    EXPECT_EQ(floatedIds(html, "p:nth-last-of-type(3) { float: left }"), "b");
    EXPECT_EQ(floatedIds(html, ":only-of-type { float: left }"), "acf");
}

// =============================================================================
// Flex containers, out-of-flow boxes and intrinsic sizes, on boxes built by hand
// =============================================================================

namespace {
using LL = ZepraBrowser::LayoutLength;

LayoutBox& addBox(LayoutBox& parent, float width = -1, float height = -1) {
    parent.children.emplace_back();
    LayoutBox& box = parent.children.back();
    box.type = LayoutType::Block;
    if (width >= 0) box.cssWidth = LL::px(width);
    if (height >= 0) box.cssHeight = LL::px(height);
    return box;
}

LayoutBox flexBox(float height = -1) {
    LayoutBox box;
    box.type = LayoutType::Flex;
    if (height >= 0) box.cssHeight = LL::px(height);
    return box;
}
}  // namespace

TEST(Flex, ZeroBasisSharesTheWholeLine) {
    // flex: 1 1 0 ignores the content sizes, flex: 1 1 auto does not
    LayoutBox box = flexBox();
    LayoutBox& a = addBox(box);
    addBox(a, 100, 10);
    LayoutBox& b = addBox(box);
    a.flexGrow = b.flexGrow = 1;
    a.flexBasis = b.flexBasis = LL::px(0);
    ZepraBrowser::layoutBlock(box, 400, 0);
    EXPECT_FLOAT_EQ(a.width, 200);
    EXPECT_FLOAT_EQ(b.width, 200);
    a.flexBasis = b.flexBasis = LL::autoVal();
    ZepraBrowser::layoutBlock(box, 400, 0);
    EXPECT_FLOAT_EQ(a.width, 250);
    EXPECT_FLOAT_EQ(b.width, 150);
}

TEST(Flex, GrowFactorsBelowOneLeaveSpace) {
    LayoutBox box = flexBox();
    LayoutBox& a = addBox(box, 100, 10);
    a.flexGrow = 0.5f;
    ZepraBrowser::layoutBlock(box, 300, 0);
    EXPECT_FLOAT_EQ(a.width, 200);
}

TEST(Flex, ShrinkStopsAtTheContentMinimum) {
    LayoutBox box = flexBox();
    LayoutBox& a = addBox(box, 200);
    addBox(a, 150, 10);
    LayoutBox& b = addBox(box, 200, 10);
    ZepraBrowser::layoutBlock(box, 300, 0);
    EXPECT_FLOAT_EQ(a.width, 150);  // min-width: auto
    EXPECT_FLOAT_EQ(b.width, 150);
    a.overflowX = a.overflowY = ZepraBrowser::kOverflowHidden;
    a.cssWidth = LL::px(250);
    ZepraBrowser::layoutBlock(box, 250, 0);
    EXPECT_NEAR(a.width, 138.9f, 0.1f);  // clipped content may shrink below it
}

TEST(Flex, GapsAreSeparatePerAxis) {
    LayoutBox box = flexBox();
    box.flexWrap = true;
    box.rowGap = 30;
    box.columnGap = 0;
    for (int i = 0; i < 3; i++) addBox(box, 50, 20);
    ZepraBrowser::layoutBlock(box, 100, 0);
    auto it = box.children.begin();
    EXPECT_FLOAT_EQ((++it)->x, 50);
    EXPECT_FLOAT_EQ((++it)->y, 50);
    EXPECT_FLOAT_EQ(box.height, 70);
}

TEST(Flex, CenteringOverflowsBothWays) {
    LayoutBox box = flexBox(40);
    box.justifyContent = 2;
    box.alignItems = 3;
    LayoutBox& a = addBox(box, 200, 60);
    a.flexShrink = 0;
    ZepraBrowser::layoutBlock(box, 100, 0);
    EXPECT_FLOAT_EQ(a.x, -50);
    EXPECT_FLOAT_EQ(a.y, -10);
}

TEST(Flex, ColumnItemsFillADefiniteHeight) {
    LayoutBox box = flexBox(300);
    box.flexDirection = 1;
    LayoutBox& head = addBox(box, -1, 50);
    LayoutBox& main = addBox(box);
    main.flexGrow = 1;
    LayoutBox& inner = addBox(main);
    inner.cssHeight = LL::pct(100);  // the flexed height is definite (9.8)
    ZepraBrowser::layoutBlock(box, 200, 0);
    EXPECT_FLOAT_EQ(head.width, 200);
    EXPECT_FLOAT_EQ(main.height, 250);
    EXPECT_FLOAT_EQ(inner.height, 250);
}

TEST(Positioned, UsesTheNearestPositionedAncestor) {
    LayoutBox root;
    root.type = LayoutType::Block;
    LayoutBox& outer = addBox(root, 300, 200);
    outer.positionType = 1;
    outer.borderLeft = outer.borderTop = 5;
    LayoutBox& plain = addBox(outer, 100, 50);
    LayoutBox& abs = addBox(plain, 40, 20);
    abs.positionType = 2;
    abs.cssRight = LL::px(10);
    abs.cssBottom = LL::px(0);
    ZepraBrowser::layoutBlock(root, 800, 0);
    // 10px from the padding box's right edge, not from its parent's
    EXPECT_FLOAT_EQ(plain.x + abs.x, 5 + 300 - 10 - 40);
    EXPECT_FLOAT_EQ(plain.y + abs.y, 5 + 200 - 20);
}

TEST(Positioned, InsetsFillAndAutoMarginsCentre) {
    LayoutBox root;
    root.type = LayoutType::Block;
    LayoutBox& outer = addBox(root, 300, 200);
    outer.positionType = 1;
    LayoutBox& fill = addBox(outer);
    LayoutBox& centred = addBox(outer, 100, 50);
    for (LayoutBox* b : {&fill, &centred}) {
        b->positionType = 2;
        b->cssTop = b->cssRight = b->cssBottom = b->cssLeft = LL::px(0);
    }
    centred.marginLeftAuto = centred.marginRightAuto = centred.marginTopAuto = centred.marginBottomAuto = true;
    ZepraBrowser::layoutBlock(root, 800, 0);
    EXPECT_FLOAT_EQ(fill.width, 300);
    EXPECT_FLOAT_EQ(fill.height, 200);
    EXPECT_FLOAT_EQ(centred.x, 100);
    EXPECT_FLOAT_EQ(centred.y, 75);
}

TEST(Positioned, WithoutInsetsStaysWhereItWouldBe) {
    LayoutBox root;
    root.type = LayoutType::Block;
    addBox(root, 100, 30);
    LayoutBox& abs = addBox(root);
    abs.positionType = 2;
    addBox(abs, 60, 10);
    ZepraBrowser::layoutBlock(root, 800, 0);
    EXPECT_FLOAT_EQ(abs.y, 30);
    EXPECT_FLOAT_EQ(abs.width, 60);  // shrink to fit
}

TEST(Sizing, KeywordsAndAspectRatio) {
    LayoutBox root;
    root.type = LayoutType::Block;
    LayoutBox& fit = addBox(root);
    fit.cssWidth = {0, LL::Unit::FitContent};
    addBox(fit, 120, 10);
    LayoutBox& ratio = addBox(root, 160);
    ratio.aspectRatio = 16.0f / 9.0f;
    ZepraBrowser::layoutBlock(root, 800, 0);
    EXPECT_FLOAT_EQ(fit.width, 120);
    EXPECT_FLOAT_EQ(ratio.height, 90);
}

TEST(Sizing, DeeplyNestedBoxesAreLaidOut) {
    LayoutBox root;
    root.type = LayoutType::Block;
    LayoutBox* at = &root;
    for (int i = 0; i < 200; i++) at = &addBox(*at);
    addBox(*at, 10, 25);
    ZepraBrowser::layoutBlock(root, 800, 0);
    EXPECT_FLOAT_EQ(root.height, 25);
}

// ---------------------------------------------------------------------------
// Flow: floats, margins, inline boxes over lines (8px per character, 20px lines)
// ---------------------------------------------------------------------------

namespace {
LayoutBox& addSized(LayoutBox& parent, LayoutType type, float w, float h) {
    LayoutBox& b = addBox(parent, type);
    b.cssWidth = ZepraBrowser::LayoutLength::px(w);
    b.cssHeight = ZepraBrowser::LayoutLength::px(h);
    return b;
}
}  // namespace

TEST(InlineFlow, InlineBoxSplitsIntoAFragmentPerLine) {
    LayoutBox block;
    addRun(block, "aaaa").spaceAfter = true;
    LayoutBox& span = addBox(block, LayoutType::Inline);
    span.paddingLeft = span.paddingRight = 4;
    LayoutBox& run = addRun(span, "bbbb cccc");
    ZepraBrowser::layoutBlock(block, 80, 0);
    // "aaaa [bbbb" / "cccc]"
    ASSERT_EQ(span.fragments.size(), 2u);
    EXPECT_FLOAT_EQ(span.x + span.fragments[0].x, 40);
    EXPECT_FLOAT_EQ(span.fragments[0].width, 4 + 32);
    EXPECT_TRUE(span.fragments[0].first);
    EXPECT_FALSE(span.fragments[0].last);
    EXPECT_FLOAT_EQ(span.x + span.fragments[1].x, 0);
    EXPECT_FLOAT_EQ(span.fragments[1].width, 32 + 4);
    EXPECT_FLOAT_EQ(span.y + span.fragments[1].y, 20);
    EXPECT_TRUE(span.fragments[1].last);
    EXPECT_EQ(lineTexts(run), (std::vector<std::string>{"bbbb", "cccc"}));
    EXPECT_FLOAT_EQ(block.height, 40);
}

TEST(InlineFlow, WordsJoinAcrossElements) {
    // "aaaa bb<b>cc</b>": "bbcc" moves to the next line whole
    LayoutBox block;
    LayoutBox& a = addRun(block, "aaaa bb");
    LayoutBox& b = addBox(block, LayoutType::Inline);
    addRun(b, "cc");
    ZepraBrowser::layoutBlock(block, 60, 0);
    EXPECT_EQ(lineTexts(a), (std::vector<std::string>{"aaaa", "bb"}));
    EXPECT_FLOAT_EQ(b.x, 16);
    EXPECT_FLOAT_EQ(b.y, 20);
}

TEST(InlineFlow, TextWrapsAroundAFloatAndThenUnderIt) {
    LayoutBox block;
    LayoutBox& f = addSized(block, LayoutType::Block, 50, 30);
    f.floatType = 1;
    LayoutBox& run = addRun(block, "aaaa bbbb cccc dddd");
    ZepraBrowser::layoutBlock(block, 100, 0);
    EXPECT_EQ(lineTexts(run), (std::vector<std::string>{"aaaa", "bbbb", "cccc dddd"}));
    EXPECT_FLOAT_EQ(run.textLines[0].x, 50);
    EXPECT_FLOAT_EQ(run.textLines[1].x, 50);
    EXPECT_FLOAT_EQ(run.textLines[2].x, 0);
}

TEST(InlineFlow, FloatsNarrowTheLinesOfLaterBlocks) {
    LayoutBox block;
    LayoutBox& f = addSized(block, LayoutType::Block, 50, 30);
    f.floatType = 1;
    LayoutBox& p = addBox(block, LayoutType::Block);
    LayoutBox& run = addRun(p, "aaaa");
    ZepraBrowser::layoutBlock(block, 100, 0);
    EXPECT_FLOAT_EQ(p.x, 0);  // the block itself goes under the float
    EXPECT_FLOAT_EQ(p.width, 100);
    EXPECT_FLOAT_EQ(run.x, 50);
}

TEST(InlineFlow, FloatsThatDoNotFitGoBelow) {
    LayoutBox block;
    LayoutBox* f[3];
    for (auto& b : f) { b = &addSized(block, LayoutType::Block, 40, 30); b->floatType = 1; }
    f[0]->cssHeight = ZepraBrowser::LayoutLength::px(50);
    ZepraBrowser::layoutBlock(block, 100, 0);
    EXPECT_FLOAT_EQ(f[1]->x, 40);
    EXPECT_FLOAT_EQ(f[2]->x, 40);  // beside the taller first one
    EXPECT_FLOAT_EQ(f[2]->y, 30);
}

TEST(InlineFlow, BreaksAndEmptyLines) {
    // a<br><br>b
    LayoutBox block;
    addRun(block, "a");
    addBox(block, LayoutType::Inline).lineBreak = 1;
    addBox(block, LayoutType::Inline).lineBreak = 1;
    LayoutBox& b = addRun(block, "b");
    ZepraBrowser::layoutBlock(block, 100, 0);
    EXPECT_FLOAT_EQ(b.y, 40);
    EXPECT_FLOAT_EQ(block.height, 60);
}

TEST(InlineFlow, AtomicInlinesSitOnTheBaseline) {
    // Line: baseline 16 under the top of a 20px text line, 4 below it
    LayoutBox block;
    addRun(block, "a");
    LayoutBox& base = addSized(block, LayoutType::InlineBlock, 10, 30);
    LayoutBox& top = addSized(block, LayoutType::InlineBlock, 10, 10);
    top.inlineAlign = ZepraBrowser::InlineAlign::Top;
    ZepraBrowser::layoutBlock(block, 100, 0);
    EXPECT_FLOAT_EQ(base.y, 0);
    EXPECT_FLOAT_EQ(top.y, 0);
    EXPECT_FLOAT_EQ(block.children.front().y, 14);  // its baseline at 30
    EXPECT_FLOAT_EQ(block.height, 34);
}

TEST(InlineFlow, LongWordsBreakOnlyWhenAsked) {
    LayoutBox block;
    LayoutBox& run = addRun(block, "aaaaaaaaaaaaaaaa");
    ZepraBrowser::layoutBlock(block, 80, 0);
    EXPECT_TRUE(run.textLines.empty());
    run.wordBreak = 1;
    ZepraBrowser::layoutBlock(block, 80, 0);
    EXPECT_EQ(lineTexts(run), (std::vector<std::string>{"aaaaaaaaaa", "aaaaaa"}));
}

TEST(InlineFlow, IdeographsBreakWithoutSpaces) {
    LayoutBox run;
    run.text = "漢字。か";  // no line starts with the full stop
    EXPECT_EQ(ZepraBrowser::wordBreaks(run, 0, run.text.size()), (std::vector<size_t>{3, 9}));
}

TEST(InlineFlow, BlockInsideAnInlineBoxSplitsItsLines) {
    LayoutBox block;
    LayoutBox& a = addBox(block, LayoutType::Inline);
    addRun(a, "xx");
    LayoutBox& inner = addSized(a, LayoutType::Block, 50, 30);
    LayoutBox& after = addRun(a, "yy");
    ZepraBrowser::layoutBlock(block, 100, 0);
    EXPECT_FLOAT_EQ(a.y + inner.y, 20);
    EXPECT_FLOAT_EQ(a.y + after.y, 50);
    EXPECT_EQ(a.fragments.size(), 2u);
    EXPECT_FLOAT_EQ(block.height, 70);
}

TEST(MarginCollapse, FirstChildsMarginGoesThroughItsParent) {
    LayoutBox page;
    LayoutBox& first = addSized(page, LayoutType::Block, 50, 10);
    first.marginBottom = 20;
    LayoutBox& parent = addBox(page, LayoutType::Block);
    parent.marginTop = 10;
    LayoutBox& child = addSized(parent, LayoutType::Block, 50, 10);
    child.marginTop = 25;
    ZepraBrowser::layoutBlock(page, 100, 0);
    EXPECT_FLOAT_EQ(parent.y, 35);  // max(20, 10, 25) under the first
    EXPECT_FLOAT_EQ(child.y, 0);
    EXPECT_FLOAT_EQ(parent.height, 10);
    parent.flowRoot = true;  // its own formatting context keeps the margin in
    ZepraBrowser::layoutBlock(page, 100, 0);
    EXPECT_FLOAT_EQ(parent.y, 30);
    EXPECT_FLOAT_EQ(child.y, 25);
}

// ---------------------------------------------------------------------------
// List markers (CSS Lists 3, CSS Counter Styles 3)
// ---------------------------------------------------------------------------

TEST(ListMarkers, CounterStyles) {
    using ZepraBrowser::counterText;
    EXPECT_EQ(counterText("decimal", 12), "12");
    EXPECT_EQ(counterText("decimal", -3), "-3");
    EXPECT_EQ(counterText("decimal-leading-zero", 7), "07");
    EXPECT_EQ(counterText("lower-roman", 1994), "mcmxciv");
    EXPECT_EQ(counterText("upper-roman", 4), "IV");
    EXPECT_EQ(counterText("upper-roman", 4000), "4000");  // out of its range
    EXPECT_EQ(counterText("lower-alpha", 26), "z");
    EXPECT_EQ(counterText("upper-latin", 28), "AB");
    EXPECT_EQ(counterText("lower-alpha", 0), "0");
    EXPECT_EQ(counterText("lower-greek", 2), "\xCE\xB2");
    EXPECT_EQ(counterText("devanagari", 10), "\xE0\xA5\xA7\xE0\xA5\xA6");
    EXPECT_EQ(counterText("no-such-style", 5), "5");
    EXPECT_EQ(ZepraBrowser::markerSymbolOf("square"), ZepraBrowser::MarkerSymbol::Square);
    EXPECT_EQ(ZepraBrowser::markerSymbolOf("decimal"), ZepraBrowser::MarkerSymbol::Text);
}

TEST(ListMarkers, BulletSizeFollowsTheFont) {
    const auto small = ZepraBrowser::bulletBox(14), large = ZepraBrowser::bulletBox(29);
    EXPECT_FLOAT_EQ(small.size, 5);
    EXPECT_FLOAT_EQ(small.top, 7);
    EXPECT_FLOAT_EQ(small.outside, 16);
    EXPECT_FLOAT_EQ(large.size, 10);
    EXPECT_FLOAT_EQ(large.outside, 26);
}

namespace {
LayoutBox& addMarker(LayoutBox& item, const std::string& text, ZepraBrowser::MarkerSymbol symbol, bool inside) {
    LayoutBox* marker;
    if (inside) {
        marker = &addBox(item, LayoutType::Inline);
    } else {
        item.marker = std::make_shared<LayoutBox>();
        marker = item.marker.get();
        marker->type = LayoutType::Inline;
    }
    marker->isMarker = true;
    marker->text = text;
    marker->markerSymbol = symbol;
    marker->preserveSpaces = 1;
    marker->noWrap = true;
    return *marker;
}
}  // namespace

TEST(ListMarkers, AnItemWithoutLinesIsAsTallAsItsMarker) {
    LayoutBox list;
    LayoutBox& item = addBox(list, LayoutType::Block);
    addMarker(item, "\xE2\x80\xA2", ZepraBrowser::MarkerSymbol::Disc, false);
    LayoutBox& next = addBox(list, LayoutType::Block);
    addRun(next, "xx");
    ZepraBrowser::layoutBlock(list, 200, 0);
    EXPECT_FLOAT_EQ(item.height, 20);
    EXPECT_FLOAT_EQ(next.y, 20);
}

TEST(ListMarkers, AnOutsideMarkerTakesNoRoom) {
    LayoutBox item;
    addMarker(item, "1. ", ZepraBrowser::MarkerSymbol::Text, false);
    LayoutBox& run = addRun(item, "xx");
    ZepraBrowser::layoutBlock(item, 200, 0);
    EXPECT_FLOAT_EQ(run.x, 0);
    EXPECT_FLOAT_EQ(item.height, 20);
}

TEST(ListMarkers, AnInsideMarkerStartsTheFirstLine) {
    LayoutBox item;
    addMarker(item, "1. ", ZepraBrowser::MarkerSymbol::Text, true);
    LayoutBox& run = addRun(item, "xx");
    run.spaceBefore = true;  // collapses with the marker's own
    ZepraBrowser::layoutBlock(item, 200, 0);
    EXPECT_FLOAT_EQ(run.x, 24);
    LayoutBox bullet;
    addMarker(bullet, "\xE2\x80\xA2", ZepraBrowser::MarkerSymbol::Disc, true);
    LayoutBox& text = addRun(bullet, "xx");
    ZepraBrowser::layoutBlock(bullet, 200, 0);
    EXPECT_FLOAT_EQ(text.x, ZepraBrowser::bulletBox(15).size + 1 + 16);  // ascent 15 without font metrics
}

TEST(ListMarkers, MarkersAreNotPageText) {
    LayoutBox item;
    addMarker(item, "1. ", ZepraBrowser::MarkerSymbol::Text, true);
    addRun(item, "xx");
    EXPECT_EQ(ZepraBrowser::getAllText(item), "xx\n");
}

// ---------------------------------------------------------------------------
// Text effects: decorations, shadows, small capitals (recorded as painted)
// ---------------------------------------------------------------------------

namespace {

struct PaintedText { std::string text; float x, y, size; uint32_t color; };
std::vector<PaintedText> g_texts, g_shadows;
std::vector<std::string> g_rasters;

// Paints `box` at (0, 0) and records its texts, rectangles and bitmaps
void paintRecorded(const LayoutBox& box) {
    g_texts.clear();
    g_shadows.clear();
    g_filled.clear();
    g_rasters.clear();
    ZepraBrowser::setLayoutCallbacks(
        [](float x, float y, float w, float h, uint32_t c) { g_filled.push_back({x, y, w, h, c}); }, nullptr,
        [](const std::string& s, float x, float y, uint32_t c, float size, const LayoutBox*) {
            g_texts.push_back({s, x, y, size, c});
        },
        [](const std::string& s, float size, const LayoutBox*) { return s.size() * size * 0.5f; }, nullptr, nullptr);
    ZepraBrowser::setTextShadowCallback([](const std::string& s, float x, float y, float size, const LayoutBox&,
                                           const ZepraBrowser::BoxShadow& shadow) {
        g_shadows.push_back({s, x, y, size, (uint32_t)shadow.r << 16 | (uint32_t)shadow.g << 8 | shadow.b});
    });
    ZepraBrowser::setRasterCallback([](const std::string& key, float, float, int, int,
                                       const std::function<bool(std::vector<uint8_t>&)>&) { g_rasters.push_back(key); });
    ZepraBrowser::paintBox(box, 0, 0, 10000, 0);
    ZepraBrowser::setLayoutCallbacks(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    ZepraBrowser::setTextShadowCallback(nullptr);
    ZepraBrowser::setRasterCallback(nullptr);
}

}  // namespace

TEST(TextDecoration, LinesGoWhereChromePutsThem) {
    using D = ZepraBrowser::TextDecorationLines;
    D d;
    d.lines = D::Underline;
    d.thickness = 1.6f;  // auto at 16px
    auto strokes = ZepraBrowser::decorationStrokes(d, D::Underline, 14);
    ASSERT_EQ(strokes.size(), 1u);
    EXPECT_FLOAT_EQ(strokes[0].y, 1);
    EXPECT_FLOAT_EQ(strokes[0].thickness, 1);
    d.hasOffset = true;
    d.offset = 5;
    EXPECT_FLOAT_EQ(ZepraBrowser::decorationStrokes(d, D::Underline, 14)[0].y, 5);
    d.hasOffset = false;
    d.style = D::Double;
    strokes = ZepraBrowser::decorationStrokes(d, D::Underline, 14);
    ASSERT_EQ(strokes.size(), 2u);
    EXPECT_FLOAT_EQ(strokes[1].y, 4);
    d.style = D::Solid;
    EXPECT_FLOAT_EQ(ZepraBrowser::decorationStrokes(d, D::LineThrough, 14)[0].y, -5);
    d.thickness = 3;
    EXPECT_FLOAT_EQ(ZepraBrowser::decorationStrokes(d, D::LineThrough, 14)[0].y, -6);
    EXPECT_FLOAT_EQ(ZepraBrowser::decorationStrokes(d, D::Underline, 14)[0].y, 2);
}

TEST(TextDecoration, DashesAndDotsStartAndEndWithAMark) {
    using D = ZepraBrowser::TextDecorationLines;
    for (const auto style : {D::Dotted, D::Dashed}) {
        const auto marks = ZepraBrowser::decorationMarks(style, 2, 101);
        ASSERT_GT(marks.size(), 5u);
        EXPECT_FLOAT_EQ(marks.front().first, 0);
        EXPECT_NEAR(marks.back().second, 101, 0.01);
    }
    EXPECT_EQ(ZepraBrowser::decorationMarks(D::Dashed, 2, 3).size(), 1u);
}

TEST(TextDecoration, WaveHasInkOverItsWholeWidth) {
    std::vector<uint8_t> rgba;
    const int height = 2 * (int)std::ceil(ZepraBrowser::waveExtent(2)) + 3;
    ASSERT_TRUE(ZepraBrowser::rasterizeWave(2, 0xFF0000, 255, 60, height, rgba));
    for (int x = 0; x < 60; x++) {
        int ink = 0;
        for (int y = 0; y < height; y++) ink += rgba[((size_t)y * 60 + x) * 4 + 3];
        EXPECT_GT(ink, 255);
    }
    EXPECT_EQ(rgba[0], 0xFF);
    EXPECT_EQ(rgba[1], 0);
}

TEST(TextDecoration, PaintedInItsOwnColourAcrossSpaces) {
    using D = ZepraBrowser::TextDecorationLines;
    LayoutBox block;
    LayoutBox& first = addRun(block, "aa");
    first.spaceAfter = true;
    LayoutBox& second = addRun(block, "bb");
    D line;
    line.lines = D::Underline;
    line.color = 0x00AA00;
    first.decorations = second.decorations = {line};
    ZepraBrowser::layoutBlock(block, 200, 0);
    paintRecorded(block);
    ASSERT_EQ(g_filled.size(), 2u);
    EXPECT_EQ(g_filled[0].color, 0x00AA00u);
    EXPECT_FLOAT_EQ(g_filled[0].w, 24);  // "aa" and the space after it
    EXPECT_FLOAT_EQ(g_filled[1].x, 24);
    line.style = D::Wavy;
    second.decorations = {line};
    paintRecorded(block);
    EXPECT_EQ(g_rasters.size(), 1u);
}

TEST(TextShadow, PaintsUnderTheTextLastOneFirst) {
    LayoutBox block;
    LayoutBox& run = addRun(block, "aa");
    run.textShadow = "rgb(255, 0, 0) 3px 4px 0px, currentcolor -1px 0px 2px";
    run.color = 0x0000FF;
    ZepraBrowser::layoutBlock(block, 200, 0);
    paintRecorded(block);
    ASSERT_EQ(g_texts.size(), 1u);
    ASSERT_EQ(g_shadows.size(), 2u);
    EXPECT_EQ(g_shadows[0].color, 0x0000FFu);
    EXPECT_FLOAT_EQ(g_shadows[0].x, g_texts[0].x - 1);
    EXPECT_EQ(g_shadows[1].color, 0xFF0000u);
    EXPECT_FLOAT_EQ(g_shadows[1].x, g_texts[0].x + 3);
    EXPECT_FLOAT_EQ(g_shadows[1].y, g_texts[0].y + 4);
}

TEST(SmallCaps, SmallLettersAreSmallerCapitals) {
    LayoutBox block;
    LayoutBox& run = addRun(block, "Ab\xC3\xA9 1");
    run.smallCapsLower = true;
    ZepraBrowser::layoutBlock(block, 200, 0);
    paintRecorded(block);
    ASSERT_EQ(g_texts.size(), 3u);
    EXPECT_EQ(g_texts[0].text, "A");
    EXPECT_FLOAT_EQ(g_texts[0].size, 16);
    EXPECT_EQ(g_texts[1].text, "B\xC3\x89");
    EXPECT_FLOAT_EQ(g_texts[1].size, 16 * ZepraBrowser::kSmallCapsScale);
    EXPECT_FLOAT_EQ(g_texts[1].x, 8);
    EXPECT_EQ(g_texts[2].text, " 1");
}

// ---------------------------------------------------------------------------
// Writing directions (UAX #9)
// ---------------------------------------------------------------------------

namespace {
const char* const kShalom = "\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D";  // four letters, eight bytes: 64px here
}

TEST(Bidi, VisualTextOrdersNumbersLatinAndPunctuation) {
    using ZepraBrowser::visualText;
    const std::string s = kShalom;
    EXPECT_EQ(visualText(s + " 123 abc", true), "abc 123 " + s);
    EXPECT_EQ(visualText("abc " + s + " 1,234!", false), "abc 1,234 " + s + "!");
    EXPECT_EQ(visualText("1. ", true), " .1");
    EXPECT_EQ(visualText("(" + s + ")", true), "(" + s + ")");  // the brackets mirror
    EXPECT_EQ(visualText("plain text (1).", false), "plain text (1).");
}

TEST(Bidi, RightToLeftParagraphOrdersItsWords) {
    LayoutBox block;
    block.rtl = true;
    block.textAlign = 2;  // start
    LayoutBox& run = addRun(block, std::string(kShalom) + " 12 ab");
    ZepraBrowser::layoutBlock(block, 200, 0);
    ASSERT_EQ(run.textLines.size(), 3u);
    // 64 + 8 + 16 + 8 + 16 = 112 wide, against the right edge
    EXPECT_FLOAT_EQ(run.x + run.textLines[0].x, 136);
    EXPECT_FLOAT_EQ(run.x + run.textLines[1].x, 112);
    EXPECT_FLOAT_EQ(run.x + run.textLines[2].x, 88);
    EXPECT_TRUE(run.textLines[0].rtl);
    EXPECT_FALSE(run.textLines[2].rtl);
}

TEST(Bidi, InlineBoxesSpanTheirReorderedText) {
    LayoutBox block;
    block.rtl = true;
    block.textAlign = 2;
    addRun(block, "ab").spaceAfter = true;
    LayoutBox& span = addBox(block, LayoutType::Inline);
    span.rtl = true;
    span.paddingLeft = 5;
    LayoutBox& inner = addRun(span, kShalom);
    ZepraBrowser::layoutBlock(block, 200, 0);
    EXPECT_FLOAT_EQ(span.width, 69);
    EXPECT_FLOAT_EQ(span.x, 200 - 16 - 8 - 69);
    EXPECT_FLOAT_EQ(inner.x, 5);
}

TEST(Bidi, AnIsolateKeepsItsOwnOrder) {
    LayoutBox block;  // left to right, around a right-to-left span with Latin first
    addRun(block, "x").spaceAfter = true;
    LayoutBox& span = addBox(block, LayoutType::Inline);
    span.rtl = span.bidiIsolate = true;
    LayoutBox& inner = addRun(span, std::string("ab ") + kShalom);
    ZepraBrowser::layoutBlock(block, 300, 0);
    EXPECT_FLOAT_EQ(span.x, 16);
    ASSERT_EQ(inner.textLines.size(), 2u);
    EXPECT_GT(inner.textLines[0].x, inner.textLines[1].x);
}

TEST(Bidi, LeftToRightTextIsLaidOutAsBefore) {
    LayoutBox block;
    LayoutBox& run = addRun(block, "aa (bb) 12.");
    ZepraBrowser::layoutBlock(block, 300, 0);
    EXPECT_TRUE(run.textLines.empty());
    EXPECT_FLOAT_EQ(run.width, 88);
}

// ---------------------------------------------------------------------------
// CSS Grid: named lines, implicit tracks, right-to-left columns, percentage
// rows and absolutely positioned children
// ---------------------------------------------------------------------------

TEST(GridLayout, NamedLinesAreCountedAndSpannedTo) {
    // Lines (0-based): 0 [a], 1 [b], 2 [a], 3 [b], 4; every column is 40px
    LayoutBox grid = makeGrid("[a] 40px [b] 40px [a] 40px [b] 40px");
    LayoutBox& second = addItem(grid, 20);
    second.gridColumnStart = "a 2";      // the second line called a: line 2, x = 2 * 40
    LayoutBox& span = addItem(grid, 20);
    span.gridColumnStart = "1";
    span.gridColumnEnd = "span b 2";     // from line 0 to the second b after it: line 3, 3 * 40 wide
    LayoutBox& last = addItem(grid, 20);
    last.gridColumnStart = "b -1";       // the last line called b: line 3, x = 3 * 40
    ZepraBrowser::layoutBlock(grid, 400, 0);
    EXPECT_FLOAT_EQ(second.x, 80);
    EXPECT_FLOAT_EQ(second.width, 40);
    EXPECT_FLOAT_EQ(second.y, 0);
    // Its column is before the cursor's (column 3): the next row
    EXPECT_FLOAT_EQ(span.x, 0);
    EXPECT_FLOAT_EQ(span.width, 120);
    EXPECT_FLOAT_EQ(span.y, 20);
    // Column 4 is after the cursor's and free in that row
    EXPECT_FLOAT_EQ(last.x, 120);
    EXPECT_FLOAT_EQ(last.width, 40);
    EXPECT_FLOAT_EQ(last.y, 20);
}

TEST(GridLayout, ItemsBeforeTheExplicitGridAddImplicitTracks) {
    // Two explicit columns of 100px. Lines counted from the end: -1 is the
    // last (0-based 2), -3 the first (0), -4 and -5 are one and two implicit
    // lines before it. The implicit column next to the explicit grid takes
    // the last grid-auto-columns size (50px), the one before it the first
    // (30px): columns are 30, 50, 100, 100
    LayoutBox grid = makeGrid("100px 100px");
    grid.gridAutoColumns = "30px 50px";
    LayoutBox& near = addItem(grid, 10);
    near.gridColumnEnd = "1";            // ends at the first line, one column wide
    near.gridRowStart = "1";
    LayoutBox& far = addItem(grid, 10);
    far.gridColumnStart = "-5";
    far.gridRowStart = "1";
    LayoutBox& first = addItem(grid, 10);
    first.gridColumnStart = "1";
    first.gridRowStart = "1";
    ZepraBrowser::layoutBlock(grid, 400, 0);
    EXPECT_FLOAT_EQ(far.x, 0);
    EXPECT_FLOAT_EQ(far.width, 30);
    EXPECT_FLOAT_EQ(near.x, 30);
    EXPECT_FLOAT_EQ(near.width, 50);
    EXPECT_FLOAT_EQ(first.x, 80);
    EXPECT_FLOAT_EQ(first.width, 100);
    EXPECT_FLOAT_EQ(first.y, 0);
}

TEST(GridLayout, AutoColumnSizesFollowTheTemplatesLastTrack) {
    // The areas make three explicit columns and the template sizes the
    // first (100px); grid-auto-columns sizes the rest in turn, into the
    // implicit grid: 100, 20, 30, 20
    LayoutBox grid = makeGrid("100px");
    grid.gridTemplateAreas = "\"a b c\"";
    grid.gridAutoColumns = "20px 30px";
    LayoutBox& a = addItem(grid, 10);
    LayoutBox& b = addItem(grid, 10);
    LayoutBox& c = addItem(grid, 10);
    LayoutBox& d = addItem(grid, 10);
    d.gridColumnStart = "4";
    d.gridRowStart = "1";
    ZepraBrowser::layoutBlock(grid, 400, 0);
    EXPECT_FLOAT_EQ(a.width, 100);
    EXPECT_FLOAT_EQ(b.x, 100);
    EXPECT_FLOAT_EQ(b.width, 20);
    EXPECT_FLOAT_EQ(c.x, 120);
    EXPECT_FLOAT_EQ(c.width, 30);
    EXPECT_FLOAT_EQ(d.x, 150);
    EXPECT_FLOAT_EQ(d.width, 20);
    EXPECT_FLOAT_EQ(d.y, 0);
}

TEST(GridLayout, AreasThatAreNotRectanglesAreIgnored) {
    // "a" covers three cells of an L: the whole value is invalid, so there
    // are no explicit columns and the items stack in one implicit column
    LayoutBox grid = makeGrid("");
    grid.gridTemplateAreas = "\"a a b\" \"a b b\"";
    LayoutBox& first = addItem(grid, 10);
    LayoutBox& second = addItem(grid, 10);
    ZepraBrowser::layoutBlock(grid, 300, 0);
    EXPECT_FLOAT_EQ(first.width, 300);
    EXPECT_FLOAT_EQ(second.x, 0);
    EXPECT_FLOAT_EQ(second.y, 10);
}

TEST(GridLayout, RightToLeftColumnsStartAtTheRightEdge) {
    // Columns 100px and 50px in a 400px container: the first one's right
    // edge is the container's (x = 400 - 100), the second is left of it
    // (x = 300 - 50)
    LayoutBox grid = makeGrid("100px 50px");
    grid.rtl = true;
    LayoutBox& a = addItem(grid, 10);
    LayoutBox& b = addItem(grid, 10);
    LayoutBox& c = addItem(grid, 0, "abc");  // 24px of text
    c.justifySelf = 1;  // start: the right edge of its column
    ZepraBrowser::layoutBlock(grid, 400, 0);
    EXPECT_FLOAT_EQ(a.x, 300);
    EXPECT_FLOAT_EQ(a.width, 100);
    EXPECT_FLOAT_EQ(b.x, 250);
    EXPECT_FLOAT_EQ(b.width, 50);
    EXPECT_FLOAT_EQ(c.width, 24);
    EXPECT_FLOAT_EQ(c.x, 400 - 24);
    EXPECT_FLOAT_EQ(c.y, 10);
}

TEST(GridLayout, PercentageRowsOfAnAutoHeightAreOfTheContentHeight) {
    // Sized as auto the rows are 40 and 20: the container is 60 high. The
    // rows are then 50% of that each
    LayoutBox grid = makeGrid("100px", "50% 50%");
    LayoutBox& a = addItem(grid, 40);
    LayoutBox& b = addItem(grid, 20);
    ZepraBrowser::layoutBlock(grid, 400, 0);
    EXPECT_FLOAT_EQ(grid.height, 60);
    EXPECT_FLOAT_EQ(a.y, 0);
    EXPECT_FLOAT_EQ(a.height, 40);
    EXPECT_FLOAT_EQ(b.y, 30);
}

TEST(GridLayout, AbsolutelyPositionedChildIsPlacedInItsGridArea) {
    // Border 5px; columns 100 and 200, rows 50 and 70, gaps 10. From the
    // border box, column 2 starts at 5 + 100 + 10 = 115 and row 2 at
    // 5 + 50 + 10 = 65, ending at 65 + 70 = 135
    LayoutBox grid = makeGrid("100px 200px", "50px 70px", 10);
    grid.positionType = 1;
    grid.borderLeft = grid.borderRight = grid.borderTop = grid.borderBottom = 5;
    // Column line 2 to auto: the padding box's right edge, 400 - 5 = 395
    LayoutBox& fill = addBox(grid, LayoutType::Block);
    fill.positionType = 2;
    fill.gridColumnStart = "2";
    fill.gridRowStart = "2";
    fill.gridRowEnd = "3";
    fill.cssTop = fill.cssRight = fill.cssBottom = fill.cssLeft = LayoutLength::px(0);
    // No insets: it stays at the start of its area
    LayoutBox& still = addBox(grid, LayoutType::Block);
    still.positionType = 2;
    still.gridColumnStart = "2";
    still.gridRowStart = "2";
    still.cssWidth = LayoutLength::px(20);
    still.cssHeight = LayoutLength::px(10);
    // No placement: the padding box, as in any other container
    LayoutBox& corner = addBox(grid, LayoutType::Block);
    corner.positionType = 2;
    corner.cssRight = corner.cssBottom = LayoutLength::px(0);
    corner.cssWidth = LayoutLength::px(20);
    corner.cssHeight = LayoutLength::px(10);
    ZepraBrowser::layoutBlock(grid, 400, 0);
    EXPECT_FLOAT_EQ(grid.height, 5 + 50 + 10 + 70 + 5);
    EXPECT_FLOAT_EQ(fill.x, 115);
    EXPECT_FLOAT_EQ(fill.y, 65);
    EXPECT_FLOAT_EQ(fill.width, 395 - 115);
    EXPECT_FLOAT_EQ(fill.height, 70);
    EXPECT_FLOAT_EQ(still.x, 115);
    EXPECT_FLOAT_EQ(still.y, 65);
    EXPECT_FLOAT_EQ(corner.x, 395 - 20);
    EXPECT_FLOAT_EQ(corner.y, 135 - 10);
}

// §9.2: without insets it is where it would be as the only item
TEST(GridLayout, AbsolutelyPositionedChildIsAligned) {
    LayoutBox grid = makeGrid("100px 100px", "60px");
    grid.positionType = 1;
    grid.alignItems = 3;    // center
    grid.justifyItems = 2;  // end
    auto add = [&]() -> LayoutBox& {
        LayoutBox& box = addBox(grid, LayoutType::Block);
        box.positionType = 2;
        box.cssWidth = LayoutLength::px(20);
        box.cssHeight = LayoutLength::px(10);
        return box;
    };
    LayoutBox& logo = add();     // left: 10px
    logo.cssLeft = LayoutLength::px(10);
    LayoutBox& corner = add();
    corner.alignSelf = 2;
    corner.marginBottom = 4;
    LayoutBox& start = add();
    start.alignSelf = start.justifySelf = 1;
    LayoutBox& placed = add();   // in the first column
    placed.gridColumnStart = "1";
    placed.gridColumnEnd = "2";
    LayoutBox& tall = add();     // it overflows both ways
    tall.cssHeight = LayoutLength::px(100);
    ZepraBrowser::layoutBlock(grid, 200, 0);
    EXPECT_FLOAT_EQ(logo.x, 10);
    EXPECT_FLOAT_EQ(logo.y, 25);
    EXPECT_FLOAT_EQ(corner.x, 180);
    EXPECT_FLOAT_EQ(corner.y, 46);
    EXPECT_FLOAT_EQ(start.x, 0);
    EXPECT_FLOAT_EQ(start.y, 0);
    EXPECT_FLOAT_EQ(placed.x, 80);
    EXPECT_FLOAT_EQ(tall.y, -20);
    grid.rtl = true;
    ZepraBrowser::layoutBlock(grid, 200, 0);
    EXPECT_FLOAT_EQ(corner.x, 0);
    EXPECT_FLOAT_EQ(start.x, 180);
}

TEST(GridLayout, AreaRowsOfDifferentLengthsAreIgnored) {
    // The second row has one cell and the first two: the value is invalid,
    // so it makes no explicit columns and the items stack in one implicit
    // column as wide as the container
    LayoutBox grid = makeGrid("");
    grid.gridTemplateAreas = "\"a b\" \"c\"";
    LayoutBox& first = addItem(grid, 10);
    LayoutBox& second = addItem(grid, 10);
    ZepraBrowser::layoutBlock(grid, 300, 0);
    EXPECT_FLOAT_EQ(first.width, 300);
    EXPECT_FLOAT_EQ(second.x, 0);
    EXPECT_FLOAT_EQ(second.y, 10);
}

TEST(GridLayout, RowsGrowOnlyToTheMaximumHeight) {
    // Two rows of minmax(10px, 50px) would grow to 50 + 50 = 100, more than
    // the max-height of 60: the 60 - (10 + 10) = 40 left over their minimums
    // is shared equally, 10 + 20 = 30 each
    LayoutBox grid = makeGrid("100px", "minmax(10px, 50px) minmax(10px, 50px)");
    grid.cssMaxHeight = LayoutLength::px(60);
    LayoutBox& a = addItem(grid);
    LayoutBox& b = addItem(grid);
    ZepraBrowser::layoutBlock(grid, 400, 0);
    EXPECT_FLOAT_EQ(a.y, 0);
    EXPECT_FLOAT_EQ(a.height, 30);
    EXPECT_FLOAT_EQ(b.y, 30);
    EXPECT_FLOAT_EQ(b.height, 30);
}

TEST(GridLayout, AbsolutelyPositionedChildOfARightToLeftGridUsesMirroredColumns) {
    // Columns 100 and 200 from the right edge of a 400px container: the
    // first covers x = 300..400. Rows are auto for the child (the padding
    // box, 50 high)
    LayoutBox grid = makeGrid("100px 200px", "50px");
    grid.positionType = 1;
    grid.rtl = true;
    LayoutBox& fill = addBox(grid, LayoutType::Block);
    fill.positionType = 2;
    fill.gridColumnStart = "1";
    fill.gridColumnEnd = "2";
    fill.cssTop = fill.cssRight = fill.cssBottom = fill.cssLeft = LayoutLength::px(0);
    ZepraBrowser::layoutBlock(grid, 400, 0);
    EXPECT_FLOAT_EQ(fill.x, 300);
    EXPECT_FLOAT_EQ(fill.width, 100);
    EXPECT_FLOAT_EQ(fill.y, 0);
    EXPECT_FLOAT_EQ(fill.height, 50);
}

// align-content on a block container (CSS Align 3 §5.1.1), which is also how
// a button centres its content
TEST(BlockLayout, AlignContentPlacesTheContentOfATallBox) {
    auto childAt = [](int alignContent, float contentHeight) {
        LayoutBox box;
        box.type = LayoutType::Block;
        box.cssHeight = LayoutLength::px(40);
        box.alignContent = alignContent;
        LayoutBox& child = addBox(box, LayoutType::Block);
        child.cssHeight = LayoutLength::px(contentHeight);
        ZepraBrowser::layoutBlock(box, 100, 0);
        EXPECT_FLOAT_EQ(box.height, 40);
        return box.children.front().y;
    };
    EXPECT_FLOAT_EQ(childAt(0, 24), 0);
    EXPECT_FLOAT_EQ(childAt(3, 24), 8);
    EXPECT_FLOAT_EQ(childAt(2, 24), 16);
    EXPECT_FLOAT_EQ(childAt(3, 60), 0);   // no free space: at the start
}

// CSS 2.1 §10.3.9: the shrink-to-fit width of a box without content is that
// of its padding and border
TEST(InlineLayout, EmptyInlineBlockKeepsItsEdges) {
    LayoutBox block;
    LayoutBox& mark = addBox(block, LayoutType::InlineBlock);
    mark.borderRight = 4;
    mark.paddingLeft = 3;
    mark.cssHeight = ZepraBrowser::LayoutLength::px(20);
    ZepraBrowser::layoutBlock(block, 200, 0);
    EXPECT_FLOAT_EQ(mark.width, 7);
    // An item that a flex container has laid out, measured again
    LayoutBox item;
    item.type = LayoutType::FlexItem;
    item.paddingLeft = item.paddingRight = 5;
    float minW, maxW;
    ZepraBrowser::intrinsicWidths(item, minW, maxW);
    EXPECT_FLOAT_EQ(minW, 10);
    EXPECT_FLOAT_EQ(maxW, 10);
}

// Form controls do not take the page's font, unless the page says so
TEST(UAStylesheet, ControlsHaveTheirOwnFont) {
    StyledDoc d("<!doctype html><body><input id=i><select id=s></select><button id=b>x</button><textarea id=t></textarea>"
                "<input id=own class=own>",
                "body { font: italic bold 20px Georgia; letter-spacing: 3px; word-spacing: 2px } .own { font: inherit }");
    for (const char* id : {"i", "s", "b", "t"}) {
        const CSSComputedStyle* style = d.style(id);
        EXPECT_EQ(style->fontFamily, id[0] == 't' ? "monospace" : "sans-serif") << id;
        EXPECT_EQ(static_cast<int>(style->fontWeight), 400) << id;
        EXPECT_EQ(style->fontStyle, FontStyle::Normal) << id;
        EXPECT_FLOAT_EQ(style->letterSpacing, 0) << id;
        EXPECT_FLOAT_EQ(style->wordSpacing, 0) << id;
    }
    EXPECT_EQ(d.style("own")->fontFamily, "Georgia");
    EXPECT_EQ(static_cast<int>(d.style("own")->fontWeight), 700);
}

// The usual border of a <select> is the sheet's, so a page can take it away
TEST(UAStylesheet, SelectHasABorder) {
    StyledDoc d("<!doctype html><select id=a></select><select id=b class=b></select>", ".b { border: 0 }");
    EXPECT_FLOAT_EQ(d.style("a")->borderTopWidth, 1);
    EXPECT_FLOAT_EQ(d.style("a")->borderLeftWidth, 1);
    EXPECT_FLOAT_EQ(d.style("b")->borderTopWidth, 0);
}

// HTML Rendering §15.5.4: the first <summary> of a <details> is a list item
// whose marker is the triangle; pages take it away as any marker
TEST(UAStylesheet, SummaryHasADisclosureTriangle) {
    StyledDoc d("<!doctype html><details id=c><summary id=closed>a</summary></details>"
                "<details open><summary id=open>a</summary><summary id=second>b</summary></details>"
                "<details><summary id=none class=none>a</summary></details>"
                "<details><summary id=flex class=flex>a</summary></details><summary id=alone>a</summary>",
                ".none { list-style: none } .flex { display: flex }");
    EXPECT_EQ(d.style("closed")->display, DisplayValue::ListItem);
    EXPECT_EQ(d.style("closed")->listStyleType, "disclosure-closed");
    EXPECT_TRUE(d.style("closed")->listStyleInside);
    EXPECT_EQ(d.style("open")->display, DisplayValue::ListItem);
    EXPECT_EQ(d.style("open")->listStyleType, "disclosure-open");
    EXPECT_TRUE(d.style("open")->listStyleInside);
    EXPECT_EQ(d.style("second")->display, DisplayValue::Block);
    EXPECT_EQ(d.style("alone")->display, DisplayValue::Block);
    EXPECT_EQ(d.style("none")->listStyleType, "none");
    EXPECT_EQ(d.style("flex")->display, DisplayValue::Flex);
}

// HTML Rendering §15.3.4: the link colour is a link's
TEST(UAStylesheet, AnAnchorWithoutHrefIsNoLink) {
    StyledDoc d("<!doctype html><div id=p><a id=plain>a</a><a id=link href=x>b</a><a id=own class=own href=x>c</a></div>",
                "#p { color: rgb(1, 2, 3) } .own { color: inherit }");
    EXPECT_EQ(d.style("plain")->color.b, 3);
    EXPECT_EQ(d.style("link")->color.b, 0xcc);
    EXPECT_EQ(d.style("own")->color.b, 3);
}

TEST(UAStylesheet, ButtonsAreBorderBoxes) {
    StyledDoc d("<!doctype html><button id=b>x</button><input id=s type=SUBMIT><input id=t type=text>");
    EXPECT_EQ(d.style("b")->boxSizing, d.style("s")->boxSizing);
    EXPECT_NE(d.style("b")->boxSizing, d.style("t")->boxSizing);
}

// CSS Masking 1 §5: what a clip-path cuts off takes no pointer events, nor
// does the content there, so a closed "circle(0)" menu lets clicks through
TEST(HitTesting, ClipPathCutsOff) {
    LayoutBox root;
    root.type = LayoutType::Block;
    root.width = root.height = 200;
    LayoutBox& menu = addBox(root, LayoutType::Block);
    menu.width = menu.height = 100;
    LayoutBox& item = addBox(menu, LayoutType::Block);
    item.width = item.height = 100;
    EXPECT_EQ(ZepraBrowser::boxAtPoint(root, 50, 50), &item);
    menu.clipPath = "circle(0)";
    EXPECT_EQ(ZepraBrowser::boxAtPoint(root, 50, 50), &root);
    menu.clipPath = "circle(20px)";
    EXPECT_EQ(ZepraBrowser::boxAtPoint(root, 50, 50), &item);
    EXPECT_EQ(ZepraBrowser::boxAtPoint(root, 5, 5), &root);
}

// ---------------------------------------------------------------------------
// Perspective and 3D rendering contexts (CSS Transforms 2)
// ---------------------------------------------------------------------------

TEST(BoxTransform, PerspectiveForeshortens) {
    // The numbers Chrome gives for a 100px square with perspective(200px) rotateY(45deg)
    LayoutBox box;
    box.width = box.height = 100;
    box.transform = "perspective(200px) rotateY(45deg)";
    ZepraBrowser::Affine m;
    ASSERT_TRUE(ZepraBrowser::boxTransform(box, 0, 0, m));
    EXPECT_TRUE(m.isProjective());
    float x = 0, y = 0, w = 100, h = 100;
    m.mapRect(x, y, w, h);
    EXPECT_NEAR(x, 7.1f, 0.1f);
    EXPECT_NEAR(y, -10.7f, 0.1f);
    EXPECT_NEAR(w, 73.0f, 0.1f);
    EXPECT_NEAR(h, 121.5f, 0.1f);
    // Back through the matrix
    ZepraBrowser::Affine back;
    ASSERT_TRUE(m.invert(back));
    float px = 20, py = 80;
    m.map(px, py);
    back.map(px, py);
    EXPECT_NEAR(px, 20, 0.05f);
    EXPECT_NEAR(py, 80, 0.05f);
}

TEST(BoxTransform, TheParentsPerspectiveIsSeenFromItsOrigin) {
    LayoutBox parent, child;
    parent.width = parent.height = 100;
    parent.perspective = 100;
    child.width = child.height = 100;
    child.transform = "translateZ(50px)";   // twice as large
    ZepraBrowser::Matrix4 m;
    ASSERT_TRUE(ZepraBrowser::boxMatrix(child, 0, 0, &parent, 0, 0, m));
    float x = 0, y = 0;
    m.flatten().map(x, y);
    EXPECT_NEAR(x, -50, 0.01f);
    EXPECT_NEAR(y, -50, 0.01f);
    parent.perspectiveOrigin = "0 0";
    ASSERT_TRUE(ZepraBrowser::boxMatrix(child, 0, 0, &parent, 0, 0, m));
    x = 100; y = 0;
    m.flatten().map(x, y);
    EXPECT_NEAR(x, 200, 0.01f);
    EXPECT_NEAR(y, 0, 0.01f);
}

TEST(BoxTransform, DepthOrder) {
    auto plane = [](const char* transform) {
        ZepraBrowser::Matrix4 m;
        EXPECT_TRUE(ZepraBrowser::parseTransformList(transform, 100, 100, 16, m)) << transform;
        return ZepraBrowser::projectBox(m, -50, -50, 100, 100);
    };
    using Order = std::vector<int>;
    EXPECT_EQ(ZepraBrowser::depthOrder({plane("translateZ(20px)"), plane("translateZ(-20px)")}), (Order{1, 0}));
    // In one plane: as they come
    EXPECT_EQ(ZepraBrowser::depthOrder({plane("none"), plane("translateX(10px)"), plane("none")}), (Order{0, 1, 2}));
    // The front of a cube is over its back whichever comes first
    EXPECT_EQ(ZepraBrowser::depthOrder({plane("translateZ(50px)"), plane("rotateY(180deg) translateZ(50px)")}), (Order{1, 0}));
    EXPECT_EQ(ZepraBrowser::depthOrder({plane("rotateY(180deg) translateZ(50px)"), plane("translateZ(50px)")}), (Order{0, 1}));
}

TEST(PaintTransform, A3DContextPaintsBackToFront) {
    installRecorder();
    LayoutBox root;
    root.width = 800; root.height = 600;
    LayoutBox& scene = addBox(root, LayoutType::Block);
    scene.width = scene.height = 100;
    scene.preserve3d = true;
    textBox(scene, "near", 0, 0, 100, 100).transform = "translateZ(40px)";
    textBox(scene, "far", 0, 0, 100, 100).transform = "translateZ(-40px)";
    ZepraBrowser::paintBox(root, 0, 0, 10000, 0);
    EXPECT_EQ(g_paint.texts, (std::vector<std::string>{"far", "near"}));
    EXPECT_EQ((size_t)g_paint.pops, g_paint.pushes.size());
    // Without preserve-3d they are flat: document order
    g_paint = {};
    scene.preserve3d = false;
    ZepraBrowser::paintBox(root, 0, 0, 10000, 0);
    removeRecorder();
    EXPECT_EQ(g_paint.texts, (std::vector<std::string>{"near", "far"}));
}

// An element without transform-style: preserve-3d flattens what is in it: its
// child lies in the scene's plane, under a sibling a little nearer than that
TEST(PaintTransform, AFlatElementEndsThe3DContext) {
    installRecorder();
    LayoutBox root;
    root.width = 800; root.height = 600;
    LayoutBox& scene = addBox(root, LayoutType::Block);
    scene.width = scene.height = 100;
    scene.preserve3d = true;
    LayoutBox& wrapper = addBox(scene, LayoutType::Block);
    wrapper.width = wrapper.height = 100;
    textBox(wrapper, "flattened", 0, 0, 100, 100).transform = "translateZ(40px)";
    textBox(scene, "nearer", 0, 0, 100, 100).transform = "translateZ(20px)";
    ZepraBrowser::paintBox(root, 0, 0, 10000, 0);
    removeRecorder();
    EXPECT_EQ(g_paint.texts, (std::vector<std::string>{"flattened", "nearer"}));
}

TEST(HitTesting, TheNearerPlaneAndTheShapeSeen) {
    LayoutBox root;
    root.type = LayoutType::Block;
    root.width = root.height = 300;
    LayoutBox& scene = addBox(root, LayoutType::Block);
    scene.width = scene.height = 100;
    scene.preserve3d = true;
    LayoutBox& nearer = addBox(scene, LayoutType::Block);
    LayoutBox& farther = addBox(scene, LayoutType::Block);
    nearer.width = nearer.height = farther.width = farther.height = 100;
    nearer.transform = "translateZ(40px)";
    farther.transform = "translateZ(-40px)";
    EXPECT_EQ(ZepraBrowser::boxAtPoint(root, 50, 50), &nearer);
    // Tilted by a perspective: narrower than it was laid out
    farther.type = LayoutType::None;
    scene.preserve3d = false;
    nearer.transform = "perspective(200px) rotateY(45deg)";
    EXPECT_EQ(ZepraBrowser::boxAtPoint(root, 50, 50), &nearer);
    EXPECT_EQ(ZepraBrowser::boxAtPoint(root, 95, 50), &scene);
    EXPECT_EQ(ZepraBrowser::boxAtPoint(root, 3, 50), &scene);
}

// opacity: 0 hides a box, but it is still there to be clicked
TEST(HitTesting, ATransparentPlaneIsHit) {
    LayoutBox root;
    root.type = LayoutType::Block;
    root.width = root.height = 300;
    LayoutBox& scene = addBox(root, LayoutType::Block);
    scene.width = scene.height = 100;
    scene.preserve3d = true;
    LayoutBox& face = addBox(scene, LayoutType::Block);
    face.width = face.height = 100;
    face.transform = "translateZ(40px)";
    face.opacity = 0;
    EXPECT_EQ(ZepraBrowser::boxAtPoint(root, 50, 50), &face);
}

TEST(BoxTransform, DepthsThatOverflowStillSort) {
    ZepraBrowser::Matrix4 m;
    std::string list;
    for (int i = 0; i < 12; i++) list += "scale3d(1e38, 1e38, 1e38) ";
    ASSERT_TRUE(ZepraBrowser::parseTransformList(list + "translateZ(1px)", 100, 100, 16, m));
    const ZepraBrowser::ProjectedBox box = ZepraBrowser::projectBox(m, 0, 0, 100, 100);
    EXPECT_FALSE(box.whole);
    for (int k = 0; k < 4; k++) EXPECT_TRUE(std::isfinite(box.x[k]) && std::isfinite(box.y[k]) && std::isfinite(box.z[k]));
    EXPECT_EQ(ZepraBrowser::depthOrder(std::vector<ZepraBrowser::ProjectedBox>(300, box)).size(), 300u);
}

// ---------------------------------------------------------------------------
// The layer a clip-path, a filter and a blend mode are painted as
// ---------------------------------------------------------------------------

namespace {
std::vector<std::vector<ZepraBrowser::FilterOp>> g_layerOps;

// Paints one 100 x 100 box at (50, 50) and returns the functions of its layer
// (none: it was painted without one)
std::vector<ZepraBrowser::FilterOp> layerOpsOf(const std::function<void(LayoutBox&)>& set) {
    using ZepraBrowser::FilterOp;
    installRecorder();
    g_layerOps.clear();
    ZepraBrowser::setFilterLayerCallback([](int step, float, float, float, float, const std::vector<FilterOp>* ops) {
        if (step == 2 && ops) g_layerOps.push_back(*ops);
        return true;
    });
    LayoutBox root;
    root.width = 800; root.height = 600;
    set(textBox(root, "box", 50, 50, 100, 100));
    ZepraBrowser::setLayoutViewport(1000, 600);
    ZepraBrowser::paintBox(root, 0, 0, 10000, 0);
    ZepraBrowser::setLayoutViewport(0, 0);
    ZepraBrowser::setFilterLayerCallback(nullptr);
    removeRecorder();
    return g_layerOps.empty() ? std::vector<FilterOp>() : g_layerOps.back();
}
}  // namespace

TEST(PaintLayers, ARectangularClipPathIsAMaskOnlyWhenItMustBe) {
    using Kind = ZepraBrowser::FilterOp::Kind;
    EXPECT_TRUE(layerOpsOf([](LayoutBox& b) { b.clipPath = "inset(0 50% 0 0)"; }).empty());
    ASSERT_FALSE(g_paint.clips.empty());
    EXPECT_FLOAT_EQ(g_paint.clips.back()[2], 50);
    // Turned: the renderer's clips are upright
    auto turned = layerOpsOf([](LayoutBox& b) { b.clipPath = "inset(0 50% 0 0)"; b.transform = "rotate(30deg)"; });
    ASSERT_EQ(turned.size(), 1u);
    EXPECT_EQ(turned[0].kind, Kind::Mask);
    // The filter comes first: its shadow is clipped, not made of what is left
    auto filtered = layerOpsOf([](LayoutBox& b) { b.clipPath = "inset(0 50% 0 0)"; b.filter = "blur(4px)"; });
    ASSERT_EQ(filtered.size(), 2u);
    EXPECT_EQ(filtered[0].kind, Kind::Blur);
    EXPECT_EQ(filtered[1].kind, Kind::Mask);
    for (const auto& clip : g_paint.clips) EXPECT_GT(clip[2], 100);
    // Nothing to show: no layer
    EXPECT_TRUE(layerOpsOf([](LayoutBox& b) { b.clipPath = "circle(0)"; }).empty());
    EXPECT_TRUE(g_paint.texts.empty());
}

// A section with a curved edge is a circle many times its size: the mask is
// of the part the box paints, or its cells would be larger than pixels
TEST(PaintLayers, TheMaskOfAHugeShapeIsOfTheBox) {
    auto ops = layerOpsOf([](LayoutBox& b) { b.clipPath = "circle(50000px at 50% -49920px)"; });
    ASSERT_EQ(ops.size(), 1u);
    EXPECT_LE(ops[0].maskWidth, 110);
    EXPECT_LE(ops[0].maskHeight, 110);
    ASSERT_TRUE(ops[0].mask);
    const auto at = [&](float x, float y) {
        const int i = (int)(x / ops[0].maskWidth * ops[0].maskPixelWidth), j = (int)(y / ops[0].maskHeight * ops[0].maskPixelHeight);
        return (*ops[0].mask)[(size_t)j * ops[0].maskPixelWidth + i];
    };
    EXPECT_EQ(at(50, 70), 255);
    // From what the text may paint above the box, a quarter of its font size
    // and one pixel, down to the edge of the circle, 80px into the box
    EXPECT_NEAR(ops[0].maskHeight, 80 + 4 + 1, 0.5f);
}

TEST(PaintLayers, ABlendedBoxWithContentIsALayer) {
    auto ops = layerOpsOf([](LayoutBox& b) { b.blendMode = (uint8_t)ZepraBrowser::parseBlendMode("multiply"); });
    ASSERT_EQ(ops.size(), 1u);
    EXPECT_EQ(ops[0].kind, ZepraBrowser::FilterOp::Kind::Blend);
    EXPECT_NE(ops[0].blendMode, 0);
}

// ---------------------------------------------------------------------------
// Filter lists, blending and elliptical corners
// ---------------------------------------------------------------------------

TEST(CssFilter, ListsAreValidAsAWhole) {
    std::vector<ZepraBrowser::FilterOp> ops;
    ASSERT_TRUE(ZepraBrowser::parseFilterList("drop-shadow(0 4px 8px red)", 16, 0, ops));
    ASSERT_EQ(ops.size(), 1u);
    EXPECT_FLOAT_EQ(ops[0].amount, 8);   // a standard deviation, not a blur radius
    EXPECT_FALSE(ZepraBrowser::parseFilterList("blur(4px) bogus(1)", 16, 0, ops));
    StyledDoc d("<!doctype html><div id=a></div><div id=b></div>",
                "#a { filter: blur(4px); filter: blur(4px) bogus(1) }"
                "#b { filter: url(#f); backdrop-filter: grayscale(1) }");
    EXPECT_EQ(d.style("a")->filter, "blur(4px)");
    EXPECT_EQ(d.style("b")->filter, "url(#f)");
    EXPECT_EQ(d.style("b")->backdropFilter, "grayscale(1)");
}

// Lengths a page may write that no layer is as large as
TEST(CssFilter, HugeLengths) {
    std::vector<ZepraBrowser::FilterOp> ops;
    ASSERT_TRUE(ZepraBrowser::parseFilterList("blur(1e30px) drop-shadow(1e30px -1e30px 1e30px red)", 16, 0, ops));
    std::vector<float> layer(8 * 8 * 4, 1.0f);
    ZepraBrowser::applyFilters(layer, 8, 8, ops, 1);
    EXPECT_NEAR(layer[0], 1, 0.01f);
}

TEST(CssFilter, ALayerIsBlendedWithWhatIsUnderIt) {
    // Opaque yellow, half transparent yellow, nothing; over cyan
    const std::vector<float> layer = {1, 1, 0, 1, 0.5f, 0.5f, 0, 0.5f, 0, 0, 0, 0};
    const uint8_t under[9] = {0, 255, 255, 0, 255, 255, 0, 255, 255};
    std::vector<uint8_t> out;
    ZepraBrowser::compositeLayerOver(layer, under, 3, out, (uint8_t)ZepraBrowser::parseBlendMode("multiply"));
    ASSERT_EQ(out.size(), 12u);
    EXPECT_EQ(out[0], 0);
    EXPECT_EQ(out[1], 255);
    EXPECT_EQ(out[2], 0);
    EXPECT_NEAR(out[6], 127, 2);
    EXPECT_EQ(out[10], 255);
    ZepraBrowser::compositeLayerOver(layer, under, 3, out);
    EXPECT_EQ(out[0], 255);   // without a mode: source over
}

TEST(Backgrounds, APercentRadiusMakesEllipses) {
    ZepraBrowser::GradientBackground bg;
    bg.width = 100;
    bg.height = 50;
    bg.colorR = 255;
    bg.colorA = 255;
    bg.radiusPercent = 50;
    std::vector<uint8_t> px;
    ASSERT_TRUE(ZepraBrowser::rasterizeGradientBackground(bg, 100, 50, px));
    auto alpha = [&](int x, int y) { return px[(size_t)(y * 100 + x) * 4 + 3]; };
    EXPECT_EQ(alpha(50, 25), 255);
    EXPECT_EQ(alpha(16, 16), 255);
    EXPECT_EQ(alpha(9, 8), 0);   // inside a pill's end, outside the ellipse
}

// ---------------------------------------------------------------------------
// SVG images with only a ratio, text in SVG files, sprites
// ---------------------------------------------------------------------------

TEST(ReplacedLayout, AnSvgWithOnlyAViewBoxFillsItsContainer) {
    LayoutBox block;
    block.type = LayoutType::Block;
    LayoutBox& img = addImage(block, 20, 10);
    img.type = LayoutType::Block;
    img.naturalRatioOnly = true;
    ZepraBrowser::layoutBlock(block, 300, 0);
    EXPECT_FLOAT_EQ(img.width, 300);
    EXPECT_FLOAT_EQ(img.height, 150);
    float w = 0, h = 0;
    img.cssHeight = ZepraBrowser::LayoutLength::px(40);
    ZepraBrowser::imageSize(img, 300, w, h);   // one size given: the ratio, as before
    EXPECT_FLOAT_EQ(w, 80);
    EXPECT_FLOAT_EQ(h, 40);
}

TEST(SvgInline, UseTakesASymbolFromAnotherFile) {
    HTMLParser parser;
    auto file = parser.parse("<!doctype html><body><svg xmlns='http://www.w3.org/2000/svg'><linearGradient id=g>"
                             "<stop stop-color='#00f'/></linearGradient><symbol id=sq viewBox='0 0 10 10'>"
                             "<rect width=10 height=10 fill=currentColor /><path id=p fill='url(#g)' d='M0 0h1'/></symbol></svg>");
    static const DOMDocument* sprite;
    sprite = file.get();
    SvgInline::externalLookup() = [](const std::string& href) -> const DOMElement* {
        return href == "icons.svg#sq" ? const_cast<DOMDocument*>(sprite)->getElementById("sq") : nullptr;
    };
    StyledDoc d("<!doctype html><svg id=one class=i><use href='icons.svg#sq'/></svg>"
                "<svg id=two class=i><use href='other.svg#sq'/></svg>",
                ".i { color: #f00; width: 20px; height: 20px }");
    InlineSvgImage img(d, "one", 20, 20, 0xFF0000);
    const std::string missing = SvgInline::serialize(d.doc->getElementById("two"), d.css.get());
    SvgInline::externalLookup() = nullptr;
    EXPECT_NE(img.text.find("href=\"#sq\""), std::string::npos) << img.text;
    EXPECT_NE(img.text.find("<linearGradient"), std::string::npos) << img.text;
    expectSvgColor(img.at(10, 10), 255, 0, 0, img.text);
    EXPECT_EQ(missing.find("other.svg"), std::string::npos) << missing;
}

// A sprite whose symbol names its own file does not write itself for ever
TEST(SvgInline, ASpriteThatNamesItself) {
    HTMLParser parser;
    auto file = parser.parse("<!doctype html><body><svg><symbol id=a><use href='s.svg#a'/><rect width=1 height=1 /></symbol></svg>");
    static const DOMDocument* sprite;
    sprite = file.get();
    SvgInline::externalLookup() = [](const std::string&) -> const DOMElement* {
        return const_cast<DOMDocument*>(sprite)->getElementById("a");
    };
    StyledDoc d("<!doctype html><svg id=one><use href='s.svg#a'/></svg>", "");
    const std::string text = SvgInline::serialize(d.doc->getElementById("one"), d.css.get());
    SvgInline::externalLookup() = nullptr;
    const size_t first = text.find("<rect");
    ASSERT_NE(first, std::string::npos) << text;
    EXPECT_EQ(text.find("<rect", first + 1), std::string::npos) << text;
}

TEST(SvgInline, TextInAnImageFileBecomesPaths) {
    const std::string svg = "<?xml version='1.0'?><svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 100 20'>"
                            "<!-- <text>no</text> --><style>.b{fill:#00f}</style><rect id='r' width='5' height='5'/>"
                            "<text x='50' y='15' class='b'>Hi</text><path id='last' d='M0 0h1'/></svg>";
    const std::string out = SvgInline::withTextAsPaths(svg);
    EXPECT_NE(out.find("<!-- <text>no</text> -->"), std::string::npos) << out;
    EXPECT_EQ(out.find("class='b'"), std::string::npos) << out;
    EXPECT_NE(out.find("<rect id='r' width='5' height='5'/><g"), std::string::npos) << out;
    EXPECT_NE(out.find("</g><path id='last' d='M0 0h1'/></svg>"), std::string::npos) << out;
    // Nothing to do, or not well formed: as it was
    for (const char* same : {"<svg viewBox='0 0 1 1'/>", "<svg><text x='1'>open</svg>"}) EXPECT_EQ(SvgInline::withTextAsPaths(same), same);
}

// ---------------------------------------------------------------------------
// Borders as bitmaps, elliptical corners, group opacity, images
// ---------------------------------------------------------------------------

namespace {

uint32_t borderPixel(const ZepraBrowser::BorderSpec& spec, int x, int y, int* alpha = nullptr) {
    std::vector<uint8_t> rgba;
    if (!ZepraBrowser::rasterizeBorder(spec, x, y, 1, 1, 1, rgba) || rgba.size() < 4) {
        if (alpha) *alpha = 0;
        return 0;
    }
    if (alpha) *alpha = rgba[3];
    return rgba[0] << 16 | rgba[1] << 8 | rgba[2];
}

ZepraBrowser::BorderSpec borderOf(float width, float height, float thickness, uint32_t color, int style) {
    ZepraBrowser::BorderSpec spec;
    spec.width = width;
    spec.height = height;
    for (int i = 0; i < 4; i++) {
        spec.widths[i] = thickness;
        spec.colors[i] = color;
        spec.styles[i] = style;
    }
    return spec;
}

}  // namespace

// The two shades of a 3D border, as Chrome draws them
TEST(BorderRaster, ShadesOfInsetAndOutset) {
    using ZepraBrowser::BorderSpec;
    EXPECT_EQ(ZepraBrowser::borderShade(0x808080, true), 0x2C2C2Cu);
    EXPECT_EQ(ZepraBrowser::borderShade(0x808080, false), 0xD4D4D4u);
    EXPECT_EQ(ZepraBrowser::borderShade(0xC02040, true), 0x6C1224u);
    EXPECT_EQ(ZepraBrowser::borderShade(0xC02040, false), 0xFF2A55u);
    const BorderSpec inset = borderOf(60, 40, 8, 0x808080, BorderSpec::Inset);
    EXPECT_EQ(borderPixel(inset, 30, 3), 0x2C2C2Cu);    // top
    EXPECT_EQ(borderPixel(inset, 3, 20), 0x2C2C2Cu);    // left
    EXPECT_EQ(borderPixel(inset, 30, 37), 0xD4D4D4u);   // bottom
    EXPECT_EQ(borderPixel(inset, 57, 20), 0xD4D4D4u);   // right
    const BorderSpec groove = borderOf(60, 40, 8, 0x808080, BorderSpec::Groove);
    EXPECT_EQ(borderPixel(groove, 30, 1), 0x2C2C2Cu);
    EXPECT_EQ(borderPixel(groove, 30, 6), 0xD4D4D4u);
}

// A box without content and three transparent sides is a triangle
TEST(BorderRaster, SidesMeetOnTheDiagonal) {
    using ZepraBrowser::BorderSpec;
    BorderSpec spec = borderOf(40, 40, 20, 0xFF0000, BorderSpec::Solid);
    spec.alphas[0] = spec.alphas[1] = spec.alphas[3] = 0;
    int alpha = 0;
    EXPECT_EQ(borderPixel(spec, 20, 35, &alpha), 0xFF0000u);
    EXPECT_EQ(alpha, 255);
    borderPixel(spec, 20, 5, &alpha);
    EXPECT_EQ(alpha, 0);
    borderPixel(spec, 2, 30, &alpha);    // left of the diagonal
    EXPECT_EQ(alpha, 0);
    borderPixel(spec, 12, 37, &alpha);   // right of it
    EXPECT_EQ(alpha, 255);
}

TEST(BorderRaster, EllipticalCorners) {
    ZepraBrowser::BorderSpec spec = borderOf(100, 50, 5, 0, ZepraBrowser::BorderSpec::Solid);
    for (int i = 0; i < 4; i++) { spec.radiusX[i] = 50; spec.radiusY[i] = 25; }
    int alpha = 0;
    borderPixel(spec, 3, 3, &alpha);     // outside the ellipse
    EXPECT_EQ(alpha, 0);
    borderPixel(spec, 50, 2, &alpha);
    EXPECT_EQ(alpha, 255);
    borderPixel(spec, 2, 25, &alpha);
    EXPECT_EQ(alpha, 255);
    borderPixel(spec, 50, 25, &alpha);   // inside
    EXPECT_EQ(alpha, 0);
}

TEST(Backgrounds, TwoRadiiPerCorner) {
    StyledDoc d("<!doctype html><div id=a></div><div id=b><p id=c></p></div>",
                "#a { border-radius: 10px 20px / 5px } #b { border-radius: 8px / 50% } #c { border-radius: inherit;"
                " border-top-left-radius: 3px }");
    const CSSComputedStyle* a = d.style("a");
    ASSERT_TRUE(a->effects && a->effects->verticalRadii);
    EXPECT_FLOAT_EQ(a->borderTopRightRadius, 20);
    EXPECT_FLOAT_EQ(a->effects->verticalRadius[1], 5);
    const CSSComputedStyle* c = d.style("c");
    ASSERT_TRUE(c->effects && c->effects->verticalRadii);
    EXPECT_FLOAT_EQ(c->effects->verticalRadiusPercent[2], 50);
    EXPECT_LT(c->effects->verticalRadius[0], 0);   // the longhand has one radius
}

// opacity on a box whose parts overlap applies to the group: it is painted
// once and part of what was there is put back
TEST(PaintLayers, OpacityOfAGroup) {
    struct Region { bool masked; float opacity; };
    static std::vector<Region> regions;
    regions.clear();
    installRecorder();
    ZepraBrowser::setRegionCallbacks(
        [](float, float, float, float, bool masked) { regions.push_back({masked, -1}); return 0; },
        [](int, float opacity, const std::vector<uint8_t>*, int, int) { regions.back().opacity = opacity; });
    auto paint = [](bool overlapping) {
        LayoutBox root;
        root.width = 800;
        root.height = 600;
        LayoutBox& group = addBox(root, LayoutType::Block);
        group.x = group.y = 50;
        group.width = group.height = 100;
        group.hasBgColor = overlapping;
        group.opacity = 0.5f;
        LayoutBox& child = addBox(group, LayoutType::Block);
        child.width = child.height = 50;
        child.hasBgColor = true;
        ZepraBrowser::setLayoutViewport(1000, 600);
        ZepraBrowser::paintBox(root, 0, 0, 10000, 0);
        ZepraBrowser::setLayoutViewport(0, 0);
    };
    paint(true);
    ASSERT_EQ(regions.size(), 1u);
    EXPECT_FALSE(regions[0].masked);
    EXPECT_FLOAT_EQ(regions[0].opacity, 0.5f);
    paint(false);   // one thing painted: its own alpha does it
    EXPECT_EQ(regions.size(), 1u);
    ZepraBrowser::setRegionCallbacks(nullptr, nullptr);
    removeRecorder();
}

// A tile leaves out nothing of what its pixels have one by one (the middle
// of a row is passed over)
TEST(BorderRaster, TileIsItsPixels) {
    ZepraBrowser::BorderSpec spec = borderOf(60, 34, 3, 0x336699, ZepraBrowser::BorderSpec::Solid);
    const float rx[4] = {30, 12, 0, 20}, ry[4] = {17, 8, 0, 10};
    for (int i = 0; i < 4; i++) { spec.radiusX[i] = rx[i]; spec.radiusY[i] = ry[i]; }
    std::vector<uint8_t> tile;
    ASSERT_TRUE(ZepraBrowser::rasterizeBorder(spec, 0, 0, 60, 34, 1, tile));
    // Inside or outside the band of the border, by the two ellipses
    auto inside = [&](float x, float y, float inset) {
        const float left = inset, top = inset, right = 60 - inset, bottom = 34 - inset;
        if (x < left || y < top || x >= right || y >= bottom) return false;
        const float dx[4] = {x - left, right - x, right - x, x - left}, dy[4] = {y - top, y - top, bottom - y, bottom - y};
        for (int i = 0; i < 4; i++) {
            const float a = rx[i] - inset, b = ry[i] - inset;
            if (a <= 0 || b <= 0 || dx[i] >= a || dy[i] >= b) continue;
            if ((a - dx[i]) * (a - dx[i]) / (a * a) + (b - dy[i]) * (b - dy[i]) / (b * b) > 1) return false;
        }
        return true;
    };
    for (int y = 0; y < 34; y++) {
        for (int x = 0; x < 60; x++) {
            int covered = 0;
            for (int s = 0; s < 16; s++) {
                const float px = x + (s % 4 + 0.5f) / 4, py = y + (s / 4 + 0.5f) / 4;
                covered += inside(px, py, 0) && !inside(px, py, 3);
            }
            ASSERT_NEAR(tile[(y * 60 + x) * 4 + 3], covered * 255 / 16.0, 16.5) << x << "," << y;
        }
    }
}

// A side of hardly any width does not make dashes without end
TEST(BorderRaster, DashesOfAThinSideEnd) {
    static int pieces;
    pieces = 0;
    installRecorder();
    ZepraBrowser::setLayoutCallbacks([](float, float, float, float, uint32_t) { pieces++; },
                                     [](float, float, float, float, uint32_t, float) {}, nullptr, nullptr, nullptr, nullptr);
    LayoutBox root;
    root.width = 800;
    root.height = 600;
    LayoutBox& box = addBox(root, LayoutType::Block);
    box.width = 500;
    box.height = 20;
    box.borderTop = 1e-6f;
    box.borderStyle = ZepraBrowser::BorderSpec::Dashed;
    ZepraBrowser::paintBox(root, 0, 0, 10000, 0);
    EXPECT_GT(pieces, 1);
    EXPECT_LE(pieces, 200);
    removeRecorder();
}

// The corners of a translucent dashed or dotted border are painted once
TEST(BorderRaster, TranslucentDashedCornersArePaintedOnce) {
    using ZepraBrowser::BorderSpec;
    static int atCorner[4];
    auto count = [](float x, float y, float w, float h, float, uint32_t, uint8_t) {
        const float cx[4] = {4, 76, 76, 4}, cy[4] = {4, 4, 56, 56};
        for (int i = 0; i < 4; i++) atCorner[i] += x < cx[i] && cx[i] < x + w && y < cy[i] && cy[i] < y + h;
    };
    for (const int style : {(int)BorderSpec::Dashed, (int)BorderSpec::Dotted}) {
        std::fill(atCorner, atCorner + 4, 0);
        installRecorder();
        ZepraBrowser::setLayoutCallbacks2(count, nullptr, nullptr, nullptr);
        ZepraBrowser::setRasterCallback([](const std::string&, float, float, int, int, const std::function<bool(std::vector<uint8_t>&)>&) {});
        LayoutBox root;
        root.width = 800;
        root.height = 600;
        LayoutBox& box = addBox(root, LayoutType::Block);
        box.width = 80;
        box.height = 60;
        box.borderTop = box.borderRight = box.borderBottom = box.borderLeft = 8;
        box.borderStyle = style;
        box.borderAlpha = 128;
        ZepraBrowser::paintBox(root, 0, 0, 10000, 0);
        for (int i = 0; i < 4; i++) EXPECT_EQ(atCorner[i], 1) << "style " << style << " corner " << i;
        ZepraBrowser::setRasterCallback(nullptr);
        ZepraBrowser::setLayoutCallbacks2(nullptr, nullptr, nullptr, nullptr);
        removeRecorder();
    }
}

// A rounded clip under a transform that only resizes keeps its four corners,
// as they are seen, and not all of the box
TEST(PaintLayers, RoundedClipOfAScaledBox) {
    static std::vector<std::array<float, 6>> saved;
    static int restored, regions;
    saved.clear();
    restored = regions = 0;
    installRecorder();
    ZepraBrowser::setRoundedClipCallbacks([](float, float, float, float, float) { return -1; }, [](int) { restored++; });
    ZepraBrowser::setUnevenRoundedClipCallback([](float x, float y, float w, float h, const float* radii) {
        saved.push_back({x, y, w, h, radii[0], radii[4]});
        return 0;
    });
    ZepraBrowser::setRegionCallbacks([](float, float, float, float, bool) { regions++; return -1; },
                                     [](int, float, const std::vector<uint8_t>*, int, int) {});
    LayoutBox root;
    root.width = 800;
    root.height = 600;
    LayoutBox& card = addBox(root, LayoutType::Block);
    card.x = card.y = 100;
    card.width = card.height = 100;
    card.borderRadius = 10;
    card.overflowHidden = true;
    Zepra::WebCore::DOMElement element("div");
    card.domElement = &element;
    card.overflowX = card.overflowY = ZepraBrowser::kOverflowHidden;
    card.transform = "scale(2, 1.5)";   // about its middle
    textBox(card, "in", 0, 0, 100, 20);
    ZepraBrowser::paintBox(root, 0, 0, 10000, 0);
    ASSERT_EQ(saved.size(), 1u);
    const float expected[6] = {50, 75, 200, 150, 20, 15};
    for (int i = 0; i < 6; i++) EXPECT_NEAR(saved[0][i], expected[i], 0.01) << i;
    EXPECT_EQ(restored, 1);
    EXPECT_EQ(regions, 0);
    ZepraBrowser::setRegionCallbacks(nullptr, nullptr);
    ZepraBrowser::setUnevenRoundedClipCallback(nullptr);
    ZepraBrowser::setRoundedClipCallbacks(nullptr, nullptr);
    removeRecorder();
}

// The declared radius outlives a paint of the box while it was small (an
// image without its picture has no height)
TEST(PaintLayers, RadiusComesBackWhenTheBoxGrows) {
    installRecorder();
    LayoutBox root;
    root.width = 800;
    root.height = 600;
    LayoutBox& box = addBox(root, LayoutType::Block);
    box.width = 100;
    box.height = 0;
    box.borderRadius = 12;
    for (float& r : box.cornerRadius) r = 12;
    ZepraBrowser::paintBox(root, 0, 0, 10000, 0);
    box.height = 50;
    ZepraBrowser::paintBox(root, 0, 0, 10000, 0);
    EXPECT_FLOAT_EQ(box.borderRadius, 12);
    removeRecorder();
}

// The text that stands for an image has a size once the image has failed,
// not while it may still come (as Chrome lays it out)
TEST(ReplacedLayout, AltTextTakesRoomAfterTheFailure) {
    LayoutBox image;
    image.isImage = true;
    image.placeholder = "hello there";
    float width = -1, height = -1;
    image.text = "[IMG: Loading...]";
    ZepraBrowser::imageSize(image, 800, width, height);
    EXPECT_FLOAT_EQ(width, 0);
    EXPECT_FLOAT_EQ(height, 0);
    image.text = "[IMG: Load Failed]";
    ZepraBrowser::imageSize(image, 800, width, height);
    EXPECT_GT(width, 0);
    EXPECT_GT(height, 0);
}

// aspect-ratio on an image (sizes as Chrome lays them out)
TEST(ReplacedLayout, AspectRatioOfAnImage) {
    LayoutBox block;
    block.type = LayoutType::Block;
    LayoutBox& wide = addImage(block, 20, 20);
    wide.cssWidth = LayoutLength::px(100);
    wide.aspectRatio = 2;
    LayoutBox& tall = addImage(block, 20, 20);
    tall.cssHeight = LayoutLength::px(30);
    tall.aspectRatio = 3;
    LayoutBox& waiting = addImage(block, 0, 0);   // no picture yet: its attributes' ratio
    waiting.text = "[IMG: Loading...]";
    waiting.cssWidth = LayoutLength::px(80);
    waiting.expectedRatio = 4;
    LayoutBox& unknown = addImage(block, 0, 0);
    unknown.text = "[IMG: Loading...]";
    unknown.cssWidth = LayoutLength::px(50);
    ZepraBrowser::layoutBlock(block, 800, 0);
    EXPECT_FLOAT_EQ(wide.height, 50);
    EXPECT_FLOAT_EQ(tall.width, 90);
    EXPECT_FLOAT_EQ(waiting.height, 20);
    EXPECT_FLOAT_EQ(unknown.height, 0);
}
