// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#pragma once

/**
 * @file webgl_context.h
 * @brief WebGL 1.0 and 2.0 for <canvas>, drawn with desktop OpenGL into an FBO
 *
 * Page scripts never touch GL: the bindings record WebGLCommands, and
 * flush() replays them into the drawing buffer (an FBO with a colour
 * texture) when a GL context is current, normally while the browser
 * paints the canvas. flush() saves the browser's GL state, applies the
 * WebGL state left by the previous flush, replays, and restores the
 * browser's state. Shaders are translated from GLSL ES 1.00 to GLSL 1.20
 * and from GLSL ES 3.00 to GLSL 3.30 (translateShader). Every draw call is
 * checked against the sizes of the buffers it reads (canDraw), and new
 * textures and renderbuffers start out zeroed, so a page can never read
 * memory that is not its own. What the host's
 * GL can do (limits, extensions, whether WebGL 2 is possible) is read once
 * into HostCaps.
 */

#include <cstdint>
#include <map>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace NXRender {

// WebGL constants (subset matching GL ES 2.0)
namespace GL {
    constexpr uint32_t DEPTH_BUFFER_BIT = 0x00000100;
    constexpr uint32_t STENCIL_BUFFER_BIT = 0x00000400;
    constexpr uint32_t COLOR_BUFFER_BIT = 0x00004000;
    constexpr uint32_t VERTEX_SHADER = 0x8B31;
    constexpr uint32_t FRAGMENT_SHADER = 0x8B30;
    constexpr uint32_t ARRAY_BUFFER = 0x8892;
    constexpr uint32_t ELEMENT_ARRAY_BUFFER = 0x8893;
    constexpr uint32_t STATIC_DRAW = 0x88E4;
    constexpr uint32_t DYNAMIC_DRAW = 0x88E8;
    constexpr uint32_t STREAM_DRAW = 0x88E0;
    constexpr uint32_t FLOAT = 0x1406;
    constexpr uint32_t UNSIGNED_BYTE = 0x1401;
    constexpr uint32_t UNSIGNED_SHORT = 0x1403;
    constexpr uint32_t UNSIGNED_INT = 0x1405;
    constexpr uint32_t TRIANGLES = 0x0004;
    constexpr uint32_t TRIANGLE_STRIP = 0x0005;
    constexpr uint32_t TRIANGLE_FAN = 0x0006;
    constexpr uint32_t LINES = 0x0001;
    constexpr uint32_t LINE_STRIP = 0x0003;
    constexpr uint32_t LINE_LOOP = 0x0002;
    constexpr uint32_t POINTS = 0x0000;
    constexpr uint32_t TEXTURE_2D = 0x0DE1;
    constexpr uint32_t TEXTURE_CUBE_MAP = 0x8513;
    constexpr uint32_t TEXTURE0 = 0x84C0;
    constexpr uint32_t RGBA = 0x1908;
    constexpr uint32_t RGB = 0x1907;
    constexpr uint32_t LUMINANCE = 0x1909;
    constexpr uint32_t ALPHA = 0x1906;
    constexpr uint32_t NEAREST = 0x2600;
    constexpr uint32_t LINEAR = 0x2601;
    constexpr uint32_t FRAMEBUFFER = 0x8D40;
    constexpr uint32_t RENDERBUFFER = 0x8D41;
    constexpr uint32_t DEPTH_TEST = 0x0B71;
    constexpr uint32_t BLEND = 0x0BE2;
    constexpr uint32_t STENCIL_TEST = 0x0B90;
    constexpr uint32_t SCISSOR_TEST = 0x0C11;
    constexpr uint32_t CULL_FACE = 0x0B44;
    constexpr uint32_t DITHER = 0x0BD0;
    constexpr uint32_t POLYGON_OFFSET_FILL = 0x8037;
    constexpr uint32_t SAMPLE_ALPHA_TO_COVERAGE = 0x809E;
    constexpr uint32_t SAMPLE_COVERAGE = 0x80A0;
    constexpr uint32_t UNPACK_ALIGNMENT = 0x0CF5;
    constexpr uint32_t PACK_ALIGNMENT = 0x0D05;
    constexpr uint32_t UNPACK_FLIP_Y_WEBGL = 0x9240;
    constexpr uint32_t UNPACK_PREMULTIPLY_ALPHA_WEBGL = 0x9241;
}

/// getContext("webgl", attributes)
struct WebGLContextAttributes {
    bool alpha = true;
    bool depth = true;
    bool stencil = false;
    bool antialias = true;  // 4x MSAA when the driver has multisampled renderbuffers
    bool premultipliedAlpha = true;
    bool preserveDrawingBuffer = false;
};

/// What the GL the browser runs on can do. Read from the driver the first time a
/// GL context is current; without one (unit tests) `fromDriver` is false and the
/// values are those of a plain desktop GL 3.3.
struct HostCaps {
    bool fromDriver = false;
    int glVersion = 330;             // major * 100 + minor * 10
    std::string vendor = "Zepra", renderer = "NXRender WebGL";
    bool webgl2 = true;              // GL 3.3 with everything WebGL 2 needs
    bool vertexArrays = true;        // OES_vertex_array_object
    bool instancing = true;          // ANGLE_instanced_arrays
    bool drawBuffers = true;         // WEBGL_draw_buffers
    bool floatTextures = true;       // OES_texture_float, OES_texture_half_float
    bool colorBufferFloat = true;    // rendering to float textures
    bool depthTexture = true;        // WEBGL_depth_texture
    bool shaderTextureLod = true;    // EXT_shader_texture_lod
    bool anisotropy = false;         // EXT_texture_filter_anisotropic
    bool srgb = true;                // EXT_sRGB
    bool blitFramebuffer = true;
    bool s3tc = false;               // WEBGL_compressed_texture_s3tc
    bool samplers = true;            // WebGL 2 sampler objects
    float maxAnisotropy = 1;
    int maxTextureSize = 4096, maxCubeMapSize = 4096, maxRenderbufferSize = 4096;
    int max3DTextureSize = 256, maxArrayLayers = 256;
    int maxViewportDims[2] = {4096, 4096};
    int maxVertexAttribs = 16;
    int maxTextureUnits = 16, maxVertexTextureUnits = 16, maxCombinedTextureUnits = 16;
    int maxVertexUniformVectors = 256, maxFragmentUniformVectors = 224, maxVaryingVectors = 15;
    int maxDrawBuffers = 4, maxColorAttachments = 4, maxSamples = 4;
    int maxUniformBufferBindings = 24, uniformBufferOffsetAlignment = 256;
    int maxUniformBlockSize = 16384, maxVertexUniformBlocks = 12, maxFragmentUniformBlocks = 12;
    int maxElementIndex = 0x7FFFFFFF;
    float pointSizeRange[2] = {1, 64}, lineWidthRange[2] = {1, 1};
};

/// One recorded WebGL call. Object arguments are handles from newHandle().
enum class WebGLOp : uint8_t {
    CreateShader,        // u0 handle, u1 type
    ShaderSource,        // u0 shader, text
    CompileShader,       // u0 shader
    DeleteShader,        // u0 shader
    CreateProgram,       // u0 handle
    AttachShader,        // u0 program, u1 shader
    DetachShader,        // u0 program, u1 shader
    BindAttribLocation,  // u0 program, u1 index, text name
    LinkProgram,         // u0 program
    UseProgram,          // u0 program (0 = none)
    DeleteProgram,       // u0 program
    CreateBuffer,        // u0 handle
    BindBuffer,          // u0 target, u1 buffer
    BufferData,          // u0 target, u1 usage, u2 size; data (empty = zeroed)
    BufferSubData,       // u0 target, u1 offset; data
    DeleteBuffer,        // u0 buffer
    CreateTexture,       // u0 handle
    BindTexture,         // u0 target, u1 texture
    ActiveTexture,       // u0 unit enum (TEXTURE0 + i)
    // Pixel data is always tightly packed: the bindings apply the page's unpack parameters
    TexImage2D,          // u0 target, u1 level, u2 internalformat, u3 width, u4 height, u5 format, u6 type; data (empty = zeroed)
    TexSubImage2D,       // u0 target, u1 level, u2 x, u3 y, u4 width, u5 height, u6 format, u7 type; data
    TexParameteri,       // u0 target, u1 pname, u2 param
    GenerateMipmap,      // u0 target
    DeleteTexture,       // u0 texture
    EnableVertexAttribArray,   // u0 index
    DisableVertexAttribArray,  // u0 index
    VertexAttribPointer, // u0 index, u1 size, u2 type, u3 normalized, u4 stride, u5 offset
    VertexAttrib4f,      // u0 index, f0..f3
    Uniform,             // u0 program, u1 kind (UniformKind), u2 count, u3 transpose; text name; data
    Viewport,            // u0..u3 (signed as int32)
    Scissor,             // u0..u3
    ClearColor,          // f0..f3
    ClearDepth,          // f0
    ClearStencil,        // u0
    Clear,               // u0 mask
    Enable,              // u0 cap
    Disable,             // u0 cap
    BlendFuncSeparate,   // u0 srcRGB, u1 dstRGB, u2 srcAlpha, u3 dstAlpha
    BlendEquationSeparate, // u0 rgb, u1 alpha
    BlendColor,          // f0..f3
    DepthFunc,           // u0
    DepthMask,           // u0
    DepthRange,          // f0, f1
    ColorMask,           // u0..u3
    StencilFuncSeparate, // u0 face, u1 func, u2 ref, u3 mask
    StencilOpSeparate,   // u0 face, u1 fail, u2 zfail, u3 zpass
    StencilMaskSeparate, // u0 face, u1 mask
    CullFace,            // u0
    FrontFace,           // u0
    LineWidth,           // f0
    PolygonOffset,       // f0, f1
    DrawArrays,          // u0 mode, u1 first, u2 count
    DrawElements,        // u0 mode, u1 count, u2 type, u3 offset
    // ---- framebuffers, extensions and WebGL 2 ----
    TexParameterf,       // u0 target, u1 pname, f0
    CreateFramebuffer,   // u0 handle
    BindFramebuffer,     // u0 target, u1 framebuffer (0 = the drawing buffer)
    DeleteFramebuffer,   // u0 framebuffer
    FramebufferTexture2D,    // u0 target, u1 attachment, u2 textarget, u3 texture, u4 level
    FramebufferRenderbuffer, // u0 target, u1 attachment, u2 renderbuffer
    FramebufferTextureLayer, // u0 target, u1 attachment, u2 texture, u3 level, u4 layer
    CreateRenderbuffer,  // u0 handle
    BindRenderbuffer,    // u0 renderbuffer
    DeleteRenderbuffer,  // u0 renderbuffer
    RenderbufferStorage, // u0 samples, u1 internalformat, u2 width, u3 height
    CopyTexImage2D,      // u0 target, u1 level, u2 internalformat, u3 x, u4 y, u5 width, u6 height
    CopyTexSubImage2D,   // u0 target, u1 level, u2 xoffset, u3 yoffset, u4 x, u5 y, u6 width, u7 height
    CompressedTexImage2D, // u0 target, u1 level, u2 internalformat, u3 width, u4 height; data
    CompressedTexSubImage2D, // u0 target, u1 level, u2 x, u3 y, u4 width, u5 height, u6 format; data
    SampleCoverage,      // f0 value, u0 invert
    CreateVertexArray,   // u0 handle
    BindVertexArray,     // u0 vertex array (0 = the default one)
    DeleteVertexArray,   // u0 vertex array
    VertexAttribDivisor, // u0 index, u1 divisor
    VertexAttribIPointer, // u0 index, u1 size, u2 type, u3 stride, u4 offset
    VertexAttribI4,      // u0 index, u1 unsigned?, u2..u5 values
    DrawArraysInstanced, // u0 mode, u1 first, u2 count, u3 instances
    DrawElementsInstanced, // u0 mode, u1 count, u2 type, u3 offset, u4 instances
    DrawBuffers,         // data: uint32 enums
    ReadBuffer,          // u0 source
    BlitFramebuffer,     // u0..u7 srcX0..dstY1, u8 mask, u9 filter
    TexStorage2D,        // u0 target, u1 levels, u2 internalformat, u3 width, u4 height
    TexStorage3D,        // u0 target, u1 levels, u2 internalformat, u3 width, u4 height, u5 depth
    TexImage3D,          // u0 target, u1 level, u2 internalformat, u3 width, u4 height, u5 depth, u6 format, u7 type; data
    TexSubImage3D,       // u0 target, u1 level, u2 x, u3 y, u4 z, u5 width, u6 height, u7 depth, u8 format, u9 type; data
    BindBufferRange,     // u0 target, u1 index, u2 buffer, u3 offset, u4 size (0 = the whole buffer)
    UniformBlockBinding, // u0 program, u1 binding; text block name
    ClearBuffer,         // u0 kind (0 fv, 1 iv, 2 uiv, 3 fi), u1 buffer, u2 drawbuffer, u3 stencil; f0..f3 or data (ints)
    CopyBufferSubData,   // u0 read target, u1 write target, u2 read offset, u3 write offset, u4 size
    CreateSampler,       // u0 handle
    BindSampler,         // u0 unit index, u1 sampler
    SamplerParameteri,   // u0 sampler, u1 pname, u2 param
    SamplerParameterf,   // u0 sampler, u1 pname, f0
    DeleteSampler,       // u0 sampler
    CreateQuery,         // u0 handle
    BeginQuery,          // u0 target, u1 query
    EndQuery,            // u0 target
    DeleteQuery,         // u0 query
};

/// The value layout of a WebGLOp::Uniform
enum class UniformKind : uint8_t {
    F1, F2, F3, F4, I1, I2, I3, I4, Mat2, Mat3, Mat4,
    UI1, UI2, UI3, UI4, Mat2x3, Mat2x4, Mat3x2, Mat3x4, Mat4x2, Mat4x3,
};

struct WebGLCommand {
    WebGLOp op;
    uint32_t u[10] = {};
    float f[4] = {};
    std::string text;
    std::vector<uint8_t> data;
};

class WebGLRenderingContext {
public:
    /// `version` is 1 (GLSL ES 1.00 only) or 2
    WebGLRenderingContext(int width, int height, WebGLContextAttributes attributes = {}, int version = 1);
    /// Deletes the GL objects when a GL context is current (else they are left to the context)
    ~WebGLRenderingContext();
    WebGLRenderingContext(const WebGLRenderingContext&) = delete;
    WebGLRenderingContext& operator=(const WebGLRenderingContext&) = delete;

    int drawingBufferWidth() const { return width_; }
    int drawingBufferHeight() const { return height_; }
    const WebGLContextAttributes& attributes() const { return attributes_; }
    int version() const { return version_; }
    /// The host GL's abilities (see HostCaps)
    static const HostCaps& hostCaps();
    /// The canvas size changed: the drawing buffer is reallocated and cleared
    void resize(int width, int height);

    // ---- Recording (no GL needed) ----
    uint32_t newHandle() { return nextHandle_++; }
    void record(WebGLCommand command);
    size_t pendingCommands() const { return pending_.size(); }
    const std::vector<WebGLCommand>& pending() const { return pending_; }
    size_t pendingBytes() const { return pendingBytes_; }

    // ---- Execution (a GL context must be current) ----
    /// True when this thread has a current GL context
    static bool glAvailable();
    /// Replays the pending commands into the drawing buffer (and resolves it into
    /// texture() when antialiased). False without GL.
    bool flush();
    /// flush(), then reads RGBA bytes of a rectangle of the drawing buffer (bottom row first, as GL)
    bool readPixels(int x, int y, int width, int height, uint8_t* rgba);
    /// flush(), then glReadPixels from the framebuffer the page bound for reading, tightly
    /// packed: `out` holds width * height * bytesPerPixel(format, type) bytes. Pixels outside
    /// the framebuffer keep their value in `out`. False without GL or on a GL error.
    bool readPixels(int x, int y, int width, int height, uint32_t format, uint32_t type, void* out);
    /// flush(), then glCheckFramebufferStatus of the bound framebuffer; FRAMEBUFFER_COMPLETE
    /// for the drawing buffer and without GL
    uint32_t checkFramebufferStatus(uint32_t target);
    /// flush(), then the bytes of the buffer bound to `target`. False without GL.
    bool getBufferSubData(uint32_t target, size_t offset, size_t size, void* out);
    /// The driver's location of a uniform of a linked program: -1 when it has none,
    /// -2 when unknown (no GL)
    int queryUniformLocation(uint32_t program, const std::string& name);
    /// The value of a uniform as floats or ints (`count` components). False without GL.
    bool getUniform(uint32_t program, const std::string& name, bool asInt, int count, void* out);
    /// flush(), then the first GL error since the last call (0 = none)
    uint32_t takeError();
    /// flush(), then whether a query's result is there, and the result. False without GL.
    bool queryResult(uint32_t query, bool& available, uint32_t& value);
    /// The drawing buffer's colour texture (bottom row first), 0 before the first flush
    uint32_t texture() const { return colorTexture_; }
    /// The browser composited the drawing buffer: without preserveDrawingBuffer the
    /// next frame starts from a cleared buffer
    void markPresented() { presented_ = true; }

    /// What the driver said about a shader or program; unknown until it was replayed
    struct CompileResult {
        bool known = false;
        bool ok = true;
        std::string log;
    };
    CompileResult shaderResult(uint32_t shader) const;
    CompileResult programResult(uint32_t program) const;

    /// What the driver reports about a linked program (glGetActiveUniform and friends)
    struct ActiveInfo {
        std::string name;
        uint32_t type = 0;
        int size = 1;
        int location = -1;       // attributes only
        int blockIndex = -1;     // uniforms: the uniform block it is a member of
        int offset = -1, arrayStride = -1, matrixStride = -1;
        bool rowMajor = false;
    };
    struct UniformBlockInfo {
        std::string name;
        int dataSize = 0;
        std::vector<uint32_t> uniformIndices;
        bool inVertexShader = false, inFragmentShader = false;
    };
    struct ProgramReflection {
        bool known = false;
        std::vector<ActiveInfo> attributes, uniforms;
        std::vector<UniformBlockInfo> blocks;
    };
    const ProgramReflection& programReflection(uint32_t program) const;

    // ---- GLSL ----
    /// GLSL ES source as desktop GLSL. ES 1.00 becomes GLSL 1.20 (#version 120,
    /// precision statements removed, lowp/mediump/highp defined away, the
    /// EXT_shader_texture_lod and EXT_frag_depth names mapped to the desktop ones);
    /// ES 3.00 ("#version 300 es") becomes GLSL 3.30. GL_ES and
    /// GL_FRAGMENT_PRECISION_HIGH read as defined in both.
    static std::string translateShader(const std::string& source);
    /// The highest vertex an index list names, -1 when it names none. `restart`: the
    /// type's largest value restarts the primitive instead of naming a vertex.
    static int64_t maxIndex(const uint8_t* indices, uint32_t type, size_t count, bool restart);
    /// Whether the source starts with "#version 300 es"
    static bool isES3Shader(const std::string& source);
    /// Names declared with `qualifier` ("attribute", "uniform", "in") at global scope, in order
    static std::vector<std::string> declaredNames(const std::string& source, const std::string& qualifier);
    /// A global declaration `qualifier [precision] type name[n]`: the GL type enum (0 when
    /// the type is not a built-in one) and the array size (1 when not an array)
    struct Declaration {
        std::string name;
        uint32_t type = 0;
        int size = 1;
        bool array = false;
    };
    static std::vector<Declaration> declarations(const std::string& source, const std::string& qualifier);
    /// Names of the uniform blocks (`uniform Name { ... }`) a source declares
    static std::vector<std::string> declaredBlocks(const std::string& source);

    // ---- Formats (pure) ----
    /// The texImage2D arguments desktop GL needs for what WebGL was given: unsized
    /// formats with float or half-float data become sized float formats, depth and sRGB
    /// formats their sized desktop ones, HALF_FLOAT_OES becomes HALF_FLOAT
    static void desktopTexFormat(uint32_t& internalformat, uint32_t& format, uint32_t& type);
    /// A renderbufferStorage format desktop GL has (DEPTH_STENCIL -> DEPTH24_STENCIL8, RGB565 -> RGB8)
    static uint32_t desktopRenderbufferFormat(uint32_t internalformat);
    /// Bytes of one pixel of a format/type pair; 0 when the pair is not one WebGL has
    static size_t bytesPerPixel(uint32_t format, uint32_t type);

private:
    struct AttribState {
        bool enabled = false;
        int size = 4;
        uint32_t type = GL::FLOAT;
        bool normalized = false;
        int stride = 0;
        uint32_t offset = 0;
        uint32_t buffer = 0;  // handle
        uint32_t divisor = 0;
        bool integer = false;  // vertexAttribIPointer
    };
    // What a vertex array object holds (the default one is replayed into GL's VAO 0)
    struct VertexArrayState {
        AttribState attribs[16];
        uint32_t elementBuffer = 0;
    };
    struct IndexedBuffer {
        uint32_t buffer = 0, offset = 0, size = 0;
    };
    // WebGL state, applied at the start of every flush
    struct State {
        uint32_t program = 0, arrayBuffer = 0;
        uint32_t activeTexture = 0;  // unit index
        std::map<uint32_t, uint32_t> textures2D, texturesCube, textures3D, textures2DArray;  // unit -> handle
        VertexArrayState defaultVertexArray;
        std::map<uint32_t, VertexArrayState> vertexArrays;  // handle -> state
        uint32_t vertexArray = 0;  // handle, 0 = the default one
        float attribValues[16][4];
        uint32_t drawFramebuffer = 0, readFramebuffer = 0, renderbuffer = 0;  // handles, 0 = drawing buffer
        std::map<uint32_t, uint32_t> otherBuffers;        // UNIFORM_BUFFER, COPY_READ_BUFFER, ... -> handle
        std::map<uint32_t, IndexedBuffer> uniformBuffers;  // binding point -> buffer range
        std::vector<uint32_t> defaultDrawBuffers{0x0405};  // BACK
        uint32_t defaultReadBuffer = 0x0405;
        std::map<uint32_t, uint32_t> samplers;  // unit -> handle
        float sampleCoverage = 1;
        bool sampleCoverageInvert = false;
        VertexArrayState& vao() {
            if (vertexArray) {
                auto it = vertexArrays.find(vertexArray);
                if (it != vertexArrays.end()) return it->second;
            }
            return defaultVertexArray;
        }
        std::map<uint32_t, uint32_t>* textureBindings(uint32_t target) {
            switch (target) {
                case 0x0DE1: return &textures2D;
                case 0x8513: return &texturesCube;
                case 0x806F: return &textures3D;
                case 0x8C1A: return &textures2DArray;
                default: return nullptr;
            }
        }
        int viewport[4] = {0, 0, 0, 0};
        int scissor[4] = {0, 0, 0, 0};
        float clearColor[4] = {0, 0, 0, 0};
        float clearDepth = 1;
        int clearStencil = 0;
        std::map<uint32_t, bool> caps;
        uint32_t blend[4] = {1, 0, 1, 0};  // ONE, ZERO
        uint32_t blendEquation[2] = {0x8006, 0x8006};  // FUNC_ADD
        float blendColor[4] = {0, 0, 0, 0};
        uint32_t depthFunc = 0x0201;  // LESS
        bool depthMask = true;
        float depthRange[2] = {0, 1};
        bool colorMask[4] = {true, true, true, true};
        uint32_t stencilFunc[2][3] = {{0x0207, 0, 0xFFFFFFFF}, {0x0207, 0, 0xFFFFFFFF}};  // ALWAYS
        uint32_t stencilOp[2][3] = {{0x1E00, 0x1E00, 0x1E00}, {0x1E00, 0x1E00, 0x1E00}};  // KEEP
        uint32_t stencilMask[2] = {0xFFFFFFFF, 0xFFFFFFFF};
        uint32_t cullFace = 0x0405;   // BACK
        uint32_t frontFace = 0x0901;  // CCW
        float lineWidth = 1;
        float polygonOffset[2] = {0, 0};
    };

    void ensureDrawingBuffer();
    void releaseDrawingBuffer();
    void applyState();
    void execute(const WebGLCommand& command);
    void clearDrawingBuffer();
    void restoreClearState();
    void clearRenderbuffer(uint32_t name, uint32_t internalformat);
    void noteError(uint32_t error) { if (!error_) error_ = error; }
    void copyTexImage(const WebGLCommand& command);
    uint32_t boundBuffer(uint32_t target);
    int64_t maxBoundIndex(uint32_t buffer, uint32_t type, uint32_t offset, uint32_t count);
    void beforeDraw();
    void bindFramebuffers();
    void resolveDrawingBuffer();
    void bindReadSource();
    uint32_t framebufferName(uint32_t handle, bool forRead) const;
    void applyVertexArray(const VertexArrayState& vao);
    /// False for a program a page may not draw with (see the definition)
    bool reflectProgram(uint32_t program, uint32_t id);
    void forgetProgram(uint32_t program);
    bool canDraw(int64_t vertices, int64_t instances);
    void texStorage(uint32_t target, int levels, uint32_t internalformat, int width, int height, int depth);
    uint32_t glName(const std::unordered_map<uint32_t, uint32_t>& names, uint32_t handle) const;
    int uniformLocation(uint32_t program, const std::string& name);

    int width_, height_;
    WebGLContextAttributes attributes_;
    int version_ = 1;
    bool implicitClearPending_ = false;
    uint32_t nextHandle_ = 1;
    std::vector<WebGLCommand> pending_;
    size_t pendingBytes_ = 0;
    State state_;
    bool presented_ = false;
    bool needsClear_ = true;

    // GL objects
    uint32_t fbo_ = 0, colorTexture_ = 0, depthStencil_ = 0;
    uint32_t msFbo_ = 0, msColor_ = 0;  // multisampled drawing buffer (antialias)
    int bufferWidth_ = 0, bufferHeight_ = 0;
    std::unordered_map<uint32_t, uint32_t> shaders_, programs_, buffers_, textures_;
    std::unordered_map<uint32_t, uint32_t> framebuffers_, renderbuffers_, vertexArrays_, samplers_, queries_;
    uint32_t scratchFbo_ = 0;  // clears new renderbuffers
    uint32_t error_ = 0;
    // A copy of what an element array buffer holds, and the highest index of the
    // ranges drawn from it, so that a draw call is checked without the GPU
    struct IndexData {
        std::vector<uint8_t> bytes;
        std::map<std::tuple<uint32_t, uint32_t, uint32_t>, int64_t> highest;  // type, offset, count
    };
    std::unordered_map<uint32_t, IndexData> indexData_;
    std::unordered_map<uint32_t, std::vector<uint32_t>> blockBindings_;  // program -> binding point of each block
    std::unordered_map<uint32_t, ProgramReflection> reflections_;
    std::unordered_map<uint32_t, size_t> bufferSizes_;      // handle -> bytes of its data store
    std::unordered_map<uint32_t, uint32_t> attribMasks_;    // program -> the attribute slots it reads
    std::unordered_map<uint32_t, uint32_t> shaderTypes_;
    std::unordered_map<uint32_t, CompileResult> shaderResults_, programResults_;
    std::map<std::pair<uint32_t, std::string>, int> uniformLocations_;
};

} // namespace NXRender
