#pragma once

// Page zoom and full screen. Included once into zepra_browser.cpp, after the
// panels. Ctrl with +, - and 0 (or the wheel) zooms the page; the level is
// kept per site. F11 gives the page the whole screen: the top bar comes back
// while the pointer is at the top edge or the address bar has focus.

static UD::SiteZoomStore g_siteZoom;

static void loadSiteZoom() {
    g_siteZoom = UD::SiteZoomStore(UD::profileDir() + "/site_zoom.tsv");
    g_siteZoom.load();
}

static std::string zoomSiteOf(const std::string& url) {
    std::string site = siteOfUrl(url);
    return site.empty() ? url.substr(0, url.find(':')) : site;   // "file", "zepra"
}

// The view the next frame paints with
static void updatePageView() {
    if (inPageProcess()) {   // the page is all there is
        g_pageView.zoom = ToBrowser::zoom();
        g_pageView.x = g_pageView.y = 0;
        return;
    }
    g_pageView.zoom = g_siteZoom.get(zoomSiteOf(g_currentUrl)) / 100.0f;
    g_pageView.x = getSidebarOffset();
    g_pageView.y = pageTop();
}

static void setPageZoom(int percent) {
    std::string site = zoomSiteOf(g_currentUrl);
    if (percent != g_siteZoom.get(site)) {
        g_siteZoom.set(site, percent);
        if (!g_siteZoom.save()) std::cerr << "[Zoom] could not save the zoom levels" << std::endl;
        g_selectPopup.close();
        g_clampScroll = true;   // the page's height changes with its width
    }
    showNotice("Zoom " + std::to_string(g_siteZoom.get(site)) + "%");
    std::cout << "[Browser] Zoom: " << g_siteZoom.get(site) << "%" << std::endl;
}

// direction: 1 in, -1 out, 0 back to 100 %
static void zoomPage(int direction) {
    int now = g_siteZoom.get(zoomSiteOf(g_currentUrl));
    setPageZoom(direction ? UD::nextZoomLevel(now, direction) : 100);
}

static void toggleFullscreen() {
    g_pageFullscreen = !g_pageFullscreen;
    if (g_pageFullscreen) showNotice("Press F11 to leave full screen");
}

// Once a frame: the window follows what is asked for (a video player's full
// screen too), and a window manager that ended full screen ends it here
static void updateFullscreen() {
    static bool asked = false;
    static bool confirmed = false;
    bool wanted = g_pageFullscreen || g_mediaControls.fullscreenActive();
    if (wanted != asked) {
        asked = wanted;
        confirmed = false;
        if (!NXRender::setFullscreen(wanted) && g_pageFullscreen) {
            g_pageFullscreen = false;
            showNotice("Full screen is not available on this system yet");
        }
    } else if (asked) {
        bool now = NXRender::isFullscreen();
        if (now) confirmed = true;
        else if (confirmed) {
            g_pageFullscreen = false;
            g_mediaControls.leaveFullscreen();
            asked = false;
        }
    }
    g_topBarRevealed = g_pageFullscreen && (g_addressFocused || panelOpen() || g_mouseY < 2 ||
                                            (g_topBarRevealed && g_mouseY < topBarHeight() + 8));
}
