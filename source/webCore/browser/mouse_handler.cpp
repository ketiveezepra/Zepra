// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file mouse_handler.cpp
 * @brief The browser's pop-up menu: rows, geometry and keyboard
 */

#include "mouse_handler.h"

#include <algorithm>
#include <cctype>

namespace ZepraBrowser {

// -- Building -------------------------------------------------------------------

void ContextMenu::clear() {
    hide();
    items.clear();
}

ContextMenuItem& ContextMenu::add(const std::string& label, std::function<void()> run, bool enabled,
                                  const std::string& shortcut) {
    ContextMenuItem item;
    item.label = label;
    item.shortcut = shortcut;
    item.enabled = enabled;
    item.run = std::move(run);
    items.push_back(std::move(item));
    return items.back();
}

void ContextMenu::addSeparator() {
    if (items.empty() || items.back().separator) return;
    ContextMenuItem item;
    item.separator = true;
    item.enabled = false;
    items.push_back(std::move(item));
}

ContextMenuItem& ContextMenu::addSegments(const std::string& label, std::vector<MenuSegment> segments) {
    ContextMenuItem item;
    item.label = label;
    item.segments = std::move(segments);
    item.keepOpen = true;
    items.push_back(std::move(item));
    return items.back();
}

void ContextMenu::trimSeparators() {
    while (!items.empty() && items.back().separator) items.pop_back();
}

// -- Placing --------------------------------------------------------------------

void ContextMenu::layout(const Measure& measure) {
    trimSeparators();
    float widest = 0;
    for (ContextMenuItem& item : items) {
        if (item.separator) continue;
        float w = measure ? measure(item.label) : 0;
        if (!item.icon.empty()) w += kIconSpace;
        if (!item.shortcut.empty()) w += kShortcutGap + (measure ? measure(item.shortcut) : 0);
        item.segmentWidths.clear();
        if (!item.segments.empty()) {
            w += kShortcutGap;
            for (const MenuSegment& seg : item.segments) {
                float sw = std::max(kSegmentMinWidth, (measure ? measure(seg.label) : 0) + 16);
                item.segmentWidths.push_back(sw);
                w += sw + kSegmentGap;
            }
        }
        widest = std::max(widest, w);
    }
    width = std::clamp(widest + 2 * kTextInset, kMinWidth, kMaxWidth);
    height = 2 * kPadding;
    for (size_t i = 0; i < items.size(); i++) height += rowHeight((int)i);
}

void ContextMenu::place(float px, float py, float viewW, float viewH) {
    // Right of and below the pointer; flipped where it would leave the view
    float left = px, top = py;
    if (left + width > viewW - kEdgeMargin) left = px - width;
    if (top + height > viewH - kEdgeMargin) top = py - height;
    // Still too big (a short window): as far in as it goes
    left = std::min(left, viewW - kEdgeMargin - width);
    top = std::min(top, viewH - kEdgeMargin - height);
    x = std::max(kEdgeMargin, left);
    y = std::max(kEdgeMargin, top);
}

void ContextMenu::open(float px, float py, float viewW, float viewH, const Measure& measure) {
    layout(measure);
    place(px, py, viewW, viewH);
    hoveredIndex = -1;
    hoveredSegment = -1;
    visible = !items.empty();
}

void ContextMenu::openBelow(float anchorRight, float anchorBottom, float viewW, float viewH,
                            const Measure& measure) {
    layout(measure);
    place(anchorRight - width, anchorBottom, viewW, viewH);
    hoveredIndex = -1;
    hoveredSegment = -1;
    visible = !items.empty();
}

void ContextMenu::hide() {
    visible = false;
    hoveredIndex = -1;
    hoveredSegment = -1;
}

// -- Geometry ---------------------------------------------------------------------

float ContextMenu::rowHeight(int item) const {
    if (item < 0 || item >= (int)items.size()) return 0;
    return items[item].separator ? kSeparatorHeight : kRowHeight;
}

float ContextMenu::rowTop(int item) const {
    float top = y + kPadding;
    for (int i = 0; i < item && i < (int)items.size(); i++) top += rowHeight(i);
    return top;
}

bool ContextMenu::contains(float px, float py) const {
    return visible && px >= x && px < x + width && py >= y && py < y + height;
}

int ContextMenu::itemAt(float px, float py) const {
    if (!contains(px, py)) return -1;
    float top = y + kPadding;
    for (size_t i = 0; i < items.size(); i++) {
        float h = rowHeight((int)i);
        if (py >= top && py < top + h) return (int)i;
        top += h;
    }
    return -1;
}

float ContextMenu::segmentLeft(int item, int seg) const {
    if (item < 0 || item >= (int)items.size()) return x;
    const ContextMenuItem& it = items[item];
    float right = x + width - kTextInset + kSegmentGap;
    for (int s = (int)it.segmentWidths.size() - 1; s >= 0; s--) {
        right -= it.segmentWidths[s] + kSegmentGap;
        if (s == seg) return right;
    }
    return right;
}

int ContextMenu::segmentAt(int item, float px) const {
    if (item < 0 || item >= (int)items.size()) return -1;
    const ContextMenuItem& it = items[item];
    for (int s = 0; s < (int)it.segmentWidths.size(); s++) {
        float left = segmentLeft(item, s);
        if (px >= left && px < left + it.segmentWidths[s]) return s;
    }
    return -1;
}

// -- Using ------------------------------------------------------------------------

void ContextMenu::hover(float px, float py) {
    if (!visible) return;
    int i = itemAt(px, py);
    if (i >= 0 && !items[i].selectable()) i = -1;
    hoveredIndex = i;
    hoveredSegment = -1;
    if (i >= 0 && !items[i].segments.empty()) {
        int s = segmentAt(i, px);
        hoveredSegment = (s >= 0 && items[i].segments[s].enabled) ? s : -1;
    }
}

bool ContextMenu::activateAt(float px, float py) {
    if (!contains(px, py)) return false;
    int i = itemAt(px, py);
    if (i < 0 || !items[i].selectable()) return true;
    if (!items[i].segments.empty()) {
        int s = segmentAt(i, px);
        if (s < 0) return true;   // the row's label: nothing to run
        activate(i, s);
        return true;
    }
    activate(i);
    return true;
}

void ContextMenu::activate(int item, int seg) {
    if (item < 0 || item >= (int)items.size() || !items[item].selectable()) return;
    ContextMenuItem& it = items[item];
    std::function<void()> run;
    if (!it.segments.empty()) {
        if (seg < 0 || seg >= (int)it.segments.size() || !it.segments[seg].enabled) return;
        run = it.segments[seg].run;
    } else {
        run = it.run;
    }
    // Hidden first: what runs may open another menu (or this one again)
    if (!it.keepOpen) hide();
    if (run) run();
}

void ContextMenu::moveHover(int step) {
    int n = (int)items.size();
    if (n == 0) return;
    int start = hoveredIndex;
    int i = start;
    for (int tries = 0; tries < n; tries++) {
        if (i < 0) i = step > 0 ? 0 : n - 1;
        else i = ((i + step) % n + n) % n;
        if (items[i].selectable()) {
            hoveredIndex = i;
            hoveredSegment = items[i].segments.empty() ? -1 : 0;
            return;
        }
    }
}

void ContextMenu::jumpToLetter(char letter) {
    int n = (int)items.size();
    for (int k = 1; k <= n; k++) {
        int i = ((hoveredIndex < 0 ? -1 : hoveredIndex) + k + n) % n;
        const ContextMenuItem& it = items[i];
        if (!it.selectable() || it.label.empty()) continue;
        if (std::tolower((unsigned char)it.label[0]) == letter) {
            hoveredIndex = i;
            hoveredSegment = it.segments.empty() ? -1 : 0;
            return;
        }
    }
}

ContextMenu::KeyResult ContextMenu::handleKey(NXRender::KeyCode key, const std::string& text) {
    using K = NXRender::KeyCode;
    if (!visible) return KeyResult::Ignored;
    switch (key) {
    case K::Escape:
    case K::Tab:
        hide();
        return KeyResult::Closed;
    case K::Down: moveHover(1); return KeyResult::Handled;
    case K::Up: moveHover(-1); return KeyResult::Handled;
    case K::Home: hoveredIndex = -1; moveHover(1); return KeyResult::Handled;
    case K::End: hoveredIndex = -1; moveHover(-1); return KeyResult::Handled;
    case K::Left:
    case K::Right:
        if (hoveredIndex >= 0 && !items[hoveredIndex].segments.empty()) {
            int n = (int)items[hoveredIndex].segments.size();
            int s = hoveredSegment < 0 ? 0 : hoveredSegment;
            for (int tries = 0; tries < n; tries++) {
                s = ((s + (key == K::Right ? 1 : -1)) % n + n) % n;
                if (items[hoveredIndex].segments[s].enabled) break;
            }
            hoveredSegment = s;
        }
        return KeyResult::Handled;
    case K::Enter:
    case K::Space:
        if (hoveredIndex >= 0) activate(hoveredIndex, hoveredSegment);
        return KeyResult::Handled;
    default:
        break;
    }
    // A letter or digit goes to the next row starting with it
    if (text.size() == 1 && std::isalnum((unsigned char)text[0])) {
        jumpToLetter((char)std::tolower((unsigned char)text[0]));
        return KeyResult::Handled;
    }
    // Modifier keys alone do not close the menu
    if (key == K::Shift || key == K::Ctrl || key == K::Alt || key == K::Meta) return KeyResult::Handled;
    return KeyResult::Ignored;
}

} // namespace ZepraBrowser
