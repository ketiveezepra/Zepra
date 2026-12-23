// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file platform.h
 * @brief Platform abstraction interface for NXRender
 */

#pragma once

#include "input/events.h"
#include <functional>
#include <string>

namespace NXRender {


class Platform {
public:
    virtual ~Platform() = default;

    /**
     * @brief Initialize platform window and context
     * @return true if successful
     */
    virtual bool init(int width, int height, const std::string& title) = 0;

    /**
     * @brief Cleanup platform resources
     */
    virtual void shutdown() = 0;

    /**
     * @brief Polls for pending events from the OS
     * This will dispatch events to the internal event system
     */
    virtual void pollEvents() = 0;

    /**
     * @brief Swap buffers (if double buffered)
     */
    virtual void swapBuffers() = 0;
    
    /**
     * @brief Set window title
     */
    virtual void setTitle(const std::string& title) = 0;
    
    /**
     * @brief Set mouse cursor type
     */
    enum class CursorType { Arrow, Hand, Text, Crosshair };
    virtual void setCursor(CursorType type) { (void)type; }

    /**
     * @brief Native window-system handles, for OS integrations such as the
     *        clipboard (X11: Display* and Window). Null/0 when not applicable.
     */
    /**
     * @brief Synchronise buffer swaps with the display refresh, if supported
     */
    virtual void setVSync(bool enabled) { (void)enabled; }

    /**
     * @brief Gives the window the whole screen, or takes it back. False when
     *        the backend cannot.
     */
    virtual bool setFullscreen(bool enabled) { (void)enabled; return false; }
    /// Whether the window has the whole screen now (a window manager may
    /// refuse, or end it by itself)
    virtual bool isFullscreen() const { return false; }

    /**
     * @brief A borderless window that stays above other apps (a
     *        picture-in-picture player); several may be open. The user moves
     *        one by dragging it (let go, it settles in the nearest screen
     *        corner) and resizes it at its edges, keeping its shape. A new one
     *        opens at the bottom right of the main window, above those open
     *        already, at the size the last one had.
     * @param aspect width / height
     * @return its id (> 0), or 0 when the backend has none
     */
    virtual int openFloatingWindow(const std::string& title, float aspect, FloatingInput input) {
        (void)title; (void)aspect; (void)input;
        return 0;
    }
    virtual void closeFloatingWindow(int id) { (void)id; }
    /// Drawing goes to that floating window until endFloatingFrame(); false
    /// when it is not open
    virtual bool beginFloatingFrame(int id, int& width, int& height) { (void)id; (void)width; (void)height; return false; }
    virtual void endFloatingFrame(int id) { (void)id; }

    /**
     * @brief Blocks until an OS event is pending, `wakeFd` becomes readable
     *        (it is then drained), or `timeoutMs` passes (negative: no limit).
     *        Returns false when the platform cannot wait for events, in which
     *        case it returned at once.
     */
    virtual bool waitForEvents(int timeoutMs, int wakeFd) { (void)timeoutMs; (void)wakeFd; return false; }
    /// Whether waitForEvents works here
    virtual bool canWaitForEvents() const { return false; }
    /// Whether the window is mapped and not fully covered
    virtual bool windowVisible() const { return true; }
    /// Whether a floating (picture-in-picture) window is open
    virtual bool floatingWindowOpen() const { return false; }

    virtual void* nativeDisplay() const { return nullptr; }
    virtual unsigned long nativeWindow() const { return 0; }

    /**
     * @brief Receives raw OS events the backend does not handle itself
     *        (X11: XEvent*, e.g. SelectionRequest).
     */
    void setNativeEventHook(std::function<void(void*)> hook) { nativeEventHook_ = std::move(hook); }

protected:
    std::function<void(void*)> nativeEventHook_;
};

// Factory function implemented by backend
Platform* createPlatform();

} // namespace NXRender
