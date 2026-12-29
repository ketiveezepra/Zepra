// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file style_sharing_tests.cpp
 * @brief Memory of CSS style: elements with the same matched rules and the
 *        same inherited style hold one computed style object (and a change
 *        to one of them leaves the others alone), custom-property maps are
 *        shared when nothing changes, and a declaration block keeps its
 *        order and values in its compact form.
 */

#include <gtest/gtest.h>

#include "browser/dom.hpp"
#include "css/css_engine.hpp"
#include "css/css_style_declaration.hpp"
#include "css/custom_properties.hpp"
#include "css/ua_stylesheet.h"
#include "html/html_parser.hpp"

#include <memory>
#include <string>

// Viewport size the layout engine reads (zepra_browser.cpp defines these)
int g_width = 1280;
int g_height = 800;

using namespace Zepra::WebCore;

namespace {

class StyleSharingTest : public ::testing::Test {
protected:
    std::unique_ptr<DOMDocument> doc;
    std::unique_ptr<CSSEngine> css;

    void load(const std::string& sheet, const std::string& body) {
        HTMLParser parser;
        doc = parser.parse("<!DOCTYPE html><html><body>" + body + "</body></html>");
        ASSERT_NE(doc, nullptr);
        css = std::make_unique<CSSEngine>();
        css->initialize(doc.get());
        css->addStyleSheet(ZepraUAStylesheet::getStylesheet(), StyleOrigin::UserAgent);
        css->addStyleSheet(sheet, StyleOrigin::Author);
        css->computeStyles();
    }
    DOMElement* el(const std::string& id) { return doc->getElementById(id); }
    const CSSComputedStyle* style(const std::string& id) { return css->getComputedStyle(el(id)); }
    const CSSComputedStyle* pseudo(const std::string& id, const std::string& which) {
        return css->getPseudoElementStyle(el(id), which);
    }
};

const char* const kList =
    "<ul id='list'>"
    "<li id='a' class='row'><span id='a1' class='cell'>1</span></li>"
    "<li id='b' class='row'><span id='b1' class='cell'>2</span></li>"
    "<li id='c' class='row other'><span id='c1' class='cell'>3</span></li>"
    "</ul>";
const char* const kListSheet =
    ".row { color: rgb(0, 128, 0); padding-left: 4px; }"
    ".other { color: rgb(255, 0, 0); }"
    ".picked { color: rgb(0, 0, 255); }"
    ".cell { margin-left: 2em; }";

}  // namespace

// ---------------------------------------------------------------------------
// Element styles
// ---------------------------------------------------------------------------

TEST_F(StyleSharingTest, ElementsWithTheSameRulesAndParentShareOneStyle) {
    load(kListSheet, kList);
    ASSERT_NE(style("a"), nullptr);
    EXPECT_EQ(style("a"), style("b"));
    // What they share is inherited by their children, which share in turn
    EXPECT_EQ(style("a1"), style("b1"));
    EXPECT_EQ(style("a")->color.g, 128);
    EXPECT_FLOAT_EQ(style("a")->paddingLeft.value, 4.0f);

    // Another rule matches the third row: a style of its own, and so for its child
    EXPECT_NE(style("c"), style("a"));
    EXPECT_NE(style("c1"), style("a1"));
    EXPECT_EQ(style("c")->color.r, 255);
    EXPECT_EQ(style("c1")->color.r, 255);
    EXPECT_EQ(style("a1")->color.r, 0);

    EXPECT_LT(css->resolver().distinctStyleCount(), css->resolver().cachedStyleCount());
    EXPECT_GE(css->styleStats().stylesShared, 2u);
}

TEST_F(StyleSharingTest, ChangingOneElementLeavesTheOtherAlone) {
    load(kListSheet, kList);
    const CSSComputedStyle* shared = style("a");
    ASSERT_EQ(shared, style("b"));

    el("b")->setAttribute("class", "row picked");
    css->computeStyles();
    EXPECT_NE(style("b"), style("a"));
    EXPECT_EQ(style("b")->color.b, 255);
    EXPECT_EQ(style("b1")->color.b, 255);
    // The first row still has the object it had, with the values it had
    EXPECT_EQ(style("a"), shared);
    EXPECT_EQ(style("a")->color.g, 128);
    EXPECT_EQ(style("a")->color.b, 0);
    EXPECT_EQ(style("a1")->color.g, 128);

    // And back: the two share again
    el("b")->setAttribute("class", "row");
    css->computeStyles();
    EXPECT_EQ(style("b"), style("a"));
    EXPECT_EQ(style("b1"), style("a1"));
    EXPECT_EQ(style("b")->color.g, 128);
}

TEST_F(StyleSharingTest, AStyleAttributeOrHintIsTheElementsOwn) {
    load(".row { color: rgb(0, 128, 0); }",
         "<div id='a' class='row'>a</div>"
         "<div id='b' class='row' style='color: rgb(0, 0, 255)'>b</div>"
         "<div id='c' class='row' style='color: rgb(0, 0, 255)'>c</div>"
         "<div id='d' class='row' align='center'>d</div>"
         "<div id='e' class='row'>e</div>");
    EXPECT_EQ(style("a"), style("e"));
    EXPECT_NE(style("a"), style("b"));
    EXPECT_NE(style("b"), style("c"));  // same text, but each element's own
    EXPECT_NE(style("a"), style("d"));
    EXPECT_EQ(style("b")->color.b, 255);
    EXPECT_EQ(style("a")->color.g, 128);

    // An inline style set later takes the element out of the shared style
    el("e")->setAttribute("style", "color: rgb(255, 0, 0)");
    css->computeStyles();
    EXPECT_NE(style("e"), style("a"));
    EXPECT_EQ(style("e")->color.r, 255);
    EXPECT_EQ(style("a")->color.r, 0);
}

TEST_F(StyleSharingTest, DifferentInheritedStylesAreNotShared) {
    load(".red { color: rgb(255, 0, 0); } .green { color: rgb(0, 128, 0); } p { margin-left: 3px; }",
         "<div class='red'><p id='p1'>x</p><p id='p2'>x</p></div>"
         "<div class='green'><p id='p3'>x</p></div>");
    EXPECT_EQ(style("p1"), style("p2"));
    EXPECT_NE(style("p1"), style("p3"));
    EXPECT_EQ(style("p1")->color.r, 255);
    EXPECT_EQ(style("p3")->color.g, 128);
}

TEST_F(StyleSharingTest, StateSelectorsSeparateElements) {
    load("input { color: rgb(0, 128, 0); } input:disabled { color: rgb(255, 0, 0); }",
         "<form><input id='i1'><input id='i2'><input id='i3' disabled></form>");
    EXPECT_EQ(style("i1"), style("i2"));
    EXPECT_NE(style("i1"), style("i3"));
    EXPECT_EQ(style("i3")->color.r, 255);

    el("i2")->setAttribute("disabled", "");
    css->computeStyles();
    EXPECT_EQ(style("i2"), style("i3"));
    EXPECT_EQ(style("i1")->color.g, 128);
    EXPECT_EQ(style("i2")->color.r, 255);
}

TEST_F(StyleSharingTest, ANewSheetRestylesSharedElements) {
    load(kListSheet, kList);
    ASSERT_EQ(style("a"), style("b"));
    css->addStyleSheet("#b { color: rgb(0, 0, 255); } .row { padding-left: 9px; }", StyleOrigin::Author);
    css->computeStyles();
    EXPECT_NE(style("a"), style("b"));
    EXPECT_EQ(style("b")->color.b, 255);
    EXPECT_EQ(style("a")->color.g, 128);
    EXPECT_FLOAT_EQ(style("a")->paddingLeft.value, 9.0f);
    EXPECT_FLOAT_EQ(style("b")->paddingLeft.value, 9.0f);
}

TEST_F(StyleSharingTest, FontRelativeLengthsFollowTheSharedParent) {
    load(".big { font-size: 20px; } .small { font-size: 10px; } .cell { margin-left: 2em; }",
         "<div class='big'><span id='s1' class='cell'>x</span><span id='s2' class='cell'>x</span></div>"
         "<div class='small'><span id='s3' class='cell'>x</span></div>");
    EXPECT_EQ(style("s1"), style("s2"));
    EXPECT_FLOAT_EQ(style("s1")->marginLeft.value, 40.0f);
    EXPECT_FLOAT_EQ(style("s3")->marginLeft.value, 20.0f);
}

// ---------------------------------------------------------------------------
// Pseudo-element styles
// ---------------------------------------------------------------------------

TEST_F(StyleSharingTest, PseudoElementsWithoutContentShareOneStyle) {
    // The rule makes ::before/::after match every element, as Tailwind's
    // reset does, but generates no box
    load("*, ::before, ::after { box-sizing: border-box; } .row { color: rgb(0, 128, 0); }"
         ".other { color: rgb(255, 0, 0); }", kList);
    const CSSComputedStyle* before = pseudo("a", "before");
    ASSERT_NE(before, nullptr);
    EXPECT_EQ(before->content, "none");
    EXPECT_EQ(before->color.g, 128);  // inherited from the element
    EXPECT_EQ(before, pseudo("a", "after"));
    EXPECT_EQ(before, pseudo("b", "before"));
    EXPECT_NE(before, pseudo("c", "before"));
    EXPECT_EQ(pseudo("c", "before")->color.r, 255);
    // Asked again: the cached one
    EXPECT_EQ(before, pseudo("a", "before"));
}

TEST_F(StyleSharingTest, GeneratedContentIsSharedBetweenLikeElementsOnly) {
    load(".row::before { content: '>'; color: rgb(0, 0, 255); } .other::before { content: '*'; }"
         ".row::after { content: '<'; } .row { color: rgb(0, 128, 0); }", kList);
    const CSSComputedStyle* a = pseudo("a", "before");
    ASSERT_NE(a, nullptr);
    EXPECT_EQ(a, pseudo("b", "before"));
    EXPECT_NE(a, pseudo("a", "after"));
    EXPECT_NE(a, pseudo("c", "before"));
    EXPECT_EQ(a->color.b, 255);
    EXPECT_NE(a->content.find('>'), std::string::npos);
    EXPECT_NE(pseudo("a", "after")->content.find('<'), std::string::npos);
    EXPECT_EQ(pseudo("a", "after")->color.g, 128);
    EXPECT_NE(pseudo("c", "before")->content.find('*'), std::string::npos);

    // One element changes: its pseudo-element follows, the other's stays
    el("b")->setAttribute("class", "row other");
    css->computeStyles();
    EXPECT_NE(pseudo("b", "before"), pseudo("a", "before"));
    EXPECT_NE(pseudo("b", "before")->content.find('*'), std::string::npos);
    EXPECT_NE(pseudo("a", "before")->content.find('>'), std::string::npos);
    EXPECT_EQ(css->getPseudoElementStyle(el("a"), "no-such-pseudo"), nullptr);
}

// Pages hide scrollbars with scrollbar-width: none or ::-webkit-scrollbar;
// the second counts only where scrollbar-width is auto
TEST_F(StyleSharingTest, HiddenScrollbars) {
    load("#none::-webkit-scrollbar{display:none} #thin::-webkit-scrollbar{width:0} #flat::-webkit-scrollbar{height:0px}"
         "#wide::-webkit-scrollbar{width:6px} #thumb::-webkit-scrollbar-thumb{width:0}"
         "#std{scrollbar-width:none} #both{scrollbar-width:thin} #both::-webkit-scrollbar{display:none}",
         "<i id=none></i><i id=thin></i><i id=flat></i><i id=wide></i><i id=thumb></i><i id=std></i><i id=both></i><i id=no></i>");
    std::string got;
    for (const char* id : {"none", "thin", "flat", "wide", "thumb", "std", "both", "no"}) {
        const HiddenScrollbars hidden = css->hiddenScrollbars(el(id));
        got += std::string(hidden.horizontal ? "x" : "-") + (hidden.vertical ? "y " : "- ");
    }
    EXPECT_EQ(got, "xy -y x- -- -- xy -- -- ");
}

// ---------------------------------------------------------------------------
// Custom properties
// ---------------------------------------------------------------------------

TEST_F(StyleSharingTest, DeclarationsThatChangeNothingShareTheInheritedMap) {
    load("* { --shadow: 0 0 #0000; --ring: 0; } #inner { --ring: 2px; }",
         "<div id='outer'><p id='p'>x</p><div id='inner' style='top: 0'><p id='q' style='top: 0'>y</p></div></div>");
    ASSERT_NE(style("outer")->customProperties, nullptr);
    // Every element declares the same values its parent had: one map
    EXPECT_EQ(style("outer")->customProperties, style("p")->customProperties);
    EXPECT_EQ(style("p")->customProperties->at("--ring"), "0");
    // #inner changes one; its child declares the reset's value again
    EXPECT_NE(style("inner")->customProperties, style("outer")->customProperties);
    EXPECT_EQ(style("inner")->customProperties->at("--ring"), "2px");
    EXPECT_EQ(style("q")->customProperties->at("--ring"), "0");
    EXPECT_EQ(style("q")->customProperties->at("--shadow"), "0 0 #0000");
    EXPECT_EQ(style("outer")->customProperties->at("--ring"), "0");
}

TEST_F(StyleSharingTest, TheSameDeclarationsOverTheSameMapShareTheResult) {
    load(":root { --a: 1px; } .btn { --pad: 2px; --x: var(--a); } .wide { width: 9px; }",
         "<p id='p1' class='btn'>x</p><p id='p2' class='btn wide'>x</p>"
         "<div id='d' style='--a: 7px'><p id='p3' class='btn'>x</p></div>");
    // Two different styles, one map
    EXPECT_NE(style("p1"), style("p2"));
    EXPECT_EQ(style("p1")->customProperties, style("p2")->customProperties);
    EXPECT_EQ(style("p1")->customProperties->at("--x"), "1px");
    // The same declarations over another inherited map
    EXPECT_EQ(style("p3")->customProperties->at("--x"), "7px");

    el("p2")->setAttribute("style", "--pad: 5px");
    css->computeStyles();
    EXPECT_EQ(style("p2")->customProperties->at("--pad"), "5px");
    EXPECT_EQ(style("p1")->customProperties->at("--pad"), "2px");
}

TEST(ResolveCustomPropertiesSharing, ReturnsTheInheritedMapWhenNothingChanges) {
    auto inherited = std::make_shared<const CustomPropertyMap>(CustomPropertyMap{{"--a", "1px"}, {"--b", "red"}});
    EXPECT_EQ(resolveCustomProperties(inherited, {{"--a", "1px"}}), inherited);
    EXPECT_EQ(resolveCustomProperties(inherited, {{"--a", " 1px "}, {"--b", "red"}}), inherited);
    EXPECT_EQ(resolveCustomProperties(inherited, {{"--c", "var(--b)"}, {"--a", "inherit"}})->at("--c"), "red");
    // var() resolving to the value already there
    EXPECT_EQ(resolveCustomProperties(inherited, {{"--b", "var(--none, red)"}}), inherited);
    // A property that names itself is a cycle, so invalid: not the inherited value
    EXPECT_EQ(resolveCustomProperties(inherited, {{"--b", "var(--b, blue)"}})->count("--b"), 0u);
    // Removing what is not there
    EXPECT_EQ(resolveCustomProperties(inherited, {{"--zz", "initial"}}), inherited);

    auto changed = resolveCustomProperties(inherited, {{"--a", "2px"}});
    EXPECT_NE(changed, inherited);
    EXPECT_EQ(changed->at("--a"), "2px");
    EXPECT_EQ(inherited->at("--a"), "1px");
    auto removed = resolveCustomProperties(inherited, {{"--a", "initial"}});
    EXPECT_NE(removed, inherited);
    EXPECT_EQ(removed->count("--a"), 0u);
}

// ---------------------------------------------------------------------------
// Declaration blocks
// ---------------------------------------------------------------------------

TEST(CompactDeclarations, KeepOrderValuesAndPriority) {
    CSSStyleDeclaration decl;
    decl.setProperty("color", "red");
    decl.setProperty("backgroundColor", "blue", "important");
    decl.setProperty("--Brand", "1");
    decl.setProperty("--brand", "2");
    decl.setProperty("margin-left", "4px");
    ASSERT_EQ(decl.length(), 5u);
    EXPECT_EQ(decl.item(0), "color");
    EXPECT_EQ(decl.item(1), "background-color");
    EXPECT_EQ(decl.item(2), "--Brand");
    EXPECT_EQ(decl.item(5), "");
    EXPECT_EQ(decl.propertyAt(4), "margin-left");
    EXPECT_EQ(decl.valueAt(4), "4px");
    EXPECT_TRUE(decl.importantAt(1));
    EXPECT_FALSE(decl.importantAt(0));
    EXPECT_EQ(decl.getPropertyValue("background-color"), "blue");
    EXPECT_EQ(decl.getPropertyPriority("backgroundColor"), "important");
    EXPECT_EQ(decl.getPropertyPriority("color"), "");
    EXPECT_EQ(decl.getPropertyValue("--Brand"), "1");
    EXPECT_EQ(decl.getPropertyValue("--brand"), "2");
    EXPECT_EQ(decl.getPropertyValue("width"), "");
    EXPECT_TRUE(decl.hasImportant());

    // Set again: the new value in the old place, the priority replaced
    decl.setProperty("background-color", "green");
    EXPECT_EQ(decl.length(), 5u);
    EXPECT_EQ(decl.item(1), "background-color");
    EXPECT_EQ(decl.getPropertyValue("background-color"), "green");
    EXPECT_FALSE(decl.hasImportant());
    EXPECT_EQ(decl.cssText(), "color: red; background-color: green; --Brand: 1; --brand: 2; margin-left: 4px; ");

    EXPECT_EQ(decl.removeProperty("--Brand"), "1");
    EXPECT_EQ(decl.removeProperty("--Brand"), "");
    EXPECT_EQ(decl.length(), 4u);
    EXPECT_EQ(decl.item(2), "--brand");
    EXPECT_EQ(decl.item(3), "margin-left");
}

TEST(CompactDeclarations, CopiesAreIndependent) {
    CSSStyleDeclaration a;
    a.setProperty("--x", "1");
    a.setProperty("color", "red");
    CSSStyleDeclaration b = a;
    b.setProperty("--x", "2");
    b.setProperty("width", "3px");
    b.removeProperty("color");
    EXPECT_EQ(a.getPropertyValue("--x"), "1");
    EXPECT_EQ(a.getPropertyValue("color"), "red");
    EXPECT_EQ(a.length(), 2u);
    EXPECT_EQ(b.getPropertyValue("--x"), "2");
    EXPECT_EQ(b.item(1), "width");
    a = b;
    EXPECT_EQ(a.cssText(), "--x: 2; width: 3px; ");
    CSSStyleDeclaration moved = std::move(b);
    EXPECT_EQ(moved.cssText(), "--x: 2; width: 3px; ");
}

// ---------------------------------------------------------------------------
// Selectors
// ---------------------------------------------------------------------------

TEST(SharedSelectors, RulesWithTheSameTextShareOneParse) {
    CSSParser parser;
    auto first = parser.parse(".row > .cell, #x { color: red } .other { color: red }");
    auto second = parser.parse(".row > .cell, #x { width: 1px }");
    auto rule = [](CSSStyleSheet& sheet, size_t i) { return dynamic_cast<CSSStyleRule*>(sheet.cssRules()->item(i)); };
    CSSStyleRule* a = rule(*first, 0);
    CSSStyleRule* b = rule(*second, 0);
    CSSStyleRule* c = rule(*first, 1);
    ASSERT_TRUE(a && b && c);
    EXPECT_EQ(a->selector(), b->selector());
    EXPECT_NE(a->selector(), c->selector());
    ASSERT_NE(a->selector()->list(), nullptr);
    EXPECT_EQ(a->selector()->list()->size(), 2u);
    EXPECT_EQ(a->selector()->list(), b->selector()->list());

    // One rule's selector changes: the other keeps its own
    b->setSelectorText(".new");
    EXPECT_EQ(b->selectorText(), ".new");
    EXPECT_EQ(a->selectorText(), ".row > .cell, #x");
    EXPECT_EQ(a->selector()->list()->size(), 2u);
    b->setSelectorText(".row > .cell, #x");
    EXPECT_EQ(a->selector(), b->selector());
}

TEST(SharedSelectors, InvalidOnesHaveNoListAndUnusedOnesGo) {
    auto invalid = SharedSelector::of(".a, :no-such-pseudo-class");
    EXPECT_EQ(invalid->list(), nullptr);
    std::weak_ptr<const SharedSelector> gone = invalid;
    invalid.reset();
    EXPECT_TRUE(gone.expired());
    auto again = SharedSelector::of(".a, :no-such-pseudo-class");
    EXPECT_EQ(again->text(), ".a, :no-such-pseudo-class");
    EXPECT_EQ(again->list(), nullptr);
}
