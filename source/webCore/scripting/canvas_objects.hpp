// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file canvas_objects.hpp
 * @brief The script objects of <canvas> that carry native data, and the
 *        helpers canvas_bindings.cpp and canvas2d_bindings.cpp share
 */

#pragma once

#include "scripting/canvas_bindings.hpp"
#include "nxgfx/canvas2d/canvas_context.h"
#include "nxgfx/webgl/webgl_context.h"

#include "runtime/execution/js_error.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"
#include "runtime/objects/well_known_symbols.hpp"

#include <cmath>
#include <cstdlib>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace Zepra::WebCore::CanvasObjects {

using namespace Zepra::Runtime;

// ------------------------------------------------------------------
// Objects
// ------------------------------------------------------------------

class CanvasGradientObject : public Object {
public:
    explicit CanvasGradientObject(NXRender::CanvasGradient g) : gradient(std::move(g)) {}
    NXRender::CanvasGradient gradient;
};

class CanvasPatternObject : public Object {
public:
    explicit CanvasPatternObject(NXRender::CanvasPattern p) : pattern(std::move(p)) {}
    NXRender::CanvasPattern pattern;
};

class Path2DObject : public Object {
public:
    NXRender::Path2D path;
};

class TextMetricsObject : public Object {
public:
    explicit TextMetricsObject(const NXRender::CanvasTextMetrics& m) : metrics(m) {}
    NXRender::CanvasTextMetrics metrics;
};

class ImageBitmapObject : public Object {
public:
    ImagePixels pixels;
    bool closed = false;
    /// The pixels as drawImage() wants them, once it asked
    std::shared_ptr<NXRender::CanvasImage> drawn;

    /// Tells the collector of the pixels, once they are there
    void countPixels() {
        counted_ = pixels.rgba.size();
        gcAddOwned(counted_);
    }
    size_t gcOwnedBytes() const override { return counted_; }

private:
    size_t counted_ = 0;
};

/// CanvasRenderingContext2D and OffscreenCanvasRenderingContext2D
class Context2DObject : public Object {
public:
    std::shared_ptr<NXRender::CanvasRenderingContext2D> ctx;
    Value canvas = Value::null();
    bool alpha = true, desynchronized = false, willReadFrequently = false;

    /// The part of the drawing state only scripts see. The rest is ctx's.
    struct State {
        Value fill = Value::undefined(), stroke = Value::undefined();  // a gradient or pattern in use, else undefined
        std::string letterSpacing = "0px", wordSpacing = "0px";
        std::string fontKerning = "auto", fontStretch = "normal", fontVariantCaps = "normal", textRendering = "auto";
    };
    State state;
    std::vector<State> saved;

    /// After the bitmap was resized or the context reset
    void resetState() {
        state = State();
        saved.clear();
        countBitmap();
    }

    /// Tells the collector of the bitmap: a page that makes a canvas for every
    /// frame must not have to fill the heap with small objects first
    void countBitmap() {
        const size_t bytes = static_cast<size_t>(ctx->width()) * static_cast<size_t>(ctx->height()) * 4;
        if (bytes <= counted_) return;
        gcAddOwned(bytes - counted_);
        counted_ = bytes;
    }
    size_t gcOwnedBytes() const override { return counted_; }

    void trace(Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.value(canvas);
        tracer.value(state.fill);
        tracer.value(state.stroke);
        for (const State& s : saved) {
            tracer.value(s.fill);
            tracer.value(s.stroke);
        }
    }

private:
    size_t counted_ = 0;
};

/// getContext("bitmaprenderer")
class BitmapContextObject : public Object {
public:
    std::shared_ptr<NXRender::CanvasRenderingContext2D> ctx;
    Value canvas = Value::null();

    void trace(Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.value(canvas);
    }
};

class OffscreenCanvasObject : public Object {
public:
    int width = 0, height = 0;
    CanvasSurface surface;

    void trace(Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.cell(surface.jsContext);
    }
};

// ------------------------------------------------------------------
// Helpers
// ------------------------------------------------------------------

inline Value str(const std::string& s) { return Value::string(new String(s)); }

inline void defineHidden(Object* obj, const std::string& name, Value value) {
    PropertyDescriptor desc;
    desc.value = value;
    desc.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable;
    obj->defineProperty(name, desc);
}

inline void tagInterface(Object* proto, const char* name) {
    PropertyDescriptor desc;
    desc.value = str(name);
    desc.attributes = PropertyAttribute::Configurable;
    proto->defineProperty(symbolPropertyKey(WellKnownSymbols::ToStringTag), desc);
}

template <typename T>
T* objectAs(const Value& v) {
    return v.isObject() ? dynamic_cast<T*>(v.asObject()) : nullptr;
}

/// The native object a prototype's method or accessor was called on
template <typename T>
T& receiver(const FunctionCallInfo& info) {
    auto* object = objectAs<T>(info.thisValue());
    if (!object) throw JSError("TypeError", "Illegal invocation");
    return *object;
}

/// proto.name(...): fn(T&, const FunctionCallInfo&) gives the result
template <typename T, typename Fn>
void method(Object* proto, const char* name, size_t arity, Fn fn) {
    defineHidden(proto, name, Value::object(new Function(name, BuiltinFn([fn](const FunctionCallInfo& info) -> Value {
        return fn(receiver<T>(info), info);
    }), arity)));
}

/// An accessor property: get(T&) and, unless read-only, set(T&, const Value&)
template <typename T, typename Get, typename Set>
void accessor(Object* proto, const std::string& name, Get get, Set set) {
    PropertyDescriptor desc;
    desc.accessor = true;
    desc.getter = Value::object(new Function("get " + name, BuiltinFn([get](const FunctionCallInfo& info) -> Value {
        return get(receiver<T>(info));
    }), 0));
    if constexpr (!std::is_same_v<Set, std::nullptr_t>) {
        desc.setter = Value::object(new Function("set " + name, BuiltinFn([set](const FunctionCallInfo& info) -> Value {
            T& self = receiver<T>(info);
            if (info.argumentCount()) set(self, info.argument(0));
            return Value::undefined();
        }), 1));
    }
    desc.attributes = PropertyAttribute::Configurable | PropertyAttribute::Enumerable;
    proto->defineProperty(name, desc);
}

inline void need(const std::vector<Value>& args, size_t n, const char* name) {
    if (args.size() < n) {
        throw JSError("TypeError", std::string("Failed to execute '") + name + "': " + std::to_string(n) +
                                       " arguments required, but only " + std::to_string(args.size()) + " present.");
    }
}

inline float num(const std::vector<Value>& args, size_t i, float fallback = NAN) {
    return i < args.size() ? static_cast<float>(args[i].toNumber()) : fallback;
}

/// A size a script gives: whole, 0 for what is no size
inline int sizeArgument(double v) { return std::isfinite(v) && std::fabs(v) <= 0x7FFFFFFF ? static_cast<int>(v) : 0; }

/// The most pixels an ImageData may have (1 GiB of bytes)
constexpr size_t kMaxImagePixels = size_t(1) << 28;

inline void checkImageSize(int w, int h) {
    if (static_cast<size_t>(std::abs(static_cast<long long>(w))) * static_cast<size_t>(std::abs(static_cast<long long>(h))) > kMaxImagePixels) {
        throw JSError("RangeError", "Out of memory at ImageData creation");
    }
}

/// Length of an array or array-like object
inline size_t lengthOf(Object* obj) {
    if (obj->isArray()) return obj->length();
    double n = obj->get("length").toNumber();
    return n > 0 && std::isfinite(n) ? static_cast<size_t>(n) : 0;
}

} // namespace Zepra::WebCore::CanvasObjects
