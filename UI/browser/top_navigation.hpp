#pragma once

// The top bar: the tabs (their geometry in tab_strip.hpp), the toolbar with
// the address field, and the bookmarks bar. Tabs show the site's icon (or a
// spinner while loading) and the title, cut to fit at a character boundary;
// hovering one for a moment shows its full title and address. The address
// field shows the site with the rest of the address dimmed, and the whole
// address while it is edited (address_bar.hpp).

extern void onCloseTab(int tabId);
extern void onSelectTab(int tabId);
extern void onNewTab();
static void openTabListMenu(float anchorRight, float anchorBottom);
static bool tabOverviewOpen();

/// What the address field shows when it is not edited, in two parts: the
/// host (without www.) and the rest of a web page's address, or the title of
/// anything else
struct AddressLabel {
    std::string host, rest;
};
static AddressLabel addressLabel(const Tab& tab) {
    const std::string scheme = ZepraBrowser::Security::schemeOf(tab.url);
    if (scheme == "http" || scheme == "https") {
        const std::string shown = ZepraBrowser::AddressSuggest::stripForDisplay(ZepraBrowser::Security::displayUrl(tab.url));
        const size_t end = shown.find_first_of("/?#");
        AddressLabel label{shown.substr(0, end), end == std::string::npos ? "" : shown.substr(end)};
        if (label.rest == "/") label.rest.clear();
        if (!label.host.empty()) return label;
    }
    return {displayTitle(tab.title, tab.url), ""};
}

static bool isStartTab(const Tab& tab) { return tab.url.empty() || tab.url == "zepra://start"; }

/// A turning arc: dots fading along three quarters of a circle
static void drawSpinner(float cx, float cy, float radius, uint32_t color) {
    const double t = steadyMs() / 1000.0;
    const float base = (float)std::fmod(t * 2 * M_PI * 1.1, 2 * M_PI);
    for (int i = 0; i < 9; i++) {
        float a = base - i * (float)(M_PI / 6);
        uint8_t alpha = (uint8_t)(230 - i * 22);
        gfx::circle(cx + std::cos(a) * radius, cy + std::sin(a) * radius, 1.5f, color, alpha);
    }
}

/// Whether the page came over a connection the lock may stand for (not http,
/// a certificate error, or a certificate the site panel's check found a problem with)
static bool connectionSecure(const Tab& tab) {
    using namespace ZepraBrowser::Security;
    return (tab.securityState == Secure || tab.securityState == Mixed) && certStateOf(tab.url) != 0;
}

/// A tab's icon at (x, y), 16px: spinner while it loads, else the site's icon
static void drawTabIcon(const Tab& tab, float x, float y) {
    if (loadProgress(tab.id) >= 0) {
        drawSpinner(x + 8, y + 8, 6, Glass::kAccent);
        return;
    }
    if (isStartTab(tab) || tab.url.rfind("zepra:", 0) == 0) {
        svg("zepra.svg", x, y, 16, Glass::kAccent);
        return;
    }
    const std::string scheme = ZepraBrowser::Security::schemeOf(tab.url);
    if (scheme == "http" || scheme == "https") {
        if (!drawFavicon(tab.url, x, y, 16)) letterIcon(tab.url, x, y, 16);
        return;
    }
    svg(scheme == "file" ? "ui-file.svg" : "ui-globe.svg", x, y, 16, Glass::kInkSoft);
}

/// The speaker of a tab that plays sound, crossed out when the tab is muted
static void drawAudioButton(const TabStrip::TabRect& r) {
    const NXRender::Rect& a = r.audioRect;
    const bool over = !r.audioOverIcon && hit(a.x, a.y, a.width, a.height) && !g_contextMenu.visible;
    if (over) {
        g_uiHoverHand = true;
        gfx::circle(a.x + 12, a.y + 12, 11, Glass::kInk, 28);
    }
    const bool muted = r.audio == ZepraBrowser::TabAudio::Icon::Muted;
    svg(muted ? "ui-speaker-muted.svg" : "ui-speaker.svg", a.x + 4, a.y + 4, 16, muted ? Glass::kInkSoft : Glass::kAccent);
}

static void drawCloseButton(const NXRender::Rect& c) {
    const bool over = hit(c.x, c.y, c.width, c.height) && !g_contextMenu.visible && !TabStrip::g_drag.moving;
    if (over) {
        g_uiHoverHand = true;
        gfx::circle(c.x + c.width / 2, c.y + c.height / 2, c.width / 2, Glass::kInk, 30);
    }
    svg("ui-close.svg", c.x + 3, c.y + 3, 16, over ? Glass::kInk : Glass::kInkSoft);
}

/// A 32px button on the bar: its icon, on a pane of glass while hovered or active
static void barButton(const NXRender::Rect& b, const char* icon, bool active = false) {
    const bool over = hit(b.x, b.y, b.width, b.height) && !g_contextMenu.visible;
    if (over) g_uiHoverHand = true;
    const std::string key = std::string("bar|") + icon;
    Glass::pane(b.x, b.y, b.width, b.height, 10, Glass::glide(key, active ? 0.8f : over ? 0.55f : 0, 140));
    svg(icon, b.x + (b.width - 18) / 2, b.y + (b.height - 18) / 2, 18, active ? Glass::kAccent : Glass::kInk);
}

static void drawTab(const TabStrip::Layout& L, const TabStrip::TabRect& r, const Tab& tab) {
    const float visX = std::max(L.viewX, r.x);
    const float visW = std::min(r.x + r.w, L.viewX + L.viewW) - visX;
    const bool hover = !g_contextMenu.visible && !TabStrip::g_drag.moving && hit(visX, L.y, visW, L.h);
    if (hover) g_uiHoverHand = true;
    const float glow = Glass::glide("tab|" + std::to_string(r.id) + "|hover", hover && !r.active ? 0.42f : 0, 140);
    if (!r.active) Glass::pane(r.x, L.y, r.w, L.h, 11, glow);

    // A tab opening or closing is cut to the width it has now
    g_nxGpu.pushClip(NXRender::Rect(visX, L.y - 1, std::max(0.0f, visW), L.h + 2));
    const float iconX = r.pinned || r.w < 60 ? r.x + (r.w - 16) / 2 : r.x + 11;
    if (r.audioOverIcon) drawAudioButton(r);
    else drawTabIcon(tab, iconX, L.y + 8);

    const bool closeShown = r.close.width > 0 && (r.active || hover);
    if (!r.pinned && r.w >= 60) {
        const float textX = r.x + 34;
        float right = closeShown ? r.close.x - 2 : r.x + r.w - 10;
        if (r.audioRect.width > 0 && !r.audioOverIcon) right = r.audioRect.x - 2;
        const std::string label = isStartTab(tab) ? std::string("New Tab") : displayTitle(tab.title, tab.url);
        if (right - textX > 8) {
            text(fitText(label, right - textX, 13.0f), textX, L.y + 21, r.active ? Glass::kInk : Glass::kInkSoft, 13.0f);
        }
    }
    if (r.audioRect.width > 0 && !r.audioOverIcon) drawAudioButton(r);
    if (closeShown) drawCloseButton(r.close);
    g_nxGpu.popClip();
}

static void renderTabStrip() {
    const TabStrip::Layout L = TabStrip::layoutTabStrip();
    g_nxGpu.pushClip(NXRender::Rect(L.viewX - 1, L.y - 3, L.viewW + 2, L.h + 6));

    // The active tab's pane: it flows to the tab that takes over
    const TabStrip::TabRect* active = nullptr;
    for (const TabStrip::TabRect& r : L.tabs) {
        if (r.active) active = &r;
    }
    if (active) {
        const bool dragged = TabStrip::g_drag.moving && TabStrip::g_drag.id == active->id;
        if (dragged) Glass::placeSpan("tabs|active", TabStrip::g_drag.x, active->w);
        const Glass::Span span = Glass::morph("tabs|active", active->id, active->slotX, active->slotW);
        const float x = L.viewX + span.at - L.scroll;
        if (span.size > 4 && !dragged) {   // (a moved tab brings its own, over the others)
            gfx::rrect(x, L.y + 2, span.size, L.h, 11, 0x4A2F66, 26);   // it stands a little off the bar
            Glass::pane(x, L.y, span.size, L.h, 11, 1);
        }
    }

    const TabStrip::TabRect* moving = nullptr;
    size_t movingIndex = 0;
    for (size_t i = 0; i < L.tabs.size() && i < g_tabs.size(); i++) {
        const TabStrip::TabRect& r = L.tabs[i];
        if (TabStrip::g_drag.moving && TabStrip::g_drag.id == r.id) {
            moving = &r;   // over the others
            movingIndex = i;
            continue;
        }
        if (r.x + r.w <= L.viewX || r.x >= L.viewX + L.viewW) continue;   // scrolled out of view
        // A hairline between two plain tabs
        const bool next = i + 1 < L.tabs.size() && !r.active && !L.tabs[i + 1].active;
        if (next) gfx::rect(std::round(r.x + r.w + TabStrip::kGap / 2 - 1), L.y + 9, 1, L.h - 18, Glass::kInk, 34);
        drawTab(L, r, g_tabs[i]);
    }
    if (moving) {
        // Solid, so the tabs it passes do not show through its title
        for (int i = 3; i >= 1; i--) gfx::rrect(moving->x - i, L.y + 2 - i, moving->w + 2 * i, L.h + 2 * i, 11 + i, 0x4A2F66, 14);
        gfx::rrect(moving->x, L.y, moving->w, L.h, 11, 0xFFFFFF);
        drawTab(L, *moving, g_tabs[movingIndex]);
    }
    g_nxGpu.popClip();

    // Tabs scrolled past an end fade out there
    if (L.overflow()) {
        const float y = L.y - 2, h = L.h + 4;
        auto edge = [&](float x, bool left) {
            const uint32_t c = g_settings.glassEffects ? Glass::backdropColor(x, L.y + L.h / 2) : Glass::g_solid;
            g_nxGpu.fillRectGradient(NXRender::Rect(x, y, 18, h), NXRender::Color(c).withAlpha(left ? 255 : 0),
                                     NXRender::Color(c).withAlpha(left ? 0 : 255), true);
        };
        if (L.scroll > 1) edge(L.viewX, true);
        if (L.scroll < L.maxScroll - 1) edge(L.viewX + L.viewW - 18, false);
    }

    barButton(L.plus, "ui-plus.svg");
    if (L.overflow()) barButton(L.chevron, "ui-chevron.svg", g_contextMenu.visible);
}

/// Whether the pointer is over text that a click edits (the text cursor)
static bool addressTextHovered() {
    return g_addressPill.width > 0 && !g_uiHoverHand && !g_contextMenu.visible &&
           hit(g_addressPill.x, g_addressPill.y, g_addressPill.width, g_addressPill.height);
}

/// The address field between the toolbar's buttons: in the middle of the
/// window, wider while it is edited
static void renderAddressField(float left, float right) {
    const Tab* tab = activeTab();
    g_addressPill = NXRender::Rect(0, 0, 0, 0);
    if (!tab || right - left < 80) return;
    const bool editing = g_addressFocused;
    const float room = right - left;
    // (beside the tabs it fills its place, which grows by itself: compactAddressWidth)
    const float w = compactLayout() ? room : Glass::glide("address|w", std::min(room, editing ? 860.0f : 720.0f), 220);
    const float x = std::round(std::clamp(((float)g_width - w) / 2, left, std::max(left, right - w)));
    const float y = toolbarTop() + 3, h = 34, r = h / 2;
    g_addressPill = NXRender::Rect(x, y, w, h);

    const bool hover = hit(x, y, w, h) && !g_contextMenu.visible;
    const float lit = Glass::glide("address|lit", editing ? 1 : hover ? 0.86f : 0.7f, 160);
    const float ring = Glass::glide("address|ring", editing ? 1 : 0, 160);
    if (ring > 0.01f) gfx::rrect(x - 3, y - 3, w + 6, h + 6, r + 3, Glass::kAccent, (uint8_t)(44 * ring));
    Glass::pane(x, y, w, h, r, lit);
    if (ring > 0.01f) Glass::outline(x, y, w, h, r, Glass::kAccent, (uint8_t)(235 * ring), 1.5f);

    // Left: the site's button (its panel: connection, permissions, cookies)
    const std::string scheme = ZepraBrowser::Security::schemeOf(tab->url);
    const bool web = scheme == "http" || scheme == "https";
    const bool typed = editing && !g_addressInput.empty() && g_addressInput != tab->url;
    const bool start = isStartTab(*tab);
    float textX = x + 38;
    if (web && !typed) {
        const bool open = g_activeSidebarPanel == SidebarPanel::SiteInfo;
        const bool secure = connectionSecure(*tab);
        const std::string warning = secure || editing ? "" : "Not secure";
        const float bw = warning.empty() ? 28 : textWidth(warning, 12.0f) + 36;
        const bool over = chromeButton(x + 4, y + 3, bw, 28, []() { togglePanel(SidebarPanel::SiteInfo); });
        if (over || open) gfx::rrect(x + 4, y + 3, bw, 28, 14, Glass::kInk, open ? 34 : 20);
        const uint32_t tint = secure ? Glass::kInkSoft : 0xC02648;
        svg(secure ? "ui-lock.svg" : "ui-warning.svg", x + 10, y + 9, 16, tint);
        if (secure && tab->securityState == ZepraBrowser::Security::Mixed) gfx::circle(x + 25, y + 23, 3.5f, 0xE08A00);
        if (!warning.empty()) text(warning, x + 30, y + 21.5f, tint, 12.0f);
        textX = x + 4 + bw + 6;
    } else {
        svg("ui-search.svg", x + 12, y + 9, 16, Glass::kInkSoft);
    }

    // Right: the zoom when it is not 100%, and the star
    float end = x + w - 8;
    if (currentPageBookmarkable()) {
        const bool marked = isCurrentPageBookmarked();
        const bool over = chromeButton(end - 26, y + 3, 28, 28, []() { toggleBookmarkForCurrentPage(); });
        if (over) gfx::circle(end - 12, y + 17, 14, Glass::kInk, 22);
        svg(marked ? "ui-star-filled.svg" : "ui-star.svg", end - 21, y + 8, 18, marked ? Glass::kGold : Glass::kInkSoft);
        end -= 32;
    }
    const int zoom = g_siteZoom.get(zoomSiteOf(g_currentUrl));
    if (zoom != 100 && !editing) {
        const std::string label = std::to_string(zoom) + "%";
        const float zw = textWidth(label, 11.0f) + 16;
        const bool over = chromeButton(end - zw, y + 6, zw, 22, []() { zoomPage(0); });
        gfx::rrect(end - zw, y + 6, zw, 22, 11, Glass::kInk, over ? 40 : 20);
        text(label, end - zw + 8, y + 21, Glass::kInkSoft, 11.0f);
        end -= zw + 6;
    }

    // The text
    const float textW = end - textX - 4, baseline = y + 22;
    if (textW > 8) {
        const bool empty = editing ? g_addressInput.empty() : start;
        if (empty) {
            text(fitText("Search with " + UD::searchEngineById(g_settings.searchEngine).name + " or enter address", textW, 13.0f),
                 textX, baseline, Glass::kInkSoft, 13.0f);
            g_addressTextX = textX;
            if (editing && (g_cursorBlink / 30) % 2 == 0) gfx::rect(textX - 1, y + 9, 1.5f, 16, Glass::kAccent);
        } else if (editing) {
            paintAddressText(textX, baseline, textW, Glass::kInk);   // RELEASE-HOOK WP3 address paint
        } else {
            const AddressLabel label = addressLabel(*tab);
            const std::string host = fitText(label.host, textW, 13.0f);
            text(host, textX, baseline, Glass::kInk, 13.0f);
            const float hostW = textWidth(host, 13.0f);
            if (!label.rest.empty() && textW - hostW > 24) {
                text(fitText(label.rest, textW - hostW - 2, 13.0f), textX + hostW, baseline, 0x85778E, 13.0f);
            }
        }
    }

    // How far the page has loaded: a line along the bottom
    const double p = loadProgress(tab->id);
    if (p >= 0) {
        const float full = w - 2 * r;
        const float done = Glass::glide("address|load", full * (float)std::clamp(p, 0.04, 1.0), 260, 0);
        gfx::rrect(x + r, y + h - 3, std::min(full, done), 2, 1, Glass::kAccent);
    }
}

/// The full title and address of the tab the pointer rests on
static void renderTabTooltip() {
    if (chromeBottom() <= 0) return;
    TabStrip::Layout L = TabStrip::layoutTabStrip();
    int id = TabStrip::tooltipTab(L);
    if (!id) return;
    const Tab* tab = nullptr;
    for (const Tab& t : g_tabs) {
        if (t.id == id) tab = &t;
    }
    const TabStrip::TabRect* rect = nullptr;
    for (const TabStrip::TabRect& r : L.tabs) {
        if (r.id == id) rect = &r;
    }
    if (!tab || !rect || isStartTab(*tab)) return;
    const float maxW = std::min(480.0f, (float)g_width - 16);
    std::string title = fitText(displayTitle(tab->title, tab->url), maxW - 20, 12.0f);
    std::string url = fitText(ZepraBrowser::Security::displayUrl(tab->url), maxW - 20, 11.0f);
    float w = std::max(textWidth(title, 12.0f), textWidth(url, 11.0f)) + 20;
    float h = 44;
    float x = std::clamp(std::max(L.viewX, rect->x), 8.0f, (float)g_width - w - 8);
    float y = L.y + L.h + 6;
    Glass::panel("tooltip", x, y, w, h, 10, 0xFFFFFF, 232);
    text(title, x + 10, y + 18, 0x2A2233, 12.0f);
    text(url, x + 10, y + 35, Glass::kInkSoft, 11.0f);
}

/// Back, forward, reload (and Home while the sidebar, which has it, is hidden);
/// returns where they end
static float renderToolbarLeft() {
    float x = toolbarLeft();
    const float y = toolbarTop() + 4;
    toolbarIcon(x, y, "ui-back.svg", canGoBack(), false, []() { goBack(); });
    x += 36;
    toolbarIcon(x, y, "ui-forward.svg", canGoForward(), false, []() { goForward(); });
    x += 36;
    // Reload, or stop while the page loads
    toolbarIcon(x, y, g_isLoading ? "ui-close.svg" : "ui-reload.svg", g_isLoading || !g_currentUrl.empty(), false, []() {
        if (g_isLoading) stopLoading();
        else if (!g_currentUrl.empty()) reload(false);
    });
    x += 36;
    if (!g_leftSidebarVisible) {
        toolbarIcon(x, y, "ui-home.svg", true, false, []() { onNavigate(g_settings.homePage); });
        x += 36;
    }
    return x;
}

/// The open tabs and the menu (and the downloads while one runs, or while the
/// sidebar is hidden); returns where they start
static float renderToolbarRight() {
    const float y = toolbarTop() + 4;
    float x = (float)g_width - 12 - 32;
    const float menuRight = x + 32, menuBottom = y + 33;
    toolbarIcon(x, y, "ui-menu.svg", true, appMenuOpen(),
                [menuRight, menuBottom]() { toggleAppMenu(menuRight, menuBottom); });
    x -= 36;
    // How many tabs are open, in a small tab; opens the overview of them all
    toolbarIcon(x, y, "", true, tabOverviewOpen(), []() { toggleTabOverview(); });
    const uint32_t ink = tabOverviewOpen() ? Glass::kAccent : Glass::kInk;
    Glass::outline(x + 7, y + 7, 18, 18, 5, ink, 255, 1.6f);
    const std::string count = g_tabs.size() > 99 ? std::string("99") : std::to_string(g_tabs.size());
    const float size = count.size() > 1 ? 9.0f : 11.0f;
    text(count, x + 16 - textWidth(count, size) / 2, y + (count.size() > 1 ? 19.5f : 20), ink, size);
    if (plusInToolbar()) {
        x -= kToolStep;
        toolbarIcon(x, y, "ui-plus.svg", true, false, []() { onNewTab(); });
    }
    if (downloadsInToolbar()) {
        x -= 36;
        toolbarIcon(x, y, "ui-download.svg", true, g_activeSidebarPanel == SidebarPanel::Downloads,
                    []() { togglePanel(SidebarPanel::Downloads); });
        if (g_downloads.hasActive()) gfx::circle(x + 25, y + 7, 4, Glass::kAccent);
    }
    return x;
}

inline void renderTopBar() {
    Glass::backdrop("bar", 0, 0, (float)g_width, topBarHeight());
    toolbarIcon(12, TabStrip::kTabTop, "ui-sidebar.svg", true, g_leftSidebarVisible, []() { toggleSidebar(); });
    if (tabsOnTop()) renderTabStrip();
    const float left = renderToolbarLeft();
    const float right = renderToolbarRight();
    // In the compact layout the tabs follow the field in the same row
    renderAddressField(left + 8, compactLayout() ? left + 8 + compactAddressWidth() : right - 12);
    renderBookmarksBar();
}

inline bool handleTopBarClick(float mx, float my) {
    if (my >= chromeBottom()) return false; // Not in top bar

    // The first click selects the whole address; later clicks place the caret
    if (TabStrip::inRect(g_addressPill, mx, my)) {
        if (!g_addressFocused) focusAddressBar();
        else clickAddressText(mx, g_mouseModifiers.shift);
        return true;
    }

    TabStrip::Layout L = TabStrip::layoutTabStrip();
    // The speaker mutes or unmutes the tab (RELEASE-HOOK WP6)
    if (int id = TabStrip::audioAt(L, mx, my)) {
        toggleTabMuted(id);
        return true;
    }
    bool onClose = false;
    if (int id = TabStrip::tabAt(L, mx, my, &onClose)) {
        if (onClose) {
            onCloseTab(id);
        } else {
            tabDragPress(L, id, mx);
            if (id != g_activeTabId) onSelectTab(id);
            else blurAddressBar();
        }
        return true;
    }
    if (TabStrip::inRect(L.plus, mx, my)) {
        onNewTab();
        return true;
    }
    if (TabStrip::inRect(L.chevron, mx, my)) {
        openTabListMenu(L.chevron.x + L.chevron.width, L.chevron.y + L.chevron.height);
        return true;
    }
    return true; // Consumed
}
