// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file gl_lookup.h
 * @brief The one place that asks the system for OpenGL functions
 *
 * Linux has two ways to a context: GLX (the window) and EGL (offscreen, see
 * platform/linux_offscreen.h). Each promises its functions only for its own
 * contexts, so the lookup goes to the one whose context is current. Callers
 * may keep what they get: with libglvnd (every current distribution) both
 * hand out the same entry points, which go to the context current at the call.
 */

#pragma once

namespace NXRender {

/// The OpenGL function `name` for the context current on this thread. Not
/// null does not mean that the driver has it: ask for the version too.
void* glFunction(const char* name);

/// Whether this thread has a current OpenGL context, of either kind
bool glContextCurrent();

#ifdef __linux__
/// Where offscreen contexts come from. libEGL is not linked: the offscreen
/// platform loads it and says so here. Null functions: no longer there.
void setOffscreenGl(void* (*functionLookup)(const char*), void* (*currentContext)());
#endif

} // namespace NXRender
