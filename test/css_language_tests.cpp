// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * css_language_tests.cpp - The CSS language as pages write it: selectors
 * (Selectors 4), nesting, @supports, @scope, comments and strings, the
 * CSS-wide keywords and invalid declarations.
 */

#include <gtest/gtest.h>

#include "browser/dom.hpp"
#include "browser/clip_path.h"
#include "css/css_engine.hpp"
#include "css/css_value_text.hpp"
#include "css/css_supports.hpp"
#include "css/selector_parser.hpp"
#include "css/ua_stylesheet.h"
#include "html/html_parser.hpp"

#include <algorithm>
#include <cmath>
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
    // The end of the text closes what is open (CSS Syntax 3 §5.4.8)
    EXPECT_TRUE(valid("p[x"));
    EXPECT_TRUE(valid("a:not(.b"));
    // Extensions of script libraries are none of CSS
    EXPECT_FALSE(valid("p:eq(0)"));
    EXPECT_FALSE(valid("p:first"));
    // @supports selector() takes no unknown selector, in :is() either
    EXPECT_FALSE(selectorSupported(":is(*, :nope)"));
    EXPECT_TRUE(selectorSupported(":is(*, p)"));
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

// CSS Cascade 5 §3.2: `all` sets each property by itself
TEST(Values, AllUnsetInheritsWhatInherits) {
    StyledDoc d("<div id=p><b id=u>x</b><b id=i>x</b><b id=v>x</b></div>",
                "#p { font: 14px/30px Georgia; color: rgb(255, 0, 0); padding-left: 7px }"
                "b { padding-left: 5px; font-weight: 700 }"
                "#u { all: unset; padding-right: 3px } #i { all: initial } #v { all: var(--none) }");
    for (const char* id : {"u", "v"}) {
        EXPECT_FLOAT_EQ(d.style(id)->fontSize, 14) << id;
        EXPECT_EQ(d.style(id)->fontFamily, "Georgia") << id;
        EXPECT_EQ(static_cast<int>(d.style(id)->fontWeight), 400) << id;
        EXPECT_EQ(d.red(id), 255) << id;
        EXPECT_FLOAT_EQ(d.style(id)->paddingLeft.value, 0) << id;
    }
    EXPECT_FLOAT_EQ(d.style("u")->paddingRight.value, 3);
    EXPECT_FLOAT_EQ(d.style("i")->fontSize, 16);
    EXPECT_EQ(d.red("i"), 0);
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

// The values a script reads back from element.style, as Chrome gives them
TEST(ValueText, ReadsBackCanonical) {
    const char* const cases[][3] = {
        {"color", "#ff0000", "rgb(255, 0, 0)"},
        {"color", "RED", "red"},
        {"color", "rgb(255 0 0 / 50%)", "rgba(255, 0, 0, 0.5)"},
        {"color", "hsla(120,100%,50%,.3)", "rgba(0, 255, 0, 0.3)"},
        {"color", "light-dark(red,#fff)", "light-dark(red, rgb(255, 255, 255))"},
        {"width", "0", "0px"},
        {"width", "10PX", "10px"},
        {"width", ".5em", "0.5em"},
        {"width", "33.333333%", "33.3333%"},
        {"height", "1234567.5px", "1234567.5px"},
        {"z-index", "2147483647", "2147483647"},
        {"transform", "translateY(-1048576px)", "translateY(-1048576px)"},
        {"width", "calc(1px + 2px)", "calc(3px)"},
        {"width", "calc(100% - (2 * 10px))", "calc(100% - 20px)"},
        {"width", "calc(var(--x)*2)", "calc(var(--x)*2)"},
        {"width", "MAX-CONTENT", "max-content"},
        {"transform", "translate(0,0)", "translate(0px, 0px)"},
        {"transform", "translate3d(0,0,0)", "translate3d(0px, 0px, 0px)"},
        {"transform", "rotate(0)", "rotate(0deg)"},
        {"transform", "perspective(400px)rotateY(10deg)", "perspective(400px) rotateY(10deg)"},
        {"transform", "matrix(1,0,0,1,10,20)", "matrix(1, 0, 0, 1, 10, 20)"},
        {"opacity", "50%", "0.5"},
        {"box-shadow", "0 0 4px #000", "rgb(0, 0, 0) 0px 0px 4px"},
        {"filter", "blur(5px) brightness(.5)", "blur(5px) brightness(0.5)"},
        {"will-change", "transform,opacity", "transform, opacity"},
        {"transition-property", "--myTone,OPACITY", "--myTone, opacity"},
        {"background-image", "url(a\\ b.png)", "url(a\\ b.png)"},
        {"text-wrap", "balance", "balance"},
        {"margin", "1px 2px 3px 2px", "1px 2px 3px"},
        {"margin", "var(--m)", "var(--m)"},
        {"padding", "1em 0", "1em 0px"},
        {"inset", "0 auto auto 0", "0px auto auto 0px"},
        {"border", "1px solid", "1px solid"},
        {"border-radius", "10px / 5px", "10px / 5px"},
        {"background", "linear-gradient(to right,#f00,blue 50%)", "linear-gradient(to right, rgb(255, 0, 0), blue 50%)"},
        {"transition", "all 0.3s", "0.3s"},
        {"transition", "opacity .3s,transform 1s linear", "opacity 0.3s, transform 1s linear"},
        {"transition", "all, opacity 0.4s", "all, opacity 0.4s"},
        {"font", "12px Arial", "12px Arial"},
        {"flex", "1", "1 1 0%"},
        {"flex", "auto", "1 1 auto"},
        {"gap", "0", "0px"},
        {"overflow", "hidden auto", "hidden auto"},
        {"text-decoration", "underline solid red", "underline red"},
    };
    for (const auto& [property, input, expected] : cases) {
        InlineStyleBlock block;
        EXPECT_TRUE(block.set(property, input, false)) << property << ": " << input;
        EXPECT_EQ(block.value(property), expected) << property << ": " << input;
        EXPECT_EQ(block.text(), std::string(property) + ": " + expected + ";") << input;
    }
}

TEST(ValueText, InvalidValuesChangeNothing) {
    InlineStyleBlock block("width: 1px");
    for (const char* bad : {"10", "-5px", "5foo", "red", "10px 20px"}) EXPECT_FALSE(block.set("width", bad, false)) << bad;
    EXPECT_FALSE(block.set("opacity", "abc", false));
    EXPECT_FALSE(block.set("z-index", "1.5", false));
    EXPECT_FALSE(block.set("padding", "-1px", false));
    EXPECT_EQ(block.text(), "width: 1px;");
}

TEST(ValueText, UnknownPropertiesAreNotDeclared) {
    InlineStyleBlock block("foo: 1; width: 1px");
    EXPECT_FALSE(block.set("foo", "1", false));
    EXPECT_EQ(block.text(), "width: 1px;");
}

// "width: 100" is a length in a document in quirks mode only
TEST(ValueText, NumbersAsLengthsInQuirksMode) {
    InlineStyleBlock quirky("width: 100; margin: 10 5", true);
    EXPECT_EQ(quirky.text(), "width: 100px; margin: 10px 5px;");
    EXPECT_TRUE(quirky.set("height", "20", false));
    EXPECT_EQ(quirky.value("height"), "20px");
    EXPECT_FALSE(quirky.set("height", "red", false));
    EXPECT_EQ(InlineStyleBlock("width: 100; color: red").text(), "color: red;");
}

// Brackets a page nests without end are invalid, not a stack overflow or
// hours of work
TEST(Values, DeepNestingIsInvalid) {
    auto nested = [](const std::string& open, int times, const std::string& inside) {
        std::string s;
        for (int i = 0; i < times; i++) s += open;
        return s + inside + std::string(static_cast<size_t>(times), ')');
    };
    CSSColor color;
    EXPECT_FALSE(CSSColor::tryParse(nested("rgb(from ", 40, "nonsense"), color));
    EXPECT_FALSE(CSSColor::tryParse(nested("light-dark(red, ", 20000, "red"), color));
    EXPECT_TRUE(CSSColor::tryParse("rgb(from rgb(from red r g b) r g b)", color));
    EXPECT_EQ(color.r, 255);
    ComplexSelectorList list;
    EXPECT_FALSE(parseSelectorList(nested(":not(", 20000, "a"), list));
    EXPECT_TRUE(parseSelectorList(nested(":not(", 5, "a"), list));
    EXPECT_FALSE(cssSupportsCondition(nested("(", 100000, "color: red")));
    ZepraBrowser::ClipShape shape;
    EXPECT_FALSE(ZepraBrowser::parseClipPath("inset(" + nested("(", 100000, "1px") + ")", 10, 10, 16, shape));
}

TEST(ValueText, ShorthandsAndTheirLonghands) {
    InlineStyleBlock block("color: red; margin: 1px 2px");
    EXPECT_EQ(block.length(), 5u);
    EXPECT_EQ(block.value("margin-left"), "2px");
    EXPECT_TRUE(block.set("margin-top", "3px", false));
    EXPECT_EQ(block.value("margin"), "3px 2px 1px");
    EXPECT_EQ(block.remove("margin-top"), "3px");
    EXPECT_EQ(block.value("margin"), "");
    EXPECT_EQ(block.text(), "color: red; margin-right: 2px; margin-bottom: 1px; margin-left: 2px;");
    block.remove("margin");
    EXPECT_EQ(block.text(), "color: red;");
    EXPECT_TRUE(block.set("color", "blue", true));
    EXPECT_EQ(block.priority("color"), "important");
    EXPECT_EQ(block.text(), "color: blue !important;");
    // Custom properties keep their text and their case
    EXPECT_TRUE(block.set("--Tone", " #F00 ", false));
    EXPECT_EQ(block.value("--Tone"), "#F00");
    EXPECT_FALSE(isKnownCssProperty("foo"));
    EXPECT_TRUE(isKnownCssProperty("scroll-behavior"));
}

TEST(ValueText, MathThatIsDone) {
    EXPECT_EQ(cssComputedMath("transition-duration", "calc(150ms * 2)"), "0.3s");
    EXPECT_EQ(cssComputedMath("rotate", "calc(45deg * 2)"), "90deg");
    EXPECT_EQ(cssComputedMath("scale", "105%"), "1.05");
    EXPECT_EQ(cssComputedMath("scale", "calc(100% * 1.05)"), "1.05");
    EXPECT_EQ(cssComputedMath("transition-duration", "0.3s"), "0.3s");
}

TEST(Units, LineHeightAndPhysicalOnes) {
    StyledDoc d("<!doctype html><div id=a></div><div id=b></div><div id=c></div><div id=d></div>",
                "html { font-size: 10px; line-height: 2 }"
                "#a { width: 40q; height: 1lh; line-height: 30px }"
                "#b { width: 2rlh; height: clamp(none, 50px, 30px) }"
                "#c { width: 5px; width: calc(1px +2px); height: clamp(10px, 5px, none) }"
                "#d { width: 5px; width: 7furlong; height: 5px; height: 7 }");
    EXPECT_NEAR(d.style("a")->width.value, 37.795f, 0.01f);
    EXPECT_FLOAT_EQ(d.style("a")->height.value, 30);   // of the element's own line-height, declared after
    EXPECT_FLOAT_EQ(d.style("b")->width.value, 40);
    EXPECT_FLOAT_EQ(d.style("b")->height.value, 30);
    EXPECT_FLOAT_EQ(d.style("c")->width.value, 5);
    EXPECT_FLOAT_EQ(d.style("c")->height.value, 10);
    EXPECT_FLOAT_EQ(d.style("d")->width.value, 5);
}

TEST(Values, KeywordsInAnyCase) {
    StyledDoc d("<div id=a></div>", "#a { display: FLEX; position: Sticky; animation-name: FadeIn }");
    EXPECT_EQ(d.style("a")->display, DisplayValue::Flex);
    EXPECT_EQ(d.style("a")->position, PositionValue::Sticky);
    EXPECT_EQ(d.style("a")->animationName, "FadeIn");
}

TEST(ClipPath, BasicShapes) {
    using namespace ZepraBrowser;
    ClipShape s;
    ASSERT_TRUE(parseClipPath("inset(10px 20% 0 5px)", 100, 50, 16, s));
    EXPECT_TRUE(s.rectangle);
    EXPECT_FLOAT_EQ(s.x0, 5);
    EXPECT_FLOAT_EQ(s.y0, 10);
    EXPECT_FLOAT_EQ(s.x1, 80);
    EXPECT_FLOAT_EQ(s.y1, 50);
    ASSERT_TRUE(parseClipPath("inset(50%)", 100, 50, 16, s));
    EXPECT_FLOAT_EQ(s.x1 - s.x0, 0);
    EXPECT_FLOAT_EQ(s.y1 - s.y0, 0);
    ASSERT_TRUE(parseClipPath("inset(0 round 8px)", 100, 50, 16, s));
    EXPECT_FALSE(s.rectangle);
    ASSERT_TRUE(parseClipPath("circle(20px at right 30px top 25px)", 100, 50, 16, s));
    EXPECT_NEAR(s.x0, 50, 0.1f);
    EXPECT_NEAR(s.x1, 90, 0.1f);
    EXPECT_NEAR(s.y0, 5, 0.1f);
    ASSERT_TRUE(parseClipPath("ellipse(closest-side farthest-side at center center)", 100, 50, 16, s));
    EXPECT_NEAR(s.x1 - s.x0, 100, 0.2f);
    // The lower left half of the box
    ASSERT_TRUE(parseClipPath("polygon(0 0, 100% 100%, 0 100%)", 100, 100, 16, s));
    const auto cover = clipShapeCoverage(s, 10, 10);
    ASSERT_EQ(cover.size(), 100u);
    EXPECT_EQ(cover[9 * 10 + 0], 255);
    EXPECT_EQ(cover[0 * 10 + 9], 0);
    EXPECT_NEAR(cover[5 * 10 + 5], 128, 4);
    for (const char* bad : {"none", "url(#a)", "polygon()", "polygon(0 0, 1px)", "circle(-1px)", "inset()", "inset(0 round)"})
        EXPECT_FALSE(parseClipPath(bad, 100, 100, 16, s)) << bad;
}

// Lengths as large as a float holds: the shape stays finite, so its scan
// lines sort and its cells can be counted
TEST(ClipPath, HugeLengthsStayFinite) {
    using namespace ZepraBrowser;
    ClipShape s;
    ASSERT_TRUE(parseClipPath("polygon(-3e38px -3e38px, 3e38px -3e38px, 3e38px 3e38px, -3e38px 3e38px)", 100, 100, 16, s));
    for (float v : {s.x0, s.y0, s.x1, s.y1}) EXPECT_LE(std::fabs(v), 1e7f);
    for (uint8_t cell : clipShapeCoverage(s, 8, 8)) EXPECT_EQ(cell, 255);
    ASSERT_TRUE(parseClipPath("circle(3e38px at 0 0)", 100, 100, 16, s));
    EXPECT_TRUE(clipShapeContains(s, 50, 50));
    EXPECT_FALSE(parseClipPath("circle(50%)", INFINITY, 100, 16, s));
}

TEST(ClipPath, WhatIsInside) {
    using namespace ZepraBrowser;
    ClipShape s;
    ASSERT_TRUE(parseClipPath("circle(10px)", 100, 100, 16, s));
    EXPECT_TRUE(clipShapeContains(s, 50, 50));
    EXPECT_FALSE(clipShapeContains(s, 42, 42));   // in its bounds, outside the round edge
    ASSERT_TRUE(parseClipPath("circle(0)", 100, 100, 16, s));
    EXPECT_FALSE(clipShapeContains(s, 50, 50));
    ASSERT_TRUE(parseClipPath("inset(0 50% 0 0)", 100, 100, 16, s));
    EXPECT_TRUE(clipShapeContains(s, 49, 50));
    EXPECT_FALSE(clipShapeContains(s, 51, 50));
}

TEST(ClipPath, PathsAndTheirFillRule) {
    using namespace ZepraBrowser;
    ClipShape s;
    ASSERT_TRUE(parseClipPath("path('M50 0L100 100H0Z')", 100, 100, 16, s));
    EXPECT_TRUE(clipShapeContains(s, 50, 60));
    EXPECT_FALSE(clipShapeContains(s, 10, 10));
    // A frame: two outlines the same way round
    const std::string frame = "'M0 0H100V100H0Z M25 25H75V75H25Z')";
    ASSERT_TRUE(parseClipPath("path(evenodd, " + frame, 100, 100, 16, s));
    EXPECT_EQ(s.starts.size(), 1u);
    EXPECT_TRUE(clipShapeContains(s, 10, 50));
    EXPECT_FALSE(clipShapeContains(s, 50, 50));
    const auto cover = clipShapeCoverage(s, 20, 20);
    ASSERT_EQ(cover.size(), 400u);
    EXPECT_EQ(cover[10 * 20 + 1], 255);
    EXPECT_EQ(cover[10 * 20 + 10], 0);
    ASSERT_TRUE(parseClipPath("path(" + frame, 100, 100, 16, s));
    EXPECT_TRUE(clipShapeContains(s, 50, 50));
}

TEST(ClipPath, ArgumentsMatchForInterpolation) {
    std::string a = "inset(0)", b = "inset(0 100% 0 0 round 8px)";
    ASSERT_TRUE(ZepraBrowser::matchClipPaths(a, b));
    EXPECT_EQ(std::count(a.begin(), a.end(), ' '), std::count(b.begin(), b.end(), ' ')) << a << " / " << b;
    ZepraBrowser::ClipShape s;
    ASSERT_TRUE(ZepraBrowser::parseClipPath(b, 100, 50, 16, s)) << b;
    ASSERT_TRUE(ZepraBrowser::parseClipPath(a, 100, 50, 16, s)) << a;
    EXPECT_FLOAT_EQ(s.x1 - s.x0, 100);
    a = "circle(0%)";
    b = "inset(0)";
    EXPECT_FALSE(ZepraBrowser::matchClipPaths(a, b));
    EXPECT_EQ(a, "circle(0%)");
}
