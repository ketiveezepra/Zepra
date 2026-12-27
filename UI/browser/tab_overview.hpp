#pragma once

// The tab overview: every open tab as a small picture of its page, over the
// content area (the button with the number, or Ctrl+Shift+\). A picture is
// taken of the page in front, at most every few seconds and only while it
// draws anyway; it stays in memory and goes with its tab. Included once into
// zepra_browser.cpp, after side_tabs.hpp.

namespace TabOverview {

constexpr double kPictureEveryMs = 4000;
constexpr int kPictureW = 360;
constexpr float kShape = 0.56f;      // a picture's height for its width

struct Picture {
    uint32_t texture = 0;
    int w = 0, h = 0;
    double takenMs = 0;
    std::string url;
};
static std::unordered_map<int, Picture> g_pictures;   // by tab

struct Card {
    int id = 0;
    float x = 0, y = 0, w = 0, h = 0;
};
static std::vector<Card> g_cards;    // as drawn in the last frame
static bool g_open = false;
static int g_forTab = 0;             // what was in front when it opened: anything else closes it
static std::string g_forUrl;
static int g_pick = 0;               // the card the arrow keys are on (g_tabs.size(): the new tab)
static int g_columns = 1;
static float g_scroll = 0, g_maxScroll = 0;

static void dropClosedTabs() {
    for (auto it = g_pictures.begin(); it != g_pictures.end();) {
        const int id = it->first;
        const bool open = std::any_of(g_tabs.begin(), g_tabs.end(), [id](const Tab& t) { return t.id == id; });
        if (open) {
            ++it;
            continue;
        }
        if (it->second.texture) g_nxGpu.destroyTexture(it->second.texture);
        it = g_pictures.erase(it);
    }
}

static void rememberFront() {
    g_forTab = g_activeTabId;
    g_forUrl = g_currentUrl;
}

static void close() {
    g_open = false;
    g_cards.clear();
    NXRender::requestFrame();
}

} // namespace TabOverview

static bool tabOverviewOpen() { return TabOverview::g_open; }

static void toggleTabOverview() {
    using namespace TabOverview;
    if (g_open) return close();
    if (g_pageFullscreen) return;
    closePanel();
    g_addressFocused = false;
    g_open = true;
    g_scroll = 0;
    rememberFront();
    g_pick = std::max(0, tabIndexOf(g_activeTabId));
    g_pictures[g_activeTabId].takenMs = 0;   // a fresh one of the page in front
    NXRender::requestFrame();
}

/// Called right after the page is painted, before anything is drawn over it
static void keepTabPicture(float x, float y, float w, float h) {
    using namespace TabOverview;
    if ((g_tabs.size() < 2 && !g_open) || !g_layoutRoot || !g_layoutPainted || w < 40 || h < 40) return;
    Picture& p = g_pictures[g_activeTabId];
    const double now = steadyMs();
    if (p.takenMs > 0 && p.url == g_currentUrl && now - p.takenMs < kPictureEveryMs) return;
    p.takenMs = now;
    p.url = g_currentUrl;

    // The top of the view, in a card's shape
    const float scale = g_width > 0 ? (float)g_nxGpu.width() / (float)g_width : 1.0f;
    const int fbw = g_nxGpu.width(), fbh = g_nxGpu.height();
    const int px = std::max(0, (int)std::lround(x * scale)), py = std::max(0, (int)std::lround(y * scale));
    const int pw = std::min(fbw - px, (int)std::lround(w * scale));
    const int ph = std::min(fbh - py, (int)std::lround(std::min(h, w * kShape) * scale));
    static std::vector<uint8_t> rgb;
    if (pw <= 0 || ph <= 0 || !g_nxGpu.readPixels(px, fbh - py - ph, pw, ph, rgb)) return;
    const int tw = std::min(kPictureW, pw), th = std::max(1, (int)std::lround((double)tw * ph / pw));
    std::vector<uint8_t> rgba((size_t)tw * th * 4, 255);
    for (int j = 0; j < th; j++) {
        const int y0 = j * ph / th, y1 = std::max(y0 + 1, (j + 1) * ph / th);
        for (int i = 0; i < tw; i++) {
            const int x0 = i * pw / tw, x1 = std::max(x0 + 1, (i + 1) * pw / tw);
            uint32_t sum[3] = {0, 0, 0}, n = 0;
            for (int b = y0; b < y1; b++) {
                const uint8_t* row = &rgb[(size_t)(ph - 1 - b) * pw * 3];   // rows run bottom-up
                for (int a = x0; a < x1; a++, n++) {
                    for (int k = 0; k < 3; k++) sum[k] += row[a * 3 + k];
                }
            }
            for (int k = 0; k < 3; k++) rgba[((size_t)j * tw + i) * 4 + k] = (uint8_t)(sum[k] / n);
        }
    }
    if (!p.texture) p.texture = g_nxGpu.createTexture(tw, th, rgba.data());
    else g_nxGpu.updateTexture(p.texture, tw, th, rgba.data());
    p.w = tw;
    p.h = th;
    dropClosedTabs();
}

/// The tab whose card is under the point, or 0
static int overviewTabAt(float x, float y) {
    if (!TabOverview::g_open || y < chromeBottom()) return 0;
    for (const TabOverview::Card& c : TabOverview::g_cards) {
        if (x >= c.x && x < c.x + c.w && y >= c.y && y < c.y + c.h) return c.id;
    }
    return 0;
}

/// A tab's row in the sidebar or its card in the overview
static int tabOutsideStripAt(float x, float y) {
    if (panelOpen() && x < panelX() + kPanelWidth && x >= panelX()) return 0;
    const int id = sideTabAt(x, y);
    return id ? id : overviewTabAt(x, y);
}

/// Closes a tab from there; the overview stays for the next one
static void closeTabFromList(int id) {
    const bool open = TabOverview::g_open;
    onCloseTab(id);
    if (!open) return;
    TabOverview::rememberFront();
    TabOverview::g_pick = std::min(TabOverview::g_pick, (int)g_tabs.size());
}

static bool tabOverviewWheel(float x, float y, float delta) {
    using namespace TabOverview;
    if (!g_open || y < chromeBottom() || x < getSidebarOffset()) return false;
    g_scroll = std::clamp(g_scroll - delta * 60.0f, 0.0f, g_maxScroll);
    NXRender::requestFrame();
    return true;
}

/// Arrows move, Enter opens, Escape closes. The page gets no keys meanwhile;
/// a shortcut (`chord`) goes on to do its work.
static bool tabOverviewKey(NXRender::KeyCode key, bool chord) {
    using namespace TabOverview;
    using K = NXRender::KeyCode;
    if (!g_open || chord) return false;
    const int last = (int)g_tabs.size();   // the "New tab" card
    switch (key) {
        case K::Left: g_pick--; break;
        case K::Right: g_pick++; break;
        case K::Up: g_pick -= g_pick >= g_columns ? g_columns : 0; break;
        case K::Down: g_pick += g_columns; break;
        case K::Home: g_pick = 0; break;
        case K::End: g_pick = last; break;
        case K::Escape: close(); return true;
        case K::Delete:
            if (g_pick >= 0 && g_pick < last) closeTabFromList(g_tabs[(size_t)g_pick].id);
            break;
        case K::Enter: {
            const int pick = g_pick;
            close();
            if (pick >= 0 && pick < last) onSelectTab(g_tabs[(size_t)pick].id);
            else onNewTab();
            return true;
        }
        default: return key < K::F1 || key > K::F12;   // typing goes nowhere; function keys work
    }
    g_pick = std::clamp(g_pick, 0, (int)g_tabs.size());
    // Keep it in view
    if (!g_cards.empty() && g_columns > 0) {
        const float pitch = g_cards.front().h + 22;
        const float at = (float)(g_pick / g_columns) * pitch, view = (float)g_height - chromeBottom() - 48;
        if (at < g_scroll) g_scroll = at;
        if (at + pitch > g_scroll + view) g_scroll = at + pitch - view;
    }
    NXRender::requestFrame();
    return true;
}

static void renderTabOverview() {
    using namespace TabOverview;
    if (!g_open) return;
    // Another page or tab came to the front (a shortcut, the address bar)
    if (g_forTab != g_activeTabId || g_forUrl != g_currentUrl || g_pageFullscreen) return close();
    g_cards.clear();
    g_linkHitBoxes.clear();   // nothing of the page is under the pointer now
    g_cursorIsPointer = false;
    const float x = getSidebarOffset(), y = chromeBottom(), w = (float)g_width - x, h = (float)g_height - y;
    if (w < 120 || h < 120) return;
    const float in = Glass::glide("overview|in", 1, 240, 0);
    g_nxGpu.pushClip(NXRender::Rect(x, y, w, h));
    Glass::backdrop("overview", x, y, w, h);
    gfx::rect(x, y, w, h, 0xFFFFFF, (uint8_t)(70 * in));
    chromeButton(x, y, w, h, []() { TabOverview::close(); });   // beside the cards

    const float pad = 28, gap = 22;
    g_columns = std::clamp((int)((w - 2 * pad + gap) / (250 + gap)), 1, 6);
    const int count = (int)g_tabs.size() + 1;
    const float cw = std::min(340.0f, std::floor((w - 2 * pad - (g_columns - 1) * gap) / g_columns));
    const float picH = std::round(cw * kShape), ch = picH + 36;
    const int used = std::min(count, g_columns), rows = (count + g_columns - 1) / g_columns;
    const float left = x + std::round((w - (used * cw + (used - 1) * gap)) / 2);
    const float contentH = rows * (ch + gap) - gap + 2 * pad;
    g_maxScroll = std::max(0.0f, contentH - h);
    g_scroll = std::clamp(g_scroll, 0.0f, g_maxScroll);
    const float scroll = Glass::glide("overview|scroll", g_scroll, 160);

    const size_t hitsBefore = g_chromeHitsNext.size();
    for (int i = 0; i < count; i++) {
        const bool isNew = i == count - 1;
        const float cx = left + (float)(i % g_columns) * (cw + gap);
        const float cy = std::round(y + pad + (float)(i / g_columns) * (ch + gap) - scroll + (1 - in) * 16);
        if (!isNew) g_cards.push_back({g_tabs[(size_t)i].id, cx, cy, cw, ch});
        if (cy + ch < y || cy > y + h) continue;
        const int id = isNew ? 0 : g_tabs[(size_t)i].id;
        const bool over = chromeButton(cx, cy, cw, ch, [id]() {
            TabOverview::close();
            if (id) onSelectTab(id);
            else onNewTab();
        }) && !g_contextMenu.visible;
        const float lift = Glass::glide("overview|" + std::to_string(id), over ? 1 : 0, 150);
        const float py = cy - std::round(3 * lift);
        Glass::shadow(cx, py, cw, picH, 14, 22 + 10 * std::round(lift), 6, 46);
        gfx::rrect(cx, py, cw, picH, 14, 0xFFFFFF);
        if (isNew) {
            svg("ui-plus.svg", cx + cw / 2 - 16, py + picH / 2 - 16, 32, Glass::kAccent);
            text("New tab", cx + (cw - textWidth("New tab", 13.0f)) / 2, cy + picH + 24, Glass::kInk, 13.0f);
        } else {
            const Tab& tab = g_tabs[(size_t)i];
            const bool active = id == g_activeTabId;
            auto it = g_pictures.find(id);
            if (it != g_pictures.end() && it->second.texture && it->second.url == tab.url) {
                const int corners = gfx::saveCorners(cx, py, cw, picH, 14);
                const float shown = std::min(picH, cw * it->second.h / std::max(1, it->second.w));
                g_nxGpu.drawTexture(it->second.texture, NXRender::Rect(cx, py, cw, shown));
                gfx::restoreCorners(corners);
            } else if (isStartTab(tab) || tab.url.rfind("zepra:", 0) == 0) {
                svg("zepra.svg", cx + cw / 2 - 22, py + picH / 2 - 22, 44, Glass::kAccent);
            } else {
                drawSiteIcon(tab.url, cx + cw / 2 - 20, py + picH / 2 - 20, 40);   // not looked at yet
            }
            Glass::outline(cx, py, cw, picH, 14, active ? Glass::kAccent : 0xFFFFFF, active ? 255 : 220, active ? 2.5f : 1);
            // Icon and title, in the middle under the picture
            const std::string full = isStartTab(tab) ? std::string("New Tab") : displayTitle(tab.title, tab.url);
            const std::string title = fitText(full, cw - 40, 13.0f);
            const float tw = textWidth(title, 13.0f) + 22, tx = cx + (cw - tw) / 2;
            drawTabIcon(tab, tx, cy + picH + 12);
            text(title, tx + 22, cy + picH + 24.5f, active ? Glass::kInk : Glass::kInkSoft, 13.0f);
            if (over) {
                const float bx = cx + cw - 34, bby = py + 8;
                const bool overClose = chromeButton(bx, bby, 26, 26, [id]() { closeTabFromList(id); });
                gfx::circle(bx + 13, bby + 13, 13, 0xFFFFFF, 235);
                if (overClose) gfx::circle(bx + 13, bby + 13, 13, Glass::kInk, 34);
                svg("ui-close.svg", bx + 5, bby + 5, 16, Glass::kInk);
            }
        }
        if (i == g_pick) Glass::outline(cx - 5, py - 5, cw + 10, picH + 10, 19, Glass::kAccent, 130, 2);
    }
    g_nxGpu.popClip();
    // Cards scrolled under the bar take no clicks there
    for (size_t i = hitsBefore; i < g_chromeHitsNext.size(); i++) {
        ChromeHit& c = g_chromeHitsNext[i];
        const float top = std::max(c.y, y);
        c.h = std::max(0.0f, c.y + c.h - top);
        c.y = top;
    }
}
