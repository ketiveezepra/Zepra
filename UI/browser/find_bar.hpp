#pragma once

// Find in page: the bar at the top right of the page, and the highlights.
// Included once into zepra_browser.cpp, after page_text_selection.hpp.
//
// Ctrl+F opens it, Enter / F3 / Ctrl+G go to the next match (with Shift the
// previous one), Escape closes it and leaves the match selected.

static bool g_findOpen = false;
static bool g_findFocused = false;       // keys go to the bar's field
static bool g_findReplaces = false;      // the kept query is selected: typing replaces it
static std::string g_findQuery;
static std::vector<ZepraBrowser::Find::Match> g_findMatches;
static int g_findCurrent = -1;
static int g_findStep = 0;               // 1 or -1: go there once the matches are up to date
static bool g_findRestart = false;       // the query changed: start from what is on screen

static void openFindBar() {
    std::string selected = pageSelectionText();
    if (!selected.empty() && selected.size() < 100 && selected.find('\n') == std::string::npos) g_findQuery = selected;
    g_findOpen = g_findFocused = true;
    g_findReplaces = !g_findQuery.empty();
    g_findRestart = true;
    g_addressFocused = g_searchFocused = false;
}

static void closeFindBar() {
    if (g_findCurrent >= 0 && g_findCurrent < (int)g_findMatches.size()) {
        g_selAnchor = g_findMatches[g_findCurrent].from;
        g_selFocus = g_findMatches[g_findCurrent].to;
    }
    g_findOpen = g_findFocused = false;
    g_findMatches.clear();
    g_findCurrent = -1;
}

// Another page (navigation, tab switch): the bar closes, nothing selected
static void resetFindBar() {
    g_findOpen = g_findFocused = false;
    g_findMatches.clear();
    g_findCurrent = -1;
    g_findStep = 0;
}

static void findStep(int direction) {
    if (!g_findOpen) openFindBar();
    else g_findStep = direction;
}

static void typeInFindBar(const std::string& typed) {
    if (g_findReplaces) g_findQuery.clear();
    g_findReplaces = false;
    g_findQuery += typed;
    g_findRestart = true;
}

// Keys while the field has focus; false for those the browser handles
static bool findBarKey(NXRender::KeyCode key, const std::string& typed, bool ctrl, bool shift, bool alt) {
    if (!g_findOpen || !g_findFocused) return false;
    if (key == NXRender::KeyCode::Escape) closeFindBar();
    else if (key == NXRender::KeyCode::Enter) findStep(shift ? -1 : 1);
    else if (ctrl && key == NXRender::KeyCode::V) {
        std::string pasted = ZepraBrowser::Clipboard::instance().paste();
        for (char& c : pasted) if (c == '\n' || c == '\r' || c == '\t') c = ' ';
        if (!pasted.empty()) typeInFindBar(pasted);
    } else if (ctrl || alt) return false;
    else if (key == NXRender::KeyCode::Backspace) {
        if (g_findReplaces) g_findQuery.clear();
        else if (!g_findQuery.empty()) Zepra::WebCore::eraseLastCharacter(g_findQuery);
        g_findReplaces = false;
        g_findRestart = true;
    } else if (key == NXRender::KeyCode::Space) typeInFindBar(" ");
    else if (!typed.empty()) typeInFindBar(typed);
    else return false;
    return true;
}

// Brings the current match into view: the scroll containers it is in, inner
// first, then the page
static void scrollToFindMatch(const SEL::Run& run) {
    Tab* tab = activeTab();
    if (!tab || !g_layoutRoot) return;
    float y = run.y;
    const DOMElement* element = run.box->domElement ? run.box->domElement : run.block->domElement;
    for (const Zepra::WebCore::DOMNode* n = element; n; n = n->parentNode()) {
        if (n->nodeType() != Zepra::WebCore::NodeType::Element) continue;
        auto* e = const_cast<DOMElement*>(static_cast<const DOMElement*>(n));
        const LayoutBox* box = findBoxForElement(g_layoutRoot.get(), e);
        if (!box || !ZepraBrowser::isScrollContainer(*box)) continue;
        if (y >= box->screenY && y + run.h <= box->screenY + box->height) continue;
        ZepraBrowser::ScrollOffset before = ZepraBrowser::scrollOffsetOf(*box);
        ZepraBrowser::scrollContainerTo(*box, before.x, before.y + y - (box->screenY + box->height / 3));
        y -= ZepraBrowser::scrollOffsetOf(*box).y - before.y;
    }
    float top = g_pageView.y, height = pageViewportHeight();
    if (y >= top + 60 && y + run.h <= top + height - 20) return;
    float reach = std::max(0.0f, pageHeight() - height);
    tab->scrollY = std::clamp(tab->scrollY + y - (top + height / 3), 0.0f, reach);
}

// After the page paints: looks for the query again when the page or the
// query changed, and highlights the matches on screen
static void paintFindMatches(float top, float bottom) {
    if (!g_findOpen || !g_layoutRoot) return;
    static std::string query;
    static uint64_t domVersion = 0;
    static size_t runCount = 0;
    static const LayoutBox* root = nullptr;
    const auto& runs = selRuns();
    bool restart = std::exchange(g_findRestart, false);
    if (restart || query != g_findQuery || domVersion != g_layoutDomVersion || runCount != runs.size() ||
        root != g_layoutRoot.get() || g_findWidth != pageFrame().layoutWidth) {
        query = g_findQuery;
        domVersion = g_layoutDomVersion;
        runCount = runs.size();
        root = g_layoutRoot.get();
        g_findWidth = pageFrame().layoutWidth;
        g_findMatches = ZepraBrowser::Find::findAll(runs, query);
        g_findCurrent = std::min(g_findCurrent, (int)g_findMatches.size() - 1);
        if (restart || (g_findCurrent < 0 && !g_findMatches.empty())) {
            g_findCurrent = g_findMatches.empty() ? -1 : 0;
            for (size_t i = 0; i < g_findMatches.size(); i++) {
                if (runs[g_findMatches[i].from.run].y < top) continue;
                g_findCurrent = (int)i;
                break;
            }
            if (restart && g_findCurrent >= 0) scrollToFindMatch(runs[g_findMatches[g_findCurrent].from.run]);
        }
        if (restart) std::cout << "[Find] \"" << query << "\": " << g_findMatches.size() << " matches" << std::endl;
    }
    int step = std::exchange(g_findStep, 0);
    if (step && !g_findMatches.empty()) {
        int count = (int)g_findMatches.size();
        g_findCurrent = (g_findCurrent + step + count) % count;
        scrollToFindMatch(runs[g_findMatches[g_findCurrent].from.run]);
        std::cout << "[Find] match " << g_findCurrent + 1 << " of " << count << std::endl;
    }
    for (size_t i = 0; i < g_findMatches.size(); i++) {
        const auto& match = g_findMatches[i];
        const SEL::Run &first = runs[match.from.run], &last = runs[match.to.run];
        if (std::max(first.y, last.y) + last.h < top || std::min(first.y, last.y) > bottom) continue;
        bool current = (int)i == g_findCurrent;
        for (const auto& r : SEL::highlightRects(runs, match.from, match.to, selWidth())) {
            float y1 = std::max(r.y, top), y2 = std::min(r.y + r.h, bottom);
            if (y2 > y1) pageRect(r.x, y1, r.w, y2 - y1, current ? 0xF97316 : 0xFACC15, current ? 140 : 100);
        }
    }
}

static void renderFindBar() {
    if (!g_findOpen) return;
    const float w = std::min(380.0f, (float)g_width - 40), h = 44;
    const float x = (float)g_width - w - 24, y = chromeBottom() + 8;
    Glass::panel("find", x, y, w, h, 14);
    chromeButton(x, y, w, h, []() { g_findFocused = true; });
    g_uiHoverHand = false;

    // The count sits right of the field, before the three buttons
    std::string count;
    if (frontPageIsElsewhere()) {
        count = "Not available for this page yet";
    } else if (!g_findQuery.empty()) {
        count = g_findMatches.empty() ? "No matches"
                                      : std::to_string(g_findCurrent + 1) + " of " + std::to_string(g_findMatches.size());
    }
    const float buttons = x + w - 3 * 30 - 8, countW = textWidth(count, 12.0f);
    text(count, buttons - countW - 8, y + 27, g_findMatches.empty() ? PanelColor::danger : PanelColor::sub, 12.0f);

    const float fieldX = x + 14, fieldW = buttons - countW - 20 - fieldX;
    std::string shown = g_findQuery;
    while (!shown.empty() && textWidth(shown, 14.0f) > fieldW) {   // the end being typed stays visible
        size_t n = 1;
        while (n < shown.size() && ((unsigned char)shown[n] & 0xC0) == 0x80) n++;
        shown.erase(0, n);
    }
    float shownW = textWidth(shown, 14.0f);
    if (shown.empty()) text("Find in page", fieldX, y + 27, PanelColor::faint, 14.0f);
    else {
        if (g_findReplaces && g_findFocused) gfx::rrect(fieldX - 2, y + 11, shownW + 4, 22, 3, PanelColor::accentSoft);
        text(shown, fieldX, y + 27, PanelColor::text, 14.0f);
    }
    static int blink = 0;
    if (g_findFocused && !g_findReplaces && (blink++ / 30) % 2 == 0) gfx::rect(fieldX + shownW + 1, y + 13, 1.5f, 18, PanelColor::accent);

    auto button = [&](int slot, std::function<void()> action, const std::vector<NXRender::Point>& shape) {
        float bx = buttons + slot * 30;
        if (chromeButton(bx, y + 8, 28, 28, std::move(action))) gfx::rrect(bx, y + 8, 28, 28, 6, PanelColor::hover);
        std::vector<NXRender::Point> at;
        for (const auto& p : shape) at.push_back(NXRender::Point(bx + 14 + p.x, y + 22 + p.y));
        g_nxGpu.fillPath(at, NXRender::Color(PanelColor::text).withAlpha(255));
    };
    using P = NXRender::Point;
    button(0, []() { findStep(-1); }, {P(-5, 3), P(0, -3), P(5, 3)});
    button(1, []() { findStep(1); }, {P(-5, -3), P(5, -3), P(0, 3)});
    float cx = buttons + 2 * 30;
    if (chromeButton(cx, y + 8, 28, 28, []() { closeFindBar(); })) gfx::rrect(cx, y + 8, 28, 28, 6, PanelColor::hover);
    svg("ui-close.svg", cx + 6, y + 14, 16, PanelColor::text);
}
