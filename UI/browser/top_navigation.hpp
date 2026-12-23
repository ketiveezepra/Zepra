#pragma once

// The top bar: toolbar buttons, the tab strip (its geometry in tab_strip.hpp),
// the bookmarks bar. The active tab is the address field: unfocused it shows
// the site's host with its lock, focused the address being edited. The other
// tabs show the site icon (or a spinner while loading) and the title, cut to
// fit at a character boundary; hovering one for a moment shows its full title
// and address.

extern void onCloseTab(int tabId);
extern void onSelectTab(int tabId);
extern void onNewTab();
static void openTabListMenu(float anchorRight, float anchorBottom);

static NXRender::Rect g_tabStripRect;   // the row the tabs, + and the chevron take (the wheel)

/// What the unfocused active tab shows: the host (without www.) of a web
/// page, the title of anything else
static std::string activeTabLabel(const Tab& tab) {
    const std::string scheme = ZepraBrowser::Security::schemeOf(tab.url);
    if (scheme == "http" || scheme == "https") {
        std::string host = UD::hostOf(ZepraBrowser::Security::displayUrl(tab.url));
        if (host.rfind("www.", 0) == 0) host = host.substr(4);
        if (!host.empty()) return host;
    }
    return displayTitle(tab.title, tab.url);
}

static bool isStartTab(const Tab& tab) { return tab.url.empty() || tab.url == "zepra://start"; }

/// A turning arc: twelve dots fading along three quarters of a circle
static void drawSpinner(float cx, float cy, float radius, uint32_t color) {
    const double t = steadyMs() / 1000.0;
    const float base = (float)std::fmod(t * 2 * M_PI * 1.1, 2 * M_PI);
    for (int i = 0; i < 9; i++) {
        float a = base - i * (float)(M_PI / 6);
        uint8_t alpha = (uint8_t)(230 - i * 22);
        gfx::circle(cx + std::cos(a) * radius, cy + std::sin(a) * radius, 1.6f, color, alpha);
    }
}

/// The lock (secure), or a red warning (http, certificate error, or a
/// certificate the site panel's check found a problem with) for the active tab
static void drawSecurityIcon(const Tab& tab, float x, float y) {
    using namespace ZepraBrowser::Security;
    if ((tab.securityState == Secure || tab.securityState == Mixed) && certStateOf(tab.url) != 0) {
        gfx::rrect(x + 15, y + 6, 10, 10, 5, 0xFFFFFF);
        gfx::rrect(x + 17, y + 8, 6, 8, 3, 0x9B6FC9);
        gfx::rrect(x + 13, y + 12, 14, 10, 2, 0xFFFFFF);
        if (tab.securityState == Mixed) gfx::circle(x + 27, y + 21, 4, 0xF59E0B);
    } else {
        gfx::circle(x + 20, y + 14, 8, 0xE11D48);
        gfx::rect(x + 19, y + 9, 2, 6, 0xFFFFFF);
        gfx::rect(x + 19, y + 17, 2, 2, 0xFFFFFF);
    }
}

/// A tab's icon at (x, y), 16px: spinner while it loads, else the site's icon
static void drawTabIcon(const Tab& tab, float x, float y) {
    if (loadProgress(tab.id) >= 0) {
        drawSpinner(x + 8, y + 8, 6, 0xFFFFFF);
        return;
    }
    if (isStartTab(tab) || tab.url.rfind("zepra:", 0) == 0) {
        svg("zepra.svg", x, y, 16, 0xEEEEEE);
        return;
    }
    const std::string scheme = ZepraBrowser::Security::schemeOf(tab.url);
    if (scheme == "http" || scheme == "https") {
        if (!drawFavicon(tab.url, x, y, 16)) letterIcon(tab.url, x, y, 16);
        return;
    }
    svg(scheme == "file" ? "file.svg" : "globe.svg", x, y, 16, 0xEEEEEE);
}

/// The speaker of a tab that plays sound, crossed out when the tab is muted
static void drawAudioButton(const TabStrip::TabRect& r, bool clickable) {
    const NXRender::Rect& a = r.audioRect;
    const bool over = clickable && hit(a.x, a.y, a.width, a.height) && !g_contextMenu.visible;
    if (over) {
        g_uiHoverHand = true;
        gfx::circle(a.x + 12, a.y + 12, 12, 0xFFFFFF, 90);
    }
    const bool muted = r.audio == ZepraBrowser::TabAudio::Icon::Muted;
    svg(muted ? "speaker-muted.svg" : "speaker.svg", a.x + 4, a.y + 4, 16, 0xFFFFFF);
}

static void drawCloseButton(const NXRender::Rect& c) {
    bool over = hit(c.x, c.y, c.width, c.height);
    if (over) g_uiHoverHand = true;
    gfx::circle(c.x + 12, c.y + 14, 12, 0xFFFFFF, over ? 120 : 60);
    svg("close.svg", c.x + 4, c.y + 6, 16, 0x333333);
}

static void renderTabStrip() {
    TabStrip::Layout L = TabStrip::layoutTabStrip();
    // Editing the address: its tab is the field, so it must be in view
    if (g_addressFocused) {
        for (const TabStrip::TabRect& r : L.tabs) {
            if (r.active && (r.x < L.viewX - 0.5f || r.x + r.w > L.viewX + L.viewW + 0.5f)) {
                TabStrip::g_scrolledFor = 0;
                L = TabStrip::layoutTabStrip();
                break;
            }
        }
    }
    const float y = L.rowY;
    float stripRight = L.overflow() ? L.chevron.x + L.chevron.width : L.plus.x + L.plus.width;
    g_tabStripRect = NXRender::Rect(L.viewX, L.y, stripRight - L.viewX, L.h);
    g_addressPill = NXRender::Rect(0, 0, 0, 0);

    g_nxGpu.pushClip(NXRender::Rect(L.viewX, L.y - 2, L.viewW, L.h + 4));
    for (size_t i = 0; i < L.tabs.size() && i < g_tabs.size(); i++) {
        const TabStrip::TabRect& r = L.tabs[i];
        const Tab& tab = g_tabs[i];
        if (r.x + r.w <= L.viewX || r.x >= L.viewX + L.viewW) continue;   // scrolled out of view
        const float visX = std::max(L.viewX, r.x);
        const float visW = std::min(r.x + r.w, L.viewX + L.viewW) - visX;
        const bool hover = hit(visX, L.y, visW, L.h) && !g_contextMenu.visible;
        if (hover) g_uiHoverHand = true;

        gfx::rrect(r.x, L.y, r.w, L.h, 18, 0xFFFFFF, r.active ? 80 : (hover ? 100 : 40));

        const bool editing = r.active && g_addressFocused;
        const bool closeShown = r.active || hover;
        const bool closeInIcon = r.closeOverIcon && r.close.width > 0 && closeShown;
        const bool closeAtRight = !r.closeOverIcon && closeShown;

        // The icon: the site panel's button on the active web page, else the site icon
        const std::string scheme = ZepraBrowser::Security::schemeOf(tab.url);
        const bool web = scheme == "http" || scheme == "https";
        if (closeInIcon) {
            drawCloseButton(r.close);
        } else if (r.audioOverIcon) {
            drawAudioButton(r, !r.closeOverIcon);
        } else if (r.active && web && !(editing && !g_addressInput.empty() && g_addressInput != tab.url)) {
            if (r.x >= L.viewX && r.x + 36 <= L.viewX + L.viewW) {
                bool over = chromeButton(r.x + 4, y - 2, 32, 32, []() {
                    g_leftSidebarVisible = true;
                    togglePanel(SidebarPanel::SiteInfo);
                });
                if (over || g_activeSidebarPanel == SidebarPanel::SiteInfo) gfx::circle(r.x + 20, y + 14, 13, 0xFFFFFF, 70);
            }
            if (loadProgress(tab.id) >= 0) drawSpinner(r.x + 20, y + 14, 6, 0xFFFFFF);
            else drawSecurityIcon(tab, r.x, y);
        } else {
            drawTabIcon(tab, r.x + 12, y + 6);
        }

        // The text
        const float textX = r.x + 36;
        float textW = r.w - 36 - (closeAtRight ? 36 : 12);
        if (r.audioRect.width > 0 && !r.audioOverIcon) textW = r.audioRect.x - 4 - textX;
        if (r.closeOverIcon) textW = 0;   // a narrow tab is its icon
        bool placeholder = false;
        std::string label;
        if (r.active) {
            if (editing ? g_addressInput.empty() : isStartTab(tab)) {
                label = "Search with " + UD::searchEngineById(g_settings.searchEngine).name + " or enter address";
                placeholder = true;
            } else if (!editing) {
                label = activeTabLabel(tab);
            }
            g_addressPill = NXRender::Rect(visX, L.y, visW, L.h);
        } else {
            label = isStartTab(tab) ? std::string("New Tab") : displayTitle(tab.title, tab.url);
        }
        if (textW > 8) {
            const uint32_t color = placeholder ? 0x888888 : 0xFFFFFF;
            if (editing && !placeholder) {
                // The edited address: caret, selection, completion (address_bar.hpp)
                paintAddressText(textX, y + 15, std::max(0.0f, textW - 8), color);   // RELEASE-HOOK WP3 address paint
            } else {
                text(fitText(label, textW, 13.0f), textX, y + 15, color, 13.0f);
                if (editing && (g_cursorBlink / 30) % 2 == 0) {
                    g_addressTextX = textX;
                    gfx::rect(textX, y + 6, 2, 16, 0xFFFFFF);
                }
            }
        }

        if (r.audioRect.width > 0 && !r.audioOverIcon) drawAudioButton(r, true);
        if (closeAtRight) drawCloseButton(r.close);

        // How far the active tab's page has loaded: a line under the pill
        if (r.active) {
            double p = loadProgress(tab.id);
            if (p >= 0) {
                float lineW = (r.w - 36) * (float)std::clamp(p, 0.0, 1.0);
                gfx::rrect(r.x + 18, L.y + L.h - 3, r.w - 36, 2, 1, 0xFFFFFF, 50);
                gfx::rrect(r.x + 18, L.y + L.h - 3, lineW, 2, 1, 0xFFFFFF, 230);
            }
        }
    }
    g_nxGpu.popClip();

    // New tab
    {
        const NXRender::Rect& p = L.plus;
        bool over = hit(p.x, p.y, p.width, p.height) && !g_contextMenu.visible;
        if (over) g_uiHoverHand = true;
        gfx::rrect(p.x, p.y, p.width, p.height, 18, 0xFFFFFF, over ? 100 : 50);
        svg("plus.svg", p.x + 8, y + 2, 24, 0xFFFFFF);
    }
    // Every tab, when they do not all fit
    if (L.overflow()) {
        const NXRender::Rect& c = L.chevron;
        bool over = hit(c.x, c.y, c.width, c.height) && !g_contextMenu.visible;
        if (over) g_uiHoverHand = true;
        gfx::rrect(c.x, c.y, c.width, c.height, 16, 0xFFFFFF, over ? 100 : 50);
        svg("chevron-down.svg", c.x + 6, y + 4, 20, 0xFFFFFF);
    }
}

/// The full title and address of the tab the pointer rests on
static void renderTabTooltip() {
    if (chromeBottom() <= 0 || g_addressFocused) return;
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
    gfx::rrect(x, y + 2, w, h, 8, 0x000000, 30);
    gfx::rrect(x, y, w, h, 8, 0xFFFFFF);
    gfx::border(x, y, w, h, 1, 0xE4D8E6);
    text(title, x + 10, y + 18, 0x2A2233, 12.0f);
    text(url, x + 10, y + 35, 0x7A6F80, 11.0f);
}

inline void renderTopBar() {
    float barWidth = g_width;
    float topBarHeight = TOPBAR_HEIGHT;
    gfx::gradient(0, 0, barWidth, topBarHeight, 0xD4ABC6, 0xC8A8D0);

    float y = topBarRowY();
    float leftX = g_leftSidebarVisible ? LEFT_SIDEBAR_WIDTH + 16 : 16;
    renderToolbarLeft(leftX, y);   // back, forward, reload, home (they end where the tabs start)
    renderTabStrip();
    renderToolbarRight(y);         // bookmark star, downloads, settings, the app menu
    renderBookmarksBar();
}

inline bool handleTopBarClick(float mx, float my) {
    if (my >= chromeBottom()) return false; // Not in top bar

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
        } else if (id == g_activeTabId) {
            // The first click selects the whole address; later clicks place the caret
            if (!g_addressFocused) focusAddressBar();
            else clickAddressText(mx, g_mouseModifiers.shift);
        } else {
            onSelectTab(id);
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
