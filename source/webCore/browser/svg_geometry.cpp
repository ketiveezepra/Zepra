// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file svg_geometry.cpp
 * @brief The geometry of the elements inside an <svg> (see svg_geometry.hpp)
 */

#include "browser/svg_geometry.hpp"
#include "browser/svg_text.hpp"

#include "browser/dom.hpp"
#include "css/css_computed_style.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace Zepra::WebCore {
namespace SvgGeometry {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kMaxDepth = 128;
constexpr int kMaxSteps = 1000000;
constexpr int kReferenceSteps = 200;   // finding an id looks through the document

/// One measurement of an element, however it recurses (into content, through
/// <use>, through transform-box: fill-box). A page can nest <use> so that the
/// work doubles at every level, or in a ring: it is cut off, not finished.
struct Walk {
    Walk() { if (depth++ == 0) steps = 0; }
    ~Walk() { depth--; }
    Walk(const Walk&) = delete;
    Walk& operator=(const Walk&) = delete;
    static bool spend(size_t cost) {
        if (cost > static_cast<size_t>(kMaxSteps - steps)) steps = kMaxSteps;
        else steps += static_cast<int>(cost);
        return depth <= kMaxDepth && steps < kMaxSteps;
    }
    static thread_local int depth, steps;
};
thread_local int Walk::depth = 0;
thread_local int Walk::steps = 0;

std::string lowered(std::string s) {
    for (char& ch : s) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    return s;
}

const DOMElement* elementOf(const DOMNode* node) {
    return node && node->nodeType() == NodeType::Element ? static_cast<const DOMElement*>(node) : nullptr;
}

bool isSvgRootTag(const DOMElement* element) { return element && lowered(element->tagName()) == "svg"; }

/// An attribute under its SVG name, or as the HTML parser may have kept it
std::string attributeOf(const DOMElement* element, const char* name) {
    if (element->hasAttribute(name)) return element->getAttribute(name);
    return element->getAttribute(lowered(name));
}

/// Numbers separated by white space and at most one comma each
struct NumberReader {
    const std::string& text;
    size_t at = 0;

    void skip() {
        while (at < text.size() && (std::isspace(static_cast<unsigned char>(text[at])) || text[at] == ',')) at++;
    }
    bool atNumber() {
        skip();
        if (at >= text.size()) return false;
        const char ch = text[at];
        return (ch >= '0' && ch <= '9') || ch == '-' || ch == '+' || ch == '.';
    }
    bool number(double& out) {
        if (!atNumber()) return false;
        // By hand: strtod also reads hex, "inf" and "nan", and depends on the locale
        size_t i = at;
        bool digits = false;
        if (text[i] == '-' || text[i] == '+') i++;
        while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i]))) { i++; digits = true; }
        if (i < text.size() && text[i] == '.') {
            i++;
            while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i]))) { i++; digits = true; }
        }
        if (!digits) return false;
        if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
            size_t e = i + 1;
            if (e < text.size() && (text[e] == '-' || text[e] == '+')) e++;
            if (e < text.size() && std::isdigit(static_cast<unsigned char>(text[e]))) {
                while (e < text.size() && std::isdigit(static_cast<unsigned char>(text[e]))) e++;
                i = e;
            }
        }
        out = std::strtod(text.substr(at, i - at).c_str(), nullptr);
        at = i;
        return std::isfinite(out);
    }
    /// An arc's flag: one digit, which may touch what follows it
    bool flag(bool& out) {
        skip();
        if (at >= text.size() || (text[at] != '0' && text[at] != '1')) return false;
        out = text[at++] == '1';
        return true;
    }
};

Segment lineOf(Point a, Point b) { return {a, a, b, b, true}; }
Segment curveOf(Point a, Point c1, Point c2, Point b) { return {a, c1, c2, b, false}; }

/// An elliptical arc (SVG 2 §B.2) as cubic curves, a quarter turn each at most
void addArc(std::vector<Segment>& out, Point from, double rx, double ry, double degrees, bool large, bool sweep, Point to) {
    if (from.x == to.x && from.y == to.y) return;
    rx = std::fabs(rx);
    ry = std::fabs(ry);
    if (rx == 0 || ry == 0) {
        out.push_back(lineOf(from, to));
        return;
    }
    const double phi = degrees * kPi / 180, cosPhi = std::cos(phi), sinPhi = std::sin(phi);
    const double dx = (from.x - to.x) / 2, dy = (from.y - to.y) / 2;
    const double x1 = cosPhi * dx + sinPhi * dy, y1 = -sinPhi * dx + cosPhi * dy;
    const double reach = x1 * x1 / (rx * rx) + y1 * y1 / (ry * ry);
    if (reach > 1) {   // too small to join the ends: grown until it does
        rx *= std::sqrt(reach);
        ry *= std::sqrt(reach);
    }
    const double under = rx * rx * y1 * y1 + ry * ry * x1 * x1;
    if (!std::isfinite(under) || !std::isfinite(rx * rx * ry * ry)) {   // radii past what a double squares: flat
        out.push_back(lineOf(from, to));
        return;
    }
    double k = under > 0 ? std::sqrt(std::max(0.0, (rx * rx * ry * ry - under) / under)) : 0;
    if (large == sweep) k = -k;
    const double cx1 = k * rx * y1 / ry, cy1 = -k * ry * x1 / rx;
    const double cx = cosPhi * cx1 - sinPhi * cy1 + (from.x + to.x) / 2;
    const double cy = sinPhi * cx1 + cosPhi * cy1 + (from.y + to.y) / 2;
    const double start = std::atan2((y1 - cy1) / ry, (x1 - cx1) / rx);
    double turn = std::atan2((-y1 - cy1) / ry, (-x1 - cx1) / rx) - start;
    if (!std::isfinite(turn) || !std::isfinite(cx) || !std::isfinite(cy)) {   // (tiny radii, far apart ends)
        out.push_back(lineOf(from, to));
        return;
    }
    if (sweep && turn < 0) turn += 2 * kPi;
    if (!sweep && turn > 0) turn -= 2 * kPi;
    const int pieces = std::max(1, static_cast<int>(std::ceil(std::fabs(turn) / (kPi / 2) - 1e-9)));
    const double step = turn / pieces, handle = 4.0 / 3.0 * std::tan(step / 4);
    auto place = [&](double ux, double uy) {
        return Point{cx + cosPhi * rx * ux - sinPhi * ry * uy, cy + sinPhi * rx * ux + cosPhi * ry * uy};
    };
    Point at = from;
    for (int i = 0; i < pieces; i++) {
        const double a = start + i * step, b = a + step;
        const Point end = i == pieces - 1 ? to : place(std::cos(b), std::sin(b));
        out.push_back(curveOf(at, place(std::cos(a) - handle * std::sin(a), std::sin(a) + handle * std::cos(a)),
                              place(std::cos(b) + handle * std::sin(b), std::sin(b) - handle * std::cos(b)), end));
        at = end;
    }
}

Point at(const Segment& s, double t) {
    if (s.line) return {s.from.x + (s.to.x - s.from.x) * t, s.from.y + (s.to.y - s.from.y) * t};
    const double u = 1 - t, a = u * u * u, b = 3 * u * u * t, c = 3 * u * t * t, d = t * t * t;
    return {a * s.from.x + b * s.control1.x + c * s.control2.x + d * s.to.x,
            a * s.from.y + b * s.control1.y + c * s.control2.y + d * s.to.y};
}

/// The length of a segment from its start to parameter `end`: the speed
/// integrated by Gauss-Legendre quadrature over eight parts
double lengthTo(const Segment& s, double end) {
    if (s.line) return std::hypot(s.to.x - s.from.x, s.to.y - s.from.y) * end;
    static const double kNode[] = {0, 0.5384693101056831, 0.9061798459386640};
    static const double kWeight[] = {0.5688888888888889, 0.4786286704993665, 0.2369268850561891};
    auto speed = [&](double t) {
        const double u = 1 - t, a = 3 * u * u, b = 6 * u * t, c = 3 * t * t;
        return std::hypot(a * (s.control1.x - s.from.x) + b * (s.control2.x - s.control1.x) + c * (s.to.x - s.control2.x),
                          a * (s.control1.y - s.from.y) + b * (s.control2.y - s.control1.y) + c * (s.to.y - s.control2.y));
    };
    constexpr int kParts = 8;
    double sum = 0;
    for (int i = 0; i < kParts; i++) {
        const double half = end / kParts / 2, middle = (2 * i + 1) * half;
        sum += kWeight[0] * half * speed(middle);
        for (int n = 1; n < 3; n++) sum += kWeight[n] * half * (speed(middle - half * kNode[n]) + speed(middle + half * kNode[n]));
    }
    return sum;
}

struct Extent {
    bool any = false;
    double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    void add(double x, double y) {
        if (!any) { x0 = x1 = x; y0 = y1 = y; any = true; return; }
        x0 = std::min(x0, x); x1 = std::max(x1, x);
        y0 = std::min(y0, y); y1 = std::max(y1, y);
    }
    void add(const Segment& s) {
        add(s.from.x, s.from.y);
        add(s.to.x, s.to.y);
        if (s.line) return;
        // Where a coordinate turns round: the roots of its derivative
        auto turns = [&](double p0, double p1, double p2, double p3) {
            const double a = -p0 + 3 * p1 - 3 * p2 + p3, b = 2 * (p0 - 2 * p1 + p2), c = p1 - p0;
            auto take = [&](double t) { if (t > 0 && t < 1) { const Point p = SvgGeometry::at(s, t); add(p.x, p.y); } };
            if (std::fabs(a) < 1e-12) {
                if (std::fabs(b) > 1e-12) take(-c / b);
                return;
            }
            const double under = b * b - 4 * a * c;
            if (under < 0) return;
            take((-b + std::sqrt(under)) / (2 * a));
            take((-b - std::sqrt(under)) / (2 * a));
        };
        turns(s.from.x, s.control1.x, s.control2.x, s.to.x);
        turns(s.from.y, s.control1.y, s.control2.y, s.to.y);
    }
};

/// A length in user units; percentages are of `reference`
double lengthOf(const std::string& text, double reference, double fontSize, double fallback) {
    char* end = nullptr;
    const double v = std::strtod(text.c_str(), &end);
    if (end == text.c_str() || !std::isfinite(v)) return fallback;
    while (*end == ' ') end++;
    std::string unit = lowered(end);
    while (!unit.empty() && unit.back() == ' ') unit.pop_back();
    if (unit == "%") return v / 100 * reference;
    if (unit == "em") return v * fontSize;
    if (unit == "rem" || unit == "pc") return v * 16;
    if (unit == "ex" || unit == "ch") return v * fontSize / 2;
    if (unit == "pt") return v * 96 / 72;
    if (unit == "in") return v * 96;
    if (unit == "cm") return v * 96 / 2.54;
    if (unit == "mm") return v * 96 / 25.4;
    return v;
}

struct Reader {
    const DOMElement* element;
    const CSSComputedStyle* style;
    const Box& viewport;

    /// `attribute` or, above it, the CSS geometry property of that name
    double length(const char* attribute, char axis, double fallback, std::string CSSComputedStyle::Effects::* property = nullptr) const {
        std::string text;
        if (property && style && style->effects) text = (*style->effects).*property;
        if (text == "auto") return fallback;
        if (text.empty()) text = attributeOf(element, attribute);
        if (text.empty()) return fallback;
        const double reference = axis == 'x' ? viewport.width : axis == 'y' ? viewport.height
            : std::sqrt((viewport.width * viewport.width + viewport.height * viewport.height) / 2);
        return lengthOf(text, reference, style ? style->fontSize : 16, fallback);
    }
    /// The width or height of a rect or image: `width: 60px` in CSS sizes it
    double size(bool horizontal) const {
        if (style) {
            const CSSLength& css = horizontal ? style->width : style->height;
            if (css.unit == CSSLength::Unit::Px) return css.value;
            if (css.unit == CSSLength::Unit::Percent) return css.value / 100 * (horizontal ? viewport.width : viewport.height);
        }
        return length(horizontal ? "width" : "height", horizontal ? 'x' : 'y', 0);
    }
};

void addEllipse(std::vector<Segment>& out, double cx, double cy, double rx, double ry) {
    const Point right{cx + rx, cy}, left{cx - rx, cy};
    addArc(out, right, rx, ry, 0, false, true, {cx, cy + ry});
    addArc(out, {cx, cy + ry}, rx, ry, 0, false, true, left);
    addArc(out, left, rx, ry, 0, false, true, {cx, cy - ry});
    addArc(out, {cx, cy - ry}, rx, ry, 0, false, true, right);
}

bool readViewBox(const DOMElement* svg, Box& out) {
    const std::string text = attributeOf(svg, "viewBox");
    NumberReader reader{text};
    return reader.number(out.x) && reader.number(out.y) && reader.number(out.width) && reader.number(out.height) &&
           out.width > 0 && out.height > 0;
}

/// The size of an <svg> inside another
Box nestedSize(const DOMElement* svg, const Box& viewport) {
    const Reader read{svg, nullptr, viewport};
    return {read.length("x", 'x', 0), read.length("y", 'y', 0), read.length("width", 'x', viewport.width),
            read.length("height", 'y', viewport.height)};
}

/// From inside a nested <svg> to the user units around it
Affine nestedTransform(const DOMElement* svg, const Box& viewport) {
    const Box size = nestedSize(svg, viewport);
    return Affine::translation(static_cast<float>(size.x), static_cast<float>(size.y)) *
           viewBoxTransform(svg, size.width, size.height);
}

void grow(Extent& extent, const Box& box, const Affine& matrix) {
    float x = static_cast<float>(box.x), y = static_cast<float>(box.y);
    float w = static_cast<float>(box.width), h = static_cast<float>(box.height);
    matrix.mapRect(x, y, w, h);
    extent.add(x, y);
    extent.add(static_cast<double>(x) + w, static_cast<double>(y) + h);
}

bool boxOf(const DOMElement* element, const StyleLookup& styles, const Box& viewport, Box& out);

/// The content of a container (g, svg, a, switch, symbol), in its user units
bool contentBox(const DOMElement* element, const StyleLookup& styles, const Box& viewport, Box& out) {
    Extent extent;
    for (const auto& node : element->childNodes()) {
        const DOMElement* child = elementOf(node.get());
        if (!child) continue;
        Box box;
        if (!boxOf(child, styles, viewport, box)) continue;
        Affine matrix = ownTransform(child, styles, viewport);
        if (isSvgRootTag(child)) matrix = nestedTransform(child, viewport);
        grow(extent, box, matrix);
    }
    if (!extent.any) return false;
    out = {extent.x0, extent.y0, extent.x1 - extent.x0, extent.y1 - extent.y0};
    return true;
}

const DOMElement* referencedBy(const DOMElement* use) {
    std::string href = use->getAttribute("href");
    if (href.empty()) href = use->getAttribute("xlink:href");
    if (href.size() < 2 || href[0] != '#' || !use->ownerDocument()) return nullptr;
    return use->ownerDocument()->getElementById(href.substr(1));
}

bool boxOf(const DOMElement* element, const StyleLookup& styles, const Box& viewport, Box& out) {
    Walk walk;
    if (!Walk::spend(1)) return false;
    const std::string tag = lowered(element->tagName());
    const CSSComputedStyle* style = styles ? styles(element) : nullptr;
#pragma push_macro("None")
#undef None
    if (style && style->display == DisplayValue::None) return false;
#pragma pop_macro("None")
    std::vector<Segment> outline;
    if (outlineOf(element, style, viewport, outline)) {
        Walk::spend(outline.size() / 8);
        Extent extent;
        for (const Segment& s : outline) extent.add(s);
        if (!extent.any) return false;
        out = {extent.x0, extent.y0, extent.x1 - extent.x0, extent.y1 - extent.y0};
        return true;
    }
    if (tag == "svg") return contentBox(element, styles, viewportOf(element, nestedSize(element, viewport)), out);
    if (tag == "g" || tag == "a" || tag == "switch") return contentBox(element, styles, viewport, out);
    const Reader read{element, style, viewport};
    if (tag == "image" || tag == "foreignobject") {
        out = {read.length("x", 'x', 0, &CSSComputedStyle::Effects::x), read.length("y", 'y', 0, &CSSComputedStyle::Effects::y),
               read.size(true), read.size(false)};
        return true;
    }
    if (tag == "use") {
        if (!Walk::spend(kReferenceSteps)) return false;
        const DOMElement* target = referencedBy(element);
        if (!target) return false;
        for (const DOMNode* n = element; n; n = n->parentNode()) if (n == target) return false;   // it holds itself
        Box box;
        const std::string targetTag = lowered(target->tagName());
        Extent extent;
        const Affine moved = Affine::translation(static_cast<float>(read.length("x", 'x', 0)), static_cast<float>(read.length("y", 'y', 0)));
        if (targetTag == "symbol") {
            const double w = read.length("width", 'x', viewport.width), h = read.length("height", 'y', viewport.height);
            if (!contentBox(target, styles, viewport, box)) return false;
            grow(extent, box, moved * viewBoxTransform(target, w, h));
        } else {
            if (!boxOf(target, styles, viewport, box)) return false;
            grow(extent, box, moved * ownTransform(target, styles, viewport));
        }
        out = {extent.x0, extent.y0, extent.x1 - extent.x0, extent.y1 - extent.y0};
        return true;
    }
    if (tag == "text" || tag == "tspan" || tag == "textpath") {
        double advance = 0;
        size_t characters = 0;
        return textExtent(element, styles, viewport, out, advance, characters);
    }
    return false;
}

}  // namespace

std::vector<Segment> parsePath(const std::string& d) {
    std::vector<Segment> out;
    NumberReader read{d};
    Point here, start, control;
    char command = 0, previous = 0;
    for (;;) {
        read.skip();
        if (read.at >= d.size()) break;
        if (std::isalpha(static_cast<unsigned char>(d[read.at]))) command = d[read.at++];
        else if (!command || command == 'z' || command == 'Z' || !read.atNumber()) break;
        const char kind = static_cast<char>(std::toupper(static_cast<unsigned char>(command)));
        const bool relative = command != kind;
        if (out.empty() && !previous && kind != 'M') break;   // a path starts with a moveto
        auto point = [&](Point& p) {
            if (!read.number(p.x) || !read.number(p.y)) return false;
            if (relative) { p.x += here.x; p.y += here.y; }
            return true;
        };
        // The control point an S or T continues from the curve before it
        const char pair = kind == 'S' ? 'C' : kind == 'T' ? 'Q' : kind;
        const Point mirrored = (previous == pair || previous == kind) ? Point{2 * here.x - control.x, 2 * here.y - control.y} : here;
        bool ok = true;
        Point p, c1, c2;
        switch (kind) {
            case 'M':
                if (!(ok = point(p))) break;
                here = start = p;
                command = relative ? 'l' : 'L';   // more pairs are lines
                break;
            case 'L':
                if (!(ok = point(p))) break;
                out.push_back(lineOf(here, p));
                here = p;
                break;
            case 'H':
            case 'V': {
                double v = 0;
                if (!(ok = read.number(v))) break;
                p = here;
                if (kind == 'H') p.x = relative ? here.x + v : v;
                else p.y = relative ? here.y + v : v;
                out.push_back(lineOf(here, p));
                here = p;
                break;
            }
            case 'C':
            case 'S':
                if (kind == 'C') ok = point(c1);
                else c1 = mirrored;
                if (!(ok = ok && point(c2) && point(p))) break;
                out.push_back(curveOf(here, c1, c2, p));
                control = c2;
                here = p;
                break;
            case 'Q':
            case 'T':
                if (kind == 'Q') ok = point(c1);
                else c1 = mirrored;
                if (!(ok = ok && point(p))) break;
                out.push_back(curveOf(here, {here.x + 2.0 / 3 * (c1.x - here.x), here.y + 2.0 / 3 * (c1.y - here.y)},
                                      {p.x + 2.0 / 3 * (c1.x - p.x), p.y + 2.0 / 3 * (c1.y - p.y)}, p));
                control = c1;
                here = p;
                break;
            case 'A': {
                double rx = 0, ry = 0, angle = 0;
                bool large = false, sweep = false;
                if (!(ok = read.number(rx) && read.number(ry) && read.number(angle) && read.flag(large) &&
                           read.flag(sweep) && point(p))) break;
                addArc(out, here, rx, ry, angle, large, sweep, p);
                here = p;
                break;
            }
            case 'Z':
                if (here.x != start.x || here.y != start.y) out.push_back(lineOf(here, start));
                here = start;
                break;
            default:
                ok = false;
        }
        if (!ok) break;
        previous = kind;
    }
    return out;
}

bool outlineOf(const DOMElement* element, const CSSComputedStyle* style, const Box& viewport,
               std::vector<Segment>& out) {
    using E = CSSComputedStyle::Effects;
    out.clear();
    const std::string tag = lowered(element->tagName());
    const Reader read{element, style, viewport};
    if (tag == "path") {
        out = parsePath(style && style->effects && !style->effects->d.empty() ? style->effects->d : element->getAttribute("d"));
        return true;
    }
    if (tag == "circle" || tag == "ellipse") {
        const double cx = read.length("cx", 'x', 0, &E::cx), cy = read.length("cy", 'y', 0, &E::cy);
        double rx = 0, ry = 0;
        if (tag == "circle") {
            rx = ry = read.length("r", 'd', 0, &E::r);
        } else {
            rx = read.length("rx", 'x', -1, &E::rx);
            ry = read.length("ry", 'y', -1, &E::ry);
            if (rx < 0) rx = std::max(0.0, ry);   // auto: like the other one
            if (ry < 0) ry = rx;
        }
        if (rx > 0 && ry > 0) addEllipse(out, cx, cy, rx, ry);
        else out.push_back(lineOf({cx, cy}, {cx, cy}));
        return true;
    }
    if (tag == "rect") {
        const double x = read.length("x", 'x', 0, &E::x), y = read.length("y", 'y', 0, &E::y);
        const double w = std::max(0.0, read.size(true)), h = std::max(0.0, read.size(false));
        double rx = read.length("rx", 'x', -1, &E::rx), ry = read.length("ry", 'y', -1, &E::ry);
        if (rx < 0) rx = std::max(0.0, ry);
        if (ry < 0) ry = rx;
        rx = std::min(rx, w / 2);
        ry = std::min(ry, h / 2);
        const bool round = rx > 0 && ry > 0;
        if (!round) rx = ry = 0;
        out.push_back(lineOf({x + rx, y}, {x + w - rx, y}));
        if (round) addArc(out, {x + w - rx, y}, rx, ry, 0, false, true, {x + w, y + ry});
        out.push_back(lineOf({x + w, y + ry}, {x + w, y + h - ry}));
        if (round) addArc(out, {x + w, y + h - ry}, rx, ry, 0, false, true, {x + w - rx, y + h});
        out.push_back(lineOf({x + w - rx, y + h}, {x + rx, y + h}));
        if (round) addArc(out, {x + rx, y + h}, rx, ry, 0, false, true, {x, y + h - ry});
        out.push_back(lineOf({x, y + h - ry}, {x, y + ry}));
        if (round) addArc(out, {x, y + ry}, rx, ry, 0, false, true, {x + rx, y});
        return true;
    }
    if (tag == "line") {
        out.push_back(lineOf({read.length("x1", 'x', 0), read.length("y1", 'y', 0)},
                             {read.length("x2", 'x', 0), read.length("y2", 'y', 0)}));
        return true;
    }
    if (tag == "polyline" || tag == "polygon") {
        const std::string points = element->getAttribute("points");
        NumberReader reader{points};
        Point first, last, p;
        bool any = false;
        while (reader.number(p.x) && reader.number(p.y)) {
            if (any) out.push_back(lineOf(last, p));
            else first = p;
            any = true;
            last = p;
        }
        if (any && tag == "polygon" && (last.x != first.x || last.y != first.y)) out.push_back(lineOf(last, first));
        return true;
    }
    return false;
}

std::string clipPathOutline(const DOMElement* clipPath, const StyleLookup& styles) {
    if (!clipPath) return std::string();
    const bool fractions = lowered(attributeOf(clipPath, "clipPathUnits")) == "objectboundingbox";
    const Box viewport = fractions ? Box{0, 0, 1, 1} : Box{0, 0, 300, 150};
    std::vector<Segment> all;
    bool evenOdd = false;
    size_t shapes = 0;
    auto map = [](const Affine& m, Point p) { return Point{m.a * p.x + m.c * p.y + m.e, m.b * p.x + m.d * p.y + m.f}; };
    const Affine outer = ownTransform(clipPath, styles, viewport);
    constexpr size_t kMaxSegments = 20000;
    for (const auto& node : clipPath->childNodes()) {
        const DOMElement* child = elementOf(node.get());
        if (!child || all.size() > kMaxSegments) continue;
        Affine matrix = outer * ownTransform(child, styles, viewport);
        const DOMElement* shape = child;
        if (lowered(child->tagName()) == "use") {
            shape = referencedBy(child);
            if (!shape) continue;
            const Reader read{child, styles ? styles(child) : nullptr, viewport};
            matrix = matrix * Affine::translation(static_cast<float>(read.length("x", 'x', 0)), static_cast<float>(read.length("y", 'y', 0))) *
                     ownTransform(shape, styles, viewport);
        }
        std::vector<Segment> outline;
        if (!outlineOf(shape, styles ? styles(shape) : nullptr, viewport, outline) || outline.empty()) continue;
        // Shapes are united: all go round the same way, or two that overlap
        // would cancel out
        double area = 0;
        for (Segment& s : outline) {
            for (Point* p : {&s.from, &s.control1, &s.control2, &s.to}) *p = map(matrix, *p);
            area += s.from.x * s.to.y - s.to.x * s.from.y;
        }
        if (area < 0) {
            std::reverse(outline.begin(), outline.end());
            for (Segment& s : outline) {
                std::swap(s.from, s.to);
                std::swap(s.control1, s.control2);
            }
        }
        evenOdd = lowered(attributeOf(shape, "clip-rule")) == "evenodd" || lowered(attributeOf(child, "clip-rule")) == "evenodd";
        shapes++;
        all.insert(all.end(), outline.begin(), outline.end());
    }
    std::string d;
    char text[160];
    Point last;
    for (size_t i = 0; i < all.size(); i++) {
        const Segment& s = all[i];
        if (i == 0 || s.from.x != last.x || s.from.y != last.y) {
            std::snprintf(text, sizeof text, "M%.6g %.6g", s.from.x, s.from.y);
            d += text;
        }
        if (s.line) std::snprintf(text, sizeof text, "L%.6g %.6g", s.to.x, s.to.y);
        else std::snprintf(text, sizeof text, "C%.6g %.6g %.6g %.6g %.6g %.6g", s.control1.x, s.control1.y, s.control2.x,
                           s.control2.y, s.to.x, s.to.y);
        d += text;
        last = s.to;
    }
    // (nothing in it: nothing of the box shows)
    if (d.empty()) d = "M0 0L0 0";
    return std::string(fractions ? "box-path(" : "path(") + (evenOdd && shapes == 1 ? "evenodd, \"" : "\"") + d + "\")";
}

double totalLength(const std::vector<Segment>& outline) {
    double sum = 0;
    for (const Segment& s : outline) sum += lengthTo(s, 1);
    return sum;
}

Point pointAtLength(const std::vector<Segment>& outline, double distance) {
    if (outline.empty()) return {};
    if (!(distance > 0)) return outline.front().from;
    for (const Segment& s : outline) {
        const double length = lengthTo(s, 1);
        if (distance > length) {
            distance -= length;
            continue;
        }
        if (length <= 0) return s.from;
        if (s.line) return at(s, distance / length);
        double low = 0, high = 1, t = distance / length;
        for (int i = 0; i < 30; i++) {
            if (lengthTo(s, t) < distance) low = t;
            else high = t;
            t = (low + high) / 2;
        }
        return at(s, t);
    }
    return outline.back().to;
}

bool parseTransformAttribute(const std::string& text, Affine& out) {
    out = Affine();
    size_t at = 0;
    while (at < text.size()) {
        while (at < text.size() && (std::isspace(static_cast<unsigned char>(text[at])) || text[at] == ',')) at++;
        if (at >= text.size()) break;
        const size_t open = text.find('(', at), close = text.find(')', at);
        if (open == std::string::npos || close == std::string::npos || close < open) return false;
        std::string name = lowered(text.substr(at, open - at));
        while (!name.empty() && std::isspace(static_cast<unsigned char>(name.back()))) name.pop_back();
        const std::string inside = text.substr(open + 1, close - open - 1);
        NumberReader reader{inside};
        std::vector<float> v;
        for (double n = 0; reader.number(n);) {
            v.push_back(static_cast<float>(n));
            // (units are not in the grammar, but they are read past)
            while (reader.at < inside.size() && std::isalpha(static_cast<unsigned char>(inside[reader.at]))) reader.at++;
        }
        at = close + 1;
        const float radians = v.empty() ? 0 : static_cast<float>(v[0] * kPi / 180);
        Affine m;
        if (name == "matrix" && v.size() == 6) m = {v[0], v[1], v[2], v[3], v[4], v[5]};
        else if (name == "translate" && (v.size() == 1 || v.size() == 2)) m = Affine::translation(v[0], v.size() > 1 ? v[1] : 0);
        else if (name == "scale" && (v.size() == 1 || v.size() == 2)) m = Affine::scaling(v[0], v.back());
        else if (name == "rotate" && v.size() == 1) m = Affine::rotation(radians);
        else if (name == "rotate" && v.size() == 3) m = Affine::translation(v[1], v[2]) * Affine::rotation(radians) * Affine::translation(-v[1], -v[2]);
        else if (name == "skewx" && v.size() == 1) m = {1, 0, std::tan(radians), 1, 0, 0};
        else if (name == "skewy" && v.size() == 1) m = {1, std::tan(radians), 0, 1, 0, 0};
        else return false;
        out = out * m;
    }
    return true;
}

bool hasCssTransform(const CSSComputedStyle* style) {
    auto set = [](const std::string& v) { return !v.empty() && v != "none"; };
    return style && (set(style->transform) || set(style->translate) || set(style->rotate) || set(style->scale));
}

Affine ownTransform(const DOMElement* element, const StyleLookup& styles, const Box& viewport) {
    const CSSComputedStyle* style = styles ? styles(element) : nullptr;
    // `transform: none` in CSS is above the attribute too
    if (hasCssTransform(style)) {
        std::string list = ZepraBrowser::individualTransformFunctions(style->translate, style->rotate, style->scale);
        if (!style->transform.empty() && style->transform != "none") list += (list.empty() ? "" : " ") + style->transform;
        const std::string box = style->effects ? style->effects->transformBox : std::string();
        Box reference{0, 0, viewport.width, viewport.height};
        if (box == "fill-box" || box == "content-box" || box == "stroke-box" || box == "border-box") {
            if (!boundingBox(element, styles, viewport, reference)) reference = {};
        }
        const float w = static_cast<float>(reference.width), h = static_cast<float>(reference.height);
        Affine m;
        if (!ZepraBrowser::parseTransformList(list, w, h, style->fontSize, m)) return Affine();
        float ox = 0, oy = 0;   // the initial origin of these elements is 0 0
        if (!style->transformOrigin.empty()) ZepraBrowser::parseTransformOrigin(style->transformOrigin, w, h, style->fontSize, ox, oy);
        ox += static_cast<float>(reference.x);
        oy += static_cast<float>(reference.y);
        return Affine::translation(ox, oy) * m * Affine::translation(-ox, -oy);
    }
    if (style && style->transform == "none") return Affine();
    Affine out;
    const std::string attribute = element->getAttribute("transform");
    if (attribute.empty() || !parseTransformAttribute(attribute, out)) return Affine();
    return out;
}

Affine viewBoxTransform(const DOMElement* svg, double width, double height) {
    Box view;
    if (!readViewBox(svg, view) || !(width > 0) || !(height > 0)) return Affine();
    double sx = width / view.width, sy = height / view.height, dx = 0, dy = 0;
    const std::string aspect = lowered(attributeOf(svg, "preserveAspectRatio"));
    if (aspect.find("none") == std::string::npos) {
        const double s = aspect.find("slice") != std::string::npos ? std::max(sx, sy) : std::min(sx, sy);
        auto share = [&](const char* least, const char* most) {
            return aspect.find(least) != std::string::npos ? 0.0 : aspect.find(most) != std::string::npos ? 1.0 : 0.5;
        };
        dx = (width - view.width * s) * share("xmin", "xmax");
        dy = (height - view.height * s) * share("ymin", "ymax");
        sx = sy = s;
    }
    return {static_cast<float>(sx), 0, 0, static_cast<float>(sy), static_cast<float>(dx - view.x * sx),
            static_cast<float>(dy - view.y * sy)};
}

const DOMElement* viewportElement(const DOMElement* element) {
    for (const DOMElement* e = elementOf(element->parentNode()); e; e = elementOf(e->parentNode())) {
        if (lowered(e->tagName()) == "foreignobject") return nullptr;
        if (isSvgRootTag(e)) return e;
    }
    return nullptr;
}

static Box viewportAt(const DOMElement* svg, const Box& rootSize, int depth) {
    Box view;
    if (!svg || depth > kMaxDepth) return rootSize;
    if (readViewBox(svg, view)) return view;
    const DOMElement* outer = viewportElement(svg);
    if (!outer) return {0, 0, rootSize.width, rootSize.height};
    const Box size = nestedSize(svg, viewportAt(outer, rootSize, depth + 1));
    return {0, 0, size.width, size.height};
}

Box viewportOf(const DOMElement* svg, const Box& rootSize) { return viewportAt(svg, rootSize, 0); }

bool boundingBox(const DOMElement* element, const StyleLookup& styles, const Box& viewport, Box& out) {
    return boxOf(element, styles, viewport, out);
}

static Affine upTo(const DOMElement* element, const StyleLookup& styles, const Box& rootSize, bool nearest) {
    Affine total;
    if (isSvgRootTag(element) && !viewportElement(element)) return viewBoxTransform(element, rootSize.width, rootSize.height);
    if (isSvgRootTag(element) && nearest) {
        const Box size = nestedSize(element, viewportOf(viewportElement(element), rootSize));
        return viewBoxTransform(element, size.width, size.height);
    }
    int depth = 0;
    for (const DOMElement* e = element; e && depth < 1024; e = elementOf(e->parentNode()), depth++) {
        if (isSvgRootTag(e)) {
            const DOMElement* outer = viewportElement(e);
            if (!outer) return viewBoxTransform(e, rootSize.width, rootSize.height) * total;
            const Box around = viewportOf(outer, rootSize);
            if (nearest) {
                const Box size = nestedSize(e, around);
                return viewBoxTransform(e, size.width, size.height) * total;
            }
            total = nestedTransform(e, around) * total;
        } else {
            total = ownTransform(e, styles, viewportOf(viewportElement(e), rootSize)) * total;
        }
    }
    return total;
}

Affine toRoot(const DOMElement* element, const StyleLookup& styles, const Box& rootSize) {
    return upTo(element, styles, rootSize, false);
}

Affine toViewport(const DOMElement* element, const StyleLookup& styles, const Box& rootSize) {
    return upTo(element, styles, rootSize, true);
}

}  // namespace SvgGeometry
}  // namespace Zepra::WebCore
