#pragma once

// Positions here are page coordinates (PageView in zepra_browser.cpp).

// Selecting text on the page with the mouse (Selection:: in
// source/integration/page_selection.hpp does the geometry). Included once
// into zepra_browser.cpp, after the layout callbacks and the panels.
//
// Press and drag selects by character, a double click selects a word and a
// triple click a line; Ctrl+A selects the page, Ctrl+C copies, and the
// context menu offers Copy while there is a selection.

namespace SEL = ZepraBrowser::Selection;

static std::vector<SEL::Run> g_selRunsCache;   // the last painted page's text (see selRuns)
static bool g_selRunsStale = true;             // a paint happened since it was collected
static SEL::Point g_selAnchor, g_selFocus;     // the selection, anchor first
static bool g_selPressed = false;              // the left button went down on page text
static bool g_selDragged = false;              // …and moved: it selects, it doesn't click
static float g_selPressX = 0, g_selPressY = 0;
static int g_selClicks = 0;                    // 1, 2 (word) or 3 (line) for the current press
static auto g_selLastClick = std::chrono::steady_clock::now();

static const SEL::WidthFn& selWidth() {
    static const SEL::WidthFn width = [](const std::string& t, float size, const LayoutBox* box) {
        return layout_text_width(t, size, box);
    };
    return width;
}

// The page's text runs where they were last painted. Collecting them walks
// every box and measures every run, so it happens when a press, a selection
// or a copy needs them, not on every frame.
static const std::vector<SEL::Run>& selRuns() {
    if (g_selRunsStale && g_layoutRoot) {
        // Painting leaves out what is off screen, so those boxes still have
        // the place they had when last seen, or none
        PageFrame frame = pageFrame();
        Tab* tab = activeTab();
        ZepraBrowser::placeBoxes(*g_layoutRoot, g_pageView.x + frame.originX, g_pageView.y + frame.originY,
                                 tab ? tab->scrollY : 0);
        g_selRunsCache = SEL::collectRuns(*g_layoutRoot, selWidth());
        g_selRunsStale = false;
    }
    return g_selRunsCache;
}

static bool hasPageSelection() { return g_selAnchor.valid() && g_selFocus.valid() && !(g_selAnchor == g_selFocus); }

static void clearPageSelection() {
    g_selAnchor = g_selFocus = {};
    g_selPressed = g_selDragged = false;
}

static std::string pageSelectionText() {
    return hasPageSelection() ? SEL::textBetween(selRuns(), g_selAnchor, g_selFocus) : "";
}

static void selectAllPageText() {
    g_selAnchor = SEL::startOf(selRuns());
    g_selFocus = SEL::endOf(selRuns());
}

// After the page paints: its text where it was drawn, and the highlight over it
static void paintPageSelection(float top, float bottom) {
    if (!g_layoutRoot) return;
    g_selRunsStale = true;
    // Nothing selected and no drag selecting: nothing to collect or paint
    if (!hasPageSelection() && !g_selPressed) return;
    const auto& runs = selRuns();
    if ((g_selAnchor.valid() && g_selAnchor.run >= (int)runs.size()) ||
        (g_selFocus.valid() && g_selFocus.run >= (int)runs.size())) {
        clearPageSelection();   // the page changed under it
        return;
    }
    if (!hasPageSelection()) return;
    for (const auto& r : SEL::highlightRects(runs, g_selAnchor, g_selFocus, selWidth())) {
        float y1 = std::max(r.y, top), y2 = std::min(r.y + r.h, bottom);
        if (y2 > y1 && r.w > 0) pageRect(r.x, y1, r.w, y2 - y1, 0x3B82F6, 80);
    }
}

// A press on the page (not on a field, the chrome or DevTools)
static void pageSelectionPress(float x, float y) {
    auto now = std::chrono::steady_clock::now();
    bool repeat = now - g_selLastClick < std::chrono::milliseconds(450) && std::fabs(x - g_selPressX) < 5 &&
                  std::fabs(y - g_selPressY) < 5;
    g_selClicks = repeat ? std::min(g_selClicks + 1, 3) : 1;
    g_selLastClick = now;
    g_selPressX = x;
    g_selPressY = y;
    g_selPressed = true;
    g_selDragged = false;

    SEL::Point p = SEL::hitTest(selRuns(), x, y, selWidth());
    if (!p.valid()) {
        clearPageSelection();
        return;
    }
    if (g_selClicks == 2) {
        auto [a, b] = SEL::wordAt(selRuns()[p.run].text, p.offset);
        g_selAnchor = {p.run, a};
        g_selFocus = {p.run, b};
    } else if (g_selClicks == 3) {
        g_selAnchor = {p.run, 0};
        g_selFocus = {p.run, selRuns()[p.run].text.size()};
    } else {
        g_selAnchor = g_selFocus = p;   // a plain click clears the old selection
    }
}

static void pageSelectionMove(float x, float y) {
    if (!g_selPressed || g_selClicks != 1) return;
    if (!g_selDragged && std::fabs(x - g_selPressX) < 3 && std::fabs(y - g_selPressY) < 3) return;
    g_selDragged = true;
    SEL::Point p = SEL::hitTest(selRuns(), x, y, selWidth());
    if (p.valid()) g_selFocus = p;
}

// Returns true when the press was a drag that selected (so it is not a click on a link)
static bool pageSelectionRelease() {
    bool dragged = g_selPressed && g_selDragged;
    g_selPressed = false;
    if (hasPageSelection()) std::cout << "[Selection] " << pageSelectionText().size() << " bytes" << std::endl;
    return dragged;
}
