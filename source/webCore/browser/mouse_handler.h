// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file mouse_handler.h
 * @brief The browser's pop-up menu: the context menus (page, link, image,
 *        selection, field, tab, address bar, bookmark) and the app menu.
 *
 * The menu holds rows that run a function when chosen. It measures itself
 * from its labels, places itself inside the window (flipping at the right
 * and bottom edges), tracks the hovered row and takes the keyboard while it
 * is open. Drawing is the browser's (zepra_browser.cpp, browser_menus.hpp):
 * one renderer reads the geometry kept here, so what is drawn and what is
 * clicked never drift apart.
 */

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "input/events.h"

namespace ZepraBrowser {

/// A button inside a row (the app menu's Zoom - 100% +)
struct MenuSegment {
    std::string label;
    std::function<void()> run;
    bool enabled = true;
};

struct ContextMenuItem {
    std::string label;
    std::string shortcut;               ///< keys shown at the right ("Ctrl+C"); may be empty
    bool enabled = true;
    bool separator = false;
    bool keepOpen = false;              ///< choosing it leaves the menu open
    bool current = false;               ///< marked as the one in use (the tab list's active tab)
    bool checked = false;               ///< a setting that is on (a video's Loop): a check mark at the right
    std::string icon;                   ///< a page URL whose site icon is drawn before the label
    std::function<void()> run;
    std::vector<MenuSegment> segments;  ///< an inline row of buttons right of the label
    std::vector<float> segmentWidths;   ///< measured by layout()

    /// The row can be hovered and chosen
    bool selectable() const { return !separator && enabled && (run || !segments.empty()); }
};

class ContextMenu {
public:
    using Measure = std::function<float(const std::string&)>;

    static constexpr float kRowHeight = 26;
    static constexpr float kSeparatorHeight = 9;
    static constexpr float kPadding = 6;          ///< above the first row and below the last
    static constexpr float kMinWidth = 220;
    static constexpr float kMaxWidth = 360;
    static constexpr float kEdgeMargin = 8;       ///< kept free between the menu and the window edge
    static constexpr float kTextInset = 14;       ///< label start from the menu's left edge
    static constexpr float kShortcutGap = 32;     ///< between the label and the shortcut column
    static constexpr float kSegmentMinWidth = 34;
    static constexpr float kSegmentGap = 4;
    static constexpr float kIconSpace = 24;       ///< a row's site icon and the gap after it

    bool visible = false;
    float x = 0, y = 0, width = kMinWidth, height = 0;
    std::vector<ContextMenuItem> items;
    int hoveredIndex = -1;
    int hoveredSegment = -1;

    // -- Building ------------------------------------------------------------

    /// Hides the menu and drops its rows
    void clear();
    ContextMenuItem& add(const std::string& label, std::function<void()> run, bool enabled = true,
                         const std::string& shortcut = "");
    /// A separator; none at the start and never two in a row
    void addSeparator();
    /// A row of buttons (they leave the menu open)
    ContextMenuItem& addSegments(const std::string& label, std::vector<MenuSegment> segments);
    /// Drops a separator left at the end
    void trimSeparators();

    // -- Placing -------------------------------------------------------------

    /// Measures the rows (width from the widest label plus the shortcut
    /// column, clamped to kMinWidth..kMaxWidth) and the height
    void layout(const Measure& measure);
    /// Puts the measured menu at the point, flipped left of it at the right
    /// edge and above it at the bottom, and kept kEdgeMargin inside the view
    void place(float px, float py, float viewW, float viewH);
    /// layout(), place() and show: the context menu at the pointer
    void open(float px, float py, float viewW, float viewH, const Measure& measure);
    /// layout() and show with the right edge at anchorRight, below anchorBottom
    /// (the app menu under its button)
    void openBelow(float anchorRight, float anchorBottom, float viewW, float viewH, const Measure& measure);
    void hide();

    // -- Using ---------------------------------------------------------------

    bool contains(float px, float py) const;
    /// The row under the point (separators and disabled rows included), or -1
    int itemAt(float px, float py) const;
    /// The segment of row `item` under x, or -1
    int segmentAt(int item, float px) const;
    float rowTop(int item) const;
    float rowHeight(int item) const;
    /// The left x of segment `seg` of row `item`
    float segmentLeft(int item, int seg) const;

    void hover(float px, float py);
    /// Runs the row (or segment) under the point. True when the point was in the menu.
    bool activateAt(float px, float py);
    /// Runs row `item` (segment `seg` of it when it has segments)
    void activate(int item, int seg = -1);

    enum class KeyResult {
        Ignored,   ///< not a key the menu uses (the menu stays open)
        Handled,   ///< moved, or ran a row
        Closed,    ///< Escape or Tab closed it
    };
    /// Up/Down move over the rows that can be chosen, Home/End to the first
    /// and last, Left/Right over a row's buttons, Enter/Space run, Escape/Tab
    /// close, a letter goes to the next row starting with it
    KeyResult handleKey(NXRender::KeyCode key, const std::string& text);

private:
    void moveHover(int step);
    void jumpToLetter(char letter);
};

} // namespace ZepraBrowser
