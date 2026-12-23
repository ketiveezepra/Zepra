// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// Software presentation, for platforms with no OpenGL (NeolyxOS, headless).
//
// A backend that implements this takes the CPU framebuffer of SoftContext
// (nxgfx/soft) and shows it. It is a separate interface rather than more
// virtuals on Platform so the GL backends stay untouched; the browser asks
// `dynamic_cast<SoftwarePresenter*>(platform)` once at start, or the
// NeolyxOS build creates a backend that is known to implement it.

#pragma once

#include "nxgfx/soft/framebuffer.h"

namespace NXRender {

class SoftwarePresenter {
public:
    virtual ~SoftwarePresenter() = default;

    /// Shows fb. damage lists the rectangles that changed since the last
    /// present (count 0: everything). fb must stay valid until the next
    /// call: a backend whose window is busy keeps it and presents later.
    /// False when the window is gone.
    virtual bool presentSoftware(const Soft::Framebuffer& fb, const Soft::IntRect* damage, int count) = 0;

    /// Waits up to timeoutMs for window events and dispatches them;
    /// true when at least one arrived
    virtual bool waitForEventsEx(int timeoutMs) = 0;
};

} // namespace NXRender
