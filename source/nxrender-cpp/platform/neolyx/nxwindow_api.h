// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// The libnxwindow API that the NeolyxOS backend uses.
//
// NeolyxOS builds (ZEPRA_TARGET_NEOLYXOS, NEOLYXOS_ROOT set) include the
// SDK's own <nxwindow.h>. Every other build, Linux CI included, uses the
// declarations below so the backend compiles and its unit tests run against
// a fake libnxwindow (test/neolyx_mock).
//
// The declarations are copied from the NeolyxOS SDK, libnxwindow API 1.1:
//   sdk/nxwindow/nxwindow.h and sdk/nxwindow/nxwin_proto.h (protocol 1.1),
//   kernel/include/core/nx_ipc.h (nx_handle_t, NX_WAIT_FOREVER)
//   Copyright (c) 2025 KetiveeAI, SPDX-License-Identifier: MIT
// Only the parts this backend uses are copied; layouts must not drift:
// tools/neolyx/nxwindow_abi_check compares these sizes and offsets with the
// SDK's when NEOLYXOS_ROOT is set (ctest NeolyxNxwindowAbiCheck).

#pragma once

#if defined(ZEPRA_NEOLYX_REAL_NXWINDOW)

#define ZEPRA_NEOLYX_WITH_NXWINDOW 1
#include "../../../platform/src/os/neolyx_c_headers.h"

#else

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* nx_ipc.h */
typedef int32_t nx_handle_t;
#define NX_HANDLE_INVALID 0
#define NX_WAIT_FOREVER 0xFFFFFFFFFFFFFFFFULL

/* nxwin_proto.h */
#define NXW_TITLE_MAX          64
#define NXW_DAMAGE_MAX         16
#define NXW_SIZE_MAX           4096
#define NXW_PATH_MAX           256
#define NXW_POS_AUTO           ((int32_t)(-2147483647 - 1))
#define NXW_WIN_RESIZABLE      0x1u
#define NXW_STATE_MAXIMIZED    0x1u
#define NXW_STATE_TILED        0x2u
#define NXW_STATE_ACTIVE       0x4u
#define NXW_PTR_MOTION         1u
#define NXW_PTR_BUTTON         2u
#define NXW_PTR_ENTER          3u
#define NXW_PTR_LEAVE          4u
#define NXW_PTR_WHEEL          5u
#define NXW_BUTTON_LEFT        0x1u
#define NXW_BUTTON_RIGHT       0x2u
#define NXW_BUTTON_MIDDLE      0x4u
#define NXW_MOD_SHIFT          0x1u
#define NXW_MOD_CTRL           0x2u
#define NXW_MOD_ALT            0x4u
#define NXW_MOD_NX             0x8u
#define NXW_EBADF              9
#define NXW_ENOMEM             12
#define NXW_EINVAL             22

typedef struct {
    int32_t  x, y;
    uint32_t w, h;
} nxw_rect_t;

/* nxwindow.h */
#define NXWL_API_MAJOR 1
#define NXWL_API_MINOR 1
#define NXW_ENOENT      2
#define NXW_EBUSY       16
#define NXW_EPIPE       32
#define NXW_ENOSYS      38
#define NXW_ETIMEDOUT   110
#define NXW_EPROTO      71
#define NXW_EISCONN     106
#define NXW_ENOTCONN    107

typedef struct nxw_window nxw_window_t;

typedef struct {
    uint16_t proto_major, proto_minor;
    uint32_t screen_w, screen_h;
    uint32_t max_windows;
    uint32_t max_size;
} nxw_display_info_t;

typedef struct {
    const char *title;
    uint32_t    width, height;
    int32_t     x, y;
    uint32_t    flags;
} nxw_window_desc_t;

typedef struct {
    uint32_t *pixels;
    uint32_t  width, height;
    uint32_t  stride;
    int       full;
} nxw_frame_t;

#define NXW_EV_CONFIGURE     1
#define NXW_EV_CLOSE         2
#define NXW_EV_KEY           3
#define NXW_EV_POINTER       4
#define NXW_EV_FRAME         5
#define NXW_EV_ERROR         6
#define NXW_EV_DISCONNECTED  7
#define NXW_EV_OPEN_PATH     8

typedef struct {
    uint32_t      type;
    nxw_window_t *window;
    union {
        struct { uint32_t width, height, state; } configure;
        struct { uint32_t commit_seq; uint64_t time_ms; } frame;
        struct { uint8_t scancode, ascii, pressed, modifiers; uint32_t time_ms; } key;
        struct { uint32_t kind; int32_t x, y; uint32_t buttons; int32_t wheel; uint32_t time_ms; } pointer;
        struct { uint16_t op; int32_t code; } error;
        struct { char path[NXW_PATH_MAX]; } open_path;
    };
} nxw_event_t;

int nxw_connect(nxw_display_info_t *info);
void nxw_disconnect(void);
nx_handle_t nxw_connection_handle(void);
int nxw_window_create(const nxw_window_desc_t *desc, nxw_window_t **out);
int nxw_window_destroy(nxw_window_t *w);
int nxw_window_set_title(nxw_window_t *w, const char *title);
int nxw_window_get_size(nxw_window_t *w, uint32_t *width, uint32_t *height, uint32_t *state);
int nxw_frame_begin(nxw_window_t *w, nxw_frame_t *f);
int nxw_frame_commit(nxw_window_t *w, const nxw_rect_t *rects, uint32_t count);
int nxw_poll_event(nxw_event_t *ev);
int nxw_wait_event(nxw_event_t *ev, uint64_t timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* ZEPRA_NEOLYX_REAL_NXWINDOW */
