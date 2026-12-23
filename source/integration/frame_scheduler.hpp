// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

/**
 * @file frame_scheduler.hpp
 * @brief When the browser needs its next frame
 *
 * A frame is drawn when something asked for one: input, a window change, a
 * background load finishing (NXRender::wake), an animation, a script timer
 * coming due or the caret blinking. Otherwise the main loop sleeps, so an
 * idle window uses next to no CPU. See NXRender::requestFrame/scheduleFrameIn.
 */

#include <limits>

namespace ZepraBrowser::FrameSchedule {

/// Half a caret blink cycle (lit, then dark)
constexpr double kCaretBlinkMs = 500.0;
/// The longest an idle window goes without a frame. Work that has no wake-up
/// of its own (saving history, localStorage, the media controls hiding)
/// happens within this time.
constexpr double kIdleRefreshMs = 1000.0;

constexpr double kNever = std::numeric_limits<double>::infinity();

/// What the current page and the browser's chrome need, after a frame
struct Demand {
    bool animating = false;        ///< something moves every frame (loads, animations, media, rAF)
    double nextDeadlineMs = kNever;///< steady-clock ms of the next script timer, if any
    bool caretShown = false;       ///< a focused text field shows a blinking caret
    double caretEpochMs = 0;       ///< when that caret's blink last restarted
};

/// Milliseconds until the next frame is needed: 0 for "as soon as the frame
/// rate allows", otherwise a wait of at most kIdleRefreshMs
double delayUntilNextFrame(const Demand& demand, double nowMs);

/// Whether a caret whose blink restarted at `epochMs` is lit at `nowMs`
bool caretLit(double nowMs, double epochMs);

} // namespace ZepraBrowser::FrameSchedule
