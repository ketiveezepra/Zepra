#pragma once

// The address bar while it is edited: caret, selection, undo and the inline
// completion (source/integration/address_field.hpp), and the drop-down of
// history, bookmarks and a search under the address field.
// Included once into zepra_browser.cpp, before top_navigation.hpp.
//
// g_addressInput stays the text other code reads and sets; the field takes
// over whatever was set there (syncAddressField) before it edits or paints.

static ZepraBrowser::AddressField g_addressField;
static std::vector<ZepraBrowser::AddressSuggest::Row> g_addressRows;
static int g_addressRow = -1;                 // the row Up/Down picked (-1: none)
static NXRender::Rect g_addressPill;          // the address field, from the last paint
static float g_addressTextX = 0;              // where the field's text starts on screen
static float g_addressScroll = 0;             // how far long text is scrolled left
static constexpr float kAddressTextSize = 13.0f;
static NXRender::Modifiers g_mouseModifiers;     // held during the last mouse event

static void clearAddressSuggestions() {
    g_addressRows.clear();
    g_addressRow = -1;
}

/// The address of the page, as the field starts from it
static std::string addressForEditing() {
    std::string address = g_displayUrl.empty() ? g_currentUrl : g_displayUrl;
    if (address == ZepraBrowser::UI::kStartPageUrl || address == "zepra://start") address.clear();
    return address;
}

/// Ctrl+L, F6, a click on the pill: edit the address, all of it selected
static void focusAddressBar() {
    g_addressFocused = true;
    g_searchFocused = false;
    g_findFocused = false;
    g_panelField = PanelField::NoField;
    g_addressInput = addressForEditing();
    g_addressField.focus(g_addressInput);
    g_addressScroll = 0;
    clearAddressSuggestions();
}

/// Leaves the field; it shows the page's address again
static void blurAddressBar() {
    g_addressFocused = false;
    g_addressField.blur();
    g_addressInput = g_displayUrl;
    clearAddressSuggestions();
}

/// Takes over what other code set: g_addressFocused, g_addressInput
static void syncAddressField() {
    if (g_addressFocused && !g_addressField.focused()) {
        g_addressField.focus(g_addressInput);   // focused elsewhere (a new tab)
        clearAddressSuggestions();
    } else if (!g_addressFocused && g_addressField.focused()) {
        g_addressField.blur();
        clearAddressSuggestions();
    }
    if (g_addressField.text() != g_addressInput) g_addressField.adopt(g_addressInput);
}

static std::vector<ZepraBrowser::AddressSuggest::Page> addressHistoryPages(const std::string& typed) {
    std::vector<ZepraBrowser::AddressSuggest::Page> pages;
    for (const UD::HistoryEntry& e : g_history.search(typed, 300)) pages.push_back({e.url, e.title, e.visitCount});
    return pages;
}

static std::vector<ZepraBrowser::AddressSuggest::Page> addressBookmarkPages() {
    std::vector<ZepraBrowser::AddressSuggest::Page> pages;
    for (const UD::Bookmark& b : g_bookmarks.all()) pages.push_back({b.url, b.title, 0});
    return pages;
}

/// After an edit: the drop-down for the new text, and (after typing at the
/// end) the inline completion of the best host
static void refreshAddressSuggestions(bool completeInline) {
    namespace AS = ZepraBrowser::AddressSuggest;
    g_addressRow = -1;
    const std::string typed = g_addressField.typed();
    if (typed.find_first_not_of(" \t") == std::string::npos) {
        clearAddressSuggestions();
        return;
    }
    auto history = addressHistoryPages(typed);
    auto bookmarks = addressBookmarkPages();
    if (completeInline && g_addressField.lastEditInserted()) {
        std::string full = AS::inlineCompletion(typed, history, bookmarks);
        if (!full.empty()) g_addressField.complete(full);
    }
    g_addressRows = AS::build(typed, history, bookmarks);
    g_addressInput = g_addressField.text();
}

/// Goes where a drop-down row points
static void openAddressRow(const ZepraBrowser::AddressSuggest::Row& row) {
    using Kind = ZepraBrowser::AddressSuggest::Row::Kind;
    std::string target = row.kind == Kind::Search ? getSearchUrl(row.url) : row.url;
    blurAddressBar();
    onNavigate(target);
}

/// Enter: the picked row, else what the field shows
static void commitAddressBar() {
    if (g_addressRow >= 0 && g_addressRow < (int)g_addressRows.size()) {
        ZepraBrowser::AddressSuggest::Row row = g_addressRows[g_addressRow];
        openAddressRow(row);
        return;
    }
    std::string input = g_addressField.text();
    blurAddressBar();
    if (input.find_first_not_of(" \t") == std::string::npos) return;
    onNavigate(input);
}

static std::string clipboardText() {
    return ZepraBrowser::Clipboard::instance().paste();
}

/// Pasted text replaces the selection (the keys, the context menu)
static void pasteIntoAddressBar(const std::string& text) {
    syncAddressField();
    g_addressField.paste(text);
    g_addressInput = g_addressField.text();
    refreshAddressSuggestions(false);
}

// The address menu's "Paste and Go"
static void pasteAndGoAddressBar() {
    std::string text = clipboardText();
    if (text.find_first_not_of(" \t\r\n") == std::string::npos) return;
    if (!g_addressFocused) focusAddressBar();
    g_addressField.selectAll();
    pasteIntoAddressBar(text);
    clearAddressSuggestions();
    commitAddressBar();
}

/// A key while the address bar has focus; false for the keys it leaves to
/// the shortcuts (Ctrl+T, Alt+Left...)
static bool addressBarKey(NXRender::KeyCode key, const std::string& typed, bool primary, bool shift, bool alt,
                          bool ctrl, bool mac) {
    using Action = ZepraBrowser::AddressField::Action;
    syncAddressField();
    // Up and Down walk the drop-down
    if ((key == NXRender::KeyCode::Up || key == NXRender::KeyCode::Down) && !primary && !alt) {
        if (g_addressRows.empty()) return true;
        int n = (int)g_addressRows.size();
        if (key == NXRender::KeyCode::Down) g_addressRow = g_addressRow + 1 >= n ? -1 : g_addressRow + 1;
        else g_addressRow = g_addressRow < 0 ? n - 1 : g_addressRow - 1;
        return true;
    }
    if (key == NXRender::KeyCode::Escape && g_addressRow >= 0) {   // first leave the drop-down's row
        g_addressRow = -1;
        return true;
    }
    Action action = g_addressField.onKey(key, typed, primary, shift, alt, mac, ctrl);
    switch (action) {
    case Action::Ignored:
        return false;
    case Action::Commit:
        commitAddressBar();
        return true;
    case Action::Blur:
        blurAddressBar();
        return true;
    case Action::Reverted:
        clearAddressSuggestions();
        break;
    case Action::Edited:
        g_addressInput = g_addressField.text();
        refreshAddressSuggestions(true);
        break;
    case Action::Copy:
        if (g_addressField.hasSelection()) ZepraBrowser::Clipboard::instance().copy(g_addressField.selectedText());
        break;
    case Action::Cut:
        ZepraBrowser::Clipboard::instance().copy(g_addressField.lastCut());
        g_addressInput = g_addressField.text();
        refreshAddressSuggestions(false);
        break;
    case Action::Paste:
        pasteIntoAddressBar(clipboardText());
        break;
    case Action::Moved:
        break;
    }
    g_addressInput = g_addressField.text();
    return true;
}

/// The byte offset in the field's text under an x position on screen
static size_t addressOffsetAt(float mx) {
    const std::string& s = g_addressField.text();
    float x = mx - g_addressTextX + g_addressScroll;
    if (x <= 0) return 0;
    size_t prev = 0;
    float prevW = 0;
    for (size_t i = 1; i <= s.size(); ++i) {
        if (i < s.size() && ((unsigned char)s[i] & 0xC0) == 0x80) continue;
        float w = textWidth(s.substr(0, i), kAddressTextSize);
        if (w >= x) return (x - prevW < w - x) ? prev : i;
        prev = i;
        prevW = w;
    }
    return s.size();
}

/// A press on the active pill while the field has focus: the caret goes
/// there (Shift extends the selection, a second click selects the word)
static void clickAddressText(float mx, bool shift) {
    static double lastMs = 0;
    static float lastX = -100;
    syncAddressField();
    double now = steadyMs();
    size_t at = addressOffsetAt(mx);
    if (!shift && now - lastMs < 400 && std::abs(mx - lastX) < 4) g_addressField.selectWordAt(at);
    else g_addressField.moveCaretTo(at, shift);
    lastMs = now;
    lastX = mx;
    g_addressInput = g_addressField.text();
}

/// Draws the edited address with its selection and caret, scrolled so the
/// caret stays inside [x, x + maxW]
static void paintAddressText(float x, float y, float maxW, uint32_t color) {
    syncAddressField();
    const std::string& s = g_addressField.text();
    g_addressTextX = x;
    if (maxW <= 4) return;
    float caretX = textWidth(s.substr(0, g_addressField.caret()), kAddressTextSize);
    float full = textWidth(s, kAddressTextSize);
    if (caretX - g_addressScroll > maxW - 2) g_addressScroll = caretX - maxW + 2;
    if (caretX < g_addressScroll) g_addressScroll = caretX;
    g_addressScroll = std::clamp(g_addressScroll, 0.0f, std::max(0.0f, full - maxW + 2));

    g_nxGpu.pushClip(NXRender::Rect(x - 3, y - 15, maxW + 6, 24));
    const float ox = x - g_addressScroll;
    if (g_addressField.hasSelection()) {
        float a = textWidth(s.substr(0, g_addressField.selectionStart()), kAddressTextSize);
        float b = textWidth(s.substr(0, g_addressField.selectionEnd()), kAddressTextSize);
        uint32_t sel = g_addressField.hasCompletion() ? 0xE4D8FB : 0xD3BFFA;
        gfx::rrect(ox + a - 1, y - 14, b - a + 2, 20, 4, sel);
    }
    text(s, ox, y, color, kAddressTextSize);
    if (!g_addressField.hasSelection() && (g_cursorBlink / 30) % 2 == 0) gfx::rect(ox + caretX, y - 13, 1.5f, 17, Glass::kAccent);
    g_nxGpu.popClip();
}

/// The drop-down under the pill while there is something to suggest (called
/// every frame)
static void renderAddressSuggestions() {
    using Kind = ZepraBrowser::AddressSuggest::Row::Kind;
    syncAddressField();   // every frame: focus moved elsewhere (a click on the page, Ctrl+F)
    if (!g_addressFocused || g_addressRows.empty() || g_addressPill.width <= 0) return;
    const float rowH = 34, pad = 6;
    // (the field of the compact layout is narrower than its suggestions)
    const float w = std::min(std::max(g_addressPill.width, 420.0f), (float)g_width - 24);
    const float x = std::clamp(g_addressPill.x, 12.0f, std::max(12.0f, (float)g_width - 12 - w)), y = g_addressPill.y + g_addressPill.height + 6;
    const float h = rowH * g_addressRows.size() + pad * 2;
    Glass::panel("suggestions", x, y, w, h, 16, 0xFDFBFF, 224);
    // A press anywhere in the drop-down stays in it
    chromeButton(x, y, w, h, []() {});
    const std::string engine = UD::searchEngineById(g_settings.searchEngine).name;
    for (size_t i = 0; i < g_addressRows.size(); ++i) {
        const auto row = g_addressRows[i];
        const float ry = y + pad + rowH * i;
        bool over = chromeButton(x + 4, ry, w - 8, rowH, [row]() { openAddressRow(row); });
        if ((int)i == g_addressRow || over) gfx::rrect(x + 6, ry + 1, w - 12, rowH - 2, 10, PanelColor::accentSoft);
        const char* icon = row.kind == Kind::Search ? "ui-search.svg" : row.kind == Kind::Bookmark ? "ui-star.svg" : "ui-history.svg";
        // A page's own icon when the site has one
        if (row.kind == Kind::Search || !drawFavicon(row.url, x + 14, ry + 9, 16)) svg(icon, x + 14, ry + 9, 16, PanelColor::sub);
        const float tx = x + 40, avail = w - 52;
        if (row.kind == Kind::Search) {
            std::string label = "Search " + engine + " for \"" + row.title + "\"";
            text(fitText(label, avail, 13.0f), tx, ry + 22, PanelColor::text, 13.0f);
            continue;
        }
        std::string shownUrl = ZepraBrowser::AddressSuggest::stripForDisplay(row.url);
        std::string title = row.title.empty() ? shownUrl : row.title;
        std::string t = fitText(title, avail * 0.6f, 13.0f);
        text(t, tx, ry + 22, PanelColor::text, 13.0f);
        float tw = textWidth(t, 13.0f);
        if (!row.title.empty() && tw + 24 < avail)
            text(fitText(shownUrl, avail - tw - 16, 12.0f), tx + tw + 12, ry + 22, PanelColor::faint, 12.0f);
    }
}
