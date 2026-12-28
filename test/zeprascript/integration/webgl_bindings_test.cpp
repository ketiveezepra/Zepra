// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file webgl_bindings_test.cpp
 * @brief getContext("webgl"): the script-facing API and the commands it
 *        records for NXRender (no GL context here, so nothing is replayed)
 */

#include <gtest/gtest.h>
#include "scripting/script_context.hpp"
#include "scripting/canvas_bindings.hpp"
#include "html/html_parser.hpp"
#include "nxgfx/webgl/webgl_context.h"

#include <cstring>

// Viewport size the layout engine reads (zepra_browser.cpp defines these)
int g_width = 1280;
int g_height = 800;

using namespace Zepra::WebCore;
using NXRender::WebGLOp;

namespace {

const char* kTriangle = R"JS(
var canvas = document.getElementById('c');
var gl = canvas.getContext('webgl');
var vs = gl.createShader(gl.VERTEX_SHADER);
gl.shaderSource(vs, 'attribute vec2 a_position;\n attribute vec3 a_color; // per vertex\n varying vec3 v_color;\n' +
                    'void main() { v_color = a_color; gl_Position = vec4(a_position, 0.0, 1.0); }');
gl.compileShader(vs);
var fs = gl.createShader(gl.FRAGMENT_SHADER);
gl.shaderSource(fs, 'precision mediump float;\n varying vec3 v_color;\n uniform float u_alpha;\n' +
                    'void main() { gl_FragColor = vec4(v_color, u_alpha); }');
gl.compileShader(fs);
var program = gl.createProgram();
gl.attachShader(program, vs);
gl.attachShader(program, fs);
gl.linkProgram(program);
var buffer = gl.createBuffer();
gl.bindBuffer(gl.ARRAY_BUFFER, buffer);
var vertices = new Float32Array([0, 0.5, 1, 0, 0,  -0.5, -0.5, 0, 1, 0,  0.5, -0.5, 0, 0, 1]);
gl.bufferData(gl.ARRAY_BUFFER, vertices, gl.STATIC_DRAW);
gl.viewport(0, 0, gl.drawingBufferWidth, gl.drawingBufferHeight);
gl.clearColor(0.1, 0.1, 0.1, 1);
gl.clear(gl.COLOR_BUFFER_BIT);
gl.useProgram(program);
var aPos = gl.getAttribLocation(program, 'a_position');
var aColor = gl.getAttribLocation(program, 'a_color');
gl.enableVertexAttribArray(aPos);
gl.vertexAttribPointer(aPos, 2, gl.FLOAT, false, 20, 0);
gl.enableVertexAttribArray(aColor);
gl.vertexAttribPointer(aColor, 3, gl.FLOAT, false, 20, 8);
gl.uniform1f(gl.getUniformLocation(program, 'u_alpha'), 1);
gl.drawArrays(gl.TRIANGLES, 0, 3);
)JS";

} // namespace

class WebGLBindingsTest : public ::testing::Test {
protected:
    void SetUp() override {
        HTMLParser parser;
        doc_ = parser.parse("<html><body><canvas id=\"c\" width=\"64\" height=\"32\"></canvas>"
                            "<canvas id=\"d\"></canvas></body></html>");
        ASSERT_TRUE(doc_);
        ctx_ = std::make_unique<ScriptContext>();
        ctx_->initialize(doc_.get());
    }

    std::string eval(const std::string& code) {
        auto r = ctx_->evaluate(code, "<test>");
        EXPECT_TRUE(r.success) << code << "\n -> " << r.error;
        return r.value;
    }

    NXRender::WebGLRenderingContext* native(const char* id) {
        CanvasSurface* s = ctx_->canvases()->find(doc_->getElementById(id));
        return s ? s->webgl.get() : nullptr;
    }

    std::vector<const NXRender::WebGLCommand*> commands(WebGLOp op) {
        std::vector<const NXRender::WebGLCommand*> out;
        for (const auto& c : native("c")->pending()) {
            if (c.op == op) out.push_back(&c);
        }
        return out;
    }

    std::unique_ptr<DOMDocument> doc_;
    std::unique_ptr<ScriptContext> ctx_;
};

TEST_F(WebGLBindingsTest, GetContextCreatesOneWebGLContext) {
    EXPECT_EQ(eval("var c = document.getElementById('c'); var gl = c.getContext('webgl');"
                   "gl === c.getContext('experimental-webgl') && gl instanceof WebGLRenderingContext"), "true");
    EXPECT_EQ(eval("document.getElementById('c').getContext('2d')"), "null");
    EXPECT_EQ(eval("gl.canvas.width === 64 && gl.drawingBufferWidth === 64 && gl.drawingBufferHeight === 32"), "true");
    EXPECT_EQ(eval("gl.TRIANGLES === 4 && WebGLRenderingContext.COLOR_BUFFER_BIT === 16384 && gl.FLOAT === 5126"), "true");
    EXPECT_EQ(eval("Object.prototype.toString.call(gl)"), "[object WebGLRenderingContext]");
    EXPECT_EQ(eval("document.getElementById('d').getContext('2d') !== null && document.getElementById('d').getContext('webgl')"), "null");
    EXPECT_EQ(eval("document.getElementById('c').getContext('webgl2')"), "null");
    ASSERT_NE(native("c"), nullptr);
    EXPECT_EQ(native("c")->drawingBufferWidth(), 64);
    EXPECT_EQ(native("d"), nullptr);
}

TEST_F(WebGLBindingsTest, TrianglePageRecordsItsDrawing) {
    eval(kTriangle);
    EXPECT_EQ(eval("gl.getShaderParameter(vs, gl.COMPILE_STATUS) && gl.getProgramParameter(program, gl.LINK_STATUS)"), "true");
    // Attributes get locations in declaration order, and they are bound before the link
    EXPECT_EQ(eval("aPos + ',' + aColor + ',' + gl.getAttribLocation(program, 'nope')"), "0,1,-1");
    auto binds = commands(WebGLOp::BindAttribLocation);
    ASSERT_EQ(binds.size(), 2u);
    EXPECT_EQ(binds[0]->text + "=" + std::to_string(binds[0]->u[1]), "a_color=1");
    EXPECT_EQ(binds[1]->text + "=" + std::to_string(binds[1]->u[1]), "a_position=0");
    EXPECT_EQ(eval("gl.getUniformLocation(program, 'u_alpha') !== null && gl.getUniformLocation(program, 'u_missing')"), "null");
    EXPECT_EQ(eval("gl.getError()"), "0");

    auto data = commands(WebGLOp::BufferData);
    ASSERT_EQ(data.size(), 1u);
    ASSERT_EQ(data[0]->data.size(), 15u * 4);
    float first[2];
    std::memcpy(first, data[0]->data.data(), sizeof first);
    EXPECT_EQ(first[0], 0.0f);
    EXPECT_EQ(first[1], 0.5f);

    auto pointers = commands(WebGLOp::VertexAttribPointer);
    ASSERT_EQ(pointers.size(), 2u);
    EXPECT_EQ(pointers[1]->u[1], 3u);   // size
    EXPECT_EQ(pointers[1]->u[5], 8u);   // offset
    auto uniforms = commands(WebGLOp::Uniform);
    ASSERT_EQ(uniforms.size(), 1u);
    EXPECT_EQ(uniforms[0]->text, "u_alpha");
    auto draws = commands(WebGLOp::DrawArrays);
    ASSERT_EQ(draws.size(), 1u);
    EXPECT_EQ(draws[0]->u[2], 3u);
    auto clears = commands(WebGLOp::ClearColor);
    ASSERT_EQ(clears.size(), 1u);
    EXPECT_FLOAT_EQ(clears[0]->f[0], 0.1f);
}

TEST_F(WebGLBindingsTest, ErrorsAreReportedThroughGetError) {
    eval("var gl = document.getElementById('c').getContext('webgl');");
    EXPECT_EQ(eval("gl.drawArrays(gl.TRIANGLES, 0, 3); gl.getError() === gl.INVALID_OPERATION && gl.getError() === gl.NO_ERROR"), "true");
    EXPECT_EQ(eval("gl.enable(12345); gl.getError() === gl.INVALID_ENUM"), "true");
    EXPECT_EQ(eval("gl.bufferData(gl.ARRAY_BUFFER, 4, gl.STATIC_DRAW); gl.getError() === gl.INVALID_OPERATION"), "true");
    EXPECT_EQ(eval("var t = false; try { gl.bindBuffer(gl.ARRAY_BUFFER, gl.createBuffer()); gl.bufferData(gl.ARRAY_BUFFER, [1, 2], gl.STATIC_DRAW); } catch (e) { t = e instanceof TypeError; } t"), "true");
    EXPECT_EQ(eval("var t2 = false; try { gl.attachShader({}, null); } catch (e) { t2 = e instanceof TypeError; } t2"), "true");
    EXPECT_TRUE(commands(WebGLOp::DrawArrays).empty());
}

TEST_F(WebGLBindingsTest, ParametersAndReadPixels) {
    eval("var gl = document.getElementById('c').getContext('webgl'); gl.clearColor(1, 0.5, 2, 0); gl.enable(gl.BLEND);");
    EXPECT_EQ(eval("var v = gl.getParameter(gl.VIEWPORT); v instanceof Int32Array && v.join()"), "0,0,64,32");
    EXPECT_EQ(eval("Array.from(gl.getParameter(gl.COLOR_CLEAR_VALUE)).join()"), "1,0.5,1,0");
    EXPECT_EQ(eval("gl.isEnabled(gl.BLEND) && !gl.isEnabled(gl.DEPTH_TEST) && gl.getParameter(gl.MAX_VERTEX_ATTRIBS) === 16"), "true");
    EXPECT_EQ(eval("typeof gl.getParameter(gl.VERSION) === 'string' && gl.getContextAttributes().depth"), "true");
    // Without a GL context the pixels read back as transparent black
    EXPECT_EQ(eval("var px = new Uint8Array(4 * 4); px[0] = 9; gl.readPixels(0, 0, 2, 2, gl.RGBA, gl.UNSIGNED_BYTE, px); px[0]"), "0");
}

TEST_F(WebGLBindingsTest, ResizingTheCanvasResizesTheDrawingBuffer) {
    eval("var c = document.getElementById('c'); var gl = c.getContext('webgl'); c.width = 100;");
    EXPECT_EQ(eval("gl.drawingBufferWidth"), "100");
    EXPECT_EQ(native("c")->drawingBufferWidth(), 100);
}

TEST_F(WebGLBindingsTest, WebGL2ContextHasItsOwnInterface) {
    eval("var gl = document.getElementById('c').getContext('webgl2');");
    EXPECT_EQ(eval("gl instanceof WebGL2RenderingContext && !(gl instanceof WebGLRenderingContext)"), "true");
    EXPECT_EQ(eval("gl.TEXTURE_3D === 0x806F && WebGLRenderingContext.TEXTURE_3D === undefined"), "true");
    EXPECT_EQ(eval("document.getElementById('c').getContext('webgl') === null && gl === document.getElementById('c').getContext('webgl2')"), "true");
    EXPECT_EQ(eval("['bindVertexArray', 'drawArraysInstanced', 'texStorage2D', 'blitFramebuffer', 'uniformBlockBinding',"
                   " 'uniform4uiv', 'uniformMatrix4x3fv', 'fenceSync', 'createSampler', 'beginQuery', 'getBufferSubData']"
                   ".every(function (n) { return typeof gl[n] === 'function' && !(n in WebGLRenderingContext.prototype); })"), "true");
}

TEST_F(WebGLBindingsTest, VertexArraysKeepAttributesAndTheElementBuffer) {
    eval("var gl = document.getElementById('c').getContext('webgl2');"
         "var a = gl.createVertexArray(), b = gl.createBuffer(), e = gl.createBuffer(); gl.bindVertexArray(a);"
         "gl.bindBuffer(gl.ARRAY_BUFFER, b); gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, e);"
         "gl.enableVertexAttribArray(2); gl.vertexAttribPointer(2, 3, gl.FLOAT, false, 12, 0); gl.vertexAttribDivisor(2, 1);");
    EXPECT_EQ(eval("gl.getVertexAttrib(2, gl.VERTEX_ATTRIB_ARRAY_BUFFER_BINDING) === b && gl.getVertexAttrib(2, gl.VERTEX_ATTRIB_ARRAY_DIVISOR) === 1"), "true");
    EXPECT_EQ(eval("gl.bindVertexArray(null); gl.getParameter(gl.ELEMENT_ARRAY_BUFFER_BINDING) === null &&"
                   "gl.getVertexAttrib(2, gl.VERTEX_ATTRIB_ARRAY_ENABLED) === false"), "true");
    EXPECT_EQ(eval("gl.bindVertexArray(a); gl.getParameter(gl.ELEMENT_ARRAY_BUFFER_BINDING) === e && gl.isVertexArray(a)"), "true");
    EXPECT_EQ(eval("gl.deleteVertexArray(a); gl.isVertexArray(a) || gl.getParameter(gl.VERTEX_ARRAY_BINDING)"), "null");
    EXPECT_EQ(eval("gl.getError()"), "0");
}

TEST_F(WebGLBindingsTest, BufferUploadsStayInsideTheirMemory) {
    eval("var gl = document.getElementById('c').getContext('webgl2'); var b = gl.createBuffer(); gl.bindBuffer(gl.ARRAY_BUFFER, b);"
         "gl.bufferData(gl.ARRAY_BUFFER, 16, gl.STATIC_DRAW);");
    EXPECT_EQ(eval("gl.getBufferParameter(gl.ARRAY_BUFFER, gl.BUFFER_SIZE)"), "16");
    EXPECT_EQ(eval("gl.bufferSubData(gl.ARRAY_BUFFER, 12, new Float32Array(2)); gl.getError() === gl.INVALID_VALUE"), "true");
    EXPECT_EQ(eval("gl.bufferSubData(gl.ARRAY_BUFFER, -4, new Float32Array(1)); gl.getError() === gl.INVALID_VALUE"), "true");
    EXPECT_EQ(eval("gl.bufferSubData(gl.ARRAY_BUFFER, 0, new Float32Array(2), 1, 2); gl.getError() === gl.INVALID_VALUE"), "true");
    EXPECT_EQ(eval("gl.getBufferSubData(gl.ARRAY_BUFFER, 8, new Uint8Array(9)); gl.getError() === gl.INVALID_VALUE"), "true");
    EXPECT_EQ(eval("gl.bufferData(gl.ARRAY_BUFFER, -1, gl.STATIC_DRAW); gl.getError() === gl.INVALID_VALUE"), "true");
    EXPECT_TRUE(commands(WebGLOp::BufferSubData).empty());
    // The second and third elements only
    eval("gl.bufferSubData(gl.ARRAY_BUFFER, 4, new Float32Array([1, 2, 3, 4]), 1, 2);");
    auto subs = commands(WebGLOp::BufferSubData);
    ASSERT_EQ(subs.size(), 1u);
    float two[2];
    ASSERT_EQ(subs[0]->data.size(), sizeof two);
    std::memcpy(two, subs[0]->data.data(), sizeof two);
    EXPECT_EQ(two[0], 2.0f);
    EXPECT_EQ(two[1], 3.0f);
    // A buffer that holds indices holds nothing else
    EXPECT_EQ(eval("gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, b); gl.getError() === gl.INVALID_OPERATION"), "true");
}

TEST_F(WebGLBindingsTest, TextureUploadsAreCheckedAndPackedTightly) {
    eval("var gl = document.getElementById('c').getContext('webgl'); gl.bindTexture(gl.TEXTURE_2D, gl.createTexture());");
    EXPECT_EQ(eval("gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, 4, 4, 0, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array(63)); gl.getError() === gl.INVALID_OPERATION"), "true");
    EXPECT_EQ(eval("gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, 4, 4, 0, gl.RGBA, gl.UNSIGNED_BYTE, new Float32Array(64)); gl.getError() === gl.INVALID_OPERATION"), "true");
    EXPECT_EQ(eval("gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, -1, 4, 0, gl.RGBA, gl.UNSIGNED_BYTE, null); gl.getError() === gl.INVALID_VALUE"), "true");
    EXPECT_EQ(eval("gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, 2000000000, 2000000000, 0, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array(4)); gl.getError() === gl.INVALID_VALUE"), "true");
    EXPECT_TRUE(commands(WebGLOp::TexImage2D).empty());
    // One RGB pixel a row, rows of 4 bytes (UNPACK_ALIGNMENT), upside down
    eval("gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, true);"
         "gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGB, 1, 2, 0, gl.RGB, gl.UNSIGNED_BYTE, new Uint8Array([1, 2, 3, 0, 4, 5, 6]));");
    EXPECT_EQ(eval("gl.getError()"), "0");
    auto images = commands(WebGLOp::TexImage2D);
    ASSERT_EQ(images.size(), 1u);
    EXPECT_EQ(images[0]->data, (std::vector<uint8_t>{4, 5, 6, 1, 2, 3}));
}

TEST_F(WebGLBindingsTest, CanvasesImageDataAndBitmapsAreTextureSources) {
    eval("var gl = document.getElementById('c').getContext('webgl'); gl.bindTexture(gl.TEXTURE_2D, gl.createTexture());"
         "var d = document.getElementById('d'); d.width = 1; d.height = 1; var g = d.getContext('2d'); g.fillStyle = '#ff0080'; g.fillRect(0, 0, 1, 1);"
         "gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, d);"
         "gl.pixelStorei(gl.UNPACK_PREMULTIPLY_ALPHA_WEBGL, true);"
         "gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, new ImageData(new Uint8ClampedArray([255, 0, 0, 0]), 1));");
    EXPECT_EQ(eval("gl.getError()"), "0");
    auto images = commands(WebGLOp::TexImage2D);
    ASSERT_EQ(images.size(), 2u);
    EXPECT_EQ(images[0]->u[3], 1u);
    EXPECT_EQ(images[0]->data, (std::vector<uint8_t>{255, 0, 128, 255}));
    EXPECT_EQ(images[1]->data, (std::vector<uint8_t>{0, 0, 0, 0}));
    EXPECT_EQ(eval("var t = false; try { gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, {}); } catch (e) { t = e instanceof TypeError; } t"), "true");
}

TEST_F(WebGLBindingsTest, ReadPixelsStaysInsideTheArray) {
    eval("var gl = document.getElementById('c').getContext('webgl'); var px = new Uint8Array(15);");
    EXPECT_EQ(eval("gl.readPixels(0, 0, 2, 2, gl.RGBA, gl.UNSIGNED_BYTE, px); gl.getError() === gl.INVALID_OPERATION"), "true");
    EXPECT_EQ(eval("gl.readPixels(0, 0, -1, 2, gl.RGBA, gl.UNSIGNED_BYTE, px); gl.getError() === gl.INVALID_VALUE"), "true");
    EXPECT_EQ(eval("gl.readPixels(0, 0, 70000, 70000, gl.RGBA, gl.UNSIGNED_BYTE, px); gl.getError() === gl.INVALID_OPERATION"), "true");
    EXPECT_EQ(eval("gl.readPixels(0, 0, 1, 1, gl.RGBA, gl.FLOAT, px); gl.getError() !== 0"), "true");
}

TEST_F(WebGLBindingsTest, ElementDrawsStayInsideTheIndexBuffer) {
    eval(kTriangle);
    eval("gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, gl.createBuffer()); gl.bufferData(gl.ELEMENT_ARRAY_BUFFER, new Uint16Array([0, 1, 2]), gl.STATIC_DRAW);");
    EXPECT_EQ(eval("gl.drawElements(gl.TRIANGLES, 4, gl.UNSIGNED_SHORT, 0); gl.getError() === gl.INVALID_OPERATION"), "true");
    EXPECT_EQ(eval("gl.drawElements(gl.TRIANGLES, 1, gl.UNSIGNED_SHORT, 1); gl.getError() === gl.INVALID_OPERATION"), "true");
    EXPECT_EQ(eval("gl.drawElements(gl.TRIANGLES, 1, gl.UNSIGNED_INT, 0); gl.getError() === gl.INVALID_ENUM"), "true");
    EXPECT_EQ(eval("gl.drawArrays(gl.TRIANGLES, -1, 3); gl.getError() === gl.INVALID_VALUE"), "true");
    EXPECT_TRUE(commands(WebGLOp::DrawElements).empty());
    eval("gl.drawElements(gl.TRIANGLES, 3, gl.UNSIGNED_SHORT, 0);");
    EXPECT_EQ(commands(WebGLOp::DrawElements).size(), 1u);
}

TEST_F(WebGLBindingsTest, ActiveUniformsAndDeletedObjects) {
    eval(kTriangle);
    EXPECT_EQ(eval("var u = gl.getActiveUniform(program, 0); gl.getProgramParameter(program, gl.ACTIVE_UNIFORMS) + u.name + u.size + (u.type === gl.FLOAT)"), "1u_alpha1true");
    EXPECT_EQ(eval("gl.getProgramParameter(program, gl.ACTIVE_ATTRIBUTES) + gl.getActiveAttrib(program, 1).name"), "2a_color");
    EXPECT_EQ(eval("gl.getActiveUniform(program, 1) === null && gl.getError() === gl.INVALID_VALUE"), "true");
    EXPECT_EQ(eval("gl.isBuffer(buffer) && (gl.deleteBuffer(buffer), !gl.isBuffer(buffer)) && gl.getParameter(gl.ARRAY_BUFFER_BINDING) === null"), "true");
    EXPECT_EQ(eval("gl.deleteBuffer(buffer); gl.getError() === 0 && (gl.bindBuffer(gl.ARRAY_BUFFER, buffer), gl.getError() === gl.INVALID_OPERATION)"), "true");
    // Locations of an earlier link are void
    EXPECT_EQ(eval("var old = gl.getUniformLocation(program, 'u_alpha'); gl.linkProgram(program); gl.useProgram(program); gl.uniform1f(old, 1);"
                   "gl.getError() === gl.INVALID_OPERATION"), "true");
}

// deleteProgram() of the program in use takes effect when another one is used
TEST_F(WebGLBindingsTest, DeletedProgramDrawsWhileItIsInUse) {
    eval(kTriangle);
    EXPECT_EQ(eval("gl.deleteProgram(program); gl.drawArrays(gl.TRIANGLES, 0, 3); gl.getError() + ',' + gl.isProgram(program)"), "0,false");
    EXPECT_EQ(commands(WebGLOp::DrawArrays).size(), 2u);
    EXPECT_TRUE(commands(WebGLOp::DeleteProgram).empty());
    EXPECT_EQ(eval("gl.useProgram(null); gl.drawArrays(gl.TRIANGLES, 0, 3); gl.getError() === gl.INVALID_OPERATION"), "true");
    EXPECT_EQ(commands(WebGLOp::DeleteProgram).size(), 1u);
}

// Storage is cleared by its format: the desktop GL's other formats never reach it
TEST_F(WebGLBindingsTest, StorageTakesOnlyTheFormatsOfGLES) {
    eval("var gl = document.getElementById('c').getContext('webgl2'); gl.bindTexture(gl.TEXTURE_2D, gl.createTexture());"
         "gl.bindRenderbuffer(gl.RENDERBUFFER, gl.createRenderbuffer());");
    // COMPRESSED_RGB8_ETC2, COMPRESSED_RED_RGTC1, RGBA16, S3TC without its extension, an unsized format
    EXPECT_EQ(eval("[0x9274, 0x8DBB, 0x805B, 0x83F1, gl.RGBA].every(function (f) {"
                   "  gl.texStorage2D(gl.TEXTURE_2D, 1, f, 4, 4); return gl.getError() === gl.INVALID_ENUM; })"), "true");
    // DEPTH_COMPONENT32, STENCIL_INDEX1, an unsized format, one that can't be drawn to
    EXPECT_EQ(eval("[0x81A7, 0x8D46, gl.RGBA, gl.RGB9_E5].every(function (f) {"
                   "  gl.renderbufferStorage(gl.RENDERBUFFER, f, 4, 4); return gl.getError() === gl.INVALID_ENUM; })"), "true");
    EXPECT_EQ(eval("gl.copyTexImage2D(gl.TEXTURE_2D, 0, gl.DEPTH_COMPONENT, 0, 0, 4, 4, 0); gl.getError() === gl.INVALID_ENUM"), "true");
    EXPECT_TRUE(commands(WebGLOp::TexStorage2D).empty());
    EXPECT_TRUE(commands(WebGLOp::RenderbufferStorage).empty());
    EXPECT_TRUE(commands(WebGLOp::CopyTexImage2D).empty());
    EXPECT_EQ(eval("[gl.RGBA8, gl.RG16UI, gl.RGBA16F, gl.DEPTH_COMPONENT24, gl.DEPTH_STENCIL, gl.STENCIL_INDEX8].forEach(function (f) {"
                   "  gl.renderbufferStorage(gl.RENDERBUFFER, f, 4, 4); });"
                   "gl.texStorage2D(gl.TEXTURE_2D, 3, gl.SRGB8_ALPHA8, 4, 4); gl.getError()"), "0");
    EXPECT_EQ(commands(WebGLOp::RenderbufferStorage).size(), 6u);
    EXPECT_EQ(commands(WebGLOp::TexStorage2D).size(), 1u);
}

// Every column of a matrix is a location of its own, also when it isn't square
TEST_F(WebGLBindingsTest, MatrixAttributesTakeOneLocationPerColumn) {
    eval("var gl = document.getElementById('c').getContext('webgl2'); var p = gl.createProgram();"
         "[[gl.VERTEX_SHADER, '#version 300 es\\nin mat4x3 a_m;\\nin mat2x4 a_n;\\nin vec2 a_p;\\nvoid main() { gl_Position = vec4(a_m * a_n[0], a_p.x); }'],"
         " [gl.FRAGMENT_SHADER, '#version 300 es\\nprecision mediump float;\\nout vec4 c;\\nvoid main() { c = vec4(1.0); }']].forEach(function (d) {"
         "  var s = gl.createShader(d[0]); gl.shaderSource(s, d[1]); gl.compileShader(s); gl.attachShader(p, s); });"
         "gl.linkProgram(p);");
    EXPECT_EQ(eval("['a_m', 'a_n', 'a_p'].map(function (n) { return gl.getAttribLocation(p, n); }).join()"), "0,4,6");
}

// A page can write a canvas id on any object: it is refused (Web IDL: not a
// TexImageSource), and no element is looked up by that number
TEST_F(WebGLBindingsTest, AnObjectWithACanvasIdIsNoWayToAnElement) {
    EXPECT_EQ(eval("var gl = document.getElementById('c').getContext('webgl'); var thrown = 'nothing';"
                   "gl.bindTexture(gl.TEXTURE_2D, gl.createTexture());"
                   "try { gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE,"
                   "                    { __canvasId: 12345, width: 2, height: 1 }); } catch (e) { thrown = e.name; } thrown"),
              "TypeError");
    EXPECT_TRUE(commands(WebGLOp::TexImage2D).empty());
}

TEST(CanvasImages, LoadedImagesAreDrawnAndUploaded) {
    HTMLParser parser;
    auto doc = parser.parse("<html><body><canvas id=\"c\" width=\"4\" height=\"4\"></canvas></body></html>");
    ScriptContext ctx;
    ctx.initialize(doc.get());
    // A 2 x 1 BMP: red, blue
    auto r = ctx.evaluate(
        "var log = []; var g = document.getElementById('c').getContext('2d');"
        "var early = new Image(); g.drawImage(early, 0, 0);"
        "var img = new Image(); img.onload = function () { g.drawImage(img, 1, 1); log.push(Array.from(g.getImageData(1, 1, 2, 1).data).join()); };"
        "img.src = 'data:image/bmp;base64,Qk0+AAAAAAAAADYAAAAoAAAAAgAAAAEAAAABABgAAAAAAAgAAAAAAAAAAAAAAAAAAAAAAAAAAAD//wAAAAA=';", "<test>");
    ASSERT_TRUE(r.success) << r.error;
    ctx.processTimers();
    for (int i = 0; i < 20 && ctx.evaluate("log.length", "<test>").value == "0"; ++i) ctx.processTimers();
    EXPECT_EQ(ctx.evaluate("log.join(';')", "<test>").value, "255,0,0,255,0,0,255,255");
}

TEST(CanvasImages, CreateImageBitmapCropsFlipsAndRejects) {
    HTMLParser parser;
    auto doc = parser.parse("<html><body><canvas id=\"c\" width=\"2\" height=\"2\"></canvas></body></html>");
    ScriptContext ctx;
    ctx.initialize(doc.get());
    auto r = ctx.evaluate(
        "var log = []; var g = document.getElementById('c').getContext('2d');"
        "var data = new ImageData(new Uint8ClampedArray([1, 0, 0, 255, 2, 0, 0, 255, 3, 0, 0, 255, 4, 0, 0, 255]), 2);"
        "createImageBitmap(data, 1, 0, 1, 2, { imageOrientation: 'flipY' }).then(function (b) {"
        "  g.drawImage(b, 0, 0); var d = g.getImageData(0, 0, 1, 2).data;"
        "  log.push(b instanceof ImageBitmap, b.width, b.height, d[0], d[4]); b.close(); log.push(b.width); });"
        "createImageBitmap({}).catch(function (e) { log.push(e instanceof TypeError); });", "<test>");
    ASSERT_TRUE(r.success) << r.error;
    ctx.processTimers();
    const std::string log = ctx.evaluate("log.sort().join()", "<test>").value;
    EXPECT_EQ(log, "0,1,2,2,4,true,true");
}

TEST(CanvasImages, ToDataURLIsAPng) {
    HTMLParser parser;
    auto doc = parser.parse("<html><body><canvas id=\"c\" width=\"2\" height=\"2\"></canvas></body></html>");
    ScriptContext ctx;
    ctx.initialize(doc.get());
    // The signature and the start of IHDR
    auto r = ctx.evaluate("var c = document.getElementById('c'); c.getContext('2d'); c.toDataURL().slice(0, 38)", "<test>");
    EXPECT_EQ(r.value, "data:image/png;base64,iVBORw0KGgoAAAAN");
}

TEST(WebGLShaderTranslation, ES3BecomesGLSL330) {
    const std::string out = NXRender::WebGLRenderingContext::translateShader(
        "#version 300 es\nprecision highp float;\nout vec4 color;\nvoid main() { color = vec4(1.0); }\n");
    EXPECT_EQ(out.rfind("#version 330", 0), 0u) << out;
    EXPECT_EQ(out.find("300 es"), std::string::npos) << out;
}

// Shader text of any length is scanned without recursion, and lines keep their numbers
TEST(WebGLShaderTranslation, LongLinesAndLineNumbers) {
    using GL = NXRender::WebGLRenderingContext;
    const std::string out = GL::translateShader("#extension GL_EXT_frag_depth : enable" + std::string(2000000, 'x') +
                                                "\nprecision\nhighp float;\n#ifdef GL_ES\nint v = __VERSION__;\n#endif\n");
    EXPECT_NE(out.find("#line 0\n\n\n\n#ifdef WEBGL_GL_ES\nint v = 100;\n#endif\n"), std::string::npos);
    // The desktop GL's own extensions are not for pages, however the directive is written
    EXPECT_EQ(GL::translateShader("/**/#ext\\\nension GL_ARB_shader_storage_buffer_object : enable\rint a;").find("shader_storage"), std::string::npos);
    EXPECT_EQ(GL::translateShader("int a;\r#extension GL_ARB_gpu_shader_fp64 : enable\r\nint b;").find("fp64"), std::string::npos);
    EXPECT_FALSE(GL::isES3Shader(std::string(2000000, ' ') + "#version 100"));
    EXPECT_TRUE(GL::isES3Shader(" \n/* x */ #version 300 es\n"));
}

// The desktop GLSL versions used have no limits counted in vectors
TEST(WebGLShaderTranslation, VectorLimitsAreNumbers) {
    const std::string out = NXRender::WebGLRenderingContext::translateShader(
        "uniform vec4 a[gl_MaxVertexUniformVectors];\nuniform vec4 b[gl_MaxFragmentUniformVectors];\nint c = gl_MaxVaryingVectors;\n");
    EXPECT_EQ(out.find("gl_Max"), std::string::npos) << out;
    const auto& caps = NXRender::WebGLRenderingContext::hostCaps();
    EXPECT_NE(out.find("a[" + std::to_string(caps.maxVertexUniformVectors) + "]"), std::string::npos) << out;
    EXPECT_NE(out.find("b[" + std::to_string(caps.maxFragmentUniformVectors) + "]"), std::string::npos) << out;
}

TEST(WebGLIndices, LargestIndex) {
    using GL = NXRender::WebGLRenderingContext;
    const uint8_t bytes[] = {3, 9, 255, 1};
    EXPECT_EQ(GL::maxIndex(bytes, 0x1401, 4, false), 255);
    EXPECT_EQ(GL::maxIndex(bytes, 0x1401, 4, true), 9);   // 255 restarts the primitive
    EXPECT_EQ(GL::maxIndex(bytes, 0x1401, 0, false), -1);
}

TEST(WebGLShaderTranslation, GLSLESBecomesGLSL120) {
    const std::string out = NXRender::WebGLRenderingContext::translateShader(
        "#version 100\n#extension GL_OES_standard_derivatives : enable\n"
        "precision mediump float; // default\nuniform highp vec4 c;\n"
        "void main() { gl_FragColor = c; }\n");
    EXPECT_EQ(out.rfind("#version 120\n", 0), 0u) << out;
    EXPECT_EQ(out.find("#version 100"), std::string::npos) << out;
    EXPECT_EQ(out.find("precision mediump float"), std::string::npos) << out;
    EXPECT_EQ(out.find("#extension"), std::string::npos) << out;
    EXPECT_NE(out.find("#define highp"), std::string::npos);
    EXPECT_NE(out.find("uniform highp vec4 c;"), std::string::npos);
}

TEST(WebGLShaderTranslation, DeclaredNames) {
    const std::string vs = "attribute vec2 a_pos, a_uv;\n/* attribute vec4 a_old; */\n"
                           "attribute highp vec3 a_normal;\nuniform mat4 u_mvp;\nuniform vec4 u_lights[4];\n"
                           "void main() { gl_Position = u_mvp * vec4(a_pos, 0.0, 1.0); }";
    auto attributes = NXRender::WebGLRenderingContext::declaredNames(vs, "attribute");
    ASSERT_EQ(attributes.size(), 3u);
    EXPECT_EQ(attributes[0], "a_pos");
    EXPECT_EQ(attributes[1], "a_uv");
    EXPECT_EQ(attributes[2], "a_normal");
    auto uniforms = NXRender::WebGLRenderingContext::declaredNames(vs, "uniform");
    ASSERT_EQ(uniforms.size(), 2u);
    EXPECT_EQ(uniforms[1], "u_lights");
}

TEST(CanvasImageData, DataIsAUint8ClampedArray) {
    HTMLParser parser;
    auto doc = parser.parse("<html><body><canvas id=\"c\" width=\"4\" height=\"4\"></canvas></body></html>");
    ScriptContext ctx;
    ctx.initialize(doc.get());
    auto r = ctx.evaluate(
        "var g = document.getElementById('c').getContext('2d');"
        "var img = g.createImageData(2, 2); img.data[0] = 300; img.data[3] = 255;"
        "g.putImageData(img, 0, 0);"
        "var back = g.getImageData(0, 0, 1, 1).data;"
        "(img.data instanceof Uint8ClampedArray) + ',' + img.data.length + ',' + back[0] + ',' + back[3]", "<test>");
    EXPECT_TRUE(r.success) << r.error;
    EXPECT_EQ(r.value, "true,16,255,255");
}

// WEBGL_lose_context: the values are Chrome's
TEST_F(WebGLBindingsTest, ContextsAreLostAndRestored) {
    EXPECT_EQ(eval("var c = document.getElementById('c'), gl = c.getContext('webgl'), L = [];"
                   "var b = gl.createBuffer(); gl.bindBuffer(gl.ARRAY_BUFFER, b);"
                   "var x = gl.getExtension('WEBGL_lose_context');"
                   "c.addEventListener('webglcontextlost', function (e) { L.push(e.type, e instanceof WebGLContextEvent, e.cancelable, gl.isContextLost()); e.preventDefault(); });"
                   "c.addEventListener('webglcontextrestored', function (e) { L.push(e.type, gl.isContextLost(), gl.isBuffer(b),"
                   "  gl.getParameter(gl.ARRAY_BUFFER_BINDING), gl.getError()); gl.bindBuffer(gl.ARRAY_BUFFER, b); L.push(gl.getError()); });"
                   "x.restoreContext(); L.push(gl.getError()); x.loseContext();"
                   "L.push(gl.isContextLost(), gl.getError(), gl.getError(), gl.createTexture() === null, gl.getParameter(gl.VERSION),"
                   "  gl.checkFramebufferStatus(gl.FRAMEBUFFER) === gl.FRAMEBUFFER_UNSUPPORTED); L.join()"),
              "1282,true,37442,0,false,,true");
    eval("L = []");
    ctx_->processTimers();
    EXPECT_EQ(eval("L.join()"), "webglcontextlost,true,true,true");
    eval("L = []; x.restoreContext(); L.push(gl.getError(), gl.isContextLost());");
    ctx_->processTimers();
    EXPECT_EQ(eval("L.join()"), "0,true,webglcontextrestored,false,false,,0,1282");
    EXPECT_EQ(eval("gl.bindBuffer(gl.ARRAY_BUFFER, gl.createBuffer()); gl.getError()"), "0");
}
