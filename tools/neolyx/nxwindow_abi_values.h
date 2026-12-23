/*
 * The layout facts of the libnxwindow API that Zepra relies on, as one list.
 * Included once with the NeolyxOS SDK's nxwindow.h and once with Zepra's copy
 * (source/nxrender-cpp/platform/neolyx/nxwindow_api.h); nxwindow_abi_check.sh
 * compares the two lists.
 *
 * Copyright (c) 2026 KetiveeAI. Licensed under KPL-2.0.
 */
#include <stddef.h>

#define ABI_VALUES(X) \
    X(sizeof(nxw_rect_t)) X(sizeof(nxw_display_info_t)) X(sizeof(nxw_window_desc_t)) \
    X(sizeof(nxw_frame_t)) X(sizeof(nxw_event_t)) \
    X(offsetof(nxw_display_info_t, max_size)) X(offsetof(nxw_window_desc_t, flags)) \
    X(offsetof(nxw_frame_t, stride)) X(offsetof(nxw_frame_t, full)) \
    X(offsetof(nxw_event_t, configure.state)) X(offsetof(nxw_event_t, key.modifiers)) \
    X(offsetof(nxw_event_t, key.time_ms)) X(offsetof(nxw_event_t, pointer.buttons)) \
    X(offsetof(nxw_event_t, pointer.wheel)) X(offsetof(nxw_event_t, open_path.path)) \
    X(NXW_EV_CONFIGURE) X(NXW_EV_CLOSE) X(NXW_EV_KEY) X(NXW_EV_POINTER) X(NXW_EV_FRAME) \
    X(NXW_EV_ERROR) X(NXW_EV_DISCONNECTED) X(NXW_EV_OPEN_PATH) \
    X(NXW_PTR_MOTION) X(NXW_PTR_BUTTON) X(NXW_PTR_ENTER) X(NXW_PTR_LEAVE) X(NXW_PTR_WHEEL) \
    X(NXW_BUTTON_LEFT) X(NXW_BUTTON_RIGHT) X(NXW_BUTTON_MIDDLE) \
    X(NXW_MOD_SHIFT) X(NXW_MOD_CTRL) X(NXW_MOD_ALT) X(NXW_MOD_NX) \
    X(NXW_STATE_ACTIVE) X(NXW_WIN_RESIZABLE) X(NXW_DAMAGE_MAX) X(NXW_TITLE_MAX) \
    X(NXW_SIZE_MAX) X(NXW_PATH_MAX) X((long)NXW_POS_AUTO) \
    X(NXW_EBUSY) X(NXW_EISCONN) X(NXW_ENOTCONN) X(NXW_ENOENT) X(NXW_EINVAL) \
    X(NXWL_API_MAJOR) X(sizeof(nx_handle_t))

#define ABI_AS_ITEM(v) (long)(v),
#define ABI_AS_NAME(v) #v,
