// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file webcore_media_query_tests.cpp
 * @brief Media queries: parsing and matching a media query list, `@media`
 *        rules in the cascade as the viewport changes, and window.matchMedia()
 *        with its `change` events.
 */

#include <gtest/gtest.h>

#include "browser/dom.hpp"
#include "css/css_engine.hpp"
#include "css/media_query.hpp"
#include "css/ua_stylesheet.h"
#include "html/html_parser.hpp"
#include "html/responsive_image.hpp"
#include "scripting/script_context.hpp"

#include <memory>
#include <string>
#include <tuple>

// Viewport size the layout engine reads (zepra_browser.cpp defines these)
int g_width = 1280;
int g_height = 800;

using namespace Zepra::WebCore;

namespace {

MediaEnvironment env(double w, double h) {
    MediaEnvironment e;
    e.width = w;
    e.height = h;
    return e;
}

bool matches(const std::string& query, const MediaEnvironment& e) {
    return MediaQueryList::parse(query)->matches(e);
}

/// Restores the default environment after each test
class MediaQueryTest : public ::testing::Test {
protected:
    void SetUp() override { setMediaEnvironment(env(1280, 800)); }
    void TearDown() override { setMediaEnvironment(env(1280, 800)); }
};

}  // namespace

TEST_F(MediaQueryTest, MediaTypes) {
    MediaEnvironment e = env(1000, 700);
    EXPECT_TRUE(matches("", e));
    EXPECT_TRUE(matches("all", e));
    EXPECT_TRUE(matches("screen", e));
    EXPECT_TRUE(matches("only screen", e));
    EXPECT_TRUE(matches("SCREEN", e));
    EXPECT_FALSE(matches("print", e));
    EXPECT_TRUE(matches("not print", e));
    EXPECT_FALSE(matches("not screen", e));
    EXPECT_FALSE(matches("speech", e));
    EXPECT_FALSE(matches("tv", e));
    EXPECT_TRUE(matches("print, screen", e));
}

TEST_F(MediaQueryTest, MinMaxWidthAndHeight) {
    MediaEnvironment e = env(1000, 700);
    EXPECT_TRUE(matches("(min-width: 600px)", e));
    EXPECT_TRUE(matches("(min-width: 1000px)", e));
    EXPECT_FALSE(matches("(min-width: 1001px)", e));
    EXPECT_TRUE(matches("(max-width: 1000px)", e));
    EXPECT_FALSE(matches("(max-width: 999.98px)", e));
    EXPECT_TRUE(matches("screen and (min-width: 768px) and (max-width: 1024px)", e));
    EXPECT_FALSE(matches("screen and (max-width: 767px)", e));
    EXPECT_TRUE(matches("(width: 1000px)", e));
    EXPECT_TRUE(matches("(min-height: 700px)", e));
    EXPECT_FALSE(matches("(min-height: 701px)", e));
    EXPECT_TRUE(matches("(width)", e));
    EXPECT_TRUE(matches("not all and (max-width: 600px)", e));
    EXPECT_FALSE(matches("not all and (min-width: 600px)", e));
}

TEST_F(MediaQueryTest, LengthUnits) {
    MediaEnvironment e = env(1000, 700);
    EXPECT_TRUE(matches("(min-width: 62.5em)", e));   // 1000px at 16px
    EXPECT_FALSE(matches("(min-width: 62.6em)", e));
    EXPECT_TRUE(matches("(max-width: 62.5rem)", e));
    EXPECT_TRUE(matches("(min-width: 10in)", e));     // 960px
    EXPECT_FALSE(matches("(min-width: 30cm)", e));    // 1133px
    EXPECT_TRUE(matches("(min-width: 0)", e));
    EXPECT_FALSE(matches("(min-width: 600)", e));     // a length needs a unit
    EXPECT_TRUE(matches("(max-width: 100vw)", e));
}

TEST_F(MediaQueryTest, RangeSyntax) {
    MediaEnvironment e = env(1000, 700);
    EXPECT_TRUE(matches("(width >= 600px)", e));
    EXPECT_FALSE(matches("(width < 1000px)", e));
    EXPECT_TRUE(matches("(width <= 1000px)", e));
    EXPECT_TRUE(matches("(600px <= width)", e));
    EXPECT_TRUE(matches("(400px < width < 1200px)", e));
    EXPECT_FALSE(matches("(400px < width < 900px)", e));
    EXPECT_TRUE(matches("(1200px > width > 400px)", e));
    EXPECT_FALSE(matches("(400px < width > 300px)", e));  // mixed directions: invalid
    EXPECT_TRUE(matches("(height > 600px) and (width = 1000px)", e));
    EXPECT_FALSE(matches("(min-width >= 10px)", e));
}

TEST_F(MediaQueryTest, AndOrNotAndNesting) {
    MediaEnvironment e = env(1000, 700);
    EXPECT_TRUE(matches("(max-width: 500px) or (min-width: 900px)", e));
    EXPECT_FALSE(matches("(max-width: 500px) or (min-width: 1100px)", e));
    EXPECT_TRUE(matches("not (max-width: 500px)", e));
    EXPECT_TRUE(matches("((min-width: 900px) and (orientation: landscape)) or (max-width: 10px)", e));
    EXPECT_FALSE(matches("(min-width: 1px) and (max-width: 2px) or (width)", e));  // and/or mixed: invalid
    EXPECT_FALSE(matches("screen and (min-width: 1px) or (width)", e));
}

TEST_F(MediaQueryTest, InvalidQueriesMatchNothingButKeepTheList) {
    MediaEnvironment e = env(1000, 700);
    EXPECT_FALSE(matches("(foo-bar: 1)", e));
    EXPECT_FALSE(matches("(min-width: )", e));
    EXPECT_FALSE(matches("screen and", e));
    EXPECT_FALSE(matches("and (min-width: 1px)", e));
    EXPECT_FALSE(matches("(min-orientation: landscape)", e));
    EXPECT_TRUE(matches("(foo-bar: 1), (min-width: 10px)", e));  // one bad query does not spoil the list
    // Unknown stays unknown under `not` (MQ4 §3, three-valued logic): neither matches
    EXPECT_FALSE(matches("not (foo-bar)", e));
    EXPECT_FALSE(matches("(foo-bar)", e));
    EXPECT_EQ(MediaQueryList::parse("Screen  AND (MIN-WIDTH:600px) ,print")->mediaText(),
              "screen and (min-width:600px), print");
}

TEST_F(MediaQueryTest, DiscreteFeatures) {
    MediaEnvironment e = env(1000, 700);
    EXPECT_TRUE(matches("(orientation: landscape)", e));
    EXPECT_FALSE(matches("(orientation: portrait)", e));
    EXPECT_TRUE(matches("(orientation: portrait)", env(400, 800)));
    EXPECT_TRUE(matches("(prefers-color-scheme: light)", e));
    EXPECT_FALSE(matches("(prefers-color-scheme: dark)", e));
    e.prefersDark = true;
    EXPECT_TRUE(matches("(prefers-color-scheme: dark)", e));
    EXPECT_TRUE(matches("(prefers-reduced-motion: no-preference)", e));
    EXPECT_FALSE(matches("(prefers-reduced-motion)", e));
    EXPECT_TRUE(matches("(hover: hover) and (pointer: fine)", e));
    EXPECT_TRUE(matches("(any-hover: hover)", e));
    EXPECT_FALSE(matches("(pointer: coarse)", e));
    EXPECT_TRUE(matches("(color)", e));
    EXPECT_FALSE(matches("(monochrome)", e));
    EXPECT_TRUE(matches("(min-color: 8)", e));
    EXPECT_FALSE(matches("(grid)", e));
    EXPECT_FALSE(matches("(forced-colors: active)", e));
    EXPECT_TRUE(matches("(display-mode: browser)", e));
}

TEST_F(MediaQueryTest, AspectRatioAndResolution) {
    MediaEnvironment e = env(1600, 900);
    EXPECT_TRUE(matches("(aspect-ratio: 16/9)", e));
    EXPECT_TRUE(matches("(min-aspect-ratio: 4/3)", e));
    EXPECT_FALSE(matches("(max-aspect-ratio: 1/1)", e));
    EXPECT_TRUE(matches("(resolution: 1dppx)", e));
    EXPECT_TRUE(matches("(min-resolution: 96dpi)", e));
    EXPECT_FALSE(matches("(min-resolution: 2dppx)", e));
    EXPECT_TRUE(matches("(-webkit-min-device-pixel-ratio: 1)", e));
    EXPECT_FALSE(matches("(-webkit-min-device-pixel-ratio: 1.5)", e));
    e.devicePixelRatio = 2;
    EXPECT_TRUE(matches("(min-resolution: 2x)", e));
    EXPECT_TRUE(matches("(-webkit-min-device-pixel-ratio: 1.5)", e));
}

TEST_F(MediaQueryTest, MediaTypesAndPrint) {
    MediaEnvironment e = env(1000, 700);
    EXPECT_TRUE(matches("screen", e));
    EXPECT_TRUE(matches("only screen", e));
    EXPECT_TRUE(matches("all", e));
    EXPECT_FALSE(matches("print", e));
    EXPECT_TRUE(matches("not print", e));
    EXPECT_FALSE(matches("not screen", e));
    EXPECT_FALSE(matches("tv", e));            // unknown and deprecated types never match
    EXPECT_FALSE(matches("handheld, speech", e));
    EXPECT_TRUE(matches("not tv", e));
    EXPECT_TRUE(matches("print, screen", e));
    EXPECT_FALSE(matches("only (min-width: 10px)", e));
    EXPECT_FALSE(matches("only", e));
    EXPECT_FALSE(matches("not", e));
    EXPECT_FALSE(matches("screen and (min-width: 10px) or (color)", e));  // `or` needs parentheses here
    EXPECT_TRUE(matches("screen and ((min-width: 10px) or (foo))", e));
    e.mediaType = "print";
    EXPECT_TRUE(matches("print", e));
    EXPECT_FALSE(matches("screen", e));
    EXPECT_TRUE(matches("(hover: none) and (pointer: none) and (update: none)", e));
    EXPECT_TRUE(matches("(overflow-block: paged)", e));
}

TEST_F(MediaQueryTest, ThreeValuedLogic) {
    MediaEnvironment e = env(1000, 700);
    // An unknown feature, a bad value or <general-enclosed> is unknown
    EXPECT_FALSE(matches("(width: 10)", e));
    EXPECT_FALSE(matches("not (width: 10)", e));
    EXPECT_FALSE(matches("not (hover: maybe)", e));
    EXPECT_FALSE(matches("not (min-hover: hover)", e));
    EXPECT_FALSE(matches("not (min-width)", e));
    EXPECT_FALSE(matches("not (whatever stuff here)", e));
    EXPECT_TRUE(matches("not (width < 10px)", e));  // a known feature: plain negation
    // unknown or true = true; unknown and false = false; unknown and true = unknown
    EXPECT_TRUE(matches("(foo) or (min-width: 10px)", e));
    EXPECT_TRUE(matches("not ((foo) and (max-width: 10px))", e));
    EXPECT_FALSE(matches("(foo) and (min-width: 10px)", e));
    EXPECT_FALSE(matches("not ((foo) and (min-width: 10px))", e));
    EXPECT_FALSE(matches("not ((foo) or (max-width: 10px))", e));
}

TEST_F(MediaQueryTest, CalcAndUnitsInQueries) {
    MediaEnvironment e = env(1000, 700);
    EXPECT_TRUE(matches("(min-width: calc(500px + 400px))", e));
    EXPECT_FALSE(matches("(min-width: calc(500px + 600px))", e));
    EXPECT_TRUE(matches("(min-width: calc(60em - 2px))", e));       // 958px
    EXPECT_TRUE(matches("(width > calc(100vw - 1px))", e));
    EXPECT_TRUE(matches("(width <= calc(50vh * 2 + 300px))", e));   // 1000px
    EXPECT_TRUE(matches("(max-width: min(2000px, 70em))", e));       // 1120px
    EXPECT_TRUE(matches("(min-width: clamp(100px, 50vw, 900px))", e));
    EXPECT_TRUE(matches("(min-width: calc((100px + 100px) * 2))", e));
    EXPECT_TRUE(matches("(min-resolution: calc(0.5dppx * 2))", e));
    EXPECT_FALSE(matches("(min-width: calc(100px + 2))", e));        // length + number: invalid
    EXPECT_FALSE(matches("not (min-width: calc(100px + 2))", e));
    EXPECT_FALSE(matches("(min-width: calc(100px / 0))", e));
    EXPECT_TRUE(matches("(min-width: 62.5em)", e));                  // 1000px exactly
    EXPECT_FALSE(matches("(min-width: 62.6em)", e));
    EXPECT_TRUE(matches("(width >= 62.5em)", e));
    EXPECT_TRUE(matches("(width > 50em)", e));
    EXPECT_TRUE(matches("(400px <= width < 1001px)", e));
    EXPECT_FALSE(matches("(400px <= width < 1000px)", e));
    EXPECT_TRUE(matches("(width = 1000px)", e));
    EXPECT_TRUE(matches("(1000px = width)", e));
    EXPECT_TRUE(matches("(min-width: 0)", e));
    e.fontSize = 20;   // em in queries follow the initial font size
    EXPECT_TRUE(matches("(width = 50em)", e));
    EXPECT_TRUE(matches("(width = 50rem)", e));
}

TEST_F(MediaQueryTest, DeviceSizeAndMoreFeatures) {
    MediaEnvironment e = env(1000, 700);
    e.screenWidth = 1920;
    e.screenHeight = 1080;
    EXPECT_TRUE(matches("(device-width: 1920px)", e));
    EXPECT_TRUE(matches("(min-device-aspect-ratio: 16/9)", e));
    EXPECT_TRUE(matches("(aspect-ratio > 1)", e));
    EXPECT_TRUE(matches("(aspect-ratio: 10 / 7)", e));
    EXPECT_TRUE(matches("(scripting: enabled)", e));
    EXPECT_TRUE(matches("(scripting)", e));
    EXPECT_TRUE(matches("(update: fast)", e));
    EXPECT_TRUE(matches("(update)", e));
    EXPECT_TRUE(matches("(overflow-block: scroll)", e));
    EXPECT_TRUE(matches("(color-gamut: srgb)", e));
    EXPECT_FALSE(matches("(color-gamut: p3)", e));
    EXPECT_TRUE(matches("(dynamic-range: standard)", e));
    EXPECT_FALSE(matches("(dynamic-range: high)", e));
    EXPECT_TRUE(matches("(inverted-colors: none)", e));
    EXPECT_FALSE(matches("(inverted-colors)", e));
    EXPECT_TRUE(matches("(prefers-contrast: no-preference)", e));
    EXPECT_FALSE(matches("(prefers-contrast)", e));
    EXPECT_TRUE(matches("(prefers-reduced-transparency: no-preference)", e));
    EXPECT_TRUE(matches("(forced-colors: none)", e));
    EXPECT_TRUE(matches("(any-pointer: fine) and (any-hover: hover)", e));
    EXPECT_TRUE(matches("(prefers-color-scheme)", e));
    EXPECT_TRUE(matches("(max-color-index: 0)", e));
    EXPECT_TRUE(matches("(resolution < infinite)", e));
    e.colorGamut = MediaEnvironment::Gamut::P3;
    e.highDynamicRange = true;
    e.prefersContrast = MediaEnvironment::Contrast::More;
    e.forcedColors = true;
    e.prefersReducedMotion = true;
    e.pointer = MediaEnvironment::Pointer::Coarse;
    e.hover = false;
    e.displayMode = "standalone";
    EXPECT_TRUE(matches("(color-gamut: p3)", e));
    EXPECT_FALSE(matches("(color-gamut: rec2020)", e));
    EXPECT_TRUE(matches("(dynamic-range: high)", e));
    EXPECT_TRUE(matches("(prefers-contrast: more)", e));
    EXPECT_TRUE(matches("(prefers-contrast)", e));
    EXPECT_TRUE(matches("(forced-colors: active)", e));
    EXPECT_TRUE(matches("(prefers-reduced-motion)", e));
    EXPECT_TRUE(matches("(pointer: coarse) and (hover: none)", e));
    EXPECT_FALSE(matches("(hover)", e));
    EXPECT_TRUE(matches("(display-mode: standalone)", e));
}

TEST_F(MediaQueryTest, SourceSizes) {
    MediaEnvironment e = env(1000, 700);
    EXPECT_DOUBLE_EQ(evaluateSourceSizes("(max-width: 600px) 100vw, 50vw", e), 500);
    EXPECT_DOUBLE_EQ(evaluateSourceSizes("(max-width: 600px) 100vw, 50vw", env(400, 700)), 400);
    EXPECT_DOUBLE_EQ(evaluateSourceSizes("(min-width: 1200px) 33vw, (min-width: 800px) calc(50vw - 20px), 100vw", e), 480);
    EXPECT_DOUBLE_EQ(evaluateSourceSizes("300px", e), 300);
    EXPECT_DOUBLE_EQ(evaluateSourceSizes("bogus, (foo) 10px, 20em", e), 320);
    EXPECT_DOUBLE_EQ(evaluateSourceSizes("(max-width: 600px) 100vw", e), -1);
    EXPECT_DOUBLE_EQ(evaluateSourceSizes("", e), -1);
    EXPECT_DOUBLE_EQ(evaluateSourceSizes("50%", e), -1);
}

TEST_F(MediaQueryTest, EnvironmentChangeReportsOnlyResultChanges) {
    auto narrow = MediaQueryList::parse("(max-width: 600px)");
    uint64_t before = mediaMatchVersion();
    uint64_t dom = domMutationVersion();
    EXPECT_FALSE(setMediaEnvironment(env(1100, 800)));   // still wide: nothing to restyle
    EXPECT_EQ(mediaMatchVersion(), before);
    EXPECT_TRUE(setMediaEnvironment(env(500, 800)));
    EXPECT_GT(mediaMatchVersion(), before);
    EXPECT_NE(domMutationVersion(), dom);
    EXPECT_FALSE(setMediaEnvironment(env(500, 800)));    // same values
    EXPECT_TRUE(narrow->matches());
}

// ---------------------------------------------------------------------------
// @media in the cascade
// ---------------------------------------------------------------------------

namespace {

using RGB = std::tuple<int, int, int>;

class MediaCascadeTest : public MediaQueryTest {
protected:
    std::unique_ptr<DOMDocument> doc;
    std::unique_ptr<CSSEngine> css;

    void load(const std::string& sheet) {
        HTMLParser parser;
        doc = parser.parse("<!DOCTYPE html><html><body><p id='p'>x</p><div id='d'>y</div></body></html>");
        ASSERT_NE(doc, nullptr);
        css = std::make_unique<CSSEngine>();
        css->initialize(doc.get());
        css->addStyleSheet(ZepraUAStylesheet::getStylesheet(), StyleOrigin::UserAgent);
        css->addStyleSheet(sheet, StyleOrigin::Author);
    }
    RGB color(const std::string& id) {
        css->computeStyles();
        const CSSComputedStyle* s = css->getComputedStyle(doc->getElementById(id));
        if (!s) return RGB{-1, -1, -1};
        return RGB{s->color.r, s->color.g, s->color.b};
    }
};

const RGB kRed{255, 0, 0}, kGreen{0, 128, 0}, kBlue{0, 0, 255};

}  // namespace

TEST_F(MediaCascadeTest, RulesApplyOnlyWhileTheirQueryMatches) {
    load("p { color: red; }"
         "@media (min-width: 600px) { p { color: green; } }"
         "@media print { div { color: blue; } }"
         "div { color: red; }");
    setMediaEnvironment(env(1000, 700));
    EXPECT_EQ(color("p"), kGreen);
    EXPECT_EQ(color("d"), kRed);
    setMediaEnvironment(env(500, 700));
    EXPECT_EQ(color("p"), kRed);
}

TEST_F(MediaCascadeTest, PrintRulesNeverApplyOnScreen) {
    load("p { color: green } @media print { p { color: red } } @media tv { p { color: red } }"
         "@media only screen and (min-width: 1px) { #d { color: blue } } @media not print { #d { color: green } }"
         "@media print { #d { color: blue } }");
    EXPECT_EQ(color("p"), kGreen);
    EXPECT_EQ(color("d"), kGreen);
    MediaEnvironment printing = env(1280, 800);
    printing.mediaType = "print";
    setMediaEnvironment(printing);
    EXPECT_EQ(color("p"), kRed);
    EXPECT_EQ(color("d"), kBlue);
}

TEST_F(MediaCascadeTest, StyleSheetMediaAttributeAndImportMedia) {
    HTMLParser parser;
    doc = parser.parse("<!DOCTYPE html><html><body><p id='p'>x</p><div id='d'>y</div></body></html>");
    css = std::make_unique<CSSEngine>();
    css->initialize(doc.get());
    css->addStyleSheet(ZepraUAStylesheet::getStylesheet(), StyleOrigin::UserAgent);
    css->addStyleSheet("p { color: green }", StyleOrigin::Author);
    css->addStyleSheet("p { color: red }", StyleOrigin::Author, "", "print");
    css->addStyleSheet("#d { color: blue }", StyleOrigin::Author, "", "screen and (max-width: 700px)");
    EXPECT_EQ(color("p"), kGreen);
    EXPECT_NE(color("d"), kBlue);
    setMediaEnvironment(env(600, 800));
    EXPECT_EQ(color("d"), kBlue);
}

TEST_F(MediaCascadeTest, SourceOrderAndSpecificityStillDecide) {
    load("@media screen { #p { color: green; } p { color: blue; } }"
         "p { color: red; }"
         "@media (min-width: 1px) { div { color: blue; } }"
         "div { color: red; }"
         "@media (min-width: 1px) { div { color: green; } }");
    setMediaEnvironment(env(1000, 700));
    EXPECT_EQ(color("p"), kGreen);   // the id rule wins over the later type rule
    EXPECT_EQ(color("d"), kGreen);   // the last of three equal rules wins
}

TEST_F(MediaCascadeTest, NestedMediaAndSupportsBlocks) {
    load("@media (min-width: 600px) { @media (max-width: 900px) { p { color: green; } } }"
         "@supports (display: grid) { @media (min-width: 1px) { div { color: blue; } } }");
    setMediaEnvironment(env(800, 700));
    EXPECT_EQ(color("p"), kGreen);
    EXPECT_EQ(color("d"), kBlue);
    setMediaEnvironment(env(1000, 700));
    EXPECT_NE(color("p"), kGreen);
}

TEST_F(MediaCascadeTest, RulesAfterMediaBlocksAreUnaffected) {
    load("@media (max-width: 10px) { p { color: blue; } } p { color: green; } @media print{} div { color: green; }");
    setMediaEnvironment(env(1000, 700));
    EXPECT_EQ(color("p"), kGreen);
    EXPECT_EQ(color("d"), kGreen);
}

TEST_F(MediaCascadeTest, RestylesOnlyWhenAQueryFlipsOrViewportUnitsChange) {
    load("p { color: green } @media (min-resolution: 2dppx) { p { color: blue } }");
    EXPECT_EQ(color("p"), kGreen);
    // A color-scheme change no rule depends on restyles nothing
    MediaEnvironment e = env(1280, 800);
    e.prefersDark = true;
    uint64_t dom = domMutationVersion();
    EXPECT_FALSE(setMediaEnvironment(e));
    EXPECT_EQ(domMutationVersion(), dom);
    css->computeStyles();
    EXPECT_STREQ(css->lastPassReason(), "");
    // A DPR change that flips the query restyles
    e.devicePixelRatio = 2;
    EXPECT_TRUE(setMediaEnvironment(e));
    EXPECT_EQ(color("p"), kBlue);
}

TEST_F(MediaCascadeTest, ViewportUnitsFollowAResize) {
    load("#d { font-size: 2vw }");
    css->computeStyles();
    const CSSComputedStyle* s = css->getComputedStyle(doc->getElementById("d"));
    ASSERT_NE(s, nullptr);
    EXPECT_FLOAT_EQ(s->fontSize, 25.6f);
    uint64_t dom = domMutationVersion();
    setMediaEnvironment(env(1000, 800));   // no query flips, but 2vw is now 20px
    EXPECT_NE(domMutationVersion(), dom);
    css->computeStyles();
    s = css->getComputedStyle(doc->getElementById("d"));
    EXPECT_FLOAT_EQ(s->fontSize, 20.0f);
}

// ---------------------------------------------------------------------------
// window.matchMedia()
// ---------------------------------------------------------------------------

namespace {

struct Page {
    std::unique_ptr<DOMDocument> doc;
    std::unique_ptr<ScriptContext> script;

    Page() {
        HTMLParser parser;
        doc = parser.parse("<!DOCTYPE html><html><body></body></html>");
        script = std::make_unique<ScriptContext>();
        script->initialize(doc.get());
    }
    std::string eval(const std::string& code) {
        ScriptResult r = script->evaluate(code, "test.js");
        EXPECT_TRUE(r.success) << r.error << "\n  in: " << code;
        return r.success ? r.value : "<error: " + r.error + ">";
    }
};

}  // namespace

TEST_F(MediaQueryTest, MatchMediaReportsTheQueryAndItsResult) {
    setMediaEnvironment(env(1000, 700));
    Page page;
    EXPECT_EQ(page.eval("typeof matchMedia + ' ' + typeof window.matchMedia"), "function function");
    EXPECT_EQ(page.eval("var m = matchMedia('(MIN-WIDTH: 600px)'); m.matches"), "true");
    EXPECT_EQ(page.eval("m.media"), "(min-width: 600px)");
    EXPECT_EQ(page.eval("m instanceof MediaQueryList && m instanceof EventTarget"), "true");
    EXPECT_EQ(page.eval("matchMedia('print').matches + ' ' + matchMedia('(max-width: 600px)').matches"), "false false");
    EXPECT_EQ(page.eval("matchMedia('').matches + ' ' + matchMedia('(foo)').matches"), "true false");
    EXPECT_EQ(page.eval("m.onchange"), "null");
    EXPECT_EQ(page.eval("try { matchMedia(); 'no' } catch (e) { e.name }"), "TypeError");
}

TEST_F(MediaQueryTest, MatchMediaFiresChangeWhenTheResultFlips) {
    setMediaEnvironment(env(1000, 700));
    Page page;
    page.eval("var log = []; var m = matchMedia('(max-width: 600px)');"
              "m.addEventListener('change', function (e) { log.push('listener ' + e.matches + ' ' + e.media + ' ' + (e instanceof MediaQueryListEvent)); });"
              "m.onchange = function (e) { log.push('onchange ' + e.matches); };"
              "var legacy = function (e) { log.push('legacy ' + e.matches); }; m.addListener(legacy);");
    setMediaEnvironment(env(900, 700));   // still wide
    page.script->evaluateMediaQueries();
    EXPECT_EQ(page.eval("log.length"), "0");
    setMediaEnvironment(env(500, 700));
    EXPECT_EQ(page.eval("m.matches"), "true");   // live even before the event
    page.script->evaluateMediaQueries();
    EXPECT_EQ(page.eval("log.join('|')"),
              "listener true (max-width: 600px) true|legacy true|onchange true");
    page.script->evaluateMediaQueries();         // reported once
    EXPECT_EQ(page.eval("log.length"), "3");
    page.eval("m.removeListener(legacy); log = [];");
    setMediaEnvironment(env(700, 700));
    page.script->evaluateMediaQueries();
    EXPECT_EQ(page.eval("log.join('|')"), "listener false (max-width: 600px) true|onchange false");
}

// ---------------------------------------------------------------------------
// srcset, sizes and <picture>
// ---------------------------------------------------------------------------

TEST(ResponsiveImageTest, ParsesSrcset) {
    auto c = parseSrcset(" a.jpg 1x,b.jpg 2x , c.jpg 640w,data:image/png;base64,AA== 3x, d.jpg 1.5x 2x, e.jpg foo, f.jpg,, g.jpg");
    ASSERT_EQ(c.size(), 6u);
    EXPECT_EQ(c[0].url, "a.jpg");
    EXPECT_EQ(c[0].density, 1);
    EXPECT_EQ(c[1].url, "b.jpg");
    EXPECT_EQ(c[1].density, 2);
    EXPECT_EQ(c[2].url, "c.jpg");
    EXPECT_EQ(c[2].width, 640);
    EXPECT_EQ(c[3].url, "data:image/png;base64,AA==");
    EXPECT_EQ(c[3].density, 3);
    EXPECT_EQ(c[4].url, "f.jpg");   // "d.jpg 1.5x 2x" and "e.jpg foo" are invalid
    EXPECT_EQ(c[5].url, "g.jpg");
}

TEST(ResponsiveImageTest, ChoosesForThePixelRatio) {
    auto x = parseSrcset("a.jpg 1x, b.jpg 2x, c.jpg 3x");
    EXPECT_EQ(chooseImageCandidate(x, 100, 1), "a.jpg");
    EXPECT_EQ(chooseImageCandidate(x, 100, 1.5), "b.jpg");
    EXPECT_EQ(chooseImageCandidate(x, 100, 4), "c.jpg");   // none dense enough: the densest
    auto w = parseSrcset("s.jpg 400w, m.jpg 800w, l.jpg 1600w");
    EXPECT_EQ(chooseImageCandidate(w, 375, 1), "s.jpg");
    EXPECT_EQ(chooseImageCandidate(w, 375, 2), "m.jpg");
    EXPECT_EQ(chooseImageCandidate(w, 1000, 1), "l.jpg");
    EXPECT_EQ(chooseImageCandidate(w, 2000, 1), "l.jpg");
    EXPECT_TRUE(imageTypeSupported("image/webp"));
    EXPECT_TRUE(imageTypeSupported("IMAGE/PNG"));
    EXPECT_FALSE(imageTypeSupported("image/avif"));
    EXPECT_FALSE(imageTypeSupported("image/jxl"));
}

TEST_F(MediaQueryTest, SelectsPictureSourcesAndSrcset) {
    HTMLParser parser;
    auto doc = parser.parse(
        "<!DOCTYPE html><html><body>"
        "<picture id='p'>"
        "<source media='(min-width: 1200px)' srcset='wide.avif' type='image/avif'>"
        "<source media='(min-width: 1200px)' srcset='wide.jpg 1x, wide2.jpg 2x'>"
        "<source media='print' srcset='print.jpg'>"
        "<source srcset='mid-400.jpg 400w, mid-800.jpg 800w' sizes='(max-width: 600px) 100vw, 50vw'>"
        "<img id='pi' src='fallback.jpg'></picture>"
        "<img id='a' src='plain.jpg'>"
        "<img id='b' src='one.jpg' srcset='two.jpg 2x'>"
        "<img id='c' srcset='only.jpg'>"
        "<img id='d' src='x.jpg' srcset='w300.jpg 300w, w900.jpg 900w' sizes='(min-width: 800px) 300px, 100vw'>"
        "</body></html>");
    ASSERT_NE(doc, nullptr);
    auto pick = [&](const char* id, const MediaEnvironment& e) { return selectImageSource(doc->getElementById(id), e); };
    MediaEnvironment wide = env(1400, 800), mid = env(1000, 800), narrow = env(375, 700);
    EXPECT_EQ(pick("pi", wide), "wide.jpg");
    EXPECT_EQ(pick("pi", mid), "mid-800.jpg");       // 50vw = 500px: 400w is 0.8x, 800w is 1.6x
    EXPECT_EQ(pick("pi", narrow), "mid-400.jpg");    // 100vw = 375px
    wide.devicePixelRatio = 2;
    EXPECT_EQ(pick("pi", wide), "wide2.jpg");
    EXPECT_EQ(pick("a", mid), "plain.jpg");
    EXPECT_EQ(pick("b", mid), "one.jpg");
    EXPECT_EQ(pick("b", wide), "two.jpg");
    EXPECT_EQ(pick("c", mid), "only.jpg");
    EXPECT_EQ(pick("d", mid), "w300.jpg");            // 300px at 1x
    EXPECT_EQ(pick("d", wide), "w900.jpg");           // 300px at 2x: 600 device px
    EXPECT_EQ(pick("d", narrow), "w900.jpg");         // 100vw = 375px > 300w
}

TEST_F(MediaQueryTest, WindowResizeEventFiresWhenTheViewportSizeChanges) {
    setMediaEnvironment(env(1000, 700));
    Page page;
    page.eval("var sizes = []; addEventListener('resize', function (e) { sizes.push(e.type + ' ' + e.isTrusted); });");
    page.script->evaluateMediaQueries();      // the first frame only records the size
    MediaEnvironment e = env(1000, 700);
    e.devicePixelRatio = 2;                   // not a resize
    setMediaEnvironment(e);
    page.script->evaluateMediaQueries();
    EXPECT_EQ(page.eval("sizes.length"), "0");
    e.width = 800;
    setMediaEnvironment(e);
    page.script->evaluateMediaQueries();
    page.script->evaluateMediaQueries();      // once per change
    EXPECT_EQ(page.eval("sizes.join('|')"), "resize true");
}

// ---------------------------------------------------------------------------
// Container queries
// ---------------------------------------------------------------------------

TEST(ContainerQueryTest, ParsesNamesAndConditions) {
    auto q = ContainerQuery::parse("card (min-width: 400px)");
    ASSERT_NE(q, nullptr);
    EXPECT_EQ(q->name(), "card");
    EXPECT_EQ(q->conditionText(), "(min-width: 400px)");
    q = ContainerQuery::parse("(inline-size > 30em) and (orientation: landscape)");
    ASSERT_NE(q, nullptr);
    EXPECT_EQ(q->name(), "");
    EXPECT_NE(ContainerQuery::parse("sidebar style(--compact: true)"), nullptr);  // parses; unknown
    EXPECT_NE(ContainerQuery::parse("not (width < 10px)"), nullptr);
    EXPECT_EQ(ContainerQuery::parse(""), nullptr);
    EXPECT_EQ(ContainerQuery::parse("card"), nullptr);
    EXPECT_EQ(ContainerQuery::parse("(width > 10px) or"), nullptr);
    EXPECT_TRUE(containerQueriesUsed());
}

TEST_F(MediaCascadeTest, ContainerQueriesFollowTheReportedContainer) {
    clearContainers();
    HTMLParser parser;
    doc = parser.parse("<!DOCTYPE html><html><body><main id='m'><section id='c'><p id='p'>x</p></section></main>"
                       "<p id='o'>outside</p></body></html>");
    css = std::make_unique<CSSEngine>();
    css->initialize(doc.get());
    css->addStyleSheet(ZepraUAStylesheet::getStylesheet(), StyleOrigin::UserAgent);
    css->addStyleSheet("#m { container: page / size } #c { container-type: inline-size; container-name: card }"
                       "p { color: green }"
                       "@container card (min-width: 400px) { p { color: blue } }"
                       "@container (min-height: 10px) { #p { background-color: red } }"
                       "@container page (min-height: 100px) { #p { border-left-color: blue } }"
                       "@container card style(--x: 1) { p { color: red } }",
                       StyleOrigin::Author);
    css->computeStyles();
    DOMElement* m = doc->getElementById("m");
    DOMElement* c = doc->getElementById("c");
    const CSSComputedStyle* cs = css->getComputedStyle(c);
    ASSERT_NE(cs, nullptr);
    EXPECT_EQ(cs->containerType, "inline-size");
    EXPECT_EQ(cs->containerName, "card");
    EXPECT_EQ(css->getComputedStyle(m)->containerType, "size");
    EXPECT_EQ(css->getComputedStyle(m)->containerName, "page");
    EXPECT_EQ(color("p"), kGreen);   // no layout yet: no container
    auto report = [&](double cw) {
        beginContainerReport();
        reportContainer(m, "size", "page", 800, 600);
        reportContainer(c, "inline-size", "card", cw, 50);
        return endContainerReport();
    };
    EXPECT_TRUE(report(500));
    EXPECT_EQ(color("p"), kBlue);
    EXPECT_EQ(color("o"), kGreen);   // not inside the container
    const CSSComputedStyle* ps = css->getComputedStyle(doc->getElementById("p"));
    // (min-height) skips the inline-size card and finds the size container
    EXPECT_EQ(ps->backgroundColor.r, 255);
    EXPECT_EQ(ps->borderLeftColor.b, 255);
    EXPECT_FALSE(report(500));       // unchanged: no restyle
    EXPECT_TRUE(report(300));
    EXPECT_EQ(color("p"), kGreen);
    clearContainers();
}

// A closed page's lists must not stay behind in the change registry: each left
// a small block, and those kept thousands of heap pages from being returned
TEST(MediaQueries, AClosedPagesListsAreForgotten) {
    const size_t before = MediaQueryList::dropExpired();
    auto open = MediaQueryList::parse("(min-width: 1px)");
    {
        std::vector<std::shared_ptr<MediaQueryList>> page;
        for (int i = 0; i < 1000; ++i) page.push_back(MediaQueryList::parse("(min-width: 600px)"));
        EXPECT_EQ(MediaQueryList::dropExpired(), before + 1001);
    }
    EXPECT_EQ(MediaQueryList::dropExpired(), before + 1);
}
