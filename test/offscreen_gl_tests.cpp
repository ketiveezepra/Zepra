// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file offscreen_gl_tests.cpp
 * @brief Drawing without a window: the offscreen context, the lookup of GL
 *        functions, and the platform of the ZEPRA_OFFSCREEN test hook
 *
 * Needs Mesa's EGL and llvmpipe (Ubuntu: libegl1, libegl-mesa0,
 * libgl1-mesa-dri), and Xvfb for one test. Where they are missing the tests
 * are skipped with the reason, but with CI set they fail: they must run there.
 * Tests of a whole process start this program again (see runChild()).
 */

#include "platform/linux_offscreen.h"
#include "platform/linux_offscreen_platform.h"
#include "core/render_tile.h"
#include "input/clipboard.h"
#include "nxgfx/batch_renderer.h"
#include "nxgfx/context.h"
#include "nxgfx/gl_lookup.h"
#include "nxgfx/render_target.h"
#include "nxgfx/shader.h"
#include "nxgfx/webgl/webgl_context.h"
#include "nxrender_cpp.h"

#include <gtest/gtest.h>

#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#undef None
#undef Always

#include <cstdarg>
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

using namespace NXRender;

// ---------------------------------------------------------------------------
// Every open() of a graphics card, also one that is closed at once: the
// libraries call these instead of libc's
// ---------------------------------------------------------------------------

namespace {
std::mutex g_openedLock;
int g_cardsOpened = 0;
char g_lastCard[256] = "";

void noteOpen(const char* path) {
    if (!path) return;
    const bool card = !std::strncmp(path, "/dev/dri/", 9) || !std::strncmp(path, "/dev/nvidia", 11);
    if (!card) return;
    std::lock_guard<std::mutex> lock(g_openedLock);
    ++g_cardsOpened;
    std::snprintf(g_lastCard, sizeof g_lastCard, "%s", path);
}

template <typename Function>
Function real(const char* name) { return reinterpret_cast<Function>(dlsym(RTLD_NEXT, name)); }

mode_t modeOf(int flags, va_list list) {
    return (flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE ? static_cast<mode_t>(va_arg(list, int)) : 0;
}
} // namespace

#undef open
#undef open64
#undef openat
#undef openat64
#define COUNTED_OPEN(name)                                                     \
    extern "C" int name(const char* path, int flags, ...) {                    \
        va_list list;                                                          \
        va_start(list, flags);                                                 \
        const mode_t mode = modeOf(flags, list);                               \
        va_end(list);                                                          \
        noteOpen(path);                                                        \
        static const auto next = real<int (*)(const char*, int, ...)>(#name);  \
        return next(path, flags, mode);                                        \
    }
#define COUNTED_OPENAT(name)                                                       \
    extern "C" int name(int folder, const char* path, int flags, ...) {            \
        va_list list;                                                              \
        va_start(list, flags);                                                     \
        const mode_t mode = modeOf(flags, list);                                   \
        va_end(list);                                                              \
        noteOpen(path);                                                            \
        static const auto next = real<int (*)(int, const char*, int, ...)>(#name); \
        return next(folder, path, flags, mode);                                    \
    }
COUNTED_OPEN(open)
COUNTED_OPEN(open64)
COUNTED_OPENAT(openat)
COUNTED_OPENAT(openat64)
extern "C" int __open_2(const char* path, int flags) { return open(path, flags); }
extern "C" int __open64_2(const char* path, int flags) { return open64(path, flags); }

// Every change of the environment, which no other thread may see
namespace { int g_environmentChanges = 0; }
extern "C" int setenv(const char* name, const char* value, int overwrite) noexcept {
    ++g_environmentChanges;
    static const auto next = real<int (*)(const char*, const char*, int)>("setenv");
    return next(name, value, overwrite);
}
extern "C" int unsetenv(const char* name) noexcept {
    ++g_environmentChanges;
    static const auto next = real<int (*)(const char*)>("unsetenv");
    return next(name);
}

namespace {

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

std::string g_self;

std::string mapsOfThisProcess() {
    std::ifstream in("/proc/self/maps");
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}
bool mapped(const char* name) { return mapsOfThisProcess().find(name) != std::string::npos; }

std::string variable(const char* name) {
    const char* value = std::getenv(name);
    return value ? value : "(unset)";
}

/// Why offscreen drawing cannot be tried here; "" when it can
const std::string& missing() {
    static const std::string reason = [] {
        std::string error;
        auto context = OffscreenContext::create(16, 16, error);
        return context ? std::string() : error;
    }();
    return reason;
}

/// Whether it is this machine that lacks something (EGL, Mesa, Xvfb), not our code that fails
bool notInstalled(const std::string& reason) {
    return reason.starts_with("no EGL library") || reason.starts_with("EGL cannot choose a device") ||
           reason == "EGL has no software renderer" || reason == "Xvfb does not start";
}

// In CI a missing library is a failure, or the tests would pass by not running
#define NEED(reason)                                                           \
    do {                                                                       \
        const std::string why = (reason);                                      \
        if (why.empty()) break;                                                \
        if (std::getenv("CI")) FAIL() << "must run in CI: " << why;            \
        if (!notInstalled(why)) FAIL() << why;                                 \
        GTEST_SKIP() << why;                                                   \
    } while (0)

using Pixel = std::array<int, 4>;

struct Frame {
    int width = 0, height = 0;
    std::vector<uint8_t> bytes;
    /// From the top left corner
    Pixel at(int x, int y) const {
        const uint8_t* p = bytes.data() + (static_cast<size_t>(y) * width + x) * 4;
        return {p[0], p[1], p[2], p[3]};
    }
};

Frame read(OffscreenContext& context) {
    Frame frame{context.width(), context.height(), {}};
    const size_t stride = static_cast<size_t>(frame.width) * 4;
    frame.bytes.assign(stride * frame.height, 77);
    if (!context.readFrame(frame.bytes.data(), stride, frame.bytes.size())) ADD_FAILURE() << "readFrame failed";
    return frame;
}

const Pixel kRed{255, 0, 0, 255}, kGreen{0, 255, 0, 255}, kBlue{0, 0, 255, 255}, kBlack{0, 0, 0, 255},
    kWhite{255, 255, 255, 255};

void clear(float r, float g, float b, float a = 1) {
    glClearColor(r, g, b, a);
    glClear(GL_COLOR_BUFFER_BIT);
}

class OffscreenGl : public ::testing::Test {
protected:
    void SetUp() override {
        NEED(missing());
        std::string error;
        context_ = OffscreenContext::create(64, 48, error);
        ASSERT_TRUE(context_) << error;
    }
    std::unique_ptr<OffscreenContext> context_;
};

// ---------------------------------------------------------------------------
// The context
// ---------------------------------------------------------------------------

TEST_F(OffscreenGl, IsLikeTheWindowsContext) {
    EXPECT_TRUE(OffscreenContext::isSoftwareRenderer(context_->renderer())) << context_->renderer();
    const auto number = [](GLenum name) { GLint value = -1; glGetIntegerv(name, &value); return value; };
    // What glXCreateContext gives under Xvfb with the visual linux_x11.cpp asks for
    EXPECT_EQ(number(GL_RED_BITS), 8);
    EXPECT_EQ(number(GL_GREEN_BITS), 8);
    EXPECT_EQ(number(GL_BLUE_BITS), 8);
    EXPECT_EQ(number(GL_ALPHA_BITS), 0);
    EXPECT_EQ(number(GL_DEPTH_BITS), 24);
    EXPECT_EQ(number(GL_STENCIL_BITS), 8);
    EXPECT_EQ(number(GL_SAMPLES), 0);
    EXPECT_EQ(number(GL_CONTEXT_PROFILE_MASK), GL_CONTEXT_COMPATIBILITY_PROFILE_BIT);
    EXPECT_GE(number(GL_MAJOR_VERSION) * 10 + number(GL_MINOR_VERSION), 33);   // WebGL 2 needs 3.3
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
}

// Whether or not there is a context here: also when Mesa is missing
TEST(OffscreenCards, NoGraphicsCardIsOpened) {
    (void)missing();
    EXPECT_EQ(g_cardsOpened, 0) << g_lastCard;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd")) {
        std::error_code gone;
        const std::string path = std::filesystem::read_symlink(entry.path(), gone).string();
        EXPECT_FALSE(path.starts_with("/dev/dri") || path.starts_with("/dev/nvidia")) << path;
    }
    const std::string maps = mapsOfThisProcess();
    for (const char* bad : {"/dev/dri", "/dev/nvidia", "libEGL_nvidia", "libnvidia-"}) {
        EXPECT_EQ(maps.find(bad), std::string::npos) << bad;
    }
    // The counter counts
    const int before = g_cardsOpened;
    EXPECT_EQ(::open("/dev/dri/no-such-card", O_RDONLY), -1);
    EXPECT_EQ(g_cardsOpened, before + 1);
    g_cardsOpened = before;
}

TEST_F(OffscreenGl, TopRowFirstRedGreenBlue) {
    context_->makeCurrent();
    GpuContext gpu;
    gpu.init(64, 48);
    gpu.setViewport(0, 0, 64, 48);
    gpu.beginFrame();
    gpu.clear(Color(0, 0, 0));
    // y goes down in the renderer, as on the screen
    gpu.fillRect(Rect(0, 0, 32, 10), Color(255, 0, 0));
    gpu.fillRect(Rect(32, 0, 32, 10), Color(0, 255, 0));
    gpu.fillRect(Rect(0, 38, 64, 10), Color(10, 20, 30));
    gpu.endFrame();
    const Frame frame = read(*context_);
    EXPECT_EQ(frame.at(0, 0), kRed);
    EXPECT_EQ(frame.at(31, 9), kRed);
    EXPECT_EQ(frame.at(32, 0), kGreen);
    EXPECT_EQ(frame.at(0, 10), kBlack);
    EXPECT_EQ(frame.at(63, 47), (Pixel{10, 20, 30, 255}));
}

TEST_F(OffscreenGl, TheFrameIsOpaque) {
    clear(1, 0, 0, 0);
    EXPECT_EQ(read(*context_).at(5, 5), kRed);
}

TEST_F(OffscreenGl, WritesOnlyThePixelsOfEachRow) {
    clear(0, 0, 1);
    const size_t stride = 64 * 4 + 12, needed = stride * 47 + 64 * 4;
    ASSERT_EQ(context_->frameBytes(stride), needed);
    std::vector<uint8_t> memory(needed + 100, 0xAB);
    ASSERT_TRUE(context_->readFrame(memory.data() + 50, stride, needed));
    for (size_t i = 0; i < memory.size(); ++i) {
        const bool inside = i >= 50 && i < 50 + needed && (i - 50) % stride < 64 * 4;
        const int expected = !inside ? 0xAB : (i - 50) % stride % 4 >= 2 ? 255 : 0;
        ASSERT_EQ(memory[i], expected) << "byte " << i;
    }
}

TEST_F(OffscreenGl, RefusesMemoryThatIsTooSmall) {
    clear(1, 1, 1);
    const size_t row = 64 * 4, needed = row * 48;
    std::vector<uint8_t> memory(needed, 0xAB);
    EXPECT_FALSE(context_->readFrame(nullptr, row, needed));
    EXPECT_FALSE(context_->readFrame(memory.data(), row, needed - 1));
    EXPECT_FALSE(context_->readFrame(memory.data(), row - 1, needed));
    EXPECT_FALSE(context_->readFrame(memory.data(), 0, needed));
    EXPECT_FALSE(context_->readFrame(memory.data(), SIZE_MAX, needed));
    // stride * 47 wraps round to a small number
    const size_t wrapping = SIZE_MAX / 47 + 1;
    EXPECT_EQ(context_->frameBytes(wrapping), 0u);
    EXPECT_FALSE(context_->readFrame(memory.data(), wrapping, needed));
    EXPECT_EQ(memory, std::vector<uint8_t>(needed, 0xAB));
    EXPECT_TRUE(context_->readFrame(memory.data(), row, needed));
}

TEST_F(OffscreenGl, ReadsTheFrameWhateverIsBound) {
    clear(0, 1, 0);
    using Bind = void (*)(GLenum, GLuint);
    using Generate = void (*)(GLsizei, GLuint*);
    using Data = void (*)(GLenum, GLsizeiptr, const void*, GLenum);
    const auto bindBuffer = reinterpret_cast<Bind>(glFunction("glBindBuffer"));
    const auto genBuffers = reinterpret_cast<Generate>(glFunction("glGenBuffers"));
    const auto bufferData = reinterpret_cast<Data>(glFunction("glBufferData"));
    GLuint pack = 0;
    genBuffers(1, &pack);
    bindBuffer(GL_PIXEL_PACK_BUFFER, pack);
    bufferData(GL_PIXEL_PACK_BUFFER, 64 * 48 * 4, nullptr, GL_STREAM_READ);
    RenderTarget other;
    ASSERT_TRUE(other.create(RenderTargetDesc(8, 8)));
    other.bind();
    clear(1, 0, 0);
    glPixelStorei(GL_PACK_ROW_LENGTH, 100);
    glPixelStorei(GL_PACK_SKIP_ROWS, 3);
    glPixelStorei(GL_PACK_SKIP_PIXELS, 2);
    glPixelStorei(GL_PACK_ALIGNMENT, 8);
    glEnable(0xFFFF);   // an error nobody asked about

    const Frame frame = read(*context_);
    EXPECT_EQ(frame.at(0, 0), kGreen);
    EXPECT_EQ(frame.at(63, 47), kGreen);

    const auto number = [](GLenum name) { GLint value = -1; glGetIntegerv(name, &value); return value; };
    EXPECT_EQ(number(GL_PIXEL_PACK_BUFFER_BINDING), static_cast<GLint>(pack));
    EXPECT_EQ(number(GL_READ_FRAMEBUFFER_BINDING), static_cast<GLint>(other.fboId()));
    EXPECT_EQ(number(GL_DRAW_FRAMEBUFFER_BINDING), static_cast<GLint>(other.fboId()));
    EXPECT_EQ(number(GL_PACK_ROW_LENGTH), 100);
    EXPECT_EQ(number(GL_PACK_SKIP_ROWS), 3);
    EXPECT_EQ(number(GL_PACK_SKIP_PIXELS), 2);
    EXPECT_EQ(number(GL_PACK_ALIGNMENT), 8);
}

TEST_F(OffscreenGl, ResizeKeepsTheContext) {
    GLuint texture = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    const uint8_t blue[4] = {0, 0, 255, 255};
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, blue);
    for (const auto& [width, height] : std::vector<std::pair<int, int>>{{200, 3}, {1, 1}, {1920, 1080}, {1920, 1080}}) {
        ASSERT_TRUE(context_->resize(width, height));
        EXPECT_TRUE(context_->isCurrent());
        EXPECT_EQ(context_->width(), width);
        EXPECT_EQ(context_->height(), height);
        glViewport(0, 0, width, height);
        clear(1, 0, 0);
        glScissor(width - 1, height - 1, 1, 1);   // GL's top right corner
        glEnable(GL_SCISSOR_TEST);
        clear(0, 1, 0);
        glDisable(GL_SCISSOR_TEST);
        const Frame frame = read(*context_);
        EXPECT_EQ(frame.at(width - 1, 0), kGreen);
        EXPECT_EQ(frame.at(0, height - 1), width == 1 ? kGreen : kRed);
    }
    uint8_t back[4] = {};
    EXPECT_TRUE(glIsTexture(texture));
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, back);
    EXPECT_EQ(back[2], 255);
}

TEST_F(OffscreenGl, ARefusedResizeChangesNothing) {
    clear(0, 1, 0);
    for (const auto& [width, height] : std::vector<std::pair<int, int>>{
             {0, 48}, {64, 0}, {-1, 48}, {OffscreenContext::kMaxSide + 1, 1}, {16384, 16384}, {INT32_MAX, INT32_MAX}}) {
        EXPECT_FALSE(context_->resize(width, height)) << width << "x" << height;
    }
    EXPECT_EQ(context_->width(), 64);
    EXPECT_EQ(context_->height(), 48);
    EXPECT_TRUE(context_->isCurrent());
    EXPECT_EQ(read(*context_).at(63, 47), kGreen);
}

TEST_F(OffscreenGl, TheLongestSideWorks) {
    ASSERT_TRUE(context_->resize(OffscreenContext::kMaxSide, 2));
    clear(0, 0, 1);
    EXPECT_EQ(read(*context_).at(OffscreenContext::kMaxSide - 1, 1), kBlue);
}

TEST(OffscreenSizes, Limits) {
    constexpr int side = OffscreenContext::kMaxSide;
    EXPECT_TRUE(OffscreenContext::validSize(1, 1));
    EXPECT_TRUE(OffscreenContext::validSize(side, 4096));
    EXPECT_FALSE(OffscreenContext::validSize(side, 4097));
    EXPECT_FALSE(OffscreenContext::validSize(side + 1, 1));
    EXPECT_FALSE(OffscreenContext::validSize(1, side + 1));
    EXPECT_FALSE(OffscreenContext::validSize(0, 1));
    EXPECT_FALSE(OffscreenContext::validSize(1, 0));
    EXPECT_FALSE(OffscreenContext::validSize(-5, -5));
    EXPECT_FALSE(OffscreenContext::validSize(65536, 65536));   // 2^32 pixels
    std::string error;
    EXPECT_FALSE(OffscreenContext::create(0, 10, error));
    EXPECT_EQ(error, "no frame can be 0x10");
}

TEST_F(OffscreenGl, SeveralContexts) {
    clear(1, 0, 0);
    GLuint texture = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    std::string error;
    auto second = OffscreenContext::create(20, 10, error);
    ASSERT_TRUE(second) << error;
    EXPECT_TRUE(second->isCurrent());
    EXPECT_FALSE(context_->isCurrent());
    EXPECT_FALSE(glIsTexture(texture));   // nothing is shared
    clear(0, 1, 0);

    // Only the current one can be read
    std::vector<uint8_t> memory(64 * 48 * 4, 0xAB);
    EXPECT_FALSE(context_->readFrame(memory.data(), 64 * 4, memory.size()));
    EXPECT_EQ(memory[0], 0xAB);
    EXPECT_EQ(read(*second).at(0, 0), kGreen);
    ASSERT_TRUE(context_->makeCurrent());
    EXPECT_EQ(read(*context_).at(0, 0), kRed);

    // One that is not current goes without a trace, a current one leaves none
    second.reset();
    EXPECT_TRUE(context_->isCurrent());
    EXPECT_EQ(read(*context_).at(0, 0), kRed);
    second = OffscreenContext::create(20, 10, error);
    ASSERT_TRUE(second) << error;
    second.reset();
    EXPECT_FALSE(glContextCurrent());   // not the one before it either
    ASSERT_TRUE(context_->makeCurrent());
    context_.reset();
    EXPECT_FALSE(glContextCurrent());

    // And again, after the display was closed
    for (int i = 0; i < 5; ++i) {
        auto next = OffscreenContext::create(30 + i, 30, error);
        ASSERT_TRUE(next) << error;
        clear(0, 0, 1);
        EXPECT_EQ(read(*next).at(29, 29), kBlue);
    }
    EXPECT_FALSE(glContextCurrent());
}

TEST_F(OffscreenGl, OtherThreadsAreRefused) {
    clear(1, 0, 0);
    // Not current anywhere, so that EGL itself would let another thread have it
    std::string error;
    auto second = OffscreenContext::create(8, 8, error);
    ASSERT_TRUE(second) << error;
    std::vector<uint8_t> memory(64 * 48 * 4);
    bool current = true, resized = true, copied = true, context = true;
    std::thread([&] {
        context = glContextCurrent();
        current = context_->makeCurrent();
        resized = context_->resize(10, 10);
        copied = context_->readFrame(memory.data(), 64 * 4, memory.size());
    }).join();
    EXPECT_FALSE(context);
    EXPECT_FALSE(current);
    EXPECT_FALSE(resized);
    EXPECT_FALSE(copied);
    ASSERT_TRUE(context_->makeCurrent());
    EXPECT_EQ(read(*context_).at(0, 0), kRed);
}

TEST_F(OffscreenGl, TheEnvironmentIsPutBack) {
    context_.reset();   // the next one opens EGL again
    ::setenv("GALLIUM_DRIVER", "zink", 1);
    ::setenv("MESA_LOADER_DRIVER_OVERRIDE", "zink", 1);   // Vulkan, on every card
    ::setenv("LIBGL_ALWAYS_SOFTWARE", "0", 1);
    ::unsetenv("__EGL_VENDOR_LIBRARY_FILENAMES");
    std::string error;
    auto context = OffscreenContext::create(8, 8, error);
    EXPECT_TRUE(context) << error;
    EXPECT_EQ(g_cardsOpened, 0) << g_lastCard;
    EXPECT_EQ(variable("GALLIUM_DRIVER"), "zink");
    EXPECT_EQ(variable("MESA_LOADER_DRIVER_OVERRIDE"), "zink");
    EXPECT_EQ(variable("__EGL_VENDOR_LIBRARY_FILENAMES"), "(unset)");
    ::unsetenv("GALLIUM_DRIVER");
    ::unsetenv("MESA_LOADER_DRIVER_OVERRIDE");
    ::unsetenv("LIBGL_ALWAYS_SOFTWARE");
}

// ---------------------------------------------------------------------------
// What the renderer draws with
// ---------------------------------------------------------------------------

TEST_F(OffscreenGl, FunctionsAreEglsAndTheSameAsGlxs) {
    using Lookup = void* (*)(const char*);
    void* library = dlopen("libEGL.so.1", RTLD_NOW | RTLD_NOLOAD);
    ASSERT_TRUE(library);
    const auto egl = reinterpret_cast<Lookup>(dlsym(library, "eglGetProcAddress"));
    // Kept pointers rest on this (see gl_lookup.h): one from GLX and one from EGL are the same
    for (const char* name : {"glCreateShader", "glBindFramebuffer", "glBlitFramebuffer", "glGenVertexArrays", "glTexStorage2D",
                             "glClear", "glDrawElementsInstanced", "glVertexAttribDivisorARB", "glActiveTexture"}) {
        ASSERT_TRUE(glFunction(name)) << name;
        EXPECT_EQ(glFunction(name), egl(name)) << name;
        EXPECT_EQ(glFunction(name), reinterpret_cast<void*>(glXGetProcAddress(reinterpret_cast<const GLubyte*>(name)))) << name;
    }
}

TEST_F(OffscreenGl, StencilClips) {
    glDisable(GL_SCISSOR_TEST);
    glClearStencil(0);
    clear(0, 0, 0);
    glClear(GL_STENCIL_BUFFER_BIT);
    GpuContext gpu;
    gpu.init(64, 48);
    gpu.setViewport(0, 0, 64, 48);
    gpu.beginFrame();
    glEnable(GL_STENCIL_TEST);
    glStencilFunc(GL_ALWAYS, 1, 0xFF);
    glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    gpu.fillRect(Rect(10, 10, 20, 20), Color(255, 255, 255));
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glStencilFunc(GL_EQUAL, 1, 0xFF);
    glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    gpu.fillRect(Rect(0, 0, 64, 48), Color(255, 0, 0));
    glDisable(GL_STENCIL_TEST);
    const Frame frame = read(*context_);
    EXPECT_EQ(frame.at(10, 10), kRed);
    EXPECT_EQ(frame.at(29, 29), kRed);
    EXPECT_EQ(frame.at(9, 10), kBlack);
    EXPECT_EQ(frame.at(30, 29), kBlack);
}

TEST_F(OffscreenGl, MultisampledTargets) {
    RenderTargetDesc desc(32, 32);
    desc.msaaSamples = 4;
    desc.hasStencil = true;
    RenderTarget target;
    ASSERT_TRUE(target.create(desc));
    target.bind();
    target.clear(0, 0, 0, 1);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glDisable(GL_BLEND);
    glColor4ub(255, 255, 255, 255);
    glBegin(GL_TRIANGLES);
    glVertex2f(-1, -1);
    glVertex2f(1, -1);
    glVertex2f(-1, 0.7f);
    glEnd();
    target.resolve();
    std::vector<uint8_t> pixels(32 * 32 * 4);
    ASSERT_TRUE(target.readPixels(0, 0, 32, 32, pixels.data()));
    std::set<int> shades;
    for (size_t i = 0; i < pixels.size(); i += 4) shades.insert(pixels[i]);
    EXPECT_TRUE(shades.count(0) && shades.count(255));
    EXPECT_GE(shades.size(), 4u) << "the slanted edge is not smooth";
}

TEST_F(OffscreenGl, ShadersBatchesAndTiles) {
    GpuContext gpu;
    gpu.init(64, 48);
    gpu.setViewport(0, 0, 64, 48);
    ShaderProgram shader;
    ASSERT_TRUE(shader.compile("#version 120\nvoid main() { gl_Position = gl_Vertex; }",
                               "#version 120\nuniform vec4 color; void main() { gl_FragColor = color; }"));
    shader.bind();
    shader.setUniform4f("color", 0, 0, 1, 1);
    glRectf(-1, -1, 1, 1);
    ShaderProgram::unbind();
    EXPECT_EQ(read(*context_).at(32, 24), kBlue);

    BatchRenderer batch;
    EXPECT_TRUE(batch.init());

    gpu.beginFrame();
    gpu.clear(Color(0, 0, 0));
    RenderTile tile(0, 0, 16, 16);
    tile.beginRecord(&gpu);
    gpu.clear(Color(0, 255, 0));
    tile.endRecord(&gpu);
    EXPECT_TRUE(tile.isReady());
    EXPECT_EQ(read(*context_).at(32, 24), kBlack);   // the tile, not the frame, was cleared
}

uint32_t recordProgram(WebGLRenderingContext& gl, const char* vertex, const char* fragment) {
    const auto add = [&](WebGLOp op, uint32_t a = 0, uint32_t b = 0, std::string text = "") {
        WebGLCommand c{op, {a, b}, {}, std::move(text), {}};
        gl.record(std::move(c));
    };
    const uint32_t program = gl.newHandle();
    add(WebGLOp::CreateProgram, program);
    for (const auto& [type, source] : {std::pair{GL::VERTEX_SHADER, vertex}, std::pair{uint32_t(0x8B30), fragment}}) {
        const uint32_t shader = gl.newHandle();
        add(WebGLOp::CreateShader, shader, type);
        add(WebGLOp::ShaderSource, shader, 0, source);
        add(WebGLOp::CompileShader, shader);
        add(WebGLOp::AttachShader, program, shader);
    }
    add(WebGLOp::BindAttribLocation, program, 0, "position");
    add(WebGLOp::LinkProgram, program);
    add(WebGLOp::UseProgram, program);
    return program;
}

void drawWebGL(int version, const char* vertex, const char* fragment) {
    EXPECT_TRUE(WebGLRenderingContext::glAvailable());
    EXPECT_TRUE(WebGLRenderingContext::hostCaps().fromDriver);
    WebGLRenderingContext gl(32, 32, {}, version);
    const uint32_t program = recordProgram(gl, vertex, fragment);
    const uint32_t buffer = gl.newHandle();
    const float corners[] = {-1, -1, 1, -1, -1, 1};   // the lower left half
    WebGLCommand data{WebGLOp::BufferData, {GL::ARRAY_BUFFER, GL::STATIC_DRAW, sizeof corners}, {}, {}, {}};
    data.data.assign(reinterpret_cast<const uint8_t*>(corners), reinterpret_cast<const uint8_t*>(corners) + sizeof corners);
    gl.record({WebGLOp::CreateBuffer, {buffer}, {}, {}, {}});
    gl.record({WebGLOp::BindBuffer, {GL::ARRAY_BUFFER, buffer}, {}, {}, {}});
    gl.record(std::move(data));
    gl.record({WebGLOp::EnableVertexAttribArray, {0}, {}, {}, {}});
    gl.record({WebGLOp::VertexAttribPointer, {0, 2, GL::FLOAT, 0, 0, 0}, {}, {}, {}});
    gl.record({WebGLOp::Viewport, {0, 0, 32, 32}, {}, {}, {}});
    gl.record({WebGLOp::ClearColor, {}, {0, 0, 1, 1}, {}, {}});
    gl.record({WebGLOp::Clear, {GL::COLOR_BUFFER_BIT}, {}, {}, {}});
    gl.record({WebGLOp::DrawArrays, {GL::TRIANGLES, 0, 3}, {}, {}, {}});
    ASSERT_TRUE(gl.flush());
    EXPECT_TRUE(gl.programResult(program).ok) << gl.programResult(program).log;
    EXPECT_EQ(gl.takeError(), 0u);
    std::vector<uint8_t> pixels(32 * 32 * 4);
    ASSERT_TRUE(gl.readPixels(0, 0, 32, 32, pixels.data()));
    const auto at = [&](int x, int y) {
        const uint8_t* p = pixels.data() + (y * 32 + x) * 4;
        return Pixel{p[0], p[1], p[2], p[3]};
    };
    EXPECT_EQ(at(4, 4), kGreen);
    EXPECT_EQ(at(28, 28), kBlue);
}

TEST_F(OffscreenGl, WebGL1Draws) {
    clear(1, 0, 0);
    drawWebGL(1, "attribute vec2 position; void main() { gl_Position = vec4(position, 0.0, 1.0); }",
              "precision mediump float; void main() { gl_FragColor = vec4(0.0, 1.0, 0.0, 1.0); }");
    EXPECT_EQ(read(*context_).at(4, 4), kRed);   // the page's canvas is not the frame
}

TEST_F(OffscreenGl, WebGL2Draws) {
    ASSERT_TRUE(WebGLRenderingContext::hostCaps().webgl2);
    drawWebGL(2, "#version 300 es\nin vec2 position; void main() { gl_Position = vec4(position, 0.0, 1.0); }",
              "#version 300 es\nprecision highp float; out vec4 color; void main() { color = vec4(0, 1, 0, 1); }");
}

// ---------------------------------------------------------------------------
// When it cannot work
// ---------------------------------------------------------------------------

TEST(OffscreenErrors, RendererNames) {
    EXPECT_TRUE(OffscreenContext::isSoftwareRenderer("llvmpipe (LLVM 22.1.2, 256 bits)"));
    EXPECT_TRUE(OffscreenContext::isSoftwareRenderer("softpipe"));
    for (const char* card : {"", "NVIDIA GeForce RTX 4060/PCIe/SSE2", "Mesa Intel(R) UHD Graphics 630 (CFL GT2)",
                             "zink Vulkan 1.4(llvmpipe (LLVM 22.1.2, 256 bits) (MESA_LLVMPIPE))"}) {
        EXPECT_FALSE(OffscreenContext::isSoftwareRenderer(card)) << card;
    }
}

TEST(OffscreenErrors, NoLibrary) {
    std::string error;
    EXPECT_FALSE(OffscreenContext::create(10, 10, error, "libEGL-is-not-here.so.1"));
    EXPECT_NE(error.find("no EGL library: "), std::string::npos) << error;
    EXPECT_NE(error.find("libEGL-is-not-here.so.1"), std::string::npos) << error;
    EXPECT_FALSE(glContextCurrent());
    // A library, but not EGL
    EXPECT_FALSE(OffscreenContext::create(10, 10, error, "libm.so.6"));
    EXPECT_EQ(error, "libm.so.6 has no eglGetError");
    EXPECT_FALSE(glContextCurrent());
}

TEST(OffscreenErrors, AnotherMakersEglIsLoaded) {
    // Named as libglvnd's vendors are; it stands for NVIDIA's
    const std::string file = ::testing::TempDir() + "/libEGL_card" + std::to_string(getpid()) + ".so.0";
    std::filesystem::copy_file(OFFSCREEN_FAKE_EGL, file);
    void* library = dlopen(file.c_str(), RTLD_NOW | RTLD_LOCAL);
    ASSERT_TRUE(library) << dlerror();
    std::string error;
    EXPECT_FALSE(OffscreenContext::create(10, 10, error, OFFSCREEN_FAKE_EGL));
    EXPECT_NE(error.find("is already loaded, and may use a graphics card"), std::string::npos) << error;
    dlclose(library);
    std::filesystem::remove(file);
}

class FakeEgl : public ::testing::Test {
protected:
    void SetUp() override {
        library_ = dlopen(OFFSCREEN_FAKE_EGL, RTLD_NOW | RTLD_LOCAL);
        ASSERT_TRUE(library_) << dlerror();
        failAt("");
    }
    void TearDown() override { EXPECT_EQ(call<int (*)()>("fakeEglOpen")(), 0) << "something was left open"; }
    template <typename Function>
    Function call(const char* name) { return reinterpret_cast<Function>(dlsym(library_, name)); }
    void failAt(const char* step) { call<void (*)(const char*)>("fakeEglFailAt")(step); }
    std::unique_ptr<OffscreenContext> create(std::string& error) {
        return OffscreenContext::create(10, 10, error, OFFSCREEN_FAKE_EGL);
    }
    void* library_ = nullptr;
};

TEST_F(FakeEgl, EveryFailureHasItsError) {
    const std::vector<std::pair<const char*, const char*>> failures = {
        {"no device platform", "too old"},
        {"no software device", "no software renderer"},
        {"initialize", "does not start (EGL error 0x3003)"},
        {"old version", "does not look up every OpenGL function"},
        {"no OpenGL", "no desktop OpenGL"},
        {"deep colour", "no pixel format"},
        {"alpha", "no pixel format"},
        {"depth", "no pixel format"},
        {"stencil", "no pixel format"},
        {"samples", "no pixel format"},
        {"context", "no OpenGL context"},
        {"surface", "no memory for the frame"},
        {"make current", "no memory for the frame"},
        {"depth memory", "no memory for the frame"},
        {"colour memory", "no memory for the frame"},
        {"no function", "EGL does not know glGetError"},
        {"graphics card", "not a software renderer: NVIDIA GeForce"},
    };
    for (const auto& [step, expected] : failures) {
        SCOPED_TRACE(step);
        failAt(step);
        std::string error;
        EXPECT_FALSE(create(error));
        EXPECT_NE(error.find(expected), std::string::npos) << error;
        EXPECT_FALSE(glContextCurrent());
        EXPECT_EQ(call<int (*)()>("fakeEglOpen")(), 0) << "something was left open";
    }
    failAt("");
    std::string error;
    auto context = create(error);
    EXPECT_TRUE(context) << error;
    EXPECT_TRUE(error.empty());
    EXPECT_TRUE(glContextCurrent());
    // Functions now come from this library, not from GLX
    EXPECT_EQ(glFunction("glGetString"), call<void* (*)(const char*)>("eglGetProcAddress")("glGetString"));
    context.reset();
    EXPECT_NE(glFunction("glGetString"), call<void* (*)(const char*)>("eglGetProcAddress")("glGetString"));
}

TEST_F(FakeEgl, AFailureLeavesTheContextBeforeIt) {
    std::string error;
    auto first = create(error);
    ASSERT_TRUE(first) << error;
    failAt("graphics card");
    EXPECT_FALSE(create(error));
    EXPECT_TRUE(first->isCurrent());
    void* const frame = call<void* (*)(int)>("eglGetCurrentSurface")(0x3059);
    for (const char* step : {"surface", "new frame", "depth memory", "colour memory"}) {
        SCOPED_TRACE(step);
        failAt(step);
        EXPECT_FALSE(first->resize(20, 20));
        EXPECT_EQ(first->width(), 10);
        EXPECT_TRUE(first->isCurrent());
        EXPECT_EQ(call<void* (*)(int)>("eglGetCurrentSurface")(0x3059), frame);
        EXPECT_EQ(call<int (*)()>("fakeEglOpen")(), 3);   // the display, the context and its frame
    }
    // Of the drawing before, and no sign that memory is short
    failAt("");
    call<void (*)(unsigned)>("fakeEglGlError")(0x505);
    EXPECT_TRUE(first->resize(20, 20));
}

TEST_F(FakeEgl, OnlyMesaAndOnlyItsSoftwareDriverAreAskedFor) {
    const std::string folder = ::testing::TempDir() + "/offscreen-vendors-" + std::to_string(getpid());
    std::filesystem::create_directory(folder);
    const auto vendor = [&](const char* name, const char* library) {
        std::ofstream(folder + "/" + name) << "{\"ICD\" : {\"library_path\" : \"" << library << "\"}}";
        return folder + "/" + name;
    };
    const std::string card = vendor("10_card.json", "libEGL_nvidia.so.0");
    const std::string mesa = vendor("50_mesa.json", "libEGL_mesa.so.0");
    vendor("60_mesa.txt", "libEGL_mesa.so.0");

    const auto vendorAsked = [&] {
        std::string error;
        EXPECT_TRUE(create(error)) << error;
        EXPECT_STREQ(call<const char* (*)()>("fakeEglGalliumDriver")(), "llvmpipe");
        EXPECT_STREQ(call<const char* (*)()>("fakeEglLoaderDriver")(), "(unset)");
        return std::string(call<const char* (*)()>("fakeEglVendorFile")());
    };
    ::setenv("MESA_LOADER_DRIVER_OVERRIDE", "zink", 1);
    ::setenv("__EGL_VENDOR_LIBRARY_DIRS", folder.c_str(), 1);
    EXPECT_EQ(vendorAsked(), mesa);
    EXPECT_EQ(variable("__EGL_VENDOR_LIBRARY_FILENAMES"), "(unset)");
    // A list the user made: Mesa's is taken out of it
    const std::string both = card + ":" + mesa;
    ::unsetenv("__EGL_VENDOR_LIBRARY_DIRS");
    ::setenv("__EGL_VENDOR_LIBRARY_FILENAMES", both.c_str(), 1);
    EXPECT_EQ(vendorAsked(), mesa);
    EXPECT_EQ(variable("__EGL_VENDOR_LIBRARY_FILENAMES"), both);
    ::unsetenv("__EGL_VENDOR_LIBRARY_FILENAMES");
    ::unsetenv("MESA_LOADER_DRIVER_OVERRIDE");
    std::filesystem::remove_all(folder);
}

// ---------------------------------------------------------------------------
// The platform
// ---------------------------------------------------------------------------

TEST(OffscreenHook, Values) {
    for (const char* off : {static_cast<const char*>(nullptr), "", "0"}) EXPECT_FALSE(parseOffscreenScreen(off).asked);
    const auto size = [](const char* value) {
        const OffscreenScreen screen = parseOffscreenScreen(value);
        EXPECT_TRUE(screen.asked) << value;
        return std::pair(screen.width, screen.height);
    };
    EXPECT_EQ(size("1280x800"), std::pair(1280, 800));
    for (const char* other : {"1", "yes", "0x0", "1280x", "1280x800x", "99999x10", "-5x10"}) {
        EXPECT_EQ(size(other), std::pair(1920, 1080)) << other;
    }
}

TEST(OffscreenHook, WaitsForWakesAndTime) {
    std::unique_ptr<Platform> platform(createOffscreenPlatform());
    ASSERT_TRUE(platform->canWaitForEvents());
    using Clock = std::chrono::steady_clock;
    const auto took = [](Clock::time_point since) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - since).count();
    };
    const int wake = eventfd(0, EFD_NONBLOCK);
    auto start = Clock::now();
    EXPECT_TRUE(platform->waitForEvents(60, wake));
    EXPECT_GE(took(start), 55);
    const uint64_t one = 1;
    ASSERT_EQ(write(wake, &one, sizeof one), static_cast<ssize_t>(sizeof one));
    start = Clock::now();
    EXPECT_TRUE(platform->waitForEvents(20000, wake));
    EXPECT_LT(took(start), 10000);
    uint64_t left = 0;
    EXPECT_EQ(::read(wake, &left, sizeof left), -1) << "the wake was not taken";
    close(wake);
}

// ---------------------------------------------------------------------------
// Whole processes
// ---------------------------------------------------------------------------

/// Runs this program as `child` with these variables; what it wrote to stderr when it failed
std::string runChild(const char* child, const std::vector<std::pair<std::string, std::string>>& variables) {
    int out[2];
    if (pipe(out) != 0) return "no pipe";
    const pid_t pid = fork();
    if (pid == 0) {
        for (const char* name : {"DISPLAY", "WAYLAND_DISPLAY", "ZEPRA_OFFSCREEN"}) unsetenv(name);
        for (const auto& [name, value] : variables) setenv(name.c_str(), value.c_str(), 1);
        dup2(out[1], 2);
        close(out[0]);
        close(out[1]);
        execl(g_self.c_str(), g_self.c_str(), "--child", child, static_cast<char*>(nullptr));
        _exit(126);
    }
    close(out[1]);
    std::string text;
    char buffer[4096];
    for (ssize_t got; (got = ::read(out[0], buffer, sizeof buffer)) > 0;) text.append(buffer, static_cast<size_t>(got));
    close(out[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return "";
    return text + " [status " + std::to_string(status) + "]";
}

#define CHECK(condition)                                                                     \
    do {                                                                                     \
        if (!(condition)) { std::cerr << "line " << __LINE__ << ": " #condition; return 1; } \
    } while (0)

int hookChild() {
    CHECK(!mapped("libEGL"));   // not linked
    CHECK(prepareOffscreenPlatform());
    CHECK(mapped("libEGL") && g_environmentChanges > 0);
    // Threads may run from here on: the environment is left alone
    const int changes = g_environmentChanges;
    InitOptions options;
    options.width = 2000;
    options.height = 1500;
    CHECK(initWithOptions(options));
    CHECK(g_environmentChanges == changes);
    CHECK(viewportWidth() == 800 && viewportHeight() == 600);   // the screen's size, from the variable
    CHECK(glXGetCurrentContext() == nullptr && glContextCurrent());
    CHECK(nativeDisplay() == nullptr && nativeWindow() == 0);
    CHECK(!Input::Clipboard::instance().init(nativeDisplay(), nativeWindow()));
    setCursor(CursorType::Hand);
    CHECK(!setFullscreen(true) && !isFullscreen());
    int w = 0, h = 0;
    CHECK(openFloatingWindow("x", 1.5f, nullptr) == 0 && !beginFloatingFrame(1, w, h));
    endFloatingFrame(1);
    closeFloatingWindow(1);
    CHECK(windowVisible() && idleWaitSupported());
    int frames = 0;
    std::vector<uint8_t> rgb;
    setRenderCallback([&] {
        gpuContext()->clear(Color(10, 200, 30));
        gpuContext()->readPixels(799, 599, 1, 1, rgb);
        if (++frames < 3) requestFrame();
        else requestQuit();
    });
    requestFrame();
    run();
    CHECK(frames == 3);
    CHECK(rgb == (std::vector<uint8_t>{10, 200, 30}));
    shutdown();
    CHECK(!glContextCurrent());
    return 0;
}

int hookUnpreparedChild() {
    CHECK(initWithOptions({}));
    CHECK(glContextCurrent());
    shutdown();
    return 0;
}

/// The open files that a program started now would get
std::set<std::string> inherited() {
    std::set<std::string> files;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd")) {
        std::error_code gone;
        const std::string number = entry.path().filename();
        const std::string file = std::filesystem::read_symlink(entry.path(), gone).string();
        if (const int flags = fcntl(std::stoi(number), F_GETFD); flags >= 0 && !(flags & FD_CLOEXEC)) files.insert(number + " " + file);
    }
    return files;
}

int inheritChild() {
    const std::set<std::string> before = inherited();
    std::string error;
    const auto context = OffscreenContext::create(64, 64, error);
    CHECK(context && context->resize(300, 200));
    clear(1, 0, 0);
    CHECK(read(*context).at(5, 5) == kRed);
    for (const std::string& file : inherited()) {
        if (!before.count(file)) std::cerr << "left open for other programs: " << file << "\n";
    }
    CHECK(inherited() == before);
    return 0;
}

/// 8192x8192 takes 256 MB each for the colour, for depth with stencil, and for
/// the copy. A limit on the address space stands in for memory that runs out.
int memoryChild() {
    std::string error;
    const auto megabytesNow = [] {
        long pages = 0;
        std::ifstream("/proc/self/statm") >> pages;
        return pages * (sysconf(_SC_PAGESIZE) >> 10) >> 10;
    };
    const auto limit = [&](long megabytes) {   // more than now; 0: none
        rlimit now{};
        getrlimit(RLIMIT_AS, &now);
        now.rlim_cur = megabytes ? static_cast<rlim_t>(megabytesNow() + megabytes) << 20 : now.rlim_max;
        setrlimit(RLIMIT_AS, &now);
    };
    {   // The copy alone: the frames of this EGL take nothing
        const auto context = OffscreenContext::create(8, 8, error, OFFSCREEN_FAKE_EGL);
        CHECK(context);
        limit(150);
        const bool resized = context->resize(8192, 8192);
        limit(0);
        CHECK(!resized && context->width() == 8);
        CHECK(context->resize(8192, 8192));
    }
    const auto context = OffscreenContext::create(64, 48, error);
    CHECK(context);
    clear(0, 1, 0);
    CHECK(read(*context).at(5, 5) == kGreen);
    // Too little for the copy, for the colour after it, for the depth after both,
    // and with all three for drawing
    for (const long megabytes : {100, 300, 400, 560, 700, 780}) {
        limit(megabytes);
        const bool resized = context->resize(8192, 8192);
        limit(0);
        if (resized) std::cerr << "resized with " << megabytes << " MB\n";
        CHECK(!resized);
        CHECK(context->width() == 64 && context->height() == 48 && context->isCurrent());
        CHECK(glGetError() == GL_NO_ERROR);
        CHECK(read(*context).at(63, 47) == kGreen);   // the old frame, as it was
        limit(megabytes);
        CHECK(!OffscreenContext::create(8192, 8192, error));
        limit(0);
        CHECK(error == "no memory for the frame");
        CHECK(context->isCurrent());
    }
    limit(1200);
    CHECK(context->resize(8192, 8192));
    limit(0);
    // Frames that are replaced do not add up
    const long before = megabytesNow();
    for (int i = 0; i < 3; ++i) CHECK(context->resize(8192, 8191 + i % 2));
    CHECK(megabytesNow() < before + 200);
    CHECK(context->resize(8192, 8192));
    clear(0, 0, 1);
    CHECK(read(*context).at(8191, 8191) == kBlue);   // needs a second copy in this test
    return 0;
}

int noHookChild() {
    CHECK(prepareOffscreenPlatform());   // nothing to prepare
    CHECK(!initWithOptions({}));   // there is no display, and nothing else is tried
    CHECK(!mapped("libEGL"));
    return 0;
}

int windowChild() {
    CHECK(initWithOptions({}));
    CHECK(glXGetCurrentContext() && glContextCurrent() && WebGLRenderingContext::glAvailable());
    CHECK(glFunction("glCreateShader") ==
          reinterpret_cast<void*>(glXGetProcAddress(reinterpret_cast<const GLubyte*>("glCreateShader"))));
    std::string error;
    CHECK(!OffscreenContext::create(10, 10, error));
    CHECK(error == "this process draws in a window");
    CHECK(!mapped("libEGL"));   // refused before anything was loaded or set
    shutdown();
    return 0;
}

TEST(OffscreenProcess, TheHookRunsWithoutADisplay) {
    NEED(missing());
    // A display that is not there: asking for it would give other sizes
    EXPECT_EQ(runChild("hook", {{"ZEPRA_OFFSCREEN", "800x600"}, {"DISPLAY", ":99999"}}), "");
    EXPECT_EQ(runChild("hook-unprepared", {{"ZEPRA_OFFSCREEN", "800x600"}, {"DISPLAY", ":99999"}}), "");
}

TEST(OffscreenProcess, StartedProgramsGetNoneOfMesasFiles) {
    NEED(missing());
    EXPECT_EQ(runChild("inherit", {}), "");
}

TEST(OffscreenProcess, NoMemoryForTheFrame) {
#ifdef __SANITIZE_ADDRESS__
    GTEST_SKIP() << "AddressSanitizer ends the program when there is no memory";
#endif
    NEED(missing());
    // No shader cache and few threads: what they take in between would move the limits
    EXPECT_EQ(runChild("memory", {{"LP_NUM_THREADS", "4"}, {"MESA_SHADER_CACHE_DISABLE", "true"}}), "");
}

TEST(OffscreenProcess, WithoutTheHookNothingChanges) {
    EXPECT_EQ(runChild("no-hook", {}), "");
    EXPECT_EQ(runChild("no-hook", {{"ZEPRA_OFFSCREEN", "0"}}), "");
}

TEST(OffscreenProcess, AWindowsProcessIsRefused) {
    int out[2];
    ASSERT_EQ(pipe(out), 0);
    const pid_t server = fork();
    if (server == 0) {
        close(out[0]);
        const std::string number = std::to_string(out[1]);
        const int null = ::open("/dev/null", O_RDWR);
        dup2(null, 2);
        execlp("Xvfb", "Xvfb", "-displayfd", number.c_str(), "-screen", "0", "1280x800x24", "-nolisten", "tcp",
               static_cast<char*>(nullptr));
        _exit(127);
    }
    close(out[1]);
    std::string number;
    for (char c; ::read(out[0], &c, 1) == 1 && c != '\n';) number += c;
    const std::string failure = number.empty() ? "" : runChild("window", {{"DISPLAY", ":" + number}});
    kill(server, SIGTERM);
    waitpid(server, nullptr, 0);
    close(out[0]);
    NEED(number.empty() ? "Xvfb does not start" : "");
    EXPECT_EQ(failure, "");
}

} // namespace

int main(int argc, char** argv) {
    g_self = std::filesystem::read_symlink("/proc/self/exe").string();
    if (argc == 3 && !std::strcmp(argv[1], "--child")) {
        const std::string child = argv[2];
        const std::pair<const char*, int (*)()> children[] = {
            {"hook", hookChild}, {"hook-unprepared", hookUnpreparedChild}, {"no-hook", noHookChild}, {"window", windowChild},
            {"inherit", inheritChild}, {"memory", memoryChild}};
        for (const auto& [name, run] : children) {
            if (child == name) return run();
        }
        return 2;
    }
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
