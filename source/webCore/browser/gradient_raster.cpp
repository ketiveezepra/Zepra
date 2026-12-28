// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file gradient_raster.cpp
 * @brief CSS gradient backgrounds drawn on the CPU (see gradient_raster.h)
 */

#include "gradient_raster.h"

#include "../css/css_computed_style.hpp"
#include "layout_engine.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ZepraBrowser {

namespace {

constexpr float kPi = 3.14159265358979f;
constexpr int kRampSize = 1024;
// Bigger boxes are drawn at a lower resolution and stretched
constexpr double kMaxPixels = 2.5e6;

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n\f"), b = s.find_last_not_of(" \t\r\n\f");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

std::string lower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

// Splits at `sep` outside parentheses (whitespace: any run of it)
std::vector<std::string> splitTop(const std::string& s, char sep) {
    std::vector<std::string> out;
    int depth = 0;
    std::string cur;
    for (char c : s) {
        if (c == '(') depth++;
        else if (c == ')') depth--;
        bool split = depth == 0 && (sep == ' ' ? std::isspace((unsigned char)c) != 0 : c == sep);
        if (split) {
            if (sep != ' ' || !cur.empty()) out.push_back(trim(cur));
            cur.clear();
        } else {
            cur += c;
        }
    }
    if (sep != ' ' || !trim(cur).empty()) out.push_back(trim(cur));
    return out;
}

// A number with its unit ("12px", "50%", "45deg", "-8px", "0")
struct Dim {
    float value = 0;
    std::string unit;
};

bool parseDim(const std::string& text, Dim& out) {
    if (text.empty()) return false;
    const char* begin = text.c_str();
    char* end = nullptr;
    float v = std::strtof(begin, &end);
    if (end == begin) return false;
    out.value = v;
    out.unit = lower(std::string(end));
    return true;
}

bool parseAngle(const std::string& text, float& deg) {
    Dim d;
    if (!parseDim(text, d)) return false;
    if (d.unit == "deg") deg = d.value;
    else if (d.unit == "rad") deg = d.value * 180.0f / kPi;
    else if (d.unit == "turn") deg = d.value * 360.0f;
    else if (d.unit == "grad") deg = d.value * 0.9f;
    else if (d.unit.empty() && d.value == 0) deg = 0;
    else return false;
    return true;
}

// The font size em lengths of the background being read are taken against
// (GradientBackground::fontSize; rem is 16px)
thread_local float t_emPx = 16.0f;

struct EmScope {
    float previous;
    explicit EmScope(float em) : previous(t_emPx) { t_emPx = em > 0 ? em : 16.0f; }
    ~EmScope() { t_emPx = previous; }
};

// A length or percentage against `basis`: px, %, em, rem, pt, the viewport
// units, or a math function of them (calc(100% - 1rem))
bool parseLengthPercent(const std::string& text, float basis, float& px) {
    if (Zepra::WebCore::isCSSMathFunction(text)) {
        Zepra::WebCore::CSSLengthContext ctx;
        ctx.fontSize = t_emPx;
        ctx.viewportWidth = std::max(1.0f, layoutViewportWidth());
        ctx.viewportHeight = std::max(1.0f, layoutViewportHeight());
        Zepra::WebCore::CSSMathValue math;
        if (!Zepra::WebCore::evaluateCSSMath(text, ctx, math)) return false;
        float v = 0;
        if (math.isNumber) {
            if (math.number != 0) return false;
        } else {
            if (math.length.isAuto()) return false;
            v = math.length.toPx(ctx.fontSize, ctx.rootFontSize, ctx.viewportWidth, ctx.viewportHeight, basis);
            if (math.length.math != 0) v = Zepra::WebCore::evaluateDeferredMath(math.length.math, basis);
        }
        if (!std::isfinite(v)) return false;
        px = v;
        return true;
    }
    Dim d;
    if (!parseDim(text, d)) return false;
    if (d.unit == "px" || (d.unit.empty() && d.value == 0)) px = d.value;
    else if (d.unit == "%") px = d.value / 100.0f * basis;
    else if (d.unit == "em") px = d.value * t_emPx;
    else if (d.unit == "rem") px = d.value * 16.0f;
    else if (d.unit == "pt") px = d.value * 4.0f / 3.0f;
    else if (d.unit == "vw") px = d.value / 100.0f * std::max(1.0f, layoutViewportWidth());
    else if (d.unit == "vh") px = d.value / 100.0f * std::max(1.0f, layoutViewportHeight());
    else return false;
    return true;
}

struct Premul {
    float r = 0, g = 0, b = 0, a = 0;  // 0..1, colour channels multiplied by alpha
};

Premul premul(const Zepra::WebCore::CSSColor& c) {
    float a = c.a / 255.0f;
    return {c.r / 255.0f * a, c.g / 255.0f * a, c.b / 255.0f * a, a};
}

Premul mix(const Premul& x, const Premul& y, float t) {
    return {x.r + (y.r - x.r) * t, x.g + (y.g - x.g) * t, x.b + (y.b - x.b) * t, x.a + (y.a - x.a) * t};
}

// The colour space a gradient's stops are mixed in (CSS Images 4 §3.1,
// CSS Color 4 §12): sRGB unless the gradient names one, or one of its stops
// is written in a wide-gamut form (oklch(), lab(), color() ...: then Oklab)
enum class MixSpace : uint8_t { Srgb, SrgbLinear, Oklab, Oklch, Hsl };
// For the polar spaces: which way round the hue goes
enum class HueArc : uint8_t { Shorter, Longer, Increasing, Decreasing };

float srgbToLinear(float c) {
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

float linearToSrgb(float c) {
    c = std::clamp(c, 0.0f, 1.0f);
    return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}

// sRGB (0..1, not premultiplied) to Oklab and back (Ottosson's matrices)
void srgbToOklab(const float rgb[3], float lab[3]) {
    const float r = srgbToLinear(rgb[0]), g = srgbToLinear(rgb[1]), b = srgbToLinear(rgb[2]);
    const float l = std::cbrt(0.4122214708f * r + 0.5363325363f * g + 0.0514459929f * b);
    const float m = std::cbrt(0.2119034982f * r + 0.6806995451f * g + 0.1073969566f * b);
    const float s = std::cbrt(0.0883024619f * r + 0.2817188376f * g + 0.6299787005f * b);
    lab[0] = 0.2104542553f * l + 0.7936177850f * m - 0.0040720468f * s;
    lab[1] = 1.9779984951f * l - 2.4285922050f * m + 0.4505937099f * s;
    lab[2] = 0.0259040371f * l + 0.7827717662f * m - 0.8086757660f * s;
}

void oklabToSrgb(const float lab[3], float rgb[3]) {
    float l = lab[0] + 0.3963377774f * lab[1] + 0.2158037573f * lab[2];
    float m = lab[0] - 0.1055613458f * lab[1] - 0.0638541728f * lab[2];
    float s = lab[0] - 0.0894841775f * lab[1] - 1.2914855480f * lab[2];
    l = l * l * l;
    m = m * m * m;
    s = s * s * s;
    rgb[0] = linearToSrgb(4.0767416621f * l - 3.3077115913f * m + 0.2309699292f * s);
    rgb[1] = linearToSrgb(-1.2684380046f * l + 2.6097574011f * m - 0.3413193965f * s);
    rgb[2] = linearToSrgb(-0.0041960863f * l - 0.7034186147f * m + 1.7076147010f * s);
}

// sRGB to HSL (hue in degrees, saturation and lightness 0..1) and back
void srgbToHsl(const float rgb[3], float hsl[3]) {
    const float hi = std::max({rgb[0], rgb[1], rgb[2]}), lo = std::min({rgb[0], rgb[1], rgb[2]}), d = hi - lo;
    hsl[2] = (hi + lo) / 2;
    hsl[1] = d <= 1e-6f ? 0 : d / (1 - std::fabs(2 * hsl[2] - 1));
    float h = 0;
    if (d > 1e-6f) {
        if (hi == rgb[0]) h = std::fmod((rgb[1] - rgb[2]) / d, 6.0f);
        else if (hi == rgb[1]) h = (rgb[2] - rgb[0]) / d + 2;
        else h = (rgb[0] - rgb[1]) / d + 4;
    }
    hsl[0] = std::fmod(h * 60.0f + 360.0f, 360.0f);
}

void hslToSrgb(const float hsl[3], float rgb[3]) {
    const float c = (1 - std::fabs(2 * hsl[2] - 1)) * hsl[1], h = std::fmod(std::fmod(hsl[0], 360.0f) + 360.0f, 360.0f) / 60.0f;
    const float x = c * (1 - std::fabs(std::fmod(h, 2.0f) - 1)), m = hsl[2] - c / 2;
    float r = 0, g = 0, b = 0;
    if (h < 1) { r = c; g = x; }
    else if (h < 2) { r = x; g = c; }
    else if (h < 3) { g = c; b = x; }
    else if (h < 4) { g = x; b = c; }
    else if (h < 5) { r = x; b = c; }
    else { r = c; b = x; }
    rgb[0] = std::clamp(r + m, 0.0f, 1.0f);
    rgb[1] = std::clamp(g + m, 0.0f, 1.0f);
    rgb[2] = std::clamp(b + m, 0.0f, 1.0f);
}

// The hue between two (degrees) along the chosen arc (CSS Color 4 §12.4)
float mixHue(float h1, float h2, float t, HueArc arc) {
    float d = h2 - h1;
    switch (arc) {
        case HueArc::Shorter:
            if (d > 180) h1 += 360;
            else if (d < -180) h2 += 360;
            break;
        case HueArc::Longer:
            if (d > 0 && d < 180) h1 += 360;
            else if (d > -180 && d <= 0) h2 += 360;
            break;
        case HueArc::Increasing:
            if (d < 0) h2 += 360;
            break;
        case HueArc::Decreasing:
            if (d > 0) h1 += 360;
            break;
    }
    return std::fmod(std::fmod(h1 + (h2 - h1) * t, 360.0f) + 360.0f, 360.0f);
}

// Two colours mixed in `space`, premultiplied there as the specification
// has it (a hue is never premultiplied; a colour without one, grey or fully
// transparent, takes the other's)
Premul mixIn(MixSpace space, HueArc arc, const Premul& x, const Premul& y, float t) {
    if (space == MixSpace::Srgb) return mix(x, y, t);
    const float alpha = x.a + (y.a - x.a) * t;
    if (alpha <= 0) return {};
    const Premul* in[2] = {&x, &y};
    float c[2][3];      // coordinates in the space; for the polar ones c[.][2] is the hue
    bool hueless[2] = {false, false};
    for (int k = 0; k < 2; k++) {
        const float a = in[k]->a;
        const float rgb[3] = {a > 0 ? std::clamp(in[k]->r / a, 0.0f, 1.0f) : 0.0f,
                              a > 0 ? std::clamp(in[k]->g / a, 0.0f, 1.0f) : 0.0f,
                              a > 0 ? std::clamp(in[k]->b / a, 0.0f, 1.0f) : 0.0f};
        if (space == MixSpace::SrgbLinear) {
            for (int i = 0; i < 3; i++) c[k][i] = srgbToLinear(rgb[i]);
        } else if (space == MixSpace::Hsl) {
            float hsl[3];
            srgbToHsl(rgb, hsl);
            c[k][0] = hsl[1];
            c[k][1] = hsl[2];
            c[k][2] = hsl[0];
            hueless[k] = a <= 0 || hsl[1] < 1e-4f;
        } else {
            float lab[3];
            srgbToOklab(rgb, lab);
            if (space == MixSpace::Oklch) {
                const float chroma = std::hypot(lab[1], lab[2]);
                c[k][0] = lab[0];
                c[k][1] = chroma;
                c[k][2] = std::fmod(std::atan2(lab[2], lab[1]) * 180.0f / kPi + 360.0f, 360.0f);
                hueless[k] = a <= 0 || chroma < 1e-4f;
            } else {
                for (int i = 0; i < 3; i++) c[k][i] = lab[i];
            }
        }
    }
    const bool polar = space == MixSpace::Oklch || space == MixSpace::Hsl;
    float out[3];
    const int linearParts = polar ? 2 : 3;
    for (int i = 0; i < linearParts; i++) {
        const float a0 = c[0][i] * x.a, a1 = c[1][i] * y.a;
        out[i] = (a0 + (a1 - a0) * t) / alpha;
    }
    if (polar) {
        if (hueless[0] && hueless[1]) out[2] = 0;
        else if (hueless[0]) out[2] = c[1][2];
        else if (hueless[1]) out[2] = c[0][2];
        else out[2] = mixHue(c[0][2], c[1][2], t, arc);
    }
    float rgb[3];
    if (space == MixSpace::SrgbLinear) {
        for (int i = 0; i < 3; i++) rgb[i] = linearToSrgb(out[i]);
    } else if (space == MixSpace::Hsl) {
        const float hsl[3] = {out[2], std::clamp(out[0], 0.0f, 1.0f), std::clamp(out[1], 0.0f, 1.0f)};
        hslToSrgb(hsl, rgb);
    } else if (space == MixSpace::Oklch) {
        const float rad = out[2] * kPi / 180.0f;
        const float lab[3] = {out[0], out[1] * std::cos(rad), out[1] * std::sin(rad)};
        oklabToSrgb(lab, rgb);
    } else {
        oklabToSrgb(out, rgb);
    }
    return {rgb[0] * alpha, rgb[1] * alpha, rgb[2] * alpha, alpha};
}

bool looksLikeColor(const std::string& token) {
    if (token.empty()) return false;
    if (token[0] == '#') return true;
    if (token.find('(') != std::string::npos) return true;  // rgb(), hsl(), ...
    return std::isalpha((unsigned char)token[0]) != 0;
}

// One colour stop (or transition hint) as written
struct RawStop {
    bool hint = false;
    Premul color;
    std::string position;  // "" when not given
};

enum class Kind { Linear, Radial, Conic };

struct Gradient {
    Kind kind = Kind::Linear;
    bool repeating = false;
    // linear
    float angle = 180;              // degrees, CSS convention (0 = to top)
    int corner = 0;                 // "to <corner>": 1 top-right, 2 bottom-right, 3 bottom-left, 4 top-left
    // radial
    bool circle = false;
    std::string sizeKeyword = "farthest-corner";
    std::vector<std::string> explicitSize;  // one (circle) or two lengths
    // radial and conic
    std::vector<std::string> at;    // position after "at"
    float from = 0;                 // conic start angle
    std::vector<RawStop> stops;
    MixSpace space = MixSpace::Srgb;
    HueArc hueArc = HueArc::Shorter;
};

// "to right", "to top left", ...: false when the token is not one
bool parseDirection(const std::string& token, Gradient& g) {
    std::vector<std::string> words = splitTop(lower(token), ' ');
    if (words.size() < 2 || words[0] != "to") return false;
    bool top = false, bottom = false, left = false, right = false;
    for (size_t i = 1; i < words.size(); i++) {
        if (words[i] == "top") top = true;
        else if (words[i] == "bottom") bottom = true;
        else if (words[i] == "left") left = true;
        else if (words[i] == "right") right = true;
        else return false;
    }
    g.corner = 0;
    if (top && right) g.corner = 1;
    else if (bottom && right) g.corner = 2;
    else if (bottom && left) g.corner = 3;
    else if (top && left) g.corner = 4;
    else if (top) g.angle = 0;
    else if (right) g.angle = 90;
    else if (bottom) g.angle = 180;
    else if (left) g.angle = 270;
    else return false;
    return true;
}

// The shape/size/position prelude of radial-gradient() and conic-gradient()
bool parsePrelude(const std::string& token, Gradient& g) {
    std::vector<std::string> words = splitTop(token, ' ');
    if (words.empty()) return false;
    size_t i = 0;
    bool any = false;
    for (; i < words.size(); i++) {
        std::string w = lower(words[i]);
        if (w == "at") break;
        any = true;
        if (g.kind == Kind::Conic) {
            if (w == "from" && i + 1 < words.size() && parseAngle(words[i + 1], g.from)) { i++; continue; }
            return false;
        }
        if (w == "circle") g.circle = true;
        else if (w == "ellipse") g.circle = false;
        else if (w == "closest-side" || w == "farthest-side" || w == "closest-corner" || w == "farthest-corner")
            g.sizeKeyword = w;
        else if (Dim d; parseDim(w, d)) g.explicitSize.push_back(w);
        else return false;
    }
    if (g.kind == Kind::Radial && g.explicitSize.size() == 1 && !g.circle) {
        // A single length is a circle's radius
        bool saidEllipse = false;
        for (const auto& w : words) if (lower(w) == "ellipse") saidEllipse = true;
        if (saidEllipse) return false;
        g.circle = true;
    }
    if (i < words.size()) {
        if (i + 1 >= words.size()) return false;
        g.at.assign(words.begin() + (long)i + 1, words.end());
        any = true;
    }
    return any;
}

// Removes "in <colour space> [<shorter|longer|increasing|decreasing> hue]"
// from a gradient's first argument; false when it has none. `space` and
// `hue` get the two names, lower case ("" without a hue method).
bool stripInterpolationMethod(std::string& arg, std::string& space, std::string& hue) {
    std::vector<std::string> words = splitTop(arg, ' ');
    size_t at = words.size();
    for (size_t i = 0; i < words.size(); i++) {
        if (lower(words[i]) == "in") { at = i; break; }
    }
    if (at + 1 >= words.size()) return false;
    size_t end = at + 2;  // "in" and the colour space
    space = lower(words[at + 1]);
    hue.clear();
    if (end + 1 < words.size() && lower(words[end + 1]) == "hue") {
        hue = lower(words[end]);
        end += 2;
    }
    std::string rest;
    for (size_t i = 0; i < words.size(); i++) {
        if (i >= at && i < end) continue;
        if (!rest.empty()) rest += ' ';
        rest += words[i];
    }
    arg = rest;
    return true;
}

bool parseGradient(const std::string& layer, Gradient& g) {
    std::string text = trim(layer);
    size_t open = text.find('(');
    if (open == std::string::npos || text.back() != ')') return false;
    std::string name = lower(trim(text.substr(0, open)));
    if (name.compare(0, 8, "-webkit-") == 0) name = name.substr(8);
    if (name.compare(0, 10, "repeating-") == 0) {
        g.repeating = true;
        name = name.substr(10);
    }
    if (name == "linear-gradient") g.kind = Kind::Linear;
    else if (name == "radial-gradient") g.kind = Kind::Radial;
    else if (name == "conic-gradient") g.kind = Kind::Conic;
    else return false;

    std::vector<std::string> args = splitTop(text.substr(open + 1, text.size() - open - 2), ',');
    // The colour interpolation method ("to bottom in oklab", "in hsl longer hue",
    // CSS Images 4) sits in the first argument, before or after the direction
    // or shape. Colours are mixed in sRGB here; the words are taken out so the
    // rest of the argument reads as usual.
    bool spaceNamed = false;
    std::string spaceName, hueName;
    if (!args.empty() && stripInterpolationMethod(args[0], spaceName, hueName)) {
        if (trim(args[0]).empty()) args.erase(args.begin());
        spaceNamed = true;
        // The rectangular spaces close to Oklab are mixed there, the polar
        // ones in Oklch or HSL; the RGB spaces other than linear in sRGB
        if (spaceName == "oklab" || spaceName == "lab") g.space = MixSpace::Oklab;
        else if (spaceName == "oklch" || spaceName == "lch") g.space = MixSpace::Oklch;
        else if (spaceName == "hsl" || spaceName == "hwb") g.space = MixSpace::Hsl;
        else if (spaceName == "srgb-linear" || spaceName == "xyz" || spaceName == "xyz-d65" || spaceName == "xyz-d50")
            g.space = MixSpace::SrgbLinear;
        if (hueName == "longer") g.hueArc = HueArc::Longer;
        else if (hueName == "increasing") g.hueArc = HueArc::Increasing;
        else if (hueName == "decreasing") g.hueArc = HueArc::Decreasing;
    }
    size_t first = 0;
    if (!args.empty()) {
        const std::string& a0 = args[0];
        if (g.kind == Kind::Linear) {
            float deg;
            if (parseAngle(a0, deg)) { g.angle = deg; first = 1; }
            else if (parseDirection(a0, g)) first = 1;
        } else if (!looksLikeColor(a0) || lower(a0).compare(0, 2, "at") == 0 ||
                   lower(a0).compare(0, 4, "from") == 0 || lower(a0).find("circle") != std::string::npos ||
                   lower(a0).find("ellipse") != std::string::npos || lower(a0).find("closest") != std::string::npos ||
                   lower(a0).find("farthest") != std::string::npos) {
            if (parsePrelude(a0, g)) first = 1;
        }
    }
    for (size_t i = first; i < args.size(); i++) {
        // "rgb(0,0,0)50%": the position may follow the colour's ')' directly
        std::string arg;
        int depth = 0;
        for (size_t k = 0; k < args[i].size(); k++) {
            char c = args[i][k];
            arg += c;
            if (c == '(') depth++;
            else if (c == ')' && --depth == 0 && k + 1 < args[i].size() &&
                     !std::isspace((unsigned char)args[i][k + 1])) arg += ' ';
        }
        std::vector<std::string> parts = splitTop(arg, ' ');
        if (parts.empty()) return false;
        if (!looksLikeColor(parts[0])) {
            // A transition hint: a lone position between two colours
            if (parts.size() != 1) return false;
            RawStop hint;
            hint.hint = true;
            hint.position = parts[0];
            g.stops.push_back(hint);
            continue;
        }
        RawStop stop;
        const std::string colorText = lower(parts[0]);
        stop.color = premul(Zepra::WebCore::CSSColor::parse(colorText));
        // A stop that is not a legacy sRGB colour makes Oklab the default
        // space (CSS Images 4 §3.1)
        if (!spaceNamed) {
            for (const char* form : {"oklab(", "oklch(", "lab(", "lch(", "color("}) {
                if (colorText.compare(0, std::char_traits<char>::length(form), form) == 0) g.space = MixSpace::Oklab;
            }
        }
        if (parts.size() >= 2) stop.position = parts[1];
        g.stops.push_back(stop);
        if (parts.size() >= 3) {
            // "red 10% 20%": the colour twice
            RawStop second = stop;
            second.position = parts[2];
            g.stops.push_back(second);
        }
    }
    // Hints need a colour on each side
    while (!g.stops.empty() && g.stops.front().hint) g.stops.erase(g.stops.begin());
    while (!g.stops.empty() && g.stops.back().hint) g.stops.pop_back();
    for (size_t i = 1; i < g.stops.size(); i++) {
        if (g.stops[i].hint && g.stops[i - 1].hint) return false;
    }
    return !g.stops.empty();
}

// Stops resolved to positions along the gradient (in its own units: px
// along the line or ray, or degrees around a conic centre)
struct Stop {
    Premul color;
    float pos = 0;
    float hint = -1;  // a transition hint between this stop and the next
};

std::vector<Stop> resolveStops(const Gradient& g, float length) {
    // `length`: what 100% is (the line, the ray, or 360 degrees)
    std::vector<Stop> stops;
    std::vector<bool> known;
    float pendingHint = -1;
    bool hasPendingHint = false;
    for (const RawStop& raw : g.stops) {
        float pos = 0;
        bool have = false;
        if (!raw.position.empty()) {
            if (g.kind == Kind::Conic) {
                Dim d;
                if (parseDim(raw.position, d) && d.unit == "%") { pos = d.value / 100.0f * length; have = true; }
                else if (float deg; parseAngle(raw.position, deg)) { pos = deg; have = true; }
            } else {
                have = parseLengthPercent(raw.position, length, pos);
            }
        }
        if (raw.hint) {
            if (have) { pendingHint = pos; hasPendingHint = true; }
            continue;
        }
        if (hasPendingHint && !stops.empty()) stops.back().hint = pendingHint;
        hasPendingHint = false;
        Stop s;
        s.color = raw.color;
        s.pos = pos;
        stops.push_back(s);
        known.push_back(have);
    }
    if (stops.empty()) return stops;
    // CSS Images 3 §3.4.3: first and last default to 0% and 100%, positions
    // never go back, and unpositioned stops share the space between
    if (!known.front()) { stops.front().pos = 0; known.front() = true; }
    if (!known.back()) { stops.back().pos = length; known.back() = true; }
    float maxSoFar = stops.front().pos;
    for (size_t i = 0; i < stops.size(); i++) {
        if (known[i]) {
            stops[i].pos = std::max(stops[i].pos, maxSoFar);
            maxSoFar = stops[i].pos;
        }
    }
    for (size_t i = 1; i < stops.size(); i++) {
        if (known[i]) continue;
        size_t j = i;
        while (!known[j]) j++;
        float a = stops[i - 1].pos, b = stops[j].pos;
        for (size_t k = i; k < j; k++) stops[k].pos = a + (b - a) * (float)(k - i + 1) / (float)(j - i + 1);
        i = j;
    }
    for (Stop& s : stops) {
        if (s.hint >= 0) s.hint = std::max(s.hint, s.pos);
    }
    return stops;
}

// The colour at position p (in stop units), mixed in the gradient's space
Premul colorAt(const std::vector<Stop>& stops, float p, MixSpace space = MixSpace::Srgb,
               HueArc arc = HueArc::Shorter) {
    if (p <= stops.front().pos) return stops.front().color;
    if (p >= stops.back().pos) return stops.back().color;
    for (size_t i = 0; i + 1 < stops.size(); i++) {
        const Stop& a = stops[i];
        const Stop& b = stops[i + 1];
        if (p > b.pos) continue;
        float span = b.pos - a.pos;
        if (span <= 0) return b.color;
        float t = (p - a.pos) / span;
        if (a.hint >= 0 && a.hint < b.pos) {
            float h = (a.hint - a.pos) / span;
            if (h <= 0) t = 1;
            else if (h >= 1) t = 0;
            else t = std::pow(t, std::log(0.5f) / std::log(h));
        }
        return mixIn(space, arc, a.color, b.color, t);
    }
    return stops.back().color;
}

// background-position for one layer: x then y offsets of the tile inside
// the positioning area
void layerPosition(const std::string& text, float areaW, float areaH, float tileW, float tileH, float& ox, float& oy) {
    std::vector<std::string> words = splitTop(lower(text), ' ');
    auto isY = [](const std::string& w) { return w == "top" || w == "bottom"; };
    auto isX = [](const std::string& w) { return w == "left" || w == "right"; };
    auto keywordFraction = [](const std::string& w) -> float {
        if (w == "left" || w == "top") return 0;
        if (w == "right" || w == "bottom") return 1;
        return 0.5f;  // center
    };
    auto value = [&](const std::string& w, float area, float tile) -> float {
        if (w == "left" || w == "top" || w == "right" || w == "bottom" || w == "center")
            return (area - tile) * keywordFraction(w);
        Dim d;
        if (parseDim(w, d) && d.unit == "%") return (area - tile) * d.value / 100.0f;
        float px = 0;
        parseLengthPercent(w, area, px);
        return px;
    };
    ox = 0;
    oy = 0;
    if (words.empty()) return;
    if (words.size() == 1) {
        if (isY(words[0])) { ox = value("center", areaW, tileW); oy = value(words[0], areaH, tileH); }
        else { ox = value(words[0], areaW, tileW); oy = value("center", areaH, tileH); }
        return;
    }
    if (words.size() == 2) {
        std::string x = words[0], y = words[1];
        if (isY(x) || isX(y)) std::swap(x, y);
        ox = value(x, areaW, tileW);
        oy = value(y, areaH, tileH);
        return;
    }
    // Three or four values: edge keywords, each with an optional offset
    float fx = 0, fy = 0;
    bool setX = false, setY = false;
    for (size_t i = 0; i < words.size(); i++) {
        const std::string& w = words[i];
        bool hasOffset = i + 1 < words.size() && !isX(words[i + 1]) && !isY(words[i + 1]) && words[i + 1] != "center";
        float offset = 0;
        if (hasOffset) {
            Dim d;
            if (parseDim(words[i + 1], d) && d.unit == "%") offset = (isY(w) ? areaH - tileH : areaW - tileW) * d.value / 100.0f;
            else parseLengthPercent(words[i + 1], isY(w) ? areaH : areaW, offset);
        }
        if (isX(w) || (w == "center" && !setX && !(i + 1 < words.size() && isX(words[i + 1])))) {
            fx = w == "right" ? (areaW - tileW) - offset : w == "center" ? (areaW - tileW) / 2 : offset;
            setX = true;
        } else if (isY(w) || w == "center") {
            fy = w == "bottom" ? (areaH - tileH) - offset : w == "center" ? (areaH - tileH) / 2 : offset;
            setY = true;
        }
        if (hasOffset) i++;
    }
    ox = setX ? fx : (areaW - tileW) / 2;
    oy = setY ? fy : (areaH - tileH) / 2;
}

// background-size for a gradient (no natural size): auto is the area
void layerSize(const std::string& text, float areaW, float areaH, float& tw, float& th) {
    std::vector<std::string> words = splitTop(lower(text), ' ');
    tw = areaW;
    th = areaH;
    if (words.empty() || words[0] == "cover" || words[0] == "contain") return;
    float v;
    if (words[0] != "auto" && parseLengthPercent(words[0], areaW, v)) tw = v;
    if (words.size() > 1 && words[1] != "auto" && parseLengthPercent(words[1], areaH, v)) th = v;
}

void layerRepeat(const std::string& text, bool& rx, bool& ry) {
    std::vector<std::string> words = splitTop(lower(text), ' ');
    rx = ry = true;
    if (words.size() == 1) {
        if (words[0] == "no-repeat") rx = ry = false;
        else if (words[0] == "repeat-x") ry = false;
        else if (words[0] == "repeat-y") rx = false;
    } else if (words.size() >= 2) {
        rx = words[0] != "no-repeat";
        ry = words[1] != "no-repeat";
    }
}

// The i-th entry of a comma list, the list repeating (CSS Backgrounds 3 §2.2)
std::string listItem(const std::vector<std::string>& list, size_t i) {
    if (list.empty()) return "";
    return list[i % list.size()];
}

// One layer, ready to sample at a point of its tile
struct Layer {
    Gradient g;
    float tileW = 0, tileH = 0;
    float originX = 0, originY = 0;  // the tile's top-left in border-box px
    bool repeatX = true, repeatY = true;
    // Geometry within the tile
    float cx = 0, cy = 0;        // radial/conic centre; linear: tile centre
    float dirX = 0, dirY = 0;    // linear direction
    float lineLength = 1;        // linear: gradient line; radial: x radius
    float rx = 1, ry = 1;        // radial radii
    std::vector<Stop> stops;
    float first = 0, last = 1;   // stop range (repeating)
    std::vector<Premul> ramp;    // colours sampled over [first, last] (or the stop range)
    float rampFrom = 0, rampTo = 1;
};

bool prepareLayer(Layer& L) {
    float w = L.tileW, h = L.tileH;
    const Gradient& g = L.g;
    float length = 1;
    if (g.kind == Kind::Linear) {
        float angle = g.angle;
        float a = std::atan2(h, w) * 180.0f / kPi;
        switch (g.corner) {
            case 1: angle = a; break;
            case 2: angle = 180 - a; break;
            case 3: angle = 180 + a; break;
            case 4: angle = 360 - a; break;
            default: break;
        }
        float rad = angle * kPi / 180.0f;
        L.dirX = std::sin(rad);
        L.dirY = -std::cos(rad);
        L.cx = w / 2;
        L.cy = h / 2;
        length = std::fabs(w * L.dirX) + std::fabs(h * L.dirY);
        if (length <= 0) length = 1;
        L.lineLength = length;
    } else {
        // Centre: "at <position>", default the middle
        float px = w / 2, py = h / 2;
        if (!g.at.empty()) {
            std::string at;
            for (const auto& s : g.at) at += (at.empty() ? "" : " ") + s;
            // A position of a zero-size tile in a w x h area: the offsets
            // are the point itself
            layerPosition(at, w, h, 0, 0, px, py);
        }
        L.cx = px;
        L.cy = py;
        if (g.kind == Kind::Radial) {
            float dl = std::fabs(px), dr = std::fabs(w - px), dt = std::fabs(py), db = std::fabs(h - py);
            float rx = 0, ry = 0;
            if (!g.explicitSize.empty()) {
                parseLengthPercent(g.explicitSize[0], w, rx);
                ry = rx;
                if (!g.circle && g.explicitSize.size() > 1) parseLengthPercent(g.explicitSize[1], h, ry);
            } else {
                const std::string& k = g.sizeKeyword;
                bool closest = k.compare(0, 7, "closest") == 0;
                bool corner = k.find("corner") != std::string::npos;
                float sx = closest ? std::min(dl, dr) : std::max(dl, dr);
                float sy = closest ? std::min(dt, db) : std::max(dt, db);
                if (g.circle) {
                    if (corner) rx = std::sqrt(sx * sx + sy * sy);
                    else rx = closest ? std::min(sx, sy) : std::max(sx, sy);
                    ry = rx;
                } else if (corner) {
                    // An ellipse with the side case's aspect ratio through
                    // that corner: rx = sqrt(2) * sx, ry = sqrt(2) * sy
                    rx = sx * std::sqrt(2.0f);
                    ry = sy * std::sqrt(2.0f);
                } else {
                    rx = sx;
                    ry = sy;
                }
            }
            L.rx = std::max(rx, 1e-3f);
            L.ry = std::max(ry, 1e-3f);
            length = L.rx;
        } else {
            length = 360.0f;
        }
    }
    L.stops = resolveStops(g, length);
    if (L.stops.empty()) return false;
    L.first = L.stops.front().pos;
    L.last = L.stops.back().pos;
    if (g.repeating && L.last - L.first <= 1e-4f) {
        // A zero-length repeat paints the average colour (§3.4.3); its last colour is close enough
        L.g.repeating = false;
    }
    L.rampFrom = L.first;
    L.rampTo = L.last > L.first ? L.last : L.first + 1;
    L.ramp.resize(kRampSize);
    for (int i = 0; i < kRampSize; i++) {
        float p = L.rampFrom + (L.rampTo - L.rampFrom) * (float)i / (float)(kRampSize - 1);
        L.ramp[i] = colorAt(L.stops, p, g.space, g.hueArc);
    }
    return true;
}

// The layer's colour at a point of its tile (tile coordinates, px)
Premul sampleLayer(const Layer& L, float x, float y) {
    float p;
    if (L.g.kind == Kind::Linear) {
        // px along the gradient line, which is centred on the tile
        p = (x - L.cx) * L.dirX + (y - L.cy) * L.dirY + L.lineLength / 2;
    } else if (L.g.kind == Kind::Radial) {
        float dx = (x - L.cx) / L.rx, dy = (y - L.cy) / L.ry;
        p = std::sqrt(dx * dx + dy * dy) * L.rx;
    } else {
        // Clockwise from the top, starting at `from`
        float deg = std::atan2(x - L.cx, -(y - L.cy)) * 180.0f / kPi - L.g.from;
        p = std::fmod(std::fmod(deg, 360.0f) + 360.0f, 360.0f);
    }
    if (L.g.repeating) {
        float span = L.last - L.first;
        p = L.first + std::fmod(std::fmod(p - L.first, span) + span, span);
    } else {
        // A hair of tolerance: layers that meet at a hard stop on a diagonal
        // (checkerboards) would otherwise both miss the pixels on the seam
        if (p <= L.first + 1e-3f) return L.stops.front().color;
        if (p >= L.last - 1e-3f) return L.stops.back().color;
    }
    float f = (p - L.rampFrom) / (L.rampTo - L.rampFrom) * (kRampSize - 1);
    int i = std::clamp((int)std::lround(f), 0, kRampSize - 1);
    return L.ramp[i];
}

// A background box of a layer: 0 border-box, 1 padding-box, 2 content-box
int boxKeyword(const std::string& text, int fallback) {
    const std::string word = lower(trim(text));
    if (word == "border-box") return 0;
    if (word == "padding-box") return 1;
    if (word == "content-box") return 2;
    return fallback;
}

} // namespace

std::vector<std::string> backgroundLayers(const std::string& list) {
    if (trim(list).empty()) return {};
    return splitTop(list, ',');
}

std::string backgroundListItem(const std::string& list, size_t index) {
    return listItem(backgroundLayers(list), index);
}

bool isGradientLayer(const std::string& layer) {
    Gradient g;
    return parseGradient(layer, g);
}

void backgroundTile(const std::string& size, const std::string& position, float areaW, float areaH, float naturalW,
                    float naturalH, float fontSize, float& tileW, float& tileH, float& offsetX, float& offsetY) {
    EmScope em(fontSize);
    const bool natural = naturalW > 0 && naturalH > 0;
    tileW = natural ? naturalW : areaW;
    tileH = natural ? naturalH : areaH;
    std::vector<std::string> words = splitTop(lower(size), ' ');
    if (!words.empty() && (words[0] == "cover" || words[0] == "contain")) {
        if (natural) {
            const float scale = words[0] == "cover" ? std::max(areaW / naturalW, areaH / naturalH)
                                                    : std::min(areaW / naturalW, areaH / naturalH);
            tileW = naturalW * scale;
            tileH = naturalH * scale;
        }
    } else if (!words.empty()) {
        // auto, or a length or percentage; a single value leaves the height auto
        float w = -1, h = -1, v = 0;
        if (words[0] != "auto" && parseLengthPercent(words[0], areaW, v)) w = std::max(0.0f, v);
        if (words.size() > 1 && words[1] != "auto" && parseLengthPercent(words[1], areaH, v)) h = std::max(0.0f, v);
        if (w >= 0 && h >= 0) {
            tileW = w;
            tileH = h;
        } else if (w >= 0) {
            tileW = w;
            tileH = natural ? w * naturalH / naturalW : areaH;
        } else if (h >= 0) {
            tileH = h;
            tileW = natural ? h * naturalW / naturalH : areaW;
        }
    }
    layerPosition(trim(position).empty() ? "0% 0%" : position, areaW, areaH, tileW, tileH, offsetX, offsetY);
}

void fitCornerRadii(float width, float height, float radii[4]) {
    float vertical[4] = {radii[0], radii[1], radii[2], radii[3]};
    fitCornerRadii(width, height, radii, vertical);
}

void fitCornerRadii(float width, float height, float radiusX[4], float radiusY[4]) {
    for (int i = 0; i < 4; i++) {
        for (float* r : {&radiusX[i], &radiusY[i]}) {
            if (!(*r > 0) || !std::isfinite(*r)) *r = *r > 0 ? 1e9f : 0.0f;
        }
        // A corner without one of its radii is square
        if (width <= 0 || height <= 0 || radiusX[i] <= 0 || radiusY[i] <= 0) radiusX[i] = radiusY[i] = 0;
    }
    if (width <= 0 || height <= 0) return;
    // Along each side the two radii must fit
    double f = 1.0;
    const double sums[4] = {(double)radiusX[0] + radiusX[1], (double)radiusY[1] + radiusY[2],
                            (double)radiusX[2] + radiusX[3], (double)radiusY[3] + radiusY[0]};
    const double sides[4] = {width, height, width, height};
    for (int i = 0; i < 4; i++) {
        if (sums[i] > sides[i]) f = std::min(f, sides[i] / sums[i]);
    }
    if (f < 1.0) {
        for (int i = 0; i < 4; i++) {
            radiusX[i] = (float)(radiusX[i] * f);
            radiusY[i] = (float)(radiusY[i] * f);
        }
    }
}

float cornerCoverage(float x, float y, float w, float h, const float radii[4]) {
    return cornerCoverage(x, y, w, h, radii, radii);
}

float cornerCoverage(float x, float y, float w, float h, const float rx[4], const float ry[4]) {
    // The corner whose rectangle the point is in, if any, and the point from
    // the middle of its ellipse
    float a, b, dx, dy;
    if (x < rx[0] && y < ry[0]) { a = rx[0]; b = ry[0]; dx = a - x; dy = b - y; }
    else if (x > w - rx[1] && y < ry[1]) { a = rx[1]; b = ry[1]; dx = x - w + a; dy = b - y; }
    else if (x > w - rx[2] && y > h - ry[2]) { a = rx[2]; b = ry[2]; dx = x - w + a; dy = y - h + b; }
    else if (x < rx[3] && y > h - ry[3]) { a = rx[3]; b = ry[3]; dx = a - x; dy = y - h + b; }
    else return (x < 0 || y < 0 || x > w || y > h) ? 0.0f : 1.0f;
    if (a == b) return std::clamp(a - std::hypot(dx, dy) + 0.5f, 0.0f, 1.0f);
    // The distance to the ellipse, to first order
    const float k = std::hypot(dx / a, dy / b), slope = std::hypot(dx / (a * a), dy / (b * b));
    return slope > 0 ? std::clamp((1 - k) * k / slope + 0.5f, 0.0f, 1.0f) : 1.0f;
}

void gradientPixelSize(float width, float height, int& pixelWidth, int& pixelHeight) {
    double w = std::max(1.0f, std::round(width)), h = std::max(1.0f, std::round(height));
    double scale = w * h > kMaxPixels ? std::sqrt(kMaxPixels / (w * h)) : 1.0;
    pixelWidth = std::max(1, (int)std::lround(w * scale));
    pixelHeight = std::max(1, (int)std::lround(h * scale));
}

bool isGradientBackground(const std::string& image) {
    if (image.find("gradient(") == std::string::npos) return false;
    return lower(image).find("url(") == std::string::npos;
}

std::string gradientBackgroundKey(const GradientBackground& bg, int pixelWidth, int pixelHeight) {
    char dims[480];
    std::snprintf(dims, sizeof dims,
                  "|%dx%d|%.2f,%.2f|%.2f,%.2f,%.2f,%.2f|%.2f|%.2f,%.2f,%.2f,%.2f|%.2f|%02x%02x%02x%02x|%.2f,%.2f,%.2f,%.2f|%.4f",
                  pixelWidth, pixelHeight, bg.width, bg.height, bg.borderTop, bg.borderRight, bg.borderBottom,
                  bg.borderLeft, bg.radius, bg.radii[0], bg.radii[1], bg.radii[2], bg.radii[3], bg.fontSize, bg.colorR,
                  bg.colorG, bg.colorB, bg.colorA, bg.paddingTop, bg.paddingRight, bg.paddingBottom, bg.paddingLeft,
                  bg.opacity);
    if (bg.radiiY[0] >= 0)
        std::snprintf(dims + std::strlen(dims), sizeof dims - std::strlen(dims), "|y%.2f,%.2f,%.2f,%.2f", bg.radiiY[0],
                      bg.radiiY[1], bg.radiiY[2], bg.radiiY[3]);
    if (bg.radiusPercent > 0) std::snprintf(dims + std::strlen(dims), sizeof dims - std::strlen(dims), "|%.2f%%", bg.radiusPercent);
    return bg.image + "|" + bg.size + "|" + bg.position + "|" + bg.repeat + "|" + bg.clip + "|" + bg.origin + dims;
}

bool rasterizeGradientBackground(const GradientBackground& bg, int pixelWidth, int pixelHeight,
                                 std::vector<uint8_t>& rgba) {
    if (pixelWidth <= 0 || pixelHeight <= 0 || bg.width <= 0 || bg.height <= 0) return false;
    EmScope em(bg.fontSize);
    // The three boxes of the background (CSS Backgrounds 3 §3.7, §3.8):
    // border, padding and content box, as left, top, right, bottom edges
    const float edges[3][4] = {
        {0, 0, bg.width, bg.height},
        {bg.borderLeft, bg.borderTop, bg.width - bg.borderRight, bg.height - bg.borderBottom},
        {bg.borderLeft + bg.paddingLeft, bg.borderTop + bg.paddingTop, bg.width - bg.borderRight - bg.paddingRight,
         bg.height - bg.borderBottom - bg.paddingBottom}};
    // The corners of the border box, and of the boxes inside it: each
    // radius less the width between on its side (§5.2)
    float radiiX[3][4], radiiY[3][4];
    for (int i = 0; i < 4; i++) {
        radiiX[0][i] = bg.radii[0] >= 0 ? bg.radii[i] : bg.radius;
        radiiY[0][i] = bg.radiiY[0] >= 0 ? bg.radiiY[i] : radiiX[0][i];
        if (bg.radiusPercent > 0) {
            radiiX[0][i] = bg.width * bg.radiusPercent / 100.0f;
            radiiY[0][i] = bg.height * bg.radiusPercent / 100.0f;
        }
    }
    fitCornerRadii(bg.width, bg.height, radiiX[0], radiiY[0]);
    for (int box = 1; box < 3; box++) {
        const float left = edges[box][0], top = edges[box][1], right = bg.width - edges[box][2],
                    bottom = bg.height - edges[box][3];
        const float across[4] = {left, right, right, left}, down[4] = {top, top, bottom, bottom};
        for (int i = 0; i < 4; i++) {
            radiiX[box][i] = std::max(0.0f, radiiX[0][i] - across[i]);
            radiiY[box][i] = std::max(0.0f, radiiY[0][i] - down[i]);
            if (radiiX[box][i] <= 0 || radiiY[box][i] <= 0) radiiX[box][i] = radiiY[box][i] = 0;
        }
    }
    auto coverage = [&](int box, float x, float y) {
        const float* e = edges[box];
        const float w = e[2] - e[0], h = e[3] - e[1];
        if (w <= 0 || h <= 0) return 0.0f;
        // Straight edges of an inner box cut at the pixel
        if (box != 0 && (x < e[0] || y < e[1] || x > e[2] || y > e[3])) return 0.0f;
        return cornerCoverage(x - e[0], y - e[1], w, h, radiiX[box], radiiY[box]);
    };

    std::vector<std::string> images = splitTop(bg.image, ',');
    std::vector<std::string> sizes = bg.size.empty() ? std::vector<std::string>{} : splitTop(bg.size, ',');
    std::vector<std::string> positions = bg.position.empty() ? std::vector<std::string>{} : splitTop(bg.position, ',');
    std::vector<std::string> repeats = bg.repeat.empty() ? std::vector<std::string>{} : splitTop(bg.repeat, ',');
    std::vector<std::string> clips = bg.clip.empty() ? std::vector<std::string>{} : splitTop(bg.clip, ',');
    std::vector<std::string> origins = bg.origin.empty() ? std::vector<std::string>{} : splitTop(bg.origin, ',');

    // The first layer is on top: draw from the last
    std::vector<Layer> layers;
    std::vector<int> layerClip;
    for (size_t i = images.size(); i-- > 0;) {
        Layer L;
        if (!parseGradient(images[i], L.g)) continue;
        // Positioning area: background-origin, the padding box by default
        const float* area = edges[boxKeyword(listItem(origins, i), 1)];
        const float areaW = std::max(0.0f, area[2] - area[0]), areaH = std::max(0.0f, area[3] - area[1]);
        layerSize(listItem(sizes, i), areaW, areaH, L.tileW, L.tileH);
        if (L.tileW < 0.01f || L.tileH < 0.01f) continue;
        float ox, oy;
        layerPosition(listItem(positions, i).empty() ? "0% 0%" : listItem(positions, i), areaW, areaH, L.tileW,
                      L.tileH, ox, oy);
        L.originX = area[0] + ox;
        L.originY = area[1] + oy;
        layerRepeat(listItem(repeats, i), L.repeatX, L.repeatY);
        if (!prepareLayer(L)) continue;
        layers.push_back(std::move(L));
        layerClip.push_back(boxKeyword(listItem(clips, i), 0));
    }
    // The colour is clipped as the bottom layer is (§3.10)
    const bool hasColor = bg.colorA > 0;
    const int colorClip = boxKeyword(images.empty() ? listItem(clips, 0) : listItem(clips, images.size() - 1), 0);
    const float colorAlpha = bg.colorA / 255.0f;
    const Premul color = {bg.colorR / 255.0f * colorAlpha, bg.colorG / 255.0f * colorAlpha,
                          bg.colorB / 255.0f * colorAlpha, colorAlpha};
    if (layers.empty() && !hasColor) return false;
    const float opacity = std::clamp(bg.opacity, 0.0f, 1.0f);

    rgba.assign((size_t)pixelWidth * pixelHeight * 4, 0);
    float sx = bg.width / (float)pixelWidth, sy = bg.height / (float)pixelHeight;
    for (int j = 0; j < pixelHeight; j++) {
        float y = (j + 0.5f) * sy;
        for (int i = 0; i < pixelWidth; i++) {
            float x = (i + 0.5f) * sx;
            Premul out;
            if (hasColor) {
                const float in = colorClip == 0 ? 1.0f : coverage(colorClip, x, y);
                out = {color.r * in, color.g * in, color.b * in, color.a * in};
            }
            for (size_t n = 0; n < layers.size(); n++) {
                const Layer& L = layers[n];
                float u = x - L.originX, v = y - L.originY;
                if (L.repeatX) u = std::fmod(std::fmod(u, L.tileW) + L.tileW, L.tileW);
                else if (u < 0 || u >= L.tileW) continue;
                if (L.repeatY) v = std::fmod(std::fmod(v, L.tileH) + L.tileH, L.tileH);
                else if (v < 0 || v >= L.tileH) continue;
                Premul c = sampleLayer(L, u, v);
                if (layerClip[n] != 0) {
                    const float in = coverage(layerClip[n], x, y);
                    if (in <= 0) continue;
                    c = {c.r * in, c.g * in, c.b * in, c.a * in};
                }
                // Source over
                float k = 1 - c.a;
                out = {c.r + out.r * k, c.g + out.g * k, c.b + out.b * k, c.a + out.a * k};
            }
            float cover = coverage(0, x, y) * opacity;
            float a = out.a * cover;
            uint8_t* px = &rgba[((size_t)j * pixelWidth + i) * 4];
            if (out.a > 0) {
                px[0] = (uint8_t)std::lround(std::clamp(out.r / out.a, 0.0f, 1.0f) * 255);
                px[1] = (uint8_t)std::lround(std::clamp(out.g / out.a, 0.0f, 1.0f) * 255);
                px[2] = (uint8_t)std::lround(std::clamp(out.b / out.a, 0.0f, 1.0f) * 255);
            }
            px[3] = (uint8_t)std::lround(std::clamp(a, 0.0f, 1.0f) * 255);
        }
    }
    return true;
}

} // namespace ZepraBrowser
