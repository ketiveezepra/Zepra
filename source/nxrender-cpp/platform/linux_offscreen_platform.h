// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file linux_offscreen_platform.h
 * @brief The whole browser without a window: a test hook
 *
 * With ZEPRA_OFFSCREEN=1 set, the browser draws every frame in an offscreen
 * context (linux_offscreen.h) and touches no display: no window, clipboard,
 * drag and drop, mouse cursor or floating windows, and no input. It is there to
 * compare pages with the window's (with ZEPRA_CAPTURE) and is not a way to browse.
 * ZEPRA_OFFSCREEN=<width>x<height> also says how large the screen is that the
 * browser and its pages believe in (1920x1080 otherwise). Unset, empty or 0:
 * nothing changes. Set and not possible: the browser ends with an error,
 * it does not open a window instead.
 */

#pragma once

#include "platform/platform.h"

namespace NXRender {

struct OffscreenScreen {
    bool asked = false;
    int width = 1920, height = 1080;
};
/// What a value of ZEPRA_OFFSCREEN asks for (null: unset)
OffscreenScreen parseOffscreenScreen(const char* value);
/// The value this process started with
const OffscreenScreen& offscreenScreen();

/// Opens the software renderer when ZEPRA_OFFSCREEN asks for it, which changes the
/// environment for a moment: a program with threads calls this before it starts one.
/// False, with the reason on stderr, when that is not possible.
bool prepareOffscreenPlatform();
/// Without prepareOffscreenPlatform(), its init() does that
Platform* createOffscreenPlatform();

} // namespace NXRender
