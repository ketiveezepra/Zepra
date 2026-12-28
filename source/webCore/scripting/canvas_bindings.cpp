// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "scripting/canvas_objects.hpp"
#include "scripting/dom_bindings.hpp"
#include "scripting/webgl_pixels.hpp"
#include "browser/dom.hpp"
#include "rendering/canvas_fonts.hpp"

#include "builtins/typed_array.hpp"
#include "runtime/async/promise.hpp"
#include "runtime/execution/vm.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>

namespace Zepra::WebCore {

using namespace CanvasObjects;
using Args = std::vector<Value>;
namespace NX = NXRender;

namespace {

constexpr int kDefaultWidth = 300;
constexpr int kDefaultHeight = 150;

std::string lowerAscii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string base64(const std::vector<uint8_t>& bytes) {
    static const char kDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    for (size_t i = 0; i < bytes.size(); i += 3) {
        const size_t left = bytes.size() - i;
        const uint32_t v = uint32_t(bytes[i]) << 16 | (left > 1 ? uint32_t(bytes[i + 1]) << 8 : 0) | (left > 2 ? bytes[i + 2] : 0);
        out += kDigits[v >> 18];
        out += kDigits[(v >> 12) & 63];
        out += left > 1 ? kDigits[(v >> 6) & 63] : '=';
        out += left > 2 ? kDigits[v & 63] : '=';
    }
    return out;
}

/// The <canvas> element a script object wraps, or null
DOMElement* canvasElementOf(const Object* object) {
    DOMNode* node = DOMBindings::nodeOf(object);
    if (!node || node->nodeType() != NodeType::Element) return nullptr;
    auto* element = static_cast<DOMElement*>(node);
    return lowerAscii(element->tagName()) == "canvas" ? element : nullptr;
}

DOMElement& thisCanvas(const FunctionCallInfo& info) {
    DOMElement* canvas = info.thisValue().isObject() ? canvasElementOf(info.thisValue().asObject()) : nullptr;
    if (!canvas) throw JSError("TypeError", "Illegal invocation");
    return *canvas;
}

/// toBlob()'s and convertToBlob()'s quality: 0.92 unless it is a number from 0 to 1
double qualityOf(const Value& v) {
    const double q = v.isNumber() ? v.toNumber() : NAN;
    return q >= 0 && q <= 1 ? q : 0.92;
}

/// The image as a file of the type asked for. JPEG and PNG are written; any
/// other type gives a PNG, as the standard says, and `type` says so.
std::vector<uint8_t> encodeImage(const ImagePixels& image, std::string& type, double quality) {
    type = lowerAscii(type);
    if (type == "image/jpeg") {
        std::vector<uint8_t> file = NX::Canvas2D::encodeJpeg(image.rgba.data(), image.width, image.height, quality);
        if (!file.empty()) return file;
    }
    type = "image/png";
    return NX::Canvas2D::encodePng(image.rgba.data(), image.width, image.height);
}

} // namespace

// ==================================================================
// CanvasRegistry
// ==================================================================

CanvasRegistry::CanvasRegistry(VM* vm, Object* window) : vm_(vm) {
    Zepra::Fonts::connectCanvasFonts();
    // WebGL contexts live as long as the page: rooted in a global
    root_ = kept_.keep(new Object());
    if (vm_) vm_->setGlobal("__zepraCanvases__", Value::object(root_));
    install2D(window);
    installImages(window);
    installOffscreen(window);
    installWebGL(window);
}

// ImageData: width, height and a Uint8ClampedArray of RGBA bytes
Object* CanvasRegistry::makeImageData(const NX::ImageData& d) {
    auto* obj = new Object();
    obj->setPrototype(imageDataPrototype_);
    obj->set("width", Value::number(d.width));
    obj->set("height", Value::number(d.height));
    Builtins::TypedArrayObject* bytes = newTypedArray(Builtins::TypedArrayType::Uint8Clamped, d.data.size());
    if (!d.data.empty()) std::memcpy(bytes->data(), d.data.data(), d.data.size());
    obj->set("data", Value::object(bytes));
    return obj;
}

bool CanvasRegistry::isCanvas(Object* source, CanvasSurface*& surface, int& width, int& height) {
    if (auto* offscreen = dynamic_cast<OffscreenCanvasObject*>(source)) {
        surface = &offscreen->surface;
        width = offscreen->width;
        height = offscreen->height;
        return true;
    }
    const DOMElement* element = canvasElementOf(source);
    if (!element) return false;
    surface = find(element);
    width = attributeSize(element, "width");
    height = attributeSize(element, "height");
    return true;
}

// ==================================================================
// Images
// ==================================================================

// An ImageBitmap, an ImageData, a canvas of this page, or an <img> through the page's image loader
bool CanvasRegistry::pixelsOf(const Value& v, ImagePixels& out) {
    if (!v.isObject()) return false;
    Object* source = v.asObject();
    if (auto* bitmap = objectAs<ImageBitmapObject>(v)) {
        out = bitmap->pixels;
        return true;
    }
    CanvasSurface* s = nullptr;
    int canvasWidth = 0, canvasHeight = 0;
    if (isCanvas(source, s, canvasWidth, canvasHeight)) {
        if (s && s->webgl) {
            NX::WebGLRenderingContext& gl = *s->webgl;
            out.width = gl.drawingBufferWidth();
            out.height = gl.drawingBufferHeight();
            const size_t row = static_cast<size_t>(out.width) * 4;
            out.rgba.assign(row * static_cast<size_t>(out.height), 0);
            if (!gl.readPixels(0, 0, out.width, out.height, out.rgba.data())) return true;  // no GL: transparent
            webglFlipRows(out.rgba, row, static_cast<uint32_t>(out.height));                // GL's first row is the bottom one
            if (gl.attributes().alpha && gl.attributes().premultipliedAlpha) {
                for (size_t i = 0; i < out.rgba.size(); i += 4) {
                    const uint32_t a = out.rgba[i + 3];
                    if (a == 0 || a == 255) continue;
                    for (int c = 0; c < 3; ++c) out.rgba[i + c] = static_cast<uint8_t>(std::min(255u, (out.rgba[i + c] * 255u + a / 2) / a));
                }
            }
            return true;
        }
        if (s && s->context2d) {
            out.width = s->context2d->width();
            out.height = s->context2d->height();
            out.rgba.resize(static_cast<size_t>(out.width) * static_cast<size_t>(out.height) * 4);
            if (!out.rgba.empty()) s->context2d->copyUnpremultiplied(out.rgba.data());
            return true;
        }
        // A canvas that has no context yet is transparent
        if (static_cast<size_t>(canvasWidth) * static_cast<size_t>(canvasHeight) > kMaxImagePixels) canvasWidth = canvasHeight = 0;
        out.width = canvasWidth;
        out.height = canvasHeight;
        out.rgba.assign(static_cast<size_t>(out.width) * static_cast<size_t>(out.height) * 4, 0);
        return true;
    }
    std::shared_ptr<const ImagePixels> image;
    if (imageReader_ && imageReader_(source, image)) {
        if (image) out = *image;
        else out = {};
        return true;
    }
    const double width = source->get("width").toNumber(), height = source->get("height").toNumber();
    auto* data = objectAs<Builtins::TypedArrayObject>(source->get("data"));
    if (!data || !(width >= 1 && width <= 32768) || !(height >= 1 && height <= 32768)) return false;
    const size_t need = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
    if (data->bytesPerElement() != 1 || data->byteLength() < need) return false;
    out.width = static_cast<int>(width);
    out.height = static_cast<int>(height);
    out.rgba.assign(data->data(), data->data() + need);
    return true;
}

std::shared_ptr<NX::CanvasImage> CanvasRegistry::canvasImageOf(const Value& v) {
    if (!v.isObject()) return nullptr;
    // A 2D canvas has the pixels as they are wanted
    CanvasSurface* s = nullptr;
    int width = 0, height = 0;
    const bool canvas = isCanvas(v.asObject(), s, width, height);
    if (canvas && s && s->context2d) return s->context2d->snapshot();
    auto* bitmap = objectAs<ImageBitmapObject>(v);
    if (bitmap && bitmap->closed) throw JSError("InvalidStateError", "The image source is detached.");
    if (bitmap && bitmap->drawn) return bitmap->drawn;
    std::shared_ptr<const ImagePixels> source;
    const bool loaded = !canvas && !bitmap && imageReader_ && imageReader_(v.asObject(), source);
    if (loaded && source) {
        auto drawn = drawnImages_.find(source.get());
        if (drawn != drawnImages_.end() && drawn->second.source.lock() == source) return drawn->second.image;
    }
    if (!loaded) {
        ImagePixels pixels;
        if (canvas || bitmap) {
            pixelsOf(v, pixels);
        } else {
            // A <video> or an SVG <image> is an image source without pixels here: it
            // draws nothing. An ImageData is put, not drawn, and is none, like all else.
            const DOMNode* node = DOMBindings::nodeOf(v.asObject());
            const std::string tag = node && node->nodeType() == NodeType::Element ? lowerAscii(static_cast<const DOMElement*>(node)->tagName()) : "";
            if (tag != "video" && tag != "image") return nullptr;
        }
        source = std::make_shared<const ImagePixels>(std::move(pixels));
    }
    auto image = std::make_shared<NX::CanvasImage>();
    if (!source) return image;  // not loaded yet: draws nothing
    image->width = source->width;
    image->height = source->height;
    image->pixels = source->rgba;
    webglPremultiply(image->pixels, 0x1908, 0x1401);  // RGBA, UNSIGNED_BYTE
    if (loaded) {
        std::erase_if(drawnImages_, [](const auto& entry) { return entry.second.source.expired(); });
        drawnImages_[source.get()] = {source, image};
    }
    if (bitmap) bitmap->drawn = image;
    return image;
}

namespace {

// createImageBitmap(source[, sx, sy, sw, sh][, options]): the bitmap, or a throw
Object* makeImageBitmap(CanvasRegistry& registry, const Args& a, Object* prototype) {
    need(a, 1, "createImageBitmap");
    ImagePixels source;
    if (!registry.pixelsOf(a[0], source)) {
        // A Blob: a script object with its bytes (script_context.cpp)
        auto* bytes = a[0].isObject() ? objectAs<Builtins::TypedArrayObject>(a[0].asObject()->get("__blobBytes")) : nullptr;
        if (!bytes) {
            throw JSError("TypeError", "Failed to execute 'createImageBitmap' on 'Window': The provided value is not of type "
                                       "'(Blob or HTMLCanvasElement or HTMLImageElement or ImageBitmap or ImageData)'.");
        }
        auto decoded = decodeImage(bytes->byteLength() ? std::string(reinterpret_cast<const char*>(bytes->data()), bytes->byteLength()) : std::string());
        if (!decoded) throw JSError("InvalidStateError", "The source image could not be decoded.");
        source = *decoded;
    }
    if (source.width <= 0 || source.height <= 0) throw JSError("InvalidStateError", "The source image could not be decoded.");
    const bool part = a.size() >= 5;
    long long x = 0, y = 0, w = source.width, h = source.height;
    if (part) {
        x = sizeArgument(num(a, 1));
        y = sizeArgument(num(a, 2));
        w = sizeArgument(num(a, 3));
        h = sizeArgument(num(a, 4));
        if (w == 0 || h == 0) throw JSError("RangeError", "The crop rect width or height is 0.");
        if (w < 0) { x += w; w = -w; }
        if (h < 0) { y += h; h = -h; }
        checkImageSize(static_cast<int>(std::min(w, 0x7FFFFFFFLL)), static_cast<int>(std::min(h, 0x7FFFFFFFLL)));
    }
    const size_t at = part ? 5 : 1;
    Object* options = a.size() > at && a[at].isObject() ? a[at].asObject() : nullptr;
    auto option = [options](const char* name) {
        const Value v = options ? options->get(name) : Value::undefined();
        return v.isUndefined() ? std::string() : v.toString();
    };
    long long outW = w, outH = h;
    const Value resizeW = options ? options->get("resizeWidth") : Value::undefined();
    const Value resizeH = options ? options->get("resizeHeight") : Value::undefined();
    if (!resizeW.isUndefined()) outW = sizeArgument(resizeW.toNumber());
    if (!resizeH.isUndefined()) outH = sizeArgument(resizeH.toNumber());
    if (resizeW.isUndefined() && !resizeH.isUndefined()) outW = (w * outH + h - 1) / h;
    if (resizeH.isUndefined() && !resizeW.isUndefined()) outH = (h * outW + w - 1) / w;
    if (outW <= 0 || outH <= 0) throw JSError("InvalidStateError", "The resize width or height is 0.");
    checkImageSize(static_cast<int>(std::min(outW, 0x7FFFFFFFLL)), static_cast<int>(std::min(outH, 0x7FFFFFFFLL)));
    const bool flip = option("imageOrientation") == "flipY";

    auto* out = new ImageBitmapObject();
    out->setPrototype(prototype);
    ImagePixels& p = out->pixels;
    p.bitmap = true;
    p.premultiply = option("premultiplyAlpha") != "none";
    p.width = static_cast<int>(outW);
    p.height = static_cast<int>(outH);
    p.rgba.assign(static_cast<size_t>(outW) * static_cast<size_t>(outH) * 4, 0);
    for (long long row = 0; row < outH; ++row) {
        const long long fromY = y + (2 * row + 1) * h / (2 * outH);
        if (fromY < 0 || fromY >= source.height) continue;  // outside the image: transparent
        uint8_t* to = p.rgba.data() + static_cast<size_t>(flip ? outH - 1 - row : row) * static_cast<size_t>(outW) * 4;
        for (long long column = 0; column < outW; ++column, to += 4) {
            const long long fromX = outW == w ? x + column : x + (2 * column + 1) * w / (2 * outW);
            if (fromX < 0 || fromX >= source.width) continue;
            std::memcpy(to, source.rgba.data() + (static_cast<size_t>(fromY) * static_cast<size_t>(source.width) + static_cast<size_t>(fromX)) * 4, 4);
        }
    }
    out->countPixels();
    return out;
}

} // namespace

void CanvasRegistry::installImages(Object* window) {
    // new ImageData(width, height), new ImageData(data, width[, height])
    auto* imageData = createNativeFunction("ImageData", [this](Context*, const Args& a) -> Value {
        if (a.size() < 2) throw JSError("TypeError", "Failed to construct 'ImageData': 2 arguments required, but only " + std::to_string(a.size()) + " present.");
        if (!a[0].isObject()) {
            const int w = sizeArgument(num(a, 0)), h = sizeArgument(num(a, 1));
            if (w <= 0 || h <= 0) throw JSError("IndexSizeError", "Failed to construct 'ImageData': The source width or height is zero or not a number.");
            checkImageSize(w, h);
            return Value::object(makeImageData(NX::ImageData(w, h)));
        }
        auto* data = objectAs<Builtins::TypedArrayObject>(a[0]);
        if (!data || data->type() != Builtins::TypedArrayType::Uint8Clamped) {
            throw JSError("TypeError", "Failed to construct 'ImageData': parameter 1 is not of type 'Uint8ClampedArray'.");
        }
        const size_t length = data->byteLength();
        const int w = sizeArgument(num(a, 1));
        if (length == 0 || length % 4) throw JSError("InvalidStateError", "Failed to construct 'ImageData': The input data length is not a multiple of 4.");
        if (w <= 0 || (length / 4) % static_cast<size_t>(w)) {
            throw JSError("IndexSizeError", "Failed to construct 'ImageData': The input data length is not a multiple of (4 * width).");
        }
        const size_t h = length / 4 / static_cast<size_t>(w);
        if (a.size() > 2 && !a[2].isUndefined() && static_cast<double>(h) != std::trunc(a[2].toNumber())) {
            throw JSError("IndexSizeError", "Failed to construct 'ImageData': The input data length is not equal to (4 * width * height).");
        }
        // It shares the array: writing to one is seen in the other
        auto* obj = new Object();
        obj->setPrototype(imageDataPrototype_);
        obj->set("width", Value::number(w));
        obj->set("height", Value::number(static_cast<double>(h)));
        obj->set("data", a[0]);
        return Value::object(obj);
    }, 2);
    imageDataPrototype_ = interfaceOf(window, "ImageData", imageData);
    defineHidden(imageDataPrototype_, "colorSpace", str("srgb"));

    imageBitmapPrototype_ = interfaceOf(window, "ImageBitmap", nullptr);
    Object* bitmapProto = imageBitmapPrototype_;
    for (const bool isWidth : {true, false}) {
        PropertyDescriptor desc;
        const std::string name = isWidth ? "width" : "height";
        desc.getter = Value::object(new Function("get " + name, BuiltinFn([isWidth](const FunctionCallInfo& info) -> Value {
            auto* bitmap = objectAs<ImageBitmapObject>(info.thisValue());
            if (!bitmap) throw JSError("TypeError", "Illegal invocation");
            return Value::number(isWidth ? bitmap->pixels.width : bitmap->pixels.height);
        }), 0));
        desc.attributes = PropertyAttribute::Configurable | PropertyAttribute::Enumerable;
        bitmapProto->defineProperty(name, desc);
    }
    defineHidden(bitmapProto, "close", Value::object(new Function("close", BuiltinFn([](const FunctionCallInfo& info) -> Value {
        auto* bitmap = objectAs<ImageBitmapObject>(info.thisValue());
        if (!bitmap) throw JSError("TypeError", "Illegal invocation");
        bitmap->pixels = {};
        bitmap->drawn.reset();
        bitmap->closed = true;
        return Value::undefined();
    }), 0)));
    // What goes wrong rejects the promise, as with every function that returns one
    auto* create = createNativeFunction("createImageBitmap", [this, bitmapProto](Context*, const Args& a) -> Value {
        try {
            return Value::object(Promise::resolved(Value::object(makeImageBitmap(*this, a, bitmapProto))));
        } catch (const JSError& e) {
            return Value::object(Promise::rejected(vm_ ? vm_->newError(e.type(), e.what()) : str(e.what())));
        }
    }, 1);
    if (vm_) vm_->setGlobal("createImageBitmap", Value::object(create));
    if (window) defineHidden(window, "createImageBitmap", Value::object(create));
}

CanvasSurface::CanvasSurface() = default;
CanvasSurface::~CanvasSurface() = default;

Builtins::TypedArrayObject* CanvasRegistry::newTypedArray(Builtins::TypedArrayType type, size_t length) {
    auto prototypeOf = [this](const char* name) -> Object* {
        if (!vm_) return nullptr;
        Value proto = vm_->getMember(vm_->getGlobal(name), "prototype");
        return proto.isObject() ? proto.asObject() : nullptr;
    };
    return Builtins::TypedArrayBuiltin::construct(type, {Value::number(static_cast<double>(length))},
                                                  prototypeOf(Builtins::typedArrayName(type)),
                                                  prototypeOf("ArrayBuffer"));
}

CanvasRegistry::~CanvasRegistry() {
    releaseTextures();
    if (!releaseTexture_) return;
    for (auto& entry : surfaces_) {
        if (entry.second->textureId) releaseTexture_(entry.second->textureId);
    }
}

void CanvasRegistry::forget(const DOMNode* canvas) {
    auto it = surfaces_.find(canvas);
    if (it == surfaces_.end()) return;
    if (it->second->textureId) unusedTextures_.push_back(it->second->textureId);
    // A WebGL context is rooted for the page's life and points into its surface,
    // which stays, but not under the address of a node that may be made again
    it->second->textureId = 0;
    if (it->second->webgl) orphans_.push_back(std::move(it->second));
    surfaces_.erase(it);
}

void CanvasRegistry::releaseTextures() {
    if (releaseTexture_) {
        for (uint32_t texture : unusedTextures_) releaseTexture_(texture);
    }
    unusedTextures_.clear();
}

int CanvasRegistry::attributeSize(const DOMElement* canvas, const char* name) {
    const int fallback = std::string(name) == "width" ? kDefaultWidth : kDefaultHeight;
    if (!canvas || !canvas->hasAttribute(name)) return fallback;
    // The rules for parsing non-negative integers
    std::string v = canvas->getAttribute(name);
    size_t i = v.find_first_not_of(" \t\n\r\f");
    if (i == std::string::npos) return fallback;
    if (v[i] == '+') i++;
    if (i >= v.size() || !std::isdigit(static_cast<unsigned char>(v[i]))) return fallback;
    long long n = 0;
    while (i < v.size() && std::isdigit(static_cast<unsigned char>(v[i]))) {
        n = n * 10 + (v[i] - '0');
        if (n > 0x7fffffff) return fallback;
        i++;
    }
    return static_cast<int>(n);
}

CanvasSurface* CanvasRegistry::find(const DOMElement* canvas) {
    auto it = surfaces_.find(canvas);
    return it == surfaces_.end() ? nullptr : it->second.get();
}

void CanvasRegistry::attributeChanged(DOMElement* canvas, const std::string& name) {
    if (name != "width" && name != "height") return;
    // Setting either dimension resets the bitmap and the context state
    if (CanvasSurface* s = find(canvas)) resized(*s, attributeSize(canvas, "width"), attributeSize(canvas, "height"));
}

void CanvasRegistry::resized(CanvasSurface& surface, int width, int height) {
    if (surface.webgl) surface.webgl->resize(width, height);
    if (surface.context2d) surface.context2d->resize(width, height);
    if (auto* context = dynamic_cast<Context2DObject*>(surface.jsContext)) context->resetState();
}

// ==================================================================
// HTMLCanvasElement
// ==================================================================

void CanvasRegistry::installElement(Object* proto) {
    for (const char* dim : {"width", "height"}) {
        const std::string name = dim;
        PropertyDescriptor desc;
        desc.accessor = true;
        desc.getter = Value::object(new Function("get " + name, BuiltinFn([name](const FunctionCallInfo& info) -> Value {
            return Value::number(attributeSize(&thisCanvas(info), name.c_str()));
        }), 0));
        desc.setter = Value::object(new Function("set " + name, BuiltinFn([this, name](const FunctionCallInfo& info) -> Value {
            DOMElement& canvas = thisCanvas(info);
            const double v = std::trunc(info.argument(0).toNumber());
            // (a value out of range sets the default, as for every reflected unsigned long)
            const long long n = v >= 0 && v <= 0x7fffffff ? static_cast<long long>(v)
                              : std::isfinite(v) ? (name == "width" ? kDefaultWidth : kDefaultHeight) : 0;
            canvas.setAttribute(name, std::to_string(n));
            attributeChanged(&canvas, name);
            return Value::undefined();
        }), 1));
        desc.attributes = PropertyAttribute::Configurable | PropertyAttribute::Enumerable;
        proto->defineProperty(name, desc);
    }
    auto define = [proto](const char* name, size_t arity, BuiltinFn fn) {
        defineHidden(proto, name, Value::object(new Function(name, std::move(fn), arity)));
    };
    define("getContext", 1, [this](const FunctionCallInfo& info) -> Value {
        DOMElement& canvas = thisCanvas(info);
        need(info.arguments(), 1, "getContext' on 'HTMLCanvasElement");
        auto& slot = surfaces_[&canvas];
        if (!slot) slot = std::make_unique<CanvasSurface>();
        CanvasSurface& s = *slot;
        const bool first = !s.jsContext;
        const Value context = contextOf(s, info.thisValue().asObject(), attributeSize(&canvas, "width"), attributeSize(&canvas, "height"),
                                        info.argument(0).toString(), info.argument(1));
        // The element keeps its context: a page may have no other reference to it
        if (first && s.jsContext) DOMBindings::keepWithNode(info.thisValue().asObject(), s.jsContext);
        return context;
    });
    // (Every image a script can draw came with permission to read it, so no canvas is ever tainted)
    define("toDataURL", 0, [this](const FunctionCallInfo& info) -> Value {
        thisCanvas(info);
        ImagePixels image;
        if (!pixelsOf(info.thisValue(), image) || image.width <= 0 || image.height <= 0) return str("data:,");
        std::string type = info.argument(0).isUndefined() ? "" : info.argument(0).toString();
        const std::vector<uint8_t> file = encodeImage(image, type, qualityOf(info.argument(1)));
        return str("data:" + type + ";base64," + base64(file));
    });
    define("toBlob", 1, [this](const FunctionCallInfo& info) -> Value {
        thisCanvas(info);
        const Value callback = info.argument(0);
        if (!callback.isObject() || !callback.asObject()->isFunction()) {
            throw JSError("TypeError", "Failed to execute 'toBlob' on 'HTMLCanvasElement': parameter 1 is not of type 'Function'.");
        }
        const Value blob = blobOf(info.thisValue(), info.argument(1), info.argument(2));
        // The callback runs in a task of its own
        const Value later = vm_ ? vm_->getGlobal("setTimeout") : Value::undefined();
        if (!later.isObject() || !later.asObject()->isFunction()) return Value::undefined();
        auto* call = retaining(createNativeFunction("", [this, callback, blob](Context*, const Args&) -> Value {
            return vm_->executeCallback(static_cast<Function*>(callback.asObject()), Value::undefined(), {blob});
        }), callback, blob);
        vm_->executeCallback(static_cast<Function*>(later.asObject()), Value::undefined(), {Value::object(call), Value::number(0)});
        return Value::undefined();
    });
}

Value CanvasRegistry::blobOf(const Value& canvas, const Value& typeArgument, const Value& quality) {
    ImagePixels image;
    if (!vm_ || !pixelsOf(canvas, image) || image.width <= 0 || image.height <= 0) return Value::null();
    std::string type = typeArgument.isUndefined() ? "" : typeArgument.toString();
    const std::vector<uint8_t> file = encodeImage(image, type, qualityOf(quality));
    const Value blob = vm_->getGlobal("Blob");
    if (file.empty() || !blob.isObject() || !blob.asObject()->isFunction()) return Value::null();
    auto* bytes = newTypedArray(Builtins::TypedArrayType::Uint8, file.size());
    std::memcpy(bytes->data(), file.data(), file.size());
    auto* options = new Object();
    options->set("type", str(type));
    return vm_->construct(static_cast<Function*>(blob.asObject()),
                          {Value::object(new Array({Value::object(bytes)})), Value::object(options)});
}

Value CanvasRegistry::contextOf(CanvasSurface& surface, Object* canvas, int width, int height, const std::string& type,
                                const Value& options) {
    using Kind = CanvasSurface::Kind;
    const Kind kind = type == "2d" ? Kind::TwoD
                    : type == "webgl" || type == "experimental-webgl" ? Kind::WebGL
                    : type == "webgl2" ? Kind::WebGL2
                    : type == "bitmaprenderer" ? Kind::Bitmap : Kind::None;
    if (kind == Kind::None) return Value::null();  // webgpu: not supported
    // A canvas keeps the kind of context it was first asked for
    if (surface.jsContext) return surface.kind == kind ? Value::object(surface.jsContext) : Value::null();
    if (kind == Kind::TwoD) {
        surface.jsContext = createContext2D(surface, canvas, width, height, options);
    } else if (kind == Kind::Bitmap) {
        auto* obj = new BitmapContextObject();
        obj->setPrototype(bitmapContextPrototype_);
        surface.context2d = std::make_shared<NX::CanvasRenderingContext2D>(width, height);
        obj->ctx = surface.context2d;
        obj->canvas = Value::object(canvas);
        surface.jsContext = obj;
    } else {
        surface.jsContext = createWebGLContext(surface, canvas, width, height, options, kind == Kind::WebGL2 ? 2 : 1);
        if (!surface.jsContext) return Value::null();  // this GL can't: the canvas stays free for another kind
        // An element's context is rooted for the page's life; an OffscreenCanvas owns its own
        if (!dynamic_cast<OffscreenCanvasObject*>(canvas)) kept_.keep(surface.jsContext);
    }
    surface.kind = kind;
    return Value::object(surface.jsContext);
}

// ==================================================================
// OffscreenCanvas and ImageBitmapRenderingContext
// ==================================================================

void CanvasRegistry::installOffscreen(Object* window) {
    // new OffscreenCanvas(width, height)
    auto dimension = [](const Value& v) {
        const double d = std::trunc(v.toNumber());
        if (!(d >= 0 && d <= 0x7fffffff)) throw JSError("TypeError", "Failed to construct 'OffscreenCanvas': Value is outside the 'unsigned long long' value range.");
        return static_cast<int>(d);
    };
    auto* offscreen = createNativeFunction("OffscreenCanvas", [this, dimension](Context*, const Args& a) -> Value {
        need(a, 2, "OffscreenCanvas");
        const int width = dimension(a[0]), height = dimension(a[1]);
        auto* obj = new OffscreenCanvasObject();
        obj->setPrototype(offscreenCanvasPrototype_);
        obj->width = width;
        obj->height = height;
        return Value::object(obj);
    }, 2);
    offscreenCanvasPrototype_ = interfaceOf(window, "OffscreenCanvas", offscreen);
    if (vm_) {
        const Value target = vm_->getGlobal("EventTarget");
        const Value proto = target.isObject() ? target.asObject()->get("prototype") : Value::undefined();
        if (proto.isObject()) offscreenCanvasPrototype_->setPrototype(proto.asObject());
    }
    using Self = OffscreenCanvasObject;
    Object* proto = offscreenCanvasPrototype_;
    accessor<Self>(proto, "width", [](Self& self) { return Value::number(self.width); },
                   [this, dimension](Self& self, const Value& v) {
                       self.width = dimension(v);
                       resized(self.surface, self.width, self.height);
                   });
    accessor<Self>(proto, "height", [](Self& self) { return Value::number(self.height); },
                   [this, dimension](Self& self, const Value& v) {
                       self.height = dimension(v);
                       resized(self.surface, self.width, self.height);
                   });
    method<Self>(proto, "getContext", 1, [this](Self& self, const FunctionCallInfo& info) {
        need(info.arguments(), 1, "getContext' on 'OffscreenCanvas");
        const Value context = contextOf(self.surface, &self, self.width, self.height, info.argument(0).toString(), info.argument(1));
        self.gcWrite(context);
        return context;
    });
    method<Self>(proto, "transferToImageBitmap", 0, [this](Self& self, const FunctionCallInfo& info) {
        if (!self.surface.jsContext) throw JSError("InvalidStateError", "Cannot transfer an ImageBitmap from an OffscreenCanvas with no context.");
        auto* bitmap = new ImageBitmapObject();
        bitmap->setPrototype(imageBitmapPrototype_);
        pixelsOf(info.thisValue(), bitmap->pixels);
        bitmap->pixels.bitmap = bitmap->pixels.premultiply = true;
        bitmap->countPixels();
        if (self.surface.context2d) self.surface.context2d->clearBitmap();
        return Value::object(bitmap);
    });
    method<Self>(proto, "convertToBlob", 0, [this](Self&, const FunctionCallInfo& info) {
        const Value options = info.argument(0);
        const bool given = options.isObject();
        const Value blob = blobOf(info.thisValue(), given ? options.asObject()->get("type") : Value::undefined(),
                                  given ? options.asObject()->get("quality") : Value::undefined());
        if (blob.isObject()) return Value::object(Promise::resolved(blob));
        const char* why = "The size of the OffscreenCanvas is zero.";
        return Value::object(Promise::rejected(vm_ ? vm_->newError("IndexSizeError", why) : str(why)));
    });

    bitmapContextPrototype_ = interfaceOf(window, "ImageBitmapRenderingContext", nullptr);
    accessor<BitmapContextObject>(bitmapContextPrototype_, "canvas", [](BitmapContextObject& self) { return self.canvas; }, nullptr);
    method<BitmapContextObject>(bitmapContextPrototype_, "transferFromImageBitmap", 1,
        [this](BitmapContextObject& self, const FunctionCallInfo& info) {
            CanvasSurface* surface = nullptr;
            int width = 0, height = 0;
            if (info.argument(0).isNull()) {
                if (self.canvas.isObject()) isCanvas(self.canvas.asObject(), surface, width, height);
                self.ctx->resize(width, height);
                return Value::undefined();
            }
            auto* bitmap = objectAs<ImageBitmapObject>(info.argument(0));
            if (!bitmap) throw JSError("TypeError", "Failed to execute 'transferFromImageBitmap': parameter 1 is not of type 'ImageBitmap'.");
            if (bitmap->closed) throw JSError("InvalidStateError", "The input ImageBitmap has been detached");
            NX::ImageData data(bitmap->pixels.width, bitmap->pixels.height);
            data.data = std::move(bitmap->pixels.rgba);
            self.ctx->resize(data.width, data.height);
            self.ctx->putImageData(data, 0, 0);
            bitmap->pixels = {};
            bitmap->drawn.reset();
            bitmap->closed = true;
            return Value::undefined();
        });
}

} // namespace Zepra::WebCore
