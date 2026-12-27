#pragma once

// The tab strip's geometry: one layout that drawing (top_navigation.hpp),
// clicks, the tab menu, middle-click, dragging and the wheel all read, so
// what is drawn and what is hit never drift apart.
//
// The strip is the top row. Tabs share the room equally, from 220px down to
// 44px (the active one keeps 120px); pinned tabs come first and are just
// their icon. Past that the strip scrolls (wheel over it; it follows the
// active tab when that changes) and a chevron at the right end lists every
// tab. Tabs glide to their places (glass.hpp) when one opens, closes or moves.
//
// Included once into zepra_browser.cpp, after browser_panels.hpp.

// The toolbar's ends, which bound the tabs when both share a row
// (top_navigation.hpp draws it)
static constexpr float kToolStep = 36;   // a button and the gap after it

/// In a row of its own it starts at the edge, else after the sidebar's button
static float toolbarLeft() { return classicLayout() ? 12 : 12 + kToolStep; }
/// Back, forward, reload, and Home while the sidebar (which has it) is hidden
static float toolbarLeftEnd() { return toolbarLeft() + (g_leftSidebarVisible ? 3 : 4) * kToolStep; }
static bool downloadsInToolbar() { return !g_leftSidebarVisible || g_downloads.hasActive(); }
/// A + there while neither a strip nor the sidebar shows one
static bool plusInToolbar() { return !tabsOnTop() && !(sideTabsLayout() && g_leftSidebarVisible); }
static float toolbarRightStart() {
    return (float)g_width - 12 - 32 - kToolStep - (downloadsInToolbar() ? kToolStep : 0) - (plusInToolbar() ? kToolStep : 0);
}
/// The address field beside the tabs: it grows while it is edited
static float compactAddressWidth() {
    const float room = std::max(120.0f, toolbarRightStart() - toolbarLeftEnd() - 240);
    const float want = g_addressFocused ? std::clamp((float)g_width * 0.42f, 300.0f, 620.0f)
                                        : std::clamp((float)g_width * 0.25f, 180.0f, 360.0f);
    return Glass::glide("compact|address", std::min(want, room), 220);
}

namespace TabStrip {

constexpr float kGap = 4;           // between tabs
constexpr float kTabTop = 6;
constexpr float kTabHeight = 32;
constexpr float kMaxTabWidth = 220;
constexpr float kMinTabWidth = 44;
constexpr float kMinActiveWidth = 120;
constexpr float kPinnedWidth = 40;
constexpr float kCloseMinWidth = 76;  // narrower: a tab closes from its menu or with a middle-click
constexpr float kAudioMinWidth = 100; // narrower: the speaker takes the site icon's place
constexpr float kPlusWidth = 32;
constexpr float kChevronWidth = 32;
constexpr float kDragStart = 6;       // the pointer moves this far before a press becomes a drag
constexpr double kTooltipDelayMs = 600;

struct TabRect {
    int id = 0;
    float x = 0, w = 0;            // window x (scrolled), on its way to its place; may lie partly outside the view
    float slotX = 0, slotW = 0;    // its place, in the strip's own coordinates (not scrolled)
    bool active = false;
    bool pinned = false;
    NXRender::Rect close;          // its close button (shown on the active tab and on hover); zero width: none
    ZepraBrowser::TabAudio::Icon audio = ZepraBrowser::TabAudio::Icon::Quiet;   // the speaker it shows
    NXRender::Rect audioRect;      // where (zero width: none); a click mutes or unmutes
    bool audioOverIcon = false;    // a narrow tab: the speaker replaces the site icon
};

struct Layout {
    float y = kTabTop, h = kTabHeight;
    float viewX = 0, viewW = 0;    // the part of the strip tabs show in
    float scroll = 0;              // on its way too
    std::vector<TabRect> tabs;
    NXRender::Rect plus;
    NXRender::Rect chevron;        // zero width while every tab fits
    float contentW = 0;
    float maxScroll = 0;
    bool overflow() const { return chevron.width > 0; }
};

struct Drag {
    int id = 0;                    // the tab pressed (0: none)
    float pressX = 0, grab = 0;    // where, and how far into the tab
    float x = 0;                   // the tab's left edge now, in the strip's coordinates
    bool moving = false;
};

static float g_scroll = 0;
static int g_scrolledFor = 0;      // the active tab the scroll last followed
static int g_newestLaidOut = 0;    // tabs with a higher id open with a glide
static Drag g_drag;

/// Where the tabs start: after the button that shows and hides the sidebar,
/// or in the compact layout after the address field; and where they end
static float startX() { return compactLayout() ? toolbarLeftEnd() + 8 + compactAddressWidth() + 10 : 56; }
static float endX() { return compactLayout() ? toolbarRightStart() - 10 : (float)g_width - 12; }

/// Pinned tabs stay in front, whatever opened or moved
static void keepPinnedFirst() {
    auto pinned = [](const Tab& t) { return t.pinned; };
    if (!std::is_partitioned(g_tabs.begin(), g_tabs.end(), pinned)) std::stable_partition(g_tabs.begin(), g_tabs.end(), pinned);
}

static Layout layoutTabStrip() {
    Layout L;
    keepPinnedFirst();
    if (!tabsOnTop()) {   // they are in the sidebar or the overview: an empty strip hits nothing
        L.plus = L.chevron = NXRender::Rect(0, 0, 0, 0);
        return L;
    }
    const float start = startX();
    const float right = endX();
    const int n = (int)g_tabs.size();
    int pinned = 0;
    bool activePinned = false;
    for (const Tab& tab : g_tabs) {
        pinned += tab.pinned;
        if (tab.id == g_activeTabId) activePinned = tab.pinned;
    }
    const int wide = n - pinned;

    // Equal widths; the active tab does not shrink below a readable title
    const float avail = std::max(0.0f, right - start - kPlusWidth - 4);
    const float forWide = avail - pinned * (kPinnedWidth + kGap) - std::max(0, wide - 1) * kGap;
    float each = wide > 0 ? std::clamp(std::floor(forWide / wide), kMinTabWidth, kMaxTabWidth) : 0;
    float activeW = each;
    if (wide > 0 && !activePinned && each < kMinActiveWidth) {
        activeW = std::min(kMinActiveWidth, std::max(kMinTabWidth, forWide));
        if (wide > 1) each = std::max(kMinTabWidth, std::floor((forWide - activeW) / (wide - 1)));
    }

    float at = 0;
    for (const Tab& tab : g_tabs) {
        TabRect r;
        r.id = tab.id;
        r.active = tab.id == g_activeTabId;
        r.pinned = tab.pinned;
        r.slotX = at;
        r.slotW = tab.pinned ? kPinnedWidth : r.active ? activeW : each;
        at += r.slotW + kGap;
        L.tabs.push_back(r);
    }
    L.contentW = std::max(0.0f, at - kGap);

    if (L.contentW > avail + 0.5f) {
        // Too many: the view, then + and the chevron at its right
        L.viewW = std::max(0.0f, right - start - kPlusWidth - kChevronWidth - 8);
        L.plus = NXRender::Rect(start + L.viewW + 4, L.y, kPlusWidth, kTabHeight);
        L.chevron = NXRender::Rect(L.plus.x + kPlusWidth + 4, L.y, kChevronWidth, kTabHeight);
    } else {
        L.viewW = avail;
        L.plus = NXRender::Rect(Glass::glide("tabs|plus", start + L.contentW + (n > 0 ? kGap : 0)), L.y, kPlusWidth, kTabHeight);
        L.chevron = NXRender::Rect(0, 0, 0, 0);
    }
    L.viewX = start;
    L.maxScroll = std::max(0.0f, L.contentW - L.viewW);

    // Follow the active tab when it changes (a click, a shortcut, a new tab)
    if (g_scrolledFor != g_activeTabId) {
        for (const TabRect& r : L.tabs) {
            if (!r.active) continue;
            if (r.slotX < g_scroll) g_scroll = r.slotX;
            if (r.slotX + r.slotW > g_scroll + L.viewW) g_scroll = r.slotX + r.slotW - L.viewW;
        }
        g_scrolledFor = g_activeTabId;
    }
    g_scroll = std::clamp(g_scroll, 0.0f, L.maxScroll);
    L.scroll = Glass::glide("tabs|scroll", g_scroll, 160);

    int newest = g_newestLaidOut;
    for (TabRect& r : L.tabs) {
        const std::string key = "tab|" + std::to_string(r.id);
        const bool opening = g_newestLaidOut > 0 && r.id > g_newestLaidOut;
        r.w = Glass::glide(key + "|w", r.slotW, 200, opening ? kMinTabWidth * 0.5f : NAN);
        if (g_drag.moving && g_drag.id == r.id) {
            Glass::place(key + "|x", g_drag.x);
            r.x = start + g_drag.x - L.scroll;
        } else {
            r.x = start + Glass::glide(key + "|x", r.slotX) - L.scroll;
        }
        newest = std::max(newest, r.id);
        if (!r.pinned && r.w >= kCloseMinWidth) r.close = NXRender::Rect(r.x + r.w - 28, L.y + 5, 22, 22);
        r.audio = tabAudioIcon(r.id);
        if (r.audio != ZepraBrowser::TabAudio::Icon::Quiet) {
            if (!r.pinned && r.w >= kAudioMinWidth) {
                r.audioRect = NXRender::Rect(r.x + r.w - 52, L.y + 4, 24, 24);   // left of the close button
            } else {
                r.audioRect = NXRender::Rect(r.x + 8, L.y + 4, 24, 24);          // in the site icon's place
                r.audioOverIcon = true;
            }
        }
    }
    g_newestLaidOut = newest;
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

/// The tab whose speaker is under the point (0 for none). On a narrow tab the
/// speaker is only a sign: a click there selects the tab.
static int audioAt(const Layout& L, float x, float y) {
    if (y < L.y || y >= L.y + L.h || x < L.viewX || x >= L.viewX + L.viewW) return 0;
    for (const TabRect& r : L.tabs) {
        if (r.audioOverIcon || !inRect(r.audioRect, x, y)) continue;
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
    // A press on the tab ends its tooltip until the pointer comes back to it
    if (g_mouseDown || g_drag.id) g_hoverSinceMs = std::numeric_limits<double>::infinity();
    if (!id || g_addressFocused || g_contextMenu.visible) return 0;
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

// -- Moving tabs ----------------------------------------------------------------------

/// Whether the tabs at i and j may change places: pinned ones stay together
static bool mayTradePlaces(int i, int j) {
    const int n = (int)g_tabs.size();
    return i >= 0 && j >= 0 && i < n && j < n && g_tabs[i].pinned == g_tabs[j].pinned;
}

} // namespace TabStrip

static int tabIndexOf(int id) {
    for (size_t i = 0; i < g_tabs.size(); i++) {
        if (g_tabs[i].id == id) return (int)i;
    }
    return -1;
}

/// Ctrl+Shift+PgUp / PgDn: the active tab one place left or right
static void moveActiveTab(int step) {
    int i = tabIndexOf(g_activeTabId);
    if (!TabStrip::mayTradePlaces(i, i + step)) return;
    std::swap(g_tabs[i], g_tabs[i + step]);
    TabStrip::g_scrolledFor = 0;   // keep it in view
}

static void setTabPinned(int id, bool pinned) {
    int i = tabIndexOf(id);
    if (i < 0) return;
    g_tabs[i].pinned = pinned;
    TabStrip::keepPinnedFirst();
    TabStrip::g_scrolledFor = 0;
}

/// A press on a tab: it may become a drag
static void tabDragPress(const TabStrip::Layout& L, int id, float mx) {
    for (const TabStrip::TabRect& r : L.tabs) {
        if (r.id == id) TabStrip::g_drag = {id, mx, mx - r.x, 0, false};
    }
}

/// The pointer moved with the button down: the tab follows it and trades
/// places with the ones it passes. True while a tab is being moved.
static bool tabDragMove(float mx, float my) {
    TabStrip::Drag& drag = TabStrip::g_drag;
    if (!drag.id) return false;
    int i = tabIndexOf(drag.id);
    if (i < 0) {
        drag = {};
        return false;
    }
    if (!drag.moving && std::abs(mx - drag.pressX) < TabStrip::kDragStart) return false;
    g_mouseX = mx;
    g_mouseY = my;
    TabStrip::Layout L = TabStrip::layoutTabStrip();
    if (!drag.moving) {
        drag.moving = true;
        drag.grab = std::min(drag.grab, L.tabs[i].slotW);   // (selecting it may have changed its width)
    }
    // Past an end of a scrolled strip the rest comes into view
    if (mx < L.viewX + 24) TabStrip::g_scroll = std::max(0.0f, TabStrip::g_scroll - 12);
    if (mx > L.viewX + L.viewW - 24) TabStrip::g_scroll = std::min(L.maxScroll, TabStrip::g_scroll + 12);
    const float w = L.tabs[i].slotW;
    drag.x = std::clamp(mx - drag.grab - L.viewX + L.scroll, 0.0f, std::max(0.0f, L.contentW - w));
    while (TabStrip::mayTradePlaces(i, i + 1) && drag.x + w > L.tabs[i + 1].slotX + L.tabs[i + 1].slotW / 2) {
        std::swap(g_tabs[i], g_tabs[i + 1]);
        L = TabStrip::layoutTabStrip();
        i++;
    }
    while (TabStrip::mayTradePlaces(i, i - 1) && drag.x < L.tabs[i - 1].slotX + L.tabs[i - 1].slotW / 2) {
        std::swap(g_tabs[i], g_tabs[i - 1]);
        L = TabStrip::layoutTabStrip();
        i--;
    }
    NXRender::requestFrame();
    return true;
}

/// The button came up: the tab glides into its place
static void tabDragEnd() {
    if (TabStrip::g_drag.moving) NXRender::requestFrame();
    TabStrip::g_drag = {};
}

/// The id of the tab drawn under the point, or 0 (the tab menu, middle-click)
static int tabAt(float mx, float my) { return TabStrip::tabAt(mx, my); }
