#pragma once

// The sidebar of the "Side tabs" layout: the tabs as a list, with the sidebar's
// places in a row above it and the browser's own below. Pinned tabs come first.
// Included once into zepra_browser.cpp, after top_navigation.hpp.

namespace SideTabs {

constexpr float kRow = 36, kGapRow = 2;

struct Row {
    int id = 0;
    float x = 0, y = 0, w = 0, h = 0;   // cut to the part of the list in view
};
static std::vector<Row> g_rows;      // as drawn in the last frame
static float g_scroll = 0, g_maxScroll = 0;
static float g_top = 0, g_bottom = 0;   // the list's place
static int g_scrolledFor = 0;        // the active tab the list last followed

static bool shown() { return sideTabsLayout() && g_leftSidebarVisible && !g_pageFullscreen; }

/// A small icon in the rows above and below the list
static void icon(float x, float y, const char* name, const std::string& id, bool active, std::function<void()> action) {
    const bool over = chromeButton(x, y, 34, 34, std::move(action));
    Glass::pane(x, y, 34, 34, 11, Glass::glide("side|" + id, active ? 0.9f : over ? 0.55f : 0, 140));
    svg(name, x + 7, y + 7, 20, active ? Glass::kAccent : Glass::kInk);
}

} // namespace SideTabs

/// The tab whose row is under the point, or 0
static int sideTabAt(float x, float y) {
    if (!SideTabs::shown()) return 0;
    for (const SideTabs::Row& r : SideTabs::g_rows) {
        if (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h) return r.id;
    }
    return 0;
}

/// The wheel over the list scrolls it
static bool sideTabsWheel(float x, float y, float delta) {
    if (!SideTabs::shown() || x >= SIDE_TABS_WIDTH || y < topBarHeight()) return false;
    SideTabs::g_scroll = std::clamp(SideTabs::g_scroll - delta * 48.0f, 0.0f, SideTabs::g_maxScroll);
    NXRender::requestFrame();
    return true;
}

static void renderSideTabs() {
    using namespace SideTabs;
    g_rows.clear();
    TabStrip::keepPinnedFirst();
    const float top = topBarHeight(), w = SIDE_TABS_WIDTH, h = (float)g_height - top;
    Glass::backdrop("rail", 0, top, w, h);
    Glass::pageCorner(w, top, 12);
    const float gx = 6, gy = top + 4, gw = w - 12, gh = h - 12;
    if (g_settings.glassEffects) {
        gfx::rrect(gx, gy, gw, gh, 16, 0xFFFFFF, 104);
        Glass::fade(gx + 8, gy + 1, gw - 16, 90, 0xFFFFFF, 90, 0);
        Glass::outline(gx, gy, gw, gh, 16, 0xFFFFFF, 210);
    } else {
        gfx::rrect(gx, gy, gw, gh, 16, 0xFFFFFF, 150);
    }
    chromeButton(0, top, w, h, nullptr);

    // Above: the places, evenly spread
    const float step = (gw - 16 - 34) / 4;
    float ix = gx + 8;
    const float iy = gy + 8;
    icon(ix, iy, "ui-home.svg", "home", false, []() { closePanel(); onNavigate(g_settings.homePage); });
    icon(ix + step, iy, "ui-bookmarks.svg", "bookmarks", g_activeSidebarPanel == SidebarPanel::Bookmarks,
         []() { togglePanel(SidebarPanel::Bookmarks); });
    icon(ix + 2 * step, iy, "ui-history.svg", "history", g_activeSidebarPanel == SidebarPanel::History,
         []() { togglePanel(SidebarPanel::History); });
    icon(ix + 3 * step, iy, "ui-download.svg", "downloads", g_activeSidebarPanel == SidebarPanel::Downloads,
         []() { togglePanel(SidebarPanel::Downloads); });
    if (g_downloads.hasActive()) gfx::circle(ix + 3 * step + 28, iy + 7, 4, Glass::kAccent);
    icon(ix + 4 * step, iy, "ui-search.svg", "search", g_activeSidebarPanel == SidebarPanel::Tabs,
         []() { togglePanel(SidebarPanel::Tabs); });

    // Below: the browser's own
    const float by = gy + gh - 42;
    gfx::rect(gx + 12, by - 6, gw - 24, 1, Glass::kInk, 26);
    icon(ix, by, "ui-account.svg", "account", g_activeSidebarPanel == SidebarPanel::Account,
         []() { togglePanel(SidebarPanel::Account); });
    icon(ix + step, by, "ui-customize.svg", "customize", g_activeSidebarPanel == SidebarPanel::Customize,
         []() { togglePanel(SidebarPanel::Customize); });
    if (ZepraBrowser::Recovery::extensionsAllowed()) {
        icon(ix + 2 * step, by, "ui-extensions.svg", "extensions", false,
             []() { closePanel(); onNavigate(ZepraBrowser::Packs::kPageUrl); });
    }
    icon(ix + 3 * step, by, "ui-settings.svg", "settings", g_activeSidebarPanel == SidebarPanel::Settings,
         []() { togglePanel(SidebarPanel::Settings); });
    icon(ix + 4 * step, by, "ui-help.svg", "help", g_activeSidebarPanel == SidebarPanel::Help,
         []() { togglePanel(SidebarPanel::Help); });

    // New tab, then the list
    const float ny = iy + 42;
    const bool overNew = chromeButton(gx + 6, ny, gw - 12, kRow, []() { onNewTab(); });
    Glass::pane(gx + 6, ny, gw - 12, kRow, 11, Glass::glide("side|new", overNew ? 0.6f : 0.25f, 140));
    svg("ui-plus.svg", gx + 16, ny + 9, 18, Glass::kInk);
    text("New tab", gx + 42, ny + 23, Glass::kInk, 13.0f);

    g_top = ny + kRow + 8;
    g_bottom = by - 12;
    const float view = g_bottom - g_top, pitch = kRow + kGapRow;
    if (view < kRow) return;
    g_maxScroll = std::max(0.0f, g_tabs.size() * pitch - kGapRow - view);
    if (g_scrolledFor != g_activeTabId) {
        for (size_t i = 0; i < g_tabs.size(); i++) {
            if (g_tabs[i].id != g_activeTabId) continue;
            const float at = (float)i * pitch;
            if (at < g_scroll) g_scroll = at;
            if (at + kRow > g_scroll + view) g_scroll = at + kRow - view;
        }
        g_scrolledFor = g_activeTabId;
    }
    g_scroll = std::clamp(g_scroll, 0.0f, g_maxScroll);
    const float scroll = Glass::glide("side|scroll", g_scroll, 160);

    g_nxGpu.pushClip(NXRender::Rect(gx, g_top - 2, gw, view + 4));
    const size_t hitsBefore = g_chromeHitsNext.size();
    const float rx = gx + 6, rw = gw - 12;
    // The active tab's pane flows from row to row
    for (size_t i = 0; i < g_tabs.size(); i++) {
        if (g_tabs[i].id != g_activeTabId) continue;
        const Glass::Span span = Glass::morph("side|active", g_activeTabId, (float)i * pitch, kRow);
        Glass::pane(rx, g_top + span.at - scroll, rw, span.size, 11, 1);
    }
    for (size_t i = 0; i < g_tabs.size(); i++) {
        const Tab& tab = g_tabs[i];
        const float y = g_top + Glass::glide("side|" + std::to_string(tab.id) + "|y", (float)i * pitch) - scroll;
        if (y + kRow <= g_top || y >= g_bottom) continue;
        const int id = tab.id;
        const bool active = id == g_activeTabId;
        const bool inView = g_mouseY >= g_top && g_mouseY < g_bottom && !g_contextMenu.visible;
        const bool over = chromeButton(rx, y, rw, kRow, [id]() { onSelectTab(id); }) && inView;
        if (!active) Glass::pane(rx, y, rw, kRow, 11, Glass::glide("side|" + std::to_string(id) + "|hover", over ? 0.45f : 0, 140));
        drawTabIcon(tab, rx + 10, y + 10);
        float right = rx + rw - 10;
        if (over || active) {
            const bool overClose = chromeButton(rx + rw - 30, y + 7, 22, 22, [id]() { onCloseTab(id); }) && inView;
            if (overClose) gfx::circle(rx + rw - 19, y + 18, 11, Glass::kInk, 30);
            svg("ui-close.svg", rx + rw - 27, y + 10, 16, overClose ? Glass::kInk : Glass::kInkSoft);
            right = rx + rw - 32;
        } else if (tab.pinned) {
            svg("ui-pin.svg", rx + rw - 24, y + 11, 14, Glass::kInkSoft);
            right = rx + rw - 28;
        }
        const auto audio = tabAudioIcon(id);
        if (audio != ZepraBrowser::TabAudio::Icon::Quiet) {
            const bool muted = audio == ZepraBrowser::TabAudio::Icon::Muted;
            chromeButton(right - 22, y + 7, 22, 22, [id]() { toggleTabMuted(id); });
            svg(muted ? "ui-speaker-muted.svg" : "ui-speaker.svg", right - 19, y + 10, 16, muted ? Glass::kInkSoft : Glass::kAccent);
            right -= 26;
        }
        const std::string title = isStartTab(tab) ? std::string("New Tab") : displayTitle(tab.title, tab.url);
        text(fitText(title, right - rx - 36, 13.0f), rx + 34, y + 23, active ? Glass::kInk : Glass::kInkSoft, 13.0f);
        const float cutTop = std::max(y, g_top), cutBottom = std::min(y + kRow, g_bottom);
        g_rows.push_back({id, rx, cutTop, rw, cutBottom - cutTop});
    }
    g_nxGpu.popClip();
    // Rows scrolled partly out take clicks only where they show
    for (size_t i = hitsBefore; i < g_chromeHitsNext.size(); i++) {
        ChromeHit& c = g_chromeHitsNext[i];
        const float a = std::max(c.y, g_top), b = std::min(c.y + c.h, g_bottom);
        c.y = a;
        c.h = std::max(0.0f, b - a);
    }
    if (g_maxScroll > 0) {
        const float thumb = std::max(24.0f, view * view / (view + g_maxScroll));
        gfx::rrect(gx + gw - 5, g_top + (view - thumb) * (g_scroll / g_maxScroll), 3, thumb, 1.5f, Glass::kInk, 50);
    }
}
