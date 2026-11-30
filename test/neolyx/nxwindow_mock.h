// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// A fake libnxwindow for testing the NeolyxOS backend on Linux. It has the
// same C functions as the real library (platform/neolyx/nxwindow_api.h),
// keeps one window with a real pixel buffer, records every commit and hands
// out scripted events. Behaviour follows sdk/nxwindow/nxwindow.h: a commit
// makes the buffer busy until an NXW_EV_FRAME event is delivered; a size
// change gives a new zeroed buffer with frame.full = 1.

#pragma once

#include "platform/neolyx/nxwindow_api.h"

#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace nxwmock {

struct Commit {
    std::vector<nxw_rect_t> rects;  // empty: whole buffer
};

struct State {
    bool connected = false;
    bool windowExists = false;
    std::string title;
    uint32_t width = 0, height = 0, state = NXW_STATE_ACTIVE;
    nxw_display_info_t info{1, 1, 1024, 768, 8, 4096};
    int connectResult = 0;        // < 0: nxw_connect fails with it
    bool busy = false;            // waiting for FRAME
    bool needFull = true;         // next frame_begin gives a new buffer
    bool frameBegun = false;
    std::vector<uint32_t> pixels; // stride == width * 4
    std::vector<Commit> commits;
    std::deque<nxw_event_t> events;
    int framesBegun = 0;
    int busyRefusals = 0;
};

State& state();
void reset();

/// Queues events, as the window server would send them
void pushConfigure(uint32_t w, uint32_t h, uint32_t stateBits);
void pushKey(uint8_t scancode, uint8_t ascii, bool pressed, uint8_t mods);
void pushPointer(uint32_t kind, int32_t x, int32_t y, uint32_t buttons, int32_t wheel = 0);
void pushSimple(uint32_t type);
/// Delivers FRAME (the server presented the last commit): the buffer is free
void pushFrameDone();

uint32_t pixel(uint32_t x, uint32_t y);

} // namespace nxwmock
