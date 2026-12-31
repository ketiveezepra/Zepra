// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file remote_tabs.hpp
 * @brief Tabs whose page runs in a process of its own (ZEPRA_SITE_ISOLATION=1)
 *
 * Tab::remote is the page a tab shows, Tab::coming the process that waits for
 * the document of the navigation under way (remote_page.hpp has both).
 * Tab::notShown says why a tab shows neither a page nor its picture. While a
 * tab has any of these its own document, boxes and scripts are empty.
 *
 * With the flag on a document of a site is never parsed here: what cannot be
 * shown in a page process is not shown, and the tab says so. The pages of the
 * browser itself, its error pages and file: pages stay in this process.
 *
 * Included once into zepra_browser.cpp, after browser_menus.hpp.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "remote_page.hpp"

namespace RemoteTabs {

namespace PM = Zepra::PageProcess;   // the messages
using ZepraBrowser::PageHost;
using ZepraBrowser::RemotePage;

static std::unique_ptr<PageHost> g_host;

/// The page the buttons of the mouse went down on: it gets their releases and the drag
static const RemotePage* g_pressedOn = nullptr;
static uint32_t g_pressedButtons = 0;
static bool g_wasOver = false;   // the pointer was over the page

/// It has no failure() (PageFailure::None, a name that Xlib.h takes away)
static bool works(const RemotePage& page) { return page.failure() == ZepraBrowser::PageFailure{}; }

static Tab* front() { return tabById(frontTabId()); }

/// The page process that shows itself in the tab in front: what the user sees is its own
static RemotePage* pageForInput() {
    const Tab* tab = front();
    RemotePage* page = tab ? tab->remote.get() : nullptr;
    return page && works(*page) && page->hasPainted() ? page : nullptr;
}

// ---------------------------------------------------------------------------
// What a page is told
// ---------------------------------------------------------------------------

static bool browserHasKeyboard() {
    return g_addressFocused || g_searchFocused || g_findFocused || g_panelField != PanelField::NoField ||
           g_devTools.textInputFocused();
}

/// Its size, the desktop's preferences, and that it is in front (each goes out only when it changed)
static void tell(RemotePage& page, const std::string& url) {
    PM::ResizeView view;
    view.width = (uint32_t)std::max(1L, std::lround(g_width - getSidebarOffset()));
    view.height = (uint32_t)std::max(1L, std::lround(contentAreaHeight()));
    view.zoom = g_siteZoom.get(zoomSiteOf(url)) / 100.0f;
    view.scale = g_width > 0 && g_nxGpu.width() > 0 ? (float)g_nxGpu.width() / (float)g_width : 1.0f;
    page.resize(view);

    NXRender::DisplayInfo& display = NXRender::DisplayInfo::instance();
    if (display.screenWidth() <= 0) display.queryFromOS();
    const ZepraBrowser::DesktopSettings desktop = ZepraBrowser::desktopSettings();
    PM::Environment around;
    around.screenWidth = (uint32_t)std::max(0, display.screenWidth());
    around.screenHeight = (uint32_t)std::max(0, display.screenHeight());
    around.dark = desktop.dark;
    around.reducedMotion = desktop.reducedMotion;
    around.contrast = static_cast<PM::Contrast>(desktop.contrast);
    page.environment(around);

    page.show({NXRender::windowVisible(), g_windowFocused, !browserHasKeyboard()}, true);
}

static void hide(RemotePage& page) { page.show({false, false, false}, false); }

// ---------------------------------------------------------------------------
// Coming and going
// ---------------------------------------------------------------------------

/// Gives the tab's page processes up
static void drop(Tab& tab) {
    if (tab.remote && tab.remote.get() == g_pressedOn) {
        g_pressedOn = nullptr;
        g_pressedButtons = 0;
    }
    tab.coming.reset();
    if (tab.remote) g_host->leave(std::move(tab.remote));
    tab.notShown.clear();
}

/// Frees the page of the tab in front that this process has, as unloadTab() does
static void dropPageHere(int tabId) {
    ZepraBrowser::g_lazyImageLoader.cancelTab(tabId);
    ZepraBrowser::g_lazyImageLoader.releaseTab(tabId);
    forgetMediaOfPage();
    g_pageLoads.erase(tabId);
    g_pageResources.erase(tabId);
    revokeDocuments(tabId);
    dropPagesOfTab(tabId, g_document, g_cssEngine, g_layoutRoot, g_scriptContext);
    g_pageFrames.erase(tabId);
    Zepra::WebCore::clearContainers();
    Zepra::WebCore::interactionState() = {};
    g_animations->clear();
    g_selectPopup.close();
    g_focusedBox = nullptr;
    g_linkHitBoxes.clear();
    clearPageSelection();
    g_scriptContext.reset();
    g_layoutRoot.reset();
    g_cssEngine.reset();
    g_document.reset();
}

/// The entry of the tab's history is of the document that comes, whose
/// address is `url`; and what else a new page starts with (see startPageScripts)
static void startPage(Tab& tab, const std::string& url) {
    const float wasAt = scrollOfTab(tab);
    pageAskingTabChanged(tab.id, false);
    tab.joint.clear();
    tab.history = {};
    tab.history.current().record.url = url;
    tab.history.current().id = newEntryId();
    tab.pageTookTyping = false;
    tab.loadedFrom = url;
    tab.keptNoted = false;
    tab.fromPost = tab.nextFromPost;
    tab.userActed = tab.nextUserActed;
    tab.scrollTo = std::exchange(tab.keepScrollOnCommit, false) ? wasAt : 0;
    if (tab.unloaded && tab.unloaded->url == url) tab.scrollTo = tab.unloaded->scrollY;
    tab.unloaded.reset();
    tab.scrollY = tab.scrollFrom = 0;   // (until then it counts as scrolled to scrollTo: scrollOfTab)
}

static ZepraBrowser::RemoteDocument documentFor(const Tab& tab, PageLoadResult& result) {
    ZepraBrowser::RemoteDocument document;
    PM::Commit& head = document.head;
    head.url = result.url;
    head.mimeType = result.mimeType;
    head.title = result.title;
    head.referrer = result.referrer;
#ifdef ZEPRA_PAGE_PROCESS
    head.policies = PM::headerPolicyTexts(result.policyHeaders);
#endif
    head.scrollTo = tab.scrollTo;
    head.userActed = tab.userActed;
    head.fromPost = tab.fromPost;
    head.mayPlaySound = pageMayPlaySound(tab.id, result.url);
    head.historyLength = (uint32_t)std::max(1, historyLength(tab.id));
    const auto& t = result.timing;
    head.timing = {t.navigationStart, t.fetchStart, t.domainLookupStart, t.domainLookupEnd, t.connectStart,
                   t.connectEnd, t.secureConnectionStart, t.requestStart, t.responseStart, t.responseEnd};
    head.reload = t.reload;
    head.status = (uint32_t)std::max(0, t.status);
    head.transferSize = t.transferSize;
    document.body = std::move(result.content);
    document.packCss = packRules()->styleFor(result.url);
    return document;
}

/// The document of the tab in front goes to a page process
static void commit(Tab& tab, PageLoadResult& result) {
    std::unique_ptr<RemotePage> page = tab.coming ? std::move(tab.coming) : g_host->start(tab.id);
    const PageSandbox sandbox = nextTabSandbox();
    dropPageHere(tab.id);
    tabDocumentCommitted(tab.id, sandbox);   // (new tabs, forms and downloads are looked at here again)
    startPage(tab, result.url);
    tell(*page, result.url);
    const size_t bytes = result.content.size();
    const bool taken = page->commit(documentFor(tab, result));
    if (taken && tab.remote) page->adoptPicture(*tab.remote);
    drop(tab);
    // (one that failed is kept: it says why)
    if (taken || !works(*page)) tab.remote = std::move(page);
    else tab.notShown = "This document cannot be shown in a process of its own.";
    std::cout << "[Browser] Async load complete: " << result.url << " (" << bytes << " bytes)" << std::endl;
}

/// The tab in front shows nothing but why
static void refuse(Tab& tab, const std::string& url, const std::string& reason) {
    dropPageHere(tab.id);
    startPage(tab, url);
    drop(tab);
    tab.notShown = reason;
    std::cerr << "[Isolation] tab " << tab.id << " shows no page: " << reason << std::endl;
}

// ---------------------------------------------------------------------------
// What a page asks for
// ---------------------------------------------------------------------------

/// The page in the tab in front has this address now
static void showAddress(Tab& tab, const std::string& url) {
    noteShownUrl(tab, url);
    if (tab.id != g_activeTabId) return;
    g_currentUrl = url;
    g_displayUrl = getDisplayUrl(url);
    if (!g_addressFocused) g_addressInput = g_displayUrl;
}

static std::string initiatorOf(const Tab& tab) {
    const auto record = frameRegistry().lookup(tab.remote->token());
    return record ? record->initiatorUrl() : std::string();
}

static void act(Tab& tab, ZepraBrowser::PageNavigation& to) {
    using Where = PM::NavigateWhere;
    if (tab.id != g_activeTabId || to.initiator.empty()) return;
    NavigationPost post{std::move(to.body), to.contentType};
    const int tabId = tab.id;
    if (to.post && sandboxOf(tabId).flags.forms) return;
    if ((to.where == Where::NewTab || to.where == Where::BackgroundTab) && frameMayNotOpenTabs(tabId, to.url)) return;
    switch (to.where) {
        case Where::Here:
            // (a form in a frame: what it brings is not the page's own address again, see render())
            if (to.post && to.initiator != initiatorOf(tab)) tab.userActed = true;
            g_navigationReplaces = to.replace;
            g_navigationByUser = to.byUser;
            navigateFromPage(to.url, to.initiator, to.post ? &post : nullptr);
            g_navigationReplaces = g_navigationByUser = false;
            break;
        case Where::NewTab: openNewTab(to.url, to.post ? &post : nullptr, to.initiator); break;
        case Where::BackgroundTab: openBackgroundTab(to.url, to.initiator, tabId); break;
        case Where::OtherApp: g_externalLinkPrompt = to.url; break;
    }
}

static void act(Tab& tab, const ZepraBrowser::PagePopupBlocked& popup) {
    if (tab.id != g_activeTabId || frameMayNotOpenTabs(tab.id, popup.url)) return;
    const std::string initiator = initiatorOf(tab);
    if (!initiator.empty() && sitePopupsAllowed(shownUrl(tab)) && g_host->mayStartPage(tab.id))
        openNewTab(popup.url, nullptr, initiator);
    else notePopupBlocked(tab.id, popup.url);
}

static void act(Tab& tab, ZepraBrowser::PageHistoryEntry& entry) {
    tab.scrollY = entry.leftAt;
    commitHistoryRecord(tab.id, 0, {entry.url, std::move(entry.state), entry.manualScroll}, entry.push);
    showAddress(tab, entry.url);
}

static void act(Tab& tab, const ZepraBrowser::PageTraversal& step) {
    HistoryTraversal by;
    by.tab = by.source = tab.id;
    by.delta = step.delta;
    by.gesture = step.byUser;
    traverseHistory(by);
}

static void act(Tab& tab, const ZepraBrowser::PageKey& key) {
    if (tab.id != g_activeTabId || browserHasKeyboard()) return;
    NXRender::Modifiers mods;
    mods.shift = (key.event.modifiers & PM::kShift) != 0;
    mods.ctrl = (key.event.modifiers & PM::kCtrl) != 0;
    mods.alt = (key.event.modifiers & PM::kAlt) != 0;
    mods.meta = (key.event.modifiers & PM::kMeta) != 0;
    const auto code = static_cast<NXRender::KeyCode>(key.event.key);
    if (!key.unanswered) {
        shortcutTable().dispatch(code, mods, key.event.repeat, SC::Phase::PostPage);
        return;
    }
    // The page is busy: its keys do no more than its tab's buttons
    static const char* const kButtons[] = {"page.reload", "page.hardReload", "page.back", "page.forward", "page.stop"};
    const SC::Shortcut* found = shortcutTable().find(code, mods);
    if (found && std::find(std::begin(kButtons), std::end(kButtons), found->id) != std::end(kButtons)) found->run();
}

static void act(Tab& tab, const ZepraBrowser::PageCopy& copy) {
    if (tab.id == g_activeTabId && !copy.text.empty()) ZepraBrowser::Clipboard::instance().copy(copy.text);
}

static void act(Tab& tab, PM::ConsoleLine& line) {
    static const char* const kLevels[] = {"log", "info", "debug", "warn", "error", "trace", "group", "clear"};
    Zepra::WebCore::ConsoleMessage message;
    message.level = kLevels[std::min<size_t>((size_t)line.level, std::size(kLevels) - 1)];
    message.text = std::move(line.text);
    if (!line.source.empty()) {
        const std::string file = line.source.substr(line.source.find_last_of('/') + 1);
        message.source = (file.empty() ? line.source : file) + (line.line ? ":" + std::to_string(line.line) : "");
        message.sourceUrl = std::move(line.source);
        message.sourceLine = line.line;
    }
    tab.logConsole(std::move(message));
}

/// The tab as its page describes itself
static void takeLook(Tab& tab) {
    const ZepraBrowser::PageLook& look = tab.remote->look();
    tab.scrollY = look.scrollY;
    if (look.tookTyping) tab.pageTookTyping = true;
    if (tab.isLoading || tab.parked || tab.pendingLoad || !works(*tab.remote)) return;
    const std::string title = TF::cleanDisplayText(look.title);
    if (title.empty() || title == tab.title) return;
    tab.title = title;
    if (const std::string visit = std::exchange(tab.untitledVisit, {}); !visit.empty()) {
        g_history.updateTitle(visit, title);
        g_historyDirty = true;
    }
    if (tab.id == g_activeTabId) g_pageTitle = title;
    NXRender::requestFrame();
}

/// Whether the window shows something of it: of a tab behind only the title (takeLook)
static bool shows(int tab, const ZepraBrowser::PageNews& news) {
    if (tab != g_activeTabId || std::holds_alternative<ZepraBrowser::PageCopy>(news)) return false;
    return !std::holds_alternative<PM::ConsoleLine>(news) || g_devTools.visible();
}

/// Does what pages asked for since the last round. What opens a tab in front
/// comes last, after what the page itself does.
static void takeNews() {
    using ZepraBrowser::PageNavigation;
    struct From {
        int tab;
        const RemotePage* page;
        ZepraBrowser::PageNews news;
        bool last;
    };
    std::vector<From> all;
    bool shown = false;
    for (Tab& tab : g_tabs) {
        if (!tab.remote) continue;
        auto said = tab.remote->takeNews();
        takeLook(tab);
        bool popup = false;
        for (ZepraBrowser::PageNews& news : said) {
            shown = shown || shows(tab.id, news);
            const bool blocked = std::holds_alternative<ZepraBrowser::PagePopupBlocked>(news);
            if (blocked && std::exchange(popup, true)) continue;   // (a page may ask for hundreds)
            const auto* to = std::get_if<PageNavigation>(&news);
            all.push_back({tab.id, tab.remote.get(), std::move(news), blocked || (to && to->where == PM::NavigateWhere::NewTab)});
        }
    }
    std::stable_partition(all.begin(), all.end(), [](const From& from) { return !from.last; });
    for (From& from : all) {
        Tab* tab = tabById(from.tab);
        if (!tab || tab->remote.get() != from.page) continue;   // its page is another one by now
        std::visit([tab](auto& news) { act(*tab, news); }, from.news);
    }
    if (shown) NXRender::requestFrame();
}

/// In every round of the main loop, nested ones too
static void loopRound() {
    static bool locked = false;
    if (const bool now = accountLocked(); now != locked) g_host->setLocked(locked = now);
    g_host->runMainThreadCalls();
    // Not under a page's dialog or a paused script: the page in front is in the middle of something
    static bool running = false;
    if (running || g_frame || jsDialogModalRunning() || pageScriptPaused()) return;
    running = true;
    takeNews();
    running = false;
}

static void startHost() {
    ZepraBrowser::PageHostWiring wiring;
    wiring.fetch = [](FrameToken token, const Broker::PageRequest& request, int pageId, std::string* reason) {
        return brokerFetch(token, request, pageId, reason);
    };
    wiring.document = [](const Broker::FrameRecord& asker, FrameToken around, int pageId,
                         const Broker::DocumentRequest& request, const std::function<bool()>& wanted) {
        return brokerDocument(asker, around, pageId, request, wanted);
    };
    wiring.post = [](ZepraBrowser::PagePool pool, const std::string& host, uint8_t priority, std::function<void()> job) {
        using Priority = ZepraBrowser::FetchPool::Priority;
        (pool == ZepraBrowser::PagePool::Frame ? framePool() : fetchPool())
            .post(host, static_cast<Priority>(std::min<uint8_t>(priority, 2)), std::move(job));
    };
    wiring.wake = [](bool frame) {
        if (frame) NXRender::wake();
        NXRender::wakeLoop();
    };
#ifdef ZEPRA_PAGE_PROCESS
    std::vector<std::string> environment = NXRender::OffscreenContext::sandboxEnvironment();
    environment.push_back("TZ=" + Zepra::IntlCore::hostTimeZone());
    wiring.launch = ZepraBrowser::pageLauncher(std::move(environment));
#endif
    wiring.newPageId = [](int tabId) {
        const int id = g_nextTabId++;
        std::lock_guard<std::mutex> lock(g_frameTabsMutex);
        g_frameTabs[id] = tabId;
        return id;
    };
    wiring.forgetPageId = [](int pageId) { forgetFrameTab(pageId); };
    wiring.upload = [](uint32_t texture, int width, int height, const uint8_t* pixels) -> uint32_t {
        if (!texture) return g_nxGpu.createTexture(width, height, pixels);
        g_nxGpu.updateTexture(texture, width, height, pixels);
        return texture;
    };
    wiring.dropTexture = [](uint32_t texture) { g_nxGpu.destroyTexture(texture); };
    wiring.frames = &frameRegistry();
    wiring.cookies = &cookieBroker();
    wiring.storage = &storageBroker();
    g_host = std::make_unique<PageHost>(std::move(wiring));
    NXRender::setLoopCallback(&loopRound);
}

/// Before the window goes: the pages have textures
static void stopHost() {
    if (!g_host) return;
    NXRender::setLoopCallback(nullptr);
    for (Tab& tab : g_tabs) {
        tab.remote.reset();
        tab.coming.reset();
    }
    g_host.reset();
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------

static uint8_t modifierBits(const NXRender::Modifiers& mods) {
    return (uint8_t)((mods.shift ? PM::kShift : 0) | (mods.ctrl ? PM::kCtrl : 0) | (mods.alt ? PM::kAlt : 0) |
                     (mods.meta ? PM::kMeta : 0));
}

/// Nothing of the browser's own is between the pointer and the page
static bool pointerOverPage(float x, float y) {
    return y > chromeBottom() && x >= getSidebarOffset() && !g_devTools.contains(x, y) && !tabOverviewOpen() &&
           !g_contextMenu.visible && !Glass::overPanel(x, y) && !(panelOpen() && x < panelX() + kPanelWidth);
}

static void send(RemotePage& page, PM::InputEvent event, float x, float y, const NXRender::Modifiers& mods) {
    event.x = x - getSidebarOffset();
    event.y = y - pageTop();
    event.modifiers = modifierBits(mods);
    event.pressed = g_pressedOn == &page && g_pressedButtons != 0;
    // (what was just clicked or closed counts already)
    if (const Tab* tab = front()) tell(page, shownUrl(*tab));
    page.input(std::move(event));
}

} // namespace RemoteTabs

// ============================================================================
// For the rest of the browser
// ============================================================================

static bool isolating() { return !inPageProcess() && ZepraBrowser::siteIsolationAsked(); }

static bool pageIsElsewhere(const Tab& tab) { return tab.remote || !tab.notShown.empty(); }

static bool frontPageIsElsewhere() {
    if (!isolating()) return false;
    const Tab* tab = RemoteTabs::front();
    return tab && pageIsElsewhere(*tab);
}

static bool tabHasPage(const Tab& tab) { return tab.document || pageIsElsewhere(tab); }

/// The tab shows a page of this process from now on, or none
static void dropRemotePage(Tab& tab) {
    if (RemoteTabs::g_host) RemoteTabs::drop(tab);
}

/// The navigation under way is given up, or another one starts
static void dropComingPage(Tab& tab) { tab.coming.reset(); }

static void forgetRemoteTab(int tabId) {
    if (RemoteTabs::g_host) RemoteTabs::g_host->forgetTab(tabId);
}

/// A request for the next document of the tab in front begins: so does its process
static void startRemotePage(Tab& tab, const std::string& url) {
    if (!RemoteTabs::g_host || !ZepraBrowser::Security::isHttpScheme(url)) return;
    if (!tab.coming) tab.coming = RemoteTabs::g_host->start(tab.id);
    RemoteTabs::tell(*tab.coming, url);
}

static bool refusedAddress(const std::string& url) {
    return isolating() && documentSourceOf(url) == DocumentSource::Site && !ZepraBrowser::Security::isHttpScheme(url);
}

static void showSiteDocument(PageLoadResult& result) {
    Tab* tab = RemoteTabs::front();
    if (!tab || !RemoteTabs::g_host) return;
    if (refusedAddress(result.url)) RemoteTabs::refuse(*tab, result.url, "Zepra cannot show addresses of this kind yet.");
    else RemoteTabs::commit(*tab, result);
}

/// The page in the tab in front goes to the back
static void hideRemotePage() {
    if (!isolating()) return;
    Tab* tab = RemoteTabs::front();
    if (tab && tab->remote) RemoteTabs::hide(*tab->remote);
    RemoteTabs::g_pressedOn = nullptr;
    RemoteTabs::g_pressedButtons = 0;
}

/// The account was locked just now: nothing a page still asks for is done
static void lockRemotePages() {
    if (!RemoteTabs::g_host) return;
    RemoteTabs::g_host->setLocked(true);
    hideRemotePage();
}

/// Once a frame
static void tellRemotePage() {
    if (!isolating()) return;
    if (Tab* tab = RemoteTabs::front(); tab && tab->remote) RemoteTabs::tell(*tab->remote, shownUrl(*tab));
}

static void showRemoteEntry(Tab& tab, const PageEntry& entry) {
    if (!tab.remote) return;
    RemoteTabs::showAddress(tab, entry.record.url);
    tab.remote->showEntry(entry.record.url, entry.record.state, entry.record.manualScroll, entry.scrollY,
                          (uint32_t)std::max(1, historyLength(tab.id)));
}

/// A script that leaves its page with history.go() makes a process start, as one that follows a link does
static bool scriptMayLeavePage(const Tab& tab, bool byUser) {
    if (!ZepraBrowser::UA::allowScriptNavigation(tab.id)) return false;
    return byUser || !tab.remote || RemoteTabs::g_host->mayStartPage(tab.id);
}

static bool remotePageLoads(const Tab& tab) {
    return tab.remote && RemoteTabs::works(*tab.remote) && tab.remote->look().loading;
}

// -- Its picture -----------------------------------------------------------------

/// False: the tab in front has a page of this process
static bool paintRemotePage(float x, float y, float w, float h) {
    if (!frontPageIsElsewhere()) return false;
    g_linkHitBoxes.clear();
    g_hoverUrl.clear();
    g_currentCursorIsHand = g_cursorIsPointer = false;
    gfx::rect(x, y, w, h, 0xFFFFFF);
    const Tab* tab = RemoteTabs::front();
    if (!tab->remote || !RemoteTabs::works(*tab->remote)) return true;
    // (of another size for a moment while the window changes: stretched)
    if (const uint32_t picture = tab->remote->picture()) gfx::texture(x, y, w, h, picture);
    return true;
}

/// In place of a page that cannot be shown. It has a button: call it while the browser's own bars are drawn.
static void renderPageFailure() {
    if (!frontPageIsElsewhere()) return;
    const Tab* tab = RemoteTabs::front();
    if (tab->remote && RemoteTabs::works(*tab->remote)) return;
    const float w = std::min(560.0f, g_width - getSidebarOffset() - 48);
    const float x = getSidebarOffset() + std::max(24.0f, (g_width - getSidebarOffset() - w) / 2);
    float y = pageTop() + std::max(48.0f, contentAreaHeight() * 0.28f);
    text("This page could not be shown", x, y, PanelColor::text, 22.0f);
    text(fitText(tab->remote ? tab->remote->failureText() : tab->notShown, w, 14.0f), x, y += 32, PanelColor::sub, 14.0f);
    if (tab->remote && !tab->remote->failureDetail().empty())
        text(fitText("Reason: " + tab->remote->failureDetail(), w, 12.0f), x, y += 24, PanelColor::sub, 12.0f);
    panelTextButton(x, y + 20, "Try again", [] { reload(false); }, true);
}

static std::optional<uint32_t> remotePageTint() {
    const Tab* tab = isolating() ? RemoteTabs::front() : nullptr;
    return tab && tab->remote ? tab->remote->look().tint : std::nullopt;
}

static bool overRemoteLink() {
    ZepraBrowser::RemotePage* page = isolating() ? RemoteTabs::pageForInput() : nullptr;
    return page && RemoteTabs::pointerOverPage(g_mouseX, g_mouseY) && page->look().overLink;
}

// -- Input. Each is true when the page in front is not of this process --------------

static bool remotePress(float x, float y, NXRender::MouseButton button, const NXRender::Modifiers& mods) {
    using namespace RemoteTabs;
    if (!frontPageIsElsewhere()) return false;
    RemotePage* page = pageForInput();
    if (!page || !pointerOverPage(x, y)) return true;
    PM::InputEvent event;
    event.kind = PM::InputKind::Down;
    event.button = (uint8_t)button;
    event.over = true;
    if (button != NXRender::MouseButton::Right) {   // (its release goes to nobody)
        g_pressedOn = page;
        g_pressedButtons |= 1u << (unsigned)button;
    }
    send(*page, std::move(event), x, y, mods);
    return true;
}

static bool remoteRelease(float x, float y, NXRender::MouseButton button, const NXRender::Modifiers& mods) {
    using namespace RemoteTabs;
    if (!frontPageIsElsewhere()) return false;
    RemotePage* page = pageForInput();
    const uint32_t bit = 1u << (unsigned)button;
    if (!page || page != g_pressedOn || !(g_pressedButtons & bit)) return true;
    g_pressedButtons &= ~bit;
    PM::InputEvent event;
    event.kind = PM::InputKind::Up;
    event.button = (uint8_t)button;
    event.over = pointerOverPage(x, y);
    send(*page, std::move(event), x, y, mods);
    if (!g_pressedButtons) g_pressedOn = nullptr;
    return true;
}

static bool remoteMove(float x, float y, const NXRender::Modifiers& mods) {
    using namespace RemoteTabs;
    if (!frontPageIsElsewhere()) return false;
    RemotePage* page = pageForInput();
    if (!page) return true;
    const bool drag = page == g_pressedOn, over = pointerOverPage(x, y) && (drag || !g_mouseDown);
    if (over || drag || g_wasOver) {
        PM::InputEvent event;
        event.over = over;
        send(*page, std::move(event), x, y, mods);
    }
    g_wasOver = over;
    return true;
}

static bool remoteWheel(float x, float y, float delta, const NXRender::Modifiers& mods) {
    using namespace RemoteTabs;
    if (!frontPageIsElsewhere()) return false;
    RemotePage* page = pageForInput();
    if (!page || !pointerOverPage(x, y)) return true;
    PM::InputEvent event;
    event.kind = PM::InputKind::Wheel;
    event.wheel = delta;
    event.over = true;
    send(*page, std::move(event), x, y, mods);
    return true;
}

/// A key while nothing of the browser's has the keyboard. False: the page
/// does not get it, the browser's shortcuts may. The page says when it did
/// nothing with one it got (PageKey).
static bool remoteKey(NXRender::KeyCode key, const std::string& text, const NXRender::Modifiers& mods, bool repeat) {
    using namespace RemoteTabs;
    using K = NXRender::KeyCode;
    ZepraBrowser::RemotePage* page = isolating() ? pageForInput() : nullptr;
    if (!page) return false;
    PM::InputEvent event;
    event.kind = key == K::Unknown ? PM::InputKind::Text : PM::InputKind::Key;
    event.key = (uint32_t)key;
    event.text = text;
    event.repeat = repeat;
    send(*page, std::move(event), g_mouseX, g_mouseY, mods);
    // The clipboard is read now, for a key the user pressed, and at no other time
    if ((key == K::V && (mods.ctrl || mods.meta) && !mods.alt) || (key == K::Insert && mods.shift && !mods.ctrl))
        page->edit({PM::EditKind::Paste, ZepraBrowser::Clipboard::instance().paste()});
    return true;
}

static void remoteKeyUp(NXRender::KeyCode key, const NXRender::Modifiers& mods) {
    using namespace RemoteTabs;
    RemotePage* page = pageForInput();
    if (!page) return;
    PM::InputEvent event;
    event.kind = PM::InputKind::KeyUp;
    event.key = (uint32_t)key;
    send(*page, std::move(event), g_mouseX, g_mouseY, mods);
}

/// Copy, Cut, Paste and Select all of the browser's own shortcuts
static bool remoteEdit(Zepra::PageProcess::EditKind kind, std::string text) {
    if (!frontPageIsElsewhere()) return false;
    if (auto* page = RemoteTabs::pageForInput()) page->edit({kind, std::move(text)});
    return true;
}
