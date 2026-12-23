// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

// Where floating (picture-in-picture) windows go on the screen: a new one at
// the bottom right of the browser, above those already there; one dropped
// after a move settles in the nearest screen corner, next to any window that
// holds that corner already. Plain geometry, no window system: the platform
// backends call it and the tests check it.

#include <algorithm>
#include <vector>

namespace NXRender::FloatingLayout {

struct Box {
    int x = 0, y = 0, w = 0, h = 0;
};

inline bool overlaps(const Box& a, const Box& b, int gap = 0) {
    return a.x < b.x + b.w + gap && b.x < a.x + a.w + gap && a.y < b.y + b.h + gap && b.y < a.y + a.h + gap;
}

inline bool overlapsAny(const Box& a, const std::vector<Box>& others, int gap, const Box** hit = nullptr) {
    for (const Box& o : others) {
        if (overlaps(a, o, gap)) {
            if (hit) *hit = &o;
            return true;
        }
    }
    return false;
}

inline Box clampTo(const Box& screen, Box b) {
    b.x = std::clamp(b.x, screen.x, std::max(screen.x, screen.x + screen.w - b.w));
    b.y = std::clamp(b.y, screen.y, std::max(screen.y, screen.y + screen.h - b.h));
    return b;
}

/// A new w x h window: at the bottom right of `anchor` (the browser window),
/// moved up past the windows in `taken`, then a column further left when the
/// screen's top is reached. Always on the screen.
inline Box place(const Box& screen, const Box& anchor, int w, int h, const std::vector<Box>& taken, int margin = 24,
                 int gap = 12) {
    Box b{0, 0, w, h};
    const int right = std::min(anchor.x + anchor.w, screen.x + screen.w) - margin;
    const int bottom = std::min(anchor.y + anchor.h, screen.y + screen.h) - margin;
    for (int column = 0; column < 8; ++column) {
        b.x = right - w - column * (w + gap);
        b.y = bottom - h;
        if (b.x < screen.x) break;
        // At most one step per window: each step clears one of them
        for (size_t step = 0; step <= taken.size(); ++step) {
            const Box* hit = nullptr;
            if (!overlapsAny(b, taken, gap, &hit)) return clampTo(screen, b);
            b.y = hit->y - gap - h;
            if (b.y < screen.y) break;
        }
    }
    // A full screen: on top of the first, still visible
    return clampTo(screen, Box{right - w, bottom - h, w, h});
}

/// A window let go at `b` after a move: into the screen corner nearest its
/// middle, inset by `margin`, stacked against windows already in that
/// corner. Where there is no room it stays where it was dropped (on screen).
inline Box snap(const Box& screen, const Box& b, const std::vector<Box>& others, int margin = 24, int gap = 12) {
    const bool left = b.x + b.w / 2 < screen.x + screen.w / 2;
    const bool top = b.y + b.h / 2 < screen.y + screen.h / 2;
    Box to = b;
    to.x = left ? screen.x + margin : screen.x + screen.w - b.w - margin;
    to.y = top ? screen.y + margin : screen.y + screen.h - b.h - margin;
    for (size_t step = 0; step <= others.size(); ++step) {
        const Box* hit = nullptr;
        if (!overlapsAny(to, others, gap, &hit)) {
            if (to.y >= screen.y && to.y + to.h <= screen.y + screen.h) return to;
            break;
        }
        to.y = top ? hit->y + hit->h + gap : hit->y - gap - b.h;
    }
    return clampTo(screen, b);
}

} // namespace NXRender::FloatingLayout
