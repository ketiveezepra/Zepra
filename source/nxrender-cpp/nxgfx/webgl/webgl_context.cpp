// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "webgl_context.h"
#include "nxgfx/gl_includes.h"
#ifdef __linux__
#include <GL/glx.h>
#elif defined(__APPLE__)
#include <OpenGL/OpenGL.h>
#endif
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <type_traits>

#ifndef APIENTRY
#define APIENTRY
#endif

namespace NXRender {

// ==================================================================
// GL 2.0+ function loading (same pattern as shader.cpp)
// ==================================================================

namespace {

typedef GLuint (APIENTRY *PFN_CreateShader)(GLenum);
typedef void   (APIENTRY *PFN_ShaderSource)(GLuint, GLsizei, const GLchar**, const GLint*);
typedef void   (APIENTRY *PFN_CompileShader)(GLuint);
typedef void   (APIENTRY *PFN_GetShaderiv)(GLuint, GLenum, GLint*);
typedef void   (APIENTRY *PFN_GetShaderInfoLog)(GLuint, GLsizei, GLsizei*, GLchar*);
typedef GLuint (APIENTRY *PFN_CreateProgram)();
typedef void   (APIENTRY *PFN_AttachShader)(GLuint, GLuint);
typedef void   (APIENTRY *PFN_DetachShader)(GLuint, GLuint);
typedef void   (APIENTRY *PFN_BindAttribLocation)(GLuint, GLuint, const GLchar*);
typedef void   (APIENTRY *PFN_LinkProgram)(GLuint);
typedef void   (APIENTRY *PFN_GetProgramiv)(GLuint, GLenum, GLint*);
typedef void   (APIENTRY *PFN_GetProgramInfoLog)(GLuint, GLsizei, GLsizei*, GLchar*);
typedef void   (APIENTRY *PFN_UseProgram)(GLuint);
typedef void   (APIENTRY *PFN_DeleteShader)(GLuint);
typedef void   (APIENTRY *PFN_DeleteProgram)(GLuint);
typedef GLint  (APIENTRY *PFN_GetUniformLocation)(GLuint, const GLchar*);
typedef void   (APIENTRY *PFN_UniformNfv)(GLint, GLsizei, const GLfloat*);
typedef void   (APIENTRY *PFN_UniformNiv)(GLint, GLsizei, const GLint*);
typedef void   (APIENTRY *PFN_UniformMatrixNfv)(GLint, GLsizei, GLboolean, const GLfloat*);
typedef void   (APIENTRY *PFN_EnableVertexAttribArray)(GLuint);
typedef void   (APIENTRY *PFN_DisableVertexAttribArray)(GLuint);
typedef void   (APIENTRY *PFN_VertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void*);
typedef void   (APIENTRY *PFN_VertexAttrib4f)(GLuint, GLfloat, GLfloat, GLfloat, GLfloat);
typedef void   (APIENTRY *PFN_GetVertexAttribiv)(GLuint, GLenum, GLint*);
typedef void   (APIENTRY *PFN_GenBuffers)(GLsizei, GLuint*);
typedef void   (APIENTRY *PFN_DeleteBuffers)(GLsizei, const GLuint*);
typedef void   (APIENTRY *PFN_BindBuffer)(GLenum, GLuint);
typedef void   (APIENTRY *PFN_BufferData)(GLenum, ptrdiff_t, const void*, GLenum);
typedef void   (APIENTRY *PFN_BufferSubData)(GLenum, ptrdiff_t, ptrdiff_t, const void*);
typedef void   (APIENTRY *PFN_GenFramebuffers)(GLsizei, GLuint*);
typedef void   (APIENTRY *PFN_DeleteFramebuffers)(GLsizei, const GLuint*);
typedef void   (APIENTRY *PFN_BindFramebuffer)(GLenum, GLuint);
typedef void   (APIENTRY *PFN_FramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef void   (APIENTRY *PFN_FramebufferRenderbuffer)(GLenum, GLenum, GLenum, GLuint);
typedef GLenum (APIENTRY *PFN_CheckFramebufferStatus)(GLenum);
typedef void   (APIENTRY *PFN_GenRenderbuffers)(GLsizei, GLuint*);
typedef void   (APIENTRY *PFN_DeleteRenderbuffers)(GLsizei, const GLuint*);
typedef void   (APIENTRY *PFN_BindRenderbuffer)(GLenum, GLuint);
typedef void   (APIENTRY *PFN_RenderbufferStorage)(GLenum, GLenum, GLsizei, GLsizei);
typedef void   (APIENTRY *PFN_GenerateMipmap)(GLenum);
typedef void   (APIENTRY *PFN_ActiveTexture)(GLenum);
typedef void   (APIENTRY *PFN_BlendFuncSeparate)(GLenum, GLenum, GLenum, GLenum);
typedef void   (APIENTRY *PFN_BlendEquationSeparate)(GLenum, GLenum);
typedef void   (APIENTRY *PFN_BlendColor)(GLfloat, GLfloat, GLfloat, GLfloat);
typedef void   (APIENTRY *PFN_StencilFuncSeparate)(GLenum, GLenum, GLint, GLuint);
typedef void   (APIENTRY *PFN_StencilOpSeparate)(GLenum, GLenum, GLenum, GLenum);
typedef void   (APIENTRY *PFN_StencilMaskSeparate)(GLenum, GLuint);
typedef void   (APIENTRY *PFN_BindVertexArray)(GLuint);
typedef void   (APIENTRY *PFN_RenderbufferStorageMultisample)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
typedef void   (APIENTRY *PFN_BlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
typedef void   (APIENTRY *PFN_GetActive)(GLuint, GLuint, GLsizei, GLsizei*, GLint*, GLenum*, GLchar*);
typedef GLint  (APIENTRY *PFN_GetAttribLocation)(GLuint, const GLchar*);
typedef void   (APIENTRY *PFN_GetUniformfv)(GLuint, GLint, GLfloat*);
typedef void   (APIENTRY *PFN_GetUniformiv)(GLuint, GLint, GLint*);
typedef void   (APIENTRY *PFN_UniformNuiv)(GLint, GLsizei, const GLuint*);
typedef void   (APIENTRY *PFN_GenVertexArrays)(GLsizei, GLuint*);
typedef void   (APIENTRY *PFN_DeleteVertexArrays)(GLsizei, const GLuint*);
typedef void   (APIENTRY *PFN_VertexAttribDivisor)(GLuint, GLuint);
typedef void   (APIENTRY *PFN_VertexAttribIPointer)(GLuint, GLint, GLenum, GLsizei, const void*);
typedef void   (APIENTRY *PFN_VertexAttribI4i)(GLuint, GLint, GLint, GLint, GLint);
typedef void   (APIENTRY *PFN_VertexAttribI4ui)(GLuint, GLuint, GLuint, GLuint, GLuint);
typedef void   (APIENTRY *PFN_DrawArraysInstanced)(GLenum, GLint, GLsizei, GLsizei);
typedef void   (APIENTRY *PFN_DrawElementsInstanced)(GLenum, GLsizei, GLenum, const void*, GLsizei);
typedef void   (APIENTRY *PFN_DrawBuffers)(GLsizei, const GLenum*);
typedef void   (APIENTRY *PFN_TexImage3D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*);
typedef void   (APIENTRY *PFN_TexSubImage3D)(GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLenum, const void*);
typedef void   (APIENTRY *PFN_TexStorage2D)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
typedef void   (APIENTRY *PFN_TexStorage3D)(GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLsizei);
typedef void   (APIENTRY *PFN_FramebufferTextureLayer)(GLenum, GLenum, GLuint, GLint, GLint);
typedef void   (APIENTRY *PFN_BindBufferBase)(GLenum, GLuint, GLuint);
typedef void   (APIENTRY *PFN_BindBufferRange)(GLenum, GLuint, GLuint, ptrdiff_t, ptrdiff_t);
typedef GLuint (APIENTRY *PFN_GetUniformBlockIndex)(GLuint, const GLchar*);
typedef void   (APIENTRY *PFN_UniformBlockBinding)(GLuint, GLuint, GLuint);
typedef void   (APIENTRY *PFN_GetActiveUniformsiv)(GLuint, GLsizei, const GLuint*, GLenum, GLint*);
typedef void   (APIENTRY *PFN_GetActiveUniformBlockiv)(GLuint, GLuint, GLenum, GLint*);
typedef void   (APIENTRY *PFN_GetActiveUniformBlockName)(GLuint, GLuint, GLsizei, GLsizei*, GLchar*);
typedef void   (APIENTRY *PFN_ClearBufferfv)(GLenum, GLint, const GLfloat*);
typedef void   (APIENTRY *PFN_ClearBufferiv)(GLenum, GLint, const GLint*);
typedef void   (APIENTRY *PFN_ClearBufferuiv)(GLenum, GLint, const GLuint*);
typedef void   (APIENTRY *PFN_ClearBufferfi)(GLenum, GLint, GLfloat, GLint);
typedef void   (APIENTRY *PFN_CopyBufferSubData)(GLenum, GLenum, ptrdiff_t, ptrdiff_t, ptrdiff_t);
typedef void   (APIENTRY *PFN_GetBufferSubData)(GLenum, ptrdiff_t, ptrdiff_t, void*);
typedef void   (APIENTRY *PFN_SampleCoverage)(GLfloat, GLboolean);
typedef void   (APIENTRY *PFN_CompressedTexImage2D)(GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei, const void*);
typedef void   (APIENTRY *PFN_CompressedTexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLsizei, const void*);
typedef void   (APIENTRY *PFN_ClearTexImage)(GLuint, GLint, GLenum, GLenum, const void*);
typedef void   (APIENTRY *PFN_BindSampler)(GLuint, GLuint);
typedef void   (APIENTRY *PFN_SamplerParameteri)(GLuint, GLenum, GLint);
typedef void   (APIENTRY *PFN_SamplerParameterf)(GLuint, GLenum, GLfloat);
typedef void   (APIENTRY *PFN_BeginQuery)(GLenum, GLuint);
typedef void   (APIENTRY *PFN_EndQuery)(GLenum);
typedef void   (APIENTRY *PFN_GetQueryObjectuiv)(GLuint, GLenum, GLuint*);

struct GLFunctions {
    PFN_CreateShader CreateShader = nullptr;
    PFN_ShaderSource ShaderSource = nullptr;
    PFN_CompileShader CompileShader = nullptr;
    PFN_GetShaderiv GetShaderiv = nullptr;
    PFN_GetShaderInfoLog GetShaderInfoLog = nullptr;
    PFN_CreateProgram CreateProgram = nullptr;
    PFN_AttachShader AttachShader = nullptr;
    PFN_DetachShader DetachShader = nullptr;
    PFN_BindAttribLocation BindAttribLocation = nullptr;
    PFN_LinkProgram LinkProgram = nullptr;
    PFN_GetProgramiv GetProgramiv = nullptr;
    PFN_GetProgramInfoLog GetProgramInfoLog = nullptr;
    PFN_UseProgram UseProgram = nullptr;
    PFN_DeleteShader DeleteShader = nullptr;
    PFN_DeleteProgram DeleteProgram = nullptr;
    PFN_GetUniformLocation GetUniformLocation = nullptr;
    PFN_UniformNfv Uniformfv[4] = {};
    PFN_UniformNiv Uniformiv[4] = {};
    PFN_UniformMatrixNfv UniformMatrixfv[3] = {};  // 2, 3, 4
    PFN_EnableVertexAttribArray EnableVertexAttribArray = nullptr;
    PFN_DisableVertexAttribArray DisableVertexAttribArray = nullptr;
    PFN_VertexAttribPointer VertexAttribPointer = nullptr;
    PFN_VertexAttrib4f VertexAttrib4f = nullptr;
    PFN_GetVertexAttribiv GetVertexAttribiv = nullptr;
    PFN_GenBuffers GenBuffers = nullptr;
    PFN_DeleteBuffers DeleteBuffers = nullptr;
    PFN_BindBuffer BindBuffer = nullptr;
    PFN_BufferData BufferData = nullptr;
    PFN_BufferSubData BufferSubData = nullptr;
    PFN_GenFramebuffers GenFramebuffers = nullptr;
    PFN_DeleteFramebuffers DeleteFramebuffers = nullptr;
    PFN_BindFramebuffer BindFramebuffer = nullptr;
    PFN_FramebufferTexture2D FramebufferTexture2D = nullptr;
    PFN_FramebufferRenderbuffer FramebufferRenderbuffer = nullptr;
    PFN_CheckFramebufferStatus CheckFramebufferStatus = nullptr;
    PFN_GenRenderbuffers GenRenderbuffers = nullptr;
    PFN_DeleteRenderbuffers DeleteRenderbuffers = nullptr;
    PFN_BindRenderbuffer BindRenderbuffer = nullptr;
    PFN_RenderbufferStorage RenderbufferStorage = nullptr;
    PFN_GenerateMipmap GenerateMipmap = nullptr;
    PFN_ActiveTexture ActiveTexture = nullptr;
    PFN_BlendFuncSeparate BlendFuncSeparate = nullptr;
    PFN_BlendEquationSeparate BlendEquationSeparate = nullptr;
    PFN_BlendColor BlendColor = nullptr;
    PFN_StencilFuncSeparate StencilFuncSeparate = nullptr;
    PFN_StencilOpSeparate StencilOpSeparate = nullptr;
    PFN_StencilMaskSeparate StencilMaskSeparate = nullptr;
    PFN_BindVertexArray BindVertexArray = nullptr;  // optional
    PFN_RenderbufferStorageMultisample RenderbufferStorageMultisample = nullptr;  // optional (antialias)
    PFN_BlitFramebuffer BlitFramebuffer = nullptr;  // optional (antialias)
    // Optional: program reflection, extensions and WebGL 2 (see HostCaps)
    PFN_GetActive GetActiveUniform = nullptr;
    PFN_GetActive GetActiveAttrib = nullptr;
    PFN_GetAttribLocation GetAttribLocation = nullptr;
    PFN_GetUniformfv GetUniformfv = nullptr;
    PFN_GetUniformiv GetUniformiv = nullptr;
    PFN_UniformNuiv Uniformuiv[4] = {};
    PFN_UniformMatrixNfv UniformMatrixNonSquare[6] = {};  // 2x3, 2x4, 3x2, 3x4, 4x2, 4x3
    PFN_GenVertexArrays GenVertexArrays = nullptr;
    PFN_DeleteVertexArrays DeleteVertexArrays = nullptr;
    PFN_VertexAttribDivisor VertexAttribDivisor = nullptr;
    PFN_VertexAttribIPointer VertexAttribIPointer = nullptr;
    PFN_VertexAttribI4i VertexAttribI4i = nullptr;
    PFN_VertexAttribI4ui VertexAttribI4ui = nullptr;
    PFN_DrawArraysInstanced DrawArraysInstanced = nullptr;
    PFN_DrawElementsInstanced DrawElementsInstanced = nullptr;
    PFN_DrawBuffers DrawBuffers = nullptr;
    PFN_TexImage3D TexImage3D = nullptr;
    PFN_TexSubImage3D TexSubImage3D = nullptr;
    PFN_TexStorage2D TexStorage2D = nullptr;
    PFN_TexStorage3D TexStorage3D = nullptr;
    PFN_FramebufferTextureLayer FramebufferTextureLayer = nullptr;
    PFN_BindBufferBase BindBufferBase = nullptr;
    PFN_BindBufferRange BindBufferRange = nullptr;
    PFN_GetUniformBlockIndex GetUniformBlockIndex = nullptr;
    PFN_UniformBlockBinding UniformBlockBinding = nullptr;
    PFN_GetActiveUniformsiv GetActiveUniformsiv = nullptr;
    PFN_GetActiveUniformBlockiv GetActiveUniformBlockiv = nullptr;
    PFN_GetActiveUniformBlockName GetActiveUniformBlockName = nullptr;
    PFN_ClearBufferfv ClearBufferfv = nullptr;
    PFN_ClearBufferiv ClearBufferiv = nullptr;
    PFN_ClearBufferuiv ClearBufferuiv = nullptr;
    PFN_ClearBufferfi ClearBufferfi = nullptr;
    PFN_CopyBufferSubData CopyBufferSubData = nullptr;
    PFN_GetBufferSubData GetBufferSubData = nullptr;
    PFN_SampleCoverage SampleCoverage = nullptr;
    PFN_CompressedTexImage2D CompressedTexImage2D = nullptr;
    PFN_CompressedTexSubImage2D CompressedTexSubImage2D = nullptr;
    PFN_ClearTexImage ClearTexImage = nullptr;
    PFN_GenBuffers GenSamplers = nullptr;
    PFN_DeleteBuffers DeleteSamplers = nullptr;
    PFN_BindSampler BindSampler = nullptr;
    PFN_SamplerParameteri SamplerParameteri = nullptr;
    PFN_SamplerParameterf SamplerParameterf = nullptr;
    PFN_GenBuffers GenQueries = nullptr;
    PFN_DeleteBuffers DeleteQueries = nullptr;
    PFN_BeginQuery BeginQuery = nullptr;
    PFN_EndQuery EndQuery = nullptr;
    PFN_GetQueryObjectuiv GetQueryObjectuiv = nullptr;
    bool loaded = false;
};

GLFunctions g;

void* getProc(const char* name) {
#ifdef __linux__
    return reinterpret_cast<void*>(glXGetProcAddress(reinterpret_cast<const GLubyte*>(name)));
#elif defined(_WIN32)
    return reinterpret_cast<void*>(wglGetProcAddress(name));
#elif defined(__APPLE__)
    return nxAppleGetProcAddress(name);
#else
    (void)name;
    return nullptr;
#endif
}

// Loads the entry points once a context is current; false when a required one is missing
bool loadFunctions() {
    if (g.loaded) return true;
    #define LOAD(field, name) g.field = reinterpret_cast<std::remove_reference_t<decltype(g.field)>>(getProc(name))
    LOAD(CreateShader, "glCreateShader");
    LOAD(ShaderSource, "glShaderSource");
    LOAD(CompileShader, "glCompileShader");
    LOAD(GetShaderiv, "glGetShaderiv");
    LOAD(GetShaderInfoLog, "glGetShaderInfoLog");
    LOAD(CreateProgram, "glCreateProgram");
    LOAD(AttachShader, "glAttachShader");
    LOAD(DetachShader, "glDetachShader");
    LOAD(BindAttribLocation, "glBindAttribLocation");
    LOAD(LinkProgram, "glLinkProgram");
    LOAD(GetProgramiv, "glGetProgramiv");
    LOAD(GetProgramInfoLog, "glGetProgramInfoLog");
    LOAD(UseProgram, "glUseProgram");
    LOAD(DeleteShader, "glDeleteShader");
    LOAD(DeleteProgram, "glDeleteProgram");
    LOAD(GetUniformLocation, "glGetUniformLocation");
    LOAD(Uniformfv[0], "glUniform1fv");
    LOAD(Uniformfv[1], "glUniform2fv");
    LOAD(Uniformfv[2], "glUniform3fv");
    LOAD(Uniformfv[3], "glUniform4fv");
    LOAD(Uniformiv[0], "glUniform1iv");
    LOAD(Uniformiv[1], "glUniform2iv");
    LOAD(Uniformiv[2], "glUniform3iv");
    LOAD(Uniformiv[3], "glUniform4iv");
    LOAD(UniformMatrixfv[0], "glUniformMatrix2fv");
    LOAD(UniformMatrixfv[1], "glUniformMatrix3fv");
    LOAD(UniformMatrixfv[2], "glUniformMatrix4fv");
    LOAD(EnableVertexAttribArray, "glEnableVertexAttribArray");
    LOAD(DisableVertexAttribArray, "glDisableVertexAttribArray");
    LOAD(VertexAttribPointer, "glVertexAttribPointer");
    LOAD(VertexAttrib4f, "glVertexAttrib4f");
    LOAD(GetVertexAttribiv, "glGetVertexAttribiv");
    LOAD(GenBuffers, "glGenBuffers");
    LOAD(DeleteBuffers, "glDeleteBuffers");
    LOAD(BindBuffer, "glBindBuffer");
    LOAD(BufferData, "glBufferData");
    LOAD(BufferSubData, "glBufferSubData");
    LOAD(GenFramebuffers, "glGenFramebuffers");
    LOAD(DeleteFramebuffers, "glDeleteFramebuffers");
    LOAD(BindFramebuffer, "glBindFramebuffer");
    LOAD(FramebufferTexture2D, "glFramebufferTexture2D");
    LOAD(FramebufferRenderbuffer, "glFramebufferRenderbuffer");
    LOAD(CheckFramebufferStatus, "glCheckFramebufferStatus");
    LOAD(GenRenderbuffers, "glGenRenderbuffers");
    LOAD(DeleteRenderbuffers, "glDeleteRenderbuffers");
    LOAD(BindRenderbuffer, "glBindRenderbuffer");
    LOAD(RenderbufferStorage, "glRenderbufferStorage");
    LOAD(GenerateMipmap, "glGenerateMipmap");
    LOAD(ActiveTexture, "glActiveTexture");
    LOAD(BlendFuncSeparate, "glBlendFuncSeparate");
    LOAD(BlendEquationSeparate, "glBlendEquationSeparate");
    LOAD(BlendColor, "glBlendColor");
    LOAD(StencilFuncSeparate, "glStencilFuncSeparate");
    LOAD(StencilOpSeparate, "glStencilOpSeparate");
    LOAD(StencilMaskSeparate, "glStencilMaskSeparate");
    LOAD(BindVertexArray, "glBindVertexArray");
    LOAD(RenderbufferStorageMultisample, "glRenderbufferStorageMultisample");
    LOAD(BlitFramebuffer, "glBlitFramebuffer");
    LOAD(GetActiveUniform, "glGetActiveUniform");
    LOAD(GetActiveAttrib, "glGetActiveAttrib");
    LOAD(GetAttribLocation, "glGetAttribLocation");
    LOAD(GetUniformfv, "glGetUniformfv");
    LOAD(GetUniformiv, "glGetUniformiv");
    LOAD(Uniformuiv[0], "glUniform1uiv");
    LOAD(Uniformuiv[1], "glUniform2uiv");
    LOAD(Uniformuiv[2], "glUniform3uiv");
    LOAD(Uniformuiv[3], "glUniform4uiv");
    LOAD(UniformMatrixNonSquare[0], "glUniformMatrix2x3fv");
    LOAD(UniformMatrixNonSquare[1], "glUniformMatrix2x4fv");
    LOAD(UniformMatrixNonSquare[2], "glUniformMatrix3x2fv");
    LOAD(UniformMatrixNonSquare[3], "glUniformMatrix3x4fv");
    LOAD(UniformMatrixNonSquare[4], "glUniformMatrix4x2fv");
    LOAD(UniformMatrixNonSquare[5], "glUniformMatrix4x3fv");
    LOAD(GenVertexArrays, "glGenVertexArrays");
    LOAD(DeleteVertexArrays, "glDeleteVertexArrays");
    LOAD(VertexAttribDivisor, "glVertexAttribDivisor");
    if (!g.VertexAttribDivisor) LOAD(VertexAttribDivisor, "glVertexAttribDivisorARB");
    LOAD(VertexAttribIPointer, "glVertexAttribIPointer");
    LOAD(VertexAttribI4i, "glVertexAttribI4i");
    LOAD(VertexAttribI4ui, "glVertexAttribI4ui");
    LOAD(DrawArraysInstanced, "glDrawArraysInstanced");
    if (!g.DrawArraysInstanced) LOAD(DrawArraysInstanced, "glDrawArraysInstancedARB");
    LOAD(DrawElementsInstanced, "glDrawElementsInstanced");
    if (!g.DrawElementsInstanced) LOAD(DrawElementsInstanced, "glDrawElementsInstancedARB");
    LOAD(DrawBuffers, "glDrawBuffers");
    if (!g.DrawBuffers) LOAD(DrawBuffers, "glDrawBuffersARB");
    LOAD(TexImage3D, "glTexImage3D");
    LOAD(TexSubImage3D, "glTexSubImage3D");
    LOAD(TexStorage2D, "glTexStorage2D");
    LOAD(TexStorage3D, "glTexStorage3D");
    LOAD(FramebufferTextureLayer, "glFramebufferTextureLayer");
    LOAD(BindBufferBase, "glBindBufferBase");
    LOAD(BindBufferRange, "glBindBufferRange");
    LOAD(GetUniformBlockIndex, "glGetUniformBlockIndex");
    LOAD(UniformBlockBinding, "glUniformBlockBinding");
    LOAD(GetActiveUniformsiv, "glGetActiveUniformsiv");
    LOAD(GetActiveUniformBlockiv, "glGetActiveUniformBlockiv");
    LOAD(GetActiveUniformBlockName, "glGetActiveUniformBlockName");
    LOAD(ClearBufferfv, "glClearBufferfv");
    LOAD(ClearBufferiv, "glClearBufferiv");
    LOAD(ClearBufferuiv, "glClearBufferuiv");
    LOAD(ClearBufferfi, "glClearBufferfi");
    LOAD(CopyBufferSubData, "glCopyBufferSubData");
    LOAD(GetBufferSubData, "glGetBufferSubData");
    LOAD(SampleCoverage, "glSampleCoverage");
    LOAD(CompressedTexImage2D, "glCompressedTexImage2D");
    LOAD(CompressedTexSubImage2D, "glCompressedTexSubImage2D");
    LOAD(ClearTexImage, "glClearTexImage");
    LOAD(GenSamplers, "glGenSamplers");
    LOAD(DeleteSamplers, "glDeleteSamplers");
    LOAD(BindSampler, "glBindSampler");
    LOAD(SamplerParameteri, "glSamplerParameteri");
    LOAD(SamplerParameterf, "glSamplerParameterf");
    LOAD(GenQueries, "glGenQueries");
    LOAD(DeleteQueries, "glDeleteQueries");
    LOAD(BeginQuery, "glBeginQuery");
    LOAD(EndQuery, "glEndQuery");
    LOAD(GetQueryObjectuiv, "glGetQueryObjectuiv");
    if (!g.RenderbufferStorageMultisample) LOAD(RenderbufferStorageMultisample, "glRenderbufferStorageMultisampleEXT");
    if (!g.BlitFramebuffer) LOAD(BlitFramebuffer, "glBlitFramebufferEXT");
    #undef LOAD
    // Older drivers expose the framebuffer object calls only as EXT_framebuffer_object
    if (!g.GenFramebuffers) {
        #define LOAD_EXT(field, name) if (!g.field) g.field = reinterpret_cast<std::remove_reference_t<decltype(g.field)>>(getProc(name))
        LOAD_EXT(GenFramebuffers, "glGenFramebuffersEXT");
        LOAD_EXT(DeleteFramebuffers, "glDeleteFramebuffersEXT");
        LOAD_EXT(BindFramebuffer, "glBindFramebufferEXT");
        LOAD_EXT(FramebufferTexture2D, "glFramebufferTexture2DEXT");
        LOAD_EXT(FramebufferRenderbuffer, "glFramebufferRenderbufferEXT");
        LOAD_EXT(CheckFramebufferStatus, "glCheckFramebufferStatusEXT");
        LOAD_EXT(GenRenderbuffers, "glGenRenderbuffersEXT");
        LOAD_EXT(DeleteRenderbuffers, "glDeleteRenderbuffersEXT");
        LOAD_EXT(BindRenderbuffer, "glBindRenderbufferEXT");
        LOAD_EXT(RenderbufferStorage, "glRenderbufferStorageEXT");
        LOAD_EXT(GenerateMipmap, "glGenerateMipmapEXT");
        #undef LOAD_EXT
    }
    g.loaded = g.CreateShader && g.ShaderSource && g.CompileShader && g.LinkProgram && g.UseProgram &&
               g.GetUniformLocation && g.VertexAttribPointer && g.GenBuffers && g.BufferData &&
               g.GenFramebuffers && g.BindFramebuffer && g.FramebufferTexture2D && g.ActiveTexture &&
               g.GenRenderbuffers && g.RenderbufferStorage && g.FramebufferRenderbuffer;
    return g.loaded;
}

// GL constants that gl.h of GL 1.1 lacks
constexpr GLenum kFramebuffer = 0x8D40;
constexpr GLenum kRenderbuffer = 0x8D41;
constexpr GLenum kColorAttachment0 = 0x8CE0;
constexpr GLenum kDepthAttachment = 0x8D00;
constexpr GLenum kStencilAttachment = 0x8D20;
constexpr GLenum kDepth24Stencil8 = 0x88F0;
constexpr GLenum kDepthComponent24 = 0x81A6;
constexpr GLenum kFramebufferBinding = 0x8CA6;
constexpr GLenum kReadFramebuffer = 0x8CA8;
constexpr GLenum kDrawFramebuffer = 0x8CA9;
constexpr GLenum kReadFramebufferBinding = 0x8CAA;
constexpr GLenum kMaxSamples = 0x8D57;
constexpr GLenum kRenderbufferBinding = 0x8CA7;
constexpr GLenum kFramebufferComplete = 0x8CD5;
constexpr GLenum kCurrentProgram = 0x8B8D;
constexpr GLenum kArrayBufferBinding = 0x8894;
constexpr GLenum kElementArrayBufferBinding = 0x8895;
constexpr GLenum kActiveTexture = 0x84E0;
constexpr GLenum kTextureBindingCubeMap = 0x8514;
constexpr GLenum kVertexArrayBinding = 0x85B5;
constexpr GLenum kVertexProgramPointSize = 0x8642;
constexpr GLenum kPointSprite = 0x8861;
constexpr GLenum kCompileStatus = 0x8B81;
constexpr GLenum kLinkStatus = 0x8B82;
constexpr GLenum kInfoLogLength = 0x8B84;
constexpr GLenum kVertexAttribArrayEnabled = 0x8622;
constexpr GLenum kFront = 0x0404;
constexpr GLenum kBack = 0x0405;
constexpr GLenum kFrontAndBack = 0x0408;
constexpr GLenum kTexture3D = 0x806F;
constexpr GLenum kTexture2DArray = 0x8C1A;
constexpr GLenum kUniformBuffer = 0x8A11;
constexpr GLenum kCopyReadBuffer = 0x8F36;
constexpr GLenum kCopyWriteBuffer = 0x8F37;
constexpr GLenum kTransformFeedbackBuffer = 0x8C8E;
constexpr GLenum kTextureCubeMapSeamless = 0x884F;
constexpr GLenum kFramebufferSrgb = 0x8DB9;
constexpr GLenum kPrimitiveRestartFixedIndex = 0x8D69;
constexpr GLenum kRasterizerDiscard = 0x8C89;
constexpr GLenum kColor = 0x1800, kDepth = 0x1801, kStencil = 0x1802;
constexpr GLenum kBackBuffer = 0x0405;
constexpr int kMaxUnits = 32;
constexpr uint64_t kMaxUpload = uint64_t(1) << 30;  // bytes of one texture level

int32_t asInt(uint32_t v) { return static_cast<int32_t>(v); }

// The host's abilities, once a GL context was current
HostCaps gCaps;
bool gCapsKnown = false;
int gUnits = 8;       // texture units flush() saves, sets and restores
int gFixedUnits = 8;  // units of the fixed-function pipeline (glEnable(GL_TEXTURE_2D))
bool gClearTexImage = false;  // glClearTexImage (GL 4.4 or GL_ARB_clear_texture)

void detectCaps() {
    if (gCapsKnown) return;
    gCapsKnown = true;
    HostCaps c;
    c.fromDriver = true;
    auto text = [](GLenum name) {
        const GLubyte* v = glGetString(name);
        return std::string(v ? reinterpret_cast<const char*>(v) : "");
    };
    int major = 2, minor = 0;
    const std::string version = text(GL_VERSION);
    if (std::sscanf(version.c_str(), "%d.%d", &major, &minor) < 2) { major = 2; minor = 0; }
    c.glVersion = major * 100 + minor * 10;
    c.vendor = text(GL_VENDOR);
    c.renderer = text(GL_RENDERER);
    const std::string extensions = " " + text(GL_EXTENSIONS) + " ";
    auto has = [&](const char* name) { return extensions.find(std::string(" ") + name + " ") != std::string::npos; };
    auto integer = [](GLenum name, int fallback) {
        GLint v = 0;
        glGetIntegerv(name, &v);
        if (glGetError() != GL_NO_ERROR || v <= 0) return fallback;
        return static_cast<int>(v);
    };
    while (glGetError() != GL_NO_ERROR) {}
    const bool gl3 = c.glVersion >= 300, gl33 = c.glVersion >= 330;
    c.vertexArrays = (gl3 || has("GL_ARB_vertex_array_object")) && g.GenVertexArrays && g.BindVertexArray && g.DeleteVertexArrays;
    c.instancing = (gl33 || (has("GL_ARB_instanced_arrays") && (c.glVersion >= 310 || has("GL_ARB_draw_instanced")))) &&
                   g.VertexAttribDivisor && g.DrawArraysInstanced && g.DrawElementsInstanced;
    c.drawBuffers = c.glVersion >= 200 && g.DrawBuffers;
    c.floatTextures = gl3 || (has("GL_ARB_texture_float") && has("GL_ARB_half_float_pixel"));
    c.colorBufferFloat = gl3 || (c.floatTextures && has("GL_ARB_color_buffer_float"));
    c.depthTexture = gl3 || (has("GL_ARB_depth_texture") && has("GL_EXT_packed_depth_stencil"));
    c.shaderTextureLod = has("GL_ARB_shader_texture_lod");
    c.anisotropy = c.glVersion >= 460 || has("GL_EXT_texture_filter_anisotropic");
    c.srgb = c.glVersion >= 210 || has("GL_EXT_texture_sRGB");
    c.blitFramebuffer = (gl3 || has("GL_EXT_framebuffer_blit")) && g.BlitFramebuffer;
    c.s3tc = has("GL_EXT_texture_compression_s3tc") && g.CompressedTexImage2D && g.CompressedTexSubImage2D;
    c.samplers = gl33 && g.GenSamplers && g.DeleteSamplers && g.BindSampler && g.SamplerParameteri && g.SamplerParameterf;
    gClearTexImage = (c.glVersion >= 440 || has("GL_ARB_clear_texture")) && g.ClearTexImage;
    c.webgl2 = gl33 && c.vertexArrays && c.samplers && g.GetBufferSubData && g.CopyBufferSubData && g.GenQueries &&
               g.DeleteQueries && g.BeginQuery && g.EndQuery && g.GetQueryObjectuiv && c.instancing && c.drawBuffers && c.blitFramebuffer &&
               g.TexImage3D && g.TexSubImage3D && g.FramebufferTextureLayer && g.BindBufferBase && g.BindBufferRange &&
               g.GetUniformBlockIndex && g.UniformBlockBinding && g.GetActiveUniformsiv && g.GetActiveUniformBlockiv &&
               g.GetActiveUniformBlockName && g.ClearBufferfv && g.ClearBufferiv && g.ClearBufferuiv && g.ClearBufferfi &&
               g.VertexAttribIPointer && g.Uniformuiv[0] && g.UniformMatrixNonSquare[0] && g.RenderbufferStorageMultisample;
    if (c.anisotropy) {
        GLfloat v = 1;
        glGetFloatv(0x84FF, &v);
        c.maxAnisotropy = glGetError() == GL_NO_ERROR && v >= 1 ? v : 1;
        if (c.maxAnisotropy <= 1) c.anisotropy = false;
    }
    c.maxTextureSize = integer(GL_MAX_TEXTURE_SIZE, 2048);
    c.maxCubeMapSize = integer(0x851C, c.maxTextureSize);
    c.maxRenderbufferSize = integer(0x84E8, c.maxTextureSize);
    c.max3DTextureSize = integer(0x8073, 256);
    c.maxArrayLayers = gl3 ? integer(0x88FF, 256) : 0;
    GLint dims[2] = {0, 0};
    glGetIntegerv(GL_MAX_VIEWPORT_DIMS, dims);
    c.maxViewportDims[0] = dims[0] > 0 ? dims[0] : c.maxTextureSize;
    c.maxViewportDims[1] = dims[1] > 0 ? dims[1] : c.maxTextureSize;
    c.maxVertexAttribs = 16;
    c.maxCombinedTextureUnits = std::min(integer(0x8B4D, 8), kMaxUnits);
    c.maxTextureUnits = std::min({integer(0x8872, 8), 16, c.maxCombinedTextureUnits});
    c.maxVertexTextureUnits = std::min({integer(0x8B4C, 4), 16, c.maxCombinedTextureUnits});
    c.maxVertexUniformVectors = std::min(integer(0x8B4A, 1024) / 4, 4096);
    c.maxFragmentUniformVectors = std::min(integer(0x8B49, 1024) / 4, 4096);
    c.maxVaryingVectors = std::clamp(integer(0x8B4B, 32) / 4, 8, 32);
    c.maxDrawBuffers = c.drawBuffers ? std::min(integer(0x8824, 1), 8) : 1;
    c.maxColorAttachments = c.drawBuffers ? std::min(integer(0x8CDF, 1), 8) : 1;
    c.maxSamples = c.blitFramebuffer && g.RenderbufferStorageMultisample ? std::min(integer(kMaxSamples, 1), 8) : 1;
    if (c.webgl2) {
        c.maxUniformBufferBindings = integer(0x8A2F, 24);
        c.uniformBufferOffsetAlignment = integer(0x8A34, 256);
        c.maxUniformBlockSize = integer(0x8A30, 16384);
        c.maxVertexUniformBlocks = integer(0x8A2B, 12);
        c.maxFragmentUniformBlocks = integer(0x8A2D, 12);
    }
    GLfloat range[2] = {1, 1};
    glGetFloatv(0x846D, range);  // ALIASED_POINT_SIZE_RANGE
    if (glGetError() == GL_NO_ERROR && range[1] >= 1) { c.pointSizeRange[0] = range[0]; c.pointSizeRange[1] = range[1]; }
    glGetFloatv(0x846E, range);  // ALIASED_LINE_WIDTH_RANGE
    if (glGetError() == GL_NO_ERROR && range[1] >= 1) { c.lineWidthRange[0] = range[0]; c.lineWidthRange[1] = range[1]; }
    gFixedUnits = std::min(integer(0x84E2, 8), kMaxUnits);
    gUnits = c.maxCombinedTextureUnits;
    while (glGetError() != GL_NO_ERROR) {}
    gCaps = c;
}

// The browser's GL state around a flush
class SavedGLState {
public:
    SavedGLState() {
        glPushAttrib(GL_ALL_ATTRIB_BITS);
        glPushClientAttrib(GL_CLIENT_ALL_ATTRIB_BITS);
        glGetIntegerv(kCurrentProgram, &program_);
        glGetIntegerv(kArrayBufferBinding, &arrayBuffer_);
        glGetIntegerv(kFramebufferBinding, &framebuffer_);
        readFramebuffer_ = framebuffer_;
        if (g.BlitFramebuffer) glGetIntegerv(kReadFramebufferBinding, &readFramebuffer_);
        glGetIntegerv(kRenderbufferBinding, &renderbuffer_);
        glGetIntegerv(kActiveTexture, &activeTexture_);
        if (g.BindVertexArray) {
            glGetIntegerv(kVertexArrayBinding, &vertexArray_);
            g.BindVertexArray(0);
        }
        // Element buffer binding belongs to the vertex array: read it on VAO 0
        glGetIntegerv(kElementArrayBufferBinding, &elementBuffer_);
        for (int unit = 0; unit < gUnits; ++unit) {
            g.ActiveTexture(GL::TEXTURE0 + unit);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &textures2D_[unit]);
            glGetIntegerv(kTextureBindingCubeMap, &texturesCube_[unit]);
        }
        for (GLuint i = 0; i < 16 && g.GetVertexAttribiv; ++i) {
            g.GetVertexAttribiv(i, kVertexAttribArrayEnabled, &attribEnabled_[i]);
        }
        while (glGetError() != GL_NO_ERROR) {}
    }

    ~SavedGLState() {
        for (int unit = 0; unit < gUnits; ++unit) {
            g.ActiveTexture(GL::TEXTURE0 + unit);
            glBindTexture(GL_TEXTURE_2D, textures2D_[unit]);
            glBindTexture(GL::TEXTURE_CUBE_MAP, texturesCube_[unit]);
            if (gCaps.webgl2) {
                glBindTexture(kTexture3D, 0);
                glBindTexture(kTexture2DArray, 0);
                g.BindSampler(static_cast<GLuint>(unit), 0);
            }
        }
        g.ActiveTexture(activeTexture_);
        // The page's vertex array objects keep their state; the browser draws with VAO 0
        if (g.BindVertexArray) g.BindVertexArray(0);
        for (GLuint i = 0; i < 16; ++i) {
            if (attribEnabled_[i]) g.EnableVertexAttribArray(i);
            else g.DisableVertexAttribArray(i);
            if (gCaps.instancing) g.VertexAttribDivisor(i, 0);
        }
        g.BindBuffer(GL::ELEMENT_ARRAY_BUFFER, elementBuffer_);
        if (g.BindVertexArray) g.BindVertexArray(vertexArray_);
        g.BindBuffer(GL::ARRAY_BUFFER, arrayBuffer_);
        if (gCaps.webgl2) {
            for (GLenum target : {kUniformBuffer, kCopyReadBuffer, kCopyWriteBuffer, kTransformFeedbackBuffer}) g.BindBuffer(target, 0);
            if (gCaps.glVersion >= 430) glDisable(kPrimitiveRestartFixedIndex);
        }
        g.UseProgram(program_);
        g.BindRenderbuffer(kRenderbuffer, renderbuffer_);
        g.BindFramebuffer(kFramebuffer, framebuffer_);
        if (readFramebuffer_ != framebuffer_) g.BindFramebuffer(kReadFramebuffer, readFramebuffer_);
        glPopClientAttrib();
        glPopAttrib();
        while (glGetError() != GL_NO_ERROR) {}
    }

private:
    GLint program_ = 0, arrayBuffer_ = 0, elementBuffer_ = 0, framebuffer_ = 0, readFramebuffer_ = 0, renderbuffer_ = 0;
    GLint activeTexture_ = GL::TEXTURE0, vertexArray_ = 0;
    GLint textures2D_[kMaxUnits] = {}, texturesCube_[kMaxUnits] = {};
    GLint attribEnabled_[16] = {};
};

// Shader text comes from pages and may be long: it is scanned by hand, since
// std::regex recurses once per character it matches

bool isWordChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

size_t skipSpace(const std::string& s, size_t at, bool acrossLines = true) {
    while (at < s.size() && std::isspace(static_cast<unsigned char>(s[at])) && (acrossLines || s[at] != '\n')) ++at;
    return at;
}

/// The word at `at` (empty when there is none), which moves past it
std::string readWord(const std::string& s, size_t& at) {
    const size_t start = at;
    while (at < s.size() && isWordChar(s[at])) ++at;
    return s.substr(start, at - start);
}

bool isPrecision(const std::string& word) { return word == "lowp" || word == "mediump" || word == "highp"; }

/// Calls fn(position after it) for each whole word `word` in `s`
template <typename Fn>
void eachWord(const std::string& s, const std::string& word, Fn fn) {
    for (size_t at = 0; at < s.size();) {
        if (!isWordChar(s[at])) { ++at; continue; }
        const size_t start = at;
        while (at < s.size() && isWordChar(s[at])) ++at;
        if (at - start == word.size() && s.compare(start, word.size(), word) == 0) fn(at);
    }
}

std::string stripComments(const std::string& text) {
    // Every line break as \n and continued lines joined, so that a directive is
    // seen here as the driver would see it
    std::string source;
    source.reserve(text.size());
    size_t joined = 0;  // line breaks taken out, put back at the end of the joined line
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\\' && i + 1 < text.size() && (text[i + 1] == '\n' || text[i + 1] == '\r')) {
            i += text.compare(i + 1, 2, "\r\n") == 0 ? 2 : 1;
            ++joined;
        } else if (text[i] == '\r' || text[i] == '\n') {
            if (text.compare(i, 2, "\r\n") == 0) ++i;
            source.append(joined + 1, '\n');
            joined = 0;
        } else {
            source += text[i];
        }
    }
    std::string out;
    out.reserve(source.size());
    for (size_t i = 0; i < source.size(); ++i) {
        if (source.compare(i, 2, "//") == 0) {
            while (i < source.size() && source[i] != '\n') ++i;
            if (i < source.size()) out += '\n';
        } else if (source.compare(i, 2, "/*") == 0) {
            size_t end = source.find("*/", i + 2);
            // Keep line breaks so line numbers in driver logs still match
            for (size_t j = i; j < std::min(end, source.size()); ++j) {
                if (source[j] == '\n') out += '\n';
            }
            out += ' ';
            if (end == std::string::npos) break;
            i = end + 1;
        } else {
            out += source[i];
        }
    }
    return out;
}

} // namespace

// ==================================================================
// Construction
// ==================================================================

WebGLRenderingContext::WebGLRenderingContext(int width, int height, WebGLContextAttributes attributes, int version)
    : width_(1), height_(1), attributes_(attributes), version_(version == 2 ? 2 : 1) {
    resize(width, height);
    state_.viewport[2] = state_.scissor[2] = width_;
    state_.viewport[3] = state_.scissor[3] = height_;
    state_.caps[GL::DITHER] = true;
    for (auto& value : state_.attribValues) {
        value[0] = value[1] = value[2] = 0;
        value[3] = 1;
    }
}

const HostCaps& WebGLRenderingContext::hostCaps() {
    if (!gCapsKnown && glAvailable() && loadFunctions()) detectCaps();
    return gCaps;
}

WebGLRenderingContext::~WebGLRenderingContext() {
    if (!glAvailable() || !g.loaded) return;
    for (auto& [handle, name] : shaders_) g.DeleteShader(name);
    for (auto& [handle, name] : programs_) g.DeleteProgram(name);
    for (auto& [handle, name] : buffers_) g.DeleteBuffers(1, &name);
    for (auto& [handle, name] : textures_) glDeleteTextures(1, &name);
    for (auto& [handle, name] : framebuffers_) g.DeleteFramebuffers(1, &name);
    for (auto& [handle, name] : renderbuffers_) g.DeleteRenderbuffers(1, &name);
    if (g.DeleteVertexArrays) {
        for (auto& [handle, name] : vertexArrays_) g.DeleteVertexArrays(1, &name);
    }
    if (g.DeleteSamplers) {
        for (auto& [handle, name] : samplers_) g.DeleteSamplers(1, &name);
    }
    if (g.DeleteQueries) {
        for (auto& [handle, name] : queries_) g.DeleteQueries(1, &name);
    }
    if (scratchFbo_) g.DeleteFramebuffers(1, &scratchFbo_);
    releaseDrawingBuffer();
}

bool WebGLRenderingContext::glAvailable() {
#ifdef _WIN32
    return wglGetCurrentContext() != nullptr;
#elif defined(__linux__)
    return glXGetCurrentContext() != nullptr;
#elif defined(__APPLE__)
    return CGLGetCurrentContext() != nullptr;
#else
    return false;
#endif
}

void WebGLRenderingContext::resize(int width, int height) {
    // A canvas of no size still has a drawing buffer (of one pixel), as in other browsers: the
    // page's shaders and textures live on. One the GL can't hold gets a smaller drawing buffer
    // of about its proportions; the page sees that in drawingBufferWidth.
    width = std::max(width, 1);
    height = std::max(height, 1);
    const HostCaps& caps = hostCaps();
    const int limitW = std::min({caps.maxTextureSize, caps.maxRenderbufferSize, caps.maxViewportDims[0]});
    const int limitH = std::min({caps.maxTextureSize, caps.maxRenderbufferSize, caps.maxViewportDims[1]});
    constexpr int64_t kMaxPixels = int64_t(1) << 26;
    while (width > limitW || height > limitH || int64_t(width) * height > kMaxPixels) {
        width = std::max(width / 2, 1);
        height = std::max(height / 2, 1);
    }
    width_ = width;
    height_ = height;
    // Resizing resets the viewport only if the page never set it, but always clears
    needsClear_ = true;
}

void WebGLRenderingContext::record(WebGLCommand command) {
    pendingBytes_ += sizeof(WebGLCommand) + command.data.size() + command.text.size();
    pending_.push_back(std::move(command));
}

WebGLRenderingContext::CompileResult WebGLRenderingContext::shaderResult(uint32_t shader) const {
    auto it = shaderResults_.find(shader);
    return it == shaderResults_.end() ? CompileResult{} : it->second;
}

WebGLRenderingContext::CompileResult WebGLRenderingContext::programResult(uint32_t program) const {
    auto it = programResults_.find(program);
    return it == programResults_.end() ? CompileResult{} : it->second;
}

const WebGLRenderingContext::ProgramReflection& WebGLRenderingContext::programReflection(uint32_t program) const {
    static const ProgramReflection unknown;
    auto it = reflections_.find(program);
    return it == reflections_.end() ? unknown : it->second;
}

// ==================================================================
// GLSL
// ==================================================================

bool WebGLRenderingContext::isES3Shader(const std::string& source) {
    // The directive must be the first thing in the source (comments and spaces aside)
    const std::string body = stripComments(source);
    size_t at = skipSpace(body, 0);
    if (at >= body.size() || body[at] != '#') return false;
    at = skipSpace(body, at + 1, false);
    if (readWord(body, at) != "version") return false;
    at = skipSpace(body, at, false);
    if (readWord(body, at) != "300") return false;
    at = skipSpace(body, at, false);
    return readWord(body, at) == "es";
}

std::string WebGLRenderingContext::translateShader(const std::string& source) {
    const std::string text = stripComments(source);
    const bool es3 = isES3Shader(source);
    // Desktop GLSL has no default precision statements; #version and the ES extension
    // directives go away too (what those of WebGL turn on is core in the desktop version used,
    // or mapped below). What is removed keeps its line breaks, so driver logs still
    // name the page's lines.
    // Desktop preprocessors reserve names that start with GL_ and do not define GL_ES and
    // GL_FRAGMENT_PRECISION_HIGH; ES 1.00 extensions announce themselves with a macro
    // ("#ifdef GL_OES_standard_derivatives"). All of them get other names.
    std::string body;
    body.reserve(text.size() + 64);
    bool lineStart = true;
    for (size_t at = 0; at < text.size();) {
        const char c = text[at];
        if (c == '#' && lineStart) {
            size_t word = skipSpace(text, at + 1, false);
            const std::string directive = readWord(text, word);
            // No extension of the desktop GL is for pages (storage buffers and images would
            // get around the checks of the draw calls)
            const bool drop = directive == "version" || directive == "extension";
            if (drop) {
                while (at < text.size() && text[at] != '\n') ++at;
                continue;
            }
        }
        if (!isWordChar(c)) {
            lineStart = c == '\n' || (lineStart && std::isspace(static_cast<unsigned char>(c)));
            body += c;
            ++at;
            continue;
        }
        lineStart = false;
        const size_t start = at;
        const std::string word = readWord(text, at);
        if (word == "precision") {
            size_t end = skipSpace(text, at);
            const bool qualified = isPrecision(readWord(text, end));
            end = skipSpace(text, end);
            const bool typed = !readWord(text, end).empty();
            end = skipSpace(text, end);
            if (qualified && typed && end < text.size() && text[end] == ';') {
                body.append(static_cast<size_t>(std::count(text.begin() + static_cast<ptrdiff_t>(start),
                                                           text.begin() + static_cast<ptrdiff_t>(end), '\n')), '\n');
                at = end + 1;
                continue;
            }
        }
        if (word == "GL_ES") body += "WEBGL_GL_ES";
        else if (word == "GL_FRAGMENT_PRECISION_HIGH") body += "WEBGL_FRAGMENT_PRECISION_HIGH";
        else if (word == "__VERSION__") body += es3 ? "300" : "100";
        // Limits counted in vectors: desktop GLSL of these versions doesn't have them
        else if (word == "gl_MaxVertexUniformVectors") body += std::to_string(gCaps.maxVertexUniformVectors);
        else if (word == "gl_MaxFragmentUniformVectors") body += std::to_string(gCaps.maxFragmentUniformVectors);
        else if (word == "gl_MaxVaryingVectors" || word == "gl_MaxVertexOutputVectors" || word == "gl_MaxFragmentInputVectors")
            body += std::to_string(gCaps.maxVaryingVectors);
        else if (!es3 && (word == "GL_OES_standard_derivatives" || word == "GL_EXT_frag_depth" || word == "GL_EXT_draw_buffers" ||
                          word == "GL_EXT_shader_texture_lod")) body += "WEB" + word;
        else body += word;
    }
    const std::string common = "#define WEBGL_GL_ES 1\n"
                               "#define WEBGL_FRAGMENT_PRECISION_HIGH 1\n";
    if (es3) {
        // GLSL 3.30 has the precision qualifiers, in/out, layout(location) and uniform blocks
        // except the half-float packing functions. From 3.30 on "#line n" numbers the next line n.
        const bool packing = body.find("x16") != std::string::npos;
        return std::string("#version 330\n") +
               (packing ? "#extension GL_ARB_shading_language_packing : enable\n" : "") + common + "#line 1\n" + body;
    }
    std::string head = "#version 120\n";
    // Only when the shader names them: the directive warns on drivers without the extension
    if (body.find("LodEXT") != std::string::npos || body.find("GradEXT") != std::string::npos) {
        head += "#extension GL_ARB_shader_texture_lod : enable\n"
                "#define texture2DLodEXT texture2DLod\n"
                "#define texture2DProjLodEXT texture2DProjLod\n"
                "#define textureCubeLodEXT textureCubeLod\n"
                "#define texture2DGradEXT texture2DGradARB\n"
                "#define texture2DProjGradEXT texture2DProjGradARB\n"
                "#define textureCubeGradEXT textureCubeGradARB\n";
    }
    if (body.find("gl_FragDepthEXT") != std::string::npos) head += "#define gl_FragDepthEXT gl_FragDepth\n";
    return head + common +
           "#define WEBGL_OES_standard_derivatives 1\n"
           "#define WEBGL_EXT_frag_depth 1\n"
           "#define WEBGL_EXT_draw_buffers 1\n"
           "#define WEBGL_EXT_shader_texture_lod 1\n"
           "#define lowp\n"
           "#define mediump\n"
           "#define highp\n"
           "#line 0\n" + body;
}

namespace {

// A GLSL type name as the enum getActiveUniform reports; 0 for structs
uint32_t glslTypeEnum(const std::string& type) {
    static const std::unordered_map<std::string, uint32_t> types = {
        {"float", 0x1406}, {"vec2", 0x8B50}, {"vec3", 0x8B51}, {"vec4", 0x8B52},
        {"int", 0x1404}, {"ivec2", 0x8B53}, {"ivec3", 0x8B54}, {"ivec4", 0x8B55},
        {"uint", 0x1405}, {"uvec2", 0x8DC6}, {"uvec3", 0x8DC7}, {"uvec4", 0x8DC8},
        {"bool", 0x8B56}, {"bvec2", 0x8B57}, {"bvec3", 0x8B58}, {"bvec4", 0x8B59},
        {"mat2", 0x8B5A}, {"mat3", 0x8B5B}, {"mat4", 0x8B5C},
        {"mat2x3", 0x8B65}, {"mat2x4", 0x8B66}, {"mat3x2", 0x8B67}, {"mat3x4", 0x8B68},
        {"mat4x2", 0x8B69}, {"mat4x3", 0x8B6A},
        {"sampler2D", 0x8B5E}, {"samplerCube", 0x8B60}, {"sampler3D", 0x8B5F}, {"sampler2DShadow", 0x8B62},
        {"sampler2DArray", 0x8DC1}, {"sampler2DArrayShadow", 0x8DC4}, {"samplerCubeShadow", 0x8DC5},
        {"isampler2D", 0x8DCA}, {"isampler3D", 0x8DCB}, {"isamplerCube", 0x8DCC}, {"isampler2DArray", 0x8DCF},
        {"usampler2D", 0x8DD2}, {"usampler3D", 0x8DD3}, {"usamplerCube", 0x8DD4}, {"usampler2DArray", 0x8DD7},
    };
    auto it = types.find(type);
    return it == types.end() ? 0 : it->second;
}

} // namespace

std::vector<WebGLRenderingContext::Declaration> WebGLRenderingContext::declarations(const std::string& source,
                                                                                    const std::string& qualifier) {
    std::vector<Declaration> out;
    const std::string body = stripComments(source);
    // qualifier [precision] type name[[n]][, name[[n]]] ; — a function parameter
    // ("in vec3 v)") never matches: the list may not hold parentheses
    eachWord(body, qualifier, [&](size_t at) {
        at = skipSpace(body, at);
        std::string typeName = readWord(body, at);
        if (isPrecision(typeName)) {
            at = skipSpace(body, at);
            typeName = readWord(body, at);
        }
        const size_t from = skipSpace(body, at);
        const size_t end = body.find_first_of(";{}()", from);
        if (typeName.empty() || from == at || end == std::string::npos || end == from || body[end] != ';') return;
        const uint32_t type = glslTypeEnum(typeName);
        const std::string list = body.substr(from, end - from);
        size_t start = 0;
        while (start <= list.size()) {
            size_t comma = list.find(',', start);
            std::string item = list.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
            size_t a = 0;
            while (a < item.size() && std::isspace(static_cast<unsigned char>(item[a]))) ++a;
            size_t b = a;
            while (b < item.size() && (std::isalnum(static_cast<unsigned char>(item[b])) || item[b] == '_')) ++b;
            const std::string name = item.substr(a, b - a);
            const bool seen = std::any_of(out.begin(), out.end(), [&](const Declaration& d) { return d.name == name; });
            if (b > a && !seen) {
                Declaration d;
                d.name = name;
                d.type = type;
                size_t bracket = item.find('[', b);
                if (bracket != std::string::npos) {
                    d.array = true;
                    d.size = std::max(std::atoi(item.c_str() + bracket + 1), 1);
                }
                out.push_back(std::move(d));
            }
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
    });
    return out;
}

std::vector<std::string> WebGLRenderingContext::declaredNames(const std::string& source, const std::string& qualifier) {
    std::vector<std::string> names;
    for (const Declaration& d : declarations(source, qualifier)) names.push_back(d.name);
    return names;
}

std::vector<std::string> WebGLRenderingContext::declaredBlocks(const std::string& source) {
    std::vector<std::string> names;
    const std::string body = stripComments(source);
    eachWord(body, "uniform", [&](size_t at) {
        at = skipSpace(body, at);
        const std::string name = readWord(body, at);
        at = skipSpace(body, at);
        if (name.empty() || at >= body.size() || body[at] != '{') return;
        if (std::find(names.begin(), names.end(), name) == names.end()) names.push_back(name);
    });
    return names;
}

// ==================================================================
// Formats
// ==================================================================

void WebGLRenderingContext::desktopTexFormat(uint32_t& internalformat, uint32_t& format, uint32_t& type) {
    constexpr uint32_t kFloat = 0x1406, kHalfFloatOES = 0x8D61, kHalfFloat = 0x140B;
    if (type == kHalfFloatOES) type = kHalfFloat;
    // EXT_sRGB: SRGB_EXT and SRGB_ALPHA_EXT are both the format and the internal format
    if (format == 0x8C40) format = GL::RGB;
    if (format == 0x8C42) format = GL::RGBA;
    switch (internalformat) {
        case 0x8C40: internalformat = 0x8C41; return;  // SRGB8
        case 0x8C42: internalformat = 0x8C43; return;  // SRGB8_ALPHA8
        case 0x1902:  // DEPTH_COMPONENT
            internalformat = type == GL::UNSIGNED_SHORT ? 0x81A5 : type == kFloat ? 0x8CAC : 0x81A6;
            return;
        case 0x84F9: internalformat = 0x88F0; return;  // DEPTH_STENCIL -> DEPTH24_STENCIL8
        default: break;
    }
    if (type != kFloat && type != kHalfFloat) return;
    const bool half = type == kHalfFloat;
    switch (internalformat) {  // unsized, as WebGL 1 passes them
        case GL::RGBA: internalformat = half ? 0x881A : 0x8814; break;       // RGBA16F / RGBA32F
        case GL::RGB: internalformat = half ? 0x881B : 0x8815; break;        // RGB16F / RGB32F
        case GL::ALPHA: internalformat = half ? 0x881C : 0x8816; break;      // ALPHA16F_ARB / ALPHA32F_ARB
        case GL::LUMINANCE: internalformat = half ? 0x881E : 0x8818; break;  // LUMINANCE16F_ARB / 32F
        case 0x190A: internalformat = half ? 0x881F : 0x8819; break;         // LUMINANCE_ALPHA16F_ARB / 32F
        default: break;
    }
}

uint32_t WebGLRenderingContext::desktopRenderbufferFormat(uint32_t internalformat) {
    switch (internalformat) {
        case 0x84F9: return 0x88F0;  // DEPTH_STENCIL -> DEPTH24_STENCIL8
        case 0x8D62: return 0x8051;  // RGB565 -> RGB8
        case 0x8C43: return 0x8C43;  // SRGB8_ALPHA8
        default: return internalformat;
    }
}

size_t WebGLRenderingContext::bytesPerPixel(uint32_t format, uint32_t type) {
    switch (type) {
        case 0x8033: case 0x8034: case 0x8363: return 2;          // 4_4_4_4, 5_5_5_1, 5_6_5
        case 0x8368: case 0x8C3B: case 0x8C3E: case 0x84FA: return 4;  // 2_10_10_10_REV, 10F_11F_11F_REV, 5_9_9_9_REV, 24_8
        case 0x8DAD: return 8;                                    // FLOAT_32_UNSIGNED_INT_24_8_REV
        default: break;
    }
    size_t channels = 0;
    switch (format) {
        case GL::RGBA: case 0x8D99: case 0x8C42: channels = 4; break;             // RGBA, RGBA_INTEGER, SRGB_ALPHA_EXT
        case GL::RGB: case 0x8D98: case 0x8C40: channels = 3; break;              // RGB, RGB_INTEGER, SRGB_EXT
        case 0x190A: case 0x8227: case 0x8228: channels = 2; break;               // LUMINANCE_ALPHA, RG, RG_INTEGER
        case GL::LUMINANCE: case GL::ALPHA: case 0x1903: case 0x8D94: case 0x1902: channels = 1; break;  // ..., RED, RED_INTEGER, DEPTH_COMPONENT
        default: return 0;
    }
    size_t size = 0;
    switch (type) {
        case 0x1400: case 0x1401: size = 1; break;                 // BYTE, UNSIGNED_BYTE
        case 0x1402: case 0x1403: case 0x140B: case 0x8D61: size = 2; break;  // SHORT, UNSIGNED_SHORT, HALF_FLOAT(_OES)
        case 0x1404: case 0x1405: case 0x1406: size = 4; break;    // INT, UNSIGNED_INT, FLOAT
        default: return 0;
    }
    return channels * size;
}

// ==================================================================
// Drawing buffer
// ==================================================================

void WebGLRenderingContext::releaseDrawingBuffer() {
    if (fbo_) g.DeleteFramebuffers(1, &fbo_);
    if (msFbo_) g.DeleteFramebuffers(1, &msFbo_);
    if (msColor_) g.DeleteRenderbuffers(1, &msColor_);
    if (depthStencil_) g.DeleteRenderbuffers(1, &depthStencil_);
    if (colorTexture_) glDeleteTextures(1, &colorTexture_);
    fbo_ = msFbo_ = msColor_ = depthStencil_ = colorTexture_ = 0;
    bufferWidth_ = bufferHeight_ = 0;
}

void WebGLRenderingContext::ensureDrawingBuffer() {
    if (fbo_ && bufferWidth_ == width_ && bufferHeight_ == height_) return;
    releaseDrawingBuffer();

    glGenTextures(1, &colorTexture_);
    g.ActiveTexture(GL::TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, colorTexture_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, attributes_.alpha ? GL_RGBA8 : GL_RGB8, width_, height_, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, nullptr);

    g.GenFramebuffers(1, &fbo_);
    g.BindFramebuffer(kFramebuffer, fbo_);
    g.FramebufferTexture2D(kFramebuffer, kColorAttachment0, GL_TEXTURE_2D, colorTexture_, 0);

    // antialias: draw into a 4x multisampled framebuffer, resolved into the texture after each flush
    GLint samples = 0;
    if (attributes_.antialias && g.RenderbufferStorageMultisample && g.BlitFramebuffer) {
        glGetIntegerv(kMaxSamples, &samples);
        samples = std::min(samples, 4);
    }
    auto storage = [&](GLenum format) {
        if (samples > 1) g.RenderbufferStorageMultisample(kRenderbuffer, samples, format, width_, height_);
        else g.RenderbufferStorage(kRenderbuffer, format, width_, height_);
    };
    if (samples > 1) {
        g.GenRenderbuffers(1, &msColor_);
        g.BindRenderbuffer(kRenderbuffer, msColor_);
        storage(attributes_.alpha ? GL_RGBA8 : GL_RGB8);
        g.GenFramebuffers(1, &msFbo_);
        g.BindFramebuffer(kFramebuffer, msFbo_);
        g.FramebufferRenderbuffer(kFramebuffer, kColorAttachment0, kRenderbuffer, msColor_);
    }
    if (attributes_.depth || attributes_.stencil) {
        g.GenRenderbuffers(1, &depthStencil_);
        g.BindRenderbuffer(kRenderbuffer, depthStencil_);
        storage(attributes_.stencil ? kDepth24Stencil8 : kDepthComponent24);
        g.FramebufferRenderbuffer(kFramebuffer, kDepthAttachment, kRenderbuffer, depthStencil_);
        if (attributes_.stencil) {
            g.FramebufferRenderbuffer(kFramebuffer, kStencilAttachment, kRenderbuffer, depthStencil_);
        }
    }
    if (g.CheckFramebufferStatus && g.CheckFramebufferStatus(kFramebuffer) != kFramebufferComplete) {
        std::cerr << "[WebGL] drawing buffer " << width_ << "x" << height_ << " is incomplete" << std::endl;
    }
    bufferWidth_ = width_;
    bufferHeight_ = height_;
    needsClear_ = true;
}

// Transparent black, depth 1, stencil 0, whatever masks and scissor the page set
void WebGLRenderingContext::clearDrawingBuffer() {
    glDisable(GL_SCISSOR_TEST);
    if (gCaps.webgl2) glDisable(kRasterizerDiscard);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_TRUE);
    glStencilMask(0xFFFFFFFF);
    glClearColor(0, 0, 0, 0);
    glClearDepth(1);
    glClearStencil(0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
}

// ==================================================================
// Replay
// ==================================================================

uint32_t WebGLRenderingContext::glName(const std::unordered_map<uint32_t, uint32_t>& names, uint32_t handle) const {
    auto it = names.find(handle);
    return it == names.end() ? 0 : it->second;
}

int WebGLRenderingContext::uniformLocation(uint32_t program, const std::string& name) {
    auto key = std::make_pair(program, name);
    auto it = uniformLocations_.find(key);
    if (it != uniformLocations_.end()) return it->second;
    GLuint id = glName(programs_, program);
    int location = id ? g.GetUniformLocation(id, name.c_str()) : -1;
    uniformLocations_[key] = location;
    return location;
}

// The GL framebuffer a WebGL binding stands for: the page's own, or the drawing
// buffer (its resolved texture for reading, its multisampled buffer for drawing)
uint32_t WebGLRenderingContext::framebufferName(uint32_t handle, bool forRead) const {
    if (handle) {
        const uint32_t name = glName(framebuffers_, handle);
        if (name) return name;
    }
    return forRead || !msFbo_ ? fbo_ : msFbo_;
}

void WebGLRenderingContext::bindFramebuffers() {
    const GLuint draw = framebufferName(state_.drawFramebuffer, false);
    const GLuint read = framebufferName(state_.readFramebuffer, true);
    if (gCaps.blitFramebuffer) {
        g.BindFramebuffer(kDrawFramebuffer, draw);
        g.BindFramebuffer(kReadFramebuffer, read);
    } else {
        g.BindFramebuffer(kFramebuffer, draw);
    }
}

// The multisampled drawing buffer's samples into the texture that is read and composited
void WebGLRenderingContext::resolveDrawingBuffer() {
    if (!msFbo_ || !g.BlitFramebuffer) return;
    glDisable(GL_SCISSOR_TEST);
    g.BindFramebuffer(kReadFramebuffer, msFbo_);
    g.BindFramebuffer(kDrawFramebuffer, fbo_);
    g.BlitFramebuffer(0, 0, bufferWidth_, bufferHeight_, 0, 0, bufferWidth_, bufferHeight_, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    auto scissor = state_.caps.find(GL::SCISSOR_TEST);
    if (scissor != state_.caps.end() && scissor->second) glEnable(GL_SCISSOR_TEST);
    bindFramebuffers();
}

// Before something reads the framebuffer bound for reading
void WebGLRenderingContext::bindReadSource() {
    if (!state_.readFramebuffer || !glName(framebuffers_, state_.readFramebuffer)) resolveDrawingBuffer();
}

// Before something draws or clears: a drawing buffer that was composited starts
// again from transparent black (unless preserveDrawingBuffer)
void WebGLRenderingContext::beforeDraw() {
    if (!implicitClearPending_) return;
    if (state_.drawFramebuffer && glName(framebuffers_, state_.drawFramebuffer)) return;
    implicitClearPending_ = false;
    clearDrawingBuffer();
    restoreClearState();
}

// The page's state after clearDrawingBuffer() or clearRenderbuffer()
void WebGLRenderingContext::restoreClearState() {
    const State& s = state_;
    auto on = [&](uint32_t cap) {
        auto it = s.caps.find(cap);
        return it != s.caps.end() && it->second;
    };
    if (on(GL::SCISSOR_TEST)) glEnable(GL_SCISSOR_TEST);
    if (gCaps.webgl2 && on(kRasterizerDiscard)) glEnable(kRasterizerDiscard);
    glColorMask(s.colorMask[0], s.colorMask[1], s.colorMask[2], s.colorMask[3]);
    glDepthMask(s.depthMask);
    for (int face = 0; face < 2; ++face) {
        if (g.StencilMaskSeparate) g.StencilMaskSeparate(face == 0 ? kFront : kBack, s.stencilMask[face]);
    }
    glClearColor(s.clearColor[0], s.clearColor[1], s.clearColor[2], s.clearColor[3]);
    glClearDepth(s.clearDepth);
    glClearStencil(s.clearStencil);
}

namespace {

int64_t attribTypeBytes(uint32_t type) {
    switch (type) {
        case 0x1400: case 0x1401: return 1;               // BYTE, UNSIGNED_BYTE
        case 0x1402: case 0x1403: case 0x140B: return 2;  // SHORT, UNSIGNED_SHORT, HALF_FLOAT
        default: return 4;                                // INT, UNSIGNED_INT, FLOAT, FIXED
    }
}

// The texImage format and type that go with a sized internal format (for storage
// allocated level by level where the driver has no glTexStorage)
void baseFormatOf(uint32_t internalformat, uint32_t& format, uint32_t& type) {
    format = GL::RGBA;
    type = GL::UNSIGNED_BYTE;
    switch (internalformat) {
        case 0x81A5: case 0x81A6: format = 0x1902; type = GL::UNSIGNED_INT; return;  // DEPTH_COMPONENT16/24
        case 0x8CAC: format = 0x1902; type = GL::FLOAT; return;                      // DEPTH_COMPONENT32F
        case 0x88F0: format = 0x84F9; type = 0x84FA; return;                         // DEPTH24_STENCIL8
        case 0x8CAD: format = 0x84F9; type = 0x8DAD; return;                         // DEPTH32F_STENCIL8
        // Integer formats take *_INTEGER data
        case 0x8D7C: case 0x8D76: case 0x8D70: format = 0x8D99; type = GL::UNSIGNED_INT; return;  // RGBA8UI/16UI/32UI
        case 0x8D8E: case 0x8D88: case 0x8D82: format = 0x8D99; type = 0x1404; return;            // RGBA8I/16I/32I
        case 0x8D7D: case 0x8D77: case 0x8D71: format = 0x8D98; type = GL::UNSIGNED_INT; return;  // RGB8UI/16UI/32UI
        case 0x8D8F: case 0x8D89: case 0x8D83: format = 0x8D98; type = 0x1404; return;            // RGB8I/16I/32I
        case 0x8238: case 0x823A: case 0x823C: format = 0x8228; type = GL::UNSIGNED_INT; return;  // RG8UI/16UI/32UI
        case 0x8237: case 0x8239: case 0x823B: format = 0x8228; type = 0x1404; return;            // RG8I/16I/32I
        case 0x8232: case 0x8234: case 0x8236: format = 0x8D94; type = GL::UNSIGNED_INT; return;  // R8UI/16UI/32UI
        case 0x8231: case 0x8233: case 0x8235: format = 0x8D94; type = 0x1404; return;            // R8I/16I/32I
        case 0x906F: format = 0x8D99; type = GL::UNSIGNED_INT; return;                            // RGB10_A2UI
        default: return;
    }
}

} // namespace

// New renderbuffer storage holds whatever was in that memory: the page must see zeros
void WebGLRenderingContext::clearRenderbuffer(uint32_t name, uint32_t internalformat) {
    const bool depth = internalformat == 0x81A5 || internalformat == 0x81A6 || internalformat == 0x8CAC;
    const bool stencil = internalformat == 0x8D48;
    const bool both = internalformat == 0x88F0 || internalformat == 0x8CAD;
    const bool color = !depth && !stencil && !both;
    if (!scratchFbo_) g.GenFramebuffers(1, &scratchFbo_);
    g.BindFramebuffer(kFramebuffer, scratchFbo_);
    if (color) g.FramebufferRenderbuffer(kFramebuffer, kColorAttachment0, kRenderbuffer, name);
    if (depth || both) g.FramebufferRenderbuffer(kFramebuffer, kDepthAttachment, kRenderbuffer, name);
    if (stencil || both) g.FramebufferRenderbuffer(kFramebuffer, kStencilAttachment, kRenderbuffer, name);
    glDrawBuffer(color ? kColorAttachment0 : GL_NONE);
    glReadBuffer(color ? kColorAttachment0 : GL_NONE);
    uint32_t format = 0, type = 0;
    baseFormatOf(internalformat, format, type);
    const bool integer = format == 0x8D99 || format == 0x8D98 || format == 0x8228 || format == 0x8D94;
    clearDrawingBuffer();  // sets the masks and clears what is not an integer format
    if (integer && gCaps.webgl2) {
        const GLint zeros[4] = {0, 0, 0, 0};
        const GLuint unsignedZeros[4] = {0, 0, 0, 0};
        if (type == GL::UNSIGNED_INT) g.ClearBufferuiv(kColor, 0, unsignedZeros);
        else g.ClearBufferiv(kColor, 0, zeros);
    }
    for (GLenum attachment : {kColorAttachment0, kDepthAttachment, kStencilAttachment}) {
        g.FramebufferRenderbuffer(kFramebuffer, attachment, kRenderbuffer, 0);
    }
    restoreClearState();
    bindFramebuffers();
}

// The handle of the buffer bound to `target`
uint32_t WebGLRenderingContext::boundBuffer(uint32_t target) {
    if (target == GL::ARRAY_BUFFER) return state_.arrayBuffer;
    if (target == GL::ELEMENT_ARRAY_BUFFER) return state_.vao().elementBuffer;
    auto it = state_.otherBuffers.find(target);
    return it == state_.otherBuffers.end() ? 0 : it->second;
}

int64_t WebGLRenderingContext::maxIndex(const uint8_t* indices, uint32_t type, size_t count, bool restart) {
    int64_t highest = -1;
    auto scan = [&](auto sample) {
        using T = decltype(sample);
        for (size_t i = 0; i < count; ++i) {
            T v;
            std::memcpy(&v, indices + i * sizeof(T), sizeof(T));
            if (restart && v == static_cast<T>(~T(0))) continue;
            if (static_cast<int64_t>(v) > highest) highest = static_cast<int64_t>(v);
        }
    };
    if (type == GL::UNSIGNED_INT) scan(uint32_t(0));
    else if (type == GL::UNSIGNED_SHORT) scan(uint16_t(0));
    else scan(uint8_t(0));
    return highest;
}

// maxIndex() of a range of the bound element array buffer, which the caller checked to lie inside it
int64_t WebGLRenderingContext::maxBoundIndex(uint32_t buffer, uint32_t type, uint32_t offset, uint32_t count) {
    IndexData& data = indexData_[buffer];
    const size_t size = bufferSizes_[buffer];
    if (data.bytes.size() != size) {
        // Filled through another binding (COPY_WRITE_BUFFER, ...): read it back once
        data.bytes.assign(size, 0xFF);
        data.highest.clear();
        if (g.GetBufferSubData && size) {
            g.GetBufferSubData(GL::ELEMENT_ARRAY_BUFFER, 0, static_cast<ptrdiff_t>(size), data.bytes.data());
        }
    }
    const auto key = std::make_tuple(type, offset, count);
    auto it = data.highest.find(key);
    if (it != data.highest.end()) return it->second;
    if (data.highest.size() > 256) data.highest.clear();
    // Only a GL that restarts at the type's largest value (4.3) may be left to skip it
    const bool restart = version_ == 2 && gCaps.glVersion >= 430;
    return data.highest[key] = maxIndex(data.bytes.data() + offset, type, count, restart);
}

// Whether a draw call may run: a program is in use, every enabled attribute array
// has a buffer (GL would read client memory at the "offset" otherwise), the
// arrays the program reads hold `vertices` vertices (`instances` for instanced ones)
// and its uniform blocks have buffers as large as the blocks
bool WebGLRenderingContext::canDraw(int64_t vertices, int64_t instances) {
    State& s = state_;
    // Not linked, or its last link failed: GL would go on with an executable that
    // nothing is known about
    auto reflection = reflections_.find(s.program);
    if (!s.program || !glName(programs_, s.program) || reflection == reflections_.end()) return false;
    auto mask = attribMasks_.find(s.program);
    const uint32_t used = mask == attribMasks_.end() ? 0xFFFFu : mask->second;
    const VertexArrayState& vao = s.vao();
    for (uint32_t i = 0; i < 16; ++i) {
        const AttribState& a = vao.attribs[i];
        if (!a.enabled) continue;
        auto size = bufferSizes_.find(a.buffer);
        if (!a.buffer || !glName(buffers_, a.buffer) || size == bufferSizes_.end()) return false;
        if (!(used & (1u << i))) continue;
        const int64_t element = a.type == 0x8368 || a.type == 0x8D9F ? 4 : a.size * attribTypeBytes(a.type);
        const int64_t stride = a.stride ? a.stride : element;
        const int64_t count = a.divisor ? (instances + a.divisor - 1) / a.divisor : vertices;
        if (count <= 0) continue;  // nothing to read
        if (static_cast<int64_t>(a.offset) + stride * (count - 1) + element > static_cast<int64_t>(size->second)) return false;
    }
    if (!reflection->second.blocks.empty()) {
        const std::vector<uint32_t>& bindings = blockBindings_[s.program];
        const std::vector<UniformBlockInfo>& blocks = reflection->second.blocks;
        for (size_t b = 0; b < blocks.size(); ++b) {
            auto range = s.uniformBuffers.find(b < bindings.size() ? bindings[b] : 0);
            if (range == s.uniformBuffers.end()) return false;
            auto size = bufferSizes_.find(range->second.buffer);
            if (size == bufferSizes_.end() || range->second.offset > size->second) return false;
            size_t available = size->second - range->second.offset;
            if (range->second.size) available = std::min<size_t>(available, range->second.size);
            if (available < static_cast<size_t>(std::max(blocks[b].dataSize, 0))) return false;
        }
    }
    return true;
}

void WebGLRenderingContext::applyVertexArray(const VertexArrayState& vao) {
    for (GLuint i = 0; i < 16; ++i) {
        const AttribState& a = vao.attribs[i];
        const GLuint buffer = glName(buffers_, a.buffer);
        if (buffer) {
            // Also when the array is disabled: the page may enable it later in this flush
            g.BindBuffer(GL::ARRAY_BUFFER, buffer);
            const void* offset = reinterpret_cast<const void*>(static_cast<uintptr_t>(a.offset));
            if (a.integer && g.VertexAttribIPointer) g.VertexAttribIPointer(i, a.size, a.type, a.stride, offset);
            else g.VertexAttribPointer(i, a.size, a.type, a.normalized, a.stride, offset);
        }
        if (a.enabled && buffer) g.EnableVertexAttribArray(i);
        else g.DisableVertexAttribArray(i);
        if (gCaps.instancing) g.VertexAttribDivisor(i, a.divisor);
    }
    g.BindBuffer(GL::ELEMENT_ARRAY_BUFFER, glName(buffers_, vao.elementBuffer));
}

void WebGLRenderingContext::applyState() {
    State& s = state_;
    g.UseProgram(glName(programs_, s.program));
    // The default vertex array is GL's VAO 0, which the browser draws with too: it is
    // set again on every flush. The page's vertex array objects are GL objects.
    if (g.BindVertexArray) g.BindVertexArray(0);
    for (GLuint i = 0; i < 16; ++i) {
        const float* v = s.attribValues[i];
        if (g.VertexAttrib4f) g.VertexAttrib4f(i, v[0], v[1], v[2], v[3]);
    }
    applyVertexArray(s.defaultVertexArray);
    if (s.vertexArray && gCaps.vertexArrays) {
        const GLuint name = glName(vertexArrays_, s.vertexArray);
        if (name) g.BindVertexArray(name);
    }
    g.BindBuffer(GL::ARRAY_BUFFER, glName(buffers_, s.arrayBuffer));
    if (gCaps.webgl2) {
        for (const auto& [index, range] : s.uniformBuffers) {
            const GLuint name = glName(buffers_, range.buffer);
            if (name && range.size) g.BindBufferRange(kUniformBuffer, index, name, range.offset, range.size);
            else g.BindBufferBase(kUniformBuffer, index, name);
        }
        for (const auto& [target, handle] : s.otherBuffers) {
            if (target == kUniformBuffer || target == kCopyReadBuffer || target == kCopyWriteBuffer ||
                target == kTransformFeedbackBuffer) {
                g.BindBuffer(target, glName(buffers_, handle));
            }
        }
    }
    for (int unit = 0; unit < gUnits; ++unit) {
        g.ActiveTexture(GL::TEXTURE0 + unit);
        auto bound = [&](const std::map<uint32_t, uint32_t>& bindings) {
            auto it = bindings.find(static_cast<uint32_t>(unit));
            return it == bindings.end() ? 0u : glName(textures_, it->second);
        };
        glBindTexture(GL_TEXTURE_2D, bound(s.textures2D));
        glBindTexture(GL::TEXTURE_CUBE_MAP, bound(s.texturesCube));
        if (gCaps.webgl2) {
            glBindTexture(kTexture3D, bound(s.textures3D));
            glBindTexture(kTexture2DArray, bound(s.textures2DArray));
            auto sampler = s.samplers.find(static_cast<uint32_t>(unit));
            g.BindSampler(static_cast<GLuint>(unit), sampler == s.samplers.end() ? 0 : glName(samplers_, sampler->second));
        }
        if (unit < gFixedUnits) glDisable(GL_TEXTURE_2D);
    }
    g.ActiveTexture(GL::TEXTURE0 + s.activeTexture);

    bindFramebuffers();
    g.BindRenderbuffer(kRenderbuffer, glName(renderbuffers_, s.renderbuffer));

    glViewport(s.viewport[0], s.viewport[1], s.viewport[2], s.viewport[3]);
    glScissor(s.scissor[0], s.scissor[1], s.scissor[2], s.scissor[3]);
    glClearColor(s.clearColor[0], s.clearColor[1], s.clearColor[2], s.clearColor[3]);
    glClearDepth(s.clearDepth);
    glClearStencil(s.clearStencil);
    // Fixed-function parts of the browser's pipeline that would still act on a program's output
    for (GLenum cap : {GLenum(GL_ALPHA_TEST), GLenum(GL_COLOR_LOGIC_OP), GLenum(GL_LIGHTING), GLenum(GL_FOG),
                       GLenum(GL_LINE_SMOOTH), GLenum(GL_POLYGON_SMOOTH)}) {
        glDisable(cap);
    }
    glEnable(kVertexProgramPointSize);
    glEnable(kPointSprite);
    // As GL ES: cube maps filter across faces, and a framebuffer with an sRGB
    // attachment is written encoded (the drawing buffer is not one)
    if (gCaps.glVersion >= 320) glEnable(kTextureCubeMapSeamless);
    if (gCaps.glVersion >= 300) glEnable(kFramebufferSrgb);
    if (version_ == 2 && gCaps.glVersion >= 430) glEnable(kPrimitiveRestartFixedIndex);
    for (GLenum cap : {GL::BLEND, GL::CULL_FACE, GL::DEPTH_TEST, GL::DITHER, GL::POLYGON_OFFSET_FILL,
                       GL::SAMPLE_ALPHA_TO_COVERAGE, GL::SAMPLE_COVERAGE, GL::SCISSOR_TEST, GL::STENCIL_TEST}) {
        auto it = s.caps.find(cap);
        if (it != s.caps.end() && it->second) glEnable(cap);
        else glDisable(cap);
    }
    if (gCaps.webgl2) {
        auto it = s.caps.find(0x8C89);  // RASTERIZER_DISCARD
        if (it != s.caps.end() && it->second) glEnable(0x8C89);
        else glDisable(0x8C89);
    }
    if (g.BlendFuncSeparate) g.BlendFuncSeparate(s.blend[0], s.blend[1], s.blend[2], s.blend[3]);
    if (g.BlendEquationSeparate) g.BlendEquationSeparate(s.blendEquation[0], s.blendEquation[1]);
    if (g.BlendColor) g.BlendColor(s.blendColor[0], s.blendColor[1], s.blendColor[2], s.blendColor[3]);
    glDepthFunc(s.depthFunc);
    glDepthMask(s.depthMask);
    glDepthRange(s.depthRange[0], s.depthRange[1]);
    glColorMask(s.colorMask[0], s.colorMask[1], s.colorMask[2], s.colorMask[3]);
    for (int face = 0; face < 2; ++face) {
        GLenum f = face == 0 ? kFront : kBack;
        if (g.StencilFuncSeparate) g.StencilFuncSeparate(f, s.stencilFunc[face][0], asInt(s.stencilFunc[face][1]), s.stencilFunc[face][2]);
        if (g.StencilOpSeparate) g.StencilOpSeparate(f, s.stencilOp[face][0], s.stencilOp[face][1], s.stencilOp[face][2]);
        if (g.StencilMaskSeparate) g.StencilMaskSeparate(f, s.stencilMask[face]);
    }
    glCullFace(s.cullFace);
    glFrontFace(s.frontFace);
    glLineWidth(s.lineWidth);
    glPolygonOffset(s.polygonOffset[0], s.polygonOffset[1]);
    if (g.SampleCoverage) g.SampleCoverage(s.sampleCoverage, s.sampleCoverageInvert ? GL_TRUE : GL_FALSE);
    // What the page uploads and reads arrives tightly packed (the bindings applied its parameters)
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    if (gCaps.webgl2) {
        glPixelStorei(0x806E, 0);  // UNPACK_IMAGE_HEIGHT
        glPixelStorei(0x806D, 0);  // UNPACK_SKIP_IMAGES
    }
    while (glGetError() != GL_NO_ERROR) {}
}

bool WebGLRenderingContext::flush() {
    if (!glAvailable() || !loadFunctions()) return false;
    detectCaps();
    const bool hasCommands = !pending_.empty();
    if (!hasCommands && !needsClear_ && fbo_ && bufferWidth_ == width_ && bufferHeight_ == height_) return true;

    SavedGLState saved;
    ensureDrawingBuffer();
    if (needsClear_) {
        g.BindFramebuffer(kFramebuffer, msFbo_ ? msFbo_ : fbo_);
        clearDrawingBuffer();
        needsClear_ = false;
        implicitClearPending_ = false;
    }
    if (presented_ && hasCommands) {
        // What was composited is gone at the page's next drawing, not before
        if (!attributes_.preserveDrawingBuffer) implicitClearPending_ = true;
        presented_ = false;
    }
    applyState();

    std::vector<WebGLCommand> commands;
    commands.swap(pending_);
    pendingBytes_ = 0;
    for (const WebGLCommand& command : commands) execute(command);
    // GL keeps an error until it is asked for it: this is the first one of the replay
    noteError(glGetError());
    while (glGetError() != GL_NO_ERROR) {}

    // The samples into the texture the browser composites and readPixels reads
    resolveDrawingBuffer();
    return true;
}

bool WebGLRenderingContext::readPixels(int x, int y, int width, int height, uint8_t* rgba) {
    if (!flush() || !fbo_) return false;
    SavedGLState saved;
    g.BindFramebuffer(kFramebuffer, fbo_);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    glPixelStorei(GL_PACK_SKIP_ROWS, 0);
    glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
    glReadPixels(x, y, width, height, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    return true;
}

bool WebGLRenderingContext::readPixels(int x, int y, int width, int height, uint32_t format, uint32_t type, void* out) {
    if (!flush() || !fbo_) return false;
    SavedGLState saved;
    const GLuint read = framebufferName(state_.readFramebuffer, true);
    g.BindFramebuffer(gCaps.blitFramebuffer ? kReadFramebuffer : kFramebuffer, read);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    glPixelStorei(GL_PACK_SKIP_ROWS, 0);
    glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
    while (glGetError() != GL_NO_ERROR) {}
    glReadPixels(x, y, width, height, format, type == 0x8D61 ? 0x140B : type, out);
    const GLenum error = glGetError();
    noteError(error);
    return error == GL_NO_ERROR;
}

uint32_t WebGLRenderingContext::takeError() {
    flush();
    const uint32_t error = error_;
    error_ = 0;
    return error;
}

bool WebGLRenderingContext::queryResult(uint32_t query, bool& available, uint32_t& value) {
    if (!flush() || !g.GetQueryObjectuiv) return false;
    const GLuint name = glName(queries_, query);
    if (!name) return false;
    GLuint ready = 0, result = 0;
    g.GetQueryObjectuiv(name, 0x8867, &ready);  // QUERY_RESULT_AVAILABLE
    // The result is asked for only when it is there: a query still running would be an error
    if (ready) g.GetQueryObjectuiv(name, 0x8866, &result);
    while (glGetError() != GL_NO_ERROR) {}
    available = ready != 0;
    value = result;
    return true;
}

uint32_t WebGLRenderingContext::checkFramebufferStatus(uint32_t target) {
    if (!flush()) return kFramebufferComplete;
    const uint32_t handle = target == kReadFramebuffer ? state_.readFramebuffer : state_.drawFramebuffer;
    const GLuint name = handle ? glName(framebuffers_, handle) : 0;
    if (!name || !g.CheckFramebufferStatus) return kFramebufferComplete;
    SavedGLState saved;
    g.BindFramebuffer(kFramebuffer, name);
    return g.CheckFramebufferStatus(kFramebuffer);
}

bool WebGLRenderingContext::getBufferSubData(uint32_t target, size_t offset, size_t size, void* out) {
    if (!flush() || !g.GetBufferSubData) return false;
    const uint32_t handle = boundBuffer(target);
    const GLuint name = glName(buffers_, handle);
    auto stored = bufferSizes_.find(handle);
    if (!name || stored == bufferSizes_.end() || offset > stored->second || size > stored->second - offset) return false;
    SavedGLState saved;
    g.BindBuffer(GL::ARRAY_BUFFER, name);
    g.GetBufferSubData(GL::ARRAY_BUFFER, static_cast<ptrdiff_t>(offset), static_cast<ptrdiff_t>(size), out);
    return true;
}

int WebGLRenderingContext::queryUniformLocation(uint32_t program, const std::string& name) {
    if (!flush()) return -2;
    if (!glName(programs_, program)) return -1;
    return uniformLocation(program, name);
}

bool WebGLRenderingContext::getUniform(uint32_t program, const std::string& name, bool asInt, int count, void* out) {
    (void)count;
    if (!flush() || !g.GetUniformfv || !g.GetUniformiv) return false;
    const GLuint id = glName(programs_, program);
    const int location = id ? uniformLocation(program, name) : -1;
    if (location < 0) return false;
    if (asInt) g.GetUniformiv(id, location, static_cast<GLint*>(out));
    else g.GetUniformfv(id, location, static_cast<GLfloat*>(out));
    while (glGetError() != GL_NO_ERROR) {}
    return true;
}

void WebGLRenderingContext::forgetProgram(uint32_t program) {
    reflections_.erase(program);
    attribMasks_.erase(program);
    blockBindings_.erase(program);
}

namespace {

// The attribute locations one element of an attribute takes: one per matrix column
int attribColumns(uint32_t type) {
    switch (type) {
        case 0x8B5A: case 0x8B65: case 0x8B66: return 2;  // mat2, mat2x3, mat2x4
        case 0x8B5B: case 0x8B67: case 0x8B68: return 3;  // mat3, mat3x2, mat3x4
        case 0x8B5C: case 0x8B69: case 0x8B6A: return 4;  // mat4, mat4x2, mat4x3
        default: return 1;
    }
}

} // namespace

// What the driver says a linked program reads: its attributes with their
// locations, its uniforms and its uniform blocks. False when it reads a vertex
// array of the desktop GL (gl_Vertex, ...): ES has none, and canDraw() can't check it
bool WebGLRenderingContext::reflectProgram(uint32_t program, uint32_t id) {
    ProgramReflection r;
    uint32_t mask = 0;
    if (!g.GetActiveAttrib || !g.GetActiveUniform || !g.GetAttribLocation) {
        reflections_[program] = r;
        attribMasks_.erase(program);
        return true;
    }
    r.known = true;
    char name[1024];
    GLint count = 0;
    g.GetProgramiv(id, 0x8B89, &count);  // ACTIVE_ATTRIBUTES
    for (GLint i = 0; i < count; ++i) {
        GLsizei length = 0;
        GLint size = 0;
        GLenum type = 0;
        g.GetActiveAttrib(id, static_cast<GLuint>(i), sizeof name, &length, &size, &type, name);
        ActiveInfo info;
        info.name.assign(name, static_cast<size_t>(std::max<GLsizei>(length, 0)));
        if (info.name == "gl_VertexID" || info.name == "gl_InstanceID") continue;
        if (info.name.compare(0, 3, "gl_") == 0) return false;
        info.type = type;
        info.size = size;
        info.location = g.GetAttribLocation(id, info.name.c_str());
        // (desktop GLSL also takes arrays of attributes)
        const int slots = attribColumns(type) * std::clamp<GLint>(size, 1, 16);
        if (info.location < 0 || length >= static_cast<GLsizei>(sizeof name) - 1) {
            mask = 0xFFFF;  // its place is not known (a name cut short): check every array
        } else {
            for (int c = 0; c < slots && info.location + c < 16; ++c) mask |= 1u << (info.location + c);
        }
        r.attributes.push_back(std::move(info));
    }
    count = 0;
    g.GetProgramiv(id, 0x8B86, &count);  // ACTIVE_UNIFORMS
    for (GLint i = 0; i < count; ++i) {
        GLsizei length = 0;
        GLint size = 0;
        GLenum type = 0;
        g.GetActiveUniform(id, static_cast<GLuint>(i), sizeof name, &length, &size, &type, name);
        ActiveInfo info;
        info.name.assign(name, static_cast<size_t>(std::max<GLsizei>(length, 0)));
        info.type = type;
        info.size = size;
        r.uniforms.push_back(std::move(info));
    }
    if (gCaps.webgl2 && count > 0) {
        std::vector<GLuint> indices(static_cast<size_t>(count));
        for (GLint i = 0; i < count; ++i) indices[static_cast<size_t>(i)] = static_cast<GLuint>(i);
        std::vector<GLint> values(static_cast<size_t>(count));
        auto read = [&](GLenum pname) {
            std::fill(values.begin(), values.end(), -1);
            g.GetActiveUniformsiv(id, count, indices.data(), pname, values.data());
        };
        read(0x8A3A); for (GLint i = 0; i < count; ++i) r.uniforms[i].blockIndex = values[i];
        read(0x8A3B); for (GLint i = 0; i < count; ++i) r.uniforms[i].offset = values[i];
        read(0x8A3C); for (GLint i = 0; i < count; ++i) r.uniforms[i].arrayStride = values[i];
        read(0x8A3D); for (GLint i = 0; i < count; ++i) r.uniforms[i].matrixStride = values[i];
        read(0x8A3E); for (GLint i = 0; i < count; ++i) r.uniforms[i].rowMajor = values[i] > 0;
    }
    if (gCaps.webgl2) {
        GLint blocks = 0;
        g.GetProgramiv(id, 0x8A36, &blocks);  // ACTIVE_UNIFORM_BLOCKS
        for (GLint b = 0; b < blocks; ++b) {
            UniformBlockInfo block;
            GLsizei length = 0;
            g.GetActiveUniformBlockName(id, static_cast<GLuint>(b), sizeof name, &length, name);
            block.name.assign(name, static_cast<size_t>(std::max<GLsizei>(length, 0)));
            GLint value = 0;
            g.GetActiveUniformBlockiv(id, b, 0x8A40, &value);  // DATA_SIZE
            block.dataSize = value;
            value = 0;
            g.GetActiveUniformBlockiv(id, b, 0x8A42, &value);  // ACTIVE_UNIFORMS
            if (value > 0 && value <= count) {
                std::vector<GLint> members(static_cast<size_t>(value));
                g.GetActiveUniformBlockiv(id, b, 0x8A43, members.data());  // ACTIVE_UNIFORM_INDICES
                for (GLint m : members) block.uniformIndices.push_back(static_cast<uint32_t>(m));
            }
            value = 0;
            g.GetActiveUniformBlockiv(id, b, 0x8A44, &value);
            block.inVertexShader = value != 0;
            value = 0;
            g.GetActiveUniformBlockiv(id, b, 0x8A46, &value);
            block.inFragmentShader = value != 0;
            r.blocks.push_back(std::move(block));
        }
    }
    while (glGetError() != GL_NO_ERROR) {}
    blockBindings_[program].assign(r.blocks.size(), 0);
    reflections_[program] = std::move(r);
    attribMasks_[program] = mask;
    return true;
}

namespace {

// Zeros for a level of the bound texture (every face of a cube map), a strip at a
// time: a level may be far larger than what one wants to allocate for that
void zeroLevel(uint32_t target, int level, int width, int height, int depth, uint32_t format, uint32_t type) {
    const size_t row = static_cast<size_t>(width) * std::max<size_t>(WebGLRenderingContext::bytesPerPixel(format, type), 1);
    const int strip = static_cast<int>(std::clamp<size_t>((size_t(1) << 20) / std::max<size_t>(row, 1), 1, static_cast<size_t>(std::max(height, 1))));
    const std::vector<uint8_t> zeros(row * static_cast<size_t>(strip), 0);
    for (int z = 0; z < depth; ++z) {
        for (int y = 0; y < height; y += strip) {
            const int rows = std::min(strip, height - y);
            if (target == kTexture3D || target == kTexture2DArray) {
                g.TexSubImage3D(target, level, 0, y, z, width, rows, 1, format, type, zeros.data());
            } else if (target == GL::TEXTURE_CUBE_MAP) {
                for (GLenum face = 0x8515; face <= 0x851A; ++face) glTexSubImage2D(face, level, 0, y, width, rows, format, type, zeros.data());
            } else {
                glTexSubImage2D(target, level, 0, y, width, rows, format, type, zeros.data());
            }
        }
    }
}

// The same for S3TC storage of a 2D texture or a cube map
void zeroCompressedLevel(uint32_t target, int level, int width, int height, uint32_t internalformat) {
    const size_t block = internalformat <= 0x83F1 ? 8 : 16;
    const std::vector<uint8_t> zeros(static_cast<size_t>((width + 3) / 4) * static_cast<size_t>((height + 3) / 4) * block, 0);
    const bool cube = target == GL::TEXTURE_CUBE_MAP;
    for (GLenum face = cube ? 0x8515 : target; face <= (cube ? 0x851A : target); ++face) {
        g.CompressedTexSubImage2D(face, level, 0, 0, width, height, internalformat, static_cast<GLsizei>(zeros.size()), zeros.data());
    }
}

} // namespace

// copyTexImage2D. GL leaves what lies outside the framebuffer undefined (whatever was in
// the texture's memory); for a page it is zero.
void WebGLRenderingContext::copyTexImage(const WebGLCommand& c) {
    const uint32_t* u = c.u;
    const int level = asInt(u[1]), x = asInt(u[3]), y = asInt(u[4]), width = asInt(u[5]), height = asInt(u[6]);
    bindReadSource();
    noteError(glGetError());
    glCopyTexImage2D(u[0], level, u[2], x, y, width, height, 0);
    const GLenum error = glGetError();
    noteError(error);
    if (error != GL_NO_ERROR || width <= 0 || height <= 0) return;
    const bool drawingBuffer = !glName(framebuffers_, state_.readFramebuffer);
    if (drawingBuffer && x >= 0 && y >= 0 && int64_t(x) + width <= bufferWidth_ && int64_t(y) + height <= bufferHeight_) return;
    uint32_t format = 0, type = 0;
    baseFormatOf(u[2], format, type);
    zeroLevel(u[0], level, width, height, 1, format, type);
    // Again over the zeros: only the part that is there is written
    glCopyTexSubImage2D(u[0], level, 0, 0, x, y, width, height);
}

// Immutable storage for every level of a texture
void WebGLRenderingContext::texStorage(uint32_t target, int levels, uint32_t internalformat, int width, int height, int depth) {
    const bool is3D = target == kTexture3D || target == kTexture2DArray;
    const auto* bindings = state_.textureBindings(target);
    auto bound = bindings ? bindings->find(state_.activeTexture) : std::map<uint32_t, uint32_t>::const_iterator{};
    const GLuint texture = bindings && bound != bindings->end() ? glName(textures_, bound->second) : 0;
    const bool compressed = internalformat >= 0x83F0 && internalformat <= 0x83F3;  // S3TC
    if (!texture || levels < 1 || levels > 16 || (compressed && (is3D || !gCaps.s3tc))) {
        noteError(GL_INVALID_OPERATION);
        return;
    }
    uint32_t format = 0, type = 0;
    baseFormatOf(internalformat, format, type);
    if (gCaps.glVersion >= 420 && g.TexStorage2D && g.TexStorage3D) {
        noteError(glGetError());
        if (is3D) g.TexStorage3D(target, levels, internalformat, width, height, depth);
        else g.TexStorage2D(target, levels, internalformat, width, height);
        const GLenum error = glGetError();
        noteError(error);
        if (error != GL_NO_ERROR) return;
        // The new storage holds whatever was in that memory: the page must see zeros
        if (gClearTexImage && !compressed) {
            for (int level = 0; level < levels; ++level) g.ClearTexImage(texture, level, format, type, nullptr);
            if (glGetError() == GL_NO_ERROR) return;
        }
        for (int level = 0; level < levels; ++level) {
            const int w = std::max(width >> level, 1), h = std::max(height >> level, 1);
            const int d = !is3D ? 1 : target == kTexture3D ? std::max(depth >> level, 1) : depth;
            if (compressed) zeroCompressedLevel(target, level, w, h, internalformat);
            else zeroLevel(target, level, w, h, d, format, type);
        }
        return;
    }
    if (compressed) {
        noteError(GL_INVALID_ENUM);
        return;
    }
    // Before GL 4.2: the same levels, allocated one by one
    noteError(glGetError());
    for (int level = 0; level < levels; ++level) {
        const int w = std::max(width >> level, 1), h = std::max(height >> level, 1);
        const int layers = !is3D ? 1 : target == kTexture3D ? std::max(depth >> level, 1) : depth;
        if (is3D) {
            if (g.TexImage3D) g.TexImage3D(target, level, asInt(internalformat), w, h, layers, 0, format, type, nullptr);
        } else if (target == GL::TEXTURE_CUBE_MAP) {
            for (GLenum face = 0x8515; face <= 0x851A; ++face) {
                glTexImage2D(face, level, asInt(internalformat), w, h, 0, format, type, nullptr);
            }
        } else {
            glTexImage2D(target, level, asInt(internalformat), w, h, 0, format, type, nullptr);
        }
        const GLenum error = glGetError();
        noteError(error);
        if (error != GL_NO_ERROR) return;
        zeroLevel(target, level, w, h, layers, format, type);
    }
    glTexParameteri(target, 0x813D, levels - 1);  // TEXTURE_MAX_LEVEL
}

void WebGLRenderingContext::execute(const WebGLCommand& c) {
    State& s = state_;
    const uint32_t* u = c.u;
    switch (c.op) {
        // ---- Shaders and programs ----
        case WebGLOp::CreateShader:
            shaders_[u[0]] = g.CreateShader(u[1]);
            shaderTypes_[u[0]] = u[1];
            break;
        case WebGLOp::ShaderSource: {
            GLuint id = glName(shaders_, u[0]);
            if (!id) break;
            const std::string translated = translateShader(c.text);
            const char* text = translated.c_str();
            g.ShaderSource(id, 1, &text, nullptr);
            break;
        }
        case WebGLOp::CompileShader: {
            GLuint id = glName(shaders_, u[0]);
            if (!id) break;
            g.CompileShader(id);
            GLint ok = 0, length = 0;
            g.GetShaderiv(id, kCompileStatus, &ok);
            g.GetShaderiv(id, kInfoLogLength, &length);
            CompileResult result{true, ok == GL_TRUE, {}};
            if (length > 1) {
                result.log.resize(static_cast<size_t>(length));
                g.GetShaderInfoLog(id, length, nullptr, &result.log[0]);
                result.log.resize(std::strlen(result.log.c_str()));
            }
            if (!result.ok) std::cerr << "[WebGL] shader did not compile:\n" << result.log << std::endl;
            shaderResults_[u[0]] = std::move(result);
            break;
        }
        case WebGLOp::DeleteShader: {
            auto it = shaders_.find(u[0]);
            if (it != shaders_.end()) { g.DeleteShader(it->second); shaders_.erase(it); }
            shaderResults_.erase(u[0]);
            shaderTypes_.erase(u[0]);
            break;
        }
        case WebGLOp::CreateProgram:
            programs_[u[0]] = g.CreateProgram();
            break;
        case WebGLOp::AttachShader:
            if (glName(programs_, u[0]) && glName(shaders_, u[1])) g.AttachShader(glName(programs_, u[0]), glName(shaders_, u[1]));
            break;
        case WebGLOp::DetachShader:
            if (g.DetachShader && glName(programs_, u[0]) && glName(shaders_, u[1])) g.DetachShader(glName(programs_, u[0]), glName(shaders_, u[1]));
            break;
        case WebGLOp::BindAttribLocation:
            if (glName(programs_, u[0])) g.BindAttribLocation(glName(programs_, u[0]), u[1], c.text.c_str());
            break;
        case WebGLOp::LinkProgram: {
            GLuint id = glName(programs_, u[0]);
            if (!id) break;
            g.LinkProgram(id);
            GLint ok = 0, length = 0;
            g.GetProgramiv(id, kLinkStatus, &ok);
            g.GetProgramiv(id, kInfoLogLength, &length);
            CompileResult result{true, ok == GL_TRUE, {}};
            if (length > 1) {
                result.log.resize(static_cast<size_t>(length));
                g.GetProgramInfoLog(id, length, nullptr, &result.log[0]);
                result.log.resize(std::strlen(result.log.c_str()));
            }
            if (!result.ok) std::cerr << "[WebGL] program did not link:\n" << result.log << std::endl;
            forgetProgram(u[0]);
            if (result.ok && !reflectProgram(u[0], id)) {
                result.ok = false;
                result.log = "ERROR: a vertex shader input is not one of GLSL ES\n";
            }
            programResults_[u[0]] = std::move(result);
            for (auto it = uniformLocations_.begin(); it != uniformLocations_.end();) {
                it = it->first.first == u[0] ? uniformLocations_.erase(it) : std::next(it);
            }
            // Linking the current program makes the new executable current
            if (s.program == u[0]) g.UseProgram(id);
            break;
        }
        case WebGLOp::UseProgram:
            s.program = u[0];
            g.UseProgram(glName(programs_, u[0]));
            break;
        case WebGLOp::DeleteProgram: {
            auto it = programs_.find(u[0]);
            if (it != programs_.end()) { g.DeleteProgram(it->second); programs_.erase(it); }
            forgetProgram(u[0]);
            programResults_.erase(u[0]);
            uniformLocations_.erase(uniformLocations_.lower_bound({u[0], std::string()}),
                                    uniformLocations_.lower_bound({u[0] + 1, std::string()}));
            if (s.program == u[0]) s.program = 0;
            break;
        }
        case WebGLOp::UniformBlockBinding: {
            GLuint id = glName(programs_, u[0]);
            if (!id || !gCaps.webgl2) break;
            const GLuint index = g.GetUniformBlockIndex(id, c.text.c_str());
            if (index == 0xFFFFFFFFu) break;
            g.UniformBlockBinding(id, index, u[1]);
            if (auto it = blockBindings_.find(u[0]); it != blockBindings_.end() && index < it->second.size()) it->second[index] = u[1];
            break;
        }

        // ---- Buffers ----
        case WebGLOp::CreateBuffer: {
            GLuint id = 0;
            g.GenBuffers(1, &id);
            buffers_[u[0]] = id;
            break;
        }
        case WebGLOp::BindBuffer:
            if (u[0] == GL::ARRAY_BUFFER) {
                s.arrayBuffer = u[1];
            } else if (u[0] == GL::ELEMENT_ARRAY_BUFFER) {
                s.vao().elementBuffer = u[1];
            } else {
                s.otherBuffers[u[0]] = u[1];
                // Pixel pack and unpack buffers are not bound in GL: uploads and readPixels
                // would start to read their pointers as offsets
                if (!gCaps.webgl2 || u[0] == 0x88EB || u[0] == 0x88EC) break;
            }
            g.BindBuffer(u[0], glName(buffers_, u[1]));
            break;
        case WebGLOp::BindBufferRange: {
            if (!gCaps.webgl2 || u[0] != kUniformBuffer) break;
            s.otherBuffers[u[0]] = u[2];
            s.uniformBuffers[u[1]] = IndexedBuffer{u[2], u[3], u[4]};
            const GLuint name = glName(buffers_, u[2]);
            if (name && u[4]) g.BindBufferRange(kUniformBuffer, u[1], name, static_cast<ptrdiff_t>(u[3]), static_cast<ptrdiff_t>(u[4]));
            else g.BindBufferBase(kUniformBuffer, u[1], name);
            break;
        }
        case WebGLOp::BufferData: {
            const uint32_t bound = boundBuffer(u[0]);
            GLenum target = u[0];
            if (target == 0x88EB || target == 0x88EC) {
                // Not bound in GL (see BindBuffer): fill it through the array binding
                target = GL::ARRAY_BUFFER;
                g.BindBuffer(target, glName(buffers_, bound));
            }
            if (!glName(buffers_, bound)) break;
            const std::vector<uint8_t> zeros(c.data.empty() ? u[2] : 0, 0);
            const std::vector<uint8_t>& bytes = c.data.empty() ? zeros : c.data;
            noteError(glGetError());
            g.BufferData(target, static_cast<ptrdiff_t>(bytes.size()), bytes.data(), u[1]);
            const GLenum error = glGetError();
            noteError(error);
            // A store GL could not allocate holds nothing: no draw call may read it
            bufferSizes_[bound] = error == GL_NO_ERROR ? bytes.size() : 0;
            indexData_.erase(bound);
            if (u[0] == GL::ELEMENT_ARRAY_BUFFER && error == GL_NO_ERROR) indexData_[bound].bytes = bytes;
            if (target != u[0]) g.BindBuffer(target, glName(buffers_, s.arrayBuffer));
            break;
        }
        case WebGLOp::BufferSubData: {
            const uint32_t bound = boundBuffer(u[0]);
            auto size = bufferSizes_.find(bound);
            if (!g.BufferSubData || !glName(buffers_, bound) || size == bufferSizes_.end()) break;
            if (u[1] > size->second || c.data.size() > size->second - u[1]) break;  // INVALID_VALUE
            GLenum target = u[0];
            if (target == 0x88EB || target == 0x88EC) {
                target = GL::ARRAY_BUFFER;
                g.BindBuffer(target, glName(buffers_, bound));
            }
            g.BufferSubData(target, static_cast<ptrdiff_t>(u[1]), static_cast<ptrdiff_t>(c.data.size()), c.data.data());
            if (auto indices = indexData_.find(bound); indices != indexData_.end()) {
                IndexData& data = indices->second;
                if (data.bytes.size() == size->second && !c.data.empty()) {
                    std::memcpy(data.bytes.data() + u[1], c.data.data(), c.data.size());
                    data.highest.clear();
                } else {
                    indexData_.erase(indices);
                }
            }
            if (target != u[0]) g.BindBuffer(target, glName(buffers_, s.arrayBuffer));
            break;
        }
        case WebGLOp::CopyBufferSubData:
            if (gCaps.webgl2 && g.CopyBufferSubData) {
                // Pixel buffers are not bound in GL (see BindBuffer), so both go through the copy bindings
                const uint32_t from = boundBuffer(u[0]), to = boundBuffer(u[1]);
                if (!glName(buffers_, from) || !glName(buffers_, to)) break;
                g.BindBuffer(kCopyReadBuffer, glName(buffers_, from));
                g.BindBuffer(kCopyWriteBuffer, glName(buffers_, to));
                g.CopyBufferSubData(kCopyReadBuffer, kCopyWriteBuffer, static_cast<ptrdiff_t>(u[2]),
                                    static_cast<ptrdiff_t>(u[3]), static_cast<ptrdiff_t>(u[4]));
                g.BindBuffer(kCopyReadBuffer, glName(buffers_, boundBuffer(kCopyReadBuffer)));
                g.BindBuffer(kCopyWriteBuffer, glName(buffers_, boundBuffer(kCopyWriteBuffer)));
                indexData_.erase(to);
            }
            break;
        case WebGLOp::DeleteBuffer: {
            auto it = buffers_.find(u[0]);
            if (it != buffers_.end()) { g.DeleteBuffers(1, &it->second); buffers_.erase(it); }
            bufferSizes_.erase(u[0]);
            indexData_.erase(u[0]);
            if (s.arrayBuffer == u[0]) s.arrayBuffer = 0;
            auto detach = [&](VertexArrayState& vao) {
                if (vao.elementBuffer == u[0]) vao.elementBuffer = 0;
                for (AttribState& a : vao.attribs) {
                    if (a.buffer == u[0]) a.buffer = 0;
                }
            };
            detach(s.defaultVertexArray);
            for (auto& [handle, vao] : s.vertexArrays) detach(vao);
            for (auto& [target, handle] : s.otherBuffers) {
                if (handle == u[0]) handle = 0;
            }
            for (auto& [index, range] : s.uniformBuffers) {
                if (range.buffer == u[0]) range = IndexedBuffer{};
            }
            break;
        }

        // ---- Textures ----
        case WebGLOp::CreateTexture: {
            GLuint id = 0;
            glGenTextures(1, &id);
            textures_[u[0]] = id;
            break;
        }
        case WebGLOp::BindTexture:
            if (auto* bindings = s.textureBindings(u[0])) {
                (*bindings)[s.activeTexture] = u[1];
                glBindTexture(u[0], glName(textures_, u[1]));
            }
            break;
        case WebGLOp::ActiveTexture:
            s.activeTexture = std::min<uint32_t>(u[0] - GL::TEXTURE0, static_cast<uint32_t>(std::max(gUnits, 1) - 1));
            g.ActiveTexture(GL::TEXTURE0 + s.activeTexture);
            break;
        case WebGLOp::TexImage2D: {
            uint32_t internalformat = u[2], format = u[5], type = u[6];
            desktopTexFormat(internalformat, format, type);
            const uint64_t need = uint64_t(u[3]) * u[4] * bytesPerPixel(format, type);
            if (!bytesPerPixel(format, type)) {  // GL might know how much to read, this doesn't
                noteError(GL_INVALID_ENUM);
                break;
            }
            if (asInt(u[3]) < 0 || asInt(u[4]) < 0 || u[3] > 65536 || u[4] > 65536 || need > kMaxUpload ||
                (!c.data.empty() && c.data.size() < need)) {
                noteError(GL_INVALID_VALUE);
                break;
            }
            // Without data the texture is zeroed, never whatever was in that memory
            const std::vector<uint8_t> zeros(c.data.empty() ? static_cast<size_t>(need) : 0, 0);
            glTexImage2D(u[0], asInt(u[1]), asInt(internalformat), asInt(u[3]), asInt(u[4]), 0, format, type,
                         c.data.empty() ? zeros.data() : c.data.data());
            break;
        }
        case WebGLOp::TexSubImage2D: {
            uint32_t internalformat = 0, format = u[6], type = u[7];
            desktopTexFormat(internalformat, format, type);
            if (!bytesPerPixel(format, type) || u[4] > 65536 || u[5] > 65536 || c.data.size() < uint64_t(u[4]) * u[5] * bytesPerPixel(format, type)) {
                noteError(GL_INVALID_OPERATION);
                break;
            }
            if (!c.data.empty()) glTexSubImage2D(u[0], asInt(u[1]), asInt(u[2]), asInt(u[3]), asInt(u[4]), asInt(u[5]), format, type, c.data.data());
            break;
        }
        case WebGLOp::TexImage3D:
            if (gCaps.webgl2) {
                const uint64_t layer = u[3] > 65536 || u[4] > 65536 ? kMaxUpload + 1
                                                                   : uint64_t(u[3]) * u[4] * bytesPerPixel(u[6], u[7]);
                if (!bytesPerPixel(u[6], u[7]) || u[5] > 65536 || layer > kMaxUpload || layer * u[5] > kMaxUpload ||
                    (!c.data.empty() && c.data.size() < layer * u[5])) {
                    noteError(GL_INVALID_VALUE);
                    break;
                }
                const std::vector<uint8_t> zeros(c.data.empty() ? static_cast<size_t>(layer * u[5]) : 0, 0);
                g.TexImage3D(u[0], asInt(u[1]), asInt(u[2]), asInt(u[3]), asInt(u[4]), asInt(u[5]), 0, u[6], u[7],
                             c.data.empty() ? zeros.data() : c.data.data());
            }
            break;
        case WebGLOp::TexSubImage3D:
            if (gCaps.webgl2 && !c.data.empty()) {
                const uint64_t layer = u[5] > 65536 || u[6] > 65536 ? kMaxUpload + 1
                                                                   : uint64_t(u[5]) * u[6] * bytesPerPixel(u[8], u[9]);
                if (!bytesPerPixel(u[8], u[9]) || u[7] > 65536 || layer > kMaxUpload || c.data.size() < layer * u[7]) {
                    noteError(GL_INVALID_OPERATION);
                    break;
                }
                g.TexSubImage3D(u[0], asInt(u[1]), asInt(u[2]), asInt(u[3]), asInt(u[4]), asInt(u[5]), asInt(u[6]), asInt(u[7]),
                                u[8], u[9], c.data.data());
            }
            break;
        case WebGLOp::TexStorage2D:
            if (gCaps.webgl2) texStorage(u[0], asInt(u[1]), u[2], asInt(u[3]), asInt(u[4]), 1);
            break;
        case WebGLOp::TexStorage3D:
            if (gCaps.webgl2) texStorage(u[0], asInt(u[1]), u[2], asInt(u[3]), asInt(u[4]), asInt(u[5]));
            break;
        case WebGLOp::CompressedTexImage2D:
            if (gCaps.s3tc && !c.data.empty()) {
                g.CompressedTexImage2D(u[0], asInt(u[1]), u[2], asInt(u[3]), asInt(u[4]), 0,
                                       static_cast<GLsizei>(c.data.size()), c.data.data());
            }
            break;
        case WebGLOp::CompressedTexSubImage2D:
            if (gCaps.s3tc && !c.data.empty()) {
                g.CompressedTexSubImage2D(u[0], asInt(u[1]), asInt(u[2]), asInt(u[3]), asInt(u[4]), asInt(u[5]), u[6],
                                          static_cast<GLsizei>(c.data.size()), c.data.data());
            }
            break;
        case WebGLOp::CreateSampler: {
            if (!gCaps.webgl2) break;
            GLuint id = 0;
            g.GenSamplers(1, &id);
            samplers_[u[0]] = id;
            break;
        }
        case WebGLOp::BindSampler:
            if (!gCaps.webgl2 || u[0] >= static_cast<uint32_t>(gUnits)) break;
            s.samplers[u[0]] = u[1];
            g.BindSampler(u[0], glName(samplers_, u[1]));
            break;
        case WebGLOp::SamplerParameteri:
            if (glName(samplers_, u[0])) g.SamplerParameteri(glName(samplers_, u[0]), u[1], asInt(u[2]));
            break;
        case WebGLOp::SamplerParameterf:
            if (glName(samplers_, u[0])) g.SamplerParameterf(glName(samplers_, u[0]), u[1], c.f[0]);
            break;
        case WebGLOp::DeleteSampler: {
            auto it = samplers_.find(u[0]);
            if (it != samplers_.end()) { g.DeleteSamplers(1, &it->second); samplers_.erase(it); }
            for (auto& [unit, handle] : s.samplers) {
                if (handle == u[0]) handle = 0;
            }
            break;
        }
        case WebGLOp::CreateQuery: {
            if (!gCaps.webgl2) break;
            GLuint id = 0;
            g.GenQueries(1, &id);
            queries_[u[0]] = id;
            break;
        }
        // ANY_SAMPLES_PASSED_CONSERVATIVE (0x8D6A) is newer than GL 3.3; the exact query answers it too
        case WebGLOp::BeginQuery:
            if (glName(queries_, u[1])) g.BeginQuery(u[0] == 0x8D6A ? 0x8C2F : u[0], glName(queries_, u[1]));
            break;
        case WebGLOp::EndQuery:
            if (gCaps.webgl2) g.EndQuery(u[0] == 0x8D6A ? 0x8C2F : u[0]);
            break;
        case WebGLOp::DeleteQuery: {
            auto it = queries_.find(u[0]);
            if (it != queries_.end()) { g.DeleteQueries(1, &it->second); queries_.erase(it); }
            break;
        }
        case WebGLOp::CopyTexImage2D:
            copyTexImage(c);
            break;
        case WebGLOp::CopyTexSubImage2D:
            bindReadSource();
            glCopyTexSubImage2D(u[0], asInt(u[1]), asInt(u[2]), asInt(u[3]), asInt(u[4]), asInt(u[5]), asInt(u[6]), asInt(u[7]));
            break;
        case WebGLOp::TexParameteri:
            glTexParameteri(u[0], u[1], asInt(u[2]));
            break;
        case WebGLOp::TexParameterf:
            glTexParameterf(u[0], u[1], c.f[0]);
            break;
        case WebGLOp::GenerateMipmap:
            if (g.GenerateMipmap) g.GenerateMipmap(u[0]);
            break;
        case WebGLOp::DeleteTexture: {
            auto it = textures_.find(u[0]);
            if (it != textures_.end()) { glDeleteTextures(1, &it->second); textures_.erase(it); }
            for (auto* bindings : {&s.textures2D, &s.texturesCube, &s.textures3D, &s.textures2DArray}) {
                for (auto& [unit, handle] : *bindings) {
                    if (handle == u[0]) handle = 0;
                }
            }
            break;
        }

        // ---- Framebuffers and renderbuffers ----
        case WebGLOp::CreateFramebuffer: {
            GLuint id = 0;
            g.GenFramebuffers(1, &id);
            framebuffers_[u[0]] = id;
            break;
        }
        case WebGLOp::BindFramebuffer:
            if (u[0] != kReadFramebuffer) s.drawFramebuffer = u[1];
            if (u[0] != kDrawFramebuffer) s.readFramebuffer = u[1];
            bindFramebuffers();
            break;
        case WebGLOp::DeleteFramebuffer: {
            auto it = framebuffers_.find(u[0]);
            if (it != framebuffers_.end()) { g.DeleteFramebuffers(1, &it->second); framebuffers_.erase(it); }
            if (s.drawFramebuffer == u[0]) s.drawFramebuffer = 0;
            if (s.readFramebuffer == u[0]) s.readFramebuffer = 0;
            bindFramebuffers();
            break;
        }
        case WebGLOp::FramebufferTexture2D: {
            // Only the page's framebuffers take attachments, never the drawing buffer
            const uint32_t bound = u[0] == kReadFramebuffer ? s.readFramebuffer : s.drawFramebuffer;
            if (!glName(framebuffers_, bound)) break;
            const GLenum target = gCaps.blitFramebuffer ? u[0] : kFramebuffer;
            const GLuint texture = glName(textures_, u[3]);
            if (u[1] == 0x821A && gCaps.glVersion < 300) {  // DEPTH_STENCIL_ATTACHMENT
                g.FramebufferTexture2D(target, kDepthAttachment, u[2], texture, asInt(u[4]));
                g.FramebufferTexture2D(target, kStencilAttachment, u[2], texture, asInt(u[4]));
            } else {
                g.FramebufferTexture2D(target, u[1], u[2], texture, asInt(u[4]));
            }
            break;
        }
        case WebGLOp::FramebufferTextureLayer: {
            const uint32_t bound = u[0] == kReadFramebuffer ? s.readFramebuffer : s.drawFramebuffer;
            if (!glName(framebuffers_, bound) || !gCaps.webgl2) break;
            g.FramebufferTextureLayer(u[0], u[1], glName(textures_, u[2]), asInt(u[3]), asInt(u[4]));
            break;
        }
        case WebGLOp::FramebufferRenderbuffer: {
            const uint32_t bound = u[0] == kReadFramebuffer ? s.readFramebuffer : s.drawFramebuffer;
            if (!glName(framebuffers_, bound)) break;
            const GLenum target = gCaps.blitFramebuffer ? u[0] : kFramebuffer;
            const GLuint renderbuffer = glName(renderbuffers_, u[2]);
            if (u[1] == 0x821A && gCaps.glVersion < 300) {
                g.FramebufferRenderbuffer(target, kDepthAttachment, kRenderbuffer, renderbuffer);
                g.FramebufferRenderbuffer(target, kStencilAttachment, kRenderbuffer, renderbuffer);
            } else {
                g.FramebufferRenderbuffer(target, u[1], kRenderbuffer, renderbuffer);
            }
            break;
        }
        case WebGLOp::CreateRenderbuffer: {
            GLuint id = 0;
            g.GenRenderbuffers(1, &id);
            renderbuffers_[u[0]] = id;
            break;
        }
        case WebGLOp::BindRenderbuffer:
            s.renderbuffer = u[0];
            g.BindRenderbuffer(kRenderbuffer, glName(renderbuffers_, u[0]));
            break;
        case WebGLOp::DeleteRenderbuffer: {
            auto it = renderbuffers_.find(u[0]);
            if (it != renderbuffers_.end()) { g.DeleteRenderbuffers(1, &it->second); renderbuffers_.erase(it); }
            if (s.renderbuffer == u[0]) s.renderbuffer = 0;
            break;
        }
        case WebGLOp::RenderbufferStorage: {
            if (!glName(renderbuffers_, s.renderbuffer)) break;
            const GLenum format = desktopRenderbufferFormat(u[1]);
            noteError(glGetError());  // of an earlier command: new storage must be cleared whatever that did
            const GLsizei samples = std::min<GLsizei>(asInt(u[0]), gCaps.maxSamples);
            if (samples > 0 && g.RenderbufferStorageMultisample && gCaps.blitFramebuffer) {
                g.RenderbufferStorageMultisample(kRenderbuffer, samples, format, asInt(u[2]), asInt(u[3]));
            } else {
                g.RenderbufferStorage(kRenderbuffer, format, asInt(u[2]), asInt(u[3]));
            }
            const GLenum error = glGetError();
            noteError(error);
            if (error == GL_NO_ERROR && u[2] && u[3]) clearRenderbuffer(glName(renderbuffers_, s.renderbuffer), format);
            break;
        }
        case WebGLOp::DrawBuffers: {
            if (!gCaps.drawBuffers) break;
            std::vector<GLenum> buffers(c.data.size() / sizeof(uint32_t));
            if (!buffers.empty()) std::memcpy(buffers.data(), c.data.data(), buffers.size() * sizeof(uint32_t));
            if (!glName(framebuffers_, s.drawFramebuffer)) {
                // The drawing buffer: BACK is its colour attachment
                s.defaultDrawBuffers.assign(buffers.begin(), buffers.end());
                glDrawBuffer(!buffers.empty() && buffers[0] == kBackBuffer ? kColorAttachment0 : GL_NONE);
            } else {
                g.DrawBuffers(static_cast<GLsizei>(buffers.size()), buffers.data());
            }
            break;
        }
        case WebGLOp::ReadBuffer:
            if (!glName(framebuffers_, s.readFramebuffer)) {
                s.defaultReadBuffer = u[0];
                glReadBuffer(u[0] == kBackBuffer ? kColorAttachment0 : GL_NONE);
            } else {
                glReadBuffer(u[0]);
            }
            break;
        case WebGLOp::BlitFramebuffer:
            if (!gCaps.blitFramebuffer) break;
            bindReadSource();
            beforeDraw();
            g.BlitFramebuffer(asInt(u[0]), asInt(u[1]), asInt(u[2]), asInt(u[3]), asInt(u[4]), asInt(u[5]), asInt(u[6]), asInt(u[7]),
                              u[8], u[9]);
            break;

        // ---- Vertex arrays, attributes and uniforms ----
        case WebGLOp::CreateVertexArray: {
            if (!gCaps.vertexArrays) break;
            GLuint id = 0;
            g.GenVertexArrays(1, &id);
            vertexArrays_[u[0]] = id;
            s.vertexArrays[u[0]];
            break;
        }
        case WebGLOp::BindVertexArray:
            if (!gCaps.vertexArrays) break;
            s.vertexArray = s.vertexArrays.count(u[0]) ? u[0] : 0;
            g.BindVertexArray(glName(vertexArrays_, s.vertexArray));
            break;
        case WebGLOp::DeleteVertexArray: {
            if (!gCaps.vertexArrays) break;
            if (s.vertexArray == u[0]) {
                s.vertexArray = 0;
                g.BindVertexArray(0);
            }
            auto it = vertexArrays_.find(u[0]);
            if (it != vertexArrays_.end()) { g.DeleteVertexArrays(1, &it->second); vertexArrays_.erase(it); }
            s.vertexArrays.erase(u[0]);
            break;
        }
        case WebGLOp::EnableVertexAttribArray:
            if (u[0] < 16) { s.vao().attribs[u[0]].enabled = true; g.EnableVertexAttribArray(u[0]); }
            break;
        case WebGLOp::DisableVertexAttribArray:
            if (u[0] < 16) { s.vao().attribs[u[0]].enabled = false; g.DisableVertexAttribArray(u[0]); }
            break;
        case WebGLOp::VertexAttribPointer:
            if (u[0] < 16) {
                AttribState& a = s.vao().attribs[u[0]];
                a.size = asInt(u[1]); a.type = u[2]; a.normalized = u[3] != 0;
                a.stride = asInt(u[4]); a.offset = u[5]; a.buffer = s.arrayBuffer; a.integer = false;
                if (!glName(buffers_, a.buffer)) break;  // no buffer: the "offset" would be a client pointer
                g.VertexAttribPointer(u[0], a.size, a.type, a.normalized, a.stride,
                                      reinterpret_cast<const void*>(static_cast<uintptr_t>(a.offset)));
                // Enabled in an earlier flush, before it had a buffer (see applyVertexArray)
                if (a.enabled) g.EnableVertexAttribArray(u[0]);
            }
            break;
        case WebGLOp::VertexAttribIPointer:
            if (u[0] < 16 && gCaps.webgl2) {
                AttribState& a = s.vao().attribs[u[0]];
                a.size = asInt(u[1]); a.type = u[2]; a.normalized = false;
                a.stride = asInt(u[3]); a.offset = u[4]; a.buffer = s.arrayBuffer; a.integer = true;
                if (!glName(buffers_, a.buffer)) break;
                g.VertexAttribIPointer(u[0], a.size, a.type, a.stride,
                                       reinterpret_cast<const void*>(static_cast<uintptr_t>(a.offset)));
                if (a.enabled) g.EnableVertexAttribArray(u[0]);
            }
            break;
        case WebGLOp::VertexAttribDivisor:
            if (u[0] < 16 && gCaps.instancing) {
                s.vao().attribs[u[0]].divisor = u[1];
                g.VertexAttribDivisor(u[0], u[1]);
            }
            break;
        case WebGLOp::VertexAttrib4f:
            if (u[0] < 16) {
                std::copy(c.f, c.f + 4, s.attribValues[u[0]]);
                if (g.VertexAttrib4f) g.VertexAttrib4f(u[0], c.f[0], c.f[1], c.f[2], c.f[3]);
            }
            break;
        case WebGLOp::VertexAttribI4:
            if (u[0] < 16 && gCaps.webgl2 && g.VertexAttribI4i && g.VertexAttribI4ui) {
                if (u[1]) g.VertexAttribI4ui(u[0], u[2], u[3], u[4], u[5]);
                else g.VertexAttribI4i(u[0], asInt(u[2]), asInt(u[3]), asInt(u[4]), asInt(u[5]));
            }
            break;
        case WebGLOp::Uniform: {
            // A location belongs to its program, which must be the current one
            if (u[0] != s.program) break;
            int location = uniformLocation(u[0], c.text);
            if (location < 0) break;
            const auto kind = static_cast<UniformKind>(u[1]);
            const GLsizei count = static_cast<GLsizei>(u[2]);
            const auto* floats = reinterpret_cast<const GLfloat*>(c.data.data());
            const auto* ints = reinterpret_cast<const GLint*>(c.data.data());
            switch (kind) {
                case UniformKind::F1: case UniformKind::F2: case UniformKind::F3: case UniformKind::F4:
                    if (auto fn = g.Uniformfv[static_cast<int>(kind) - static_cast<int>(UniformKind::F1)]) fn(location, count, floats);
                    break;
                case UniformKind::I1: case UniformKind::I2: case UniformKind::I3: case UniformKind::I4:
                    if (auto fn = g.Uniformiv[static_cast<int>(kind) - static_cast<int>(UniformKind::I1)]) fn(location, count, ints);
                    break;
                case UniformKind::Mat2: case UniformKind::Mat3: case UniformKind::Mat4:
                    if (auto fn = g.UniformMatrixfv[static_cast<int>(kind) - static_cast<int>(UniformKind::Mat2)]) {
                        fn(location, count, u[3] ? GL_TRUE : GL_FALSE, floats);
                    }
                    break;
                case UniformKind::UI1: case UniformKind::UI2: case UniformKind::UI3: case UniformKind::UI4:
                    if (!gCaps.webgl2) break;
                    if (auto fn = g.Uniformuiv[static_cast<int>(kind) - static_cast<int>(UniformKind::UI1)]) {
                        fn(location, count, reinterpret_cast<const GLuint*>(c.data.data()));
                    }
                    break;
                case UniformKind::Mat2x3: case UniformKind::Mat2x4: case UniformKind::Mat3x2:
                case UniformKind::Mat3x4: case UniformKind::Mat4x2: case UniformKind::Mat4x3:
                    if (!gCaps.webgl2) break;
                    if (auto fn = g.UniformMatrixNonSquare[static_cast<int>(kind) - static_cast<int>(UniformKind::Mat2x3)]) {
                        fn(location, count, u[3] ? GL_TRUE : GL_FALSE, floats);
                    }
                    break;
            }
            break;
        }

        // ---- Fixed state ----
        case WebGLOp::Viewport:
            for (int i = 0; i < 4; ++i) s.viewport[i] = asInt(u[i]);
            glViewport(s.viewport[0], s.viewport[1], s.viewport[2], s.viewport[3]);
            break;
        case WebGLOp::Scissor:
            for (int i = 0; i < 4; ++i) s.scissor[i] = asInt(u[i]);
            glScissor(s.scissor[0], s.scissor[1], s.scissor[2], s.scissor[3]);
            break;
        case WebGLOp::ClearColor:
            std::copy(c.f, c.f + 4, s.clearColor);
            glClearColor(c.f[0], c.f[1], c.f[2], c.f[3]);
            break;
        case WebGLOp::ClearDepth:
            s.clearDepth = c.f[0];
            glClearDepth(c.f[0]);
            break;
        case WebGLOp::ClearStencil:
            s.clearStencil = asInt(u[0]);
            glClearStencil(s.clearStencil);
            break;
        case WebGLOp::Clear:
            beforeDraw();
            glClear(u[0] & (GL::COLOR_BUFFER_BIT | GL::DEPTH_BUFFER_BIT | GL::STENCIL_BUFFER_BIT));
            break;
        case WebGLOp::ClearBuffer:
            if (!gCaps.webgl2) break;
            beforeDraw();
            if (u[0] == 3) {
                g.ClearBufferfi(0x84F9, 0, c.f[0], asInt(u[3]));
            } else if (u[0] == 0) {
                g.ClearBufferfv(u[1], asInt(u[2]), c.f);
            } else if (c.data.size() >= 4 * sizeof(GLint)) {
                if (u[0] == 1) g.ClearBufferiv(u[1], asInt(u[2]), reinterpret_cast<const GLint*>(c.data.data()));
                else g.ClearBufferuiv(u[1], asInt(u[2]), reinterpret_cast<const GLuint*>(c.data.data()));
            }
            break;
        case WebGLOp::Enable:
        case WebGLOp::Disable:
            s.caps[u[0]] = c.op == WebGLOp::Enable;
            if (s.caps[u[0]]) glEnable(u[0]);
            else glDisable(u[0]);
            break;
        case WebGLOp::BlendFuncSeparate:
            std::copy(u, u + 4, s.blend);
            if (g.BlendFuncSeparate) g.BlendFuncSeparate(u[0], u[1], u[2], u[3]);
            break;
        case WebGLOp::BlendEquationSeparate:
            s.blendEquation[0] = u[0]; s.blendEquation[1] = u[1];
            if (g.BlendEquationSeparate) g.BlendEquationSeparate(u[0], u[1]);
            break;
        case WebGLOp::BlendColor:
            std::copy(c.f, c.f + 4, s.blendColor);
            if (g.BlendColor) g.BlendColor(c.f[0], c.f[1], c.f[2], c.f[3]);
            break;
        case WebGLOp::DepthFunc:
            s.depthFunc = u[0];
            glDepthFunc(u[0]);
            break;
        case WebGLOp::DepthMask:
            s.depthMask = u[0] != 0;
            glDepthMask(s.depthMask);
            break;
        case WebGLOp::DepthRange:
            s.depthRange[0] = c.f[0]; s.depthRange[1] = c.f[1];
            glDepthRange(c.f[0], c.f[1]);
            break;
        case WebGLOp::ColorMask:
            for (int i = 0; i < 4; ++i) s.colorMask[i] = u[i] != 0;
            glColorMask(s.colorMask[0], s.colorMask[1], s.colorMask[2], s.colorMask[3]);
            break;
        case WebGLOp::StencilFuncSeparate:
            for (int face = 0; face < 2; ++face) {
                if (u[0] == kFrontAndBack || u[0] == (face == 0 ? kFront : kBack)) {
                    s.stencilFunc[face][0] = u[1]; s.stencilFunc[face][1] = u[2]; s.stencilFunc[face][2] = u[3];
                }
            }
            if (g.StencilFuncSeparate) g.StencilFuncSeparate(u[0], u[1], asInt(u[2]), u[3]);
            break;
        case WebGLOp::StencilOpSeparate:
            for (int face = 0; face < 2; ++face) {
                if (u[0] == kFrontAndBack || u[0] == (face == 0 ? kFront : kBack)) {
                    s.stencilOp[face][0] = u[1]; s.stencilOp[face][1] = u[2]; s.stencilOp[face][2] = u[3];
                }
            }
            if (g.StencilOpSeparate) g.StencilOpSeparate(u[0], u[1], u[2], u[3]);
            break;
        case WebGLOp::StencilMaskSeparate:
            for (int face = 0; face < 2; ++face) {
                if (u[0] == kFrontAndBack || u[0] == (face == 0 ? kFront : kBack)) s.stencilMask[face] = u[1];
            }
            if (g.StencilMaskSeparate) g.StencilMaskSeparate(u[0], u[1]);
            break;
        case WebGLOp::CullFace:
            s.cullFace = u[0];
            glCullFace(u[0]);
            break;
        case WebGLOp::FrontFace:
            s.frontFace = u[0];
            glFrontFace(u[0]);
            break;
        case WebGLOp::LineWidth:
            s.lineWidth = c.f[0];
            glLineWidth(c.f[0]);
            break;
        case WebGLOp::PolygonOffset:
            s.polygonOffset[0] = c.f[0]; s.polygonOffset[1] = c.f[1];
            glPolygonOffset(c.f[0], c.f[1]);
            break;
        case WebGLOp::SampleCoverage:
            s.sampleCoverage = c.f[0];
            s.sampleCoverageInvert = u[0] != 0;
            if (g.SampleCoverage) g.SampleCoverage(c.f[0], u[0] ? GL_TRUE : GL_FALSE);
            break;
        // ---- Drawing ----
        case WebGLOp::DrawArrays:
        case WebGLOp::DrawArraysInstanced: {
            const bool instanced = c.op == WebGLOp::DrawArraysInstanced;
            if (instanced && !gCaps.instancing) break;
            if (!canDraw(static_cast<int64_t>(u[1]) + u[2], instanced ? u[3] : 1)) {
                noteError(GL_INVALID_OPERATION);
                break;
            }
            if (u[2] == 0 || (instanced && u[3] == 0)) break;
            beforeDraw();
            if (instanced) g.DrawArraysInstanced(u[0], asInt(u[1]), asInt(u[2]), asInt(u[3]));
            else glDrawArrays(u[0], asInt(u[1]), asInt(u[2]));
            break;
        }
        case WebGLOp::DrawElements:
        case WebGLOp::DrawElementsInstanced: {
            const bool instanced = c.op == WebGLOp::DrawElementsInstanced;
            if (instanced && !gCaps.instancing) break;
            // The indices must lie inside the element buffer, and the vertices they name inside the arrays
            const uint32_t elements = s.vao().elementBuffer;
            auto size = bufferSizes_.find(elements);
            const uint64_t indexBytes = u[2] == GL::UNSIGNED_INT ? 4 : u[2] == GL::UNSIGNED_SHORT ? 2 : 1;
            if (!glName(buffers_, elements) || size == bufferSizes_.end() ||
                static_cast<uint64_t>(u[3]) + static_cast<uint64_t>(u[1]) * indexBytes > size->second) {
                noteError(GL_INVALID_OPERATION);
                break;
            }
            if (u[1] == 0 || (instanced && u[4] == 0)) break;
            if (!canDraw(maxBoundIndex(elements, u[2], u[3], u[1]) + 1, instanced ? u[4] : 1)) {
                noteError(GL_INVALID_OPERATION);
                break;
            }
            beforeDraw();
            const void* offset = reinterpret_cast<const void*>(static_cast<uintptr_t>(u[3]));
            if (instanced) g.DrawElementsInstanced(u[0], asInt(u[1]), u[2], offset, asInt(u[4]));
            else glDrawElements(u[0], asInt(u[1]), u[2], offset);
            break;
        }
    }
}

} // namespace NXRender
