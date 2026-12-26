// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * css_language_tests.cpp - The CSS language as pages write it: selectors
 * (Selectors 4), nesting, @supports, @scope, comments and strings, the
 * CSS-wide keywords and invalid declarations.
 */

#include <gtest/gtest.h>

#include "browser/dom.hpp"
#include "css/css_engine.hpp"
#include "css/css_supports.hpp"
#include "css/selector_parser.hpp"
#include "css/ua_stylesheet.h"
#include "html/html_parser.hpp"

#include <memory>
#include <string>

int g_width = 1280;
int g_height = 800;

using namespace Zepra::WebCore;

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
        if (!authorCss.empty()) css->addStyleSheet(authorCss, StyleOrigin::Author);
    }
    const CSSComputedStyle* style(const std::string& id) { return css->getComputedStyle(doc->getElementById(id)); }
    DOMElement* el(const std::string& id) { return doc->getElementById(id); }
    uint8_t red(const std::string& id) { return style(id)->color.r; }
};

const char* kRed = "color: rgb(255, 0, 0)";

bool valid(const std::string& selector) {
    ComplexSelectorList list;
    return parseSelectorList(selector, list);
}

Selector::Specificity spec(const std::string& selector) {
    ComplexSelectorList list;
    parseSelectorList(selector, list);
    return list.empty() ? Selector::Specificity{} : list[0].specificity;
}

}  // namespace

// =============================================================================
// Parsing
// =============================================================================

TEST(SelectorParser, ValidityFollowsSelectors4) {
    EXPECT_TRUE(valid("div > p + a ~ span"));
    EXPECT_TRUE(valid("a:not(.b, .c > d)"));
    EXPECT_TRUE(valid(".a:is(.b, :unknown-thing)"));   // :is() is forgiving
    EXPECT_TRUE(valid("::-webkit-scrollbar-thumb:hover"));
    EXPECT_TRUE(valid("svg|rect, *|*, |a"));
    EXPECT_TRUE(valid("[data-k=\"v\" i]"));
    EXPECT_TRUE(valid(".md\\:flex, .w-1\\/2, .\\32xl\\:p-4"));
    EXPECT_TRUE(valid("li:nth-child(2n + 1 of .x)"));
    EXPECT_TRUE(valid(":has(> img)"));
    EXPECT_FALSE(valid(":-moz-focusring"));
    EXPECT_FALSE(valid("a, :unknown"));         // one bad selector drops the list
    EXPECT_FALSE(valid("a:not(:unknown)"));
    EXPECT_FALSE(valid("::before .x"));         // nothing after a pseudo-element
    EXPECT_FALSE(valid("a >> b"));
    EXPECT_FALSE(valid("[data-x=1]"));
    EXPECT_FALSE(valid(""));
    EXPECT_FALSE(valid("a,"));
}

TEST(SelectorParser, Specificity) {
    EXPECT_EQ(spec("div"), (Selector::Specificity{0, 0, 1}));
    EXPECT_EQ(spec("#a .b c"), (Selector::Specificity{1, 1, 1}));
    EXPECT_EQ(spec(":is(#a, .b) p"), (Selector::Specificity{1, 0, 1}));
    EXPECT_EQ(spec(":where(#a) p"), (Selector::Specificity{0, 0, 1}));
    EXPECT_EQ(spec(":not(.a, #b)"), (Selector::Specificity{1, 0, 0}));
    EXPECT_EQ(spec("li:nth-child(odd of .x)"), (Selector::Specificity{0, 2, 1}));
    EXPECT_EQ(spec("p::before"), (Selector::Specificity{0, 0, 2}));
    EXPECT_EQ(spec("*"), (Selector::Specificity{0, 0, 0}));
}

TEST(SelectorParser, EscapesResolve) {
    ComplexSelectorList list;
    ASSERT_TRUE(parseSelectorList(".md\\:flex.\\31 0\\%", list));
    ASSERT_EQ(list[0].compounds[0].classes.size(), 2u);
    EXPECT_EQ(list[0].compounds[0].classes[0], "md:flex");
    EXPECT_EQ(list[0].compounds[0].classes[1], "10%");
}

TEST(SelectorParser, NestedSelectorsResolve) {
    EXPECT_EQ(resolveNestedSelector("&:hover", ".a"), ".a:hover");
    EXPECT_EQ(resolveNestedSelector(".b", ".a"), ".a .b");
    EXPECT_EQ(resolveNestedSelector("> .b", ".a, .c"), ".a > .b, .c > .b");
    EXPECT_EQ(resolveNestedSelector(".b &", ".a"), ".b .a");
    EXPECT_EQ(resolveNestedSelector("&.b", "#x, .y"), ":is(#x, .y).b");  // different specificities
}

// =============================================================================
// Matching
// =============================================================================

TEST(SelectorMatching, CombinatorsBacktrack) {
    // The nearest .a has no section parent; the one further up does
    StyledDoc d("<section><div class=a><div class=a><p id=t>x</p></div></div></section>",
                std::string("section > .a #t { ") + kRed + "}");
    EXPECT_EQ(d.red("t"), 255);
}

TEST(SelectorMatching, AttributesWithSpacesAndCase) {
    StyledDoc d("<p id=a data-k='Hello World'>x</p><p id=b data-k='hello world'>y</p><p id=c lang='EN-us'>z</p>",
                std::string("[data-k='hello world' i] { ") + kRed + "} [lang|=en] { background: red }");
    EXPECT_EQ(d.red("a"), 255);
    EXPECT_EQ(d.red("b"), 255);
    EXPECT_EQ(d.style("c")->backgroundColor.r, 255);
}

TEST(SelectorMatching, NotIsAndNthOf) {
    StyledDoc d("<ul><li id=a class=x>1</li><li id=b>2</li><li id=c class=x>3</li><li id=d class=x>4</li></ul>",
                std::string("li:not(.x, :first-child) { color: blue } li:nth-child(2 of .x) { ") + kRed + "}");
    EXPECT_EQ(d.style("b")->color.b, 255);
    EXPECT_NE(d.red("a"), 255);
    EXPECT_EQ(d.red("c"), 255);   // the second .x
    EXPECT_NE(d.red("d"), 255);
}

TEST(SelectorMatching, HasLooksDownAndAcross) {
    StyledDoc d("<div id=a class=card><img></div><div id=b class=card><p>x</p></div>"
                "<h2 id=h>t</h2><p>after</p><h2 id=h2>t</h2>",
                std::string(".card:has(> img) { ") + kRed + "} h2:has(+ p) { background: red }");
    EXPECT_EQ(d.red("a"), 255);
    EXPECT_NE(d.red("b"), 255);
    EXPECT_EQ(d.style("h")->backgroundColor.r, 255);
    EXPECT_EQ(d.style("h2")->backgroundColor.a, 0);
}

TEST(SelectorMatching, FormStates) {
    StyledDoc d("<form><input id=r required><input id=o value=x><input id=e type=email value=nope>"
                "<input id=n type=number min=1 max=5 value=9><fieldset disabled><input id=f></fieldset></form>",
                "input:invalid { color: rgb(255,0,0) } input:optional { background: blue }"
                "input:out-of-range { outline-color: lime } input:disabled { border-color: red }");
    EXPECT_EQ(d.red("r"), 255);
    EXPECT_NE(d.red("o"), 255);
    EXPECT_EQ(d.style("o")->backgroundColor.b, 255);
    EXPECT_EQ(d.red("e"), 255);
    EXPECT_EQ(d.red("n"), 255);
    EXPECT_EQ(d.style("f")->borderTopColor.r, 255);
}

TEST(SelectorMatching, StatesThatNeverHoldHereDoNotMatch) {
    StyledDoc d("<a id=a href=/x>l</a><input id=i>",
                "a:visited, input:autofill, :fullscreen, :modal { color: rgb(255,0,0) }");
    EXPECT_NE(d.red("a"), 255);
    EXPECT_NE(d.red("i"), 255);
}

TEST(SelectorMatching, EmptyIgnoresComments) {
    StyledDoc d("<div id=a><!-- c --></div><div id=b> </div>", std::string(":empty { ") + kRed + "}");
    EXPECT_EQ(d.red("a"), 255);
    EXPECT_NE(d.red("b"), 255);
}

TEST(SelectorMatching, LangAndDir) {
    StyledDoc d("<div lang=hi-IN><p id=a>x</p></div><div dir=rtl><p id=b>y</p></div>",
                std::string(":lang(hi) { ") + kRed + "} p:dir(rtl) { background: red }");
    EXPECT_EQ(d.red("a"), 255);
    EXPECT_EQ(d.style("b")->backgroundColor.r, 255);
}

TEST(SelectorMatching, QuerySelectorScope) {
    StyledDoc d("<div id=o><div id=i><p id=p>x</p></div></div>");
    auto found = selectDescendants(d.el("i"), ":scope > p", false);
    ASSERT_EQ(found.size(), 1u);
    EXPECT_EQ(found[0], d.el("p"));
    EXPECT_TRUE(selectDescendants(d.el("o"), ":scope > p", false).empty());
}

// =============================================================================
// Stylesheets
// =============================================================================

TEST(StyleSheets, Nesting) {
    StyledDoc d("<div class=card id=c><h2 id=h>t</h2><a id=a class=on>l</a></div><div class=x id=x></div>",
                ".card { color: blue;"
                "  h2 { color: rgb(255, 0, 0) }"
                "  & > a { &.on { background: red } }"
                "  @media (min-width: 1px) { & { outline-style: solid } }"
                "  border-style: dashed; }"
                ".x { .card & { color: red } }");
    EXPECT_EQ(d.style("c")->color.b, 255);
    EXPECT_EQ(d.red("h"), 255);
    EXPECT_EQ(d.style("a")->backgroundColor.r, 255);
    EXPECT_EQ(d.style("c")->outlineStyle, "solid");
    EXPECT_EQ(d.style("c")->borderTopStyle, BorderStyle::Dashed);  // after the nested rules
    EXPECT_NE(d.red("x"), 255);
}

TEST(StyleSheets, SupportsIsEvaluated) {
    StyledDoc d("<p id=a>x</p><p id=b>y</p><p id=c>z</p>",
                "@supports (display: grid) { #a { color: rgb(255,0,0) } }"
                "@supports (display: frobnicate) { #b { color: rgb(255,0,0) } }"
                "@supports not (frobnicate: 1) { #c { color: rgb(255,0,0) } }"
                "@supports selector(:has(a)) { #a { background: red } }");
    EXPECT_EQ(d.red("a"), 255);
    EXPECT_NE(d.red("b"), 255);
    EXPECT_EQ(d.red("c"), 255);
    EXPECT_EQ(d.style("a")->backgroundColor.r, 255);
    EXPECT_FALSE(cssSupportsDeclaration("color", "nonsense"));
    EXPECT_TRUE(cssSupportsDeclaration("color", "oklch(0.7 0.1 200)"));
    EXPECT_FALSE(cssSupportsDeclaration("-moz-appearance", "none"));
}

TEST(StyleSheets, Scope) {
    StyledDoc d("<div class=card><p id=a>x</p><div class=content><p id=b>y</p></div></div><p id=c>z</p>",
                "@scope (.card) to (.content) { p { color: rgb(255,0,0) } :scope { background: red } }");
    EXPECT_EQ(d.red("a"), 255);
    EXPECT_NE(d.red("b"), 255);
    EXPECT_NE(d.red("c"), 255);
}

TEST(StyleSheets, CommentsAndStrings) {
    StyledDoc d("<p id=a class=x>x</p><p id=b>y</p>",
                "/* a { } */ .x/**/{ color: /* blue */ rgb(255,0,0); content: \"a;b}\"; }"
                "#b { font-family: 'x}y'; color: rgb(255, 0, 0) !IMPORTANT; } #b { color: blue }");
    EXPECT_EQ(d.red("a"), 255);
    EXPECT_EQ(d.style("a")->content, "\"a;b}\"");
    EXPECT_EQ(d.red("b"), 255);
}

TEST(StyleSheets, InvalidSelectorDropsTheRule) {
    StyledDoc d("<button id=b>x</button>", "button:-moz-focusring, button { color: rgb(255,0,0) }");
    EXPECT_NE(d.red("b"), 255);
}

// =============================================================================
// Values
// =============================================================================

TEST(Values, CssWideKeywordsCoverEveryProperty) {
    StyledDoc d("<div id=p style='padding-left: 7px; display: flex; border-top: 2px solid red'>"
                "<div id=c style='padding-left: inherit; border-top: inherit; display: inherit'></div>"
                "<div id=u style='padding-left: unset; color: unset'></div></div>"
                "<span id=i style='display: block; display: initial'></span>",
                "#p { color: rgb(255, 0, 0) }");
    EXPECT_FLOAT_EQ(d.style("c")->paddingLeft.value, 7);
    EXPECT_EQ(d.style("c")->display, DisplayValue::Flex);
    EXPECT_FLOAT_EQ(d.style("c")->borderTopWidth, 2);
    EXPECT_EQ(d.style("c")->borderTopColor.r, 255);
    EXPECT_FLOAT_EQ(d.style("u")->paddingLeft.value, 0);  // not inherited
    EXPECT_EQ(d.red("u"), 255);                            // inherited
    EXPECT_EQ(d.style("i")->display, DisplayValue::Inline);
}

TEST(Values, InvalidDeclarationsAreDropped) {
    StyledDoc d("<div id=a></div>",
                "#a { width: 50px; width: 10 px; color: rgb(255,0,0); color: notacolor;"
                "     background-color: blue; background-color: #12; }");
    EXPECT_FLOAT_EQ(d.style("a")->width.value, 50);
    EXPECT_EQ(d.red("a"), 255);
    EXPECT_EQ(d.style("a")->backgroundColor.b, 255);
}

TEST(Values, BorderShorthandsAndMediumWidth) {
    StyledDoc d("<div id=a></div><div id=b></div><div id=c></div>",
                "#a { border-width: 1px 2px; border-style: solid; border-color: red rgb(0, 0, 255) }"
                "#b { border-style: solid }"
                "#c { color: rgb(0,128,0); border: 1px solid; background-color: currentcolor }");
    EXPECT_FLOAT_EQ(d.style("a")->borderTopWidth, 1);
    EXPECT_FLOAT_EQ(d.style("a")->borderRightWidth, 2);
    EXPECT_FLOAT_EQ(d.style("a")->borderLeftWidth, 2);
    EXPECT_EQ(d.style("a")->borderTopColor.r, 255);
    EXPECT_EQ(d.style("a")->borderRightColor.b, 255);
    EXPECT_EQ(d.style("a")->borderLeftColor.b, 255);
    EXPECT_FLOAT_EQ(d.style("b")->borderTopWidth, 3);   // medium
    EXPECT_EQ(d.style("c")->borderTopColor.g, 128);
    EXPECT_EQ(d.style("c")->backgroundColor.g, 128);
}

// =============================================================================
// Grid shorthands (CSS Grid 1 §7.4, §7.8)
// =============================================================================

TEST(GridShorthands, TemplateWithAreasInEitherQuotes) {
    for (const char q : {'"', '\''}) {
        std::string css = "#a { grid-template: 'h h' 30px [mid] 's m' [low] 'f f' minmax(20px, 1fr) [end] / 80px 1fr }";
        for (char& c : css) if (c == '\'') c = q;
        StyledDoc d("<div id=a></div>", css);
        const CSSComputedStyle* s = d.style("a");
        std::string areas = "'h h' 's m' 'f f'";
        for (char& c : areas) if (c == '\'') c = q;
        EXPECT_EQ(s->gridTemplateAreas, areas);
        EXPECT_EQ(s->gridTemplateRows, "30px [mid] auto [low] minmax(20px, 1fr) [end]");
        EXPECT_EQ(s->gridTemplateColumns, "80px 1fr");
    }
}

TEST(GridShorthands, GridAutoFlowOnEitherSide) {
    StyledDoc d("<div id=a></div><div id=b></div><div id=c></div>",
                "#a { grid: auto-flow dense 40px / 1fr 2fr } #b { grid: 100px / auto-flow 50px }"
                "#c { grid-auto-flow: column; grid-template-areas: 'x'; grid: 10px / 20px }");
    const CSSComputedStyle* a = d.style("a");
    EXPECT_FALSE(a->gridAutoFlowColumn);
    EXPECT_TRUE(a->gridAutoFlowDense);
    EXPECT_EQ(a->gridAutoRows, "40px");
    EXPECT_EQ(a->gridTemplateRows, "");
    EXPECT_EQ(a->gridTemplateColumns, "1fr 2fr");
    const CSSComputedStyle* b = d.style("b");
    EXPECT_TRUE(b->gridAutoFlowColumn);
    EXPECT_EQ(b->gridTemplateRows, "100px");
    EXPECT_EQ(b->gridAutoColumns, "50px");
    const CSSComputedStyle* c = d.style("c");  // the shorthand resets the rest
    EXPECT_FALSE(c->gridAutoFlowColumn);
    EXPECT_EQ(c->gridTemplateAreas, "");
    EXPECT_EQ(c->gridTemplateRows, "10px");
}

TEST(GridShorthands, RemInTrackListsFollowsTheRoot) {
    StyledDoc d("<!doctype html><html><body><div id=a></div></body></html>",
                "html { font-size: 10px } #a { grid-template-columns: [w1rem] 12rem minmax(1.5rem, 1fr) }");
    EXPECT_EQ(d.style("a")->gridTemplateColumns, "[w1rem] 120px minmax(15px, 1fr)");
}

TEST(TextProperties, IndentAndTabSizeInheritAsComputed) {
    StyledDoc d("<!doctype html><div id=a><p id=b></p></div><div id=c><p id=e></p></div>",
                "#a { font-size: 20px; text-indent: 2em; tab-size: 4 } #b { font-size: 10px }"
                "#c { text-indent: 10%; tab-size: 32px } #e { text-indent: 1em hanging; tab-size: -1 }");
    EXPECT_FLOAT_EQ(d.style("b")->textIndent.value, 40);
    EXPECT_FLOAT_EQ(d.style("b")->tabSize, 4);
    EXPECT_TRUE(d.style("e")->textIndent.isPercent());  // the invalid values change nothing
    EXPECT_FLOAT_EQ(d.style("e")->tabSize, -32);
}

TEST(LegacyBox, LineClampNeedsAVerticalBox) {
    const std::string clamp = "display: -webkit-box; -webkit-line-clamp: 3; ";
    StyledDoc d("<!doctype html><span id=a></span><div id=b></div><div id=c></div><div id=e></div>",
                "#a { " + clamp + "-webkit-box-orient: vertical } #b { " + clamp + "}"
                "#c { " + clamp + "-webkit-box-orient: vertical; display: block }"
                "#e { display: -webkit-box; -webkit-box-orient: vertical; display: no-such-display }");
    EXPECT_EQ(d.style("a")->display, DisplayValue::Block);
    EXPECT_TRUE(d.style("a")->flowRoot);
    EXPECT_EQ(d.style("a")->lineClamp, 3);
    EXPECT_EQ(d.style("b")->display, DisplayValue::Flex);
    EXPECT_EQ(d.style("b")->lineClamp, 0);
    EXPECT_EQ(d.style("c")->display, DisplayValue::Block);
    EXPECT_EQ(d.style("c")->lineClamp, 0);
    EXPECT_EQ(d.style("e")->display, DisplayValue::Flex);
    EXPECT_EQ(d.style("e")->flexDirection, FlexDirection::Column);
}

TEST(HtmlParsing, PreDropsItsFirstNewline) {
    StyledDoc d("<!doctype html><pre id=a>\n\nx\n</pre><pre id=b><b>\ny</b></pre>");
    EXPECT_EQ(d.doc->getElementById("a")->textContent(), "\nx\n");
    EXPECT_EQ(d.doc->getElementById("b")->textContent(), "\ny");
}

// =============================================================================
// Text decoration, shadows, lists, direction
// =============================================================================

TEST(TextProperties, TextDecorationShorthandAndLonghands) {
    StyledDoc d("<p id=a>x</p><p id=b>x</p><p id=c>x</p>",
                "#a { text-decoration: underline wavy red 2px } #b { text-decoration: line-through dotted;"
                " text-decoration-color: #0a0; text-underline-offset: 5px; text-decoration-thickness: 10% }"
                "#c { text-decoration: wavy underline; text-decoration: underline }");
    const auto* a = d.style("a");
    EXPECT_NE(a->textDecoration.find("underline"), std::string::npos);
    EXPECT_EQ(a->textDecorationStyle, TextDecorationStyle::Wavy);
    EXPECT_FALSE(a->textDecorationCurrentColor);
    EXPECT_EQ(a->textDecorationColor.r, 255);
    EXPECT_FLOAT_EQ(a->textDecorationThickness.value, 2);
    const auto* b = d.style("b");
    EXPECT_EQ(b->textDecorationStyle, TextDecorationStyle::Dotted);
    EXPECT_EQ(b->textDecorationColor.g, 0xAA);
    EXPECT_FLOAT_EQ(b->textUnderlineOffset.value, 5);
    EXPECT_EQ(b->textDecorationThickness.unit, CSSLength::Unit::Percent);
    // The shorthand resets what it leaves out
    EXPECT_EQ(d.style("c")->textDecorationStyle, TextDecorationStyle::Solid);
}

TEST(TextProperties, DecorationsAreNotInheritedButTheirOffsetIs) {
    StyledDoc d("<p id=a><b id=b>x</b></p>", "#a { text-decoration: underline wavy; text-underline-offset: 3px }");
    EXPECT_EQ(d.style("b")->textDecoration.find("underline"), std::string::npos);
    EXPECT_EQ(d.style("b")->textDecorationStyle, TextDecorationStyle::Solid);
    EXPECT_FLOAT_EQ(d.style("b")->textUnderlineOffset.value, 3);
}

TEST(TextProperties, TextShadow) {
    StyledDoc d("<p id=a><b id=b>x</b></p><p id=c>x</p><p id=e>x</p>",
                "p { font-size: 20px } #a { text-shadow: 1px 2px 3px red, 1em 0 blue }"
                "p { text-shadow: 1px 2px } #c { text-shadow: 1px 2px 3px 4px red } #e { text-shadow: 1px 2px -3px }");
    const std::string& a = d.style("a")->textShadow;
    EXPECT_NE(a.find("1px 2px 3px"), std::string::npos) << a;
    EXPECT_NE(a.find("20px 0px 0px"), std::string::npos) << a;
    EXPECT_EQ(d.style("b")->textShadow, a);
    // No spread, no negative blur
    EXPECT_NE(d.style("c")->textShadow.find("1px 2px 0px"), std::string::npos) << d.style("c")->textShadow;
    EXPECT_EQ(d.style("e")->textShadow, d.style("c")->textShadow);
}

TEST(TextProperties, FontVariantCaps) {
    StyledDoc d("<p id=a><b id=b>x</b></p><p id=c>x</p><p id=e>x</p>",
                "#a { font-variant: small-caps } #c { font-variant-caps: all-small-caps }"
                "#e { font-variant: small-caps; font: 12px serif }");
    EXPECT_EQ(d.style("a")->fontCaps, FontCaps::SmallCaps);
    EXPECT_EQ(d.style("b")->fontCaps, FontCaps::SmallCaps);
    EXPECT_EQ(d.style("c")->fontCaps, FontCaps::AllSmallCaps);
    EXPECT_EQ(d.style("e")->fontCaps, FontCaps::Normal);
}

TEST(Lists, StyleOfNestedAndTypedLists) {
    StyledDoc d("<ul><li id=a>x<ul><li id=b>y<ul><li id=c>z</ul></ul></ul><ol><li id=d>x</ol>"
                "<ol type=I><li id=e>x<li id=f type=a>y</ol><ul id=g class=m><li id=h>x</ul>",
                ".m { list-style: square inside url(\"b.png\") }");
    EXPECT_EQ(d.style("a")->listStyleType, "disc");
    EXPECT_EQ(d.style("b")->listStyleType, "circle");
    EXPECT_EQ(d.style("c")->listStyleType, "square");
    EXPECT_EQ(d.style("d")->listStyleType, "decimal");
    EXPECT_EQ(d.style("e")->listStyleType, "upper-roman");
    EXPECT_EQ(d.style("f")->listStyleType, "lower-alpha");
    EXPECT_EQ(d.style("h")->listStyleType, "square");
    EXPECT_TRUE(d.style("h")->listStyleInside);
    EXPECT_NE(d.style("h")->listStyleImage.find("b.png"), std::string::npos);
}

TEST(Lists, ShorthandNoneAndStrings) {
    StyledDoc d("<ul id=a><li>x</ul><ul id=b><li>x</ul><ul id=c><li>x</ul>",
                "#a { list-style: none } #b { list-style: \"- \" } #c { list-style: url(x.png) none }");
    EXPECT_EQ(d.style("a")->listStyleType, "none");
    EXPECT_EQ(d.style("a")->listStyleImage, "");
    EXPECT_EQ(d.style("b")->listStyleType, "\"- \"");
    EXPECT_EQ(d.style("c")->listStyleType, "none");
    EXPECT_NE(d.style("c")->listStyleImage, "");
}

TEST(Direction, LogicalPropertiesFollowIt) {
    StyledDoc d("<div id=a dir=rtl><ul id=u><li id=l>x</ul></div><div id=b>x</div>",
                "#b { margin-inline-start: 5px; padding-inline: 1px 2px; direction: rtl }");
    EXPECT_TRUE(d.style("a")->rtl);
    EXPECT_TRUE(d.style("a")->bidiIsolate);
    EXPECT_TRUE(d.style("l")->rtl);
    EXPECT_FALSE(d.style("l")->bidiIsolate);
    EXPECT_EQ(d.style("l")->textAlign, TextAlign::Start);
    EXPECT_FLOAT_EQ(d.style("u")->paddingRight.value, 40);
    EXPECT_FLOAT_EQ(d.style("u")->paddingLeft.value, 0);
    const auto* b = d.style("b");  // whatever the order of the declarations
    EXPECT_FLOAT_EQ(b->marginRight.value, 5);
    EXPECT_FLOAT_EQ(b->marginLeft.value, 0);
    EXPECT_FLOAT_EQ(b->paddingRight.value, 1);
    EXPECT_FLOAT_EQ(b->paddingLeft.value, 2);
}

TEST(Links, OnlyRealLinksAreUnderlined) {
    StyledDoc d("<a id=a href=x>x</a><a id=b>x</a>");
    EXPECT_NE(d.style("a")->textDecoration.find("underline"), std::string::npos);
    EXPECT_EQ(d.style("b")->textDecoration.find("underline"), std::string::npos);
}
