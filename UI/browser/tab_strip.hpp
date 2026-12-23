#pragma once

// The tab strip's geometry: one layout that drawing (top_navigation.hpp),
// clicks, the tab menu, middle-click and the wheel all read, so what is drawn
// and what is hit never drift apart.
//
// Tabs keep their order left to right: the active one is wide (it is the
// address field), the others 140px, shrinking to 40px when space runs out.
// Past that the strip scrolls (wheel over it; it follows the active tab when
// that changes) and a chevron at the right end lists every tab.
//
// Included once into zepra_browser.cpp, after browser_panels.hpp.

namespace TabStrip {

constexpr float kGap = 12;          // between tabs
constexpr float kTabHeight = 36;
constexpr float kInactiveWidth = 140;
constexpr float kMinTabWidth = 40;
constexpr float kCloseMinWidth = 60;  // narrower: the close button takes the icon's place on hover
constexpr float kAudioMinWidth = 100; // narrower: the speaker takes the site icon's place
constexpr float kPlusWidth = 40;
constexpr float kChevronWidth = 32;
constexpr double kTooltipDelayMs = 600;

struct TabRect {
    int id = 0;
    float x = 0, w = 0;            // window x (scrolled); may lie partly outside the view
    bool active = false;
    NXRender::Rect close;          // where its close button is (shown on the active tab and on hover)
    bool closeOverIcon = false;    // a narrow tab: the button replaces the icon
    ZepraBrowser::TabAudio::Icon audio = ZepraBrowser::TabAudio::Icon::Quiet;   // the speaker it shows
    NXRender::Rect audioRect;      // where (zero width: none); a click mutes or unmutes
    bool audioOverIcon = false;    // a narrow tab: the speaker replaces the site icon
};

struct Layout {
    float rowY = 0;                // the toolbar row's y (topBarRowY)
    float y = 0, h = kTabHeight;   // the pills
    float viewX = 0, viewW = 0;    // the part of the strip tabs show in
    std::vector<TabRect> tabs;
    NXRender::Rect plus;
    NXRender::Rect chevron;        // zero width while every tab fits
    float contentW = 0;
    float maxScroll = 0;
    bool overflow() const { return chevron.width > 0; }
};

static float g_scroll = 0;
static int g_scrolledFor = 0;      // the active tab the scroll last followed

/// Where the tabs start: after the sidebar and the back, forward, reload and home buttons
static float startX() { return (g_leftSidebarVisible ? LEFT_SIDEBAR_WIDTH + 16 : 16) + 3 * 32 + 40; }

static Layout layoutTabStrip() {
    Layout L;
    L.rowY = topBarRowY();
    L.y = L.rowY - 4;
    const float start = startX();
    const float rightLimit = (float)g_width - (kToolbarRightWidth + 24);
    const float avail = std::max(0.0f, rightLimit - start - kPlusWidth - 8);
    const int n = (int)g_tabs.size();

    float activeW = std::min(600.0f, std::max(240.0f, avail * 0.4f));
    activeW = std::min(activeW, std::max(120.0f, avail));
    float inactiveW = kInactiveWidth;
    if (n > 1 && activeW + (n - 1) * (inactiveW + kGap) > avail) {
        inactiveW = std::max(kMinTabWidth, (avail - activeW - (n - 1) * kGap) / (n - 1));
    }
    L.contentW = n > 0 ? activeW + std::max(0, n - 1) * (inactiveW + kGap) : 0;

    if (L.contentW > avail + 0.5f) {
        // Too many: the view, then + and the chevron pinned at its right
        L.viewW = std::max(0.0f, rightLimit - start - kPlusWidth - kChevronWidth - 12);
        L.plus = NXRender::Rect(start + L.viewW + 4, L.y, kPlusWidth, kTabHeight);
        L.chevron = NXRender::Rect(L.plus.x + kPlusWidth + 4, L.y, kChevronWidth, kTabHeight);
    } else {
        L.viewW = L.contentW;
        L.plus = NXRender::Rect(start + L.contentW + (n > 0 ? kGap : 0), L.y, kPlusWidth, kTabHeight);
        L.chevron = NXRender::Rect(0, 0, 0, 0);
    }
    L.viewX = start;
    L.maxScroll = std::max(0.0f, L.contentW - L.viewW);

    // Follow the active tab when it changes (a click, a shortcut, a new tab)
    if (g_scrolledFor != g_activeTabId) {
        float left = 0;
        for (const Tab& tab : g_tabs) {
            if (tab.id == g_activeTabId) break;
            left += inactiveW + kGap;
        }
        if (left < g_scroll) g_scroll = left;
        if (left + activeW > g_scroll + L.viewW) g_scroll = left + activeW - L.viewW;
        g_scrolledFor = g_activeTabId;
    }
    g_scroll = std::clamp(g_scroll, 0.0f, L.maxScroll);

    float x = start - g_scroll;
    for (const Tab& tab : g_tabs) {
        TabRect r;
        r.id = tab.id;
        r.active = tab.id == g_activeTabId;
        r.x = x;
        r.w = r.active ? activeW : inactiveW;
        if (r.w >= kCloseMinWidth) {
            r.close = NXRender::Rect(x + r.w - 32, L.rowY, 24, 24);
        } else if (!r.active) {
            // A narrow background tab is all icon: a click there selects it
            // (middle-click and the tab menu still close it)
            r.close = NXRender::Rect(0, 0, 0, 0);
            r.closeOverIcon = true;
        } else {
            r.close = NXRender::Rect(x + (r.w - 24) / 2, L.rowY + 2, 24, 24);
            r.closeOverIcon = true;
        }
        r.audio = tabAudioIcon(tab.id);
        if (r.audio != ZepraBrowser::TabAudio::Icon::Quiet) {
            if (r.w >= kAudioMinWidth) {
                r.audioRect = NXRender::Rect(x + r.w - 58, L.rowY + 2, 24, 24);   // left of the close button
            } else {
                r.audioRect = NXRender::Rect(x + 8, L.rowY + 2, 24, 24);         // in the site icon's place
                r.audioOverIcon = true;
            }
        }
        L.tabs.push_back(r);
        x += r.w + kGap;
    }
    return L;
}

static bool inRect(const NXRender::Rect& r, float x, float y) {
    return r.width > 0 && x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height;
}

/// The tab under the point (0 for none); `onClose`: the point is on its close button
static int tabAt(const Layout& L, float x, float y, bool* onClose = nullptr) {
    if (onClose) *onClose = false;
    if (y < L.y || y >= L.y + L.h || x < L.viewX || x >= L.viewX + L.viewW) return 0;
    for (const TabRect& r : L.tabs) {
        if (x < r.x || x >= r.x + r.w) continue;
        if (onClose) {
            const NXRender::Rect& c = r.close;
            bool inView = c.x >= L.viewX && c.x + c.width <= L.viewX + L.viewW;
            *onClose = inView && inRect(c, x, y);
        }
        return r.id;
    }
    return 0;
}

static int tabAt(float x, float y, bool* onClose = nullptr) {
    if (chromeBottom() <= 0) return 0;
    return tabAt(layoutTabStrip(), x, y, onClose);
}

/// The tab whose speaker is under the point (0 for none). A tab too narrow
/// for its close button shows that there on hover, so its speaker is not a button.
static int audioAt(const Layout& L, float x, float y) {
    if (y < L.y || y >= L.y + L.h || x < L.viewX || x >= L.viewX + L.viewW) return 0;
    for (const TabRect& r : L.tabs) {
        if (r.closeOverIcon || !inRect(r.audioRect, x, y)) continue;
        return r.id;
    }
    return 0;
}

/// The whole strip (tabs, +, chevron): where the wheel works on it
static bool overStrip(float x, float y) {
    if (chromeBottom() <= 0) return false;
    Layout L = layoutTabStrip();
    float right = L.overflow() ? L.chevron.x + L.chevron.width : L.plus.x + L.plus.width;
    return y >= L.y && y < L.y + L.h && x >= L.viewX && x < right;
}

/// The wheel over the strip: scrolls it while the tabs overflow. False when
/// they all fit (the caller then switches tabs with it).
static bool onWheel(float delta) {
    Layout L = layoutTabStrip();
    if (!L.overflow()) return false;
    g_scroll = std::clamp(g_scroll - delta * 60.0f, 0.0f, L.maxScroll);
    NXRender::requestFrame();
    return true;
}

// -- Hover tooltip ------------------------------------------------------------------

static int g_hoverTab = 0;
static double g_hoverSinceMs = 0;

/// Follows the pointer each frame; the tab under it once it rested there kTooltipDelayMs
static int tooltipTab(const Layout& L) {
    int id = tabAt(L, g_mouseX, g_mouseY);
    const double now = steadyMs();
    if (id != g_hoverTab) {
        g_hoverTab = id;
        g_hoverSinceMs = now;
    }
    if (!id || g_mouseDown || g_contextMenu.visible) return 0;
    return now - g_hoverSinceMs >= kTooltipDelayMs ? id : 0;
}

/// When the next frame is due for the strip: a tooltip coming up, a spinner turning
static bool wantsAnimation() {
    for (const Tab& tab : g_tabs) {
        if (loadProgress(tab.id) >= 0) return true;
    }
    return false;
}

static double nextDeadlineMs() {
    if (!g_hoverTab) return std::numeric_limits<double>::infinity();
    double due = g_hoverSinceMs + kTooltipDelayMs;
    return due > steadyMs() ? due + 1 : std::numeric_limits<double>::infinity();
}

} // namespace TabStrip

/// The id of the tab drawn under the point, or 0 (the tab menu, middle-click)
static int tabAt(float mx, float my) { return TabStrip::tabAt(mx, my); }
