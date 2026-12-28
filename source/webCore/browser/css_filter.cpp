// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file css_filter.cpp
 * @brief filter function lists: parsing and CPU application (css_filter.h)
 */

#include "css_filter.h"

#include "blend_modes.h"

#include "../css/css_computed_style.hpp"
#include "layout_engine.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>

namespace ZepraBrowser {

namespace {

using Zepra::WebCore::CSSColor;
using Zepra::WebCore::CSSLength;
using Zepra::WebCore::CSSLengthContext;
using Zepra::WebCore::CSSMathValue;

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n\f"), b = s.find_last_not_of(" \t\r\n\f");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

std::string lower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

// Splits at white space outside parentheses
std::vector<std::string> splitWords(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    int depth = 0;
    for (char c : s) {
        if (c == '(') depth++;
        else if (c == ')') depth = std::max(0, depth - 1);
        if (depth == 0 && std::isspace((unsigned char)c)) {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

// <number> | <percentage>, or a math function of either, as a number
bool parseAmount(const std::string& text, const CSSLengthContext& ctx, float& out) {
    if (Zepra::WebCore::isCSSMathFunction(text)) {
        CSSMathValue math;
        if (!Zepra::WebCore::evaluateCSSMath(text, ctx, math)) return false;
        if (math.isNumber) {
            out = math.number;
        } else if (math.length.unit == CSSLength::Unit::Percent && math.length.pxOffset == 0 &&
                   math.length.math == 0) {
            out = math.length.value / 100.0f;
        } else {
            return false;
        }
        return std::isfinite(out);
    }
    const char* begin = text.c_str();
    char* end = nullptr;
    float v = std::strtof(begin, &end);
    if (end == begin || !std::isfinite(v)) return false;
    if (*end == '%' && end[1] == '\0') v /= 100.0f;
    else if (*end != '\0') return false;
    out = v;
    return true;
}

// A length in px (no percentages)
bool parseLength(const std::string& text, const CSSLengthContext& ctx, float& out) {
    if (text.empty()) return false;
    CSSLength length;
    if (Zepra::WebCore::isCSSMathFunction(text)) {
        CSSMathValue math;
        if (!Zepra::WebCore::evaluateCSSMath(text, ctx, math)) return false;
        if (math.isNumber) {
            if (math.number != 0) return false;
            out = 0;
            return true;
        }
        length = math.length;
    } else {
        const unsigned char first = (unsigned char)text[0];
        if (!std::isdigit(first) && first != '.' && first != '-' && first != '+') return false;
        char* end = nullptr;
        float v = std::strtof(text.c_str(), &end);
        if (end == text.c_str()) return false;
        if (*end == '\0') {
            if (v != 0) return false;  // only zero is a length without a unit
            out = 0;
            return true;
        }
        length = CSSLength::parse(text, ctx);
    }
    if (length.isAuto() || length.unit == CSSLength::Unit::Percent || length.unit == CSSLength::Unit::Fr ||
        length.math != 0)
        return false;
    float v = length.toPx(ctx.fontSize, ctx.rootFontSize, ctx.viewportWidth, ctx.viewportHeight, 0);
    if (!std::isfinite(v)) return false;
    out = v;
    return true;
}

// An angle in degrees (a bare 0 is one too)
bool parseAngle(const std::string& text, float& degrees) {
    const char* begin = text.c_str();
    char* end = nullptr;
    float v = std::strtof(begin, &end);
    if (end == begin || !std::isfinite(v)) return false;
    std::string unit(end);
    if (unit == "deg") degrees = v;
    else if (unit == "grad") degrees = v * 0.9f;
    else if (unit == "rad") degrees = v * 180.0f / 3.14159265358979f;
    else if (unit == "turn") degrees = v * 360.0f;
    else if (unit.empty() && v == 0) degrees = 0;
    else return false;
    return true;
}

// One box-blur pass of width 2 * radius + 1 over one channel of an
// interleaved RGBA buffer, along rows or columns, the edges extended
void boxBlurChannel(std::vector<float>& px, int w, int h, int channel, int radius, bool horizontal,
                    std::vector<float>& line, std::vector<float>& out) {
    const int n = horizontal ? w : h, lines = horizontal ? h : w;
    const float scale = 1.0f / (float)(2 * radius + 1);
    for (int l = 0; l < lines; l++) {
        for (int i = 0; i < n; i++) {
            size_t at = horizontal ? ((size_t)l * w + i) : ((size_t)i * w + l);
            line[i] = px[at * 4 + channel];
        }
        float sum = 0;
        for (int k = -radius; k <= radius; k++) sum += line[std::clamp(k, 0, n - 1)];
        for (int i = 0; i < n; i++) {
            out[i] = sum * scale;
            sum += line[std::min(i + radius + 1, n - 1)] - line[std::max(i - radius, 0)];
        }
        for (int i = 0; i < n; i++) {
            size_t at = horizontal ? ((size_t)l * w + i) : ((size_t)i * w + l);
            px[at * 4 + channel] = out[i];
        }
    }
}

// The radius of the box blurs that make a Gaussian of `sigma` on a w x h
// layer. One wider than the layer leaves nothing to tell apart.
int boxRadius(float sigma, int w, int h) {
    const float most = (float)std::max(w, h);
    return (int)std::lround((std::sqrt(4.0f * std::min(sigma, most) * std::min(sigma, most) + 1.0f) - 1.0f) / 2.0f);
}

// A Gaussian as three box blurs each way (their variances add up to sigma^2)
void gaussianRgba(std::vector<float>& px, int w, int h, float sigma) {
    int radius = boxRadius(sigma, w, h);
    if (radius < 1) return;
    std::vector<float> line((size_t)std::max(w, h)), out(line.size());
    for (int channel = 0; channel < 4; channel++) {
        for (int pass = 0; pass < 3; pass++) {
            boxBlurChannel(px, w, h, channel, radius, true, line, out);
            boxBlurChannel(px, w, h, channel, radius, false, line, out);
        }
    }
}

// Applies a 3x3 colour matrix (row-major) to the unpremultiplied colours
void colorMatrix(std::vector<float>& px, const float m[9], const float add[3]) {
    for (size_t i = 0; i + 3 < px.size(); i += 4) {
        const float a = px[i + 3];
        if (a <= 0.0005f) continue;
        const float r = px[i] / a, g = px[i + 1] / a, b = px[i + 2] / a;
        const float nr = m[0] * r + m[1] * g + m[2] * b + add[0];
        const float ng = m[3] * r + m[4] * g + m[5] * b + add[1];
        const float nb = m[6] * r + m[7] * g + m[8] * b + add[2];
        px[i] = std::clamp(nr, 0.0f, 1.0f) * a;
        px[i + 1] = std::clamp(ng, 0.0f, 1.0f) * a;
        px[i + 2] = std::clamp(nb, 0.0f, 1.0f) * a;
    }
}

void dropShadow(std::vector<float>& px, int w, int h, const FilterOp& op, float scale) {
    // The layer's alpha, moved by the offset and blurred, in the shadow's colour
    auto moved = [scale](float v) { return (int)std::lround(std::clamp(v * scale, -1e6f, 1e6f)); };
    const int dx = moved(op.offsetX), dy = moved(op.offsetY);
    std::vector<float> shadow((size_t)w * h * 4, 0.0f);
    for (int y = 0; y < h; y++) {
        const int sy = y - dy;
        if (sy < 0 || sy >= h) continue;
        for (int x = 0; x < w; x++) {
            const int sx = x - dx;
            if (sx < 0 || sx >= w) continue;
            shadow[((size_t)y * w + x) * 4 + 3] = px[((size_t)sy * w + sx) * 4 + 3];
        }
    }
    const float sigma = op.amount * scale;
    if (sigma >= 0.3f) {
        int radius = boxRadius(sigma, w, h);
        if (radius >= 1) {
            std::vector<float> line((size_t)std::max(w, h)), out(line.size());
            for (int pass = 0; pass < 3; pass++) {
                boxBlurChannel(shadow, w, h, 3, radius, true, line, out);
                boxBlurChannel(shadow, w, h, 3, radius, false, line, out);
            }
        }
    }
    const float cr = op.r / 255.0f, cg = op.g / 255.0f, cb = op.b / 255.0f, ca = op.a / 255.0f;
    for (size_t i = 0; i + 3 < px.size(); i += 4) {
        const float sa = shadow[i + 3] * ca, keep = 1.0f - px[i + 3];
        // The layer over its shadow
        px[i] += cr * sa * keep;
        px[i + 1] += cg * sa * keep;
        px[i + 2] += cb * sa * keep;
        px[i + 3] += sa * keep;
    }
}

} // namespace

bool parseFilterList(const std::string& value, float fontSize, uint32_t currentColor, std::vector<FilterOp>& out) {
    out.clear();
    const std::string text = trim(value);
    if (text.empty() || lower(text) == "none") return true;
    CSSLengthContext ctx;
    ctx.fontSize = fontSize > 0 ? fontSize : 16.0f;
    ctx.viewportWidth = std::max(1.0f, layoutViewportWidth());
    ctx.viewportHeight = std::max(1.0f, layoutViewportHeight());

    std::vector<FilterOp> ops;
    for (const std::string& item : splitWords(text)) {
        const size_t open = item.find('(');
        if (open == std::string::npos || item.back() != ')') return false;
        const std::string name = lower(item.substr(0, open));
        const std::string args = trim(item.substr(open + 1, item.size() - open - 2));
        FilterOp op;
        if (name == "blur") {
            op.kind = FilterOp::Kind::Blur;
            if (!args.empty() && (!parseLength(lower(args), ctx, op.amount) || op.amount < 0)) return false;
        } else if (name == "hue-rotate") {
            op.kind = FilterOp::Kind::HueRotate;
            if (!args.empty() && !parseAngle(lower(args), op.amount)) return false;
        } else if (name == "drop-shadow") {
            op.kind = FilterOp::Kind::DropShadow;
            op.r = (currentColor >> 16) & 0xFF;
            op.g = (currentColor >> 8) & 0xFF;
            op.b = currentColor & 0xFF;
            std::vector<float> lengths;
            bool colour = false;
            for (const std::string& word : splitWords(args)) {
                const std::string w = lower(word);
                float px;
                if (parseLength(w, ctx, px)) {
                    lengths.push_back(px);
                } else if (w == "currentcolor" && !colour) {
                    colour = true;
                } else {
                    CSSColor c;
                    if (colour || !CSSColor::tryParse(word, c)) return false;
                    colour = true;
                    op.r = c.r; op.g = c.g; op.b = c.b; op.a = c.a;
                }
            }
            if (lengths.size() < 2 || lengths.size() > 3) return false;
            op.offsetX = lengths[0];
            op.offsetY = lengths[1];
            if (lengths.size() == 3) {
                if (lengths[2] < 0) return false;
                op.amount = lengths[2];  // the deviation itself, not a blur radius
            }
        } else {
            if (name == "brightness") op.kind = FilterOp::Kind::Brightness;
            else if (name == "contrast") op.kind = FilterOp::Kind::Contrast;
            else if (name == "grayscale") op.kind = FilterOp::Kind::Grayscale;
            else if (name == "invert") op.kind = FilterOp::Kind::Invert;
            else if (name == "opacity") op.kind = FilterOp::Kind::Opacity;
            else if (name == "saturate") op.kind = FilterOp::Kind::Saturate;
            else if (name == "sepia") op.kind = FilterOp::Kind::Sepia;
            else return false;  // url(#filter) and unknown functions
            op.amount = 1;
            if (!args.empty() && (!parseAmount(lower(args), ctx, op.amount) || op.amount < 0)) return false;
            // These four are full at 100%
            if (op.kind == FilterOp::Kind::Grayscale || op.kind == FilterOp::Kind::Invert ||
                op.kind == FilterOp::Kind::Opacity || op.kind == FilterOp::Kind::Sepia)
                op.amount = std::min(op.amount, 1.0f);
        }
        ops.push_back(op);
    }
    out = std::move(ops);
    return true;
}

float filterOutset(const std::vector<FilterOp>& ops) {
    float outset = 0;
    for (const FilterOp& op : ops) {
        if (op.kind == FilterOp::Kind::Blur) outset += std::ceil(op.amount * 3.0f);
        else if (op.kind == FilterOp::Kind::DropShadow)
            outset += std::ceil(std::max(std::fabs(op.offsetX), std::fabs(op.offsetY)) + op.amount * 3.0f);
    }
    return outset;
}

void layerFromBlackAndWhite(const uint8_t* onBlack, const uint8_t* onWhite, size_t pixels,
                            std::vector<float>& premultiplied) {
    premultiplied.resize(pixels * 4);
    for (size_t i = 0; i < pixels; i++) {
        const uint8_t* k = onBlack + i * 3;
        const uint8_t* w = onWhite + i * 3;
        // white - black is 1 - alpha in every channel; the mean evens out
        // rounding (and glyphs antialiased per channel)
        const float diff = ((float)(w[0] - k[0]) + (float)(w[1] - k[1]) + (float)(w[2] - k[2])) / (3.0f * 255.0f);
        float alpha = std::clamp(1.0f - diff, 0.0f, 1.0f);
        if (alpha < 1.5f / 255.0f) alpha = 0;  // rounding of the two paints
        float* o = &premultiplied[i * 4];
        o[0] = std::min(k[0] / 255.0f, alpha);
        o[1] = std::min(k[1] / 255.0f, alpha);
        o[2] = std::min(k[2] / 255.0f, alpha);
        o[3] = alpha;
    }
}

void blurLayer(std::vector<float>& px, int w, int h, float sigma) {
    if (w <= 0 || h <= 0 || sigma < 0.3f || px.size() < (size_t)w * h * 4) return;
    // A wide blur has no detail finer than its deviation: it is done on a
    // smaller copy (each pixel the mean of a factor x factor block)
    const int factor = sigma >= 8.0f ? (int)std::min(16.0f, sigma / 4.0f) : 1;
    if (factor <= 1) {
        gaussianRgba(px, w, h, sigma);
        return;
    }
    const int sw = (w + factor - 1) / factor, sh = (h + factor - 1) / factor;
    std::vector<float> small((size_t)sw * sh * 4, 0.0f);
    for (int sy = 0; sy < sh; sy++) {
        for (int sx = 0; sx < sw; sx++) {
            float sum[4] = {0, 0, 0, 0};
            int count = 0;
            for (int y = sy * factor; y < std::min(h, (sy + 1) * factor); y++) {
                const float* row = &px[((size_t)y * w + (size_t)sx * factor) * 4];
                const int run = std::min(w, (sx + 1) * factor) - sx * factor;
                for (int i = 0; i < run * 4; i += 4) {
                    sum[0] += row[i]; sum[1] += row[i + 1]; sum[2] += row[i + 2]; sum[3] += row[i + 3];
                }
                count += run;
            }
            float* o = &small[((size_t)sy * sw + sx) * 4];
            if (count > 0)
                for (int c = 0; c < 4; c++) o[c] = sum[c] / (float)count;
        }
    }
    gaussianRgba(small, sw, sh, sigma / (float)factor);
    // Back to full size, bilinear between the block centres
    for (int y = 0; y < h; y++) {
        const float fy = std::clamp(((float)y + 0.5f) / (float)factor - 0.5f, 0.0f, (float)(sh - 1));
        const int y0 = (int)fy, y1 = std::min(sh - 1, y0 + 1);
        const float ty = fy - (float)y0;
        for (int x = 0; x < w; x++) {
            const float fx = std::clamp(((float)x + 0.5f) / (float)factor - 0.5f, 0.0f, (float)(sw - 1));
            const int x0 = (int)fx, x1 = std::min(sw - 1, x0 + 1);
            const float tx = fx - (float)x0;
            const float* a = &small[((size_t)y0 * sw + x0) * 4];
            const float* b = &small[((size_t)y0 * sw + x1) * 4];
            const float* c = &small[((size_t)y1 * sw + x0) * 4];
            const float* d = &small[((size_t)y1 * sw + x1) * 4];
            float* o = &px[((size_t)y * w + x) * 4];
            for (int ch = 0; ch < 4; ch++) {
                const float top = a[ch] + (b[ch] - a[ch]) * tx, bottom = c[ch] + (d[ch] - c[ch]) * tx;
                o[ch] = top + (bottom - top) * ty;
            }
        }
    }
}

void applyFilters(std::vector<float>& px, int w, int h, const std::vector<FilterOp>& ops, float scale) {
    if (w <= 0 || h <= 0 || px.size() < (size_t)w * h * 4) return;
    if (!(scale > 0)) scale = 1;
    const float none[3] = {0, 0, 0};
    for (const FilterOp& op : ops) {
        const float v = op.amount;
        switch (op.kind) {
            case FilterOp::Kind::Blur:
                blurLayer(px, w, h, v * scale);
                break;
            case FilterOp::Kind::Brightness: {
                const float m[9] = {v, 0, 0, 0, v, 0, 0, 0, v};
                colorMatrix(px, m, none);
                break;
            }
            case FilterOp::Kind::Contrast: {
                const float m[9] = {v, 0, 0, 0, v, 0, 0, 0, v};
                const float add[3] = {0.5f - 0.5f * v, 0.5f - 0.5f * v, 0.5f - 0.5f * v};
                colorMatrix(px, m, add);
                break;
            }
            case FilterOp::Kind::Grayscale: {
                const float g = 1.0f - v;
                const float m[9] = {0.2126f + 0.7874f * g, 0.7152f - 0.7152f * g, 0.0722f - 0.0722f * g,
                                    0.2126f - 0.2126f * g, 0.7152f + 0.2848f * g, 0.0722f - 0.0722f * g,
                                    0.2126f - 0.2126f * g, 0.7152f - 0.7152f * g, 0.0722f + 0.9278f * g};
                colorMatrix(px, m, none);
                break;
            }
            case FilterOp::Kind::Sepia: {
                const float g = 1.0f - v;
                const float m[9] = {0.393f + 0.607f * g, 0.769f - 0.769f * g, 0.189f - 0.189f * g,
                                    0.349f - 0.349f * g, 0.686f + 0.314f * g, 0.168f - 0.168f * g,
                                    0.272f - 0.272f * g, 0.534f - 0.534f * g, 0.131f + 0.869f * g};
                colorMatrix(px, m, none);
                break;
            }
            case FilterOp::Kind::Saturate: {
                const float m[9] = {0.213f + 0.787f * v, 0.715f - 0.715f * v, 0.072f - 0.072f * v,
                                    0.213f - 0.213f * v, 0.715f + 0.285f * v, 0.072f - 0.072f * v,
                                    0.213f - 0.213f * v, 0.715f - 0.715f * v, 0.072f + 0.928f * v};
                colorMatrix(px, m, none);
                break;
            }
            case FilterOp::Kind::HueRotate: {
                const float rad = v * 3.14159265358979f / 180.0f, c = std::cos(rad), s = std::sin(rad);
                const float m[9] = {0.213f + c * 0.787f - s * 0.213f, 0.715f - c * 0.715f - s * 0.715f,
                                    0.072f - c * 0.072f + s * 0.928f,
                                    0.213f - c * 0.213f + s * 0.143f, 0.715f + c * 0.285f + s * 0.140f,
                                    0.072f - c * 0.072f - s * 0.283f,
                                    0.213f - c * 0.213f - s * 0.787f, 0.715f - c * 0.715f + s * 0.715f,
                                    0.072f + c * 0.928f + s * 0.072f};
                colorMatrix(px, m, none);
                break;
            }
            case FilterOp::Kind::Invert: {
                const float k = 1.0f - 2.0f * v;
                const float m[9] = {k, 0, 0, 0, k, 0, 0, 0, k};
                const float add[3] = {v, v, v};
                colorMatrix(px, m, add);
                break;
            }
            case FilterOp::Kind::Opacity:
                for (float& value : px) value *= v;
                break;
            case FilterOp::Kind::DropShadow:
                dropShadow(px, w, h, op, scale);
                break;
            case FilterOp::Kind::Mask: {
                const bool usable = op.mask && op.maskPixelWidth > 0 && op.maskPixelHeight > 0 && op.maskWidth > 0 &&
                                    op.maskHeight > 0 &&
                                    op.mask->size() >= (size_t)op.maskPixelWidth * op.maskPixelHeight;
                if (!usable) break;
                for (int y = 0; y < h; y++) {
                    const float by = ((float)y + 0.5f) / scale - op.offsetY;
                    for (int x = 0; x < w; x++) {
                        const float bx = ((float)x + 0.5f) / scale - op.offsetX;
                        float alpha = 0;
                        if (bx >= 0 && by >= 0 && bx < op.maskWidth && by < op.maskHeight) {
                            const int mx = std::clamp((int)(bx / op.maskWidth * (float)op.maskPixelWidth), 0,
                                                      op.maskPixelWidth - 1);
                            const int my = std::clamp((int)(by / op.maskHeight * (float)op.maskPixelHeight), 0,
                                                      op.maskPixelHeight - 1);
                            alpha = (float)(*op.mask)[(size_t)my * op.maskPixelWidth + mx] / 255.0f;
                        }
                        float* p = &px[((size_t)y * w + x) * 4];
                        p[0] *= alpha; p[1] *= alpha; p[2] *= alpha; p[3] *= alpha;
                    }
                }
                break;
            }
            case FilterOp::Kind::Blend:
                break;   // compositeLayerOver
        }
    }
}

void compositeLayerOver(const std::vector<float>& px, const uint8_t* backdropRgb, size_t pixels,
                        std::vector<uint8_t>& rgba, uint8_t blendMode) {
    rgba.resize(pixels * 4);
    const size_t have = std::min(pixels, px.size() / 4);
    for (size_t i = 0; i < pixels; i++) {
        const uint8_t* under = backdropRgb + i * 3;
        uint8_t* o = &rgba[i * 4];
        if (i >= have) {
            o[0] = under[0]; o[1] = under[1]; o[2] = under[2]; o[3] = 255;
            continue;
        }
        const float* p = &px[i * 4];
        const float keep = 1.0f - std::clamp(p[3], 0.0f, 1.0f);
        if (blendMode != 0 && p[3] > 0.002f) {
            uint32_t source = 0;
            for (int c = 0; c < 3; c++)
                source = source << 8 | (uint32_t)std::lround(std::clamp(p[c] / p[3], 0.0f, 1.0f) * 255.0f);
            const uint32_t mixed = blendPixel(static_cast<BlendMode>(blendMode),
                                              (uint32_t)under[0] << 16 | (uint32_t)under[1] << 8 | under[2], source,
                                              (uint8_t)std::lround(std::clamp(p[3], 0.0f, 1.0f) * 255.0f));
            o[0] = (mixed >> 16) & 0xFF; o[1] = (mixed >> 8) & 0xFF; o[2] = mixed & 0xFF; o[3] = 255;
            continue;
        }
        for (int c = 0; c < 3; c++) {
            const float v = p[c] * 255.0f + (float)under[c] * keep;
            o[c] = (uint8_t)std::lround(std::clamp(v, 0.0f, 255.0f));
        }
        o[3] = 255;
    }
}

} // namespace ZepraBrowser
