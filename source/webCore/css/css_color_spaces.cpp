// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file css_color_spaces.cpp
 * @brief color-mix(), relative colours, math in colour channels and the
 *        wide-gamut spaces of color(), computed in floating point
 */

#include "css/css_color_spaces.hpp"

#include "css/css_computed_style.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace Zepra::WebCore {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kMaxNesting = 16;

/// A colour as linear-light sRGB, not clipped to the gamut, with alpha 0..1
struct Linear {
    double c[3] = {0, 0, 0};
    double alpha = 1;
};

enum class Space {
    Srgb, SrgbLinear, DisplayP3, A98Rgb, ProphotoRgb, Rec2020, XyzD65, XyzD50,
    Lab, Oklab, Hsl, Hwb, Lch, Oklch,
};

bool isPolar(Space s) { return s == Space::Hsl || s == Space::Hwb || s == Space::Lch || s == Space::Oklch; }
/// Index of the hue among a polar space's components
int hueIndex(Space s) { return s == Space::Hsl || s == Space::Hwb ? 0 : 2; }

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n\f"), b = s.find_last_not_of(" \t\r\n\f");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

void multiply(const double m[3][3], const double in[3], double out[3]) {
    double r[3];
    for (int i = 0; i < 3; i++) r[i] = m[i][0] * in[0] + m[i][1] * in[1] + m[i][2] * in[2];
    std::copy(r, r + 3, out);
}

// The matrices of CSS Color 4 §17 (sample code for colour conversion)
const double kSrgbToXyz[3][3] = {{0.4123907992659595, 0.357584339383878, 0.1804807884018343},
                                 {0.21263900587151027, 0.715168678767756, 0.07219231536073371},
                                 {0.01933081871559182, 0.11919477979462598, 0.9505321522496607}};
const double kXyzToSrgb[3][3] = {{3.2409699419045226, -1.537383177570094, -0.4986107602930034},
                                 {-0.9692436362808796, 1.8759675015077202, 0.04155505740717559},
                                 {0.05563007969699366, -0.20397695888897652, 1.0569715142428786}};
const double kP3ToXyz[3][3] = {{0.4865709486482162, 0.26566769316909306, 0.1982172852343625},
                               {0.2289745640697488, 0.6917385218365064, 0.079286914093745},
                               {0.0, 0.04511338185890264, 1.043944368900976}};
const double kXyzToP3[3][3] = {{2.493496911941425, -0.9313836179191239, -0.40271078445071684},
                               {-0.8294889695615747, 1.7626640603183463, 0.023624685841943577},
                               {0.03584583024378447, -0.07617238926804182, 0.9568845240076872}};
const double kA98ToXyz[3][3] = {{0.5766690429101305, 0.1855582379065463, 0.1882286462349947},
                                {0.29734497525053605, 0.6273635662554661, 0.0752914584939978},
                                {0.02703136138641234, 0.07068885253582723, 0.9913375368376388}};
const double kXyzToA98[3][3] = {{2.0415879038107465, -0.5650069742788596, -0.34473135077832956},
                                {-0.9692436362808795, 1.8759675015077202, 0.04155505740717557},
                                {0.013444280632031142, -0.11836239223101838, 1.0151749943912054}};
const double kProphotoToXyzD50[3][3] = {{0.7977604896723027, 0.13518583717574031, 0.0313493495815248},
                                        {0.2880711282292934, 0.7118432178101014, 0.00008565396060525902},
                                        {0.0, 0.0, 0.8251046025104601}};
const double kXyzD50ToProphoto[3][3] = {{1.3457989731028281, -0.25558010007997534, -0.05110628506753401},
                                        {-0.5446224939028347, 1.5082327413132781, 0.02053603239147973},
                                        {0.0, 0.0, 1.2119675456389454}};
const double kRec2020ToXyz[3][3] = {{0.6369580483012914, 0.14461690358620832, 0.1688809751641721},
                                    {0.2627002120112671, 0.6779980715188708, 0.05930171646986196},
                                    {0.0, 0.028072693049087428, 1.060985057710791}};
const double kXyzToRec2020[3][3] = {{1.7166511879712674, -0.35567078377639233, -0.25336628137365974},
                                    {-0.6666843518324892, 1.6164812366349395, 0.01576854581391113},
                                    {0.017639857445310783, -0.042770613257808524, 0.9421031212354738}};
// Bradford chromatic adaptation between the D65 and D50 white points
const double kD65ToD50[3][3] = {{1.0479298208405488, 0.022946793341019088, -0.05019222954313557},
                                {0.029627815688159344, 0.990434484573249, -0.01707382502938514},
                                {-0.009243058152591178, 0.015055144896577895, 0.7518742899580008}};
const double kD50ToD65[3][3] = {{0.9554734527042182, -0.023098536874261423, 0.0632593086610217},
                                {-0.028369706963208136, 1.0099954580058226, 0.021041398966943008},
                                {0.012314001688319899, -0.020507696433477912, 1.3303659366080753}};
const double kD50White[3] = {0.3457 / 0.3585, 1.0, (1.0 - 0.3457 - 0.3585) / 0.3585};

double sign(double v) { return v < 0 ? -1.0 : 1.0; }

// Transfer functions, extended to negative values by symmetry
double srgbToLinear(double v) {
    double a = std::fabs(v);
    return a <= 0.04045 ? v / 12.92 : sign(v) * std::pow((a + 0.055) / 1.055, 2.4);
}
double linearToSrgb(double v) {
    double a = std::fabs(v);
    return a <= 0.0031308 ? v * 12.92 : sign(v) * (1.055 * std::pow(a, 1.0 / 2.4) - 0.055);
}
double a98ToLinear(double v) { return sign(v) * std::pow(std::fabs(v), 563.0 / 256.0); }
double linearToA98(double v) { return sign(v) * std::pow(std::fabs(v), 256.0 / 563.0); }
double prophotoToLinear(double v) {
    double a = std::fabs(v);
    return a <= 16.0 / 512.0 ? v / 16.0 : sign(v) * std::pow(a, 1.8);
}
double linearToProphoto(double v) {
    double a = std::fabs(v);
    return a >= 1.0 / 512.0 ? sign(v) * std::pow(a, 1.0 / 1.8) : 16.0 * v;
}
constexpr double kRec2020Alpha = 1.09929682680944, kRec2020Beta = 0.018053968510807;
double rec2020ToLinear(double v) {
    double a = std::fabs(v);
    return a < kRec2020Beta * 4.5 ? v / 4.5 : sign(v) * std::pow((a + kRec2020Alpha - 1) / kRec2020Alpha, 1 / 0.45);
}
double linearToRec2020(double v) {
    double a = std::fabs(v);
    return a > kRec2020Beta ? sign(v) * (kRec2020Alpha * std::pow(a, 0.45) - (kRec2020Alpha - 1)) : 4.5 * v;
}

void linearToXyz(const double lin[3], double xyz[3]) { multiply(kSrgbToXyz, lin, xyz); }
void xyzToLinear(const double xyz[3], double lin[3]) { multiply(kXyzToSrgb, xyz, lin); }

// CIE Lab over the D50 white (CSS Color 4 §9)
void xyzD50ToLab(const double xyz[3], double lab[3]) {
    const double e = 216.0 / 24389.0, k = 24389.0 / 27.0;
    double f[3];
    for (int i = 0; i < 3; i++) {
        double v = xyz[i] / kD50White[i];
        f[i] = v > e ? std::cbrt(v) : (k * v + 16.0) / 116.0;
    }
    lab[0] = 116.0 * f[1] - 16.0;
    lab[1] = 500.0 * (f[0] - f[1]);
    lab[2] = 200.0 * (f[1] - f[2]);
}
void labToXyzD50(const double lab[3], double xyz[3]) {
    const double e = 216.0 / 24389.0, k = 24389.0 / 27.0;
    double f1 = (lab[0] + 16.0) / 116.0, f0 = lab[1] / 500.0 + f1, f2 = f1 - lab[2] / 200.0;
    double x = f0 * f0 * f0 > e ? f0 * f0 * f0 : (116.0 * f0 - 16.0) / k;
    double y = lab[0] > k * e ? f1 * f1 * f1 : lab[0] / k;
    double z = f2 * f2 * f2 > e ? f2 * f2 * f2 : (116.0 * f2 - 16.0) / k;
    xyz[0] = x * kD50White[0];
    xyz[1] = y * kD50White[1];
    xyz[2] = z * kD50White[2];
}

// OKLab straight from linear-light sRGB (CSS Color 4 §9.4)
void linearToOklab(const double lin[3], double lab[3]) {
    double l = std::cbrt(0.4122214708 * lin[0] + 0.5363325363 * lin[1] + 0.0514459929 * lin[2]);
    double m = std::cbrt(0.2119034982 * lin[0] + 0.6806995451 * lin[1] + 0.1073969566 * lin[2]);
    double s = std::cbrt(0.0883024619 * lin[0] + 0.2817188376 * lin[1] + 0.6299787005 * lin[2]);
    lab[0] = 0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s;
    lab[1] = 1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s;
    lab[2] = 0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s;
}
void oklabToLinear(const double lab[3], double lin[3]) {
    double l = lab[0] + 0.3963377774 * lab[1] + 0.2158037573 * lab[2];
    double m = lab[0] - 0.1055613458 * lab[1] - 0.0638541728 * lab[2];
    double s = lab[0] - 0.0894841775 * lab[1] - 1.2914855480 * lab[2];
    l = l * l * l;
    m = m * m * m;
    s = s * s * s;
    lin[0] = 4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s;
    lin[1] = -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s;
    lin[2] = -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s;
}

double normalHue(double h) {
    h = std::fmod(h, 360.0);
    return h < 0 ? h + 360.0 : h;
}

// HSL (hue in degrees, saturation and lightness 0..100) of gamma sRGB
void srgbToHsl(const double rgb[3], double hsl[3]) {
    double mx = std::max({rgb[0], rgb[1], rgb[2]}), mn = std::min({rgb[0], rgb[1], rgb[2]});
    double h = 0, s = 0, l = (mn + mx) / 2, d = mx - mn;
    if (d != 0) {
        s = (l == 0 || l == 1) ? 0 : (mx - l) / std::min(l, 1 - l);
        if (mx == rgb[0]) h = (rgb[1] - rgb[2]) / d + (rgb[1] < rgb[2] ? 6 : 0);
        else if (mx == rgb[1]) h = (rgb[2] - rgb[0]) / d + 2;
        else h = (rgb[0] - rgb[1]) / d + 4;
        h *= 60;
    }
    if (s < 0) {  // a colour outside the sRGB gamut
        h += 180;
        s = -s;
    }
    hsl[0] = normalHue(h);
    hsl[1] = s * 100;
    hsl[2] = l * 100;
}
void hslToSrgb(const double hsl[3], double rgb[3]) {
    double h = normalHue(hsl[0]), s = hsl[1] / 100, l = hsl[2] / 100;
    auto f = [&](double n) {
        double k = std::fmod(n + h / 30.0, 12.0);
        double a = s * std::min(l, 1 - l);
        return l - a * std::max(-1.0, std::min({k - 3.0, 9.0 - k, 1.0}));
    };
    rgb[0] = f(0);
    rgb[1] = f(8);
    rgb[2] = f(4);
}
void srgbToHwb(const double rgb[3], double hwb[3]) {
    double hsl[3];
    srgbToHsl(rgb, hsl);
    hwb[0] = hsl[0];
    hwb[1] = std::min({rgb[0], rgb[1], rgb[2]}) * 100;
    hwb[2] = (1 - std::max({rgb[0], rgb[1], rgb[2]})) * 100;
}
void hwbToSrgb(const double hwb[3], double rgb[3]) {
    double w = hwb[1] / 100, b = hwb[2] / 100;
    if (w + b >= 1) {
        rgb[0] = rgb[1] = rgb[2] = w / (w + b);
        return;
    }
    const double pure[3] = {hwb[0], 100, 50};
    hslToSrgb(pure, rgb);
    for (int i = 0; i < 3; i++) rgb[i] = rgb[i] * (1 - w - b) + w;
}

void toPolar(const double lab[3], double lch[3]) {
    lch[0] = lab[0];
    lch[1] = std::sqrt(lab[1] * lab[1] + lab[2] * lab[2]);
    lch[2] = normalHue(std::atan2(lab[2], lab[1]) * 180.0 / kPi);
}
void fromPolar(const double lch[3], double lab[3]) {
    lab[0] = lch[0];
    lab[1] = lch[1] * std::cos(lch[2] * kPi / 180.0);
    lab[2] = lch[1] * std::sin(lch[2] * kPi / 180.0);
}

/// The components of a colour in `space`, in the ranges its function uses:
/// RGB and XYZ 0..1, HSL/HWB degrees and 0..100, Lab/LCH L 0..100,
/// OKLab/OKLCH L 0..1
void toSpace(const Linear& color, Space space, double out[3]) {
    const double* lin = color.c;
    double xyz[3], tmp[3];
    switch (space) {
        case Space::Srgb:
            for (int i = 0; i < 3; i++) out[i] = linearToSrgb(lin[i]);
            return;
        case Space::SrgbLinear:
            std::copy(lin, lin + 3, out);
            return;
        case Space::DisplayP3:
            linearToXyz(lin, xyz);
            multiply(kXyzToP3, xyz, tmp);
            for (int i = 0; i < 3; i++) out[i] = linearToSrgb(tmp[i]);
            return;
        case Space::A98Rgb:
            linearToXyz(lin, xyz);
            multiply(kXyzToA98, xyz, tmp);
            for (int i = 0; i < 3; i++) out[i] = linearToA98(tmp[i]);
            return;
        case Space::ProphotoRgb:
            linearToXyz(lin, xyz);
            multiply(kD65ToD50, xyz, xyz);
            multiply(kXyzD50ToProphoto, xyz, tmp);
            for (int i = 0; i < 3; i++) out[i] = linearToProphoto(tmp[i]);
            return;
        case Space::Rec2020:
            linearToXyz(lin, xyz);
            multiply(kXyzToRec2020, xyz, tmp);
            for (int i = 0; i < 3; i++) out[i] = linearToRec2020(tmp[i]);
            return;
        case Space::XyzD65:
            linearToXyz(lin, out);
            return;
        case Space::XyzD50:
            linearToXyz(lin, xyz);
            multiply(kD65ToD50, xyz, out);
            return;
        case Space::Lab:
        case Space::Lch:
            linearToXyz(lin, xyz);
            multiply(kD65ToD50, xyz, xyz);
            xyzD50ToLab(xyz, tmp);
            if (space == Space::Lab) std::copy(tmp, tmp + 3, out);
            else toPolar(tmp, out);
            return;
        case Space::Oklab:
        case Space::Oklch:
            linearToOklab(lin, tmp);
            if (space == Space::Oklab) std::copy(tmp, tmp + 3, out);
            else toPolar(tmp, out);
            return;
        case Space::Hsl:
        case Space::Hwb:
            for (int i = 0; i < 3; i++) tmp[i] = linearToSrgb(lin[i]);
            if (space == Space::Hsl) srgbToHsl(tmp, out);
            else srgbToHwb(tmp, out);
            return;
    }
}

Linear fromSpace(Space space, const double in[3], double alpha) {
    Linear color;
    color.alpha = alpha;
    double* lin = color.c;
    double xyz[3], tmp[3];
    switch (space) {
        case Space::Srgb:
            for (int i = 0; i < 3; i++) lin[i] = srgbToLinear(in[i]);
            break;
        case Space::SrgbLinear:
            std::copy(in, in + 3, lin);
            break;
        case Space::DisplayP3:
            for (int i = 0; i < 3; i++) tmp[i] = srgbToLinear(in[i]);
            multiply(kP3ToXyz, tmp, xyz);
            xyzToLinear(xyz, lin);
            break;
        case Space::A98Rgb:
            for (int i = 0; i < 3; i++) tmp[i] = a98ToLinear(in[i]);
            multiply(kA98ToXyz, tmp, xyz);
            xyzToLinear(xyz, lin);
            break;
        case Space::ProphotoRgb:
            for (int i = 0; i < 3; i++) tmp[i] = prophotoToLinear(in[i]);
            multiply(kProphotoToXyzD50, tmp, xyz);
            multiply(kD50ToD65, xyz, xyz);
            xyzToLinear(xyz, lin);
            break;
        case Space::Rec2020:
            for (int i = 0; i < 3; i++) tmp[i] = rec2020ToLinear(in[i]);
            multiply(kRec2020ToXyz, tmp, xyz);
            xyzToLinear(xyz, lin);
            break;
        case Space::XyzD65:
            xyzToLinear(in, lin);
            break;
        case Space::XyzD50:
            multiply(kD50ToD65, in, xyz);
            xyzToLinear(xyz, lin);
            break;
        case Space::Lab:
        case Space::Lch:
            if (space == Space::Lch) fromPolar(in, tmp);
            else std::copy(in, in + 3, tmp);
            labToXyzD50(tmp, xyz);
            multiply(kD50ToD65, xyz, xyz);
            xyzToLinear(xyz, lin);
            break;
        case Space::Oklab:
        case Space::Oklch:
            if (space == Space::Oklch) fromPolar(in, tmp);
            else std::copy(in, in + 3, tmp);
            oklabToLinear(tmp, lin);
            break;
        case Space::Hsl:
        case Space::Hwb:
            if (space == Space::Hsl) hslToSrgb(in, tmp);
            else hwbToSrgb(in, tmp);
            for (int i = 0; i < 3; i++) lin[i] = srgbToLinear(tmp[i]);
            break;
    }
    return color;
}

/// The name of a colour space, as color() and "in <space>" write it
bool spaceNamed(const std::string& name, Space& out) {
    static const std::pair<const char*, Space> kSpaces[] = {
        {"srgb", Space::Srgb},           {"srgb-linear", Space::SrgbLinear}, {"display-p3", Space::DisplayP3},
        {"a98-rgb", Space::A98Rgb},      {"prophoto-rgb", Space::ProphotoRgb}, {"rec2020", Space::Rec2020},
        {"xyz", Space::XyzD65},          {"xyz-d65", Space::XyzD65},         {"xyz-d50", Space::XyzD50},
        {"lab", Space::Lab},             {"oklab", Space::Oklab},            {"hsl", Space::Hsl},
        {"hwb", Space::Hwb},             {"lch", Space::Lch},                {"oklch", Space::Oklch},
    };
    for (const auto& [text, space] : kSpaces) {
        if (name == text) {
            out = space;
            return true;
        }
    }
    return false;
}

/// The words of `text` outside brackets, split at white space (and at commas
/// when `commas`)
std::vector<std::string> topLevelWords(const std::string& text, bool commas) {
    std::vector<std::string> words;
    std::string current;
    int depth = 0;
    for (char c : text) {
        if (c == '(') depth++;
        else if (c == ')') depth--;
        const bool separator =
            depth == 0 && (std::isspace(static_cast<unsigned char>(c)) || (commas && c == ','));
        if (separator) {
            if (!current.empty()) words.push_back(current);
            current.clear();
        } else {
            current += c;
        }
    }
    if (!current.empty()) words.push_back(current);
    return words;
}

std::vector<std::string> topLevelArguments(const std::string& text) {
    std::vector<std::string> parts;
    std::string current;
    int depth = 0;
    for (char c : text) {
        if (c == '(') depth++;
        else if (c == ')') depth--;
        if (c == ',' && depth == 0) {
            parts.push_back(trim(current));
            current.clear();
        } else {
            current += c;
        }
    }
    parts.push_back(trim(current));
    return parts;
}

/// The channel keywords a relative colour's components may name, with the
/// origin colour's values
using Keywords = std::vector<std::pair<std::string, double>>;

/// A number written so that a math function reads it back (never in
/// exponent form with a sign of its own)
std::string numberText(double v) {
    if (!std::isfinite(v)) v = 0;
    char buffer[64];
    std::snprintf(buffer, sizeof buffer, "%.9f", std::fabs(v));
    return v < 0 ? std::string("(0 - ") + buffer + ")" : std::string(buffer);
}

/// `expression` with each channel keyword replaced by its value. Function
/// names (followed by a bracket) and units (after a digit) are left alone.
std::string substituteKeywords(const std::string& expression, const Keywords& keywords) {
    if (keywords.empty()) return expression;
    std::string out;
    size_t i = 0;
    while (i < expression.size()) {
        const unsigned char c = static_cast<unsigned char>(expression[i]);
        if (!std::isalpha(c)) {
            out += expression[i++];
            continue;
        }
        size_t j = i;
        while (j < expression.size() &&
               (std::isalnum(static_cast<unsigned char>(expression[j])) || expression[j] == '-' || expression[j] == '_')) {
            // "l-20" without spaces is not valid calc(), but "r - 20" is: stop
            // a keyword at a '-' that a digit or a space follows
            if (expression[j] == '-' && (j + 1 >= expression.size() || !std::isalpha(static_cast<unsigned char>(expression[j + 1])))) break;
            j++;
        }
        const std::string word = expression.substr(i, j - i);
        const bool unit = i > 0 && (std::isdigit(static_cast<unsigned char>(expression[i - 1])) || expression[i - 1] == '.');
        const bool function = j < expression.size() && expression[j] == '(';
        bool replaced = false;
        if (!unit && !function) {
            for (const auto& [name, value] : keywords) {
                if (word == name) {
                    out += numberText(value);
                    replaced = true;
                    break;
                }
            }
        }
        if (!replaced) out += word;
        i = j;
    }
    return out;
}

/// One component: `none` (0), a channel keyword, a number, a percentage
/// (of `percentScale`), or a math function of them
bool readComponent(const std::string& token, double percentScale, const Keywords& keywords, double& value) {
    if (token.empty()) return false;
    if (token == "none") {
        value = 0;
        return true;
    }
    for (const auto& [name, v] : keywords) {
        if (token == name) {
            value = v;
            return true;
        }
    }
    if (token.find('(') != std::string::npos) {
        if (!isCSSMathFunction(token)) return false;
        CSSMathValue math;
        if (!evaluateCSSMath(substituteKeywords(token, keywords), CSSLengthContext{}, math)) return false;
        if (math.isNumber) {
            value = math.number;
            return true;
        }
        if (math.length.unit == CSSLength::Unit::Percent && math.length.pxOffset == 0 && math.length.math == 0) {
            value = math.length.value / 100.0 * percentScale;
            return true;
        }
        return false;
    }
    const char* begin = token.c_str();
    char* end = nullptr;
    double number = std::strtod(begin, &end);
    if (end == begin || !std::isfinite(number)) return false;
    const std::string unit(end);
    if (unit == "%") number = number / 100.0 * percentScale;
    else if (!unit.empty()) return false;
    value = number;
    return true;
}

/// A hue in degrees: a number, an angle, a channel keyword or a math
/// function that comes to a number
bool readHue(const std::string& token, const Keywords& keywords, double& value) {
    if (token.empty()) return false;
    if (token == "none") {
        value = 0;
        return true;
    }
    if (token.find('(') != std::string::npos || !(std::isdigit(static_cast<unsigned char>(token[0])) ||
                                                 token[0] == '.' || token[0] == '-' || token[0] == '+')) {
        if (!readComponent(token, 360.0, keywords, value)) return false;
        value = normalHue(value);
        return true;
    }
    const char* begin = token.c_str();
    char* end = nullptr;
    double number = std::strtod(begin, &end);
    if (end == begin || !std::isfinite(number)) return false;
    const std::string unit(end);
    if (unit == "rad") number = number * 180.0 / kPi;
    else if (unit == "grad") number *= 0.9;
    else if (unit == "turn") number *= 360.0;
    else if (!unit.empty() && unit != "deg") return false;
    value = normalHue(number);
    return true;
}

bool parseAny(const std::string& text, Linear& out, int depth);

Linear fromCssColor(const CSSColor& c) {
    Linear color;
    color.c[0] = srgbToLinear(c.r / 255.0);
    color.c[1] = srgbToLinear(c.g / 255.0);
    color.c[2] = srgbToLinear(c.b / 255.0);
    color.alpha = c.a / 255.0;
    return color;
}

struct FunctionShape {
    const char* name;
    Space space;
    const char* keywords[3];  ///< the relative colour syntax's channel names
    double keywordScale[3];   ///< toSpace()'s component times this is the keyword's value
    double percentScale[3];   ///< what 100% of each component is
};

// rgb()'s channels are 0..255; hsl() and hwb() count saturation, lightness,
// whiteness and blackness 0..100; lab()/lch() lightness 0..100 with 100%
// of a and b at 125 and of chroma at 150; oklab()/oklch() lightness 0..1
// with 100% of a and b, and of chroma, at 0.4 (CSS Color 4 §5 to §9)
const FunctionShape kFunctions[] = {
    {"rgb", Space::Srgb, {"r", "g", "b"}, {255, 255, 255}, {255, 255, 255}},
    {"rgba", Space::Srgb, {"r", "g", "b"}, {255, 255, 255}, {255, 255, 255}},
    {"hsl", Space::Hsl, {"h", "s", "l"}, {1, 1, 1}, {360, 100, 100}},
    {"hsla", Space::Hsl, {"h", "s", "l"}, {1, 1, 1}, {360, 100, 100}},
    {"hwb", Space::Hwb, {"h", "w", "b"}, {1, 1, 1}, {360, 100, 100}},
    {"lab", Space::Lab, {"l", "a", "b"}, {1, 1, 1}, {100, 125, 125}},
    {"lch", Space::Lch, {"l", "c", "h"}, {1, 1, 1}, {100, 150, 360}},
    {"oklab", Space::Oklab, {"l", "a", "b"}, {1, 1, 1}, {1, 0.4, 0.4}},
    {"oklch", Space::Oklch, {"l", "c", "h"}, {1, 1, 1}, {1, 0.4, 360}},
};

const FunctionShape* functionNamed(const std::string& name) {
    for (const FunctionShape& shape : kFunctions) {
        if (name == shape.name) return &shape;
    }
    return nullptr;
}

/// rgb(), hsl(), hwb(), lab(), lch(), oklab(), oklch() and color(), with an
/// optional "from <color>" origin; `inner` is what the brackets hold
bool parseFunction(const std::string& name, const std::string& inner, Linear& out, int depth) {
    const FunctionShape* shape = functionNamed(name);
    const bool colorFunction = name == "color";
    if (!shape && !colorFunction) return false;

    // Components, then "/ alpha"
    std::string componentText = inner, alphaText;
    {
        int level = 0;
        for (size_t i = 0; i < inner.size(); i++) {
            if (inner[i] == '(') level++;
            else if (inner[i] == ')') level--;
            else if (inner[i] == '/' && level == 0) {
                componentText = inner.substr(0, i);
                alphaText = trim(inner.substr(i + 1));
                if (alphaText.empty()) return false;
                break;
            }
        }
    }
    std::vector<std::string> parts = topLevelWords(componentText, true);

    // The relative colour syntax (CSS Color 5 §4): the origin colour, in
    // this function's space, gives the channel keywords their values
    Keywords keywords;
    bool relative = false;
    Linear origin;
    if (parts.size() >= 2 && parts[0] == "from") {
        if (!parseAny(parts[1], origin, depth + 1)) return false;
        relative = true;
        parts.erase(parts.begin(), parts.begin() + 2);
    }

    Space space = shape ? shape->space : Space::Srgb;
    double scale[3] = {1, 1, 1}, percent[3] = {1, 1, 1};
    const char* names[3] = {"r", "g", "b"};
    if (shape) {
        for (int i = 0; i < 3; i++) {
            scale[i] = shape->keywordScale[i];
            percent[i] = shape->percentScale[i];
            names[i] = shape->keywords[i];
        }
    } else {
        if (parts.empty() || !spaceNamed(parts[0], space) || isPolar(space) || space == Space::Lab ||
            space == Space::Oklab) {
            return false;
        }
        parts.erase(parts.begin());
        if (space == Space::XyzD65 || space == Space::XyzD50) {
            names[0] = "x";
            names[1] = "y";
            names[2] = "z";
        }
    }
    // The legacy comma syntax carries alpha as a fourth component
    if (alphaText.empty() && parts.size() == 4 && shape && !relative &&
        componentText.find(',') != std::string::npos) {
        alphaText = parts[3];
        parts.pop_back();
    }
    if (parts.size() != 3) return false;

    if (relative) {
        double channels[3];
        toSpace(origin, space, channels);
        for (int i = 0; i < 3; i++) keywords.emplace_back(names[i], channels[i] * scale[i]);
        keywords.emplace_back("alpha", origin.alpha);
    }

    double components[3];
    const int hue = shape && isPolar(space) ? hueIndex(space) : -1;
    for (int i = 0; i < 3; i++) {
        double v = 0;
        if (i == hue ? !readHue(parts[i], keywords, v) : !readComponent(parts[i], percent[i], keywords, v))
            return false;
        components[i] = v / scale[i];
    }
    // Saturation and chroma are not negative, lightness stays in its range,
    // whiteness and blackness too (CSS Color 4 §4.2: clamped at parse time)
    switch (space) {
        case Space::Hsl:
            components[1] = std::max(components[1], 0.0);
            if (!relative) components[2] = std::clamp(components[2], 0.0, 100.0);
            break;
        case Space::Hwb:
            components[1] = std::max(components[1], 0.0);
            components[2] = std::max(components[2], 0.0);
            break;
        case Space::Lab:
            components[0] = std::clamp(components[0], 0.0, 100.0);
            break;
        case Space::Lch:
            components[0] = std::clamp(components[0], 0.0, 100.0);
            components[1] = std::max(components[1], 0.0);
            break;
        case Space::Oklab:
            components[0] = std::clamp(components[0], 0.0, 1.0);
            break;
        case Space::Oklch:
            components[0] = std::clamp(components[0], 0.0, 1.0);
            components[1] = std::max(components[1], 0.0);
            break;
        default:
            break;
    }

    double alpha = relative ? origin.alpha : 1.0;
    if (!alphaText.empty() && !readComponent(alphaText, 1.0, keywords, alpha)) return false;
    out = fromSpace(space, components, std::clamp(alpha, 0.0, 1.0));
    return true;
}

/// One color-mix() argument: "<color> [<percentage>]" in either order.
/// percent is -1 when it is not given.
bool mixArgument(const std::string& argument, Linear& color, double& percent, int depth) {
    percent = -1;
    std::vector<std::string> words = topLevelWords(argument, false);
    if (words.empty() || words.size() > 2) return false;
    auto readPercent = [&](const std::string& word) {
        double v = 0;
        if (word.find('(') != std::string::npos) {
            CSSMathValue math;
            if (!isCSSMathFunction(word) || !evaluateCSSMath(word, CSSLengthContext{}, math)) return false;
            if (math.isNumber || math.length.unit != CSSLength::Unit::Percent || math.length.pxOffset != 0 ||
                math.length.math != 0) {
                return false;
            }
            v = std::clamp(static_cast<double>(math.length.value), 0.0, 100.0);  // math is clamped, not refused
        } else {
            if (word.size() < 2 || word.back() != '%') return false;
            char* end = nullptr;
            v = std::strtod(word.c_str(), &end);
            if (end != word.c_str() + word.size() - 1 || !(v >= 0 && v <= 100)) return false;
        }
        percent = v;
        return true;
    };
    std::string colorText = words[0];
    if (words.size() == 2) {
        if (readPercent(words[1])) colorText = words[0];
        else if (readPercent(words[0])) colorText = words[1];
        else return false;
    }
    return parseAny(colorText, color, depth + 1);
}

/// color-mix( in <space> [<hue method> hue]?, <color> <p>?, <color> <p>? )
/// (CSS Color 5 §3)
bool parseMix(const std::string& inner, Linear& out, int depth) {
    std::vector<std::string> args = topLevelArguments(inner);
    if (args.size() != 3) return false;
    std::vector<std::string> method = topLevelWords(args[0], false);
    Space space;
    if (method.size() < 2 || method[0] != "in" || !spaceNamed(method[1], space)) return false;
    std::string hueMethod = "shorter";
    if (method.size() == 4 && method[3] == "hue" && isPolar(space) &&
        (method[2] == "shorter" || method[2] == "longer" || method[2] == "increasing" || method[2] == "decreasing")) {
        hueMethod = method[2];
    } else if (method.size() != 2) {
        return false;
    }

    Linear colors[2];
    double percent[2];
    if (!mixArgument(args[1], colors[0], percent[0], depth) || !mixArgument(args[2], colors[1], percent[1], depth))
        return false;
    // Normalising the percentages (§3.1): a missing one is the rest of
    // 100%, both missing are 50% each, and a sum under 100% gives the
    // result that much of its alpha
    if (percent[0] < 0 && percent[1] < 0) percent[0] = percent[1] = 50;
    else if (percent[0] < 0) percent[0] = 100 - percent[1];
    else if (percent[1] < 0) percent[1] = 100 - percent[0];
    const double sum = percent[0] + percent[1];
    if (!(sum > 0)) return false;
    const double alphaScale = std::min(sum, 100.0) / 100.0;
    const double t = percent[1] / sum;  // how far towards the second colour

    double a[3], b[3];
    toSpace(colors[0], space, a);
    toSpace(colors[1], space, b);
    if (isPolar(space)) {
        // A hue that means nothing (no chroma, or a transparent colour's)
        // is taken from the other colour (CSS Color 4 §12.2: missing
        // components)
        const int h = hueIndex(space);
        auto powerless = [&](const Linear& color, const double v[3]) {
            if (color.alpha == 0) return true;
            switch (space) {
                case Space::Hsl: return v[1] < 1e-3 || v[2] < 1e-3 || v[2] > 100 - 1e-3;
                case Space::Hwb: return v[1] + v[2] > 100 - 1e-3;
                case Space::Lch: return v[1] < 0.0015;
                default: return v[1] < 0.000004;
            }
        };
        const bool noA = powerless(colors[0], a), noB = powerless(colors[1], b);
        if (noA && !noB) a[h] = b[h];
        else if (noB && !noA) b[h] = a[h];
        else if (noA && noB) a[h] = b[h] = 0;
        // Hue interpolation (CSS Color 4 §12.4)
        const double d = b[h] - a[h];
        if (hueMethod == "shorter") {
            if (d > 180) a[h] += 360;
            else if (d < -180) b[h] += 360;
        } else if (hueMethod == "longer") {
            if (d > 0 && d < 180) a[h] += 360;
            else if (d > -180 && d <= 0) b[h] += 360;
        } else if (hueMethod == "increasing") {
            if (d < 0) b[h] += 360;
        } else if (d > 0) {
            a[h] += 360;
        }
    }
    // Interpolation with premultiplied alpha (CSS Color 4 §12.3); a hue is
    // an angle and is not premultiplied
    const double alpha = colors[0].alpha * (1 - t) + colors[1].alpha * t;
    const int h = isPolar(space) ? hueIndex(space) : -1;
    double mixed[3];
    for (int i = 0; i < 3; i++) {
        if (i == h) {
            mixed[i] = normalHue(a[i] * (1 - t) + b[i] * t);
        } else if (alpha > 0) {
            mixed[i] = (a[i] * colors[0].alpha * (1 - t) + b[i] * colors[1].alpha * t) / alpha;
        } else {
            mixed[i] = a[i] * (1 - t) + b[i] * t;
        }
    }
    out = fromSpace(space, mixed, alpha * alphaScale);
    return true;
}

/// Any colour, in floating point where it is one of the functions here
bool parseAny(const std::string& rawText, Linear& out, int depth) {
    if (depth > kMaxNesting) return false;
    const std::string text = trim(rawText);
    if (text.empty()) return false;
    const size_t open = text.find('(');
    if (open != std::string::npos && text.back() == ')') {
        const std::string name = text.substr(0, open);
        const std::string inner = text.substr(open + 1, text.size() - open - 2);
        if (name == "color-mix") return parseMix(inner, out, depth);
        if (functionNamed(name) || name == "color") {
            if (parseFunction(name, inner, out, depth)) return true;
            // What only the 8-bit parser accepts (the legacy syntax's corners).
            // It sends the forms with a colour or math inside back here, one
            // more time at every level: those have their answer already.
            if (inner.find('(') != std::string::npos || trim(inner).rfind("from", 0) == 0) return false;
        }
    }
    CSSColor color;
    if (!CSSColor::tryParse(text, color)) return false;
    out = fromCssColor(color);
    return true;
}

/// True when a top-level argument of the function is itself a function: a
/// math function among the channels, or a nested colour
bool hasNestedFunction(const std::string& inner) { return inner.find('(') != std::string::npos; }

}  // namespace

ColorLevel5 parseColorLevel5(const std::string& text, CSSColor& out) {
    const size_t open = text.find('(');
    if (open == std::string::npos || text.back() != ')') return ColorLevel5::NotThisForm;
    const std::string name = text.substr(0, open);
    const std::string inner = text.substr(open + 1, text.size() - open - 2);
    bool mine = name == "color-mix";
    if (!mine && (functionNamed(name) || name == "color")) {
        const std::string head = trim(inner);
        mine = head.rfind("from", 0) == 0 && head.size() > 4 && std::isspace(static_cast<unsigned char>(head[4]));
        if (!mine) mine = hasNestedFunction(inner);
        if (!mine && name == "color") {
            mine = head.rfind("a98-rgb", 0) == 0 || head.rfind("prophoto-rgb", 0) == 0 || head.rfind("rec2020", 0) == 0;
        }
    }
    if (!mine) return ColorLevel5::NotThisForm;

    Linear color;
    const bool ok = name == "color-mix" ? parseMix(inner, color, 0) : parseFunction(name, inner, color, 0);
    if (!ok) return ColorLevel5::Invalid;
    auto channel = [](double linear) {
        const double v = std::clamp(linearToSrgb(linear), 0.0, 1.0);
        // The way through linear light and back leaves an exact half
        // (red and blue, 50% each: 127.5) a hair below it
        return static_cast<uint8_t>(std::min(255L, std::lround(v * 255.0 + 1e-6)));
    };
    if (!std::isfinite(color.c[0]) || !std::isfinite(color.c[1]) || !std::isfinite(color.c[2]) ||
        !std::isfinite(color.alpha)) {
        return ColorLevel5::Invalid;
    }
    out.r = channel(color.c[0]);
    out.g = channel(color.c[1]);
    out.b = channel(color.c[2]);
    out.a = static_cast<uint8_t>(std::lround(std::clamp(color.alpha, 0.0, 1.0) * 255.0));
    return ColorLevel5::Ok;
}

}  // namespace Zepra::WebCore
