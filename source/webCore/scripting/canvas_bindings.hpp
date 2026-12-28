// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file canvas_bindings.hpp
 * @brief <canvas> for page scripts: HTMLCanvasElement's members,
 *        OffscreenCanvas, ImageData, ImageBitmap and the "bitmaprenderer"
 *        context; getContext("2d") backed by NXRender's Canvas 2D context
 *        (canvas2d_bindings.cpp) and getContext("webgl"/"webgl2") backed by
 *        its WebGL context (webgl_bindings.cpp).
 */

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "heap/roots.hpp"

namespace NXRender { class CanvasRenderingContext2D; class WebGLRenderingContext; struct CanvasImage; struct ImageData; }
namespace Zepra::Runtime { class Function; class Object; class Value; class VM; }
namespace Zepra::Builtins { class TypedArrayObject; enum class TypedArrayType : uint8_t; }

namespace Zepra::WebCore {

class DOMElement;
class DOMNode;

/// The bitmap of one <canvas> element or OffscreenCanvas and the page's
/// context object for it, created by the first getContext() for its kind
struct CanvasSurface {
    CanvasSurface();
    ~CanvasSurface();
    enum class Kind { None, TwoD, WebGL, WebGL2, Bitmap } kind = Kind::None;
    std::shared_ptr<NXRender::CanvasRenderingContext2D> context2d;  // shared with jsContext ("2d", "bitmaprenderer")
    std::unique_ptr<NXRender::WebGLRenderingContext> webgl;
    Zepra::Runtime::Object* jsContext = nullptr;  // kept by the canvas's script object
    // Owned by whoever paints the canvas: its texture and the bitmap version it holds
    uint32_t textureId = 0;
    uint64_t textureVersion = 0;
};

/// An image a script draws or uploads: RGBA bytes, straight alpha, top row first
struct ImagePixels {
    int width = 0, height = 0;
    std::vector<uint8_t> rgba;
    bool bitmap = false;       // an ImageBitmap's: WebGL uploads it as it was made ...
    bool premultiply = false;  // ... with its alpha multiplied in, or not
};

/// Decodes an image file: PNG, JPEG, GIF (first frame), BMP, WebP or SVG (at its own size).
/// Null when it is none of them, broken, or too large (image_loading.cpp)
std::shared_ptr<const ImagePixels> decodeImage(const std::string& file);

/// The canvases of one page (one per ScriptContext)
class CanvasRegistry {
public:
    /// Puts Path2D on the global and window objects
    CanvasRegistry(Zepra::Runtime::VM* vm, Zepra::Runtime::Object* window);
    ~CanvasRegistry();
    CanvasRegistry(const CanvasRegistry&) = delete;
    CanvasRegistry& operator=(const CanvasRegistry&) = delete;

    /// Puts width, height, getContext(), toDataURL() and toBlob() on HTMLCanvasElement.prototype
    void installElement(Zepra::Runtime::Object* prototype);
    /// After the width or height attribute of a canvas changed
    void attributeChanged(DOMElement* canvas, const std::string& name);

    /// The surface of a canvas whose context was created, else null
    CanvasSurface* find(const DOMElement* canvas);
    /// The node goes away, or no script can reach it any more: its bitmap goes too
    void forget(const DOMNode* canvas);
    /// Gives back the textures of forgotten canvases (whoever paints calls it)
    void releaseTextures();
    /// Called with each texture still held when the registry goes away
    void setTextureReleaser(std::function<void(uint32_t)> releaser) { releaseTexture_ = std::move(releaser); }

    /// The pixels of an image source (an ImageData, a canvas, an <img>): false when `source`
    /// is none of them, an empty size for an image that has not loaded
    bool pixelsOf(const Zepra::Runtime::Value& source, ImagePixels& out);
    /// Reads the image a script loaded into an <img> wrapper (null until it has loaded);
    /// false for anything else
    using ImageReader = std::function<bool(Zepra::Runtime::Object* wrapper, std::shared_ptr<const ImagePixels>& out)>;
    void setImageReader(ImageReader reader) { imageReader_ = std::move(reader); }

    /// width/height attribute as a canvas reads it (a non-negative integer, else the default)
    static int attributeSize(const DOMElement* canvas, const char* name);

    /// A zeroed typed array with the page's prototypes (Uint8ClampedArray for ImageData, ...)
    Zepra::Builtins::TypedArrayObject* newTypedArray(Zepra::Builtins::TypedArrayType type, size_t length);

private:
    Zepra::Runtime::VM* vm_;
    Zepra::Runtime::Object* root_;  // a global object that keeps the context objects alive
    Zepra::Runtime::KeptCells kept_;  // ... and what C++ points to stays, whatever a page does to that object
    std::unordered_map<const DOMNode*, std::unique_ptr<CanvasSurface>> surfaces_;
    std::vector<std::unique_ptr<CanvasSurface>> orphans_;  // of WebGL contexts whose canvas is gone
    std::vector<uint32_t> unusedTextures_;
    std::function<void(uint32_t)> releaseTexture_;
    ImageReader imageReader_;
    /// <img>s drawn into 2D contexts, premultiplied as those want them, while they are loaded
    struct DrawnImage { std::weak_ptr<const ImagePixels> source; std::shared_ptr<NXRender::CanvasImage> image; };
    std::unordered_map<const ImagePixels*, DrawnImage> drawnImages_;
    /// What drawImage() and createPattern() draw; null for what is no image source
    std::shared_ptr<NXRender::CanvasImage> canvasImageOf(const Zepra::Runtime::Value& source);
    /// ImageData, ImageBitmap and createImageBitmap()
    void installImages(Zepra::Runtime::Object* window);
    /// OffscreenCanvas and ImageBitmapRenderingContext
    void installOffscreen(Zepra::Runtime::Object* window);
    /// Path2D, CanvasGradient, CanvasPattern, TextMetrics and the 2D contexts (canvas2d_bindings.cpp)
    void install2D(Zepra::Runtime::Object* window);
    void installContext2D(Zepra::Runtime::Object* prototype);

    /// A new interface object's prototype, with the constructor on the global and window objects
    /// (null: one that throws "Illegal constructor")
    Zepra::Runtime::Object* interfaceOf(Zepra::Runtime::Object* window, const char* name, Zepra::Runtime::Function* constructor);
    /// Whether `source` is a <canvas> or an OffscreenCanvas: its surface (null before getContext()) and size
    bool isCanvas(Zepra::Runtime::Object* source, CanvasSurface*& surface, int& width, int& height);
    /// getContext(type, options) of `canvas`
    Zepra::Runtime::Value contextOf(CanvasSurface& surface, Zepra::Runtime::Object* canvas, int width, int height,
                                    const std::string& type, const Zepra::Runtime::Value& options);
    void resized(CanvasSurface& surface, int width, int height);
    Zepra::Runtime::Object* makeImageData(const NXRender::ImageData& pixels);
    /// The canvas as an image file in a Blob; null when it has no pixels
    Zepra::Runtime::Value blobOf(const Zepra::Runtime::Value& canvas, const Zepra::Runtime::Value& type,
                                 const Zepra::Runtime::Value& quality);
    Zepra::Runtime::Object* createContext2D(CanvasSurface& surface, Zepra::Runtime::Object* canvas, int width, int height,
                                            const Zepra::Runtime::Value& options);

    // WebGL (webgl_bindings.cpp): one prototype per page for each version of the context
    Zepra::Runtime::Object* webglPrototypes_[2] = {nullptr, nullptr};
    Zepra::Runtime::Object* context2dPrototype_ = nullptr;
    Zepra::Runtime::Object* offscreenContext2dPrototype_ = nullptr;
    Zepra::Runtime::Object* path2dPrototype_ = nullptr;
    Zepra::Runtime::Object* gradientPrototype_ = nullptr;
    Zepra::Runtime::Object* patternPrototype_ = nullptr;
    Zepra::Runtime::Object* metricsPrototype_ = nullptr;
    Zepra::Runtime::Object* imageDataPrototype_ = nullptr;
    Zepra::Runtime::Object* imageBitmapPrototype_ = nullptr;
    Zepra::Runtime::Object* offscreenCanvasPrototype_ = nullptr;
    Zepra::Runtime::Object* bitmapContextPrototype_ = nullptr;
    void installWebGL(Zepra::Runtime::Object* window);
    /// Null when this GL can't do `version`
    Zepra::Runtime::Object* createWebGLContext(CanvasSurface& surface, Zepra::Runtime::Object* canvasWrapper,
                                               int width, int height, const Zepra::Runtime::Value& attributes, int version);
};

} // namespace Zepra::WebCore
