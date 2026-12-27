#pragma once

// The app menu under the toolbar's menu button: New Tab, Zoom - 100% +,
// Find, the History / Downloads / Bookmarks panels, Extensions, Settings and
// About. It is the same pop-up as the context menus (browser_menus.hpp
// draws and drives it). Included once into zepra_browser.cpp, after
// browser_menus.hpp.

static bool appMenuOpen() { return g_contextMenu.visible && g_menuKind == MenuKind::App; }

static int currentZoomPercent() { return g_siteZoom.get(zoomSiteOf(g_currentUrl)); }

static std::string zoomLabel() { return std::to_string(currentZoomPercent()) + "%"; }

/// After a zoom step: the row shows the new level; the menu keeps its right edge
static void refreshAppMenuZoom() {
    if (!appMenuOpen()) return;
    for (ZepraBrowser::ContextMenuItem& item : g_contextMenu.items) {
        if (item.segments.size() == 3) item.segments[1].label = zoomLabel();
    }
    float right = g_contextMenu.x + g_contextMenu.width;
    g_contextMenu.layout(menuMeasure());
    g_contextMenu.x = std::max(ZepraBrowser::ContextMenu::kEdgeMargin, right - g_contextMenu.width);
}

static void buildAppMenu(ZepraBrowser::ContextMenu& m) {
    m.clear();
    m.add("New Tab", [] { onNewTab(); }, true, shortcutKeysFor("tab.new"));
    m.addSeparator();
    m.addSegments("Zoom", {
        {"-", [] { zoomPage(-1); refreshAppMenuZoom(); }, true},
        {zoomLabel(), [] { zoomPage(0); refreshAppMenuZoom(); }, true},
        {"+", [] { zoomPage(1); refreshAppMenuZoom(); }, true},
    });
    m.addSeparator();
    m.add("Find...", [] { openFindBar(); }, true, shortcutKeysFor("find.open"));
    m.addSeparator();
    m.add("History", [] { showSidebarPanel(SidebarPanel::History, false); }, true, shortcutKeysFor("panel.history"));
    m.add("Downloads", [] { showSidebarPanel(SidebarPanel::Downloads, false); }, true,
          shortcutKeysFor("panel.downloads"));
    m.add("Bookmarks", [] { showSidebarPanel(SidebarPanel::Bookmarks, false); }, true, shortcutKeysFor("panel.bookmarks"));
    m.add("Tabs", [] { showSidebarPanel(SidebarPanel::Tabs, false); }, true, shortcutKeysFor("panel.tabs"));
    m.add("Tab Overview", [] { toggleTabOverview(); }, true, shortcutKeysFor("tab.overview"));
    if (ZepraBrowser::Recovery::extensionsAllowed()) {   // not in NeolyxOS Rescue
        m.addSeparator();
        m.add("Extensions", [] { closePanel(); onNavigate(ZepraBrowser::Packs::kPageUrl); });
    }
    m.addSeparator();
    m.add("Customize Zepra", [] { showSidebarPanel(SidebarPanel::Customize, false); }, true, shortcutKeysFor("panel.customize"));
    m.add("Settings", [] { showSidebarPanel(SidebarPanel::Settings, false); }, true, shortcutKeysFor("panel.settings"));
    m.add("About Zepra", [] { showSidebarPanel(SidebarPanel::About, false); });
}

/// The menu button: opens the menu with its right edge at the button's, or closes it
static void toggleAppMenu(float anchorRight, float anchorBottom) {
    if (appMenuOpen()) {
        g_contextMenu.hide();
        return;
    }
    buildAppMenu(g_contextMenu);
    g_menuKind = MenuKind::App;
    g_menuPressInside = false;
    g_contextMenu.openBelow(anchorRight, anchorBottom + 4, (float)g_width, (float)g_height, menuMeasure());
}
