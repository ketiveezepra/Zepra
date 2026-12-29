// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file computed_style_values.cpp
 * @brief Computed styles as property/value strings (see computed_style_values.hpp)
 */

#include "css/computed_style_values.hpp"
#include "browser/box_shadow.h"
#include "browser/box_transform.h"
#include "browser/css_filter.h"
#include "css/css_value_text.hpp"
#include "css/media_query.hpp"

#include <cctype>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace Zepra::WebCore {

std::string computedNumberText(float v) {
    char buf[48];
    if (std::fabs(v) >= 1e6f) std::snprintf(buf, sizeof buf, "%.0f", v);
    else if (std::fabs(v) < 1e-6f) return "0";
    else std::snprintf(buf, sizeof buf, "%.6g", v);
    return buf;
}

std::string formatComputedNumber(float v) {
    char buf[32];
    if (std::fabs(v - std::round(v)) < 0.05f) std::snprintf(buf, sizeof buf, "%d", (int)std::lround(v));
    else std::snprintf(buf, sizeof buf, "%.1f", v);
    return buf;
}

namespace {

const char* sizingKeyword(const CSSLength& l) {
    switch (l.unit) {
        case CSSLength::Unit::MinContent: return "min-content";
        case CSSLength::Unit::MaxContent: return "max-content";
        case CSSLength::Unit::FitContent: return "fit-content";
        default: return "stretch";
    }
}

// A list of <time>s in seconds ("300ms, 1S" -> "0.3s, 1s"); empty: 0s
std::string timeListStr(const std::string& list) {
    std::string out;
    for (size_t at = 0; at <= list.size();) {
        const size_t comma = std::min(list.find(',', at), list.size());
        std::string item = list.substr(at, comma - at);
        at = comma + 1;
        const size_t first = item.find_first_not_of(" \t\r\n\f");
        item = first == std::string::npos ? std::string() : item.substr(first, item.find_last_not_of(" \t\r\n\f") - first + 1);
        char* end = nullptr;
        double seconds = std::strtod(item.c_str(), &end);
        std::string unit = end ? end : "";
        for (char& c : unit) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (!out.empty()) out += ", ";
        if (end != item.c_str() && (unit == "s" || unit == "ms")) {
            if (unit == "ms") seconds /= 1000;
            char buf[48];
            std::snprintf(buf, sizeof buf, "%.6gs", seconds);
            out += buf;
        } else {
            out += item.empty() ? "0s" : item;
        }
    }
    return out;
}

std::string lengthStr(const CSSLength& l) {
    if (l.isSizingKeyword()) return sizingKeyword(l);
    if (l.isAuto()) return "auto";
    std::string n = computedNumberText(l.value);
    switch (l.unit) {
        case CSSLength::Unit::Px: return n + "px";
        case CSSLength::Unit::Em: return n + "em";
        case CSSLength::Unit::Rem: return n + "rem";
        case CSSLength::Unit::Ex: return n + "ex";
        case CSSLength::Unit::Ch: return n + "ch";
        case CSSLength::Unit::Vw: return n + "vw";
        case CSSLength::Unit::Vh: return n + "vh";
        case CSSLength::Unit::Vmin: return n + "vmin";
        case CSSLength::Unit::Vmax: return n + "vmax";
        case CSSLength::Unit::Percent: return n + "%";
        case CSSLength::Unit::Fr: return n + "fr";
        case CSSLength::Unit::Cm: return n + "cm";
        case CSSLength::Unit::Mm: return n + "mm";
        case CSSLength::Unit::In: return n + "in";
        case CSSLength::Unit::Pt: return n + "pt";
        case CSSLength::Unit::Pc: return n + "pc";
        default: return n;
    }
}

// Colors resolve to rgb() / rgba() (CSSOM §6.7.2 "serialize a CSS
// component value"): transparent is rgba(0, 0, 0, 0); the alpha has the
// fewest digits (up to 3) within one 8-bit step of the stored value
std::string colorStr(const CSSColor& c) {
    char buf[64];
    if (c.a == 255) {
        std::snprintf(buf, sizeof buf, "rgb(%d, %d, %d)", c.r, c.g, c.b);
        return buf;
    }
    char alpha[16];
    for (int digits = 1; digits <= 3; digits++) {
        std::snprintf(alpha, sizeof alpha, "%.*f", digits, c.a / 255.0);
        if (std::fabs(std::atof(alpha) * 255.0 - c.a) < 1.0) break;
    }
    std::string a = alpha;
    while (a.size() > 1 && a.back() == '0') a.pop_back();
    if (!a.empty() && a.back() == '.') a.pop_back();
    std::snprintf(buf, sizeof buf, "rgba(%d, %d, %d, %s)", c.r, c.g, c.b, a.c_str());
    return buf;
}

// A length as its computed value: font- and viewport-relative units in px
// (percentages and auto stay)
std::string absLengthStr(const CSSLength& l, float fontSize) {
    if (l.isSizingKeyword()) return sizingKeyword(l);
    if (l.isAuto()) return "auto";
    const MediaEnvironment& env = mediaEnvironment();
    float px;
    switch (l.unit) {
        case CSSLength::Unit::Em: px = l.value * fontSize; break;
        case CSSLength::Unit::Rem: px = l.value * 16.0f; break;
        case CSSLength::Unit::Vw: px = l.value * (float)env.width / 100.0f; break;
        case CSSLength::Unit::Vh: px = l.value * (float)env.height / 100.0f; break;
        case CSSLength::Unit::Vmin: px = l.value * (float)std::min(env.width, env.height) / 100.0f; break;
        case CSSLength::Unit::Vmax: px = l.value * (float)std::max(env.width, env.height) / 100.0f; break;
        default: return lengthStr(l);
    }
    return computedNumberText(px) + "px";
}

// One part of a list: tokens split at white space outside brackets
std::vector<std::string> valueTokens(const std::string& value) {
    std::vector<std::string> out;
    std::string token;
    int depth = 0;
    for (char c : value) {
        if (c == '(') depth++;
        else if (c == ')') depth--;
        if (depth == 0 && std::isspace(static_cast<unsigned char>(c))) {
            if (!token.empty()) out.push_back(token);
            token.clear();
        } else {
            token += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
    }
    if (!token.empty()) out.push_back(token);
    return out;
}

// One <position> with its keywords as percentages and its lengths in px:
// "center" is "50% 50%", "right 10px top 1em" is "calc(100% - 10px) 16px"
std::string onePositionText(const std::string& value, float em) {
    const std::vector<std::string> parts = valueTokens(value);
    if (parts.empty() || parts.size() > 4) return value;
    auto horizontal = [](const std::string& t) { return t == "left" || t == "right"; };
    auto vertical = [](const std::string& t) { return t == "top" || t == "bottom"; };
    auto length = [&](const std::string& t) { return isCSSMathFunction(t) ? t : absLengthStr(CSSLength::parse(t), em); };
    auto offset = [&](const std::string& t) -> std::string {
        if (t == "center") return "50%";
        if (t == "left" || t == "top") return "0%";
        if (t == "right" || t == "bottom") return "100%";
        return length(t);
    };
    if (parts.size() <= 2) {
        std::string x = parts[0], y = parts.size() > 1 ? parts[1] : "center";
        if (vertical(x) || horizontal(y)) std::swap(x, y);
        return offset(x) + " " + offset(y);
    }
    // Edges, each with an offset from it (or without one)
    std::string x = "50%", y = "50%";
    for (size_t i = 0; i < parts.size(); i++) {
        const std::string& edge = parts[i];
        if (edge == "center") continue;
        if (!horizontal(edge) && !vertical(edge)) return value;
        std::string at = offset(edge);
        if (i + 1 < parts.size() && !horizontal(parts[i + 1]) && !vertical(parts[i + 1]) && parts[i + 1] != "center") {
            const std::string by = length(parts[++i]);
            const bool opposite = edge == "right" || edge == "bottom";
            if (!opposite) at = by;
            else if (by.back() == '%') at = computedNumberText(100 - std::strtof(by.c_str(), nullptr)) + "%";
            else if (isCSSMathFunction(by)) at = "calc(100% - " + by + ")";
            else if (by[0] == '-') at = "calc(100% + " + by.substr(1) + ")";
            else at = "calc(100% - " + by + ")";
        }
        (horizontal(edge) ? x : y) = at;
    }
    return x + " " + y;
}

// The same for each layer of a list
std::string positionText(const std::string& value, float em) {
    std::string out, layer;
    int depth = 0;
    for (size_t i = 0; i <= value.size(); i++) {
        const char c = i < value.size() ? value[i] : ',';
        if (c == '(') depth++;
        else if (c == ')') depth--;
        if (c == ',' && (depth == 0 || i == value.size())) {
            out += (out.empty() ? "" : ", ") + onePositionText(layer, em);
            layer.clear();
        } else {
            layer += c;
        }
    }
    return out;
}

// An image: a gradient's colours are resolved, url() is quoted (a data: URL
// is not gone through)
std::string imageStr(const std::string& property, const std::string& value, const CSSColor& color) {
    if (value.empty()) return "none";
    if (value.size() >= 4096) return value;
    const std::string text = serializeCssValue(property, value);
    // The two colour keywords a declared value keeps, outside of strings
    std::string out;
    char quote = 0;
    for (size_t i = 0; i < text.size();) {
        const char c = text[i];
        const bool starts = !quote && (i == 0 || text[i - 1] == ' ' || text[i - 1] == '(' || text[i - 1] == ',');
        auto word = [&](const char* name) {
            const size_t n = std::strlen(name);
            if (!starts || text.compare(i, n, name) != 0) return false;
            const char after = i + n < text.size() ? text[i + n] : ' ';
            return after == ' ' || after == ',' || after == ')';
        };
        if (word("transparent")) {
            out += "rgba(0, 0, 0, 0)";
            i += std::strlen("transparent");
            continue;
        }
        if (word("currentcolor")) {
            out += colorStr(color);
            i += std::strlen("currentcolor");
            continue;
        }
        if (quote && c == '\\' && i + 1 < text.size()) {
            out += c;
            out += text[i + 1];
            i += 2;
            continue;
        }
        if (quote ? c == quote : c == '"' || c == '\'') quote = quote ? 0 : c;
        out += c;
        i++;
    }
    return out;
}

// The filter functions with their numbers and px (Filter Effects 1 §5)
std::string filterText(const std::string& value, const CSSColor& color, float em) {
    std::vector<ZepraBrowser::FilterOp> ops;
    const uint32_t current = ((uint32_t)color.r << 16) | ((uint32_t)color.g << 8) | color.b;
    if (value.find("url(") != std::string::npos || !ZepraBrowser::parseFilterList(value, em, current, ops)) return "";
    std::string out;
    for (const auto& op : ops) {
        using Kind = ZepraBrowser::FilterOp::Kind;
        const std::string amount = computedNumberText(op.amount);
        std::string one;
        switch (op.kind) {
            case Kind::Blur: one = "blur(" + amount + "px)"; break;
            case Kind::Brightness: one = "brightness(" + amount + ")"; break;
            case Kind::Contrast: one = "contrast(" + amount + ")"; break;
            case Kind::Grayscale: one = "grayscale(" + amount + ")"; break;
            case Kind::HueRotate: one = "hue-rotate(" + amount + "deg)"; break;
            case Kind::Invert: one = "invert(" + amount + ")"; break;
            case Kind::Opacity: one = "opacity(" + amount + ")"; break;
            case Kind::Saturate: one = "saturate(" + amount + ")"; break;
            case Kind::Sepia: one = "sepia(" + amount + ")"; break;
            case Kind::DropShadow: {
                CSSColor c;
                c.r = op.r; c.g = op.g; c.b = op.b; c.a = op.a;
                one = "drop-shadow(" + colorStr(c) + " " + computedNumberText(op.offsetX) + "px " +
                      computedNumberText(op.offsetY) + "px " + amount + "px)";
                break;
            }
            default: return "";
        }
        out += (out.empty() ? "" : " ") + one;
    }
    return out.empty() ? "none" : out;
}

// max-width / max-height: their initial value is none
std::string maxLengthStr(const CSSLength& l, float fontSize) {
    return l.isAuto() && !l.isSizingKeyword() ? "none" : absLengthStr(l, fontSize);
}

// Strings in `content` print double-quoted with their escapes resolved, as
// browsers serialize them ('\\2192 x' -> "→x"); keywords, counter() and attr()
// as written
std::string contentStr(const std::string& value) {
    auto appendUtf8 = [](std::string& out, unsigned long cp) {
        if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
        if (cp < 0x80) out += static_cast<char>(cp);
        else if (cp < 0x800) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    };
    std::string out;
    for (size_t i = 0; i < value.size(); i++) {
        char c = value[i];
        if (c != '\'' && c != '"') { out += c; continue; }
        const char quote = c;
        std::string text;
        for (i++; i < value.size() && value[i] != quote; i++) {
            if (value[i] != '\\' || i + 1 >= value.size()) { text += value[i]; continue; }
            i++;
            if (std::isxdigit(static_cast<unsigned char>(value[i]))) {
                unsigned long cp = 0;
                int digits = 0;
                while (i < value.size() && digits < 6 && std::isxdigit(static_cast<unsigned char>(value[i]))) {
                    cp = cp * 16 + std::stoul(std::string(1, value[i]), nullptr, 16);
                    i++;
                    digits++;
                }
                if (!(i < value.size() && (value[i] == ' ' || value[i] == '\t' || value[i] == '\n'))) i--;
                appendUtf8(text, cp);
            } else if (value[i] != '\n') {
                text += value[i];
            }
        }
        out += '"';
        for (char t : text) {
            if (t == '"' || t == '\\') out += '\\';
            out += t;
        }
        out += '"';
    }
    return out;
}

const char* displayStr(DisplayValue d) {
    switch (d) {
        case DisplayValue::None: return "none";
        case DisplayValue::Block: return "block";
        case DisplayValue::Inline: return "inline";
        case DisplayValue::InlineBlock: return "inline-block";
        case DisplayValue::Flex: return "flex";
        case DisplayValue::InlineFlex: return "inline-flex";
        case DisplayValue::Grid: return "grid";
        case DisplayValue::InlineGrid: return "inline-grid";
        case DisplayValue::Table: return "table";
        case DisplayValue::TableRow: return "table-row";
        case DisplayValue::TableCell: return "table-cell";
        case DisplayValue::ListItem: return "list-item";
        case DisplayValue::Contents: return "contents";
        case DisplayValue::TableRowGroup: return "table-row-group";
        case DisplayValue::TableHeaderGroup: return "table-header-group";
        case DisplayValue::TableFooterGroup: return "table-footer-group";
        case DisplayValue::TableColumn: return "table-column";
        case DisplayValue::TableColumnGroup: return "table-column-group";
        case DisplayValue::TableCaption: return "table-caption";
        case DisplayValue::InlineTable: return "inline-table";
    }
    return "block";
}

const char* positionStr(PositionValue p) {
    switch (p) {
        case PositionValue::Static: return "static";
        case PositionValue::Relative: return "relative";
        case PositionValue::Absolute: return "absolute";
        case PositionValue::Fixed: return "fixed";
        case PositionValue::Sticky: return "sticky";
    }
    return "static";
}

const char* justifyStr(JustifyAlign j) {
    switch (j) {
        case JustifyAlign::Start: return "start";
        case JustifyAlign::End: return "end";
        case JustifyAlign::Center: return "center";
        case JustifyAlign::SpaceBetween: return "space-between";
        case JustifyAlign::SpaceAround: return "space-around";
        case JustifyAlign::SpaceEvenly: return "space-evenly";
        case JustifyAlign::Stretch: return "stretch";
        case JustifyAlign::FlexStart: return "flex-start";
        case JustifyAlign::FlexEnd: return "flex-end";
        case JustifyAlign::Baseline: return "baseline";
        case JustifyAlign::Auto: return "auto";
    }
    return "auto";
}

const char* overflowStr(OverflowValue o) {
    switch (o) {
        case OverflowValue::Visible: return "visible";
        case OverflowValue::Hidden: return "hidden";
        case OverflowValue::Scroll: return "scroll";
        case OverflowValue::Auto: return "auto";
        case OverflowValue::Clip: return "clip";
    }
    return "visible";
}

const char* textAlignStr(TextAlign t) {
    switch (t) {
        case TextAlign::Left: return "left";
        case TextAlign::Right: return "right";
        case TextAlign::Center: return "center";
        case TextAlign::Justify: return "justify";
        case TextAlign::Start: return "start";
        case TextAlign::End: return "end";
    }
    return "start";
}

// The longhands few scripts ask for: from the style, and at the end the ones
// the engine does not act on, whose used value is the initial one
template <class Add>
void addRest(const CSSComputedStyle& s, Add& add) {
    auto given = [](const std::string& value, const char* initial) { return value.empty() ? std::string(initial) : value; };
    const float em = s.fontSize;
    add("justify-items", s.justifyItems == JustifyAlign::Stretch ? "normal" : justifyStr(s.justifyItems));
    add("justify-self", justifyStr(s.justifySelf));
    add("grid-template-areas", given(s.gridTemplateAreas, "none"));
    add("grid-auto-columns", given(s.gridAutoColumns, "auto"));
    add("grid-auto-rows", given(s.gridAutoRows, "auto"));
    add("grid-auto-flow", std::string(s.gridAutoFlowColumn ? "column" : "row") + (s.gridAutoFlowDense ? " dense" : ""));
    add("grid-row-start", given(s.gridRowStart, "auto"));
    add("grid-row-end", given(s.gridRowEnd, "auto"));
    add("grid-column-start", given(s.gridColumnStart, "auto"));
    add("grid-column-end", given(s.gridColumnEnd, "auto"));
    // "16/9" reads "16 / 9", and "1" is "1 / 1"
    std::string ratio = s.aspectRatio.empty() ? "auto" : serializeCssValue("aspect-ratio", s.aspectRatio);
    if (ratio.find('/') == std::string::npos && ratio.find_first_of("0123456789") != std::string::npos) ratio += " / 1";
    add("aspect-ratio", ratio);
    add("object-fit", given(s.objectFit, "fill"));
    add("object-position", s.objectPosition.empty() ? "50% 50%" : positionText(s.objectPosition, em));
    add("text-overflow", given(s.textOverflow, "clip"));
    add("isolation", given(s.isolation, "auto"));
    add("contain", given(s.contain, "none"));
    add("container-type", given(s.containerType, "normal"));
    add("container-name", given(s.containerName, "none"));
    add("appearance", given(s.appearance, "none"));
    add("color-scheme", s.colorScheme == 0 ? "normal" : s.colorScheme == CSSComputedStyle::kSchemeDark ? "dark"
                        : s.colorScheme == CSSComputedStyle::kSchemeLight ? "light" : "light dark");
    add("background-origin", given(s.backgroundOrigin, "padding-box"));
    add("background-attachment", "scroll");
    add("border-collapse", s.borderCollapse ? "collapse" : "separate");
    const std::string h = computedNumberText(s.borderSpacingH) + "px", v = computedNumberText(s.borderSpacingV) + "px";
    add("border-spacing", h == v ? h : h + " " + v);
    add("caption-side", s.captionAtBottom ? "bottom" : "top");
    add("table-layout", s.tableLayoutFixed ? "fixed" : "auto");
    add("word-spacing", computedNumberText(s.wordSpacing) + "px");
    add("-webkit-text-fill-color", colorStr(s.hasTextFillColor ? s.textFillColor : s.color));
    add("-webkit-text-stroke-color", colorStr(s.hasTextStrokeColor ? s.textStrokeColor : s.color));
    add("-webkit-text-stroke-width", computedNumberText(s.textStrokeWidth) + "px");
    if (!s.hasClipRect) {
        add("clip", "auto");
    } else {
        add("clip", "rect(" + absLengthStr(s.clipTop, em) + ", " + absLengthStr(s.clipRight, em) + ", " +
                        absLengthStr(s.clipBottom, em) + ", " + absLengthStr(s.clipLeft, em) + ")");
    }
    add("text-wrap-mode", s.whiteSpace == "nowrap" || s.whiteSpace == "pre" ? "nowrap" : "wrap");
    {
        static const CSSComputedStyle::FontAxes kNormal;
        const CSSComputedStyle::FontAxes& axes = s.fontAxes ? *s.fontAxes : kNormal;
        std::string settings;
        for (const auto& [tag, value] : axes.settings)
            settings += (settings.empty() ? "\"" : ", \"") + tag + "\" " + computedNumberText(value);
        add("font-stretch", computedNumberText(axes.stretch) + "%");
        add("font-optical-sizing", axes.opticalSizing ? "auto" : "none");
        add("font-variation-settings", settings.empty() ? "normal" : settings);
    }
    static const std::pair<const char*, const char*> kInitial[] = {
        {"accent-color", "auto"}, {"animation-composition", "replace"}, {"background-blend-mode", "normal"},
        {"border-image-source", "none"}, {"break-after", "auto"}, {"break-before", "auto"}, {"break-inside", "auto"},
        {"column-count", "auto"}, {"column-width", "auto"}, {"column-span", "none"},
        {"content-visibility", "visible"}, {"counter-increment", "none"}, {"counter-reset", "none"},
        {"empty-cells", "show"}, {"font-feature-settings", "normal"}, {"font-kerning", "auto"},
        {"font-variant-ligatures", "normal"}, {"font-variant-numeric", "normal"},
        {"hyphens", "manual"}, {"image-rendering", "auto"},
        {"overflow-anchor", "auto"}, {"overscroll-behavior-x", "auto"}, {"overscroll-behavior-y", "auto"},
        {"paint-order", "normal"}, {"quotes", "auto"}, {"resize", "none"}, {"scroll-behavior", "auto"},
        {"scroll-margin-top", "0px"}, {"scroll-margin-right", "0px"}, {"scroll-margin-bottom", "0px"},
        {"scroll-margin-left", "0px"}, {"scroll-padding-top", "auto"}, {"scroll-padding-right", "auto"},
        {"scroll-padding-bottom", "auto"}, {"scroll-padding-left", "auto"}, {"scroll-snap-align", "none"},
        {"scroll-snap-stop", "normal"}, {"scroll-snap-type", "none"}, {"scrollbar-gutter", "auto"},
        {"text-align-last", "auto"}, {"text-rendering", "auto"},
        {"text-wrap-style", "auto"}, {"touch-action", "auto"},
        {"transition-behavior", "normal"}, {"unicode-bidi", "normal"}, {"writing-mode", "horizontal-tb"},
        {"zoom", "1"},
    };
    for (const auto& [name, value] : kInitial) add(name, value);
}

// `everything` lists the properties left out when they do not apply too
std::vector<std::pair<std::string, std::string>> resolve(const CSSComputedStyle& s, bool everything) {
    std::vector<std::pair<std::string, std::string>> out;
    auto add = [&](const char* n, const std::string& v) { out.emplace_back(n, v); };
    add("display", displayStr(s.display));
    add("position", positionStr(s.position));
    add("visibility", s.visibility == Visibility::Visible ? "visible" :
                      s.visibility == Visibility::Hidden ? "hidden" : "collapse");
    add("box-sizing", s.boxSizing == BoxSizing::BorderBox ? "border-box" : "content-box");
    {
        // <number> serialized as browsers do (up to 6 significant digits):
        // an animated 0.25 or 0.04 must read back as itself
        char buf[32];
        std::snprintf(buf, sizeof buf, "%.6g", std::clamp(s.opacity, 0.0f, 1.0f));
        add("opacity", buf);
    }
    add("float", s.cssFloat == 1 ? "left" : s.cssFloat == 2 ? "right" : "none");
    add("clear", s.cssClear == 1 ? "left" : s.cssClear == 2 ? "right" : s.cssClear == 3 ? "both" : "none");
    // width/height: the used size replaces these once the element has a
    // box (DOMBindings::computedValues)
    const float em = s.fontSize;
    add("width", absLengthStr(s.width, em));
    add("height", absLengthStr(s.height, em));
    add("min-width", absLengthStr(s.minWidth, em));
    add("min-height", absLengthStr(s.minHeight, em));
    add("max-width", maxLengthStr(s.maxWidth, em));
    add("max-height", maxLengthStr(s.maxHeight, em));
    add("margin-top", absLengthStr(s.marginTop, em));
    add("margin-right", absLengthStr(s.marginRight, em));
    add("margin-bottom", absLengthStr(s.marginBottom, em));
    add("margin-left", absLengthStr(s.marginLeft, em));
    add("padding-top", absLengthStr(s.paddingTop, em));
    add("padding-right", absLengthStr(s.paddingRight, em));
    add("padding-bottom", absLengthStr(s.paddingBottom, em));
    add("padding-left", absLengthStr(s.paddingLeft, em));
    add("border-top-width", computedNumberText(s.borderTopWidth) + "px");
    add("border-right-width", computedNumberText(s.borderRightWidth) + "px");
    add("border-bottom-width", computedNumberText(s.borderBottomWidth) + "px");
    add("border-left-width", computedNumberText(s.borderLeftWidth) + "px");
    static const char* kBorderStyles[] = {"none", "hidden", "solid", "dashed", "dotted",
                                          "double", "groove", "ridge", "inset", "outset"};
    add("border-top-style", kBorderStyles[(int)s.borderTopStyle]);
    add("border-right-style", kBorderStyles[(int)s.borderRightStyle]);
    add("border-bottom-style", kBorderStyles[(int)s.borderBottomStyle]);
    add("border-left-style", kBorderStyles[(int)s.borderLeftStyle]);
    add("border-top-color", colorStr(s.borderTopColor));
    add("border-right-color", colorStr(s.borderRightColor));
    add("border-bottom-color", colorStr(s.borderBottomColor));
    add("border-left-color", colorStr(s.borderLeftColor));
    {
        // Each corner, and the shorthand: as few values as say the four
        // (top-left, top-right, bottom-right, bottom-left), the vertical
        // ones after a slash when they differ
        auto radius = [](float px, float percent) {
            return percent > 0 ? computedNumberText(percent) + "%" : computedNumberText(px) + "px";
        };
        const float px[4] = {s.borderTopLeftRadius, s.borderTopRightRadius, s.borderBottomRightRadius, s.borderBottomLeftRadius};
        const float percent[4] = {s.borderTopLeftRadiusPercent, s.borderTopRightRadiusPercent,
                                  s.borderBottomRightRadiusPercent, s.borderBottomLeftRadiusPercent};
        std::string across[4], down[4], corner[4];
        bool alike = true;
        for (int i = 0; i < 4; i++) {
            across[i] = radius(px[i], percent[i]);
            const bool own = s.effects && s.effects->verticalRadius[i] >= 0;
            down[i] = own ? radius(s.effects->verticalRadius[i], s.effects->verticalRadiusPercent[i]) : across[i];
            corner[i] = across[i] == down[i] ? across[i] : across[i] + " " + down[i];
            alike = alike && across[i] == down[i];
        }
        auto four = [](const std::string (&v)[4]) {
            if (v[3] != v[1]) return v[0] + " " + v[1] + " " + v[2] + " " + v[3];
            if (v[2] != v[0]) return v[0] + " " + v[1] + " " + v[2];
            return v[1] != v[0] ? v[0] + " " + v[1] : v[0];
        };
        const std::string &tl = corner[0], &tr = corner[1], &br = corner[2], &bl = corner[3];
        add("border-radius", alike ? four(across) : four(across) + " / " + four(down));
        add("border-top-left-radius", tl);
        add("border-top-right-radius", tr);
        add("border-bottom-right-radius", br);
        add("border-bottom-left-radius", bl);
    }
    add("overflow-x", overflowStr(s.overflowX));
    add("overflow-y", overflowStr(s.overflowY));
    add("top", absLengthStr(s.top, em));
    add("right", absLengthStr(s.right, em));
    add("bottom", absLengthStr(s.bottom, em));
    add("left", absLengthStr(s.left, em));
    add("z-index", s.zIndexAuto ? "auto" : std::to_string(s.zIndex));
    // The flex properties apply to every element's style (a script reads
    // them on any element, as browsers report them)
    {
        const char* dir = s.flexDirection == FlexDirection::Row ? "row" :
                          s.flexDirection == FlexDirection::RowReverse ? "row-reverse" :
                          s.flexDirection == FlexDirection::Column ? "column" : "column-reverse";
        const char* wrap = s.flexWrap ? (s.wrapReverse ? "wrap-reverse" : "wrap") : "nowrap";
        add("flex-direction", dir);
        add("flex-wrap", wrap);
        add("flex-flow", std::string(dir) + " " + wrap);
        add("justify-content", s.justifyContentNormal ? "normal" : justifyStr(s.justifyContent));
        add("align-items", justifyStr(s.alignItems));
        add("align-content", justifyStr(s.alignContent));
        auto gapStr = [&](const CSSLength& l) {
            return l.isAuto() || (l.value == 0 && l.unit == CSSLength::Unit::Px) ? std::string("normal") : absLengthStr(l, em);
        };
        const std::string row = gapStr(s.rowGap), column = gapStr(s.columnGap);
        add("row-gap", row);
        add("column-gap", column);
        add("gap", row == column ? row : row + " " + column);
    }
    add("align-self", justifyStr(s.alignSelf));
    add("flex-grow", computedNumberText(s.flexGrow));
    add("flex-shrink", computedNumberText(s.flexShrink));
    add("flex-basis", absLengthStr(s.flexBasis, em));
    // The shorthand: grow shrink basis, as browsers serialize it
    add("flex", computedNumberText(s.flexGrow) + " " + computedNumberText(s.flexShrink) + " " +
                    absLengthStr(s.flexBasis, em));
    if (everything || s.order) add("order", std::to_string(s.order));
    if (everything || !s.gridTemplateColumns.empty()) add("grid-template-columns", s.gridTemplateColumns.empty() ? "none" : s.gridTemplateColumns);
    if (everything || !s.gridTemplateRows.empty()) add("grid-template-rows", s.gridTemplateRows.empty() ? "none" : s.gridTemplateRows);
    add("color", colorStr(s.color));
    add("background-color", colorStr(s.backgroundColor));
    if (everything || !s.backgroundImage.empty()) {
        add("background-image", imageStr("background-image", s.backgroundImage, s.color));
    }
    {
        const std::string image = imageStr("mask-image", s.maskImage, s.color);
        add("mask-image", image);
        add("-webkit-mask-image", image);
        if (everything || !s.maskImage.empty()) {
            const std::string size = s.maskSize.empty() ? "auto" : s.maskSize;
            const std::string position = s.maskPosition.empty() ? "0% 0%" : positionText(s.maskPosition, em);
            add("mask-size", size);
            add("mask-position", position);
            add("mask-repeat", s.maskRepeat);
            add("-webkit-mask-size", size);
            add("-webkit-mask-position", position);
            add("-webkit-mask-repeat", s.maskRepeat);
            // The shorthand: what is initial is left out
            std::string all = image == "none" ? "" : image;
            if (size != "auto" || position != "0% 0%") {
                all += (all.empty() ? "" : " ") + position;
                if (size != "auto") all += " / " + size;
            }
            if (s.maskRepeat != "repeat") all += (all.empty() ? "" : " ") + s.maskRepeat;
            if (all.empty()) all = "none";
            add("mask", all);
            add("-webkit-mask", all);
        }
    }
    add("font-family", s.fontFamily.find('\'') == std::string::npos ? s.fontFamily
                                                                    : serializeCssValue("font-family", s.fontFamily));
    add("font-size", computedNumberText(s.fontSize) + "px");
    add("font-weight", std::to_string((int)s.fontWeight));
    add("font-style", s.fontStyle == FontStyle::Normal ? "normal" :
                      s.fontStyle == FontStyle::Italic ? "italic" : "oblique");
    // The resolved value: normal, else px (CSSOM resolves numbers too)
    add("line-height", s.lineHeightNormal ? std::string("normal") : computedNumberText(s.usedLineHeight()) + "px");
    add("text-align", textAlignStr(s.textAlign));
    {
        static const char* kStyles[] = {"solid", "double", "dotted", "dashed", "wavy"};
        const std::string line = s.textDecoration.empty() ? "none" : s.textDecoration;
        const std::string lineStyle = kStyles[(int)s.textDecorationStyle];
        const std::string lineColor = colorStr(s.textDecorationCurrentColor ? s.color : s.textDecorationColor);
        const std::string thickness = lengthStr(s.textDecorationThickness);
        // The shorthand leaves out the parts that are initial
        std::string all = line;
        if (thickness != "auto") all += " " + thickness;
        if (s.textDecorationStyle != TextDecorationStyle::Solid) all += " " + lineStyle;
        if (!s.textDecorationCurrentColor) all += " " + lineColor;
        add("text-decoration", all);
        add("text-decoration-line", line);
        add("text-decoration-style", lineStyle);
        add("text-decoration-color", lineColor);
        add("text-decoration-thickness", thickness);
    }
    add("text-underline-offset", lengthStr(s.textUnderlineOffset));
    add("text-shadow", s.textShadow.empty() ? "none" : s.textShadow);
    {
        static const char* kCaps[] = {"normal", "small-caps", "all-small-caps", "petite-caps", "all-petite-caps",
                                      "unicase", "titling-caps"};
        add("font-variant", kCaps[(int)s.fontCaps]);
        add("font-variant-caps", kCaps[(int)s.fontCaps]);
    }
    add("direction", s.rtl ? "rtl" : "ltr");
    {
        const std::string image = s.listStyleImage.empty() ? "none" : s.listStyleImage;
        const std::string position = s.listStyleInside ? "inside" : "outside";
        add("list-style", position + " " + image + " " + s.listStyleType);
        add("list-style-type", s.listStyleType);
        add("list-style-position", position);
        add("list-style-image", image);
    }
    if (everything || !s.textTransform.empty()) add("text-transform", s.textTransform.empty() ? "none" : s.textTransform);
    if (everything || s.letterSpacing != 0) add("letter-spacing", s.letterSpacing == 0 ? "normal" : computedNumberText(s.letterSpacing) + "px");
    add("white-space", s.whiteSpace);
    add("overflow-wrap", s.overflowWrap);
    add("word-break", s.wordBreak);
    if (everything || s.textIndent.value != 0 || s.textIndent.math) add("text-indent", lengthStr(s.textIndent));
    if (everything || s.tabSize != 8)
        add("tab-size", s.tabSize < 0 ? computedNumberText(-s.tabSize) + "px" : computedNumberText(s.tabSize));
    if (everything || s.lineClamp > 0)
        add("-webkit-line-clamp", s.lineClamp > 0 ? std::to_string(s.lineClamp) : std::string("none"));
    add("vertical-align", s.verticalAlign);
    if (everything || !s.content.empty()) add("content", s.content.empty() ? "normal" : contentStr(s.content));
    add("cursor", s.cursor);
    add("pointer-events", s.pointerEvents);
    if (everything || s.scrollbarWidth != "auto") add("scrollbar-width", s.scrollbarWidth);
    // fill: black unless declared; currentcolor is the element's color
    if (s.fill.empty()) {
        add("fill", "rgb(0, 0, 0)");
    } else {
        std::string paint = s.fill;
        std::transform(paint.begin(), paint.end(), paint.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        CSSColor color;
        if (paint == "currentcolor") add("fill", colorStr(s.color));
        else if (CSSColor::tryParse(s.fill, color)) add("fill", colorStr(color));
        else add("fill", s.fill);
    }
    // The other SVG painting properties: their initial values unless declared
    {
        static const CSSComputedStyle::SvgPaint kInitial;
        const CSSComputedStyle::SvgPaint& p = s.svgPaint ? *s.svgPaint : kInitial;
        // (a number is a length in px, as the resolved value has it)
        auto px = [](const std::string& v, const char* initial) {
            if (v.empty()) return std::string(initial);
            char* end = nullptr;
            std::strtof(v.c_str(), &end);
            return *end ? v : v + "px";
        };
        std::string stroke = p.stroke.empty() ? "none" : p.stroke;
        CSSColor color;
        if (stroke == "currentcolor") stroke = colorStr(s.color);
        else if (stroke != "none" && stroke.rfind("url(", 0) != 0 && CSSColor::tryParse(stroke, color)) stroke = colorStr(color);
        add("stroke", stroke);
        add("stroke-width", px(p.strokeWidth, "1px"));
        add("stroke-linecap", p.strokeLinecap.empty() ? "butt" : p.strokeLinecap);
        add("stroke-linejoin", p.strokeLinejoin.empty() ? "miter" : p.strokeLinejoin);
        add("stroke-miterlimit", p.strokeMiterlimit.empty() ? "4" : p.strokeMiterlimit);
        add("stroke-dasharray", p.strokeDasharray.empty() ? "none" : p.strokeDasharray);
        add("stroke-dashoffset", px(p.strokeDashoffset, "0px"));
        add("fill-opacity", p.fillOpacity.empty() ? "1" : p.fillOpacity);
        add("stroke-opacity", p.strokeOpacity.empty() ? "1" : p.strokeOpacity);
        add("fill-rule", p.fillRule.empty() ? "nonzero" : p.fillRule);
        add("text-anchor", p.textAnchor.empty() ? "start" : p.textAnchor);
        add("dominant-baseline", p.dominantBaseline.empty() ? "auto" : p.dominantBaseline);
    }
    {
        const uint32_t current = ((uint32_t)s.color.r << 16) | ((uint32_t)s.color.g << 8) | s.color.b;
        add("box-shadow", s.boxShadow.empty() ? std::string("none")
                                              : ZepraBrowser::boxShadowText(ZepraBrowser::parseBoxShadow(s.boxShadow, current, s.fontSize)));
    }
    // The effects (Filter Effects 1, Compositing 1): the function list as
    // declared with its white space collapsed (a var() with an empty
    // fallback leaves only spaces), "none" without one
    {
        auto functionList = [](const std::string& value) {
            std::string out;
            int depth = 0;
            bool gap = false;
            for (char ch : value) {
                const bool space = ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f';
                if (space && depth == 0) { gap = !out.empty(); continue; }
                if (gap) out += ' ';
                gap = false;
                if (ch == '(') depth++;
                else if (ch == ')' && depth > 0) depth--;
                out += ch;
            }
            return out.empty() ? std::string("none") : out;
        };
        auto filterStr = [&](const std::string& value) {
            const std::string text = value.empty() ? std::string("none") : filterText(value, s.color, em);
            return text.empty() ? functionList(value) : text;
        };
        add("filter", filterStr(s.filter));
        add("backdrop-filter", filterStr(s.backdropFilter));
        add("mix-blend-mode", s.mixBlendMode.empty() ? "normal" : s.mixBlendMode);
    }
    // background-size, -position and -repeat of the layers, as declared
    add("background-size", s.backgroundSize.empty() ? "auto" : s.backgroundSize);
    add("background-position", s.backgroundPosition.empty() ? "0% 0%" : positionText(s.backgroundPosition, em));
    add("background-repeat", s.backgroundRepeat.empty() ? "repeat" : s.backgroundRepeat);
    add("background-clip", s.backgroundClipText ? "text" : s.backgroundClip.empty() ? "border-box" : s.backgroundClip);
    // The outline: its colour is the element's own unless one is declared
    {
        const std::string style = s.outlineStyle.empty() ? "none" : s.outlineStyle;
        const std::string color = colorStr(s.outlineCurrentColor ? s.color : s.outlineColor);
        // The used width is 0 without a style (CSS UI 4 §3.2)
        const std::string width = computedNumberText(style == "none" ? 0.0f : s.outlineWidth) + "px";
        add("outline-style", style);
        add("outline-width", width);
        add("outline-color", color);
        add("outline-offset", computedNumberText(s.outlineOffset) + "px");
        add("outline", width + " " + style + " " + color);
    }
    // transform: its resolved value is the matrix (CSS Transforms 1 §11),
    // percentages taken against an empty box here (DOMBindings resolves
    // them against the element's box); the individual properties as given
    add("transform", ZepraBrowser::resolvedTransformValue(s.transform, 0, 0, s.fontSize));
    add("transform-origin", s.transformOrigin.empty() ? "50% 50%" : s.transformOrigin);
    {
        // The y of 0px is left out (CSS Transforms 2 §5.1)
        std::string translate = s.translate.empty() ? "none" : s.translate;
        for (const char* zero : {" 0px", " 0"}) {
            const size_t n = std::char_traits<char>::length(zero);
            if (translate.size() > n && translate.find(' ') == translate.size() - n &&
                translate.compare(translate.size() - n, n, zero) == 0) {
                translate.resize(translate.size() - n);
                break;
            }
        }
        add("translate", translate);
    }
    add("rotate", s.rotate.empty() ? "none" : s.rotate);
    add("scale", s.scale.empty() ? "none" : s.scale);
    // The longhands of transition and animation, always there: scripts wait
    // for the time they read (CSSOM 1 §9)
    {
        auto given = [](const std::string& value, const char* initial) {
            if (value.empty()) return std::string(initial);
            // (lists and cubic-bezier() with one space after each comma)
            return value.find(',') == std::string::npos ? value : serializeCssValue("transition-timing-function", value);
        };
        auto names = [](const std::string& value, const char* initial) {
            if (value.empty()) return std::string(initial);
            return value.find(',') == std::string::npos ? value : serializeCssValue("transition-property", value);
        };
        add("transition-property", names(s.transitionProperty, "all"));
        add("transition-duration", timeListStr(s.transitionDuration));
        add("transition-delay", timeListStr(s.transitionDelay));
        add("transition-timing-function", given(s.transitionTimingFunction, "ease"));
        add("animation-name", names(s.animationName, "none"));
        add("animation-duration", timeListStr(s.animationDuration));
        add("animation-delay", timeListStr(s.animationDelay));
        add("animation-timing-function", given(s.animationTimingFunction, "ease"));
        add("animation-iteration-count", given(s.animationIterationCount, "1"));
        add("animation-direction", given(s.animationDirection, "normal"));
        add("animation-fill-mode", given(s.animationFillMode, "none"));
        add("animation-play-state", given(s.animationPlayState, "running"));
        add("user-select", given(s.userSelect, "auto"));
        add("will-change", given(s.willChange, "auto"));
    }
    // 3D space, clipping, and the SVG geometry properties where declared
    {
        static const CSSComputedStyle::Effects kUndeclared;
        const CSSComputedStyle::Effects& e = s.effects ? *s.effects : kUndeclared;
        auto either = [](const std::string& value, const char* initial) { return value.empty() ? std::string(initial) : value; };
        // "800px" and "none" stay; em and rem are in px
        std::string perspective = either(s.perspective, "none");
        ZepraBrowser::TransformLength distance;
        if (perspective != "none" && ZepraBrowser::parseTransformLength(perspective, s.fontSize, distance))
            perspective = computedNumberText(distance.px) + "px";
        add("perspective", perspective);
        add("perspective-origin", either(e.perspectiveOrigin, "50% 50%"));
        add("transform-style", either(e.transformStyle, "flat"));
        add("backface-visibility", either(e.backfaceVisibility, "visible"));
        add("transform-box", either(e.transformBox, "view-box"));
        add("clip-path", either(e.clipPath, "none"));
        const std::pair<const char*, const std::string&> geometry[] = {
            {"cx", e.cx}, {"cy", e.cy}, {"r", e.r}, {"x", e.x}, {"y", e.y}, {"rx", e.rx}, {"ry", e.ry}};
        for (const auto& [name, value] : geometry) {
            if (value.empty()) {
                if (everything) add(name, name[0] == 'r' && name[1] ? "auto" : "0px");
                continue;
            }
            char* end = nullptr;
            std::strtod(value.c_str(), &end);
            add(name, !value.empty() && !*end ? value + "px" : value);
        }
        if (everything || !e.d.empty()) add("d", e.d.empty() || e.d == "none" ? std::string("none") : "path(\"" + e.d + "\")");
    }
    if (everything) addRest(s, add);
    return out;
}

} // namespace

std::vector<std::pair<std::string, std::string>> computedStyleProperties(const CSSComputedStyle& style, bool everything) {
    auto out = resolve(style, everything);
    // Custom properties come after the standard ones, as browsers list them
    if (style.customProperties) {
        for (const auto& [name, value] : *style.customProperties) out.emplace_back(name, value);
    }
    return out;
}

const std::vector<std::string>& computedStylePropertyNames() {
    static const std::vector<std::string> names = [] {
        std::vector<std::string> out;
        for (const auto& entry : resolve(CSSComputedStyle(), true)) out.push_back(entry.first);
        return out;
    }();
    return names;
}

std::string computedLonghandName(const std::string& property, bool rtl) {
    if (property == "inline-size") return "width";
    if (property == "block-size") return "height";
    for (const char* limit : {"min-", "max-"}) {
        if (property == std::string(limit) + "inline-size") return std::string(limit) + "width";
        if (property == std::string(limit) + "block-size") return std::string(limit) + "height";
    }
    std::string name = property.compare(0, 6, "inset-") == 0 ? property.substr(6) : property;
    const std::pair<const char*, const char*> sides[] = {{"inline-start", rtl ? "right" : "left"},
                                                         {"inline-end", rtl ? "left" : "right"},
                                                         {"block-start", "top"}, {"block-end", "bottom"}};
    for (const auto& [flow, side] : sides) {
        const size_t at = name.find(flow);
        // margin-inline-start, border-block-end-width, inset-inline-start
        if (at != std::string::npos && (at == 0 || name[at - 1] == '-'))
            return name.replace(at, std::char_traits<char>::length(flow), side);
    }
    return property;
}

bool isComputedShorthand(const std::string& name) {
    static const std::unordered_set<std::string> own = {
        "margin", "padding", "inset", "overflow", "border", "border-top", "border-right", "border-bottom",
        "border-left", "border-width", "border-style", "border-color", "background", "transition", "animation",
        "font", "grid-area", "grid-row", "grid-column", "place-items", "place-content", "place-self",
        "overscroll-behavior", "scroll-margin", "scroll-padding", "text-wrap",
        "margin-inline", "margin-block", "padding-inline", "padding-block", "inset-inline", "inset-block",
    };
    return own.count(name) > 0;
}

std::string computedShorthand(const std::string& name, const std::function<std::string(const std::string&)>& longhand) {
    if (name == "border" || name == "border-top" || name == "border-right" || name == "border-bottom" ||
        name == "border-left") {
        auto side = [&](const std::string& prefix) {
            return longhand(prefix + "-width") + " " + longhand(prefix + "-style") + " " + longhand(prefix + "-color");
        };
        if (name != "border") return side(name);
        const std::string top = side("border-top");
        for (const char* other : {"border-right", "border-bottom", "border-left"}) {
            if (side(other) != top) return "";
        }
        return top;
    }
    if (name == "background") {
        // Every part is given, the initial ones too
        const std::string image = longhand("background-image");
        for (int depth = 0; char c : image) {
            if (c == '(') depth++;
            else if (c == ')') depth--;
            else if (c == ',' && depth == 0) return "";   // several layers: not put together here
        }
        return longhand("background-color") + " " + image + " " + longhand("background-repeat") + " " +
               longhand("background-attachment") + " " + longhand("background-position") + " / " +
               longhand("background-size") + " " + longhand("background-origin") + " " + longhand("background-clip");
    }
    if (name == "font") {
        std::string out;
        auto part = [&](const char* property, const char* initial) {
            const std::string v = longhand(property);
            if (v != initial) out += v + " ";
        };
        part("font-style", "normal");
        part("font-variant-caps", "normal");
        part("font-weight", "400");
        out += longhand("font-size");
        if (const std::string height = longhand("line-height"); height != "normal") out += " / " + height;
        return out + " " + longhand("font-family");
    }
    if (name == "text-wrap") {
        const std::string mode = longhand("text-wrap-mode"), style = longhand("text-wrap-style");
        return style == "auto" ? mode : mode == "wrap" ? style : mode + " " + style;
    }
    static const std::unordered_map<std::string, std::vector<std::string>> boxes = {
        {"scroll-margin", {"scroll-margin-top", "scroll-margin-right", "scroll-margin-bottom", "scroll-margin-left"}},
        {"scroll-padding", {"scroll-padding-top", "scroll-padding-right", "scroll-padding-bottom", "scroll-padding-left"}},
        {"overscroll-behavior", {"overscroll-behavior-x", "overscroll-behavior-y"}},
    };
    const auto box = boxes.find(name);
    std::vector<std::string> values;
    for (const std::string& part : box != boxes.end() ? box->second : cssLonghandsOf(name)) values.push_back(longhand(part));
    if (values.empty()) return "";
    if (box != boxes.end()) {
        return std::all_of(values.begin(), values.end(), [&](const std::string& v) { return v == values[0]; }) ? values[0] : "";
    }
    return cssShorthandValue(name, values);
}

} // namespace Zepra::WebCore
