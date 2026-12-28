// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

/**
 * @file webgl_bindings.cpp
 * @brief getContext("webgl") and getContext("webgl2"): WebGLRenderingContext,
 *        WebGL2RenderingContext and the objects they make, for page scripts
 *
 * Calls are recorded into NXRender's WebGLRenderingContext, which replays
 * them with GL when the canvas is painted or when a script asks for something
 * only the GPU knows. What a script can ask back without the GPU (bindings,
 * state, sizes) is kept here. What a program holds comes from the driver
 * after linkProgram; without a GL context (tests) it comes from the
 * shaders' declarations.
 *
 * Every size and offset a page gives is checked here against the memory it
 * gives with it (webgl_pixels.hpp) before a byte is read or written; the
 * draw calls are checked against the buffers by the renderer (canDraw).
 *
 * Not there: transform feedback, copyTexSubImage3D, 3D compressed textures,
 * video elements as texture sources and losing the context.
 */

#include "scripting/canvas_bindings.hpp"
#include "scripting/webgl_constants.hpp"
#include "scripting/webgl_pixels.hpp"
#include "browser/dom.hpp"
#include "nxgfx/canvas2d/canvas_context.h"
#include "nxgfx/webgl/webgl_context.h"

#include "builtins/data_view.hpp"
#include "builtins/typed_array.hpp"
#include "runtime/execution/js_error.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"
#include "runtime/objects/well_known_symbols.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <type_traits>
#include <unordered_map>

namespace Zepra::WebCore {

using namespace Zepra::Runtime;
using Builtins::TypedArrayObject;
using Builtins::TypedArrayType;
namespace NX = NXRender;
namespace GL = NXRender::GL;
using NX::WebGLCommand;
using NX::WebGLOp;
using Info = FunctionCallInfo;

namespace {

// Recorded drawing is replayed early once this much is waiting (a canvas
// that is animated but never painted would otherwise grow without bound)
constexpr size_t kMaxPendingBytes = size_t(64) << 20;

constexpr uint32_t kInvalidEnum = 0x0500, kInvalidValue = 0x0501, kInvalidOperation = 0x0502;
constexpr uint32_t kTexture0 = 0x84C0;
constexpr uint32_t kTexture3D = 0x806F, kTexture2DArray = 0x8C1A;
constexpr uint32_t kReadFramebuffer = 0x8CA8, kDrawFramebuffer = 0x8CA9;
constexpr uint32_t kPixelPackBuffer = 0x88EB, kPixelUnpackBuffer = 0x88EC, kUniformBuffer = 0x8A11;
constexpr uint32_t kMaxAttribs = 16;

// ------------------------------------------------------------------
// JS objects
// ------------------------------------------------------------------

enum class HandleKind { Shader, Program, Buffer, Texture, Framebuffer, Renderbuffer, VertexArray, Sampler, Query, Sync };

const char* interfaceOf(HandleKind kind) {
    switch (kind) {
        case HandleKind::Shader: return "WebGLShader";
        case HandleKind::Program: return "WebGLProgram";
        case HandleKind::Buffer: return "WebGLBuffer";
        case HandleKind::Texture: return "WebGLTexture";
        case HandleKind::Framebuffer: return "WebGLFramebuffer";
        case HandleKind::Renderbuffer: return "WebGLRenderbuffer";
        case HandleKind::VertexArray: return "WebGLVertexArrayObject";
        case HandleKind::Sampler: return "WebGLSampler";
        case HandleKind::Query: return "WebGLQuery";
        default: return "WebGLSync";
    }
}

struct ShaderInfo {
    uint32_t type = 0;
    std::string source;
    std::string compiledSource;  // what the last compileShader() saw: linkProgram reads its declarations
    bool compiled = false;
    std::string log;  // why it was refused before it reached the driver
};

struct UniformInfo {
    std::string name;  // as getActiveUniform reports it ("u_lights[0]")
    uint32_t type = 0;
    int size = 1;
    int block = -1;
};

struct ProgramInfo {
    uint32_t vertexShader = 0, fragmentShader = 0;
    std::map<std::string, uint32_t> boundAttribs;  // bindAttribLocation
    bool linked = false;
    // After a link
    std::vector<NX::WebGLRenderingContext::ActiveInfo> attributes;
    std::vector<UniformInfo> uniforms;
    std::vector<std::string> blocks;
    std::vector<uint32_t> blockBindings;
    uint32_t generation = 0;  // bumps on every link: older uniform locations are void
};

struct BufferInfo {
    size_t size = 0;
    uint32_t usage = GL::STATIC_DRAW;
    int kind = 0;  // 0 not bound yet, 1 element indices, 2 anything else: a buffer never changes between them
};

struct TextureInfo {
    uint32_t target = 0;
    bool immutable = false;
    std::map<uint32_t, double> parameters;
};

struct RenderbufferInfo {
    int width = 0, height = 0, samples = 0;
    uint32_t format = 0x8056;  // RGBA4
};

struct Attachment {
    uint32_t type = 0;  // TEXTURE or RENDERBUFFER
    uint32_t handle = 0, level = 0, face = 0, layer = 0;
};

struct AttribInfo {
    bool enabled = false, normalized = false, integer = false;
    uint32_t size = 4, type = GL::FLOAT, stride = 0, offset = 0, buffer = 0, divisor = 0;
};

struct VertexArrayInfo {
    AttribInfo attribs[kMaxAttribs];
    uint32_t elementBuffer = 0;
};

struct BufferRange { uint32_t buffer = 0, offset = 0, size = 0; };

class WebGLHandleObject;

class WebGLContextObject : public Object {
public:
    NX::WebGLRenderingContext* gl = nullptr;
    Object* canvas = nullptr;  // an OffscreenCanvas owns `gl`: it lives as long as its context
    int version = 1;
    // What the script can read back without the GPU, by handle
    std::unordered_map<uint32_t, ShaderInfo> shaders;
    std::unordered_map<uint32_t, ProgramInfo> programs;
    std::unordered_map<uint32_t, BufferInfo> bufferInfo;
    std::unordered_map<uint32_t, TextureInfo> textureInfo;
    std::unordered_map<uint32_t, RenderbufferInfo> renderbufferInfo;
    std::unordered_map<uint32_t, std::map<uint32_t, Attachment>> attachments;  // framebuffer -> attachment point
    std::unordered_map<uint32_t, VertexArrayInfo> vertexArrays{{0, {}}};       // 0: the default one
    std::unordered_map<uint32_t, std::map<uint32_t, double>> samplerParameters;
    std::unordered_map<uint32_t, uint32_t> queryTargets;
    std::unordered_map<uint32_t, Object*> wrappers;  // handle -> its JS object, until it is deleted
    std::map<std::string, Object*> extensions;       // the ones the page enabled
    // Bindings
    bool currentProgramDeleted = false;              // deleted while in use: it goes when another one is used
    uint32_t currentProgram = 0, vertexArray = 0, activeTexture = 0, renderbuffer = 0;
    uint32_t drawFramebuffer = 0, readFramebuffer = 0;
    std::map<uint32_t, uint32_t> buffers;                             // target -> handle, but the element one
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> textures;       // target, unit -> handle
    std::map<uint32_t, uint32_t> samplers;                            // unit -> handle
    std::map<uint32_t, BufferRange> uniformBuffers;
    std::map<uint32_t, uint32_t> activeQueries;                       // target -> handle
    // State
    std::set<uint32_t> enabled{GL::DITHER};
    std::map<uint32_t, std::vector<double>> state;                    // pname -> values, for getParameter
    float attribValues[kMaxAttribs][4];
    WebGLPixelStore unpack, pack;
    bool unpackFlipY = false, unpackPremultiply = false;
    uint32_t unpackColorspace = 0x9244;                               // BROWSER_DEFAULT_WEBGL
    std::vector<uint32_t> drawBuffers{0x0405};                        // BACK, of the drawing buffer
    uint32_t error = 0;
    // WEBGL_lose_context (WebGL 1 §5.15): while lost, calls do nothing
    bool lost = false, restorable = false;   // restorable: the page canceled webglcontextlost
    uint32_t firstHandle = 0;                // objects made before the last loss have lower handles

    void setError(uint32_t e) { if (!error) error = e; }
    VertexArrayInfo& vao() { return vertexArrays[vertexArray]; }
    uint32_t boundBuffer(uint32_t target) {
        if (target == GL::ELEMENT_ARRAY_BUFFER) return vao().elementBuffer;
        auto it = buffers.find(target);
        return it == buffers.end() ? 0 : it->second;
    }
    uint32_t boundTexture(uint32_t target) {
        if (target >= 0x8515 && target <= 0x851A) target = GL::TEXTURE_CUBE_MAP;  // a face
        auto it = textures.find({target, activeTexture});
        return it == textures.end() ? 0 : it->second;
    }

    // Every cell and value this object holds (the GC traces through it)
    void trace(Zepra::Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.cell(canvas);
        for (const auto& [_, wrapper] : wrappers) tracer.cell(wrapper);
        for (const auto& [_, extension] : extensions) tracer.cell(extension);
    }
};

class WebGLHandleObject : public Object {
public:
    WebGLHandleObject(HandleKind k, uint32_t h, WebGLContextObject* o) : kind(k), handle(h), owner(o) {}
    HandleKind kind;
    uint32_t handle;
    WebGLContextObject* owner;
    bool deleted = false;
    bool used = false;  // bound once: isBuffer() and friends are false before that

    // Every cell and value this object holds (the GC traces through it)
    void trace(Zepra::Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.cell(owner);
    }
};

class WebGLUniformLocationObject : public Object {
public:
    WebGLUniformLocationObject(WebGLContextObject* o, uint32_t p, std::string n, uint32_t g, uint32_t t)
        : owner(o), program(p), name(std::move(n)), generation(g), type(t) {}
    WebGLContextObject* owner;
    uint32_t program;
    std::string name;
    uint32_t generation;
    uint32_t type;

    void trace(Zepra::Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.cell(owner);
    }
};

// ------------------------------------------------------------------
// Helpers
// ------------------------------------------------------------------

void defineHidden(Object* obj, const std::string& name, Value value) {
    PropertyDescriptor desc;
    desc.value = value;
    desc.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable;
    obj->defineProperty(name, desc);
}

void defineMethod(Object* obj, const std::string& name, Value value) {
    PropertyDescriptor desc;
    desc.value = value;
    desc.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable | PropertyAttribute::Enumerable;
    obj->defineProperty(name, desc);
}

void defineConstant(Object* obj, const std::string& name, Value value) {
    PropertyDescriptor desc;
    desc.value = value;
    desc.attributes = PropertyAttribute::Enumerable;
    obj->defineProperty(name, desc);
}

Value str(const std::string& s) { return Value::string(Zepra::Runtime::collectable(new String(s))); }

template <typename T>
T* objectAs(const Value& v) {
    return v.isObject() ? dynamic_cast<T*>(v.asObject()) : nullptr;
}

[[noreturn]] void typeError(const char* method, const std::string& why) {
    throw JSError("TypeError", std::string("Failed to execute '") + method + "' on 'WebGLRenderingContext': " + why);
}

WebGLContextObject* self(const Info& info, const char* method) {
    auto* ctx = objectAs<WebGLContextObject>(info.thisValue());
    if (!ctx || !ctx->gl) typeError(method, "Illegal invocation");
    return ctx;
}

uint32_t toUint(const Value& v) {
    const double d = v.toNumber();
    if (!std::isfinite(d) || std::fabs(d) >= 9.2e18) return 0;
    return static_cast<uint32_t>(static_cast<int64_t>(d));
}

uint32_t u32(const Info& info, size_t i) { return toUint(info.argument(i)); }
int32_t i32(const Info& info, size_t i) { return static_cast<int32_t>(u32(info, i)); }
float f32(const Info& info, size_t i) { return static_cast<float>(info.argument(i).toNumber()); }
bool flag(const Info& info, size_t i) { return info.argument(i).toBoolean(); }

// A GLintptr or GLsizeiptr as this backend can hold it: -1 for a negative one or one past 2^31 - 1
int64_t offsetOf(const Info& info, size_t i) {
    const double d = info.argument(i).toNumber();
    if (std::isnan(d)) return 0;
    if (d <= -1 || d > 0x7FFFFFFF) return -1;
    return static_cast<int64_t>(d);
}

// The object an argument names, null for null. A wrong kind throws, as the
// IDL's type check does; a deleted object or one of another context is an error.
WebGLHandleObject* objectOf(WebGLContextObject* ctx, const Value& v, HandleKind kind, const char* method, bool* bad = nullptr) {
    if (bad) *bad = false;
    if (v.isNull() || v.isUndefined()) return nullptr;
    auto* h = objectAs<WebGLHandleObject>(v);
    if (!h || h->kind != kind) typeError(method, std::string("parameter is not of type '") + interfaceOf(kind) + "'.");
    if (h->owner != ctx || h->deleted || h->handle < ctx->firstHandle) {
        ctx->setError(kInvalidOperation);
        if (bad) *bad = true;
        return nullptr;
    }
    return h;
}

// Its handle, 0 for null and for an error
uint32_t handleOf(WebGLContextObject* ctx, const Value& v, HandleKind kind, const char* method, bool* bad = nullptr) {
    WebGLHandleObject* h = objectOf(ctx, v, kind, method, bad);
    return h ? h->handle : 0;
}

// For a delete call: the handle of a live object, which is marked deleted; 0 otherwise
uint32_t takeHandle(WebGLContextObject* ctx, const Value& v, HandleKind kind, const char* method) {
    if (v.isNull() || v.isUndefined()) return 0;
    auto* h = objectAs<WebGLHandleObject>(v);
    if (!h || h->kind != kind) typeError(method, std::string("parameter 1 is not of type '") + interfaceOf(kind) + "'.");
    if (h->owner != ctx) ctx->setError(kInvalidOperation);
    if (h->owner != ctx || h->deleted || h->handle < ctx->firstHandle) return 0;
    h->deleted = true;
    ctx->wrappers.erase(h->handle);
    return h->handle;
}

// The bytes of an ArrayBuffer or ArrayBufferView; `elementSize` is the unit of srcOffset arguments
struct Bytes {
    uint8_t* data = nullptr;
    size_t size = 0;
    size_t elementSize = 1;
    TypedArrayObject* array = nullptr;  // a typed array, not a DataView or ArrayBuffer
};

bool bytesOf(const Value& v, Bytes& out) {
    if (auto* ta = objectAs<TypedArrayObject>(v)) {
        out = {ta->byteLength() ? ta->data() : nullptr, ta->byteLength(), ta->bytesPerElement(), ta};
        return true;
    }
    if (auto* buffer = objectAs<Builtins::ArrayBufferObject>(v)) {
        out = {buffer->data(), buffer->byteLength(), 1, nullptr};
        return true;
    }
    if (auto* view = objectAs<Builtins::DataViewObject>(v)) {
        const auto* buffer = view->buffer();
        const size_t offset = view->byteOffset(), length = view->byteLength();
        if (!buffer || offset > buffer->byteLength() || length > buffer->byteLength() - offset) {
            out = {};
            return true;
        }
        out = {const_cast<uint8_t*>(buffer->data()) + offset, length, 1, nullptr};
        return true;
    }
    return false;
}

// WebGL 2's (srcOffset, length) pair, in elements; length 0 is the rest. False: they lie outside the data
bool subRange(Bytes& bytes, uint64_t offset, uint64_t length) {
    const uint64_t count = bytes.size / bytes.elementSize;
    if (offset > count || length > count - offset) return false;
    if (offset) bytes.data += offset * bytes.elementSize;
    bytes.size = static_cast<size_t>((length ? length : count - offset) * bytes.elementSize);
    return true;
}

// Whether an array may hold pixels of a type (a DataView only bytes)
bool arrayFits(const Bytes& bytes, uint32_t type) {
    if (!bytes.array) return type == 0x1401;
    const TypedArrayType t = bytes.array->type();
    switch (type) {
        case 0x1401: return t == TypedArrayType::Uint8 || t == TypedArrayType::Uint8Clamped;
        case 0x1400: return t == TypedArrayType::Int8;
        case 0x1402: return t == TypedArrayType::Int16;
        case 0x1403: case 0x8033: case 0x8034: case 0x8363: return t == TypedArrayType::Uint16;
        case 0x140B: case 0x8D61: return t == TypedArrayType::Uint16 || t == TypedArrayType::Float16;
        case 0x1404: return t == TypedArrayType::Int32;
        case 0x1405: case 0x84FA: case 0x8368: case 0x8C3B: case 0x8C3E: return t == TypedArrayType::Uint32;
        case 0x1406: return t == TypedArrayType::Float32;
        default: return false;  // FLOAT_32_UNSIGNED_INT_24_8_REV takes no array
    }
}

template <typename T> constexpr TypedArrayType arrayTypeOf() {
    if constexpr (std::is_same_v<T, float>) return TypedArrayType::Float32;
    else if constexpr (std::is_same_v<T, int32_t>) return TypedArrayType::Int32;
    else return TypedArrayType::Uint32;
}

// Float32Array or sequence<GLfloat> (Int32Array/GLint, Uint32Array/GLuint)
template <typename T>
std::vector<T> numbersOf(const Value& v, const char* method) {
    std::vector<T> out;
    auto convert = [](const Value& n) {
        if constexpr (std::is_same_v<T, float>) return static_cast<float>(n.toNumber());
        else return static_cast<T>(toUint(n));
    };
    if (auto* ta = objectAs<TypedArrayObject>(v)) {
        const size_t n = ta->length();
        if (ta->type() == arrayTypeOf<T>()) {
            out.resize(n);
            if (n) std::memcpy(out.data(), ta->data(), n * sizeof(T));
            return out;
        }
        out.reserve(n);
        for (size_t i = 0; i < n; ++i) out.push_back(convert(ta->get(static_cast<uint32_t>(i))));
        return out;
    }
    if (v.isObject() && v.asObject()->isArray()) {
        Object* a = v.asObject();
        // A sparse array may say 2^32 - 1; no buffer or uniform takes that many
        if (a->hasKeyedIndices() && a->length() > (size_t(1) << 26)) typeError(method, "The sequence is too long.");
        for (size_t i = 0; i < a->length(); ++i) out.push_back(convert(a->get(static_cast<uint32_t>(i))));
        return out;
    }
    typeError(method, "The provided value cannot be converted to a sequence.");
}

template <typename T>
std::vector<uint8_t> rawBytes(const T* values, size_t count) {
    std::vector<uint8_t> out(count * sizeof(T));
    if (!out.empty()) std::memcpy(out.data(), values, out.size());
    return out;
}

template <typename T>
std::vector<uint8_t> rawBytes(const std::vector<T>& values) { return rawBytes(values.data(), values.size()); }

void record(WebGLContextObject* ctx, WebGLCommand command) {
    ctx->gl->record(std::move(command));
    if (ctx->gl->pendingBytes() > kMaxPendingBytes && NX::WebGLRenderingContext::glAvailable()) {
        ctx->gl->flush();
    }
}

WebGLCommand cmd(WebGLOp op, std::initializer_list<uint32_t> u = {}, std::initializer_list<float> f = {}) {
    WebGLCommand c;
    c.op = op;
    size_t i = 0;
    for (uint32_t v : u) c.u[i++] = v;
    i = 0;
    for (float v : f) c.f[i++] = v;
    return c;
}

bool isTextureTarget(const WebGLContextObject* ctx, uint32_t target) {
    return target == GL::TEXTURE_2D || target == GL::TEXTURE_CUBE_MAP ||
           (ctx->version == 2 && (target == kTexture3D || target == kTexture2DArray));
}

bool isImageTarget2D(uint32_t target) { return target == GL::TEXTURE_2D || (target >= 0x8515 && target <= 0x851A); }
bool isImageTarget3D(uint32_t target) { return target == kTexture3D || target == kTexture2DArray; }

bool isBufferTarget(const WebGLContextObject* ctx, uint32_t target) {
    if (target == GL::ARRAY_BUFFER || target == GL::ELEMENT_ARRAY_BUFFER) return true;
    return ctx->version == 2 && (target == 0x8F36 || target == 0x8F37 || target == kPixelPackBuffer ||
                                 target == kPixelUnpackBuffer || target == kUniformBuffer);
}

bool isFramebufferTarget(const WebGLContextObject* ctx, uint32_t target) {
    return target == GL::FRAMEBUFFER || (ctx->version == 2 && (target == kReadFramebuffer || target == kDrawFramebuffer));
}

// Bytes of one component of a vertex attribute or index type; 0: not a type WebGL has there
uint32_t attribTypeSize(int version, uint32_t type) {
    switch (type) {
        case 0x1400: case 0x1401: return 1;
        case 0x1402: case 0x1403: return 2;
        case 0x1406: return 4;
        case 0x140B: return version == 2 ? 2 : 0;
        case 0x1404: case 0x1405: case 0x8368: case 0x8D9F: return version == 2 ? 4 : 0;
        default: return 0;
    }
}

uint32_t indexTypeSize(const WebGLContextObject* ctx, uint32_t type) {
    if (type == GL::UNSIGNED_BYTE) return 1;
    if (type == GL::UNSIGNED_SHORT) return 2;
    if (type == GL::UNSIGNED_INT && (ctx->version == 2 || ctx->extensions.count("OES_element_index_uint"))) return 4;
    return 0;
}

// The active uniform a name given to getUniformLocation stands for ("u" and "u[0]" name the
// array the driver lists as "u[0]", "u[2]" its third element); null when there is none
const UniformInfo* findUniform(const ProgramInfo& program, const std::string& name) {
    std::string base = name;
    long index = -1;
    if (!name.empty() && name.back() == ']') {
        const size_t open = name.rfind('[');
        if (open != std::string::npos && open + 2 < name.size() + 1) {
            char* end = nullptr;
            index = std::strtol(name.c_str() + open + 1, &end, 10);
            if (end == name.c_str() + open + 1 || *end != ']' || index < 0) return nullptr;
            base = name.substr(0, open);
        }
    }
    for (const UniformInfo& u : program.uniforms) {
        if (u.block >= 0) continue;
        if (u.name == name) return &u;
        const bool array = u.name.size() > 3 && u.name.compare(u.name.size() - 3, 3, "[0]") == 0;
        if (array && u.name.compare(0, u.name.size() - 3, base) == 0 && index < u.size) return &u;
    }
    return nullptr;
}

// Components of a uniform type, and whether they are read as ints
int uniformComponents(uint32_t type, bool& integer) {
    integer = false;
    switch (type) {
        case 0x1406: return 1;
        case 0x8B50: return 2;
        case 0x8B51: return 3;
        case 0x8B52: return 4;
        case 0x8B5A: return 4;
        case 0x8B5B: return 9;
        case 0x8B5C: return 16;
        case 0x8B65: case 0x8B67: return 6;
        case 0x8B66: case 0x8B69: return 8;
        case 0x8B68: case 0x8B6A: return 12;
        default: break;
    }
    integer = true;
    switch (type) {
        case 0x8B53: case 0x8B57: case 0x8DC6: return 2;
        case 0x8B54: case 0x8B58: case 0x8DC7: return 3;
        case 0x8B55: case 0x8B59: case 0x8DC8: return 4;
        default: return 1;  // int, uint, bool and samplers
    }
}

// The locations an attribute takes: one per matrix column
int attributeSlots(uint32_t type) {
    switch (type) {
        case 0x8B5A: case 0x8B65: case 0x8B66: return 2;  // mat2, mat2x3, mat2x4
        case 0x8B5B: case 0x8B67: case 0x8B68: return 3;  // mat3, mat3x2, mat3x4
        case 0x8B5C: case 0x8B69: case 0x8B6A: return 4;  // mat4, mat4x2, mat4x3
        default: return 1;
    }
}

// The sized colour formats of GLES 3.0 and their use: 1 a texture may have it, 2 a renderbuffer too
int sizedColorFormat(uint32_t format) {
    switch (format) {
        case 0x8229: case 0x822B: case 0x8051: case 0x8058:                // R8, RG8, RGB8, RGBA8
        case 0x8056: case 0x8057: case 0x8D62: case 0x8C43:                // RGBA4, RGB5_A1, RGB565, SRGB8_ALPHA8
        case 0x8059: case 0x906F: case 0x8C3A:                             // RGB10_A2, RGB10_A2UI, R11F_G11F_B10F
        case 0x822D: case 0x822F: case 0x881A: case 0x881B:                // R16F, RG16F, RGBA16F, RGB16F
        case 0x822E: case 0x8230: case 0x8814:                             // R32F, RG32F, RGBA32F
        case 0x8D7C: case 0x8D76: case 0x8D70: case 0x8D8E: case 0x8D88: case 0x8D82:  // RGBA8UI, 16UI, 32UI, 8I, 16I, 32I
            return 2;
        case 0x8F94: case 0x8F95: case 0x8F96: case 0x8F97:                // R8_SNORM, RG8_SNORM, RGB8_SNORM, RGBA8_SNORM
        case 0x8C41: case 0x8C3D: case 0x8815:                             // SRGB8, RGB9_E5, RGB32F
        case 0x8D7D: case 0x8D77: case 0x8D71: case 0x8D8F: case 0x8D89: case 0x8D83:  // RGB8UI, 16UI, 32UI, 8I, 16I, 32I
            return 1;
        default: return format >= 0x8231 && format <= 0x823C ? 2 : 0;      // R8I ... RG32UI
    }
}

// DEPTH_COMPONENT16, 24 and 32F, DEPTH24_STENCIL8, DEPTH32F_STENCIL8
bool sizedDepthFormat(uint32_t format) {
    return format == 0x81A5 || format == 0x81A6 || format == 0x8CAC || format == 0x88F0 || format == 0x8CAD;
}

// New storage is cleared by its format before a page can read it: only formats that are
// known here may reach the desktop GL, which has many more
bool renderbufferFormat(const WebGLContextObject* ctx, uint32_t format) {
    if (format == 0x84F9 || format == 0x8D48) return true;  // DEPTH_STENCIL, STENCIL_INDEX8
    if (ctx->version == 2) return sizedDepthFormat(format) || sizedColorFormat(format) == 2;
    switch (format) {
        case 0x8056: case 0x8057: case 0x8D62: case 0x81A5: return true;
        case 0x8C43: return ctx->extensions.count("EXT_sRGB") > 0;
        case 0x881A: case 0x881B: return ctx->extensions.count("EXT_color_buffer_half_float") > 0;
        case 0x8814: return ctx->extensions.count("WEBGL_color_buffer_float") > 0;
        default: return false;
    }
}

// What a program holds after a link: from the driver, or from the declarations without one
void readProgram(WebGLContextObject* ctx, uint32_t handle, ProgramInfo& program) {
    program.attributes.clear();
    program.uniforms.clear();
    program.blocks.clear();
    const auto& driver = ctx->gl->programReflection(handle);
    if (driver.known) {
        program.attributes = driver.attributes;
        for (const auto& u : driver.uniforms) program.uniforms.push_back({u.name, u.type, u.size, u.blockIndex});
        for (const auto& b : driver.blocks) program.blocks.push_back(b.name);
    } else {
        using Native = NX::WebGLRenderingContext;
        const std::string& vs = ctx->shaders[program.vertexShader].compiledSource;
        const std::string& fs = ctx->shaders[program.fragmentShader].compiledSource;
        // Attributes get the locations the page bound, the rest the lowest free
        // ones in declaration order (a matrix takes one per column)
        std::set<uint32_t> used;
        const auto declared = Native::declarations(vs, Native::isES3Shader(vs) ? "in" : "attribute");
        for (const auto& d : declared) {
            auto bound = program.boundAttribs.find(d.name);
            if (bound == program.boundAttribs.end()) continue;
            for (int s = 0; s < attributeSlots(d.type); ++s) used.insert(bound->second + s);
        }
        for (const auto& d : declared) {
            NX::WebGLRenderingContext::ActiveInfo info;
            info.name = d.name;
            info.type = d.type;
            info.size = d.size;
            auto bound = program.boundAttribs.find(d.name);
            uint32_t location = 0;
            if (bound != program.boundAttribs.end()) {
                location = bound->second;
            } else {
                auto free = [&](uint32_t at) {
                    for (int s = 0; s < attributeSlots(d.type); ++s) if (used.count(at + s)) return false;
                    return true;
                };
                while (!free(location)) ++location;
                for (int s = 0; s < attributeSlots(d.type); ++s) used.insert(location + s);
            }
            info.location = static_cast<int>(location);
            program.attributes.push_back(std::move(info));
        }
        std::set<std::string> seen;
        for (const std::string* source : {&vs, &fs}) {
            for (const auto& d : Native::declarations(*source, "uniform")) {
                if (seen.insert(d.name).second) program.uniforms.push_back({d.array ? d.name + "[0]" : d.name, d.type, d.size, -1});
            }
            for (const std::string& block : Native::declaredBlocks(*source)) {
                if (std::find(program.blocks.begin(), program.blocks.end(), block) == program.blocks.end()) program.blocks.push_back(block);
            }
        }
    }
    program.blockBindings.assign(program.blocks.size(), 0);
}

// The extensions a context of `version` has on this GL
std::vector<const char*> supportedExtensions(int version) {
    const NX::HostCaps& caps = NX::WebGLRenderingContext::hostCaps();
    std::vector<const char*> out;
    auto add = [&out](bool there, const char* name) { if (there) out.push_back(name); };
    if (version == 1) {
        add(caps.instancing, "ANGLE_instanced_arrays");
        add(true, "EXT_blend_minmax");
        add(caps.colorBufferFloat, "EXT_color_buffer_half_float");
        add(caps.colorBufferFloat, "EXT_float_blend");
        add(true, "EXT_frag_depth");
        add(caps.srgb, "EXT_sRGB");
        add(caps.shaderTextureLod, "EXT_shader_texture_lod");
        add(caps.anisotropy, "EXT_texture_filter_anisotropic");
        add(true, "OES_element_index_uint");
        add(true, "OES_fbo_render_mipmap");
        add(true, "OES_standard_derivatives");
        add(caps.floatTextures, "OES_texture_float");
        add(caps.floatTextures, "OES_texture_float_linear");
        add(caps.floatTextures, "OES_texture_half_float");
        add(caps.floatTextures, "OES_texture_half_float_linear");
        add(caps.vertexArrays, "OES_vertex_array_object");
        add(caps.colorBufferFloat, "WEBGL_color_buffer_float");
        add(caps.s3tc, "WEBGL_compressed_texture_s3tc");
        add(true, "WEBGL_debug_renderer_info");
        add(true, "WEBGL_lose_context");
        add(caps.depthTexture, "WEBGL_depth_texture");
        add(caps.drawBuffers, "WEBGL_draw_buffers");
    } else {
        add(true, "EXT_color_buffer_float");
        add(true, "EXT_color_buffer_half_float");
        add(true, "EXT_float_blend");
        add(caps.anisotropy, "EXT_texture_filter_anisotropic");
        add(true, "OES_texture_float_linear");
        add(caps.s3tc, "WEBGL_compressed_texture_s3tc");
        add(true, "WEBGL_debug_renderer_info");
        add(true, "WEBGL_lose_context");
    }
    return out;
}

std::string lowerAscii(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    return s;
}

// What a method returns while the context is lost (WebGL 1 §5.14, "if the
// webgl context lost flag is set"); false for the few that go on working
bool answerWhenLost(const std::string& name, Value& out) {
    if (name == "getError" || name == "isContextLost" || name == "loseContext" || name == "restoreContext") return false;
    if (name.rfind("create", 0) == 0) return false;   // an object, void once the context is back
    const auto starts = [&name](const char* prefix) { return name.rfind(prefix, 0) == 0; };
    out = Value::undefined();
    if (name == "getAttribLocation" || name == "getFragDataLocation") out = Value::number(-1);
    else if (name == "getUniformBlockIndex") out = Value::number(4294967295.0);
    else if (name == "getVertexAttribOffset") out = Value::number(0);
    else if (name == "checkFramebufferStatus") out = Value::number(0x8CDD);   // FRAMEBUFFER_UNSUPPORTED
    else if (name == "clientWaitSync") out = Value::number(0x911D);           // WAIT_FAILED
    else if (starts("is")) out = Value::boolean(false);
    else if (starts("get") || name == "fenceSync") out = Value::null();
    return true;
}

// Defines methods on a prototype: the call is checked for its context and number of
// arguments, then handed on. `fn` returns a Value or nothing.
class MethodTable {
public:
    explicit MethodTable(Object* target, WebGLContextObject* owner = nullptr) : target_(target), owner_(owner) {}

    template <typename Fn>
    void operator()(const char* name, size_t arity, Fn fn) const {
        // An extension's methods work on the context that made it, whatever `this` is
        WebGLContextObject* owner = owner_;
        auto* method = new Function(name, BuiltinFn([name, arity, owner, fn](const Info& info) -> Value {
            WebGLContextObject* ctx = owner ? owner : self(info, name);
            if (info.argumentCount() < arity) {
                typeError(name, std::to_string(arity) + " arguments required, but only " +
                                    std::to_string(info.argumentCount()) + " present.");
            }
            if (Value answer; ctx->lost && answerWhenLost(name, answer)) return answer;
            if constexpr (std::is_void_v<decltype(fn(ctx, info))>) {
                fn(ctx, info);
                return Value::undefined();
            } else {
                return fn(ctx, info);
            }
        }), arity);
        if (owner) method->retain(owner);
        defineMethod(target_, name, Value::object(method));
    }

private:
    Object* target_;
    WebGLContextObject* owner_;
};

} // namespace

// ==================================================================
// The interfaces, one install function per part of the API
// ==================================================================

namespace {

// What the methods need from the page they are on
struct Page {
    std::function<TypedArrayObject*(TypedArrayType, size_t)> newArray;
    std::function<Object*(const char*)> prototype;  // by interface name
    std::function<bool(const Value&, ImagePixels&)> image;
    std::function<void(WebGLContextObject*)> renew;   // a new drawing buffer without any objects
    std::function<void(WebGLContextObject*, bool restored)> announce;   // webglcontextlost or webglcontextrestored, as a task

    template <typename T>
    Value array(const std::vector<T>& values) const {
        TypedArrayObject* a = newArray(arrayTypeOf<T>(), values.size());
        if (!values.empty()) std::memcpy(a->data(), values.data(), values.size() * sizeof(T));
        return Value::object(a);
    }

    // A new WebGL object of `kind`, created in GL by `op` at the next flush
    Value create(WebGLContextObject* ctx, HandleKind kind, WebGLOp op, uint32_t arg = 0) const {
        const uint32_t handle = ctx->gl->newHandle();
        auto* obj = new WebGLHandleObject(kind, handle, ctx);
        obj->setPrototype(prototype(interfaceOf(kind)));
        ctx->wrappers[handle] = obj;
        ctx->gcWrite(obj);
        record(ctx, cmd(op, {handle, arg}));
        return Value::object(obj);
    }
};
using PagePtr = std::shared_ptr<Page>;

Value wrapperOf(WebGLContextObject* ctx, uint32_t handle) {
    auto it = handle ? ctx->wrappers.find(handle) : ctx->wrappers.end();
    return it == ctx->wrappers.end() ? Value::null() : Value::object(it->second);
}

// ---- Extensions ----

void installVertexArrays(const MethodTable& def, const PagePtr& page, const char* suffix) {
    static const char* const kNames[2][4] = {
        {"createVertexArray", "deleteVertexArray", "isVertexArray", "bindVertexArray"},
        {"createVertexArrayOES", "deleteVertexArrayOES", "isVertexArrayOES", "bindVertexArrayOES"}};
    const auto& names = kNames[*suffix ? 1 : 0];
    def(names[0], 0, [page](WebGLContextObject* ctx, const Info&) {
        Value v = page->create(ctx, HandleKind::VertexArray, WebGLOp::CreateVertexArray);
        ctx->vertexArrays[objectAs<WebGLHandleObject>(v)->handle];
        return v;
    });
    def(names[1], 1, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t v = takeHandle(ctx, info.argument(0), HandleKind::VertexArray, "deleteVertexArray");
        if (!v) return;
        if (ctx->vertexArray == v) ctx->vertexArray = 0;
        ctx->vertexArrays.erase(v);
        record(ctx, cmd(WebGLOp::DeleteVertexArray, {v}));
    });
    def(names[2], 1, [](WebGLContextObject* ctx, const Info& info) {
        auto* h = objectAs<WebGLHandleObject>(info.argument(0));
        return Value::boolean(h && h->kind == HandleKind::VertexArray && h->owner == ctx && !h->deleted && h->handle >= ctx->firstHandle && h->used);
    });
    def(names[3], 1, [](WebGLContextObject* ctx, const Info& info) {
        bool bad = false;
        auto* h = objectOf(ctx, info.argument(0), HandleKind::VertexArray, "bindVertexArray", &bad);
        if (bad) return;
        if (h) h->used = true;
        ctx->vertexArray = h ? h->handle : 0;
        record(ctx, cmd(WebGLOp::BindVertexArray, {ctx->vertexArray}));
    });
}

bool drawable(WebGLContextObject* ctx, uint32_t mode, int32_t count, int32_t instances) {
    if (mode > GL::TRIANGLE_FAN) ctx->setError(kInvalidEnum);
    else if (count < 0 || instances < 0) ctx->setError(kInvalidValue);
    else if (!ctx->currentProgram || !ctx->programs[ctx->currentProgram].linked) ctx->setError(kInvalidOperation);
    else return true;
    return false;
}

void drawArrays(WebGLContextObject* ctx, uint32_t mode, int32_t first, int32_t count, int32_t instances, bool instanced) {
    if (!drawable(ctx, mode, count, instances)) return;
    if (first < 0) { ctx->setError(kInvalidValue); return; }
    if (int64_t(first) + count > 0x7FFFFFFF) { ctx->setError(kInvalidOperation); return; }
    if (count == 0 || instances == 0) return;
    record(ctx, cmd(instanced ? WebGLOp::DrawArraysInstanced : WebGLOp::DrawArrays,
                    {mode, static_cast<uint32_t>(first), static_cast<uint32_t>(count), static_cast<uint32_t>(instances)}));
}

void drawElements(WebGLContextObject* ctx, uint32_t mode, int32_t count, uint32_t type, int64_t offset, int32_t instances, bool instanced) {
    if (!drawable(ctx, mode, count, instances)) return;
    const uint32_t size = indexTypeSize(ctx, type);
    if (!size) { ctx->setError(kInvalidEnum); return; }
    if (offset < 0) { ctx->setError(kInvalidValue); return; }
    const uint32_t elements = ctx->vao().elementBuffer;
    if (!elements || offset % size) { ctx->setError(kInvalidOperation); return; }
    if (count == 0 || instances == 0) return;
    if (uint64_t(offset) + uint64_t(count) * size > ctx->bufferInfo[elements].size) { ctx->setError(kInvalidOperation); return; }
    record(ctx, cmd(instanced ? WebGLOp::DrawElementsInstanced : WebGLOp::DrawElements,
                    {mode, static_cast<uint32_t>(count), type, static_cast<uint32_t>(offset), static_cast<uint32_t>(instances)}));
}

void installInstancing(const MethodTable& def, const char* suffix) {
    static const char* const kNames[2][3] = {
        {"drawArraysInstanced", "drawElementsInstanced", "vertexAttribDivisor"},
        {"drawArraysInstancedANGLE", "drawElementsInstancedANGLE", "vertexAttribDivisorANGLE"}};
    const auto& names = kNames[*suffix ? 1 : 0];
    def(names[0], 4, [](WebGLContextObject* ctx, const Info& info) {
        drawArrays(ctx, u32(info, 0), i32(info, 1), i32(info, 2), i32(info, 3), true);
    });
    def(names[1], 5, [](WebGLContextObject* ctx, const Info& info) {
        drawElements(ctx, u32(info, 0), i32(info, 1), u32(info, 2), offsetOf(info, 3), i32(info, 4), true);
    });
    def(names[2], 2, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t index = u32(info, 0), divisor = u32(info, 1);
        if (index >= kMaxAttribs) { ctx->setError(kInvalidValue); return; }
        ctx->vao().attribs[index].divisor = divisor;
        record(ctx, cmd(WebGLOp::VertexAttribDivisor, {index, divisor}));
    });
}

void installDrawBuffers(const MethodTable& def, const char* name) {
    def(name, 1, [](WebGLContextObject* ctx, const Info& info) {
        std::vector<uint32_t> buffers = numbersOf<uint32_t>(info.argument(0), "drawBuffers");
        if (buffers.size() > static_cast<size_t>(NX::WebGLRenderingContext::hostCaps().maxDrawBuffers)) {
            ctx->setError(kInvalidValue);
            return;
        }
        // The drawing buffer takes [BACK] or [NONE]; a framebuffer its own attachment i, or NONE, at place i
        bool ok = ctx->drawFramebuffer || buffers.size() == 1;
        for (size_t i = 0; i < buffers.size(); ++i) {
            if (buffers[i] != 0 && buffers[i] != (ctx->drawFramebuffer ? 0x8CE0 + i : 0x0405)) ok = false;
        }
        if (!ok) { ctx->setError(kInvalidOperation); return; }
        if (!ctx->drawFramebuffer) ctx->drawBuffers = buffers;
        WebGLCommand c = cmd(WebGLOp::DrawBuffers);
        c.data = rawBytes(buffers);
        record(ctx, std::move(c));
    });
}

Value extensionObject(WebGLContextObject* ctx, const PagePtr& page, const std::string& name) {
    auto existing = ctx->extensions.find(name);
    if (existing != ctx->extensions.end()) return Value::object(existing->second);
    auto* obj = new Object();
    ctx->extensions[name] = obj;
    ctx->gcWrite(obj);
    MethodTable def(obj, ctx);
    auto constants = [obj](std::initializer_list<WebGLConstant> list) {
        for (const WebGLConstant& c : list) defineConstant(obj, c.name, Value::number(c.value));
    };
    if (name == "ANGLE_instanced_arrays") {
        constants({{"VERTEX_ATTRIB_ARRAY_DIVISOR_ANGLE", 0x88FE}});
        installInstancing(def, "ANGLE");
    } else if (name == "OES_vertex_array_object") {
        constants({{"VERTEX_ARRAY_BINDING_OES", 0x85B5}});
        installVertexArrays(def, page, "OES");
    } else if (name == "WEBGL_draw_buffers") {
        for (uint32_t i = 0; i < 16; ++i) {
            defineConstant(obj, "COLOR_ATTACHMENT" + std::to_string(i) + "_WEBGL", Value::number(0x8CE0 + i));
            defineConstant(obj, "DRAW_BUFFER" + std::to_string(i) + "_WEBGL", Value::number(0x8825 + i));
        }
        constants({{"MAX_COLOR_ATTACHMENTS_WEBGL", 0x8CDF}, {"MAX_DRAW_BUFFERS_WEBGL", 0x8824}});
        installDrawBuffers(def, "drawBuffersWEBGL");
    } else if (name == "EXT_blend_minmax") {
        constants({{"MIN_EXT", 0x8007}, {"MAX_EXT", 0x8008}});
    } else if (name == "EXT_texture_filter_anisotropic") {
        constants({{"TEXTURE_MAX_ANISOTROPY_EXT", 0x84FE}, {"MAX_TEXTURE_MAX_ANISOTROPY_EXT", 0x84FF}});
    } else if (name == "EXT_sRGB") {
        constants({{"SRGB_EXT", 0x8C40}, {"SRGB_ALPHA_EXT", 0x8C42}, {"SRGB8_ALPHA8_EXT", 0x8C43},
                   {"FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING_EXT", 0x8210}});
    } else if (name == "OES_standard_derivatives") {
        constants({{"FRAGMENT_SHADER_DERIVATIVE_HINT_OES", 0x8B8B}});
    } else if (name == "OES_texture_half_float") {
        constants({{"HALF_FLOAT_OES", 0x8D61}});
    } else if (name == "WEBGL_depth_texture") {
        constants({{"UNSIGNED_INT_24_8_WEBGL", 0x84FA}});
    } else if (name == "EXT_color_buffer_half_float") {
        constants({{"RGBA16F_EXT", 0x881A}, {"RGB16F_EXT", 0x881B}, {"FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE_EXT", 0x8211},
                   {"UNSIGNED_NORMALIZED_EXT", 0x8C17}});
    } else if (name == "WEBGL_color_buffer_float") {
        constants({{"RGBA32F_EXT", 0x8814}, {"FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE_EXT", 0x8211}, {"UNSIGNED_NORMALIZED_EXT", 0x8C17}});
    } else if (name == "WEBGL_compressed_texture_s3tc") {
        constants({{"COMPRESSED_RGB_S3TC_DXT1_EXT", 0x83F0}, {"COMPRESSED_RGBA_S3TC_DXT1_EXT", 0x83F1},
                   {"COMPRESSED_RGBA_S3TC_DXT3_EXT", 0x83F2}, {"COMPRESSED_RGBA_S3TC_DXT5_EXT", 0x83F3}});
    } else if (name == "WEBGL_debug_renderer_info") {
        constants({{"UNMASKED_VENDOR_WEBGL", 0x9245}, {"UNMASKED_RENDERER_WEBGL", 0x9246}});
    } else if (name == "WEBGL_lose_context") {
        def("loseContext", 0, [page](WebGLContextObject* ctx, const Info&) {
            if (ctx->lost) { ctx->setError(kInvalidOperation); return; }
            ctx->lost = true;
            ctx->restorable = false;
            ctx->error = 0x9242;   // CONTEXT_LOST_WEBGL, once
            page->renew(ctx);
            page->announce(ctx, false);
        });
        def("restoreContext", 0, [page](WebGLContextObject* ctx, const Info&) {
            if (!ctx->lost || !ctx->restorable) { ctx->setError(kInvalidOperation); return; }
            ctx->restorable = false;
            page->announce(ctx, true);
        });
    }
    return Value::object(obj);
}

// ---- Context and state ----

Value getParameter(WebGLContextObject* ctx, const PagePtr& page, uint32_t name) {
    const NX::HostCaps& caps = NX::WebGLRenderingContext::hostCaps();
    const NX::WebGLContextAttributes& attributes = ctx->gl->attributes();
    const bool two = ctx->version == 2;
    auto num = [](double v) { return Value::number(v); };
    auto bound = [ctx](uint32_t handle) { return wrapperOf(ctx, handle); };
    switch (name) {
        case 0x1F00: return str("Zepra");           // VENDOR
        case 0x1F01: return str("NXRender WebGL");  // RENDERER
        // WEBGL_debug_renderer_info: the same, so that a page can't tell people apart by their graphics card
        case 0x9245: case 0x9246:
            if (!ctx->extensions.count("WEBGL_debug_renderer_info")) break;
            return str(name == 0x9245 ? "Zepra" : "NXRender WebGL");
        case 0x1F02: return str(two ? "WebGL 2.0 (OpenGL ES 3.0 on NXRender)" : "WebGL 1.0 (OpenGL ES 2.0 on NXRender)");
        case 0x8B8C: return str(two ? "WebGL GLSL ES 3.00 (OpenGL ES GLSL ES 3.0 on NXRender)"
                                    : "WebGL GLSL ES 1.0 (OpenGL ES GLSL ES 1.0 on NXRender)");
        case 0x0D33: return num(caps.maxTextureSize);
        case 0x851C: return num(caps.maxCubeMapSize);
        case 0x84E8: return num(caps.maxRenderbufferSize);
        case 0x0D3A: return page->array(std::vector<int32_t>{caps.maxViewportDims[0], caps.maxViewportDims[1]});
        case 0x8869: return num(kMaxAttribs);
        case 0x8872: return num(caps.maxTextureUnits);
        case 0x8B4C: return num(caps.maxVertexTextureUnits);
        case 0x8B4D: return num(caps.maxCombinedTextureUnits);
        case 0x8DFB: return num(caps.maxVertexUniformVectors);
        case 0x8DFC: return num(caps.maxVaryingVectors);
        case 0x8DFD: return num(caps.maxFragmentUniformVectors);
        case 0x846D: return page->array(std::vector<float>{caps.pointSizeRange[0], caps.pointSizeRange[1]});
        case 0x846E: return page->array(std::vector<float>{caps.lineWidthRange[0], caps.lineWidthRange[1]});
        case 0x84FF: if (!caps.anisotropy) break; return num(caps.maxAnisotropy);
        case 0x8CDF: if (!two && !ctx->extensions.count("WEBGL_draw_buffers")) break; return num(caps.maxColorAttachments);
        case 0x8824: if (!two && !ctx->extensions.count("WEBGL_draw_buffers")) break; return num(caps.maxDrawBuffers);
        case 0x86A3: {  // COMPRESSED_TEXTURE_FORMATS
            std::vector<uint32_t> formats;
            if (ctx->extensions.count("WEBGL_compressed_texture_s3tc")) formats = {0x83F0, 0x83F1, 0x83F2, 0x83F3};
            return page->array(formats);
        }
        case 0x8B9A: return num(GL::UNSIGNED_BYTE);  // IMPLEMENTATION_COLOR_READ_TYPE
        case 0x8B9B: return num(GL::RGBA);           // IMPLEMENTATION_COLOR_READ_FORMAT
        case 0x0D50: return num(4);                                                     // SUBPIXEL_BITS
        case 0x0D52: case 0x0D53: case 0x0D54: return num(8);                           // RED_BITS, ...
        case 0x0D55: return num(attributes.alpha ? 8 : 0);
        case 0x0D56: return num(attributes.depth || attributes.stencil ? 24 : 0);
        case 0x0D57: return num(attributes.stencil ? 8 : 0);
        case 0x80A8: return num(!ctx->drawFramebuffer && attributes.antialias && caps.maxSamples > 1 ? 1 : 0);  // SAMPLE_BUFFERS
        case 0x80A9: return num(!ctx->drawFramebuffer && attributes.antialias && caps.maxSamples > 1 ? std::min(caps.maxSamples, 4) : 0);
        case GL::UNPACK_ALIGNMENT: return num(ctx->unpack.alignment);
        case GL::PACK_ALIGNMENT: return num(ctx->pack.alignment);
        case GL::UNPACK_FLIP_Y_WEBGL: return Value::boolean(ctx->unpackFlipY);
        case GL::UNPACK_PREMULTIPLY_ALPHA_WEBGL: return Value::boolean(ctx->unpackPremultiply);
        case 0x9243: return num(ctx->unpackColorspace);
        case 0x84E0: return num(kTexture0 + ctx->activeTexture);
        case 0x8B8D: return bound(ctx->currentProgram);
        case 0x8894: return bound(ctx->boundBuffer(GL::ARRAY_BUFFER));
        case 0x8895: return bound(ctx->vao().elementBuffer);
        case 0x8069: return bound(ctx->boundTexture(GL::TEXTURE_2D));
        case 0x8514: return bound(ctx->boundTexture(GL::TEXTURE_CUBE_MAP));
        case 0x8CA6: return bound(ctx->drawFramebuffer);
        case 0x8CA7: return bound(ctx->renderbuffer);
        case 0x85B5: return bound(ctx->vertexArray);
        case 0x0BE2: case 0x0B44: case 0x0B71: case 0x0BD0: case 0x8037: case 0x0C11: case 0x0B90: case 0x809E: case 0x80A0:
            return Value::boolean(ctx->enabled.count(name) > 0);
        default: break;
    }
    if (name >= 0x8825 && name < 0x8835 && (two || ctx->extensions.count("WEBGL_draw_buffers"))) {  // DRAW_BUFFERi
        const size_t i = name - 0x8825;
        return num(i < ctx->drawBuffers.size() && !ctx->drawFramebuffer ? ctx->drawBuffers[i] : ctx->drawFramebuffer && i == 0 ? 0x8CE0 : 0);
    }
    if (two) {
        switch (name) {
            case 0x8073: return num(caps.max3DTextureSize);
            case 0x88FF: return num(caps.maxArrayLayers);
            case 0x8D57: return num(caps.maxSamples);
            case 0x8A2F: return num(caps.maxUniformBufferBindings);
            case 0x8A34: return num(caps.uniformBufferOffsetAlignment);
            case 0x8A30: return num(caps.maxUniformBlockSize);
            case 0x8A2B: return num(caps.maxVertexUniformBlocks);
            case 0x8A2D: return num(caps.maxFragmentUniformBlocks);
            case 0x8A2E: return num(caps.maxVertexUniformBlocks + caps.maxFragmentUniformBlocks);
            case 0x8B4A: return num(caps.maxVertexUniformVectors * 4.0);
            case 0x8B49: return num(caps.maxFragmentUniformVectors * 4.0);
            case 0x8A31: return num(caps.maxVertexUniformVectors * 4.0 + caps.maxVertexUniformBlocks * (caps.maxUniformBlockSize / 4.0));
            case 0x8A33: return num(caps.maxFragmentUniformVectors * 4.0 + caps.maxFragmentUniformBlocks * (caps.maxUniformBlockSize / 4.0));
            case 0x8B4B: case 0x9122: case 0x9125: return num(caps.maxVaryingVectors * 4.0);
            case 0x80E8: case 0x80E9: return num(1048576);                              // MAX_ELEMENTS_VERTICES, _INDICES
            case 0x8D6B: return num(4294967294.0);                                      // MAX_ELEMENT_INDEX
            case 0x84FD: return num(2);                                                 // MAX_TEXTURE_LOD_BIAS
            case 0x8904: return num(-8);                                                // MIN_PROGRAM_TEXEL_OFFSET
            case 0x8905: return num(7);
            case 0x9111: case 0x9247: return num(0);                                    // MAX_SERVER_WAIT_TIMEOUT, MAX_CLIENT_WAIT_TIMEOUT_WEBGL
            case 0x8C8A: case 0x8C8B: case 0x8C80: return num(4);                       // transform feedback limits
            case 0x8C89: return Value::boolean(ctx->enabled.count(name) > 0);
            case 0x8F36: case 0x8F37: return bound(ctx->boundBuffer(name));             // COPY_READ/WRITE_BUFFER_BINDING
            case 0x88ED: return bound(ctx->boundBuffer(kPixelPackBuffer));
            case 0x88EF: return bound(ctx->boundBuffer(kPixelUnpackBuffer));
            case 0x8A28: return bound(ctx->boundBuffer(kUniformBuffer));
            case 0x8C1D: return bound(ctx->boundTexture(kTexture2DArray));
            case 0x806A: return bound(ctx->boundTexture(kTexture3D));
            case 0x8CAA: return bound(ctx->readFramebuffer);
            case 0x8919: { auto it = ctx->samplers.find(ctx->activeTexture); return bound(it == ctx->samplers.end() ? 0 : it->second); }
            case 0x8E25: case 0x8C8F: return Value::null();                             // transform feedback bindings
            case 0x0C02: return num(ctx->readFramebuffer ? 0x8CE0 : 0x0405);            // READ_BUFFER
            case 0x0CF2: return num(ctx->unpack.rowLength);
            case 0x0CF3: return num(ctx->unpack.skipRows);
            case 0x0CF4: return num(ctx->unpack.skipPixels);
            case 0x806E: return num(ctx->unpack.imageHeight);
            case 0x806D: return num(ctx->unpack.skipImages);
            case 0x0D02: return num(ctx->pack.rowLength);
            case 0x0D03: return num(ctx->pack.skipRows);
            case 0x0D04: return num(ctx->pack.skipPixels);
            default: break;
        }
    }
    auto it = ctx->state.find(name);
    if (it == ctx->state.end()) {
        ctx->setError(kInvalidEnum);
        return Value::null();
    }
    const std::vector<double>& v = it->second;
    switch (name) {
        case 0x0C22: case 0x8005: case 0x0B70: return page->array(std::vector<float>(v.begin(), v.end()));  // COLOR_CLEAR_VALUE, BLEND_COLOR, DEPTH_RANGE
        case 0x0BA2: case 0x0C10: return page->array(std::vector<int32_t>(v.begin(), v.end()));             // VIEWPORT, SCISSOR_BOX
        case 0x0B72: case 0x80AB: return Value::boolean(v[0] != 0);                                         // DEPTH_WRITEMASK, SAMPLE_COVERAGE_INVERT
        case 0x0C23: {                                                                                      // COLOR_WRITEMASK
            auto* mask = new Array();
            for (double b : v) mask->push(Value::boolean(b != 0));
            return Value::object(mask);
        }
        default: return num(v[0]);
    }
}

void installState(const MethodTable& def, const PagePtr& page, int version) {
    def("getContextAttributes", 0, [](WebGLContextObject* ctx, const Info&) {
        const NX::WebGLContextAttributes& a = ctx->gl->attributes();
        auto* out = new Object();
        out->set("alpha", Value::boolean(a.alpha));
        out->set("depth", Value::boolean(a.depth));
        out->set("stencil", Value::boolean(a.stencil));
        out->set("antialias", Value::boolean(a.antialias));
        out->set("premultipliedAlpha", Value::boolean(a.premultipliedAlpha));
        out->set("preserveDrawingBuffer", Value::boolean(a.preserveDrawingBuffer));
        out->set("failIfMajorPerformanceCaveat", Value::boolean(false));
        out->set("powerPreference", str("default"));
        out->set("desynchronized", Value::boolean(false));
        out->set("xrCompatible", Value::boolean(false));
        return Value::object(out);
    });
    def("isContextLost", 0, [](WebGLContextObject* ctx, const Info&) { return Value::boolean(ctx->lost); });
    def("getSupportedExtensions", 0, [](WebGLContextObject* ctx, const Info&) {
        auto* out = new Array();
        for (const char* name : supportedExtensions(ctx->version)) out->push(str(name));
        return Value::object(out);
    });
    def("getExtension", 1, [page](WebGLContextObject* ctx, const Info& info) {
        const std::string asked = lowerAscii(info.argument(0).toString());
        for (const char* name : supportedExtensions(ctx->version)) {
            if (lowerAscii(name) == asked) return extensionObject(ctx, page, name);
        }
        return Value::null();
    });
    def("getError", 0, [](WebGLContextObject* ctx, const Info&) {
        uint32_t e = ctx->error;
        ctx->error = 0;
        // Errors only the driver or the check of a draw call finds
        if (!e) e = ctx->gl->takeError();
        return Value::number(e);
    });
    def("flush", 0, [](WebGLContextObject*, const Info&) {});
    def("finish", 0, [](WebGLContextObject* ctx, const Info&) { ctx->gl->flush(); });
    def("hint", 2, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t target = u32(info, 0), mode = u32(info, 1);
        if ((target != 0x8192 && target != 0x8B8B) || mode < 0x1100 || mode > 0x1102) { ctx->setError(kInvalidEnum); return; }
        ctx->state[target] = {double(mode)};
    });
    def("getParameter", 1, [page](WebGLContextObject* ctx, const Info& info) { return getParameter(ctx, page, u32(info, 0)); });

    auto capability = [version](WebGLContextObject* ctx, uint32_t cap) {
        static const uint32_t kCaps[] = {0x0BE2, 0x0B44, 0x0B71, 0x0BD0, 0x8037, 0x809E, 0x80A0, 0x0C11, 0x0B90};
        if (std::find(std::begin(kCaps), std::end(kCaps), cap) != std::end(kCaps) || (version == 2 && cap == 0x8C89)) return true;
        ctx->setError(kInvalidEnum);
        return false;
    };
    def("isEnabled", 1, [capability](WebGLContextObject* ctx, const Info& info) {
        const uint32_t cap = u32(info, 0);
        return Value::boolean(capability(ctx, cap) && ctx->enabled.count(cap) > 0);
    });
    def("enable", 1, [capability](WebGLContextObject* ctx, const Info& info) {
        const uint32_t cap = u32(info, 0);
        if (!capability(ctx, cap)) return;
        ctx->enabled.insert(cap);
        record(ctx, cmd(WebGLOp::Enable, {cap}));
    });
    def("disable", 1, [capability](WebGLContextObject* ctx, const Info& info) {
        const uint32_t cap = u32(info, 0);
        if (!capability(ctx, cap)) return;
        ctx->enabled.erase(cap);
        record(ctx, cmd(WebGLOp::Disable, {cap}));
    });

    for (const bool scissor : {false, true}) {
        def(scissor ? "scissor" : "viewport", 4, [scissor](WebGLContextObject* ctx, const Info& info) {
            const int32_t v[4] = {i32(info, 0), i32(info, 1), i32(info, 2), i32(info, 3)};
            if (v[2] < 0 || v[3] < 0) { ctx->setError(kInvalidValue); return; }
            ctx->state[scissor ? 0x0C10 : 0x0BA2] = {double(v[0]), double(v[1]), double(v[2]), double(v[3])};
            record(ctx, cmd(scissor ? WebGLOp::Scissor : WebGLOp::Viewport,
                            {uint32_t(v[0]), uint32_t(v[1]), uint32_t(v[2]), uint32_t(v[3])}));
        });
    }
    def("clearColor", 4, [version](WebGLContextObject* ctx, const Info& info) {
        float v[4];
        for (int i = 0; i < 4; ++i) {
            v[i] = f32(info, i);
            if (std::isnan(v[i])) v[i] = 0;
            // WebGL 2 clears float buffers with values outside 0..1 too
            if (version == 1 && !ctx->extensions.count("WEBGL_color_buffer_float")) v[i] = std::clamp(v[i], 0.0f, 1.0f);
        }
        ctx->state[0x0C22] = {v[0], v[1], v[2], v[3]};
        record(ctx, cmd(WebGLOp::ClearColor, {}, {v[0], v[1], v[2], v[3]}));
    });
    def("clearDepth", 1, [](WebGLContextObject* ctx, const Info& info) {
        const float v = std::clamp(f32(info, 0), 0.0f, 1.0f);
        ctx->state[0x0B73] = {v};
        record(ctx, cmd(WebGLOp::ClearDepth, {}, {v}));
    });
    def("clearStencil", 1, [](WebGLContextObject* ctx, const Info& info) {
        ctx->state[0x0B91] = {double(i32(info, 0))};
        record(ctx, cmd(WebGLOp::ClearStencil, {u32(info, 0)}));
    });
    def("clear", 1, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t mask = u32(info, 0);
        if (mask & ~(GL::COLOR_BUFFER_BIT | GL::DEPTH_BUFFER_BIT | GL::STENCIL_BUFFER_BIT)) { ctx->setError(kInvalidValue); return; }
        record(ctx, cmd(WebGLOp::Clear, {mask}));
    });

    auto blendFunc = [](WebGLContextObject* ctx, uint32_t srcRgb, uint32_t dstRgb, uint32_t srcAlpha, uint32_t dstAlpha) {
        auto factor = [](uint32_t f) { return f <= 1 || (f >= 0x0300 && f <= 0x0308) || (f >= 0x8001 && f <= 0x8004); };
        if (!factor(srcRgb) || !factor(dstRgb) || !factor(srcAlpha) || !factor(dstAlpha)) { ctx->setError(kInvalidEnum); return; }
        ctx->state[0x80C9] = {double(srcRgb)};
        ctx->state[0x80C8] = {double(dstRgb)};
        ctx->state[0x80CB] = {double(srcAlpha)};
        ctx->state[0x80CA] = {double(dstAlpha)};
        record(ctx, cmd(WebGLOp::BlendFuncSeparate, {srcRgb, dstRgb, srcAlpha, dstAlpha}));
    };
    def("blendFunc", 2, [blendFunc](WebGLContextObject* ctx, const Info& info) {
        const uint32_t s = u32(info, 0), d = u32(info, 1);
        blendFunc(ctx, s, d, s, d);
    });
    def("blendFuncSeparate", 4, [blendFunc](WebGLContextObject* ctx, const Info& info) {
        blendFunc(ctx, u32(info, 0), u32(info, 1), u32(info, 2), u32(info, 3));
    });
    auto blendEquation = [version](WebGLContextObject* ctx, uint32_t rgb, uint32_t alpha) {
        auto valid = [&](uint32_t e) {
            return e == 0x8006 || e == 0x800A || e == 0x800B ||
                   ((e == 0x8007 || e == 0x8008) && (version == 2 || ctx->extensions.count("EXT_blend_minmax")));
        };
        if (!valid(rgb) || !valid(alpha)) { ctx->setError(kInvalidEnum); return; }
        ctx->state[0x8009] = {double(rgb)};
        ctx->state[0x883D] = {double(alpha)};
        record(ctx, cmd(WebGLOp::BlendEquationSeparate, {rgb, alpha}));
    };
    def("blendEquation", 1, [blendEquation](WebGLContextObject* ctx, const Info& info) {
        const uint32_t e = u32(info, 0);
        blendEquation(ctx, e, e);
    });
    def("blendEquationSeparate", 2, [blendEquation](WebGLContextObject* ctx, const Info& info) {
        blendEquation(ctx, u32(info, 0), u32(info, 1));
    });
    def("blendColor", 4, [](WebGLContextObject* ctx, const Info& info) {
        const float v[4] = {f32(info, 0), f32(info, 1), f32(info, 2), f32(info, 3)};
        ctx->state[0x8005] = {v[0], v[1], v[2], v[3]};
        record(ctx, cmd(WebGLOp::BlendColor, {}, {v[0], v[1], v[2], v[3]}));
    });
    def("depthFunc", 1, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t f = u32(info, 0);
        if (f < 0x0200 || f > 0x0207) { ctx->setError(kInvalidEnum); return; }
        ctx->state[0x0B74] = {double(f)};
        record(ctx, cmd(WebGLOp::DepthFunc, {f}));
    });
    def("depthMask", 1, [](WebGLContextObject* ctx, const Info& info) {
        ctx->state[0x0B72] = {flag(info, 0) ? 1.0 : 0.0};
        record(ctx, cmd(WebGLOp::DepthMask, {flag(info, 0) ? 1u : 0u}));
    });
    def("depthRange", 2, [](WebGLContextObject* ctx, const Info& info) {
        const float n = std::clamp(f32(info, 0), 0.0f, 1.0f), f = std::clamp(f32(info, 1), 0.0f, 1.0f);
        if (n > f) { ctx->setError(kInvalidOperation); return; }
        ctx->state[0x0B70] = {n, f};
        record(ctx, cmd(WebGLOp::DepthRange, {}, {n, f}));
    });
    def("colorMask", 4, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t v[4] = {flag(info, 0), flag(info, 1), flag(info, 2), flag(info, 3)};
        ctx->state[0x0C23] = {double(v[0]), double(v[1]), double(v[2]), double(v[3])};
        record(ctx, cmd(WebGLOp::ColorMask, {v[0], v[1], v[2], v[3]}));
    });

    // Stencil state is kept per face: `first` is the front value's name, `second` the back one's
    auto isFace = [](uint32_t f) { return f == 0x0404 || f == 0x0405 || f == 0x0408; };
    auto faces = [](WebGLContextObject* ctx, uint32_t face, std::initializer_list<std::pair<uint32_t, uint32_t>> names,
                    std::initializer_list<double> values) {
        auto value = values.begin();
        for (const auto& [front, back] : names) {
            if (face != 0x0405) ctx->state[front] = {*value};
            if (face != 0x0404) ctx->state[back] = {*value};
            ++value;
        }
    };
    auto stencilFunc = [faces, isFace](WebGLContextObject* ctx, uint32_t face, uint32_t func, int32_t ref, uint32_t mask) {
        if (!isFace(face) || func < 0x0200 || func > 0x0207) { ctx->setError(kInvalidEnum); return; }
        faces(ctx, face, {{0x0B92, 0x8800}, {0x0B97, 0x8CA3}, {0x0B93, 0x8CA4}}, {double(func), double(ref), double(mask)});
        record(ctx, cmd(WebGLOp::StencilFuncSeparate, {face, func, uint32_t(ref), mask}));
    };
    def("stencilFunc", 3, [stencilFunc](WebGLContextObject* ctx, const Info& info) {
        stencilFunc(ctx, 0x0408, u32(info, 0), i32(info, 1), u32(info, 2));
    });
    def("stencilFuncSeparate", 4, [stencilFunc](WebGLContextObject* ctx, const Info& info) {
        stencilFunc(ctx, u32(info, 0), u32(info, 1), i32(info, 2), u32(info, 3));
    });
    auto stencilOp = [faces, isFace](WebGLContextObject* ctx, uint32_t face, uint32_t fail, uint32_t zfail, uint32_t zpass) {
        auto valid = [](uint32_t op) { return op == 0 || (op >= 0x1E00 && op <= 0x1E03) || op == 0x150A || op == 0x8507 || op == 0x8508; };
        if (!isFace(face) || !valid(fail) || !valid(zfail) || !valid(zpass)) { ctx->setError(kInvalidEnum); return; }
        faces(ctx, face, {{0x0B94, 0x8801}, {0x0B95, 0x8802}, {0x0B96, 0x8803}}, {double(fail), double(zfail), double(zpass)});
        record(ctx, cmd(WebGLOp::StencilOpSeparate, {face, fail, zfail, zpass}));
    };
    def("stencilOp", 3, [stencilOp](WebGLContextObject* ctx, const Info& info) {
        stencilOp(ctx, 0x0408, u32(info, 0), u32(info, 1), u32(info, 2));
    });
    def("stencilOpSeparate", 4, [stencilOp](WebGLContextObject* ctx, const Info& info) {
        stencilOp(ctx, u32(info, 0), u32(info, 1), u32(info, 2), u32(info, 3));
    });
    auto stencilMask = [faces, isFace](WebGLContextObject* ctx, uint32_t face, uint32_t mask) {
        if (!isFace(face)) { ctx->setError(kInvalidEnum); return; }
        faces(ctx, face, {{0x0B98, 0x8CA5}}, {double(mask)});
        record(ctx, cmd(WebGLOp::StencilMaskSeparate, {face, mask}));
    };
    def("stencilMask", 1, [stencilMask](WebGLContextObject* ctx, const Info& info) { stencilMask(ctx, 0x0408, u32(info, 0)); });
    def("stencilMaskSeparate", 2, [stencilMask](WebGLContextObject* ctx, const Info& info) {
        stencilMask(ctx, u32(info, 0), u32(info, 1));
    });
    def("cullFace", 1, [isFace](WebGLContextObject* ctx, const Info& info) {
        const uint32_t f = u32(info, 0);
        if (!isFace(f)) { ctx->setError(kInvalidEnum); return; }
        ctx->state[0x0B45] = {double(f)};
        record(ctx, cmd(WebGLOp::CullFace, {f}));
    });
    def("frontFace", 1, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t f = u32(info, 0);
        if (f != 0x0900 && f != 0x0901) { ctx->setError(kInvalidEnum); return; }
        ctx->state[0x0B46] = {double(f)};
        record(ctx, cmd(WebGLOp::FrontFace, {f}));
    });
    def("lineWidth", 1, [](WebGLContextObject* ctx, const Info& info) {
        const float w = f32(info, 0);
        if (!(w > 0)) { ctx->setError(kInvalidValue); return; }
        ctx->state[0x0B21] = {w};
        record(ctx, cmd(WebGLOp::LineWidth, {}, {w}));
    });
    def("polygonOffset", 2, [](WebGLContextObject* ctx, const Info& info) {
        const float factor = f32(info, 0), units = f32(info, 1);
        ctx->state[0x8038] = {factor};
        ctx->state[0x2A00] = {units};
        record(ctx, cmd(WebGLOp::PolygonOffset, {}, {factor, units}));
    });
    def("sampleCoverage", 2, [](WebGLContextObject* ctx, const Info& info) {
        const float v = std::clamp(f32(info, 0), 0.0f, 1.0f);
        ctx->state[0x80AA] = {v};
        ctx->state[0x80AB] = {flag(info, 1) ? 1.0 : 0.0};
        record(ctx, cmd(WebGLOp::SampleCoverage, {flag(info, 1) ? 1u : 0u}, {v}));
    });

    def("pixelStorei", 2, [version](WebGLContextObject* ctx, const Info& info) {
        const uint32_t name = u32(info, 0);
        if (name == GL::UNPACK_FLIP_Y_WEBGL) { ctx->unpackFlipY = flag(info, 1); return; }
        if (name == GL::UNPACK_PREMULTIPLY_ALPHA_WEBGL) { ctx->unpackPremultiply = flag(info, 1); return; }
        const int32_t v = i32(info, 1);
        if (name == 0x9243) { ctx->unpackColorspace = uint32_t(v); return; }  // no colour conversion is done either way
        if (name == GL::UNPACK_ALIGNMENT || name == GL::PACK_ALIGNMENT) {
            if (v != 1 && v != 2 && v != 4 && v != 8) { ctx->setError(kInvalidValue); return; }
            (name == GL::UNPACK_ALIGNMENT ? ctx->unpack : ctx->pack).alignment = uint32_t(v);
            return;
        }
        uint32_t* field = nullptr;
        if (version == 2) {
            switch (name) {
                case 0x0CF2: field = &ctx->unpack.rowLength; break;
                case 0x0CF3: field = &ctx->unpack.skipRows; break;
                case 0x0CF4: field = &ctx->unpack.skipPixels; break;
                case 0x806E: field = &ctx->unpack.imageHeight; break;
                case 0x806D: field = &ctx->unpack.skipImages; break;
                case 0x0D02: field = &ctx->pack.rowLength; break;
                case 0x0D03: field = &ctx->pack.skipRows; break;
                case 0x0D04: field = &ctx->pack.skipPixels; break;
                default: break;
            }
        }
        if (!field) ctx->setError(kInvalidEnum);
        else if (v < 0) ctx->setError(kInvalidValue);
        else *field = uint32_t(v);
    });
}

// ---- Shaders, programs and uniforms ----

template <typename IsKind>
void installIs(const MethodTable& def, const char* name, IsKind kind) {
    def(name, 1, [kind](WebGLContextObject* ctx, const Info& info) {
        auto* h = objectAs<WebGLHandleObject>(info.argument(0));
        const bool made = h && (h->used || h->kind == HandleKind::Shader || h->kind == HandleKind::Program ||
                                h->kind == HandleKind::Sampler || h->kind == HandleKind::Sync);
        return Value::boolean(h && h->kind == kind && h->owner == ctx && !h->deleted && h->handle >= ctx->firstHandle && made);
    });
}

// Whether a location may be set now; a null one is ignored without an error
bool settable(WebGLContextObject* ctx, const Value& location, WebGLUniformLocationObject*& out, const char* method) {
    out = nullptr;
    if (location.isNull() || location.isUndefined()) return false;
    out = objectAs<WebGLUniformLocationObject>(location);
    if (!out) typeError(method, "parameter 1 is not of type 'WebGLUniformLocation'.");
    auto program = ctx->programs.find(out->program);
    if (out->owner != ctx || out->program != ctx->currentProgram || program == ctx->programs.end() ||
        program->second.generation != out->generation) {
        ctx->setError(kInvalidOperation);
        return false;
    }
    return true;
}

void setUniform(WebGLContextObject* ctx, WebGLUniformLocationObject* loc, NX::UniformKind kind,
                std::vector<uint8_t> data, uint32_t count, bool transpose) {
    WebGLCommand c = cmd(WebGLOp::Uniform, {loc->program, static_cast<uint32_t>(kind), count, transpose ? 1u : 0u});
    c.text = loc->name;
    c.data = std::move(data);
    record(ctx, std::move(c));
}

// WebGL 2's optional srcOffset and srcLength after an array argument
template <typename T>
bool sliceNumbers(WebGLContextObject* ctx, std::vector<T>& v, const Info& info, size_t at) {
    if (ctx->version != 2 || info.argumentCount() <= at) return true;
    const uint64_t offset = u32(info, at), length = info.argumentCount() > at + 1 ? u32(info, at + 1) : 0;
    if (offset > v.size() || length > v.size() - offset) { ctx->setError(kInvalidValue); return false; }
    v.erase(v.begin(), v.begin() + static_cast<ptrdiff_t>(offset));
    if (length) v.resize(static_cast<size_t>(length));
    return true;
}

// uniform{1,2,3,4}<suffix> and uniform{1,2,3,4}<suffix>v
template <typename T>
void installUniforms(const MethodTable& def, NX::UniformKind first, const std::string& suffix) {
    for (uint32_t n = 1; n <= 4; ++n) {
        const auto kind = static_cast<NX::UniformKind>(static_cast<int>(first) + n - 1);
        // The names live as long as the program: a method keeps its name as a char pointer
        static std::set<std::string> names;
        const char* name = names.insert("uniform" + std::to_string(n) + suffix).first->c_str();
        const char* vname = names.insert("uniform" + std::to_string(n) + suffix + "v").first->c_str();
        def(name, n + 1, [kind, n, name](WebGLContextObject* ctx, const Info& info) {
            T v[4];
            for (uint32_t i = 0; i < n; ++i) {
                if constexpr (std::is_same_v<T, float>) v[i] = f32(info, i + 1);
                else v[i] = static_cast<T>(u32(info, i + 1));
            }
            WebGLUniformLocationObject* loc = nullptr;
            if (settable(ctx, info.argument(0), loc, name)) setUniform(ctx, loc, kind, rawBytes(v, n), 1, false);
        });
        def(vname, 2, [kind, n, vname](WebGLContextObject* ctx, const Info& info) {
            WebGLUniformLocationObject* loc = nullptr;
            if (!settable(ctx, info.argument(0), loc, vname)) return;
            std::vector<T> v = numbersOf<T>(info.argument(1), vname);
            if (!sliceNumbers(ctx, v, info, 2)) return;
            if (v.empty() || v.size() % n) { ctx->setError(kInvalidValue); return; }
            setUniform(ctx, loc, kind, rawBytes(v), static_cast<uint32_t>(v.size() / n), false);
        });
    }
}

void installMatrix(const MethodTable& def, const char* name, NX::UniformKind kind, uint32_t components) {
    def(name, 3, [name, kind, components](WebGLContextObject* ctx, const Info& info) {
        WebGLUniformLocationObject* loc = nullptr;
        if (!settable(ctx, info.argument(0), loc, name)) return;
        const bool transpose = flag(info, 1);
        if (transpose && ctx->version == 1) { ctx->setError(kInvalidValue); return; }
        std::vector<float> v = numbersOf<float>(info.argument(2), name);
        if (!sliceNumbers(ctx, v, info, 3)) return;
        if (v.empty() || v.size() % components) { ctx->setError(kInvalidValue); return; }
        setUniform(ctx, loc, kind, rawBytes(v), static_cast<uint32_t>(v.size() / components), transpose);
    });
}

Value activeInfo(const PagePtr& page, const std::string& name, uint32_t type, int size) {
    auto* out = new Object();
    out->setPrototype(page->prototype("WebGLActiveInfo"));
    defineConstant(out, "name", str(name));
    defineConstant(out, "size", Value::number(size));
    defineConstant(out, "type", Value::number(type));
    return Value::object(out);
}

void installShaders(const MethodTable& def, const PagePtr& page) {
    def("createShader", 1, [page](WebGLContextObject* ctx, const Info& info) {
        const uint32_t type = u32(info, 0);
        if (type != GL::VERTEX_SHADER && type != GL::FRAGMENT_SHADER) {
            ctx->setError(kInvalidEnum);
            return Value::null();
        }
        Value shader = page->create(ctx, HandleKind::Shader, WebGLOp::CreateShader, type);
        ctx->shaders[objectAs<WebGLHandleObject>(shader)->handle].type = type;
        return shader;
    });
    def("shaderSource", 2, [](WebGLContextObject* ctx, const Info& info) {
        const std::string source = info.argument(1).toString();
        const uint32_t s = handleOf(ctx, info.argument(0), HandleKind::Shader, "shaderSource");
        if (!s) return;
        ctx->shaders[s].source = source;
        WebGLCommand c = cmd(WebGLOp::ShaderSource, {s});
        c.text = source;
        record(ctx, std::move(c));
    });
    def("getShaderSource", 1, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t s = handleOf(ctx, info.argument(0), HandleKind::Shader, "getShaderSource");
        return s ? str(ctx->shaders[s].source) : Value::null();
    });
    def("compileShader", 1, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t s = handleOf(ctx, info.argument(0), HandleKind::Shader, "compileShader");
        if (!s) return;
        ShaderInfo& shader = ctx->shaders[s];
        shader.compiledSource = shader.source;
        shader.log.clear();
        shader.compiled = !shader.source.empty();
        if (ctx->version == 1 && NX::WebGLRenderingContext::isES3Shader(shader.source)) {
            shader.compiled = false;
            shader.log = "ERROR: 0:1: '300 es' : version number not supported in WebGL 1\n";
            return;
        }
        record(ctx, cmd(WebGLOp::CompileShader, {s}));
        // With GL at hand the status and log are the driver's
        if (NX::WebGLRenderingContext::glAvailable()) {
            ctx->gl->flush();
            auto result = ctx->gl->shaderResult(s);
            if (result.known) {
                shader.compiled = result.ok;
                shader.log = result.ok ? std::string() : result.log;
            }
        }
    });
    def("getShaderParameter", 2, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t s = handleOf(ctx, info.argument(0), HandleKind::Shader, "getShaderParameter");
        if (!s) return Value::null();
        const ShaderInfo& shader = ctx->shaders[s];
        switch (u32(info, 1)) {
            case 0x8B81: return Value::boolean(shader.compiled);
            case 0x8B4F: return Value::number(shader.type);
            case 0x8B80: return Value::boolean(false);  // DELETE_STATUS: a deleted one was refused above
            default: ctx->setError(kInvalidEnum); return Value::null();
        }
    });
    def("getShaderInfoLog", 1, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t s = handleOf(ctx, info.argument(0), HandleKind::Shader, "getShaderInfoLog");
        return s ? str(ctx->shaders[s].log) : Value::null();
    });
    def("getShaderPrecisionFormat", 2, [page](WebGLContextObject* ctx, const Info& info) {
        const uint32_t shader = u32(info, 0), type = u32(info, 1);
        if ((shader != GL::VERTEX_SHADER && shader != GL::FRAGMENT_SHADER) || type < 0x8DF0 || type > 0x8DF5) {
            ctx->setError(kInvalidEnum);
            return Value::null();
        }
        const bool isFloat = type <= 0x8DF2;
        auto* out = new Object();
        out->setPrototype(page->prototype("WebGLShaderPrecisionFormat"));
        defineConstant(out, "rangeMin", Value::number(isFloat ? 127 : 31));
        defineConstant(out, "rangeMax", Value::number(isFloat ? 127 : 30));
        defineConstant(out, "precision", Value::number(isFloat ? 23 : 0));
        return Value::object(out);
    });
    def("deleteShader", 1, [](WebGLContextObject* ctx, const Info& info) {
        // Its source stays with the programs it is attached to
        const uint32_t s = takeHandle(ctx, info.argument(0), HandleKind::Shader, "deleteShader");
        if (s) record(ctx, cmd(WebGLOp::DeleteShader, {s}));
    });

    def("createProgram", 0, [page](WebGLContextObject* ctx, const Info&) {
        Value program = page->create(ctx, HandleKind::Program, WebGLOp::CreateProgram);
        ctx->programs[objectAs<WebGLHandleObject>(program)->handle];
        return program;
    });
    installIs(def, "isShader", HandleKind::Shader);
    installIs(def, "isProgram", HandleKind::Program);
    def("attachShader", 2, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t p = handleOf(ctx, info.argument(0), HandleKind::Program, "attachShader");
        const uint32_t s = handleOf(ctx, info.argument(1), HandleKind::Shader, "attachShader");
        if (!p || !s) return;
        ProgramInfo& program = ctx->programs[p];
        uint32_t& slot = ctx->shaders[s].type == GL::VERTEX_SHADER ? program.vertexShader : program.fragmentShader;
        if (slot) { ctx->setError(kInvalidOperation); return; }
        slot = s;
        record(ctx, cmd(WebGLOp::AttachShader, {p, s}));
    });
    def("detachShader", 2, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t p = handleOf(ctx, info.argument(0), HandleKind::Program, "detachShader");
        // A shader deleted while attached may still be detached
        auto* shader = objectAs<WebGLHandleObject>(info.argument(1));
        if (!shader || shader->kind != HandleKind::Shader) typeError("detachShader", "parameter 2 is not of type 'WebGLShader'.");
        if (!p) return;
        ProgramInfo& program = ctx->programs[p];
        const uint32_t s = shader->owner == ctx ? shader->handle : 0;
        if (!s || (program.vertexShader != s && program.fragmentShader != s)) { ctx->setError(kInvalidOperation); return; }
        (program.vertexShader == s ? program.vertexShader : program.fragmentShader) = 0;
        record(ctx, cmd(WebGLOp::DetachShader, {p, s}));
    });
    def("getAttachedShaders", 1, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t p = handleOf(ctx, info.argument(0), HandleKind::Program, "getAttachedShaders");
        if (!p) return Value::null();
        auto* out = new Array();
        for (uint32_t s : {ctx->programs[p].vertexShader, ctx->programs[p].fragmentShader}) {
            Value shader = wrapperOf(ctx, s);
            if (!shader.isNull()) out->push(shader);
        }
        return Value::object(out);
    });
    def("bindAttribLocation", 3, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t index = u32(info, 1);
        const std::string name = info.argument(2).toString();
        const uint32_t p = handleOf(ctx, info.argument(0), HandleKind::Program, "bindAttribLocation");
        if (!p) return;
        if (index >= kMaxAttribs) { ctx->setError(kInvalidValue); return; }
        if (name.compare(0, 3, "gl_") == 0) { ctx->setError(kInvalidOperation); return; }
        ctx->programs[p].boundAttribs[name] = index;
    });
    def("linkProgram", 1, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t p = handleOf(ctx, info.argument(0), HandleKind::Program, "linkProgram");
        if (!p) return;
        ProgramInfo& program = ctx->programs[p];
        program.linked = program.vertexShader && program.fragmentShader && ctx->shaders[program.vertexShader].compiled &&
                         ctx->shaders[program.fragmentShader].compiled;
        program.generation++;
        const bool driver = NX::WebGLRenderingContext::glAvailable();
        // The driver gives the attributes the page did not bind their locations;
        // without one they are given here, and bound so that a later replay agrees
        std::map<std::string, uint32_t> locations = program.boundAttribs;
        if (!driver) {
            readProgram(ctx, p, program);
            for (const auto& a : program.attributes) locations[a.name] = static_cast<uint32_t>(a.location);
        }
        for (const auto& [name, index] : locations) {
            WebGLCommand c = cmd(WebGLOp::BindAttribLocation, {p, index});
            c.text = name;
            record(ctx, std::move(c));
        }
        record(ctx, cmd(WebGLOp::LinkProgram, {p}));
        if (!driver) return;
        ctx->gl->flush();
        auto result = ctx->gl->programResult(p);
        if (result.known) program.linked = result.ok;
        readProgram(ctx, p, program);
    });
    def("getProgramParameter", 2, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t p = handleOf(ctx, info.argument(0), HandleKind::Program, "getProgramParameter");
        if (!p) return Value::null();
        const ProgramInfo& program = ctx->programs[p];
        switch (u32(info, 1)) {
            case 0x8B82: case 0x8B83: return Value::boolean(program.linked);  // LINK_STATUS, VALIDATE_STATUS
            case 0x8B80: return Value::boolean(false);
            case 0x8B85: return Value::number((program.vertexShader ? 1 : 0) + (program.fragmentShader ? 1 : 0));
            case 0x8B89: return Value::number(static_cast<double>(program.attributes.size()));
            case 0x8B86: return Value::number(static_cast<double>(program.uniforms.size()));
            case 0x8A36: if (ctx->version == 2) return Value::number(static_cast<double>(program.blocks.size())); break;
            case 0x8C83: if (ctx->version == 2) return Value::number(0); break;        // TRANSFORM_FEEDBACK_VARYINGS
            case 0x8C7F: if (ctx->version == 2) return Value::number(0x8C8C); break;   // ..._BUFFER_MODE: INTERLEAVED_ATTRIBS
            default: break;
        }
        ctx->setError(kInvalidEnum);
        return Value::null();
    });
    def("getProgramInfoLog", 1, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t p = handleOf(ctx, info.argument(0), HandleKind::Program, "getProgramInfoLog");
        if (!p) return Value::null();
        const auto result = ctx->gl->programResult(p);
        return str(result.known && !result.ok ? result.log : std::string());
    });
    def("validateProgram", 1, [](WebGLContextObject* ctx, const Info& info) {
        handleOf(ctx, info.argument(0), HandleKind::Program, "validateProgram");
    });
    def("useProgram", 1, [](WebGLContextObject* ctx, const Info& info) {
        bool bad = false;
        const uint32_t p = handleOf(ctx, info.argument(0), HandleKind::Program, "useProgram", &bad);
        if (bad) return;
        if (p && !ctx->programs[p].linked) { ctx->setError(kInvalidOperation); return; }
        const uint32_t before = ctx->currentProgram;
        ctx->currentProgram = p;
        record(ctx, cmd(WebGLOp::UseProgram, {p}));
        if (!ctx->currentProgramDeleted) return;
        ctx->currentProgramDeleted = false;  // a deleted program can't be `p`
        ctx->programs.erase(before);
        record(ctx, cmd(WebGLOp::DeleteProgram, {before}));
    });
    def("deleteProgram", 1, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t p = takeHandle(ctx, info.argument(0), HandleKind::Program, "deleteProgram");
        if (!p) return;
        // The program in use goes on drawing until another one is used
        if (ctx->currentProgram == p) { ctx->currentProgramDeleted = true; return; }
        ctx->programs.erase(p);
        record(ctx, cmd(WebGLOp::DeleteProgram, {p}));
    });
    def("getAttribLocation", 2, [](WebGLContextObject* ctx, const Info& info) {
        const std::string name = info.argument(1).toString();
        const uint32_t p = handleOf(ctx, info.argument(0), HandleKind::Program, "getAttribLocation");
        if (!p || !ctx->programs[p].linked) { ctx->setError(kInvalidOperation); return Value::number(-1); }
        for (const auto& a : ctx->programs[p].attributes) {
            if (a.name == name) return Value::number(a.location);
        }
        return Value::number(-1);
    });
    def("getActiveAttrib", 2, [page](WebGLContextObject* ctx, const Info& info) {
        const uint32_t p = handleOf(ctx, info.argument(0), HandleKind::Program, "getActiveAttrib"), i = u32(info, 1);
        if (!p) return Value::null();
        const auto& list = ctx->programs[p].attributes;
        if (i >= list.size()) { ctx->setError(kInvalidValue); return Value::null(); }
        return activeInfo(page, list[i].name, list[i].type, list[i].size);
    });
    def("getActiveUniform", 2, [page](WebGLContextObject* ctx, const Info& info) {
        const uint32_t p = handleOf(ctx, info.argument(0), HandleKind::Program, "getActiveUniform"), i = u32(info, 1);
        if (!p) return Value::null();
        const auto& list = ctx->programs[p].uniforms;
        if (i >= list.size()) { ctx->setError(kInvalidValue); return Value::null(); }
        return activeInfo(page, list[i].name, list[i].type, list[i].size);
    });
    def("getUniformLocation", 2, [page](WebGLContextObject* ctx, const Info& info) {
        const std::string name = info.argument(1).toString();
        const uint32_t p = handleOf(ctx, info.argument(0), HandleKind::Program, "getUniformLocation");
        if (!p || !ctx->programs[p].linked) { ctx->setError(kInvalidOperation); return Value::null(); }
        const UniformInfo* uniform = findUniform(ctx->programs[p], name);
        if (!uniform) return Value::null();
        auto* location = new WebGLUniformLocationObject(ctx, p, name, ctx->programs[p].generation, uniform->type);
        location->setPrototype(page->prototype("WebGLUniformLocation"));
        return Value::object(location);
    });
    def("getUniform", 2, [page](WebGLContextObject* ctx, const Info& info) {
        const uint32_t p = handleOf(ctx, info.argument(0), HandleKind::Program, "getUniform");
        auto* loc = objectAs<WebGLUniformLocationObject>(info.argument(1));
        if (!loc) typeError("getUniform", "parameter 2 is not of type 'WebGLUniformLocation'.");
        if (!p || loc->owner != ctx || loc->program != p || loc->generation != ctx->programs[p].generation) {
            ctx->setError(kInvalidOperation);
            return Value::null();
        }
        bool integer = false;
        const size_t n = static_cast<size_t>(uniformComponents(loc->type, integer));
        // 16 components, the most a uniform has, whatever the driver writes
        std::vector<float> floats(16, 0.0f);
        std::vector<int32_t> ints(16, 0);
        void* out = floats.data();
        if (integer) out = ints.data();
        ctx->gl->getUniform(p, loc->name, integer, static_cast<int>(n), out);
        if (!integer) {
            floats.resize(n);
            return n == 1 ? Value::number(floats[0]) : page->array(floats);
        }
        ints.resize(n);
        const bool isBool = loc->type >= 0x8B56 && loc->type <= 0x8B59;
        const bool isUnsigned = loc->type == 0x1405 || (loc->type >= 0x8DC6 && loc->type <= 0x8DC8);
        if (isBool) {
            if (n == 1) return Value::boolean(ints[0] != 0);
            auto* list = new Array();
            for (int32_t v : ints) list->push(Value::boolean(v != 0));
            return Value::object(list);
        }
        if (isUnsigned) {
            return n == 1 ? Value::number(static_cast<uint32_t>(ints[0])) : page->array(std::vector<uint32_t>(ints.begin(), ints.end()));
        }
        return n == 1 ? Value::number(ints[0]) : page->array(ints);
    });

    installUniforms<float>(def, NX::UniformKind::F1, "f");
    installUniforms<int32_t>(def, NX::UniformKind::I1, "i");
    installMatrix(def, "uniformMatrix2fv", NX::UniformKind::Mat2, 4);
    installMatrix(def, "uniformMatrix3fv", NX::UniformKind::Mat3, 9);
    installMatrix(def, "uniformMatrix4fv", NX::UniformKind::Mat4, 16);
}

// ---- Vertex attributes and buffers ----

void installAttributes(const MethodTable& def, const PagePtr& page, int version) {
    for (const bool enable : {true, false}) {
        def(enable ? "enableVertexAttribArray" : "disableVertexAttribArray", 1, [enable](WebGLContextObject* ctx, const Info& info) {
            const uint32_t index = u32(info, 0);
            if (index >= kMaxAttribs) { ctx->setError(kInvalidValue); return; }
            ctx->vao().attribs[index].enabled = enable;
            record(ctx, cmd(enable ? WebGLOp::EnableVertexAttribArray : WebGLOp::DisableVertexAttribArray, {index}));
        });
    }
    auto pointer = [](WebGLContextObject* ctx, uint32_t index, int32_t size, uint32_t type, bool normalized, int32_t stride,
                      int64_t offset, bool integer) {
        const uint32_t unit = attribTypeSize(ctx->version, type);
        const bool packed = type == 0x8368 || type == 0x8D9F;  // (UNSIGNED_)INT_2_10_10_10_REV
        const bool floating = type == GL::FLOAT || type == 0x140B;
        if (!unit || (integer && (packed || floating)) || (!integer && (type == 0x1404 || type == 0x1405) && ctx->version == 1)) {
            ctx->setError(kInvalidEnum);
            return;
        }
        if (index >= kMaxAttribs || size < 1 || size > 4 || stride < 0 || stride > 255 || offset < 0) {
            ctx->setError(kInvalidValue);
            return;
        }
        const uint32_t buffer = ctx->boundBuffer(GL::ARRAY_BUFFER);
        if (stride % unit || offset % unit || (packed && size != 4) || (!buffer && offset)) {
            ctx->setError(kInvalidOperation);
            return;
        }
        AttribInfo& a = ctx->vao().attribs[index];
        a.size = uint32_t(size); a.type = type; a.normalized = normalized; a.integer = integer;
        a.stride = uint32_t(stride); a.offset = uint32_t(offset); a.buffer = buffer;
        if (integer) record(ctx, cmd(WebGLOp::VertexAttribIPointer, {index, a.size, type, a.stride, a.offset}));
        else record(ctx, cmd(WebGLOp::VertexAttribPointer, {index, a.size, type, normalized ? 1u : 0u, a.stride, a.offset}));
    };
    def("vertexAttribPointer", 6, [pointer](WebGLContextObject* ctx, const Info& info) {
        pointer(ctx, u32(info, 0), i32(info, 1), u32(info, 2), flag(info, 3), i32(info, 4), offsetOf(info, 5), false);
    });
    auto constant = [](WebGLContextObject* ctx, uint32_t index, const float* v) {
        if (index >= kMaxAttribs) { ctx->setError(kInvalidValue); return; }
        std::copy(v, v + 4, ctx->attribValues[index]);
        record(ctx, cmd(WebGLOp::VertexAttrib4f, {index}, {v[0], v[1], v[2], v[3]}));
    };
    static const char* const kNames[] = {"vertexAttrib1f", "vertexAttrib2f", "vertexAttrib3f", "vertexAttrib4f"};
    static const char* const kVNames[] = {"vertexAttrib1fv", "vertexAttrib2fv", "vertexAttrib3fv", "vertexAttrib4fv"};
    for (uint32_t n = 1; n <= 4; ++n) {
        const char* vname = kVNames[n - 1];
        def(kNames[n - 1], n + 1, [n, constant](WebGLContextObject* ctx, const Info& info) {
            float v[4] = {0, 0, 0, 1};
            for (uint32_t i = 0; i < n; ++i) v[i] = f32(info, i + 1);
            constant(ctx, u32(info, 0), v);
        });
        def(vname, 2, [n, vname, constant](WebGLContextObject* ctx, const Info& info) {
            const std::vector<float> values = numbersOf<float>(info.argument(1), vname);
            if (values.size() < n) { ctx->setError(kInvalidValue); return; }
            float v[4] = {0, 0, 0, 1};
            for (uint32_t i = 0; i < n; ++i) v[i] = values[i];
            constant(ctx, u32(info, 0), v);
        });
    }
    def("getVertexAttrib", 2, [page, version](WebGLContextObject* ctx, const Info& info) {
        const uint32_t index = u32(info, 0), name = u32(info, 1);
        if (index >= kMaxAttribs) { ctx->setError(kInvalidValue); return Value::null(); }
        const AttribInfo& a = ctx->vao().attribs[index];
        switch (name) {
            case 0x889F: return wrapperOf(ctx, a.buffer);
            case 0x8622: return Value::boolean(a.enabled);
            case 0x8623: return Value::number(a.size);
            case 0x8624: return Value::number(a.stride);
            case 0x8625: return Value::number(a.type);
            case 0x886A: return Value::boolean(a.normalized);
            case 0x8626: return page->array(std::vector<float>(ctx->attribValues[index], ctx->attribValues[index] + 4));
            case 0x88FE: if (version == 2 || ctx->extensions.count("ANGLE_instanced_arrays")) return Value::number(a.divisor); break;
            case 0x88FD: if (version == 2) return Value::boolean(a.integer); break;
            default: break;
        }
        ctx->setError(kInvalidEnum);
        return Value::null();
    });
    def("getVertexAttribOffset", 2, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t index = u32(info, 0);
        if (index >= kMaxAttribs) ctx->setError(kInvalidValue);
        else if (u32(info, 1) != 0x8645) ctx->setError(kInvalidEnum);
        else return Value::number(ctx->vao().attribs[index].offset);
        return Value::number(0);
    });
    if (version != 2) return;

    def("vertexAttribIPointer", 5, [pointer](WebGLContextObject* ctx, const Info& info) {
        pointer(ctx, u32(info, 0), i32(info, 1), u32(info, 2), false, i32(info, 3), offsetOf(info, 4), true);
    });
    for (const bool isUnsigned : {false, true}) {
        def(isUnsigned ? "vertexAttribI4ui" : "vertexAttribI4i", 5, [isUnsigned](WebGLContextObject* ctx, const Info& info) {
            const uint32_t index = u32(info, 0);
            if (index >= kMaxAttribs) { ctx->setError(kInvalidValue); return; }
            record(ctx, cmd(WebGLOp::VertexAttribI4, {index, isUnsigned ? 1u : 0u, u32(info, 1), u32(info, 2), u32(info, 3), u32(info, 4)}));
        });
        const char* vname = isUnsigned ? "vertexAttribI4uiv" : "vertexAttribI4iv";
        def(vname, 2, [isUnsigned, vname](WebGLContextObject* ctx, const Info& info) {
            const std::vector<uint32_t> v = numbersOf<uint32_t>(info.argument(1), vname);
            const uint32_t index = u32(info, 0);
            if (index >= kMaxAttribs || v.size() < 4) { ctx->setError(kInvalidValue); return; }
            record(ctx, cmd(WebGLOp::VertexAttribI4, {index, isUnsigned ? 1u : 0u, v[0], v[1], v[2], v[3]}));
        });
    }
}

// The buffer bound to a target, 0 with an error when there is none
uint32_t requireBuffer(WebGLContextObject* ctx, uint32_t target) {
    if (!isBufferTarget(ctx, target)) { ctx->setError(kInvalidEnum); return 0; }
    const uint32_t b = ctx->boundBuffer(target);
    if (!b) ctx->setError(kInvalidOperation);
    return b;
}

void installBuffers(const MethodTable& def, const PagePtr& page, int version) {
    def("createBuffer", 0, [page](WebGLContextObject* ctx, const Info&) {
        Value b = page->create(ctx, HandleKind::Buffer, WebGLOp::CreateBuffer);
        ctx->bufferInfo[objectAs<WebGLHandleObject>(b)->handle];
        return b;
    });
    // A buffer holds either element indices or something else, for good: the index
    // check of the draw calls relies on nothing else writing indices behind its back
    auto claim = [](WebGLContextObject* ctx, WebGLHandleObject* b, uint32_t target) {
        if (!b) return true;
        int& kind = ctx->bufferInfo[b->handle].kind;
        const bool copy = target == 0x8F36 || target == 0x8F37;
        const int wanted = target == GL::ELEMENT_ARRAY_BUFFER ? 1 : 2;
        if (kind && kind != wanted && !copy) { ctx->setError(kInvalidOperation); return false; }
        if (!kind && !copy) kind = wanted;
        b->used = true;
        return true;
    };
    def("bindBuffer", 2, [claim](WebGLContextObject* ctx, const Info& info) {
        const uint32_t target = u32(info, 0);
        bool bad = false;
        auto* b = objectOf(ctx, info.argument(1), HandleKind::Buffer, "bindBuffer", &bad);
        if (bad) return;
        if (!isBufferTarget(ctx, target)) { ctx->setError(kInvalidEnum); return; }
        if (!claim(ctx, b, target)) return;
        const uint32_t handle = b ? b->handle : 0;
        if (target == GL::ELEMENT_ARRAY_BUFFER) ctx->vao().elementBuffer = handle;
        else ctx->buffers[target] = handle;
        record(ctx, cmd(WebGLOp::BindBuffer, {target, handle}));
    });
    def("bufferData", 3, [version](WebGLContextObject* ctx, const Info& info) {
        const uint32_t target = u32(info, 0), usage = u32(info, 2);
        const uint64_t offset = version == 2 ? u32(info, 3) : 0, length = version == 2 ? u32(info, 4) : 0;
        const Value source = info.argument(1);
        Bytes bytes;
        const bool isSize = !source.isObject();
        const double size = isSize ? source.toNumber() : 0;
        if (!isSize && !bytesOf(source, bytes)) typeError("bufferData", "parameter 2 is not of type 'ArrayBuffer'.");
        const bool usageKnown = usage == GL::STATIC_DRAW || usage == GL::DYNAMIC_DRAW || usage == GL::STREAM_DRAW ||
                                (version == 2 && usage >= 0x88E0 && usage <= 0x88EA && (usage & 3) != 3);
        const uint32_t bound = requireBuffer(ctx, target);
        if (!bound) return;
        if (!usageKnown) { ctx->setError(kInvalidEnum); return; }
        WebGLCommand c = cmd(WebGLOp::BufferData, {target, usage, 0});
        if (isSize) {
            if (source.isNull() || !(size >= 0) || size > double(1u << 30)) { ctx->setError(kInvalidValue); return; }
            c.u[2] = static_cast<uint32_t>(size);
        } else {
            if (!subRange(bytes, offset, length) || bytes.size > (size_t(1) << 31) - 1) { ctx->setError(kInvalidValue); return; }
            if (bytes.size) c.data.assign(bytes.data, bytes.data + bytes.size);
            c.u[2] = static_cast<uint32_t>(bytes.size);
        }
        ctx->bufferInfo[bound].size = c.u[2];
        ctx->bufferInfo[bound].usage = usage;
        record(ctx, std::move(c));
    });
    def("bufferSubData", 3, [version](WebGLContextObject* ctx, const Info& info) {
        const uint32_t target = u32(info, 0);
        const int64_t at = offsetOf(info, 1);
        const uint64_t offset = version == 2 ? u32(info, 3) : 0, length = version == 2 ? u32(info, 4) : 0;
        Bytes bytes;
        if (!bytesOf(info.argument(2), bytes)) typeError("bufferSubData", "parameter 3 is not of type 'ArrayBuffer'.");
        const uint32_t bound = requireBuffer(ctx, target);
        if (!bound) return;
        const size_t size = ctx->bufferInfo[bound].size;
        if (at < 0 || !subRange(bytes, offset, length) || uint64_t(at) > size || bytes.size > size - uint64_t(at)) {
            ctx->setError(kInvalidValue);
            return;
        }
        if (!bytes.size) return;
        WebGLCommand c = cmd(WebGLOp::BufferSubData, {target, static_cast<uint32_t>(at)});
        c.data.assign(bytes.data, bytes.data + bytes.size);
        record(ctx, std::move(c));
    });
    def("getBufferParameter", 2, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t name = u32(info, 1), b = requireBuffer(ctx, u32(info, 0));
        if (!b) return Value::null();
        if (name == 0x8764) return Value::number(static_cast<double>(ctx->bufferInfo[b].size));  // BUFFER_SIZE
        if (name == 0x8765) return Value::number(ctx->bufferInfo[b].usage);                      // BUFFER_USAGE
        ctx->setError(kInvalidEnum);
        return Value::null();
    });
    def("deleteBuffer", 1, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t b = takeHandle(ctx, info.argument(0), HandleKind::Buffer, "deleteBuffer");
        if (!b) return;
        for (auto& [target, handle] : ctx->buffers) if (handle == b) handle = 0;
        for (auto& [index, range] : ctx->uniformBuffers) if (range.buffer == b) range = {};
        for (auto& [handle, vao] : ctx->vertexArrays) {
            if (vao.elementBuffer == b) vao.elementBuffer = 0;
            for (AttribInfo& a : vao.attribs) if (a.buffer == b) a.buffer = 0;
        }
        ctx->bufferInfo.erase(b);
        record(ctx, cmd(WebGLOp::DeleteBuffer, {b}));
    });
    installIs(def, "isBuffer", HandleKind::Buffer);
    if (version != 2) return;

    def("copyBufferSubData", 5, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t read = u32(info, 0), write = u32(info, 1);
        const int64_t from = offsetOf(info, 2), to = offsetOf(info, 3), size = offsetOf(info, 4);
        const uint32_t source = requireBuffer(ctx, read), target = source ? requireBuffer(ctx, write) : 0;
        if (!source || !target) return;
        const BufferInfo& a = ctx->bufferInfo[source];
        const BufferInfo& b = ctx->bufferInfo[target];
        if (from < 0 || to < 0 || size < 0 || uint64_t(from + size) > a.size || uint64_t(to + size) > b.size ||
            (source == target && from < to + size && to < from + size)) {
            ctx->setError(kInvalidValue);
            return;
        }
        if (a.kind && b.kind && a.kind != b.kind) { ctx->setError(kInvalidOperation); return; }
        record(ctx, cmd(WebGLOp::CopyBufferSubData, {read, write, uint32_t(from), uint32_t(to), uint32_t(size)}));
    });
    def("getBufferSubData", 3, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t target = u32(info, 0);
        const int64_t at = offsetOf(info, 1);
        const uint64_t offset = u32(info, 3), length = u32(info, 4);
        Bytes bytes;
        if (!bytesOf(info.argument(2), bytes)) typeError("getBufferSubData", "parameter 3 is not of type 'ArrayBufferView'.");
        const uint32_t b = requireBuffer(ctx, target);
        if (!b) return;
        const size_t size = ctx->bufferInfo[b].size;
        if (at < 0 || !subRange(bytes, offset, length) || uint64_t(at) > size || bytes.size > size - uint64_t(at)) {
            ctx->setError(kInvalidValue);
            return;
        }
        if (bytes.size) ctx->gl->getBufferSubData(target, static_cast<size_t>(at), bytes.size, bytes.data);
    });
    auto bindRange = [claim](WebGLContextObject* ctx, const Value& object, uint32_t target, uint32_t index, int64_t offset, int64_t size,
                             bool whole) {
        const NX::HostCaps& caps = NX::WebGLRenderingContext::hostCaps();
        bool bad = false;
        auto* b = objectOf(ctx, object, HandleKind::Buffer, whole ? "bindBufferBase" : "bindBufferRange", &bad);
        if (bad) return;
        if (target != kUniformBuffer) { ctx->setError(kInvalidEnum); return; }  // no transform feedback
        if (index >= static_cast<uint32_t>(caps.maxUniformBufferBindings) ||
            (!whole && b && (offset < 0 || size <= 0 || offset % std::max(caps.uniformBufferOffsetAlignment, 1)))) {
            ctx->setError(kInvalidValue);
            return;
        }
        if (!claim(ctx, b, target)) return;
        const uint32_t handle = b ? b->handle : 0;
        const BufferRange range = whole || !b ? BufferRange{handle, 0, 0} : BufferRange{handle, uint32_t(offset), uint32_t(size)};
        ctx->buffers[target] = handle;
        ctx->uniformBuffers[index] = range;
        record(ctx, cmd(WebGLOp::BindBufferRange, {target, index, range.buffer, range.offset, range.size}));
    };
    def("bindBufferBase", 3, [bindRange](WebGLContextObject* ctx, const Info& info) {
        bindRange(ctx, info.argument(2), u32(info, 0), u32(info, 1), 0, 0, true);
    });
    def("bindBufferRange", 5, [bindRange](WebGLContextObject* ctx, const Info& info) {
        bindRange(ctx, info.argument(2), u32(info, 0), u32(info, 1), offsetOf(info, 3), offsetOf(info, 4), false);
    });
    def("getIndexedParameter", 2, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t name = u32(info, 0), index = u32(info, 1);
        if (name != 0x8A28 && name != 0x8A29 && name != 0x8A2A) { ctx->setError(kInvalidEnum); return Value::null(); }
        auto it = ctx->uniformBuffers.find(index);
        const BufferRange range = it == ctx->uniformBuffers.end() ? BufferRange{} : it->second;
        if (name == 0x8A28) return wrapperOf(ctx, range.buffer);
        return Value::number(name == 0x8A29 ? range.offset : range.size);
    });
}

// ---- Textures ----

uint32_t requireTexture(WebGLContextObject* ctx, uint32_t target) {
    const uint32_t t = ctx->boundTexture(target);
    if (!t) ctx->setError(kInvalidOperation);
    return t;
}

// The level and size every image upload needs; false with an error
bool checkImage(WebGLContextObject* ctx, uint32_t target, int32_t level, int64_t width, int64_t height, int64_t depth) {
    const NX::HostCaps& caps = NX::WebGLRenderingContext::hostCaps();
    const int limit = target == GL::TEXTURE_2D || target == kTexture2DArray ? caps.maxTextureSize
                    : target == kTexture3D ? caps.max3DTextureSize : caps.maxCubeMapSize;
    const int layers = target == kTexture3D ? caps.max3DTextureSize : target == kTexture2DArray ? caps.maxArrayLayers : 1;
    if (level < 0 || level > 30 || width < 0 || height < 0 || depth < 0 || width > (limit >> std::min(level, 30)) ||
        height > (limit >> std::min(level, 30)) || depth > layers) {
        ctx->setError(kInvalidValue);
        return false;
    }
    return true;
}

// The pixels of an upload, tightly packed, from what the page passed last: an array (with
// `srcOffset` elements skipped), null (`pixels` stays empty: zeros), an offset into the pixel
// unpack buffer, or an image, canvas or ImageData. False when nothing is to be uploaded (with
// an error set). Width and height are -1 when an image is to give them.
bool uploadPixels(WebGLContextObject* ctx, const PagePtr& page, const Value& source, uint64_t srcOffset, int64_t& width, int64_t& height,
                  uint32_t depth, uint32_t format, uint32_t type, bool is3D, const char* method, std::vector<uint8_t>& pixels) {
    const size_t bpp = NX::WebGLRenderingContext::bytesPerPixel(format, type);
    if (!bpp) { ctx->setError(kInvalidEnum); return false; }
    const uint32_t unpackBuffer = ctx->boundBuffer(kPixelUnpackBuffer);
    if (source.isNull() || source.isUndefined()) {
        if (width < 0 || height < 0) typeError(method, "The provided value is not an image.");
        if (unpackBuffer) { ctx->setError(kInvalidOperation); return false; }
        return true;
    }
    Bytes bytes;
    std::vector<uint8_t> stored;
    const bool fromBuffer = source.isNumber();
    if (fromBuffer) {
        const double offset = source.toNumber();
        const size_t size = unpackBuffer ? ctx->bufferInfo[unpackBuffer].size : 0;
        if (!unpackBuffer || width < 0) { ctx->setError(kInvalidOperation); return false; }
        if (!(offset >= 0) || offset > double(size)) { ctx->setError(kInvalidValue); return false; }
        stored.resize(size - static_cast<size_t>(offset));
        if (!stored.empty()) ctx->gl->getBufferSubData(kPixelUnpackBuffer, static_cast<size_t>(offset), stored.size(), stored.data());
        bytes = {stored.data(), stored.size(), 1, nullptr};
    }
    if (fromBuffer || (width >= 0 && bytesOf(source, bytes))) {
        if (!fromBuffer && unpackBuffer) { ctx->setError(kInvalidOperation); return false; }
        if (!fromBuffer && !arrayFits(bytes, type)) { ctx->setError(kInvalidOperation); return false; }
        WebGLPixelStore store = ctx->unpack;
        if (!is3D) store.imageHeight = store.skipImages = 0;
        const WebGLPixelLayout layout = webglPixelLayout(store, uint32_t(width), uint32_t(height), depth, bpp);
        if (!layout.valid || !subRange(bytes, srcOffset, 0) || layout.required > bytes.size) {
            ctx->setError(kInvalidOperation);
            return false;
        }
        pixels = webglUnpack(bytes.data, layout, uint32_t(height), depth);
        if (!is3D) {
            if (ctx->unpackPremultiply) webglPremultiply(pixels, format, type);
            if (ctx->unpackFlipY) webglFlipRows(pixels, static_cast<size_t>(layout.rowBytes), uint32_t(height));
        }
        return true;
    }
    ImagePixels image;
    if (!page->image(source, image)) typeError(method, "The provided value is not an image, canvas or ImageData.");
    if (image.width <= 0 || image.height <= 0) { ctx->setError(kInvalidValue); return false; }  // not loaded yet, or nothing in it
    if (width < 0) {
        width = image.width;
        height = image.height;
        if (!checkImage(ctx, GL::TEXTURE_2D, 0, width, height, 1)) return false;
    }
    // WebGL 2 may take a part of the image
    const uint64_t left = ctx->unpack.skipPixels, top = ctx->unpack.skipRows;
    if (depth > 1 || left + uint64_t(width) > uint64_t(image.width) || top + uint64_t(height) > uint64_t(image.height)) {
        ctx->setError(kInvalidOperation);
        return false;
    }
    if (left || top || width != image.width || height != image.height) {
        std::vector<uint8_t> part(static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
        for (size_t y = 0; y < static_cast<size_t>(height); ++y) {
            const size_t from = ((static_cast<size_t>(top) + y) * static_cast<size_t>(image.width) + static_cast<size_t>(left)) * 4;
            std::copy_n(image.rgba.begin() + static_cast<ptrdiff_t>(from), static_cast<size_t>(width) * 4,
                        part.begin() + static_cast<ptrdiff_t>(y * static_cast<size_t>(width) * 4));
        }
        image.rgba.swap(part);
    }
    const size_t count = static_cast<size_t>(width) * static_cast<size_t>(height);
    // An ImageBitmap keeps the orientation and alpha it was made with (WebGL specification, 5.14.8)
    const bool premultiply = image.bitmap ? image.premultiply : ctx->unpackPremultiply;
    if (!webglConvertImage(image.rgba.data(), count, format, type, premultiply, pixels)) {
        ctx->setError(kInvalidOperation);
        return false;
    }
    if (ctx->unpackFlipY && !image.bitmap && height > 0) webglFlipRows(pixels, pixels.size() / static_cast<size_t>(height), uint32_t(height));
    return true;
}

void installTextures(const MethodTable& def, const PagePtr& page, int version) {
    def("createTexture", 0, [page](WebGLContextObject* ctx, const Info&) {
        Value t = page->create(ctx, HandleKind::Texture, WebGLOp::CreateTexture);
        ctx->textureInfo[objectAs<WebGLHandleObject>(t)->handle];
        return t;
    });
    installIs(def, "isTexture", HandleKind::Texture);
    def("activeTexture", 1, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t unit = u32(info, 0);
        if (unit < kTexture0 || unit >= kTexture0 + uint32_t(NX::WebGLRenderingContext::hostCaps().maxCombinedTextureUnits)) {
            ctx->setError(kInvalidEnum);
            return;
        }
        ctx->activeTexture = unit - kTexture0;
        record(ctx, cmd(WebGLOp::ActiveTexture, {unit}));
    });
    def("bindTexture", 2, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t target = u32(info, 0);
        bool bad = false;
        auto* t = objectOf(ctx, info.argument(1), HandleKind::Texture, "bindTexture", &bad);
        if (bad) return;
        if (!isTextureTarget(ctx, target)) { ctx->setError(kInvalidEnum); return; }
        if (t) {
            uint32_t& kind = ctx->textureInfo[t->handle].target;
            if (kind && kind != target) { ctx->setError(kInvalidOperation); return; }
            kind = target;
            t->used = true;
        }
        ctx->textures[{target, ctx->activeTexture}] = t ? t->handle : 0;
        record(ctx, cmd(WebGLOp::BindTexture, {target, t ? t->handle : 0}));
    });
    def("deleteTexture", 1, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t t = takeHandle(ctx, info.argument(0), HandleKind::Texture, "deleteTexture");
        if (!t) return;
        for (auto& [key, handle] : ctx->textures) if (handle == t) handle = 0;
        ctx->textureInfo.erase(t);
        record(ctx, cmd(WebGLOp::DeleteTexture, {t}));
    });
    for (const bool isFloat : {false, true}) {
        def(isFloat ? "texParameterf" : "texParameteri", 3, [isFloat, version](WebGLContextObject* ctx, const Info& info) {
            const uint32_t target = u32(info, 0), name = u32(info, 1);
            const double v = info.argument(2).toNumber();
            if (!isTextureTarget(ctx, target)) { ctx->setError(kInvalidEnum); return; }
            const uint32_t t = requireTexture(ctx, target);
            if (!t) return;
            const bool anisotropy = name == 0x84FE && ctx->extensions.count("EXT_texture_filter_anisotropic");
            const bool lod = name == 0x813A || name == 0x813B;  // TEXTURE_MIN_LOD, TEXTURE_MAX_LOD
            const bool known = (name >= 0x2800 && name <= 0x2803) || anisotropy ||
                               (version == 2 && (lod || name == 0x813C || name == 0x813D || name == 0x8072 || name == 0x884C || name == 0x884D));
            if (!known) { ctx->setError(kInvalidEnum); return; }
            ctx->textureInfo[t].parameters[name] = v;
            if (anisotropy || lod) record(ctx, cmd(WebGLOp::TexParameterf, {target, name}, {static_cast<float>(v)}));
            else record(ctx, cmd(WebGLOp::TexParameteri, {target, name, toUint(Value::number(v))}));
        });
    }
    def("getTexParameter", 2, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t target = u32(info, 0), name = u32(info, 1);
        if (!isTextureTarget(ctx, target)) { ctx->setError(kInvalidEnum); return Value::null(); }
        const uint32_t t = requireTexture(ctx, target);
        if (!t) return Value::null();
        if (name == 0x912F) return Value::boolean(ctx->textureInfo[t].immutable);  // TEXTURE_IMMUTABLE_FORMAT
        const auto& set = ctx->textureInfo[t].parameters;
        if (auto it = set.find(name); it != set.end()) return Value::number(it->second);
        switch (name) {
            case 0x2800: return Value::number(0x2601);                          // MAG_FILTER: LINEAR
            case 0x2801: return Value::number(0x2702);                          // MIN_FILTER: NEAREST_MIPMAP_LINEAR
            case 0x2802: case 0x2803: case 0x8072: return Value::number(0x2901);  // WRAP_*: REPEAT
            case 0x813A: return Value::number(-1000);
            case 0x813B: case 0x813D: return Value::number(1000);
            case 0x813C: case 0x884C: return Value::number(0);
            case 0x884D: return Value::number(0x0203);                          // COMPARE_FUNC: LEQUAL
            case 0x84FE: return Value::number(1);
            default: ctx->setError(kInvalidEnum); return Value::null();
        }
    });

    // (target, level, internalformat, width, height, border, format, type, source[, srcOffset])
    // or (target, level, internalformat, format, type, source)
    def("texImage2D", 6, [page](WebGLContextObject* ctx, const Info& info) {
        const bool sized = info.argumentCount() >= 9;
        if (!sized && info.argumentCount() != 6) typeError("texImage2D", "Overload resolution failed.");
        const uint32_t target = u32(info, 0), internalformat = u32(info, 2);
        const int32_t level = i32(info, 1);
        int64_t width = sized ? i32(info, 3) : -1, height = sized ? i32(info, 4) : -1;
        const int32_t border = sized ? i32(info, 5) : 0;
        const uint32_t format = u32(info, sized ? 6 : 3), type = u32(info, sized ? 7 : 4);
        const uint64_t srcOffset = info.argumentCount() > 9 ? u32(info, 9) : 0;
        if (!isImageTarget2D(target)) { ctx->setError(kInvalidEnum); return; }
        if (border != 0 || (sized && !checkImage(ctx, target, level, width, height, 1)) || level < 0) { ctx->setError(kInvalidValue); return; }
        const uint32_t t = requireTexture(ctx, target);
        if (!t) return;
        if (ctx->textureInfo[t].immutable) { ctx->setError(kInvalidOperation); return; }
        std::vector<uint8_t> pixels;
        if (!uploadPixels(ctx, page, info.argument(sized ? 8 : 5), srcOffset, width, height, 1, format, type, false, "texImage2D", pixels)) return;
        WebGLCommand c = cmd(WebGLOp::TexImage2D, {target, uint32_t(level), internalformat, uint32_t(width), uint32_t(height), format, type});
        c.data = std::move(pixels);
        record(ctx, std::move(c));
    });
    // (target, level, x, y, width, height, format, type, source[, srcOffset]) or (target, level, x, y, format, type, source)
    def("texSubImage2D", 7, [page](WebGLContextObject* ctx, const Info& info) {
        const bool sized = info.argumentCount() >= 9;
        if (!sized && info.argumentCount() != 7) typeError("texSubImage2D", "Overload resolution failed.");
        const uint32_t target = u32(info, 0);
        const int32_t level = i32(info, 1), x = i32(info, 2), y = i32(info, 3);
        int64_t width = sized ? i32(info, 4) : -1, height = sized ? i32(info, 5) : -1;
        const uint32_t format = u32(info, sized ? 6 : 4), type = u32(info, sized ? 7 : 5);
        const uint64_t srcOffset = info.argumentCount() > 9 ? u32(info, 9) : 0;
        if (!isImageTarget2D(target)) { ctx->setError(kInvalidEnum); return; }
        if (level < 0 || x < 0 || y < 0 || (sized && !checkImage(ctx, target, level, width, height, 1))) { ctx->setError(kInvalidValue); return; }
        if (!requireTexture(ctx, target)) return;
        const Value source = info.argument(sized ? 8 : 6);
        if (source.isNull() || source.isUndefined()) { ctx->setError(kInvalidValue); return; }
        std::vector<uint8_t> pixels;
        if (!uploadPixels(ctx, page, source, srcOffset, width, height, 1, format, type, false, "texSubImage2D", pixels)) return;
        if (pixels.empty()) return;
        WebGLCommand c = cmd(WebGLOp::TexSubImage2D, {target, uint32_t(level), uint32_t(x), uint32_t(y), uint32_t(width), uint32_t(height), format, type});
        c.data = std::move(pixels);
        record(ctx, std::move(c));
    });
    auto compressed = [](WebGLContextObject* ctx, uint32_t target, int32_t level, uint32_t format, int64_t width, int64_t height,
                         const Value& source, uint64_t offset, uint64_t length, const char* method, Bytes& bytes) {
        if (!bytesOf(source, bytes)) typeError(method, "The provided value is not an ArrayBufferView.");
        if (!isImageTarget2D(target) || format < 0x83F0 || format > 0x83F3 || !ctx->extensions.count("WEBGL_compressed_texture_s3tc")) {
            ctx->setError(kInvalidEnum);
            return false;
        }
        if (!checkImage(ctx, target, level, width, height, 1) || !requireTexture(ctx, target)) return false;
        const uint64_t block = format <= 0x83F1 ? 8 : 16;
        if (!subRange(bytes, offset, length) || bytes.size != uint64_t((width + 3) / 4) * uint64_t((height + 3) / 4) * block) {
            ctx->setError(kInvalidValue);
            return false;
        }
        return bytes.size > 0;
    };
    def("compressedTexImage2D", 7, [compressed](WebGLContextObject* ctx, const Info& info) {
        const uint32_t target = u32(info, 0), format = u32(info, 2);
        const int32_t level = i32(info, 1), width = i32(info, 3), height = i32(info, 4), border = i32(info, 5);
        const uint64_t offset = u32(info, 7), length = u32(info, 8);
        if (border) { ctx->setError(kInvalidValue); return; }
        Bytes bytes;
        if (!compressed(ctx, target, level, format, width, height, info.argument(6), offset, length, "compressedTexImage2D", bytes)) return;
        WebGLCommand c = cmd(WebGLOp::CompressedTexImage2D, {target, uint32_t(level), format, uint32_t(width), uint32_t(height)});
        c.data.assign(bytes.data, bytes.data + bytes.size);
        record(ctx, std::move(c));
    });
    def("compressedTexSubImage2D", 8, [compressed](WebGLContextObject* ctx, const Info& info) {
        const uint32_t target = u32(info, 0), format = u32(info, 6);
        const int32_t level = i32(info, 1), x = i32(info, 2), y = i32(info, 3), width = i32(info, 4), height = i32(info, 5);
        const uint64_t offset = u32(info, 8), length = u32(info, 9);
        if (x < 0 || y < 0) { ctx->setError(kInvalidValue); return; }
        Bytes bytes;
        if (!compressed(ctx, target, level, format, width, height, info.argument(7), offset, length, "compressedTexSubImage2D", bytes)) return;
        WebGLCommand c = cmd(WebGLOp::CompressedTexSubImage2D, {target, uint32_t(level), uint32_t(x), uint32_t(y), uint32_t(width), uint32_t(height), format});
        c.data.assign(bytes.data, bytes.data + bytes.size);
        record(ctx, std::move(c));
    });
    def("copyTexImage2D", 8, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t target = u32(info, 0), format = u32(info, 2);
        const int32_t level = i32(info, 1), width = i32(info, 5), height = i32(info, 6);
        if (!isImageTarget2D(target)) { ctx->setError(kInvalidEnum); return; }
        // ALPHA, RGB, RGBA, LUMINANCE, LUMINANCE_ALPHA
        if (!(format >= 0x1906 && format <= 0x190A) && !(ctx->version == 2 && sizedColorFormat(format))) { ctx->setError(kInvalidEnum); return; }
        if (i32(info, 7) != 0) { ctx->setError(kInvalidValue); return; }
        if (!checkImage(ctx, target, level, width, height, 1)) return;
        const uint32_t t = requireTexture(ctx, target);
        if (!t) return;
        if (ctx->textureInfo[t].immutable) { ctx->setError(kInvalidOperation); return; }
        record(ctx, cmd(WebGLOp::CopyTexImage2D, {target, uint32_t(level), format, u32(info, 3), u32(info, 4), uint32_t(width), uint32_t(height)}));
    });
    def("copyTexSubImage2D", 8, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t target = u32(info, 0);
        const int32_t level = i32(info, 1), x = i32(info, 2), y = i32(info, 3), width = i32(info, 6), height = i32(info, 7);
        if (!isImageTarget2D(target)) { ctx->setError(kInvalidEnum); return; }
        if (x < 0 || y < 0) { ctx->setError(kInvalidValue); return; }
        if (!checkImage(ctx, target, level, width, height, 1) || !requireTexture(ctx, target)) return;
        record(ctx, cmd(WebGLOp::CopyTexSubImage2D, {target, uint32_t(level), uint32_t(x), uint32_t(y), u32(info, 4), u32(info, 5),
                                                      uint32_t(width), uint32_t(height)}));
    });
    def("generateMipmap", 1, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t target = u32(info, 0);
        if (!isTextureTarget(ctx, target)) { ctx->setError(kInvalidEnum); return; }
        if (requireTexture(ctx, target)) record(ctx, cmd(WebGLOp::GenerateMipmap, {target}));
    });
    if (version != 2) return;

    for (const bool is3D : {false, true}) {
        def(is3D ? "texStorage3D" : "texStorage2D", is3D ? 6 : 5, [is3D](WebGLContextObject* ctx, const Info& info) {
            const uint32_t target = u32(info, 0), format = u32(info, 2);
            const int32_t levels = i32(info, 1), width = i32(info, 3), height = i32(info, 4), depth = is3D ? i32(info, 5) : 1;
            const bool fits = is3D ? isImageTarget3D(target) : target == GL::TEXTURE_2D || target == GL::TEXTURE_CUBE_MAP;
            if (!fits) { ctx->setError(kInvalidEnum); return; }
            if (levels < 1 || width < 1 || height < 1 || depth < 1) { ctx->setError(kInvalidValue); return; }
            const bool s3tc = !is3D && format >= 0x83F0 && format <= 0x83F3 && ctx->extensions.count("WEBGL_compressed_texture_s3tc");
            if (!s3tc && !sizedColorFormat(format) && !sizedDepthFormat(format)) { ctx->setError(kInvalidEnum); return; }
            if (!checkImage(ctx, target, 0, width, height, depth)) return;
            const uint32_t t = requireTexture(ctx, target);
            if (!t) return;
            const int32_t largest = std::max({width, height, target == kTexture3D ? depth : 1});
            if (ctx->textureInfo[t].immutable || levels > 31 || (largest >> (levels - 1)) == 0) { ctx->setError(kInvalidOperation); return; }
            ctx->textureInfo[t].immutable = true;
            if (is3D) record(ctx, cmd(WebGLOp::TexStorage3D, {target, uint32_t(levels), format, uint32_t(width), uint32_t(height), uint32_t(depth)}));
            else record(ctx, cmd(WebGLOp::TexStorage2D, {target, uint32_t(levels), format, uint32_t(width), uint32_t(height)}));
        });
    }
    def("texImage3D", 10, [page](WebGLContextObject* ctx, const Info& info) {
        const uint32_t target = u32(info, 0), internalformat = u32(info, 2), format = u32(info, 7), type = u32(info, 8);
        const int32_t level = i32(info, 1), depth = i32(info, 5), border = i32(info, 6);
        int64_t width = i32(info, 3), height = i32(info, 4);
        const uint64_t srcOffset = u32(info, 10);
        if (!isImageTarget3D(target)) { ctx->setError(kInvalidEnum); return; }
        if (border) { ctx->setError(kInvalidValue); return; }
        if (!checkImage(ctx, target, level, width, height, depth)) return;
        const uint32_t t = requireTexture(ctx, target);
        if (!t) return;
        if (ctx->textureInfo[t].immutable) { ctx->setError(kInvalidOperation); return; }
        std::vector<uint8_t> pixels;
        if (!uploadPixels(ctx, page, info.argument(9), srcOffset, width, height, uint32_t(depth), format, type, true, "texImage3D", pixels)) return;
        WebGLCommand c = cmd(WebGLOp::TexImage3D, {target, uint32_t(level), internalformat, uint32_t(width), uint32_t(height), uint32_t(depth), format, type});
        c.data = std::move(pixels);
        record(ctx, std::move(c));
    });
    def("texSubImage3D", 11, [page](WebGLContextObject* ctx, const Info& info) {
        const uint32_t target = u32(info, 0), format = u32(info, 8), type = u32(info, 9);
        const int32_t level = i32(info, 1), x = i32(info, 2), y = i32(info, 3), z = i32(info, 4), depth = i32(info, 7);
        int64_t width = i32(info, 5), height = i32(info, 6);
        const uint64_t srcOffset = u32(info, 11);
        if (!isImageTarget3D(target)) { ctx->setError(kInvalidEnum); return; }
        const Value source = info.argument(10);
        if (x < 0 || y < 0 || z < 0 || source.isNull() || source.isUndefined()) { ctx->setError(kInvalidValue); return; }
        if (!checkImage(ctx, target, level, width, height, depth) || !requireTexture(ctx, target)) return;
        std::vector<uint8_t> pixels;
        if (!uploadPixels(ctx, page, source, srcOffset, width, height, uint32_t(depth), format, type, true, "texSubImage3D", pixels)) return;
        if (pixels.empty()) return;
        WebGLCommand c = cmd(WebGLOp::TexSubImage3D, {target, uint32_t(level), uint32_t(x), uint32_t(y), uint32_t(z), uint32_t(width),
                                                       uint32_t(height), uint32_t(depth), format, type});
        c.data = std::move(pixels);
        record(ctx, std::move(c));
    });

    // Sampler objects
    def("createSampler", 0, [page](WebGLContextObject* ctx, const Info&) {
        return page->create(ctx, HandleKind::Sampler, WebGLOp::CreateSampler);
    });
    installIs(def, "isSampler", HandleKind::Sampler);
    def("deleteSampler", 1, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t s = takeHandle(ctx, info.argument(0), HandleKind::Sampler, "deleteSampler");
        if (!s) return;
        for (auto& [unit, handle] : ctx->samplers) if (handle == s) handle = 0;
        ctx->samplerParameters.erase(s);
        record(ctx, cmd(WebGLOp::DeleteSampler, {s}));
    });
    def("bindSampler", 2, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t unit = u32(info, 0);
        bool bad = false;
        const uint32_t s = handleOf(ctx, info.argument(1), HandleKind::Sampler, "bindSampler", &bad);
        if (bad) return;
        if (unit >= uint32_t(NX::WebGLRenderingContext::hostCaps().maxCombinedTextureUnits)) { ctx->setError(kInvalidValue); return; }
        ctx->samplers[unit] = s;
        record(ctx, cmd(WebGLOp::BindSampler, {unit, s}));
    });
    for (const bool isFloat : {false, true}) {
        def(isFloat ? "samplerParameterf" : "samplerParameteri", 3, [isFloat](WebGLContextObject* ctx, const Info& info) {
            const uint32_t s = handleOf(ctx, info.argument(0), HandleKind::Sampler, "samplerParameteri"), name = u32(info, 1);
            const double v = info.argument(2).toNumber();
            if (!s) return;
            const bool lod = name == 0x813A || name == 0x813B || name == 0x84FE;
            if (!lod && !(name >= 0x2800 && name <= 0x2803) && name != 0x8072 && name != 0x884C && name != 0x884D) {
                ctx->setError(kInvalidEnum);
                return;
            }
            if (name == 0x84FE && !ctx->extensions.count("EXT_texture_filter_anisotropic")) { ctx->setError(kInvalidEnum); return; }
            ctx->samplerParameters[s][name] = v;
            if (lod) record(ctx, cmd(WebGLOp::SamplerParameterf, {s, name}, {static_cast<float>(v)}));
            else record(ctx, cmd(WebGLOp::SamplerParameteri, {s, name, toUint(Value::number(v))}));
        });
    }
    def("getSamplerParameter", 2, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t s = handleOf(ctx, info.argument(0), HandleKind::Sampler, "getSamplerParameter"), name = u32(info, 1);
        if (!s) return Value::null();
        const auto& set = ctx->samplerParameters[s];
        if (auto it = set.find(name); it != set.end()) return Value::number(it->second);
        switch (name) {
            case 0x2800: return Value::number(0x2601);
            case 0x2801: return Value::number(0x2702);
            case 0x2802: case 0x2803: case 0x8072: return Value::number(0x2901);
            case 0x813A: return Value::number(-1000);
            case 0x813B: return Value::number(1000);
            case 0x884C: return Value::number(0);
            case 0x884D: return Value::number(0x0203);
            default: ctx->setError(kInvalidEnum); return Value::null();
        }
    });
}

// ---- Framebuffers and renderbuffers ----

void installFramebuffers(const MethodTable& def, const PagePtr& page, int version) {
    // The framebuffer bound to a target; 0 with an error for the drawing buffer, which takes no attachments
    auto attachable = [](WebGLContextObject* ctx, uint32_t target) -> uint32_t {
        if (!isFramebufferTarget(ctx, target)) { ctx->setError(kInvalidEnum); return 0; }
        const uint32_t f = target == kReadFramebuffer ? ctx->readFramebuffer : ctx->drawFramebuffer;
        if (!f) ctx->setError(kInvalidOperation);
        return f;
    };
    auto isPoint = [](WebGLContextObject* ctx, uint32_t point) {
        const uint32_t colors = ctx->version == 2 || ctx->extensions.count("WEBGL_draw_buffers")
                                    ? uint32_t(NX::WebGLRenderingContext::hostCaps().maxColorAttachments) : 1;
        if ((point >= 0x8CE0 && point < 0x8CE0 + colors) || point == 0x8D00 || point == 0x8D20 || point == 0x821A) return true;
        ctx->setError(kInvalidEnum);
        return false;
    };
    auto attach = [](WebGLContextObject* ctx, uint32_t framebuffer, uint32_t point, const Attachment& what) {
        auto& points = ctx->attachments[framebuffer];
        for (uint32_t p : {point == 0x821A ? 0x8D00u : point, point == 0x821A ? 0x8D20u : point}) {  // DEPTH_STENCIL is both
            if (what.handle) points[p] = what;
            else points.erase(p);
        }
    };
    def("createFramebuffer", 0, [page](WebGLContextObject* ctx, const Info&) {
        return page->create(ctx, HandleKind::Framebuffer, WebGLOp::CreateFramebuffer);
    });
    installIs(def, "isFramebuffer", HandleKind::Framebuffer);
    def("bindFramebuffer", 2, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t target = u32(info, 0);
        bool bad = false;
        auto* f = objectOf(ctx, info.argument(1), HandleKind::Framebuffer, "bindFramebuffer", &bad);
        if (bad) return;
        if (!isFramebufferTarget(ctx, target)) { ctx->setError(kInvalidEnum); return; }
        if (f) f->used = true;
        const uint32_t handle = f ? f->handle : 0;
        if (target != kReadFramebuffer) ctx->drawFramebuffer = handle;
        if (target != kDrawFramebuffer) ctx->readFramebuffer = handle;
        record(ctx, cmd(WebGLOp::BindFramebuffer, {target, handle}));
    });
    def("deleteFramebuffer", 1, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t f = takeHandle(ctx, info.argument(0), HandleKind::Framebuffer, "deleteFramebuffer");
        if (!f) return;
        if (ctx->drawFramebuffer == f) ctx->drawFramebuffer = 0;
        if (ctx->readFramebuffer == f) ctx->readFramebuffer = 0;
        ctx->attachments.erase(f);
        record(ctx, cmd(WebGLOp::DeleteFramebuffer, {f}));
    });
    def("checkFramebufferStatus", 1, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t target = u32(info, 0);
        if (!isFramebufferTarget(ctx, target)) { ctx->setError(kInvalidEnum); return Value::number(0); }
        return Value::number(ctx->gl->checkFramebufferStatus(target));
    });
    def("framebufferTexture2D", 5, [attachable, isPoint, attach, version](WebGLContextObject* ctx, const Info& info) {
        const uint32_t target = u32(info, 0), point = u32(info, 1), image = u32(info, 2);
        const int32_t level = i32(info, 4);
        bool bad = false;
        const uint32_t t = handleOf(ctx, info.argument(3), HandleKind::Texture, "framebufferTexture2D", &bad);
        if (bad || !isPoint(ctx, point)) return;
        if (!isImageTarget2D(image)) { ctx->setError(kInvalidEnum); return; }
        if (level < 0 || (version == 1 && level > 0 && !ctx->extensions.count("OES_fbo_render_mipmap"))) { ctx->setError(kInvalidValue); return; }
        const uint32_t f = attachable(ctx, target);
        if (!f) return;
        if (t && ctx->textureInfo[t].target != (image == GL::TEXTURE_2D ? GL::TEXTURE_2D : GL::TEXTURE_CUBE_MAP)) {
            ctx->setError(kInvalidOperation);
            return;
        }
        attach(ctx, f, point, {0x1702, t, uint32_t(level), image == GL::TEXTURE_2D ? 0 : image, 0});
        record(ctx, cmd(WebGLOp::FramebufferTexture2D, {target, point, image, t, uint32_t(level)}));
    });
    def("framebufferRenderbuffer", 4, [attachable, isPoint, attach](WebGLContextObject* ctx, const Info& info) {
        const uint32_t target = u32(info, 0), point = u32(info, 1);
        bool bad = false;
        const uint32_t r = handleOf(ctx, info.argument(3), HandleKind::Renderbuffer, "framebufferRenderbuffer", &bad);
        if (bad || !isPoint(ctx, point)) return;
        if (u32(info, 2) != GL::RENDERBUFFER) { ctx->setError(kInvalidEnum); return; }
        const uint32_t f = attachable(ctx, target);
        if (!f) return;
        attach(ctx, f, point, {GL::RENDERBUFFER, r, 0, 0, 0});
        record(ctx, cmd(WebGLOp::FramebufferRenderbuffer, {target, point, r}));
    });
    def("getFramebufferAttachmentParameter", 3, [version](WebGLContextObject* ctx, const Info& info) {
        const uint32_t target = u32(info, 0), point = u32(info, 1), name = u32(info, 2);
        if (!isFramebufferTarget(ctx, target)) { ctx->setError(kInvalidEnum); return Value::null(); }
        const uint32_t f = target == kReadFramebuffer ? ctx->readFramebuffer : ctx->drawFramebuffer;
        if (!f) {
            // WebGL 2 may ask about the drawing buffer
            if (version == 2 && (point == 0x0405 || point == 0x1801 || point == 0x1802)) {
                if (name == 0x8CD0) return Value::number(0x8218);  // FRAMEBUFFER_DEFAULT
                if (name == 0x8210) return Value::number(0x2601);  // COLOR_ENCODING: LINEAR
                if (name >= 0x8212 && name <= 0x8214) return Value::number(point == 0x0405 ? 8 : 0);
                if (name == 0x8215) return Value::number(point == 0x0405 && ctx->gl->attributes().alpha ? 8 : 0);
                if (name == 0x8216) return Value::number(point == 0x1801 ? 24 : 0);
                if (name == 0x8217) return Value::number(point == 0x1802 && ctx->gl->attributes().stencil ? 8 : 0);
                ctx->setError(kInvalidEnum);
            } else {
                ctx->setError(kInvalidOperation);
            }
            return Value::null();
        }
        const auto& points = ctx->attachments[f];
        auto it = points.find(point == 0x821A ? 0x8D00 : point);
        if (name == 0x8CD0) return Value::number(it == points.end() ? 0 : it->second.type);
        if (it == points.end()) { ctx->setError(kInvalidEnum); return Value::null(); }
        switch (name) {
            case 0x8CD1: return wrapperOf(ctx, it->second.handle);
            case 0x8CD2: return Value::number(it->second.level);
            case 0x8CD3: return Value::number(it->second.face);
            case 0x8CD4: if (version == 2) return Value::number(it->second.layer); break;
            case 0x8210: return Value::number(0x2601);
            case 0x8211: return Value::number(0x8C17);  // COMPONENT_TYPE: UNSIGNED_NORMALIZED
            default: break;
        }
        ctx->setError(kInvalidEnum);
        return Value::null();
    });

    def("createRenderbuffer", 0, [page](WebGLContextObject* ctx, const Info&) {
        return page->create(ctx, HandleKind::Renderbuffer, WebGLOp::CreateRenderbuffer);
    });
    installIs(def, "isRenderbuffer", HandleKind::Renderbuffer);
    def("bindRenderbuffer", 2, [](WebGLContextObject* ctx, const Info& info) {
        bool bad = false;
        auto* r = objectOf(ctx, info.argument(1), HandleKind::Renderbuffer, "bindRenderbuffer", &bad);
        if (bad) return;
        if (u32(info, 0) != GL::RENDERBUFFER) { ctx->setError(kInvalidEnum); return; }
        if (r) r->used = true;
        ctx->renderbuffer = r ? r->handle : 0;
        record(ctx, cmd(WebGLOp::BindRenderbuffer, {ctx->renderbuffer}));
    });
    def("deleteRenderbuffer", 1, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t r = takeHandle(ctx, info.argument(0), HandleKind::Renderbuffer, "deleteRenderbuffer");
        if (!r) return;
        if (ctx->renderbuffer == r) ctx->renderbuffer = 0;
        ctx->renderbufferInfo.erase(r);
        record(ctx, cmd(WebGLOp::DeleteRenderbuffer, {r}));
    });
    auto storage = [](WebGLContextObject* ctx, uint32_t target, int32_t samples, uint32_t format, int32_t width, int32_t height) {
        const NX::HostCaps& caps = NX::WebGLRenderingContext::hostCaps();
        if (target != GL::RENDERBUFFER) { ctx->setError(kInvalidEnum); return; }
        if (width < 0 || height < 0 || samples < 0 || width > caps.maxRenderbufferSize || height > caps.maxRenderbufferSize) {
            ctx->setError(kInvalidValue);
            return;
        }
        if (!renderbufferFormat(ctx, format)) { ctx->setError(kInvalidEnum); return; }
        if (!ctx->renderbuffer || samples > caps.maxSamples) { ctx->setError(kInvalidOperation); return; }
        ctx->renderbufferInfo[ctx->renderbuffer] = {width, height, samples, format};
        record(ctx, cmd(WebGLOp::RenderbufferStorage, {uint32_t(samples), format, uint32_t(width), uint32_t(height)}));
    };
    def("renderbufferStorage", 4, [storage](WebGLContextObject* ctx, const Info& info) {
        storage(ctx, u32(info, 0), 0, u32(info, 1), i32(info, 2), i32(info, 3));
    });
    def("getRenderbufferParameter", 2, [version](WebGLContextObject* ctx, const Info& info) {
        const uint32_t name = u32(info, 1);
        if (u32(info, 0) != GL::RENDERBUFFER) { ctx->setError(kInvalidEnum); return Value::null(); }
        if (!ctx->renderbuffer) { ctx->setError(kInvalidOperation); return Value::null(); }
        const RenderbufferInfo& r = ctx->renderbufferInfo[ctx->renderbuffer];
        const bool depth = r.format == 0x81A5 || r.format == 0x81A6 || r.format == 0x8CAC, both = r.format == 0x84F9 || r.format == 0x88F0 || r.format == 0x8CAD;
        const bool color = !depth && !both && r.format != 0x8D48;
        switch (name) {
            case 0x8D42: return Value::number(r.width);
            case 0x8D43: return Value::number(r.height);
            case 0x8D44: return Value::number(r.format);
            case 0x8D50: case 0x8D51: case 0x8D52: case 0x8D53:  // RED, GREEN, BLUE, ALPHA size
                if (!color) return Value::number(0);
                if (r.format == 0x8056) return Value::number(4);                         // RGBA4
                if (r.format == 0x8057) return Value::number(name == 0x8D53 ? 1 : 5);    // RGB5_A1
                if (r.format == 0x8D62) return Value::number(name == 0x8D53 ? 0 : name == 0x8D51 ? 6 : 5);  // RGB565
                return Value::number(8);
            case 0x8D54: return Value::number(r.format == 0x81A5 ? 16 : depth || both ? 24 : 0);
            case 0x8D55: return Value::number(both || r.format == 0x8D48 ? 8 : 0);
            case 0x8CAB: if (version == 2) return Value::number(r.samples); break;
            default: break;
        }
        ctx->setError(kInvalidEnum);
        return Value::null();
    });

    // readPixels(x, y, width, height, format, type, array[, dstOffset]), or in WebGL 2 an
    // offset into the pixel pack buffer
    def("readPixels", 7, [version](WebGLContextObject* ctx, const Info& info) {
        const int32_t x = i32(info, 0), y = i32(info, 1), width = i32(info, 2), height = i32(info, 3);
        const uint32_t format = u32(info, 4), type = u32(info, 5);
        const uint64_t dstOffset = version == 2 ? u32(info, 7) : 0;
        const Value target = info.argument(6);
        const uint32_t packBuffer = ctx->boundBuffer(kPixelPackBuffer);
        const bool toBuffer = version == 2 && target.isNumber();
        const int64_t at = toBuffer ? offsetOf(info, 6) : 0;
        Bytes bytes;
        if (!toBuffer && !bytesOf(target, bytes)) {
            if (target.isNull()) { ctx->setError(kInvalidValue); return; }
            typeError("readPixels", "parameter 7 is not of type 'ArrayBufferView'.");
        }
        const size_t bpp = NX::WebGLRenderingContext::bytesPerPixel(format, type);
        if (!bpp) { ctx->setError(kInvalidEnum); return; }
        const NX::HostCaps& caps = NX::WebGLRenderingContext::hostCaps();
        if (width < 0 || height < 0 || at < 0) { ctx->setError(kInvalidValue); return; }
        if (toBuffer != (packBuffer != 0) || (!toBuffer && !arrayFits(bytes, type))) { ctx->setError(kInvalidOperation); return; }
        const WebGLPixelLayout layout = webglPixelLayout(ctx->pack, uint32_t(width), uint32_t(height), 1, bpp);
        const uint64_t room = toBuffer ? ctx->bufferInfo[packBuffer].size - std::min<uint64_t>(uint64_t(at), ctx->bufferInfo[packBuffer].size) : 0;
        if (!toBuffer && !subRange(bytes, dstOffset, 0)) { ctx->setError(kInvalidValue); return; }
        if (!layout.valid || layout.required > (toBuffer ? room : bytes.size)) { ctx->setError(kInvalidOperation); return; }
        if (width == 0 || height == 0) return;
        // Bigger than any framebuffer: the page's array is that big, but the copy need not be made
        if (width > caps.maxTextureSize || height > caps.maxTextureSize) { ctx->setError(kInvalidValue); return; }

        std::vector<uint8_t> memory;
        if (toBuffer) {
            memory.resize(static_cast<size_t>(layout.required));
            ctx->gl->getBufferSubData(kPixelPackBuffer, static_cast<size_t>(at), memory.size(), memory.data());
            bytes = {memory.data(), memory.size(), 1, nullptr};
        }
        // Read into rows of its own, which start as what the page has there: pixels outside
        // the framebuffer keep that
        std::vector<uint8_t> rows = webglUnpack(bytes.data, layout, uint32_t(height), 1);
        // Without GL (headless) the pixels read back as transparent black
        const bool live = NX::WebGLRenderingContext::glAvailable();
        if (!live) std::fill(rows.begin(), rows.end(), uint8_t(0));
        else if (!ctx->gl->readPixels(x, y, width, height, format, type, rows.data())) return;
        for (uint32_t row = 0; row < uint32_t(height); ++row) {
            std::memcpy(bytes.data + layout.start + row * layout.rowStride, rows.data() + row * layout.rowBytes,
                        static_cast<size_t>(layout.rowBytes));
        }
        if (toBuffer) {
            WebGLCommand c = cmd(WebGLOp::BufferSubData, {kPixelPackBuffer, uint32_t(at)});
            c.data = std::move(memory);
            record(ctx, std::move(c));
        }
    });
    if (version != 2) return;

    def("renderbufferStorageMultisample", 5, [storage](WebGLContextObject* ctx, const Info& info) {
        storage(ctx, u32(info, 0), i32(info, 1), u32(info, 2), i32(info, 3), i32(info, 4));
    });
    def("framebufferTextureLayer", 5, [attachable, isPoint, attach](WebGLContextObject* ctx, const Info& info) {
        const uint32_t target = u32(info, 0), point = u32(info, 1);
        const int32_t level = i32(info, 3), layer = i32(info, 4);
        bool bad = false;
        const uint32_t t = handleOf(ctx, info.argument(2), HandleKind::Texture, "framebufferTextureLayer", &bad);
        if (bad || !isPoint(ctx, point)) return;
        if (level < 0 || layer < 0) { ctx->setError(kInvalidValue); return; }
        const uint32_t f = attachable(ctx, target);
        if (!f) return;
        if (t && !isImageTarget3D(ctx->textureInfo[t].target)) { ctx->setError(kInvalidOperation); return; }
        attach(ctx, f, point, {0x1702, t, uint32_t(level), 0, uint32_t(layer)});
        record(ctx, cmd(WebGLOp::FramebufferTextureLayer, {target, point, t, uint32_t(level), uint32_t(layer)}));
    });
    def("blitFramebuffer", 10, [](WebGLContextObject* ctx, const Info& info) {
        WebGLCommand c = cmd(WebGLOp::BlitFramebuffer);
        for (size_t i = 0; i < 10; ++i) c.u[i] = u32(info, i);
        const uint32_t mask = c.u[8], filter = c.u[9];
        if (mask & ~(GL::COLOR_BUFFER_BIT | GL::DEPTH_BUFFER_BIT | GL::STENCIL_BUFFER_BIT)) { ctx->setError(kInvalidValue); return; }
        if (filter != GL::NEAREST && filter != GL::LINEAR) { ctx->setError(kInvalidEnum); return; }
        if (filter == GL::LINEAR && (mask & ~GL::COLOR_BUFFER_BIT)) { ctx->setError(kInvalidOperation); return; }
        record(ctx, std::move(c));
    });
    def("readBuffer", 1, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t source = u32(info, 0);
        const bool color = source >= 0x8CE0 && source < 0x8CE0 + uint32_t(NX::WebGLRenderingContext::hostCaps().maxColorAttachments);
        if (source && source != 0x0405 && !color) { ctx->setError(kInvalidEnum); return; }
        if (source && (ctx->readFramebuffer ? !color : source != 0x0405)) { ctx->setError(kInvalidOperation); return; }
        record(ctx, cmd(WebGLOp::ReadBuffer, {source}));
    });
    installDrawBuffers(def, "drawBuffers");
    // Hints that contents are no longer needed: keeping them is allowed
    for (const char* name : {"invalidateFramebuffer", "invalidateSubFramebuffer"}) {
        def(name, name[10] == 'F' ? 2 : 6, [](WebGLContextObject* ctx, const Info& info) {
            if (!isFramebufferTarget(ctx, u32(info, 0))) ctx->setError(kInvalidEnum);
        });
    }
    // clearBufferfv(buffer, drawbuffer, values[, srcOffset]) and its int and unsigned forms
    def("clearBufferfv", 3, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t buffer = u32(info, 0), index = u32(info, 1);
        std::vector<float> v = numbersOf<float>(info.argument(2), "clearBufferfv");
        if (!sliceNumbers(ctx, v, info, 3)) return;
        if (buffer != 0x1800 && buffer != 0x1801) { ctx->setError(kInvalidEnum); return; }
        if (v.size() < (buffer == 0x1800 ? 4u : 1u)) { ctx->setError(kInvalidValue); return; }
        v.resize(4);
        record(ctx, cmd(WebGLOp::ClearBuffer, {0, buffer, index}, {v[0], v[1], v[2], v[3]}));
    });
    for (const bool isUnsigned : {false, true}) {
        const char* name = isUnsigned ? "clearBufferuiv" : "clearBufferiv";
        def(name, 3, [isUnsigned, name](WebGLContextObject* ctx, const Info& info) {
            const uint32_t buffer = u32(info, 0), index = u32(info, 1);
            std::vector<uint32_t> v = numbersOf<uint32_t>(info.argument(2), name);
            if (!sliceNumbers(ctx, v, info, 3)) return;
            if (buffer != 0x1800 && (isUnsigned || buffer != 0x1802)) { ctx->setError(kInvalidEnum); return; }
            if (v.size() < (buffer == 0x1800 ? 4u : 1u)) { ctx->setError(kInvalidValue); return; }
            v.resize(4);
            WebGLCommand c = cmd(WebGLOp::ClearBuffer, {isUnsigned ? 2u : 1u, buffer, index});
            c.data = rawBytes(v);
            record(ctx, std::move(c));
        });
    }
    def("clearBufferfi", 4, [](WebGLContextObject* ctx, const Info& info) {
        if (u32(info, 0) != 0x84F9) { ctx->setError(kInvalidEnum); return; }
        if (u32(info, 1) != 0) { ctx->setError(kInvalidValue); return; }
        record(ctx, cmd(WebGLOp::ClearBuffer, {3, 0x84F9, 0, u32(info, 3)}, {f32(info, 2)}));
    });
    def("getInternalformatParameter", 3, [page](WebGLContextObject* ctx, const Info& info) {
        if (u32(info, 0) != GL::RENDERBUFFER || u32(info, 2) != 0x80A9) { ctx->setError(kInvalidEnum); return Value::null(); }
        std::vector<int32_t> samples;
        for (int n = NX::WebGLRenderingContext::hostCaps().maxSamples; n > 1; n /= 2) samples.push_back(n);
        return page->array(samples);
    });
}

// ---- Uniform blocks, queries, syncs: WebGL 2 only ----

void installWebGL2(const MethodTable& def, const PagePtr& page) {
    installUniforms<uint32_t>(def, NX::UniformKind::UI1, "ui");
    installMatrix(def, "uniformMatrix2x3fv", NX::UniformKind::Mat2x3, 6);
    installMatrix(def, "uniformMatrix2x4fv", NX::UniformKind::Mat2x4, 8);
    installMatrix(def, "uniformMatrix3x2fv", NX::UniformKind::Mat3x2, 6);
    installMatrix(def, "uniformMatrix3x4fv", NX::UniformKind::Mat3x4, 12);
    installMatrix(def, "uniformMatrix4x2fv", NX::UniformKind::Mat4x2, 8);
    installMatrix(def, "uniformMatrix4x3fv", NX::UniformKind::Mat4x3, 12);
    installVertexArrays(def, page, "");
    installInstancing(def, "");
    def("drawRangeElements", 6, [](WebGLContextObject* ctx, const Info& info) {
        if (u32(info, 2) < u32(info, 1)) { ctx->setError(kInvalidValue); return; }
        drawElements(ctx, u32(info, 0), i32(info, 3), u32(info, 4), offsetOf(info, 5), 1, false);
    });

    def("getFragDataLocation", 2, [](WebGLContextObject* ctx, const Info& info) {
        const std::string name = info.argument(1).toString();
        const uint32_t p = handleOf(ctx, info.argument(0), HandleKind::Program, "getFragDataLocation");
        if (!p || !ctx->programs[p].linked) { ctx->setError(kInvalidOperation); return Value::number(-1); }
        // A single output is at 0; more than one must say where they are (GLSL ES 3.00)
        const std::string& source = ctx->shaders[ctx->programs[p].fragmentShader].compiledSource;
        for (const auto& d : NX::WebGLRenderingContext::declarations(source, "out")) {
            if (d.name != name) continue;
            const size_t at = source.rfind("location", source.find(name));
            const size_t equals = at == std::string::npos ? at : source.find('=', at);
            return Value::number(equals == std::string::npos ? 0 : std::atoi(source.c_str() + equals + 1));
        }
        return Value::number(-1);
    });
    def("getUniformBlockIndex", 2, [](WebGLContextObject* ctx, const Info& info) {
        const std::string name = info.argument(1).toString();
        const uint32_t p = handleOf(ctx, info.argument(0), HandleKind::Program, "getUniformBlockIndex");
        if (!p) return Value::null();
        const auto& blocks = ctx->programs[p].blocks;
        const auto it = std::find(blocks.begin(), blocks.end(), name);
        return Value::number(it == blocks.end() ? 4294967295.0 : static_cast<double>(it - blocks.begin()));  // INVALID_INDEX
    });
    def("uniformBlockBinding", 3, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t p = handleOf(ctx, info.argument(0), HandleKind::Program, "uniformBlockBinding"), index = u32(info, 1), binding = u32(info, 2);
        if (!p) return;
        ProgramInfo& program = ctx->programs[p];
        if (index >= program.blocks.size() || binding >= uint32_t(NX::WebGLRenderingContext::hostCaps().maxUniformBufferBindings)) {
            ctx->setError(kInvalidValue);
            return;
        }
        program.blockBindings[index] = binding;
        WebGLCommand c = cmd(WebGLOp::UniformBlockBinding, {p, binding});
        c.text = program.blocks[index];
        record(ctx, std::move(c));
    });
    def("getActiveUniformBlockName", 2, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t p = handleOf(ctx, info.argument(0), HandleKind::Program, "getActiveUniformBlockName"), index = u32(info, 1);
        if (!p) return Value::null();
        if (index >= ctx->programs[p].blocks.size()) { ctx->setError(kInvalidValue); return Value::null(); }
        return str(ctx->programs[p].blocks[index]);
    });
    def("getActiveUniformBlockParameter", 3, [page](WebGLContextObject* ctx, const Info& info) {
        const uint32_t p = handleOf(ctx, info.argument(0), HandleKind::Program, "getActiveUniformBlockParameter");
        const uint32_t index = u32(info, 1), name = u32(info, 2);
        if (!p) return Value::null();
        const ProgramInfo& program = ctx->programs[p];
        if (index >= program.blocks.size()) { ctx->setError(kInvalidValue); return Value::null(); }
        const auto& driver = ctx->gl->programReflection(p).blocks;
        const NX::WebGLRenderingContext::UniformBlockInfo block = index < driver.size() ? driver[index] : NX::WebGLRenderingContext::UniformBlockInfo{};
        switch (name) {
            case 0x8A3F: return Value::number(program.blockBindings[index]);
            case 0x8A40: return Value::number(block.dataSize);
            case 0x8A42: return Value::number(static_cast<double>(block.uniformIndices.size()));
            case 0x8A43: return page->array(block.uniformIndices);
            case 0x8A44: return Value::boolean(block.inVertexShader);
            case 0x8A46: return Value::boolean(block.inFragmentShader);
            default: ctx->setError(kInvalidEnum); return Value::null();
        }
    });
    def("getUniformIndices", 2, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t p = handleOf(ctx, info.argument(0), HandleKind::Program, "getUniformIndices");
        const Value names = info.argument(1);
        if (!names.isObject() || !names.asObject()->isArray()) typeError("getUniformIndices", "parameter 2 is not a sequence.");
        if (!p) return Value::null();
        auto* out = new Array();
        for (size_t i = 0; i < names.asObject()->length(); ++i) {
            const std::string name = names.asObject()->get(static_cast<uint32_t>(i)).toString();
            const auto& uniforms = ctx->programs[p].uniforms;
            auto it = std::find_if(uniforms.begin(), uniforms.end(), [&](const UniformInfo& u) { return u.name == name || u.name == name + "[0]"; });
            out->push(Value::number(it == uniforms.end() ? 4294967295.0 : static_cast<double>(it - uniforms.begin())));
        }
        return Value::object(out);
    });
    def("getActiveUniforms", 3, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t p = handleOf(ctx, info.argument(0), HandleKind::Program, "getActiveUniforms"), name = u32(info, 2);
        const std::vector<uint32_t> indices = numbersOf<uint32_t>(info.argument(1), "getActiveUniforms");
        if (!p) return Value::null();
        const auto& uniforms = ctx->programs[p].uniforms;
        const auto& driver = ctx->gl->programReflection(p).uniforms;
        auto* out = new Array();
        for (uint32_t i : indices) {
            if (i >= uniforms.size()) { ctx->setError(kInvalidValue); return Value::null(); }
            const NX::WebGLRenderingContext::ActiveInfo d = i < driver.size() ? driver[i] : NX::WebGLRenderingContext::ActiveInfo{};
            switch (name) {
                case 0x8A37: out->push(Value::number(uniforms[i].type)); break;
                case 0x8A38: out->push(Value::number(uniforms[i].size)); break;
                case 0x8A3A: out->push(Value::number(uniforms[i].block)); break;
                case 0x8A3B: out->push(Value::number(d.offset)); break;
                case 0x8A3C: out->push(Value::number(d.arrayStride)); break;
                case 0x8A3D: out->push(Value::number(d.matrixStride)); break;
                case 0x8A3E: out->push(Value::boolean(d.rowMajor)); break;
                default: ctx->setError(kInvalidEnum); return Value::null();
            }
        }
        return Value::object(out);
    });

    def("createQuery", 0, [page](WebGLContextObject* ctx, const Info&) {
        return page->create(ctx, HandleKind::Query, WebGLOp::CreateQuery);
    });
    installIs(def, "isQuery", HandleKind::Query);
    auto isQueryTarget = [](WebGLContextObject* ctx, uint32_t target) {
        if (target == 0x8C2F || target == 0x8D6A) return true;  // ANY_SAMPLES_PASSED(_CONSERVATIVE)
        ctx->setError(kInvalidEnum);
        return false;
    };
    def("beginQuery", 2, [isQueryTarget](WebGLContextObject* ctx, const Info& info) {
        const uint32_t target = u32(info, 0);
        auto* q = objectOf(ctx, info.argument(1), HandleKind::Query, "beginQuery");
        if (!q || !isQueryTarget(ctx, target)) return;
        uint32_t& kind = ctx->queryTargets[q->handle];
        // Both targets are one query for the driver
        for (const auto& [t, active] : ctx->activeQueries) if (active) { ctx->setError(kInvalidOperation); return; }
        if (kind && kind != target) { ctx->setError(kInvalidOperation); return; }
        kind = target;
        q->used = true;
        ctx->activeQueries[target] = q->handle;
        record(ctx, cmd(WebGLOp::BeginQuery, {target, q->handle}));
    });
    def("endQuery", 1, [isQueryTarget](WebGLContextObject* ctx, const Info& info) {
        const uint32_t target = u32(info, 0);
        if (!isQueryTarget(ctx, target)) return;
        if (!ctx->activeQueries[target]) { ctx->setError(kInvalidOperation); return; }
        ctx->activeQueries[target] = 0;
        record(ctx, cmd(WebGLOp::EndQuery, {target}));
    });
    def("getQuery", 2, [isQueryTarget](WebGLContextObject* ctx, const Info& info) {
        const uint32_t target = u32(info, 0);
        if (!isQueryTarget(ctx, target)) return Value::null();
        if (u32(info, 1) != 0x8865) { ctx->setError(kInvalidEnum); return Value::null(); }  // CURRENT_QUERY
        return wrapperOf(ctx, ctx->activeQueries[target]);
    });
    def("getQueryParameter", 2, [](WebGLContextObject* ctx, const Info& info) {
        auto* q = objectOf(ctx, info.argument(0), HandleKind::Query, "getQueryParameter");
        const uint32_t name = u32(info, 1);
        if (!q) return Value::null();
        for (const auto& [t, active] : ctx->activeQueries) if (active == q->handle) { ctx->setError(kInvalidOperation); return Value::null(); }
        if (!q->used) { ctx->setError(kInvalidOperation); return Value::null(); }
        if (name != 0x8866 && name != 0x8867) { ctx->setError(kInvalidEnum); return Value::null(); }
        bool available = true;
        uint32_t value = 0;
        ctx->gl->queryResult(q->handle, available, value);
        return name == 0x8867 ? Value::boolean(available) : Value::number(value ? 1 : 0);
    });
    def("deleteQuery", 1, [](WebGLContextObject* ctx, const Info& info) {
        const uint32_t q = takeHandle(ctx, info.argument(0), HandleKind::Query, "deleteQuery");
        if (!q) return;
        for (auto& [target, active] : ctx->activeQueries) {
            if (active != q) continue;
            active = 0;
            record(ctx, cmd(WebGLOp::EndQuery, {target}));
        }
        ctx->queryTargets.erase(q);
        record(ctx, cmd(WebGLOp::DeleteQuery, {q}));
    });

    // A fence is passed as soon as what was recorded before it has been replayed
    def("fenceSync", 2, [page](WebGLContextObject* ctx, const Info& info) {
        if (u32(info, 0) != 0x9117) { ctx->setError(kInvalidEnum); return Value::null(); }
        if (u32(info, 1) != 0) { ctx->setError(kInvalidValue); return Value::null(); }
        const uint32_t handle = ctx->gl->newHandle();
        auto* obj = new WebGLHandleObject(HandleKind::Sync, handle, ctx);
        obj->setPrototype(page->prototype("WebGLSync"));
        return Value::object(obj);
    });
    installIs(def, "isSync", HandleKind::Sync);
    def("deleteSync", 1, [](WebGLContextObject* ctx, const Info& info) { takeHandle(ctx, info.argument(0), HandleKind::Sync, "deleteSync"); });
    def("clientWaitSync", 3, [](WebGLContextObject* ctx, const Info& info) {
        if (!objectOf(ctx, info.argument(0), HandleKind::Sync, "clientWaitSync")) return Value::number(0x911D);  // WAIT_FAILED
        ctx->gl->flush();
        return Value::number(0x911A);  // ALREADY_SIGNALED
    });
    def("waitSync", 3, [](WebGLContextObject* ctx, const Info& info) { objectOf(ctx, info.argument(0), HandleKind::Sync, "waitSync"); });
    def("getSyncParameter", 2, [](WebGLContextObject* ctx, const Info& info) {
        if (!objectOf(ctx, info.argument(0), HandleKind::Sync, "getSyncParameter")) return Value::null();
        switch (u32(info, 1)) {
            case 0x9112: return Value::number(0x9116);  // OBJECT_TYPE: SYNC_FENCE
            case 0x9113: return Value::number(0x9117);  // SYNC_CONDITION: SYNC_GPU_COMMANDS_COMPLETE
            case 0x9114: ctx->gl->flush(); return Value::number(0x9119);  // SYNC_STATUS: SIGNALED
            case 0x9115: return Value::number(0);
            default: ctx->setError(kInvalidEnum); return Value::null();
        }
    });
}

} // namespace

// ==================================================================
// The interface objects of a page
// ==================================================================

namespace {

// The state a new context has (WebGL 1 §5.14.3)
void setInitialState(WebGLContextObject* obj) {
    for (auto& value : obj->attribValues) {
        value[0] = value[1] = value[2] = 0;
        value[3] = 1;
    }
    const double w = obj->gl->drawingBufferWidth(), h = obj->gl->drawingBufferHeight();
    const double all = 4294967295.0;
    obj->state = {
        {0x0BA2, {0, 0, w, h}}, {0x0C10, {0, 0, w, h}},                              // VIEWPORT, SCISSOR_BOX
        {0x0C22, {0, 0, 0, 0}}, {0x0B73, {1}}, {0x0B91, {0}},                        // clear values
        {0x80C9, {1}}, {0x80C8, {0}}, {0x80CB, {1}}, {0x80CA, {0}},                  // blend functions
        {0x8009, {0x8006}}, {0x883D, {0x8006}}, {0x8005, {0, 0, 0, 0}},              // blend equations and colour
        {0x0B74, {0x0201}}, {0x0B72, {1}}, {0x0B70, {0, 1}}, {0x0C23, {1, 1, 1, 1}}, // depth, colour mask
        {0x0B92, {0x0207}}, {0x0B97, {0}}, {0x0B93, {all}}, {0x0B98, {all}},         // stencil, front
        {0x0B94, {0x1E00}}, {0x0B95, {0x1E00}}, {0x0B96, {0x1E00}},
        {0x8800, {0x0207}}, {0x8CA3, {0}}, {0x8CA4, {all}}, {0x8CA5, {all}},         // stencil, back
        {0x8801, {0x1E00}}, {0x8802, {0x1E00}}, {0x8803, {0x1E00}},
        {0x0B45, {0x0405}}, {0x0B46, {0x0901}}, {0x0B21, {1}},                       // culling, line width
        {0x8038, {0}}, {0x2A00, {0}}, {0x80AA, {1}}, {0x80AB, {0}},                  // polygon offset, sample coverage
        {0x8192, {0x1100}}, {0x8B8B, {0x1100}},                                      // hints
    };
}

// Everything a script made or set is gone, but the extension that restores the context
void forgetObjects(WebGLContextObject* ctx) {
    ctx->shaders.clear();
    ctx->programs.clear();
    ctx->bufferInfo.clear();
    ctx->textureInfo.clear();
    ctx->renderbufferInfo.clear();
    ctx->attachments.clear();
    ctx->vertexArrays.clear();
    ctx->vertexArrays[0];
    ctx->samplerParameters.clear();
    ctx->queryTargets.clear();
    ctx->wrappers.clear();
    std::erase_if(ctx->extensions, [](const auto& e) { return e.first != "WEBGL_lose_context"; });
    ctx->currentProgramDeleted = false;
    ctx->currentProgram = ctx->vertexArray = ctx->activeTexture = ctx->renderbuffer = 0;
    ctx->drawFramebuffer = ctx->readFramebuffer = 0;
    ctx->buffers.clear();
    ctx->textures.clear();
    ctx->samplers.clear();
    ctx->uniformBuffers.clear();
    ctx->activeQueries.clear();
    ctx->enabled = {GL::DITHER};
    ctx->unpack = ctx->pack = {};
    ctx->unpackFlipY = ctx->unpackPremultiply = false;
    ctx->unpackColorspace = 0x9244;
    ctx->drawBuffers = {0x0405};
}

}  // namespace

void CanvasRegistry::installWebGL(Object* window) {
    // Interfaces a script can't construct; there for feature tests, instanceof and patching
    auto interfaceObject = [this, window](const std::string& name) {
        auto* proto = new Object();
        root_->set("proto:" + name, Value::object(kept_.keep(proto)));
        auto* ctor = new Function(name, BuiltinFn([](const Info&) -> Value { throw JSError("TypeError", "Illegal constructor"); }), 0);
        defineHidden(ctor, "prototype", Value::object(proto));
        defineHidden(proto, "constructor", Value::object(ctor));
        PropertyDescriptor tag;
        tag.value = str(name);
        tag.attributes = PropertyAttribute::Configurable;
        proto->defineProperty(symbolPropertyKey(WellKnownSymbols::ToStringTag), tag);
        if (vm_) vm_->setGlobal(name, Value::object(ctor));
        if (window) window->set(name, Value::object(ctor));
        return std::make_pair(proto, ctor);
    };
    for (const char* name : {"WebGLShader", "WebGLProgram", "WebGLBuffer", "WebGLTexture", "WebGLFramebuffer", "WebGLRenderbuffer",
                             "WebGLVertexArrayObject", "WebGLSampler", "WebGLQuery", "WebGLSync", "WebGLUniformLocation",
                             "WebGLActiveInfo", "WebGLShaderPrecisionFormat"}) {
        interfaceObject(name);
    }

    auto page = std::make_shared<Page>();
    page->newArray = [this](TypedArrayType type, size_t length) { return newTypedArray(type, length); };
    page->prototype = [this](const char* name) -> Object* {
        Value proto = root_->get(std::string("proto:") + name);
        return proto.isObject() ? proto.asObject() : nullptr;
    };
    page->image = [this](const Value& v, ImagePixels& out) { return pixelsOf(v, out); };
    page->renew = [this](WebGLContextObject* ctx) {
        CanvasSurface* surface = nullptr;
        int width = 0, height = 0;
        if (!ctx->canvas || !isCanvas(ctx->canvas, surface, width, height) || !surface || !surface->webgl) return;
        const NX::WebGLContextAttributes attributes = surface->webgl->attributes();
        const uint32_t next = surface->webgl->newHandle();
        width = surface->webgl->drawingBufferWidth();
        height = surface->webgl->drawingBufferHeight();
        surface->webgl = std::make_unique<NX::WebGLRenderingContext>(width, height, attributes, ctx->version);
        ctx->gl = surface->webgl.get();
        while (ctx->gl->newHandle() + 1 < next) {}   // no handle is given twice
        ctx->firstHandle = next;
        forgetObjects(ctx);
        setInitialState(ctx);
    };
    page->announce = [this, weak = std::weak_ptr<Page>(page)](WebGLContextObject* ctx, bool restored) {
        const Value later = vm_ ? vm_->getGlobal("setTimeout") : Value::undefined();
        if (!later.isObject() || !later.asObject()->isFunction()) return;
        auto* call = retaining(createNativeFunction("", [this, page = weak, ctx, restored](Context*, const std::vector<Value>&) -> Value {
            if (restored) {
                if (auto alive = page.lock()) alive->renew(ctx);
                ctx->error = 0;
                ctx->lost = false;
            }
            const Value made = vm_->getGlobal("WebGLContextEvent");
            const Value canvas = ctx->canvas ? Value::object(ctx->canvas) : Value::undefined();
            const Value dispatch = vm_->getMember(canvas, "dispatchEvent");
            if (!made.isObject() || !made.asObject()->isFunction() || !dispatch.isObject() || !dispatch.asObject()->isFunction()) {
                return Value::undefined();
            }
            auto* options = new Object();
            const Value init = Value::object(options);
            options->set("cancelable", Value::boolean(true));
            const Value event = vm_->construct(static_cast<Function*>(made.asObject()),
                                               {str(restored ? "webglcontextrestored" : "webglcontextlost"), init});
            const Value kept = vm_->executeCallback(static_cast<Function*>(dispatch.asObject()), canvas, {event});
            // A page that wants the context back cancels the event
            if (!restored) ctx->restorable = kept.isBoolean() && !kept.toBoolean();
            return Value::undefined();
        }), Value::object(ctx));
        vm_->executeCallback(static_cast<Function*>(later.asObject()), Value::undefined(), {Value::object(call), Value::number(0)});
    };

    for (int version : {1, 2}) {
        const auto [proto, ctor] = interfaceObject(version == 1 ? "WebGLRenderingContext" : "WebGL2RenderingContext");
        webglPrototypes_[version - 1] = proto;
        auto constants = [proto = proto, ctor = ctor](const auto& table) {
            for (const WebGLConstant& c : table) {
                defineConstant(proto, c.name, Value::number(c.value));
                defineConstant(ctor, c.name, Value::number(c.value));
            }
        };
        constants(kWebGLConstants);
        if (version == 2) constants(kWebGL2Constants);

        auto getter = [proto = proto](const char* name, std::function<Value(WebGLContextObject*)> fn) {
            PropertyDescriptor desc;
            desc.getter = Value::object(new Function(std::string("get ") + name,
                                                     BuiltinFn([name, fn](const Info& info) { return fn(self(info, name)); }), 0));
            desc.attributes = PropertyAttribute::Configurable | PropertyAttribute::Enumerable;
            proto->defineProperty(name, desc);
        };
        getter("canvas", [](WebGLContextObject* ctx) { return Value::object(ctx->canvas); });
        getter("drawingBufferWidth", [](WebGLContextObject* ctx) { return Value::number(ctx->gl->drawingBufferWidth()); });
        getter("drawingBufferHeight", [](WebGLContextObject* ctx) { return Value::number(ctx->gl->drawingBufferHeight()); });
        // Colours are sRGB on this side: a page may set these, they read back what it set
        defineMethod(proto, "drawingBufferColorSpace", str("srgb"));
        defineMethod(proto, "unpackColorSpace", str("srgb"));

        const MethodTable def(proto);
        installState(def, page, version);
        installShaders(def, page);
        installAttributes(def, page, version);
        installBuffers(def, page, version);
        installTextures(def, page, version);
        installFramebuffers(def, page, version);
        def("drawArrays", 3, [](WebGLContextObject* ctx, const Info& info) {
            drawArrays(ctx, u32(info, 0), i32(info, 1), i32(info, 2), 1, false);
        });
        def("drawElements", 4, [](WebGLContextObject* ctx, const Info& info) {
            drawElements(ctx, u32(info, 0), i32(info, 1), u32(info, 2), offsetOf(info, 3), 1, false);
        });
        if (version == 2) installWebGL2(def, page);
    }
}

// ==================================================================
// A context for one canvas
// ==================================================================

Object* CanvasRegistry::createWebGLContext(CanvasSurface& surface, Object* canvasWrapper, int width, int height,
                                           const Value& attributes, int version) {
    if (version == 2 && !NX::WebGLRenderingContext::hostCaps().webgl2) return nullptr;
    NX::WebGLContextAttributes attrs;
    if (attributes.isObject()) {
        Object* a = attributes.asObject();
        auto read = [a](const char* name, bool& out) {
            Value v = a->get(name);
            if (!v.isUndefined()) out = v.toBoolean();
        };
        read("alpha", attrs.alpha);
        read("depth", attrs.depth);
        read("stencil", attrs.stencil);
        read("antialias", attrs.antialias);
        read("premultipliedAlpha", attrs.premultipliedAlpha);
        read("preserveDrawingBuffer", attrs.preserveDrawingBuffer);
    }
    surface.webgl = std::make_unique<NX::WebGLRenderingContext>(width, height, attrs, version);

    auto* obj = new WebGLContextObject();
    obj->gl = surface.webgl.get();
    obj->version = version;
    obj->setPrototype(webglPrototypes_[version - 1]);
    setInitialState(obj);
    obj->canvas = canvasWrapper;
    return obj;
}

} // namespace Zepra::WebCore
