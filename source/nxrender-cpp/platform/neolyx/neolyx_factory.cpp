// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// createPlatform() for NeolyxOS builds (ZEPRA_PLATFORM_BACKEND=neolyx): the
// NXRender event system receives the window's events. Not built elsewhere,
// where linux_x11.cpp, windows_wgl.cpp or macos_cocoa.mm define it.

#include "neolyx_platform.h"

namespace NXRender {

void dispatchEvent(const Event& event);  // nxrender.cpp

Platform* createPlatform() {
    return new NeolyxPlatform([](const Event& e) { dispatchEvent(e); });
}

} // namespace NXRender
