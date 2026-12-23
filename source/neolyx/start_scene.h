// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// A fixed start-page scene drawn with SoftContext: the NeolyxOS smoke test
// draws it in a window, and the Linux tests check its pixels. It exercises
// every drawing feature a page needs: rectangles, a gradient, rounded
// rectangles, a circle, a path, text, a clipped texture and an offscreen
// render target.

#pragma once

#include "nxgfx/soft/soft_context.h"

#include <string>

namespace Zepra::Neolyx {

constexpr int kSceneWidth = 640;
constexpr int kSceneHeight = 400;

/// Draws the scene at the context's current size (laid out for 640x400)
void drawStartScene(NXRender::SoftContext& ctx, const std::string& footer);

/// Checks known pixels of a frame drawn by drawStartScene at 640x400.
/// Returns "" when they match, else what did not.
std::string verifyStartScene(const NXRender::Soft::Framebuffer& fb);

} // namespace Zepra::Neolyx
