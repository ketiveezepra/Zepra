// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "start_scene.h"

#include <cstdio>
#include <cstdlib>

namespace Zepra::Neolyx {

using NXRender::Color;
using NXRender::Point;
using NXRender::Rect;

namespace {
const Color kBar(0x1E, 0x29, 0x3B);
const Color kWhite(0xFF, 0xFF, 0xFF);
const Color kIndigo(0x63, 0x66, 0xF1);
const Color kPink(0xEC, 0x48, 0x99);
const Color kBox(0xF1, 0xF5, 0xF9);
const Color kBoxEdge(0xCB, 0xD5, 0xE1);
const Color kGrey(0x64, 0x74, 0x8B);
const Color kGreen(0x22, 0xC5, 0x5E);
const Color kRed(0xEF, 0x44, 0x44);
const Color kTeal(0x14, 0xB8, 0xA6);
}

void drawStartScene(NXRender::SoftContext& ctx, const std::string& footer) {
    ctx.beginFrame();
    ctx.clear(kWhite);

    // Title bar with the name and a status dot
    ctx.fillRect(Rect(0, 0, 640, 48), kBar);
    ctx.drawText("Zepra", 16, 12, kWhite, 24);
    ctx.fillCircle(612, 24, 10, kGreen);

    // Banner
    ctx.fillRectGradient(Rect(0, 48, 640, 120), kIndigo, kPink, true);
    ctx.drawText("Welcome to NeolyxOS", 180, 96, kWhite, 16);

    // Search box
    ctx.fillRoundedRect(Rect(120, 190, 400, 44), kBox, 22);
    ctx.strokeRoundedRect(Rect(120, 190, 400, 44), kBoxEdge, 22, 1);
    ctx.drawText("Search or type a URL", 150, 204, kGrey, 16);

    // A 2x2 checker texture scaled to 64x64, clipped to its left half
    const uint8_t checker[16] = {
        0x00, 0x00, 0xFF, 0xFF,  0xFF, 0xFF, 0xFF, 0xFF,
        0xFF, 0xFF, 0xFF, 0xFF,  0x00, 0x00, 0xFF, 0xFF,
    };
    auto tex = ctx.createTexture(2, 2, checker);
    ctx.pushClip(Rect(40, 280, 32, 64));
    ctx.drawTexture(tex, Rect(40, 280, 64, 64));
    ctx.popClip();
    ctx.destroyTexture(tex);

    // A triangle path
    ctx.fillPath({Point(320, 290), Point(370, 360), Point(270, 360)}, kRed);

    // An offscreen surface drawn into the page (how layers composite)
    auto layer = ctx.createRenderTarget(60, 60);
    ctx.setRenderTarget(layer);
    ctx.clear(Color(0, 0, 0, 0));
    ctx.fillRoundedRect(Rect(0, 0, 60, 60), kTeal, 12);
    ctx.setRenderTarget(0);
    ctx.drawTexture(layer, Rect(500, 285, 60, 60));
    ctx.destroyRenderTarget(layer);

    // Footer: where the page came from
    ctx.drawLine(0, 379.5f, 640, 379.5f, kBoxEdge, 1);
    ctx.drawText(footer, 8, 384, kGrey, 12);
    ctx.endFrame();
}

namespace {
struct Expect { int x, y; uint8_t r, g, b; int tolerance; const char* what; };
}

std::string verifyStartScene(const NXRender::Soft::Framebuffer& fb) {
    if (fb.width != kSceneWidth || fb.height != kSceneHeight || !fb.pixels) return "frame has the wrong size";
    static const Expect kExpect[] = {
        {4, 4, 0x1E, 0x29, 0x3B, 2, "title bar"},
        {612, 24, 0x22, 0xC5, 0x5E, 2, "status dot"},
        {1, 150, 0x63, 0x66, 0xF1, 6, "banner left (gradient start)"},
        {638, 150, 0xEC, 0x48, 0x99, 6, "banner right (gradient end)"},
        {470, 212, 0xF1, 0xF5, 0xF9, 2, "search box fill"},
        {121, 191, 0xFF, 0xFF, 0xFF, 2, "search box rounded corner (outside)"},
        {44, 284, 0x00, 0x00, 0xFF, 2, "texture top-left (blue)"},
        {44, 330, 0xFF, 0xFF, 0xFF, 2, "texture bottom-left (white)"},
        {90, 284, 0xFF, 0xFF, 0xFF, 2, "texture right half clipped away"},
        {320, 340, 0xEF, 0x44, 0x44, 2, "triangle"},
        {280, 300, 0xFF, 0xFF, 0xFF, 2, "outside triangle"},
        {530, 315, 0x14, 0xB8, 0xA6, 2, "offscreen layer"},
        {501, 286, 0xFF, 0xFF, 0xFF, 40, "offscreen layer corner (rounded, transparent)"},
        {600, 395, 0xFF, 0xFF, 0xFF, 2, "page background"},
    };
    char buf[160];
    for (const auto& e : kExpect) {
        uint32_t p = fb.at(e.x, e.y);
        int r = NXRender::Soft::redOf(p), g = NXRender::Soft::greenOf(p), b = NXRender::Soft::blueOf(p);
        if (std::abs(r - e.r) > e.tolerance || std::abs(g - e.g) > e.tolerance || std::abs(b - e.b) > e.tolerance) {
            std::snprintf(buf, sizeof(buf), "%s at (%d,%d) is #%02X%02X%02X, expected #%02X%02X%02X",
                          e.what, e.x, e.y, r, g, b, e.r, e.g, e.b);
            return buf;
        }
    }
    // Text: the title must have put white pixels into the bar
    int lit = 0;
    for (int y = 12; y < 36; y++) {
        for (int x = 16; x < 120; x++) lit += fb.at(x, y) == 0x00FFFFFFu;
    }
    if (lit < 50) return "title text was not drawn";
    return std::string();
}

} // namespace Zepra::Neolyx
