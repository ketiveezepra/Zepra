// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file css_animations.cpp
 * @brief CSS animations and transitions over time (see css_animations.hpp)
 */

#include "css/css_animations.hpp"

#include "browser/box_shadow.h"
#include "browser/box_transform.h"
#include "browser/clip_path.h"
#include "browser/dom.hpp"
#include "css/computed_style_values.hpp"
#include "css/css_engine.hpp"
#include "css/css_rule.hpp"
#include "css/css_style_declaration.hpp"
#include "css/custom_properties.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <unordered_map>

namespace Zepra::WebCore {

namespace {

std::string lower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n\f"), b = s.find_last_not_of(" \t\r\n\f");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

// A comma-separated list; commas inside functions stay
std::vector<std::string> commaList(const std::string& value) {
    std::vector<std::string> out;
    std::string item;
    int depth = 0;
    for (char c : value) {
        if (c == '(') depth++;
        else if (c == ')' && depth > 0) depth--;
        if (c == ',' && depth == 0) {
            out.push_back(trim(item));
            item.clear();
            continue;
        }
        item += c;
    }
    if (!trim(item).empty() || !out.empty()) out.push_back(trim(item));
    return out;
}

// Item i of a list that repeats to the length of its main list (CSS
// Animations 1 §4.2, CSS Transitions 1 §2)
std::string at(const std::vector<std::string>& list, size_t i, const char* initial) {
    if (list.empty() || (list.size() == 1 && list[0].empty())) return initial;
    return list[i % list.size()];
}

double cubicBezier(double x1, double y1, double x2, double y2, double x) {
    // The curve's t for x by Newton steps, then bisection when they stall
    auto bx = [&](double t) { return 3 * (1 - t) * (1 - t) * t * x1 + 3 * (1 - t) * t * t * x2 + t * t * t; };
    auto by = [&](double t) { return 3 * (1 - t) * (1 - t) * t * y1 + 3 * (1 - t) * t * t * y2 + t * t * t; };
    if (x <= 0) {
        // Outside [0, 1] the curve continues along its end tangents
        double slope = x1 > 0 ? y1 / x1 : (x2 > 0 ? y2 / x2 : 0);
        return slope * x;
    }
    if (x >= 1) {
        double slope = x2 < 1 ? (y2 - 1) / (x2 - 1) : (x1 < 1 ? (y1 - 1) / (x1 - 1) : 0);
        return 1 + slope * (x - 1);
    }
    double t = x;
    for (int i = 0; i < 8; i++) {
        double err = bx(t) - x;
        if (std::fabs(err) < 1e-7) return by(t);
        double d = 3 * (1 - t) * (1 - t) * x1 + 6 * (1 - t) * t * (x2 - x1) + 3 * t * t * (1 - x2);
        if (std::fabs(d) < 1e-6) break;
        t -= err / d;
    }
    double lo = 0, hi = 1;
    t = x;
    for (int i = 0; i < 40; i++) {
        double v = bx(t);
        if (std::fabs(v - x) < 1e-7) break;
        if (v < x) lo = t;
        else hi = t;
        t = (lo + hi) / 2;
    }
    return by(t);
}

// A value's text split into the numbers in it and the text around them
struct Shape {
    std::vector<std::string> text;  // text.size() == numbers.size() + 1
    std::vector<double> numbers;
};

Shape shapeOf(const std::string& v) {
    Shape s;
    std::string current;
    size_t i = 0;
    while (i < v.size()) {
        char c = v[i];
        bool starts = std::isdigit((unsigned char)c) || (c == '.' && i + 1 < v.size() && std::isdigit((unsigned char)v[i + 1])) ||
                      ((c == '-' || c == '+') && i + 1 < v.size() &&
                       (std::isdigit((unsigned char)v[i + 1]) || v[i + 1] == '.'));
        // Not inside a name (h1, translate3d, #fff stays text)
        bool inWord = i > 0 && (std::isalpha((unsigned char)v[i - 1]) || v[i - 1] == '#' || v[i - 1] == '-' ||
                                std::isdigit((unsigned char)v[i - 1]));
        if (starts && !inWord) {
            const char* begin = v.c_str() + i;
            char* end = nullptr;
            double n = std::strtod(begin, &end);
            if (end != begin) {
                s.text.push_back(current);
                current.clear();
                s.numbers.push_back(n);
                i += (size_t)(end - begin);
                continue;
            }
        }
        current += c;
        i++;
    }
    s.text.push_back(current);
    return s;
}

std::string number(double v) {
    if (std::fabs(v) < 1e-9) v = 0;
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.6g", v);
    return buf;
}

bool isColorProperty(const std::string& p) {
    return p.find("color") != std::string::npos || p == "fill" || p == "stroke";
}

bool isTransformProperty(const std::string& p) { return p == "transform"; }

// The identity of each function of a transform list, for `none`
std::string identityOf(const std::string& list) {
    std::string out;
    size_t pos = 0;
    while (pos < list.size()) {
        size_t open = list.find('(', pos);
        if (open == std::string::npos) break;
        std::string name = lower(trim(list.substr(pos, open - pos)));
        size_t close = list.find(')', open);
        if (close == std::string::npos) break;
        std::vector<std::string> args = commaList(list.substr(open + 1, close - open - 1));
        std::string zero = name.rfind("scale", 0) == 0 ? "1" : "0";
        std::string identity;
        if (name == "matrix") identity = "1, 0, 0, 1, 0, 0";
        else if (name == "matrix3d") identity = "1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1";
        else if (name == "perspective") identity = "none";   // (a distance of 0 is the strongest one)
        else if (name == "rotate3d" && args.size() == 4) identity = args[0] + ", " + args[1] + ", " + args[2] + ", 0deg";
        else {
            for (size_t i = 0; i < args.size(); i++) {
                // Keep each argument's unit: translate(0px, 0%)
                Shape s = shapeOf(args[i]);
                std::string unit = s.text.size() > 1 ? trim(s.text.back()) : "";
                identity += (i ? ", " : "") + zero + (zero == "0" ? unit : "");
            }
        }
        if (!out.empty()) out += ' ';
        out += name + "(" + identity + ")";
        pos = close + 1;
    }
    return out;
}

// The functions of a transform list, each as "name(arguments)"
std::vector<std::string> transformFunctions(const std::string& list) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos < list.size()) {
        while (pos < list.size() && std::isspace((unsigned char)list[pos])) pos++;
        size_t open = list.find('(', pos);
        if (open == std::string::npos) break;
        int depth = 1;
        size_t close = open + 1;
        for (; close < list.size() && depth > 0; close++) {
            if (list[close] == '(') depth++;
            else if (list[close] == ')') depth--;
        }
        if (depth != 0) break;
        out.push_back(list.substr(pos, close - pos));
        pos = close;
    }
    return out;
}

// translate, rotate and scale: the value that does nothing, with as many
// parts as `other` ("10px 20px" -> "0px 0px", "45deg" -> "0deg", "2 3" -> "1 1")
std::string individualIdentityOf(const std::string& property, const std::string& other) {
    std::string out, token;
    auto flush = [&] {
        if (token.empty()) return;
        Shape s = shapeOf(token);
        std::string part = token;
        if (property == "scale") part = "1";
        else if (s.numbers.size() == 1 && s.text[0].empty()) part = "0" + s.text[1];
        if (!out.empty()) out += ' ';
        out += part;
        token.clear();
    };
    for (char c : other) {
        if (std::isspace((unsigned char)c)) flush();
        else token += c;
    }
    flush();
    return out;
}

// CSS Transforms 1 §12.1 "Interpolation of 2D matrices": each matrix as a
// translation, a scale, an angle and what is left of its 2x2 part; those
// are interpolated and put together again
struct Decomposed {
    double tx, ty, sx, sy, angle, m11, m12, m21, m22;
};

const double kPi = 3.14159265358979323846;

Decomposed decompose(const ZepraBrowser::Affine& m) {
    double a = m.a, b = m.b, c = m.c, d = m.d;
    double sx = std::sqrt(a * a + b * b), sy = std::sqrt(c * c + d * d);
    if (a * d - b * c < 0) {
        if (a < d) sx = -sx;
        else sy = -sy;
    }
    if (sx != 0) { a /= sx; b /= sx; }
    if (sy != 0) { c /= sy; d /= sy; }
    double angle = std::atan2(b, a);
    if (angle != 0) {
        double sn = -b, cs = a, m11 = a, m12 = b, m21 = c, m22 = d;
        a = cs * m11 + sn * m21;
        b = cs * m12 + sn * m22;
        c = -sn * m11 + cs * m21;
        d = -sn * m12 + cs * m22;
    }
    return {m.e, m.f, sx, sy, angle * 180.0 / kPi, a, b, c, d};
}

std::string interpolateMatrices(const ZepraBrowser::Affine& from, const ZepraBrowser::Affine& to, double t) {
    Decomposed A = decompose(from), B = decompose(to);
    if ((A.sx < 0 && B.sy < 0) || (A.sy < 0 && B.sx < 0)) {
        A.sx = -A.sx;
        A.sy = -A.sy;
        A.angle += A.angle < 0 ? 180 : -180;
    }
    // Not the long way around
    if (A.angle == 0) A.angle = 360;
    if (B.angle == 0) B.angle = 360;
    if (std::fabs(A.angle - B.angle) > 180) {
        if (A.angle > B.angle) A.angle -= 360;
        else B.angle -= 360;
    }
    auto mix = [t](double x, double y) { return x + (y - x) * t; };
    double tx = mix(A.tx, B.tx), ty = mix(A.ty, B.ty), sx = mix(A.sx, B.sx), sy = mix(A.sy, B.sy);
    double rad = mix(A.angle, B.angle) * kPi / 180.0, cs = std::cos(rad), sn = std::sin(rad);
    double m11 = mix(A.m11, B.m11), m12 = mix(A.m12, B.m12), m21 = mix(A.m21, B.m21), m22 = mix(A.m22, B.m22);
    double e = tx * m11 + ty * m21, f = tx * m12 + ty * m22;
    double r11 = m11 * cs + m21 * sn, r12 = m12 * cs + m22 * sn;
    double r21 = -m11 * sn + m21 * cs, r22 = -m12 * sn + m22 * cs;
    return "matrix(" + number(r11 * sx) + ", " + number(r12 * sx) + ", " + number(r21 * sy) + ", " + number(r22 * sy) +
           ", " + number(e) + ", " + number(f) + ")";
}

// linear(<stop>#) (CSS Easing 2 §2): the stops as (input, output) points.
// A stop is an output with up to two input percentages; stops without one
// are spread evenly between their neighbours; inputs never go backwards.
bool linearStops(const std::vector<std::string>& args, std::vector<std::pair<double, double>>& points) {
    struct Stop {
        double out, in;
        bool hasIn;
    };
    std::vector<Stop> stops;
    for (const std::string& arg : args) {
        std::vector<std::string> tokens;
        std::string token;
        for (char c : arg + " ") {
            if (std::isspace((unsigned char)c)) {
                if (!token.empty()) tokens.push_back(token);
                token.clear();
            } else {
                token += c;
            }
        }
        if (tokens.empty() || tokens.size() > 3) return false;
        char* end = nullptr;
        double out = std::strtod(tokens[0].c_str(), &end);
        if (end == tokens[0].c_str() || *end) return false;
        if (tokens.size() == 1) stops.push_back({out, 0, false});
        for (size_t i = 1; i < tokens.size(); i++) {
            double in = std::strtod(tokens[i].c_str(), &end);
            if (end == tokens[i].c_str() || std::string(end) != "%") return false;
            stops.push_back({out, in / 100.0, true});
        }
    }
    if (stops.size() < 2) return false;
    if (!stops.front().hasIn) stops.front() = {stops.front().out, 0, true};
    if (!stops.back().hasIn) stops.back() = {stops.back().out, 1, true};
    double largest = -INFINITY;
    for (Stop& s : stops) {
        if (s.hasIn) s.in = largest = std::max(s.in, largest);
    }
    for (size_t i = 1; i < stops.size();) {
        if (stops[i].hasIn) {
            i++;
            continue;
        }
        size_t j = i;
        while (!stops[j].hasIn) j++;
        double a = stops[i - 1].in, b = stops[j].in;
        for (size_t k = i; k < j; k++) stops[k].in = a + (b - a) * (double)(k - i + 1) / (double)(j - i + 1);
        i = j;
    }
    points.clear();
    for (const Stop& s : stops) points.emplace_back(s.in, s.out);
    return true;
}

}  // namespace

double cssTimeMs(const std::string& token) {
    std::string t = lower(trim(token));
    char* end = nullptr;
    double v = std::strtod(t.c_str(), &end);
    if (end == t.c_str() || !std::isfinite(v)) return 0;
    std::string unit = trim(end);
    if (unit == "ms") return v;
    if (unit == "s") return v * 1000.0;
    return 0;
}

double cssEasing(const std::string& function, double t, bool before) {
    std::string f = lower(trim(function));
    if (f.empty() || f == "linear") return t;
    if (f == "ease") return cubicBezier(0.25, 0.1, 0.25, 1, t);
    if (f == "ease-in") return cubicBezier(0.42, 0, 1, 1, t);
    if (f == "ease-out") return cubicBezier(0, 0, 0.58, 1, t);
    if (f == "ease-in-out") return cubicBezier(0.42, 0, 0.58, 1, t);
    size_t open = f.find('('), close = f.rfind(')');
    if (open == std::string::npos || close == std::string::npos || close < open) {
        if (f == "step-start") f = "steps(1, start)";
        else if (f == "step-end") f = "steps(1, end)";
        else return t;
        open = f.find('(');
        close = f.rfind(')');
    }
    std::string name = trim(f.substr(0, open));
    std::vector<std::string> args = commaList(f.substr(open + 1, close - open - 1));
    if (name == "cubic-bezier" && args.size() == 4) {
        double v[4];
        for (int i = 0; i < 4; i++) v[i] = std::strtod(args[i].c_str(), nullptr);
        if (v[0] < 0 || v[0] > 1 || v[2] < 0 || v[2] > 1) return t;
        return cubicBezier(v[0], v[1], v[2], v[3], t);
    }
    if (name == "steps" && !args.empty()) {
        long steps = std::strtol(args[0].c_str(), nullptr, 10);
        std::string position = args.size() > 1 ? args[1] : "end";
        if (steps < 1) return t;
        bool jumpStart = position == "start" || position == "jump-start" || position == "jump-both";
        bool jumpEnd = position == "end" || position == "jump-end" || position == "jump-both";
        long jumps = steps + (position == "jump-both" ? 1 : 0) - (position == "jump-none" ? 1 : 0);
        if (jumps < 1) jumps = 1;
        double current = std::floor(t * steps);
        if (jumpStart) current += 1;
        // At an exact step, the before flag holds the value of the step below
        if (before && std::fmod(t * steps, 1.0) == 0 && jumpStart) current -= 1;
        if (t >= 0 && current < 0) current = 0;
        if (t <= 1 && current > jumps) current = (double)jumps;
        (void)jumpEnd;
        return current / jumps;
    }
    if (name == "linear") {
        // linear(): straight segments between the stops; past the ends the
        // first and last segments go on (CSS Easing 2 §2.2)
        std::vector<std::pair<double, double>> points;
        if (!linearStops(args, points)) return t;
        size_t at = 0;
        for (size_t i = 0; i < points.size(); i++) {
            if (points[i].first <= t) at = i;
        }
        if (at == points.size() - 1) at--;
        const auto& a = points[at];
        const auto& b = points[at + 1];
        if (a.first == b.first) return b.second;
        return a.second + (t - a.first) / (b.first - a.first) * (b.second - a.second);
    }
    return t;
}

namespace {

// Two transform lists with the same functions, perspective() among them. That
// one goes by its matrix, whose only entry is -1/distance (CSS Transforms 2
// §10): from none it starts infinitely far away. False when they differ.
bool mixPerspectiveLists(const std::string& a, const std::string& b, double t, std::string& out) {
    const std::vector<std::string> fa = transformFunctions(a), fb = transformFunctions(b);
    if (fa.empty() || fa.size() != fb.size()) return false;
    auto nameOf = [](const std::string& f) { return lower(trim(f.substr(0, f.find('(')))); };
    auto nearness = [](const std::string& f, double& v) {
        const size_t open = f.find('(');
        const std::string distance = lower(trim(f.substr(open + 1, f.size() - open - 2)));
        ZepraBrowser::TransformLength px;
        v = 0;
        if (distance == "none") return true;
        if (!ZepraBrowser::parseTransformLength(distance, 16, px) || px.px < 0) return false;
        v = 1.0 / std::max(1.0f, px.px);
        return true;
    };
    for (size_t i = 0; i < fa.size(); i++) if (nameOf(fa[i]) != nameOf(fb[i])) return false;
    out.clear();
    for (size_t i = 0; i < fa.size(); i++) {
        if (i) out += ' ';
        if (nameOf(fa[i]) != "perspective") {
            out += interpolateCssValue("transform", fa[i], fb[i], t);
            continue;
        }
        double from = 0, to = 0;
        if (!nearness(fa[i], from) || !nearness(fb[i], to)) return false;
        const double mixed = from + (to - from) * t;
        out += mixed > 1e-9 ? "perspective(" + number(1.0 / mixed) + "px)" : "perspective(none)";
    }
    return true;
}

}  // namespace

std::string interpolateCssValue(const std::string& property, const std::string& from, const std::string& to, double t) {
    std::string a = trim(from), b = trim(to);
    if (a == b) return a;
    if (isColorProperty(property)) {
        CSSColor ca = CSSColor::parse(a), cb = CSSColor::parse(b);
        // Premultiplied, so a fade from transparent keeps the colour (CSS Color 4 §12.3)
        double aa = ca.a / 255.0, ab = cb.a / 255.0;
        double alpha = std::clamp(aa + (ab - aa) * t, 0.0, 1.0);
        auto channel = [&](uint8_t x, uint8_t y) {
            if (alpha <= 0) return 0.0;
            double v = (x * aa + (y * ab - x * aa) * t) / alpha;
            return std::clamp(std::round(v), 0.0, 255.0);
        };
        char buf[64];
        std::snprintf(buf, sizeof buf, "rgba(%d, %d, %d, %s)", (int)channel(ca.r, cb.r), (int)channel(ca.g, cb.g),
                      (int)channel(ca.b, cb.b), number(alpha).c_str());
        return buf;
    }
    if (property == "box-shadow") {
        std::vector<ZepraBrowser::BoxShadow> mixed;
        if (ZepraBrowser::mixBoxShadows(ZepraBrowser::parseBoxShadow(a, 0), ZepraBrowser::parseBoxShadow(b, 0), t, mixed))
            return ZepraBrowser::boxShadowText(mixed);
        return t < 0.5 ? from : to;
    }
    if (property == "clip-path" || property == "-webkit-clip-path") ZepraBrowser::matchClipPaths(a, b);
    // visibility: visible for the whole of the way when either end is
    // (CSS Transitions 1 §7.1 "visibility")
    if (property == "visibility" && (lower(a) == "visible" || lower(b) == "visible")) {
        return t <= 0 ? a : t >= 1 ? b : "visible";
    }
    if (isTransformProperty(property)) {
        if (lower(a) == "none" && lower(b) != "none") a = identityOf(b);
        else if (lower(b) == "none" && lower(a) != "none") b = identityOf(a);
        else {
            // A list that is the start of the other one is padded with the
            // identities of the functions it lacks (CSS Transforms 1 §10)
            std::vector<std::string> fa = transformFunctions(a), fb = transformFunctions(b);
            const auto& shorter = fa.size() < fb.size() ? fa : fb;
            const auto& longer = fa.size() < fb.size() ? fb : fa;
            bool prefix = !shorter.empty() && shorter.size() != longer.size();
            auto nameOf = [](const std::string& f) { return lower(trim(f.substr(0, f.find('(')))); };
            for (size_t i = 0; prefix && i < shorter.size(); i++) prefix = nameOf(shorter[i]) == nameOf(longer[i]);
            if (prefix) {
                std::string rest;
                for (size_t i = shorter.size(); i < longer.size(); i++) rest += (rest.empty() ? "" : " ") + longer[i];
                (fa.size() < fb.size() ? a : b) += " " + identityOf(rest);
            }
        }
        if (a.find("erspective(") != std::string::npos) {
            std::string mixed;
            if (mixPerspectiveLists(a, b, t, mixed)) return mixed;
        }
    } else if (property == "translate" || property == "rotate" || property == "scale") {
        if (lower(a) == "none" && lower(b) != "none") a = individualIdentityOf(property, b);
        else if (lower(b) == "none" && lower(a) != "none") b = individualIdentityOf(property, a);
    }
    Shape sa = shapeOf(a), sb = shapeOf(b);
    // A bare 0 is a length of the other side's unit: translateX(0) and
    // translateX(200px) interpolate
    if (sa.numbers.size() == sb.numbers.size()) {
        auto unitOf = [](const std::string& text) {
            size_t n = 0;
            while (n < text.size() && (std::isalpha((unsigned char)text[n]) || text[n] == '%')) n++;
            return text.substr(0, n);
        };
        for (size_t i = 0; i < sa.numbers.size(); i++) {
            std::string ua = unitOf(sa.text[i + 1]), ub = unitOf(sb.text[i + 1]);
            if (ua.empty() && !ub.empty() && sa.numbers[i] == 0) sa.text[i + 1] = ub + sa.text[i + 1];
            else if (ub.empty() && !ua.empty() && sb.numbers[i] == 0) sb.text[i + 1] = ua + sb.text[i + 1];
        }
    }
    bool same = sa.numbers.size() == sb.numbers.size() && !sa.numbers.empty();
    for (size_t i = 0; same && i < sa.text.size(); i++) {
        if (lower(trim(sa.text[i])) != lower(trim(sb.text[i]))) same = false;
    }
    if (!same) {
        // Transform lists that do not match function for function go by
        // their matrices (percentages count as 0 here: the box is not known)
        if (isTransformProperty(property)) {
            ZepraBrowser::Affine ma, mb;
            if (ZepraBrowser::parseTransformList(a, 0, 0, 16, ma) && ZepraBrowser::parseTransformList(b, 0, 0, 16, mb)) {
                return interpolateMatrices(ma, mb, t);
            }
        }
        return t < 0.5 ? from : to;
    }
    std::string out;
    for (size_t i = 0; i < sa.numbers.size(); i++) {
        out += sa.text[i];
        out += number(sa.numbers[i] + (sb.numbers[i] - sa.numbers[i]) * t);
    }
    out += sa.text.back();
    return out;
}

// ---------------------------------------------------------------------------
// The controller
// ---------------------------------------------------------------------------

namespace {

bool connectedTo(const DOMNode* node, const DOMDocument* document) {
    for (const DOMNode* n = node; n; n = n->parentNode()) {
        if (n == document) return true;
        if (n->nodeType() == NodeType::DocumentFragment) {
            // A shadow root: on through its host
            if (auto* root = dynamic_cast<const DOMShadowRoot*>(n)) n = root->host();
            if (!n) return false;
            if (n == document) return true;
        }
    }
    return false;
}

const DOMElement* parentElementOf(const DOMElement* element) {
    DOMNode* p = element->parentNode();
    if (p && p->nodeType() == NodeType::DocumentFragment) {
        if (auto* root = dynamic_cast<DOMShadowRoot*>(p)) return root->host();
        return nullptr;
    }
    return p && p->nodeType() == NodeType::Element ? static_cast<const DOMElement*>(p) : nullptr;
}

std::map<std::string, std::string> valuesOf(const CSSComputedStyle& style) {
    std::map<std::string, std::string> out;
    for (auto& [name, value] : computedStyleProperties(style)) out.emplace(name, value);
    // transform as the list of functions it computes to, not the matrix
    // getComputedStyle resolves it to: a list interpolates function by
    // function (a rotation turns, percentages stay percentages), and a
    // matrix has lost both (CSS Transforms 1 §10)
    out["transform"] = trim(style.transform).empty() ? "none" : style.transform;
    return out;
}

// Shorthands transition-property may name, by the longhands the computed
// style lists
const std::vector<std::string>& longhandsOf(const std::string& name) {
    static const std::unordered_map<std::string, std::vector<std::string>> map = {
        {"border-color", {"border-top-color"}},
        {"border", {"border-top-color", "border-top-width"}},
        {"background", {"background-color"}},
        {"margin", {"margin-top", "margin-right", "margin-bottom", "margin-left"}},
        {"padding", {"padding-top", "padding-right", "padding-bottom", "padding-left"}},
        {"inset", {"top", "right", "bottom", "left"}},
    };
    static const std::vector<std::string> none;
    auto it = map.find(name);
    return it == map.end() ? none : it->second;
}

// Properties CSS transitions animate (discrete ones such as display do not
// transition by default, CSS Transitions 2 §3)
bool transitionable(const std::string& name, const std::string& a, const std::string& b) {
    if (name == "visibility") return lower(trim(a)) == "visible" || lower(trim(b)) == "visible";
    if (name == "display" || name == "position" || name == "font-family" ||
        name == "content" || name == "cursor" || name == "pointer-events" || name == "white-space" ||
        name == "float" || name == "overflow-x" || name == "overflow-y" || name == "box-sizing" ||
        name.rfind("--", 0) == 0 || name.find("style") != std::string::npos)
        return false;
    if (isColorProperty(name) || name == "transform" || name == "box-shadow") return true;
    return !shapeOf(a).numbers.empty() && !shapeOf(b).numbers.empty();
}

// The properties whose values are lengths of the style
const std::unordered_map<std::string, CSSLength CSSComputedStyle::*>& lengthMembers() {
    using S = CSSComputedStyle;
    static const std::unordered_map<std::string, CSSLength S::*> map = {
        {"width", &S::width}, {"height", &S::height},
        {"min-width", &S::minWidth}, {"min-height", &S::minHeight},
        {"max-width", &S::maxWidth}, {"max-height", &S::maxHeight},
        {"margin-top", &S::marginTop}, {"margin-right", &S::marginRight},
        {"margin-bottom", &S::marginBottom}, {"margin-left", &S::marginLeft},
        {"padding-top", &S::paddingTop}, {"padding-right", &S::paddingRight},
        {"padding-bottom", &S::paddingBottom}, {"padding-left", &S::paddingLeft},
        {"top", &S::top}, {"right", &S::right}, {"bottom", &S::bottom}, {"left", &S::left},
        {"row-gap", &S::rowGap}, {"column-gap", &S::columnGap}, {"flex-basis", &S::flexBasis},
    };
    return map;
}

// Whether valuesOf() may resolve a viewport unit: the values are then those
// of the viewport at the time. (Any v in a text counts, as in 10vw.)
bool followsViewport(const CSSComputedStyle& s) {
    for (const auto& [name, member] : lengthMembers()) {
        const CSSLength::Unit unit = (s.*member).unit;
        if (unit == CSSLength::Unit::Vw || unit == CSSLength::Unit::Vh || unit == CSSLength::Unit::Vmin ||
            unit == CSSLength::Unit::Vmax) return true;
    }
    for (const std::string* text : {&s.boxShadow, &s.filter, &s.backdropFilter, &s.backgroundPosition, &s.maskPosition,
                                    &s.perspective}) {
        if (text->find_first_of("vV") != std::string::npos) return true;
    }
    return false;
}

// Whether two styles are sure to have the same value of a property, without
// writing it out; false for the properties not looked at. Not for styles
// that follow the viewport.
bool sameValue(const std::string& name, const CSSComputedStyle& a, const CSSComputedStyle& b) {
    const auto same = [](const CSSColor& x, const CSSColor& y) { return x.toRGBA() == y.toRGBA(); };
    if (name == "opacity") return a.opacity == b.opacity;
    if (name == "transform") return a.transform == b.transform;
    if (name == "visibility") return a.visibility == b.visibility;
    if (name == "color") return same(a.color, b.color);
    if (name == "background-color") return same(a.backgroundColor, b.backgroundColor);
    if (name == "border-top-color") return same(a.borderTopColor, b.borderTopColor);
    if (name == "border-right-color") return same(a.borderRightColor, b.borderRightColor);
    if (name == "border-bottom-color") return same(a.borderBottomColor, b.borderBottomColor);
    if (name == "border-left-color") return same(a.borderLeftColor, b.borderLeftColor);
    // The others may be of the font size (em) or the colour (currentcolor)
    if (a.fontSize != b.fontSize) return false;
    if (auto it = lengthMembers().find(name); it != lengthMembers().end()) {
        const CSSLength &x = a.*(it->second), &y = b.*(it->second);
        return x.value == y.value && x.unit == y.unit && x.pxOffset == y.pxOffset && x.math == y.math;
    }
    if (!same(a.color, b.color)) return false;
    if (name == "box-shadow") return a.boxShadow == b.boxShadow;
    if (name == "filter") return a.filter == b.filter;
    if (name == "backdrop-filter") return a.backdropFilter == b.backdropFilter;
    if (name == "fill") return a.fill == b.fill;
    return false;
}

// What transition-property names, by the index of the entry: the last one
// that names a property counts (CSS Transitions 1 §2.1)
struct TransitionedProperties {
    std::map<std::string, size_t> named;
    size_t count = 0;   // entries of the list
    int all = -1;       // the last `all`

    explicit TransitionedProperties(const CSSComputedStyle& style) {
        if (style.transitionProperty.empty() || lower(trim(style.transitionProperty)) == "none") return;
        const std::vector<std::string> list = commaList(style.transitionProperty);
        count = list.size();
        for (size_t i = 0; i < count; i++) {
            const std::string p = standardPropertyName(lower(list[i]));
            if (p == "all") all = (int)i;
            else if (longhandsOf(p).empty()) named[p] = i;
            else for (const std::string& l : longhandsOf(p)) named[l] = i;
        }
    }
    /// -1: not transitioned
    int indexOf(const std::string& name) const {
        auto it = named.find(name);
        return it == named.end() ? all : std::max(all, (int)it->second);
    }
};

}  // namespace

void CSSAnimationController::clear() {
    states_.clear();
    events_.clear();
    given_.clear();
    finished_.clear();
    document_ = nullptr;
}

bool CSSAnimationController::active() const {
    for (const auto& [element, state] : states_) {
        for (const Transition& t : state.transitions) {
            if (!t.paused && t.rate != 0) return true;
        }
        for (const Animation& a : state.animations) {
            if (!a.paused && a.phase != 2 && a.rate != 0) return true;
        }
    }
    return false;
}

std::vector<CSSAnimationEvent> CSSAnimationController::takeEvents() {
    std::vector<CSSAnimationEvent> out(events_.begin(), events_.end());
    events_.clear();
    return out;
}

bool CSSAnimationController::nextEvent(CSSAnimationEvent& event) {
    if (events_.empty()) return false;
    event = std::move(events_.front());
    events_.pop_front();
    return true;
}

// A box-shadow with its colours and lengths resolved on the element whose
// computed values are `base`; empty when it is not a list of shadows
static std::string computedShadow(const std::string& value, const std::map<std::string, std::string>& base) {
    auto color = base.find("color"), size = base.find("font-size");
    CSSColor own;
    if (color != base.end()) CSSColor::tryParse(color->second, own);
    const float fontSize = size != base.end() ? std::strtof(size->second.c_str(), nullptr) : 16.0f;
    const uint32_t current = ((uint32_t)own.r << 16) | ((uint32_t)own.g << 8) | own.b;
    const auto shadows = ZepraBrowser::parseBoxShadow(value, current, fontSize);
    return shadows.empty() ? std::string() : ZepraBrowser::boxShadowText(shadows);
}

std::vector<CSSAnimationController::Keyframe> CSSAnimationController::keyframesFor(
    const std::string& name, const std::function<const std::map<std::string, std::string>&()>& base,
    const CustomPropertyMap* variables, StyleResolver& resolver) const {
    std::vector<Keyframe> frames;
    const CSSKeyframesRule* rule = resolver.keyframesRule(name);
    CSSRuleList* list = rule ? rule->cssRules() : nullptr;
    std::set<std::string> properties;
    for (size_t i = 0; list && i < list->length(); i++) {
        auto* frame = dynamic_cast<const CSSKeyframeRule*>(list->item(i));
        if (!frame || !frame->style()) continue;
        const CSSStyleDeclaration& decl = *frame->style();
        for (float offset : frame->offsets()) {
            // Keyframes at the same offset merge, later ones winning (§3)
            auto it = std::find_if(frames.begin(), frames.end(), [&](const Keyframe& k) { return k.offset == offset; });
            if (it == frames.end()) {
                frames.push_back({offset, {}, ""});
                it = frames.end() - 1;
            }
            for (size_t p = 0; p < decl.length(); p++) {
                std::string prop = decl.item(p);
                if (prop == "animation-timing-function") {
                    it->easing = decl.getPropertyValue(prop);
                    continue;
                }
                std::string value = decl.getPropertyValue(prop);
                // var() is of the element's custom properties; a value it
                // leaves invalid is no value (CSS Variables 1 §3)
                if (containsVarFunction(value)) {
                    static const CustomPropertyMap kNone;
                    std::string substituted;
                    if (!substituteVarFunctions(value, variables ? *variables : kNone, substituted)) continue;
                    value = std::move(substituted);
                }
                // Shadows interpolate as computed: colours (currentcolor is
                // the element's) and lengths (em) resolved
                if (prop == "box-shadow") {
                    const std::string resolved = computedShadow(value, base());
                    if (!resolved.empty()) value = resolved;
                }
                it->values[prop] = value;
                properties.insert(prop);
            }
        }
    }
    if (frames.empty()) return frames;
    std::sort(frames.begin(), frames.end(), [](const Keyframe& a, const Keyframe& b) { return a.offset < b.offset; });
    // Properties missing at 0% or 100% take the element's own value there (§3)
    for (double edge : {0.0, 1.0}) {
        auto it = std::find_if(frames.begin(), frames.end(), [&](const Keyframe& k) { return k.offset == edge; });
        if (it == frames.end()) it = frames.insert(edge == 0 ? frames.begin() : frames.end(), Keyframe{edge, {}, ""});
        for (const std::string& prop : properties) {
            if (it->values.count(prop)) continue;
            auto b = base().find(prop);
            it->values[prop] = b != base().end() ? b->second : "";
        }
    }
    return frames;
}

void CSSAnimationController::updateElement(DOMElement* element, const std::shared_ptr<const CSSComputedStyle>& shared,
                                           const CSSComputedStyle* parentStyle, StyleResolver& resolver,
                                           double nowMs) {
    const CSSComputedStyle& style = *shared;
    bool animates = !style.animationName.empty() && lower(trim(style.animationName)) != "none";
    bool transitions = !style.transitionProperty.empty() && lower(trim(style.transitionProperty)) != "none";
    auto found = states_.find(element);
    if (!animates && !transitions && found == states_.end()) return;
    ElementState& state = found != states_.end() ? found->second : states_[element];
    state.seen = true;
    const bool animated = !element->cssAnimationStyle().empty();
    // The style is the one of the last update: no value changed and the same
    // properties are transitioned. (Keyframes can change without the style.)
    if (state.style == shared && !animates && state.animations.empty() && !animated) return;

    // The values the element has without its animations and transitions,
    // written out only when something needs them
    const std::shared_ptr<const CSSComputedStyle> baseStyle =
        animated ? std::make_shared<const CSSComputedStyle>(resolver.computeBaseStyle(element, parentStyle)) : shared;
    std::map<std::string, std::string> values;
    const auto base = [&]() -> const std::map<std::string, std::string>& {
        if (values.empty()) values = valuesOf(*baseStyle);
        return values;
    };

    // --- Animations: one per animation-name entry; one with the same name
    // at the same place keeps running, with its new timing
    std::string key = style.animationName + "|" + style.animationDuration + "|" + style.animationDelay + "|" +
                      style.animationIterationCount + "|" + style.animationDirection + "|" + style.animationFillMode +
                      "|" + style.animationTimingFunction + "|" + style.animationPlayState;
    if (key != state.animationKey || animates) {
        auto names = animates ? commaList(style.animationName) : std::vector<std::string>{};
        auto durations = commaList(style.animationDuration), delays = commaList(style.animationDelay);
        auto counts = commaList(style.animationIterationCount), directions = commaList(style.animationDirection);
        auto fills = commaList(style.animationFillMode), easings = commaList(style.animationTimingFunction);
        auto states = commaList(style.animationPlayState);
        std::vector<Animation> next;
        for (size_t i = 0; i < names.size(); i++) {
            const std::string& name = names[i];
            if (name.empty() || lower(name) == "none") continue;
            Animation a;
            auto old = std::find_if(state.animations.begin(), state.animations.end(),
                                    [&](const Animation& x) { return x.name == name; });
            if (old != state.animations.end()) a = *old;
            else {
                a.startMs = nowMs;
                a.id = ++lastId_;
            }
            a.name = name;
            a.durationMs = std::max(0.0, cssTimeMs(at(durations, i, "0s")));
            a.delayMs = cssTimeMs(at(delays, i, "0s"));
            std::string count = lower(at(counts, i, "1"));
            a.iterations = count == "infinite" ? INFINITY : std::max(0.0, std::strtod(count.c_str(), nullptr));
            a.direction = lower(at(directions, i, "normal"));
            a.fill = lower(at(fills, i, "none"));
            a.easing = at(easings, i, "ease");
            bool paused = lower(at(states, i, "running")) == "paused";
            // (what a script paused or played stays so until the property changes)
            if (paused != a.stylePaused) {
                if (paused && !a.paused) a.pausedAtMs = nowMs;
                if (!paused && a.paused) a.startMs += nowMs - a.pausedAtMs;  // resumes where it stopped
                a.paused = a.stylePaused = paused;
            }
            a.keyframes = keyframesFor(name, base, baseStyle->customProperties.get(), resolver);
            next.push_back(std::move(a));
        }
        // An animation that is no longer named, before its end: animationcancel
        // (CSS Animations 2 §4.2), with the time it had been active
        for (const Animation& old : state.animations) {
            if (old.phase == 2 || old.phase < 0) continue;
            bool kept = std::any_of(next.begin(), next.end(), [&](const Animation& x) { return x.name == old.name; });
            if (kept) continue;
            double local = old.currentMs(nowMs) - old.delayMs;
            double active = old.durationMs <= 0 || old.iterations == 0 ? 0 : old.durationMs * old.iterations;
            events_.push_back({element, "animationcancel", old.name, std::max(0.0, std::min(local, active)) / 1000.0});
        }
        state.animations = std::move(next);
        state.animationKey = key;
    }

    // --- Transitions: a transitioned property whose value changed since
    // the last style change starts from where it is now (CSS Transitions 1 §3)
    const TransitionedProperties properties(style);
    auto tDurations = commaList(style.transitionDuration), tDelays = commaList(style.transitionDelay);
    auto tEasings = commaList(style.transitionTimingFunction);
    const auto durationOf = [&](size_t i) { return std::max(0.0, cssTimeMs(at(tDurations, i, "0s"))); };
    const auto delayOf = [&](size_t i) { return cssTimeMs(at(tDelays, i, "0s")); };
    const bool viewport = properties.count > 0 && followsViewport(*baseStyle);
    // Whether a transition may start or be interrupted
    bool compare = properties.count > 0 && state.baseStyle;
    if (compare && state.transitions.empty()) {
        compare = false;
        for (size_t i = 0; i < properties.count && !compare; i++) compare = durationOf(i) + delayOf(i) > 0;
        if (compare && properties.all < 0 && !viewport) {
            compare = std::any_of(properties.named.begin(), properties.named.end(), [&](const auto& entry) {
                return !sameValue(entry.first, *state.baseStyle, *baseStyle);
            });
        }
    }
    // Transitions of properties no longer transitioned are cancelled (§3):
    // transitioncancel, with the time since the delay ended (§6.1)
    auto cancelled = [&](const Transition& t) {
        events_.push_back({element, "transitioncancel", t.property,
                           std::max(0.0, std::min(t.currentMs(nowMs) - t.delayMs, t.durationMs)) / 1000.0});
    };
    const auto dropped = [&](const Transition& t) {
        if (properties.named.count(t.property)) return false;
        return properties.all < 0 || !base().count(t.property);
    };
    for (const Transition& t : state.transitions) {
        if (dropped(t)) cancelled(t);
    }
    std::erase_if(state.transitions, dropped);
    if (compare) {
        // (only what was transitioned at the last update has an old value)
        const TransitionedProperties earlier(*state.style);
        if (state.baseValues.empty()) state.baseValues = valuesOf(*state.baseStyle);
        for (const auto& [name, value] : base()) {
            const int i = properties.indexOf(name);
            if (i < 0 || earlier.indexOf(name) < 0) continue;
            auto before = state.baseValues.find(name);
            if (before == state.baseValues.end() || before->second == value) continue;
            double duration = durationOf(i);
            double delay = delayOf(i);
            auto running = std::find_if(state.transitions.begin(), state.transitions.end(),
                                        [&, &name = name](const Transition& t) { return t.property == name; });
            std::string from = before->second;
            if (running != state.transitions.end()) {
                if (running->to == value) continue;
                // From the running transition's current value
                auto applied = state.applied.find(name);
                if (applied != state.applied.end()) from = applied->second;
                // The one it interrupts is cancelled
                cancelled(*running);
                state.transitions.erase(running);
            }
            if (duration + delay <= 0 || !transitionable(name, from, value)) continue;
            Transition t;
            t.id = ++lastId_;
            t.property = name;
            t.from = from;
            t.to = value;
            t.easing = at(tEasings, i, "ease");
            t.startMs = nowMs;
            t.durationMs = duration;
            t.delayMs = delay;
            state.transitions.push_back(t);
            events_.push_back({element, "transitionrun", name, 0});
        }
    }
    // Values once written out are kept for the next change; those of this
    // viewport cannot be written out later
    if (viewport) base();
    if (properties.count == 0) values.clear();
    state.baseValues = std::move(values);
    state.style = shared;
    state.baseStyle = baseStyle;
}

bool CSSAnimationController::update(DOMDocument* document, StyleResolver& resolver, double nowMs) {
    if (document != document_) {
        clear();
        document_ = document;
    }
    if (!document) return false;
    for (auto& [element, state] : states_) state.seen = false;
    // Every element in tree order, through shadow trees; not under display: none
    struct Item {
        DOMNode* node;
        const CSSComputedStyle* parentStyle;
    };
    std::vector<Item> stack{{document, nullptr}};
    while (!stack.empty()) {
        Item item = stack.back();
        stack.pop_back();
        const CSSComputedStyle* style = item.parentStyle;
        if (item.node->nodeType() == NodeType::Element) {
            auto* element = static_cast<DOMElement*>(item.node);
            const auto& shared = resolver.getSharedComputedStyle(element);
            style = shared.get();
            if (!style || style->display == DisplayValue::None) continue;
            updateElement(element, shared, item.parentStyle, resolver, nowMs);
            // (updateElement may compute other styles: the pointer stays
            // valid, cached styles are not dropped while computing)
            if (DOMShadowRoot* root = element->shadowRoot()) stack.push_back({root, style});
        }
        const auto& children = item.node->childNodes();
        for (auto it = children.rbegin(); it != children.rend(); ++it) {
            if ((*it)->nodeType() == NodeType::Element || (*it)->nodeType() == NodeType::DocumentFragment)
                stack.push_back({it->get(), style});
        }
    }
    // Elements gone (removed, display: none) lose their animations; their
    // animated values go with them
    for (auto it = states_.begin(); it != states_.end();) {
        if (it->second.seen) {
            ++it;
            continue;
        }
        // (still alive: removed nodes are freed after the restyle that
        // follows their removal, destroyed ones were forgotten)
        if (!it->first->cssAnimationStyle().empty()) it->first->setCssAnimationStyle("");
        it = states_.erase(it);
    }
    return active();
}

bool CSSAnimationController::updateElements(DOMDocument* document, const std::vector<DOMElement*>& elements,
                                            StyleResolver& resolver, double nowMs) {
    if (!document || document != document_) return active();
    for (DOMElement* element : elements) {
        if (!element || !connectedTo(element, document)) continue;
        const auto& style = resolver.getSharedComputedStyle(element);
        if (!style || style->display == DisplayValue::None) continue;
        const DOMElement* parent = parentElementOf(element);
        const CSSComputedStyle* parentStyle = parent ? resolver.getComputedStyle(const_cast<DOMElement*>(parent)) : nullptr;
        updateElement(element, style, parentStyle, resolver, nowMs);
    }
    return active();
}

void CSSAnimationController::sample(DOMElement* element, ElementState& state, double nowMs) {
    std::map<std::string, std::string> values;
    // Animations, later names over earlier ones (§4.2)
    for (Animation& a : state.animations) {
        if (a.cancelled) continue;
        double local = a.currentMs(nowMs) - a.delayMs;
        double active = a.durationMs * a.iterations;
        if (a.durationMs <= 0 || a.iterations == 0) active = 0;
        int phase = local < 0 ? 0 : (std::isfinite(active) && local >= active) ? 2 : 1;
        // Played backwards it ends at its beginning
        const bool backAtStart = a.rate < 0 && local + a.delayMs <= 0;
        // Iteration progress (Web Animations 1 §4.8)
        double overall = 0;
        if (phase == 0) overall = 0;
        else if (phase == 2) overall = a.iterations;
        else overall = a.durationMs > 0 ? local / a.durationMs : 0;
        long iteration = (long)std::floor(overall);
        double progress = overall - iteration;
        if (phase == 2 && a.iterations > 0 && progress == 0 && std::isfinite(a.iterations)) {
            progress = 1;
            iteration -= 1;
        }
        if (iteration < 0) iteration = 0;
        bool forward = a.direction == "normal" || (a.direction == "alternate" && iteration % 2 == 0) ||
                       (a.direction == "alternate-reverse" && iteration % 2 == 1);
        double directed = forward ? progress : 1 - progress;

        // Events (§4.6): start on leaving the before phase, iteration on a
        // new iteration while active, end on reaching the after phase
        double elapsed = std::max(0.0, std::min(local, std::isfinite(active) ? active : local)) / 1000.0;
        if (backAtStart) {
            if (a.phase != 2) events_.push_back({element, "animationend", a.name, 0});
            a.phase = 2;
            phase = 0;
        } else if (phase != a.phase) {
            if ((a.phase <= 0) && phase >= 1) events_.push_back({element, "animationstart", a.name, 0});
            if (phase == 2) events_.push_back({element, "animationend", a.name, elapsed});
            a.phase = phase;
            a.iteration = iteration;
        } else if (phase == 1 && iteration != a.iteration) {
            events_.push_back({element, "animationiteration", a.name, iteration * a.durationMs / 1000.0});
            a.iteration = iteration;
        }

        bool applies = phase == 1 || (phase == 0 && (a.fill == "backwards" || a.fill == "both")) ||
                       (phase == 2 && (a.fill == "forwards" || a.fill == "both"));
        if (!applies || a.keyframes.empty()) continue;
        // Each property goes between the keyframes around the progress that
        // name it, eased by the first one's timing function (§3.9.1); the
        // first and the last keyframe have a value for every property
        for (const auto& first : a.keyframes.front().values) {
            const std::string& prop = first.first;
            const Keyframe* from = &a.keyframes.front();
            const Keyframe* to = nullptr;
            for (size_t k = 1; k < a.keyframes.size(); k++) {
                const Keyframe& frame = a.keyframes[k];
                if (!frame.values.count(prop)) continue;
                to = &frame;
                if (frame.offset > directed || k + 1 == a.keyframes.size()) break;
                from = &frame;
            }
            const std::string& fromValue = from->values.at(prop);
            if (!to || to == from) {
                values[prop] = fromValue;
                continue;
            }
            const double span = to->offset - from->offset;
            const double local01 = span > 0 ? (directed - from->offset) / span : 1.0;
            const double eased = cssEasing(from->easing.empty() ? a.easing : from->easing, local01, !forward);
            values[prop] = interpolateCssValue(prop, fromValue, to->values.at(prop), eased);
        }
    }
    // Transitions over animations (CSS Cascade 5 §6.2)
    for (auto it = state.transitions.begin(); it != state.transitions.end();) {
        Transition& t = *it;
        double local = t.currentMs(nowMs) - t.delayMs;
        if (local >= 0 && !t.started) {
            t.started = true;
            events_.push_back({element, "transitionstart", t.property, 0});
        }
        if (t.rate < 0 ? local + t.delayMs <= 0 : local >= t.durationMs) {
            if (given_.erase(t.id)) finished_.insert(t.id);
            events_.push_back({element, "transitionend", t.property, t.durationMs / 1000.0});
            it = state.transitions.erase(it);
            continue;
        }
        double p = local <= 0 ? 0 : t.durationMs > 0 ? local / t.durationMs : 1;
        values[t.property] = interpolateCssValue(t.property, t.from, t.to, cssEasing(t.easing, p));
        ++it;
    }
    if (values == state.applied) return;
    // Only opacity and transforms changed: the element just repaints
    bool paintOnly = true;
    std::set<std::string> names;
    for (const auto& [k, v] : values) names.insert(k);
    for (const auto& [k, v] : state.applied) names.insert(k);
    for (const std::string& name : names) {
        auto a = values.find(name), b = state.applied.find(name);
        bool changed = a == values.end() || b == state.applied.end() || a->second != b->second;
        if (changed && !isPaintOnlyProperty(name)) paintOnly = false;
    }
    state.applied = values;
    std::string css;
    for (const auto& [prop, value] : values) {
        if (value.empty()) continue;
        css += prop + ": " + value + "; ";
    }
    if (!css.empty()) css.pop_back();
    element->setCssAnimationStyle(css, paintOnly);
}

CSSAnimationInfo CSSAnimationController::infoOf(DOMElement* element, const Animation& a, double nowMs, bool keyframes) {
    CSSAnimationInfo info;
    info.id = a.id;
    info.element = element;
    info.name = a.name;
    info.rate = a.rate;
    info.paused = a.paused;
    info.durationMs = a.durationMs;
    info.delayMs = a.delayMs;
    info.iterations = a.iterations;
    info.direction = a.direction;
    info.fill = a.fill;
    info.easing = a.easing;
    const double end = std::max(0.0, a.delayMs + (a.durationMs <= 0 || a.iterations == 0 ? 0 : a.durationMs * a.iterations));
    info.currentMs = a.currentMs(nowMs);
    info.ended = a.rate < 0 ? info.currentMs <= 0 : info.currentMs >= end;
    if (info.ended && !a.paused) info.currentMs = a.rate < 0 ? 0 : end;
    if (keyframes) {
        for (const Keyframe& k : a.keyframes) info.keyframes.push_back({k.offset, k.easing.empty() ? a.easing : k.easing, k.values});
    }
    return info;
}

CSSAnimationInfo CSSAnimationController::infoOf(DOMElement* element, const Transition& t, double nowMs, bool keyframes) {
    CSSAnimationInfo info;
    info.id = t.id;
    info.element = element;
    info.transition = true;
    info.name = t.property;
    info.rate = t.rate;
    info.paused = t.paused;
    info.durationMs = t.durationMs;
    info.delayMs = t.delayMs;
    info.fill = "backwards";
    info.easing = t.easing;
    const double end = std::max(0.0, t.delayMs + t.durationMs);
    info.currentMs = t.currentMs(nowMs);
    info.ended = t.rate < 0 ? info.currentMs <= 0 : info.currentMs >= end;
    if (info.ended && !t.paused) info.currentMs = t.rate < 0 ? 0 : end;
    if (keyframes) info.keyframes = {{0.0, "linear", {{t.property, t.from}}}, {1.0, "linear", {{t.property, t.to}}}};
    return info;
}

std::vector<CSSAnimationInfo> CSSAnimationController::animations(const DOMNode* root, bool subtree, double nowMs) {
    std::vector<CSSAnimationInfo> transitions, animations;
    if (!root || states_.empty()) return transitions;
    const auto add = [&](DOMElement* element) {
        auto found = states_.find(element);
        if (found == states_.end()) return;
        const ElementState& state = found->second;
        // Transitions: by when they started, then by property (CSS Transitions 2 §2.1)
        std::vector<const Transition*> order;
        for (const Transition& t : state.transitions) order.push_back(&t);
        std::sort(order.begin(), order.end(), [](const Transition* a, const Transition* b) {
            return a->startMs != b->startMs ? a->startMs < b->startMs : a->property < b->property;
        });
        for (const Transition* t : order) {
            given_.insert(t->id);
            transitions.push_back(infoOf(element, *t, nowMs, true));
        }
        for (const Animation& a : state.animations) {
            if (a.cancelled) continue;
            CSSAnimationInfo info = infoOf(element, a, nowMs, true);
            // One at its end counts while it fills
            const char* fills = a.rate < 0 ? "backwards" : "forwards";
            if (info.ended && a.fill != fills && a.fill != "both") continue;
            animations.push_back(std::move(info));
        }
    };
    std::vector<const DOMNode*> stack{root};
    while (!stack.empty()) {
        const DOMNode* node = stack.back();
        stack.pop_back();
        if (node->nodeType() == NodeType::Element) {
            auto* element = static_cast<DOMElement*>(const_cast<DOMNode*>(node));
            add(element);
            if (subtree && element->shadowRoot()) stack.push_back(element->shadowRoot());
        }
        if (!subtree) break;
        const auto& children = node->childNodes();
        for (auto it = children.rbegin(); it != children.rend(); ++it) {
            if ((*it)->nodeType() == NodeType::Element) stack.push_back(it->get());
        }
    }
    transitions.insert(transitions.end(), std::make_move_iterator(animations.begin()), std::make_move_iterator(animations.end()));
    return transitions;
}

bool CSSAnimationController::read(uint64_t id, double nowMs, CSSAnimationInfo& out) const {
    for (const auto& [element, state] : states_) {
        for (const Transition& t : state.transitions) {
            if (t.id != id) continue;
            out = infoOf(element, t, nowMs, false);
            return true;
        }
        for (const Animation& a : state.animations) {
            if (a.id != id || a.cancelled) continue;
            out = infoOf(element, a, nowMs, false);
            return true;
        }
    }
    return false;
}

void CSSAnimationController::control(uint64_t id, Control what, double value, double nowMs) {
    const auto apply = [&](Clock& clock, double endMs) {
        const double at = clock.currentMs(nowMs);
        switch (what) {
        case Control::Pause:
            if (!clock.paused) clock.pausedAtMs = nowMs;
            clock.paused = true;
            break;
        case Control::Play:
            if (clock.paused) clock.startMs += nowMs - clock.pausedAtMs;
            clock.paused = false;
            // From the other end when it is at (or past) its end
            if (clock.rate > 0 && (at < 0 || at >= endMs)) clock.seek(0, nowMs);
            else if (clock.rate < 0 && (at <= 0 || at > endMs) && std::isfinite(endMs)) clock.seek(endMs, nowMs);
            break;
        case Control::Finish:
            if (clock.paused) clock.startMs += nowMs - clock.pausedAtMs;
            clock.paused = false;
            if (clock.rate >= 0 && !std::isfinite(endMs)) break;
            clock.seek(clock.rate < 0 ? 0 : endMs, nowMs);
            break;
        case Control::Seek:
            clock.seek(value, nowMs);
            break;
        case Control::Rate:
            clock.rate = value;
            clock.seek(at, nowMs);
            break;
        case Control::Cancel:
            break;
        }
    };
    for (auto& [element, state] : states_) {
        for (auto it = state.transitions.begin(); it != state.transitions.end(); ++it) {
            if (it->id != id) continue;
            if (what == Control::Cancel) {
                const double active = std::max(0.0, std::min(it->currentMs(nowMs) - it->delayMs, it->durationMs));
                events_.push_back({element, "transitioncancel", it->property, active / 1000.0});
                state.transitions.erase(it);
            } else {
                apply(*it, std::max(0.0, it->delayMs + it->durationMs));
            }
            sample(element, state, nowMs);
            return;
        }
        for (Animation& a : state.animations) {
            if (a.id != id || a.cancelled) continue;
            const double active = a.durationMs <= 0 || a.iterations == 0 ? 0 : a.durationMs * a.iterations;
            if (what == Control::Cancel) {
                if (a.phase == 0 || a.phase == 1) {
                    const double local = std::max(0.0, std::min(a.currentMs(nowMs) - a.delayMs, active));
                    events_.push_back({element, "animationcancel", a.name, local / 1000.0});
                }
                a.cancelled = true;
                a.phase = 2;
            } else {
                apply(a, std::max(0.0, a.delayMs + active));
                if (what != Control::Pause && a.phase == 2) a.phase = 0;   // it may run again
            }
            sample(element, state, nowMs);
            return;
        }
    }
}

void CSSAnimationController::tick(double nowMs) {
    for (auto& [element, state] : states_) sample(element, state, nowMs);
}

}  // namespace Zepra::WebCore
