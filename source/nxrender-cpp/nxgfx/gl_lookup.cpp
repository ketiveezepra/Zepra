// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "nxgfx/gl_lookup.h"
#include "nxgfx/gl_includes.h"

#ifdef __linux__
#include <GL/glx.h>
#include <atomic>
#elif defined(__APPLE__)
#include <OpenGL/OpenGL.h>
#endif

namespace NXRender {

#ifdef __linux__
namespace {
// Read by every thread that asks for a context, set by the offscreen one
std::atomic<void* (*)(const char*)> offscreenLookup{nullptr};
std::atomic<void* (*)()> offscreenCurrent{nullptr};

bool offscreenIsCurrent() {
    auto current = offscreenCurrent.load(std::memory_order_acquire);
    return current && current() != nullptr;
}
} // namespace

void setOffscreenGl(void* (*functionLookup)(const char*), void* (*currentContext)()) {
    offscreenLookup.store(functionLookup, std::memory_order_release);
    offscreenCurrent.store(currentContext, std::memory_order_release);
}
#endif

void* glFunction(const char* name) {
#ifdef __linux__
    if (offscreenIsCurrent()) {
        if (auto lookup = offscreenLookup.load(std::memory_order_acquire)) return lookup(name);
    }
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

bool glContextCurrent() {
#ifdef __linux__
    return offscreenIsCurrent() || glXGetCurrentContext() != nullptr;
#elif defined(_WIN32)
    return wglGetCurrentContext() != nullptr;
#elif defined(__APPLE__)
    return CGLGetCurrentContext() != nullptr;
#else
    return false;
#endif
}

} // namespace NXRender
