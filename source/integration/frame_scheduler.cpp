// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "frame_scheduler.hpp"

#include <algorithm>
#include <cmath>

namespace ZepraBrowser::FrameSchedule {

double delayUntilNextFrame(const Demand& demand, double nowMs) {
    if (demand.animating) return 0;
    double wait = kIdleRefreshMs;
    if (demand.nextDeadlineMs != kNever) wait = std::min(wait, demand.nextDeadlineMs - nowMs);
    if (demand.caretShown) {
        // The next lit/dark flip
        double sinceEpoch = std::max(0.0, nowMs - demand.caretEpochMs);
        double toFlip = kCaretBlinkMs - std::fmod(sinceEpoch, kCaretBlinkMs);
        wait = std::min(wait, toFlip);
    }
    return std::max(0.0, wait);
}

bool caretLit(double nowMs, double epochMs) {
    double since = std::max(0.0, nowMs - epochMs);
    return static_cast<long long>(since / kCaretBlinkMs) % 2 == 0;
}

} // namespace ZepraBrowser::FrameSchedule
