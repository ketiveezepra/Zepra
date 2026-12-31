#pragma once

// The browser's shortcut table (source/integration/shortcuts.hpp) and what
// its entries do, the clipboard keys by focus owner, and keyboard scrolling.
// Included once into zepra_browser.cpp, right before handleKeyPress.

namespace SC = ZepraBrowser::Shortcuts;

// browser_menus.hpp: the context menu for what has focus (Menu key, Shift+F10)
static bool openContextMenuAtFocus();

// -- Clipboard by focus owner -------------------------------------------------

/// The start page's search box, or a field of a page without scripts: the
/// browser keeps its text itself
static std::string* browserTypedBuffer() {
    if (g_searchFocused) return g_focusedBox ? &g_focusedBox->text : &g_searchQuery;
    if (g_focusedBox && !g_scriptContext && g_focusedBox->isInput) return &g_focusedBox->text;
    return nullptr;
}

/// Ctrl+C / Ctrl+X outside the address bar: a page field's selection, the
/// browser-typed field, or the page's selected text
static bool copyFromFocus(bool cut) {
    if (!g_devTools.textInputFocused() &&
        remoteEdit(cut ? Zepra::PageProcess::EditKind::Cut : Zepra::PageProcess::EditKind::Copy)) return true;
    std::string copied;
    PageScope page(focusedPageId());
    if (!page) return true;
    if (std::string* buffer = browserTypedBuffer()) {
        copied = *buffer;
        if (cut) {
            buffer->clear();
            syncBrowserTypedField(buffer);
        }
    } else if (DOMElement* field = g_devTools.textInputFocused() ? nullptr : pageFocusedElement();
               field && Zepra::WebCore::isTextControl(field)) {
        Zepra::WebCore::TextSelection sel = Zepra::WebCore::formControlSelection(field);
        std::string value = Zepra::WebCore::formControlValue(field);
        if (sel.end > sel.start && sel.end <= value.size()) copied = value.substr(sel.start, sel.end - sel.start);
        if (cut && !copied.empty() && g_scriptContext) {
            g_scriptContext->insertText("", "deleteByCut");
            syncPageFocus();
        }
    } else if (!cut) {
        copied = pageSelectionText();
    }
    if (!copied.empty()) ZepraBrowser::Clipboard::instance().copy(copied);
    return true;
}

/// Pastes into whatever has focus (the context menu's Paste uses it too)
static void pasteIntoFocused(const std::string& pasted) {
    if (pasted.empty()) return;
    if (g_addressFocused) {
        pasteIntoAddressBar(pasted);
        return;
    }
    if (g_devTools.textInputFocused()) {
        g_devTools.insertText(pasted);
        return;
    }
    if (remoteEdit(Zepra::PageProcess::EditKind::Paste, pasted)) return;
    PageScope page(focusedPageId());
    if (!page) return;
    std::string oneLine = pasted;
    while (!oneLine.empty() && (oneLine.back() == '\n' || oneLine.back() == '\r')) oneLine.pop_back();
    if (std::string* buffer = browserTypedBuffer()) {
        *buffer += oneLine;
        syncBrowserTypedField(buffer);
    } else if (g_scriptContext) {
        g_scriptContext->insertText(pasted, "insertFromPaste");
        syncPageFocus();
    }
}

/// Select All for whatever has focus: the address bar, a page field, else the page
static void selectAllInFocus() {
    if (g_addressFocused) {
        syncAddressField();
        g_addressField.selectAll();
        return;
    }
    if (!g_devTools.textInputFocused() && remoteEdit(Zepra::PageProcess::EditKind::SelectAll)) return;
    PageScope page(focusedPageId());
    if (!page) return;
    DOMElement* field = g_devTools.textInputFocused() ? nullptr : pageFocusedElement();
    if (field && Zepra::WebCore::isTextControl(field)) {
        Zepra::WebCore::setFormControlSelection(field, 0, Zepra::WebCore::formControlValue(field).size());
        return;
    }
    if (g_layoutRoot) selectAllPageText();
}

// -- Keyboard scrolling ---------------------------------------------------------

/// Scrolls the scroll container under the pointer that can still move that
/// way, else the page with focus; from a frame at its end, the page around it
static void scrollPageByKey(float dy) {
    for (int id = g_activeTabId; id; id = pageAround(id)) {
        PageScope page(id);
        if (!page || !g_layoutRoot) continue;
        if (g_layoutPainted && g_mouseY > chromeBottom()) {
            const PagePoint at = pointInPage(id, g_pageView.toPageX(g_mouseX), g_pageView.toPageY(g_mouseY));
            if (const LayoutBox* box = ZepraBrowser::userScrollContainerAt(*g_layoutRoot, at.x, at.y, 0, dy)) {
                ZepraBrowser::ScrollOffset from = ZepraBrowser::scrollOffsetOf(*box);
                ZepraBrowser::scrollContainerTo(*box, from.x, from.y + dy);
                return;
            }
        }
        const float reach = std::max(0.0f, pageHeight() - pageViewportHeight());
        const float to = std::clamp(pageScrollY() + dy, 0.0f, reach);
        if (!pageScrolls() || (g_frame && to == pageScrollY())) continue;
        setPageScrollY(to);
        return;
    }
}

static void scrollPageToEnd(bool bottom) {
    if (!g_layoutRoot || !pageScrolls()) return;
    setPageScrollY(bottom ? std::max(0.0f, pageHeight() - pageViewportHeight()) : 0.0f);
}

/// Arrows, Space, Page Up/Down, Home/End move the page when no text control
/// has focus (the page did not cancel the key: the caller checked)
static bool keyboardScroll(NXRender::KeyCode key, bool shift, bool primary, bool alt, bool ctrl, bool mac) {
    using K = NXRender::KeyCode;
    PageScope focusedPage(focusedPageId());
    if (!focusedPage || !g_layoutRoot || alt) return false;
    if (g_addressFocused || g_searchFocused || g_findFocused || g_panelField != PanelField::NoField ||
        g_devTools.textInputFocused())
        return false;
    if (g_focusedBox && g_focusedBox->isInput) return false;
    DOMElement* focused = pageFocusedElement();
    if (focused && Zepra::WebCore::isTextControl(focused)) return false;
    if (ctrl && mac) return false;   // Control+arrows belong to macOS
    const float page = 0.875f * pageViewportHeight();
    const bool plain = !primary && !shift;
    switch (key) {
    case K::Down: if (plain) { scrollPageByKey(40); return true; }
                  if (mac && primary && !shift) { scrollPageToEnd(true); return true; }
                  return false;
    case K::Up:   if (plain) { scrollPageByKey(-40); return true; }
                  if (mac && primary && !shift) { scrollPageToEnd(false); return true; }
                  return false;
    case K::Space:
        if (primary) return false;
        scrollPageByKey(shift ? -page : page);
        return true;
    case K::PageDown: if (!plain) return false; scrollPageByKey(page); return true;
    case K::PageUp:   if (!plain) return false; scrollPageByKey(-page); return true;
    case K::Home:     if (shift) return false; scrollPageToEnd(false); return true;
    case K::End:      if (shift) return false; scrollPageToEnd(true); return true;
    default: return false;
    }
}

// -- The table --------------------------------------------------------------------

static bool selectTabAt(int index) {
    if (g_tabs.empty()) return true;
    index = std::clamp(index, 0, (int)g_tabs.size() - 1);
    if (g_tabs[index].id != g_activeTabId) onSelectTab(g_tabs[index].id);
    return true;
}

static bool selectTabBy(int step) {
    if (g_tabs.size() < 2) return true;
    int at = 0;
    for (size_t i = 0; i < g_tabs.size(); i++) {
        if (g_tabs[i].id == g_activeTabId) { at = (int)i; break; }
    }
    int n = (int)g_tabs.size();
    onSelectTab(g_tabs[((at + step) % n + n) % n].id);
    return true;
}

static void showSidebarPanel(SidebarPanel panel, bool toggle) {
    if (toggle) togglePanel(panel);
    else openPanel(panel);
}

static void registerReleaseShortcuts(SC::Table& t) {
    using K = NXRender::KeyCode;
    using P = SC::Platforms;
    const uint8_t Pr = SC::Primary, Sh = SC::Shift, Al = SC::Alt, Ct = SC::Ctrl;
    auto add = [&t](std::string id, std::vector<SC::Chord> chords, std::string label, std::function<bool()> run,
                    bool reserved = false, bool repeat = true, P platforms = P::All) {
        SC::Shortcut s;
        s.id = std::move(id);
        s.chords = std::move(chords);
        s.label = std::move(label);
        s.run = std::move(run);
        s.reserved = reserved;
        s.allowRepeat = repeat;
        s.platforms = platforms;
        t.add(std::move(s));
    };
    auto did = [](auto f) { return [f]() { f(); return true; }; };

    // Tabs (reserved: a page cannot keep the user from leaving it)
    add("tab.new", {{K::T, Pr}}, "New tab", did([] { onNewTab(); }), true, false);
    add("tab.close", {{K::W, Pr}}, "Close tab", did([] { onCloseTab(g_activeTabId); }), true, false);
    add("tab.close", {{K::F4, Ct}}, "", did([] { onCloseTab(g_activeTabId); }), true, false, P::NotMac);
    add("tab.reopen", {{K::T, (uint8_t)(Pr | Sh)}}, "Reopen closed tab", did([] { reopenClosedTab(); }), true, false);
    for (int i = 0; i < 8; i++) {
        add("tab.select." + std::to_string(i + 1), {{(K)((int)K::Num1 + i), Pr}}, "",
            [i]() { return selectTabAt(i); }, true);
    }
    add("tab.last", {{K::Num9, Pr}}, "", [] { return selectTabAt((int)g_tabs.size() - 1); }, true);
    add("tab.next", {{K::Tab, Ct}, {K::PageDown, Ct}}, "Next tab", [] { return selectTabBy(1); }, true);
    add("tab.next", {{K::RightBracket, (uint8_t)(Pr | Sh)}, {K::Right, (uint8_t)(Pr | Al)}}, "",
        [] { return selectTabBy(1); }, true, true, P::MacOnly);
    add("tab.previous", {{K::Tab, (uint8_t)(Ct | Sh)}, {K::PageUp, Ct}}, "Previous tab", [] { return selectTabBy(-1); },
        true);
    add("tab.previous", {{K::LeftBracket, (uint8_t)(Pr | Sh)}, {K::Left, (uint8_t)(Pr | Al)}}, "",
        [] { return selectTabBy(-1); }, true, true, P::MacOnly);

    add("tab.moveLeft", {{K::PageUp, (uint8_t)(Ct | Sh)}}, "Move tab left", did([] { moveActiveTab(-1); }), true);
    add("tab.moveRight", {{K::PageDown, (uint8_t)(Ct | Sh)}}, "Move tab right", did([] { moveActiveTab(1); }), true);
    add("panel.tabs", {{K::A, (uint8_t)(Pr | Sh)}}, "Search tabs",
        did([] { showSidebarPanel(SidebarPanel::Tabs, true); }), false, false);

    add("tab.overview", {{K::Backslash, (uint8_t)(Pr | Sh)}}, "Tab overview", did([] { toggleTabOverview(); }), true, false);
    add("panel.customize", {{K::Comma, (uint8_t)(Pr | Sh)}}, "Customize Zepra",
        did([] { showSidebarPanel(SidebarPanel::Customize, true); }), false, false);

    // The address bar
    add("address.focus", {{K::L, Pr}}, "Address bar", did([] { focusAddressBar(); }), true);
    add("address.focus", {{K::F6, SC::NoMod}}, "", did([] { focusAddressBar(); }));
    add("address.focus", {{K::D, Al}}, "", did([] { focusAddressBar(); }), false, true, P::NotMac);
    add("address.search", {{K::K, Pr}, {K::E, Pr}}, "Search the web", did([] {
            focusAddressBar();
            g_addressInput.clear();
            g_addressField.focus("");
        }));

    // Page
    add("page.reload", {{K::R, Pr}, {K::F5, SC::NoMod}}, "Reload", did([] { reload(false); }));
    add("page.hardReload", {{K::R, (uint8_t)(Pr | Sh)}, {K::F5, Ct}, {K::F5, Sh}}, "Reload, skipping the cache",
        did([] { reload(true); }));
    add("page.back", {{K::Left, Al}}, "Back", did([] { goBack(); }), false, true, P::NotMac);
    add("page.forward", {{K::Right, Al}}, "Forward", did([] { goForward(); }), false, true, P::NotMac);
    add("page.back", {{K::LeftBracket, Pr}}, "Back", did([] { goBack(); }), false, true, P::MacOnly);
    add("page.forward", {{K::RightBracket, Pr}}, "Forward", did([] { goForward(); }), false, true, P::MacOnly);
    add("page.stop", {{K::Escape, SC::NoMod}}, "Stop loading", [] {
            if (g_isLoading) { stopLoading(); return true; }
            if (g_findOpen) { closeFindBar(); return true; }
            if (g_devTools.pickerActive()) { g_devTools.setPickerActive(false); return true; }
            if (g_devTools.visible()) { g_devTools.hide(); return true; }
            if (frameLoadsUnderWay(g_activeTabId)) { stopLoading(); return true; }
            return false;
        });
    add("zoom.in", {{K::Equals, Pr}, {K::Plus, Pr}, {K::Equals, (uint8_t)(Pr | Sh)}, {K::Plus, (uint8_t)(Pr | Sh)}},
        "Zoom in", did([] { zoomPage(1); }));
    add("zoom.out", {{K::Minus, Pr}, {K::Minus, (uint8_t)(Pr | Sh)}}, "Zoom out", did([] { zoomPage(-1); }));
    add("zoom.reset", {{K::Num0, Pr}}, "Actual size", did([] { zoomPage(0); }));
    add("find.open", {{K::F, Pr}}, "Find in page", did([] { openFindBar(); }));
    add("find.next", {{K::G, Pr}, {K::F3, SC::NoMod}}, "Find next", did([] { findStep(1); }));
    add("find.previous", {{K::G, (uint8_t)(Pr | Sh)}, {K::F3, Sh}}, "Find previous", did([] { findStep(-1); }));
    add("edit.copy", {{K::C, Pr}, {K::Insert, Ct}}, "", [] { return copyFromFocus(false); });
    add("edit.cut", {{K::X, Pr}}, "", [] { return copyFromFocus(true); });
    add("edit.paste", {{K::V, Pr}, {K::Insert, Sh}}, "",
        did([] { pasteIntoFocused(ZepraBrowser::Clipboard::instance().paste()); }));
    add("edit.selectAll", {{K::A, Pr}}, "Select all", did([] { selectAllInFocus(); }));
    add("menu.context", {{K::ContextMenu, SC::NoMod}, {K::F10, Sh}}, "Context menu", [] { return openContextMenuAtFocus(); },
        false, false);

    // Browser
    add("bookmark.toggle", {{K::D, Pr}}, "Bookmark this page", did([] { toggleBookmarkForCurrentPage(); }), false,
        false);
    add("panel.bookmarks", {{K::O, (uint8_t)(Pr | Sh)}}, "Bookmarks",
        did([] { showSidebarPanel(SidebarPanel::Bookmarks, true); }), false, false, P::NotMac);
    add("panel.bookmarks", {{K::B, (uint8_t)(Pr | Al)}}, "Bookmarks",
        did([] { showSidebarPanel(SidebarPanel::Bookmarks, true); }), false, false, P::MacOnly);
    add("bookmarks.bar", {{K::B, (uint8_t)(Pr | Sh)}}, "Show / hide bookmarks bar", did([] {
            g_settings.showBookmarksBar = !g_settings.showBookmarksBar;
            saveSettings();
        }), false, false);
    add("sidebar.toggle", {{K::B, Pr}, {K::F2, SC::NoMod}}, "Show / hide sidebar", did([] { toggleSidebar(); }), false, false);
    add("panel.history", {{K::H, Pr}}, "History", did([] { showSidebarPanel(SidebarPanel::History, true); }), false,
        false, P::NotMac);
    add("panel.history", {{K::Y, Pr}}, "History", did([] { showSidebarPanel(SidebarPanel::History, true); }), false,
        false, P::MacOnly);
    add("panel.downloads", {{K::J, Pr}}, "Downloads", did([] { showSidebarPanel(SidebarPanel::Downloads, true); }),
        false, false);
    add("panel.settings", {{K::Comma, Pr}}, "Settings", did([] { showSidebarPanel(SidebarPanel::Settings, false); }),
        false, false, P::MacOnly);
    add("panel.help", {{K::F1, SC::NoMod}}, "Help and shortcuts", did([] { showSidebarPanel(SidebarPanel::Help, true); }),
        false, false);
    add("devtools.toggle", {{K::F12, SC::NoMod}, {K::I, (uint8_t)(Pr | Sh)}}, "Developer tools",
        did([] { g_devTools.toggle(); }), false, false, P::NotMac);
    add("devtools.toggle", {{K::I, (uint8_t)(Pr | Al)}, {K::F12, SC::NoMod}}, "Developer tools",
        did([] { g_devTools.toggle(); }), false, false, P::MacOnly);
    add("devtools.network", {{K::E, (uint8_t)(Pr | Sh)}}, "Network panel", did([] {
            g_devTools.show();
            g_devTools.setActiveTab(ZepraBrowser::DevTools::PanelTab::Network);
        }), false, false);
    add("media.pip", {{K::RightBracket, (uint8_t)(Pr | Sh)}}, "Picture-in-picture",
        did([] { g_mediaControls.togglePipShortcut(); }), false, false, P::NotMac);
    add("media.pip", {{K::RightBracket, (uint8_t)(Pr | Ct)}}, "Picture-in-picture",
        did([] { g_mediaControls.togglePipShortcut(); }), false, false, P::MacOnly);
    add("tab.mute", {{K::M, (uint8_t)(Pr | Sh)}}, "Mute or unmute the tab", did([] { toggleTabMuted(g_activeTabId); }),
        false, false);
    add("window.fullscreen", {{K::F11, SC::NoMod}}, "Full screen", did([] { toggleFullscreen(); }), true, false);
    add("window.fullscreen", {{K::F, (uint8_t)(Pr | Ct)}}, "", did([] { toggleFullscreen(); }), true, false,
        P::MacOnly);
    add("app.quit", {{K::Q, Pr}}, "Quit", did([] { NXRender::requestQuit(); }), true, false);
}

static SC::Table& shortcutTable() {
    static SC::Table table = [] {
        SC::Table t(SC::systemFor(UP::isNeolyxOS()));
        registerReleaseShortcuts(t);
        return t;
    }();
    return table;
}

/// The keys of a shortcut on this system, as labels and hints show them
static std::string shortcutKeysFor(const std::string& id) { return shortcutTable().keysFor(id); }

/// The Help panel's list: each labelled shortcut once, with its keys
static std::vector<std::pair<std::string, std::string>> shortcutHelpRows() {
    const SC::Table& t = shortcutTable();
    std::vector<std::pair<std::string, std::string>> rows;
    std::vector<std::string> listed;
    for (const SC::Shortcut& s : t.entries()) {
        if (!t.applies(s) || s.label.empty()) continue;
        if (std::find(listed.begin(), listed.end(), s.id) != listed.end()) continue;
        listed.push_back(s.id);
        std::string keys = t.keysText(s);
        // Other entries with the same id add their first chord
        for (const SC::Shortcut& o : t.entries()) {
            if (&o == &s || o.id != s.id || !t.applies(o) || o.chords.empty()) continue;
            keys += ", " + t.chordText(o.chords.front());
        }
        rows.push_back({keys, s.label});
    }
    rows.push_back({t.chordText({NXRender::KeyCode::Num1, SC::Primary}) + " .. " +
                        t.chordText({NXRender::KeyCode::Num9, SC::Primary}),
                    "Go to tab 1-8, last tab"});
    rows.push_back({t.chordText({NXRender::KeyCode::C, SC::Primary}) + " / " +
                        t.chordText({NXRender::KeyCode::X, SC::Primary}) + " / " +
                        t.chordText({NXRender::KeyCode::V, SC::Primary}),
                    "Copy / cut / paste"});
    rows.push_back({"Space, PgDn / Shift+Space, PgUp", "Scroll a screen"});
    rows.push_back({"Double click", "Select a word"});
    rows.push_back({"Click the lock", "Site info and permissions"});
    if (t.system() == SC::System::Neolyx) {
        // The desktop's own, for the browser's window
        rows.push_back({"NX+W", "Close the window (NeolyxOS)"});
        rows.push_back({"NX+Tab", "Switch apps (NeolyxOS)"});
    }
    return rows;
}
