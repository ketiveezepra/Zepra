// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * style_resolver.cpp - CSS Style Resolution
 * 
 * Implements style resolution per W3C CSS Cascade spec:
 * 1. Collect matching rules from all stylesheets
 * 2. Apply cascade to determine winning values
 * 3. Handle inheritance for inheritable properties
 * 4. Compute final values
 * 
 */

#include "css/custom_properties.hpp"
#include "css/css_engine.hpp"
#include "browser/css_filter.h"
#include "browser/dom.hpp"
#include "css/presentational_hints.hpp"
#include "css/media_query.hpp"
#include "css/css_value_text.hpp"
#include <sstream>
#include <algorithm>
#include <iostream>
#include <cmath>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <unordered_map>
#include <unordered_set>

namespace Zepra::WebCore {

// ============================================================================
// Helpers
// ============================================================================

// A border whose style is none or hidden computes to a width of 0
// (CSS Backgrounds 3 §3.3)
static void zeroUnstyledBorders(CSSComputedStyle& style) {
    auto none = [](BorderStyle b) { return b == BorderStyle::None || b == BorderStyle::Hidden; };
    if (none(style.borderTopStyle)) style.borderTopWidth = 0;
    if (none(style.borderRightStyle)) style.borderRightWidth = 0;
    if (none(style.borderBottomStyle)) style.borderBottomWidth = 0;
    if (none(style.borderLeftStyle)) style.borderLeftWidth = 0;
    BorderStyle outline = BorderStyle::None;
    if (style.outlineStyle != "auto" && (!parseBorderStyle(style.outlineStyle, outline) || none(outline)))
        style.outlineWidth = 0;
}

// Border and outline widths start out as medium (§3.3), which shows as soon
// as a style is declared: "border-style: solid" alone draws 3px
static void startAtMediumBorders(CSSComputedStyle& style) {
    style.borderTopWidth = style.borderRightWidth = style.borderBottomWidth = style.borderLeftWidth = 3;
    style.outlineWidth = 3;
}

// A border colour left at its initial value, or declared as currentColor,
// is the element's own `color` (CSS Backgrounds 3 §3.1), whatever order
// color and the border declarations came in
static void resolveCurrentColorBorders(CSSComputedStyle& style) {
    CSSColor* sides[4] = {&style.borderTopColor, &style.borderRightColor, &style.borderBottomColor,
                          &style.borderLeftColor};
    for (int i = 0; i < 4; i++)
        if (!(style.borderColorSet & (1u << i))) *sides[i] = style.color;
    if (style.backgroundCurrentColor) style.backgroundColor = style.color;
    if (style.outlineCurrentColor) style.outlineColor = style.color;
}

static bool isCurrentColorKeyword(const std::string& value) {
    std::string v = value;
    std::transform(v.begin(), v.end(), v.begin(), ::tolower);
    return v == "currentcolor";
}

// Space-separated values; a function's arguments ("calc(1px + 2px) 0") stay
// together
static std::vector<std::string> splitValues(const std::string& value) {
    std::vector<std::string> parts;
    std::string token;
    int depth = 0;
    for (char c : value) {
        if (c == '(') depth++;
        else if (c == ')' && depth > 0) depth--;
        if (depth == 0 && std::isspace(static_cast<unsigned char>(c))) {
            if (!token.empty()) parts.push_back(token);
            token.clear();
            continue;
        }
        token += c;
    }
    if (!token.empty()) parts.push_back(token);
    return parts;
}

// A comma-separated list's items, trimmed; commas inside functions stay
static std::vector<std::string> splitCommaList(const std::string& value) {
    std::vector<std::string> items;
    std::string item;
    int depth = 0;
    auto flush = [&]() {
        size_t a = item.find_first_not_of(" \t\r\n\f"), b = item.find_last_not_of(" \t\r\n\f");
        items.push_back(a == std::string::npos ? "" : item.substr(a, b - a + 1));
        item.clear();
    };
    for (char c : value) {
        if (c == '(') depth++;
        else if (c == ')' && depth > 0) depth--;
        if (c == ',' && depth == 0) {
            flush();
            continue;
        }
        item += c;
    }
    flush();
    return items;
}

static std::string lowerAscii(std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

// A <number> or <integer> property value (CSS Values 4 §5): the number as
// written, or a math function that comes to a number ("calc(10 * -1)",
// "calc(var(--z) + 1)" once substituted). False for anything else.
static bool readNumberValue(const std::string& value, const CSSLengthContext& ctx, float& out) {
    if (isCSSMathFunction(value)) {
        CSSMathValue math;
        if (!evaluateCSSMath(value, ctx, math) || !math.isNumber || !std::isfinite(math.number)) return false;
        out = math.number;
        return true;
    }
    const char* begin = value.c_str();
    char* end = nullptr;
    const float number = std::strtof(begin, &end);
    if (end == begin || *end != '\0' || !std::isfinite(number)) return false;
    out = number;
    return true;
}

// font-weight: bolder / lighter against the inherited weight (CSS Fonts 4
// §2.2.1, the table of relative weights)
static int relativeFontWeight(int inherited, bool bolder) {
    if (bolder) {
        if (inherited < 350) return 400;
        if (inherited < 550) return 700;
        return inherited < 900 ? 900 : inherited;
    }
    if (inherited < 100) return inherited;
    if (inherited < 550) return 100;
    return inherited < 750 ? 400 : 700;
}

// "1.5s", "200ms": a <time>
static bool isTimeToken(const std::string& token) {
    std::string t = lowerAscii(token);
    size_t unit = t.size() >= 2 && t.compare(t.size() - 2, 2, "ms") == 0 ? 2 : (!t.empty() && t.back() == 's' ? 1 : 0);
    if (!unit || t.size() == unit) return false;
    char* end = nullptr;
    std::string number = t.substr(0, t.size() - unit);
    std::strtod(number.c_str(), &end);
    return end && *end == '\0';
}

// The animation shorthand (CSS Animations 1 §3.11) split into the
// longhands this engine uses: per animation a duration, an easing (ignored),
// a delay, an iteration count, a direction, a fill mode, a play state
// (ignored) and a name, in any order
// A <easing-function> token (CSS Easing 1)
static bool isEasingToken(const std::string& t) {
    return t == "linear" || t == "ease" || t == "ease-in" || t == "ease-out" || t == "ease-in-out" ||
           t == "step-start" || t == "step-end" || t.rfind("cubic-bezier(", 0) == 0 || t.rfind("steps(", 0) == 0 ||
           t.rfind("linear(", 0) == 0;
}

// transition: one list entry per transition, each "property duration
// easing delay" in any order (CSS Transitions 1 §2.5)
static void setTransitionShorthand(CSSComputedStyle& style, const std::string& value) {
    std::string properties, durations, delays, easings;
    auto append = [](std::string& list, const std::string& item) {
        if (!list.empty()) list += ", ";
        list += item;
    };
    for (const std::string& single : splitCommaList(value)) {
        std::string property, duration, delay, easing;
        for (const std::string& token : splitValues(single)) {
            std::string t = lowerAscii(token);
            if (isTimeToken(t)) (duration.empty() ? duration : delay) = t;
            else if (isEasingToken(t)) easing = t;
            else if (property.empty()) property = t;
        }
        append(properties, property.empty() ? "all" : property);
        append(durations, duration.empty() ? "0s" : duration);
        append(delays, delay.empty() ? "0s" : delay);
        append(easings, easing.empty() ? "ease" : easing);
    }
    style.transitionProperty = properties;
    style.transitionDuration = durations;
    style.transitionDelay = delays;
    style.transitionTimingFunction = easings;
}

static void setAnimationShorthand(CSSComputedStyle& style, const std::string& value) {
    std::string names, durations, delays, counts, directions, fills, easings, states;
    auto append = [](std::string& list, const std::string& item) {
        if (!list.empty()) list += ", ";
        list += item;
    };
    for (const std::string& single : splitCommaList(value)) {
        std::string name, duration, delay, count, direction, fill, easing, state;
        for (const std::string& token : splitValues(single)) {
            std::string t = lowerAscii(token);
            if (isTimeToken(t)) {
                (duration.empty() ? duration : delay) = t;
            } else if (t == "infinite" || (!t.empty() && (std::isdigit(static_cast<unsigned char>(t[0])) || t[0] == '.'))) {
                count = t;
            } else if (t == "normal" || t == "reverse" || t == "alternate" || t == "alternate-reverse") {
                direction = t;
            } else if (t == "forwards" || t == "backwards" || t == "both") {
                fill = t;
            } else if (t == "none") {
                if (name.empty()) name = t;
                else fill = t;
            } else if (t == "running" || t == "paused") {
                state = t;
            } else if (isEasingToken(t)) {
                easing = t;
            } else if (t.find('(') != std::string::npos) {
                // not a keyframes name
            } else {
                name = token;   // a <keyframes-name> keeps its case
            }
        }
        append(names, name.empty() ? "none" : name);
        append(durations, duration.empty() ? "0s" : duration);
        append(delays, delay.empty() ? "0s" : delay);
        append(counts, count.empty() ? "1" : count);
        append(directions, direction.empty() ? "normal" : direction);
        append(fills, fill.empty() ? "none" : fill);
        append(easings, easing.empty() ? "ease" : easing);
        append(states, state.empty() ? "running" : state);
    }
    style.animationTimingFunction = easings;
    style.animationPlayState = states;
    style.animationName = names;
    style.animationDuration = durations;
    style.animationDelay = delays;
    style.animationIterationCount = counts;
    style.animationDirection = directions;
    style.animationFillMode = fills;
}

// Logical properties mapped to the physical ones for horizontal-tb, ltr
// (CSS Logical 1): block is top/bottom, inline is left/right (right/left in
// rtl, see physicalSide). Two-value shorthands give start then end.
static const std::unordered_map<std::string, std::pair<const char*, const char*>> kLogicalShorthands = {
    {"margin-inline", {"margin-left", "margin-right"}},
    {"margin-block", {"margin-top", "margin-bottom"}},
    {"padding-inline", {"padding-left", "padding-right"}},
    {"padding-block", {"padding-top", "padding-bottom"}},
    {"border-inline", {"border-left", "border-right"}},
    {"border-block", {"border-top", "border-bottom"}},
    {"border-inline-width", {"border-left-width", "border-right-width"}},
    {"border-block-width", {"border-top-width", "border-bottom-width"}},
    {"border-inline-style", {"border-left-style", "border-right-style"}},
    {"border-block-style", {"border-top-style", "border-bottom-style"}},
    {"border-inline-color", {"border-left-color", "border-right-color"}},
    {"border-block-color", {"border-top-color", "border-bottom-color"}},
};
static const std::unordered_map<std::string, const char*> kLogicalLonghands = {
    {"margin-inline-start", "margin-left"},   {"margin-inline-end", "margin-right"},
    {"margin-block-start", "margin-top"},     {"margin-block-end", "margin-bottom"},
    {"padding-inline-start", "padding-left"}, {"padding-inline-end", "padding-right"},
    {"padding-block-start", "padding-top"},   {"padding-block-end", "padding-bottom"},
    {"border-inline-start", "border-left"},   {"border-inline-end", "border-right"},
    {"border-block-start", "border-top"},     {"border-block-end", "border-bottom"},
    {"border-inline-start-width", "border-left-width"}, {"border-inline-end-width", "border-right-width"},
    {"border-block-start-width", "border-top-width"},   {"border-block-end-width", "border-bottom-width"},
    {"border-inline-start-style", "border-left-style"}, {"border-inline-end-style", "border-right-style"},
    {"border-block-start-style", "border-top-style"},   {"border-block-end-style", "border-bottom-style"},
    {"border-inline-start-color", "border-left-color"}, {"border-inline-end-color", "border-right-color"},
    {"border-block-start-color", "border-top-color"},   {"border-block-end-color", "border-bottom-color"},
    {"inline-size", "width"},         {"block-size", "height"},
    {"min-inline-size", "min-width"}, {"min-block-size", "min-height"},
    {"max-inline-size", "max-width"}, {"max-block-size", "max-height"},
};

// An inline side for the element's direction
static std::string physicalSide(std::string property, bool rtl) {
    if (!rtl) return property;
    if (size_t left = property.find("left"); left != std::string::npos) return property.replace(left, 4, "right");
    if (size_t right = property.find("right"); right != std::string::npos) return property.replace(right, 5, "left");
    return property;
}

static std::string trimGridText(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

// A custom ident in grid placement (a line or area name), not a number,
// span or auto
static bool isGridIdent(const std::string& s) {
    if (s.empty() || s == "auto" || s.rfind("span", 0) == 0) return false;
    return !(std::isdigit(static_cast<unsigned char>(s[0])) || s[0] == '-' || s[0] == '+');
}

// rem in a grid track list becomes px (computed values are absolute, and
// layout does not know the root's font size). Strings and [line names] stay
static std::string absoluteGridTracks(const std::string& text, float rootFontSize) {
    std::string out;
    auto identifier = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-'; };
    for (size_t i = 0; i < text.size();) {
        const char c = text[i];
        if (c == '"' || c == '\'' || c == '[') {
            const size_t end = std::min(text.find(c == '[' ? ']' : c, i + 1), text.size() - 1);
            out.append(text, i, end + 1 - i);
            i = end + 1;
            continue;
        }
        const bool digit = std::isdigit(static_cast<unsigned char>(c)) || c == '.';
        if (digit && (i == 0 || !identifier(text[i - 1]) || text[i - 1] == '-')) {
            char* after = nullptr;
            const float value = std::strtof(text.c_str() + i, &after);
            const size_t end = static_cast<size_t>(after - text.c_str());
            if (end > i && lowerAscii(text.substr(end, 3)) == "rem" && (end + 3 >= text.size() || !identifier(text[end + 3]))) {
                char px[32];
                std::snprintf(px, sizeof px, "%gpx", value * rootFontSize);
                out += px;
                i = end + 3;
                continue;
            }
            if (end > i) {
                out.append(text, i, end - i);
                i = end;
                continue;
            }
        }
        out += c;
        i++;
    }
    return out;
}

// Splits a grid shorthand at its "/", outside strings and brackets; false
// without one
static bool splitGridSlash(const std::string& value, std::string& before, std::string& after) {
    int depth = 0;
    char quote = 0;
    for (size_t i = 0; i < value.size(); ++i) {
        const char c = value[i];
        if (quote) { if (c == quote) quote = 0; continue; }
        if (c == '"' || c == '\'') quote = c;
        else if (c == '(' || c == '[') depth++;
        else if (c == ')' || c == ']') depth--;
        else if (c == '/' && depth == 0) {
            before = trimGridText(value.substr(0, i));
            after = trimGridText(value.substr(i + 1));
            return true;
        }
    }
    before = trimGridText(value);
    after.clear();
    return false;
}

// The strings form of grid-template (CSS Grid 1 §7.4): [names]? "areas"
// <row size>? [names]? ...; a row without a size is auto
static void splitGridStrings(const std::string& head, std::string& areas, std::string& rows) {
    areas.clear();
    rows.clear();
    bool open = false;  // the last string still has no row size
    auto closeRow = [&] {
        if (open) rows += "auto ";
        open = false;
    };
    for (size_t i = 0; i < head.size();) {
        const char c = head[i];
        if (std::isspace(static_cast<unsigned char>(c))) { ++i; continue; }
        size_t end = i;
        if (c == '"' || c == '\'') {
            closeRow();
            end = std::min(head.find(c, i + 1), head.size() - 1) + 1;
            areas += head.substr(i, end - i) + " ";
            open = true;
        } else if (c == '[') {
            closeRow();
            end = std::min(head.find(']', i), head.size() - 1) + 1;
            rows += head.substr(i, end - i) + " ";
        } else {
            int depth = 0;
            for (; end < head.size(); ++end) {
                const char d = head[end];
                if (d == '(') depth++;
                else if (d == ')') depth--;
                else if (depth == 0 && (std::isspace(static_cast<unsigned char>(d)) || d == '"' || d == '\'' || d == '[')) break;
            }
            rows += head.substr(i, end - i) + " ";
            open = false;
        }
        i = end;
    }
    closeRow();
    areas = trimGridText(areas);
    rows = trimGridText(rows);
}

// grid-row / grid-column: <start> [/ <end>]; a lone name is also the end
static void splitGridLine(const std::string& value, std::string& start, std::string& end) {
    auto slash = value.find('/');
    start = trimGridText(value.substr(0, slash));
    if (slash != std::string::npos) end = trimGridText(value.substr(slash + 1));
    else end = isGridIdent(start) ? start : "auto";
}

// justify-items/-self, align-items/-self values (normal and legacy are stretch)
static JustifyAlign parseSelfAlign(const std::string& raw, JustifyAlign normal) {
    std::string v = raw;
    if (v.rfind("safe ", 0) == 0) v = v.substr(5);
    if (v.rfind("unsafe ", 0) == 0) v = v.substr(7);
    if (v == "start" || v == "flex-start" || v == "self-start" || v == "left") return JustifyAlign::Start;
    if (v == "end" || v == "flex-end" || v == "self-end" || v == "right") return JustifyAlign::End;
    if (v == "center") return JustifyAlign::Center;
    if (v == "stretch") return JustifyAlign::Stretch;
    if (v == "baseline" || v == "first baseline" || v == "last baseline") return JustifyAlign::Baseline;
    if (v == "auto") return JustifyAlign::Auto;
    return normal;
}

// ============================================================================
// Properties that inherit (per CSS spec)
// ============================================================================

// Static list of inheritable properties (from MDN)
static const std::unordered_set<std::string> INHERITED_PROPERTIES = {
    // Typography
    "color", "color-scheme", "font", "font-family", "font-size", "font-style", 
    "font-weight", "font-stretch", "font-width", "font-optical-sizing", "font-variation-settings",
    "font-variant", "font-variant-caps", "text-shadow", "text-underline-offset", "line-height", "letter-spacing",
    "word-spacing", "overflow-wrap", "word-wrap", "word-break", "text-align", "text-indent", "text-transform",
    "white-space", "tab-size", "-moz-tab-size", "direction", "-webkit-text-fill-color", "-webkit-text-stroke",
    "-webkit-text-stroke-width", "-webkit-text-stroke-color",
    // Lists
    "list-style", "list-style-image", "list-style-position", "list-style-type",
    // Other
    "visibility", "cursor", "pointer-events", "border-spacing", "border-collapse", "caption-side", "quotes", "orphans", "widows",
    // SVG painting
    "fill", "stroke", "stroke-width", "stroke-linecap", "stroke-linejoin", "stroke-miterlimit",
    "stroke-dasharray", "stroke-dashoffset", "fill-opacity", "stroke-opacity", "fill-rule",
    "text-anchor", "dominant-baseline"
};

// The computed values behind each property, copied as one for inherit,
// initial and unset. Shorthands copy all of their longhands'.
using CopyFields = void (*)(CSSComputedStyle& to, const CSSComputedStyle& from);

template <auto... Fields>
static void copyFields(CSSComputedStyle& to, const CSSComputedStyle& from) {
    ((to.*Fields = from.*Fields), ...);
}

static void copyBorderColor(CSSComputedStyle& to, const CSSComputedStyle& from, unsigned sides) {
    if (sides & 1) to.borderTopColor = from.borderTopColor;
    if (sides & 2) to.borderRightColor = from.borderRightColor;
    if (sides & 4) to.borderBottomColor = from.borderBottomColor;
    if (sides & 8) to.borderLeftColor = from.borderLeftColor;
    to.borderColorSet = static_cast<uint8_t>((to.borderColorSet & ~sides) | (from.borderColorSet & sides));
}

// The SVG painting properties kept in CSSComputedStyle::svgPaint, by name
static std::string CSSComputedStyle::SvgPaint::* svgPaintField(const std::string& property) {
    using P = CSSComputedStyle::SvgPaint;
    static const std::unordered_map<std::string, std::string P::*> fields = {
        {"stroke", &P::stroke}, {"stroke-width", &P::strokeWidth}, {"stroke-linecap", &P::strokeLinecap},
        {"stroke-linejoin", &P::strokeLinejoin}, {"stroke-miterlimit", &P::strokeMiterlimit},
        {"stroke-dasharray", &P::strokeDasharray}, {"stroke-dashoffset", &P::strokeDashoffset},
        {"fill-opacity", &P::fillOpacity}, {"stroke-opacity", &P::strokeOpacity}, {"fill-rule", &P::fillRule},
        {"text-anchor", &P::textAnchor}, {"dominant-baseline", &P::dominantBaseline},
    };
    auto found = fields.find(property);
    return found != fields.end() ? found->second : nullptr;
}

// Sets one of them: the group is shared with the parent until then
static void setSvgPaint(CSSComputedStyle& style, std::string CSSComputedStyle::SvgPaint::* field,
                        const std::string& value) {
    if ((style.svgPaint ? (*style.svgPaint).*field : std::string()) == value) return;
    auto own = style.svgPaint ? std::make_shared<CSSComputedStyle::SvgPaint>(*style.svgPaint)
                              : std::make_shared<CSSComputedStyle::SvgPaint>();
    (*own).*field = value;
    style.svgPaint = std::move(own);
}

template <auto Field>
static void copySvgPaint(CSSComputedStyle& to, const CSSComputedStyle& from) {
    setSvgPaint(to, Field, from.svgPaint ? (*from.svgPaint).*Field : std::string());
}

// The properties kept in CSSComputedStyle::effects, by name
static std::string CSSComputedStyle::Effects::* effectField(const std::string& property) {
    using E = CSSComputedStyle::Effects;
    static const std::unordered_map<std::string, std::string E::*> fields = {
        {"perspective-origin", &E::perspectiveOrigin}, {"transform-style", &E::transformStyle},
        {"backface-visibility", &E::backfaceVisibility}, {"transform-box", &E::transformBox},
        {"clip-path", &E::clipPath}, {"cx", &E::cx}, {"cy", &E::cy}, {"r", &E::r}, {"x", &E::x}, {"y", &E::y},
        {"rx", &E::rx}, {"ry", &E::ry}, {"d", &E::d},
        {"-webkit-perspective-origin", &E::perspectiveOrigin}, {"-webkit-transform-style", &E::transformStyle},
        {"-webkit-backface-visibility", &E::backfaceVisibility}, {"-webkit-clip-path", &E::clipPath},
    };
    auto found = fields.find(property);
    return found != fields.end() ? found->second : nullptr;
}

static void setEffect(CSSComputedStyle& style, std::string CSSComputedStyle::Effects::* field, const std::string& value) {
    if ((style.effects ? (*style.effects).*field : std::string()) == value) return;
    auto own = style.effects ? std::make_shared<CSSComputedStyle::Effects>(*style.effects)
                             : std::make_shared<CSSComputedStyle::Effects>();
    (*own).*field = value;
    style.effects = std::move(own);
}

template <auto Field>
static void copyEffect(CSSComputedStyle& to, const CSSComputedStyle& from) {
    setEffect(to, Field, from.effects ? (*from.effects).*Field : std::string());
}

// The vertical radius of one corner, `px` below 0 for the horizontal one
static void setVerticalRadius(CSSComputedStyle& style, int corner, float px, float percent) {
    if (px < 0 && (!style.effects || style.effects->verticalRadius[corner] < 0)) return;
    auto own = style.effects ? std::make_shared<CSSComputedStyle::Effects>(*style.effects)
                             : std::make_shared<CSSComputedStyle::Effects>();
    own->verticalRadius[corner] = px;
    own->verticalRadiusPercent[corner] = px < 0 ? 0 : percent;
    own->verticalRadii = false;
    for (float r : own->verticalRadius) own->verticalRadii = own->verticalRadii || r >= 0;
    style.effects = std::move(own);
}

template <int First, int Last>
static void copyVerticalRadii(CSSComputedStyle& to, const CSSComputedStyle& from) {
    for (int i = First; i <= Last; i++)
        setVerticalRadius(to, i, from.effects ? from.effects->verticalRadius[i] : -1,
                          from.effects ? from.effects->verticalRadiusPercent[i] : 0);
}

// font-stretch as a percentage (CSS Fonts 4 §2.3), below 0 when invalid
static float fontStretchPercent(const std::string& keyword) {
    static const std::unordered_map<std::string, float> kWidths = {
        {"ultra-condensed", 50.0f}, {"extra-condensed", 62.5f}, {"condensed", 75.0f}, {"semi-condensed", 87.5f},
        {"normal", 100.0f}, {"semi-expanded", 112.5f}, {"expanded", 125.0f}, {"extra-expanded", 150.0f},
        {"ultra-expanded", 200.0f}};
    if (auto found = kWidths.find(keyword); found != kWidths.end()) return found->second;
    char* end = nullptr;
    const float value = std::strtof(keyword.c_str(), &end);
    return end != keyword.c_str() && end[0] == '%' && end[1] == 0 && std::isfinite(value) && value >= 0 ? value : -1.0f;
}

// font-variation-settings (CSS Fonts 4 §8): "normal" or a comma list of a
// four-letter axis tag in quotes and a number, kept by tag, the last of one
// tag winning. False when it is not valid.
static bool fontVariationSettings(const std::string& value, std::vector<std::pair<std::string, float>>& out) {
    out.clear();
    if (lowerAscii(value) == "normal") return true;
    std::map<std::string, float> axes;
    const char* p = value.c_str();
    auto space = [&] { while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == '\f') p++; };
    for (;;) {
        space();
        const char quote = *p;
        if (quote != '"' && quote != '\'') return false;
        std::string tag;
        for (p++; *p && *p != quote; p++) tag += *p;
        if (*p != quote || tag.size() != 4) return false;
        p++;
        for (unsigned char c : tag) if (c < 0x20 || c > 0x7E) return false;
        space();
        // (of what strtof reads, "0x10", "inf" and "nan" are not CSS numbers)
        const std::string digits(p, std::strspn(p, "+-.0123456789eE"));
        char* end = nullptr;
        const float number = std::strtof(digits.c_str(), &end);
        if (digits.empty() || *end != 0 || !std::isfinite(number)) return false;
        axes[tag] = number;
        p += digits.size();
        space();
        if (*p == 0) break;
        if (*p++ != ',') return false;
    }
    out.assign(axes.begin(), axes.end());
    return true;
}

// The declarations of these that are not valid are dropped when parsed
bool isFontAxesValue(const std::string& property, const std::string& value) {
    const std::string keyword = lowerAscii(value);
    if (property == "font-optical-sizing") return keyword == "auto" || keyword == "none";
    if (property == "font-stretch" || property == "font-width") return isCSSMathFunction(keyword) || fontStretchPercent(keyword) >= 0;
    std::vector<std::pair<std::string, float>> settings;
    return fontVariationSettings(value, settings);
}

template <typename Change>
static void changeFontAxes(CSSComputedStyle& style, Change change) {
    auto own = style.fontAxes ? std::make_shared<CSSComputedStyle::FontAxes>(*style.fontAxes)
                              : std::make_shared<CSSComputedStyle::FontAxes>();
    change(*own);
    if (own->stretch == 100 && own->opticalSizing && own->settings.empty()) style.fontAxes.reset();
    else own->updateKey(), style.fontAxes = std::move(own);
}

template <auto Field>
static void copyFontAxis(CSSComputedStyle& to, const CSSComputedStyle& from) {
    static const CSSComputedStyle::FontAxes kInitial;
    if (to.fontAxes == from.fontAxes) return;
    changeFontAxes(to, [&](CSSComputedStyle::FontAxes& axes) { axes.*Field = (from.fontAxes ? *from.fontAxes : kInitial).*Field; });
}

static bool isSvgLength(const std::string& token);

// The checked value of one of them, empty when the declaration is invalid
static std::string effectValue(const std::string& property, const std::string& raw) {
    const size_t first = raw.find_first_not_of(" \t\r\n\f");
    if (first == std::string::npos) return {};
    const std::string value = raw.substr(first, raw.find_last_not_of(" \t\r\n\f") - first + 1);
    std::string keyword = value;
    for (char& ch : keyword) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    auto ends = [&](const char* name) {
        const size_t n = std::strlen(name);
        return property.size() >= n && property.compare(property.size() - n, n, name) == 0;
    };
    if (ends("transform-style")) return keyword == "flat" || keyword == "preserve-3d" ? keyword : "";
    if (ends("backface-visibility")) return keyword == "visible" || keyword == "hidden" ? keyword : "";
    if (property == "transform-box") {
        return keyword == "view-box" || keyword == "fill-box" || keyword == "stroke-box" || keyword == "border-box" ||
               keyword == "content-box" ? keyword : "";
    }
    if (ends("perspective-origin")) return keyword;
    if (ends("clip-path")) return keyword == "none" || keyword.find('(') != std::string::npos ? value : "";
    if (property == "d") {
        if (keyword == "none") return keyword;
        const size_t open = value.find_first_of("\"'"), close = value.find_last_of("\"'");
        if (keyword.rfind("path(", 0) != 0 || open == std::string::npos || close <= open) return {};
        return value.substr(open + 1, close - open - 1);
    }
    return keyword == "auto" || isSvgLength(keyword) ? keyword : "";   // cx, cy, r, x, y, rx, ry
}

// Whether a filter or backdrop-filter value is one: a list with an unknown
// function or a bad argument is ignored as a whole. (References to SVG
// filters are valid, though not drawn.)
bool isFilterValue(const std::string& value) {
    std::vector<ZepraBrowser::FilterOp> ops;
    return value.find("url(") != std::string::npos || ZepraBrowser::parseFilterList(value, 16, 0, ops);
}

// A paint (SVG 2 §13.2) as its computed value: none, currentcolor, a url()
// reference as written, or the colour as rgb()/rgba(). Empty: not a paint.
static std::string svgPaintValue(const std::string& value) {
    const size_t first = value.find_first_not_of(" \t\r\n\f");
    if (first == std::string::npos) return {};
    const std::string paint = value.substr(first, value.find_last_not_of(" \t\r\n\f") - first + 1);
    std::string keyword = paint;
    for (char& ch : keyword) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    if (keyword == "none" || keyword == "currentcolor") return keyword;
    if (keyword.rfind("url(", 0) == 0) return paint;
    CSSColor c;
    if (!CSSColor::tryParse(paint, c)) return {};
    char text[64];
    if (c.a == 255) std::snprintf(text, sizeof text, "rgb(%d, %d, %d)", c.r, c.g, c.b);
    else std::snprintf(text, sizeof text, "rgba(%d, %d, %d, %.3g)", c.r, c.g, c.b, c.a / 255.0);
    return text;
}

// One <number>, <length> or <percentage> of an SVG property ("2", "1.5px",
// ".125rem", "50%"): a number with an optional unit of letters or %
static bool isSvgLength(const std::string& token) {
    if (token.empty()) return false;
    char* end = nullptr;
    const float number = std::strtof(token.c_str(), &end);
    if (end == token.c_str() || !std::isfinite(number)) return false;
    const std::string unit(end);
    if (unit == "%") return true;
    if (unit.size() > 4) return false;
    for (char ch : unit) if (ch < 'a' || ch > 'z') return false;
    return true;
}

// The checked value of an SVG painting property other than a paint, empty
// when the declaration is invalid (it is then passed over)
static std::string svgPaintPropertyValue(const std::string& property, const std::string& raw) {
    std::string value;
    for (char ch : raw) value += (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
    const size_t first = value.find_first_not_of(" \t\r\n\f");
    if (first == std::string::npos) return {};
    value = value.substr(first, value.find_last_not_of(" \t\r\n\f") - first + 1);
    if (property == "stroke-linecap") return value == "butt" || value == "round" || value == "square" ? value : "";
    if (property == "stroke-linejoin") {
        if (value == "miter-clip" || value == "arcs") return "miter";   // drawn as miter
        return value == "miter" || value == "round" || value == "bevel" ? value : "";
    }
    if (property == "fill-rule") return value == "nonzero" || value == "evenodd" ? value : "";
    if (property == "text-anchor") return value == "start" || value == "middle" || value == "end" ? value : "";
    if (property == "dominant-baseline") {
        static const char* const kBaselines[] = {"auto", "middle", "central", "hanging", "alphabetic", "ideographic", "mathematical",
                                                 "text-top", "text-bottom", "text-before-edge", "text-after-edge"};
        for (const char* known : kBaselines) if (value == known) return value;
        return {};
    }
    if (property == "fill-opacity" || property == "stroke-opacity") {
        char* end = nullptr;
        float alpha = std::strtof(value.c_str(), &end);
        if (end == value.c_str() || !std::isfinite(alpha)) return {};
        if (std::string(end) == "%") alpha /= 100.0f;
        else if (*end) return {};
        char text[32];
        std::snprintf(text, sizeof text, "%.4g", std::clamp(alpha, 0.0f, 1.0f));
        return text;
    }
    if (property == "stroke-miterlimit") {
        char* end = nullptr;
        const float limit = std::strtof(value.c_str(), &end);
        return end != value.c_str() && !*end && limit >= 1 ? value : "";
    }
    if (property == "stroke-dasharray") {
        if (value == "none") return value;
        // Lengths and percentages, none negative, separated by commas or spaces
        std::string list;
        size_t at = 0;
        while (at < value.size()) {
            const size_t start = value.find_first_not_of(", \t\r\n\f", at);
            if (start == std::string::npos) break;
            size_t stop = value.find_first_of(", \t\r\n\f", start);
            if (stop == std::string::npos) stop = value.size();
            const std::string token = value.substr(start, stop - start);
            if (!isSvgLength(token) || token[0] == '-') return {};
            if (!list.empty()) list += ' ';
            list += token;
            at = stop;
        }
        return list;
    }
    // stroke-width (not negative), stroke-dashoffset
    if (!isSvgLength(value) || (property == "stroke-width" && value[0] == '-')) return {};
    return value;
}

static const std::unordered_map<std::string, CopyFields>& propertyFields() {
    using S = CSSComputedStyle;
    static const std::unordered_map<std::string, CopyFields> fields = {
#define F(name, ...) {name, copyFields<__VA_ARGS__>}
        F("color", &S::color, &S::colorFromScheme), F("color-scheme", &S::colorScheme), F("display", &S::display, &S::flowRoot), F("position", &S::position),
        F("visibility", &S::visibility), F("box-sizing", &S::boxSizing), F("opacity", &S::opacity),
        F("float", &S::cssFloat), F("clear", &S::cssClear),
        F("clip", &S::hasClipRect, &S::clipTop, &S::clipRight, &S::clipBottom, &S::clipLeft),
        F("width", &S::width), F("height", &S::height), F("min-width", &S::minWidth), F("min-height", &S::minHeight),
        F("max-width", &S::maxWidth), F("max-height", &S::maxHeight),
        F("margin", &S::marginTop, &S::marginRight, &S::marginBottom, &S::marginLeft),
        F("margin-top", &S::marginTop), F("margin-right", &S::marginRight), F("margin-bottom", &S::marginBottom),
        F("margin-left", &S::marginLeft),
        F("padding", &S::paddingTop, &S::paddingRight, &S::paddingBottom, &S::paddingLeft),
        F("padding-top", &S::paddingTop), F("padding-right", &S::paddingRight), F("padding-bottom", &S::paddingBottom),
        F("padding-left", &S::paddingLeft),
        F("border-width", &S::borderTopWidth, &S::borderRightWidth, &S::borderBottomWidth, &S::borderLeftWidth),
        F("border-top-width", &S::borderTopWidth), F("border-right-width", &S::borderRightWidth),
        F("border-bottom-width", &S::borderBottomWidth), F("border-left-width", &S::borderLeftWidth),
        F("border-style", &S::borderTopStyle, &S::borderRightStyle, &S::borderBottomStyle, &S::borderLeftStyle),
        F("border-top-style", &S::borderTopStyle), F("border-right-style", &S::borderRightStyle),
        F("border-bottom-style", &S::borderBottomStyle), F("border-left-style", &S::borderLeftStyle),
        {"border-color", [](S& to, const S& from) { copyBorderColor(to, from, 15); }},
        {"border-top-color", [](S& to, const S& from) { copyBorderColor(to, from, 1); }},
        {"border-right-color", [](S& to, const S& from) { copyBorderColor(to, from, 2); }},
        {"border-bottom-color", [](S& to, const S& from) { copyBorderColor(to, from, 4); }},
        {"border-left-color", [](S& to, const S& from) { copyBorderColor(to, from, 8); }},
        {"border-radius", [](S& to, const S& from) {
            copyFields<&S::borderTopLeftRadius, &S::borderTopRightRadius, &S::borderBottomRightRadius,
                       &S::borderBottomLeftRadius, &S::borderTopLeftRadiusPercent, &S::borderTopRightRadiusPercent,
                       &S::borderBottomRightRadiusPercent, &S::borderBottomLeftRadiusPercent>(to, from);
            copyVerticalRadii<0, 3>(to, from);
        }},
        {"border-top-left-radius", [](S& to, const S& from) {
            copyFields<&S::borderTopLeftRadius, &S::borderTopLeftRadiusPercent>(to, from);
            copyVerticalRadii<0, 0>(to, from);
        }},
        {"border-top-right-radius", [](S& to, const S& from) {
            copyFields<&S::borderTopRightRadius, &S::borderTopRightRadiusPercent>(to, from);
            copyVerticalRadii<1, 1>(to, from);
        }},
        {"border-bottom-right-radius", [](S& to, const S& from) {
            copyFields<&S::borderBottomRightRadius, &S::borderBottomRightRadiusPercent>(to, from);
            copyVerticalRadii<2, 2>(to, from);
        }},
        {"border-bottom-left-radius", [](S& to, const S& from) {
            copyFields<&S::borderBottomLeftRadius, &S::borderBottomLeftRadiusPercent>(to, from);
            copyVerticalRadii<3, 3>(to, from);
        }},
        F("overflow", &S::overflowX, &S::overflowY), F("overflow-x", &S::overflowX), F("overflow-y", &S::overflowY),
        F("top", &S::top), F("right", &S::right), F("bottom", &S::bottom), F("left", &S::left),
        F("inset", &S::top, &S::right, &S::bottom, &S::left), F("z-index", &S::zIndex, &S::zIndexAuto),
        F("flex", &S::flexGrow, &S::flexShrink, &S::flexBasis),
        F("flex-flow", &S::flexDirection, &S::flexWrap, &S::wrapReverse), F("flex-direction", &S::flexDirection),
        F("flex-wrap", &S::flexWrap, &S::wrapReverse), F("flex-grow", &S::flexGrow), F("flex-shrink", &S::flexShrink),
        F("flex-basis", &S::flexBasis), F("order", &S::order),
        F("justify-content", &S::justifyContent, &S::justifyContentNormal), F("align-items", &S::alignItems),
        F("align-content", &S::alignContent), F("align-self", &S::alignSelf), F("justify-items", &S::justifyItems),
        F("justify-self", &S::justifySelf), F("place-items", &S::alignItems, &S::justifyItems, &S::placeItems),
        F("place-content", &S::alignContent, &S::justifyContent, &S::justifyContentNormal, &S::placeContent),
        F("place-self", &S::alignSelf, &S::justifySelf),
        F("grid-template-columns", &S::gridTemplateColumns), F("grid-template-rows", &S::gridTemplateRows),
        F("grid-template-areas", &S::gridTemplateAreas),
        F("grid-template", &S::gridTemplateColumns, &S::gridTemplateRows, &S::gridTemplateAreas),
        F("grid", &S::gridTemplateColumns, &S::gridTemplateRows, &S::gridTemplateAreas, &S::gridAutoColumns,
          &S::gridAutoRows, &S::gridAutoFlowColumn, &S::gridAutoFlowDense),
        F("grid-auto-columns", &S::gridAutoColumns), F("grid-auto-rows", &S::gridAutoRows),
        F("grid-auto-flow", &S::gridAutoFlowColumn, &S::gridAutoFlowDense),
        F("grid-column-start", &S::gridColumnStart), F("grid-column-end", &S::gridColumnEnd),
        F("grid-row-start", &S::gridRowStart), F("grid-row-end", &S::gridRowEnd),
        F("grid-column", &S::gridColumnStart, &S::gridColumnEnd), F("grid-row", &S::gridRowStart, &S::gridRowEnd),
        F("grid-area", &S::gridRowStart, &S::gridColumnStart, &S::gridRowEnd, &S::gridColumnEnd),
        F("gap", &S::gap, &S::rowGap, &S::columnGap), F("grid-gap", &S::gap, &S::rowGap, &S::columnGap),
        F("row-gap", &S::rowGap), F("column-gap", &S::columnGap),
        F("font", &S::fontFamily, &S::fontSize, &S::fontWeight, &S::fontStyle, &S::lineHeight, &S::lineHeightNormal,
          &S::lineHeightPx, &S::fontCaps, &S::fontAxes),
        {"font-stretch", copyFontAxis<&S::FontAxes::stretch>}, {"font-width", copyFontAxis<&S::FontAxes::stretch>},
        {"font-optical-sizing", copyFontAxis<&S::FontAxes::opticalSizing>},
        {"font-variation-settings", copyFontAxis<&S::FontAxes::settings>},
        F("font-variant", &S::fontCaps), F("font-variant-caps", &S::fontCaps),
        F("font-family", &S::fontFamily), F("font-size", &S::fontSize), F("font-weight", &S::fontWeight),
        F("font-style", &S::fontStyle), F("line-height", &S::lineHeight, &S::lineHeightNormal, &S::lineHeightPx),
        F("text-align", &S::textAlign, &S::legacyAlign), F("direction", &S::rtl),
        F("text-decoration", &S::textDecoration, &S::textDecorationStyle, &S::textDecorationCurrentColor,
          &S::textDecorationColor, &S::textDecorationThickness),
        F("text-decoration-line", &S::textDecoration), F("text-decoration-style", &S::textDecorationStyle),
        F("text-decoration-color", &S::textDecorationCurrentColor, &S::textDecorationColor),
        F("text-decoration-thickness", &S::textDecorationThickness),
        F("text-underline-offset", &S::textUnderlineOffset), F("text-shadow", &S::textShadow),
        F("unicode-bidi", &S::bidiIsolate),
        F("list-style", &S::listStyleType, &S::listStyleInside, &S::listStyleImage),
        F("list-style-type", &S::listStyleType), F("list-style-position", &S::listStyleInside),
        F("list-style-image", &S::listStyleImage),
        F("text-transform", &S::textTransform), F("-webkit-text-fill-color", &S::hasTextFillColor, &S::textFillColor),
        F("-webkit-text-stroke", &S::textStrokeWidth, &S::hasTextStrokeColor, &S::textStrokeColor),
        F("-webkit-text-stroke-width", &S::textStrokeWidth),
        F("-webkit-text-stroke-color", &S::hasTextStrokeColor, &S::textStrokeColor),
        F("letter-spacing", &S::letterSpacing), F("word-spacing", &S::wordSpacing), F("white-space", &S::whiteSpace),
        F("overflow-wrap", &S::overflowWrap), F("word-wrap", &S::overflowWrap), F("word-break", &S::wordBreak),
        F("text-indent", &S::textIndent), F("tab-size", &S::tabSize), F("-moz-tab-size", &S::tabSize),
        F("-webkit-line-clamp", &S::lineClamp), F("-webkit-box-orient", &S::webkitBoxVertical),
        F("vertical-align", &S::verticalAlign), F("border-spacing", &S::borderSpacingH, &S::borderSpacingV),
        F("border-collapse", &S::borderCollapse), F("caption-side", &S::captionAtBottom), F("table-layout", &S::tableLayoutFixed),
        F("background", &S::backgroundColor, &S::backgroundCurrentColor, &S::backgroundImage, &S::backgroundPosition, &S::backgroundSize,
          &S::backgroundRepeat, &S::backgroundClipText, &S::backgroundClip, &S::backgroundOrigin),
        F("background-color", &S::backgroundColor, &S::backgroundCurrentColor), F("background-image", &S::backgroundImage),
        F("background-position", &S::backgroundPosition), F("background-size", &S::backgroundSize),
        F("background-repeat", &S::backgroundRepeat), F("background-clip", &S::backgroundClipText, &S::backgroundClip),
        F("-webkit-background-clip", &S::backgroundClipText, &S::backgroundClip),
        F("background-origin", &S::backgroundOrigin),
        F("mask", &S::maskImage, &S::maskPosition, &S::maskSize, &S::maskRepeat), F("mask-image", &S::maskImage),
        F("-webkit-mask", &S::maskImage, &S::maskPosition, &S::maskSize, &S::maskRepeat),
        F("-webkit-mask-image", &S::maskImage), F("mask-position", &S::maskPosition), F("mask-size", &S::maskSize),
        F("mask-repeat", &S::maskRepeat),
        F("box-shadow", &S::boxShadow), F("transform", &S::transform), F("transform-origin", &S::transformOrigin),
        F("translate", &S::translate), F("rotate", &S::rotate), F("scale", &S::scale), F("filter", &S::filter),
        F("backdrop-filter", &S::backdropFilter), F("-webkit-backdrop-filter", &S::backdropFilter),
        F("transition", &S::transition, &S::transitionProperty, &S::transitionDuration, &S::transitionDelay,
          &S::transitionTimingFunction),
        F("transition-property", &S::transitionProperty), F("transition-duration", &S::transitionDuration),
        F("transition-delay", &S::transitionDelay), F("transition-timing-function", &S::transitionTimingFunction),
        F("animation", &S::animation, &S::animationName, &S::animationDuration, &S::animationDelay,
          &S::animationIterationCount, &S::animationDirection, &S::animationFillMode, &S::animationTimingFunction,
          &S::animationPlayState),
        F("animation-name", &S::animationName), F("animation-duration", &S::animationDuration),
        F("animation-delay", &S::animationDelay), F("animation-iteration-count", &S::animationIterationCount),
        F("animation-direction", &S::animationDirection), F("animation-fill-mode", &S::animationFillMode),
        F("animation-timing-function", &S::animationTimingFunction), F("animation-play-state", &S::animationPlayState),
        F("cursor", &S::cursor), F("pointer-events", &S::pointerEvents), F("fill", &S::fill),
        {"stroke", copySvgPaint<&S::SvgPaint::stroke>}, {"stroke-width", copySvgPaint<&S::SvgPaint::strokeWidth>},
        {"stroke-linecap", copySvgPaint<&S::SvgPaint::strokeLinecap>},
        {"stroke-linejoin", copySvgPaint<&S::SvgPaint::strokeLinejoin>},
        {"stroke-miterlimit", copySvgPaint<&S::SvgPaint::strokeMiterlimit>},
        {"stroke-dasharray", copySvgPaint<&S::SvgPaint::strokeDasharray>},
        {"stroke-dashoffset", copySvgPaint<&S::SvgPaint::strokeDashoffset>},
        {"fill-opacity", copySvgPaint<&S::SvgPaint::fillOpacity>},
        {"stroke-opacity", copySvgPaint<&S::SvgPaint::strokeOpacity>},
        {"fill-rule", copySvgPaint<&S::SvgPaint::fillRule>},
        {"text-anchor", copySvgPaint<&S::SvgPaint::textAnchor>},
        {"dominant-baseline", copySvgPaint<&S::SvgPaint::dominantBaseline>},
        {"perspective-origin", copyEffect<&S::Effects::perspectiveOrigin>},
        {"transform-style", copyEffect<&S::Effects::transformStyle>},
        {"backface-visibility", copyEffect<&S::Effects::backfaceVisibility>},
        {"transform-box", copyEffect<&S::Effects::transformBox>}, {"clip-path", copyEffect<&S::Effects::clipPath>},
        {"cx", copyEffect<&S::Effects::cx>}, {"cy", copyEffect<&S::Effects::cy>}, {"r", copyEffect<&S::Effects::r>},
        {"x", copyEffect<&S::Effects::x>}, {"y", copyEffect<&S::Effects::y>}, {"rx", copyEffect<&S::Effects::rx>},
        {"ry", copyEffect<&S::Effects::ry>}, {"d", copyEffect<&S::Effects::d>},
        F("-webkit-perspective", &S::perspective), {"-webkit-perspective-origin", copyEffect<&S::Effects::perspectiveOrigin>},
        {"-webkit-transform-style", copyEffect<&S::Effects::transformStyle>},
        {"-webkit-backface-visibility", copyEffect<&S::Effects::backfaceVisibility>},
        {"-webkit-clip-path", copyEffect<&S::Effects::clipPath>},
        F("text-overflow", &S::textOverflow),
        F("object-fit", &S::objectFit), F("object-position", &S::objectPosition), F("scrollbar-width", &S::scrollbarWidth), F("aspect-ratio", &S::aspectRatio),
        F("isolation", &S::isolation), F("mix-blend-mode", &S::mixBlendMode), F("contain", &S::contain),
        F("container", &S::containerType, &S::containerName), F("container-type", &S::containerType),
        F("container-name", &S::containerName),
        F("perspective", &S::perspective), F("will-change", &S::willChange), F("content", &S::content),
        F("user-select", &S::userSelect), F("-webkit-user-select", &S::userSelect), F("appearance", &S::appearance),
        F("-webkit-appearance", &S::appearance),
        F("outline", &S::outlineStyle, &S::outlineWidth, &S::outlineColor, &S::outlineCurrentColor), F("outline-style", &S::outlineStyle),
        F("outline-width", &S::outlineWidth), F("outline-color", &S::outlineColor, &S::outlineCurrentColor),
        F("outline-offset", &S::outlineOffset),
#undef F
    };
    return fields;
}

// The properties cascaded before the others (Pass::FontAndColor): what em
// and currentcolor in every other property mean. `all` resets them too.
static bool isFontOrColorProperty(const std::string& property) {
    return property == "font-size" || property == "font" || property == "color" || property == "line-height" ||
           property == "font-family" || property == "all";
}

// A colour as the text every colour parser here reads back
static std::string colorText(const CSSColor& c) {
    char buffer[64];
    std::snprintf(buffer, sizeof buffer, "rgba(%d, %d, %d, %.4f)", c.r, c.g, c.b, c.a / 255.0);
    return buffer;
}

// What a value means once the element's colour and colour scheme are known
// (CSS Color 4 §4.4 and CSS Color 5 §7): currentcolor used as an argument of
// a function ("color-mix(in oklab, currentcolor 50%, transparent)",
// "rgb(from currentcolor r g b / 20%)") is the colour itself, light-dark(a,
// b) is a in a light scheme and b in a dark one, and in a dark scheme the
// system colours Canvas and CanvasText are the dark ones. A currentcolor
// that stands alone is left to the property: it follows `color` later on.
// False when the value has none of these.
static bool resolveColorDependentValue(const std::string& value, const CSSColor& current, bool dark,
                                       std::string& out) {
    if (dark && value.size() <= 10) {
        const std::string keyword = lowerAscii(value);
        if (keyword == "canvas") { out = "rgb(18, 18, 18)"; return true; }
        if (keyword == "canvastext") { out = "rgb(255, 255, 255)"; return true; }
    }
    if (value.find('(') == std::string::npos) return false;
    auto identifier = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || static_cast<unsigned char>(c) >= 0x80;
    };
    auto wordAt = [&](const std::string& text, size_t at, const char* word, size_t length) {
        if (at + length > text.size()) return false;
        for (size_t k = 0; k < length; k++) {
            if (std::tolower(static_cast<unsigned char>(text[at + k])) != word[k]) return false;
        }
        return at == 0 || !identifier(text[at - 1]);
    };
    bool changed = false;
    std::string text = value;
    // light-dark(): the innermost first, so nested ones resolve too
    for (int guard = 0; guard < 32; guard++) {
        size_t at = std::string::npos;
        for (size_t i = 0; i + 11 <= text.size(); i++) {
            if (wordAt(text, i, "light-dark(", 11)) at = i;  // the last one has no other inside
        }
        if (at == std::string::npos) break;
        int depth = 0;
        size_t comma = std::string::npos, close = std::string::npos;
        for (size_t i = at + 11; i < text.size(); i++) {
            const char c = text[i];
            if (c == '(') depth++;
            else if (c == ')') {
                if (depth == 0) { close = i; break; }
                depth--;
            } else if (c == ',' && depth == 0 && comma == std::string::npos) {
                comma = i;
            }
        }
        if (comma == std::string::npos || close == std::string::npos) return false;  // not two colours: invalid
        const std::string chosen = dark ? text.substr(comma + 1, close - comma - 1) : text.substr(at + 11, comma - at - 11);
        text = text.substr(0, at) + chosen + text.substr(close + 1);
        changed = true;
    }
    // currentcolor inside a function's brackets
    std::string result;
    int depth = 0;
    char quote = 0;
    for (size_t i = 0; i < text.size(); i++) {
        const char c = text[i];
        if (quote) {
            if (c == '\\' && i + 1 < text.size()) result += text[i++];
            else if (c == quote) quote = 0;
            result += text[i];
            continue;
        }
        if (c == '"' || c == '\'') quote = c;
        else if (c == '(') depth++;
        else if (c == ')') depth--;
        else if (depth > 0 && (c == 'c' || c == 'C') && wordAt(text, i, "currentcolor", 12) &&
                 (i + 12 >= text.size() || !identifier(text[i + 12]))) {
            result += colorText(current);
            i += 11;
            changed = true;
            continue;
        }
        result += c;
    }
    if (!changed) return false;
    out = result;
    return true;
}

// white-space is the shorthand of white-space-collapse and text-wrap-mode
// (CSS Text 4 §3): the two halves of a white-space keyword, and back
static void whiteSpaceParts(const std::string& whiteSpace, std::string& collapse, bool& wrap) {
    const std::string v = lowerAscii(whiteSpace);
    wrap = !(v == "nowrap" || v == "pre");
    if (v == "pre" || v == "pre-wrap") collapse = "preserve";
    else if (v == "pre-line") collapse = "preserve-breaks";
    else if (v == "break-spaces") collapse = "break-spaces";
    else collapse = "collapse";
}
static std::string whiteSpaceOf(const std::string& collapse, bool wrap) {
    if (collapse == "preserve") return wrap ? "pre-wrap" : "pre";
    if (collapse == "preserve-breaks" || collapse == "preserve-spaces") return wrap ? "pre-line" : "nowrap";
    if (collapse == "break-spaces") return "break-spaces";
    return wrap ? "normal" : "nowrap";
}

// display's two- and three-keyword forms (CSS Display 3 §2: "inline flex",
// "block flow-root", "list-item block flow") as the one keyword that means
// the same; empty for one keyword or a combination that has none
static std::string singleDisplayKeyword(const std::string& value) {
    if (value.find_first_of(" \t\n\r\f") == std::string::npos) return {};
    std::istringstream in(lowerAscii(value));
    std::string word, outside, inside;
    bool listItem = false;
    while (in >> word) {
        if (word == "block" || word == "inline" || word == "run-in") {
            if (!outside.empty()) return {};
            outside = word;
        } else if (word == "flow" || word == "flow-root" || word == "table" || word == "flex" || word == "grid" ||
                   word == "ruby") {
            if (!inside.empty()) return {};
            inside = word;
        } else if (word == "list-item") {
            if (listItem) return {};
            listItem = true;
        } else {
            return {};
        }
    }
    if (listItem) return inside.empty() || inside == "flow" || inside == "flow-root" ? "list-item" : "";
    const bool inlineOutside = outside == "inline" || outside == "run-in";
    if (inside.empty() || inside == "flow") return inlineOutside ? "inline" : "block";
    if (inside == "flow-root") return inlineOutside ? "inline-block" : "flow-root";
    if (inside == "ruby") return "inline";
    // table, flex and grid are block-level unless said to be inline
    return inlineOutside ? "inline-" + inside : inside;
}

// all: unset: each property by itself, from the parent when it inherits
static void unsetAll(CSSComputedStyle& to, const CSSComputedStyle& parent, const CSSComputedStyle& initial) {
    const bool rtl = to.rtl, isolate = to.bidiIsolate;
    for (const auto& [name, copy] : propertyFields()) copy(to, isInheritedProperty(name) ? parent : initial);
    to.rtl = rtl;
    to.bidiIsolate = isolate;
}

// Sets a property's computed values to another style's
static void copyProperty(CSSComputedStyle& to, const CSSComputedStyle& from, const std::string& property) {
    // "all" is everything but direction, unicode-bidi and custom properties (§3.2)
    if (property == "all") {
        const bool rtl = to.rtl, isolate = to.bidiIsolate;
        for (const auto& [name, copy] : propertyFields()) copy(to, from);
        to.rtl = rtl;
        to.bidiIsolate = isolate;
        return;
    }
    static const std::unordered_map<std::string, std::vector<std::string>> kBorders = {
        {"border", {"border-width", "border-style", "border-color"}},
        {"border-top", {"border-top-width", "border-top-style", "border-top-color"}},
        {"border-right", {"border-right-width", "border-right-style", "border-right-color"}},
        {"border-bottom", {"border-bottom-width", "border-bottom-style", "border-bottom-color"}},
        {"border-left", {"border-left-width", "border-left-style", "border-left-color"}},
    };
    if (auto border = kBorders.find(property); border != kBorders.end()) {
        for (const std::string& part : border->second) copyProperty(to, from, part);
        return;
    }
    auto found = propertyFields().find(property);
    if (found == propertyFields().end()) return;
    found->second(to, from);
    if (property == "text-decoration" || property == "text-decoration-line") {
        // An undecorated parent leaves a link undecorated (preflight's
        // a { text-decoration: inherit }): not the empty "nothing declared"
        if (to.textDecoration.empty()) to.textDecoration = "none";
    }
}

bool isAppliedProperty(const std::string& property) {
    // The ones applyProperty() reads (keep in step with it)
    static const std::unordered_set<std::string> applied = {
        "align-content", "align-items", "align-self", "all", "animation", "animation-delay",
        "animation-direction", "animation-duration", "animation-fill-mode", "animation-iteration-count",
        "animation-name", "animation-play-state", "animation-timing-function", "appearance", "aspect-ratio",
        "backdrop-filter", "background", "background-clip", "background-color", "background-image",
        "background-origin", "background-position", "background-repeat", "background-size", "border", "border-bottom",
        "border-end-end-radius", "border-end-start-radius", "border-start-end-radius", "border-start-start-radius",
        "border-bottom-color", "border-bottom-left-radius", "border-bottom-right-radius", "border-bottom-style",
        "border-bottom-width", "border-collapse", "border-color", "border-left", "border-left-color",
        "border-left-style", "border-left-width", "border-radius", "border-right", "border-right-color",
        "border-right-style", "border-right-width", "border-spacing", "border-style", "border-top",
        "border-top-color", "border-top-left-radius", "border-top-right-radius", "border-top-style",
        "border-top-width", "border-width", "bottom", "box-shadow", "box-sizing", "clear", "clip", "color",
        "column-gap", "contain", "container", "container-name", "container-type", "content", "cursor",
        "direction", "display", "filter", "flex", "flex-basis", "flex-direction", "flex-flow", "flex-grow",
        "flex-shrink", "flex-wrap", "float", "font-family", "font-size", "font-style", "font-weight", "gap",
        "grid", "grid-area", "grid-auto-columns", "grid-auto-flow", "grid-auto-rows", "grid-column",
        "grid-column-end", "grid-column-gap", "grid-column-start", "grid-gap", "grid-row", "grid-row-end",
        "grid-row-gap", "grid-row-start", "grid-template", "grid-template-areas", "grid-template-columns",
        "grid-template-rows", "height", "inset", "inset-block", "inset-block-end", "inset-block-start",
        "inset-inline", "inset-inline-end", "inset-inline-start", "isolation", "justify-content",
        "justify-items", "justify-self", "left", "letter-spacing", "line-height", "margin", "margin-bottom",
        "margin-left", "margin-right", "margin-top", "mask", "mask-image", "mask-position", "mask-repeat",
        "mask-size", "max-height", "max-width", "min-height", "min-width", "mix-blend-mode", "object-fit",
        "object-position", "opacity", "order", "outline", "outline-color", "outline-offset", "outline-style",
        "outline-width", "overflow", "overflow-x", "overflow-y", "padding", "padding-bottom", "padding-left",
        "padding-right", "padding-top", "perspective", "place-content", "place-items", "place-self",
        "pointer-events", "position", "right", "rotate", "row-gap", "scale", "scrollbar-width", "table-layout", "text-align",
        "text-decoration", "text-decoration-line", "text-overflow", "text-transform", "text-wrap", "text-wrap-mode",
        "top", "transform",
        "transform-origin", "transition", "transition-delay", "transition-duration", "transition-property",
        "transition-timing-function", "translate", "user-select", "vertical-align", "visibility",
        "-webkit-appearance", "-webkit-backdrop-filter", "-webkit-background-clip", "-webkit-mask",
        "-webkit-mask-image", "-webkit-mask-position", "-webkit-mask-repeat", "-webkit-mask-size",
        "-webkit-text-fill-color", "-webkit-text-stroke", "-webkit-text-stroke-color",
        "-webkit-text-stroke-width", "-webkit-user-select", "white-space", "white-space-collapse", "width", "will-change",
        "word-spacing", "z-index",
    };
    return applied.count(property) > 0 || propertyFields().count(property) > 0 ||
           kLogicalShorthands.count(property) > 0 || kLogicalLonghands.count(property) > 0;
}

// ============================================================================
// StyleResolver Implementation
// ============================================================================

StyleResolver::StyleResolver() {
    // UA stylesheet now loaded externally via CSSEngine::addStyleSheet()
    // with StyleOrigin::UserAgent — no duplicate needed here
}

StyleResolver::~StyleResolver() = default;

void StyleResolver::addStyleSheet(std::shared_ptr<CSSStyleSheet> sheet, StyleOrigin origin) {
    if (sheet) {
        // A later @property for the same name replaces an earlier one
        for (const auto& [name, reg] : sheet->propertyRegistrations()) registered_[name] = reg;
    }
    stylesheets_.push_back({std::move(sheet), origin});
    cascade_.invalidateIndex();
    clearShared();  // keyed by the rules of the sheets so far
}

void StyleResolver::setStyleSheets(std::vector<StyleSheetEntry> sheets) {
    registered_.clear();
    for (const auto& entry : sheets) {
        if (!entry.sheet) continue;
        for (const auto& [name, reg] : entry.sheet->propertyRegistrations()) registered_[name] = reg;
    }
    // The page's list is set again on every sync, mostly the same one
    const bool same = std::equal(sheets.begin(), sheets.end(), stylesheets_.begin(), stylesheets_.end(),
                                 [](const StyleSheetEntry& a, const StyleSheetEntry& b) {
                                     return a.sheet == b.sheet && a.origin == b.origin;
                                 });
    stylesheets_ = std::move(sheets);
    cascade_.invalidateIndex();
    if (!same) clearShared();  // keyed by the rules of the sheets so far
}

namespace {
// Set by the browser when CSSAnimationController runs CSS animations and
// transitions over time; without it they jump to their end state
bool s_cssAnimationsDriven = false;
}  // namespace

void setCssAnimationsDriven(bool driven) { s_cssAnimationsDriven = driven; }
bool cssAnimationsDriven() { return s_cssAnimationsDriven; }

CSSComputedStyle StyleResolver::computeBaseStyle(DOMElement* element, const CSSComputedStyle* parentStyle) {
    skipCssAnimations_ = true;
    CSSComputedStyle style = computeStyle(element, parentStyle);
    skipCssAnimations_ = false;
    return style;
}

/**
 * @brief Blockification (CSS Display 3 §2.7, CSS 2.1 §9.7): an absolutely
 * positioned or floated box, and a flex or grid item, has a block-level
 * display: inline and inline-block become block, inline-flex flex,
 * inline-grid grid, inline-table table, and the internal table displays
 * block. none and contents are left alone.
 */
static void blockifyDisplay(CSSComputedStyle& style, const CSSComputedStyle* parentStyle) {
    bool outOfFlow = style.position == PositionValue::Absolute || style.position == PositionValue::Fixed;
    bool floated = style.cssFloat != 0 && !outOfFlow;
    bool item = false;
    if (parentStyle && !outOfFlow) {
        DisplayValue p = parentStyle->display;
        item = p == DisplayValue::Flex || p == DisplayValue::InlineFlex ||
               p == DisplayValue::Grid || p == DisplayValue::InlineGrid;
    }
    if (!outOfFlow && !floated && !item) return;
    switch (style.display) {
        case DisplayValue::Inline:
        case DisplayValue::InlineBlock:
        case DisplayValue::TableRow:
        case DisplayValue::TableCell:
        case DisplayValue::TableRowGroup:
        case DisplayValue::TableHeaderGroup:
        case DisplayValue::TableFooterGroup:
        case DisplayValue::TableColumn:
        case DisplayValue::TableColumnGroup:
        case DisplayValue::TableCaption:
            style.display = DisplayValue::Block;
            break;
        case DisplayValue::InlineFlex: style.display = DisplayValue::Flex; break;
        case DisplayValue::InlineGrid: style.display = DisplayValue::Grid; break;
        case DisplayValue::InlineTable: style.display = DisplayValue::Table; break;
        default: break;
    }
}

CSSComputedStyle StyleResolver::computeStyle(DOMElement* element, const CSSComputedStyle* parentStyle) {
    if (!element) return CSSComputedStyle();
    auto matchedRules = collectRules(element, "");
    cascade_.sortByCascade(matchedRules);
    return computeStyleWith(element, parentStyle, std::move(matchedRules));
}

CSSComputedStyle StyleResolver::computeStyleWith(DOMElement* element, const CSSComputedStyle* parentStyle,
                                                 std::vector<MatchedRule> matchedRules) {
    CSSComputedStyle computed;

    // The root element: its rem lengths use the initial font size, and its
    // font size is what every other element's rem means (CSS Values 4 §6.1.1).
    // Styles are computed parent first, so the root is always done before
    // the elements under it.
    DOMDocument* document = element->ownerDocument();
    const bool isRoot = document && document->documentElement() == element;
    if (isRoot) rootFontSize_ = 16.0f, rootLineHeight_ = 0;
    setContainerSizes(element);
    
    // Step 1: Start with inherited values from parent
    if (parentStyle) {
        computed = CSSComputedStyle::inherit(*parentStyle);
    }
    
    // Steps 2 and 3 (the matching rules with their sheets' origins, sorted
    // by cascade order) are the caller's: `matchedRules`

    // The element's presentational hints (bgcolor, width, align...) and its
    // inline style, parsed once for both cascade passes
    std::unique_ptr<CSSStyleDeclaration> hintDecl;
    std::string hints = presentationalHintStyle(element);
    if (!hints.empty()) {
        CSSParser hintParser;
        hintDecl = hintParser.parseInlineStyle(hints);
    }
    std::unique_ptr<CSSStyleDeclaration> inlineDecl;
    std::string inlineStyle = element->getAttribute("style");
    if (!inlineStyle.empty()) {
        CSSParser parser;
        parser.setQuirks(document && document->quirksMode());
        inlineDecl = parser.parseInlineStyle(inlineStyle);
    }
    // The animations origin (CSS Cascade 5 §6.2): above every normal
    // declaration, below every !important one. CSS animations' keyframes
    // first, then script animations (Web Animations' effects, written by
    // element.animate()), which come later in the composite order.
    std::vector<const CSSStyleDeclaration*> cssAnimationDecls;
    std::unique_ptr<CSSStyleDeclaration> cssAnimationDecl;
    if (s_cssAnimationsDriven && !skipCssAnimations_ && !element->cssAnimationStyle().empty()) {
        // What the running CSS animations and transitions apply now
        CSSParser parser;
        cssAnimationDecl = parser.parseInlineStyle(element->cssAnimationStyle());
        if (cssAnimationDecl) cssAnimationDecls.push_back(cssAnimationDecl.get());
    }
    std::unique_ptr<CSSStyleDeclaration> scriptAnimationDecl;
    if (!element->animationStyle().empty()) {
        CSSParser parser;
        scriptAnimationDecl = parser.parseInlineStyle(element->animationStyle());
    }

    auto runCascade = [&]() {
        // Step 4: Apply the normal declarations of the matched rules in order
        // (lowest priority first). The presentational hints go after the
        // user-agent and user rules and before the first author rule.
        bool hintsApplied = false;
        auto applyHints = [&]() {
            hintsApplied = true;
            if (hintDecl) applyDeclarations(computed, hintDecl.get(), parentStyle);
        };
        for (const auto& match : matchedRules) {
            if (!hintsApplied && match.origin != StyleOrigin::UserAgent && match.origin != StyleOrigin::User) {
                applyHints();
            }
            if (match.rule && match.rule->style()) {
                applyDeclarations(computed, match.rule->style(), parentStyle, Importance::Normal);
            }
        }
        if (!hintsApplied) applyHints();

        // Step 5: Apply inline styles (above every normal rule)
        if (inlineDecl) applyDeclarations(computed, inlineDecl.get(), parentStyle, Importance::Normal);
        for (const CSSStyleDeclaration* frame : cssAnimationDecls)
            applyDeclarations(computed, frame, parentStyle, Importance::Normal);
        if (scriptAnimationDecl) applyDeclarations(computed, scriptAnimationDecl.get(), parentStyle, Importance::Normal);

        // Step 6: !important declarations, in reverse origin order: author rules,
        // the inline style, user rules, user-agent rules (CSS Cascade 4, 6.4)
        auto applyImportant = [&](StyleOrigin origin) {
            for (const MatchedRule* match : CSSCascade::importantOrder(matchedRules, origin))
                applyDeclarations(computed, match->rule->style(), parentStyle, Importance::Important);
        };
        applyImportant(StyleOrigin::Author);
        if (inlineDecl && inlineDecl->hasImportant()) {
            applyDeclarations(computed, inlineDecl.get(), parentStyle, Importance::Important);
        }
        applyImportant(StyleOrigin::User);
        applyImportant(StyleOrigin::UserAgent);
    };

    // Custom properties first: the cascade picks each one's winning value,
    // then they are resolved against each other and the inherited ones
    auto runPasses = [&]() {
        startAtMediumBorders(computed);
        CustomPropertyMap declared;
        pass_ = Pass::CustomOnly;
        declaredCustom_ = &declared;
        runCascade();
        declaredCustom_ = nullptr;
        computed.customProperties = customPropertiesFor(computed.customProperties, std::move(declared));
        // Then the font size and the colour: em and currentcolor in every
        // other property are these, wherever they are declared
        const EarlyValues savedEarly = early_;
        early_ = EarlyValues();
        pass_ = Pass::FontAndColor;
        runCascade();
        noteEarlyValues(computed);
        // Then every other property, with var() substituted from them
        pass_ = Pass::SkipCustom;
        runCascade();
        pass_ = Pass::All;
        early_ = savedEarly;
    };
    runPasses();
    // The animation-* properties are known only now: an element with
    // finished, filling CSS animations is cascaded again with their end
    // keyframes in the animations origin
    if (!s_cssAnimationsDriven) cssAnimationDecls = animationEndStates(computed);
    if (!s_cssAnimationsDriven && !cssAnimationDecls.empty()) {
        computed = parentStyle ? CSSComputedStyle::inherit(*parentStyle) : CSSComputedStyle();
        runPasses();
    }

    // A legacy vertical box with -webkit-line-clamp is a block container cut
    // after that many lines (CSS Overflow 4 §5.2); any other -webkit-box is a
    // flex container (Compatibility §4.2)
    if (computed.webkitBox && computed.webkitBoxVertical && computed.lineClamp > 0) {
        computed.display = computed.display == DisplayValue::InlineFlex ? DisplayValue::InlineBlock : DisplayValue::Block;
        computed.flowRoot = true;
    } else {
        computed.lineClamp = 0;
        if (computed.webkitBox && computed.webkitBoxVertical) computed.flexDirection = FlexDirection::Column;
    }
    blockifyDisplay(computed, parentStyle);

    // overflow-x and overflow-y compute together (CSS Overflow 3 §3.1): when
    // one of them scrolls or hides, visible in the other computes to auto
    // and clip to hidden
    {
        auto scrolls = [](OverflowValue v) { return v != OverflowValue::Visible && v != OverflowValue::Clip; };
        auto adjust = [](OverflowValue& v) {
            v = v == OverflowValue::Visible ? OverflowValue::Auto : OverflowValue::Hidden;
        };
        if (scrolls(computed.overflowX) && !scrolls(computed.overflowY)) adjust(computed.overflowY);
        else if (scrolls(computed.overflowY) && !scrolls(computed.overflowX)) adjust(computed.overflowX);
    }

    // <center> and align="center" stop at tables: a table doesn't pass the
    // legacy -webkit-* alignment on to its cells (cells use their own align)
    if ((computed.display == DisplayValue::Table || computed.display == DisplayValue::InlineTable) &&
        computed.legacyAlign != 0) {
        computed.textAlign = TextAlign::Start;
        computed.legacyAlign = 0;
    }

    // Font-relative margins and paddings resolve against the element's own
    // font size; layout only resolves percentages and viewport units
    auto resolveFontRelative = [&](CSSLength& len) {
        if (len.unit == CSSLength::Unit::Em || len.unit == CSSLength::Unit::Rem ||
            len.unit == CSSLength::Unit::Pt || len.unit == CSSLength::Unit::Ex ||
            len.unit == CSSLength::Unit::Ch) {
            len = CSSLength::px(len.toPx(computed.fontSize, rootFontSize_, 0, 0, 0));
        }
    };
    for (CSSLength* len : {&computed.marginTop, &computed.marginRight, &computed.marginBottom,
                           &computed.marginLeft, &computed.paddingTop, &computed.paddingRight,
                           &computed.paddingBottom, &computed.paddingLeft}) {
        resolveFontRelative(*len);
    }
    // ex and ch of the sizes too (layout knows em and rem)
    for (CSSLength* len : {&computed.width, &computed.height, &computed.minWidth, &computed.minHeight,
                           &computed.maxWidth, &computed.maxHeight, &computed.flexBasis, &computed.rowGap,
                           &computed.columnGap, &computed.top, &computed.right, &computed.bottom, &computed.left}) {
        if (len->unit == CSSLength::Unit::Ex || len->unit == CSSLength::Unit::Ch) resolveFontRelative(*len);
    }
    zeroUnstyledBorders(computed);
    resolveCurrentColorBorders(computed);
    if (isRoot) {
        rootFontSize_ = computed.fontSize > 0 ? computed.fontSize : 16.0f;
        rootLineHeight_ = computed.usedLineHeight();
    }
    
    return computed;
}

// ============================================================================
// Style sharing
// ============================================================================

bool StyleResolver::SharedStyleEntry::sameKey(const SharedStyleEntry& o) const {
    if (kind != o.kind || inherited != o.inherited || rootFontSize != o.rootFontSize ||
        viewportWidth != o.viewportWidth || viewportHeight != o.viewportHeight ||
        containerWidth != o.containerWidth || containerHeight != o.containerHeight || rules.size() != o.rules.size()) {
        return false;
    }
    for (size_t i = 0; i < rules.size(); i++) {
        const MatchedRule& a = rules[i];
        const MatchedRule& b = o.rules[i];
        if (a.rule != b.rule || a.origin != b.origin || a.order != b.order || a.layer != b.layer ||
            !(a.specificity == b.specificity)) {
            return false;
        }
    }
    return true;
}

size_t StyleResolver::SharedStyleEntry::hash() const {
    size_t h = std::hash<const void*>()(inherited.get()) ^ (kind * 0x9e3779b97f4a7c15ull);
    auto mix = [&h](size_t v) { h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); };
    mix(std::hash<float>()(rootFontSize));
    mix(static_cast<size_t>(viewportWidth) * 65537u + static_cast<size_t>(viewportHeight));
    for (const MatchedRule& m : rules) {
        mix(std::hash<const void*>()(m.rule));
        mix(m.order * 31 + m.layer);
    }
    return h;
}

StyleResolver::SharedStyleEntry StyleResolver::sharedStyleKey(unsigned kind, SharedStyle inherited,
                                                              std::vector<MatchedRule> rules) const {
    SharedStyleEntry key;
    key.kind = kind;
    key.inherited = std::move(inherited);
    key.rules = std::move(rules);
    key.rootFontSize = rootFontSize_;
    key.viewportWidth = static_cast<int>(mediaEnvironment().width);
    key.viewportHeight = static_cast<int>(mediaEnvironment().height);
    if (containerUnitsUsed()) {
        key.containerWidth = lengthContext_.containerWidth;
        key.containerHeight = lengthContext_.containerHeight;
    }
    return key;
}

void StyleResolver::setContainerSizes(const DOMElement* element) {
    if (containerUnitsUsed()) containerSizeFor(element, lengthContext_.containerWidth, lengthContext_.containerHeight);
}

StyleResolver::SharedStyle StyleResolver::findSharedStyle(const SharedStyleEntry& key, size_t hash) const {
    auto range = sharedStyles_.equal_range(hash);
    for (auto it = range.first; it != range.second; ++it) {
        if (!it->second.sameKey(key)) continue;
        if (SharedStyle style = it->second.style.lock()) return style;
    }
    return nullptr;
}

void StyleResolver::addSharedStyle(SharedStyleEntry key, size_t hash, const SharedStyle& style) {
    // Entries whose style no element holds any more go now and then (each
    // still holds the style it inherited from)
    if (sharedStyles_.size() >= sharedStylesSweepAt_) {
        for (auto it = sharedStyles_.begin(); it != sharedStyles_.end();) {
            it = it->second.style.expired() ? sharedStyles_.erase(it) : std::next(it);
        }
        sharedStylesSweepAt_ = std::max<size_t>(1024, sharedStyles_.size() * 2);
    }
    auto range = sharedStyles_.equal_range(hash);
    for (auto it = range.first; it != range.second; ++it) {
        if (it->second.sameKey(key)) {
            it->second.style = style;
            return;
        }
    }
    key.style = style;
    sharedStyles_.emplace(hash, std::move(key));
}

std::shared_ptr<const CustomPropertyMap> StyleResolver::customPropertiesFor(
    const std::shared_ptr<const CustomPropertyMap>& inherited, CustomPropertyMap declared) {
    if (declared.empty()) return resolveCustomProperties(inherited, declared, &registered_);
    size_t hash = std::hash<const void*>()(inherited.get());
    for (const auto& [name, value] : declared) {
        hash = hash * 31 + std::hash<std::string>()(name);
        hash = hash * 31 + std::hash<std::string>()(value);
    }
    auto range = sharedCustomMaps_.equal_range(hash);
    for (auto it = range.first; it != range.second; ++it) {
        if (it->second.inherited != inherited || it->second.declared != declared) continue;
        if (auto result = it->second.result.lock()) return result;
        sharedCustomMaps_.erase(it);
        break;
    }
    auto result = resolveCustomProperties(inherited, declared, &registered_);
    // Nothing changed: the inherited map itself, found again as quickly
    if (!result || result == inherited) return result;
    if (sharedCustomMaps_.size() >= sharedCustomMapsSweepAt_) {
        for (auto it = sharedCustomMaps_.begin(); it != sharedCustomMaps_.end();) {
            it = it->second.result.expired() ? sharedCustomMaps_.erase(it) : std::next(it);
        }
        sharedCustomMapsSweepAt_ = std::max<size_t>(256, sharedCustomMaps_.size() * 2);
    }
    sharedCustomMaps_.emplace(hash, SharedCustomMap{inherited, std::move(declared), result});
    return result;
}

void StyleResolver::clearShared() {
    sharedStyles_.clear();
    sharedCustomMaps_.clear();
}

size_t StyleResolver::distinctStyleCount() const {
    std::unordered_set<const CSSComputedStyle*> distinct;
    for (const auto& [element, style] : styleCache_) distinct.insert(style.get());
    return distinct.size();
}

const CSSComputedStyle* StyleResolver::getComputedStyle(DOMElement* element) {
    if (!element) return nullptr;
    return styleOf(element).get();
}

const StyleResolver::SharedStyle& StyleResolver::styleOf(DOMElement* element) {
    // Check cache
    auto it = styleCache_.find(element);
    if (it != styleCache_.end()) {
        return it->second;
    }
    
    // Compute parent style first (for inheritance)
    SharedStyle parentStyle;
    // The flat tree parent: a slotted child inherits from its slot, a
    // shadow root's children from the host
    if (DOMElement* parent = flatTreeParentElement(element)) {
        parentStyle = styleOf(parent);
    }
    
    stats_.stylesComputed++;
    auto matchedRules = collectRules(element, "");
    cascade_.sortByCascade(matchedRules);

    // Nothing of the element's own goes into the style: it can be another
    // element's, and other elements can take it
    DOMDocument* document = element->ownerDocument();
    const bool shareable = parentStyle && !(document && document->documentElement() == element) &&
                           !element->hasAttribute("style") && element->cssAnimationStyle().empty() &&
                           element->animationStyle().empty() && presentationalHintStyle(element).empty();
    if (!shareable) {
        auto style = std::make_shared<const CSSComputedStyle>(
            computeStyleWith(element, parentStyle.get(), std::move(matchedRules)));
        return styleCache_[element] = std::move(style);
    }
    setContainerSizes(element);
    SharedStyleEntry key = sharedStyleKey(0, parentStyle, std::move(matchedRules));
    const size_t hash = key.hash();
    if (SharedStyle shared = findSharedStyle(key, hash)) {
        stats_.stylesShared++;
        return styleCache_[element] = std::move(shared);
    }
    auto style = std::make_shared<const CSSComputedStyle>(computeStyleWith(element, parentStyle.get(), key.rules));
    addSharedStyle(std::move(key), hash, style);
    return styleCache_[element] = std::move(style);
}

const CSSComputedStyle* StyleResolver::getPseudoElementStyle(DOMElement* element, const std::string& pseudo) {
    static const char* const kPseudoElements[] = {
        "before", "after", "marker", "first-line", "first-letter", "placeholder", "selection", "-webkit-scrollbar",
    };
    if (!element) return nullptr;
    unsigned which = 0;
    while (which < std::size(kPseudoElements) && pseudo != kPseudoElements[which]) which++;
    if (which == std::size(kPseudoElements)) return nullptr;

    if (auto cached = pseudoStyleCache_.find(element); cached != pseudoStyleCache_.end()) {
        for (const auto& [index, style] : cached->second) {
            if (index == which) return style.get();
        }
    }
    auto cache = [&](SharedStyle style) {
        auto& styles = pseudoStyleCache_[element];
        styles.reserve(styles.size() + 1);  // one or two per element: no slack
        styles.emplace_back(static_cast<uint8_t>(which), std::move(style));
        return styles.back().second.get();
    };

    // A pseudo-element inherits from its element (CSS Pseudo 4, 4.1); its
    // own initial display is inline
    const SharedStyle elementShared = styleOf(element);
    const CSSComputedStyle* elementStyle = elementShared.get();
    auto start = [&]() {
        CSSComputedStyle computed = elementStyle ? CSSComputedStyle::inherit(*elementStyle) : CSSComputedStyle();
        computed.display = DisplayValue::Inline;
        return computed;
    };

    auto matched = collectRules(element, pseudo);

    // ::before and ::after generate no box without a `content` declaration;
    // Tailwind's `*, ::before, ::after { --tw-…: … }` matches them on every
    // element, and cascading those for nothing dominated Vercel's layout
    bool generated = pseudo == "before" || pseudo == "after";
    if (generated) {
        bool declaresContent = false;
        for (const auto& match : matched) {
            if (match.rule && match.rule->style() &&
                !match.rule->style()->getPropertyValue("content").empty()) {
                declaresContent = true;
                break;
            }
        }
        if (!declaresContent) {
            // The same style for ::before and ::after, and for every
            // element with this element's style: one object for all
            SharedStyleEntry key = sharedStyleKey(1, elementShared, {});
            const size_t hash = key.hash();
            SharedStyle style = findSharedStyle(key, hash);
            if (!style) {
                CSSComputedStyle computed = start();
                computed.content = "none";
                style = std::make_shared<const CSSComputedStyle>(std::move(computed));
                addSharedStyle(std::move(key), hash, style);
            }
            return cache(std::move(style));
        }
    }
    cascade_.sortByCascade(matched);

    setContainerSizes(element);
    // Only the element's style and the matched rules go into a
    // pseudo-element's style, so elements with both the same share it
    SharedStyleEntry key = sharedStyleKey(2 + which, elementShared, matched);
    const size_t hash = key.hash();
    if (SharedStyle shared = findSharedStyle(key, hash)) return cache(std::move(shared));
    CSSComputedStyle computed = start();

    // Normal declarations, then !important ones in reverse origin order (no
    // style attribute or presentational hints reach a pseudo-element).
    // Custom properties first, resolved together once (each one copied the
    // whole inherited set when resolved as it came)
    auto runCascade = [&]() {
        for (const auto& match : matched) {
            if (match.rule && match.rule->style()) {
                applyDeclarations(computed, match.rule->style(), elementStyle, Importance::Normal);
            }
        }
        for (StyleOrigin origin : {StyleOrigin::Author, StyleOrigin::User, StyleOrigin::UserAgent}) {
            for (const MatchedRule* match : CSSCascade::importantOrder(matched, origin))
                applyDeclarations(computed, match->rule->style(), elementStyle, Importance::Important);
        }
    };
    {
        startAtMediumBorders(computed);
        CustomPropertyMap declared;
        auto savedPass = pass_;
        auto* savedDeclared = declaredCustom_;
        pass_ = Pass::CustomOnly;
        declaredCustom_ = &declared;
        runCascade();
        declaredCustom_ = savedDeclared;
        computed.customProperties = customPropertiesFor(computed.customProperties, std::move(declared));
        const EarlyValues savedEarly = early_;
        early_ = EarlyValues();
        pass_ = Pass::FontAndColor;
        runCascade();
        noteEarlyValues(computed);
        pass_ = Pass::SkipCustom;
        runCascade();
        pass_ = savedPass;
        early_ = savedEarly;
    }

    for (CSSLength* len : {&computed.marginTop, &computed.marginRight, &computed.marginBottom,
                           &computed.marginLeft, &computed.paddingTop, &computed.paddingRight,
                           &computed.paddingBottom, &computed.paddingLeft}) {
        if (len->unit == CSSLength::Unit::Em || len->unit == CSSLength::Unit::Rem ||
            len->unit == CSSLength::Unit::Pt || len->unit == CSSLength::Unit::Ex ||
            len->unit == CSSLength::Unit::Ch) {
            *len = CSSLength::px(len->toPx(computed.fontSize, rootFontSize_, 0, 0, 0));
        }
    }

    zeroUnstyledBorders(computed);
    resolveCurrentColorBorders(computed);

    // `content: normal` computes to none on ::before/::after (CSS Content 3, 2)
    if ((pseudo == "before" || pseudo == "after") && (computed.content.empty() || computed.content == "normal")) {
        computed.content = "none";
    }

    auto style = std::make_shared<const CSSComputedStyle>(std::move(computed));
    addSharedStyle(std::move(key), hash, style);
    return cache(std::move(style));
}

HiddenScrollbars StyleResolver::hiddenScrollbars(DOMElement* element) {
    const CSSComputedStyle* style = element ? getComputedStyle(element) : nullptr;
    if (!style) return {};
    if (style->scrollbarWidth != "auto") {
        const bool none = style->scrollbarWidth == "none";
        return {none, none};
    }
    const CSSComputedStyle* bar = getPseudoElementStyle(element, "-webkit-scrollbar");
    if (!bar) return {};
    const bool none = bar->display == DisplayValue::None;
    auto zero = [](const CSSLength& size) { return size.unit == CSSLength::Unit::Px && size.value <= 0; };
    return {none || zero(bar->height), none || zero(bar->width)};
}

std::vector<MatchedRule> StyleResolver::matchedRules(DOMElement* element) {
    auto rules = collectRules(element, "");
    cascade_.sortByCascade(rules);
    return rules;
}

std::vector<MatchedRule> StyleResolver::collectRules(DOMElement* element, const std::string& pseudo) {
    std::vector<std::pair<CSSStyleSheet*, StyleOrigin>> sheetPairs;
    for (const auto& entry : stylesheets_) {
        sheetPairs.push_back({entry.sheet.get(), entry.origin});
    }
    cascade_.setMatchPseudoElement(pseudo);
    auto matched = cascade_.collectMatchingRulesWithOrigins(element, sheetPairs);
    cascade_.setMatchPseudoElement("");

    // Shadow trees (CSS Scoping §3): the document's author rules stop at a
    // shadow tree, whose own sheets apply inside it and to its host (:host)
    DOMShadowRoot* tree = asShadowRoot(treeRoot(element));
    if (tree) {
        matched.erase(std::remove_if(matched.begin(), matched.end(),
                                     [](const MatchedRule& m) { return m.origin == StyleOrigin::Author; }),
                      matched.end());
    }
    // ::slotted(x) of the slot's tree and ::part(x) of the host's: `subject`
    // is the slot or the host, and `priority` puts the rules before or after
    // the ones of the element's own tree (the outer context wins, §3.3)
    auto collectPseudo = [&](CSSCascade& cascade, const std::vector<std::pair<CSSStyleSheet*, StyleOrigin>>& sheets,
                             const DOMShadowRoot* scope, const char* kind, DOMElement* subject, int priority) {
        cascade.setShadowScope(scope);
        cascade.setMatchPseudoElement(pseudo.empty() ? std::string(kind) : std::string(kind) + "::" + pseudo);
        cascade.setPseudoTarget(element);
        auto rules = cascade.collectMatchingRulesWithOrigins(subject, sheets);
        cascade.setPseudoTarget(nullptr);
        cascade.setMatchPseudoElement("");
        cascade.setShadowScope(nullptr);
        for (auto& rule : rules) {
            if (rule.origin != StyleOrigin::Author) continue;
            rule.specificity.a += priority;
            rule.layer = priority < 0 ? 0 : MatchedRule::kUnlayered;
            matched.push_back(rule);
        }
    };
    if (tree && tree->host() && element->hasAttribute("part")) {
        DOMElement* host = tree->host();
        if (DOMShadowRoot* outer = asShadowRoot(treeRoot(host))) {
            if (auto found = shadowScopes_.find(outer); found != shadowScopes_.end())
                collectPseudo(found->second->cascade, found->second->pairs, outer, "part", host, 1000);
        } else {
            collectPseudo(cascade_, sheetPairs, nullptr, "part", host, 1000);
        }
    }
    if (shadowScopes_.empty()) return matched;
    for (DOMElement* slot = assignedSlot(element); slot; slot = assignedSlot(slot)) {
        DOMShadowRoot* scope = asShadowRoot(treeRoot(slot));
        if (auto found = shadowScopes_.find(scope); found != shadowScopes_.end())
            collectPseudo(found->second->cascade, found->second->pairs, scope, "slotted", slot, -1000);
    }
    auto collectScoped = [&](const DOMShadowRoot* scope, bool forHost) {
        auto found = shadowScopes_.find(scope);
        if (found == shadowScopes_.end()) return;
        ScopedCascade& scoped = *found->second;
        scoped.cascade.setShadowScope(scope);
        scoped.cascade.setMatchPseudoElement(pseudo);
        auto rules = scoped.cascade.collectMatchingRulesWithOrigins(element, scoped.pairs);
        scoped.cascade.setMatchPseudoElement("");
        scoped.cascade.setShadowScope(nullptr);
        for (auto& rule : rules) {
            // :host rules lose to the document's rules for the host
            // (outer tree context first), whatever their specificity
            // (the lowest layer rank too: layers are compared first)
            if (forHost) {
                rule.specificity.a -= 1000;
                rule.layer = 0;
            }
            matched.push_back(rule);
        }
    };
    if (tree) collectScoped(tree, false);
    if (DOMShadowRoot* hosted = element->shadowRoot()) collectScoped(hosted, true);
    return matched;
}

void StyleResolver::setShadowStyleSheets(
        std::vector<std::pair<const DOMShadowRoot*, std::vector<std::shared_ptr<CSSStyleSheet>>>> scopes) {
    // Trees with the same sheets share one cascade (and its selector index)
    std::unordered_map<const DOMShadowRoot*, std::shared_ptr<ScopedCascade>> next;
    std::vector<std::shared_ptr<ScopedCascade>> pool;
    for (const auto& [root, existing] : shadowScopes_) pool.push_back(existing);
    for (auto& [root, sheets] : scopes) {
        if (sheets.empty()) continue;
        std::shared_ptr<ScopedCascade> match;
        auto same = [&](const std::shared_ptr<ScopedCascade>& c) { return c && c->sheets == sheets; };
        for (const auto& [r, c] : next) if (same(c)) { match = c; break; }
        if (!match) for (const auto& c : pool) if (same(c)) { match = c; break; }
        if (!match) {
            match = std::make_shared<ScopedCascade>();
            match->sheets = sheets;
            for (const auto& sheet : sheets) match->pairs.push_back({sheet.get(), StyleOrigin::Author});
        }
        next[root] = match;
    }
    // Restyled (all of it) only when some tree's sheets changed
    bool same = next.size() == shadowScopes_.size();
    for (auto it = next.begin(); same && it != next.end(); ++it) {
        auto old = shadowScopes_.find(it->first);
        same = old != shadowScopes_.end() && old->second == it->second;
    }
    shadowScopes_ = std::move(next);
    if (!same) {
        shadowScopesChanged_ = true;
        invalidateAll();
    }
}

bool isInheritedProperty(const std::string& property) {
    return INHERITED_PROPERTIES.count(property) > 0;
}

void StyleResolver::invalidateElement(DOMElement* element) {
    styleCache_.erase(element);
    pseudoStyleCache_.erase(element);
}

void StyleResolver::invalidateAll() {
    styleCache_.clear();
    pseudoStyleCache_.clear();
    clearShared();
}

// ============================================================================
// Property Application
// ============================================================================

// After Pass::FontAndColor: the font size and colour the cascade gives the
// element. A colour nothing declares, here or on an ancestor, is the initial
// one, CanvasText: white in a dark colour scheme (CSS Color Adjust 1 §2.2).
void StyleResolver::noteEarlyValues(CSSComputedStyle& style) {
    if (style.colorFromScheme) {
        style.color = style.usesDarkScheme(mediaEnvironment().prefersDark) ? CSSColor::white() : CSSColor::black();
    }
    early_.known = true;
    early_.fontSize = style.fontSize;
    early_.color = style.color;
    early_.colorFromScheme = style.colorFromScheme;
    early_.lineHeight = style.usedLineHeight();
}

void StyleResolver::applyDeclarations(CSSComputedStyle& style, 
                                       const CSSStyleDeclaration* decl,
                                       const CSSComputedStyle* parentStyle,
                                       Importance importance) {
    if (!decl) return;
    struct UrlBase {
        const std::string*& slot;
        ~UrlBase() { slot = nullptr; }
    } urlBase{urlBase_ = decl->urlBase()};
    
    // Apply each property in the declaration
    for (size_t i = 0; i < decl->length(); i++) {
        const std::string& property = decl->propertyAt(i);
        if (importance != Importance::Any) {
            if (decl->importantAt(i) != (importance == Importance::Important)) continue;
        }
        const std::string& value = decl->valueAt(i);
        if (value.empty()) continue;

        if (isCustomPropertyName(property)) {
            if (pass_ == Pass::SkipCustom || pass_ == Pass::FontAndColor) continue;
            if (declaredCustom_) {
                (*declaredCustom_)[property] = value;  // later declarations win
            } else {
                // A single pass (pseudo-elements): resolve as it comes
                style.customProperties = resolveCustomProperties(style.customProperties, {{property, value}}, &registered_);
            }
            continue;
        }
        // direction is known before the logical properties that map by it,
        // wherever it is declared (CSS Logical 1 §4), and color-scheme before
        // the colours that depend on it (light-dark(), the system colours)
        const bool early = (property == "direction" || property == "color-scheme") && !containsVarFunction(value);
        if (pass_ == Pass::CustomOnly ? !early : (pass_ == Pass::SkipCustom && early)) continue;
        if (pass_ == Pass::FontAndColor && !isFontOrColorProperty(property)) continue;
        if (urlBase_ && value.find("url(") != std::string::npos)
            applyProperty(style, property, withAbsoluteUrls(value, *urlBase_), parentStyle);
        else
            applyProperty(style, property, value, parentStyle);
        // The font size and colour stay the cascade's final ones while the
        // other properties are applied: a declaration that loses the cascade
        // (or `all`) must not change what em and currentcolor mean after it
        if (pass_ == Pass::SkipCustom && early_.known && isFontOrColorProperty(property)) {
            style.fontSize = early_.fontSize;
            style.color = early_.color;
            style.colorFromScheme = early_.colorFromScheme;
        }
    }
}

CSSLength StyleResolver::emLengthPx(const CSSLength& length, const CSSComputedStyle& style) const {
    return CSSLength::px(length.toPx(style.fontSize, rootFontSize_, lengthContext_.viewportWidth,
                                     lengthContext_.viewportHeight, style.fontSize));
}

// text-decoration and its longhands (CSS Text Decoration 4 §2). The shorthand
// sets every one, the omitted ones to their initial values; a value that is
// not one of the property's leaves the declaration out
void StyleResolver::applyTextDecoration(CSSComputedStyle& style, const std::string& property, const std::string& value) {
    const bool all = property == "text-decoration";
    const std::string only = all ? "" : property.size() > 16 ? property.substr(16) : "?";
    std::string lines;
    bool none = false, current = true;
    int styles = 0, colors = 0, thicknesses = 0;
    TextDecorationStyle lineStyle = TextDecorationStyle::Solid;
    CSSColor color;
    CSSLength thickness = CSSLength::auto_();
    const auto parts = splitValues(value);
    if (parts.empty()) return;
    for (const std::string& part : parts) {
        const std::string t = lowerAscii(part);
        static const std::unordered_map<std::string, TextDecorationStyle> kStyles = {
            {"solid", TextDecorationStyle::Solid},   {"double", TextDecorationStyle::Double},
            {"dotted", TextDecorationStyle::Dotted}, {"dashed", TextDecorationStyle::Dashed},
            {"wavy", TextDecorationStyle::Wavy}};
        if (all || only == "line") {
            if (t == "none") { none = true; continue; }
            if (t == "underline" || t == "overline" || t == "line-through" || t == "blink") {
                if (lines.find(t) != std::string::npos) return;
                lines += (lines.empty() ? "" : " ") + t;
                continue;
            }
        }
        if (all || only == "style") {
            if (auto found = kStyles.find(t); found != kStyles.end()) { lineStyle = found->second; styles++; continue; }
        }
        if (all || only == "thickness") {
            const CSSLength length = parseLength(t);
            if (t == "auto" || t == "from-font") { thicknesses++; continue; }
            if (!length.isAuto()) {
                thickness = length.isPercent() ? length : emLengthPx(length, style);
                thicknesses++;
                continue;
            }
        }
        if (all || only == "color") {
            if (t == "currentcolor") { colors++; continue; }
            if (CSSColor::tryParse(part, color)) { current = false; colors++; continue; }
        }
        return;
    }
    if (styles > 1 || colors > 1 || thicknesses > 1 || (none && !lines.empty())) return;
    if (all || only == "line") style.textDecoration = lines.empty() ? "none" : lines;
    if (all || only == "style") style.textDecorationStyle = lineStyle;
    if (all || only == "thickness") style.textDecorationThickness = thickness;
    if (all || only == "color") {
        style.textDecorationCurrentColor = current;
        style.textDecorationColor = color;
    }
}

// text-shadow (CSS Text Decoration 3 §4): lengths are made px here, as it
// inherits its computed value; currentcolor stays the keyword
void StyleResolver::applyTextShadow(CSSComputedStyle& style, const std::string& value) {
    if (lowerAscii(trimGridText(value)) == "none") { style.textShadow.clear(); return; }
    std::string shadows;
    for (const std::string& layer : splitCommaList(value)) {
        float lengths[3] = {0, 0, 0};
        int count = 0;
        std::string color;
        bool lengthsEnded = false;
        for (const std::string& token : splitValues(layer)) {
            const CSSLength length = parseLength(token);
            if (!length.isAuto()) {
                if (length.isPercent() || count == 3 || lengthsEnded) return;
                lengths[count++] = emLengthPx(length, style).value;
                continue;
            }
            CSSColor c;
            if (!color.empty()) return;
            if (isCurrentColorKeyword(token)) {
                color = "currentcolor";
            } else if (CSSColor::tryParse(token, c)) {
                char text[64];
                std::snprintf(text, sizeof text, c.a == 255 ? "rgb(%d, %d, %d)" : "rgba(%d, %d, %d, %.3g)", c.r, c.g, c.b,
                              c.a / 255.0);
                color = text;
            } else {
                return;
            }
            lengthsEnded = count > 0;
        }
        if (count < 2 || lengths[2] < 0) return;
        char text[160];
        std::snprintf(text, sizeof text, "%s %gpx %gpx %gpx", color.empty() ? "currentcolor" : color.c_str(), lengths[0],
                      lengths[1], lengths[2]);
        shadows += (shadows.empty() ? "" : ", ") + std::string(text);
    }
    style.textShadow = shadows;
}

// list-style and its longhands (CSS Lists 3 §3). In the shorthand, `none` is
// for whichever of the type and the image is not given
void StyleResolver::applyListStyle(CSSComputedStyle& style, const std::string& property, const std::string& value) {
    // Quoted strings and functions are one token each
    std::vector<std::string> tokens;
    for (size_t i = 0; i < value.size();) {
        if (std::isspace(static_cast<unsigned char>(value[i]))) { i++; continue; }
        const size_t start = i;
        int depth = 0;
        char quote = 0;
        for (; i < value.size(); i++) {
            const char c = value[i];
            if (quote) {
                if (c == '\\') i++;
                else if (c == quote) quote = 0;
            } else if (c == '"' || c == '\'') quote = c;
            else if (c == '(') depth++;
            else if (c == ')') depth--;
            else if (depth == 0 && std::isspace(static_cast<unsigned char>(c))) break;
        }
        if (quote) return;
        i = std::min(i, value.size());
        tokens.push_back(value.substr(start, i - start));
    }
    auto isImage = [](const std::string& t) {
        const std::string l = lowerAscii(t);
        return l.compare(0, 4, "url(") == 0 || l.find("-gradient(") != std::string::npos || l.compare(0, 10, "image-set(") == 0;
    };
    // A counter style's name (a keyword in any case) or a string
    auto isType = [](const std::string& t) {
        if (t[0] == '"' || t[0] == '\'') return true;
        for (char c : t)
            if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_' && !(c & 0x80)) return false;
        return !std::isdigit(static_cast<unsigned char>(t[0]));
    };
    auto typeOf = [](const std::string& t) { return t[0] == '"' || t[0] == '\'' ? t : lowerAscii(t); };
    if (property != "list-style") {
        if (tokens.size() != 1) return;
        const std::string& t = tokens[0];
        const std::string l = lowerAscii(t);
        if (property == "list-style-position") {
            if (l == "inside" || l == "outside") style.listStyleInside = l == "inside";
        } else if (property == "list-style-image") {
            if (l == "none") style.listStyleImage.clear();
            else if (isImage(t)) style.listStyleImage = t;
        } else if (property == "list-style-type") {
            if (isType(t)) style.listStyleType = typeOf(t);
        }
        return;
    }
    std::string type, image, position;
    int nones = 0;
    for (const std::string& t : tokens) {
        const std::string l = lowerAscii(t);
        if (l == "none") nones++;
        else if ((l == "inside" || l == "outside") && position.empty()) position = l;
        else if (isImage(t) && image.empty()) image = t;
        else if (isType(t) && type.empty()) type = typeOf(t);
        else return;
    }
    if (tokens.empty() || nones + !type.empty() + !image.empty() > 2) return;
    style.listStyleType = !type.empty() ? type : nones ? "none" : "disc";
    style.listStyleImage = image;
    style.listStyleInside = position == "inside";
}

void StyleResolver::applyProperty(CSSComputedStyle& style,
                                   const std::string& property,
                                   const std::string& rawValue,
                                   const CSSComputedStyle* parentStyle) {
    // What a math function's em/vw terms resolve against: the font size so
    // far (the parent's until font-size itself is applied) and the viewport
    lengthContext_.fontSize = style.fontSize;
    lengthContext_.rootFontSize = rootFontSize_;
    lengthContext_.viewportWidth = static_cast<float>(mediaEnvironment().width);
    lengthContext_.viewportHeight = static_cast<float>(mediaEnvironment().height);
    // (an lh in line-height itself is the parent's, which is what stands)
    lengthContext_.lineHeight = early_.known && property != "line-height" ? early_.lineHeight : style.usedLineHeight();
    lengthContext_.rootLineHeight = rootLineHeight_;
    lengthContext_.fontFamily = &style.fontFamily;
    lengthContext_.fontWeight = static_cast<int>(style.fontWeight);
    lengthContext_.italic = style.fontStyle != FontStyle::Normal;

    // Logical properties: applied as their physical counterparts
    if (auto longhand = kLogicalLonghands.find(property); longhand != kLogicalLonghands.end()) {
        applyProperty(style, physicalSide(longhand->second, style.rtl), rawValue, parentStyle);
        return;
    }
    if (auto shorthand = kLogicalShorthands.find(property); shorthand != kLogicalShorthands.end()) {
        // One value for both sides, or start then end; keywords and var()
        // apply to both as given
        auto parts = splitValues(rawValue);
        bool keyword = rawValue == "inherit" || rawValue == "initial" || rawValue == "unset";
        if (parts.empty() || parts.size() > 2 || keyword || containsVarFunction(rawValue) ||
            property.rfind("border-", 0) == 0) {
            parts = {rawValue};
        }
        applyProperty(style, physicalSide(shorthand->second.first, style.rtl), parts[0], parentStyle);
        applyProperty(style, physicalSide(shorthand->second.second, style.rtl), parts.size() > 1 ? parts[1] : parts[0], parentStyle);
        return;
    }

    // The CSS-wide keywords (CSS Cascade 5 §7.3), in any case. revert and
    // revert-layer leave what the rules before this origin or layer set,
    // which is what stands when the declaration is passed over.
    if (rawValue.size() <= 12) {
        const std::string keyword = lowerAscii(rawValue);
        if (keyword == "revert" || keyword == "revert-layer") return;
        if (keyword == "inherit" || keyword == "initial" || keyword == "unset") {
            static const CSSComputedStyle kInitial = [] {
                CSSComputedStyle initial;
                startAtMediumBorders(initial);
                return initial;
            }();
            if (property == "all" && keyword == "unset" && parentStyle) {
                unsetAll(style, *parentStyle, kInitial);
                return;
            }
            const bool fromParent = parentStyle && (keyword == "inherit" || (keyword == "unset" && isInheritedProperty(property)));
            copyProperty(style, fromParent ? *parentStyle : kInitial, property);
            return;
        }
    }
    
    // var(): substitute the element's custom properties, then apply the
    // result as if written directly. A var() that can't be resolved makes the
    // value invalid at computed-value time: the property stays as inherited
    // or initial.
    if (containsVarFunction(rawValue)) {
        static const CustomPropertyMap kNoCustomProperties;
        std::string substituted;
        if (!substituteVarFunctions(rawValue, style.customProperties ? *style.customProperties : kNoCustomProperties,
                                    substituted) ||
            substituted.empty() || containsVarFunction(substituted)) {
            applyProperty(style, property, "unset", parentStyle);
            return;
        }
        // (a URL that comes from a custom property is of the sheet using it)
        if (urlBase_ && substituted.find("url(") != std::string::npos) substituted = withAbsoluteUrls(substituted, *urlBase_);
        applyProperty(style, property, substituted, parentStyle);
        return;
    }
    // env(): the user agent's environment variables, substituted the same
    // way (CSS Environment Variables 1 §3); one that is not defined and has
    // no fallback makes the value invalid at computed-value time
    if (containsEnvFunction(rawValue)) {
        std::string substituted;
        if (!substituteEnvFunctions(rawValue, substituted) || substituted.empty() ||
            containsEnvFunction(substituted)) {
            applyProperty(style, property, "unset", parentStyle);
            return;
        }
        applyProperty(style, property, substituted, parentStyle);
        return;
    }
    // currentcolor inside a colour function, light-dark() and the system
    // colours of a dark scheme: known from the element's colour and colour
    // scheme. For `color` itself currentcolor is the inherited colour.
    {
        std::string resolved;
        const CSSColor current = property != "color" ? style.color : parentStyle ? parentStyle->color : CSSColor::black();
        if (resolveColorDependentValue(rawValue, current, style.usesDarkScheme(mediaEnvironment().prefersDark),
                                       resolved)) {
            if (resolved.empty() || resolved == rawValue) return;
            applyProperty(style, property, resolved, parentStyle);
            return;
        }
    }
    // Use resolved value for all property checks below
    const std::string& value = rawValue;

    // =====================================================================
    // Display
    // =====================================================================
    if (property == "display") {
        if (const std::string single = singleDisplayKeyword(value); !single.empty()) {
            applyProperty(style, property, single, parentStyle);
            return;
        }
        const bool legacyBox = value == "-webkit-box" || value == "-webkit-inline-box";
        if (legacyBox) style.display = value == "-webkit-box" ? DisplayValue::Flex : DisplayValue::InlineFlex;
        style.flowRoot = value == "flow-root" || value == "block flow-root" || value == "flow-root block";
        if (style.flowRoot) style.display = DisplayValue::Block;
        if (value == "none") style.display = DisplayValue::None;
        else if (value == "block") style.display = DisplayValue::Block;
        else if (value == "inline") style.display = DisplayValue::Inline;
        else if (value == "inline-block") style.display = DisplayValue::InlineBlock;
        else if (value == "flex") style.display = DisplayValue::Flex;
        else if (value == "inline-flex") style.display = DisplayValue::InlineFlex;
        else if (value == "grid") style.display = DisplayValue::Grid;
        else if (value == "inline-grid") style.display = DisplayValue::InlineGrid;
        else if (value == "table") style.display = DisplayValue::Table;
        else if (value == "table-row") style.display = DisplayValue::TableRow;
        else if (value == "table-cell") style.display = DisplayValue::TableCell;
        else if (value == "inline-table") style.display = DisplayValue::InlineTable;
        else if (value == "table-row-group") style.display = DisplayValue::TableRowGroup;
        else if (value == "table-header-group") style.display = DisplayValue::TableHeaderGroup;
        else if (value == "table-footer-group") style.display = DisplayValue::TableFooterGroup;
        else if (value == "table-column") style.display = DisplayValue::TableColumn;
        else if (value == "table-column-group") style.display = DisplayValue::TableColumnGroup;
        else if (value == "table-caption") style.display = DisplayValue::TableCaption;
        else if (value == "list-item") style.display = DisplayValue::ListItem;
        else if (value == "contents") style.display = DisplayValue::Contents;
        else if (!legacyBox && !style.flowRoot) return;  // not a display value: the one before it stays
        style.webkitBox = legacyBox;
    }
    else if (property == "-webkit-box-orient") {
        style.webkitBoxVertical = value == "vertical" || value == "block-axis";
    }
    else if (property == "-webkit-line-clamp") {
        // none or a positive integer
        char* end = nullptr;
        const long lines = std::strtol(value.c_str(), &end, 10);
        if (value == "none") style.lineClamp = 0;
        else if (end != value.c_str() && *end == 0 && lines > 0) style.lineClamp = static_cast<int>(std::min(lines, 100000L));
    }

    // =====================================================================
    // Position
    // =====================================================================
    else if (property == "position") {
        if (value == "static") style.position = PositionValue::Static;
        else if (value == "relative") style.position = PositionValue::Relative;
        else if (value == "absolute") style.position = PositionValue::Absolute;
        else if (value == "fixed") style.position = PositionValue::Fixed;
        else if (value == "sticky") style.position = PositionValue::Sticky;
    }
    else if (property == "top") { setLength(style.top, value); }
    else if (property == "right") { setLength(style.right, value); }
    else if (property == "bottom") { setLength(style.bottom, value); }
    else if (property == "left") { setLength(style.left, value); }
    else if (property == "inset") {
        // top, right, bottom, left: one to four values, like margin
        // (CSS Positioned Layout 3 §3.1.1)
        auto parts = splitValues(value);
        if (!parts.empty() && parts.size() <= 4) {
            const std::string& t = parts[0];
            const std::string& r = parts.size() > 1 ? parts[1] : t;
            const std::string& b = parts.size() > 2 ? parts[2] : t;
            const std::string& l = parts.size() > 3 ? parts[3] : r;
            style.top = parseLength(t);
            style.right = parseLength(r);
            style.bottom = parseLength(b);
            style.left = parseLength(l);
        }
    }
    else if (property == "inset-block" || property == "inset-inline") {
        // Horizontal writing: block is top/bottom, inline is left/right (right/left in rtl)
        auto parts = splitValues(value);
        if (!parts.empty() && parts.size() <= 2) {
            CSSLength start = parseLength(parts[0]);
            CSSLength end = parseLength(parts.size() > 1 ? parts[1] : parts[0]);
            if (property == "inset-block") { style.top = start; style.bottom = end; }
            else { (style.rtl ? style.right : style.left) = start; (style.rtl ? style.left : style.right) = end; }
        }
    }
    else if (property == "inset-block-start") { setLength(style.top, value); }
    else if (property == "inset-block-end") { setLength(style.bottom, value); }
    else if (property == "inset-inline-start") { setLength(style.rtl ? style.right : style.left, value); }
    else if (property == "inset-inline-end") { setLength(style.rtl ? style.left : style.right, value); }
    else if (property == "z-index") {
        if (value == "auto") { style.zIndexAuto = true; }
        else if (float z = 0; isCSSMathFunction(value)) {
            // A math function is rounded to the nearest integer (CSS Values 4 §10.12)
            if (readNumberValue(value, lengthContext_, z)) {
                style.zIndex = static_cast<int>(std::lround(std::clamp(z, -2147483000.0f, 2147483000.0f)));
                style.zIndexAuto = false;
            }
        }
        else { try { style.zIndex = std::stoi(value); style.zIndexAuto = false; } catch (...) {} }
    }
    else if (property == "float") {
        // inline-start and inline-end follow the direction (CSS Logical 1 §3.1)
        if (value == "left") style.cssFloat = 1;
        else if (value == "right") style.cssFloat = 2;
        else if (value == "inline-start") style.cssFloat = style.rtl ? 2 : 1;
        else if (value == "inline-end") style.cssFloat = style.rtl ? 1 : 2;
        else style.cssFloat = 0;
    }
    else if (property == "clear") {
        // inline-start/inline-end are left/right in a left-to-right page
        if (value == "left" || value == "inline-start") style.cssClear = 1;
        else if (value == "right" || value == "inline-end") style.cssClear = 2;
        else if (value == "both") style.cssClear = 3;
        else style.cssClear = 0;
    }

    // =====================================================================
    // Typography
    // =====================================================================
    else if (property == "color") {
        // currentcolor is the inherited colour here (CSS Color 4 §9.1)
        if (isCurrentColorKeyword(value)) {
            if (parentStyle) {
                style.color = parentStyle->color;
                style.colorFromScheme = parentStyle->colorFromScheme;
            }
        } else if (CSSColor::tryParse(value, style.color)) {
            style.colorFromScheme = false;
        }
    }
    else if (property == "color-scheme") {
        // normal | [ light | dark | only | <custom-ident> ]+ (CSS Color
        // Adjust 1 §2): which schemes the element can be rendered in
        std::istringstream words(lowerAscii(value));
        std::string word;
        uint8_t schemes = 0;
        bool valid = true, normal = false;
        int count = 0;
        while (words >> word) {
            count++;
            if (word == "normal") normal = true;
            else if (word == "light") schemes |= CSSComputedStyle::kSchemeLight;
            else if (word == "dark") schemes |= CSSComputedStyle::kSchemeDark;
            else if (word.find_first_of("(),/") != std::string::npos) valid = false;
        }
        if (valid && count > 0 && (!normal || count == 1)) style.colorScheme = schemes;
    }
    else if (property == "font-size") {
        // Keywords (CSS Fonts 4 §2.5: medium is 16px, the scale Chrome
        // uses), larger/smaller (x1.2), and lengths and percentages of the
        // parent's size
        const float parentFontSize = parentStyle ? parentStyle->fontSize : 16.0f;
        static const std::pair<const char*, float> kSizes[] = {
            {"xx-small", 9}, {"x-small", 10}, {"small", 13}, {"medium", 16},
            {"large", 18}, {"x-large", 24}, {"xx-large", 32}, {"xxx-large", 48},
        };
        const std::string v = lowerAscii(value);
        for (const auto& [name, px] : kSizes) {
            if (v == name) { style.fontSize = px; return; }
        }
        if (v == "larger") { style.fontSize = parentFontSize * 1.2f; return; }
        if (v == "smaller") { style.fontSize = parentFontSize / 1.2f; return; }
        // em here is the parent's font size, also inside a math function
        lengthContext_.fontSize = parentFontSize;
        CSSLength len = parseLength(value);
        if (len.isAuto() || len.value < 0) return;
        style.fontSize = len.isPercent()
            ? parentFontSize * len.value / 100.0f
            : len.toPx(parentFontSize, rootFontSize_, lengthContext_.viewportWidth, lengthContext_.viewportHeight,
                       parentFontSize);
    }
    else if (property == "font") {
        // [ <font-style> || <font-variant-css2> || <font-weight> ||
        //   <font-stretch-css3> ]? <font-size> [ / <line-height> ]? <font-family>
        // (CSS Fonts 4 §3.7). Every longhand not given is reset: style,
        // variant, weight and stretch to normal, line-height to normal.
        // The system font keywords (caption, menu, ...) take the UA font.
        const std::string v = trimGridText(value);
        static const char* kSystem[] = {"caption", "icon", "menu", "message-box", "small-caption", "status-bar"};
        for (const char* name : kSystem) {
            if (lowerAscii(v) == name) {
                applyProperty(style, "font-style", "normal", parentStyle);
                applyProperty(style, "font-weight", "normal", parentStyle);
                applyProperty(style, "font-size", "13px", parentStyle);
                applyProperty(style, "line-height", "normal", parentStyle);
                style.fontFamily = "system-ui";
                style.fontAxes.reset();
                style.fontCaps = FontCaps::Normal;
                return;
            }
        }
        // Tokens up to the family: split at spaces outside functions and
        // quotes, with "16px/20px" also split at its slash
        std::vector<std::pair<std::string, size_t>> tokens;  // text, where the next token starts
        {
            size_t i = 0;
            while (i < v.size()) {
                while (i < v.size() && std::isspace(static_cast<unsigned char>(v[i]))) i++;
                if (i >= v.size()) break;
                if (v[i] == '/') { tokens.push_back({"/", i + 1}); i++; continue; }
                size_t start = i;
                int depth = 0;
                char quote = 0;
                while (i < v.size()) {
                    char c = v[i];
                    if (quote) { if (c == quote) quote = 0; }
                    else if (c == '"' || c == '\'') quote = c;
                    else if (c == '(') depth++;
                    else if (c == ')' && depth > 0) depth--;
                    else if (depth == 0 && (std::isspace(static_cast<unsigned char>(c)) || c == '/' || c == ',')) break;
                    i++;
                }
                if (i < v.size() && v[i] == ',') i++;
                tokens.push_back({v.substr(start, i - start), i});
            }
        }
        std::string fontStyle = "normal", weight = "normal", size, lineHeight = "normal";
        size_t familyAt = std::string::npos;
        int prefix = 0;
        bool smallCaps = false;
        float stretch = 100;
        for (size_t t = 0; t < tokens.size(); t++) {
            const std::string token = lowerAscii(tokens[t].first);
            if (size.empty()) {
                if (token == "normal") { if (++prefix > 4) return; continue; }
                if (token == "italic" || token == "oblique") { fontStyle = token; prefix++; continue; }
                if (token == "small-caps") { smallCaps = true; prefix++; continue; }
                if (token == "bold" || token == "bolder" || token == "lighter") { weight = token; prefix++; continue; }
                if (token == "ultra-condensed" || token == "extra-condensed" || token == "condensed" ||
                    token == "semi-condensed" || token == "semi-expanded" || token == "expanded" ||
                    token == "extra-expanded" || token == "ultra-expanded") {
                    stretch = fontStretchPercent(token);
                    prefix++;
                    continue;
                }
                char* end = nullptr;
                const double number = std::strtod(token.c_str(), &end);
                if (end && *end == 0 && !token.empty() && number >= 1 && number <= 1000) {
                    weight = token;
                    prefix++;
                    continue;
                }
                size = token;  // checked below
                if (t + 1 < tokens.size() && tokens[t + 1].first == "/") {
                    if (t + 2 >= tokens.size()) return;
                    lineHeight = tokens[t + 2].first;
                    t += 2;
                }
                familyAt = tokens[t].second;
                break;
            }
        }
        if (size.empty() || familyAt == std::string::npos) return;
        const std::string family = trimGridText(v.substr(familyAt));
        if (family.empty()) return;
        // The size must be one font-size accepts
        static const char* kSizeWords[] = {"xx-small", "x-small", "small", "medium", "large", "x-large",
                                            "xx-large", "xxx-large", "larger", "smaller"};
        bool sizeWord = false;
        for (const char* w : kSizeWords) sizeWord = sizeWord || size == w;
        if (!sizeWord && parseLength(size).isAuto()) return;
        applyProperty(style, "font-style", fontStyle, parentStyle);
        applyProperty(style, "font-weight", weight, parentStyle);
        applyProperty(style, "font-size", size, parentStyle);
        applyProperty(style, "line-height", lineHeight, parentStyle);
        style.fontFamily = family;
        style.fontAxes.reset();
        if (stretch != 100) changeFontAxes(style, [&](CSSComputedStyle::FontAxes& axes) { axes.stretch = stretch; });
        style.fontCaps = smallCaps ? FontCaps::SmallCaps : FontCaps::Normal;
    }
    else if (property == "font-variant" || property == "font-variant-caps") {
        // Of font-variant's keywords, those that choose letters by case; the
        // others (ligatures, figures, ...) are read and not applied
        static const std::unordered_map<std::string, FontCaps> kCaps = {
            {"small-caps", FontCaps::SmallCaps},   {"all-small-caps", FontCaps::AllSmallCaps},
            {"petite-caps", FontCaps::PetiteCaps}, {"all-petite-caps", FontCaps::AllPetiteCaps},
            {"unicase", FontCaps::Unicase},        {"titling-caps", FontCaps::TitlingCaps}};
        static const std::unordered_set<std::string> kOther = {
            "none", "common-ligatures", "no-common-ligatures", "discretionary-ligatures",
            "no-discretionary-ligatures", "historical-ligatures", "no-historical-ligatures", "contextual",
            "no-contextual", "lining-nums", "oldstyle-nums", "proportional-nums", "tabular-nums",
            "diagonal-fractions", "stacked-fractions", "ordinal", "slashed-zero", "jis78", "jis83", "jis90", "jis04",
            "simplified", "traditional", "full-width", "proportional-width", "ruby", "sub", "super", "text", "emoji",
            "unicode", "historical-forms"};
        const auto parts = splitValues(lowerAscii(value));
        const bool longhand = property == "font-variant-caps";
        FontCaps caps = FontCaps::Normal;
        for (const std::string& part : parts) {
            if (part == "normal" && parts.size() == 1) continue;
            if (auto found = kCaps.find(part); found != kCaps.end() && caps == FontCaps::Normal) caps = found->second;
            else if (longhand || (!kOther.count(part) && part.find('(') == std::string::npos)) return;
        }
        if (parts.empty() || (longhand && parts.size() > 1)) return;
        style.fontCaps = caps;
    }
    else if (property == "font-family") { style.fontFamily = value; }
    else if (property == "font-weight") {
        // normal | bold | bolder | lighter | <number [1,1000]> (CSS Fonts 4
        // §2.2): the relative keywords step from the inherited weight, and
        // any number in range is a weight (variable fonts: 450, 650), also
        // as a math function
        const std::string keyword = lowerAscii(value);
        const int inherited = parentStyle ? static_cast<int>(parentStyle->fontWeight) : 400;
        float number = 0;
        if (keyword == "bold") style.fontWeight = FontWeight::Bold;
        else if (keyword == "normal") style.fontWeight = FontWeight::Normal;
        else if (keyword == "lighter") style.fontWeight = static_cast<FontWeight>(relativeFontWeight(inherited, false));
        else if (keyword == "bolder") style.fontWeight = static_cast<FontWeight>(relativeFontWeight(inherited, true));
        else if (readNumberValue(keyword, lengthContext_, number)) {
            const bool math = isCSSMathFunction(keyword);
            // Out of range: invalid as written, clamped from a math function
            if (math) number = std::clamp(number, 1.0f, 1000.0f);
            if (number >= 1.0f && number <= 1000.0f) style.fontWeight = static_cast<FontWeight>(std::lround(number));
        }
    }
    else if (property == "font-stretch" || property == "font-width") {
        const std::string keyword = lowerAscii(value);
        const float stretch = isCSSMathFunction(keyword) ? parseLength(keyword).value : fontStretchPercent(keyword);
        if (stretch >= 0) changeFontAxes(style, [&](CSSComputedStyle::FontAxes& axes) { axes.stretch = stretch; });
    }
    else if (property == "font-optical-sizing") {
        const std::string keyword = lowerAscii(value);
        if (keyword == "auto" || keyword == "none")
            changeFontAxes(style, [&](CSSComputedStyle::FontAxes& axes) { axes.opticalSizing = keyword == "auto"; });
    }
    else if (property == "font-variation-settings") {
        std::vector<std::pair<std::string, float>> settings;
        if (fontVariationSettings(value, settings))
            changeFontAxes(style, [&](CSSComputedStyle::FontAxes& axes) { axes.settings = std::move(settings); });
    }
    else if (property == "font-style") {
        if (value == "italic") style.fontStyle = FontStyle::Italic;
        else if (value == "oblique") style.fontStyle = FontStyle::Oblique;
        else style.fontStyle = FontStyle::Normal;
    }
    else if (property == "text-align") {
        // -webkit-left/center/right also align block descendants (the HTML
        // align attributes and <center> map to them)
        int legacy = 0;
        if (value == "left") style.textAlign = TextAlign::Left;
        else if (value == "right") style.textAlign = TextAlign::Right;
        else if (value == "start") style.textAlign = TextAlign::Start;
        else if (value == "end") style.textAlign = TextAlign::End;
        else if (value == "center") style.textAlign = TextAlign::Center;
        else if (value == "justify") style.textAlign = TextAlign::Justify;
        else if (value == "-webkit-left") { style.textAlign = TextAlign::Left; legacy = 1; }
        else if (value == "-webkit-center") { style.textAlign = TextAlign::Center; legacy = 2; }
        else if (value == "-webkit-right") { style.textAlign = TextAlign::Right; legacy = 3; }
        else return;
        style.legacyAlign = legacy;
    }
    else if (property == "vertical-align") { style.verticalAlign = value; }
    else if (property.compare(0, 15, "text-decoration") == 0) { applyTextDecoration(style, property, value); }
    else if (property == "text-underline-offset") {
        const std::string v = lowerAscii(value);
        const CSSLength offset = parseLength(v);
        if (v != "auto" && offset.isAuto()) return;
        style.textUnderlineOffset = offset.isAuto() || offset.isPercent() ? offset : emLengthPx(offset, style);
    }
    else if (property == "text-shadow") { applyTextShadow(style, value); }
    else if (property.compare(0, 10, "list-style") == 0) { applyListStyle(style, property, value); }
    else if (property == "text-transform") { style.textTransform = value; }
    else if (property == "letter-spacing") {
        // normal is 0 (CSS Text 3 §8)
        if (value == "normal") style.letterSpacing = 0;
        else {
            CSSLength len = parseLength(value);
            if (!len.isAuto()) style.letterSpacing = len.toPx(style.fontSize, rootFontSize_, lengthContext_.viewportWidth, lengthContext_.viewportHeight, 0);
        }
    }
    else if (property == "word-spacing") {
        // normal is 0 (CSS Text 3 §8)
        if (value == "normal") style.wordSpacing = 0;
        else {
            CSSLength len = parseLength(value);
            if (!len.isAuto()) style.wordSpacing = len.toPx(style.fontSize, rootFontSize_, lengthContext_.viewportWidth, lengthContext_.viewportHeight, 0);
        }
    }
    else if (property == "white-space") { style.whiteSpace = value; }
    else if (property == "text-wrap" || property == "text-wrap-mode") {
        // text-wrap: [ wrap | nowrap ] || [ auto | balance | stable | pretty ]
        // (CSS Text 4 §6): the mode is one half of white-space; the style
        // (balance, pretty) only chooses among line breaks
        std::istringstream words(lowerAscii(value));
        std::string word, collapse;
        bool wrap = true, sawMode = false, valid = true;
        while (words >> word) {
            if (word == "wrap" || word == "nowrap") {
                if (sawMode) valid = false;
                sawMode = true;
                wrap = word == "wrap";
            } else if (property != "text-wrap" ||
                       !(word == "auto" || word == "balance" || word == "stable" || word == "pretty")) {
                valid = false;
            }
        }
        if (!valid) return;
        bool wasWrap = true;
        whiteSpaceParts(style.whiteSpace, collapse, wasWrap);
        // "text-wrap: balance" alone sets the mode to its initial value, wrap
        if (property == "text-wrap" || sawMode) style.whiteSpace = whiteSpaceOf(collapse, wrap);
    }
    else if (property == "white-space-collapse") {
        const std::string v = lowerAscii(value);
        if (v != "collapse" && v != "preserve" && v != "preserve-breaks" && v != "preserve-spaces" &&
            v != "break-spaces") {
            return;
        }
        std::string collapse;
        bool wrap = true;
        whiteSpaceParts(style.whiteSpace, collapse, wrap);
        style.whiteSpace = whiteSpaceOf(v, wrap);
    }
    else if (property == "overflow-wrap" || property == "word-wrap") {
        if (value == "normal" || value == "break-word" || value == "anywhere") style.overflowWrap = value;
    }
    else if (property == "word-break") {
        if (value == "normal" || value == "break-all" || value == "keep-all" || value == "break-word" ||
            value == "auto-phrase")
            style.wordBreak = value;
    }

    else if (property == "text-indent") {
        // A length or percentage; "hanging" and "each-line" (CSS Text 4)
        // are not supported, and make it invalid as they do in Chrome
        if (splitValues(value).size() != 1) return;
        const CSSLength len = parseLength(value);
        if (len.isAuto()) return;
        style.textIndent = len.isPercent() ? len
            : CSSLength::px(len.toPx(style.fontSize, rootFontSize_, lengthContext_.viewportWidth,
                                     lengthContext_.viewportHeight, 0));
    }
    else if (property == "tab-size" || property == "-moz-tab-size") {
        // A number of spaces or a length, neither negative (CSS Text 3 §4.2)
        char* end = nullptr;
        const float number = std::strtof(value.c_str(), &end);
        if (end != value.c_str() && *end == 0) {
            if (number >= 0) style.tabSize = number;
            return;
        }
        const CSSLength len = parseLength(value);
        if (len.isAuto() || len.isPercent() || len.value < 0) return;
        style.tabSize = -len.toPx(style.fontSize, rootFontSize_, lengthContext_.viewportWidth,
                                  lengthContext_.viewportHeight, 0);
    }

    // =====================================================================
    // Tables
    // =====================================================================
    else if (property == "border-spacing") {
        auto parts = splitValues(value);
        if (!parts.empty()) {
            float h = parseLength(parts[0]).toPx(style.fontSize, rootFontSize_, lengthContext_.viewportWidth, lengthContext_.viewportHeight, 0);
            float v = parts.size() > 1 ? parseLength(parts[1]).toPx(style.fontSize, rootFontSize_, lengthContext_.viewportWidth, lengthContext_.viewportHeight, 0) : h;
            style.borderSpacingH = std::max(0.0f, h);
            style.borderSpacingV = std::max(0.0f, v);
        }
    }
    else if (property == "border-collapse") { style.borderCollapse = (value == "collapse"); }
    else if (property == "caption-side") {
        if (value == "top" || value == "bottom") style.captionAtBottom = value == "bottom";
    }
    else if (property == "table-layout") { style.tableLayoutFixed = (value == "fixed"); }
    else if (property == "line-height") {
        // A number inherits as a number (scaling with each element's font
        // size); a length or percentage computes to px here and inherits as
        // that px value (CSS Inline 3 §4.3)
        auto setNumber = [&](float n) {
            if (!(n >= 0)) return;
            style.lineHeight = n;
            style.lineHeightNormal = false;
            style.lineHeightPx = 0;
        };
        auto setPx = [&](float px) {
            if (!(px >= 0)) return;
            style.lineHeightPx = std::max(px, 0.001f);
            style.lineHeight = style.fontSize > 0 ? px / style.fontSize : 1.2f;
            style.lineHeightNormal = false;
        };
        if (value == "normal") {
            style.lineHeight = 1.2f;
            style.lineHeightNormal = true;
            style.lineHeightPx = 0;
        } else if (isCSSMathFunction(value)) {
            // calc(2 / 1.5) is a number; calc(1rem + 2px) a length
            CSSMathValue math;
            if (evaluateCSSMath(value, lengthContext_, math)) {
                if (math.isNumber) setNumber(math.number);
                else if (math.length.unit == CSSLength::Unit::Percent) setPx(math.length.value / 100.0f * style.fontSize);
                else setPx(math.length.toPx(style.fontSize, rootFontSize_, lengthContext_.viewportWidth,
                                            lengthContext_.viewportHeight, 0));
            }
        } else if (value.find_first_of("0123456789.") != std::string::npos) {
            char* end = nullptr;
            float val = std::strtof(value.c_str(), &end);
            std::string unit = end ? std::string(end) : "";
            if (end == value.c_str()) return;
            if (unit.empty()) setNumber(val);
            else if (unit == "%") setPx(val / 100.0f * style.fontSize);
            else {
                CSSLength len = parseLength(value);
                if (!len.isAuto()) setPx(len.toPx(style.fontSize, rootFontSize_, lengthContext_.viewportWidth,
                                                  lengthContext_.viewportHeight, 0));
            }
        }
    }

    // =====================================================================
    // Dimensions
    // =====================================================================
    else if (property == "width") { setLength(style.width, value); }
    else if (property == "height") { setLength(style.height, value); }
    else if (property == "min-width") { setLength(style.minWidth, value); }
    else if (property == "min-height") { setLength(style.minHeight, value); }
    else if (property == "max-width") { setLength(style.maxWidth, value); }
    else if (property == "max-height") { setLength(style.maxHeight, value); }

    // =====================================================================
    // Margin
    // =====================================================================
    else if (property == "margin") {
        auto parts = splitValues(value);
        if (parts.size() == 1) {
            CSSLength len = parseLength(parts[0]);
            style.marginTop = len; style.marginRight = len;
            style.marginBottom = len; style.marginLeft = len;
        } else if (parts.size() == 2) {
            style.marginTop = parseLength(parts[0]);
            style.marginRight = parseLength(parts[1]);
            style.marginBottom = parseLength(parts[0]);
            style.marginLeft = parseLength(parts[1]);
        } else if (parts.size() == 3) {
            style.marginTop = parseLength(parts[0]);
            style.marginRight = parseLength(parts[1]);
            style.marginBottom = parseLength(parts[2]);
            style.marginLeft = parseLength(parts[1]);
        } else if (parts.size() >= 4) {
            style.marginTop = parseLength(parts[0]);
            style.marginRight = parseLength(parts[1]);
            style.marginBottom = parseLength(parts[2]);
            style.marginLeft = parseLength(parts[3]);
        }
    }
    else if (property == "margin-top") { setLength(style.marginTop, value); }
    else if (property == "margin-right") { setLength(style.marginRight, value); }
    else if (property == "margin-bottom") { setLength(style.marginBottom, value); }
    else if (property == "margin-left") { setLength(style.marginLeft, value); }

    // =====================================================================
    // Padding
    // =====================================================================
    else if (property == "padding") {
        auto parts = splitValues(value);
        if (parts.size() == 1) {
            CSSLength len = parseLength(parts[0]);
            style.paddingTop = len; style.paddingRight = len;
            style.paddingBottom = len; style.paddingLeft = len;
        } else if (parts.size() == 2) {
            style.paddingTop = parseLength(parts[0]);
            style.paddingRight = parseLength(parts[1]);
            style.paddingBottom = parseLength(parts[0]);
            style.paddingLeft = parseLength(parts[1]);
        } else if (parts.size() == 3) {
            style.paddingTop = parseLength(parts[0]);
            style.paddingRight = parseLength(parts[1]);
            style.paddingBottom = parseLength(parts[2]);
            style.paddingLeft = parseLength(parts[1]);
        } else if (parts.size() >= 4) {
            style.paddingTop = parseLength(parts[0]);
            style.paddingRight = parseLength(parts[1]);
            style.paddingBottom = parseLength(parts[2]);
            style.paddingLeft = parseLength(parts[3]);
        }
    }
    else if (property == "padding-top") { setLength(style.paddingTop, value); }
    else if (property == "padding-right") { setLength(style.paddingRight, value); }
    else if (property == "padding-bottom") { setLength(style.paddingBottom, value); }
    else if (property == "padding-left") { setLength(style.paddingLeft, value); }

    // =====================================================================
    // Border
    // =====================================================================
    else if (property == "border-width") {
        // One to four values: top, right, bottom, left (like margin)
        auto parts = splitValues(value);
        std::vector<float> w(parts.size());
        if (parts.empty() || parts.size() > 4) return;
        for (size_t i = 0; i < parts.size(); i++)
            if (!lineWidth(style, parts[i], w[i])) return;
        style.borderTopWidth = w[0];
        style.borderRightWidth = w.size() > 1 ? w[1] : w[0];
        style.borderBottomWidth = w.size() > 2 ? w[2] : w[0];
        style.borderLeftWidth = w.size() > 3 ? w[3] : style.borderRightWidth;
    }
    else if (property == "border-top-width") { lineWidth(style, value, style.borderTopWidth); }
    else if (property == "border-right-width") { lineWidth(style, value, style.borderRightWidth); }
    else if (property == "border-bottom-width") { lineWidth(style, value, style.borderBottomWidth); }
    else if (property == "border-left-width") { lineWidth(style, value, style.borderLeftWidth); }
    else if (property == "border-color") {
        auto parts = splitValues(value);
        std::vector<CSSColor> c(parts.size());
        if (parts.empty() || parts.size() > 4) return;
        for (size_t i = 0; i < parts.size(); i++)
            if (!CSSColor::tryParse(parts[i], c[i])) return;
        // Which value each side takes
        const size_t n = parts.size();
        const size_t from[4] = {0, n > 1 ? 1u : 0u, n > 2 ? 2u : 0u, n > 3 ? 3u : n > 1 ? 1u : 0u};
        CSSColor* sides[4] = {&style.borderTopColor, &style.borderRightColor, &style.borderBottomColor,
                              &style.borderLeftColor};
        style.borderColorSet = 0;
        for (int side = 0; side < 4; side++) {
            *sides[side] = c[from[side]];
            if (!isCurrentColorKeyword(parts[from[side]])) style.borderColorSet |= static_cast<uint8_t>(1u << side);
        }
    }
    else if (property == "border-top-color" || property == "border-right-color" ||
             property == "border-bottom-color" || property == "border-left-color") {
        const int side = property == "border-top-color" ? 0 : property == "border-right-color" ? 1
                       : property == "border-bottom-color" ? 2 : 3;
        CSSColor* target[4] = {&style.borderTopColor, &style.borderRightColor, &style.borderBottomColor,
                               &style.borderLeftColor};
        if (!CSSColor::tryParse(value, *target[side])) return;
        if (isCurrentColorKeyword(value)) style.borderColorSet &= ~(1u << side);
        else style.borderColorSet |= (1u << side);
    }
    else if (property == "border-radius" || property == "border-top-left-radius" ||
             property == "border-top-right-radius" || property == "border-bottom-right-radius" ||
             property == "border-bottom-left-radius" || property == "border-start-start-radius" ||
             property == "border-start-end-radius" || property == "border-end-start-radius" ||
             property == "border-end-end-radius") {
        // One to four radii, and after a slash the vertical ones when they
        // differ (of one corner: a second value). A percentage is resolved
        // against the box when it is painted.
        float* px[4] = {&style.borderTopLeftRadius, &style.borderTopRightRadius, &style.borderBottomRightRadius,
                        &style.borderBottomLeftRadius};
        float* percent[4] = {&style.borderTopLeftRadiusPercent, &style.borderTopRightRadiusPercent,
                             &style.borderBottomRightRadiusPercent, &style.borderBottomLeftRadiusPercent};
        size_t slash = std::string::npos;
        int depth = 0;
        for (size_t i = 0; i < value.size() && slash == std::string::npos; i++) {
            if (value[i] == '(') depth++;
            else if (value[i] == ')') depth--;
            else if (value[i] == '/' && depth == 0) slash = i;
        }
        const auto parts = splitValues(value.substr(0, slash));
        const auto vertical = slash == std::string::npos ? std::vector<std::string>() : splitValues(value.substr(slash + 1));
        if (parts.empty() || parts.size() > 4 || vertical.size() > 4 || (slash != std::string::npos && vertical.empty())) return;
        auto read = [&](const std::string& text, float& length, float& share) {
            const CSSLength len = parseLength(text);
            const bool isPercent = len.unit == CSSLength::Unit::Percent;
            length = isPercent ? 0 : std::max(0.0f, len.toPx(style.fontSize, rootFontSize_, lengthContext_.viewportWidth,
                                                             lengthContext_.viewportHeight, 0));
            share = isPercent ? std::max(0.0f, len.value) : 0;
        };
        auto setCorner = [&](int corner, const std::string& text, const std::string& down) {
            read(text, *px[corner], *percent[corner]);
            float y = -1, yPercent = 0;
            if (!down.empty()) read(down, y, yPercent);
            if (y == *px[corner] && yPercent == *percent[corner]) y = -1;
            setVerticalRadius(style, corner, y, yPercent);
        };
        // The value of one to four that is a corner's
        auto of = [](const std::vector<std::string>& list, int corner) -> std::string {
            const size_t n = list.size();
            if (n == 0) return "";
            const size_t at = static_cast<size_t>(corner);
            return at < n ? list[at] : at == 3 && n > 1 ? list[1] : list[0];
        };
        if (property == "border-radius") {
            // One to four values: top-left, top-right, bottom-right,
            // bottom-left; a missing one is its opposite corner's (CSS
            // Backgrounds 3 §5.1)
            for (int i = 0; i < 4; i++) setCorner(i, of(parts, i), of(vertical, i));
        } else {
            // A corner: physical, or flow-relative (CSS Logical 1 §4.5; the
            // block axis is vertical here, so start-start is the top corner
            // on the inline-start side)
            int corner = 0;
            if (property == "border-top-left-radius") corner = 0;
            else if (property == "border-top-right-radius") corner = 1;
            else if (property == "border-bottom-right-radius") corner = 2;
            else if (property == "border-bottom-left-radius") corner = 3;
            else if (property == "border-start-start-radius") corner = style.rtl ? 1 : 0;
            else if (property == "border-start-end-radius") corner = style.rtl ? 0 : 1;
            else if (property == "border-end-end-radius") corner = style.rtl ? 3 : 2;
            else corner = style.rtl ? 2 : 3;
            setCorner(corner, parts[0], parts.size() > 1 ? parts[1] : "");
        }
    }
    else if (property == "border" || property == "border-top" || 
             property == "border-right" || property == "border-bottom" || 
             property == "border-left") {
        // Shorthand: "1px solid #000"
        // Parse width, style, color from space-separated values
        // Omitted parts take their initial values: medium, none, currentColor
        // (CSS Backgrounds 3 §3.5); a side without a style draws nothing
        float bw = 3;
        BorderStyle bs = BorderStyle::None;
        CSSColor bc = style.color;
        bool colorGiven = false;
        for (const std::string& token : splitValues(value)) {
            if (parseBorderStyle(token, bs) || lineWidth(style, token, bw)) continue;
            if (!CSSColor::tryParse(token, bc)) return;  // invalid: the whole declaration is
            colorGiven = !isCurrentColorKeyword(token);
        }
        auto markColor = [&](int side) {
            if (colorGiven) style.borderColorSet |= (1u << side);
            else style.borderColorSet &= ~(1u << side);
        };
        if (property == "border") for (int side = 0; side < 4; side++) markColor(side);
        else markColor(property == "border-top" ? 0 : property == "border-right" ? 1
                       : property == "border-bottom" ? 2 : 3);
        if (property == "border") {
            style.borderTopWidth = bw; style.borderRightWidth = bw;
            style.borderBottomWidth = bw; style.borderLeftWidth = bw;
            style.borderTopColor = bc; style.borderRightColor = bc;
            style.borderBottomColor = bc; style.borderLeftColor = bc;
            style.borderTopStyle = bs; style.borderRightStyle = bs;
            style.borderBottomStyle = bs; style.borderLeftStyle = bs;
        } else if (property == "border-top") { style.borderTopWidth = bw; style.borderTopColor = bc; style.borderTopStyle = bs; }
        else if (property == "border-right") { style.borderRightWidth = bw; style.borderRightColor = bc; style.borderRightStyle = bs; }
        else if (property == "border-bottom") { style.borderBottomWidth = bw; style.borderBottomColor = bc; style.borderBottomStyle = bs; }
        else if (property == "border-left") { style.borderLeftWidth = bw; style.borderLeftColor = bc; style.borderLeftStyle = bs; }
    }
    else if (property == "border-style") {
        // One to four values: top, right, bottom, left (like margin)
        auto parts = splitValues(value);
        std::vector<BorderStyle> v;
        for (const auto& p : parts) {
            BorderStyle b;
            if (!parseBorderStyle(p, b)) { v.clear(); break; }
            v.push_back(b);
        }
        if (!v.empty() && v.size() <= 4) {
            style.borderTopStyle = v[0];
            style.borderRightStyle = v.size() > 1 ? v[1] : v[0];
            style.borderBottomStyle = v.size() > 2 ? v[2] : v[0];
            style.borderLeftStyle = v.size() > 3 ? v[3] : style.borderRightStyle;
        }
    }
    else if (property == "border-top-style" || property == "border-right-style" ||
             property == "border-bottom-style" || property == "border-left-style") {
        BorderStyle b;
        if (parseBorderStyle(value, b)) {
            if (property == "border-top-style") style.borderTopStyle = b;
            else if (property == "border-right-style") style.borderRightStyle = b;
            else if (property == "border-bottom-style") style.borderBottomStyle = b;
            else style.borderLeftStyle = b;
        }
    }

    // =====================================================================
    // Flexbox
    // =====================================================================
    else if (property == "flex-direction") {
        if (value == "row") style.flexDirection = FlexDirection::Row;
        else if (value == "row-reverse") style.flexDirection = FlexDirection::RowReverse;
        else if (value == "column") style.flexDirection = FlexDirection::Column;
        else if (value == "column-reverse") style.flexDirection = FlexDirection::ColumnReverse;
    }
    else if (property == "flex-flow") {
        // Shorthand for flex-direction and flex-wrap, in either order;
        // an omitted part takes its initial value (row, nowrap)
        std::string direction = "row", wrap = "nowrap";
        for (const std::string& part : splitValues(value)) {
            if (part == "row" || part == "row-reverse" || part == "column" || part == "column-reverse")
                direction = part;
            else if (part == "wrap" || part == "wrap-reverse" || part == "nowrap")
                wrap = part;
        }
        applyProperty(style, "flex-direction", direction, parentStyle);
        applyProperty(style, "flex-wrap", wrap, parentStyle);
    }
    else if (property == "flex-wrap") {
        style.flexWrap = (value == "wrap" || value == "wrap-reverse");
        style.wrapReverse = (value == "wrap-reverse");
    }
    else if (property == "justify-content") {
        style.justifyContentNormal = value == "normal";
        if (value == "flex-start" || value == "start") style.justifyContent = JustifyAlign::FlexStart;
        else if (value == "flex-end" || value == "end") style.justifyContent = JustifyAlign::FlexEnd;
        else if (value == "center") style.justifyContent = JustifyAlign::Center;
        else if (value == "space-between") style.justifyContent = JustifyAlign::SpaceBetween;
        else if (value == "space-around") style.justifyContent = JustifyAlign::SpaceAround;
        else if (value == "space-evenly") style.justifyContent = JustifyAlign::SpaceEvenly;
    }
    else if (property == "align-items") {
        if (value == "flex-start" || value == "start") style.alignItems = JustifyAlign::FlexStart;
        else if (value == "flex-end" || value == "end") style.alignItems = JustifyAlign::FlexEnd;
        else if (value == "center") style.alignItems = JustifyAlign::Center;
        else if (value == "stretch") style.alignItems = JustifyAlign::Stretch;
        else if (value == "baseline") style.alignItems = JustifyAlign::Baseline;
    }
    else if (property == "align-content") {
        if (value == "flex-start" || value == "start") style.alignContent = JustifyAlign::FlexStart;
        else if (value == "flex-end" || value == "end") style.alignContent = JustifyAlign::FlexEnd;
        else if (value == "center") style.alignContent = JustifyAlign::Center;
        else if (value == "stretch") style.alignContent = JustifyAlign::Stretch;
        else if (value == "space-between") style.alignContent = JustifyAlign::SpaceBetween;
        else if (value == "space-around") style.alignContent = JustifyAlign::SpaceAround;
    }
    else if (property == "align-self") {
        if (value == "auto") style.alignSelf = JustifyAlign::Auto;
        else if (value == "flex-start" || value == "start") style.alignSelf = JustifyAlign::Start;
        else if (value == "flex-end" || value == "end") style.alignSelf = JustifyAlign::End;
        else if (value == "center") style.alignSelf = JustifyAlign::Center;
        else if (value == "stretch") style.alignSelf = JustifyAlign::Stretch;
        else if (value == "baseline") style.alignSelf = JustifyAlign::Baseline;
    }
    else if (property == "flex-grow") {
        // <number [0,∞]>, also as a math function
        if (float grow = 0; readNumberValue(value, lengthContext_, grow)) {
            if (grow >= 0 || isCSSMathFunction(value)) style.flexGrow = std::max(grow, 0.0f);
        }
    }
    else if (property == "flex-shrink") {
        if (float shrink = 0; readNumberValue(value, lengthContext_, shrink)) {
            if (shrink >= 0 || isCSSMathFunction(value)) style.flexShrink = std::max(shrink, 0.0f);
        }
    }
    else if (property == "flex-basis") { setLength(style.flexBasis, value); }
    else if (property == "flex") {
        // none | [ <flex-grow> <flex-shrink>? || <flex-basis> ] (CSS Flexbox
        // §7.1.1): an omitted shrink is 1, an omitted basis 0 when a grow
        // factor is given, and a lone basis means 1 1 <basis>. A third
        // unitless 0 after two numbers is the basis.
        std::string v = lowerAscii(value);
        if (v == "none") { style.flexGrow = 0; style.flexShrink = 0; style.flexBasis = CSSLength::auto_(); }
        else if (v == "auto") { style.flexGrow = 1; style.flexShrink = 1; style.flexBasis = CSSLength::auto_(); }
        else if (v == "initial") { style.flexGrow = 0; style.flexShrink = 1; style.flexBasis = CSSLength::auto_(); }
        else {
            auto isNumber = [](const std::string& t) {
                if (t.empty()) return false;
                char* end = nullptr;
                std::strtod(t.c_str(), &end);
                return end && *end == '\0';
            };
            std::vector<float> numbers;
            std::string basis;
            bool valid = true;
            bool previousWasNumber = false;
            for (const std::string& part : splitValues(v)) {
                bool number = isNumber(part);
                if (number && numbers.size() == 2 && basis.empty() && std::strtof(part.c_str(), nullptr) == 0) {
                    basis = "0px";
                } else if (number && (numbers.empty() || (numbers.size() == 1 && previousWasNumber))) {
                    numbers.push_back(std::strtof(part.c_str(), nullptr));
                } else if (!number && basis.empty()) {
                    basis = part;
                } else {
                    valid = false;
                }
                previousWasNumber = number;
            }
            if (valid && (!numbers.empty() || !basis.empty())) {
                style.flexGrow = numbers.empty() ? 1.0f : numbers[0];
                style.flexShrink = numbers.size() > 1 ? numbers[1] : 1.0f;
                // (an omitted basis is 0%, not 0px: `content` in a column of auto height)
                if (basis.empty()) style.flexBasis = CSSLength::percent(0);
                else if (basis == "auto" || basis == "content") style.flexBasis = CSSLength::auto_();
                else style.flexBasis = parseLength(basis);
            }
        }
    }
    else if (property == "order") {
        // <integer>; a math function is rounded to the nearest one
        if (float order = 0; isCSSMathFunction(value)) {
            if (readNumberValue(value, lengthContext_, order))
                style.order = static_cast<int>(std::lround(std::clamp(order, -2147483000.0f, 2147483000.0f)));
        } else {
            try { style.order = std::stoi(value); } catch (...) {}
        }
    }
    else if (property == "gap" || property == "grid-gap") {
        // gap: <row-gap> [<column-gap>]
        auto parts = splitValues(value);
        style.gap = parseLength(parts.empty() ? value : parts[0]);
        style.rowGap = style.gap;
        style.columnGap = parts.size() > 1 ? parseLength(parts[1]) : style.gap;
    }
    else if (property == "row-gap" || property == "grid-row-gap") { setLength(style.rowGap, value); }
    else if (property == "column-gap" || property == "grid-column-gap") { setLength(style.columnGap, value); }

    // =====================================================================
    // Grid
    // =====================================================================
    else if (property == "grid-template-columns") { style.gridTemplateColumns = absoluteGridTracks(value, rootFontSize_); }
    else if (property == "grid-template-rows") { style.gridTemplateRows = absoluteGridTracks(value, rootFontSize_); }
    else if (property == "grid-template-areas") { style.gridTemplateAreas = value; }
    else if (property == "grid-template" || property == "grid") {
        // none | <rows> / <columns> | [ "areas" <row size>? ]+ [ / <columns> ]?,
        // and for grid also auto-flow on either side of the slash (§7.4, §7.8)
        std::string rows, columns, areas, autoRows, autoColumns;
        const bool slash = splitGridSlash(value, rows, columns);
        bool flowColumn = false, dense = false, valid = slash;
        // "auto-flow dense? <tracks>?": true when this side has it
        auto autoFlow = [&](std::string& side, std::string& tracks) {
            std::istringstream words(side);
            std::string word, rest;
            bool flow = false, packed = false;
            while (words >> word) {
                if (word == "auto-flow") flow = true;
                else if (word == "dense") packed = true;
                else rest += word + " ";
            }
            if (!flow) return false;
            dense = packed;
            tracks = trimGridText(rest);
            side.clear();
            return true;
        };
        if (rows.find_first_of("\"'") != std::string::npos) {
            const std::string head = rows;
            splitGridStrings(head, areas, rows);
            valid = true;
        } else if (value == "none") {
            rows.clear();
            valid = true;
        } else if (property == "grid" && !autoFlow(rows, autoRows)) {
            flowColumn = autoFlow(columns, autoColumns);
        }
        if (valid) {
            style.gridTemplateRows = absoluteGridTracks(rows, rootFontSize_);
            style.gridTemplateColumns = absoluteGridTracks(columns, rootFontSize_);
            style.gridTemplateAreas = areas;
            if (property == "grid") {
                style.gridAutoRows = absoluteGridTracks(autoRows, rootFontSize_);
                style.gridAutoColumns = absoluteGridTracks(autoColumns, rootFontSize_);
                style.gridAutoFlowColumn = flowColumn;
                style.gridAutoFlowDense = dense;
            }
        }
    }
    else if (property == "grid-auto-columns") { style.gridAutoColumns = absoluteGridTracks(value, rootFontSize_); }
    else if (property == "grid-auto-rows") { style.gridAutoRows = absoluteGridTracks(value, rootFontSize_); }
    else if (property == "grid-auto-flow") {
        style.gridAutoFlowColumn = value.find("column") != std::string::npos;
        style.gridAutoFlowDense = value.find("dense") != std::string::npos;
    }
    else if (property == "grid-column-start") { style.gridColumnStart = value; }
    else if (property == "grid-column-end") { style.gridColumnEnd = value; }
    else if (property == "grid-row-start") { style.gridRowStart = value; }
    else if (property == "grid-row-end") { style.gridRowEnd = value; }
    else if (property == "grid-column" || property == "grid-row") {
        std::string start, end;
        splitGridLine(value, start, end);
        if (property == "grid-column") { style.gridColumnStart = start; style.gridColumnEnd = end; }
        else { style.gridRowStart = start; style.gridRowEnd = end; }
    }
    else if (property == "grid-area") {
        // row-start / column-start / row-end / column-end; a missing line
        // repeats a name given before it, or is auto
        std::vector<std::string> lines;
        size_t from = 0;
        for (;;) {
            size_t slash = value.find('/', from);
            lines.push_back(trimGridText(value.substr(from, slash == std::string::npos ? std::string::npos : slash - from)));
            if (slash == std::string::npos) break;
            from = slash + 1;
        }
        auto fallback = [&](size_t i, size_t from) {
            if (i < lines.size()) return lines[i];
            return isGridIdent(lines[from]) ? lines[from] : std::string("auto");
        };
        style.gridRowStart = lines[0];
        style.gridColumnStart = fallback(1, 0);
        style.gridRowEnd = fallback(2, 0);
        style.gridColumnEnd = lines.size() > 3 ? lines[3] : (lines.size() > 1 ? fallback(3, 1) : fallback(3, 0));
    }
    else if (property == "justify-items") { style.justifyItems = parseSelfAlign(value, JustifyAlign::Stretch); }
    else if (property == "justify-self") { style.justifySelf = parseSelfAlign(value, JustifyAlign::Auto); }
    else if (property == "place-self") {
        auto parts = splitValues(value);
        if (!parts.empty()) {
            style.alignSelf = parseSelfAlign(parts[0], JustifyAlign::Auto);
            style.justifySelf = parseSelfAlign(parts.size() > 1 ? parts[1] : parts[0], JustifyAlign::Auto);
        }
    }

    // =====================================================================
    // Background & Visual
    // =====================================================================
    else if (property == "background-color") {
        if (CSSColor::tryParse(value, style.backgroundColor)) style.backgroundCurrentColor = isCurrentColorKeyword(value);
    }
    else if (property == "background-image") { style.backgroundImage = value; }
    else if (property == "background-size") { style.backgroundSize = value; }
    else if (property == "background-position") { style.backgroundPosition = value; }
    else if (property == "background-repeat") { style.backgroundRepeat = value; }
    else if (property == "mask-image" || property == "-webkit-mask-image") { style.maskImage = value; }
    else if (property == "mask-size" || property == "-webkit-mask-size") { style.maskSize = value; }
    else if (property == "mask-position" || property == "-webkit-mask-position") { style.maskPosition = value; }
    else if (property == "mask-repeat" || property == "-webkit-mask-repeat") { style.maskRepeat = value; }
    else if ((property == "mask" || property == "-webkit-mask") && value != "inherit" && value != "initial" &&
             value != "unset") {
        // One layer: image, repeat, position [/ size]; the rest (mode,
        // origin, clip, composite) is not used
        style.maskImage.clear();
        style.maskRepeat = "repeat";
        style.maskPosition.clear();
        style.maskSize.clear();
        std::vector<std::string> tokens;
        std::string cur;
        int depth = 0;
        for (char c : value) {
            if (c == '(') depth++;
            if (c == ')') depth--;
            if (depth == 0 && (c == ' ' || c == '/')) {
                if (!cur.empty()) tokens.push_back(cur);
                cur.clear();
                if (c == '/') tokens.push_back("/");
                continue;
            }
            cur += c;
        }
        if (!cur.empty()) tokens.push_back(cur);
        bool afterSlash = false;
        static const std::unordered_set<std::string> kRepeat = {"repeat", "no-repeat", "repeat-x", "repeat-y", "space", "round"};
        static const std::unordered_set<std::string> kIgnored = {"alpha", "luminance", "match-source", "add", "subtract",
            "intersect", "exclude", "border-box", "padding-box", "content-box", "margin-box", "fill-box",
            "stroke-box", "view-box", "no-clip"};
        for (const std::string& t : tokens) {
            if (t == "/") { afterSlash = true; continue; }
            if (t.find("url(") == 0 || t.find("gradient(") != std::string::npos || t == "none") {
                style.maskImage = t;
            } else if (kRepeat.count(t)) {
                style.maskRepeat = style.maskRepeat == "repeat" ? t : style.maskRepeat + " " + t;
            } else if (kIgnored.count(t)) {
                continue;
            } else if (afterSlash) {
                style.maskSize += (style.maskSize.empty() ? "" : " ") + t;
            } else {
                style.maskPosition += (style.maskPosition.empty() ? "" : " ") + t;
            }
        }
    }
    else if (property == "background" && value != "inherit" && value != "initial" && value != "unset") {
        // Shorthand (CSS Backgrounds 3 §3.10): comma-separated layers, each
        // image, repeat, position [/ size], origin and clip in any order;
        // the colour belongs to the last layer; unset parts reset
        style.backgroundImage.clear();
        style.backgroundColor = CSSColor::transparent();
        style.backgroundCurrentColor = false;
        style.backgroundRepeat = "repeat";
        style.backgroundPosition.clear();
        style.backgroundSize.clear();
        style.backgroundClipText = false;
        style.backgroundClip.clear();
        style.backgroundOrigin.clear();
        std::vector<std::string> layerTexts;
        {
            std::string layer;
            int depth = 0;
            for (char c : value) {
                if (c == '(') depth++;
                else if (c == ')') depth--;
                if (c == ',' && depth == 0) {
                    layerTexts.push_back(layer);
                    layer.clear();
                } else {
                    layer += c;
                }
            }
            layerTexts.push_back(layer);
        }
        struct Layer {
            std::string image, repeat, position, size, origin, clip;
        };
        std::vector<Layer> layers;
        bool anyImage = false, anyPosition = false, anySize = false, anyRepeat = false, anyBox = false;
        for (size_t index = 0; index < layerTexts.size(); index++) {
            const bool last = index + 1 == layerTexts.size();
            std::vector<std::string> tokens;
            std::string token;
            int depth = 0;
            for (char c : layerTexts[index]) {
                if (c == '(') depth++;
                if (c == ')') depth--;
                if (depth == 0 && (std::isspace((unsigned char)c) || c == '/')) {
                    if (!token.empty()) tokens.push_back(token);
                    token.clear();
                    if (c == '/') tokens.push_back("/");
                    continue;
                }
                token += c;
            }
            if (!token.empty()) tokens.push_back(token);
            Layer layer;
            bool inSize = false;
            for (const std::string& t : tokens) {
                std::string lower = t;
                std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
                bool isNumber = !t.empty() && (std::isdigit((unsigned char)t[0]) || t[0] == '-' || t[0] == '.' ||
                                               t[0] == '+' || isCSSMathFunction(t));
                if (t == "/") { inSize = true; continue; }
                if (lower.compare(0, 4, "url(") == 0 || lower.find("gradient(") != std::string::npos ||
                    lower.compare(0, 10, "image-set(") == 0) {
                    layer.image = t;
                } else if (lower == "repeat" || lower == "no-repeat" || lower == "repeat-x" || lower == "repeat-y" ||
                           lower == "space" || lower == "round") {
                    layer.repeat += (layer.repeat.empty() ? "" : " ") + lower;
                } else if (inSize && (isNumber || lower == "auto" || lower == "cover" || lower == "contain")) {
                    layer.size += (layer.size.empty() ? "" : " ") + lower;
                } else if (isNumber || lower == "left" || lower == "right" || lower == "top" || lower == "bottom" ||
                           lower == "center") {
                    inSize = false;
                    layer.position += (layer.position.empty() ? "" : " ") + lower;
                } else if (lower == "border-box" || lower == "padding-box" || lower == "content-box") {
                    // One box is both origin and clip; of two the first is the origin
                    if (layer.origin.empty()) layer.origin = layer.clip = lower;
                    else layer.clip = lower;
                } else if (lower == "text") {
                    style.backgroundClipText = true;
                } else if (lower == "none" || lower == "scroll" || lower == "fixed" || lower == "local") {
                    // image none, attachment: not used
                } else if (last) {
                    if (CSSColor::tryParse(t, style.backgroundColor)) style.backgroundCurrentColor = isCurrentColorKeyword(t);
                }
            }
            anyImage = anyImage || !layer.image.empty();
            anyPosition = anyPosition || !layer.position.empty();
            anySize = anySize || !layer.size.empty();
            anyRepeat = anyRepeat || !layer.repeat.empty();
            anyBox = anyBox || !layer.origin.empty();
            layers.push_back(std::move(layer));
        }
        // The longhands as comma lists, one entry a layer (a part no layer
        // sets stays at its initial value)
        auto list = [&](std::string Layer::* field, const char* initial) {
            std::string out;
            for (size_t i = 0; i < layers.size(); i++) {
                if (i) out += ", ";
                out += (layers[i].*field).empty() ? std::string(initial) : layers[i].*field;
            }
            return out;
        };
        if (anyImage) style.backgroundImage = list(&Layer::image, "none");
        if (anyPosition) style.backgroundPosition = list(&Layer::position, "0% 0%");
        if (anySize) style.backgroundSize = list(&Layer::size, "auto");
        if (anyRepeat) style.backgroundRepeat = list(&Layer::repeat, "repeat");
        if (anyBox) {
            style.backgroundOrigin = list(&Layer::origin, "padding-box");
            style.backgroundClip = list(&Layer::clip, "border-box");
        }
    }
    else if (property == "opacity") {
        // <number> | <percentage> (CSS Color 4 §3.2: "50%" is 0.5), or a
        // math function of either; clamped to [0, 1]
        float alpha = 0;
        bool ok = false;
        if (isCSSMathFunction(value)) {
            CSSMathValue math;
            if (evaluateCSSMath(value, lengthContext_, math)) {
                if (math.isNumber) { alpha = math.number; ok = true; }
                else if (math.length.unit == CSSLength::Unit::Percent && math.length.pxOffset == 0 &&
                         math.length.math == 0) { alpha = math.length.value / 100.0f; ok = true; }
            }
        } else {
            const char* begin = value.c_str();
            char* end = nullptr;
            alpha = std::strtof(begin, &end);
            if (end != begin) {
                while (*end == ' ' || *end == '\t') end++;
                if (*end == '%' && end[1] == '\0') { alpha /= 100.0f; ok = true; }
                else ok = *end == '\0';
            }
        }
        if (ok && std::isfinite(alpha)) style.opacity = std::clamp(alpha, 0.0f, 1.0f);
    }
    else if (property == "box-shadow") { style.boxShadow = value; }
    else if (property == "background-clip" || property == "-webkit-background-clip" ||
             property == "background-origin") {
        // A comma list of boxes, one a layer; kept only when some layer
        // differs from the initial value. background-clip: text (in any
        // layer) paints the background through the glyphs.
        const bool clip = property != "background-origin";
        const char* initial = clip ? "border-box" : "padding-box";
        std::string list;
        bool text = false, other = false, valid = true;
        std::string word;
        auto flush = [&] {
            if (word == "text" && clip) { text = true; word = initial; }
            if (word != "border-box" && word != "padding-box" && word != "content-box") valid = false;
            if (word != initial) other = true;
            list += (list.empty() ? "" : ", ") + word;
            word.clear();
        };
        for (char c : value) {
            if (c == ',') flush();
            else if (!std::isspace((unsigned char)c)) word += (char)std::tolower((unsigned char)c);
        }
        flush();
        if (!valid) return;
        if (clip) {
            style.backgroundClipText = text;
            style.backgroundClip = other ? list : std::string();
        } else {
            style.backgroundOrigin = other ? list : std::string();
        }
    }
    else if (property == "-webkit-text-fill-color") {
        std::string v = value;
        std::transform(v.begin(), v.end(), v.begin(), ::tolower);
        style.hasTextFillColor = v != "currentcolor";
        if (style.hasTextFillColor) style.textFillColor = CSSColor::parse(v);
    }
    else if (property == "-webkit-text-stroke-width" || property == "-webkit-text-stroke-color" ||
             property == "-webkit-text-stroke") {
        // <line-width> || <color> (Compatibility §7.2); thin/medium/thick
        // are 1/3/5px
        auto applyWidth = [&](const std::string& token) {
            std::string t = token;
            std::transform(t.begin(), t.end(), t.begin(), ::tolower);
            if (t == "thin") { style.textStrokeWidth = 1; return true; }
            if (t == "medium") { style.textStrokeWidth = 3; return true; }
            if (t == "thick") { style.textStrokeWidth = 5; return true; }
            if (t.empty() || !(std::isdigit((unsigned char)t[0]) || t[0] == '.')) return false;
            CSSLength len = parseLength(t);
            if (len.isAuto()) return false;
            style.textStrokeWidth = std::max(0.0f, len.toPx(style.fontSize, rootFontSize_, lengthContext_.viewportWidth,
                                                            lengthContext_.viewportHeight, 0));
            return true;
        };
        auto applyColor = [&](const std::string& token) {
            std::string t = token;
            std::transform(t.begin(), t.end(), t.begin(), ::tolower);
            style.hasTextStrokeColor = t != "currentcolor";
            if (style.hasTextStrokeColor) style.textStrokeColor = CSSColor::parse(t);
        };
        if (property == "-webkit-text-stroke-width") applyWidth(value);
        else if (property == "-webkit-text-stroke-color") applyColor(value);
        else {
            style.textStrokeWidth = 0;
            style.hasTextStrokeColor = false;
            for (const auto& part : splitValues(value)) {
                if (!applyWidth(part)) applyColor(part);
            }
        }
    }
    else if (property == "transform") { style.transform = value; }
    else if (property == "transform-origin") { style.transformOrigin = value; }
    else if (property == "translate") { style.translate = value; }
    else if (property == "rotate") { style.rotate = cssComputedMath(property, value); }
    else if (property == "scale") { style.scale = cssComputedMath(property, value); }
    else if (property == "transition") {
        style.transition = value;
        setTransitionShorthand(style, cssComputedMath(property, value));
    }
    else if (property == "transition-property") { style.transitionProperty = value; }
    else if (property == "transition-duration") { style.transitionDuration = cssComputedMath(property, value); }
    else if (property == "transition-delay") { style.transitionDelay = cssComputedMath(property, value); }
    else if (property == "transition-timing-function") { style.transitionTimingFunction = value; }
    else if (property == "animation-timing-function") { style.animationTimingFunction = value; }
    else if (property == "animation-play-state") { style.animationPlayState = value; }
    else if (property == "animation") {
        style.animation = value;
        setAnimationShorthand(style, cssComputedMath(property, value));
    }
    else if (property == "animation-name") { style.animationName = value; }
    else if (property == "animation-duration") { style.animationDuration = cssComputedMath(property, value); }
    else if (property == "animation-delay") { style.animationDelay = cssComputedMath(property, value); }
    else if (property == "animation-iteration-count") { style.animationIterationCount = value; }
    else if (property == "animation-direction") { style.animationDirection = value; }
    else if (property == "animation-fill-mode") { style.animationFillMode = value; }
    else if (property == "filter") { if (isFilterValue(value)) style.filter = value; }

    // =====================================================================
    // Overflow & Box
    // =====================================================================
    else if (property == "overflow" || property == "overflow-x" || property == "overflow-y") {
        auto keyword = [](const std::string& v) {
            if (v == "hidden") return OverflowValue::Hidden;
            if (v == "scroll") return OverflowValue::Scroll;
            if (v == "auto" || v == "overlay") return OverflowValue::Auto;
            if (v == "clip") return OverflowValue::Clip;
            return OverflowValue::Visible;
        };
        if (property == "overflow-x") style.overflowX = keyword(value);
        else if (property == "overflow-y") style.overflowY = keyword(value);
        else {
            // One value for both axes, or "x y" (CSS Overflow 3, 3.1)
            std::istringstream in(value);
            std::string first, second;
            in >> first >> second;
            style.overflowX = keyword(first);
            style.overflowY = second.empty() ? style.overflowX : keyword(second);
        }
    }
    else if (property == "box-sizing") {
        if (value == "border-box") style.boxSizing = BoxSizing::BorderBox;
        else style.boxSizing = BoxSizing::ContentBox;
    }
    else if (property == "clip") {
        // rect(t, r, b, l), commas optional (CSS 2.1 §11.1.2); auto: none.
        // The old way to hide a skip link: clip: rect(1px, 1px, 1px, 1px)
        style.hasClipRect = false;
        std::string v = value;
        for (char& c : v) c = char(std::tolower(static_cast<unsigned char>(c)));
        while (!v.empty() && std::isspace(static_cast<unsigned char>(v.back()))) v.pop_back();
        if (v.rfind("rect(", 0) == 0 && v.back() == ')') {
            std::string inner = v.substr(5, v.size() - 6);
            for (char& c : inner) if (c == ',') c = ' ';
            std::istringstream in(inner);
            std::vector<std::string> parts;
            for (std::string part; in >> part;) parts.push_back(part);
            if (parts.size() == 4) {
                CSSLength* edges[4] = {&style.clipTop, &style.clipRight, &style.clipBottom, &style.clipLeft};
                for (int i = 0; i < 4; i++) *edges[i] = parts[i] == "auto" ? CSSLength::auto_() : parseLength(parts[i]);
                style.hasClipRect = true;
            }
        }
    }
    else if (property == "visibility") {
        if (value == "hidden") style.visibility = Visibility::Hidden;
        else if (value == "collapse") style.visibility = Visibility::Collapse;
        else style.visibility = Visibility::Visible;
    }
    else if (property == "cursor") { style.cursor = value; }
    else if (property == "pointer-events") { style.pointerEvents = value; }
    // SVG fill (SVG 2 §13.4): an inline <svg> is painted with the value its
    // root computes to (icons take their colour from `fill: currentcolor` on
    // the <svg> or on an element around it). The computed value is none,
    // currentcolor (each element resolves it against its own color), a
    // url() reference as written, or the colour; anything else is no paint
    // and the declaration is passed over.
    else if (property == "fill") {
        const size_t first = value.find_first_not_of(" \t\r\n\f");
        const size_t last = value.find_last_not_of(" \t\r\n\f");
        const std::string paint = first == std::string::npos ? std::string() : value.substr(first, last - first + 1);
        const std::string keyword = lowerAscii(paint);
        CSSColor c;
        if (keyword == "none" || keyword == "currentcolor") {
            style.fill = keyword;
        } else if (keyword.rfind("url(", 0) == 0) {
            style.fill = paint;
        } else if (CSSColor::tryParse(paint, c)) {
            char text[64];
            if (c.a == 255) std::snprintf(text, sizeof text, "rgb(%d, %d, %d)", c.r, c.g, c.b);
            else std::snprintf(text, sizeof text, "rgba(%d, %d, %d, %.3g)", c.r, c.g, c.b, c.a / 255.0);
            style.fill = text;
        }
    }
    // The other SVG painting properties (SVG 2 §13): stroke and its
    // geometry, the two opacities, fill-rule. An inline <svg>'s shapes are
    // drawn with what they compute to (svg_inline.hpp); an invalid value
    // leaves the property as it was.
    else if (std::string CSSComputedStyle::SvgPaint::* svgField = svgPaintField(property)) {
        const std::string checked = property == "stroke" ? svgPaintValue(value)
                                                         : svgPaintPropertyValue(property, value);
        if (!checked.empty()) setSvgPaint(style, svgField, checked);
    }
    else if (std::string CSSComputedStyle::Effects::* effect = effectField(property)) {
        const std::string checked = effectValue(property, value);
        if (!checked.empty()) setEffect(style, effect, checked);
    }

    // =====================================================================
    // Tailwind / Modern CSS Properties
    // =====================================================================
    else if (property == "text-overflow") { style.textOverflow = value; }
    else if (property == "object-fit") { style.objectFit = value; }
    else if (property == "object-position") { style.objectPosition = value; }
    else if (property == "scrollbar-width") {
        if (value == "auto" || value == "thin" || value == "none") style.scrollbarWidth = value;
    }
    else if (property == "aspect-ratio") { style.aspectRatio = value; }
    else if (property == "backdrop-filter" || property == "-webkit-backdrop-filter") {
        if (isFilterValue(value)) style.backdropFilter = value;
    }
    else if (property == "place-items") {
        // <align-items> [<justify-items>]
        style.placeItems = value;
        auto parts = splitValues(value);
        if (!parts.empty()) {
            style.alignItems = parseSelfAlign(parts[0], JustifyAlign::Stretch);
            style.justifyItems = parseSelfAlign(parts.size() > 1 ? parts[1] : parts[0], JustifyAlign::Stretch);
        }
    }
    else if (property == "place-content") {
        // <align-content> [<justify-content>]
        style.placeContent = value;
        auto parts = splitValues(value);
        if (!parts.empty()) {
            applyProperty(style, "align-content", parts[0], parentStyle);
            applyProperty(style, "justify-content", parts.size() > 1 ? parts[1] : parts[0], parentStyle);
        }
    }
    else if (property == "isolation") { style.isolation = value; }
    else if (property == "container-type") { style.containerType = value; }
    else if (property == "container-name") { style.containerName = value; }
    else if (property == "container") {  // <name> [/ <type>]
        size_t slash = value.find('/');
        auto parts = splitValues(value.substr(0, slash));
        auto type = slash == std::string::npos ? std::vector<std::string>{} : splitValues(value.substr(slash + 1));
        style.containerType = type.empty() ? "normal" : type[0];
        style.containerName = parts.empty() ? "none" : parts[0];
        for (size_t i = 1; i < parts.size(); i++) style.containerName += " " + parts[i];
    }
    else if (property == "mix-blend-mode") { style.mixBlendMode = value; }
    else if (property == "will-change") { style.willChange = value; }
    else if (property == "contain") { style.contain = value; }
    else if (property == "perspective" || property == "-webkit-perspective") { style.perspective = value; }
    else if (property == "direction") {
        if (value == "rtl") style.rtl = true;
        else if (value == "ltr") style.rtl = false;
    }
    else if (property == "unicode-bidi") {
        // Embedding, isolating and overriding all give the box's text an
        // order of its own here
        if (value == "normal") style.bidiIsolate = false;
        else if (value == "embed" || value == "isolate" || value == "bidi-override" || value == "isolate-override" ||
                 value == "plaintext" || value == "-webkit-isolate")
            style.bidiIsolate = true;
    }
    else if (property == "content") {
        // <content-list> [ / <alt text> ]? (CSS Content 3 §2): the part after
        // the slash is for assistive technology and generates nothing
        size_t slash = std::string::npos;
        int depth = 0;
        char quote = 0;
        for (size_t i = 0; i < value.size(); i++) {
            const char c = value[i];
            if (quote) {
                if (c == '\\') i++;
                else if (c == quote) quote = 0;
            } else if (c == '"' || c == '\'') {
                quote = c;
            } else if (c == '(') {
                depth++;
            } else if (c == ')') {
                depth--;
            } else if (c == '/' && depth == 0) {
                slash = i;
                break;
            }
        }
        if (slash == std::string::npos) {
            style.content = value;
        } else {
            std::string list = value.substr(0, slash);
            while (!list.empty() && std::isspace(static_cast<unsigned char>(list.back()))) list.pop_back();
            if (!list.empty()) style.content = list;
        }
    }
    else if (property == "user-select" || property == "-webkit-user-select") {
        style.userSelect = value;
    }
    else if (property == "appearance" || property == "-webkit-appearance") {
        style.appearance = value;
    }
    else if (property == "outline") {
        // Width, style and colour in any order; omitted parts take their
        // initial values: medium, none, currentColor (CSS UI 4 §5.1)
        float width = 3;
        std::string outlineStyle = "none";
        CSSColor color;
        bool current = true;
        for (const std::string& token : splitValues(value)) {
            BorderStyle b;
            const std::string t = lowerAscii(token);
            if (t == "auto" || parseBorderStyle(t, b)) { outlineStyle = t; continue; }
            if (lineWidth(style, t, width)) continue;
            if (t == "invert") continue;
            if (!CSSColor::tryParse(t, color)) return;
            current = isCurrentColorKeyword(t);
        }
        style.outlineCurrentColor = current;
        style.outlineWidth = width;
        style.outlineStyle = outlineStyle;
        style.outlineColor = color;
    }
    else if (property == "outline-width") { lineWidth(style, value, style.outlineWidth); }
    else if (property == "outline-color") {
        if (CSSColor::tryParse(value, style.outlineColor)) style.outlineCurrentColor = isCurrentColorKeyword(value);
    }
    else if (property == "outline-style") {
        std::string t = value;
        std::transform(t.begin(), t.end(), t.begin(), ::tolower);
        style.outlineStyle = t;
    }
    else if (property == "outline-offset") {
        CSSLength len = parseLength(value);
        if (!len.isAuto()) style.outlineOffset = len.toPx(style.fontSize, rootFontSize_, lengthContext_.viewportWidth, lengthContext_.viewportHeight, 0);
    }
}

// ============================================================================
// Value Parsing
// ============================================================================

CSSLength StyleResolver::parseLength(const std::string& value) {
    // Every unit, scientific notation and the math functions (calc(),
    // min(), max(), clamp()) live in CSSLength::parse; the context carries
    // the element's font size and the viewport for their em/vw terms
    CSSLength len = CSSLength::parse(value, lengthContext_);
    // rem is absolute once the root's font size is known: computed as px,
    // so layout never resolves it against a default
    if (len.unit == CSSLength::Unit::Rem) len = CSSLength::px(len.value * rootFontSize_);
    return len;
}

// A <line-width>: thin, medium, thick or a length (not a percentage)
bool StyleResolver::lineWidth(const CSSComputedStyle& style, const std::string& value, float& out) {
    const std::string v = lowerAscii(value);
    if (v == "thin") { out = 1; return true; }
    if (v == "medium") { out = 3; return true; }
    if (v == "thick") { out = 5; return true; }
    if (v.empty() || !(std::isdigit(static_cast<unsigned char>(v[0])) || v[0] == '.' || v[0] == '+' || v.find('(') != std::string::npos))
        return false;
    if (CSSColor::isValid(v)) return false;  // rgb(...)
    const CSSLength length = parseLength(v);
    if (length.isAuto() || length.unit == CSSLength::Unit::Percent) return false;
    out = std::max(0.0f, length.toPx(style.fontSize, rootFontSize_, lengthContext_.viewportWidth, lengthContext_.viewportHeight, 0));
    return true;
}

void StyleResolver::setLength(CSSLength& length, const std::string& value) {
    const std::string keyword = lowerAscii(value);
    if (keyword == "auto" || keyword == "none") {
        length = CSSLength::auto_();
    } else if (keyword == "normal") {
        length = CSSLength();
    } else {
        // What is no length is an invalid declaration: the value before it stays
        CSSLength parsed = parseLength(value);
        if (!parsed.isAuto() || parsed.isSizingKeyword()) length = parsed;
    }
}

CSSColor StyleResolver::parseColor(const std::string& value) {
    return CSSColor::parse(value);
}


const CSSKeyframesRule* StyleResolver::findKeyframes(const std::string& name) const {
    // The last rule of that name wins (CSS Animations 1 §3)
    const CSSKeyframesRule* found = nullptr;
    for (const auto& entry : stylesheets_) {
        CSSRuleList* rules = entry.sheet ? entry.sheet->cssRules() : nullptr;
        for (size_t i = 0; rules && i < rules->length(); i++) {
            auto* keyframes = dynamic_cast<const CSSKeyframesRule*>(rules->item(i));
            if (keyframes && keyframes->name() == name) found = keyframes;
        }
    }
    return found;
}

std::vector<const CSSStyleDeclaration*> StyleResolver::animationEndStates(const CSSComputedStyle& style) const {
    std::vector<const CSSStyleDeclaration*> frames;
    if (style.animationName.empty()) return frames;
    const auto names = splitCommaList(style.animationName);
    const auto fills = splitCommaList(style.animationFillMode);
    const auto counts = splitCommaList(style.animationIterationCount);
    const auto directions = splitCommaList(style.animationDirection);
    // A shorter list repeats to the length of animation-name (§4.2)
    auto at = [](const std::vector<std::string>& list, size_t i, const char* initial) {
        if (list.empty() || (list.size() == 1 && list[0].empty())) return std::string(initial);
        return lowerAscii(list[i % list.size()]);
    };
    for (size_t i = 0; i < names.size(); i++) {
        const std::string& name = names[i];
        if (name.empty() || lowerAscii(name) == "none") continue;
        std::string fill = at(fills, i, "none");
        if (fill != "forwards" && fill != "both") continue;
        std::string count = at(counts, i, "1");
        if (count == "infinite") continue;   // never ends
        char* end = nullptr;
        double iterations = std::strtod(count.c_str(), &end);
        if (!end || *end != '\0' || !(iterations >= 0) || !std::isfinite(iterations)) iterations = 1;
        // The direction of the last iteration decides which end it stops at
        // (§4.6); a zero count stops at the start of the first. A fractional
        // count stops at the nearest end of its last iteration.
        const std::string direction = at(directions, i, "normal");
        const long last = iterations > 0 ? static_cast<long>(std::ceil(iterations)) - 1 : 0;
        bool forwardIteration = direction == "normal" || (direction == "alternate" && last % 2 == 0) ||
                                (direction == "alternate-reverse" && last % 2 == 1);
        float progress = iterations > 0 ? 1.0f : 0.0f;
        float offset = forwardIteration ? progress : 1.0f - progress;
        const CSSKeyframesRule* keyframes = findKeyframes(name);
        CSSRuleList* list = keyframes ? keyframes->cssRules() : nullptr;
        for (size_t k = 0; list && k < list->length(); k++) {
            auto* frame = dynamic_cast<const CSSKeyframeRule*>(list->item(k));
            if (!frame || !frame->style()) continue;
            for (float o : frame->offsets()) {
                if (std::fabs(o - offset) < 1e-4f) {
                    frames.push_back(frame->style());
                    break;
                }
            }
        }
    }
    return frames;
}

} // namespace Zepra::WebCore
