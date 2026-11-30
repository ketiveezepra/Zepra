// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "soft_context.h"

#include "bitmap_font.h"
#include "nxgfx/canvas2d/canvas_context.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace NXRender {

using Soft::IntRect;

namespace {

constexpr float kPi = 3.14159265358979f;

CompositeOp compositeFor(BlendMode mode) {
    switch (mode) {
        case BlendMode::Multiply: return CompositeOp::Multiply;
        case BlendMode::Screen: return CompositeOp::Screen;
        case BlendMode::Overlay: return CompositeOp::Overlay;
        case BlendMode::Add: return CompositeOp::Lighter;
        case BlendMode::NoneBlend:
        case BlendMode::Normal:
        default: return CompositeOp::SourceOver;
    }
}

bool nearInt(float v) { return std::fabs(v - std::round(v)) < 1e-3f; }

/// One code point per step, so a multi-byte character draws one box
size_t utf8Next(const std::string& s, size_t i, uint32_t& cp) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    int len = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 1;
    if (i + len > s.size()) len = 1;
    cp = len == 1 ? c : 0xFFFD;
    return i + len;
}

} // namespace

SoftContext::SoftContext() = default;
SoftContext::~SoftContext() = default;

bool SoftContext::init(int width, int height) {
    if (width <= 0 || height <= 0) return false;
    window_ = std::make_unique<CanvasRenderingContext2D>(width, height);
    current_ = window_.get();
    currentTarget_ = 0;
    width_ = width;
    height_ = height;
    fb_.assign(static_cast<size_t>(width) * height, 0);
    damage_.clear();
    addDamage(surfaceRect());
    return true;
}

void SoftContext::shutdown() {
    textures_.clear();
    window_.reset();
    current_ = nullptr;
    fb_.clear();
    width_ = height_ = 0;
}

void SoftContext::resize(int width, int height) {
    if (width <= 0 || height <= 0) return;
    if (width == width_ && height == height_) return;
    bool onWindow = current_ == window_.get();
    window_ = std::make_unique<CanvasRenderingContext2D>(width, height);
    if (onWindow || !current_) {
        current_ = window_.get();
        currentTarget_ = 0;
    }
    width_ = width;
    height_ = height;
    fb_.assign(static_cast<size_t>(width) * height, 0);
    damage_.clear();
    addDamage(surfaceRect());
}

void SoftContext::beginFrame() {
    m_ = Matrix{};
    transformStack_.clear();
    clips_.clear();
    blend_ = BlendMode::Normal;
}

void SoftContext::endFrame() {
    if (!window_) return;
    IntRect dirty;
    for (const auto& r : damage_) dirty = dirty.unite(r);
    dirty = dirty.intersect(surfaceRect());
    if (dirty.empty()) return;
    const uint8_t* src = window_->pixels();
    for (int y = dirty.y; y < dirty.y + dirty.h; y++) {
        const uint8_t* s = src + (static_cast<size_t>(y) * width_ + dirty.x) * 4;
        uint32_t* d = fb_.data() + static_cast<size_t>(y) * width_ + dirty.x;
        for (int x = 0; x < dirty.w; x++, s += 4) {
            // Premultiplied colour is the colour over black: the window is opaque
            d[x] = (static_cast<uint32_t>(s[0]) << 16) | (static_cast<uint32_t>(s[1]) << 8) | s[2];
        }
    }
}

bool SoftContext::readPixels(int x, int y, int width, int height, std::vector<uint8_t>& rgb) {
    if (!current_ || width <= 0 || height <= 0) return false;
    const int sw = current_->width(), sh = current_->height();
    rgb.assign(static_cast<size_t>(width) * height * 3, 0);
    const uint8_t* src = current_->pixels();
    for (int row = 0; row < height; row++) {
        int sy = sh - 1 - (y + row);  // GL rows count from the bottom
        if (sy < 0 || sy >= sh) continue;
        for (int col = 0; col < width; col++) {
            int sx = x + col;
            if (sx < 0 || sx >= sw) continue;
            const uint8_t* p = src + (static_cast<size_t>(sy) * sw + sx) * 4;
            uint8_t* o = rgb.data() + (static_cast<size_t>(row) * width + col) * 3;
            o[0] = p[0];
            o[1] = p[1];
            o[2] = p[2];
        }
    }
    return true;
}

void SoftContext::setViewport(int x, int y, int width, int height) {
    (void)x;
    (void)y;
    resize(width, height);
}

// ---------------------------------------------------------------- state

IntRect SoftContext::surfaceRect() const {
    if (!current_) return {};
    return {0, 0, current_->width(), current_->height()};
}

IntRect SoftContext::clipBounds() const {
    IntRect r = surfaceRect();
    for (const auto& c : clips_) r = r.intersect(c.bounds);
    return r;
}

IntRect SoftContext::deviceBounds(const Rect& r) const {
    float xs[4], ys[4];
    const float px[4] = {r.x, r.x + r.width, r.x, r.x + r.width};
    const float py[4] = {r.y, r.y, r.y + r.height, r.y + r.height};
    for (int i = 0; i < 4; i++) {
        xs[i] = m_.a * px[i] + m_.c * py[i] + m_.e;
        ys[i] = m_.b * px[i] + m_.d * py[i] + m_.f;
    }
    float x0 = *std::min_element(xs, xs + 4), x1 = *std::max_element(xs, xs + 4);
    float y0 = *std::min_element(ys, ys + 4), y1 = *std::max_element(ys, ys + 4);
    if (!std::isfinite(x0) || !std::isfinite(y0) || !std::isfinite(x1) || !std::isfinite(y1)) return {};
    int ix0 = static_cast<int>(std::floor(std::max(x0, -1e6f))), iy0 = static_cast<int>(std::floor(std::max(y0, -1e6f)));
    int ix1 = static_cast<int>(std::ceil(std::min(x1, 1e6f))), iy1 = static_cast<int>(std::ceil(std::min(y1, 1e6f)));
    return {ix0, iy0, ix1 - ix0, iy1 - iy0};
}

void SoftContext::addDamage(const IntRect& r) {
    if (current_ != window_.get()) return;  // offscreen targets reach the window when drawn
    IntRect c = r.intersect({0, 0, width_, height_});
    if (c.empty()) return;
    damage_.push_back(c);
    if (damage_.size() > 256) Soft::mergeDamage(damage_, 64);
}

void SoftContext::takeDamage(std::vector<IntRect>& out) {
    out.clear();
    out.swap(damage_);
}

void SoftContext::pushClip(const Rect& rect) {
    Clip c;
    c.bounds = deviceBounds(rect);
    c.m = m_;
    c.shape = rect;
    // An axis-aligned rectangle clips by its pixel bounds (as GL's scissor
    // does); a rotated one needs a coverage mask (drawn like a rounded clip
    // with radius 0)
    c.rounded = !axisAligned();
    c.radius = 0;
    clips_.push_back(c);
}

void SoftContext::pushRoundedClip(const Rect& rect, float radius) {
    Clip c;
    c.bounds = deviceBounds(rect);
    c.m = m_;
    c.shape = rect;
    c.rounded = true;
    c.radius = std::max(0.0f, radius);
    clips_.push_back(c);
}

void SoftContext::popClip() {
    if (!clips_.empty()) clips_.pop_back();
}

void SoftContext::pushTransform() { transformStack_.push_back(m_); }

void SoftContext::popTransform() {
    if (transformStack_.empty()) return;
    m_ = transformStack_.back();
    transformStack_.pop_back();
}

void SoftContext::multiplyTransform(float a, float b, float c, float d, float e, float f) {
    Matrix o = m_;
    m_.a = o.a * a + o.c * b;
    m_.b = o.b * a + o.d * b;
    m_.c = o.a * c + o.c * d;
    m_.d = o.b * c + o.d * d;
    m_.e = o.a * e + o.c * f + o.e;
    m_.f = o.b * e + o.d * f + o.f;
}

void SoftContext::translate(float x, float y) { multiplyTransform(1, 0, 0, 1, x, y); }
void SoftContext::scale(float sx, float sy) { multiplyTransform(sx, 0, 0, sy, 0, 0); }
void SoftContext::rotate(float radians) {
    float c = std::cos(radians), s = std::sin(radians);
    multiplyTransform(c, s, -s, c, 0, 0);
}

void SoftContext::setBlendMode(BlendMode mode) { blend_ = mode; }

bool SoftContext::needsMask() const {
    for (const auto& c : clips_) {
        if (c.rounded) return true;
    }
    return false;
}

bool SoftContext::beginDraw() {
    if (!current_) return false;
    IntRect bounds = clipBounds();
    if (bounds.empty()) return false;
    current_->save();
    current_->resetTransform();
    current_->setGlobalAlpha(1.0f);
    current_->setGlobalCompositeOperation(compositeFor(blend_));
    if (bounds.x != 0 || bounds.y != 0 || bounds.w != current_->width() || bounds.h != current_->height()) {
        current_->beginPath();
        current_->rect(static_cast<float>(bounds.x), static_cast<float>(bounds.y),
                       static_cast<float>(bounds.w), static_cast<float>(bounds.h));
        current_->clip();
    }
    for (const auto& c : clips_) {
        if (!c.rounded) continue;
        current_->setTransform(c.m.a, c.m.b, c.m.c, c.m.d, c.m.e, c.m.f);
        current_->beginPath();
        if (c.radius > 0) {
            float r = std::min({c.radius, c.shape.width / 2, c.shape.height / 2});
            current_->roundRect(c.shape.x, c.shape.y, c.shape.width, c.shape.height, r, r, r, r);
        } else {
            current_->rect(c.shape.x, c.shape.y, c.shape.width, c.shape.height);
        }
        current_->clip();
    }
    current_->setTransform(m_.a, m_.b, m_.c, m_.d, m_.e, m_.f);
    return true;
}

void SoftContext::endDraw() {
    current_->restore();
}

// ---------------------------------------------------------------- drawing

void SoftContext::clear(const Color& color) {
    if (!current_) return;
    IntRect b = clipBounds();
    if (b.empty()) return;
    current_->save();
    current_->resetTransform();
    current_->setGlobalAlpha(1.0f);
    current_->setGlobalCompositeOperation(CompositeOp::SourceOver);
    current_->clearRect(static_cast<float>(b.x), static_cast<float>(b.y), static_cast<float>(b.w), static_cast<float>(b.h));
    current_->setFillStyle(color);
    current_->fillRect(static_cast<float>(b.x), static_cast<float>(b.y), static_cast<float>(b.w), static_cast<float>(b.h));
    current_->restore();
    addDamage(b);
}

void SoftContext::fillRect(const Rect& rect, const Color& color) {
    if (!current_ || rect.width <= 0 || rect.height <= 0) return;
    IntRect dev = deviceBounds(rect);
    if (axisAligned() && !needsMask()) {
        // Device-space rectangle cut to the clip: no clip mask needed. Edges
        // keep their anti-aliasing because the cut is done in floats.
        IntRect clip = clipBounds();
        float x0 = m_.a * rect.x + m_.e, y0 = m_.d * rect.y + m_.f;
        float x1 = m_.a * (rect.x + rect.width) + m_.e, y1 = m_.d * (rect.y + rect.height) + m_.f;
        x0 = std::max(x0, static_cast<float>(clip.x));
        y0 = std::max(y0, static_cast<float>(clip.y));
        x1 = std::min(x1, static_cast<float>(clip.x + clip.w));
        y1 = std::min(y1, static_cast<float>(clip.y + clip.h));
        if (x1 <= x0 || y1 <= y0) return;
        current_->save();
        current_->resetTransform();
        current_->setGlobalAlpha(1.0f);
        current_->setGlobalCompositeOperation(compositeFor(blend_));
        if (blend_ == BlendMode::NoneBlend && nearInt(x0) && nearInt(y0) && nearInt(x1) && nearInt(y1)) {
            current_->clearRect(x0, y0, x1 - x0, y1 - y0);
        }
        current_->setFillStyle(color);
        current_->fillRect(x0, y0, x1 - x0, y1 - y0);
        current_->restore();
        addDamage(dev.intersect(clip));
        return;
    }
    if (!beginDraw()) return;
    current_->setFillStyle(color);
    current_->fillRect(rect.x, rect.y, rect.width, rect.height);
    endDraw();
    addDamage(dev.intersect(clipBounds()));
}

void SoftContext::strokeRect(const Rect& rect, const Color& color, float lineWidth) {
    if (!beginDraw()) return;
    current_->setStrokeStyle(color);
    current_->setLineWidth(lineWidth);
    current_->strokeRect(rect.x, rect.y, rect.width, rect.height);
    endDraw();
    float h = lineWidth / 2 + 1;
    addDamage(deviceBounds(Rect(rect.x - h, rect.y - h, rect.width + 2 * h, rect.height + 2 * h)).intersect(clipBounds()));
}

void SoftContext::fillRoundedRect(const Rect& rect, const Color& color, float radius) {
    fillRoundedRect(rect, color, CornerRadii{radius, radius, radius, radius});
}

void SoftContext::fillRoundedRect(const Rect& rect, const Color& color, const CornerRadii& radii) {
    if (rect.width <= 0 || rect.height <= 0) return;
    if (radii.topLeft <= 0 && radii.topRight <= 0 && radii.bottomRight <= 0 && radii.bottomLeft <= 0) {
        fillRect(rect, color);
        return;
    }
    if (!beginDraw()) return;
    current_->setFillStyle(color);
    current_->beginPath();
    current_->roundRect(rect.x, rect.y, rect.width, rect.height,
                        radii.topLeft, radii.topRight, radii.bottomRight, radii.bottomLeft);
    current_->fill();
    endDraw();
    addDamage(deviceBounds(rect).intersect(clipBounds()));
}

void SoftContext::strokeRoundedRect(const Rect& rect, const Color& color, float radius, float lineWidth) {
    if (!beginDraw()) return;
    current_->setStrokeStyle(color);
    current_->setLineWidth(lineWidth);
    current_->beginPath();
    current_->roundRect(rect.x, rect.y, rect.width, rect.height, radius, radius, radius, radius);
    current_->stroke();
    endDraw();
    float h = lineWidth / 2 + 1;
    addDamage(deviceBounds(Rect(rect.x - h, rect.y - h, rect.width + 2 * h, rect.height + 2 * h)).intersect(clipBounds()));
}

void SoftContext::fillCircle(float cx, float cy, float radius, const Color& color) {
    if (radius <= 0 || !beginDraw()) return;
    current_->setFillStyle(color);
    current_->beginPath();
    current_->arc(cx, cy, radius, 0, 2 * kPi);
    current_->fill();
    endDraw();
    addDamage(deviceBounds(Rect(cx - radius, cy - radius, 2 * radius, 2 * radius)).intersect(clipBounds()));
}

void SoftContext::strokeCircle(float cx, float cy, float radius, const Color& color, float lineWidth) {
    if (radius <= 0 || !beginDraw()) return;
    current_->setStrokeStyle(color);
    current_->setLineWidth(lineWidth);
    current_->beginPath();
    current_->arc(cx, cy, radius, 0, 2 * kPi);
    current_->stroke();
    endDraw();
    float r = radius + lineWidth / 2 + 1;
    addDamage(deviceBounds(Rect(cx - r, cy - r, 2 * r, 2 * r)).intersect(clipBounds()));
}

void SoftContext::drawLine(float x1, float y1, float x2, float y2, const Color& color, float lineWidth) {
    if (!beginDraw()) return;
    current_->setStrokeStyle(color);
    current_->setLineWidth(lineWidth);
    current_->beginPath();
    current_->moveTo(x1, y1);
    current_->lineTo(x2, y2);
    current_->stroke();
    endDraw();
    float h = lineWidth / 2 + 1;
    addDamage(deviceBounds(Rect(std::min(x1, x2) - h, std::min(y1, y2) - h,
                                std::fabs(x2 - x1) + 2 * h, std::fabs(y2 - y1) + 2 * h)).intersect(clipBounds()));
}

void SoftContext::fillRectGradient(const Rect& rect, const Color& startColor, const Color& endColor, bool horizontal) {
    if (rect.width <= 0 || rect.height <= 0 || !beginDraw()) return;
    CanvasGradient g = horizontal
        ? current_->createLinearGradient(rect.x, rect.y, rect.x + rect.width, rect.y)
        : current_->createLinearGradient(rect.x, rect.y, rect.x, rect.y + rect.height);
    g.addColorStop(0.0f, startColor);
    g.addColorStop(1.0f, endColor);
    current_->setFillStyle(g);
    current_->fillRect(rect.x, rect.y, rect.width, rect.height);
    endDraw();
    addDamage(deviceBounds(rect).intersect(clipBounds()));
}

void SoftContext::fillPath(const std::vector<Point>& points, const Color& color) {
    if (points.size() < 3) return;
    fillComplexPath({points}, color, "nonzero");
}

void SoftContext::strokePath(const std::vector<Point>& points, const Color& color, float lineWidth, bool closed) {
    if (points.size() < 2 || !beginDraw()) return;
    current_->setStrokeStyle(color);
    current_->setLineWidth(lineWidth);
    current_->beginPath();
    current_->moveTo(points[0].x, points[0].y);
    float x0 = points[0].x, y0 = points[0].y, x1 = x0, y1 = y0;
    for (size_t i = 1; i < points.size(); i++) {
        current_->lineTo(points[i].x, points[i].y);
        x0 = std::min(x0, points[i].x); y0 = std::min(y0, points[i].y);
        x1 = std::max(x1, points[i].x); y1 = std::max(y1, points[i].y);
    }
    if (closed) current_->closePath();
    current_->stroke();
    endDraw();
    float h = lineWidth / 2 + 1;
    addDamage(deviceBounds(Rect(x0 - h, y0 - h, x1 - x0 + 2 * h, y1 - y0 + 2 * h)).intersect(clipBounds()));
}

void SoftContext::fillComplexPath(const std::vector<std::vector<Point>>& contours, const Color& color,
                                  const std::string& rule) {
    if (contours.empty() || !beginDraw()) return;
    current_->setFillStyle(color);
    current_->beginPath();
    bool any = false;
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    for (const auto& c : contours) {
        if (c.size() < 3) continue;
        current_->moveTo(c[0].x, c[0].y);
        for (size_t i = 1; i < c.size(); i++) current_->lineTo(c[i].x, c[i].y);
        current_->closePath();
        for (const auto& p : c) {
            if (!any) { x0 = x1 = p.x; y0 = y1 = p.y; any = true; }
            x0 = std::min(x0, p.x); y0 = std::min(y0, p.y);
            x1 = std::max(x1, p.x); y1 = std::max(y1, p.y);
        }
    }
    if (any) current_->fill(rule == "evenodd" ? FillRule::EvenOdd : FillRule::NonZero);
    endDraw();
    if (any) addDamage(deviceBounds(Rect(x0 - 1, y0 - 1, x1 - x0 + 2, y1 - y0 + 2)).intersect(clipBounds()));
}

// ---------------------------------------------------------------- text

float SoftContext::bitmapAdvance(float size) const {
    // A cell is 8 rows high; the font size maps to the cell height
    float px = std::max(1.0f, std::round(size / Soft::kCellHeight));
    return px * Soft::kCellWidth;
}

void SoftContext::drawBitmapText(const std::string& text, float x, float y, const Color& color, float size) {
    if (!current_ || text.empty()) return;
    const float px = std::max(1.0f, std::round(size / Soft::kCellHeight));
    // Centre the 8-row cell in the line box of `size` pixels
    const float top = y + std::max(0.0f, (size - px * Soft::kCellHeight) / 2);
    const bool fast = axisAligned() && !needsMask();
    const IntRect clip = clipBounds();
    if (clip.empty()) return;

    float penX = x;
    float minX = x, maxX = x;
    if (fast) {
        current_->save();
        current_->resetTransform();
        current_->setGlobalAlpha(1.0f);
        current_->setGlobalCompositeOperation(compositeFor(blend_));
        current_->setFillStyle(color);
    } else if (!beginDraw()) {
        return;
    } else {
        current_->setFillStyle(color);
    }
    for (size_t i = 0; i < text.size();) {
        uint32_t cp;
        i = utf8Next(text, i, cp);
        const uint8_t* glyph = Soft::bitmapGlyph(cp < 0x80 ? static_cast<unsigned char>(cp) : 0x01);
        for (int col = 0; col < Soft::kGlyphCols; col++) {
            uint8_t bits = glyph[col];
            for (int row = 0; row < Soft::kGlyphRows; row++) {
                if (!(bits & (1u << row))) continue;
                float gx = penX + col * px, gy = top + row * px;
                if (fast) {
                    float dx0 = m_.a * gx + m_.e, dy0 = m_.d * gy + m_.f;
                    float dx1 = dx0 + m_.a * px, dy1 = dy0 + m_.d * px;
                    dx0 = std::max(dx0, static_cast<float>(clip.x));
                    dy0 = std::max(dy0, static_cast<float>(clip.y));
                    dx1 = std::min(dx1, static_cast<float>(clip.x + clip.w));
                    dy1 = std::min(dy1, static_cast<float>(clip.y + clip.h));
                    if (dx1 > dx0 && dy1 > dy0) current_->fillRect(dx0, dy0, dx1 - dx0, dy1 - dy0);
                } else {
                    current_->fillRect(gx, gy, px, px);
                }
            }
        }
        penX += px * Soft::kCellWidth;
        maxX = penX;
    }
    if (fast) current_->restore(); else endDraw();
    addDamage(deviceBounds(Rect(minX, top, maxX - minX, px * Soft::kCellHeight)).intersect(clip));
}

void SoftContext::drawText(const std::string& text, float x, float y, const Color& color, float fontSize) {
    if (textRenderer_.draw) {
        textRenderer_.draw(*this, text, x, y, color, fontSize);
        return;
    }
    drawBitmapText(text, x, y, color, fontSize);
}

Size SoftContext::measureText(const std::string& text, float fontSize) {
    if (textRenderer_.measure) return textRenderer_.measure(text, fontSize);
    size_t count = 0;
    for (size_t i = 0; i < text.size(); count++) {
        uint32_t cp;
        i = utf8Next(text, i, cp);
    }
    return Size(bitmapAdvance(fontSize) * static_cast<float>(count), fontSize);
}

// ---------------------------------------------------------------- textures

namespace {
std::shared_ptr<CanvasImage> imageFromRgba(int width, int height, const uint8_t* pixels) {
    auto img = std::make_shared<CanvasImage>();
    img->width = width;
    img->height = height;
    img->pixels.assign(static_cast<size_t>(width) * height * 4, 0);
    if (!pixels) return img;
    for (size_t i = 0; i < img->pixels.size(); i += 4) {
        uint8_t a = pixels[i + 3];
        img->pixels[i + 0] = static_cast<uint8_t>((pixels[i + 0] * a + 127) / 255);
        img->pixels[i + 1] = static_cast<uint8_t>((pixels[i + 1] * a + 127) / 255);
        img->pixels[i + 2] = static_cast<uint8_t>((pixels[i + 2] * a + 127) / 255);
        img->pixels[i + 3] = a;
    }
    return img;
}
}

SoftContext::TextureId SoftContext::createTexture(int width, int height, const uint8_t* pixels) {
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384) return 0;
    TextureId id = nextTexture_++;
    textures_[id].image = imageFromRgba(width, height, pixels);
    return id;
}

void SoftContext::updateTexture(TextureId texture, int width, int height, const uint8_t* pixels) {
    auto it = textures_.find(texture);
    if (it == textures_.end() || it->second.target || width <= 0 || height <= 0) return;
    it->second.image = imageFromRgba(width, height, pixels);
}

void SoftContext::drawTexture(TextureId texture, const Rect& dest) {
    auto it = textures_.find(texture);
    if (it == textures_.end()) return;
    int w = 0, h = 0;
    if (it->second.target) {
        w = it->second.target->width();
        h = it->second.target->height();
    } else {
        auto* img = static_cast<CanvasImage*>(it->second.image.get());
        w = img->width;
        h = img->height;
    }
    drawTexture(texture, Rect(0, 0, static_cast<float>(w), static_cast<float>(h)), dest);
}

void SoftContext::drawTexture(TextureId texture, const Rect& src, const Rect& dest) {
    auto it = textures_.find(texture);
    if (it == textures_.end() || dest.width <= 0 || dest.height <= 0) return;
    std::shared_ptr<CanvasImage> snap;
    const CanvasImage* img = nullptr;
    if (it->second.target) {
        if (it->second.target.get() == current_) return;  // drawing a surface into itself
        snap = it->second.target->snapshot();
        img = snap.get();
    } else {
        img = static_cast<const CanvasImage*>(it->second.image.get());
    }
    if (!beginDraw()) return;
    current_->drawImage(*img, src.x, src.y, src.width, src.height, dest.x, dest.y, dest.width, dest.height);
    endDraw();
    addDamage(deviceBounds(dest).intersect(clipBounds()));
}

void SoftContext::destroyTexture(TextureId texture) {
    auto it = textures_.find(texture);
    if (it == textures_.end()) return;
    if (it->second.target && it->second.target.get() == current_) {
        current_ = window_.get();
        currentTarget_ = 0;
    }
    textures_.erase(it);
}

SoftContext::TextureId SoftContext::createRenderTarget(int width, int height) {
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384) return 0;
    TextureId id = nextTexture_++;
    textures_[id].target = std::make_unique<CanvasRenderingContext2D>(width, height);
    return id;
}

void SoftContext::setRenderTarget(TextureId target) {
    if (target == 0) {
        current_ = window_.get();
        currentTarget_ = 0;
        return;
    }
    auto it = textures_.find(target);
    if (it == textures_.end() || !it->second.target) return;
    current_ = it->second.target.get();
    currentTarget_ = target;
}

void SoftContext::destroyRenderTarget(TextureId target) { destroyTexture(target); }

Soft::Framebuffer SoftContext::framebuffer() const {
    Soft::Framebuffer fb;
    fb.pixels = fb_.data();
    fb.width = width_;
    fb.height = height_;
    fb.strideBytes = width_ * 4;
    return fb;
}

// ---------------------------------------------------------------- framebuffer helpers

namespace Soft {

void mergeDamage(std::vector<IntRect>& rects, size_t maxCount) {
    rects.erase(std::remove_if(rects.begin(), rects.end(), [](const IntRect& r) { return r.empty(); }), rects.end());
    if (maxCount == 0) { rects.clear(); return; }
    while (rects.size() > maxCount) {
        size_t bi = 0, bj = 1;
        long long best = -1;
        for (size_t i = 0; i < rects.size(); i++) {
            for (size_t j = i + 1; j < rects.size(); j++) {
                long long cost = rects[i].unite(rects[j]).area() - rects[i].area() - rects[j].area();
                if (best < 0 || cost < best) { best = cost; bi = i; bj = j; }
            }
        }
        rects[bi] = rects[bi].unite(rects[bj]);
        rects.erase(rects.begin() + static_cast<long>(bj));
    }
}

bool writePpm(const Framebuffer& fb, const char* path) {
    if (!fb.pixels || fb.width <= 0 || fb.height <= 0) return false;
    std::FILE* f = std::fopen(path, "wb");
    if (!f) return false;
    std::fprintf(f, "P6\n%d %d\n255\n", fb.width, fb.height);
    std::vector<uint8_t> row(static_cast<size_t>(fb.width) * 3);
    bool ok = true;
    for (int y = 0; y < fb.height && ok; y++) {
        for (int x = 0; x < fb.width; x++) {
            uint32_t p = fb.at(x, y);
            row[x * 3 + 0] = redOf(p);
            row[x * 3 + 1] = greenOf(p);
            row[x * 3 + 2] = blueOf(p);
        }
        ok = std::fwrite(row.data(), 1, row.size(), f) == row.size();
    }
    return (std::fclose(f) == 0) && ok;
}

} // namespace Soft

} // namespace NXRender
