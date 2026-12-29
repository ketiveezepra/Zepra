// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file computed_style_tests.cpp
 * @brief window.getComputedStyle() for page scripts: resolved values from a
 *        real CSS engine (author rules, inline styles, inheritance), camelCase
 *        and CSS-name access, the read-only CSSStyleDeclaration interface,
 *        detached elements, and reads after a style change.
 */

#include <gtest/gtest.h>

#include "browser/dom.hpp"
#include "dom/form_controls.hpp"
#include "browser/style_change_log.hpp"
#include "css/computed_style_values.hpp"
#include "css/css_engine.hpp"
#include "css/media_query.hpp"
#include "css/ua_stylesheet.h"
#include "html/html_parser.hpp"
#include "scripting/script_context.hpp"

#include <algorithm>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// Viewport size the layout engine reads (zepra_browser.cpp defines these)
int g_width = 1280;
int g_height = 800;

using namespace Zepra::WebCore;

namespace {

const char* kPage = R"(<!DOCTYPE html><html><head><style>
#box { color: rgb(10, 20, 30); background-color: #00ff00; width: 120px; padding-left: 4px; font-size: 20px }
.faded { opacity: 0.5; background-color: rgba(255, 0, 0, 0.5) }
.flex { display: flex; flex-direction: column }
</style></head><body>
<div id="box" style="width: 200px; margin-top: 7px"><span id="child">x</span></div>
<p id="plain">p</p>
</body></html>)";

/// A parsed page with its CSS engine and a script context reading styles
/// from it, restyled after DOM changes as the browser does
struct Page {
    std::unique_ptr<DOMDocument> doc;
    std::unique_ptr<CSSEngine> css;
    std::unique_ptr<ScriptContext> script;
    uint64_t styledVersion = 0;

    explicit Page(const std::string& html, bool withSource = true) {
        HTMLParser parser;
        doc = parser.parse(html);
        css = std::make_unique<CSSEngine>();
        css->initialize(doc.get());
        css->addStyleSheet(ZepraUAStylesheet::getStylesheet(), StyleOrigin::UserAgent);
        std::function<void(DOMNode*)> addStyles = [&](DOMNode* node) {
            auto* el = dynamic_cast<DOMElement*>(node);
            if (el && (el->tagName() == "style" || el->tagName() == "STYLE")) {
                css->addStyleSheet(el->textContent(), StyleOrigin::Author);
                return;
            }
            for (const auto& child : node->childNodes()) addStyles(child.get());
        };
        addStyles(doc.get());
        css->computeStyles();
        styledVersion = domMutationVersion();

        script = std::make_unique<ScriptContext>();
        script->initialize(doc.get());
        if (withSource) {
            script->setComputedStyleSource([this](DOMElement* element) -> const CSSComputedStyle* {
                if (domMutationVersion() != styledVersion) {
                    css->computeStyles();
                    styledVersion = domMutationVersion();
                }
                return css->getComputedStyle(element);
            });
            script->setPseudoElementStyleSource(
                [this](DOMElement* element, const std::string& pseudo) -> const CSSComputedStyle* {
                    if (domMutationVersion() != styledVersion) {
                        css->computeStyles();
                        styledVersion = domMutationVersion();
                    }
                    return css->getPseudoElementStyle(element, pseudo);
                });
        }
    }

    /// Runs code and returns its completion value as a string
    std::string eval(const std::string& code) {
        ScriptResult r = script->evaluate(code, "test.js");
        EXPECT_TRUE(r.success) << r.error << "\n  in: " << code;
        return r.success ? r.value : "<error: " + r.error + ">";
    }
};

}  // namespace

TEST(ComputedStyle, InlineStyleBeatsAuthorRule) {
    Page page(kPage);
    EXPECT_EQ(page.eval("getComputedStyle(document.getElementById('box')).width"), "200px");
    EXPECT_EQ(page.eval("getComputedStyle(document.getElementById('box')).marginTop"), "7px");
    EXPECT_EQ(page.eval("getComputedStyle(document.getElementById('box')).paddingLeft"), "4px");
    EXPECT_EQ(page.eval("getComputedStyle(document.getElementById('box')).backgroundColor"), "rgb(0, 255, 0)");
}

TEST(ComputedStyle, InheritedColorAndFontSize) {
    Page page(kPage);
    EXPECT_EQ(page.eval("getComputedStyle(document.getElementById('child')).color"), "rgb(10, 20, 30)");
    EXPECT_EQ(page.eval("getComputedStyle(document.getElementById('child')).fontSize"), "20px");
    // background-color does not inherit
    EXPECT_EQ(page.eval("getComputedStyle(document.getElementById('child')).backgroundColor"), "rgba(0, 0, 0, 0)");
}

TEST(ComputedStyle, CamelCaseAndCssNames) {
    Page page(kPage);
    EXPECT_EQ(page.eval("var cs = getComputedStyle(document.getElementById('box'));"
                        "[cs.backgroundColor, cs.getPropertyValue('background-color'), cs['background-color'],"
                        " cs.getPropertyValue('BACKGROUND-COLOR')].join('|')"),
              "rgb(0, 255, 0)|rgb(0, 255, 0)|rgb(0, 255, 0)|rgb(0, 255, 0)");
    EXPECT_EQ(page.eval("[cs.cssFloat, cs.getPropertyValue('float'), cs.display].join('|')"), "none|none|block");
    // Not a CSS name, or not a property computed here
    EXPECT_EQ(page.eval("[cs.getPropertyValue('backgroundColor'), cs.getPropertyValue('no-such-thing'),"
                        " typeof cs.noSuchThing].join('|')"), "||undefined");
}

TEST(ComputedStyle, CaptionSideIsInherited) {
    Page page("<!doctype html><div style='caption-side: bottom'><b id=b></b></div><i id=i></i>");
    EXPECT_EQ(page.eval("getComputedStyle(document.getElementById('b')).captionSide"), "bottom");
    EXPECT_EQ(page.eval("getComputedStyle(document.getElementById('i')).captionSide"), "top");
}

TEST(ComputedStyle, LengthAndItemListTheResolvedProperties) {
    Page page(kPage);
    DOMElement* box = page.doc->getElementById("box");
    auto expected = computedStyleProperties(*page.css->getComputedStyle(box), true);
    ASSERT_FALSE(expected.empty());
    page.eval("var cs = getComputedStyle(document.getElementById('box'))");
    EXPECT_EQ(page.eval("cs.length"), std::to_string(expected.size()));
    EXPECT_EQ(page.eval("cs.item(0) + ' ' + cs[0]"), expected[0].first + " " + expected[0].first);
    EXPECT_EQ(page.eval("cs.item(cs.length - 1)"), expected.back().first);
    EXPECT_EQ(page.eval("cs.item(cs.length) + '|' + cs[cs.length]"), "|undefined");
    // Every value is the one the DevTools Computed pane shows
    std::string all;
    // ...with min-width/min-height: auto resolved against the parent (a
    // block here, so 0px), which only the script-facing values can see
    for (const auto& [name, value] : expected) {
        bool minAuto = (name == "min-width" || name == "min-height") && value == "auto";
        all += name + "=" + (minAuto ? std::string("0px") : value) + ";";
    }
    EXPECT_EQ(page.eval("var out = ''; for (var i = 0; i < cs.length; i++) out += cs[i] + '=' + cs.getPropertyValue(cs[i]) + ';'; out"),
              all);
}

TEST(ComputedStyle, InterfaceAndConstantMembers) {
    Page page(kPage);
    EXPECT_EQ(page.eval("var cs = getComputedStyle(document.getElementById('box'));"
                        "[cs instanceof CSSStyleDeclaration, document.body.style instanceof CSSStyleDeclaration,"
                        " String(cs), JSON.stringify(cs.cssText), JSON.stringify(cs.getPropertyPriority('color')),"
                        " cs.parentRule].join('|')"),
              "true|true|[object CSSStyleDeclaration]|\"\"|\"\"|");
    EXPECT_EQ(page.eval("window.getComputedStyle === getComputedStyle"), "true");
    EXPECT_EQ(page.eval("window.getComputedStyle(document.getElementById('child')).color"), "rgb(10, 20, 30)");
}

TEST(ComputedStyle, ReadOnly) {
    Page page(kPage);
    page.eval("var cs = getComputedStyle(document.getElementById('box'));"
              "function attempt(f) { try { f(); return 'no error'; } catch (e) { return e.name + ': ' + e.message; } }");
    EXPECT_EQ(page.eval("attempt(function () { cs.setProperty('color', 'red'); })"),
              "NoModificationAllowedError: Failed to execute 'setProperty' on 'CSSStyleDeclaration': "
              "These styles are computed, and therefore the 'color' property is read-only.");
    EXPECT_EQ(page.eval("attempt(function () { cs.removeProperty('width'); })").substr(0, 27),
              "NoModificationAllowedError:");
    EXPECT_EQ(page.eval("attempt(function () { cs.backgroundColor = 'red'; })"),
              "NoModificationAllowedError: Failed to set the 'backgroundColor' property on 'CSSStyleDeclaration': "
              "These styles are computed, and therefore the 'background-color' property is read-only.");
    EXPECT_EQ(page.eval("attempt(function () { cs.cssText = 'color: red'; })").substr(0, 27),
              "NoModificationAllowedError:");
    // Nothing changed, and an expando that is not a CSS property is kept
    EXPECT_EQ(page.eval("cs.color + '|' + document.getElementById('box').getAttribute('style')"),
              "rgb(10, 20, 30)|width: 200px; margin-top: 7px");
    EXPECT_EQ(page.eval("cs.myFlag = 3; cs.myFlag"), "3");
}

TEST(ComputedStyle, NonElementArgumentThrowsTypeError) {
    Page page(kPage);
    for (const char* arg : {"", "document", "{}", "null", "document.createTextNode('t')", "'box'"}) {
        EXPECT_EQ(page.eval(std::string("(function () { try { getComputedStyle(") + arg +
                            "); return 'no error'; } catch (e) { return e instanceof TypeError; } })()"),
                  "true") << arg;
    }
}

TEST(ComputedStyle, DetachedElementReadsEmpty) {
    Page page(kPage);
    EXPECT_EQ(page.eval("var d = document.createElement('div'); d.style.width = '10px';"
                        "var cs = getComputedStyle(d); JSON.stringify([cs.width, cs.length, cs.item(0)])"),
              "[\"\",0,\"\"]");
    // Taken out of the document after the style object was made
    EXPECT_EQ(page.eval("var p = document.getElementById('plain'); var pcs = getComputedStyle(p);"
                        "var before = pcs.display; p.remove(); before + '|' + JSON.stringify(pcs.display) + '|' + pcs.length"),
              "block|\"\"|0");
    // Back in: styled again
    EXPECT_EQ(page.eval("document.body.appendChild(p); pcs.display"), "block");
}

TEST(ComputedStyle, PseudoElementArgument) {
    Page page(kPage);
    // null, "" and a value without a colon mean the element itself
    EXPECT_EQ(page.eval("var box = document.getElementById('box');"
                        "[getComputedStyle(box, null).width, getComputedStyle(box, '').width,"
                        " getComputedStyle(box, 'before').width].join('|')"),
              "200px|200px|200px");
    // Not a pseudo-element: an empty declaration
    EXPECT_EQ(page.eval("[getComputedStyle(box, '::nope').length, getComputedStyle(box, ':hover').length,"
                        " getComputedStyle(box, ':marker').length].join('|')"), "0|0|0");
}

const char* kPseudoPage = R"HTML(<!DOCTYPE html><html><head><style>
#box { color: rgb(10, 20, 30); font-size: 20px; width: 300px }
#box::before { content: '\2192  '; color: rgb(200, 0, 0); padding-left: 1em }
#box:after { content: "end"; display: block; margin-top: 5px }
.tip::after { content: attr(data-tip) !important; }
.tip::after { content: "lost"; background-color: #0000ff }
p::before, li::before { content: counter(item) ". " }
#box::first-line { font-weight: 700 }
div:hover::before { color: rgb(0, 0, 1) }
</style></head><body>
<div id="box" style="color: rgb(1, 1, 1)">text</div>
<span class="tip" id="tip" data-tip="hi">t</span>
<p id="para">p</p>
<b id="plain">b</b>
</body></html>)HTML";

TEST(ComputedStyle, PseudoElementsTakeTheirOwnRules) {
    Page page(kPseudoPage);
    page.eval("var box = document.getElementById('box'); var b = getComputedStyle(box, '::before');"
              "var a = getComputedStyle(box, '::after')");
    // Their own rules, inline by default, inheriting from the element (whose
    // style attribute does not reach them)
    EXPECT_EQ(page.eval("[b.content, b.color, b.display, b.fontSize, b.paddingLeft].join('|')"),
              "\"\u2192 \"|rgb(200, 0, 0)|inline|20px|20px");
    EXPECT_EQ(page.eval("[a.content, a.color, a.display, a.marginTop, a.width].join('|')"),
              "\"end\"|rgb(1, 1, 1)|block|5px|auto");
    // Legacy one-colon argument, any case
    EXPECT_EQ(page.eval("getComputedStyle(box, ':BEFORE').color"), "rgb(200, 0, 0)");
    EXPECT_EQ(page.eval("getComputedStyle(box, '::first-line').fontWeight"), "700");
    // The element's own style is untouched by the pseudo-element rules
    EXPECT_EQ(page.eval("var cs = getComputedStyle(box); [cs.color, cs.display, cs.content].join('|')"),
              "rgb(1, 1, 1)|block|normal");
}

TEST(ComputedStyle, PseudoElementCascade) {
    Page page(kPseudoPage);
    // !important beats a later rule; the later rule still gives the background
    EXPECT_EQ(page.eval("var t = getComputedStyle(document.getElementById('tip'), '::after');"
                        "t.content + '|' + t.backgroundColor"), "attr(data-tip)|rgb(0, 0, 255)");
    // A selector list
    EXPECT_EQ(page.eval("getComputedStyle(document.getElementById('para'), '::before').content"),
              "counter(item) \". \"");
    // No rule: content computes to none on ::before/::after, normal elsewhere
    EXPECT_EQ(page.eval("var p = document.getElementById('plain');"
                        "[getComputedStyle(p, '::before').content, getComputedStyle(p, '::after').content,"
                        " getComputedStyle(p, '::before').display].join('|')"), "none|none|inline");
    // The cascade follows class changes
    EXPECT_EQ(page.eval("var pcs = getComputedStyle(p, '::after'); p.className = 'tip'; pcs.content"),
              "attr(data-tip)");
}

TEST(ComputedStyle, PseudoElementSelectorsDoNotMatchTheElement) {
    Page page(kPseudoPage);
    // #box::before's padding and color stay on the pseudo-element
    EXPECT_EQ(page.eval("var cs = getComputedStyle(document.getElementById('box'));"
                        "cs.paddingLeft + '|' + cs.marginTop"), "0px|0px");
}

TEST(ComputedStyle, ReadsFollowStyleChanges) {
    Page page(kPage);
    page.eval("var box = document.getElementById('box'); var child = document.getElementById('child');"
              "var cs = getComputedStyle(box); var ccs = getComputedStyle(child)");
    EXPECT_EQ(page.eval("cs.width"), "200px");
    // The same object is live
    EXPECT_EQ(page.eval("box.style.width = '250px'; cs.width"), "250px");
    EXPECT_EQ(page.eval("box.removeAttribute('style'); cs.width + '|' + cs.marginTop"), "120px|0px");
    EXPECT_EQ(page.eval("child.className = 'faded'; ccs.opacity + '|' + ccs.backgroundColor"),
              "0.5|rgba(255, 0, 0, 0.5)");
    // Inherited values follow the parent
    EXPECT_EQ(page.eval("box.style.color = 'rgb(1, 2, 3)'; ccs.color"), "rgb(1, 2, 3)");
    // The flex properties are there for every element, the shorthands too
    EXPECT_EQ(page.eval("var before = cs.flexDirection; box.className = 'flex';"
                        "[before, cs.display, cs.flexDirection, cs.flexFlow, cs.flex].join('|')"),
              "row|flex|column|column nowrap|0 1 auto");
}

TEST(ComputedStyle, WithoutAStyleSourceValuesAreEmpty) {
    Page page(kPage, false);
    EXPECT_EQ(page.eval("var cs = getComputedStyle(document.getElementById('box'));"
                        "JSON.stringify([cs.width, cs.getPropertyValue('color'), cs.length])"),
              "[\"\",\"\",0]");
}

TEST(ComputedStyle, BorderStyleAndUnstyledWidths) {
    Page page(kPage);
    page.eval("var box = document.getElementById('box'); var cs = getComputedStyle(box)");
    EXPECT_EQ(page.eval("box.style.border = '2px dashed red'; [cs.borderTopWidth, cs.borderTopStyle].join(' ')"),
              "2px dashed");
    // A border without a style has no width (CSS Backgrounds 3 §3.3)
    EXPECT_EQ(page.eval("box.style.border = ''; box.style.borderWidth = '3px'; cs.borderTopWidth"), "0px");
    EXPECT_EQ(page.eval("box.style.borderStyle = 'dotted solid'; [cs.borderTopStyle, cs.borderRightStyle,"
                        " cs.borderBottomStyle, cs.borderLeftStyle, cs.borderTopWidth].join(' ')"),
              "dotted solid dotted solid 3px");
    // The shorthand's omitted width is medium
    EXPECT_EQ(page.eval("box.removeAttribute('style'); box.style.border = 'solid'; cs.borderLeftWidth"), "3px");
    EXPECT_EQ(page.eval("box.style.borderLeftStyle = 'none'; [cs.borderLeftWidth, cs.borderRightWidth].join(' ')"),
              "0px 3px");
}

TEST(ComputedStyle, InsetSetsAllFourOffsets) {
    Page page(kPage);
    page.eval("var box = document.getElementById('box'); var cs = getComputedStyle(box);"
              "box.style.position = 'absolute'");
    auto offsets = [&](const char* inset) {
        return page.eval(std::string("box.style.inset = '") + inset +
                         "'; [cs.top, cs.right, cs.bottom, cs.left].join(' ')");
    };
    EXPECT_EQ(offsets("0"), "0px 0px 0px 0px");
    EXPECT_EQ(offsets("1px 2px"), "1px 2px 1px 2px");
    EXPECT_EQ(offsets("1px 2px 3px"), "1px 2px 3px 2px");
    EXPECT_EQ(offsets("1px 2px 3px 4px"), "1px 2px 3px 4px");
    EXPECT_EQ(page.eval("box.style.inset = ''; box.style.insetInline = '5px 6px';"
                        "[cs.left, cs.right].join(' ')"), "5px 6px");
}

TEST(ComputedStyle, PercentageBorderRadiusIsKept) {
    Page page(kPage);
    page.eval("var box = document.getElementById('box'); var cs = getComputedStyle(box)");
    EXPECT_EQ(page.eval("box.style.borderRadius = '50%'; cs.borderRadius"), "50%");
    EXPECT_EQ(page.eval("box.style.borderRadius = '8px'; cs.borderRadius"), "8px");
}

TEST(ComputedStyle, LetterSpacingParsesAndInherits) {
    Page page(kPage);
    page.eval("var box = document.getElementById('box'); var child = document.getElementById('child');"
              "var cs = getComputedStyle(box); var ccs = getComputedStyle(child)");
    EXPECT_EQ(page.eval("box.style.letterSpacing = '1.5px'; cs.letterSpacing + '|' + ccs.letterSpacing"),
              "1.5px|1.5px");
    EXPECT_EQ(page.eval("box.style.letterSpacing = 'normal'; cs.letterSpacing"),
              page.eval("box.style.letterSpacing = ''; cs.letterSpacing"));
}

// ---------------------------------------------------------------------------
// Animations origin: CSS animations' end states and element.animate()
// ---------------------------------------------------------------------------

namespace {

const char* kAnimationPage = R"(<!DOCTYPE html><html><head><style>
@keyframes fadeUp { from { opacity: 0 } 50% { color: rgb(1, 2, 3) } to { opacity: 1; color: rgb(120, 200, 255) } }
@keyframes "quoted" { 0%, 100% { opacity: 0.25 } }
.e { opacity: 0; animation: fadeUp 0.3s ease-out forwards }
.inf { opacity: 0; animation: fadeUp 2s infinite both }
.none { opacity: 0; animation: fadeUp 0.2s }
.long { opacity: 0; animation-name: fadeUp; animation-duration: 0.2s; animation-fill-mode: both }
.rev { opacity: 0.5; animation: fadeUp 1s 2 alternate forwards }
.imp { opacity: 0.3 !important; animation: fadeUp 1s forwards }
.q { opacity: 0; animation: quoted 1s forwards }
</style></head><body>
<div id="e" class="e">e</div><div id="inf" class="inf">i</div><div id="none" class="none">n</div>
<div id="long" class="long">l</div><div id="rev" class="rev">r</div><div id="imp" class="imp">m</div>
<div id="q" class="q">q</div>
<div id="w" style="opacity: 0">w</div>
</body></html>)";

}  // namespace

TEST(Animations, FinishedFillingCssAnimationsKeepTheirEndKeyframe) {
    Page page(kAnimationPage);
    auto op = [&](const char* id) { return page.eval(std::string("getComputedStyle(document.getElementById('") + id + "')).opacity"); };
    EXPECT_EQ(op("e"), "1");
    EXPECT_EQ(page.eval("getComputedStyle(document.getElementById('e')).color"), "rgb(120, 200, 255)");
    EXPECT_EQ(op("long"), "1");       // the longhands
    EXPECT_EQ(op("q"), "0.25");       // a quoted name, a selector list
    // An infinite animation never ends; fill-mode none drops the effect
    EXPECT_EQ(op("inf"), "0");
    EXPECT_EQ(op("none"), "0");
    // Two alternate iterations end where the first began: the from keyframe
    EXPECT_EQ(op("rev"), "0");
    // !important beats the animations origin
    EXPECT_EQ(op("imp"), "0.3");
}

TEST(Animations, ElementAnimateAppliesItsEffectWithoutTouchingTheStyleAttribute) {
    Page page(kAnimationPage);
    page.eval("var w = document.getElementById('w');"
              "var a = w.animate([{opacity: 0}, {opacity: 1}], {duration: 1000, fill: 'forwards'});"
              "a.pause(); a.currentTime = 500;");
    EXPECT_EQ(page.eval("getComputedStyle(w).opacity"), "0.5");
    EXPECT_EQ(page.eval("a.playState + '|' + w.getAnimations().length + '|' + document.getAnimations().length"), "paused|1|1");
    page.eval("a.finish()");
    EXPECT_EQ(page.eval("a.playState + '|' + getComputedStyle(w).opacity + '|' + w.getAttribute('style')"),
              "finished|1|opacity: 0");
    page.eval("a.cancel()");
    EXPECT_EQ(page.eval("a.playState + '|' + getComputedStyle(w).opacity + '|' + w.getAnimations().length"), "idle|0|0");
}

TEST(Animations, TimingAndKeyframesAreValidatedAndInterpolated) {
    Page page(kAnimationPage);
    page.eval("var w = document.getElementById('w');"
              "var a = w.animate({opacity: [0, 1], color: ['#ff0000', 'rgb(0, 0, 255)']},"
              "                  {duration: 1000, delay: 100, iterations: 2, direction: 'alternate'});"
              "a.pause();");
    // In the delay, with fill auto (none): no effect
    page.eval("a.currentTime = 50");
    EXPECT_EQ(page.eval("getComputedStyle(w).opacity"), "0");
    // Second iteration, alternate: running backwards
    page.eval("a.currentTime = 1100 + 250");
    EXPECT_EQ(page.eval("getComputedStyle(w).opacity"), "0.75");
    EXPECT_EQ(page.eval("a.effect.getComputedTiming().currentIteration + '|' + a.effect.getComputedTiming().activeDuration"), "1|2000");
    page.eval("a.currentTime = 600");
    EXPECT_EQ(page.eval("getComputedStyle(w).color"), "rgb(128, 0, 128)");
    // Invalid input throws TypeError
    EXPECT_EQ(page.eval("var r = []; ["
                        " function () { w.animate([{opacity: 1, offset: 0.8}, {opacity: 0, offset: 0.2}], 10) },"
                        " function () { w.animate([{opacity: 1}], {duration: -1}) },"
                        " function () { w.animate([{opacity: 1}], {easing: 'bogus'}) }"
                        "].forEach(function (f) { try { f(); r.push('ok') } catch (e) { r.push(e.name) } }); r.join(',')"),
              "TypeError,TypeError,TypeError");
    EXPECT_EQ(page.eval("typeof Animation + typeof KeyframeEffect + typeof document.timeline.currentTime"),
              "functionfunctionnumber");
}

// ---------------------------------------------------------------------------
// Transforms in getComputedStyle, paint-only style changes, CSS animations
// and transitions over time
// ---------------------------------------------------------------------------

#include "css/css_animations.hpp"

namespace {

const char* kTransformPage = R"(<!DOCTYPE html><html><head><style>
#t { transform: rotate(90deg) translateX(10px); transform-origin: left top }
#i { translate: 0 100%; scale: 1.5 }
@keyframes slide { from { transform: translateX(0) } to { transform: translateX(200px) } }
@keyframes fade { 50% { opacity: 0.5 } }
#a { animation: slide 1s linear 2 alternate both }
#f { animation: fade 2s linear infinite }
#tr { transition: opacity 1s linear, background-color 1s linear; opacity: 1; background-color: rgb(0, 0, 0) }
#tr.on { opacity: 0; background-color: rgb(200, 100, 0) }
</style></head><body>
<div id="t">t</div><div id="i">i</div><div id="n" style="color: red">n</div>
<div id="a">a</div><div id="f">f</div><div id="tr">tr</div>
</body></html>)";

}  // namespace

TEST(Transforms, ComputedTransformIsAMatrix) {
    Page page(kTransformPage);
    auto cs = [&](const char* id, const char* prop) {
        return page.eval(std::string("getComputedStyle(document.getElementById('") + id + "'))." + prop);
    };
    EXPECT_EQ(cs("t", "transform"), "matrix(0, 1, -1, 0, 0, 10)");
    EXPECT_EQ(cs("t", "transformOrigin"), "left top");
    EXPECT_EQ(cs("n", "transform"), "none");
    EXPECT_EQ(cs("n", "translate"), "none");
    // The individual properties stay as declared; transform does not include them
    EXPECT_EQ(cs("i", "translate"), "0 100%");
    EXPECT_EQ(cs("i", "scale"), "1.5");
    EXPECT_EQ(cs("i", "transform"), "none");
    page.eval("document.getElementById('n').style.transform = 'translate(5px, 6px)'");
    EXPECT_EQ(cs("n", "transform"), "matrix(1, 0, 0, 1, 5, 6)");
}

TEST(Transforms, OpacityAndTransformWritesArePaintOnly) {
    Page page(kTransformPage);
    std::vector<DOMElement*> heard;
    setPaintOnlyChangeListener([&](DOMElement* e) {
        heard.push_back(e);
        page.css->invalidate(e);
    });
    takePaintOnlyChanges();
    uint64_t before = domMutationVersion();
    page.eval("var n = document.getElementById('n'); n.style.opacity = '0.25'; n.style.transform = 'scale(2)';"
              "n.style.setProperty('opacity', '0.5')");
    EXPECT_EQ(domMutationVersion(), before);   // no restyle of the page
    auto changed = takePaintOnlyChanges();
    ASSERT_EQ(changed.size(), 1u);              // the element, once
    EXPECT_EQ(changed[0]->getAttribute("id"), "n");
    EXPECT_EQ(heard.size(), 3u);
    EXPECT_EQ(page.eval("n.getAttribute('style')"), "color: red; opacity: 0.5; transform: scale(2);");
    EXPECT_EQ(page.eval("getComputedStyle(n).opacity + '|' + getComputedStyle(n).transform"),
              "0.5|matrix(2, 0, 0, 2, 0, 0)");
    // Anything else restyles as before
    page.eval("n.style.width = '10px'");
    EXPECT_NE(domMutationVersion(), before);
    // Adding the style attribute changes what [style] matches: a full change
    before = domMutationVersion();
    page.eval("document.getElementById('t').style.opacity = '0.5'");
    EXPECT_NE(domMutationVersion(), before);
    // ...unless no sheet selects on it
    EXPECT_FALSE(page.css->usesStyleAttributeSelectors());
    setStyleAttributeSelectorsInUse(false);
    before = domMutationVersion();
    page.eval("document.getElementById('i').style.transform = 'scale(3)'");
    EXPECT_EQ(domMutationVersion(), before);
    setStyleAttributeSelectorsInUse(true);
    page.css->addStyleSheet("div[style*=red] { color: blue }", StyleOrigin::Author);
    EXPECT_TRUE(page.css->usesStyleAttributeSelectors());
    setPaintOnlyChangeListener(nullptr);
    takePaintOnlyChanges();
    // Without a listener, paint-only writes restyle like any other
    before = domMutationVersion();
    page.eval("n.style.opacity = '0.75'");
    EXPECT_NE(domMutationVersion(), before);
}

TEST(CssAnimations, EasingAndInterpolation) {
    EXPECT_DOUBLE_EQ(cssEasing("linear", 0.3), 0.3);
    EXPECT_NEAR(cssEasing("ease", 0.5), 0.8024, 1e-3);
    EXPECT_NEAR(cssEasing("cubic-bezier(0.4, 0, 0.2, 1)", 0.5), 0.7755, 1e-3);
    EXPECT_DOUBLE_EQ(cssEasing("steps(4, end)", 0.3), 0.25);
    EXPECT_DOUBLE_EQ(cssEasing("steps(4, start)", 0.3), 0.5);
    EXPECT_DOUBLE_EQ(cssEasing("step-end", 0.99), 0.0);
    EXPECT_DOUBLE_EQ(cssTimeMs("0.3s"), 300);
    EXPECT_DOUBLE_EQ(cssTimeMs("150ms"), 150);
    EXPECT_EQ(interpolateCssValue("width", "10px", "30px", 0.5), "20px");
    EXPECT_EQ(interpolateCssValue("transform", "translateX(0)", "translateX(200px)", 0.25), "translateX(50px)");
    // A perspective comes from infinitely far away, not from 0px
    EXPECT_EQ(interpolateCssValue("transform", "none", "perspective(500px) rotateY(20deg)", 0.5),
              "perspective(1000px) rotatey(10deg)");
    EXPECT_EQ(interpolateCssValue("transform", "perspective(500px) rotateX(0deg)", "perspective(500px) rotateX(40deg)", 0.5),
              "perspective(500px) rotateX(20deg)");
    EXPECT_EQ(interpolateCssValue("transform", "none", "translate(10px, 20%) scale(3)", 0.5),
              "translate(5px, 10%) scale(2)");
    EXPECT_EQ(interpolateCssValue("color", "rgb(0, 0, 0)", "rgb(200, 100, 0)", 0.5), "rgba(100, 50, 0, 1)");
    // Premultiplied: fading in from transparent keeps the target colour
    EXPECT_EQ(interpolateCssValue("background-color", "rgba(0, 0, 0, 0)", "rgb(200, 0, 0)", 0.5),
              "rgba(200, 0, 0, 0.5)");
    // Different shapes flip at the midpoint
    EXPECT_EQ(interpolateCssValue("display", "block", "none", 0.4), "block");
    EXPECT_EQ(interpolateCssValue("display", "block", "none", 0.6), "none");
}

TEST(CssAnimations, AnimationsRunOverTimeAndSendTheirEvents) {
    setCssAnimationsDriven(true);
    {
        Page page(kTransformPage);
        DOMElement* a = page.doc->getElementById("a");
        DOMElement* f = page.doc->getElementById("f");
        CSSAnimationController controller;
        controller.update(page.doc.get(), page.css->resolver(), 1000);
        controller.tick(1250);
        EXPECT_EQ(a->cssAnimationStyle(), "transform: translateX(50px);");
        // 50% of fade is 0.5; the implicit 0% and 100% are the element's own 1
        EXPECT_EQ(f->cssAnimationStyle(), "opacity: 0.875;");
        controller.tick(2500);   // second iteration, alternate: back from the end
        EXPECT_EQ(a->cssAnimationStyle(), "transform: translateX(100px);");
        controller.tick(3500);   // finished, fill both: where the last iteration ends
        EXPECT_EQ(a->cssAnimationStyle(), "transform: translateX(0px);");
        std::vector<std::string> events;
        for (const auto& e : controller.takeEvents())
            if (e.target == a) events.push_back(e.type + ":" + e.name);
        EXPECT_EQ(events, (std::vector<std::string>{"animationstart:slide", "animationiteration:slide",
                                                    "animationend:slide"}));
        // The cascade applies the animated values (the animations origin)
        page.css->computeStyles();
        EXPECT_EQ(page.eval("getComputedStyle(document.getElementById('f')).opacity"), "0.75");
        controller.tick(4000);   // fade: 3000 ms in, half way through its second cycle
        page.css->computeStyles();
        EXPECT_EQ(page.eval("getComputedStyle(document.getElementById('f')).opacity"), "0.5");
        // Removing the animation drops its values
        page.eval("document.getElementById('a').style.animation = 'none'");
        page.css->computeStyles();
        controller.update(page.doc.get(), page.css->resolver(), 4100);
        controller.tick(4100);
        EXPECT_EQ(a->cssAnimationStyle(), "");
    }
    setCssAnimationsDriven(false);
}

// GitHub, ASan: an event queued for an element that a timer then removed was
// fired at freed memory
TEST(CssAnimations, ADestroyedElementsQueuedEventsAreDropped) {
    setCssAnimationsDriven(true);
    {
        Page page(kTransformPage);
        DOMElement* a = page.doc->getElementById("a");
        DOMElement* f = page.doc->getElementById("f");
        CSSAnimationController controller;
        setElementDestroyedListener([&](DOMElement* element) { controller.forget(element); });
        controller.update(page.doc.get(), page.css->resolver(), 1000);
        controller.tick(1250);   // animationstart for both
        ASSERT_EQ(controller.queuedEvents(), 2u);
        CSSAnimationEvent event;
        ASSERT_TRUE(controller.nextEvent(event));
        // Its listener removes the other one, for good
        DOMElement* other = event.target == a ? f : a;
        DOMElement* fired = event.target;
        other->parentNode()->removeChild(other).reset();
        EXPECT_FALSE(controller.nextEvent(event));
        EXPECT_EQ(event.target, fired);
        setElementDestroyedListener(nullptr);
    }
    setCssAnimationsDriven(false);
}

TEST(CssAnimations, TransitionsStartFromTheOldValue) {
    setCssAnimationsDriven(true);
    {
        Page page(kTransformPage);
        DOMElement* tr = page.doc->getElementById("tr");
        CSSAnimationController controller;
        controller.update(page.doc.get(), page.css->resolver(), 0);
        controller.tick(0);
        EXPECT_EQ(tr->cssAnimationStyle(), "");   // nothing changed yet
        page.eval("document.getElementById('tr').className = 'on'");
        page.css->computeStyles();
        controller.update(page.doc.get(), page.css->resolver(), 1000);
        controller.tick(1500);
        EXPECT_EQ(tr->cssAnimationStyle(), "background-color: rgba(100, 50, 0, 1); opacity: 0.5;");
        // Reversed half way: back from where it is
        page.eval("document.getElementById('tr').className = ''");
        page.css->computeStyles();
        controller.update(page.doc.get(), page.css->resolver(), 1500);
        controller.tick(2000);
        EXPECT_EQ(tr->cssAnimationStyle(), "background-color: rgba(50, 25, 0, 1); opacity: 0.75;");
        controller.tick(2600);
        EXPECT_EQ(tr->cssAnimationStyle(), "");
        std::vector<std::string> events;
        for (const auto& e : controller.takeEvents())
            if (e.name == "opacity") events.push_back(e.type);
        // (the reversal cancels the transition it interrupts, CSS Transitions 2 §6.1)
        EXPECT_EQ(events, (std::vector<std::string>{"transitionrun", "transitionstart", "transitioncancel",
                                                    "transitionrun", "transitionstart", "transitionend"}));
    }
    setCssAnimationsDriven(false);
}

namespace {

const char* kFollowPage = R"(<!DOCTYPE html><html><head><style>
#o { transition: opacity 1s linear; opacity: 1; width: 10px }
#o.wide { width: 20px }
#o.on { opacity: 0 }
#z { transition: opacity 0s linear; opacity: 1 }
#z.half { opacity: 0.5 }
#z.on { opacity: 0; transition-duration: 1s }
#l { transition: all 1s linear; opacity: 1 }
#l.on { opacity: 0 }
#w { transition: width 1s linear; width: 50vw }
#e { transition: width 1s linear; width: 2em; font-size: 10px }
#e.on { font-size: 20px }
@keyframes fade { 50% { opacity: 0.5 } }
#f { animation: fade 2s linear infinite }
</style></head><body>
<div id="o">o</div><div id="z">z</div><div id="l">l</div><div id="w">w</div><div id="e">e</div><div id="f">f</div>
</body></html>)";

/// Restyles the page and lets the controller follow it, as a relayout does
void follow(Page& page, CSSAnimationController& controller, double nowMs) {
    page.css->computeStyles();
    controller.update(page.doc.get(), page.css->resolver(), nowMs);
    controller.tick(nowMs);
}

}  // namespace

// Updates that change nothing, or other properties, neither start nor
// disturb a transition; the next change still starts from the old value
TEST(CssAnimations, UpdatesWithoutAChangeLeaveTransitionsAlone) {
    setCssAnimationsDriven(true);
    {
        Page page(kFollowPage);
        DOMElement* o = page.doc->getElementById("o");
        DOMElement* l = page.doc->getElementById("l");
        CSSAnimationController controller;
        follow(page, controller, 0);
        follow(page, controller, 100);
        page.eval("document.getElementById('o').className = 'wide'");
        follow(page, controller, 200);
        EXPECT_EQ(o->cssAnimationStyle(), "");
        page.eval("document.getElementById('o').className = 'wide on'; document.getElementById('l').className = 'on'");
        page.css->computeStyles();
        controller.update(page.doc.get(), page.css->resolver(), 1000);
        // Once more before its first frame
        controller.update(page.doc.get(), page.css->resolver(), 1000);
        controller.tick(1250);
        EXPECT_EQ(o->cssAnimationStyle(), "opacity: 0.75;");
        EXPECT_EQ(l->cssAnimationStyle(), "opacity: 0.75;");
        follow(page, controller, 1500);
        EXPECT_EQ(o->cssAnimationStyle(), "opacity: 0.5;");
        EXPECT_EQ(l->cssAnimationStyle(), "opacity: 0.5;");
        controller.tick(2100);
        follow(page, controller, 2200);
        follow(page, controller, 2300);
        EXPECT_EQ(o->cssAnimationStyle(), "");
        EXPECT_EQ(l->cssAnimationStyle(), "");
        std::vector<std::string> events;
        for (const auto& e : controller.takeEvents())
            if (e.target == o) events.push_back(e.type + ":" + e.name);
        EXPECT_EQ(events, (std::vector<std::string>{"transitionrun:opacity", "transitionstart:opacity",
                                                    "transitionend:opacity"}));
    }
    setCssAnimationsDriven(false);
}

// Changes while transitions take no time start none, and are the old value
// of the change that does
TEST(CssAnimations, TransitionsWithoutADurationKeepTheOldValue) {
    setCssAnimationsDriven(true);
    {
        Page page(kFollowPage);
        DOMElement* z = page.doc->getElementById("z");
        CSSAnimationController controller;
        follow(page, controller, 0);
        page.eval("document.getElementById('z').className = 'half'");
        follow(page, controller, 500);
        EXPECT_EQ(z->cssAnimationStyle(), "");
        page.eval("document.getElementById('z').className = 'on'");
        follow(page, controller, 1000);
        controller.tick(1500);
        EXPECT_EQ(z->cssAnimationStyle(), "opacity: 0.25;");
    }
    setCssAnimationsDriven(false);
}

// An element that comes back from display: none has no old value
TEST(CssAnimations, NoTransitionOutOfDisplayNone) {
    setCssAnimationsDriven(true);
    {
        Page page(kFollowPage);
        DOMElement* o = page.doc->getElementById("o");
        CSSAnimationController controller;
        follow(page, controller, 0);
        page.eval("document.getElementById('o').style.display = 'none'");
        follow(page, controller, 100);
        page.eval("document.getElementById('o').style.display = ''; document.getElementById('o').className = 'on'");
        follow(page, controller, 200);
        controller.tick(700);
        EXPECT_EQ(o->cssAnimationStyle(), "");
        page.eval("document.getElementById('o').className = ''");
        follow(page, controller, 1000);
        controller.tick(1500);
        EXPECT_EQ(o->cssAnimationStyle(), "opacity: 0.5;");
    }
    setCssAnimationsDriven(false);
}

// The old value of a length in vw is that of the viewport it was seen in
TEST(CssAnimations, ViewportLengthsTransitionWhenTheViewportChanges) {
    setCssAnimationsDriven(true);
    const MediaEnvironment before = mediaEnvironment();
    MediaEnvironment env = before;
    env.width = 1000;
    setMediaEnvironment(env);
    {
        Page page(kFollowPage);
        DOMElement* w = page.doc->getElementById("w");
        CSSAnimationController controller;
        follow(page, controller, 0);
        env.width = 800;
        setMediaEnvironment(env);
        follow(page, controller, 1000);
        controller.tick(1500);
        EXPECT_EQ(w->cssAnimationStyle(), "width: 450px;");
    }
    setMediaEnvironment(before);
    setCssAnimationsDriven(false);
}

// A length in em changes with the font size, though it is declared the same
TEST(CssAnimations, FontRelativeLengthsTransitionWithTheFontSize) {
    setCssAnimationsDriven(true);
    {
        Page page(kFollowPage);
        DOMElement* e = page.doc->getElementById("e");
        CSSAnimationController controller;
        follow(page, controller, 0);
        page.eval("document.getElementById('e').className = 'on'");
        follow(page, controller, 1000);
        controller.tick(1500);
        EXPECT_EQ(e->cssAnimationStyle(), "width: 30px;");
    }
    setCssAnimationsDriven(false);
}

// A new @keyframes rule changes a running animation whose element keeps its style
TEST(CssAnimations, ReplacedKeyframesReachARunningAnimation) {
    setCssAnimationsDriven(true);
    {
        Page page(kFollowPage);
        DOMElement* f = page.doc->getElementById("f");
        CSSAnimationController controller;
        follow(page, controller, 0);
        controller.tick(500);
        EXPECT_EQ(f->cssAnimationStyle(), "opacity: 0.75;");
        page.css->addStyleSheet("@keyframes fade { 50% { opacity: 0 } }", StyleOrigin::Author);
        follow(page, controller, 500);
        EXPECT_EQ(f->cssAnimationStyle(), "opacity: 0.5;");
    }
    setCssAnimationsDriven(false);
}

// What getAnimations() gives for the engine's own animations, and what its
// objects do to them
TEST(CssAnimations, ScriptsReadAndControlThem) {
    setCssAnimationsDriven(true);
    {
        Page page(kTransformPage);
        CSSAnimationController controller;
        double now = 0;
        page.script->setCssAnimations(&controller, [&now] { return now; });
        controller.update(page.doc.get(), page.css->resolver(), 0);
        page.eval("document.getElementById('tr').className = 'on'");
        page.css->computeStyles();
        controller.update(page.doc.get(), page.css->resolver(), now = 1000);
        controller.tick(now = 1250);
        // Transitions first, by property; then animations in tree order
        EXPECT_EQ(page.eval("var all = document.getAnimations(), tr = document.getElementById('tr'), t = tr.getAnimations();"
                            "all.map(function (a) { return a.transitionProperty || a.animationName; }).join()"),
                  "background-color,opacity,slide,fade");
        EXPECT_EQ(page.eval("[t.length, t[1] === all[1], t[1] instanceof CSSTransition, all[2] instanceof CSSAnimation, t[1] instanceof Animation,"
                            " t[1].playState, t[1].currentTime, t[1].effect.target === tr, all[2].effect.getTiming().iterations].join()"),
                  "2,true,true,true,true,running,250,true,2");
        // Twice as fast from here: 250 + 2 * 125 ms of a second
        page.eval("t[1].playbackRate = 2");
        controller.tick(now = 1375);
        EXPECT_EQ(page.eval("t[1].currentTime + '|' + getComputedStyle(tr).opacity"), "500|0.5");
        // A script's pause outlives the next style pass
        page.eval("all[3].pause()");
        controller.update(page.doc.get(), page.css->resolver(), now = 1400);
        controller.tick(now = 1900);
        EXPECT_EQ(page.eval("all[3].playState + all[3].currentTime"), "paused1375");
        // Its end is known after it left the engine
        EXPECT_EQ(page.eval("t[1].playState + t[1].currentTime + tr.getAnimations().length"), "finished10001");
        // finish() and cancel()
        page.eval("all[2].finish(); all[3].cancel()");
        EXPECT_EQ(page.eval("all[2].playState + all[2].currentTime + all[3].playState + all[3].currentTime"), "finished2000idlenull");
        controller.update(page.doc.get(), page.css->resolver(), now = 1950);
        EXPECT_EQ(page.eval("document.getElementById('f').getAnimations().length"), "0") << "a cancelled one does not come back";
        page.script->setCssAnimations(nullptr, nullptr);
    }
    setCssAnimationsDriven(false);
}

// play(), reverse() and updatePlaybackRate() take effect with the next frame
// (Web Animations 1 §4.4; the values are Chrome's)
TEST(Animations, PlayIsPendingUntilTheNextFrame) {
    Page page(kAnimationPage);
    EXPECT_EQ(page.eval("var a = document.getElementById('w').animate([{opacity: 0}, {opacity: 1}], 400);"
                        "function st() { return [a.playState, a.pending, a.currentTime, a.startTime === null, a.playbackRate].join(); } st()"),
              "running,true,0,true,1");
    EXPECT_EQ(page.eval("a.updatePlaybackRate(2); a.playbackRate = 2; a.reverse(); st()"), "running,true,400,true,2");
    page.script->runAnimationFrames();
    EXPECT_EQ(page.eval("[a.playState, a.pending, a.startTime === null, a.playbackRate].join()"), "running,false,false,-2");
    EXPECT_EQ(page.eval("a.pause(); a.currentTime = 100; a.updatePlaybackRate(1); a.finish(); st()"), "finished,false,400,false,1");
    page.eval("a.cancel()");
}

// linear() with stop positions (CSS Easing 2 §2): what spring easings of
// animation libraries are written as
TEST(CssAnimations, LinearEasingHonoursStopPositions) {
    EXPECT_DOUBLE_EQ(cssEasing("linear(0, 1)", 0.3), 0.3);
    EXPECT_DOUBLE_EQ(cssEasing("linear(0, 0.5 25%, 1)", 0.25), 0.5);
    EXPECT_DOUBLE_EQ(cssEasing("linear(0, 0.5 25%, 1)", 0.625), 0.75);
    // Two positions on one stop: a flat stretch
    EXPECT_DOUBLE_EQ(cssEasing("linear(0, 1 50% 75%, 0)", 0.6), 1.0);
    EXPECT_DOUBLE_EQ(cssEasing("linear(0, 1 50% 75%, 0)", 0.875), 0.5);
    // Stops without a position are spread evenly; overshoot is kept
    EXPECT_DOUBLE_EQ(cssEasing("linear(0, 1.5, 1)", 0.5), 1.5);
    EXPECT_DOUBLE_EQ(cssEasing("linear(0, 1.5, 1)", 0.25), 0.75);
    // Past the ends the first and last segments go on
    EXPECT_DOUBLE_EQ(cssEasing("linear(0, 1)", 1.5), 1.5);
    // Not valid: linear
    EXPECT_DOUBLE_EQ(cssEasing("linear(0)", 0.3), 0.3);
    EXPECT_DOUBLE_EQ(cssEasing("linear(0 x, 1)", 0.3), 0.3);
}

// Transform lists that do not match go by their decomposed matrices (a
// rotation turns instead of collapsing), translate/rotate/scale take none
// as their identity, and visibility stays visible on the way
TEST(CssAnimations, MismatchedTransformsIndividualPropertiesAndVisibility) {
    EXPECT_EQ(interpolateCssValue("transform", "translateX(100px)", "rotate(90deg) translateX(100px)", 0.5),
              "matrix(0.707107, 0.707107, -0.707107, 0.707107, 50, 50)");
    EXPECT_EQ(interpolateCssValue("transform", "matrix(1, 0, 0, 1, 0, 0)", "rotate(90deg)", 0.5),
              "matrix(0.707107, 0.707107, -0.707107, 0.707107, 0, 0)");
    // A list that is the start of the other is padded with identity functions
    EXPECT_EQ(interpolateCssValue("transform", "scale(1)", "scale(3) translateX(40px)", 0.5),
              "scale(2) translatex(20px)");
    EXPECT_EQ(interpolateCssValue("translate", "none", "10px 20%", 0.5), "5px 10%");
    EXPECT_EQ(interpolateCssValue("rotate", "90deg", "none", 0.5), "45deg");
    EXPECT_EQ(interpolateCssValue("scale", "none", "3 2", 0.5), "2 1.5");
    EXPECT_EQ(interpolateCssValue("visibility", "hidden", "visible", 0.1), "visible");
    EXPECT_EQ(interpolateCssValue("visibility", "visible", "hidden", 0.9), "visible");
    EXPECT_EQ(interpolateCssValue("visibility", "visible", "hidden", 1), "hidden");
    EXPECT_EQ(interpolateCssValue("visibility", "hidden", "collapse", 0.4), "hidden");
}

namespace {

const char* kTransitionPage = R"(<!DOCTYPE html><html><head><style>
#r { transition: transform 1s linear; transform: rotate(0deg) }
#r.on { transform: rotate(180deg) }
#p { transition: transform 1s linear; transform: translate(-100%) }
#p.on { transform: translate(0%) }
#v { transition: opacity 1s linear, visibility 1s linear; opacity: 1; visibility: visible }
#v.on { opacity: 0; visibility: hidden }
@keyframes spin { to { transform: rotate(360deg) } }
#s { animation: spin 4s linear infinite }
</style></head><body>
<div id="r">r</div><div id="p">p</div><div id="v">v</div><div id="s">s</div>
</body></html>)";

}  // namespace

// A transition of transform runs between the declared lists, not between
// the matrices getComputedStyle shows: half way to rotate(180deg) is a
// quarter turn (the two matrices would meet in a flattened box), and
// percentages stay percentages of the box
TEST(CssAnimations, TransformTransitionsKeepTheirFunctionLists) {
    setCssAnimationsDriven(true);
    {
        Page page(kTransitionPage);
        DOMElement* r = page.doc->getElementById("r");
        DOMElement* p = page.doc->getElementById("p");
        DOMElement* v = page.doc->getElementById("v");
        CSSAnimationController controller;
        controller.update(page.doc.get(), page.css->resolver(), 0);
        controller.tick(0);
        page.eval("['r', 'p', 'v'].forEach(function (id) { document.getElementById(id).className = 'on' })");
        page.css->computeStyles();
        controller.update(page.doc.get(), page.css->resolver(), 1000);
        controller.tick(1500);
        EXPECT_EQ(r->cssAnimationStyle(), "transform: rotate(90deg);");
        EXPECT_EQ(p->cssAnimationStyle(), "transform: translate(-50%);");
        // Fading out: the box stays visible until the transition ends
        EXPECT_EQ(v->cssAnimationStyle(), "opacity: 0.5; visibility: visible;");
        page.css->computeStyles();
        EXPECT_EQ(page.eval("getComputedStyle(document.getElementById('r')).transform"), "matrix(0, 1, -1, 0, 0, 0)");
        controller.tick(2100);
        EXPECT_EQ(r->cssAnimationStyle(), "");
        EXPECT_EQ(v->cssAnimationStyle(), "");
        std::vector<std::string> events;
        for (const auto& e : controller.takeEvents())
            if (e.target == v) events.push_back(e.type + ":" + e.name);
        std::sort(events.begin(), events.end());
        EXPECT_EQ(events, (std::vector<std::string>{"transitionend:opacity", "transitionend:visibility",
                                                    "transitionrun:opacity", "transitionrun:visibility",
                                                    "transitionstart:opacity", "transitionstart:visibility"}));
    }
    setCssAnimationsDriven(false);
}

// transitioncancel when the property stops being transitioned, and
// animationcancel when a running animation's name goes away
TEST(CssAnimations, CancelEventsForDroppedTransitionsAndAnimations) {
    setCssAnimationsDriven(true);
    {
        Page page(kTransitionPage);
        DOMElement* r = page.doc->getElementById("r");
        DOMElement* s = page.doc->getElementById("s");
        CSSAnimationController controller;
        controller.update(page.doc.get(), page.css->resolver(), 0);
        controller.tick(0);
        page.eval("document.getElementById('r').className = 'on'");
        page.css->computeStyles();
        controller.update(page.doc.get(), page.css->resolver(), 1000);
        controller.tick(1250);
        controller.takeEvents();
        page.eval("document.getElementById('r').style.transitionProperty = 'none';"
                  "document.getElementById('s').style.animationName = 'none'");
        page.css->computeStyles();
        controller.update(page.doc.get(), page.css->resolver(), 1500);
        controller.tick(1500);
        std::vector<std::string> events;
        for (const auto& e : controller.takeEvents()) {
            if (e.target != r && e.target != s) continue;
            char elapsed[32];
            std::snprintf(elapsed, sizeof elapsed, "%.2f", e.elapsedSeconds);
            events.push_back(e.type + ":" + e.name + ":" + elapsed);
        }
        std::sort(events.begin(), events.end());
        EXPECT_EQ(events, (std::vector<std::string>{"animationcancel:spin:1.50", "transitioncancel:transform:0.50"}));
        EXPECT_EQ(r->cssAnimationStyle(), "");
        EXPECT_EQ(s->cssAnimationStyle(), "");
    }
    setCssAnimationsDriven(false);
}

// element.animate(): linear() easings, transforms by function list and by
// matrix, values the engine resolves (named colours), composite add,
// pseudo-element effects, and the removal of replaced animations
TEST(Animations, LinearEasingTransformListsAndResolvedValues) {
    Page page(kAnimationPage);
    page.eval("var w = document.getElementById('w');"
              "function at(a, t) { a.pause(); a.currentTime = t; }");
    page.eval("var a = w.animate({opacity: [0, 1]}, {duration: 1000, easing: 'linear(0, 0.5 25%, 1)'}); at(a, 250);");
    EXPECT_EQ(page.eval("getComputedStyle(w).opacity"), "0.5");
    page.eval("at(a, 625)");
    EXPECT_EQ(page.eval("getComputedStyle(w).opacity"), "0.75");
    page.eval("a.cancel()");
    EXPECT_EQ(page.eval("var r = []; ['linear()', 'linear(0)', 'linear(a, 1)'].forEach(function (e) {"
                        "  try { w.animate({opacity: [0, 1]}, {easing: e}); r.push('ok') } catch (x) { r.push(x.name) } });"
                        "r.join()"),
              "TypeError,TypeError,TypeError");
    // none is the identity of the other list; a shorter list is padded
    page.eval("a = w.animate({transform: ['none', 'translateX(100px) rotate(90deg)']}, 1000); at(a, 500);");
    EXPECT_EQ(page.eval("getComputedStyle(w).transform"), "matrix(0.707107, 0.707107, -0.707107, 0.707107, 50, 0)");
    page.eval("a.cancel(); a = w.animate({transform: ['scale(1)', 'scale(3) translateX(40px)']}, 1000); at(a, 500);");
    EXPECT_EQ(page.eval("getComputedStyle(w).transform"), "matrix(2, 0, 0, 2, 40, 0)");
    // One keyframe: from the element's own value (none)
    page.eval("a.cancel(); a = w.animate({transform: 'translateX(100px)'}, 1000); at(a, 250);");
    EXPECT_EQ(page.eval("getComputedStyle(w).transform"), "matrix(1, 0, 0, 1, 25, 0)");
    // Lists that do not match: by matrix, so the box turns a quarter on the way
    page.eval("a.cancel(); a = w.animate({transform: ['matrix(1, 0, 0, 1, 0, 0)', 'rotate(90deg)']}, 1000); at(a, 500);");
    EXPECT_EQ(page.eval("getComputedStyle(w).transform"), "matrix(0.707107, 0.707107, -0.707107, 0.707107, 0, 0)");
    // Named colours are resolved by the engine before they are mixed
    page.eval("a.cancel(); a = w.animate({color: ['red', 'blue']}, 1000); at(a, 500);");
    EXPECT_EQ(page.eval("getComputedStyle(w).color"), "rgb(128, 0, 128)");
    page.eval("a.cancel(); a = w.animate({scale: ['none', '3 2'], visibility: ['hidden', 'visible']}, 1000); at(a, 500);");
    EXPECT_EQ(page.eval("getComputedStyle(w).scale + '|' + getComputedStyle(w).visibility"), "2 1.5|visible");
    page.eval("a.cancel()");
}

TEST(Animations, CompositeAddPseudoElementsAndReplacedAnimations) {
    Page page(kAnimationPage);
    page.eval("var w = document.getElementById('w');"
              "function at(a, t) { a.pause(); a.currentTime = t; }");
    // add: on top of the animation below, and of the element's own value
    page.eval("var a = w.animate({transform: ['translateX(0px)', 'translateX(100px)']}, {duration: 1000, fill: 'both'}); at(a, 500);"
              "var b = w.animate({transform: ['rotate(0deg)', 'rotate(90deg)'], opacity: [0.25, 0.25]},"
              "                  {duration: 1000, composite: 'add'}); at(b, 500);");
    EXPECT_EQ(page.eval("getComputedStyle(w).transform"), "matrix(0.707107, 0.707107, -0.707107, 0.707107, 50, 0)");
    EXPECT_EQ(page.eval("getComputedStyle(w).opacity + '|' + b.effect.composite"), "0.25|add");
    EXPECT_EQ(page.eval("try { w.animate({opacity: [0, 1]}, {composite: 'bogus'}); 'ok' } catch (e) { e.name }"), "TypeError");
    page.eval("a.cancel(); b.cancel();");
    // An effect on a pseudo-element leaves the element's own style alone
    page.eval("var p = w.animate({opacity: [0.5, 1]}, {duration: 1000, pseudoElement: '::before'}); at(p, 0);");
    EXPECT_EQ(page.eval("getComputedStyle(w).opacity + '|' + p.effect.pseudoElement"), "0|::before");
    page.eval("p.cancel()");
    // A finished animation every property of which a later one sets is removed
    page.eval("var c1 = w.animate({opacity: [0, 0.25]}, {duration: 100, fill: 'forwards'});"
              "var c2 = w.animate({opacity: [0, 0.5], width: ['0px', '10px']}, {duration: 100, fill: 'forwards'});"
              "var c3 = w.animate({opacity: [0, 0.75]}, {duration: 100, fill: 'forwards'});"
              "c1.finish(); c2.finish(); c3.finish();");
    EXPECT_EQ(page.eval("[c1.replaceState, c2.replaceState, c3.replaceState, w.getAnimations().length,"
                        " getComputedStyle(w).opacity].join()"),
              "removed,active,active,2,0.75");
    // persist() keeps one
    page.eval("var c4 = w.animate({opacity: [0, 1]}, {duration: 100, fill: 'forwards'}); c4.persist();"
              "var c5 = w.animate({opacity: [0, 1]}, {duration: 100, fill: 'forwards'}); c4.finish(); c5.finish();");
    EXPECT_EQ(page.eval("[c3.replaceState, c4.replaceState, c5.replaceState].join()"), "removed,persisted,active");
}

// ============================================================================
// Targeted restyles: a style pass drops only the styles a change can reach
// ============================================================================

namespace {

const char* kRestylePage = R"(<!DOCTYPE html><html><head><style>
.on { color: rgb(1, 0, 0) }
.wrap .item { color: rgb(2, 0, 0) }
.mark + .item { color: rgb(3, 0, 0) }
li:first-child { color: rgb(4, 0, 0) }
[data-k="v"] { color: rgb(5, 0, 0) }
#solo { color: rgb(6, 0, 0) }
.tint { background-color: rgb(9, 9, 9); font-size: 30px }
input:checked + label { color: rgb(7, 0, 0) }
.zzz ~ p { font-size: 22px }
:not(.wrap) > .mark { background-color: rgb(4, 4, 4) }
p:empty { font-size: 9px }
li:nth-child(2n of .on) { font-size: 13px }
.on > :is(.item, .zzz) span { background-color: rgb(6, 6, 6) }
</style></head><body>
<div id="w"><p id="a" class="item">a</p><p id="b" class="item">b</p><p id="c">c<span id="deep">d</span></p></div>
<ul id="list"><li id="l1">1</li><li id="l2">2</li></ul>
<div id="x"><span id="y">y</span></div>
<input id="cb" type="checkbox"><label id="lab">l</label>
</body></html>)";

struct RestylePage {
    std::unique_ptr<DOMDocument> doc;
    std::unique_ptr<CSSEngine> css;

    explicit RestylePage(const char* html = kRestylePage) {
        HTMLParser parser;
        doc = parser.parse(html);
        css = std::make_unique<CSSEngine>();
        css->initialize(doc.get());
        css->addStyleSheet(ZepraUAStylesheet::getStylesheet(), StyleOrigin::UserAgent);
        for (DOMElement* style : doc->getElementsByTagName("style")) css->addStyleSheet(style->textContent());
        pass();
    }
    /// A style pass and every element's style read, as a layout would
    std::string pass() {
        css->computeStyles();
        return snapshot();
    }
    std::string snapshot() {
        std::string out;
        std::function<void(DOMNode*)> walk = [&](DOMNode* node) {
            for (const auto& child : node->childNodes()) {
                auto* el = dynamic_cast<DOMElement*>(child.get());
                if (!el) continue;
                const CSSComputedStyle* s = css->getComputedStyle(el);
                out += el->tagName() + "#" + el->getAttribute("id") + ":" + std::to_string((int)s->color.r) + "/" +
                       std::to_string((int)s->fontSize) + "/" + std::to_string((int)s->backgroundColor.r) + " ";
                walk(el);
            }
        };
        walk(doc.get());
        return out;
    }
    /// The same page restyled from scratch
    std::string reference() {
        css->invalidate();
        return snapshot();
    }
    int red(const char* id) { return (int)css->getComputedStyle(doc->getElementById(id))->color.r; }
};

}  // namespace

TEST(Restyle, ChangesReachOnlyWhatTheirSelectorsSee) {
    RestylePage page;
    // A class no selector names: nothing restyles
    page.doc->getElementById("x")->setAttribute("class", "nothing-uses-this");
    page.pass();
    EXPECT_FALSE(page.css->lastPassFull());
    EXPECT_EQ(page.css->lastPassDropped(), 0u);
    // A subject class: the element and its subtree
    page.doc->getElementById("x")->setAttribute("class", "on");
    page.pass();
    EXPECT_FALSE(page.css->lastPassFull());
    EXPECT_EQ(page.css->lastPassDropped(), 2u);
    EXPECT_EQ(page.red("x"), 1);
    EXPECT_EQ(page.red("y"), 1);   // inherited
    // An ancestor class: the subtree under it
    page.doc->getElementById("w")->setAttribute("class", "wrap");
    page.pass();
    EXPECT_EQ(page.css->lastPassDropped(), 5u);
    EXPECT_EQ(page.red("a"), 2);
    EXPECT_NE(page.red("c"), 2);   // not an .item
    // A sibling-combinator class: the parent's children
    page.doc->getElementById("a")->setAttribute("class", "item mark");
    page.pass();
    EXPECT_EQ(page.red("b"), 3);
    // An attribute selector; an id
    page.doc->getElementById("c")->setAttribute("data-k", "v");
    page.doc->getElementById("l2")->setAttribute("id", "solo");
    page.pass();
    EXPECT_EQ(page.red("c"), 5);
    EXPECT_EQ(page.red("deep"), 5);
    EXPECT_EQ(page.red("solo"), 6);
    EXPECT_EQ(page.snapshot(), page.reference());
}

TEST(Restyle, StructureStateAndSheetChanges) {
    RestylePage page;
    DOMElement* list = page.doc->getElementById("list");
    EXPECT_EQ(page.red("l1"), 4);
    // A new first child: :first-child moves
    auto li = page.doc->createElement("li");
    li->setAttribute("id", "l0");
    list->insertBefore(std::move(li), page.doc->getElementById("l1"));
    page.pass();
    EXPECT_EQ(page.red("l0"), 4);
    EXPECT_NE(page.red("l1"), 4);
    list->removeChild(page.doc->getElementById("l0"));
    page.pass();
    EXPECT_EQ(page.red("l1"), 4);
    // A checkbox state, through its sibling selector
    noteStateChange(page.doc->getElementById("cb"), "checked");
    page.doc->getElementById("cb")->setAttribute("checked", "");
    page.pass();
    EXPECT_FALSE(page.css->lastPassFull());
    EXPECT_EQ(page.snapshot(), page.reference());
    // A sheet added and removed: only elements its subjects may match
    page.pass();
    auto entries = page.css->resolver().styleSheets();
    auto sheet = CSSParser().parse(".tint { background-color: rgb(8, 8, 8) }");
    std::shared_ptr<CSSStyleSheet> shared(std::move(sheet));
    page.doc->getElementById("y")->setAttribute("class", "tint");
    page.pass();
    EXPECT_EQ(page.css->getComputedStyle(page.doc->getElementById("y"))->backgroundColor.r, 9);
    auto withSheet = entries;
    withSheet.push_back({shared, StyleOrigin::Author});
    page.css->resolver().setStyleSheets(withSheet);
    page.pass();
    EXPECT_FALSE(page.css->lastPassFull());
    EXPECT_EQ(page.css->lastPassDropped(), 1u);
    EXPECT_EQ(page.css->getComputedStyle(page.doc->getElementById("y"))->backgroundColor.r, 8);
    page.css->resolver().setStyleSheets(entries);
    page.pass();
    EXPECT_EQ(page.css->getComputedStyle(page.doc->getElementById("y"))->backgroundColor.r, 9);
    EXPECT_EQ(page.snapshot(), page.reference());
    // An undescribed change restyles everything
    noteDomMutation();
    page.pass();
    EXPECT_TRUE(page.css->lastPassFull());
}

// The browser's own sheet, which every page has, makes no change dearer
TEST(Restyle, ChildrenOfAPageWithoutPositionSelectors) {
    RestylePage page("<body><style>p { color: rgb(1, 0, 0) }</style><div id=a><p id=b>x</p></div>"
                     "<details id=d><summary id=s1>1</summary><summary id=s2>2</summary><p id=t>x</p></details></body>");
    DOMElement* body = page.doc->body();
    auto made = page.doc->createElement("p");
    made->setAttribute("id", "new");
    body->appendChild(std::move(made));
    page.pass();
    EXPECT_FALSE(page.css->lastPassFull());
    EXPECT_EQ(page.css->lastPassDropped(), 0u);   // (the new one had no style yet)
    EXPECT_EQ(page.red("new"), 1);
    body->removeChild(page.doc->getElementById("new"));
    page.pass();
    EXPECT_FALSE(page.css->lastPassFull());
    EXPECT_EQ(page.css->lastPassDropped(), 0u);

    // Which <summary> is the first one does count
    auto shown = [&](const char* id) {
        return page.css->getComputedStyle(page.doc->getElementById(id))->display != DisplayValue::None;
    };
    EXPECT_TRUE(shown("s1"));
    EXPECT_FALSE(shown("s2"));
    EXPECT_FALSE(shown("t"));
    DOMElement* details = page.doc->getElementById("d");
    details->removeChild(page.doc->getElementById("s1"));
    page.pass();
    EXPECT_TRUE(shown("s2"));
    auto first = page.doc->createElement("summary");
    first->setAttribute("id", "s0");
    details->insertBefore(std::move(first), page.doc->getElementById("s2"));
    page.pass();
    EXPECT_TRUE(shown("s0"));
    EXPECT_FALSE(shown("s2"));
    auto marker = [&](const char* id) {
        const CSSComputedStyle* style = page.css->getComputedStyle(page.doc->getElementById(id));
        return style->display == DisplayValue::ListItem ? style->listStyleType : "";
    };
    EXPECT_EQ(marker("s0"), "disclosure-closed");
    details->setAttribute("open", "");
    page.pass();
    EXPECT_EQ(marker("s0"), "disclosure-open");
    EXPECT_EQ(marker("s2"), "");
    EXPECT_TRUE(shown("s2"));
    EXPECT_TRUE(shown("t"));
    EXPECT_FALSE(page.css->lastPassFull());
}

TEST(Restyle, FocusReachesOnlyTheTwoElements) {
    struct Reset {
        Reset() { interactionState() = {}; }
        ~Reset() { interactionState() = {}; }
    } reset;
    auto focus = [](RestylePage& page, const char* id) {
        DOMElement* from = interactionState().focused;
        DOMElement* to = id ? page.doc->getElementById(id) : nullptr;
        noteInteractionChange(page.doc.get(), from, to, "focus");
        interactionState().focused = to;
        interactionState().focusVisible = to != nullptr;
        page.pass();
    };
    {
        RestylePage page("<body><div id=a><input id=i><p id=b>x</p></div></body>");
        for (const char* id : {"i", static_cast<const char*>(nullptr)}) {
            focus(page, id);
            EXPECT_FALSE(page.css->lastPassFull());
            EXPECT_EQ(page.css->lastPassDropped(), 1u);
        }
        interactionState() = {};
    }
    // From an element to one around it, which had :focus-within all the time
    RestylePage page("<body><style>:focus { color: rgb(3, 0, 0) } div:focus-within { background-color: rgb(4, 4, 4) }</style>"
                     "<div id=a tabindex=0><p id=b tabindex=0>x</p></div></body>");
    focus(page, "b");
    EXPECT_EQ(page.red("b"), 3);
    EXPECT_NE(page.red("a"), 3);
    EXPECT_EQ(page.css->getComputedStyle(page.doc->getElementById("a"))->backgroundColor.r, 4);
    focus(page, "a");
    EXPECT_EQ(page.red("a"), 3);
    EXPECT_EQ(page.snapshot(), page.reference());
    focus(page, nullptr);
    EXPECT_NE(page.red("a"), 3);
    EXPECT_EQ(page.snapshot(), page.reference());
}

// Random DOM changes: after each style pass the styles are the ones a
// restyle from scratch gives
TEST(Restyle, RandomChangesMatchAFullRestyle) {
    RestylePage page;
    const char* ids[] = {"w", "a", "b", "c", "deep", "list", "l1", "l2", "x", "y", "cb", "lab"};
    const char* classes[] = {"on", "wrap", "item", "mark", "tint", "", "item mark", "zzz"};
    unsigned seed = 12345;
    auto next = [&](unsigned n) { seed = seed * 1103515245u + 12345u; return (seed >> 16) % n; };
    int created = 0;
    for (int step = 0; step < 300; step++) {
        DOMElement* e = page.doc->getElementById(ids[next(12)]);
        if (!e) continue;
        switch (next(5)) {
            case 0: e->setAttribute("class", classes[next(8)]); break;
            case 1: if (next(2)) e->setAttribute("data-k", "v"); else e->removeAttribute("data-k"); break;
            case 2: {
                auto child = page.doc->createElement(next(2) ? "li" : "p");
                child->setAttribute("class", classes[next(8)]);
                child->setAttribute("id", "n" + std::to_string(created++));
                e->insertBefore(std::move(child), e->firstChild());
                break;
            }
            case 3: if (DOMNode* first = e->firstChild()) e->removeChild(first); break;
            case 4: e->setAttribute("style", next(2) ? "color: rgb(11, 0, 0)" : ""); break;
        }
        std::string incremental = page.pass();
        std::string full = page.reference();
        ASSERT_EQ(incremental, full) << "after step " << step;
    }
    EXPECT_GT(page.css->styleStats().targetedPasses, 200u);
}

namespace {

const char* kHasBody = R"(</style></head><body>
<div id="w" class="card"><p id="a">a</p><p id="b">b<span id="deep">d</span></p><p id="c">c</p></div>
<div id="v"><section id="s"><i id="i">i</i><input id="cb" type="checkbox"></section><b id="e"></b></div>
<p id="last">l</p>
</body></html>)";

/// A page with one rule for `selector`; a pass may only be full when the
/// root element's own style becomes another one
struct HasPage : RestylePage {
    std::string selector;
    explicit HasPage(const std::string& s)
        : RestylePage(("<!DOCTYPE html><html><head><style>" + s + " { color: rgb(50, 0, 0); font-size: 23px }" + kHasBody).c_str()),
          selector(s) {}
    int root() { return (int)css->getComputedStyle(doc->documentElement())->color.r; }
    void check(const std::string& change) {
        const int before = root();
        const std::string targeted = pass();
        const bool full = css->lastPassFull();
        const std::string why = css->lastPassReason();
        ASSERT_EQ(targeted, reference()) << selector << " after " << change;
        EXPECT_TRUE(!full || root() != before) << selector << " after " << change << ": " << why;
    }
    DOMElement* get(const std::string& id) { return doc->getElementById(id); }
};

const char* kHasSelectors[] = {
    ":has(> .x)", "*:has(.x)", "p:not(:has(.x))", ":not(:has(.x))", ":is(.card, #v):has(.x)", ":is(div, p) > :has(.x)",
    ":has(:checked)", ".card:has(> :not(.a))", ":has(> :not(.a))", ":has(+ .x)", ":has(~ .x)", ".card:has(.x) + div",
    ".card:not(:has(.x)) ~ p", ":has(> .a + .x)", ":has(.a ~ .x)", ":has(> .x:last-child)", ":has(> b:empty)",
    "section:has(:is(.card .x))", ":has(:is(#v .x))", "#v:has([data-k]) i", ":is(:has(> .x)) span", ":has(+ p:nth-child(2))",
    ".card:has(.a .x)", ":has(> :lang(fr))", "div:has(:hover)",
};

}  // namespace

// :has() without a name on it or in it: only what may match otherwise restyles
TEST(Restyle, HasWithoutAKeyIsTargeted) {
    for (const char* selector : kHasSelectors) {
        HasPage page(selector);
        page.get("w")->setAttribute("class", "card other");
        page.check("a class nothing names");
        page.get("a")->setAttribute("class", "a");
        page.check("class a");
        page.get("b")->setAttribute("class", "x");
        page.check("class x");
        page.get("deep")->setAttribute("class", "x");
        page.check("a second x inside");
        page.get("b")->removeAttribute("class");
        page.check("x removed");
        auto made = page.doc->createElement("p");
        made->setAttribute("id", "n");
        page.get("w")->insertBefore(std::move(made), page.get("b"));
        page.check("a plain element inserted");
        page.get("i")->setAttribute("class", "x");
        page.check("x elsewhere");
        page.get("v")->removeChild(page.get("s"));
        page.check("its parent removed");
        page.get("w")->removeChild(page.get("n"));
        page.check("the plain element removed");
        page.get("b")->setTextContent("");
        page.check("the text replaced");
        page.get("e")->setTextContent("now");
        page.check("text added");
        page.get("v")->setAttribute("lang", "fr");
        page.check("a language");
        page.get("v")->setAttribute("data-k", "");
        page.get("e")->setAttribute("data-k", "");
        page.check("an attribute");
    }
}

// The same change with nothing to flip drops nothing
TEST(Restyle, HasThatStaysAsItWasDropsNothing) {
    HasPage page(":has(.x)");
    page.get("deep")->setAttribute("class", "x");
    page.check("the first x");
    page.get("a")->setAttribute("class", "x");
    page.check("the second");
    page.get("c")->setAttribute("class", "x");
    page.pass();
    EXPECT_FALSE(page.css->lastPassFull());
    EXPECT_EQ(page.css->lastPassDropped(), 0u);
    // Ordinary elements that come and go match no :checked
    HasPage checked(":has(:checked)");
    auto made = checked.doc->createElement("p");
    made->setAttribute("id", "n");
    checked.get("w")->appendChild(std::move(made));
    checked.pass();
    EXPECT_FALSE(checked.css->lastPassFull());
    checked.get("w")->removeChild(checked.get("n"));
    checked.pass();
    EXPECT_FALSE(checked.css->lastPassFull());
    EXPECT_EQ(checked.css->lastPassDropped(), 0u);
}

TEST(Restyle, HasFollowsStates) {
    struct Reset {
        Reset() { interactionState() = {}; }
        ~Reset() { interactionState() = {}; }
    } reset;
    for (const char* selector : {":has(:checked)", "section:has(> :checked) i", ":not(:has(:hover))", ":has(> :hover)",
                                 "#v:has(input:checked) + p"}) {
        HasPage page(selector);
        for (bool on : {true, false, true}) {
            page.get("cb")->setDirtyChecked(on);
            noteStateChange(page.get("cb"), "checked");
            page.check(on ? "checked" : "unchecked");
        }
        for (const char* id : {"i", "deep", "last"}) {
            DOMElement* from = interactionState().hovered;
            interactionState().hovered = page.get(id);
            noteInteractionChange(page.doc.get(), from, page.get(id), "hover");
            page.check(std::string("hovering ") + id);
        }
        interactionState() = {};
    }
}

// A change that reaches down from the anchor itself: the rule's subject is
// next to it, not in it
TEST(Restyle, HasReachesTheSiblingsOfTheChangedElement) {
    HasPage language("#v:has(:lang(fr)) + p");
    language.get("v")->setAttribute("lang", "fr");
    language.check("a language");
    EXPECT_EQ(language.red("last"), 50);
    language.get("v")->removeAttribute("lang");
    language.check("no language");
    EXPECT_NE(language.red("last"), 50);
    // A required checkbox is :invalid until it is checked
    HasPage invalid("#v:has(:invalid) + p");
    invalid.get("cb")->setAttribute("required", "");
    invalid.check("required");
    EXPECT_EQ(invalid.red("last"), 50);
    invalid.get("cb")->setDirtyChecked(true);
    noteStateChange(invalid.get("cb"), "checked");
    invalid.check("checked");
    EXPECT_NE(invalid.red("last"), 50);
}

// Choosing an option unchecks another one, and makes its select and the form
// and fieldset around it valid
TEST(Restyle, OptionsAndValidityReachTheirSelectAndForm) {
    const char* selectors[] = {":has(> option:checked)", "option:checked", "form:invalid #out", "fieldset:valid ~ p",
                               "select:invalid + label", "select:valid ~ label", ":has(select:invalid)"};
    for (const char* selector : selectors) {
        RestylePage page((std::string("<!DOCTYPE html><html><head><style>") + selector + R"( { color: rgb(50, 0, 0) }</style></head><body>
<form id="f"><fieldset id="g"><select id="s" required><optgroup id="o1"><option id="none" value="">-</option></optgroup>
<optgroup id="o2"><option id="one" value="1">1</option></optgroup></select><label id="l">l</label>
<input id="cb" type="checkbox"></fieldset><p id="out">out</p></form></body></html>)").c_str());
        auto check = [&](const char* change) {
            const std::string targeted = page.pass();
            EXPECT_EQ(targeted, page.reference()) << selector << " after " << change;
        };
        auto get = [&](const char* id) { return page.doc->getElementById(id); };
        get("one")->setAttribute("selected", "");
        check("the attribute");
        get("one")->removeAttribute("selected");
        check("no attribute");
        auto made = page.doc->createElement("option");
        made->setAttribute("value", "2");
        made->setAttribute("id", "two");
        get("o1")->insertBefore(std::move(made), get("none"));
        check("a first option");
        get("o1")->removeChild(get("two"));
        check("without it");
        setSelectedIndex(get("s"), 1);
        noteSubtreeStyleChange(get("s"));
        check("a choice");
        get("cb")->setAttribute("required", "");
        check("a required box");
        get("cb")->setDirtyChecked(true);
        noteStateChange(get("cb"), "checked");
        check("a checked box");
    }
}

// Several changes in one pass: also to elements that then move or go
TEST(Restyle, RandomChangesUnderHasMatchAFullRestyle) {
    const char* ids[] = {"w", "a", "b", "c", "deep", "v", "s", "i", "e", "last"};
    const char* classes[] = {"x", "a", "card", "a x", ""};
    unsigned seed = 4321;
    auto next = [&](unsigned n) { seed = seed * 1103515245u + 12345u; return (seed >> 16) % n; };
    for (const char* selector : kHasSelectors) {
        HasPage page(selector);
        int created = 0;
        for (int step = 0; step < 60; step++) {
            for (unsigned changes = 1 + next(4); changes > 0; changes--) {
                DOMElement* e = page.get(ids[next(10)]);
                DOMElement* to = page.get(ids[next(10)]);
                if (!e || !to) continue;
                switch (next(5)) {
                    case 0: case 1: e->setAttribute("class", classes[next(5)]); break;
                    case 2: {
                        auto child = page.doc->createElement(next(2) ? "b" : "p");
                        child->setAttribute("class", classes[next(5)]);
                        child->setAttribute("id", "n" + std::to_string(created++));
                        e->insertBefore(std::move(child), e->firstChild());
                        break;
                    }
                    case 3:
                        if (created > 0)
                            if (DOMElement* n = page.get("n" + std::to_string(next(created))); n && !n->contains(to))
                                to->appendChild(n->parentNode()->removeChild(n));
                        break;
                    case 4:
                        if (!e->contains(to)) to->appendChild(e->parentNode()->removeChild(e));
                        break;
                }
            }
            page.check("step " + std::to_string(step));
            if (HasFatalFailure()) return;
        }
    }
}

// Changes made by the engine itself say which element they are about
TEST(Restyle, AnimationsShadowRootsAndContainersAreDescribed) {
    RestylePage page("<body><style>.box { container-type: inline-size } p { color: rgb(1, 0, 0) }"
                     "@container (min-width: 400px) { p { color: rgb(2, 0, 0) } }</style>"
                     "<div id=k class=box><p id=in>x</p></div><p id=out>y</p><div id=h><i>z</i></div></body>");
    page.doc->getElementById("out")->setAnimationStyle("color: rgb(11, 0, 0)");
    page.pass();
    EXPECT_FALSE(page.css->lastPassFull());
    EXPECT_EQ(page.css->lastPassDropped(), 1u);
    EXPECT_EQ(page.red("out"), 11);
    page.doc->getElementById("h")->attachShadow(true);
    page.pass();
    EXPECT_FALSE(page.css->lastPassFull());
    EXPECT_EQ(page.css->lastPassDropped(), 2u);
    clearContainers();
    for (double width : {500.0, 300.0}) {
        beginContainerReport();
        reportContainer(page.doc->getElementById("k"), "inline-size", "", width, 50);
        EXPECT_TRUE(endContainerReport());
        page.pass();
        EXPECT_FALSE(page.css->lastPassFull());
        EXPECT_EQ(page.css->lastPassDropped(), 2u);
        EXPECT_EQ(page.red("in"), width > 400 ? 2 : 1);
    }
    // Reports in a row stop restyling; the next one that does makes up for it
    for (double width : {500.0, 300.0, 500.0}) {
        beginContainerReport();
        reportContainer(page.doc->getElementById("k"), "inline-size", "", width, 50);
        endContainerReport();
        page.pass();
    }
    for (double other : {0.0, 10.0}) {
        beginContainerReport();
        reportContainer(page.doc->getElementById("k"), "inline-size", "", 500, 50);
        if (other > 0) reportContainer(page.doc->getElementById("h"), "inline-size", "", other, 50);
        endContainerReport();
        page.pass();
    }
    EXPECT_EQ(page.red("in"), 2);
    EXPECT_EQ(page.snapshot(), page.reference());
    clearContainers();
}

// ---------------------------------------------------------------------------
// Resolved values: font- and viewport-relative lengths in px, colours as
// rgb()/rgba(), min sizes, currentColor borders, the flex shorthands
// ---------------------------------------------------------------------------

TEST(ComputedStyle, ResolvedValues) {
    Page page(R"(<!DOCTYPE html><html><head><style>
#a { font-size: 20px; padding: 1em 2rem; margin-right: 2em; max-width: 10em; min-height: 3em; flex-basis: 1em }
#b { background: rgba(255, 0, 0, .5); color: rgba(0, 0, 0, .3); outline-color: rgba(1, 2, 3, .123) }
#c { border: 1px solid; color: rgb(0, 128, 0) }
#d { border-top: 2px solid red; border-right-color: currentColor; color: blue }
#f { display: flex; flex-flow: wrap column-reverse; gap: 1em }
#i { flex: 2 1 3rem }
</style></head><body>
<div id="a">a</div><div id="b">b</div><div id="c">c</div><div id="d">d</div>
<div id="f"><div id="i">i</div></div>
</body></html>)");
    auto cs = [&](const char* id, const char* prop) {
        return page.eval(std::string("getComputedStyle(document.getElementById('") + id + "'))." + prop);
    };
    EXPECT_EQ(cs("a", "paddingTop"), "20px");
    EXPECT_EQ(cs("a", "paddingLeft"), "32px");
    EXPECT_EQ(cs("a", "marginRight"), "40px");
    EXPECT_EQ(cs("a", "maxWidth"), "200px");
    EXPECT_EQ(cs("a", "maxHeight"), "none");
    EXPECT_EQ(cs("a", "minHeight"), "60px");
    EXPECT_EQ(cs("a", "flexBasis"), "20px");
    // min-width/min-height: auto is 0px, except on a flex item
    EXPECT_EQ(cs("b", "minWidth"), "0px");
    EXPECT_EQ(cs("i", "minHeight"), "auto");
    // Alpha with the fewest digits that round-trip
    EXPECT_EQ(cs("b", "backgroundColor"), "rgba(255, 0, 0, 0.5)");
    EXPECT_EQ(cs("b", "color"), "rgba(0, 0, 0, 0.3)");
    EXPECT_EQ(cs("c", "backgroundColor"), "rgba(0, 0, 0, 0)");
    // A border without a colour is currentColor, even with color declared after it
    EXPECT_EQ(cs("c", "borderTopColor"), "rgb(0, 128, 0)");
    EXPECT_EQ(cs("c", "borderLeftColor"), "rgb(0, 128, 0)");
    EXPECT_EQ(cs("d", "borderTopColor"), "rgb(255, 0, 0)");
    EXPECT_EQ(cs("d", "borderRightColor"), "rgb(0, 0, 255)");
    EXPECT_EQ(cs("d", "borderBottomColor"), "rgb(0, 0, 255)");
    // flex-flow in either order; the shorthands read back
    EXPECT_EQ(cs("f", "flexDirection"), "column-reverse");
    EXPECT_EQ(cs("f", "flexWrap"), "wrap");
    EXPECT_EQ(cs("f", "flexFlow"), "column-reverse wrap");
    EXPECT_EQ(cs("f", "gap"), "16px");
    EXPECT_EQ(cs("a", "gap"), "normal");
    EXPECT_EQ(cs("i", "flex"), "2 1 48px");
    EXPECT_EQ(cs("a", "flex"), "0 1 20px");
}

// Tailwind's `*, ::before, ::after { --tw-…: … }`: custom properties of a
// pseudo-element resolve together, and one with no `content` stays none
TEST(ComputedStyle, PseudoElementCustomProperties) {
    Page page(R"HTML(<!DOCTYPE html><html><head><style>
*, ::before, ::after { --a: 4px; --b: var(--a); --c: rgb(1, 2, 3) }
#x::before { content: "x"; padding-left: var(--b); color: var(--c); --c: rgb(9, 9, 9) }
</style></head><body><div id="x">t</div><div id="y">u</div></body></html>)HTML");
    EXPECT_EQ(page.eval("var s = getComputedStyle(document.getElementById('x'), '::before');"
                        "[s.content, s.paddingLeft, s.color, s.getPropertyValue('--b').trim(),"
                        " getComputedStyle(document.getElementById('y'), '::after').content].join('|')"),
              "\"x\"|4px|rgb(9, 9, 9)|4px|none");
}

// mask-image and the mask shorthand (Iconify icons: a currentColor box
// masked by an SVG), also through their -webkit- names
TEST(ComputedStyle, MaskProperties) {
    Page page(R"HTML(<!DOCTYPE html><html><head><style>
.i { mask: url("data:image/svg+xml,%3Csvg/%3E") no-repeat center / 100% 100%; background-color: currentColor }
.w { -webkit-mask-image: url(a.svg); -webkit-mask-size: contain }
</style></head><body><span id=i class=i></span><span id=w class=w></span><span id=n></span></body></html>)HTML");
    EXPECT_EQ(page.eval("var a = getComputedStyle(document.getElementById('i')), b = getComputedStyle(document.getElementById('w'));"
                        "[a.getPropertyValue('mask-image').slice(0, 9), a.getPropertyValue('mask-repeat'), a.getPropertyValue('mask-position'),"
                        " a.getPropertyValue('mask-size'), b.getPropertyValue('mask-image'), b.getPropertyValue('mask-size'),"
                        " getComputedStyle(document.getElementById('n')).getPropertyValue('mask-image')].join('|')"),
              "url(\"data|no-repeat|50% 50%|100% 100%|url(\"a.svg\")|contain|none");
}

// What motion libraries read back: 3D matrices, resolved shadows, the
// properties of 3D space, and the -webkit- names as aliases
TEST(Transforms, ComputedValuesOfEffects) {
    Page page("<html><head><style>#s { box-shadow: 1px 2px red, inset 0 0 .5em rgba(0, 0, 0, .5); color: red; font-size: 10px }"
              "#p { perspective: 800px; transform-style: preserve-3d; -webkit-backface-visibility: hidden }"
              "</style></head><body><div id=s></div><div id=p></div><div id=n></div></body></html>");
    auto cs = [&](const char* id, const char* prop) {
        return page.eval(std::string("getComputedStyle(document.getElementById('") + id + "'))." + prop);
    };
    EXPECT_EQ(cs("s", "boxShadow"), "rgb(255, 0, 0) 1px 2px 0px 0px, rgba(0, 0, 0, 0.5) 0px 0px 5px 0px inset");
    EXPECT_EQ(cs("n", "boxShadow"), "none");
    EXPECT_EQ(cs("p", "perspective"), "800px");
    EXPECT_EQ(cs("p", "transformStyle"), "preserve-3d");
    EXPECT_EQ(cs("p", "backfaceVisibility"), "hidden");
    EXPECT_EQ(cs("n", "backfaceVisibility"), "visible");
    EXPECT_EQ(cs("n", "clipPath"), "none");
    page.eval("var n = document.getElementById('n'); n.style.translate = '0px 0px'; n.style.webkitTransform = 'rotateY(60deg)'");
    EXPECT_EQ(cs("n", "translate"), "0px");
    EXPECT_EQ(cs("n", "transform"), "matrix3d(0.5, 0, -0.866025, 0, 0, 1, 0, 0, 0.866025, 0, 0.5, 0, 0, 0, 0, 1)");
    EXPECT_EQ(page.eval("n.style.transform + '|' + n.style.getPropertyValue('-webkit-transform')"), "rotateY(60deg)|rotateY(60deg)");
    page.eval("n.style.transform = 'perspective(500px) translate3d(10px, 0, 5px)'");
    EXPECT_EQ(cs("n", "transform"), "matrix3d(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, -0.002, 10, 0, 5, 0.99)");
    page.eval("n.style.transform = 'translate3d(1px, 2px, 0)'");
    EXPECT_EQ(cs("n", "transform"), "matrix(1, 0, 0, 1, 1, 2)");
}

TEST(CssAnimations, ShadowsInterpolatePartByPart) {
    EXPECT_EQ(interpolateCssValue("box-shadow", "none", "rgb(255, 0, 0) 10px 20px 4px 0px", 0.5),
              "rgba(255, 0, 0, 0.5) 5px 10px 2px 0px");
    EXPECT_EQ(interpolateCssValue("box-shadow", "0 0 2px rgba(0, 0, 0, 0)", "inset 0 0 2px red", 0.25), "0 0 2px rgba(0, 0, 0, 0)");
}

// A property left out of a keyframe goes on between the keyframes that have
// it, and var() in a keyframe is of the element (CSS Animations 1 §3)
TEST(CssAnimations, KeyframesPerPropertyAndVariables) {
    setCssAnimationsDriven(true);
    {
        Page page("<html><head><style>@keyframes k { 0% { left: 0px; opacity: 0 } 50% { opacity: 1 } 100% { left: var(--to); opacity: 0 } }"
                  "#a { --to: 100px; animation: k 1s linear both }</style></head><body><div id=a></div></body></html>");
        DOMElement* a = page.doc->getElementById("a");
        CSSAnimationController controller;
        controller.update(page.doc.get(), page.css->resolver(), 0);
        controller.tick(500);
        EXPECT_EQ(a->cssAnimationStyle(), "left: 50px; opacity: 1;");
        controller.tick(750);
        EXPECT_EQ(a->cssAnimationStyle(), "left: 75px; opacity: 0.5;");
        controller.clear();
    }
    setCssAnimationsDriven(false);
}

// A keyframe's shadow without a colour takes the element's, and em its font size
TEST(CssAnimations, KeyframeShadowsAreResolvedOnTheElement) {
    setCssAnimationsDriven(true);
    {
        Page page("<html><head><style>@keyframes k { from { box-shadow: 0 0 0 0 currentColor } to { box-shadow: 0 0 1em 0 } }"
                  "#a { color: rgb(255, 0, 0); font-size: 20px; animation: k 1s linear both }</style></head><body><div id=a></div></body></html>");
        DOMElement* a = page.doc->getElementById("a");
        CSSAnimationController controller;
        controller.update(page.doc.get(), page.css->resolver(), 0);
        controller.tick(500);
        EXPECT_EQ(a->cssAnimationStyle(), "box-shadow: rgb(255, 0, 0) 0px 0px 10px 0px;");
        controller.clear();
    }
    setCssAnimationsDriven(false);
}

// <use> elements that double the content at every level, and a ring of them
// measured through transform-box, are cut off instead of never ending
TEST(Svg, MeasuringNestedReferencesEnds) {
    std::string groups;
    for (int i = 0; i < 40; i++) {
        const std::string next = "<use href='#g" + std::to_string(i + 1) + "'/>";
        groups += "<g id=g" + std::to_string(i) + ">" + next + next + "</g>";
    }
    Page page("<html><head><style>.ring { transform-box: fill-box; transform: rotate(10deg) }</style></head><body><svg>" + groups +
              "<g id=g40><rect width=10 height=10 /></g>"
              "<g id=a class=ring><rect width=5 height=5 /><use href='#b'/></g><g id=b class=ring><use href='#a'/></g></svg></body></html>");
    EXPECT_EQ(page.eval("document.getElementById('g0').getBBox().width"), "10");
    EXPECT_EQ(page.eval("isFinite(document.getElementById('a').getBBox().width)"), "true");
}

// Scripts read how long to wait for a transition or animation from these
TEST(ComputedStyle, TransitionAndAnimationLonghands) {
    Page page("<html><head><style>#a { transition: opacity 300ms ease-in 0.05s, transform 1s; animation: spin 1500ms linear infinite; user-select: none }"
              "</style></head><body><div id=a></div><div id=b></div></body></html>");
    EXPECT_EQ(page.eval("var A = getComputedStyle(document.getElementById('a')), B = getComputedStyle(document.getElementById('b'));"
                        "[A.transitionProperty, A.transitionDuration, A.transitionDelay, A.transitionTimingFunction].join('|')"),
              "opacity, transform|0.3s, 1s|0.05s, 0s|ease-in, ease");
    EXPECT_EQ(page.eval("[A.animationName, A.animationDuration, A.animationDelay, A.animationIterationCount, A.userSelect].join('|')"),
              "spin|1.5s|0s|infinite|none");
    EXPECT_EQ(page.eval("[B.transitionProperty, B.transitionDuration, B.transitionDelay, B.animationName, B.animationDuration,"
                        " B.animationPlayState, B.userSelect, B.willChange].join('|')"),
              "all|0s|0s|none|0s|running|auto|auto");
}

// Adopted sheets style a shadow tree, after its <style> elements, and stay
// when its content is replaced
TEST(ComputedStyle, AdoptedSheetsOfAShadowRoot) {
    Page page("<html><body><div id=host></div></body></html>");
    page.eval("var root = document.getElementById('host').attachShadow({ mode: 'open' });"
              "var sheet = new CSSStyleSheet(); sheet.replaceSync('p { color: rgb(1, 2, 3) }');"
              "root.adoptedStyleSheets = [sheet]; root.innerHTML = '<style>p { color: red; opacity: 0.5 }</style><p>x</p>';");
    page.css->syncShadowStyles(page.doc.get());
    EXPECT_EQ(page.eval("var cs = getComputedStyle(root.querySelector('p')); cs.color + ' ' + cs.opacity"), "rgb(1, 2, 3) 0.5");
    const uint64_t before = domMutationVersion();
    page.eval("sheet.replaceSync('p { color: rgb(4, 5, 6) }');");
    EXPECT_NE(domMutationVersion(), before);
    page.css->syncShadowStyles(page.doc.get());
    EXPECT_EQ(page.eval("getComputedStyle(root.querySelector('p')).color"), "rgb(4, 5, 6)");
}

// Shorthands are put together from the longhands, and every longhand answers
TEST(ComputedStyle, ShorthandsAndInitialValues) {
    Page page("<!doctype html><html><head><style>#a { margin: 1px 2px; padding: 3px; border: 2px solid red; gap: 4px 5px;"
              " transition: opacity calc(150ms * 2); aspect-ratio: 16/9; width: 42.16px; float: left; margin-inline-end: 7px }"
              "</style></head><body style='color: black'><div id=a></div><div id=b></div></body></html>");
    page.eval("var A = getComputedStyle(document.getElementById('a')), B = getComputedStyle(document.getElementById('b'))");
    EXPECT_EQ(page.eval("[A.margin, A.padding, A.border, A.borderWidth, A.gap, A.rowGap].join('|')"),
              "1px 7px 1px 2px|3px|2px solid rgb(255, 0, 0)|2px|4px 5px|4px");
    EXPECT_EQ(page.eval("[A.transition, A.transitionDuration, A.aspectRatio, A.width, A.marginInlineEnd].join('|')"),
              "opacity 0.3s|0.3s|16 / 9|42.16px|7px");
    EXPECT_EQ(page.eval("[B.transition, B.backgroundImage, B.gridTemplateColumns, B.objectFit, B.order, B.letterSpacing,"
                        " B.scrollBehavior, B.borderTop, B.overflow].join('|')"),
              "all|none|none|fill|0|normal|auto|0px none rgb(0, 0, 0)|visible");
}

// element.style as CSSOM has it: canonical text, invalid values ignored,
// names that are no CSS property left to the page
TEST(ComputedStyle, InlineStyleReadsBack) {
    Page page("<!doctype html><body><div id=a></div></body>");
    page.eval("var a = document.getElementById('a'), s = a.style");
    EXPECT_EQ(page.eval("s.color = '#ff0000'; s.transform = 'translate(0,0)'; s.color = 'nope'; s.width = 5; s.width = undefined;"
                        "s.color + '|' + s.transform + '|' + s.width + '|' + a.getAttribute('style')"),
              "rgb(255, 0, 0)|translate(0px, 0px)||color: rgb(255, 0, 0); transform: translate(0px, 0px);");
    EXPECT_EQ(page.eval("s.cssText = 'margin:0;foo:bar;transition:all .3s'; [s[0], s.margin, s.transition, s.cssText].join('|')"),
              "margin-top|0px|0.3s|margin: 0px; transition: 0.3s;");
    EXPECT_EQ(page.eval("['foo' in s, 'transform' in s, 'webkitTransform' in s, 'MozTransform' in s, typeof s.foo].join()"),
              "false,true,true,false,undefined");
    EXPECT_EQ(page.eval("s.foo = 1; s.margin = ''; s.transition = null; s.foo + '|' + s.length + '|' + s.cssText"), "1|0|");
    // The attribute stays as written until a script changes the style
    EXPECT_EQ(page.eval("a.setAttribute('style', 'COLOR:#F00'); s.cssText + a.getAttribute('style')"), "color: rgb(255, 0, 0);COLOR:#F00");
}

// The rules of a sheet as objects; changes reach the page's styles
TEST(ComputedStyle, StyleSheetRules) {
    Page page("<!doctype html><head><style id=st>a, b { color: red } @media (min-width:1px) { .m { color: red } }"
              "@keyframes k { from { opacity: 0 } to { opacity: 1 } }</style></head><body><b id=b>x</b></body>");
    page.eval("var sheet = document.getElementById('st').sheet, R = sheet.cssRules");
    EXPECT_EQ(page.eval("[R.length, R[0] instanceof CSSStyleRule, R[1] instanceof CSSMediaRule, R[2].type, R[2].name,"
                        " R[1].conditionText, R[1].cssRules[0].selectorText, R[2].cssRules[1].keyText, R === sheet.cssRules].join('|')"),
              "3|true|true|7|k|(min-width: 1px)|.m|100%|true");
    EXPECT_EQ(page.eval("R[0].style.color = '#010203'; R[0].cssText + '|' + document.getElementById('st').textContent.slice(0, 32)"),
              "a, b { color: rgb(1, 2, 3); }|a, b { color: rgb(1, 2, 3); }\n@m");
    EXPECT_EQ(page.eval("R[0].selectorText = 'i'; R[0].selectorText = 'i >'; R[1].insertRule('u { top: 0 }', 1);"
                        "R[0].selectorText + R[1].cssRules.length"), "i2");
    EXPECT_EQ(page.eval("var out = []; ['a:::b { }', 'foo', 'a {} b {}'].forEach(function (rule) {"
                        "  try { sheet.insertRule(rule); } catch (e) { out.push(e.name); } }); out.join()"),
              "SyntaxError,SyntaxError,SyntaxError");
    EXPECT_EQ(page.eval("var c = new CSSStyleSheet(); document.adoptedStyleSheets.push(c); document.adoptedStyleSheets.length"), "1");
    EXPECT_EQ(page.eval("sheet.disabled = true; var m = document.getElementById('st').getAttribute('media'); sheet.disabled = false;"
                        "m + sheet.disabled + document.getElementById('st').hasAttribute('media')"), "not allfalsefalse");
}

// How computed values are written (the expected strings are Chrome's)
TEST(ComputedStyle, ValuesAsBrowsersWriteThem) {
    Page page("<!DOCTYPE html><html><head></head><body><div id=d></div></body></html>");
    page.script->setPageUrl("https://site.test/dir/page.html");
    auto read = [&](const std::string& css, const std::string& property) {
        return page.eval("d.style.cssText = '" + css + "'; getComputedStyle(d).getPropertyValue('" + property + "')");
    };
    page.eval("var d = document.getElementById('d')");
    const std::vector<std::vector<std::string>> cases = {
        {"filter: blur(4rem) brightness(110%)", "filter", "blur(64px) brightness(1.1)"},
        {"filter: hue-rotate(.5turn) drop-shadow(1px 2px red) opacity(.5) grayscale(100%)", "filter",
         "hue-rotate(180deg) drop-shadow(rgb(255, 0, 0) 1px 2px 0px) opacity(0.5) grayscale(1)"},
        {"color: rgb(1, 2, 3); filter: drop-shadow(1em 2px 3px)", "filter", "drop-shadow(rgb(1, 2, 3) 16px 2px 3px)"},
        {"background-position: right 10px top 20px", "background-position", "calc(100% - 10px) 20px"},
        {"background-position: center, left 1rem bottom", "background-position", "50% 50%, 16px 100%"},
        {"background-position: right 1em bottom 25%", "background-position", "calc(100% - 16px) 75%"},
        {"background-position: bottom", "background-position", "50% 100%"},
        {"background-position: 10px", "background-position", "10px 50%"},
        {"mask-image: linear-gradient(to bottom, #000, transparent)", "-webkit-mask-image",
         "linear-gradient(rgb(0, 0, 0), rgba(0, 0, 0, 0))"},
        {"mask-image: linear-gradient(to bottom, #000, transparent)", "mask", "linear-gradient(rgb(0, 0, 0), rgba(0, 0, 0, 0))"},
        {"color: rgb(1, 2, 3); background-image: linear-gradient(currentcolor, transparent)", "background-image",
         "linear-gradient(rgb(1, 2, 3), rgba(0, 0, 0, 0))"},
        {"background-image: url(transparent.png)", "background-image", "url(\"https://site.test/dir/transparent.png\")"},
        {"outline: 2px dashed red", "outline", "2px dashed rgb(255, 0, 0)"},
        {"border-radius: 50%/20%", "border-radius", "50% / 20%"},
        {"border-radius: 50%/20%", "border-top-left-radius", "50% 20%"},
        {"border-radius: 10px 20px/5px", "border-radius", "10px 20px / 5px"},
        {"border-radius: 10px 20px/5px", "border-top-right-radius", "20px 5px"},
        {"border-top-left-radius: 4px 8px", "border-radius", "4px 0px 0px / 8px 0px 0px"},
        {"border-top-left-radius: 4px 4px", "border-top-left-radius", "4px"},
        {"background-image: url(../a.png)", "background-image", "url(\"https://site.test/a.png\")"},
        {"background-image: url(#x)", "background-image", "url(\"#x\")"},
        {"font-stretch: condensed", "font-stretch", "75%"},
        {"font-variation-settings: \"wght\" 450, \"opsz\" 12", "font-variation-settings", "\"opsz\" 12, \"wght\" 450"},
        {"font-variation-settings: \"wght\" 1, \"abcd\" 2, \"wght\" 3", "font-variation-settings", "\"abcd\" 2, \"wght\" 3"},
        {"font-optical-sizing: none", "font-optical-sizing", "none"},
    };
    for (const auto& c : cases) EXPECT_EQ(read(c[0], c[1]), c[2]) << c[0] << " -> " << c[1];
}

// Values that are not valid are refused as a whole (as Chrome answers)
TEST(ComputedStyle, InvalidValuesAreRefused) {
    Page page("<!DOCTYPE html><html><head><style>#d { transform: scale(2); transform: rotate(1deg) bogus(1);"
              "width: 30px; width: fit-content(200px) }</style></head><body><div id=d></div></body></html>");
    EXPECT_EQ(page.eval("var cs = getComputedStyle(document.getElementById('d')); cs.transform + '|' + cs.width"),
              "matrix(2, 0, 0, 2, 0, 0)|30px");
    const std::vector<std::vector<std::string>> cases = {
        {"transform", "bogus(1)", "false"},
        {"transform", "none rotate(1deg)", "false"},
        {"transform", "translate(10px 20px)", "false"},
        {"transform", "rotate(0)", "true"},
        {"transform", "rotate(45)", "false"},
        {"transform", "rotate(calc(45deg * 2))", "true"},
        {"transform", "translateX(5)", "false"},
        {"transform", "translate(1px,2px)rotate(3deg)", "true"},
        {"transform", "translateX(calc(1px + 5%))", "true"},
        {"transform", "scale(1, 2, 3)", "false"},
        {"transform", "perspective(none)", "true"},
        {"transform", "scale(1,)", "false"},
        {"transform", "translate(1px,,2px)", "false"},
        {"transform", "translate3d(1px,2px)", "false"},
        {"transform", "matrix(1,0,0,1,0px,0)", "false"},
        {"transform", "scale(50%)", "true"},
        {"transform", "translateX(2ch)", "true"},
        {"transform", "translateX(2cqw)", "true"},
        {"transform", "translateX(2dvh)", "true"},
        {"transform", "translateX(1cm)", "true"},
        {"transform", "translateX(1lh)", "true"},
        {"transform", "translateX(1foo)", "false"},
        {"rotate", "0", "false"},
        {"rotate", "x 45deg", "true"},
        {"rotate", "1 0 0 45deg", "true"},
        {"rotate", "45deg y", "true"},
        {"rotate", "1 0 45deg", "false"},
        {"transition-delay", "0", "false"},
        {"transition-delay", "0s, 5ms", "true"},
        {"transition-delay", "-1s", "true"},
        {"transition-duration", "-1s", "false"},
        {"animation-duration", "auto", "true"},
        {"font-stretch", "-5%", "false"},
        {"font-variation-settings", "\"wgh\" 4", "false"},
        {"font-variation-settings", "\"wght\" 0x10", "false"},
        {"font-variation-settings", "normal", "true"},
    };
    for (const auto& c : cases)
        EXPECT_EQ(page.eval("CSS.supports('" + c[0] + "', '" + c[1] + "')"), c[2]) << c[0] << ": " << c[1];
}
