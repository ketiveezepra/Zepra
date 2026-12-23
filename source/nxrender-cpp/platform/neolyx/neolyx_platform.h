// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// NXRender platform backend for NeolyxOS: one window from the NeolyxOS window
// server through libnxwindow, drawn by the software renderer.
//
// libnxwindow model (sdk/nxwindow/nxwindow.h): the window has one XRGB8888
// buffer that keeps its contents between frames; after a commit it is busy
// until NXW_EV_FRAME. presentSoftware() copies only the damaged rectangles;
// while the buffer is busy it remembers the frame and the damage and
// presents again when NXW_EV_FRAME arrives, so no update is lost.
//
// Events: CONFIGURE gives Resize (size change) and Focus/Blur (the ACTIVE
// state bit); CLOSE and DISCONNECTED give Close; pointer buttons are diffed
// into MouseDown/MouseUp; the wheel is vertical only; keys go through
// neolyx_keymap. NeolyxOS has no clipboard, cursor shapes or IME yet
// (window protocol 1.2), so setCursor() does nothing.
//
// Built for NeolyxOS (against the SDK's libnxwindow) and on Linux against
// the fake libnxwindow in test/neolyx_mock for the unit tests.

#pragma once

#include "platform/platform.h"
#include "platform/soft_present.h"
#include "input/events.h"
#include "nxwindow_api.h"

#include <functional>
#include <string>
#include <vector>

namespace NXRender {

class NeolyxPlatform : public Platform, public SoftwarePresenter {
public:
    using EventSink = std::function<void(const Event&)>;

    explicit NeolyxPlatform(EventSink sink);
    ~NeolyxPlatform() override;

    bool init(int width, int height, const std::string& title) override;
    void shutdown() override;
    void pollEvents() override;
    void swapBuffers() override {}
    void setTitle(const std::string& title) override;

    bool presentSoftware(const Soft::Framebuffer& fb, const Soft::IntRect* damage, int count) override;
    bool waitForEventsEx(int timeoutMs) override;

    /// While sockets are open, waits are capped (NeolyxOS cannot wait on a
    /// socket and a window at once yet)
    void setNetworkBusy(bool busy) { networkBusy_ = busy; }

    int width() const { return width_; }
    int height() const { return height_; }
    bool focused() const { return focused_; }
    bool connected() const { return window_ != nullptr; }
    bool framePending() const { return pending_; }
    const nxw_display_info_t& displayInfo() const { return info_; }

    /// Translates one libnxwindow event (public for the unit tests)
    void handleEvent(const nxw_event_t& ev);

private:
    EventSink sink_;
    nxw_display_info_t info_{};
    nxw_window_t* window_ = nullptr;
    int width_ = 0, height_ = 0;
    bool focused_ = false;
    bool networkBusy_ = false;
    uint32_t buttons_ = 0;
    Modifiers mods_;
    // A frame that could not be presented yet (buffer busy)
    bool pending_ = false;
    Soft::Framebuffer pendingFb_;
    std::vector<Soft::IntRect> pendingDamage_;
    bool pendingFull_ = false;

    void emit(const Event& e) { if (sink_) sink_(e); }
    bool tryPresent();
};

} // namespace NXRender
