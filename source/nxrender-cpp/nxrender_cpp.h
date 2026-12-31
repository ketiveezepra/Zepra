/**
 * @file nxrender_cpp.h
 * @brief NXRender - C++ Rendering Framework for ZepraBrowser
 *
 * Main header that includes all NXRender components.
 *
 * @copyright 2024-2025 KetiveeAI
 */

#pragma once

#include <functional>
#include <memory>
#include <string>
#include <cstdint>

// Core types
#include "nxgfx/color.h"
#include "nxgfx/primitives.h"
#include "nxgfx/context.h"
#include "nxgfx/text.h"

// Compositor
#include "core/surface.h"
#include "core/layer.h"
#include "core/compositor.h"

// Widgets
#include "widgets/widget.h"
#include "widgets/button.h"
#include "widgets/label.h"
#include "widgets/textfield.h"
#include "widgets/container.h"

// Layout
#include "layout/constraints.h"
#include "layout/layout.h"
#include "layout/flexbox.h"

// Theme
#include "theme/colors.h"
#include "theme/theme.h"

// Input
#include "input/events.h"
#include "input/mouse.h"
#include "input/keyboard.h"

namespace NXRender {

class Platform;   // platform/platform.h

// =========================================================================
// Init Options
// =========================================================================

struct InitOptions {
    int width = 1280;
    int height = 720;
    const char* title = "Zepra Browser";
    bool vsync = true;
    bool debugOverlay = false;
    float dpiScale = 1.0f;
    bool hardwareAccel = true;
};

// =========================================================================
// Frame Statistics
// =========================================================================

struct FrameStats {
    uint64_t frameCount = 0;
    float frameTimeMs = 0.0f;
    float avgFps = 0.0f;
    float minFrameTimeMs = 999.0f;
    float maxFrameTimeMs = 0.0f;
    uint32_t drawCalls = 0;
    uint32_t layerCount = 0;
    uint32_t widgetCount = 0;
};

// =========================================================================
// Framework API
// =========================================================================

/**
 * @brief Initialize NXRender with default options
 */
bool init(int width, int height);

/**
 * @brief Initialize NXRender with full options
 */
bool initWithOptions(const InitOptions& options);

/**
 * @brief The next initWithOptions() uses this platform instead of making the
 *        system's own (main thread; for a process without a window). It is used
 *        once, also when that initialization fails.
 */
void usePlatform(std::unique_ptr<Platform> platform);

/**
 * @brief Whether the framework is initialized and running
 */
bool isInitialized();

/**
 * @brief Shutdown NXRender and release all resources
 */
void shutdown();

/**
 * @brief Resize the viewport (propagates to GPU context + compositor)
 */
void resize(int width, int height);

/**
 * @brief Current viewport dimensions
 */
int viewportWidth();
int viewportHeight();

/**
 * @brief DPI scale factor (1.0 = standard, 2.0 = Retina/HiDPI)
 */
float dpiScale();
void setDpiScale(float scale);

/**
 * @brief Physical pixel dimensions (viewport * dpiScale)
 */
int physicalWidth();
int physicalHeight();

/**
 * @brief Get the main compositor
 */
Compositor* compositor();

/**
 * @brief Get the current theme
 */
Theme* theme();

/**
 * @brief Get the GPU context
 */
GpuContext* gpuContext();

// =========================================================================
// Event / Render Callbacks
// =========================================================================

using EventCallback = std::function<void(const Event&)>;
using RenderCallback = std::function<void()>;
using ResizeCallback = std::function<void(int width, int height)>;

void setEventHandler(EventCallback handler);
void setRenderCallback(RenderCallback callback);
/// Called once the frame is on screen: the time to draw the floating window,
/// since changing the drawable before that can lose the frame
void setAfterFrameCallback(RenderCallback callback);
void setResizeCallback(ResizeCallback callback);
/**
 * @brief Called on the main thread in every round of run() and runWhile(),
 *        nested ones too, right after the events and whether or not a frame
 *        follows: for work of other threads that must not wait for the next
 *        frame. Such a thread queues the work, then calls wakeLoop(). The
 *        callback must not block, and must not replace itself.
 */
void setLoopCallback(std::function<void()> callback);

// =========================================================================
// Frame Control
// =========================================================================

/**
 * @brief Process pending platform events
 */
void processEvents();

/**
 * @brief Render one frame (beginFrame → render → user callback → endFrame → swap)
 */
void render();

/**
 * @brief Run the main loop (blocking). Calls processEvents + render each iteration.
 *
 * Where the platform can wait for events (X11), a frame is drawn only when
 * one was asked for: an input or window event, requestFrame(), wake(), or
 * the time given to scheduleFrameIn() passing; in between the loop sleeps.
 * Elsewhere every iteration draws, at most 60 frames a second.
 */
void run();

/**
 * @brief The same loop as run(), for as long as keepRunning() says so (or
 *        until quit): a nested loop that keeps the window alive while the
 *        caller waits for the user (a page's alert() blocks its script).
 *        keepRunning is asked before and after each round of events.
 */
void runWhile(const std::function<bool()>& keepRunning);

/**
 * @brief Ask for another frame as soon as the frame rate allows (main thread;
 *        call it from the render callback while something animates)
 */
void requestFrame();

/**
 * @brief Ask for a frame within `ms` milliseconds at the latest (main thread).
 *        The earliest of the times asked for since the last frame wins.
 */
void scheduleFrameIn(double ms);

/**
 * @brief Ask for a frame from any thread, waking the loop if it sleeps
 *        (a download, decode or script result is ready for the main thread)
 */
void wake();

/**
 * @brief Another round of the loop from any thread, without asking for a
 *        frame: events and the loop callback run at once, even between two
 *        frames. Where idleWaitSupported() is false it does nothing, and the
 *        next round comes with the next frame.
 */
void wakeLoop();

/**
 * @brief The descriptor wake() and wakeLoop() write to, made by the first call
 *        of any of the three (any thread); -1 where there is none. Only for
 *        listing it before a sandbox that refuses unknown descriptors: the
 *        loop alone reads it, and it is never closed.
 */
int wakeDescriptor();

/**
 * @brief Whether the window can be seen (false while minimised or fully
 *        covered, where the platform reports it). A hidden window gets at
 *        most 4 frames a second.
 */
bool windowVisible();

/**
 * @brief Whether run() sleeps between requested frames on this platform
 *        (false: it draws continuously at 60 frames a second)
 */
bool idleWaitSupported();

/**
 * @brief Signal the main loop to stop
 */
void requestQuit();

/**
 * @brief Whether a quit has been requested
 */
bool shouldQuit();

/**
 * @brief Set mouse cursor type
 */
enum class CursorType { Arrow, Hand, Text };
void setCursor(CursorType type);

/**
 * @brief Give the main window the whole screen, or take it back; false when
 *        the platform cannot. isFullscreen() is what the window has now.
 */
bool setFullscreen(bool enabled);
bool isFullscreen();

/// Floating windows: see Platform::openFloatingWindow (0: none here)
int openFloatingWindow(const std::string& title, float aspect, FloatingInput input);
void closeFloatingWindow(int id);
bool beginFloatingFrame(int id, int& width, int& height);
void endFloatingFrame(int id);

/**
 * @brief Native window-system handles of the main window (X11: Display*,
 *        Window), for OS integrations such as the clipboard. Null/0 elsewhere.
 */
void* nativeDisplay();
unsigned long nativeWindow();

/**
 * @brief Receive raw OS events the platform backend does not handle itself
 *        (X11: XEvent*, e.g. SelectionRequest).
 */
void setNativeEventHook(std::function<void(void*)> hook);

// =========================================================================
// Debug Overlay
// =========================================================================

void setDebugOverlay(bool enabled);
bool debugOverlayEnabled();

// =========================================================================
// Frame Stats
// =========================================================================

const FrameStats& frameStats();
void resetFrameStats();

} // namespace NXRender
