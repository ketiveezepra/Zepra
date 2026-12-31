// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file linux_offscreen.h
 * @brief OpenGL without a window or a display, drawn by the processor
 *
 * For painting pages in processes that have no display and no graphics card.
 * The context is Mesa's software renderer (llvmpipe) through EGL. libEGL is
 * loaded when the first context is asked for, never linked: a system without
 * it gets an error from create(), and a process that asks for none is as if
 * this file did not exist.
 *
 * No graphics card is opened, not even while EGL looks for one. For that,
 * create() sets __EGL_VENDOR_LIBRARY_FILENAMES (so that only Mesa's EGL is
 * loaded, not NVIDIA's) and GALLIUM_DRIVER, and unsets
 * MESA_LOADER_DRIVER_OVERRIDE, while it opens EGL, and puts them back. Other
 * threads must not read or change the environment meanwhile: make the
 * first context before any thread starts. A process with a window must not make one; create()
 * refuses when the calling thread has a GLX context.
 *
 * A sandboxed process starts with sandboxEnvironment(), makes its first context
 * and calls releaseDriverFiles() before the sandbox. Afterwards it can draw
 * anything new, resize, and make more contexts, also when it has none left.
 *
 * Threads: a context is used and destroyed on the thread that made it, and
 * every context of a process is made on one thread. Calls from another thread
 * fail.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace NXRender {

class OffscreenContext {
public:
    /// The longest side of a frame, and the most pixels in one (256 MB of colour)
    static constexpr int kMaxSide = 16384;
    static constexpr int64_t kMaxPixels = int64_t(1) << 26;
    static constexpr int kBytesPerPixel = 4;

    /// Whether a frame may have this size: at least 1x1, within the limits above
    static bool validSize(int width, int height);

    /// A context with a frame of this size, current on this thread. Null with
    /// `error` set when there is none; what was current before then still is.
    /// `library`: for the tests.
    static std::unique_ptr<OffscreenContext> create(int width, int height, std::string& error,
                                                    const char* library = "libEGL.so.1");
    ~OffscreenContext();
    OffscreenContext(const OffscreenContext&) = delete;
    OffscreenContext& operator=(const OffscreenContext&) = delete;

    /// OpenGL calls of this thread go to this context from now on
    bool makeCurrent();
    bool isCurrent() const;

    /// A new frame of this size, its content undefined; the context, with its
    /// textures and programs, stays, and is current afterwards. False when the
    /// size is not valid or there is no memory: the old frame then stays. The
    /// frame's memory, and that of its copy in readFrame(), is taken here; what
    /// the driver needs to draw comes later, and drawing may be lost without it.
    /// Forgets OpenGL errors nobody asked about.
    /// The viewport is the caller's to set, as with a window.
    bool resize(int width, int height);
    int width() const { return width_; }
    int height() const { return height_; }

    /// The bytes readFrame() needs for rows `stride` bytes apart (the last row
    /// has no padding); 0 when the stride is too short or the sum overflows
    size_t frameBytes(size_t stride) const;

    /// Finishes the drawing and copies the frame to `pixels`: four bytes a
    /// pixel in the order red, green, blue, 255; the top row first, each row
    /// `stride` bytes after the one before. Only writes to `pixels`, and only
    /// the pixels, not the padding; it never reads them, so that the memory may be
    /// shared with another process. False, with nothing written, when the
    /// context is not current, or `size` is below frameBytes(stride).
    /// Framebuffer, buffer and pixel store bindings are left as they were.
    bool readFrame(void* pixels, size_t stride, size_t size);

    /// The driver, e.g. "llvmpipe (LLVM 22.1.2, 256 bits)"
    const std::string& renderer() const { return renderer_; }

    /// What a sandboxed process has in its environment from its start, as
    /// "NAME=value": no shader cache on the disk, and few drawing threads
    static std::vector<std::string> sandboxEnvironment();

    /// Before a sandbox that refuses unknown open files and devices. Mesa keeps
    /// some open that only serve to share frames with other processes
    /// (/dev/udmabuf, shared memory). Each becomes /dev/null under the same
    /// number, for good, so that Mesa never meets another file there. `numbers`
    /// gets them; empty when there are none. Every file opened anywhere in the
    /// process while create() opened EGL is taken for Mesa's: nothing else may
    /// open one then. EGL stays open from now on, without a context too: it could
    /// not be opened again. False when /proc/self/fd or /dev/null cannot be opened.
    bool releaseDriverFiles(std::vector<int>& numbers);

    /// Whether a GL_RENDERER string is one of Mesa's software renderers
    static bool isSoftwareRenderer(const std::string& renderer);

private:
    OffscreenContext() = default;
    bool start(int width, int height, std::string& error);
    bool copyFrame(int width, int height, uint8_t* to);
    bool onOwnThread() const { return std::this_thread::get_id() == thread_; }

    struct Egl;
    std::shared_ptr<Egl> egl_;   // shared by every context; the last one closes the display
    void* config_ = nullptr;
    void* context_ = nullptr;
    void* surface_ = nullptr;
    int width_ = 0, height_ = 0;
    std::string renderer_;
    std::vector<uint8_t> rows_;   // the frame as GL gives it, bottom row first
    std::thread::id thread_ = std::this_thread::get_id();
};

} // namespace NXRender
