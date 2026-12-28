// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file svg_inline.hpp
 * @brief An inline <svg> as the page styles it, written out for SvgRaster
 *
 * The SVG painting properties (fill, stroke, stroke-width, the caps, joins
 * and dashes, the opacities, fill-rule) are CSS properties: they cascade and
 * inherit through the <svg>'s subtree like any other, with the presentation
 * attributes as hints below every rule (SVG 2 §6.6). The CSS engine computes
 * them for each element; this writes the subtree with what each element
 * computes to, so that a rule such as `.icon path { fill: red }` or
 * `svg circle { stroke: currentColor }` reaches the shape it names.
 *
 * Each element that paints or groups (svg root, g, the shapes, use) gets a
 * style attribute with the values that differ from what it would inherit in
 * the written document; its own painting attributes are left out, the
 * computed values stand for them. currentcolor is resolved against the
 * element's own color.
 *
 * <use href="#id"> and url(#id) paints may name an element outside the
 * <svg> (a sprite of <symbol>s or shared gradients in another inline <svg>
 * of the page): those elements are written into a <defs> at the end, where
 * SvgRaster finds them. Content that is instantiated by <use> (the
 * referenced elements, <symbol> and <defs> content) inherits from the <use>,
 * not from where it is written, so it keeps currentColor as a keyword and
 * carries only what differs from its own surroundings.
 *
 * <use href="sprite.svg#id"> names an element of another file: externalLookup
 * finds it in the file once that has loaded. It is written with its own
 * attributes: the page's rules do not reach into it (SVG 2 §5.6.2).
 *
 * <text> is written as a <g> of paths, the outlines of its glyphs
 * (svg_text.hpp): the rasterizer draws no text.
 */

#pragma once

#include "browser/dom.hpp"
#include "browser/svg_geometry.hpp"
#include "browser/svg_text.hpp"
#include "css/css_computed_style.hpp"
#include "css/css_engine.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

namespace Zepra::WebCore {
namespace SvgInline {

/// What a shape is drawn with, in the rasterizer's terms. An empty string:
/// nothing declares the property (its initial value).
struct Paint {
    std::string color;                     // #rrggbb: what currentColor is
    std::string fill, stroke;              // none, #rrggbb, currentColor or url(#id)
    float fillAlpha = 1, strokeAlpha = 1;  // the paint's alpha times fill-/stroke-opacity
    std::string width, linecap, linejoin, miterlimit, dasharray, dashoffset, fillRule;
};

/// The painting properties an element computes to. `keepCurrentColor`: a
/// currentcolor paint stays the keyword (content a <use> instantiates).
inline Paint paintOf(const CSSComputedStyle& style, bool keepCurrentColor = false);

/// Finds the element a fragment reference (#id) names, in the page
using IdLookup = std::function<const DOMElement*(const std::string& id)>;

/// Finds what "file.svg#id" names, in a file the browser loaded (it starts
/// loading one it does not have, and answers null until that is there)
using ExternalLookup = std::function<const DOMElement*(const std::string& href)>;
inline ExternalLookup& externalLookup() {
    static ExternalLookup lookup;
    return lookup;
}

namespace detail {

inline std::string number(float v) {
    char text[32];
    std::snprintf(text, sizeof text, "%.5g", v);
    return text;
}

/// A paint's computed value (StyleResolver: none, currentcolor, url(...) or
/// rgb()/rgba()) for the rasterizer; `alpha` takes the colour's alpha
inline std::string hex(const CSSColor& c) {
    char text[16];
    std::snprintf(text, sizeof text, "#%02x%02x%02x", c.r, c.g, c.b);
    return text;
}

inline std::string paint(const std::string& computed, const CSSColor& currentColor, bool keepCurrentColor,
                         float& alpha) {
    alpha = 1;
    if (computed.empty() || computed == "none") return computed;
    CSSColor c;
    if (computed == "currentcolor") {
        if (keepCurrentColor) return "currentColor";
        c = currentColor;
    } else if (computed.compare(0, 4, "url(") == 0 || computed.compare(0, 4, "URL(") == 0) {
        // url(#id), without quotes and without the fallback after it
        std::string id;
        for (size_t i = 4; i < computed.size() && computed[i] != ')'; i++) {
            const char ch = computed[i];
            if (ch == '"' || ch == '\'' || ch == ' ') continue;
            if (ch == '<' || ch == '>' || ch == ';' || ch == '&') return "none";
            id += ch;
        }
        return "url(" + id + ")";
    } else if (!CSSColor::tryParse(computed, c)) {
        return std::string();
    }
    alpha = c.a / 255.0f;
    return hex(c);
}

/// A number, length or percentage in user units ("2", "1.5px", ".125rem",
/// "50%"); empty for a unit that has no meaning here
inline std::string length(const std::string& value, float fontSize) {
    if (value.empty()) return value;
    char* end = nullptr;
    const float v = std::strtof(value.c_str(), &end);
    if (end == value.c_str()) return std::string();
    const std::string unit(end);
    if (unit.empty() || unit == "px") return number(v);
    if (unit == "%") return number(v) + "%";
    if (unit == "em") return number(v * fontSize);
    if (unit == "rem") return number(v * 16.0f);
    if (unit == "pt") return number(v * 96.0f / 72.0f);
    if (unit == "pc") return number(v * 16.0f);
    if (unit == "in") return number(v * 96.0f);
    if (unit == "cm") return number(v * 96.0f / 2.54f);
    if (unit == "mm") return number(v * 96.0f / 25.4f);
    return std::string();
}

inline std::string lengthList(const std::string& value, float fontSize) {
    if (value.empty() || value == "none") return value;
    std::string out;
    size_t at = 0;
    while (at < value.size()) {
        size_t stop = value.find(' ', at);
        if (stop == std::string::npos) stop = value.size();
        const std::string one = length(value.substr(at, stop - at), fontSize);
        if (one.empty()) return "none";
        if (!out.empty()) out += ' ';
        out += one;
        at = stop + 1;
    }
    return out;
}

inline float opacity(const std::string& value) {
    if (value.empty()) return 1;
    return std::strtof(value.c_str(), nullptr);
}

inline void escape(const std::string& text, bool attribute, std::string& out) {
    for (char ch : text) {
        if (ch == '&') out += "&amp;";
        else if (ch == '<') out += "&lt;";
        else if (ch == '>' && !attribute) out += "&gt;";
        else if (ch == '"' && attribute) out += "&quot;";
        else out += ch;
    }
}

inline std::string lowered(const std::string& s) {
    std::string out = s;
    for (char& ch : out) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    return out;
}

/// The painting attributes the computed values stand for
inline bool isPaintingAttribute(const std::string& name) {
    static const char* const kNames[] = {
        "fill", "stroke", "stroke-width", "stroke-linecap", "stroke-linejoin", "stroke-miterlimit",
        "stroke-dasharray", "stroke-dashoffset", "fill-opacity", "stroke-opacity", "fill-rule", "color"};
    for (const char* known : kNames) if (name == known) return true;
    return false;
}

/// Elements the rasterizer keeps painting state for: the root, groups, the
/// shapes, and <use> (which becomes a group)
inline bool carriesPaint(const std::string& tag, bool root) {
    if (tag == "svg") return root;
    static const char* const kTags[] = {"g", "path", "rect", "circle", "ellipse", "line",
                                        "polyline", "polygon", "use"};
    for (const char* known : kTags) if (tag == known) return true;
    return false;
}

inline bool isShape(const std::string& tag) {
    return tag != "svg" && tag != "g" && tag != "use";
}

inline void declare(std::string& css, const char* property, const std::string& value) {
    css += property;
    css += ':';
    css += value;
    css += ';';
}

/// The declarations that turn `inherited` (null at the root: nothing
/// declared) into `own`
inline std::string difference(const Paint& own, const Paint* inherited) {
    static const Paint kNone;
    const Paint& from = inherited ? *inherited : kNone;
    std::string css;
    auto text = [&](const char* property, const std::string Paint::* field, const char* initial) {
        if (own.*field == from.*field) return;
        declare(css, property, (own.*field).empty() ? std::string(initial) : own.*field);
    };
    // color first: a currentColor paint after it takes the new colour, and
    // one that is inherited as the keyword is declared again for it
    const bool recolored = inherited && own.color != from.color;
    if (recolored) declare(css, "color", own.color);
    if (recolored && own.fill == "currentColor" && own.fill == from.fill) declare(css, "fill", own.fill);
    if (recolored && own.stroke == "currentColor" && own.stroke == from.stroke) declare(css, "stroke", own.stroke);
    text("fill", &Paint::fill, "#000000");
    text("stroke", &Paint::stroke, "none");
    if (std::fabs(own.fillAlpha - from.fillAlpha) > 0.0005f) declare(css, "fill-opacity", number(own.fillAlpha));
    if (std::fabs(own.strokeAlpha - from.strokeAlpha) > 0.0005f) declare(css, "stroke-opacity", number(own.strokeAlpha));
    text("stroke-width", &Paint::width, "1");
    text("stroke-linecap", &Paint::linecap, "butt");
    text("stroke-linejoin", &Paint::linejoin, "miter");
    text("stroke-miterlimit", &Paint::miterlimit, "4");
    text("stroke-dasharray", &Paint::dasharray, "none");
    text("stroke-dashoffset", &Paint::dashoffset, "0");
    text("fill-rule", &Paint::fillRule, "nonzero");
    return css;
}

inline bool isHidden(const CSSComputedStyle& style, bool shape) {
#pragma push_macro("None")
#undef None
    if (style.display == DisplayValue::None) return true;
#pragma pop_macro("None")
    // (a hidden group may hold visible shapes: only the shape itself is left out)
    return shape && style.visibility != Visibility::Visible;
}

/// "#id" of a use/gradient href or of a url(#id) paint; empty otherwise
inline std::string fragmentId(const std::string& value) {
    size_t at = 0;
    if (value.compare(0, 4, "url(") == 0) at = 4;
    if (at >= value.size() || value[at] != '#') return std::string();
    size_t end = value.find(')', at);
    if (end == std::string::npos) end = value.size();
    return value.substr(at + 1, end - at - 1);
}

/// `css` without its declarations of transform and of the properties about
/// it: the rasterizer reads transform from a style too, and the computed one
/// is written as the attribute
inline std::string withoutTransforms(const std::string& css) {
    static const char* const kNames[] = {"transform", "transform-origin", "transform-box", "-webkit-transform",
                                         "-webkit-transform-origin", "translate", "rotate", "scale"};
    std::string out;
    size_t at = 0;
    while (at < css.size()) {
        // To the next ';' that is not inside parentheses or quotes
        size_t end = at;
        int depth = 0;
        char quote = 0;
        for (; end < css.size(); end++) {
            const char ch = css[end];
            if (quote) { if (ch == quote) quote = 0; }
            else if (ch == '"' || ch == '\'') quote = ch;
            else if (ch == '(') depth++;
            else if (ch == ')') depth--;
            else if (ch == ';' && depth <= 0) break;
        }
        const std::string one = css.substr(at, end - at);
        at = end + 1;
        const size_t first = one.find_first_not_of(" \t\r\n"), colon = one.find(':');
        if (first == std::string::npos) continue;
        std::string name = colon == std::string::npos || colon < first ? one.substr(first) : one.substr(first, colon - first);
        while (!name.empty() && name.back() == ' ') name.pop_back();
        name = lowered(name);
        bool drop = false;
        for (const char* known : kNames) drop = drop || name == known;
        if (drop) continue;
        if (!out.empty()) out += ';';
        out += one;
    }
    return out;
}

/// pathLength (SVG 2 §9.6.1): the dashes are measured in a path length the
/// author gives; the rasterizer measures them in user units
inline void scaleDashes(Paint& paint, double factor) {
    if (!(factor > 0) || !std::isfinite(factor)) return;
    auto scaled = [factor](const std::string& list) {
        std::string out;
        const char* at = list.c_str();
        while (*at) {
            char* end = nullptr;
            const float v = std::strtof(at, &end);
            if (end == at) return list;
            if (*end == '%') return list;
            if (!out.empty()) out += ' ';
            out += number(static_cast<float>(v * factor));
            for (at = end; *at == ' ' || *at == ','; at++) {}
        }
        return out;
    };
    if (!paint.dasharray.empty() && paint.dasharray != "none") paint.dasharray = scaled(paint.dasharray);
    if (!paint.dashoffset.empty()) paint.dashoffset = scaled(paint.dashoffset);
}

struct Writer {
    CSSEngine* engine = nullptr;
    const DOMElement* root = nullptr;
    std::vector<std::string> references;   // ids named by href and url(#id), in order
    std::vector<const DOMElement*> externals;   // elements of other files named by <use>
    bool inOtherFile = false;   // the element is such a one: a <use> in it that names a file (its own, say) is dropped
    std::string out;

    void refer(const std::string& value) {
        const std::string id = fragmentId(value);
        if (id.empty()) return;
        for (const std::string& known : references) if (known == id) return;
        if (references.size() < 256) references.push_back(id);
    }

    SvgGeometry::StyleLookup styles() const {
        CSSEngine* from = engine;
        return [from](const DOMElement* e) -> const CSSComputedStyle* {
            return from ? from->getComputedStyle(const_cast<DOMElement*>(e)) : nullptr;
        };
    }

    /// What percentages in the element are of (without a viewBox: the size
    /// attributes of the <svg>, its box is not laid out yet)
    SvgGeometry::Box viewportAround(const DOMElement* element) const {
        auto size = [this](const char* name, double fallback) {
            const double v = root ? std::strtod(root->getAttribute(name).c_str(), nullptr) : 0;
            return v > 0 ? v : fallback;
        };
        return SvgGeometry::viewportOf(SvgGeometry::viewportElement(element), {0, 0, size("width", 300), size("height", 150)});
    }

    /// The attributes CSS stands above: its transform, the geometry
    /// properties (cx, r, d, ...) and the size of a rect
    std::vector<std::pair<std::string, std::string>> overriding(const DOMElement* element, const std::string& tag,
                                                                const CSSComputedStyle& style) const {
        std::vector<std::pair<std::string, std::string>> out;
        if (SvgGeometry::hasCssTransform(&style)) {
            const ZepraBrowser::Affine m = SvgGeometry::ownTransform(element, styles(), viewportAround(element));
            std::string text = "matrix(";
            for (float v : {m.a, m.b, m.c, m.d, m.e, m.f}) text += (text.back() == '(' ? "" : " ") + number(v);
            out.emplace_back("transform", text + ")");
        } else if (style.transform == "none") {
            out.emplace_back("transform", "");
        }
        if (style.effects) {
            const CSSComputedStyle::Effects& e = *style.effects;
            const std::pair<const char*, const std::string&> fields[] = {
                {"cx", e.cx}, {"cy", e.cy}, {"r", e.r}, {"x", e.x}, {"y", e.y}, {"rx", e.rx}, {"ry", e.ry}};
            for (const auto& [name, value] : fields) {
                const std::string text = length(value, style.fontSize);
                if (!text.empty()) out.emplace_back(name, text);
            }
            if (!e.d.empty()) out.emplace_back("d", e.d == "none" ? std::string() : e.d);
        }
        if (tag == "rect") {
            if (style.width.unit == CSSLength::Unit::Px) out.emplace_back("width", number(style.width.value));
            if (style.height.unit == CSSLength::Unit::Px) out.emplace_back("height", number(style.height.value));
            if (style.width.unit == CSSLength::Unit::Percent) out.emplace_back("width", number(style.width.value) + "%");
            if (style.height.unit == CSSLength::Unit::Percent) out.emplace_back("height", number(style.height.value) + "%");
        }
        return out;
    }

    /// A <text>: a group with its attributes and a path for each run of glyphs
    void writeText(const DOMElement* text, const CSSComputedStyle& style, const Paint* inherited, bool reusable) {
        if (isHidden(style, false)) return;
        Paint own = paintOf(style, reusable);
        refer(own.fill);
        refer(own.stroke);
        own.fillRule = "nonzero";
        std::string css = difference(own, inherited);
        if (style.opacity < 0.9995f) declare(css, "opacity", number(style.opacity < 0 ? 0 : style.opacity));
        out += "<g";
        auto attribute = [this](const char* name, const std::string& value) {
            if (value.empty()) return;
            out += ' ';
            out += name;
            out += "=\"";
            escape(value, true, out);
            out += '"';
        };
        attribute("id", text->getAttribute("id"));
        std::string transform = text->getAttribute("transform");
        for (const auto& [name, value] : overriding(text, "text", style)) if (name == "transform") transform = value;
        attribute("transform", transform);
        attribute("style", css);
        out += '>';
        for (const SvgGeometry::TextRun& run : SvgGeometry::layoutText(text, styles(), viewportAround(text))) {
            if (run.path.empty()) continue;
            const CSSComputedStyle* runStyle = run.element == text ? &style : engine->getComputedStyle(const_cast<DOMElement*>(run.element));
            if (!runStyle || isHidden(*runStyle, true)) continue;
            Paint paint = paintOf(*runStyle, reusable);
            paint.fillRule = "nonzero";
            if (run.element != text) {
                refer(paint.fill);
                refer(paint.stroke);
            }
            out += "<path";
            attribute("transform", "translate(" + number(static_cast<float>(run.x)) + " " + number(static_cast<float>(run.y)) + ")");
            attribute("style", difference(paint, &own));
            out += " d=\"" + run.path + "\"/>";
        }
        out += "</g>";
    }

    /// `reusable`: the content is instantiated by <use> (see the file comment)
    void write(const DOMElement* element, const Paint* inherited, bool isRoot, bool reusable, int depth) {
        const std::string& name = element->tagName();
        const std::string tag = lowered(name);
        // Nothing of these is painted (their content can hold markup that is not SVG)
        if (tag == "script" || tag == "title" || tag == "desc" || tag == "metadata" || tag == "foreignobject") return;
        if (tag == "symbol" || tag == "defs") reusable = true;
        if (tag == "text" && engine) {
            if (const CSSComputedStyle* style = engine->getComputedStyle(const_cast<DOMElement*>(element)))
                writeText(element, *style, inherited, reusable);
            return;
        }

        const CSSComputedStyle* style =
            engine && carriesPaint(tag, isRoot) ? engine->getComputedStyle(const_cast<DOMElement*>(element)) : nullptr;
        Paint own;
        std::string css;
        std::vector<std::pair<std::string, std::string>> replaced;   // attributes CSS stands above
        if (style) {
            own = paintOf(*style, reusable);
            if (!isRoot) replaced = overriding(element, tag, *style);
            const std::string pathLength = element->hasAttribute("pathLength") ? element->getAttribute("pathLength")
                                                                              : element->getAttribute("pathlength");
            if (isShape(tag) && !pathLength.empty() && !own.dasharray.empty() && own.dasharray != "none") {
                std::vector<SvgGeometry::Segment> outline;
                const double given = std::strtod(pathLength.c_str(), nullptr);
                if (given > 0 && SvgGeometry::outlineOf(element, style, viewportAround(element), outline))
                    scaleDashes(own, SvgGeometry::totalLength(outline) / given);
            }
            Paint base;
            if (isRoot) {
                // (the root's color is what the rasterizer starts with)
                base.color = own.color;
                inherited = &base;
            }
            css = difference(own, inherited);
            refer(own.fill);
            refer(own.stroke);
            if (!isRoot) {
                if (isHidden(*style, isShape(tag))) css += "display:none;";
                // (the root's opacity is its box's)
                if (style->opacity < 0.9995f) declare(css, "opacity", number(style->opacity < 0 ? 0 : style->opacity));
            }
        }

        out += '<';
        out += name;
        // (SvgRaster: this document is an inline <svg>, its viewport the element's box)
        if (isRoot) out += " data-zepra-inline=\"1\"";
        std::string inlineStyle;
        for (const auto& attr : element->attributes()) {
            if (attr.first == "style") {
                inlineStyle = attr.second;
                continue;
            }
            if (style && isPaintingAttribute(attr.first)) continue;
            bool above = false;
            for (const auto& r : replaced) above = above || r.first == attr.first;
            if (above) continue;
            if (tag == "use" && (attr.first == "href" || attr.first == "xlink:href") && !attr.second.empty() &&
                attr.second[0] != '#') {
                const DOMElement* target = !inOtherFile && externalLookup() ? externalLookup()(attr.second) : nullptr;
                if (!target) continue;
                if (std::find(externals.begin(), externals.end(), target) == externals.end()) externals.push_back(target);
                out += ' ';
                out += attr.first;
                out += "=\"#";
                escape(target->getAttribute("id"), true, out);
                out += '"';
                continue;
            }
            if (attr.first == "href" || attr.first == "xlink:href") refer(attr.second);
            else if (!style && (attr.first == "fill" || attr.first == "stroke")) refer(attr.second);
            out += ' ';
            out += attr.first;
            out += "=\"";
            escape(attr.second, true, out);
            out += '"';
        }
        for (const auto& r : replaced) {
            if (r.second.empty()) continue;
            out += ' ';
            out += r.first;
            out += "=\"";
            escape(r.second, true, out);
            out += '"';
        }
        if (style && !inlineStyle.empty()) inlineStyle = withoutTransforms(inlineStyle);
        if (!inlineStyle.empty() || !css.empty()) {
            // The computed values go last: they are the cascade's answer,
            // also for what the style attribute itself declares
            while (!inlineStyle.empty() && (inlineStyle.back() == ';' || inlineStyle.back() == ' ')) inlineStyle.pop_back();
            if (!inlineStyle.empty() && !css.empty()) inlineStyle += ';';
            out += " style=\"";
            escape(inlineStyle + css, true, out);
            out += '"';
        }

        bool any = false;
        const bool rawText = tag == "style";
        for (const auto& child : element->childNodes()) {
            if (child->nodeType() == NodeType::Element) {
                if (depth >= 256) continue;
                if (!any) out += '>';
                any = true;
                write(static_cast<const DOMElement*>(child.get()), style ? &own : inherited, false, reusable, depth + 1);
            } else if (child->nodeType() == NodeType::Text) {
                if (!any) out += '>';
                any = true;
                if (rawText) out += child->nodeValue();
                else escape(child->nodeValue(), false, out);
            }
        }
        // The root also holds what the document refers to outside of it
        if (isRoot) any = writeReferenced(any) || any;
        if (!any) {
            out += "/>";
            return;
        }
        out += "</";
        out += name;
        out += '>';
    }

    bool inside(const DOMElement* element, const DOMElement* ancestor) const {
        for (const DOMNode* n = element; n; n = n->parentNode()) if (n == ancestor) return true;
        return false;
    }

    IdLookup lookup;

    /// The referenced elements that are not in the <svg>, in a <defs>; they
    /// may refer to more (a symbol's gradient, a gradient's template)
    bool writeReferenced(bool rootOpen) {
        bool open = false;
        for (const DOMElement* target : externals) {
            Writer other;
            other.root = target;
            other.inOtherFile = true;
            if (DOMDocument* file = target->ownerDocument())
                other.lookup = [file](const std::string& id) -> const DOMElement* { return file->getElementById(id); };
            other.write(target, nullptr, false, true, 1);
            other.writeReferenced(true);
            if (!rootOpen && !open) out += '>';
            out += open ? "" : "<defs>";
            open = true;
            out += other.out;
        }
        if (!lookup) {
            if (open) out += "</defs>";
            return open;
        }
        std::vector<const DOMElement*> written;
        for (size_t i = 0; i < references.size() && out.size() < (4u << 20); i++) {
            const DOMElement* target = lookup(references[i]);
            if (!target || inside(target, root) || inside(root, target)) continue;
            bool covered = false;
            for (const DOMElement* w : written) covered = covered || inside(target, w);
            if (covered) continue;
            if (!open) {
                if (!rootOpen) out += '>';
                out += "<defs>";
                open = true;
            }
            // It carries what differs from where it stands: that much is its own
            Paint around;
            const Paint* inherited = nullptr;
            const DOMElement* parent =
                target->parentNode() && target->parentNode()->nodeType() == NodeType::Element
                    ? static_cast<const DOMElement*>(target->parentNode()) : nullptr;
            if (const CSSComputedStyle* parentStyle =
                    engine && parent ? engine->getComputedStyle(const_cast<DOMElement*>(parent)) : nullptr) {
                around = paintOf(*parentStyle, true);
                inherited = &around;
            }
            write(target, inherited, false, true, 1);
            written.push_back(target);
        }
        if (open) out += "</defs>";
        return open;
    }
};

}  // namespace detail

inline Paint paintOf(const CSSComputedStyle& style, bool keepCurrentColor) {
    static const CSSComputedStyle::SvgPaint kUndeclared;
    const CSSComputedStyle::SvgPaint& p = style.svgPaint ? *style.svgPaint : kUndeclared;
    Paint out;
    float fillColorAlpha = 1, strokeColorAlpha = 1;
    out.color = detail::hex(style.color);
    out.fill = detail::paint(style.fill, style.color, keepCurrentColor, fillColorAlpha);
    out.stroke = detail::paint(p.stroke, style.color, keepCurrentColor, strokeColorAlpha);
    out.fillAlpha = fillColorAlpha * detail::opacity(p.fillOpacity);
    out.strokeAlpha = strokeColorAlpha * detail::opacity(p.strokeOpacity);
    out.width = detail::length(p.strokeWidth, style.fontSize);
    out.linecap = p.strokeLinecap;
    out.linejoin = p.strokeLinejoin;
    out.miterlimit = p.strokeMiterlimit;
    out.dasharray = detail::lengthList(p.strokeDasharray, style.fontSize);
    out.dashoffset = detail::length(p.strokeDashoffset, style.fontSize);
    out.fillRule = p.fillRule;
    return out;
}

/// The <svg> element's subtree as an SVG document, each element carrying the
/// painting properties `engine` computed for it. Without an engine the
/// attributes are written as they are. `lookup` finds the elements that
/// <use> and url(#id) name outside the <svg>; by default the element's
/// document is searched.
inline std::string serialize(const DOMElement* svg, CSSEngine* engine, IdLookup lookup = nullptr) {
    if (!svg) return std::string();
    detail::Writer writer;
    writer.engine = engine;
    writer.root = svg;
    writer.lookup = std::move(lookup);
    if (!writer.lookup) {
        if (DOMDocument* document = svg->ownerDocument())
            writer.lookup = [document](const std::string& id) -> const DOMElement* { return document->getElementById(id); };
    }
    writer.write(svg, nullptr, true, false, 0);
    return std::move(writer.out);
}

/// An SVG file used as an image, with its text written as paths (the
/// rasterizer draws none). The text is returned as it is when it has none.
std::string withTextAsPaths(const std::string& svg);

/// One <text> as a group of paths, painted as `engine` computes it
inline std::string textAsPaths(const DOMElement* text, CSSEngine* engine) {
    const CSSComputedStyle* style = engine ? engine->getComputedStyle(const_cast<DOMElement*>(text)) : nullptr;
    if (!style) return std::string();
    detail::Writer writer;
    writer.engine = engine;
    writer.root = SvgGeometry::viewportElement(text);
    writer.writeText(text, *style, nullptr, false);
    return std::move(writer.out);
}

}  // namespace SvgInline
}  // namespace Zepra::WebCore
