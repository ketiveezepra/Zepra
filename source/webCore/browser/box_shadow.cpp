// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file box_shadow.cpp
 * @brief box-shadow parsing and CPU drawing (see box_shadow.h)
 */

#include "box_shadow.h"

#include "../css/css_computed_style.hpp"
#include "border_raster.h"
#include "gradient_raster.h"
#include "layout_engine.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace ZepraBrowser {

namespace {

constexpr double kMaxPixels = 2.0e6;

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n\f"), b = s.find_last_not_of(" \t\r\n\f");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

// Splits at `sep` outside parentheses (' ': any run of whitespace)
std::vector<std::string> splitTop(const std::string& s, char sep) {
    std::vector<std::string> out;
    int depth = 0;
    std::string cur;
    for (char c : s) {
        if (c == '(') depth++;
        else if (c == ')') depth--;
        bool split = depth == 0 && (sep == ' ' ? std::isspace((unsigned char)c) != 0 : c == sep);
        if (split) {
            if (!trim(cur).empty() || sep != ' ') out.push_back(trim(cur));
            cur.clear();
        } else {
            cur += c;
        }
    }
    if (!trim(cur).empty() || sep != ' ') out.push_back(trim(cur));
    return out;
}

// A shadow length in px: any CSS length unit, or a math function of lengths
// (Tailwind's ring is "0 0 0 calc(2px + var(--tw-ring-offset-width))").
// Percentages are not lengths here.
bool parsePx(const std::string& t, float& px, const Zepra::WebCore::CSSLengthContext& ctx) {
    using Zepra::WebCore::CSSLength;
    if (t.empty()) return false;
    CSSLength length;
    if (Zepra::WebCore::isCSSMathFunction(t)) {
        Zepra::WebCore::CSSMathValue math;
        if (!Zepra::WebCore::evaluateCSSMath(t, ctx, math)) return false;
        // calc(0) is a number; only zero is a length without a unit
        if (math.isNumber) {
            if (math.number != 0) return false;
            px = 0;
            return true;
        }
        length = math.length;
    } else {
        const unsigned char first = (unsigned char)t[0];
        if (!std::isdigit(first) && first != '.' && first != '-' && first != '+') return false;
        char* end = nullptr;
        float v = std::strtof(t.c_str(), &end);
        if (end == t.c_str()) return false;
        if (*end == '\0') {
            if (v != 0) return false;
            px = 0;
            return true;
        }
        length = CSSLength::parse(t, ctx);
    }
    if (length.isAuto() || length.unit == CSSLength::Unit::Percent || length.unit == CSSLength::Unit::Fr ||
        length.math != 0)
        return false;
    float v = length.toPx(ctx.fontSize, ctx.rootFontSize, ctx.viewportWidth, ctx.viewportHeight, 0);
    if (!std::isfinite(v)) return false;
    px = v;
    return true;
}

// Coverage of the pixel centred at (x, y) by a rounded rectangle (1px soft edge)
float coverage(float x, float y, float rx, float ry, float rw, float rh, float r) {
    if (rw <= 0 || rh <= 0) return 0;
    float dx = std::max(rx - x, x - (rx + rw)), dy = std::max(ry - y, y - (ry + rh));
    r = std::max(0.0f, std::min({r, rw / 2, rh / 2}));
    if (r <= 0) {
        float cx = std::clamp(0.5f - dx, 0.0f, 1.0f), cy = std::clamp(0.5f - dy, 0.0f, 1.0f);
        return cx * cy;
    }
    float cx = std::clamp(x, rx + r, rx + rw - r), cy = std::clamp(y, ry + r, ry + rh - r);
    float d = std::hypot(x - cx, y - cy);
    return std::clamp(r - d + 0.5f, 0.0f, 1.0f);
}

// The same for corners of their own, elliptical ones too; `grow`: how far
// the rectangle's edges are outside the ones the radii are of
float cornersCoverage(float x, float y, float rx, float ry, float rw, float rh, const float radiusX[4],
                      const float radiusY[4], const float grow[4], float scale) {
    if (rw <= 0 || rh <= 0) return 0;
    float across[4], down[4];
    for (int i = 0; i < 4; i++) {
        const bool square = radiusX[i] <= 0 || radiusY[i] <= 0;
        across[i] = square ? 0 : std::max(0.0f, radiusX[i] + grow[i == 0 || i == 3 ? 3 : 1]) * scale;
        down[i] = square ? 0 : std::max(0.0f, radiusY[i] + grow[i < 2 ? 0 : 2]) * scale;
    }
    fitCornerRadii(rw, rh, across, down);
    return roundedRectCoverage(x - rx, y - ry, rw, rh, across, down);
}

// One box-blur pass of width 2*radius+1 along rows (or columns), the edges
// clamped
void boxBlur(std::vector<float>& v, int w, int h, int radius, bool horizontal) {
    if (radius <= 0) return;
    int n = horizontal ? w : h, lines = horizontal ? h : w;
    std::vector<float> line((size_t)n), out((size_t)n);
    float scale = 1.0f / (float)(2 * radius + 1);
    for (int l = 0; l < lines; l++) {
        for (int i = 0; i < n; i++) line[i] = horizontal ? v[(size_t)l * w + i] : v[(size_t)i * w + l];
        float sum = 0;
        for (int k = -radius; k <= radius; k++) sum += line[std::clamp(k, 0, n - 1)];
        for (int i = 0; i < n; i++) {
            out[i] = sum * scale;
            sum += line[std::min(i + radius + 1, n - 1)] - line[std::max(i - radius, 0)];
        }
        for (int i = 0; i < n; i++) {
            if (horizontal) v[(size_t)l * w + i] = out[i];
            else v[(size_t)i * w + l] = out[i];
        }
    }
}

// A Gaussian blur of deviation sigma, as three box blurs each way
void gaussian(std::vector<float>& v, int w, int h, float sigma) {
    if (sigma < 0.3f) return;
    int radius = (int)std::lround((std::sqrt(4.0f * sigma * sigma + 1.0f) - 1.0f) / 2.0f);
    radius = std::max(1, radius);
    for (int pass = 0; pass < 3; pass++) {
        boxBlur(v, w, h, radius, true);
        boxBlur(v, w, h, radius, false);
    }
}

} // namespace

void blurCoverage(std::vector<float>& coverage, int width, int height, float sigma) {
    gaussian(coverage, width, height, sigma);
}

std::vector<BoxShadow> parseBoxShadow(const std::string& value, uint32_t currentColor, float fontSize) {
    std::vector<BoxShadow> out;
    Zepra::WebCore::CSSLengthContext ctx;
    ctx.fontSize = fontSize > 0 ? fontSize : 16.0f;
    ctx.viewportWidth = std::max(1.0f, layoutViewportWidth());
    ctx.viewportHeight = std::max(1.0f, layoutViewportHeight());
    std::string v = trim(value);
    if (v.empty() || v == "none") return out;
    for (const std::string& layer : splitTop(v, ',')) {
        BoxShadow s;
        s.r = (currentColor >> 16) & 0xFF;
        s.g = (currentColor >> 8) & 0xFF;
        s.b = currentColor & 0xFF;
        std::vector<float> lengths;
        bool ok = true;
        for (const std::string& token : splitTop(layer, ' ')) {
            std::string t = token;
            for (char& c : t) c = (char)std::tolower((unsigned char)c);
            float px;
            if (t == "inset") s.inset = true;
            else if (parsePx(t, px, ctx)) lengths.push_back(px);
            else if (t == "currentcolor") continue;
            else {
                Zepra::WebCore::CSSColor c = Zepra::WebCore::CSSColor::parse(t);
                s.r = c.r; s.g = c.g; s.b = c.b; s.a = c.a;
            }
        }
        if (lengths.size() < 2 || lengths.size() > 4) ok = false;
        if (!ok) return {};  // an invalid value is ignored as a whole
        s.offsetX = lengths[0];
        s.offsetY = lengths[1];
        s.blur = lengths.size() > 2 ? std::max(0.0f, lengths[2]) : 0;
        s.spread = lengths.size() > 3 ? lengths[3] : 0;
        out.push_back(s);
    }
    return out;
}

std::string boxShadowText(const std::vector<BoxShadow>& shadows) {
    if (shadows.empty()) return "none";
    std::string out;
    for (const BoxShadow& s : shadows) {
        char text[160];
        if (s.a == 255) {
            std::snprintf(text, sizeof text, "rgb(%d, %d, %d)", s.r, s.g, s.b);
        } else {
            // The fewest digits that name the stored alpha
            char alpha[16];
            for (int digits = 1; digits <= 3; digits++) {
                std::snprintf(alpha, sizeof alpha, "%.*g", digits, s.a / 255.0);
                if (std::fabs(std::atof(alpha) * 255.0 - s.a) < 1.0) break;
            }
            std::snprintf(text, sizeof text, "rgba(%d, %d, %d, %s)", s.r, s.g, s.b, alpha);
        }
        if (!out.empty()) out += ", ";
        out += text;
        std::snprintf(text, sizeof text, " %gpx %gpx %gpx %gpx", s.offsetX, s.offsetY, s.blur, s.spread);
        out += text;
        if (s.inset) out += " inset";
    }
    return out;
}

bool mixBoxShadows(std::vector<BoxShadow> from, std::vector<BoxShadow> to, double t, std::vector<BoxShadow>& out) {
    auto pad = [](std::vector<BoxShadow>& list, const std::vector<BoxShadow>& other) {
        for (size_t i = list.size(); i < other.size(); i++) {
            BoxShadow none;
            none.inset = other[i].inset;
            none.a = 0;
            list.push_back(none);
        }
    };
    pad(from, to);
    pad(to, from);
    out.clear();
    for (size_t i = 0; i < from.size(); i++) {
        const BoxShadow &a = from[i], &b = to[i];
        if (a.inset != b.inset) return false;
        auto mix = [t](double x, double y) { return x + (y - x) * t; };
        BoxShadow s;
        s.inset = a.inset;
        s.offsetX = (float)mix(a.offsetX, b.offsetX);
        s.offsetY = (float)mix(a.offsetY, b.offsetY);
        s.blur = (float)std::max(0.0, mix(a.blur, b.blur));
        s.spread = (float)mix(a.spread, b.spread);
        // Premultiplied, like any colour
        const double alpha = std::clamp(mix(a.a, b.a), 0.0, 255.0);
        auto channel = [&](uint8_t x, uint8_t y) {
            if (alpha <= 0) return (uint8_t)0;
            return (uint8_t)std::lround(std::clamp(mix(x * (double)a.a, y * (double)b.a) / alpha, 0.0, 255.0));
        };
        s.r = channel(a.r, b.r);
        s.g = channel(a.g, b.g);
        s.b = channel(a.b, b.b);
        s.a = (uint8_t)std::lround(alpha);
        out.push_back(s);
    }
    return true;
}

ShadowRect shadowRect(const ShadowBox& box, const BoxShadow& s) {
    if (s.inset) return {0, 0, box.width, box.height};
    float extent = std::ceil(s.blur * 1.5f) + 1;
    return {s.offsetX - s.spread - extent, s.offsetY - s.spread - extent,
            box.width + 2 * (s.spread + extent), box.height + 2 * (s.spread + extent)};
}

void shadowPixelSize(const ShadowRect& rect, int& pixelWidth, int& pixelHeight) {
    double w = std::max(1.0f, std::ceil(rect.width)), h = std::max(1.0f, std::ceil(rect.height));
    double scale = w * h > kMaxPixels ? std::sqrt(kMaxPixels / (w * h)) : 1.0;
    pixelWidth = std::max(1, (int)std::lround(w * scale));
    pixelHeight = std::max(1, (int)std::lround(h * scale));
}

std::string shadowKey(const ShadowBox& box, const BoxShadow& s, int pixelWidth, int pixelHeight) {
    char key[256];
    std::snprintf(key, sizeof key, "shadow|%dx%d|%.2f,%.2f|%.2f,%.2f,%.2f,%.2f|%.2f|%d|%.2f,%.2f,%.2f,%.2f|%02x%02x%02x%02x",
                  pixelWidth, pixelHeight, box.width, box.height, box.borderTop, box.borderRight, box.borderBottom,
                  box.borderLeft, box.radius, s.inset ? 1 : 0, s.offsetX, s.offsetY, s.blur, s.spread, s.r, s.g,
                  s.b, s.a);
    if (box.radiusX[0] < 0) return key;
    char corners[160];
    std::snprintf(corners, sizeof corners, "|%.2f,%.2f,%.2f,%.2f/%.2f,%.2f,%.2f,%.2f", box.radiusX[0], box.radiusX[1],
                  box.radiusX[2], box.radiusX[3], box.radiusY[0], box.radiusY[1], box.radiusY[2], box.radiusY[3]);
    return std::string(key) + corners;
}

bool rasterizeShadow(const ShadowBox& box, const BoxShadow& s, int pixelWidth, int pixelHeight,
                     std::vector<uint8_t>& rgba) {
    if (s.a == 0 || box.width <= 0 || box.height <= 0 || pixelWidth <= 0 || pixelHeight <= 0) return false;
    ShadowRect rect = shadowRect(box, s);
    float scale = (float)pixelWidth / rect.width;
    float sigma = s.blur / 2 * scale;
    // Blurring reads beyond the bitmap: work on it with a margin
    int margin = s.inset ? (int)std::ceil(s.blur * 1.5f * scale) + 2 : 0;
    int w = pixelWidth + 2 * margin, h = pixelHeight + 2 * margin;
    std::vector<float> mask((size_t)w * h);
    float maxBorder = std::max({box.borderTop, box.borderRight, box.borderBottom, box.borderLeft});

    // The shape whose blurred mask is the shadow, in rect coordinates
    float sx, sy, sw, sh, sr;
    if (s.inset) {
        float pw = box.width - box.borderLeft - box.borderRight, ph = box.height - box.borderTop - box.borderBottom;
        sx = box.borderLeft + s.offsetX + s.spread;
        sy = box.borderTop + s.offsetY + s.spread;
        sw = pw - 2 * s.spread;
        sh = ph - 2 * s.spread;
        sr = std::max(0.0f, box.radius - maxBorder - s.spread);
    } else {
        sx = s.offsetX - s.spread - rect.x;
        sy = s.offsetY - s.spread - rect.y;
        sw = box.width + 2 * s.spread;
        sh = box.height + 2 * s.spread;
        sr = box.radius > 0 ? std::max(0.0f, box.radius + s.spread) : 0;
    }
    const bool corners = box.radiusX[0] >= 0;
    // The edges' distance outside the border box's: of the shadow's shape,
    // of the padding box, and of the border box itself
    const float shapeGrow[4] = {s.inset ? -box.borderTop - s.spread : s.spread, s.inset ? -box.borderRight - s.spread : s.spread,
                                s.inset ? -box.borderBottom - s.spread : s.spread, s.inset ? -box.borderLeft - s.spread : s.spread};
    const float paddingGrow[4] = {-box.borderTop, -box.borderRight, -box.borderBottom, -box.borderLeft};
    const float noGrow[4] = {0, 0, 0, 0};
    for (int j = 0; j < h; j++) {
        for (int i = 0; i < w; i++) {
            float x = (i - margin + 0.5f) / scale, y = (j - margin + 0.5f) / scale;
            float c = corners ? cornersCoverage(x * scale, y * scale, sx * scale, sy * scale, sw * scale, sh * scale,
                                                box.radiusX, box.radiusY, shapeGrow, scale)
                              : coverage(x * scale, y * scale, sx * scale, sy * scale, sw * scale, sh * scale, sr * scale);
            mask[(size_t)j * w + i] = s.inset ? 1 - c : c;
        }
    }
    gaussian(mask, w, h, sigma);

    rgba.assign((size_t)pixelWidth * pixelHeight * 4, 0);
    bool any = false;
    for (int j = 0; j < pixelHeight; j++) {
        for (int i = 0; i < pixelWidth; i++) {
            float x = rect.x + (i + 0.5f) / scale, y = rect.y + (j + 0.5f) / scale;
            float a = mask[(size_t)(j + margin) * w + (i + margin)];
            if (corners) {
                const float inner = s.inset
                    ? cornersCoverage(x * scale, y * scale, box.borderLeft * scale, box.borderTop * scale,
                                      (box.width - box.borderLeft - box.borderRight) * scale,
                                      (box.height - box.borderTop - box.borderBottom) * scale, box.radiusX, box.radiusY,
                                      paddingGrow, scale)
                    : cornersCoverage(x * scale, y * scale, 0, 0, box.width * scale, box.height * scale, box.radiusX,
                                      box.radiusY, noGrow, scale);
                a *= s.inset ? inner : 1 - inner;
            } else if (s.inset) {
                // Only inside the padding box
                a *= coverage(x * scale, y * scale, box.borderLeft * scale, box.borderTop * scale,
                              (box.width - box.borderLeft - box.borderRight) * scale,
                              (box.height - box.borderTop - box.borderBottom) * scale,
                              std::max(0.0f, box.radius - maxBorder) * scale);
            } else {
                // Never under the box itself
                a *= 1 - coverage(x * scale, y * scale, 0, 0, box.width * scale, box.height * scale, box.radius * scale);
            }
            a *= s.a / 255.0f;
            if (a <= 0) continue;
            uint8_t* p = &rgba[((size_t)j * pixelWidth + i) * 4];
            p[0] = s.r;
            p[1] = s.g;
            p[2] = s.b;
            p[3] = (uint8_t)std::lround(std::clamp(a, 0.0f, 1.0f) * 255);
            any = true;
        }
    }
    return any;
}

} // namespace ZepraBrowser
