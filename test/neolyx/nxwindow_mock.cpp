// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "nxwindow_mock.h"

#include <algorithm>
#include <cstring>

namespace nxwmock {

namespace {
State g_state;
// The window pointer is an opaque token; any stable address works
char g_windowToken;
nxw_window_t* token() { return reinterpret_cast<nxw_window_t*>(&g_windowToken); }
}

State& state() { return g_state; }
void reset() { g_state = State{}; }

void pushConfigure(uint32_t w, uint32_t h, uint32_t stateBits) {
    nxw_event_t ev{};
    ev.type = NXW_EV_CONFIGURE;
    ev.window = token();
    ev.configure.width = w;
    ev.configure.height = h;
    ev.configure.state = stateBits;
    g_state.events.push_back(ev);
}

void pushKey(uint8_t scancode, uint8_t ascii, bool pressed, uint8_t mods) {
    nxw_event_t ev{};
    ev.type = NXW_EV_KEY;
    ev.window = token();
    ev.key.scancode = scancode;
    ev.key.ascii = ascii;
    ev.key.pressed = pressed ? 1 : 0;
    ev.key.modifiers = mods;
    g_state.events.push_back(ev);
}

void pushPointer(uint32_t kind, int32_t x, int32_t y, uint32_t buttons, int32_t wheel) {
    nxw_event_t ev{};
    ev.type = NXW_EV_POINTER;
    ev.window = token();
    ev.pointer.kind = kind;
    ev.pointer.x = x;
    ev.pointer.y = y;
    ev.pointer.buttons = buttons;
    ev.pointer.wheel = wheel;
    g_state.events.push_back(ev);
}

void pushSimple(uint32_t type) {
    nxw_event_t ev{};
    ev.type = type;
    ev.window = type == NXW_EV_DISCONNECTED ? nullptr : token();
    g_state.events.push_back(ev);
}

void pushFrameDone() { pushSimple(NXW_EV_FRAME); }

uint32_t pixel(uint32_t x, uint32_t y) { return g_state.pixels[static_cast<size_t>(y) * g_state.width + x]; }

} // namespace nxwmock

using nxwmock::g_state;

extern "C" {

int nxw_connect(nxw_display_info_t* info) {
    if (g_state.connectResult < 0) return g_state.connectResult;
    if (g_state.connected) return -NXW_EISCONN;
    g_state.connected = true;
    if (info) *info = g_state.info;
    return 0;
}

void nxw_disconnect(void) {
    g_state.connected = false;
    g_state.windowExists = false;
}

nx_handle_t nxw_connection_handle(void) { return g_state.connected ? 3 : NX_HANDLE_INVALID; }

int nxw_window_create(const nxw_window_desc_t* desc, nxw_window_t** out) {
    if (!g_state.connected) return -NXW_ENOTCONN;
    if (!desc || !out || !desc->title || desc->width == 0 || desc->height == 0 ||
        desc->width > g_state.info.max_size || desc->height > g_state.info.max_size ||
        std::strlen(desc->title) >= NXW_TITLE_MAX || (desc->flags & ~NXW_WIN_RESIZABLE)) {
        return -NXW_EINVAL;
    }
    g_state.windowExists = true;
    g_state.title = desc->title;
    g_state.width = desc->width;
    g_state.height = desc->height;
    g_state.needFull = true;
    *out = nxwmock::token();
    return 0;
}

int nxw_window_destroy(nxw_window_t* w) {
    if (!g_state.windowExists || w != nxwmock::token()) return -NXW_EBADF;
    g_state.windowExists = false;
    return 0;
}

int nxw_window_set_title(nxw_window_t* w, const char* title) {
    if (!g_state.windowExists || w != nxwmock::token()) return -NXW_EBADF;
    if (!title || std::strlen(title) >= NXW_TITLE_MAX) return -NXW_EINVAL;
    g_state.title = title;
    return 0;
}

int nxw_window_get_size(nxw_window_t* w, uint32_t* width, uint32_t* height, uint32_t* st) {
    if (!g_state.windowExists || w != nxwmock::token()) return -NXW_EBADF;
    if (width) *width = g_state.width;
    if (height) *height = g_state.height;
    if (st) *st = g_state.state;
    return 0;
}

int nxw_frame_begin(nxw_window_t* w, nxw_frame_t* f) {
    if (!g_state.windowExists || w != nxwmock::token()) return -NXW_EBADF;
    if (g_state.busy) {
        g_state.busyRefusals++;
        return -NXW_EBUSY;
    }
    size_t n = static_cast<size_t>(g_state.width) * g_state.height;
    f->full = 0;
    if (g_state.needFull || g_state.pixels.size() != n) {
        g_state.pixels.assign(n, 0);
        g_state.needFull = false;
        f->full = 1;
    }
    f->pixels = g_state.pixels.data();
    f->width = g_state.width;
    f->height = g_state.height;
    f->stride = g_state.width * 4;
    g_state.frameBegun = true;
    g_state.framesBegun++;
    return 0;
}

int nxw_frame_commit(nxw_window_t* w, const nxw_rect_t* rects, uint32_t count) {
    if (!g_state.windowExists || w != nxwmock::token()) return -NXW_EBADF;
    if (!g_state.frameBegun || (count > 0 && !rects)) return -NXW_EINVAL;
    nxwmock::Commit c;
    for (uint32_t i = 0; i < count; i++) c.rects.push_back(rects[i]);
    g_state.commits.push_back(c);
    g_state.frameBegun = false;
    g_state.busy = true;
    return 0;
}

int nxw_poll_event(nxw_event_t* ev) {
    if (!ev) return -NXW_EINVAL;
    if (g_state.events.empty()) return 0;
    *ev = g_state.events.front();
    g_state.events.pop_front();
    if (ev->type == NXW_EV_FRAME) g_state.busy = false;
    if (ev->type == NXW_EV_CONFIGURE &&
        (ev->configure.width != g_state.width || ev->configure.height != g_state.height)) {
        g_state.width = ev->configure.width;
        g_state.height = ev->configure.height;
        g_state.needFull = true;
    }
    if (ev->type == NXW_EV_CONFIGURE) g_state.state = ev->configure.state;
    return 1;
}

int nxw_wait_event(nxw_event_t* ev, uint64_t timeout_ms) {
    (void)timeout_ms;
    return nxw_poll_event(ev);
}

} // extern "C"
