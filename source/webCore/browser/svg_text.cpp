// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "browser/svg_text.hpp"

#include "browser/dom.hpp"
#include "browser/svg_inline.hpp"
#include "css/css_computed_style.hpp"
#include "css/css_engine.hpp"
#include "html/html_parser.hpp"
#include "rendering/canvas_fonts.hpp"

#include "nxgfx/canvas2d/canvas_context.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <optional>

namespace Zepra::WebCore::SvgGeometry {
namespace {

/// More characters than this in one <text> are not laid out
constexpr size_t kMaxCharacters = 20000;

std::string lowered(std::string s) {
    for (char& ch : s) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    return s;
}

struct Character {
    std::string bytes;                 // one code point
    const DOMElement* element = nullptr;
    std::optional<double> x, y;        // where an absolute position puts it
    double dx = 0, dy = 0;
};

float fontSizeOf(const CSSComputedStyle* style) { return style ? style->fontSize : 16; }

/// "10 20, 1em 5%": lengths in user units. `of` is what percentages are of.
std::vector<double> lengths(const std::string& list, float fontSize, double of) {
    std::vector<double> out;
    const char* at = list.c_str();
    while (out.size() < kMaxCharacters) {
        while (*at && (std::isspace(static_cast<unsigned char>(*at)) || *at == ',')) at++;
        if (!(std::isdigit(static_cast<unsigned char>(*at)) || *at == '-' || *at == '+' || *at == '.')) break;
        char* end = nullptr;
        double v = std::strtod(at, &end);
        if (end == at || !std::isfinite(v)) break;
        std::string unit;
        while (*end && !std::isspace(static_cast<unsigned char>(*end)) && *end != ',') unit += *end++;
        unit = lowered(unit);
        if (unit == "em") v *= fontSize;
        else if (unit == "ex" || unit == "ch") v *= fontSize * 0.5;
        else if (unit == "rem") v *= 16;
        else if (unit == "%") v *= of / 100;
        else if (unit == "pt") v *= 4.0 / 3;
        else if (unit == "pc") v *= 16;
        else if (unit == "in") v *= 96;
        else if (unit == "cm") v *= 96 / 2.54;
        else if (unit == "mm") v *= 96 / 25.4;
        else if (!unit.empty() && unit != "px") break;
        out.push_back(v);
        at = end;
    }
    return out;
}

struct Collector {
    const StyleLookup& styles;
    const Box& viewport;
    std::vector<Character> characters;
    bool afterSpace = true;   // white space at the start of the text goes

    void collect(const DOMElement* element, bool preserve, int depth) {
        const CSSComputedStyle* style = styles ? styles(element) : nullptr;
#pragma push_macro("None")
#undef None
        if (style && style->display == DisplayValue::None) return;
#pragma pop_macro("None")
        const std::string space = element->getAttribute("xml:space");
        if (!space.empty()) preserve = space == "preserve";
        const size_t first = characters.size();
        for (const auto& child : element->childNodes()) {
            if (child->nodeType() == NodeType::Text) {
                add(child->nodeValue(), element, preserve);
            } else if (child->nodeType() == NodeType::Element && depth < 64) {
                const auto* inner = static_cast<const DOMElement*>(child.get());
                const std::string tag = lowered(inner->tagName());
                if (tag == "tspan" || tag == "a") collect(inner, preserve, depth + 1);
            }
        }
        // Its position lists, by character; those of the elements in it were
        // put first and stand
        const float size = fontSizeOf(style);
        auto each = [&](const char* name, double of, auto&& put) {
            if (!element->hasAttribute(name)) return;
            const std::vector<double> values = lengths(element->getAttribute(name), size, of);
            for (size_t i = 0; i < values.size() && first + i < characters.size(); i++) put(characters[first + i], values[i]);
        };
        each("x", viewport.width, [](Character& c, double v) { if (!c.x) c.x = v; });
        each("y", viewport.height, [](Character& c, double v) { if (!c.y) c.y = v; });
        each("dx", viewport.width, [](Character& c, double v) { if (c.dx == 0) c.dx = v; });
        each("dy", viewport.height, [](Character& c, double v) { if (c.dy == 0) c.dy = v; });
    }

    void add(const std::string& text, const DOMElement* element, bool preserve) {
        for (size_t i = 0; i < text.size() && characters.size() < kMaxCharacters;) {
            const unsigned char lead = static_cast<unsigned char>(text[i]);
            size_t length = lead < 0xC0 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
            length = std::min(length, text.size() - i);
            std::string bytes = text.substr(i, length);
            i += length;
            const bool white = bytes == " " || bytes == "\n" || bytes == "\t" || bytes == "\r";
            if (white) {
                if (!preserve && afterSpace) continue;
                bytes = " ";
            }
            afterSpace = white;
            Character c;
            c.bytes = std::move(bytes);
            c.element = element;
            characters.push_back(std::move(c));
        }
    }
};

/// The CSS font shorthand canvas text takes
std::string fontOf(const CSSComputedStyle* style) {
    if (!style) return "16px serif";
    char size[32];
    std::snprintf(size, sizeof size, "%.4gpx ", style->fontSize);
    std::string font;
    if (style->fontStyle != FontStyle::Normal) font += "italic ";
    if (style->fontWeight != FontWeight::Normal) font += std::to_string(static_cast<int>(style->fontWeight)) + " ";
    return font + size + (style->fontFamily.empty() ? "sans-serif" : style->fontFamily);
}

/// How far the alphabetic baseline is below the one the text is placed by
double baselineShift(const CSSComputedStyle* style, const TextRun& run) {
    const std::string baseline = style && style->svgPaint ? style->svgPaint->dominantBaseline : std::string();
    if (baseline.empty() || baseline == "auto" || baseline == "alphabetic") return 0;
    if (baseline == "middle") return fontSizeOf(style) * 0.26;  // half the x-height
    if (baseline == "central") return (run.ascent - run.descent) / 2;
    if (baseline == "hanging") return run.ascent * 0.8;
    if (baseline == "mathematical") return run.ascent * 0.5;
    if (baseline == "text-top" || baseline == "text-before-edge") return run.ascent;
    return -run.descent;  // ideographic, text-bottom, text-after-edge
}

bool isInside(const DOMElement* element, const DOMElement* ancestor) {
    for (const DOMNode* n = element; n; n = n->parentNode()) if (n == ancestor) return true;
    return false;
}

}  // namespace

std::vector<TextRun> layoutText(const DOMElement* text, const StyleLookup& styles, const Box& viewport) {
    Zepra::Fonts::connectCanvasFonts();
    std::vector<TextRun> runs;
    if (!text) return runs;
    Collector collector{styles, viewport, {}, true};
    collector.collect(text, false, 0);
    std::vector<Character>& all = collector.characters;
    // (a space at the end of the text goes too)
    if (!all.empty() && collector.afterSpace && text->getAttribute("xml:space") != "preserve") all.pop_back();

    double x = 0, y = 0;       // the pen
    size_t chunk = 0;          // the first run of the anchored chunk
    double chunkStart = 0;
    auto anchor = [&](size_t end) {
        // text-anchor moves a chunk as a whole (SVG 2 §11.10.2.1)
        if (chunk >= end) return;
        const CSSComputedStyle* style = styles ? styles(runs[chunk].element) : nullptr;
        const std::string how = style && style->svgPaint ? style->svgPaint->textAnchor : std::string();
        const double shift = how == "middle" ? (x - chunkStart) / 2 : how == "end" ? x - chunkStart : 0;
        for (size_t i = chunk; i < end && shift != 0; i++) runs[i].x -= shift;
    };
    for (size_t i = 0; i < all.size();) {
        const Character& first = all[i];
        if (first.x || first.y || i == 0) {
            anchor(runs.size());
            chunk = runs.size();
            if (first.x) x = *first.x;
            if (first.y) y = *first.y;
            chunkStart = x;
        }
        x += first.dx;
        y += first.dy;
        TextRun run;
        run.element = first.element;
        std::string bytes = first.bytes;
        size_t end = i + 1;
        for (; end < all.size(); end++) {
            const Character& c = all[end];
            if (c.element != first.element || c.x || c.y || c.dx != 0 || c.dy != 0) break;
            bytes += c.bytes;
        }
        run.characters = end - i;
        i = end;
        const CSSComputedStyle* style = styles ? styles(run.element) : nullptr;
        NXRender::Canvas2D::TextOutline outline;
        const float letter = style ? style->letterSpacing : 0, word = style ? style->wordSpacing : 0;
        if (fontSizeOf(style) > 0 && !NXRender::Canvas2D::outlineText(fontOf(style), bytes, letter, word, outline)) {
            // (a family list canvas does not take)
            char font[48];
            std::snprintf(font, sizeof font, "%.4gpx sans-serif", fontSizeOf(style));
            NXRender::Canvas2D::outlineText(font, bytes, letter, word, outline);
        }
        run.path = std::move(outline.path);
        run.width = outline.width;
        run.ascent = outline.ascent;
        run.descent = outline.descent;
        run.x = x;
        run.y = y + baselineShift(style, run);
        x += run.width;
        runs.push_back(std::move(run));
    }
    anchor(runs.size());
    return runs;
}

const DOMElement* textRoot(const DOMElement* element) {
    for (const DOMNode* n = element; n; n = n->parentNode()) {
        if (n->nodeType() != NodeType::Element) return nullptr;
        const std::string tag = lowered(static_cast<const DOMElement*>(n)->tagName());
        if (tag == "text") return static_cast<const DOMElement*>(n);
        if (tag == "svg") return nullptr;
    }
    return nullptr;
}

bool textExtent(const DOMElement* element, const StyleLookup& styles, const Box& viewport, Box& box, double& advance,
                size_t& characters) {
    advance = 0;
    characters = 0;
    bool any = false;
    double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    for (const TextRun& run : layoutText(textRoot(element), styles, viewport)) {
        if (!isInside(run.element, element)) continue;
        advance += run.width;
        characters += run.characters;
        const double top = run.y - run.ascent, bottom = run.y + run.descent;
        x0 = any ? std::min(x0, run.x) : run.x;
        y0 = any ? std::min(y0, top) : top;
        x1 = any ? std::max(x1, run.x + run.width) : run.x + run.width;
        y1 = any ? std::max(y1, bottom) : bottom;
        any = true;
    }
    box = {x0, y0, x1 - x0, y1 - y0};
    return any;
}

}  // namespace Zepra::WebCore::SvgGeometry

namespace Zepra::WebCore::SvgInline {
namespace {

bool startsTag(const std::string& s, size_t at, const char* tag) {
    const size_t n = std::char_traits<char>::length(tag);
    if (s.compare(at, n, tag) != 0 || at + n >= s.size()) return false;
    const char next = s[at + n];
    return next == '>' || next == '/' || std::isspace(static_cast<unsigned char>(next));
}

/// Past the '>' of the tag at `at` (a quoted value may hold one)
size_t pastTag(const std::string& s, size_t at) {
    char quote = 0;
    for (; at < s.size(); at++) {
        if (quote) { if (s[at] == quote) quote = 0; }
        else if (s[at] == '"' || s[at] == '\'') quote = s[at];
        else if (s[at] == '>') return at + 1;
    }
    return std::string::npos;
}

}  // namespace

std::string withTextAsPaths(const std::string& svg) {
    if (svg.find("<text") == std::string::npos || svg.size() > (4u << 20)) return svg;
    // Where each <text>...</text> of the source is (not in comments and CDATA)
    std::vector<std::pair<size_t, size_t>> spans;
    for (size_t at = svg.find('<'); at != std::string::npos; at = svg.find('<', at)) {
        size_t end;
        if (svg.compare(at, 4, "<!--") == 0) {
            end = svg.find("-->", at + 4);
        } else if (svg.compare(at, 9, "<![CDATA[") == 0) {
            end = svg.find("]]>", at + 9);
        } else if (startsTag(svg, at, "<text")) {
            end = pastTag(svg, at);
            if (end == std::string::npos) return svg;
            if (svg[end - 2] != '/') {
                size_t close = svg.find("</text", end);
                while (close != std::string::npos && !startsTag(svg, close, "</text")) close = svg.find("</text", close + 1);
                end = close == std::string::npos ? close : pastTag(svg, close);
            }
            if (end == std::string::npos) return svg;
            spans.emplace_back(at, end);
        } else {
            end = at + 1;
        }
        if (end == std::string::npos) break;
        at = end;
    }
    if (spans.empty()) return svg;

    HTMLParser parser;
    std::unique_ptr<DOMDocument> document = parser.parse("<!doctype html><body>" + svg);
    if (!document) return svg;
    const std::vector<DOMElement*> texts = document->getElementsByTagName("text");
    if (texts.size() != spans.size()) return svg;   // not read the same way: leave it
    CSSEngine engine;
    engine.initialize(document.get());
    // A picture has no page around it: its text starts from the default font
    engine.addStyleSheet("html { font-family: serif }", StyleOrigin::UserAgent);
    for (DOMElement* sheet : document->getElementsByTagName("style")) engine.addStyleSheet(sheet->textContent());

    std::string out;
    size_t from = 0;
    for (size_t i = 0; i < spans.size(); i++) {
        out.append(svg, from, spans[i].first - from);
        out += textAsPaths(texts[i], &engine);
        from = spans[i].second;
    }
    out.append(svg, from, std::string::npos);
    return out;
}

}  // namespace Zepra::WebCore::SvgInline
