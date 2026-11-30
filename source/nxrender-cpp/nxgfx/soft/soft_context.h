// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// SoftContext: the GpuContext drawing API on the CPU, for systems without
// OpenGL (NeolyxOS) and for headless rendering and tests.
//
// The public methods use the same names and signatures as GpuContext
// (nxgfx/context.h), so that extracting a common interface later is a
// mechanical change. Drawing goes through the Canvas 2D software rasteriser
// (nxgfx/canvas2d: scanline coverage, exact anti-aliasing, gradients,
// clipping masks); axis-aligned rectangles, the bulk of a web page, take a
// faster direct path.
//
// Pixels are kept premultiplied RGBA8 in the canvas and converted to an
// XRGB8888 Framebuffer (framebuffer.h) in endFrame() for the platform.
// Damage: every draw records the device rectangle it touched; takeDamage()
// hands them to the platform for a partial present.
//
// Text: GpuContext uses FreeType, which NeolyxOS does not have yet. Until a
// FontBackend is plugged in with setTextRenderer(), text is drawn with a
// built-in 5x7 bitmap font (ASCII), scaled to the font size. This keeps a
// page readable on NeolyxOS; it is not the final text path.

#pragma once

#include "framebuffer.h"
#include "nxgfx/color.h"
#include "nxgfx/context.h"  // BlendMode (declarations only, no OpenGL)
#include "nxgfx/primitives.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace NXRender {

class CanvasRenderingContext2D;

class SoftContext {
public:
    using TextureId = uint32_t;
    using IntRect = Soft::IntRect;
    using Framebuffer = Soft::Framebuffer;

    /// Draws text into the context; return the advance width. Set with
    /// setTextRenderer() to replace the built-in bitmap font.
    struct TextRenderer {
        std::function<float(SoftContext&, const std::string&, float x, float y, const Color&, float size)> draw;
        std::function<Size(const std::string&, float size)> measure;
    };

    SoftContext();
    ~SoftContext();
    SoftContext(const SoftContext&) = delete;
    SoftContext& operator=(const SoftContext&) = delete;

    bool init(int width, int height);
    void shutdown();
    /// Resizes the framebuffer (contents are cleared)
    void resize(int width, int height);
    int width() const { return width_; }
    int height() const { return height_; }

    void beginFrame();
    /// Converts what was drawn this frame into the framebuffer
    void endFrame();
    /// No-op: the platform presents framebuffer() itself
    void present() {}

    /// GpuContext semantics (glReadPixels): (x, y) is the bottom-left corner
    /// measured from the bottom of the surface, and rows come bottom row first
    bool readPixels(int x, int y, int width, int height, std::vector<uint8_t>& rgb);

    void setViewport(int x, int y, int width, int height);

    void pushClip(const Rect& rect);
    /// Rounded clip: only pixels inside the rounded rectangle are drawn
    void pushRoundedClip(const Rect& rect, float radius);
    void popClip();

    void pushTransform();
    void popTransform();
    void translate(float x, float y);
    void multiplyTransform(float a, float b, float c, float d, float e, float f);
    void scale(float sx, float sy);
    void rotate(float radians);

    void setBlendMode(BlendMode mode);

    void clear(const Color& color);

    void fillRect(const Rect& rect, const Color& color);
    void strokeRect(const Rect& rect, const Color& color, float lineWidth = 1.0f);
    void fillRoundedRect(const Rect& rect, const Color& color, float radius);
    void fillRoundedRect(const Rect& rect, const Color& color, const CornerRadii& radii);
    void strokeRoundedRect(const Rect& rect, const Color& color, float radius, float lineWidth = 1.0f);
    void fillCircle(float cx, float cy, float radius, const Color& color);
    void strokeCircle(float cx, float cy, float radius, const Color& color, float lineWidth = 1.0f);
    void drawLine(float x1, float y1, float x2, float y2, const Color& color, float lineWidth = 1.0f);
    void fillRectGradient(const Rect& rect, const Color& startColor, const Color& endColor, bool horizontal = true);
    void fillPath(const std::vector<Point>& points, const Color& color);
    void strokePath(const std::vector<Point>& points, const Color& color, float lineWidth = 1.0f, bool closed = false);
    void fillComplexPath(const std::vector<std::vector<Point>>& contours, const Color& color,
                         const std::string& rule = "nonzero");

    /// y is the top of the text line (as GpuContext::drawText)
    void drawText(const std::string& text, float x, float y, const Color& color, float fontSize = 14.0f);
    Size measureText(const std::string& text, float fontSize = 14.0f);
    void setTextRenderer(TextRenderer renderer) { textRenderer_ = std::move(renderer); }

    /// RGBA, unpremultiplied, row-major (as GpuContext::createTexture)
    TextureId createTexture(int width, int height, const uint8_t* pixels);
    void updateTexture(TextureId texture, int width, int height, const uint8_t* pixels);
    void drawTexture(TextureId texture, const Rect& dest);
    void drawTexture(TextureId texture, const Rect& src, const Rect& dest);
    void destroyTexture(TextureId texture);

    /// Offscreen surfaces; draw into one after setRenderTarget(id), back to
    /// the window with setRenderTarget(0); draw it with drawTexture(id, ...)
    TextureId createRenderTarget(int width, int height);
    void setRenderTarget(TextureId target);
    void destroyRenderTarget(TextureId target);

    /// The window surface as XRGB8888, valid until the next resize
    Framebuffer framebuffer() const;
    /// Moves the rectangles changed since the last call into out (clipped to
    /// the surface); a resize or clear() reports the whole surface
    void takeDamage(std::vector<IntRect>& out);

    /// Low-level access for tests and backends
    CanvasRenderingContext2D& canvas() { return *current_; }

private:
    struct Matrix { float a = 1, b = 0, c = 0, d = 1, e = 0, f = 0; };
    struct Clip { IntRect bounds; bool rounded = false; Rect shape; float radius = 0; Matrix m; };
    struct Texture { std::shared_ptr<void> image; std::unique_ptr<CanvasRenderingContext2D> target; };

    int width_ = 0, height_ = 0;
    std::unique_ptr<CanvasRenderingContext2D> window_;
    CanvasRenderingContext2D* current_ = nullptr;
    TextureId currentTarget_ = 0;
    std::vector<uint32_t> fb_;
    std::vector<IntRect> damage_;
    Matrix m_;
    std::vector<Matrix> transformStack_;
    std::vector<Clip> clips_;
    BlendMode blend_ = BlendMode::Normal;
    std::unordered_map<TextureId, Texture> textures_;
    TextureId nextTexture_ = 1;
    TextRenderer textRenderer_;

    IntRect surfaceRect() const;
    IntRect clipBounds() const;
    bool axisAligned() const { return m_.b == 0 && m_.c == 0 && m_.a > 0 && m_.d > 0; }
    IntRect deviceBounds(const Rect& r) const;
    void addDamage(const IntRect& r);
    /// Applies blend mode, clip and transform to the canvas; restore() after
    bool beginDraw();
    void endDraw();
    bool needsMask() const;
    void drawBitmapText(const std::string& text, float x, float y, const Color& color, float size);
    float bitmapAdvance(float size) const;
};

} // namespace NXRender
