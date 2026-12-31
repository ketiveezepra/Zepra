// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// A libEGL for offscreen_gl_tests.cpp that draws nothing: it stops where
// fakeEglFailAt() says, and tells what it was asked. Failures of the real one
// (an old Mesa, a graphics card instead of software) cannot be had on demand.

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#define FAKE_API extern "C" __attribute__((visibility("default")))

namespace {
std::string failAt, vendorFile, galliumDriver, loaderDriver;
int displaysOpen = 0, contexts = 0, surfaces = 0;
void* currentContext = nullptr;
void* currentSurface = nullptr;
unsigned glError = 0;
char device, softwareDevice, display, config;

bool failing(const char* step) { return failAt == step; }

/// What the driver found no memory for, which EGL does not tell
struct Surface { bool refused, noDepth, noColour; };

unsigned queryDevices(int32_t, void** devices, int32_t* count) {
    devices[0] = &device;
    devices[1] = &softwareDevice;
    *count = 2;
    return 1;
}
const char* queryDeviceString(void* which, int32_t) {
    return which == &softwareDevice && !failing("no software device") ? "EGL_X EGL_MESA_device_software"
                                                                      : "EGL_EXT_device_drm";
}
void* getPlatformDisplay(unsigned platform, void* native, const int32_t*) {
    return platform == 0x313F && native == &softwareDevice ? &display : nullptr;
}
const unsigned char* getString(unsigned) {
    const char* name = failing("graphics card") ? "NVIDIA GeForce RTX 4060/PCIe/SSE2" : "llvmpipe (fake)";
    return reinterpret_cast<const unsigned char*>(name);
}
unsigned getError() {
    const unsigned error = glError;
    glError = 0;
    return error;
}
void readPixels(int, int, int, int, unsigned, unsigned, void*) {
    if (!currentSurface || static_cast<Surface*>(currentSurface)->noColour) glError = 0x502;
}
void bind(unsigned, unsigned) {}
} // namespace

FAKE_API void fakeEglFailAt(const char* step) { failAt = step; }
FAKE_API const char* fakeEglVendorFile() { return vendorFile.c_str(); }
FAKE_API const char* fakeEglGalliumDriver() { return galliumDriver.c_str(); }
FAKE_API const char* fakeEglLoaderDriver() { return loaderDriver.c_str(); }
FAKE_API void fakeEglGlError(unsigned error) { glError = error; }
FAKE_API int fakeEglOpen() { return displaysOpen + contexts + surfaces; }

FAKE_API int32_t eglGetError() { return 0x3003; }
FAKE_API const char* eglQueryString(void* of, int32_t) {
    if (of) return "";
    return failing("no device platform") ? "EGL_EXT_platform_device_not EGL_EXT_platform_base" : "EGL_EXT_platform_base EGL_EXT_platform_device";
}
FAKE_API unsigned eglInitialize(void*, int32_t* major, int32_t* minor) {
    const char* file = std::getenv("__EGL_VENDOR_LIBRARY_FILENAMES");
    const char* driver = std::getenv("GALLIUM_DRIVER");
    vendorFile = file ? file : "";
    galliumDriver = driver ? driver : "";
    const char* loader = std::getenv("MESA_LOADER_DRIVER_OVERRIDE");
    loaderDriver = loader ? loader : "(unset)";
    if (failing("initialize")) return 0;
    *major = 1;
    *minor = failing("old version") ? 4 : 5;
    ++displaysOpen;
    return 1;
}
FAKE_API unsigned eglTerminate(void*) { --displaysOpen; return 1; }
FAKE_API unsigned eglBindAPI(unsigned api) { return api == 0x30A2 && !failing("no OpenGL"); }
FAKE_API unsigned eglChooseConfig(void*, const int32_t*, void** configs, int32_t, int32_t* count) {
    configs[0] = &config;
    *count = 1;
    return 1;
}
FAKE_API unsigned eglGetConfigAttrib(void*, void*, int32_t attribute, int32_t* value) {
    switch (attribute) {
        case 0x3022: case 0x3023: case 0x3024: *value = failing("deep colour") ? 10 : 8; break;
        case 0x3021: *value = failing("alpha") ? 8 : 0; break;
        case 0x3025: *value = failing("depth") ? 32 : 24; break;
        case 0x3026: *value = failing("stencil") ? 0 : 8; break;
        case 0x3031: *value = failing("samples") ? 4 : 0; break;
        default: return 0;
    }
    return 1;
}
FAKE_API void* eglCreateContext(void*, void*, void*, const int32_t*) {
    if (failing("context")) return nullptr;
    ++contexts;
    return new char;
}
FAKE_API unsigned eglDestroyContext(void*, void* context) {
    --contexts;
    delete static_cast<char*>(context);
    return 1;
}
FAKE_API void* eglCreatePbufferSurface(void*, void*, const int32_t*) {
    if (failing("surface")) return nullptr;
    ++surfaces;
    return new Surface{failing("new frame"), failing("depth memory"), failing("colour memory")};
}
FAKE_API unsigned eglDestroySurface(void*, void* surface) {
    --surfaces;
    delete static_cast<Surface*>(surface);
    return 1;
}
FAKE_API unsigned eglMakeCurrent(void*, void* draw, void*, void* context) {
    if (context && (failing("make current") || static_cast<Surface*>(draw)->refused)) return 0;
    currentContext = context;
    currentSurface = draw;
    if (draw && static_cast<Surface*>(draw)->noDepth) glError = 0x505;
    return 1;
}
FAKE_API void* eglGetCurrentContext() { return currentContext; }
FAKE_API void* eglGetCurrentSurface(int32_t) { return currentSurface; }
FAKE_API void* eglGetProcAddress(const char* name) {
    if (!std::strcmp(name, "eglQueryDevicesEXT")) return reinterpret_cast<void*>(&queryDevices);
    if (!std::strcmp(name, "eglQueryDeviceStringEXT")) return reinterpret_cast<void*>(&queryDeviceString);
    if (!std::strcmp(name, "eglGetPlatformDisplayEXT")) return reinterpret_cast<void*>(&getPlatformDisplay);
    if (!std::strcmp(name, "glGetString")) return reinterpret_cast<void*>(&getString);
    if (!std::strcmp(name, "glGetError")) return failing("no function") ? nullptr : reinterpret_cast<void*>(&getError);
    if (!std::strcmp(name, "glReadPixels")) return reinterpret_cast<void*>(&readPixels);
    if (!std::strcmp(name, "glBindFramebuffer") || !std::strcmp(name, "glBindBuffer")) return reinterpret_cast<void*>(&bind);
    return nullptr;
}
