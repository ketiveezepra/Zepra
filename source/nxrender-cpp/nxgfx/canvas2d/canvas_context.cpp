// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "canvas_context.h"
#include "canvas_raster.h"
#include <cmath>
#include <algorithm>
#include <cstring>
#include <cctype>
#include <cstdlib>

namespace NXRender {

using Canvas2D::FlatPath;
using Canvas2D::PathBuilder;
using Canvas2D::ClipMask;

namespace {
constexpr float kPi = 3.14159265358979323846f;
// Largest bitmap a canvas gets (64 M pixels = 256 MB); a bigger one is 0x0
constexpr int64_t kMaxCanvasPixels = int64_t(8192) * 8192;
constexpr int kMaxCanvasSide = 32767;

bool allFinite(std::initializer_list<float> values) {
    for (float v : values) {
        if (!std::isfinite(v)) return false;
    }
    return true;
}
} // namespace

// ==================================================================
// CanvasMatrix
// ==================================================================

bool CanvasMatrix::isFinite() const { return allFinite({a, b, c, d, e, f}); }

bool CanvasMatrix::invertible() const {
    float det = determinant();
    return isFinite() && std::isfinite(det) && std::fabs(det) > 1e-12f;
}

CanvasMatrix CanvasMatrix::inverse() const {
    float det = determinant();
    if (std::fabs(det) <= 1e-12f) return CanvasMatrix{};
    float id = 1.0f / det;
    CanvasMatrix r;
    r.a = d * id;
    r.b = -b * id;
    r.c = -c * id;
    r.d = a * id;
    r.e = (c * f - d * e) * id;
    r.f = (b * e - a * f) * id;
    return r;
}

float CanvasMatrix::scaleFactor() const {
    return std::sqrt(std::fabs(determinant()));
}

// ==================================================================
// CanvasGradient
// ==================================================================

void CanvasGradient::addColorStop(float offset, const Color& color) {
    // Stops at the same offset keep the order they were added in
    Stop stop{std::clamp(offset, 0.0f, 1.0f), color};
    auto it = std::upper_bound(stops.begin(), stops.end(), stop,
                               [](const Stop& a, const Stop& b) { return a.offset < b.offset; });
    stops.insert(it, stop);
}

// ==================================================================
// ImageData
// ==================================================================

ImageData::ImageData(int w, int h) : width(std::max(0, w)), height(std::max(0, h)) {
    data.resize(static_cast<size_t>(width) * height * 4, 0);
}

uint8_t ImageData::getR(int x, int y) const {
    if (x < 0 || x >= width || y < 0 || y >= height) return 0;
    return data[(y * width + x) * 4];
}

uint8_t ImageData::getG(int x, int y) const {
    if (x < 0 || x >= width || y < 0 || y >= height) return 0;
    return data[(y * width + x) * 4 + 1];
}

uint8_t ImageData::getB(int x, int y) const {
    if (x < 0 || x >= width || y < 0 || y >= height) return 0;
    return data[(y * width + x) * 4 + 2];
}

uint8_t ImageData::getA(int x, int y) const {
    if (x < 0 || x >= width || y < 0 || y >= height) return 0;
    return data[(y * width + x) * 4 + 3];
}

void ImageData::setPixel(int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (x < 0 || x >= width || y < 0 || y >= height) return;
    int i = (y * width + x) * 4;
    data[i] = r; data[i+1] = g; data[i+2] = b; data[i+3] = a;
}

// ==================================================================
// Path2D
// ==================================================================

Path2D::Path2D() {}

Path2D::Path2D(const std::string& svgPathData) {
    parseSVGPathData(svgPathData);
}

void Path2D::moveTo(float x, float y) {
    Command c; c.type = Command::MoveTo; c.args[0] = x; c.args[1] = y; c.argCount = 2;
    commands_.push_back(c);
}

void Path2D::lineTo(float x, float y) {
    Command c; c.type = Command::LineTo; c.args[0] = x; c.args[1] = y; c.argCount = 2;
    commands_.push_back(c);
}

void Path2D::quadraticCurveTo(float cpx, float cpy, float x, float y) {
    Command c; c.type = Command::QuadTo;
    c.args[0] = cpx; c.args[1] = cpy; c.args[2] = x; c.args[3] = y; c.argCount = 4;
    commands_.push_back(c);
}

void Path2D::bezierCurveTo(float cp1x, float cp1y, float cp2x, float cp2y, float x, float y) {
    Command c; c.type = Command::CubicTo;
    c.args[0] = cp1x; c.args[1] = cp1y; c.args[2] = cp2x; c.args[3] = cp2y;
    c.args[4] = x; c.args[5] = y; c.argCount = 6;
    commands_.push_back(c);
}

void Path2D::arcTo(float x1, float y1, float x2, float y2, float radius) {
    Command c; c.type = Command::ArcTo;
    c.args[0] = x1; c.args[1] = y1; c.args[2] = x2; c.args[3] = y2;
    c.args[4] = radius; c.argCount = 5;
    commands_.push_back(c);
}

void Path2D::arc(float x, float y, float radius, float startAngle, float endAngle, bool ccw) {
    Command c; c.type = Command::Arc;
    c.args[0] = x; c.args[1] = y; c.args[2] = radius;
    c.args[3] = startAngle; c.args[4] = endAngle;
    c.args[5] = ccw ? 1.0f : 0.0f; c.argCount = 6;
    commands_.push_back(c);
}

void Path2D::ellipse(float x, float y, float rx, float ry, float rotation,
                     float startAngle, float endAngle, bool ccw) {
    Command c; c.type = Command::Ellipse;
    c.args[0] = x; c.args[1] = y; c.args[2] = rx; c.args[3] = ry;
    c.args[4] = rotation; c.args[5] = startAngle;
    c.args[6] = endAngle; c.args[7] = ccw ? 1.0f : 0.0f; c.argCount = 8;
    commands_.push_back(c);
}

void Path2D::rect(float x, float y, float w, float h) {
    Command c; c.type = Command::Rect;
    c.args[0] = x; c.args[1] = y; c.args[2] = w; c.args[3] = h; c.argCount = 4;
    commands_.push_back(c);
}

void Path2D::roundRect(float x, float y, float w, float h,
                        float tl, float tr, float br, float bl) {
    const float r[4] = {tl, tr, br, bl};
    roundRect(x, y, w, h, r, r);
}

namespace {
// The corner radii a round rect is drawn with: flipped for a negative width
// or height, never negative, and scaled down together when they do not fit
// (rx[i], ry[i]: top-left, top-right, bottom-right, bottom-left)
void fitRadii(float& x, float& y, float& w, float& h, float rx[4], float ry[4]) {
    if (w < 0) {
        x += w; w = -w;
        std::swap(rx[0], rx[1]); std::swap(ry[0], ry[1]);
        std::swap(rx[3], rx[2]); std::swap(ry[3], ry[2]);
    }
    if (h < 0) {
        y += h; h = -h;
        std::swap(rx[0], rx[3]); std::swap(ry[0], ry[3]);
        std::swap(rx[1], rx[2]); std::swap(ry[1], ry[2]);
    }
    for (int i = 0; i < 4; i++) {
        rx[i] = std::max(0.0f, rx[i]);
        ry[i] = std::max(0.0f, ry[i]);
    }
    float scale = 1.0f;
    const float top = rx[0] + rx[1], bottom = rx[3] + rx[2], left = ry[0] + ry[3], right = ry[1] + ry[2];
    if (top > w && top > 0) scale = std::min(scale, w / top);
    if (bottom > w && bottom > 0) scale = std::min(scale, w / bottom);
    if (left > h && left > 0) scale = std::min(scale, h / left);
    if (right > h && right > 0) scale = std::min(scale, h / right);
    for (int i = 0; i < 4; i++) {
        rx[i] *= scale;
        ry[i] *= scale;
    }
}

// The outline of a round rect through moveTo/lineTo/ellipse/closePath of
// `target` (a Path2D or the context itself), clockwise from the top left
template <typename Target>
void emitRoundRect(Target& target, float x, float y, float w, float h, const float inRx[4], const float inRy[4]) {
    if (!allFinite({x, y, w, h})) return;
    float rx[4], ry[4];
    for (int i = 0; i < 4; i++) {
        if (!std::isfinite(inRx[i]) || !std::isfinite(inRy[i])) return;
        rx[i] = inRx[i];
        ry[i] = inRy[i];
    }
    fitRadii(x, y, w, h, rx, ry);
    auto corner = [&](int i, float cx, float cy, float from) {
        if (rx[i] > 0 && ry[i] > 0) target.ellipse(cx, cy, rx[i], ry[i], 0, from, from + kPi / 2, false);
    };
    target.moveTo(x + rx[0], y);
    target.lineTo(x + w - rx[1], y);
    corner(1, x + w - rx[1], y + ry[1], -kPi / 2);
    target.lineTo(x + w, y + h - ry[2]);
    corner(2, x + w - rx[2], y + h - ry[2], 0);
    target.lineTo(x + rx[3], y + h);
    corner(3, x + rx[3], y + h - ry[3], kPi / 2);
    target.lineTo(x, y + ry[0]);
    corner(0, x + rx[0], y + ry[0], kPi);
    target.closePath();
    target.moveTo(x, y);
}
} // namespace

void Path2D::roundRect(float x, float y, float w, float h, const float rx[4], const float ry[4]) {
    emitRoundRect(*this, x, y, w, h, rx, ry);
}

void Path2D::closePath() {
    Command c; c.type = Command::Close; c.argCount = 0;
    commands_.push_back(c);
}

void Path2D::addPath(const Path2D& other) {
    commands_.insert(commands_.end(), other.commands_.begin(), other.commands_.end());
}

void Path2D::addPath(const Path2D& other, const CanvasMatrix& m) {
    if (!m.isFinite()) return;
    // Arcs do not stay arcs under a matrix: the outline is flattened first
    FlatPath flat;
    PathBuilder(flat).addPath2D(m, other);
    for (const auto& sp : flat.subpaths) {
        if (sp.pts.empty()) continue;
        if (sp.pts.size() == 1 && !sp.closed) continue;  // the point a closePath leaves behind
        moveTo(sp.pts[0].x, sp.pts[0].y);
        for (size_t i = 1; i < sp.pts.size(); i++) lineTo(sp.pts[i].x, sp.pts[i].y);
        if (sp.closed) closePath();
    }
}

void Path2D::parseSVGPathData(const std::string& d) {
    // SVG path data (SVG 2, 9.3): every command, relative and absolute,
    // repeated coordinate sets without a letter, numbers with exponents and
    // without separators ("1.5.5", "10-5"), and arc flags written together
    // ("a1 1 0 0110 10"). An error ends the path where it stands.
    const size_t n = d.size();
    size_t pos = 0;
    float curX = 0, curY = 0, startX = 0, startY = 0;
    float ctrlX = 0, ctrlY = 0;  // the last control point, for S and T
    char last = 0;               // the previous command, upper case
    bool started = false;

    auto skipSeparators = [&] {
        while (pos < n && (std::isspace(static_cast<unsigned char>(d[pos])) || d[pos] == ',')) pos++;
    };
    auto readNumber = [&](float& out) {
        skipSeparators();
        size_t begin = pos, p = pos;
        if (p < n && (d[p] == '-' || d[p] == '+')) p++;
        size_t digits = 0;
        while (p < n && std::isdigit(static_cast<unsigned char>(d[p]))) { p++; digits++; }
        if (p < n && d[p] == '.') {
            p++;
            while (p < n && std::isdigit(static_cast<unsigned char>(d[p]))) { p++; digits++; }
        }
        if (digits == 0) return false;
        if (p < n && (d[p] == 'e' || d[p] == 'E')) {
            size_t q = p + 1;
            if (q < n && (d[q] == '-' || d[q] == '+')) q++;
            if (q < n && std::isdigit(static_cast<unsigned char>(d[q]))) {
                while (q < n && std::isdigit(static_cast<unsigned char>(d[q]))) q++;
                p = q;
            }
        }
        out = std::strtof(d.substr(begin, p - begin).c_str(), nullptr);
        pos = p;
        return std::isfinite(out);
    };
    auto readFlag = [&](float& out) {
        skipSeparators();
        if (pos >= n || (d[pos] != '0' && d[pos] != '1')) return false;
        out = static_cast<float>(d[pos] - '0');
        pos++;
        return true;
    };

    char cmd = 0;
    while (true) {
        skipSeparators();
        if (pos >= n) break;
        const char ch = d[pos];
        if (std::isalpha(static_cast<unsigned char>(ch))) {
            cmd = ch;
            pos++;
        } else if (!cmd || cmd == 'Z' || cmd == 'z') {
            break;  // coordinates with no command to repeat
        } else if (cmd == 'M') {
            cmd = 'L';  // more pairs after a moveto are linetos
        } else if (cmd == 'm') {
            cmd = 'l';
        }
        const bool rel = std::islower(static_cast<unsigned char>(cmd)) != 0;
        const char up = static_cast<char>(std::toupper(static_cast<unsigned char>(cmd)));
        if (!started && up != 'M') break;  // path data starts with a moveto
        float a[7] = {0, 0, 0, 0, 0, 0, 0};
        auto read = [&](int from, int count) {
            for (int i = 0; i < count; i++) {
                if (!readNumber(a[from + i])) return false;
            }
            return true;
        };
        bool ok = true;
        switch (up) {
            case 'M':
                if (!(ok = read(0, 2))) break;
                if (rel) { a[0] += curX; a[1] += curY; }
                moveTo(a[0], a[1]);
                curX = startX = a[0];
                curY = startY = a[1];
                started = true;
                break;
            case 'L':
                if (!(ok = read(0, 2))) break;
                if (rel) { a[0] += curX; a[1] += curY; }
                lineTo(a[0], a[1]);
                curX = a[0]; curY = a[1];
                break;
            case 'H':
                if (!(ok = read(0, 1))) break;
                if (rel) a[0] += curX;
                lineTo(a[0], curY);
                curX = a[0];
                break;
            case 'V':
                if (!(ok = read(0, 1))) break;
                if (rel) a[0] += curY;
                lineTo(curX, a[0]);
                curY = a[0];
                break;
            case 'C':
                if (!(ok = read(0, 6))) break;
                if (rel) {
                    for (int i = 0; i < 6; i += 2) { a[i] += curX; a[i + 1] += curY; }
                }
                bezierCurveTo(a[0], a[1], a[2], a[3], a[4], a[5]);
                ctrlX = a[2]; ctrlY = a[3];
                curX = a[4]; curY = a[5];
                break;
            case 'S': {
                if (!(ok = read(0, 4))) break;
                if (rel) {
                    for (int i = 0; i < 4; i += 2) { a[i] += curX; a[i + 1] += curY; }
                }
                // The first control point mirrors the previous curve's second one
                const bool smooth = last == 'C' || last == 'S';
                const float c1x = smooth ? 2 * curX - ctrlX : curX, c1y = smooth ? 2 * curY - ctrlY : curY;
                bezierCurveTo(c1x, c1y, a[0], a[1], a[2], a[3]);
                ctrlX = a[0]; ctrlY = a[1];
                curX = a[2]; curY = a[3];
                break;
            }
            case 'Q':
                if (!(ok = read(0, 4))) break;
                if (rel) {
                    for (int i = 0; i < 4; i += 2) { a[i] += curX; a[i + 1] += curY; }
                }
                quadraticCurveTo(a[0], a[1], a[2], a[3]);
                ctrlX = a[0]; ctrlY = a[1];
                curX = a[2]; curY = a[3];
                break;
            case 'T': {
                if (!(ok = read(0, 2))) break;
                if (rel) { a[0] += curX; a[1] += curY; }
                const bool smooth = last == 'Q' || last == 'T';
                ctrlX = smooth ? 2 * curX - ctrlX : curX;
                ctrlY = smooth ? 2 * curY - ctrlY : curY;
                quadraticCurveTo(ctrlX, ctrlY, a[0], a[1]);
                curX = a[0]; curY = a[1];
                break;
            }
            case 'A': {
                if (!(ok = read(0, 3) && readFlag(a[3]) && readFlag(a[4]) && read(5, 2))) break;
                if (rel) { a[5] += curX; a[6] += curY; }
                const float x2 = a[5], y2 = a[6];
                float rx = std::fabs(a[0]), ry = std::fabs(a[1]);
                if (curX == x2 && curY == y2) break;  // no arc between equal points
                if (rx == 0 || ry == 0) {
                    lineTo(x2, y2);
                } else {
                    // Endpoint to centre parameters (SVG 2, B.2.4)
                    const float phi = a[2] * kPi / 180.0f;
                    const float cosPhi = std::cos(phi), sinPhi = std::sin(phi);
                    const float dx = (curX - x2) / 2, dy = (curY - y2) / 2;
                    const float x1p = cosPhi * dx + sinPhi * dy, y1p = -sinPhi * dx + cosPhi * dy;
                    const float lambda = x1p * x1p / (rx * rx) + y1p * y1p / (ry * ry);
                    if (lambda > 1) {
                        const float k = std::sqrt(lambda);
                        rx *= k;
                        ry *= k;
                    }
                    const float num = rx * rx * ry * ry - rx * rx * y1p * y1p - ry * ry * x1p * x1p;
                    const float den = rx * rx * y1p * y1p + ry * ry * x1p * x1p;
                    float coef = den > 0 ? std::sqrt(std::max(0.0f, num / den)) : 0.0f;
                    if ((a[3] != 0) == (a[4] != 0)) coef = -coef;
                    const float cxp = coef * rx * y1p / ry, cyp = -coef * ry * x1p / rx;
                    const float cx = cosPhi * cxp - sinPhi * cyp + (curX + x2) / 2;
                    const float cy = sinPhi * cxp + cosPhi * cyp + (curY + y2) / 2;
                    const float start = std::atan2((y1p - cyp) / ry, (x1p - cxp) / rx);
                    const float end = std::atan2((-y1p - cyp) / ry, (-x1p - cxp) / rx);
                    ellipse(cx, cy, rx, ry, phi, start, end, a[4] == 0);
                    lineTo(x2, y2);  // the exact end point
                }
                curX = x2; curY = y2;
                break;
            }
            case 'Z':
                closePath();
                curX = startX; curY = startY;
                break;
            default:
                ok = false;
                break;
        }
        if (!ok) break;
        last = up;
    }
}

// ==================================================================
// CanvasRenderingContext2D
// ==================================================================

CanvasRenderingContext2D::CanvasRenderingContext2D(int width, int height)
    : width_(0), height_(0), currentPath_(std::make_unique<FlatPath>()) {
    resize(width, height);
}

CanvasRenderingContext2D::~CanvasRenderingContext2D() = default;

void CanvasRenderingContext2D::resize(int w, int h) {
    w = std::clamp(w, 0, kMaxCanvasSide);
    h = std::clamp(h, 0, kMaxCanvasSide);
    if (int64_t(w) * h > kMaxCanvasPixels) w = h = 0;
    width_ = w;
    height_ = h;
    pixels_.assign(static_cast<size_t>(w) * h * 4, 0);
    pixels_.shrink_to_fit();
    snapshot_.reset();
    if (opaque_) clearBitmap();
    state_ = State();
    stateStack_.clear();
    *currentPath_ = FlatPath();
    changed();
}

void CanvasRenderingContext2D::setOpaque(bool opaque) {
    if (opaque == opaque_) return;
    opaque_ = opaque;
    clearBitmap();
}

void CanvasRenderingContext2D::clearBitmap() {
    std::fill(pixels_.begin(), pixels_.end(), uint8_t(0));
    if (opaque_) {
        for (size_t i = 3; i < pixels_.size(); i += 4) pixels_[i] = 255;
    }
    changed();
}

void CanvasRenderingContext2D::copyUnpremultiplied(uint8_t* out) const {
    const size_t n = static_cast<size_t>(width_) * height_;
    const uint8_t* src = pixels_.data();
    for (size_t i = 0; i < n; i++, src += 4, out += 4) {
        uint8_t a = src[3];
        if (a == 0) {
            out[0] = out[1] = out[2] = out[3] = 0;
        } else if (a == 255) {
            std::memcpy(out, src, 4);
        } else {
            for (int k = 0; k < 3; k++) out[k] = static_cast<uint8_t>(std::min(255, (src[k] * 255 + a / 2) / a));
            out[3] = a;
        }
    }
}

// ==================================================================
// State management
// ==================================================================

void CanvasRenderingContext2D::save() {
    stateStack_.push_back(state_);
}

void CanvasRenderingContext2D::restore() {
    if (!stateStack_.empty()) {
        state_ = std::move(stateStack_.back());
        stateStack_.pop_back();
    }
}

void CanvasRenderingContext2D::reset() {
    resize(width_, height_);
}

// ==================================================================
// Transform operations
// ==================================================================

void CanvasRenderingContext2D::scale(float x, float y) {
    if (!allFinite({x, y})) return;
    state_.transform = state_.transform * CanvasMatrix{x, 0, 0, y, 0, 0};
}

void CanvasRenderingContext2D::rotate(float angle) {
    if (!std::isfinite(angle)) return;
    float c = std::cos(angle), s = std::sin(angle);
    state_.transform = state_.transform * CanvasMatrix{c, s, -s, c, 0, 0};
}

void CanvasRenderingContext2D::translate(float x, float y) {
    if (!allFinite({x, y})) return;
    state_.transform = state_.transform * CanvasMatrix{1, 0, 0, 1, x, y};
}

void CanvasRenderingContext2D::transform(float a, float b, float c, float d, float e, float f) {
    if (!allFinite({a, b, c, d, e, f})) return;
    state_.transform = state_.transform * CanvasMatrix{a, b, c, d, e, f};
}

void CanvasRenderingContext2D::setTransform(float a, float b, float c, float d, float e, float f) {
    if (!allFinite({a, b, c, d, e, f})) return;
    state_.transform = CanvasMatrix{a, b, c, d, e, f};
}

void CanvasRenderingContext2D::resetTransform() {
    state_.transform = CanvasMatrix{};
}

Math::Transform2D CanvasRenderingContext2D::getTransform() const {
    const CanvasMatrix& m = state_.transform;
    return Math::Transform2D::fromCSS(m.a, m.b, m.c, m.d, m.e, m.f);
}

// ==================================================================
// Compositing and styles
// ==================================================================

void CanvasRenderingContext2D::setGlobalAlpha(float alpha) {
    // Out-of-range values are ignored, as the spec says
    if (std::isfinite(alpha) && alpha >= 0.0f && alpha <= 1.0f) state_.globalAlpha = alpha;
}

float CanvasRenderingContext2D::globalAlpha() const { return state_.globalAlpha; }
void CanvasRenderingContext2D::setGlobalCompositeOperation(CompositeOp op) { state_.compositeOp = op; }
CompositeOp CanvasRenderingContext2D::globalCompositeOperation() const { return state_.compositeOp; }

void CanvasRenderingContext2D::setFillStyle(const Color& color) {
    state_.fillStyle.type = CanvasFillStyle::Type::Color;
    state_.fillStyle.color = color;
}

void CanvasRenderingContext2D::setFillStyle(const CanvasGradient& gradient) {
    state_.fillStyle.type = CanvasFillStyle::Type::Gradient;
    state_.fillStyle.gradient = gradient;
}

void CanvasRenderingContext2D::setFillStyle(const CanvasPattern& pattern) {
    state_.fillStyle.type = CanvasFillStyle::Type::Pattern;
    state_.fillStyle.pattern = pattern;
}

void CanvasRenderingContext2D::setStrokeStyle(const Color& color) {
    state_.strokeStyle.type = CanvasFillStyle::Type::Color;
    state_.strokeStyle.color = color;
}

void CanvasRenderingContext2D::setStrokeStyle(const CanvasGradient& gradient) {
    state_.strokeStyle.type = CanvasFillStyle::Type::Gradient;
    state_.strokeStyle.gradient = gradient;
}

void CanvasRenderingContext2D::setStrokeStyle(const CanvasPattern& pattern) {
    state_.strokeStyle.type = CanvasFillStyle::Type::Pattern;
    state_.strokeStyle.pattern = pattern;
}

void CanvasRenderingContext2D::setLineWidth(float width) {
    if (std::isfinite(width) && width > 0) state_.lineWidth = width;
}
float CanvasRenderingContext2D::lineWidth() const { return state_.lineWidth; }
void CanvasRenderingContext2D::setLineCap(LineCap cap) { state_.lineCap = cap; }
void CanvasRenderingContext2D::setLineJoin(LineJoin join) { state_.lineJoin = join; }
void CanvasRenderingContext2D::setMiterLimit(float limit) {
    if (std::isfinite(limit) && limit > 0) state_.miterLimit = limit;
}

void CanvasRenderingContext2D::setLineDash(const std::vector<float>& segments) {
    for (float s : segments) {
        if (!std::isfinite(s) || s < 0) return;
    }
    state_.lineDash = segments;
    if (state_.lineDash.size() % 2 == 1) {
        state_.lineDash.insert(state_.lineDash.end(), segments.begin(), segments.end());
    }
}

std::vector<float> CanvasRenderingContext2D::getLineDash() const { return state_.lineDash; }

void CanvasRenderingContext2D::setLineDashOffset(float offset) {
    if (std::isfinite(offset)) state_.lineDashOffset = offset;
}

void CanvasRenderingContext2D::setShadowColor(const Color& color) { state_.shadowColor = color; }
void CanvasRenderingContext2D::setShadowBlur(float blur) {
    if (std::isfinite(blur) && blur >= 0) state_.shadowBlur = blur;
}
void CanvasRenderingContext2D::setShadowOffsetX(float x) { if (std::isfinite(x)) state_.shadowOffsetX = x; }
void CanvasRenderingContext2D::setShadowOffsetY(float y) { if (std::isfinite(y)) state_.shadowOffsetY = y; }

void CanvasRenderingContext2D::setTextAlign(TextAlign2D align) { state_.textAlign = align; }
void CanvasRenderingContext2D::setTextBaseline(TextBaseline baseline) { state_.textBaseline = baseline; }
void CanvasRenderingContext2D::setDirection(const std::string& dir) { state_.direction = dir; }
bool CanvasRenderingContext2D::setFilter(const std::string& filter) {
    std::vector<Canvas2D::FilterOp> ops;
    if (!Canvas2D::parseFilter(filter, ops)) return false;
    setFilter(filter, std::move(ops));
    return true;
}

void CanvasRenderingContext2D::setFilter(const std::string& filter, std::vector<Canvas2D::FilterOp> ops) {
    state_.filter = filter;
    state_.filterOps = std::move(ops);
}

std::vector<uint8_t> CanvasRenderingContext2D::toPng() const {
    if (width_ <= 0 || height_ <= 0) return {};
    std::vector<uint8_t> rgba(static_cast<size_t>(width_) * height_ * 4);
    copyUnpremultiplied(rgba.data());
    return Canvas2D::encodePng(rgba.data(), width_, height_);
}

// ==================================================================
// Path API
// ==================================================================

void CanvasRenderingContext2D::beginPath() { *currentPath_ = FlatPath(); }
void CanvasRenderingContext2D::closePath() { currentPath_->close(); }

void CanvasRenderingContext2D::moveTo(float x, float y) {
    PathBuilder(*currentPath_).moveTo(state_.transform, x, y);
}

void CanvasRenderingContext2D::lineTo(float x, float y) {
    PathBuilder(*currentPath_).lineTo(state_.transform, x, y);
}

void CanvasRenderingContext2D::quadraticCurveTo(float cpx, float cpy, float x, float y) {
    PathBuilder(*currentPath_).quadTo(state_.transform, cpx, cpy, x, y);
}

void CanvasRenderingContext2D::bezierCurveTo(float cp1x, float cp1y, float cp2x, float cp2y,
                                             float x, float y) {
    PathBuilder(*currentPath_).cubicTo(state_.transform, cp1x, cp1y, cp2x, cp2y, x, y);
}

void CanvasRenderingContext2D::arcTo(float x1, float y1, float x2, float y2, float radius) {
    PathBuilder(*currentPath_).arcTo(state_.transform, x1, y1, x2, y2, radius);
}

void CanvasRenderingContext2D::arc(float x, float y, float radius,
                                   float startAngle, float endAngle, bool ccw) {
    PathBuilder(*currentPath_).ellipse(state_.transform, x, y, radius, radius, 0,
                                       startAngle, endAngle, ccw);
}

void CanvasRenderingContext2D::ellipse(float x, float y, float rx, float ry,
                                       float rotation, float startAngle, float endAngle,
                                       bool ccw) {
    PathBuilder(*currentPath_).ellipse(state_.transform, x, y, rx, ry, rotation,
                                       startAngle, endAngle, ccw);
}

void CanvasRenderingContext2D::rect(float x, float y, float w, float h) {
    PathBuilder(*currentPath_).rect(state_.transform, x, y, w, h);
}

void CanvasRenderingContext2D::roundRect(float x, float y, float w, float h,
                                         float tl, float tr, float br, float bl) {
    if (tr < 0) tr = tl;
    if (br < 0) br = tl;
    if (bl < 0) bl = tr;
    PathBuilder(*currentPath_).roundRect(state_.transform, x, y, w, h, tl, tr, br, bl);
}

void CanvasRenderingContext2D::roundRect(float x, float y, float w, float h,
                                         const float rx[4], const float ry[4]) {
    emitRoundRect(*this, x, y, w, h, rx, ry);
}

// ==================================================================
// Painting
// ==================================================================

namespace {

/// Composites, then keeps what a clip that covers the pixel in part leaves of it
void compositeClipped(uint8_t* px, const float src[4], float coverage, float clip, CompositeOp op) {
    const uint8_t before[4] = {px[0], px[1], px[2], px[3]};
    Canvas2D::compositePixel(px, src, coverage, op);
    if (clip >= 1.0f) return;
    for (int k = 0; k < 4; k++) px[k] = static_cast<uint8_t>(before[k] + (px[k] - before[k]) * clip + 0.5f);
}

/// How far a blur reaches, in whole pixels (at most 256)
int blurReach(float sigma) { return static_cast<int>(std::ceil(std::clamp(sigma * 3, 0.0f, 256.0f))); }

/// A shadow's offset in whole pixels, also one far outside any canvas
int shadowOffset(float v) { return static_cast<int>(std::lround(std::clamp(v, -1e6f, 1e6f))); }

// Premultiplied RGBA floats over a rectangle of device pixels
struct Layer {
    int x0 = 0, y0 = 0, w = 0, h = 0;
    std::vector<float> px;
    float* at(int x, int y) { return &px[(static_cast<size_t>(y - y0) * w + (x - x0)) * 4]; }
};

// Gaussian blur of `channels` interleaved channels, in place; what lies
// outside the buffer counts as transparent
void gaussianBlur(std::vector<float>& px, int w, int h, int channels, float sigma) {
    if (!(sigma > 0) || w <= 0 || h <= 0) return;
    const int radius = std::max(blurReach(sigma), 1);
    std::vector<float> kernel(2 * radius + 1);
    float sum = 0;
    for (int i = -radius; i <= radius; i++) {
        kernel[i + radius] = std::exp(-(i * i) / (2 * sigma * sigma));
        sum += kernel[i + radius];
    }
    for (float& k : kernel) k /= sum;
    std::vector<float> tmp(px.size());
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            const int lo = std::max(-radius, -x), hi = std::min(radius, w - 1 - x);
            for (int c = 0; c < channels; c++) {
                float v = 0;
                for (int i = lo; i <= hi; i++) v += px[(static_cast<size_t>(y) * w + x + i) * channels + c] * kernel[i + radius];
                tmp[(static_cast<size_t>(y) * w + x) * channels + c] = v;
            }
        }
    }
    for (int y = 0; y < h; y++) {
        const int lo = std::max(-radius, -y), hi = std::min(radius, h - 1 - y);
        for (int x = 0; x < w; x++) {
            for (int c = 0; c < channels; c++) {
                float v = 0;
                for (int i = lo; i <= hi; i++) v += tmp[(static_cast<size_t>(y + i) * w + x) * channels + c] * kernel[i + radius];
                px[(static_cast<size_t>(y) * w + x) * channels + c] = v;
            }
        }
    }
}

// rgb' = m * rgb on unpremultiplied colour (rows of 3), then + offset
void colorMatrix(Layer& layer, const float m[9], float offset) {
    for (size_t i = 0; i < layer.px.size(); i += 4) {
        float* p = &layer.px[i];
        const float a = p[3];
        if (a <= 0) continue;
        const float r = p[0] / a, g = p[1] / a, b = p[2] / a;
        const float out[3] = {m[0] * r + m[1] * g + m[2] * b + offset, m[3] * r + m[4] * g + m[5] * b + offset,
                              m[6] * r + m[7] * g + m[8] * b + offset};
        for (int k = 0; k < 3; k++) p[k] = std::clamp(out[k], 0.0f, 1.0f) * a;
    }
}

// The filter functions of Filter Effects 1 (their colour matrices are the spec's)
void applyFilters(Layer& layer, const std::vector<Canvas2D::FilterOp>& ops) {
    using Type = Canvas2D::FilterOp::Type;
    for (const auto& op : ops) {
        const float v = op.amount;
        switch (op.type) {
            case Type::Blur:
                gaussianBlur(layer.px, layer.w, layer.h, 4, v);
                break;
            case Type::Brightness: {
                const float m[9] = {v, 0, 0, 0, v, 0, 0, 0, v};
                colorMatrix(layer, m, 0);
                break;
            }
            case Type::Contrast: {
                const float m[9] = {v, 0, 0, 0, v, 0, 0, 0, v};
                colorMatrix(layer, m, 0.5f - 0.5f * v);
                break;
            }
            case Type::Invert: {
                const float k = 1 - 2 * v;
                const float m[9] = {k, 0, 0, 0, k, 0, 0, 0, k};
                colorMatrix(layer, m, v);
                break;
            }
            case Type::Grayscale: {
                const float k = 1 - v;
                const float m[9] = {0.2126f + 0.7874f * k, 0.7152f - 0.7152f * k, 0.0722f - 0.0722f * k,
                                    0.2126f - 0.2126f * k, 0.7152f + 0.2848f * k, 0.0722f - 0.0722f * k,
                                    0.2126f - 0.2126f * k, 0.7152f - 0.7152f * k, 0.0722f + 0.9278f * k};
                colorMatrix(layer, m, 0);
                break;
            }
            case Type::Sepia: {
                const float k = 1 - v;
                const float m[9] = {0.393f + 0.607f * k, 0.769f - 0.769f * k, 0.189f - 0.189f * k,
                                    0.349f - 0.349f * k, 0.686f + 0.314f * k, 0.168f - 0.168f * k,
                                    0.272f - 0.272f * k, 0.534f - 0.534f * k, 0.131f + 0.869f * k};
                colorMatrix(layer, m, 0);
                break;
            }
            case Type::Saturate: {
                const float m[9] = {0.213f + 0.787f * v, 0.715f - 0.715f * v, 0.072f - 0.072f * v,
                                    0.213f - 0.213f * v, 0.715f + 0.285f * v, 0.072f - 0.072f * v,
                                    0.213f - 0.213f * v, 0.715f - 0.715f * v, 0.072f + 0.928f * v};
                colorMatrix(layer, m, 0);
                break;
            }
            case Type::HueRotate: {
                const float c = std::cos(v * kPi / 180.0f), s = std::sin(v * kPi / 180.0f);
                const float m[9] = {0.213f + c * 0.787f - s * 0.213f, 0.715f - c * 0.715f - s * 0.715f, 0.072f - c * 0.072f + s * 0.928f,
                                    0.213f - c * 0.213f + s * 0.143f, 0.715f + c * 0.285f + s * 0.140f, 0.072f - c * 0.072f - s * 0.283f,
                                    0.213f - c * 0.213f - s * 0.787f, 0.715f - c * 0.715f + s * 0.715f, 0.072f + c * 0.928f + s * 0.072f};
                colorMatrix(layer, m, 0);
                break;
            }
            case Type::Opacity:
                for (float& f : layer.px) f *= v;
                break;
            case Type::DropShadow: {
                // The blurred, moved, coloured alpha of the layer, under the layer
                std::vector<float> alpha(static_cast<size_t>(layer.w) * layer.h);
                for (size_t i = 0; i < alpha.size(); i++) alpha[i] = layer.px[i * 4 + 3];
                gaussianBlur(alpha, layer.w, layer.h, 1, v / 2);
                const int dx = shadowOffset(op.dx), dy = shadowOffset(op.dy);
                const float ca = op.color.a / 255.0f;
                const float color[4] = {op.color.r / 255.0f * ca, op.color.g / 255.0f * ca, op.color.b / 255.0f * ca, ca};
                for (int y = 0; y < layer.h; y++) {
                    const int sy = y - dy;
                    if (sy < 0 || sy >= layer.h) continue;
                    for (int x = 0; x < layer.w; x++) {
                        const int sx = x - dx;
                        if (sx < 0 || sx >= layer.w) continue;
                        const float a = alpha[static_cast<size_t>(sy) * layer.w + sx];
                        if (a <= 0) continue;
                        float* p = &layer.px[(static_cast<size_t>(y) * layer.w + x) * 4];
                        const float under = 1 - p[3];
                        for (int k = 0; k < 4; k++) p[k] += color[k] * a * under;
                    }
                }
                break;
            }
        }
    }
}

} // namespace

bool CanvasRenderingContext2D::needsLayer() const {
    if (!state_.filterOps.empty()) return true;
    return state_.shadowColor.a > 0 &&
           (state_.shadowBlur > 0 || state_.shadowOffsetX != 0 || state_.shadowOffsetY != 0);
}

template <typename Spans>
void CanvasRenderingContext2D::paintLayered(Spans&& spans, const CanvasFillStyle& style) {
    if (width_ == 0 || height_ == 0 || !state_.transform.invertible()) return;
    Canvas2D::Paint paint(style, state_.transform.inverse(), state_.globalAlpha);
    if (paint.paintsNothing()) return;

    // The pixels the shape covers, then room for what the filter adds around it
    int bx0 = width_, by0 = height_, bx1 = 0, by1 = 0;
    spans([&](int y, int x0, int x1, const float*) {
        bx0 = std::min(bx0, x0);
        bx1 = std::max(bx1, x1);
        by0 = std::min(by0, y);
        by1 = std::max(by1, y + 1);
    });
    if (bx0 >= bx1 || by0 >= by1) return;
    float grow = 0;
    for (const auto& op : state_.filterOps) {
        if (op.type == Canvas2D::FilterOp::Type::Blur) grow += std::ceil(op.amount * 3);
        if (op.type == Canvas2D::FilterOp::Type::DropShadow) {
            grow += std::ceil(op.amount * 1.5f) + std::ceil(std::max(std::fabs(op.dx), std::fabs(op.dy)));
        }
    }
    const int pad = static_cast<int>(std::min(grow, 512.0f));
    Layer layer;
    layer.x0 = std::max(0, bx0 - pad);
    layer.y0 = std::max(0, by0 - pad);
    layer.w = std::min(width_, bx1 + pad) - layer.x0;
    layer.h = std::min(height_, by1 + pad) - layer.y0;
    layer.px.assign(static_cast<size_t>(layer.w) * layer.h * 4, 0.0f);
    float src[4] = {0, 0, 0, 0};
    spans([&](int y, int x0, int x1, const float* cov) {
        for (int x = x0; x < x1; x++) {
            const float c = cov[x - x0];
            if (c <= 0) continue;
            paint.shade(x, y, src);
            float* p = layer.at(x, y);
            for (int k = 0; k < 4; k++) p[k] = src[k] * c;
        }
    });
    applyFilters(layer, state_.filterOps);

    const CompositeOp op = state_.compositeOp;
    const ClipMask* clip = state_.clip.get();
    auto put = [&](int x, int y, const float* rgba) {
        if (x < 0 || y < 0 || x >= width_ || y >= height_ || rgba[3] <= 0) return;
        const size_t i = static_cast<size_t>(y) * width_ + x;
        const float c = clip ? clip->coverage[i] / 255.0f : 1.0f;
        if (c <= 0) return;
        Canvas2D::compositePixel(pixels_.data() + i * 4, rgba, c, op);
    };

    // The shadow: the layer's alpha, blurred (sigma is half of shadowBlur),
    // moved by the offsets (which no transform changes) and coloured
    const bool shadow = state_.shadowColor.a > 0 && op != CompositeOp::Copy &&
                        (state_.shadowBlur > 0 || state_.shadowOffsetX != 0 || state_.shadowOffsetY != 0);
    if (shadow) {
        const float sigma = state_.shadowBlur / 2;
        const int spread = blurReach(sigma);
        const int sw = layer.w + 2 * spread, sh = layer.h + 2 * spread;
        std::vector<float> alpha(static_cast<size_t>(sw) * sh, 0.0f);
        for (int y = 0; y < layer.h; y++) {
            for (int x = 0; x < layer.w; x++) {
                alpha[static_cast<size_t>(y + spread) * sw + x + spread] = layer.px[(static_cast<size_t>(y) * layer.w + x) * 4 + 3];
            }
        }
        gaussianBlur(alpha, sw, sh, 1, sigma);
        const int ox = shadowOffset(state_.shadowOffsetX) + layer.x0 - spread;
        const int oy = shadowOffset(state_.shadowOffsetY) + layer.y0 - spread;
        const float ca = state_.shadowColor.a / 255.0f;
        const float color[4] = {state_.shadowColor.r / 255.0f * ca, state_.shadowColor.g / 255.0f * ca,
                                state_.shadowColor.b / 255.0f * ca, ca};
        for (int y = 0; y < sh; y++) {
            for (int x = 0; x < sw; x++) {
                const float a = alpha[static_cast<size_t>(y) * sw + x];
                if (a <= 0.0005f) continue;
                const float rgba[4] = {color[0] * a, color[1] * a, color[2] * a, color[3] * a};
                put(x + ox, y + oy, rgba);
            }
        }
    }
    if (Canvas2D::compositeIsUnbounded(op)) {
        // What the shape does not cover is composited with transparent black
        const float none[4] = {0, 0, 0, 0};
        for (int y = 0; y < height_; y++) {
            for (int x = 0; x < width_; x++) {
                const size_t i = static_cast<size_t>(y) * width_ + x;
                const float c = clip ? clip->coverage[i] / 255.0f : 1.0f;
                if (c <= 0) continue;
                const bool inside = x >= layer.x0 && y >= layer.y0 && x < layer.x0 + layer.w && y < layer.y0 + layer.h;
                compositeClipped(pixels_.data() + i * 4, inside ? layer.at(x, y) : none, 1, c, op);
            }
        }
    } else {
        for (int y = 0; y < layer.h; y++) {
            for (int x = 0; x < layer.w; x++) {
                put(x + layer.x0, y + layer.y0, &layer.px[(static_cast<size_t>(y) * layer.w + x) * 4]);
            }
        }
    }
    stayOpaque();
    changed();
}

template <typename Spans>
void CanvasRenderingContext2D::paintCoverage(Spans&& spans, const CanvasFillStyle& style) {
    if (width_ == 0 || height_ == 0 || !state_.transform.invertible()) return;
    if (needsLayer()) {
        paintLayered(spans, style);
        return;
    }
    const CompositeOp op = state_.compositeOp;
    const bool unbounded = Canvas2D::compositeIsUnbounded(op);
    Canvas2D::Paint paint(style, state_.transform.inverse(), state_.globalAlpha);
    if (paint.paintsNothing() && !unbounded) return;
    const ClipMask* clip = state_.clip.get();
    float src[4] = {0, 0, 0, 0};

    if (!unbounded) {
        spans([&](int y, int x0, int x1, const float* cov) {
            uint8_t* row = pixels_.data() + static_cast<size_t>(y) * width_ * 4;
            const uint8_t* clipRow = clip ? clip->coverage.data() + static_cast<size_t>(y) * width_ : nullptr;
            for (int x = x0; x < x1; x++) {
                float c = cov[x - x0];
                if (clipRow) c *= clipRow[x] / 255.0f;
                if (c <= 0) continue;
                paint.shade(x, y, src);
                Canvas2D::compositePixel(row + x * 4, src, c, op);
            }
        });
    } else {
        // Pixels outside the shape are composited with transparent black too
        std::vector<float> coverage(static_cast<size_t>(width_) * height_, 0.0f);
        spans([&](int y, int x0, int x1, const float* cov) {
            std::copy(cov, cov + (x1 - x0), coverage.begin() + static_cast<size_t>(y) * width_ + x0);
        });
        for (int y = 0; y < height_; y++) {
            for (int x = 0; x < width_; x++) {
                size_t i = static_cast<size_t>(y) * width_ + x;
                float clipCov = clip ? clip->coverage[i] / 255.0f : 1.0f;
                if (clipCov <= 0) continue;
                float c = coverage[i];
                if (c > 0 && !paint.paintsNothing()) {
                    paint.shade(x, y, src);
                } else {
                    src[0] = src[1] = src[2] = src[3] = 0;
                }
                compositeClipped(pixels_.data() + i * 4, src, c, clipCov, op);
            }
        }
    }
    stayOpaque();
    changed();
}

void CanvasRenderingContext2D::stayOpaque() {
    if (!opaque_) return;
    switch (state_.compositeOp) {
        case CompositeOp::SourceIn: case CompositeOp::SourceOut: case CompositeOp::DestinationIn: case CompositeOp::DestinationOut:
        case CompositeOp::DestinationAtop: case CompositeOp::Copy: case CompositeOp::Xor:
            for (size_t i = 3; i < pixels_.size(); i += 4) pixels_[i] = 255;
            break;
        default: break;  // the others never lower the alpha
    }
}

void CanvasRenderingContext2D::paintPath(const FlatPath& path, FillRule rule,
                                         const CanvasFillStyle& style) {
    paintCoverage([&](auto&& fn) { Canvas2D::rasterize(path, rule, width_, height_, fn); }, style);
}

bool CanvasRenderingContext2D::deviceRect(float x, float y, float w, float h, float out[4]) const {
    const CanvasMatrix& m = state_.transform;
    if (m.b != 0 || m.c != 0 || !m.isFinite()) return false;
    m.map(x, y, out[0], out[1]);
    m.map(x + w, y + h, out[2], out[3]);
    return true;
}

void CanvasRenderingContext2D::strokePath(const FlatPath& path) {
    const CanvasMatrix& m = state_.transform;
    if (!m.invertible()) return;
    // The stroke is computed in user space, then transformed
    FlatPath user = path.transformed(m.inverse());
    FlatPath outline = Canvas2D::strokeOutline(user, state_.lineWidth, state_.lineCap, state_.lineJoin,
                                               state_.miterLimit, state_.lineDash, state_.lineDashOffset,
                                               0.025f / std::max(m.scaleFactor(), 1e-6f));
    paintPath(outline.transformed(m), FillRule::NonZero, state_.strokeStyle);
}

void CanvasRenderingContext2D::fill(FillRule rule) {
    paintPath(*currentPath_, rule, state_.fillStyle);
}

void CanvasRenderingContext2D::fill(const Path2D& path, FillRule rule) {
    FlatPath flat;
    PathBuilder(flat).addPath2D(state_.transform, path);
    paintPath(flat, rule, state_.fillStyle);
}

void CanvasRenderingContext2D::stroke() {
    strokePath(*currentPath_);
}

void CanvasRenderingContext2D::stroke(const Path2D& path) {
    FlatPath flat;
    PathBuilder(flat).addPath2D(state_.transform, path);
    strokePath(flat);
}

void CanvasRenderingContext2D::clip(FillRule rule) {
    auto mask = std::make_shared<ClipMask>();
    mask->width = width_;
    mask->height = height_;
    mask->coverage.assign(static_cast<size_t>(width_) * height_, 0);
    const ClipMask* previous = state_.clip.get();
    Canvas2D::rasterize(*currentPath_, rule, width_, height_, [&](int y, int x0, int x1, const float* cov) {
        for (int x = x0; x < x1; x++) {
            size_t i = static_cast<size_t>(y) * width_ + x;
            float c = cov[x - x0];
            if (previous) c *= previous->coverage[i] / 255.0f;
            mask->coverage[i] = static_cast<uint8_t>(c * 255.0f + 0.5f);
        }
    });
    state_.clip = std::move(mask);
}

void CanvasRenderingContext2D::clip(const Path2D& path, FillRule rule) {
    FlatPath saved = *currentPath_;
    *currentPath_ = FlatPath();
    PathBuilder(*currentPath_).addPath2D(state_.transform, path);
    clip(rule);
    *currentPath_ = std::move(saved);
}

namespace {
// Winding number of the path around (x, y)
int windingAt(const FlatPath& path, float x, float y) {
    int winding = 0;
    for (const auto& sp : path.subpaths) {
        size_t n = sp.pts.size();
        if (n < 2) continue;
        for (size_t i = 0; i < n; i++) {
            Canvas2D::Pt a = sp.pts[i], b = sp.pts[(i + 1) % n];
            if ((a.y <= y) == (b.y <= y)) continue;
            float cx = a.x + (y - a.y) * (b.x - a.x) / (b.y - a.y);
            if (cx > x) winding += a.y < b.y ? 1 : -1;
        }
    }
    return winding;
}
} // namespace

bool CanvasRenderingContext2D::isPointInPath(float x, float y, FillRule rule) {
    if (!allFinite({x, y})) return false;
    int w = windingAt(*currentPath_, x, y);
    return rule == FillRule::NonZero ? w != 0 : (w & 1) != 0;
}

bool CanvasRenderingContext2D::isPointInStroke(float x, float y) {
    const CanvasMatrix& m = state_.transform;
    if (!allFinite({x, y}) || !m.invertible()) return false;
    FlatPath outline = Canvas2D::strokeOutline(currentPath_->transformed(m.inverse()), state_.lineWidth,
                                               state_.lineCap, state_.lineJoin, state_.miterLimit,
                                               state_.lineDash, state_.lineDashOffset, 0.1f);
    return windingAt(outline.transformed(m), x, y) != 0;
}

bool CanvasRenderingContext2D::isPointInPath(const Path2D& path, float x, float y, FillRule rule) {
    if (!allFinite({x, y})) return false;
    FlatPath flat;
    PathBuilder(flat).addPath2D(state_.transform, path);
    int w = windingAt(flat, x, y);
    return rule == FillRule::NonZero ? w != 0 : (w & 1) != 0;
}

bool CanvasRenderingContext2D::isPointInStroke(const Path2D& path, float x, float y) {
    const CanvasMatrix& m = state_.transform;
    if (!allFinite({x, y}) || !m.invertible()) return false;
    FlatPath flat;
    PathBuilder(flat).addPath2D(m, path);
    FlatPath outline = Canvas2D::strokeOutline(flat.transformed(m.inverse()), state_.lineWidth,
                                               state_.lineCap, state_.lineJoin, state_.miterLimit,
                                               state_.lineDash, state_.lineDashOffset, 0.1f);
    return windingAt(outline.transformed(m), x, y) != 0;
}

// ==================================================================
// Rectangles
// ==================================================================

void CanvasRenderingContext2D::clearRect(float x, float y, float w, float h) {
    if (!allFinite({x, y, w, h}) || width_ == 0 || height_ == 0) return;
    const ClipMask* clip = state_.clip.get();
    auto clear = [&](int py, int x0, int x1, const float* cov) {
        uint8_t* row = pixels_.data() + static_cast<size_t>(py) * width_ * 4;
        for (int px = x0; px < x1; px++) {
            float c = cov[px - x0];
            if (clip) c *= clip->coverage[static_cast<size_t>(py) * width_ + px] / 255.0f;
            if (c <= 0) continue;
            uint8_t* p = row + px * 4;
            if (c >= 0.999f) {
                p[0] = p[1] = p[2] = p[3] = 0;
            } else {
                for (int k = 0; k < 4; k++) p[k] = static_cast<uint8_t>(p[k] * (1 - c) + 0.5f);
            }
            if (opaque_) p[3] = 255;
        }
    };
    float r[4];
    if (deviceRect(x, y, w, h, r)) {
        Canvas2D::rectSpans(r[0], r[1], r[2], r[3], width_, height_, clear);
    } else {
        FlatPath path;
        PathBuilder(path).rect(state_.transform, x, y, w, h);
        Canvas2D::rasterize(path, FillRule::NonZero, width_, height_, clear);
    }
    changed();
}

void CanvasRenderingContext2D::fillRect(float x, float y, float w, float h) {
    if (!allFinite({x, y, w, h}) || w == 0 || h == 0) return;
    float r[4];
    if (deviceRect(x, y, w, h, r)) {
        paintCoverage([&](auto&& fn) { Canvas2D::rectSpans(r[0], r[1], r[2], r[3], width_, height_, fn); },
                      state_.fillStyle);
        return;
    }
    FlatPath path;
    PathBuilder(path).rect(state_.transform, x, y, w, h);
    paintPath(path, FillRule::NonZero, state_.fillStyle);
}

void CanvasRenderingContext2D::strokeRect(float x, float y, float w, float h) {
    if (!allFinite({x, y, w, h})) return;
    FlatPath path;
    PathBuilder builder(path);
    if (w == 0 && h == 0) return;
    if (w == 0 || h == 0) {
        // A zero-width rectangle strokes as a line
        builder.moveTo(state_.transform, x, y);
        builder.lineTo(state_.transform, x + w, y + h);
    } else {
        builder.rect(state_.transform, x, y, w, h);
    }
    strokePath(path);
}

// ==================================================================
// Images
// ==================================================================

void CanvasRenderingContext2D::drawImage(const CanvasImage& image, float dx, float dy) {
    drawImage(image, 0, 0, static_cast<float>(image.width), static_cast<float>(image.height),
              dx, dy, static_cast<float>(image.width), static_cast<float>(image.height));
}

void CanvasRenderingContext2D::drawImage(const CanvasImage& image, float dx, float dy,
                                         float dw, float dh) {
    drawImage(image, 0, 0, static_cast<float>(image.width), static_cast<float>(image.height),
              dx, dy, dw, dh);
}

void CanvasRenderingContext2D::drawImage(const CanvasImage& image,
                                         float sx, float sy, float sw, float sh,
                                         float dx, float dy, float dw, float dh) {
    if (!allFinite({sx, sy, sw, sh, dx, dy, dw, dh})) return;
    if (image.width <= 0 || image.height <= 0 || sw == 0 || sh == 0 || dw == 0 || dh == 0) return;
    if (sw < 0) { sx += sw; sw = -sw; }
    if (sh < 0) { sy += sh; sh = -sh; }
    if (dw < 0) { dx += dw; dw = -dw; }
    if (dh < 0) { dy += dh; dh = -dh; }
    // The source rectangle is clipped to the image, and the destination with it
    float cx0 = std::max(sx, 0.0f), cy0 = std::max(sy, 0.0f);
    float cx1 = std::min(sx + sw, static_cast<float>(image.width));
    float cy1 = std::min(sy + sh, static_cast<float>(image.height));
    if (cx1 <= cx0 || cy1 <= cy0) return;
    float kx = dw / sw, ky = dh / sh;
    dx += (cx0 - sx) * kx; dy += (cy0 - sy) * ky;
    dw = (cx1 - cx0) * kx; dh = (cy1 - cy0) * ky;
    sx = cx0; sy = cy0; sw = cx1 - cx0; sh = cy1 - cy0;

    CanvasFillStyle style;
    style.type = CanvasFillStyle::Type::Pattern;
    style.pattern.image = std::shared_ptr<const CanvasImage>(&image, [](const CanvasImage*) {});
    style.pattern.repeat = RepeatMode::NoRepeat;
    style.pattern.smooth = state_.imageSmoothing;
    // user space -> image pixels
    style.pattern.transform = CanvasMatrix{sw / dw, 0, 0, sh / dh, sx - dx * sw / dw, sy - dy * sh / dh};
    FlatPath path;
    PathBuilder(path).rect(state_.transform, dx, dy, dw, dh);
    paintPath(path, FillRule::NonZero, style);
}

std::shared_ptr<CanvasImage> CanvasRenderingContext2D::snapshot() const {
    if (snapshot_ && snapshotVersion_ == version_) return snapshot_;
    auto image = std::make_shared<CanvasImage>();
    image->width = width_;
    image->height = height_;
    image->pixels = pixels_;
    snapshot_ = image;
    snapshotVersion_ = version_;
    return image;
}

// ==================================================================
// Pixel manipulation
// ==================================================================

ImageData CanvasRenderingContext2D::createImageData(int width, int height) {
    return ImageData(std::abs(width), std::abs(height));
}

ImageData CanvasRenderingContext2D::getImageData(int sx, int sy, int sw, int sh) {
    if (sw < 0) { sx += sw; sw = -sw; }
    if (sh < 0) { sy += sh; sh = -sh; }
    ImageData data(sw, sh);
    for (int y = 0; y < sh; y++) {
        int cy = sy + y;
        if (cy < 0 || cy >= height_) continue;
        for (int x = 0; x < sw; x++) {
            int cx = sx + x;
            if (cx < 0 || cx >= width_) continue;
            const uint8_t* p = pixels_.data() + (static_cast<size_t>(cy) * width_ + cx) * 4;
            uint8_t* o = data.data.data() + (static_cast<size_t>(y) * sw + x) * 4;
            uint8_t a = p[3];
            if (a == 0) continue;
            for (int k = 0; k < 3; k++) o[k] = static_cast<uint8_t>(std::min(255, (p[k] * 255 + a / 2) / a));
            o[3] = a;
        }
    }
    return data;
}

void CanvasRenderingContext2D::putImageData(const ImageData& data, int dx, int dy) {
    putImageData(data, dx, dy, 0, 0, data.width, data.height);
}

void CanvasRenderingContext2D::putImageData(const ImageData& data, int dx, int dy,
                                            int dirtyX, int dirtyY, int dirtyW, int dirtyH) {
    if (dirtyW < 0) { dirtyX += dirtyW; dirtyW = -dirtyW; }
    if (dirtyH < 0) { dirtyY += dirtyH; dirtyH = -dirtyH; }
    int x0 = std::max(dirtyX, 0), y0 = std::max(dirtyY, 0);
    int x1 = std::min(dirtyX + dirtyW, data.width), y1 = std::min(dirtyY + dirtyH, data.height);
    // Written as is: no transform, alpha, compositing or clip
    for (int y = y0; y < y1; y++) {
        int cy = dy + y;
        if (cy < 0 || cy >= height_) continue;
        for (int x = x0; x < x1; x++) {
            int cx = dx + x;
            if (cx < 0 || cx >= width_) continue;
            const uint8_t* s = data.data.data() + (static_cast<size_t>(y) * data.width + x) * 4;
            uint8_t* p = pixels_.data() + (static_cast<size_t>(cy) * width_ + cx) * 4;
            uint8_t a = s[3];
            for (int k = 0; k < 3; k++) p[k] = static_cast<uint8_t>((s[k] * a + 127) / 255);
            p[3] = opaque_ ? 255 : a;
        }
    }
    changed();
}

// ==================================================================
// Gradient/pattern creation
// ==================================================================

CanvasGradient CanvasRenderingContext2D::createLinearGradient(float x0, float y0, float x1, float y1) {
    CanvasGradient g;
    g.type = CanvasGradient::Type::Linear;
    g.x0 = x0; g.y0 = y0; g.x1 = x1; g.y1 = y1;
    return g;
}

CanvasGradient CanvasRenderingContext2D::createRadialGradient(float x0, float y0, float r0,
                                                              float x1, float y1, float r1) {
    CanvasGradient g;
    g.type = CanvasGradient::Type::Radial;
    g.x0 = x0; g.y0 = y0; g.r0 = r0;
    g.x1 = x1; g.y1 = y1; g.r1 = r1;
    return g;
}

CanvasGradient CanvasRenderingContext2D::createConicGradient(float startAngle, float x, float y) {
    CanvasGradient g;
    g.type = CanvasGradient::Type::Conic;
    g.x0 = x; g.y0 = y; g.angle = startAngle;
    return g;
}

CanvasPattern CanvasRenderingContext2D::createPattern(std::shared_ptr<const CanvasImage> image,
                                                      RepeatMode repeat) {
    CanvasPattern p;
    p.image = std::move(image);
    p.repeat = repeat;
    return p;
}

} // namespace NXRender
