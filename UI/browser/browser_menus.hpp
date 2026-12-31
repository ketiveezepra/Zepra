#pragma once

// The browser's pop-up menus: what was under the pointer, the context menu
// for a page, a tab, the address bar or a bookmark (context_menu_builder.hpp
// decides the rows), the one renderer for every menu (app_menu.hpp uses it
// too), the menu's mouse and keyboard handling, the middle and side mouse
// buttons, and the wheel over the tab strip. Included once into
// zepra_browser.cpp, after browser_shortcuts.hpp.

namespace CM = ZepraBrowser::ContextMenus;

enum class MenuKind { Page, Tab, Address, Bookmark, App, TabList };
static MenuKind g_menuKind = MenuKind::Page;
static bool g_menuPressInside = false;   // the left button went down on the open menu
static constexpr float kMenuTextSize = 13.0f;

// Hooks for the media controls: rows for a <video>/<audio> and tab muting.
// Unset, the page menu has no media rows beyond open/save/copy and the tab
// menu no Mute row.
static std::function<void(ZepraBrowser::ContextMenu&, const CM::ContextInfo&)> g_mediaMenuItems;
static std::function<bool(int tabId)> g_tabIsMuted;
static std::function<void(int tabId, bool muted)> g_setTabMuted;

static ZepraBrowser::ContextMenu::Measure menuMeasure() {
    return [](const std::string& s) { return textWidth(s, kMenuTextSize); };
}

static bool clipboardHasText() {
    return ZepraBrowser::Clipboard::instance().paste().find_first_not_of(" \t\r\n") != std::string::npos;
}

static void copyToClipboard(const std::string& s) {
    if (!s.empty()) ZepraBrowser::Clipboard::instance().copy(s);
}

static void showMenu(MenuKind kind, float x, float y) {
    g_menuKind = kind;
    g_menuPressInside = false;
    g_contextMenu.open(x, y, (float)g_width, (float)g_height, menuMeasure());
}

// -- What is under the pointer ------------------------------------------------------

static bool tagIs(const DOMElement* e, const char* name) { return strcasecmp(e->tagName().c_str(), name) == 0; }

/// A media element's source: its src, else its first <source src>
static std::string mediaSourceOf(DOMElement* media) {
    std::string src = media->getAttribute("src");
    if (!src.empty()) return src;
    for (const auto& node : media->childNodes()) {
        if (!node || node->nodeType() != NodeType::Element) continue;
        auto* child = static_cast<DOMElement*>(node.get());
        if (tagIs(child, "source") && !child->getAttribute("src").empty()) return child->getAttribute("src");
    }
    return {};
}

static bool isEditableElement(DOMElement* e) {
    if (Zepra::WebCore::isTextControl(e)) return true;
    if (!e->hasAttribute("contenteditable")) return false;
    std::string v = e->getAttribute("contenteditable");
    return strcasecmp(v.c_str(), "false") != 0;
}

/// Everything the page menu needs about the point (window pixels) on the
/// page in place, a frame's or the tab's
static CM::ContextInfo contextInfoAt(float x, float y) {
    CM::ContextInfo info;
    {
    PageScope top(0);   // Back, Forward and Reload are the tab's
    info.canBack = canGoBack();
    info.canFwd = canGoForward();
    info.canReload = !g_currentUrl.empty();
    }
    info.clipboardHasText = clipboardHasText();
    if (hasPageSelection()) {
        info.selection = pageSelectionText();
        info.hasSelection = !info.selection.empty();
    }
#ifdef USE_WEBCORE
    info.linkUrl = linkUrlAt(x, y);
    if (g_layoutRoot && g_layoutPainted) {
        LayoutBox* box = findBoxAt(g_layoutRoot.get(), g_pageView.toPageX(x), g_pageView.toPageY(y));
        if (box && info.linkUrl.empty() && box->isLink && !box->href.empty()) {
            info.linkUrl = resolveUrl(documentBaseUrl(), box->href);
        }
        DOMElement* hit = box ? box->domElement : nullptr;
        bool first = true;
        for (DOMNode* n = hit; n && n->nodeType() == NodeType::Element; n = n->parentNode(), first = false) {
            auto* e = static_cast<DOMElement*>(n);
            if (first && tagIs(e, "img") && info.imageUrl.empty()) {
                std::string src = e->getAttribute("src");
                if (!src.empty()) info.imageUrl = resolveUrl(documentBaseUrl(), src);
            }
            if (!info.mediaEl && (tagIs(e, "video") || tagIs(e, "audio"))) {
                info.mediaEl = e;
                info.mediaIsVideo = tagIs(e, "video");
                std::string src = mediaSourceOf(e);
                if (!src.empty()) info.mediaSrc = resolveUrl(documentBaseUrl(), src);
            }
            if (tagIs(e, "a") && e->hasAttribute("href")) {
                if (info.linkUrl.empty()) info.linkUrl = resolveUrl(documentBaseUrl(), e->getAttribute("href"));
                if (info.linkText.empty()) info.linkText = e->textContent();
            }
            if (!info.editable && isEditableElement(e)) {
                info.editable = true;
                if (Zepra::WebCore::isTextControl(e) && pageFocusedElement() == e) {
                    Zepra::WebCore::TextSelection sel = Zepra::WebCore::formControlSelection(e);
                    std::string value = Zepra::WebCore::formControlValue(e);
                    if (sel.end > sel.start && sel.end <= value.size()) {
                        info.editableHasSelection = true;
                        info.selection = value.substr(sel.start, sel.end - sel.start);
                    }
                }
            }
        }
    }
    // A link that runs script has nothing to open, save or copy
    if (ZepraBrowser::Security::schemeOf(info.linkUrl) == "javascript") info.linkUrl.clear();
    if (Tab* tab = activeTab(); tab && tab->showingErrorPage) info.linkUrl.clear();   // its own buttons
#else
    (void)x;
    (void)y;
#endif
    // The start page's search box and fields of pages without scripts
    if (!info.editable && browserTypedBuffer() && g_focusedBox &&
        boxContains(g_focusedBox, g_pageView.toPageX(x), g_pageView.toPageY(y))) {
        info.editable = true;
    }
    return info;
}

/// For the page in place; they run later, with the tab's page in place
static CM::PageActions pageActions(float x, float y) {
    CM::PageActions a;
    a.openInThisTab = [initiator = pageInitiator(), page = g_frame ? g_activeTabId : 0,
                       document = g_frame ? g_frame->documentId : 0](const std::string& url) {
        if (!page) {
            navigateFromPage(url, initiator);
            return;
        }
        const FramePage* frame = framePage(page);
        if (frame && frame->documentId == document) requestNavigation(page, page, url, nullptr);
    };
    a.openInBackgroundTab = [initiator = pageInitiator()](const std::string& url) {
        openBackgroundTab(url, initiator, g_activeTabId);
    };
    a.download = [](const std::string& url) { startDownload(url); };
    a.copyText = [](const std::string& s) { copyToClipboard(s); };
    a.bookmark = [](const std::string& url, const std::string& title) {
        g_bookmarks.add(url, title.empty() ? displayTitle("", url) : title);
        g_bookmarks.save();
        showNotice("Bookmarked " + fitText(displayTitle(title, url), 240, 12.0f));
    };
    a.search = [](const std::string& q) { openNewTab(getSearchUrl(q)); };
    a.back = [] { goBack(); };
    a.forward = [] { goForward(); };
    a.reload = [] { reload(false); };
    a.cut = [] { copyFromFocus(true); };
    a.paste = [] { pasteIntoFocused(ZepraBrowser::Clipboard::instance().paste()); };
    a.selectAll = [] { selectAllInFocus(); };
    a.inspect = [x, y] {
        DOMElement* under = nullptr;
        if (g_layoutRoot) {
            under = findElementAt(g_layoutRoot.get(), g_pageView.toPageX(x), g_pageView.toPageY(y));
            // The empty part of a page is its body's
            if (!under && g_document) under = g_document->body();
        }
        g_devTools.inspect(under, devToolsPage());
    };
    a.mediaItems = g_mediaMenuItems;
    a.shortcut = shortcutKeysFor;
    a.measure = menuMeasure();
    a.searchEngineName = UD::searchEngineById(g_settings.searchEngine).name;
    return a;
}

static void openPageMenu(float x, float y, const CM::ContextInfo& info) {
    CM::PageActions a = pageActions(x, y);
    // Copy takes the field's selection in a field, else the page's
    if (info.editable) {
        a.copy = [] { copyFromFocus(false); };
    } else {
        std::string selected = info.selection;
        a.copy = [selected] { copyToClipboard(selected); };
    }
    CM::buildPageMenu(g_contextMenu, info, a);
    showMenu(MenuKind::Page, x, y);
}

// -- Tabs -------------------------------------------------------------------------

static std::string tabAddress(const Tab& tab) {
    return tab.pendingLoad && !tab.pendingUrl.empty() ? tab.pendingUrl : tab.url;
}

static bool duplicableAddress(const std::string& url) {
    return !url.empty() && url != ZepraBrowser::UI::kStartPageUrl && url != "zepra://start";
}

static void duplicateTab(int id) {
    int i = tabIndexOf(id);
    if (i < 0) return;
    std::string url = tabAddress(g_tabs[i]);
    if (!duplicableAddress(url)) return;
    ZepraBrowser::PagesAround around = pagesAroundTab(g_tabs[i]);
    int copy = openBackgroundTab(url, "", id);
    if (!copy) return;
    if (int j = tabIndexOf(copy); j >= 0) {
        g_tabs[j].userActed = g_tabs[j].nextUserActed = true;   // as the page it is a copy of may have
        copySessionStorage(id, copy);
        g_tabs[j].backStack = std::move(around.back);
        g_tabs[j].forwardStack = std::move(around.forward);
    }
    onSelectTab(copy);
}

static void closeTabs(const std::vector<int>& ids, int keep) {
    // Leave a tab being closed first, so the switch happens once
    if (std::find(ids.begin(), ids.end(), g_activeTabId) != ids.end()) onSelectTab(keep);
    for (int id : ids) onCloseTab(id);
}

static void closeOtherTabs(int id) {
    std::vector<int> ids;
    for (const Tab& t : g_tabs) {
        if (t.id != id && !t.pinned) ids.push_back(t.id);   // pinned tabs stay
    }
    closeTabs(ids, id);
}

static void closeTabsToTheRight(int id) {
    int i = tabIndexOf(id);
    if (i < 0) return;
    std::vector<int> ids;
    for (size_t k = i + 1; k < g_tabs.size(); k++) {
        if (!g_tabs[k].pinned) ids.push_back(g_tabs[k].id);
    }
    closeTabs(ids, id);
}

static void openTabMenu(int id, float x, float y) {
    int i = tabIndexOf(id);
    if (i < 0) return;
    CM::TabInfo info;
    info.id = id;
    info.index = i;
    info.count = (int)g_tabs.size();
    info.canDuplicate = duplicableAddress(tabAddress(g_tabs[i]));
    info.canReopenClosed = !g_closedTabs.empty();
    info.canMute = g_tabIsMuted && g_setTabMuted;
    info.muted = info.canMute && g_tabIsMuted(id);
    info.pinned = g_tabs[i].pinned;
    CM::TabActions a;
    a.newTab = [] { onNewTab(); };
    a.reload = [](int tab) {
        if (tab != g_activeTabId) onSelectTab(tab);
        reload(false);
    };
    a.duplicate = duplicateTab;
    a.setPinned = setTabPinned;
    a.close = [](int tab) { onCloseTab(tab); };
    a.closeOthers = closeOtherTabs;
    a.closeToRight = closeTabsToTheRight;
    if (info.canMute) a.setMuted = g_setTabMuted;
    a.reopenClosed = [] { reopenClosedTab(); };
    a.shortcut = shortcutKeysFor;
    CM::buildTabMenu(g_contextMenu, info, a);
    showMenu(MenuKind::Tab, x, y);
}

// -- Address bar and bookmarks -------------------------------------------------------

/// The address field's own Cut and Copy (its key handling puts them on the clipboard)
static void addressFieldKey(NXRender::KeyCode key) {
    addressBarKey(key, "", true, false, false, !SC::kMac, SC::kMac);
}

static void openAddressMenu(float x, float y) {
    if (!g_addressFocused) focusAddressBar();   // everything selected, as on a click
    syncAddressField();
    CM::AddressInfo info;
    info.hasText = !g_addressField.text().empty();
    info.hasSelection = g_addressField.hasSelection();
    info.clipboardHasText = clipboardHasText();
    CM::AddressActions a;
    a.cut = [] { addressFieldKey(NXRender::KeyCode::X); };
    a.copy = [] { addressFieldKey(NXRender::KeyCode::C); };
    a.paste = [] {
        if (!g_addressFocused) focusAddressBar();
        pasteIntoAddressBar(clipboardText());
    };
    a.pasteAndGo = [] { pasteAndGoAddressBar(); };
    a.selectAll = [] {
        if (!g_addressFocused) focusAddressBar();
        syncAddressField();
        g_addressField.selectAll();
    };
    a.shortcut = shortcutKeysFor;
    CM::buildAddressMenu(g_contextMenu, info, a);
    showMenu(MenuKind::Address, x, y);
}

static void openBookmarkMenu(const std::string& url, float x, float y) {
    CM::BookmarkActions a;
    a.open = [](const std::string& u) { onNavigate(u); };
    a.openInBackgroundTab = [](const std::string& u) { openBackgroundTab(u); };
    a.remove = [](const std::string& u) {
        if (g_bookmarks.remove(u)) g_bookmarks.save();
    };
    CM::buildBookmarkMenu(g_contextMenu, url, a);
    showMenu(MenuKind::Bookmark, x, y);
}

static bool overAddressPill(float x, float y) {
    const NXRender::Rect& r = g_addressPill;
    return r.width > 0 && x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height;
}

// -- Opening ----------------------------------------------------------------------

/// The menu of a page in a process of its own: what is under the pointer only that one knows
static void openRemotePageMenu(float x, float y) {
    g_contextMenu.clear();
    g_contextMenu.add("Back", [] { goBack(); }, canGoBack(), shortcutKeysFor("page.back"));
    g_contextMenu.add("Forward", [] { goForward(); }, canGoForward(), shortcutKeysFor("page.forward"));
    g_contextMenu.add("Reload", [] { reload(false); }, true, shortcutKeysFor("page.reload"));
    showMenu(MenuKind::Page, x, y);
}

/// The right button went down at (x, y). Shift keeps the browser's menu even
/// when the page cancels contextmenu.
static void openContextMenuAt(float x, float y, bool shift) {
    g_contextMenu.hide();
    if (y < chromeBottom()) {
        if (std::string url = bookmarkChipAt(x, y); !url.empty()) {
            openBookmarkMenu(url, x, y);
        } else if (overAddressPill(x, y)) {
            openAddressMenu(x, y);
        } else if (int id = tabAt(x, y)) {
            openTabMenu(id, x, y);
        }
        return;   // the rest of the bar has no menu
    }
    if (int id = sideTabAt(x, y)) {
        openTabMenu(id, x, y);
        return;
    }
    if (tabOverviewOpen() && !(panelOpen() && x < panelX() + kPanelWidth)) {
        if (int id = overviewTabAt(x, y)) openTabMenu(id, x, y);
        return;
    }
    // A row of the Bookmarks or Tabs panel has its own; the rest of a panel
    // and the rail have none
    if (panelOpen() && x < panelX() + kPanelWidth) {
        const PanelRowRect row = panelRowAt(x, y);
        if (row.tabId) openTabMenu(row.tabId, x, y);
        else if (!row.bookmark.empty()) openBookmarkMenu(row.bookmark, x, y);
        return;
    }
    if (x < getSidebarOffset()) return;
    if (g_devTools.contains(x, y)) return;
    if (remotePress(x, y, NXRender::MouseButton::Right, g_mouseModifiers)) {
        openRemotePageMenu(x, y);
        return;
    }

#ifdef USE_WEBCORE
    // The page first: mousedown (button 2) and a contextmenu it may cancel
    const PagePoint at = pagePointAt(g_pageView.toPageX(x), g_pageView.toPageY(y));
    moveFocusToPage(at.pageId);
    PageScope page(at.pageId);
    if (!page) return;
    if (g_scriptContext && g_layoutRoot && g_layoutPainted) {
        DOMElement* target = findElementAt(g_layoutRoot.get(), at.x, at.y);
        bool showBrowserMenu = g_scriptContext->secondaryPress(target, at.x - pageOriginX(), at.y - pageOriginY());
        placeUnpaintedBoxes();
        syncPageFocus();
        if (!showBrowserMenu && !shift) return;   // the page shows its own
    }
    const NXRender::Point in = windowPoint(at, x, y);
    openPageMenu(x, y, contextInfoAt(in.x, in.y));
#else
    openPageMenu(x, y, contextInfoAt(x, y));
#endif
}

/// The Menu key or Shift+F10: the menu for what has focus, at the focus
static bool openContextMenuAtFocus() {
    if (g_addressFocused && g_addressPill.width > 0) {
        openAddressMenu(g_addressTextX, g_addressPill.y + g_addressPill.height);
        return true;
    }
    float x = getSidebarOffset() + 24, y = chromeBottom() + 24;
    if (frontPageIsElsewhere()) {
        openRemotePageMenu(x, y);
        return true;
    }
    PageScope page(focusedPageId());
    if (!page) return false;
    if (g_focusedBox) {
        const NXRender::Rect box = boxInWindow(*g_focusedBox);
        x = box.x + 8;
        y = box.y + box.height;
    }
    CM::ContextInfo info = contextInfoAt(-1, -1);   // nothing under a point: the focus and the selection
    if (DOMElement* field = pageFocusedElement(); field && isEditableElement(field)) {
        info.editable = true;
        if (Zepra::WebCore::isTextControl(field)) {
            Zepra::WebCore::TextSelection sel = Zepra::WebCore::formControlSelection(field);
            std::string value = Zepra::WebCore::formControlValue(field);
            if (sel.end > sel.start && sel.end <= value.size()) {
                info.editableHasSelection = true;
                info.selection = value.substr(sel.start, sel.end - sel.start);
            }
        }
    }
    openPageMenu(x, y, info);
    return true;
}

// -- Mouse and keys while a menu is open ----------------------------------------------

/// A button went down while a menu may be open; true when the menu took it
static bool menuTakesMouseDown(float x, float y, NXRender::MouseButton button) {
    if (!g_contextMenu.visible) return false;
    bool inside = g_contextMenu.contains(x, y);
    if (button == NXRender::MouseButton::Left) {
        if (inside) g_menuPressInside = true;
        else g_contextMenu.hide();
        return true;
    }
    if (button == NXRender::MouseButton::Right) return inside;   // elsewhere: the menu for the new point
    g_contextMenu.hide();
    return true;
}

/// The left button came up; true when it ended a press on the menu
static bool menuTakesMouseUp(float x, float y) {
    if (!g_menuPressInside) return false;
    g_menuPressInside = false;
    g_contextMenu.activateAt(x, y);
    return true;
}

// handleClick: a press while a menu is open only closes it
static bool menuTakesPress(float mx, float my) {
    if (!g_contextMenu.visible) return false;
    if (!g_contextMenu.contains(mx, my)) g_contextMenu.hide();
    return true;
}

static bool browserMenuKey(NXRender::KeyCode key, const std::string& text) {
    if (!g_contextMenu.visible) return false;
    switch (g_contextMenu.handleKey(key, text)) {
    case ZepraBrowser::ContextMenu::KeyResult::Handled:
    case ZepraBrowser::ContextMenu::KeyResult::Closed:
        return true;
    case ZepraBrowser::ContextMenu::KeyResult::Ignored:
        break;
    }
    g_contextMenu.hide();   // any other key closes it and goes on
    return false;
}

// -- Middle and side buttons, the wheel over the tabs ------------------------------------

struct MiddlePress {
    bool active = false;
    int tabId = 0;
    std::string chip;   // a bookmark
    std::string link;   // a page link
    std::string initiator;   // the page it is on
};
static MiddlePress g_middlePress;

static void middleButtonDown(float x, float y) {
    g_middlePress = {};
    g_middlePress.active = true;
    if (y < chromeBottom()) {
        g_middlePress.chip = bookmarkChipAt(x, y);
        if (g_middlePress.chip.empty()) g_middlePress.tabId = tabAt(x, y);
        return;
    }
    g_middlePress.tabId = tabOutsideStripAt(x, y);
    if (g_middlePress.tabId || tabOverviewOpen()) return;
    if (remotePress(x, y, NXRender::MouseButton::Middle, g_mouseModifiers)) return;
#ifdef USE_WEBCORE
    if (!g_devTools.contains(x, y)) {
        std::string link = linkUnderPointer(x, y, &g_middlePress.initiator);
        Tab* tab = activeTab();
        if (ZepraBrowser::Security::schemeOf(link) != "javascript" && !(tab && tab->showingErrorPage)) {
            g_middlePress.link = link;
        }
    }
#endif
}

/// Middle-click: closes the tab, or opens the link or bookmark in a background tab
static void middleButtonUp(float x, float y) {
    if (!g_middlePress.active) return;
    MiddlePress press = std::move(g_middlePress);
    g_middlePress = {};
    if (press.tabId) {
        if (tabAt(x, y) == press.tabId || tabOutsideStripAt(x, y) == press.tabId) closeTabFromList(press.tabId);
        return;
    }
    if (!press.chip.empty()) {
        if (bookmarkChipAt(x, y) == press.chip) openBackgroundTab(press.chip);
        return;
    }
    if (remoteRelease(x, y, NXRender::MouseButton::Middle, g_mouseModifiers)) return;
#ifdef USE_WEBCORE
    if (y < chromeBottom() || g_devTools.contains(x, y) || tabOverviewOpen()) return;
    {
        const PagePoint at = pagePointAt(g_pageView.toPageX(x), g_pageView.toPageY(y));
        PageScope page(at.pageId);
        if (page && g_scriptContext && g_layoutRoot && g_layoutPainted) {
            g_scriptContext->auxRelease(findElementAt(g_layoutRoot.get(), at.x, at.y), at.x - pageOriginX(),
                                        at.y - pageOriginY(), 1);
            placeUnpaintedBoxes();
        }
    }
    if (!press.link.empty() && linkUnderPointer(x, y) == press.link) {
        openBackgroundTab(press.link, press.initiator, g_activeTabId);
    }
#endif
}

/// The wheel over the tab strip scrolls it while the tabs overflow, and
/// otherwise moves to the previous or next tab
static bool tabStripWheel(float x, float y, float delta) {
    if (!TabStrip::overStrip(x, y)) return false;
    if (TabStrip::onWheel(delta)) return true;
    // Trackpads send small steps: one tab per notch's worth
    static float pending = 0;
    pending += delta;
    while (pending >= 1.0f) {
        pending -= 1.0f;
        selectTabBy(-1);
    }
    while (pending <= -1.0f) {
        pending += 1.0f;
        selectTabBy(1);
    }
    return true;
}

// -- The tab list (the strip's chevron) ---------------------------------------------------

static int g_tabListFirst = 0;          // the first tab listed when they do not all fit
static int g_tabListReopenFirst = -1;   // a "more tabs" row asked for this window of the list
static float g_tabListAnchorRight = 0, g_tabListAnchorBottom = 0;

static void buildTabList(int first) {
    ZepraBrowser::ContextMenu& m = g_contextMenu;
    m.clear();
    const int n = (int)g_tabs.size();
    // As many rows as the window holds below the chevron
    const float room = (float)g_height - g_tabListAnchorBottom - 4 - ZepraBrowser::ContextMenu::kEdgeMargin -
                       2 * ZepraBrowser::ContextMenu::kPadding;
    const int fit = std::max(3, (int)(room / ZepraBrowser::ContextMenu::kRowHeight));
    int count = n;
    if (n > fit) {
        count = fit - 2;   // the rest for the "earlier" and "later" rows
        first = std::clamp(first, 0, n - count);
    } else {
        first = 0;
    }
    g_tabListFirst = first;
    if (first > 0) {
        int to = std::max(0, first - count);
        m.add(std::to_string(first) + (first == 1 ? " earlier tab" : " earlier tabs"),
              [to] { g_tabListReopenFirst = to; }).keepOpen = true;
    }
    for (int i = first; i < first + count && i < n; i++) {
        const Tab& tab = g_tabs[i];
        const int id = tab.id;
        std::string label = isStartTab(tab) ? std::string("New Tab") : displayTitle(tab.title, tab.url);
        ZepraBrowser::ContextMenuItem& item = m.add(label, [id] { onSelectTab(id); });
        item.icon = tab.url.empty() ? std::string("zepra://start") : tab.url;
        item.current = id == g_activeTabId;
    }
    if (first + count < n) {
        int later = n - first - count;
        int to = first + count;
        m.add(std::to_string(later) + (later == 1 ? " later tab" : " later tabs"),
              [to] { g_tabListReopenFirst = to; }).keepOpen = true;
    }
}

/// The chevron: every tab with its icon and title (the active one marked)
static void openTabListMenu(float anchorRight, float anchorBottom) {
    if (g_contextMenu.visible && g_menuKind == MenuKind::TabList) {
        g_contextMenu.hide();
        return;
    }
    g_tabListAnchorRight = anchorRight;
    g_tabListAnchorBottom = anchorBottom;
    // The window of the list holds the active tab
    int activeIndex = 0;
    for (int i = 0; i < (int)g_tabs.size(); i++) {
        if (g_tabs[i].id == g_activeTabId) activeIndex = i;
    }
    buildTabList(activeIndex - 3);
    g_menuKind = MenuKind::TabList;
    g_menuPressInside = false;
    g_contextMenu.openBelow(anchorRight, anchorBottom + 4, (float)g_width, (float)g_height, menuMeasure());
}

/// A "more tabs" row was chosen: the list again, moved (after the row ran, so
/// its function is not destroyed while it runs)
static void tabListFollowUp() {
    if (g_tabListReopenFirst < 0) return;
    int first = g_tabListReopenFirst;
    g_tabListReopenFirst = -1;
    if (!g_contextMenu.visible || g_menuKind != MenuKind::TabList) return;
    buildTabList(first);
    g_contextMenu.openBelow(g_tabListAnchorRight, g_tabListAnchorBottom + 4, (float)g_width, (float)g_height,
                            menuMeasure());
    // Keyboard users stay on the list
    for (int i = 0; i < (int)g_contextMenu.items.size(); i++) {
        if (g_contextMenu.items[i].selectable()) {
            g_contextMenu.hoveredIndex = i;
            break;
        }
    }
}

// -- Drawing --------------------------------------------------------------------------

struct MenuColors {
    uint32_t bg, border, text, disabled, shortcut, separator, hover, hoverText, segment;
    uint8_t tint;
};

static MenuColors menuColors() {
    if (Zepra::WebCore::mediaEnvironment().prefersDark) {
        return {0x2B2730, 0x433D4A, 0xEDE7F2, 0x7D7484, 0xB6ACBE, 0x433D4A, PanelColor::accent, 0xFFFFFF,
                0x3A3440, 224};
    }
    return {0xFFFFFF, 0xE4D8E6, PanelColor::text, 0xB4AAB9, PanelColor::sub, 0xEAE0EC, PanelColor::accent, 0xFFFFFF,
            0xF3EDF5, 222};
}

static void renderBrowserMenu() {
    tabListFollowUp();
    ZepraBrowser::ContextMenu& m = g_contextMenu;
    if (!m.visible) return;
    const MenuColors c = menuColors();
    Glass::panel("menu", m.x, m.y, m.width, m.height, 12, c.bg, c.tint);

    for (int i = 0; i < (int)m.items.size(); i++) {
        const ZepraBrowser::ContextMenuItem& item = m.items[i];
        const float top = m.rowTop(i), h = m.rowHeight(i);
        if (item.separator) {
            gfx::rect(m.x + 10, top + std::floor(h / 2), m.width - 20, 1, c.separator);
            continue;
        }
        const bool usable = item.selectable();
        const bool hovered = usable && i == m.hoveredIndex && item.segments.empty();
        if (hovered) gfx::rrect(m.x + 5, top + 1, m.width - 10, h - 2, 8, c.hover);
        const uint32_t fg = !usable ? c.disabled : hovered ? c.hoverText : c.text;
        const float baseline = top + h / 2 + 4.5f;
        float labelRoom = m.width - 2 * ZepraBrowser::ContextMenu::kTextInset;
        if (!item.shortcut.empty()) labelRoom -= textWidth(item.shortcut, kMenuTextSize) + 16;
        if (!item.segmentWidths.empty()) labelRoom = m.segmentLeft(i, 0) - m.x - 2 * ZepraBrowser::ContextMenu::kTextInset;
        float labelX = m.x + ZepraBrowser::ContextMenu::kTextInset;
        if (!item.icon.empty()) {
            const std::string& u = item.icon;
            if (u.rfind("zepra:", 0) == 0) svg("zepra.svg", labelX, top + (h - 16) / 2, 16, hovered ? 0xFFFFFF : PanelColor::accent);
            else drawSiteIcon(u, labelX, top + (h - 16) / 2, 16);
            labelX += ZepraBrowser::ContextMenu::kIconSpace;
            labelRoom -= ZepraBrowser::ContextMenu::kIconSpace;
        }
        if (item.checked) {
            labelRoom -= 20;
            svg("ui-check.svg", m.x + m.width - ZepraBrowser::ContextMenu::kTextInset - 14, top + (h - 14) / 2, 14,
                hovered ? c.hoverText : PanelColor::accent);
        } else if (item.current) {
            labelRoom -= 14;
            gfx::circle(m.x + m.width - ZepraBrowser::ContextMenu::kTextInset - 3, top + h / 2, 3,
                        hovered ? c.hoverText : PanelColor::accent);
        }
        text(fitText(item.label, labelRoom, kMenuTextSize), labelX, baseline, fg, kMenuTextSize);
        if (!item.shortcut.empty()) {
            float sw = textWidth(item.shortcut, kMenuTextSize);
            text(item.shortcut, m.x + m.width - ZepraBrowser::ContextMenu::kTextInset - sw, baseline,
                 hovered ? c.hoverText : c.shortcut, kMenuTextSize);
        }
        for (int s = 0; s < (int)item.segmentWidths.size() && s < (int)item.segments.size(); s++) {
            const ZepraBrowser::MenuSegment& seg = item.segments[s];
            float left = m.segmentLeft(i, s), w = item.segmentWidths[s];
            bool segHover = seg.enabled && i == m.hoveredIndex && s == m.hoveredSegment;
            gfx::rrect(left, top + 3, w, h - 6, 6, segHover ? c.hover : c.segment);
            float tw = textWidth(seg.label, kMenuTextSize);
            uint32_t segFg = !seg.enabled ? c.disabled : segHover ? c.hoverText : c.text;
            text(seg.label, left + (w - tw) / 2, baseline, segFg, kMenuTextSize);
        }
    }
}
