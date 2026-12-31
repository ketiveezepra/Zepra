/**
 * @file zepra_browser.cpp
 * @brief ZepraBrowser - Native Browser with Custom Rendering Engine
 * 
 * Architecture:
 *   - NXRender: Platform-independent graphics (replaces X11/SDL)
 *   - WebCore: DOM, CSS, JavaScript engine (optional, USE_WEBCORE)
 *   - NXHTTP: Native HTTP networking with TLS
 *   - DevTools: Built-in developer tools (Network, Console, Elements)
 * 
 * For maintainers: Imports are organized into 7 sections below.
 * To build your own browser from this engine, see docs/ARCHITECTURE.md
 * 
 * @copyright (c) 2024-2025 KetiveeAI
 */

// ===========================================================================
// SECTION 1: C++ STANDARD LIBRARY
// Group: Core language features, containers, I/O, threading
// ===========================================================================
#include <algorithm>
#include <cctype>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <cstring>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <future>
#include <map>
#include <unordered_set>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>
#include "browser/user_agent.hpp"
#include "browser/data_url.hpp"
#include "platform/platform_compat.h"
#include <csignal>
#if defined(__linux__)
#include <execinfo.h>
#endif

// ===========================================================================
// SECTION 2: NXRENDER - Platform Graphics Abstraction
// Group: Rendering primitives, text, SVG, colors
// Docs: See source/nxrender/GEMINI.md
// ===========================================================================
#include <nxgfx/color.h>
#include <nxgfx/context.h>
#include <nxgfx/primitives.h>
#include <nxgfx/text.h>
#include <platform/display_info.h>
#include "nxrender_cpp.h"
#if defined(__linux__)
#include "platform/linux_offscreen_platform.h"
#endif
#include "nxfont.h"
#include "reox_nxrender_bridge.h"
#include "../nxrender-cpp/nxpdf/nx_pdf.h"

// ===========================================================================
// SECTION 3: WEBCORE - Optional DOM/CSS/JavaScript Engine
// Enable with: -DUSE_WEBCORE=ON
// Note: Must come before any X11 headers (None macro conflict)
// ===========================================================================
#ifdef USE_WEBCORE
#include "html_parser.hpp"
#include "browser/style_change_log.hpp"
#include "browser/dom.hpp"
#include "css/css_engine.hpp"
#include "css/css_animations.hpp"
#include "css/css_value_text.hpp"
#include "rendering/web_font_loader.hpp"
#include "core/inflate.hpp"
#include "core/brotli.hpp"
#include "rendering/web_font_decoder.hpp"
#include "css/ua_stylesheet.h"
#include "css/media_query.hpp"
#include "html/responsive_image.hpp"
#include "scripting/script_context.hpp"
#include "scripting/main_thread_wake.hpp"
#include "scripting/eventsource_bindings.hpp"
#include "scripting/websocket_bindings.hpp"
#include "scripting/canvas_bindings.hpp"
#include "scripting/media_bindings.hpp"
#include "nxmedia/media_element.h"
#include "../UI/browser/media_controls.hpp"
#include "scripting/dom_bindings.hpp"
#include "scripting/web_storage.hpp"
#include "nxmedia/media_element.h"
#include "networking/cookie_manager.hpp"
#include "networking/site.hpp"
#include "dom/form_controls.hpp"
#include "page_keys.hpp"
#include "select_popup.hpp"
#include "load_trace.hpp"
#include "fetch_pool.hpp"
#include "page_styles.hpp"
#include "media_environment.hpp"
#include "user_data.hpp"
#include "appearance.hpp"
#include "packs.hpp"
#include "recovery_mode.hpp"
#include "crash_log.hpp"
#include "downloads.hpp"
#include "download_fetch.hpp"
#include "updater.hpp"
#include "account.hpp"
#include "local_accounts.hpp"
#include "page_find.hpp"
#include "address_field.hpp"
#include "address_suggest.hpp"
#include "shortcuts.hpp"
#include "user_activation.hpp"
#include "js_dialogs.hpp"
#include "context_menu_builder.hpp"
#include "remote_page.hpp"
#ifdef ZEPRA_PAGE_PROCESS   // (for remote_tabs.hpp; before any X11 header too)
#include "builtins/intl_datetime.hpp"
#include "page_ends.hpp"
#include "platform/linux_offscreen.h"
#endif
#include "favicons.hpp"
#include "text_fit.hpp"
#include "page_selection.hpp"
#include "site_info.hpp"
#include "version.h"
#include "zepra_log.hpp"
#include "frame_scheduler.hpp"
#include "http_cache_glue.hpp"
#include "security_policy.hpp"
#include "frame_policy.hpp"
#include "broker/cookie_broker.hpp"
#include "broker/document_broker.hpp"
#include "broker/frame_registry.hpp"
#include "broker/idb_broker.hpp"
#include "broker/net_broker.hpp"
#include "broker/platform_broker.hpp"
#include "broker/storage_broker.hpp"
#include "broker/storage_key.hpp"
#include "broker/stream_broker.hpp"
#include "joint_history.hpp"
#include "scripting/frame_host.hpp"
#include "hsts_store.hpp"
#include "idn.hpp"
#include "nxgfx/canvas2d/canvas_context.h"
#include "nxgfx/webgl/webgl_context.h"
#ifdef ZEPRA_PAGE_PROCESS
#include "page_client.hpp"
#include "page_start.hpp"
#include "shared_memory.hpp"
#endif
using namespace Zepra::WebCore;

extern "C" {
    int webcore_init();
    int webcore_load_html(const char* html, const char* url);
    const char* webcore_get_title();
    int webcore_exec_js(const char* script);
    void webcore_shutdown();
}
#endif

// ===========================================================================
// SECTION 4: NETWORKING - HTTP Client, TLS, Network Monitoring
// Group: All network I/O, request/response handling
// ===========================================================================
#include "nxhttp.h"
#include "http_client.hpp"
#include "browser/network_recorder.hpp"
#include "browser/network_recorder_http.hpp"
#include "network_monitor.h"

// ===========================================================================
// SECTION 5: BROWSER CORE COMPONENTS
// Group: Layout, navigation, tab suspension, input handling
// Location: src/browser/
// ===========================================================================
#include "browser/layout_engine.h"
#include "browser/layout_geometry.h"
#include "tab_unload.hpp"
#include "tab_audio.hpp"
#include "session_store.hpp"
#include "browser/mouse_handler.h"
#include "browser/lazy_image_loader.h"
#include "browser/svg_raster.h"
#include "browser/gradient_raster.h"
#include "browser/blend_modes.h"
#include "browser/box_shadow.h"
#include "browser/css_filter.h"
#include "browser/clipboard.h"
#include "browser/css_utils.h"
#include "devtools/devtools_panel.hpp"

// Import CSS utilities (avoid Tab namespace collision)
using ZepraBrowser::cssColorToRGB;
using ZepraBrowser::polyfillCSSShorthands;
using ZepraBrowser::extractStylesFromRawHTML;
using ZepraBrowser::stripOuterTags;

// ===========================================================================
// SECTION 6: UI COMPONENTS
// Group: Tab manager, DevTools panel, WebView, Start page, Error pages
// ===========================================================================
#include "browser/tab_manager.h"
#include "browser/start_page.h"
#include "browser/error_pages.h"
#include "browser/svg_extract.h"
#include "browser/svg_inline.hpp"
#include "panels/zepra_webview_panel.h"

// ===========================================================================
// SECTION 7: ENGINE SERVICES
// Group: Download manager, base utilities, image loading
// ===========================================================================
#include "engine/download_manager.h"
#include "nxbase.h"

#include "stb_image.h"

// ===========================================================================
// CONFIGURATION
// ===========================================================================
#ifndef RESOURCE_PATH
#  if ZEPRA_OS_WINDOWS
#    define RESOURCE_PATH "resources"
#  else
#    define RESOURCE_PATH "resources"
#  endif
#endif


// ============================================================================
// GLOBALS
// ============================================================================

// Platform globals managed by NXRender
// // X11 Global stub for legacy font compatibility (if needed)
// static void* g_display = nullptr; // Reserved for X11 cursor API
// static Window g_window;
// static GLXContext g_glContext;
// static Atom g_wmDeleteMessage;
static bool g_running = true;
int g_width = 1920;
int g_height = 1080;
static float g_mouseX = 0, g_mouseY = 0;

// Page zoom. The page is laid out, painted and hit-tested in CSS pixels
// around the content area's top left (x, y); the drawing callbacks turn those
// into window pixels, and the mouse handlers turn the pointer into them.
struct PageView {
    float zoom = 1, x = 0, y = 0;
    float toWindowX(float px) const { return x + (px - x) * zoom; }
    float toWindowY(float py) const { return y + (py - y) * zoom; }
    float toPageX(float wx) const { return x + (wx - x) / zoom; }
    float toPageY(float wy) const { return y + (wy - y) / zoom; }
};
static PageView g_pageView;
static bool g_clampScroll = false;      // the page may now be shorter than its scroll position
static bool g_pageFullscreen = false;   // F11: the page has the whole window
static bool g_topBarRevealed = false;   // ...and the top bar is shown over it

// Forward Declarations
/// The body of a POST navigation (a form with method="post")
struct NavigationPost {
    std::string body;
    std::string contentType;
};
/// `initiator`: the URL of the page whose link, form or script asks; empty for the user
void onNavigate(const std::string& input, const NavigationPost* post = nullptr, const std::string& initiator = {});
/// A navigation a page asked for (link, form, location.href): `absUrl` is
/// already resolved; never treated as typed text, and refused for local and
/// internal schemes from web pages (see Security::pageMayLoad)
void navigateFromPage(const std::string& absUrl, const std::string& initiator, const NavigationPost* post = nullptr);
static bool g_mouseDown = false;

// X11 cursors
// Cursors managed by platform (TODO: Expose cursor API in NXRender)
// static Cursor g_cursorArrow;
// static Cursor g_cursorHand;
static bool g_currentCursorIsHand = false;

// Hover URL (shown at bottom when hovering over a link)
static std::string g_hoverUrl = "";
// The page shown, for the crash log: a copy the signal handler may read
// (never a pointer into a std::string that may be reallocated)
static char g_crashUrl[2048] = {0};
static std::string g_crashUrlFor;
static void noteCrashUrl(const std::string& url) {
    if (url == g_crashUrlFor) return;
    g_crashUrlFor = url;
    size_t n = std::min(url.size(), sizeof(g_crashUrl) - 1);
    while (n > 0 && n < url.size() && (static_cast<unsigned char>(url[n]) & 0xC0) == 0x80) --n;   // whole characters
    std::memcpy(g_crashUrl, url.data(), n);
    g_crashUrl[n] = '\0';
}

// Resources: browser icons, by file name (SVG text; drawn through the SVG
// texture cache). Read from <resources>/icons on first use; a missing one is
// remembered as "" (warned about once) so it is not looked for every frame.
static std::unordered_map<std::string, std::string> g_icons;

static const std::string& iconSource(const std::string& name) {
    auto it = g_icons.find(name);
    if (it != g_icons.end()) return it->second;
    std::string svgText;
    // Plain file names only: an icon name never leaves the icons folder
    const bool plainName = !name.empty() && name.find('/') == std::string::npos &&
                           name.find('\\') == std::string::npos && name.find("..") == std::string::npos;
    if (plainName) {
        std::ifstream file(std::string(RESOURCE_PATH) + "/icons/" + name, std::ios::binary);
        if (file) {
            std::stringstream text;
            text << file.rdbuf();
            svgText = text.str();
            if (svgText.size() > (1u << 20)) svgText.clear();   // not an icon
        }
    }
    if (svgText.empty()) std::cerr << "[Icons] missing icon: " << name << " (in " << RESOURCE_PATH << "/icons)" << std::endl;
    return g_icons.emplace(name, std::move(svgText)).first->second;
}

// ============================================================================
// THEME (from app.rx)
// ============================================================================

struct Theme {
    uint32_t bg_primary    = 0x0D1117;
    uint32_t bg_secondary  = 0x161B22;
    uint32_t bg_tertiary   = 0x21262D;
    uint32_t bg_elevated   = 0x30363D;
    uint32_t text_primary  = 0xF0F6FC;
    uint32_t text_secondary = 0x8B949E;
    uint32_t text_placeholder = 0x6E7681;
    uint32_t accent        = 0x58A6FF;
    uint32_t success       = 0x3FB950;
    uint32_t border        = 0x30363D;
    uint32_t gradient_start = 0xE8B4D8;
    uint32_t gradient_end   = 0xA8A0F5;
};
static Theme g_theme;

#define R(c) ((c >> 16) & 0xFF)
#define G(c) ((c >> 8) & 0xFF)
#define B(c) (c & 0xFF)

// ============================================================================
// TAB MODEL (from app.rx)
// ============================================================================

// Note: zepra::TabManager from ui/tab_manager.h is included above (Section 6)
// The inline struct Tab below is used for backward compatibility


// ============================================================================
// Per-tab network monitors
// ============================================================================
// Loader threads (images, fetch, the document fetch) record into a tab's
// monitor while the UI thread draws it and tabs open and close, so the
// monitors live in this registry behind a mutex rather than in the Tab
// (g_tabs reallocates), and a thread holds a shared_ptr while it records.
static std::mutex g_tabMonitorsMutex;
// (never destroyed: such a thread may still be there while the browser exits)
static auto& g_tabMonitors = *new std::unordered_map<int, std::shared_ptr<zepra::NetworkMonitor>>();

static std::shared_ptr<zepra::NetworkMonitor> monitorForTab(int tabId) {
    std::lock_guard<std::mutex> lock(g_tabMonitorsMutex);
    auto& monitor = g_tabMonitors[tabId];
    if (!monitor) monitor = std::make_shared<zepra::NetworkMonitor>();
    return monitor;
}

static void dropTabMonitor(int tabId) {
    std::lock_guard<std::mutex> lock(g_tabMonitorsMutex);
    g_tabMonitors.erase(tabId);  // a recording thread's shared_ptr keeps it until it is done
}

struct PageLoadResult;

struct FrameDocumentSource;   // page_frames.hpp
/// An entry of a page's session history (UI/browser/page_history.hpp)
struct PageEntry {
    Zepra::WebCore::HistoryRecord record;
    std::string title;   ///< of a tab's page, as it was when the entry was left
    float scrollY = 0;
    /// The document it is of: equal for those one document made. Null for a
    /// tab's page, whose entries go with it.
    std::shared_ptr<FrameDocumentSource> document;
    uint64_t id = 0;
};
struct PageEntries {
    std::vector<PageEntry> entries = std::vector<PageEntry>(1);
    size_t index = 0;
    PageEntry& current() { return entries[index]; }
    const PageEntry& current() const { return entries[index]; }
};

struct Tab {
    int id = 0;
    std::string title;
    std::string url;
    bool isLoading = false;
    bool isStart = true;
    
    // Per-tab content (layout rebuilt on tab switch)
    std::string loadError;
    float scrollY = 0;  // Scroll position per tab

    // The navigation under way: a newer one (or stopLoading) bumps the id and
    // flips the old token, so a late result is dropped
    uint64_t navigationId = 0;
    std::shared_ptr<std::atomic<bool>> loadCancel;
    int securityState = 0;    // Security::SecurityState of the page shown (the lock icon)
    bool showingErrorPage = false;  // the page is the browser's error page for `url`
    bool keepScrollOnCommit = false;  // a reload: the next page committed keeps scrollY
    // The navigation under way was a page's own, with no click or key from
    // the user: a file it turns out to be is not saved until the user allows it
    bool navigationGestureless = false;
    // The page that started it is sandboxed without allow-downloads
    bool navigationMayNotDownload = false;
    
    // Deferred loading (for background tabs)
    bool pendingLoad = false;       // True if tab was created but not loaded
    std::string pendingUrl;         // URL to load when tab becomes active
    std::string pendingInitiator;   // the page that asked for pendingUrl ("": the user, the browser)
    // A page that finished loading while the tab was in the background: it
    // is shown from these bytes when the tab is selected (no second fetch)
    std::shared_ptr<PageLoadResult> parked;

    // Session history: the pages Back and Forward go to
    // (url, title and scroll position of each page; the nearest at the back)
    std::vector<ZepraBrowser::UserData::SessionPage> backStack;
    std::vector<ZepraBrowser::UserData::SessionPage> forwardStack;
    // Between those two: the steps the page shown and its frames made
    // (pushState, fragments, documents in frames), and the page's own entries
    ZepraBrowser::JointHistory joint;
    PageEntries history;
    // The page shown while a navigation is under way (`url` is where that goes),
    // and what it does to the stacks once its page is there. One that is stopped,
    // or turns out to be a download, leaves them as they are.
    std::string previousUrl;
    std::string previousTitle;
    std::string untitledVisit;   // in the history, but without the title that its page will say (remote_tabs.hpp)
    ZepraBrowser::PageMove pendingMove;
    
    // Per-tab console log: entries with their formatted values (DevTools expands them)
    // (behind a pointer: the panel holds it while a script it ran is paused, and tabs move)
    std::unique_ptr<std::vector<Zepra::WebCore::ConsoleMessage>> consoleLog =
        std::make_unique<std::vector<Zepra::WebCore::ConsoleMessage>>();
    
    // Per-tab DOM/CSS/Layout isolation
    std::unique_ptr<DOMDocument> document;
    std::unique_ptr<CSSEngine> cssEngine;
    std::unique_ptr<ZepraBrowser::LayoutBox> layoutRoot;
    std::unique_ptr<ScriptContext> scriptContext;  // paused while the tab is in the background
    bool changedInBackground = false; // its scripts ran there (picture-in-picture): lay out again when shown
    bool pinned = false;              // kept small at the start of the strip (tab_strip.hpp)
    bool muted = false;               // the user muted the tab: its pages play silently (tab_media.hpp)
    bool hasRenderedContent = false;  // true if tab has been through parseWithWebCore

    // Unloading in the background (unloadIdleTabs)
    double leftAtMs = 0;         // when the tab was last the active one (steadyMs)
    bool fromPost = false;       // the page answers the user's form: its URL alone is another page
    bool userActed = false;      // the user clicked or typed in the page, or in one that led to it (see noteWhoActs)
    bool nextFromPost = false, nextUserActed = false;   // the same of the page on its way
    std::string loadedFrom;      // the address the page came from (history.replaceState changes the one shown)
    bool keptNoted = false;      // the log says why the tab keeps its page
    bool pageTookTyping = false; // the page handled typed keys itself (an editor of its own)
    // With ZEPRA_SITE_ISOLATION=1 (remote_tabs.hpp)
    std::unique_ptr<ZepraBrowser::RemotePage> remote;   // the page shown, in a process of its own...
    std::unique_ptr<ZepraBrowser::RemotePage> coming;   // ...and the one the navigation under way is for
    std::string notShown;                               // why there is neither that nor a page here
    /// What an unloaded page gets back when its URL is loaded again
    struct Unloaded {
        std::string url;
        float scrollY = 0;
    };
    std::optional<Unloaded> unloaded;
    float scrollTo = 0;          // scroll here once the page is tall enough...
    float scrollFrom = 0;        // ...unless it has moved from here
    double scrollToUntilMs = 0;  // ...or as far as it goes by then
    
    // Default constructor
    Tab() = default;
    
    // Move constructor (unique_ptr is non-copyable)
    Tab(Tab&& other) noexcept = default;
    Tab& operator=(Tab&& other) noexcept = default;
    
    // Delete copy (unique_ptr can't be copied)
    Tab(const Tab&) = delete;
    Tab& operator=(const Tab&) = delete;
    
    // Helper to add console entry for this tab
    void logConsole(Zepra::WebCore::ConsoleMessage msg) {
        consoleLog->push_back(std::move(msg));
        if (consoleLog->size() > 500) consoleLog->erase(consoleLog->begin());
    }
    
    // The tab's network monitor (DevTools Network panel); see monitorForTab
    zepra::NetworkMonitor& getNetworkMonitor() {
        return *monitorForTab(id);
    }
    
    // Clear network log (on navigation)
    void clearNetworkLog() {
        monitorForTab(id)->clear();
    }
};


static std::vector<Tab> g_tabs;
static int g_activeTabId = 1;
static int g_nextTabId = 2;

// Forward declarations
std::string urlEncode(const std::string& str);
std::string getContentType(const std::string& path);

// The user's settings (search engine, home page, ...), saved in the profile folder
static ZepraBrowser::UserData::Settings g_settings;

// The rules of the Zepra packs that are on (packs_ui.hpp publishes them).
// Network threads read them, so they are replaced whole, never changed.
// (never destroyed: request and stream threads ask while the browser exits)
static std::mutex g_packRulesMutex;
static auto& g_packRules =
    *new std::shared_ptr<const ZepraBrowser::Packs::RuleSet>(std::make_shared<ZepraBrowser::Packs::RuleSet>());
static std::shared_ptr<const ZepraBrowser::Packs::RuleSet> packRules() {
    std::lock_guard<std::mutex> lock(g_packRulesMutex);
    return g_packRules;
}
// Files the browser's own pages use: pictures for the start screen
// (zepra://wallpaper/<name>) and the Extensions page's own (packs_ui.hpp,
// customize_panel.hpp); "" when there is none
static std::string wallpaperFile(const std::string& url);
static std::string extensionsPageFile(const std::string& href);

// Sessions: the open tabs are saved while browsing (session.tsv in the
// profile, at most every 2 s when something changed, and at exit). After a
// clean quit they are reopened at start (Settings::restoreSession); after a
// run that did not quit normally the start page offers them back, and
// zepra://restore-session reopens them.
static constexpr const char* kRestoreSessionUrl = "zepra://restore-session";
static ZepraBrowser::UserData::Session g_restoreOffer;
static bool g_restoreOfferAfterCrash = false;
static std::string g_savedSessionText;
static double g_sessionSavedAtMs = 0;

static std::string sessionPath() { return ZepraBrowser::UserData::profileDir() + "/session.tsv"; }
static std::string sessionRestorePath() { return ZepraBrowser::UserData::profileDir() + "/session-restore.tsv"; }

static double steadyMs();
/// The pages before and after the one a tab shows, or goes to (page_history.hpp)
static ZepraBrowser::PagesAround pagesAroundTab(const Tab& tab);

static ZepraBrowser::UserData::SessionTab sessionTabOf(const Tab& tab) {
    ZepraBrowser::UserData::SessionTab saved;
    saved.url = tab.pendingLoad && !tab.pendingUrl.empty() ? tab.pendingUrl : tab.url;
    saved.title = tab.title;
    saved.pinned = tab.pinned;
    // A tab that waits to load (restored, or unloaded) still goes back to its place
    saved.scrollY = tab.unloaded && tab.unloaded->url == saved.url ? tab.unloaded->scrollY : tab.scrollY;
    const ZepraBrowser::PagesAround around = pagesAroundTab(tab);
    saved.back = ZepraBrowser::SessionStore::trimStack(around.back);
    saved.forward = ZepraBrowser::SessionStore::trimStack(around.forward);
    return saved;
}

static void saveSession(bool cleanExit, bool force) {
    // Recovery mode keeps no session to restore (RELEASE-HOOK recovery)
    if (!ZepraBrowser::Recovery::sessionRestoreAllowed()) return;
    ZepraBrowser::UserData::Session session;
    session.cleanExit = cleanExit;
    session.windowWidth = g_width;
    session.windowHeight = g_height;
    for (const Tab& tab : g_tabs) {
        if (tab.id == g_activeTabId) session.activeIndex = session.tabs.size();
        session.tabs.push_back(sessionTabOf(tab));
    }
    std::string text = session.serialize();
    if (!force && (text == g_savedSessionText || steadyMs() - g_sessionSavedAtMs < 2000)) return;
    if (ZepraBrowser::UserData::writeFileAtomic(sessionPath(), text)) g_savedSessionText = std::move(text);
    g_sessionSavedAtMs = steadyMs();
}

// Search URL for a query on the chosen search engine
std::string getSearchUrl(const std::string& query) {
    using namespace ZepraBrowser::UserData;
    return buildSearchUrl(searchEngineById(g_settings.searchEngine), query);
}

// ============================================================================
// BROWSER STATE
// ============================================================================

static std::string g_currentUrl = "";  // Empty = start with new tab page (zepra://start)
static std::string g_displayUrl = "";            // Clean URL for display
static std::string g_searchQuery = "";           // Search box input buffer
static std::string g_addressInput = "";          // Address bar input buffer
static bool g_sidebarVisible = false;
static bool g_addressFocused = false;
// The whole address is selected (just focused): typing or pasting replaces it
static bool g_searchFocused = false;

// Page content state
static std::string g_pageContent = "";           // Loaded page HTML/content
static std::string g_pageTitle = "New Tab";      // Page title
static bool g_isLoading = false;                 // Loading indicator
static std::string g_loadError = "";             // Error message

static bool g_uiHoverHand = false;                // UI element hover (buttons, tabs, links)

// Docked developer tools (F12): source/integration/devtools/
static ZepraBrowser::DevTools::DevToolsPanel g_devTools;

// The pop-up menu: context menus and the app menu (browser_menus.hpp draws it)
static ZepraBrowser::ContextMenu g_contextMenu;

// Tab suspender (multi-level: ACTIVE → SLEEP → LIGHT_SLEEP → DEEP_SLEEP)

// Downloads (source/integration/downloads.cpp)
static ZepraBrowser::Downloads::Manager g_downloads;

// Focus state
using ZepraBrowser::LayoutBox;
static LayoutBox* g_focusedBox = nullptr;
static void markFocusedTextField();
static void placeCaretAt(float mx, float my);
static void forgetMediaOfPage();
// The focus the current styles were computed with (:focus restyles on change)
static DOMElement* g_styledFocus = nullptr;
// A form submission waiting for the end of the script task that made it
static struct PendingSubmission {
    std::string url;
    bool newTab = false;
    int tabId = -1;
    bool isPost = false;
    NavigationPost post;
    std::string initiator;   // the page the form is on
    bool replace = false;    // no new history entry
    bool byFrame = false;    // the form is in a frame of the tab
} g_pendingSubmission;
// The new tabs asked for in that task: each opens, whatever the page itself does
static std::vector<PendingSubmission> g_pendingNewTabs;
static void submitLater(PendingSubmission submission) {
    if (submission.newTab) g_pendingNewTabs.push_back(std::move(submission));
    else g_pendingSubmission = std::move(submission);
}
// A location.href/assign/replace/reload waiting for the end of the script task
static struct PendingScriptNavigation {
    std::string url;
    int tabId = -1;
    std::string initiator;   // the page the script is on
    bool replace = false;    // no new history entry
} g_pendingScriptNavigation;
// A mailto:/tel: link waiting for the user to allow opening another app
static std::string g_externalLinkPrompt;
static void paintExternalLinkPrompt();
static bool handleExternalLinkPromptClick(float mx, float my);
// What pages ask of the user: dialogs, pop-ups, downloads (UI/browser/page_dialogs.hpp)
/// (`pageId`: the page's own id, which user activation goes by: the tab's or a frame's)
static void installPageDialogs(Zepra::WebCore::ScriptContext& scripts, int tabId, const std::string& pageUrl, int pageId);
static void pageAskingTabChanged(int tabId, bool closed);
static void installPageMedia(Zepra::WebCore::ScriptContext& scripts, int tabId, const std::string& pageUrl, int pageId);   // tab_media.hpp
// A background tab whose page runs in the page globals for a moment
// (picture_in_picture.hpp): it is not the tab in front, whatever g_activeTabId says
static int g_backgroundTurnTabId = 0;
static bool tabInFront(int tabId);
static bool mayOpenPopup(int tabId, const std::string& pageUrl, int pageId = 0);
static void notePopupBlocked(int tabId, const std::string& url);
static void followScriptedLink(int pageId, int tabId, const std::string& href, const std::string& target,
                               const std::optional<std::string>& download);   // page_frames.hpp
static void startWindowFocus(int pageId);   // keyboard_focus.hpp
static bool confirmLeavingPage();
static void syncPageFocus();
// A script DevTools' debugger paused (UI/browser/script_debugger.hpp)
/// The page in front is the one whose script is paused
static bool pageScriptPaused();
static bool scriptPausedIn(int tabId);
/// Closing, reloading or leaving the page of a paused script: ends the script
/// and runs `action` once it has unwound. False: nothing of the tab is paused.
static bool afterPausedScript(int tabId, std::function<void()> action);
/// Breakpoints do not stop a page's scripts while one of these lives
struct NoScriptPause {
    static inline int count = 0;
    NoScriptPause() { ++count; }
    ~NoScriptPause() { --count; }
    NoScriptPause(const NoScriptPause&) = delete;
    NoScriptPause& operator=(const NoScriptPause&) = delete;
};
static void syncDebugger(Zepra::WebCore::ScriptContext* page, int tabId);
/// Opens a tab and loads `url` in it; `initiator` is the page that asked
/// (target=_blank links and forms), empty for the browser's own requests
void openNewTab(const std::string& url, const NavigationPost* post = nullptr, const std::string& initiator = "");
/// Opens a tab behind the active one (after afterTabId, else at the end) and
/// loads url in it there; returns its id (0 when the page may not open it)
int openBackgroundTab(const std::string& url, const std::string& initiator = "", int afterTabId = 0);

// Loading commands (defined with the tab handlers)
void stopLoading();
/// Loads the current page again in place (no new history entry). A normal
/// reload keeps the scroll position and may use the HTTP cache; with
/// `bypassCache` (hard reload) every request of the page skips it.
void reload(bool bypassCache);
/// The active load's progress in the tab, 0..1, or -1 when it is not loading
double loadProgress(int tabId);
static Tab* activeTab();
/// The next page of the tab came and waits for its style sheets: the one still
/// painted is over (see parseWithWebCore)
static bool nextPageWaits(int tabId);

// Tabs whose page runs in a process of its own (UI/browser/remote_tabs.hpp)
/// ZEPRA_SITE_ISOLATION=1, and this is the browser: no document of a site is parsed here
static bool isolating();
/// The page in front, if there is one, is not of this process
static bool frontPageIsElsewhere();
/// The tab shows a page, of whichever process
static bool tabHasPage(const Tab& tab);
static void dropRemotePage(Tab& tab);
static void dropComingPage(Tab& tab);
static void forgetRemoteTab(int tabId);
static void startRemotePage(Tab& tab, const std::string& url);
/// An address that no tab shows then: data:, blob:, about:, and any other that is neither http(s) nor file
static bool refusedAddress(const std::string& url);
static void showSiteDocument(PageLoadResult& result);
static void hideRemotePage();
static void lockRemotePages();
static void tellRemotePage();
static void showRemoteEntry(Tab& tab, const PageEntry& entry);
static bool scriptMayLeavePage(const Tab& tab, bool byUser);
static bool remotePageLoads(const Tab& tab);
static bool paintRemotePage(float x, float y, float w, float h);
static void renderPageFailure();
static std::optional<uint32_t> remotePageTint();
static bool overRemoteLink();
static bool remotePress(float x, float y, NXRender::MouseButton button, const NXRender::Modifiers& mods);
static bool remoteRelease(float x, float y, NXRender::MouseButton button, const NXRender::Modifiers& mods);
static bool remoteMove(float x, float y, const NXRender::Modifiers& mods);
static bool remoteWheel(float x, float y, float delta, const NXRender::Modifiers& mods);
static bool remoteKey(NXRender::KeyCode key, const std::string& text, const NXRender::Modifiers& mods, bool repeat);
static void remoteKeyUp(NXRender::KeyCode key, const NXRender::Modifiers& mods);
static bool remoteEdit(Zepra::PageProcess::EditKind kind, std::string text = {});

// Caret blink clock, in 1/60 s ticks: the chrome's carets are lit while
// (g_cursorBlink / 30) is even. Set from the time at the start of each frame.
static int g_cursorBlink = 0;
// The page's focused text field: whether it shows a caret, and when its
// blink last restarted (an edit or a caret move keeps it lit)
static bool g_pageCaretShown = false;
static double g_pageCaretEpochMs = 0;

// WebCore state (DOM, CSS, JS)
#ifdef USE_WEBCORE
static std::unique_ptr<DOMDocument> g_document;
static std::unique_ptr<CSSEngine> g_cssEngine;
static std::unique_ptr<ScriptContext> g_scriptContext;

#if defined(__GLIBC__)
#include <malloc.h>   // malloc_trim
#endif

// Link hit boxes for click detection
struct LinkHitBox {
    float x, y, w, h;
    std::string href;
    std::string target;  // _blank = new tab, _self = same window
};
static std::vector<LinkHitBox> g_linkHitBoxes;
static bool g_cursorIsPointer = false;  // Should cursor be hand?

// ============================================================================
// ASYNC LOADING STATE
// ============================================================================
static std::mutex g_loadMutex;                   // Protects g_loadResults
static std::atomic<bool> g_asyncLoadPending{false};  // True when background load in progress
static std::atomic<bool> g_asyncLoadComplete{false}; // True when g_loadResults has entries

// A finished background page load, waiting for the main loop to apply it
struct PageLoadResult {
    int tabId = 0;          // Tab that started the load
    uint64_t navigationId = 0;  // Tab::navigationId when it started
    std::string url;        // as requested
    // Why it failed (no HTTP answer at all): the error page explains it
    ZepraBrowser::Security::ErrorKind errorKind = ZepraBrowser::Security::ErrorKind::Other;
    std::string finalUrl;   // after redirects (a POST answered with 303 lands on a GET)
    std::string title;
    std::string content;
    std::string error;
    // The answer is a file to save (attachment, or a type the browser does not show)
    bool download = false;
    std::string mimeType;
    std::string contentDisposition;
    bool replayed = false;  // a parked background-tab page, shown now (history already has it)
    ZepraBrowser::FramePolicy::ContentPolicies policies;   // what its headers say about frames
    std::vector<std::string> policyHeaders;                // the values those are from, for a page process
    std::string referrer;   // its document.referrer
    Zepra::WebCore::NavigationTiming timing;   // when its load's steps happened
};
static std::vector<PageLoadResult> g_loadResults;

// ============================================================================
// LAYOUT ENGINE (Block Formatting Context)
// ============================================================================

// Use modular LayoutEngine types
using ZepraBrowser::LayoutBox;
using ZepraBrowser::LayoutType;
// using ZepraBrowser::g_layoutRoot; // No, we allow separate root for now? Or g_layoutRoot is local here.

// Element whose boxes buildLayoutFromDOM is currently creating; addChild
// records it on each new box so hit-testing can find the DOM element.
static DOMElement* g_layoutOwner = nullptr;

// Helper to add child (using std::list for stable pointers)
float textWidth(const std::string& str, float size, const LayoutBox* style);
static float pageTextWidth(const std::string& str, float size, const LayoutBox* style);

static LayoutBox* addChild(LayoutBox* parent) {
    if (!parent) return nullptr;
    parent->children.emplace_back();
    parent->children.back().domElement = g_layoutOwner;
    // Inherited; an element's own style replaces it (applyBoxStyle)
    parent->children.back().pointerEventsNone = parent->pointerEventsNone;
    parent->children.back().visibilityHidden = parent->visibilityHidden;
    return &parent->children.back();  // Pointer stays valid with std::list
}

static std::unique_ptr<LayoutBox> g_layoutRoot;
// The canvas background (CSS Backgrounds 3 §2.11.2): the root element's
// background, or the body's when the root's is transparent. Set with the
// layout tree; white when neither has one.
static bool g_hasCanvasBg = false;
static uint32_t g_canvasBgColor = 0xFFFFFF;
static uint8_t g_canvasBgAlpha = 255;
// Box screen positions are set while painting; hit-testing waits for a paint
static bool g_layoutPainted = false;
// A press on the page waiting for its release (the click and link follow then)
struct PagePress {
    bool active = false;
    float x = 0, y = 0;
};
PagePress g_pagePress;
// A press in a text field places the caret there; dragging with the button
// held selects from that point
struct FieldDrag {
    DOMElement* field = nullptr;
    size_t anchor = 0;
};
static FieldDrag g_fieldDrag;

// ============================================================================
// FRAMES (UI/browser/page_frames.hpp)
// ============================================================================
// The page in an <iframe> has everything a tab's page has: a document, styles,
// boxes, scripts. The page globals (g_document, g_layoutRoot, g_currentUrl,
// ...) hold one page at a time, the tab's most of the time; a PageScope puts
// another one there for a while. A frame's id comes from the same counter as
// the tabs' ids, and g_activeTabId is that id while its page is in place.
struct FramePage;
static FramePage* g_frame = nullptr;   ///< whose page is in place; null: the tab's

/// Puts the page `pageId` (0: the tab's) in the page globals while it lives.
/// False when there is no such page, or when `documentId` is given and the
/// frame shows another document by now: nothing was exchanged then.
class PageScope {
public:
    explicit PageScope(int pageId, uint64_t documentId = 0);
    ~PageScope();
    PageScope(const PageScope&) = delete;
    PageScope& operator=(const PageScope&) = delete;
    explicit operator bool() const { return entered_; }
    /// The painting state kept aside; null when the page was in place already
    ZepraBrowser::NestedLayout* nested() { return nested_.get(); }

private:
    bool entered_ = false;
    FramePage* from_ = nullptr;
    FramePage* to_ = nullptr;
    uint64_t fontPage_ = 0;
    std::unique_ptr<ZepraBrowser::NestedLayout> nested_;
    std::optional<NoScriptPause> noPause_;   // DevTools' debugger shows the tab's page
};

/// The tab whose page, or a frame of whose page, is in place
static int frontTabId();
/// The tab of a page (a tab's id is its own). Safe to call from any thread.
static int tabOfPage(int pageId);
static std::string cookieInitiator(int pageId, const std::string& initiator);
/// The sandbox of a page: a frame's from its element, the pages around it and
/// its answer, a tab's from its answer's Content-Security-Policy
struct PageSandbox {
    Zepra::WebCore::FrameSandbox flags;
    ZepraBrowser::FramePolicy::SandboxLimits limits;   // what the browser alone has to know
};
/// ... of the document the page shows
static PageSandbox sandboxOf(int pageId);
/// ... of the document the tab in place is about to parse
static PageSandbox nextTabSandbox();
static void tabDocumentCommitted(int tabId, const PageSandbox& sandbox);
static bool frameHasOpaqueOrigin();
/// The sandbox of the page in place has no allow-scripts
static bool frameForbidsScripts();
/// How far the page in place is scrolled, and where its viewport starts in
/// the coordinates its boxes are painted at
static float pageScrollY();
static void setPageScrollY(float y);
static float pageOriginX();
static float pageOriginY();
/// The page with keyboard focus: the tab's, or the innermost frame's
static int focusedPageId();
/// A click or key of the user's on a page: also on those around it
static void notifyPageActivation(int pageId);
static bool tabHasFrames(int tabId);
/// What the links of the page in place resolve against when it has no <base href>
static std::string pageFallbackBase();
/// Undescribed style changes (a bare noteDomMutation()) made while one of
/// these lives are only about the page in place
struct OwnChanges {
    static inline uint64_t total = 0;
    static uint64_t undescribed() {
        return Zepra::WebCore::domMutationVersion() - Zepra::WebCore::describedStyleChangeCount();
    }
    const uint64_t before = undescribed();
    OwnChanges() = default;
    ~OwnChanges() { total += undescribed() - before; }
    OwnChanges(const OwnChanges&) = delete;
    OwnChanges& operator=(const OwnChanges&) = delete;
};

// Forward declarations
void buildLayoutFromDOM(DOMElement* element, LayoutBox* parentBox, bool inAnchor, const std::string& anchorHref, const std::string& anchorTarget);
// layoutBlock/paintBox are now in ZepraBrowser namespace


// (Forward declarations removed - using layout_engine.h)
#endif

// ============================================================================
// HTTP CLIENT (NXHTTP)
// ============================================================================

struct HttpResponse {
    bool success = false;
    int statusCode = 0;
    std::string statusText;
    std::string contentType;
    std::string data;
    std::string error;
    std::string finalUrl;                                          // after redirects
    std::vector<std::pair<std::string, std::string>> headers;      // response headers
    std::string referrer;                                          // the Referer the request was sent with
    size_t transferred = 0;                                        // bytes off the wire
    Zepra::Networking::NetErrorKind errorKind{};   // NetErrorKind::None (X11 defines None) until no answer came
    bool blocked = false;                                          // refused by the security policy
    std::string realFile;                                          // a local file's file: URL after symbolic links
    bool tainted = false;                                          // script may not read it, nor what its errors say
    Zepra::WebCore::ResourceResponseInfo details;                  // headers, timings, body preview (Network panel)
};

/// What a request is for and who asked (the Network panel shows it)
struct HttpRequestOptions {
    std::string method = "GET";
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    Zepra::WebCore::ResourceKind kind = Zepra::WebCore::ResourceKind::Other;
    int tabId = -1;   // -1: the active tab
    /// Who asks. Only the user and the browser's own pages may do so with an
    /// empty `initiator`; a site or file without one is refused.
    ZepraBrowser::Broker::Requester requester = ZepraBrowser::Broker::Requester::Site;
    std::string initiator;   // the page that asks: decides which cookies go with it
    std::string pageUrl;     // the URL of the page the load rules go by (its origin may be opaque); empty: the initiator, else tabId's
    bool useCookies = true;  // false: a cross-origin fetch() without credentials:'include'
    bool frame = false;      // a Document for a frame (the document broker's)
    // What the broker settled already (page_broker.hpp)
    std::string cookieInitiator;     // the site for cookies; empty: from `initiator` and the pages around tabId
    std::optional<std::string> cachePartition;   // the part of the HTTP cache to use, "" for none of it
    bool headersComplete = false;    // Origin and Referer are among `headers`, or not to be sent
    bool followRedirects = true;     // false: the answer that redirects is the answer
    bool dropStored = false;         // a POST was redirected here: what is stored for the URL is out of date
};

/// Whose request it is, as NXNet's cookie jar takes it: there an empty
/// initiator is the user, so nobody else is ever passed on as one
static std::string jarInitiator(ZepraBrowser::Broker::Requester requester, const std::string& initiator) {
    using ZepraBrowser::Broker::Requester;
    if (!initiator.empty() || requester == Requester::User || requester == Requester::BrowserPage) return initiator;
    return ZepraBrowser::Security::kOpaqueInitiator;
}

/// The initiator for requests of the page shown now; the browser's own pages act for the user
static std::string pageInitiator() {
    if (frameHasOpaqueOrigin()) return ZepraBrowser::Security::kOpaqueInitiator;
    return g_currentUrl.rfind("zepra:", 0) == 0 ? std::string() : g_currentUrl;
}

/// ... for where a tab's page sends its tab: script in the address runs in the
/// page itself, which its URL names also when its origin is opaque
static std::string navigationInitiator(const std::string& url) {
    return !g_frame && ZepraBrowser::Security::schemeOf(url) == "javascript" ? g_currentUrl : pageInitiator();
}

// Records every request of every tab into that tab's monitor. WebCore's
// loaders (images, fetch/XHR) call it from their threads; the monitor locks.
class TabNetworkRecorder : public Zepra::WebCore::NetworkRecorder {
public:
    uint64_t willSendRequest(const Zepra::WebCore::ResourceRequestInfo& request) override {
        int tabId = tabOfPage(request.tabId >= 0 ? request.tabId : g_activeTabId);
        std::shared_ptr<zepra::NetworkMonitor> monitor = monitorForTab(tabId);
        zepra::NetworkRequest req;
        req.method = request.method;
        req.url = request.url;
        req.initiator = resourceType(request.kind);
        req.is_fetch = request.kind == Zepra::WebCore::ResourceKind::Fetch;
        req.is_xhr = request.kind == Zepra::WebCore::ResourceKind::Xhr;
        uint64_t id = monitor->recordRequest(req);
        if (!id) return 0;
        std::lock_guard<std::mutex> lock(mutex_);
        uint64_t handle = nextHandle_++;
        inFlight_[handle] = {std::move(monitor), id, request.url.compare(0, 8, "https://") == 0};
        return handle;
    }

    void didFinishRequest(uint64_t handle, const Zepra::WebCore::ResourceResponseInfo& response) override {
        InFlight entry;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = inFlight_.find(handle);
            if (it == inFlight_.end()) return;
            entry = std::move(it->second);
            inFlight_.erase(it);
        }
        if (!response.requestHeaders.empty()) {
            std::vector<zepra::NetworkHeader> sent;
            for (const auto& [name, value] : response.requestHeaders) sent.push_back({name, value});
            entry.monitor->recordRequestHeaders(entry.id, std::move(sent));
        }
        if (response.status == 0 && !response.error.empty()) {
            entry.monitor->recordError(entry.id, response.error);
            return;
        }
        zepra::NetworkResponse res;
        for (const auto& [name, value] : response.responseHeaders) res.headers.push_back({name, value});
        res.body_preview = response.bodyPreview;
        res.body_truncated = response.bodyTruncated;
        const auto& t = response.timings;
        res.timings = {t.known, t.redirect, t.dns, t.connect, t.tls, t.send, t.wait, t.receive};
        res.status_code = response.status;
        res.status_text = response.statusText;
        res.content_type = response.mimeType;
        res.content_length = response.bodySize;
        res.transferred_bytes = response.transferredBytes;
        res.from_cache = response.fromCache;
        res.is_secure = entry.secure;
        entry.monitor->recordResponse(entry.id, res);
    }

    static zepra::NetworkResourceType resourceType(Zepra::WebCore::ResourceKind kind) {
        using K = Zepra::WebCore::ResourceKind;
        using T = zepra::NetworkResourceType;
        switch (kind) {
            case K::Document: return T::DOCUMENT;
            case K::Stylesheet: return T::STYLESHEET;
            case K::Script: return T::SCRIPT;
            case K::Image: return T::IMAGE;
            case K::Font: return T::FONT;
            case K::Fetch: return T::FETCH;
            case K::Xhr: return T::XHR;
            case K::Media: return T::MEDIA;
            default: return T::OTHER;
        }
    }

private:
    struct InFlight {
        std::shared_ptr<zepra::NetworkMonitor> monitor;
        uint64_t id = 0;
        bool secure = false;
    };
    std::mutex mutex_;
    std::unordered_map<uint64_t, InFlight> inFlight_;
    uint64_t nextHandle_ = 1;
};
// (never destroyed: the threads of requests and streams may use it while the browser exits)
static TabNetworkRecorder& g_tabNetworkRecorder = *new TabNetworkRecorder();

static Zepra::Networking::HttpMethod httpMethodFromString(const std::string& method) {
    using M = Zepra::Networking::HttpMethod;
    if (method == "POST") return M::POST;
    if (method == "PUT") return M::PUT;
    if (method == "DELETE") return M::DELETE;
    if (method == "PATCH") return M::PATCH;
    if (method == "HEAD") return M::HEAD;
    if (method == "OPTIONS") return M::OPTIONS;
    return M::GET;
}

// One HTTP(S) or file:// request, recorded in the tab's Network panel from
// start to finish. Safe to call from any thread.
// A body sent with Content-Encoding gzip, deflate or br, decoded. httpRequest
// asks for those encodings (see acceptEncodingFor), and CDNs compress even
// when asked for identity. A stream that does not decode is kept as it
// came. Bodies are capped at 256 MB decoded.
static void decodeContentEncoding(std::string& data, std::string encoding) {
    std::transform(encoding.begin(), encoding.end(), encoding.begin(), ::tolower);
    while (!encoding.empty() && std::isspace(static_cast<unsigned char>(encoding.back()))) encoding.pop_back();
    while (!encoding.empty() && std::isspace(static_cast<unsigned char>(encoding.front()))) encoding.erase(encoding.begin());
    if (encoding.empty() || encoding == "identity" || data.empty()) return;
    const auto* bytes = reinterpret_cast<const uint8_t*>(data.data());
    constexpr size_t kMaxDecoded = size_t(256) << 20;
    std::vector<uint8_t> out;
    bool ok = false;
    if (encoding == "gzip" || encoding == "x-gzip") {
        ok = Zepra::Compress::inflateGzip(bytes, data.size(), out, kMaxDecoded) == Zepra::Compress::InflateStatus::Ok;
    } else if (encoding == "deflate") {
        // "deflate" is a zlib stream, but some servers send raw DEFLATE
        ok = Zepra::Compress::inflateZlib(bytes, data.size(), out, kMaxDecoded) == Zepra::Compress::InflateStatus::Ok;
        if (!ok) {
            out.clear();
            ok = Zepra::Compress::inflateRaw(bytes, data.size(), out, kMaxDecoded) == Zepra::Compress::InflateStatus::Ok;
        }
    } else if (encoding == "br") {
        ok = Zepra::Compress::brotliDecode(bytes, data.size(), out, kMaxDecoded) == Zepra::Compress::BrotliStatus::Ok;
    }
    if (ok) {
        data.assign(out.begin(), out.end());
    } else {
        std::cerr << "[Browser] could not decode a " << encoding << " response body; keeping it as sent" << std::endl;
    }
}

// The Accept-Encoding a request sends. Everything httpRequest fetches is
// decoded by decodeContentEncoding, so compressed transfers are welcome,
// except for byte ranges and media: a Range applies to the encoded bytes,
// and audio/video do not compress anyway.
static const char* acceptEncodingFor(const HttpRequestOptions& options) {
    if (options.kind == Zepra::WebCore::ResourceKind::Media) return "identity";
    for (const auto& [name, value] : options.headers) {
        if (strcasecmp(name.c_str(), "Range") == 0) return "identity";
    }
    return "gzip, deflate, br";
}

// The type of an answer, whose headers may repeat: the last one that says
// something, as the network library takes it
static std::string contentTypeOf(const std::vector<std::pair<std::string, std::string>>& headers) {
    std::string type;
    for (const auto& [name, value] : headers) {
        if (strcasecmp(name.c_str(), "Content-Type") == 0 && !value.empty()) type = value;
    }
    return type;
}

// A stored answer as the response to a request
static void fillFromCache(HttpResponse& response, const ZepraBrowser::HttpCache::StoredResponse& stored,
                          const std::string& url) {
    response.statusCode = stored.status;
    response.statusText = stored.statusText;
    response.success = stored.status >= 200 && stored.status < 300;
    response.contentType = contentTypeOf(stored.headers);
    response.finalUrl = stored.finalUrl.empty() ? url : stored.finalUrl;
    response.headers = stored.headers;
    response.data = stored.body;
    response.details.mimeType = response.contentType;
    response.details.responseHeaders = stored.headers;
}

// What the security policy calls a request of each kind
static ZepraBrowser::Security::RequestKind securityKind(Zepra::WebCore::ResourceKind kind) {
    using K = Zepra::WebCore::ResourceKind;
    using R = ZepraBrowser::Security::RequestKind;
    switch (kind) {
        case K::Document: return R::Navigation;
        case K::Stylesheet: return R::Stylesheet;
        case K::Script: return R::Script;
        case K::Image: return R::Image;
        case K::Font: return R::Font;
        case K::Fetch: return R::Fetch;
        case K::Xhr: return R::Xhr;
        case K::Media: return R::Media;
        default: return R::Other;
    }
}

// document.referrer of the page an answer is: the Referer it was asked for
// with, as the default policy leaves it for the URL a redirect ended at
static std::string documentReferrer(const HttpResponse& response) {
    if (response.referrer.empty() || response.finalUrl.empty()) return response.referrer;
    return ZepraBrowser::Security::referrerFor(response.referrer, response.finalUrl);
}

/// The file: URL of the file that the path leads to once every symbolic link
/// is followed, all in one spelling; "" when nothing is there
static std::string realFileUrl(const std::string& path) {
    std::error_code error;
    std::string real = std::filesystem::canonical(path, error).generic_string();
    if (error || real.empty()) return {};
    if (real.front() != '/') real.insert(real.begin(), '/');   // C:/...
    std::string url = "file://";
    for (const unsigned char c : real) {
        const bool plain = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                           (c && std::strchr("/-._~:", c));
        char hex[4];
        std::snprintf(hex, sizeof(hex), "%%%02X", c);
        if (plain) url += static_cast<char>(c);
        else url += hex;
    }
    return url;
}

#include "../UI/browser/page_seams.hpp"

HttpResponse httpRequest(const std::string& requestedUrl, const HttpRequestOptions& options) {
    if (inPageProcess()) ToBrowser::notHere("The network");
    HttpResponse response;
    const bool logNet = ZepraBrowser::Log::enabled(ZepraBrowser::Log::Net);
    namespace Sec = ZepraBrowser::Security;

    // A page's subresources: the scheme gate (no file:// or zepra:// from the
    // web) and mixed content (an https page's http scripts are blocked, its
    // images and media asked for over https). The page is the tab's.
    std::string url = requestedUrl;
    const Sec::RequestKind requestKind = options.frame ? Sec::RequestKind::Frame : securityKind(options.kind);
    const int pageTab = tabOfPage(options.tabId >= 0 ? options.tabId : g_activeTabId);
    const bool topLevel = options.kind == Zepra::WebCore::ResourceKind::Document && !options.frame;
    std::string pageUrl;
    std::string blockedReason;
    // An empty initiator stands for the user in the cookie jar: only who may
    // act for the user leaves it empty
    using ZepraBrowser::Broker::Requester;
    const bool forTheUser = options.requester == Requester::User || options.requester == Requester::BrowserPage;
    if (!forTheUser && options.initiator.empty()) {
        blockedReason = "A request without its page: " + url;
    } else if (!topLevel) {
        // What a page may load does not change with an opaque origin
        pageUrl = !options.pageUrl.empty() ? options.pageUrl : options.initiator;
        if (pageUrl == Sec::kOpaqueInitiator) {
            const std::string shown = Sec::tabPage(options.tabId);
            if (!shown.empty()) pageUrl = shown;
        }
        if (!pageUrl.empty()) {
            if (!Sec::pageMayLoad(pageUrl, url, requestKind)) {
                blockedReason = "Not allowed to load local resource: " + url;
            } else {
                switch (Sec::mixedContentCheck(pageUrl, url, requestKind)) {
                    case Sec::MixedContent::Block:
                        blockedReason = "Mixed content: the secure page asked for an insecure resource, " + url;
                        Sec::noteMixedContent(pageTab);
                        break;
                    case Sec::MixedContent::Upgrade:
                        url = Sec::upgradeToHttps(url);
                        break;
                    case Sec::MixedContent::Allow:
                        break;
                }
            }
            // A pack's block rule (never the page itself)
            if (blockedReason.empty()) {
                const auto rules = packRules();
                if (const std::string* pack = rules->blocks(pageUrl, url)) blockedReason = "Blocked by the pack \"" + *pack + "\": " + url;
            }
        }
    }
    
    if (logNet) std::cout << "[Browser] " << options.method << " " << url << std::endl;
    
    Zepra::WebCore::ResourceRequestInfo info;
    info.tabId = options.tabId;
    info.method = options.method;
    info.url = url;
    info.kind = options.kind;
    const uint64_t recordId = g_tabNetworkRecorder.willSendRequest(info);
    const auto started = std::chrono::steady_clock::now();
    if (!blockedReason.empty()) {
        // Shown in the page's console the way other browsers report it
        response.error = blockedReason;
        response.blocked = true;
        Zepra::WebCore::ResourceResponseInfo done;
        done.error = blockedReason;
        g_tabNetworkRecorder.didFinishRequest(recordId, done);
        std::cerr << "[Security] " << blockedReason << std::endl;
        return response;
    }
    auto finish = [&]() {
        double elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        if (response.error.empty()) {
            if (logNet) {
                std::cout << "[Browser] " << response.statusCode << " " << url << " (" << response.data.size()
                          << " bytes, " << (int)elapsedMs << " ms)" << std::endl;
            }
        } else {
            std::cerr << "[Browser] FAILED " << url << ": " << response.error << " (" << (int)elapsedMs << " ms)" << std::endl;
        }
        Zepra::WebCore::ResourceResponseInfo done = std::move(response.details);
        done.status = response.statusCode;
        done.statusText = response.statusText;
        done.mimeType = response.contentType;
        done.bodySize = response.data.size();
        done.transferredBytes = response.transferred;
        done.error = response.error;
        if (done.bodyPreview.empty() && response.error.empty()) {
            done.bodyPreview = Zepra::WebCore::textBodyPreview(done.mimeType, response.data.data(), response.data.size(),
                                                               Zepra::WebCore::kBodyPreviewLimit, done.bodyTruncated);
        }
        g_tabNetworkRecorder.didFinishRequest(recordId, done);
        return response;
    };
    
#ifndef NDEBUG
    // ZEPRA_LOCAL_OVERRIDES="<url substring>=<file>;..." (debugging, like
    // DevTools local overrides): a matching request is answered from the file,
    // e.g. an instrumented copy of a site's script. Debug builds only: in a
    // release an environment variable must not be able to swap site code.
    if (const char* overrides = std::getenv("ZEPRA_LOCAL_OVERRIDES")) {
        std::stringstream list(overrides);
        std::string entry;
        while (std::getline(list, entry, ';')) {
            size_t eq = entry.find('=');
            if (eq == std::string::npos || eq == 0 || url.find(entry.substr(0, eq)) == std::string::npos) continue;
            std::ifstream file(entry.substr(eq + 1), std::ios::binary);
            if (!file.is_open()) break;
            std::stringstream buffer;
            buffer << file.rdbuf();
            response.data = buffer.str();
            response.success = true;
            response.statusCode = 200;
            response.statusText = "OK";
            response.contentType = getContentType(entry.substr(eq + 1));
            response.finalUrl = url;
            std::cout << "[Browser] local override for " << url << ": " << entry.substr(eq + 1) << std::endl;
            return finish();
        }
    }
#endif

    // data: URLs carry their body (Reddit loads a module from one)
    if (url.compare(0, 5, "data:") == 0) {
        std::vector<uint8_t> bytes;
        std::string type;
        if (Zepra::WebCore::decodeDataUrl(url, bytes, type)) {
            response.data.assign(bytes.begin(), bytes.end());
            response.success = true;
            response.statusCode = 200;
            response.statusText = "OK";
            response.contentType = type.empty() ? "text/plain" : type;
            response.finalUrl = url;
        } else {
            response.error = "Malformed data: URL";
        }
        return finish();
    }

    // Handle file:// protocol
    if (url.substr(0, 7) == "file://") {
        std::string path = Zepra::Platform::fileUrlToPath(url);
        // What a page shows is judged by the file it really is, and that one is read
        if (options.kind != Zepra::WebCore::ResourceKind::Document) {
            response.realFile = realFileUrl(path);
            if (!response.realFile.empty()) path = Zepra::Platform::fileUrlToPath(response.realFile);
        }
        
        // (what a page shows is a file: a device or pipe may never end)
        std::error_code fileError;
        const bool readable = options.kind == Zepra::WebCore::ResourceKind::Document ||
                              std::filesystem::is_regular_file(path, fileError);
        std::ifstream file;
        if (readable) file.open(path, std::ios::binary);
        if (file.is_open()) {
            std::stringstream buffer;
            buffer << file.rdbuf();
            response.data = buffer.str();
            response.success = true;
            response.statusCode = 200;
            response.statusText = "OK";
            response.contentType = getContentType(path);
            response.finalUrl = url;
            response.transferred = response.data.size();
            if (logNet) std::cout << "[Browser] loaded local file (text) " << response.data.size() << " bytes" << std::endl;
        } else {
            response.success = false;
            response.statusCode = 0;
            response.error = "File not found: " + path;
            std::cerr << "[Browser] Failed to open local file: " << path << std::endl;
        }
        return finish();
    }

    // The headers the request goes with: the page's, then the browser's
    // Origin and Referer (a Vary: Origin answer is matched on these)
    std::vector<std::pair<std::string, std::string>> headers = options.headers;
    if (!options.headersComplete) {
        Sec::applyInitiatorHeaders(headers, options.method,
                                   topLevel || !options.initiator.empty() ? options.initiator : pageUrl, url, requestKind);
    }
    if (options.kind == Zepra::WebCore::ResourceKind::Document) {
        for (const auto& [name, value] : headers) if (strcasecmp(name.c_str(), "Referer") == 0) response.referrer = value;
    }

    // The HTTP cache answers GETs it holds fresh, and revalidates stale ones.
    // Not for ranges and media (byte offsets), credentials, or a request
    // that validates by itself (it wants to see the 304). Nor for a request
    // sent without cookies (a cross-origin fetch): what is stored came with
    // the user's cookies and may be personal.
    namespace HC = ZepraBrowser::HttpCache;
    const bool httpUrl = url.compare(0, 7, "http://") == 0 || url.compare(0, 8, "https://") == 0;
    const std::string cookiesFor = !options.cookieInitiator.empty() ? options.cookieInitiator
                                 : topLevel ? options.initiator : cookieInitiator(options.tabId, options.initiator);
    // Every site has its own part of the cache, and another one for its frames
    // in each site around them: a stored answer may have come with cookies (SameSite)
    // that another page's request for the same URL would not carry.
    std::string partition;
    if (options.cachePartition) partition = *options.cachePartition;
    else if (topLevel) partition = ZepraBrowser::Broker::documentCachePartition(url);
    else if (cookiesFor != Sec::kOpaqueInitiator) partition = ZepraBrowser::Broker::documentCachePartition(cookiesFor);
    const auto cacheKey = [&partition](const std::string& of) { return HC::cacheKey(partition, of); };
    const bool cacheable = httpUrl && !partition.empty() && options.method == "GET" && options.body.empty() && options.useCookies &&
                           options.kind != Zepra::WebCore::ResourceKind::Media &&
                           !HC::hasHeader(options.headers, "Range") && !HC::hasHeader(options.headers, "Authorization") &&
                           !HC::hasHeader(options.headers, "If-None-Match") &&
                           !HC::hasHeader(options.headers, "If-Modified-Since");
    const HC::CacheControl requestCacheControl = HC::parseCacheControl(HC::headerValue(options.headers, "Cache-Control"));
    // DevTools "Disable cache" skips it altogether; a hard reload skips
    // reading it but stores the fresh answers
    const bool cacheDisabled = Zepra::WebCore::cacheDisabled();
    const bool readCache = cacheable && !cacheDisabled && !requestCacheControl.noStore && !HC::tabBypass(tabOfPage(options.tabId));
    const int64_t requestTime = HC::nowSeconds();
    HC::Store::Lookup cached;
    if (options.dropStored) HC::shared().invalidateUrl(url);
    if (readCache) {
        std::string pragma = HC::headerValue(options.headers, "Pragma");
        for (char& c : pragma) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));   // no strcasestr on Windows
        const bool revalidate = requestCacheControl.noCache || requestCacheControl.maxAge == 0 ||
                                pragma.find("no-cache") != std::string::npos;
        cached = HC::shared().lookup(cacheKey(url), headers, requestTime, revalidate);
        if (cached.result == HC::Store::Result::Fresh) {
            fillFromCache(response, cached.response, url);
            response.details.fromCache = true;
            if (logNet) std::cout << "[Browser] (cache) " << url << std::endl;
            return finish();
        }
    }

    try {
        // Use the networking library's HttpClient (complete implementation)
        Zepra::Networking::HttpClientConfig config;
        config.connectTimeoutMs = 10000;
        config.readTimeoutMs = 30000;  // Increased for slow sites
        // A script or stylesheet GET whose connection goes quiet is retried
        // on a new request instead of holding the page's scripts (and its
        // hydration) for the full timeout; the wait is between reads, so a
        // slow but moving transfer is not cut
        const bool retriable = options.method == "GET" && options.body.empty() &&
                               (options.kind == Zepra::WebCore::ResourceKind::Script ||
                                options.kind == Zepra::WebCore::ResourceKind::Stylesheet);
        if (retriable) config.readTimeoutMs = 6000;
        config.followRedirects = options.followRedirects;
        config.maxRedirects = 10;
        // Each hop is a new request of the page's: the scheme gate and the
        // mixed-content rule apply to where it goes, not only to the first URL
        config.onRedirect = [pageUrl, requestKind, pageTab, logNet](Zepra::Networking::RedirectHop& hop) {
            if (!pageUrl.empty()) {
                if (!Sec::pageMayLoad(pageUrl, hop.toUrl, requestKind)) {
                    hop.blockReason = "Not allowed to load local resource: " + hop.toUrl;
                    std::cerr << "[Security] blocked a redirect to " << hop.toUrl << std::endl;
                    return false;
                }
                switch (Sec::mixedContentCheck(pageUrl, hop.toUrl, requestKind)) {
                    case Sec::MixedContent::Block:
                        hop.blockReason = "Mixed content: the secure page's request was redirected to an insecure "
                                          "resource, " + hop.toUrl;
                        Sec::noteMixedContent(pageTab);
                        std::cerr << "[Security] " << hop.blockReason << std::endl;
                        return false;
                    case Sec::MixedContent::Upgrade:
                        hop.toUrl = Sec::upgradeToHttps(hop.toUrl);
                        break;
                    case Sec::MixedContent::Allow:
                        break;
                }
                const auto rules = packRules();
                if (const std::string* pack = requestKind == Sec::RequestKind::Navigation ? nullptr
                                                                                          : rules->blocks(pageUrl, hop.toUrl)) {
                    hop.blockReason = "Blocked by the pack \"" + *pack + "\": " + hop.toUrl;
                    return false;
                }
            }
            if (logNet) std::cout << "[Browser] " << hop.status << " -> " << hop.toUrl << std::endl;
            return true;
        };
        config.verifySsl = true;  // reject untrusted or mismatched certificates
        config.userAgent = Zepra::Networking::kUserAgent;
        config.useCookies = options.useCookies;
        config.cookieContext.initiator = jarInitiator(options.requester, cookiesFor);
        config.cookieContext.topLevelNavigation = topLevel;
        
        Zepra::Networking::HttpClient client(config);
        Zepra::Networking::HttpRequest request(httpMethodFromString(options.method), url);
        for (const auto& [name, value] : headers) request.setHeader(name, value);
        if (!request.hasHeader("Accept-Encoding")) request.setHeader("Accept-Encoding", acceptEncodingFor(options));
        if (cacheDisabled || (cacheable && HC::tabBypass(tabOfPage(options.tabId)))) {   // "Disable cache", hard reload
            request.setHeader("Cache-Control", "no-cache");
            request.setHeader("Pragma", "no-cache");
        }
        if (cached.result == HC::Store::Result::Validate) {
            for (const auto& [name, value] : cached.conditionalHeaders) request.setHeader(name, value);
        }
        if (!options.body.empty()) request.setBody(options.body);
        
        auto netResponse = client.send(request);
        if (retriable && netResponse.hasError() && netResponse.statusCode() == 0) {
            std::cerr << "[Browser] " << url << ": " << netResponse.error() << "; retrying once" << std::endl;
            Zepra::Networking::HttpClient retryClient(config);
            netResponse = retryClient.send(request);
        }
        
        response.statusCode = netResponse.statusCode();
        response.statusText = netResponse.statusMessage();
        response.success = netResponse.isSuccess();
        response.contentType = netResponse.header("Content-Type");
        response.finalUrl = netResponse.url().empty() ? url : netResponse.url();
        response.transferred = netResponse.bytesReceived();
        // As they came: a header sent twice is there twice, and whoever reads
        // it decides what that means (two Access-Control-Allow-Origin allow
        // nobody). The map keeps the last of each; it is for answers that were
        // not read off the wire.
        response.headers = netResponse.headerList();
        if (response.headers.empty()) {
            for (const auto& [name, value] : netResponse.headers()) response.headers.emplace_back(name, value);
        }
        response.details.mimeType = response.contentType;
        Zepra::WebCore::fillResponseDetails(response.details, netResponse);
        
        if (netResponse.hasError()) {
            response.success = false;
            response.error = netResponse.error();
            response.errorKind = netResponse.errorKind();
        } else {
            const auto& body = netResponse.body();
            response.data = std::string(body.begin(), body.end());
            decodeContentEncoding(response.data, netResponse.header("Content-Encoding"));
            if (response.statusCode == 304 && cached.result == HC::Store::Result::Validate) {
                // Not modified: the stored answer, with its headers brought up to date
                HC::StoredResponse full;
                if (HC::shared().freshen(cacheKey(url), headers, response.headers, requestTime, HC::nowSeconds(), full)) {
                    fillFromCache(response, full, url);
                } else {
                    // (something else dropped the entry while the server was
                    // asked: it was still right about the answer held here)
                    fillFromCache(response, cached.response, url);
                }
            } else if (cacheable && !cacheDisabled) {
                // Stored under the URL that answered (a redirect is not)
                const std::string& stored = response.finalUrl;
                // (nor is one that was not followed: a navigation would take it for the page)
                const bool redirects = response.statusCode >= 300 && response.statusCode < 400;
                if (!redirects && HC::isStorable("GET", headers, response.statusCode, response.headers) &&
                    HC::cacheKey(stored) == HC::cacheKey(url)) {
                    HC::StoredResponse entry;
                    entry.status = response.statusCode;
                    entry.statusText = response.statusText;
                    entry.headers = response.headers;
                    entry.body = response.data;
                    entry.finalUrl = stored;
                    entry.requestTime = requestTime;
                    entry.responseTime = HC::nowSeconds();
                    HC::shared().store(cacheKey(stored), headers, std::move(entry));
                } else {
                    HC::shared().invalidate(cacheKey(url));
                }
            } else if (httpUrl && options.method != "GET" && options.method != "HEAD" && options.method != "OPTIONS" &&
                       response.statusCode >= 200 && response.statusCode < 400) {
                // What a POST/PUT/DELETE changed is not served from the cache
                // again, whoever asks; where it was redirected to only within the
                // origin (RFC 9111 4.4: no site drops what another one stored)
                HC::shared().invalidateUrl(url);
                if (response.finalUrl != url && Sec::sameOrigin(url, response.finalUrl)) HC::shared().invalidateUrl(response.finalUrl);
            }
        }
        
    } catch (const std::exception& e) {
        response.success = false;
        response.error = std::string("HTTP request failed: ") + e.what();
    }
    
    return finish();
}

#include "../UI/browser/page_broker.hpp"

// ----------------------------------------------------------------------------
// Sub-resource prefetch
// ----------------------------------------------------------------------------
// As soon as a page's HTML is parsed, every stylesheet and script it names
// is requested at once (a preload scan), on the fetch pool: at most 6
// requests per host and 16 in all at a time, sheets first. The loads that
// need them later pick the answer up, done or still under way (fetchAsync).
// A prefetch is one document's, for one purpose: the answer for another
// document, or as something else, may be a different one.
struct Prefetch {
    bool done = false;
    bool cancelled = false;   // a navigation dropped it before it started
    HttpResponse response;
    std::function<void(HttpResponse)> taker;   // fetchAsync took it before it was done
};
static std::mutex g_prefetchMutex;
struct PrefetchKey {
    uint64_t document = 0;   // its token
    std::string destination, mode, credentials, url;
    PrefetchKey(FrameToken token, const Broker::PageRequest& request)
        : document(token.value()), destination(request.destination), mode(request.mode),
          credentials(request.credentials), url(request.url) {}
    auto operator<=>(const PrefetchKey&) const = default;
};
static std::map<PrefetchKey, std::shared_ptr<Prefetch>> g_prefetched;

// The pool for page subresources, fetch()/XHR and images (never destroyed:
// its threads may be in a request when the browser exits)
static ZepraBrowser::FetchPool& fetchPool() {
    static ZepraBrowser::FetchPool* pool = new ZepraBrowser::FetchPool(16, 6);
    return *pool;
}

// Page documents load on a small pool of their own, so subresources and
// long-polling requests of open pages never hold a navigation back
static ZepraBrowser::FetchPool& navigationPool() {
    static ZepraBrowser::FetchPool* pool = new ZepraBrowser::FetchPool(4, 4);
    return *pool;
}

// The documents of frames: a page with slow ones, or ones that are redirected
// again and again, must not keep any tab from going elsewhere
static ZepraBrowser::FetchPool& framePool() {
    static ZepraBrowser::FetchPool* pool = new ZepraBrowser::FetchPool(8, 4);
    return *pool;
}

/// Makes a request without headers or body for the document `token` names, ahead of the load that needs it
static void prefetchResource(FrameToken token, int pageId, Broker::PageRequest request,
                             ZepraBrowser::FetchPool::Priority priority = ZepraBrowser::FetchPool::Priority::Normal) {
    auto entry = std::make_shared<Prefetch>();
    {
        std::lock_guard<std::mutex> lock(g_prefetchMutex);
        if (!g_prefetched.try_emplace(PrefetchKey(token, request), entry).second) return;
    }
    const std::string host = ZepraBrowser::FetchPool::hostOf(request.url);
    fetchPool().post(host, priority, [token, pageId, request = std::move(request), entry] {
        {
            std::lock_guard<std::mutex> lock(g_prefetchMutex);
            if (entry->cancelled && !entry->taker) {
                entry->done = true;
                return;
            }
        }
        HttpResponse response = asHttpResponse(brokerFetch(token, request, pageId));
        std::function<void(HttpResponse)> taker;
        {
            std::lock_guard<std::mutex> lock(g_prefetchMutex);
            taker = std::move(entry->taker);
            entry->taker = nullptr;
            if (!taker) entry->response = std::move(response);
            entry->done = true;
        }
        if (taker) taker(std::move(response));
    });
}

// Forgets the prefetches of a document that is over: the ones not started
// yet are skipped, the others finish on their own
static void dropPrefetches(FrameToken token) {
    std::lock_guard<std::mutex> lock(g_prefetchMutex);
    std::erase_if(g_prefetched, [token](const auto& prefetch) {
        if (prefetch.first.document != token.value()) return false;
        prefetch.second->cancelled = true;
        return true;
    });
}

// Makes a page's request on the fetch pool (or takes its preload) and calls
// `done` with the answer, on a fetch thread or, for a preload that is done, now
static void fetchAsync(FrameToken token, int pageId, Broker::PageRequest request,
                       ZepraBrowser::FetchPool::Priority priority, std::function<void(HttpResponse)> done) {
    std::shared_ptr<Prefetch> entry;
    if (request.method == "GET" && request.headers.empty()) {   // (what prefetchResource() asks for)
        std::lock_guard<std::mutex> lock(g_prefetchMutex);
        auto it = g_prefetched.find(PrefetchKey(token, request));
        if (it != g_prefetched.end()) {
            entry = it->second;
            g_prefetched.erase(it);
            if (!entry->done) {
                entry->taker = std::move(done);
                return;
            }
        }
    }
    if (entry) {
        done(std::move(entry->response));
        return;
    }
    const std::string host = ZepraBrowser::FetchPool::hostOf(request.url);
    fetchPool().post(host, priority, [token, pageId, request = std::move(request), done = std::move(done)] {
        done(asHttpResponse(brokerFetch(token, request, pageId)));
    });
}

// Helper function to determine MIME type from file extension
std::string getContentType(const std::string& path) {
    size_t dotPos = path.rfind('.');
    if (dotPos == std::string::npos) {
        return "application/octet-stream"; // Default binary type
    }
    std::string ext = path.substr(dotPos + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);

    if (ext == "html" || ext == "htm") return "text/html";
    if (ext == "css") return "text/css";
    if (ext == "js") return "application/javascript";
    if (ext == "json") return "application/json";
    if (ext == "xml") return "application/xml";
    if (ext == "txt") return "text/plain";
    if (ext == "png") return "image/png";
    if (ext == "jpg" || ext == "jpeg") return "image/jpeg";
    if (ext == "gif") return "image/gif";
    if (ext == "svg") return "image/svg+xml";
    if (ext == "ico") return "image/x-icon";
    if (ext == "pdf") return "application/pdf";
    if (ext == "zip") return "application/zip";
    if (ext == "mp3") return "audio/mpeg";
    if (ext == "wav") return "audio/wav";
    if (ext == "mp4") return "video/mp4";
    if (ext == "webm") return "video/webm";

    return "application/octet-stream"; // Default if unknown
}

// URL encode for query parameters
std::string urlEncode(const std::string& str) {
    std::ostringstream escaped;
    escaped.fill('0');
    escaped << std::hex;
    
    for (char c : str) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            escaped << c;
        } else if (c == ' ') {
            escaped << '+';
        } else {
            escaped << '%' << std::setw(2) << int((unsigned char)c);
        }
    }
    
    return escaped.str();
}

// ============================================================================
// URL NORMALIZATION
// ============================================================================

std::string normalizeUrl(const std::string& input) {
    std::string url = input;
    
    // A file:// directory: its index.html. An http(s) URL ending in '/' is
    // the server's to answer; requesting "/index.html" instead changed the
    // document's URL (Next.js then routed /index.html: a 404 page)
    if (!url.empty() && url.back() == '/' && url.rfind("file://", 0) == 0) {
        // Try with index.html
        std::string indexUrl = url + "index.html";
        HttpRequestOptions options;
        options.requester = ZepraBrowser::Broker::Requester::User;
        auto resp = httpRequest(indexUrl, options);
        if (resp.success && resp.statusCode == 200) {
            return indexUrl;
        }
        // Keep original if index.html doesn't exist
    }
    
    return url;
}

// The address bar's form of a URL: no userinfo, a lookalike international
// host in its xn-- form (see Security::displayUrl)
std::string getDisplayUrl(const std::string& url) {
    return ZepraBrowser::Security::displayUrl(url);
}

std::string extractTitle(const std::string& html) {
    // Extract <title> from HTML
    size_t start = html.find("<title>");
    if (start == std::string::npos) start = html.find("<TITLE>");
    if (start != std::string::npos) {
        start += 7;
        size_t end = html.find("</title>", start);
        if (end == std::string::npos) end = html.find("</TITLE>", start);
        if (end != std::string::npos) {
            return html.substr(start, end - start);
        }
    }
    return "";
}

#ifdef USE_WEBCORE
// Helper: Convert CSSColor to uint32
// Helper: Convert CSSColor to uint32 - Moved to css_utils.cpp

// Forward declaration for buildLayoutFromDOM
void buildLayoutFromDOM(DOMElement* element, LayoutBox* parentBox, bool inLink = false, 
                        const std::string& linkHref = "", const std::string& linkTarget = "");

// The page's viewport in CSS px, what vw, vh, vmin and vmax are shares of:
// not the window, which has the browser's own bars too
static float cssViewportWidth() { return static_cast<float>(Zepra::WebCore::mediaEnvironment().width); }
static float cssViewportHeight() { return static_cast<float>(Zepra::WebCore::mediaEnvironment().height); }

// Convert CSS engine CSSLength → layout engine LayoutLength
static ZepraBrowser::LayoutLength cssToLayout(const Zepra::WebCore::CSSLength& css) {
    using CU = Zepra::WebCore::CSSLength::Unit;
    using LL = ZepraBrowser::LayoutLength;
    switch (css.unit) {
        case CU::Auto:    return LL::autoVal();
        case CU::Px:      return LL::px(css.value);
        case CU::Percent: { LL pct = LL::pct(css.value); pct.offset = css.pxOffset; pct.math = css.math; return pct; }
        case CU::MinContent: return {0, LL::Unit::MinContent};
        case CU::MaxContent: return {0, LL::Unit::MaxContent};
        case CU::FitContent: return {0, LL::Unit::FitContent};
        case CU::Stretch:    return {0, LL::Unit::Stretch};
        case CU::Em:      return {css.value, LL::Unit::Em};
        case CU::Rem:     return {css.value, LL::Unit::Rem};
        case CU::Vw:      return {css.value, LL::Unit::Vw};
        case CU::Vh:      return {css.value, LL::Unit::Vh};
        // Absolute units and the others (ch, ex, vmin, vmax) resolve here
        default:          return LL::px(css.toPx(16.0f, 16.0f, cssViewportWidth(), cssViewportHeight(), 0));
    }
}

// clip: rect() (CSS 2.1 §11.1.2): only on absolutely positioned boxes;
// edges are px from the border box's top left, NaN for auto
static void applyClipRect(ZepraBrowser::LayoutBox* box, const Zepra::WebCore::CSSComputedStyle& style) {
    box->hasClipRect = style.hasClipRect && (box->positionType == 2 || box->positionType == 3);
    if (!box->hasClipRect) return;
    auto px = [&](const Zepra::WebCore::CSSLength& l) {
        if (l.isAuto()) return std::numeric_limits<float>::quiet_NaN();
        return l.toPx(style.fontSize, 16.0f, cssViewportWidth(), cssViewportHeight(), 0);
    };
    box->clipTop = px(style.clipTop);
    box->clipRight = px(style.clipRight);
    box->clipBottom = px(style.clipBottom);
    box->clipLeft = px(style.clipLeft);
}

// Percentage and viewport-unit padding and margins need the containing
// block's width, so layout resolves them (resolveBoxModelLengths); until then
// the box holds 0 for them. Plain lengths stay as copied. An inline box's
// vertical margins do nothing, so it leaves those out.
static void deferBoxModelLengths(ZepraBrowser::LayoutBox* box, const Zepra::WebCore::CSSComputedStyle& style,
                                 bool margins = true, bool verticalMargins = true) {
    using CU = Zepra::WebCore::CSSLength::Unit;
    auto deferred = [](const Zepra::WebCore::CSSLength& len) {
        return len.unit == CU::Percent || len.unit == CU::Vw || len.unit == CU::Vh;
    };
    const Zepra::WebCore::CSSLength* padding[4] = {&style.paddingTop, &style.paddingRight, &style.paddingBottom,
                                                   &style.paddingLeft};
    const Zepra::WebCore::CSSLength* margin[4] = {&style.marginTop, &style.marginRight, &style.marginBottom,
                                                  &style.marginLeft};
    float* paddingField[4] = {&box->paddingTop, &box->paddingRight, &box->paddingBottom, &box->paddingLeft};
    float* marginField[4] = {&box->marginTop, &box->marginRight, &box->marginBottom, &box->marginLeft};
    for (int side = 0; side < 4; ++side) {
        box->cssPadding[side] = ZepraBrowser::LayoutLength::none();
        box->cssMargin[side] = ZepraBrowser::LayoutLength::none();
        if (deferred(*padding[side])) {
            box->cssPadding[side] = cssToLayout(*padding[side]);
            *paddingField[side] = 0;
        }
        bool vertical = side == 0 || side == 2;
        if (margins && (verticalMargins || !vertical) && deferred(*margin[side])) {
            box->cssMargin[side] = cssToLayout(*margin[side]);
            *marginField[side] = 0;
        }
    }
}

// URL resolution: relative URLs against a base (Security::resolveUrl). The
// start page's own files live on disk (user start dir, then resources/start).
std::string resolveUrl(const std::string& base, const std::string& href) {
    using ZepraBrowser::Security::hasScheme;
    std::string trimmed = href;
    while (!trimmed.empty() && static_cast<unsigned char>(trimmed.front()) <= 0x20) trimmed.erase(trimmed.begin());
    if (!trimmed.empty() && !hasScheme(trimmed) && trimmed.rfind("//", 0) != 0 && trimmed[0] != '#' &&
        base.compare(0, 13, ZepraBrowser::UI::kStartPageUrl) == 0) {
        std::string path = ZepraBrowser::UI::findStartPageFile(RESOURCE_PATH, trimmed);
        if (!path.empty()) return (path.front() == '/' ? "file://" : "file:///") + path;
    }
    // The Extensions page's own files, and the start screen's picture
    if (base == ZepraBrowser::Packs::kPageUrl && !trimmed.empty() && !hasScheme(trimmed) && trimmed[0] != '#') {
        std::string path = extensionsPageFile(trimmed);
        if (!path.empty()) return (path.front() == '/' ? "file://" : "file:///") + path;
    }
    if (base.compare(0, 13, ZepraBrowser::UI::kStartPageUrl) == 0 && trimmed.rfind("zepra://wallpaper/", 0) == 0) {
        std::string path = wallpaperFile(trimmed);
        if (!path.empty()) return (path.front() == '/' ? "file://" : "file:///") + path;
    }
    // zepra://favicon/<host> on the start page: the icon the favicon service
    // keeps in the profile (no other page can read the profile this way)
    if (base.compare(0, 13, ZepraBrowser::UI::kStartPageUrl) == 0) {
        std::string host = ZepraBrowser::SessionStore::faviconUrlHost(trimmed);
        if (!host.empty()) {
            std::string path = ZepraBrowser::UserData::profileDir() + "/favicons/" +
                               ZepraBrowser::Favicons::diskFileName(host);
            return (path.front() == '/' ? "file://" : "file:///") + path;
        }
    }
    return ZepraBrowser::Security::resolveUrl(base, href);
}

// The page's @font-face fonts, downloaded in parallel before the first
// layout so text is laid out once, in its real font (font-display: block)
static const std::unordered_map<std::string, HttpResponse>* pageFontDownloads();

static void loadPageWebFonts() {
    auto& fonts = Zepra::Fonts::FontManager::instance();
    fonts.clearWebFonts();
    if (!g_cssEngine || !g_document) return;
    auto faces = g_cssEngine->fontFaces();
    if (faces.empty()) return;

    Zepra::Fonts::TextCoverage text;
    std::function<void(DOMNode*)> collect = [&](DOMNode* node) {
        if (auto* t = dynamic_cast<DOMText*>(node)) text.addUtf8(t->data());
        for (const auto& child : node->childNodes()) collect(child.get());
    };
    if (g_document->body()) collect(g_document->body());
    if (auto* head = g_document->head()) {
        for (const auto& child : head->childNodes()) {
            auto* el = dynamic_cast<DOMElement*>(child.get());
            if (!el) continue;
            std::string tag = el->tagName();
            std::transform(tag.begin(), tag.end(), tag.begin(), ::tolower);
            if (tag == "title") collect(el);
        }
    }

    int tabId = g_activeTabId;
    // pumpPageFonts() downloaded the fonts in the background; a source it
    // did not foresee (a face's fallback src) is fetched here
    const std::unordered_map<std::string, HttpResponse>* downloaded = pageFontDownloads();
    auto fetch = [tabId, downloaded, token = pageToken()](const std::vector<std::string>& urls) {
        std::vector<std::future<HttpResponse>> inFlight;
        for (const auto& url : urls) {
            const HttpResponse* have = nullptr;
            if (downloaded) {
                auto found = downloaded->find(url);
                if (found != downloaded->end()) have = &found->second;
            }
            if (have) {
                std::promise<HttpResponse> ready;
                ready.set_value(*have);
                inFlight.push_back(ready.get_future());
                continue;
            }
            inFlight.push_back(std::async(std::launch::async, [url, tabId, token] {
                return asHttpResponse(brokerFetch(token, elementRequest(url, "font"), tabId));
            }));
        }
        std::vector<Zepra::Fonts::WebFontResponse> out;
        for (auto& f : inFlight) {
            HttpResponse r = f.get();
            Zepra::Fonts::WebFontResponse w;
            w.ok = r.success && (r.statusCode == 0 || (r.statusCode >= 200 && r.statusCode < 300)) && !r.data.empty();
            w.data.assign(r.data.begin(), r.data.end());
            w.error = w.ok ? "" : (r.error.empty() ? "HTTP " + std::to_string(r.statusCode) : r.error);
            out.push_back(std::move(w));
        }
        return out;
    };
    auto result = Zepra::Fonts::loadWebFonts(faces, &text, resolveUrl, fetch);
    for (const auto& m : result.messages) std::cerr << "[Fonts] " << m << std::endl;
    std::cout << "[Fonts] web fonts: " << result.loaded << " loaded, " << result.failed << " failed, "
              << result.skipped << " not needed by the text" << std::endl;
}

// background-image on a box: gradients are drawn from the CSS text over the
// background colour (gradient_raster.cpp); url() is loaded like an <img>
static void setBackgroundImage(LayoutBox* box, const CSSComputedStyle& style) {
    box->backgroundImage = style.backgroundImage;
    box->bgRepeat = style.backgroundRepeat;
    box->bgSize = style.backgroundSize;
    box->bgPosition = style.backgroundPosition;
    box->bgClip = style.backgroundClip;
    box->bgOrigin = style.backgroundOrigin;
    if (ZepraBrowser::isGradientBackground(style.backgroundImage)) {
        box->hasBgGradient = true;
        return;
    }
    std::string url = ZepraBrowser::cssUrl(style.backgroundImage);
    if (url.empty()) return;
    ZepraBrowser::g_lazyImageLoader.queueBackground(box, resolveUrl(g_currentUrl, url), g_activeTabId, imageRequester());
}

// The natural size an SVG states (width/height, else its viewBox), or 0
static void svgNaturalSize(const std::string& svg, float& w, float& h) {
    w = h = 0;
    size_t open = svg.find("<svg");
    if (open == std::string::npos) return;
    size_t close = svg.find('>', open);
    std::string tag = svg.substr(open, close == std::string::npos ? std::string::npos : close - open);
    auto attr = [&tag](const char* name) -> std::string {
        std::string key = std::string(" ") + name + "=";
        size_t at = tag.find(key);
        if (at == std::string::npos) return "";
        at += key.size();
        if (at >= tag.size()) return "";
        char quote = tag[at];
        if (quote != '"' && quote != '\'') return "";
        size_t end = tag.find(quote, at + 1);
        return end == std::string::npos ? "" : tag.substr(at + 1, end - at - 1);
    };
    auto number = [](const std::string& v) -> float {
        if (v.empty() || v.back() == '%') return 0;
        return std::strtof(v.c_str(), nullptr);
    };
    w = number(attr("width"));
    h = number(attr("height"));
    if (w > 0 && h > 0) return;
    std::istringstream box(attr("viewBox"));
    float vx, vy, vw, vh;
    if (box >> vx >> vy >> vw >> vh && vw > 0 && vh > 0) {
        if (w > 0) { h = w * vh / vw; return; }
        if (h > 0) { w = h * vw / vh; return; }
        w = vw;
        h = vh;
    }
}

// mask-image on a box (CSS Masking 1): a data: SVG is decoded here, a url()
// loaded like a background image; only SVG masks are drawn
static void setMaskImage(LayoutBox* box, const CSSComputedStyle& style) {
    box->maskGradient.clear();
    if (style.maskImage.empty() || style.maskImage == "none") return;
    std::string url = ZepraBrowser::cssUrl(style.maskImage);
    if (url.empty()) {
        // Gradient layers only: the box and its content are painted as a
        // layer that shows through their alpha (css_filter.h)
        if (ZepraBrowser::isGradientBackground(style.maskImage)) {
            box->maskGradient = style.maskImage;
            box->maskRepeat = style.maskRepeat;
            box->maskSize = style.maskSize;
            box->maskPosition = style.maskPosition;
        }
        return;
    }
    box->hasMask = true;
    box->maskRepeat = style.maskRepeat;
    box->maskSize = style.maskSize;
    box->maskPosition = style.maskPosition;
    if (url.compare(0, 5, "data:") == 0) {
        std::vector<uint8_t> bytes;
        std::string type;
        if (Zepra::WebCore::decodeDataUrl(url, bytes, type) && type.find("svg") != std::string::npos) {
            box->maskSvgData.assign(bytes.begin(), bytes.end());
            svgNaturalSize(box->maskSvgData, box->maskNaturalWidth, box->maskNaturalHeight);
        } else {
            box->hasMask = false;   // a raster mask: not drawn
        }
        return;
    }
    ZepraBrowser::g_lazyImageLoader.queueMask(box, resolveUrl(g_currentUrl, url), g_activeTabId, imageRequester());
}

// Helper: Polyfill CSS shorthands (background -> background-color, etc.)
// Helper: Polyfill CSS shorthands (background -> background-color, etc.)
// Moved to css_utils.cpp

// Helper: Extract CSS from raw HTML (workaround for HTMLParser not adding style elements to head)
// Helper: Extract CSS from raw HTML
// Moved to css_utils.cpp

// Parse HTML with WebCore and extract styled content
#ifdef USE_WEBCORE
// Computes styles for g_document and rebuilds the layout box tree from it.
// Used on page load and when :hover/:active/:focus state changes; the DOM,
// scripts and scroll position are left untouched.
// DOM version (Zepra::WebCore::domMutationVersion) the layout tree reflects
static uint64_t g_layoutDomVersion = 0;
// CSS animations and transitions of the active page, sampled at the frame's
// time (milliseconds of a steady clock, set at the start of each frame)
static Zepra::WebCore::CSSAnimationController g_tabAnimations;
static Zepra::WebCore::CSSAnimationController* g_animations = &g_tabAnimations;   // a frame's page has its own
static double g_frameTimeMs = 0;
static double steadyMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}
// Another number after every layout pass over g_layoutRoot: positions may have
// moved. No two passes share one, not even those of different pages.
static uint64_t g_layoutPass = 0;
static uint64_t nextLayoutPass() {
    static uint64_t last = 0;
    return ++last;
}
static bool g_layoutPending = true;  // the tree was rebuilt and not laid out since

// The page's sheets follow its <style>/<link> elements (defined with the loader)
static void syncPageStyleSheets();
static float pageViewportHeight();

static void applyBoxStyle(LayoutBox* box, const CSSComputedStyle& style);
static void buildLayoutBoxes();
static void forgetPaintOnlyBackgrounds();

// Paint-only changes to elements of other pages than the one that took them:
// they wait until that page takes its own
static std::vector<DOMElement*> g_paintOnlyElsewhere;

/// The paint-only changes since the last call, of the page in place
static std::vector<DOMElement*> takePagePaintOnlyChanges() {
    std::vector<DOMElement*> changed = Zepra::WebCore::takePaintOnlyChanges();
    const DOMDocument* document = g_document.get();
    auto elsewhere = [document](DOMElement* element) { return element->ownerDocument() != document; };
    if (!g_paintOnlyElsewhere.empty()) {
        auto mine = std::stable_partition(g_paintOnlyElsewhere.begin(), g_paintOnlyElsewhere.end(), elsewhere);
        changed.insert(changed.end(), mine, g_paintOnlyElsewhere.end());
        g_paintOnlyElsewhere.erase(mine, g_paintOnlyElsewhere.end());
    }
    auto other = std::stable_partition(changed.begin(), changed.end(), [&](DOMElement* e) { return !elsewhere(e); });
    if (other != changed.end()) {
        if (tabHasFrames(frontTabId())) g_paintOnlyElsewhere.insert(g_paintOnlyElsewhere.end(), other, changed.end());
        changed.erase(other, changed.end());
    }
    return changed;
}

// What the last style pass cost (ZEPRA_STYLE_STATS)
static std::chrono::steady_clock::time_point g_styleStart;
static uint64_t g_stylesComputedBefore = 0;

// Computes every element's style (shadow trees bring their own <style> sheets)
static void restyleDocument() {
    // The new boxes take every element's current style
    takePagePaintOnlyChanges();
    forgetPaintOnlyBackgrounds();
    syncPageStyleSheets();
    g_cssEngine->syncShadowStyles(g_document.get());
    g_styleStart = std::chrono::steady_clock::now();
    g_stylesComputedBefore = g_cssEngine->styleStats().stylesComputed;
    g_cssEngine->computeStyles();
}

// Restyles; CSS animations and transitions follow the new styles. When that
// changes values other than opacity and transforms (a transition just
// started, an animation's first frame), the styles are computed once more, so
// that nothing shows the unanimated style. Whether it did
static bool restyleWithAnimations(double now) {
    restyleDocument();
    const uint64_t styledVersion = Zepra::WebCore::domMutationVersion();
    g_animations->update(g_document.get(), g_cssEngine->resolver(), now);
    g_animations->tick(now);
    if (Zepra::WebCore::domMutationVersion() == styledVersion) return false;
    restyleDocument();
    return true;
}

// Restyles and rebuilds the box tree, once
static void rebuildLayoutTree() {
    if (!g_document || !g_cssEngine) return;
    OwnChanges animated;
    // The boxes waiting for images are replaced (their loads go on)
    ZepraBrowser::g_lazyImageLoader.layoutTreeReplaced(g_activeTabId);
    // (a page load restyles before the frame's time is taken)
    const double now = std::max(g_frameTimeMs, steadyMs());
    const bool animatedLayout = restyleWithAnimations(now);
    buildLayoutBoxes();
    if (animatedLayout) g_animations->update(g_document.get(), g_cssEngine->resolver(), now);
}

// How a list numbers its next item
struct ListNumbering {
    int next = 1;
    int step = 1;
};
static std::unordered_map<const DOMElement*, ListNumbering> g_listNumbering;   // of the tree being built

static void buildLayoutBoxes() {
    g_layoutPainted = false;
    g_layoutPending = true;
    const auto& styleStart = g_styleStart;
    const uint64_t computedBefore = g_stylesComputedBefore;

    // Create layout root (Modular LayoutBox)
    g_focusedBox = nullptr;
    g_layoutRoot = std::make_unique<LayoutBox>();
    g_layoutRoot->type = LayoutType::Block;
    g_layoutRoot->paddingLeft = 8;
    g_layoutRoot->paddingRight = 8;
    g_layoutRoot->paddingTop = 8;
    g_layoutRoot->paddingBottom = 8;
    g_layoutRoot->width = (float)g_width;
    
    // The canvas takes <html>'s background, else <body>'s
    g_hasCanvasBg = false;
    {
        DOMElement* html = g_document->documentElement();
        const CSSComputedStyle* htmlStyle = html && g_cssEngine ? g_cssEngine->getComputedStyle(html) : nullptr;
        const CSSComputedStyle* bodyBgStyle =
            g_document->body() && g_cssEngine ? g_cssEngine->getComputedStyle(g_document->body()) : nullptr;
        const CSSComputedStyle* source = htmlStyle && !htmlStyle->backgroundColor.isTransparent() ? htmlStyle
                                       : bodyBgStyle && !bodyBgStyle->backgroundColor.isTransparent() ? bodyBgStyle
                                       : nullptr;
        if (source) {
            g_hasCanvasBg = true;
            g_canvasBgColor = cssColorToRGB(source->backgroundColor);
            g_canvasBgAlpha = static_cast<uint8_t>(source->backgroundColor.a);
        }
    }

    // Apply body CSS styles to layout root
    if (g_document->body()) {
        const CSSComputedStyle* bodyStyle = g_cssEngine->getComputedStyle(g_document->body());
        if (bodyStyle) {
            LayoutBox* root = g_layoutRoot.get();
            applyBoxStyle(root, *bodyStyle);
            if (root->type == LayoutType::InlineBlock) root->type = LayoutType::Block;
            // The canvas shows its background, and the viewport its overflow
            root->overflowX = root->overflowY = ZepraBrowser::kOverflowVisible;
            root->opacity = bodyStyle->opacity;
            root->floatType = root->clearType = 0;
            // Margins (clamp negative body margins: root is the initial containing block)
            root->marginTop = std::max(0.0f, root->marginTop);
            root->marginBottom = std::max(0.0f, root->marginBottom);
            root->marginLeft = std::max(0.0f, root->marginLeft);
            root->marginRight = std::max(0.0f, root->marginRight);
            root->marginTopAuto = root->marginBottomAuto = false;

            // Debug: body computed style
            // Removed Body CSS and LayoutRoot debug logging for performance
        }
    }
     
    // Build LayoutBox tree directly from DOM
    // The body's percentage height resolves against <html>'s height, which
    // is a percentage of the viewport (the initial containing block) or a
    // length; html's auto height leaves it indefinite (CSS 2.1 §10.5)
    {
        float rootBase = -1;
        DOMElement* html = g_document->documentElement();
        const CSSComputedStyle* htmlStyle = html && g_cssEngine ? g_cssEngine->getComputedStyle(html) : nullptr;
        if (htmlStyle) {
            const auto& h = htmlStyle->height;
            if (h.unit == Zepra::WebCore::CSSLength::Unit::Px) rootBase = h.value;
            else if (h.unit == Zepra::WebCore::CSSLength::Unit::Percent)
                rootBase = h.value / 100.0f * pageViewportHeight() + h.pxOffset;
        }
        ZepraBrowser::setRootPercentageBase(rootBase);
    }

    const auto buildStart = std::chrono::steady_clock::now();
    if (g_document->body()) {
        g_listNumbering.clear();
        buildLayoutFromDOM(g_document->body(), g_layoutRoot.get(), false, "", "");
    }
    const auto buildMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - buildStart).count();
    
    if (ZepraBrowser::Log::enabled(ZepraBrowser::Log::Perf)) {
        std::function<int(const LayoutBox&)> countBoxes = [&](const LayoutBox& b) -> int {
            int n = 1;
            for (const auto& c : b.children) n += countBoxes(c);
            return n;
        };
        std::cout << "[Layout] Built layout tree: " << countBoxes(*g_layoutRoot) << " total boxes, "
                  << g_layoutRoot->children.size() << " direct children (" << buildMs << " ms)" << std::endl;
    }
    // ZEPRA_STYLE_STATS=1: what the style pass of this rebuild cost
    if (CSSEngine::styleStatsEnabled()) {
        const auto& st = g_cssEngine->styleStats();
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - styleStart).count();
        std::cout << "[Style] pass " << st.passes << (g_cssEngine->lastPassFull() ? " full" : " targeted")
                  << (g_cssEngine->lastPassFull() ? std::string(" (") + g_cssEngine->lastPassReason() + ")" : std::string())
                  << ": dropped " << g_cssEngine->lastPassDropped() << ", computed "
                  << (st.stylesComputed - computedBefore) << " styles; build " << ms << " ms; totals: "
                  << st.fullPasses << " full, " << st.targetedPasses << " targeted, " << st.stylesComputed
                  << " computed, " << st.invalidationMs << " ms deciding" << std::endl;
    }
    // Scroll positions of elements that are no longer scroll containers
    // (removed or restyled) are dropped; the others carry over to the new boxes
    ZepraBrowser::elementScrollOffsets().prune(*g_layoutRoot, g_document.get());

    // Recorded after building, so any DOM writes made while building cannot
    // trigger a relayout on every frame
    g_layoutDomVersion = Zepra::WebCore::domMutationVersion();
}

static void setTransform(LayoutBox* box, const CSSComputedStyle& style);

// Boxes updated in place by paint-only changes (opacity, transforms) since
// the browser started; a full restyle and rebuild is "Built layout tree"
static uint64_t g_paintOnlyUpdates = 0;

// The background-color an element had before a paint-only change dropped
// its style (see the paint-only listener); compared with the new one
struct PaintOnlyBackground {
    uint32_t rgb = 0;
    uint8_t alpha = 0;
};
static std::unordered_map<const DOMElement*, PaintOnlyBackground> g_paintOnlyBgBefore;

static void notePaintOnlyBackground(DOMElement* element, const CSSComputedStyle* style) {
    if (!element || !style) return;
    g_paintOnlyBgBefore.emplace(element, PaintOnlyBackground{cssColorToRGB(style->backgroundColor),
                                                             style->backgroundColor.a});
}

static void forgetPaintOnlyBackgrounds() { g_paintOnlyBgBefore.clear(); }

// Elements whose opacity, transform or background-color properties changed,
// and nothing else (Zepra::WebCore::notePaintOnlyChange): their boxes take
// the new values in place. Nothing is restyled or rebuilt; the next paint
// shows them. When the DOM changed too, the rebuild that follows covers
// them. A background change on a box built with other rules (form controls,
// the root) restyles the page on the next frame instead.
static void applyPaintOnlyChanges() {
    std::vector<DOMElement*> changed = takePagePaintOnlyChanges();
    if (changed.empty() || !g_layoutRoot || !g_cssEngine) return;
    if (Zepra::WebCore::domMutationVersion() != g_layoutDomVersion) return;
    // Their transitions start (el.style.opacity = 0 under transition: opacity)
    // and take their first values now
    OwnChanges animated;
    g_animations->updateElements(g_document.get(), changed, g_cssEngine->resolver(), g_frameTimeMs);
    g_animations->tick(g_frameTimeMs);
    for (DOMElement* element : takePagePaintOnlyChanges()) {
        if (std::find(changed.begin(), changed.end(), element) == changed.end()) changed.push_back(element);
    }
    // A transition of something else than opacity or transforms restyles
    if (Zepra::WebCore::domMutationVersion() != g_layoutDomVersion) return;
    std::unordered_map<const DOMElement*, const CSSComputedStyle*> styles;
    for (DOMElement* element : changed) styles.emplace(element, nullptr);
    // What is inside an <svg> is in the picture its box paints: drawn again
    std::unordered_set<const DOMElement*> newPictures;
    for (DOMElement* element : changed) {
        const DOMElement* svg = Zepra::WebCore::SvgGeometry::viewportElement(element);
        while (const DOMElement* outer = svg ? Zepra::WebCore::SvgGeometry::viewportElement(svg) : nullptr) svg = outer;
        if (svg) newPictures.insert(svg);
    }
    // Elements whose background-color changed
    std::unordered_set<const DOMElement*> newBackground;
    bool restyle = false;
    for (DOMElement* element : changed) {
        auto before = g_paintOnlyBgBefore.find(element);
        if (before == g_paintOnlyBgBefore.end()) continue;
        const CSSComputedStyle* style = g_cssEngine->getComputedStyle(element);
        styles[element] = style;
        if (!style) continue;
        if (before->second.alpha == style->backgroundColor.a &&
            (style->backgroundColor.a == 0 || before->second.rgb == cssColorToRGB(style->backgroundColor)))
            continue;
        newBackground.insert(element);
        // The canvas takes <html>'s or <body>'s background
        if (g_document && (element == g_document->documentElement() || element == g_document->body())) restyle = true;
    }
    g_paintOnlyBgBefore.clear();
    std::vector<LayoutBox*> stack{g_layoutRoot.get()};
    while (!stack.empty()) {
        LayoutBox* box = stack.back();
        stack.pop_back();
        for (auto& child : box->children) stack.push_back(&child);
        if (!box->domElement || box->anonymous || box->type == LayoutType::Text) continue;
        if (!box->svgData.empty() && newPictures.count(box->domElement)) {
            box->svgData = Zepra::WebCore::SvgInline::serialize(box->domElement, g_cssEngine.get());
            box->svgKey.clear();
        }
        auto it = styles.find(box->domElement);
        if (it == styles.end()) continue;
        if (!it->second) it->second = g_cssEngine->getComputedStyle(box->domElement);
        const CSSComputedStyle* style = it->second;
        if (!style) continue;
        box->opacity = style->opacity;
        // Inline boxes are not transformable (CSS Transforms 1 §1)
        if (box->type != LayoutType::Inline) {
            box->transform.clear();
            box->transformOrigin.clear();
            setTransform(box, *style);
        }
        if (newBackground.count(box->domElement)) {
            if (!box->bgFromStyle) {
                restyle = true;
            } else {
                box->hasBgColor = !style->backgroundColor.isTransparent();
                box->bgColor = box->hasBgColor ? cssColorToRGB(style->backgroundColor) : box->bgColor;
                box->bgAlpha = box->hasBgColor ? style->backgroundColor.a : box->bgAlpha;
            }
        }
        g_paintOnlyUpdates++;
    }
    if (restyle) Zepra::WebCore::noteDomMutation();
    // Script geometry follows transforms: its index is built again
    g_layoutPass = nextLayoutPass();
}

static LayoutBox* findBoxForElement(LayoutBox* box, DOMElement* element) {
    if (!box || !element) return nullptr;
    if (box->domElement == element) return box;
    for (auto& child : box->children) {
        if (LayoutBox* found = findBoxForElement(&child, element)) return found;
    }
    return nullptr;
}

// Restyles and rebuilds the box tree of the current document (after script
// DOM changes or a :hover/:active/:focus change), keeping input focus.
// `releaseNodes` false: a script is running, which may still hold the nodes
// it removed; they are freed at the end of the frame's script work.
static void relayoutDocument(bool releaseNodes = true) {
    if (!g_document || !g_cssEngine) return;
    // The page that is over stays as it was painted: g_currentUrl is the next one's
    if (nextPageWaits(g_activeTabId)) return;
    DOMElement* focusedElement = g_focusedBox ? g_focusedBox->domElement : nullptr;
    rebuildLayoutTree();
    g_focusedBox = findBoxForElement(g_layoutRoot.get(), focusedElement);
    // No box points at the nodes scripts removed any more
    // (Script reads of geometry lay the page out while scripts are running, see
    // BrowserPageGeometry: they leave the removed nodes for the next frame)
    if (releaseNodes && g_scriptContext) g_scriptContext->releaseDetachedNodes();
}

// The image textures the boxes of a tree show
static void collectLiveTextures(const LayoutBox* root, std::unordered_set<uint32_t>& live) {
    std::vector<const LayoutBox*> stack;
    if (root) stack.push_back(root);
    while (!stack.empty()) {
        const LayoutBox* box = stack.back();
        stack.pop_back();
        if (box->textureId) live.insert(box->textureId);
        if (box->bgTextureId) live.insert(box->bgTextureId);
        for (const auto& child : box->children) stack.push_back(&child);
    }
}

static void collectFrameTextures(std::unordered_set<uint32_t>& live);   // page_frames.hpp

// Frees cached image textures that no tab's boxes show: those of closed
// tabs (`dropOrphans`) and, over the budget, the least recently used
static void trimImageTextures(bool dropOrphans) {
    std::unordered_set<uint32_t> live;
    collectLiveTextures(g_layoutRoot.get(), live);
    for (const Tab& tab : g_tabs) collectLiveTextures(tab.layoutRoot.get(), live);
    collectFrameTextures(live);
    const size_t freed = ZepraBrowser::g_lazyImageLoader.trimTextures(
        [&live](uint32_t texture) { return live.count(texture) > 0; }, dropOrphans);
    if (freed && ZepraBrowser::Log::enabled(ZepraBrowser::Log::Perf)) {
        std::cout << "[Images] freed " << (freed >> 10) << " KB of textures, "
                  << (ZepraBrowser::g_lazyImageLoader.textureBytes() >> 20) << " MB kept" << std::endl;
    }
}

// Element geometry, viewport and scrolling for page scripts (defined below)
static Zepra::WebCore::PageGeometry* pageGeometry();
// Media queries match the page viewport's size (defined below)
static void updateMediaViewport();

// ============================================================================
// PAGE LOADING
// ============================================================================
// A load is a state machine the frame loop drives (pumpPageLoad), so the
// window paints and takes input between its steps:
//  1. Styles: the HTML is parsed into a document kept aside, and a preload
//     scan requests every stylesheet and script in it at once (fetch pool).
//     The old page stays on screen until the new one's sheets are in.
//  2. Commit: the new document replaces the old one; styles, boxes: first
//     paint. Its script context is set up.
//  3. Scripts: the parser's scripts run in document order as their sources
//     arrive (ScriptContext::advanceParsing; a few ms of script per frame,
//     cut between scripts), then defer scripts, DOMContentLoaded, load.
// Fetch threads only move bytes (into ScriptContext's inbox or
// g_arrivedResources); DOM, CSS and JS are touched on the UI thread only.

// ZEPRA_TRACE_LOAD: the window load event of the page is still to come
static bool g_traceLoadPending = false;

/// What a tab's current page loads besides scripts: its style sheets and
/// web fonts (by tab id, so tab switches need not move it)
struct PageResources {
    uint64_t pageId = 0;
    FrameToken token;         // whose requests they are
    bool committed = false;   // its document is the tab's document
    std::unique_ptr<ZepraBrowser::PageStyleSheets> styles;
    std::unordered_map<std::string, HttpResponse> fonts;   // downloaded, by URL
    /// SVG files its <use href="sprite.svg#icon"> name, by URL: null while on
    /// their way and when they could not be loaded
    std::unordered_map<std::string, std::unique_ptr<DOMDocument>> sprites;
    std::unordered_set<std::string> fontsRequested;
    std::string fontsApplied;   // the font URLs the web fonts were last loaded from
    bool fontsDirty = false;    // sheets or downloads changed: check the fonts
};
static std::unordered_map<int, PageResources> g_pageResources;

/// A page between its HTML and DOMContentLoaded
struct PageLoad {
    enum class Phase { Styles, Scripts };
    Phase phase = Phase::Styles;
    uint64_t pageId = 0;
    FrameToken token;                        // the document's, for its requests and cookies
    std::string url;
    std::shared_ptr<const std::string> html;
    std::unique_ptr<DOMDocument> document;   // until it is committed
    /// The document's parser, stopped at its first script (null once the
    /// whole document is parsed, or with ZEPRA_PARSE_WHOLE=1)
    std::unique_ptr<Zepra::WebCore::HTMLDocumentParser> parser;
    /// While the parser is not done: the whole page parsed ahead (the
    /// preload scanner's view), for its sheets and scripts
    std::unique_ptr<DOMDocument> lookahead;
    bool scriptsStarted = false;             // advanceParsing ran once
    bool fromPost = false, userActed = false;   // a tab's page: what Tab will say of it
    PageSandbox sandbox;                     // a tab's page: its own, once it is shown
};
static std::unordered_map<int, PageLoad> g_pageLoads;
static bool nextPageWaits(int tabId) {
    if (g_frame && g_activeTabId == tabId) return false;   // (a frame's old page is gone at once)
    auto load = g_pageLoads.find(tabId);
    return load != g_pageLoads.end() && load->second.phase == PageLoad::Phase::Styles;
}
static uint64_t g_nextPageId = 1;

/// Style sheets and fonts that arrived, for the UI thread
struct ArrivedResource {
    int tabId = 0;
    uint64_t pageId = 0;
    bool font = false;
    std::string url;
    HttpResponse response;
    bool sprite = false;
};
static std::mutex g_arrivedMutex;
static std::vector<ArrivedResource> g_arrivedResources;

static PageResources* activePageResources() {
    auto it = g_pageResources.find(g_activeTabId);
    return it != g_pageResources.end() && it->second.committed ? &it->second : nullptr;
}

static const std::unordered_map<std::string, HttpResponse>* pageFontDownloads() {
    PageResources* res = activePageResources();
    return res ? &res->fonts : nullptr;
}

static bool otherFramesUseStyleAttributeSelectors();   // page_frames.hpp

static void syncPageStyleSheets() {
    PageResources* res = activePageResources();
    if (!res || !g_document || !g_cssEngine) return;
    if (res->styles->sync(g_document.get(), g_cssEngine.get())) res->fontsDirty = true;
    // Adding a style attribute restyles only for pages that select on it
    Zepra::WebCore::setStyleAttributeSelectorsInUse(g_cssEngine->usesStyleAttributeSelectors() ||
                                                    otherFramesUseStyleAttributeSelectors());
}

static bool responseOk(const HttpResponse& r) {
    return r.success && (r.statusCode == 0 || (r.statusCode >= 200 && r.statusCode < 300));
}

// A stylesheet or font for a page: the answer lands in g_arrivedResources
static void fetchPageResource(int tabId, uint64_t pageId, FrameToken token, bool font, const std::string& url) {
    fetchAsync(token, tabId, elementRequest(url, font ? "font" : "style"),
               font ? ZepraBrowser::FetchPool::Priority::Normal : ZepraBrowser::FetchPool::Priority::High,
               [tabId, pageId, font, url](HttpResponse response) {
                   std::lock_guard<std::mutex> lock(g_arrivedMutex);
                   g_arrivedResources.push_back({tabId, pageId, font, url, std::move(response)});
               });
}

// The element "sprite.svg#icon" names, for a <use> of the active page. The
// first time a file is named it is requested (same origin only, as in other
// browsers); the page is laid out again when it is there.
static const DOMElement* spriteElement(const std::string& href) {
    PageResources* res = activePageResources();
    const size_t hash = href.rfind('#');
    if (!res || hash == std::string::npos || hash == 0 || hash + 1 >= href.size()) return nullptr;
    const std::string url = resolveUrl(g_currentUrl, href.substr(0, hash));
    auto found = res->sprites.find(url);
    if (found == res->sprites.end()) {
        const bool local = url.compare(0, 5, "file:") == 0;
        res->sprites.emplace(url, nullptr);
        if (local ? g_currentUrl.compare(0, 5, "file:") != 0 : !ZepraBrowser::Security::sameOrigin(g_currentUrl, url)) return nullptr;
        Broker::PageRequest request = elementRequest(url, "image");
        if (!local) request.mode = "same-origin";   // (redirects too)
        fetchAsync(res->token, g_activeTabId, std::move(request), ZepraBrowser::FetchPool::Priority::Normal,
                   [tabId = g_activeTabId, pageId = res->pageId, url](HttpResponse response) {
                       std::lock_guard<std::mutex> lock(g_arrivedMutex);
                       g_arrivedResources.push_back({tabId, pageId, false, url, std::move(response), true});
                   });
        return nullptr;
    }
    return found->second ? found->second->getElementById(href.substr(hash + 1)) : nullptr;
}

// Hands the sheets and fonts that arrived to their pages; the active page
// is laid out again when one of its sheets came
static void takeArrivedResources() {
    std::vector<ArrivedResource> arrived;
    {
        std::lock_guard<std::mutex> lock(g_arrivedMutex);
        if (g_arrivedResources.empty()) return;
        arrived.swap(g_arrivedResources);
    }
    std::vector<int> restyle;   // the pages, by id
    for (ArrivedResource& a : arrived) {
        auto it = g_pageResources.find(a.tabId);
        if (it == g_pageResources.end() || it->second.pageId != a.pageId) continue;   // an old page's
        PageResources& res = it->second;
        if (a.font) {
            res.fonts[a.url] = std::move(a.response);
            res.fontsDirty = true;
            continue;
        }
        if (a.sprite) {
            if (!responseOk(a.response)) continue;
            // (a redirect may have left the origin)
            if (!a.response.finalUrl.empty() && a.url.compare(0, 5, "file:") != 0 &&
                !ZepraBrowser::Security::sameOrigin(a.url, a.response.finalUrl)) continue;
            Zepra::WebCore::HTMLParser parser;
            res.sprites[a.url] = parser.parse("<!doctype html><body>" + a.response.data);
            if (res.committed) restyle.push_back(a.tabId);
            continue;
        }
        if (!responseOk(a.response)) {
            std::cerr << "[CSS] Failed to load " << a.url << ": "
                      << (a.response.error.empty() ? "HTTP " + std::to_string(a.response.statusCode) : a.response.error)
                      << std::endl;
        }
        bool ok = responseOk(a.response);
        res.styles->resourceArrived(a.url, ok, std::move(a.response.data), a.response.finalUrl);
        if (res.committed) restyle.push_back(a.tabId);
    }
    std::sort(restyle.begin(), restyle.end());
    restyle.erase(std::unique(restyle.begin(), restyle.end()), restyle.end());
    for (int pageId : restyle) {
        PageScope page(pageId);
        if (page && g_layoutRoot) relayoutDocument(true);
    }
}

// The text a page shows, for @font-face unicode-range
static Zepra::Fonts::TextCoverage pageTextCoverage() {
    Zepra::Fonts::TextCoverage text;
    if (!g_document) return text;
    std::function<void(DOMNode*)> collect = [&](DOMNode* node) {
        if (auto* t = dynamic_cast<DOMText*>(node)) text.addUtf8(t->data());
        for (const auto& child : node->childNodes()) collect(child.get());
    };
    if (g_document->body()) collect(g_document->body());
    if (auto* head = g_document->head()) {
        for (const auto& child : head->childNodes()) {
            auto* el = dynamic_cast<DOMElement*>(child.get());
            if (!el) continue;
            std::string tag = el->tagName();
            std::transform(tag.begin(), tag.end(), tag.begin(), ::tolower);
            if (tag == "title") collect(el);
        }
    }
    return text;
}

// The font files loadWebFonts will want: each face the text uses, its first
// downloadable source (a face that turns out to need its next source
// downloads that one itself)
static std::vector<std::string> wantedFontUrls() {
    std::vector<std::string> urls;
    if (!g_cssEngine) return urls;
    auto faces = g_cssEngine->fontFaces();
    if (faces.empty()) return urls;
    Zepra::Fonts::TextCoverage text = pageTextCoverage();
    std::unordered_set<std::string> seen;
    for (const auto& face : faces) {
        if (!text.wants(face.descriptors)) continue;
        for (const auto& src : face.descriptors.sources) {
            if (src.isLocal || src.url.compare(0, 5, "data:") == 0) continue;
            bool formatOk = src.formats.empty();
            for (const auto& f : src.formats) {
                if (Zepra::Fonts::isSupportedFontFormatHint(f)) formatOk = true;
            }
            if (!formatOk || !Zepra::Fonts::isSupportedFontTech(src.techs)) continue;
            std::string url = resolveUrl(face.baseUrl, src.url);
            if (seen.insert(url).second) urls.push_back(url);
            break;
        }
    }
    return urls;
}

// Web fonts load in the background: the page paints with fallback fonts
// and is laid out again once every font it wants has arrived
static void pumpPageFonts() {
    PageResources* res = activePageResources();
    if (!res || !res->fontsDirty || !g_document || !g_cssEngine) return;
    res->fontsDirty = false;
    std::vector<std::string> wanted = wantedFontUrls();
    bool missing = false;
    std::string key;
    for (const auto& url : wanted) {
        key += url + "\n";
        if (res->fonts.count(url)) continue;
        missing = true;
        if (res->fontsRequested.insert(url).second) fetchPageResource(g_activeTabId, res->pageId, res->token, true, url);
    }
    if (missing || key == res->fontsApplied) return;   // an arrival sets fontsDirty again
    res->fontsApplied = key;
    ZepraBrowser::LoadTrace::mark("web fonts arrived (" + std::to_string(wanted.size()) + ")");
    loadPageWebFonts();
    // Font-relative values are computed with the fonts there are
    g_cssEngine->invalidate();
    relayoutDocument(true);
}

// load/error at <link rel=stylesheet> elements whose sheet arrived, as tasks
static void fireLinkEvents() {
    PageResources* res = activePageResources();
    if (!res || !g_scriptContext || !g_document) return;
    // The parser's links load before its first script runs; their events
    // come once scripts had a chance to listen (the order is a race in
    // browsers too, but the first head script usually wins it)
    auto load = g_pageLoads.find(g_activeTabId);
    if (load != g_pageLoads.end() && !load->second.scriptsStarted) return;
    auto events = res->styles->takeLinkEvents();
    if (events.empty()) return;
    // Only at links still in the document (a removed one may be freed)
    std::unordered_set<DOMElement*> connected;
    std::function<void(DOMNode*)> collect = [&](DOMNode* node) {
        for (const auto& child : node->childNodes()) {
            if (auto* el = dynamic_cast<DOMElement*>(child.get())) {
                connected.insert(el);
                collect(el);
            }
        }
    };
    collect(g_document.get());
    for (const auto& [element, ok] : events) {
        if (connected.count(element)) g_scriptContext->fireElementEvent(element, ok ? "load" : "error");
    }
}

static void commitPageLoad(int tabId, PageLoad& load);
static void holdPagesOfTab(int tabId);   // page_frames.hpp

// How long the script tasks of a page (and those of its frames) may take in
// this frame: about as long as the rest of the last frame did. A page that
// takes long to restyle, lay out and paint then splits its time evenly
// between scripts and drawing, and one that does not answers input quickly.
static double g_lastFrameMs = 0;    // render() as a whole
static double g_scriptTurnMs = 0;   // of that, in ScriptTurns
struct ScriptTurn {
    using Clock = std::chrono::steady_clock;
    static constexpr double kLeastMs = 8, kMostMs = 100, kHiddenMs = 125;
    static double lengthMs;   // this frame's, set as it begins
    const Clock::time_point start = Clock::now();
    const Clock::time_point deadline;
    ScriptTurn() : ScriptTurn(endFromNow()) {}
    explicit ScriptTurn(Clock::time_point end) : deadline(end) {}   // one that others take part in
    ScriptTurn(const ScriptTurn&) = delete;
    ~ScriptTurn() { g_scriptTurnMs += std::chrono::duration<double, std::milli>(Clock::now() - start).count(); }

    static Clock::time_point endFromNow() { return Clock::now() + std::chrono::microseconds(static_cast<int64_t>(lengthMs * 1000)); }
    static void frameBegins() {
        // (a hidden window has four frames a second and paints none: half the time is the scripts')
        lengthMs = NXRender::windowVisible() ? std::clamp(g_lastFrameMs - g_scriptTurnMs, kLeastMs, kMostMs) : kHiddenMs;
        g_scriptTurnMs = 0;
    }
};
double ScriptTurn::lengthMs = ScriptTurn::kLeastMs;

static void frameLoadedWithoutScripts();   // page_frames.hpp

// Moves the active tab's load on: commits it once its sheets are in, then
// runs its parser scripts a slice at a time
static void pumpPageLoad() {
    auto it = g_pageLoads.find(g_activeTabId);
    if (it == g_pageLoads.end()) return;
    PageLoad& load = it->second;
    if (load.phase == PageLoad::Phase::Styles) {
        auto res = g_pageResources.find(g_activeTabId);
        if (res != g_pageResources.end() && res->second.pageId == load.pageId &&
            !res->second.styles->allSettled(load.lookahead ? load.lookahead.get() : load.document.get())) {
            return;
        }
        ZepraBrowser::LoadTrace::mark("stylesheets loaded");
        commitPageLoad(g_activeTabId, load);
        return;   // paint first
    }
    if (!g_scriptContext) {
        g_pageLoads.erase(it);
        frameLoadedWithoutScripts();
        return;
    }
    // A slice of script work, then the frame goes on (a single script can
    // still take longer: scripts are not interrupted). The slice is as long
    // as the rest of the last frame took (8..250 ms): on a big page whose
    // restyle, layout and paint take a long time, a fixed 8 ms ran one
    // script per frame and MDN took half a minute to start its scripts; this
    // way the loading page splits its time about evenly with rendering.
    using Clock = std::chrono::steady_clock;
    static Clock::time_point lastSliceEnd;
    const Clock::time_point sliceStart = Clock::now();
    auto rest = lastSliceEnd == Clock::time_point{} ? std::chrono::milliseconds(0)
              : std::chrono::duration_cast<std::chrono::milliseconds>(sliceStart - lastSliceEnd);
    const auto scriptSlice = std::clamp(rest, std::chrono::milliseconds(8), std::chrono::milliseconds(250));
    load.scriptsStarted = true;
    const uint64_t versionBefore = Zepra::WebCore::domMutationVersion();
    const bool parsed = g_scriptContext->advanceParsing(sliceStart + scriptSlice);
    lastSliceEnd = Clock::now();
    // The parser added text: the web fonts it needs may be new
    if (Zepra::WebCore::domMutationVersion() != versionBefore) {
        if (PageResources* res = activePageResources()) res->fontsDirty = true;
    }
    if (!parsed) return;
    ZepraBrowser::LoadTrace::mark("DOMContentLoaded");
    if (!g_frame) g_traceLoadPending = true;
    std::cout << "[JS] DOMContentLoaded fired; window load "
              << (g_scriptContext->pendingScriptCount() ? "waits for " + std::to_string(g_scriptContext->pendingScriptCount()) + " script(s)" : std::string("fired"))
              << std::endl;
    g_pageLoads.erase(g_activeTabId);   // (scripts may have added frames, which load too: `it` is old)
}

/// Whose document is parsed
enum class DocumentSource {
    BrowserPage,   ///< made by the browser (the start page, Extensions, a blank frame)
    ErrorPage,     ///< the browser's page for a load that failed
    LocalFile,     ///< a file: URL
    Site,          ///< anything else
};

/// The source of a document that was loaded from `url`
static DocumentSource documentSourceOf(const std::string& url) {
    return ZepraBrowser::Security::schemeOf(url) == "file" ? DocumentSource::LocalFile : DocumentSource::Site;
}

// Starts loading `html` as the active tab's page (see PAGE LOADING): parses
// it, requests its sheets and scripts, and commits it as soon as nothing
// blocks rendering (at once for a page without external sheets)
void parseWithWebCore(const std::string& html, DocumentSource source) {
    if (isolating()) {
        // (whoever loads a document has sent it elsewhere by now)
        if (source == DocumentSource::Site) {
            std::cerr << "[Isolation] a document of a site is not parsed in the browser" << std::endl;
            return;
        }
        if (Tab* tab = g_frame ? nullptr : activeTab()) dropRemotePage(*tab);
    }
    const int tabId = g_activeTabId;
    PageLoad load;
    load.pageId = g_nextPageId++;
    load.url = g_currentUrl;
    load.html = std::make_shared<const std::string>(html);
    if (const Tab* tab = g_frame ? nullptr : activeTab()) {
        load.fromPost = tab->nextFromPost;
        load.userActed = tab->nextUserActed;
    }
    if (!g_frame) load.sandbox = nextTabSandbox();   // (the page still shown has another)

    // The document's own parser runs up to its first script now; scripts
    // then run as it reaches them (ScriptContext::advanceParsing), each
    // seeing the tree built so far. ZEPRA_PARSE_WHOLE=1: the old way, the
    // whole page parsed before any script runs.
    static const bool parseWhole = [] {
        const char* v = std::getenv("ZEPRA_PARSE_WHOLE");
        return v && *v && *v != '0';
    }();
    // Without scripts the content of <noscript> is part of the page
    const bool scripting = !(g_frame ? frameForbidsScripts() : load.sandbox.flags.scripts);
    if (parseWhole) {
        HTMLParser parser;
        load.document = parser.parse(html, scripting);
    } else {
        load.parser = std::make_unique<Zepra::WebCore::HTMLDocumentParser>(html, scripting);
        load.parser->pump();
        load.document = load.parser->releaseDocument();
        if (load.parser->done()) {
            load.parser.reset();
        } else {
            // The preload scan and the render-blocking sheets look at the
            // whole page, as a browser's preload scanner does
            HTMLParser lookahead;
            load.lookahead = lookahead.parse(html, scripting);
        }
    }
    if (!load.document) {
        std::cerr << "[WebCore] Failed to parse HTML" << std::endl;
        return;
    }
    DOMDocument* document = load.lookahead ? load.lookahead.get() : load.document.get();

    // Preload scan: every sheet and script the document names, requested
    // now and in parallel (render-blocking sheets first); the loads below
    // find them on the way or done
    const FrameToken token = load.token = registerDocument(g_frame ? frameHasOpaqueOrigin() : load.sandbox.flags.opaqueOrigin);
    size_t sheets = 0, scripts = 0;
    bool hasStyleElement = false;
    {
        using Priority = ZepraBrowser::FetchPool::Priority;
        // As ScriptContext::startScriptFetch asks for it
        const auto scriptRequest = [](const DOMElement& element, const std::string& url, bool module) {
            if (!module && !element.hasAttribute("crossorigin")) return elementRequest(url, "script");
            return moduleRequest(url, element.getAttribute("crossorigin") == "use-credentials" ? "include" : "same-origin");
        };
        std::function<void(DOMNode*)> scan = [&](DOMNode* node) {
            if (auto* el = dynamic_cast<DOMElement*>(node)) {
                std::string tag = el->tagName();
                std::transform(tag.begin(), tag.end(), tag.begin(), ::tolower);
                if (tag == "style") {
                    hasStyleElement = true;
                } else if (tag == "link") {
                    std::string rel = el->getAttribute("rel");
                    std::transform(rel.begin(), rel.end(), rel.begin(), ::tolower);
                    std::string as = el->getAttribute("as");
                    std::transform(as.begin(), as.end(), as.begin(), ::tolower);
                    std::string href = el->getAttribute("href");
                    if (href.empty()) {
                    } else if (rel.find("stylesheet") != std::string::npos ||
                               (rel.find("preload") != std::string::npos && as == "style")) {
                        prefetchResource(token, tabId, elementRequest(resolveUrl(g_currentUrl, href), "style"), Priority::High);
                        sheets++;
                    } else if (scripting && rel.find("preload") != std::string::npos && as == "script") {
                        prefetchResource(token, tabId, scriptRequest(*el, resolveUrl(g_currentUrl, href), false), Priority::Normal);
                        scripts++;
                    }
                } else if (tag == "script") {
                    std::string type = el->getAttribute("type");
                    std::string src = el->getAttribute("src");
                    bool runnable = type.empty() || type == "text/javascript" || type == "application/javascript" || type == "module";
                    if (scripting && runnable && !src.empty()) {
                        const std::string url = resolveUrl(g_currentUrl, src);
                        prefetchResource(token, tabId, scriptRequest(*el, url, type == "module"),
                                         el->hasAttribute("async") ? Priority::Low : Priority::Normal);
                        scripts++;
                    }
                }
            }
            for (const auto& child : node->childNodes()) scan(child.get());
        };
        scan(document);
    }

    // The raw-HTML fallback: <style> text when the parser kept no <style> element
    std::vector<std::string> extraSheets;
    if (!hasStyleElement) extraSheets = extractStylesFromRawHTML(html);
    // What the packs that are on hide and restyle on this site
    std::string packCss = !inPageProcess() ? packRules()->styleFor(load.url) : g_frame ? std::string() : ToBrowser::packCss();
    if (!packCss.empty()) extraSheets.push_back(std::move(packCss));

    PageResources res;
    res.pageId = load.pageId;
    res.token = token;
    uint64_t pageId = load.pageId;
    res.styles = std::make_unique<ZepraBrowser::PageStyleSheets>(
        load.url,
        [tabId, pageId, token](const std::string& url) { fetchPageResource(tabId, pageId, token, false, url); },
        [](const std::string& base, const std::string& href) { return resolveUrl(base, href); });
    res.styles->setExtraSheets(std::move(extraSheets));
    res.styles->requestSheets(document);
    g_pageResources[tabId] = std::move(res);
    ZepraBrowser::LoadTrace::mark("parsed; preload " + std::to_string(sheets) + " sheet(s), " +
                                  std::to_string(scripts) + " script(s)");

    g_pageLoads[tabId] = std::move(load);
    if (!g_frame) takeArrivedResources();   // (a frame may be made while a script runs: no page is laid out now)
    pumpPageLoad();
    // Until its style sheets are in, the page before is still painted. It is
    // over all the same: nothing of it runs on, in a tab that has the address
    // of the next one.
    if (!g_frame && nextPageWaits(tabId)) holdPagesOfTab(tabId);
}

// Of page_frames.hpp: what a commit in a frame, or in a tab with frames, does besides
static void dropPagesOfTab(int tabId, std::unique_ptr<DOMDocument>& document, std::unique_ptr<CSSEngine>& css,
                           std::unique_ptr<LayoutBox>& boxes, std::unique_ptr<ScriptContext>& scripts);
static bool frameWaitsForScripts(bool parsed);
static void connectFrameScripts();
static bool frameHasOpaqueOrigin();
static bool frameForbidsForms();
static bool frameMayNotOpenTabs(int pageId, const std::string& url);
static std::string frameDocumentUrl();
static Zepra::WebCore::PageGeometry* geometryOfPage();
static bool frameTargeted(int pageId, const std::string& target);
static void submitToFrame(int pageId, const std::string& url, const std::string& target, const NavigationPost* post,
                          bool form);
static bool documentLoaded(int pageId);
static void connectPageHistory();   // page_history.hpp
static bool frameShowsDocument(int pageId, uint64_t documentId);
static bool noteFrameNavigation(int pageId, uint64_t documentId, const Zepra::WebCore::NavigationRequest& request);
static void noteShownUrl(Tab& tab, const std::string& url);   // browser_panels.hpp
static void frameDocumentCommitted(uint64_t documentId);
static void startPageScripts(int tabId, PageLoad& load);

// The load's document becomes the page: styles, boxes, script context
static void commitPageLoad(int tabId, PageLoad& load) {
    PageResources& res = g_pageResources[tabId];
    if (!g_frame && g_currentUrl != load.url) {   // (its tab was left and is on its way to yet another page)
        g_currentUrl = load.url;
        g_displayUrl = getDisplayUrl(load.url);
        if (!g_addressFocused) g_addressInput = g_displayUrl;
    }
    documentCommitted(tabId, load.token);
    // The pages in the old page's frames, and what they share with it, go as one
    if (!g_frame) {
        dropPagesOfTab(tabId, g_document, g_cssEngine, g_layoutRoot, g_scriptContext);
        tabDocumentCommitted(tabId, load.sandbox);
    }
    updateMediaViewport();
    Zepra::WebCore::clearContainers();  // the old page's elements are going
    // CRITICAL: Cancel this tab's pending image loads before clearing its layout boxes
    // Prevents use-after-free when worker threads hold stale pointers; other
    // tabs keep their boxes (and their loads) in Tab::layoutRoot
    ZepraBrowser::g_lazyImageLoader.cancelTab(tabId);
    ZepraBrowser::g_lazyImageLoader.releaseTab(tabId);
    ZepraBrowser::g_lazyImageLoader.newPageLoad();
    // The old document's elements are about to be destroyed
    Zepra::WebCore::interactionState() = {};
    g_animations->clear();
    // A new page starts at the top; a reload stays where it was
    for (Tab& t : g_tabs) {
        if (t.id != tabId) continue;
        if (!t.keepScrollOnCommit) t.scrollY = 0;
        t.keepScrollOnCommit = false;
    }
    g_document = std::move(load.document);
    if (g_frame) frameDocumentCommitted(load.pageId);

    // Initialize CSS engine
    g_cssEngine = std::make_unique<CSSEngine>();
    g_cssEngine->initialize(g_document.get());
    // @import rules load their sheets as <link> sheets do (fetched already)
    g_cssEngine->setBaseUrl(load.url);
    g_cssEngine->setImportFetcher(res.styles->importFetcher());
    // Load user-agent stylesheet (browser defaults)
    g_cssEngine->addStyleSheet(
        Zepra::WebCore::ZepraUAStylesheet::getStylesheet(),
        StyleOrigin::UserAgent
    );
    if (g_document->quirksMode()) {
        g_cssEngine->addStyleSheet(Zepra::WebCore::ZepraUAStylesheet::getQuirksStylesheet(),
                                   StyleOrigin::UserAgent);
    }
    res.committed = true;
    res.fontsDirty = true;
    Zepra::Fonts::FontManager::instance().clearWebFonts();

    // The author sheets come in with the style pass (PageStyleSheets::sync)
    rebuildLayoutTree();
    if (!g_frame) ZepraBrowser::LoadTrace::documentLaidOut();

    // Debug DOM children
    if (!g_frame && g_document->body()) {
        std::cout << "[DOM] body has " << g_document->body()->childNodes().size() << " children" << std::endl;
        for (size_t i = 0; i < g_document->body()->childNodes().size(); i++) {
            if (auto* el = dynamic_cast<DOMElement*>(g_document->body()->childNodes()[i].get())) {
                std::cout << "[DOM]   child: <" << el->tagName() << " class=\"" 
                          << el->getAttribute("class") << "\"> children=" 
                          << el->childNodes().size() << std::endl;
            }
        }
    }
    
    // A frame's page without scripts gets a window only when something needs it
    if (g_frame && frameWaitsForScripts(!load.parser)) {
        load.phase = PageLoad::Phase::Scripts;
        return;
    }
    startPageScripts(tabId, load);
}

// Brings the styles of the page in place up to date for a script that reads
// them, without building or laying out boxes. Transitions and animations
// follow, as at a frame: a style that a script reads is the one its next
// change starts from (CSS Transitions 1 §3). `styledVersion`: the DOM the
// styles were last computed for here.
static void updatePageStyles(uint64_t& styledVersion) {
    using Zepra::WebCore::domMutationVersion;
    if (domMutationVersion() == g_layoutDomVersion) {
        if (g_layoutRoot) applyPaintOnlyChanges();
    } else if (domMutationVersion() == styledVersion) {
        // (the boxes are built anew anyway: nothing to apply to them)
        if (const std::vector<DOMElement*> changed = takePagePaintOnlyChanges(); !changed.empty()) {
            OwnChanges animated;
            const double now = std::max(g_frameTimeMs, steadyMs());
            g_animations->updateElements(g_document.get(), changed, g_cssEngine->resolver(), now);
            g_animations->tick(now);
        }
    }
    if (domMutationVersion() == g_layoutDomVersion || domMutationVersion() == styledVersion) return;
    OwnChanges animated;
    const double now = std::max(g_frameTimeMs, steadyMs());
    if (restyleWithAnimations(now)) g_animations->update(g_document.get(), g_cssEngine->resolver(), now);
    styledVersion = domMutationVersion();
}

// The page's window: its ScriptContext with everything the browser answers
// for it, and its parser scripts started. `pageId` is the tab's id, or a frame's.
static void startPageScripts(int pageId, PageLoad& load) {
    const std::string& html = *load.html;
    const uint64_t documentId = load.pageId;
    const bool framed = g_frame != nullptr;
    // Initialize ScriptContext and execute inline <script> tags
    forgetMediaOfPage();   // the old page's players go with its context
    g_scriptContext = std::make_unique<ScriptContext>();
    // The document these scripts are of, whatever the tab shows when what
    // they ask for is done: the broker knows it by its token and judges by it
    const FrameToken token = load.token;
    g_scriptContext->setPageServices(servicesOf(token));
    connectFrameScripts();
    
    // Route console output to this page's tab (by id: g_tabs reallocates as tabs open)
    const int pageTabId = tabOfPage(pageId);
    // Whose geometry and styles scripts read: this page's, whichever is in place then
    const int scopeId = framed ? pageId : 0;
    const uint64_t scopeDocument = framed ? documentId : 0;
    g_scriptContext->setConsoleMessageHandler(
        [pageTabId](const Zepra::WebCore::ConsoleMessage& msg) {
            if (inPageProcess()) {
                ToBrowser::console(msg);
                return;
            }
            for (Tab& t : g_tabs) {
                if (t.id == pageTabId) { t.logConsole(msg); break; }
            }
        });
    // navigator.userActivation and navigator.clipboard: the tab's user
    // activation, which a new page starts without
    ZepraBrowser::UA::resetForNewPage(pageId);
    g_scriptContext->setActivationQuery([pageId](bool sticky) {
        return sticky ? ZepraBrowser::UA::hasBeenActive(pageId) : ZepraBrowser::UA::hasTransientActivation(pageId);
    });

    g_scriptContext->initialize(g_document.get());
    g_scriptContext->setPageGeometry(geometryOfPage());
    g_scriptContext->setCssAnimations(g_animations, [] { return std::max(g_frameTimeMs, steadyMs()); });

    // getComputedStyle(): this page's styles, recomputed (not relaid out)
    // when scripts changed the DOM since they were computed
    CSSEngine* pageCss = g_cssEngine.get();
    const auto styledVersion = std::make_shared<uint64_t>(g_layoutDomVersion);
    const auto upToDate = [pageCss, scopeId, scopeDocument, styledVersion] {
        PageScope page(scopeId, scopeDocument);
        if (page && pageCss == g_cssEngine.get() && g_document) updatePageStyles(*styledVersion);
    };
    g_scriptContext->setPaintedImageSize([by = imageRequester()](const std::string& url, int& width, int& height) {
        return ZepraBrowser::g_lazyImageLoader.naturalSize(url, by, width, height);
    });
    g_scriptContext->setComputedStyleSource([pageCss, upToDate](DOMElement* element) -> const CSSComputedStyle* {
        upToDate();
        return pageCss->getComputedStyle(element);
    });
    g_scriptContext->setPseudoElementStyleSource(
        [pageCss, upToDate](DOMElement* element, const std::string& pseudo) -> const CSSComputedStyle* {
            upToDate();
            return pageCss->getPseudoElementStyle(element, pseudo);
        });

    // fetch()/XMLHttpRequest: the request runs on the fetch pool and is
    // recorded in this tab's Network panel; the script context settles the
    // promise on the main thread (processTimers). `pageAlive` lives as long
    // as the page's script context holds this handler: a request still
    // queued when the page goes (closed, navigated, asleep) is not sent.
    auto pageAlive = std::make_shared<char>(0);
    g_scriptContext->setFetchHandler(
        [pageId, pageAlive, token, fetchPageUrl = g_currentUrl](const Zepra::WebCore::FetchRequest& asked,
                                                                Zepra::WebCore::FetchDone done) {
            Broker::PageRequest request;
            request.url = resolveUrl(fetchPageUrl, asked.url);
            request.method = asked.method;
            request.headers = asked.headers;
            request.body = asked.body;
            // A media element's resource is the browser's to play, like an image's (RELEASE-HOOK WP6)
            request.destination = asked.image ? "image" : asked.media ? "video" : asked.xhr ? "xhr" : "";
            request.mode = asked.mode;
            request.credentials = asked.credentials;
            if (inPageProcess())
                if (const auto record = frameRegistry().lookup(token)) request.askedFrom = record->initiatorUrl();
            std::weak_ptr<char> alive = pageAlive;
            const std::string host = ZepraBrowser::FetchPool::hostOf(request.url);
            // A synchronous XHR holds the main thread: it goes first
            const auto priority = asked.synchronous ? ZepraBrowser::FetchPool::Priority::High
                                                    : ZepraBrowser::FetchPool::Priority::Normal;
            fetchPool().post(host, priority,
                             [pageId, token, request = std::move(request), keepalive = asked.keepalive, alive, aborted = asked.aborted,
                              done = std::move(done)] {
                Zepra::WebCore::FetchResponse response;
                if (alive.expired() || (aborted && aborted->load())) {
                    response.error = "Request cancelled";
                    done(std::move(response));
                    return;
                }
                Broker::PageResponse answer = brokerFetch(token, request, pageId, &response.refusal, keepalive);
                response.status = answer.status;
                response.statusText = std::move(answer.statusText);
                response.headers = std::move(answer.headers);
                response.body = std::move(answer.body);
                response.url = std::move(answer.url);
                response.error = std::move(answer.error);
                // (a picture's bytes are here to be drawn, not to be read)
                response.opaque = answer.opaque || (answer.tainted && request.destination == "image");
                done(std::move(response));
            });
        });

    // document.cookie
    g_scriptContext->domBindings()->setCookieAccess(
        [token] { return inPageProcess() ? ToBrowser::cookies(token) : cookieBroker().readForScript(token); },
        [token](const std::string& cookie) {
            if (inPageProcess()) ToBrowser::setCookie(token, cookie);
            else cookieBroker().writeFromScript(token, cookie);
        });

    // EventSource and WebSocket, the page's and its workers'
    Zepra::WebCore::setEventStreamHost(*g_scriptContext,
                                       inPageProcess() ? ToBrowser::noStreams() : streamBroker().streamsOf(token));
    Zepra::WebCore::setWebSocketHost(*g_scriptContext,
                                     inPageProcess() ? ToBrowser::noSockets() : streamBroker().socketsOf(token));

    // Form submissions no listener canceled navigate this tab (or open a new
    // one for target=_blank) once the script task that made them is over
    g_scriptContext->setSubmitHandler([pageId, documentId, framed, pageTabId, pageUrl = g_currentUrl,
                                       forbidden = frameForbidsForms()](const Zepra::WebCore::FormSubmission& form) {
        if (forbidden) {
            std::cerr << "[Security] a sandboxed page may not submit forms" << std::endl;
            return;
        }
        if (framed && !frameShowsDocument(pageId, documentId)) return;   // the form's page is gone
        std::string action = resolveUrl(pageUrl, form.action.empty() ? pageUrl : form.action);
        // In a frame, or into one
        if (frameTargeted(pageId, form.target)) {
            const NavigationPost post{form.body, form.contentType};
            if (form.method == "post") submitToFrame(pageId, action, form.target, &post, true);
            else if (form.method == "get")
                submitToFrame(pageId, Zepra::WebCore::formSubmissionUrl(action, form.body), form.target, nullptr, true);
            return;
        }
        if (form.target == "_blank" && frameMayNotOpenTabs(pageId, action)) return;
        // A new tab needs a click or key press, as window.open does (RELEASE-HOOK WP5)
        if (form.target == "_blank" && !mayOpenPopup(pageTabId, pageUrl)) {
            if (form.method != "post") notePopupBlocked(pageTabId, Zepra::WebCore::formSubmissionUrl(action, form.body));
            else notePopupBlocked(pageTabId, {});
            return;
        }
        // A page that submits its form while it still loads leaves no history
        // entry (HTML "submit", as for location below)
        const bool replace = form.target != "_blank" && !documentLoaded(pageId) &&
                             !ZepraBrowser::UA::hasTransientActivation(pageId);
        if (form.method == "post") {
            // The action URL as it is (its query stays), the data in the body
            submitLater({action, form.target == "_blank", pageTabId, true, {form.body, form.contentType}, pageInitiator(), replace});
            return;
        }
        if (form.method != "get") {
            std::cout << "[Form] " << form.method << " submissions are not supported yet: " << action << std::endl;
            return;
        }
        submitLater({Zepra::WebCore::formSubmissionUrl(action, form.body), form.target == "_blank", pageTabId, false, {},
                     pageInitiator(), replace});
    });

    startWindowFocus(pageId);

    // Links a script clicked, by the same rules
    g_scriptContext->setLinkHandler([pageId, documentId, framed, pageTabId](const std::string& href, const std::string& target,
                                                                            const std::optional<std::string>& download) {
        if (framed && !frameShowsDocument(pageId, documentId)) return;
        PageScope page(framed ? pageId : 0);
        if (!page) return;
        followScriptedLink(pageId, pageTabId, href, target, download);
    });

    // location.href = ..., assign/replace/reload load once the script task is
    // over; a fragment change or history.pushState only changes the address
    g_scriptContext->setNavigationHandler([pageId, documentId, framed, pageTabId, token,
                                           pageUrl = g_currentUrl](const Zepra::WebCore::NavigationRequest& request) {
        if (noteFrameNavigation(pageId, documentId, request) || framed) return;   // a frame's, also one that is gone
        if (request.kind == Zepra::WebCore::NavigationKind::SameDocument) {
            // pushState stays within the page's origin (the bindings check it too)
            if (!ZepraBrowser::Security::sameOrigin(pageUrl, request.url)) return;
            frameRegistry().setDocumentUrl(token, request.url);   // (of a tab behind, too)
            if (pageTabId != frontTabId()) return;
            PageScope page(0);   // (a script of a frame may be the one that asks)
            if (nextPageWaits(pageTabId)) return;   // the address is the next page's already
            g_currentUrl = request.url;
            g_displayUrl = getDisplayUrl(request.url);
            if (!g_addressFocused) g_addressInput = g_displayUrl;
            for (Tab& tab : g_tabs) {
                if (tab.id == pageTabId) noteShownUrl(tab, request.url);
            }
            return;
        }
        // A page that navigates in a loop is stopped (RELEASE-HOOK WP5)
        if (!ZepraBrowser::UA::allowScriptNavigation(pageTabId)) {
            static double warnedAt = -1e18;
            if (ZepraBrowser::UA::nowMs() - warnedAt > 10000) {
                warnedAt = ZepraBrowser::UA::nowMs();
                std::cerr << "[Navigation] Throttled script navigations of tab " << pageTabId << std::endl;
            }
            return;
        }
        // A page that goes on while it still loads, with no click or key press
        // of the user's, leaves no history entry (HTML 7.2.4)
        const bool replace = request.kind != Zepra::WebCore::NavigationKind::Assign ||
                             (!documentLoaded(pageId) && !ZepraBrowser::UA::hasTransientActivation(pageId));
        g_pendingScriptNavigation = {request.url, pageTabId, navigationInitiator(request.url), replace};
    });

    // alert/confirm/prompt, window.open, navigator.userActivation (RELEASE-HOOK WP5)
    if (!framed) pageAskingTabChanged(pageTabId, false);
    installPageDialogs(*g_scriptContext, pageTabId, g_currentUrl, pageId);
    // The tab's mute, autoplay policy, picture-in-picture requests (RELEASE-HOOK WP6)
    installPageMedia(*g_scriptContext, pageTabId, g_currentUrl, pageId);
    
    // Set location globals from current URL
    g_scriptContext->setPageUrl(framed ? frameDocumentUrl() : g_currentUrl);
    connectPageHistory();

    // An unloaded tab that comes back: its scroll position
    for (Tab& tab : g_tabs) {
        if (tab.id != pageId) continue;
        tab.pageTookTyping = false;
        tab.loadedFrom = load.url;
        tab.keptNoted = false;
        tab.fromPost = load.fromPost;
        tab.userActed = load.userActed;
        tab.scrollTo = tab.scrollFrom = 0;
        if (tab.unloaded && tab.unloaded->url == load.url) {
            tab.scrollY = 0;
            tab.scrollTo = tab.unloaded->scrollY;
            tab.scrollToUntilMs = steadyMs() + 10000;
        }
        if (!tab.isLoading) tab.unloaded.reset();   // (else it is for the page on its way)
    }
    
    // External scripts (the parser's and those scripts insert) load on the
    // fetch pool (a preloaded one is picked up there); the script context runs them from its queue
    // (prepareScript / runReadyScripts), never inside the call that asked
    const auto scriptFetcher = [pageId, token](auto requestFor) -> Zepra::WebCore::ScriptFetcher {
        return [pageId, token, requestFor](const std::string& url, Zepra::WebCore::ScriptFetchDone done) {
            fetchAsync(token, pageId, requestFor(url), ZepraBrowser::FetchPool::Priority::Normal,
                       [done = std::move(done)](HttpResponse response) {
                Zepra::WebCore::ScriptFetchResult result;
                result.ok = response.success;
                result.mutedErrors = response.tainted;
                result.body = std::move(response.data);
                if (!result.ok) {
                    result.error = !response.error.empty() ? response.error
                                                           : "HTTP " + std::to_string(response.statusCode);
                }
                done(std::move(result));
            });
        };
    };
    g_scriptContext->setScriptFetcher(scriptFetcher([](const std::string& url) { return elementRequest(url, "script"); }));
    g_scriptContext->setModuleFetchers(
        scriptFetcher([](const std::string& url) { return moduleRequest(url, "same-origin"); }),
        scriptFetcher([](const std::string& url) { return moduleRequest(url, "include"); }));
    // A worker's script is of the page's origin, after redirects too. (A local
    // page and the browser's own have none on the web: their files are theirs.)
    if (ZepraBrowser::Security::isHttpScheme(g_currentUrl))
        g_scriptContext->setWorkerScriptFetcher(scriptFetcher([](const std::string& url) { return elementRequest(url, "worker"); }));

    // Execute page scripts (inline + external). The document's text is kept
    // for the DevTools source view (inline scripts point into it).
    g_scriptContext->registerSource(load.url, html);
    if (!framed) syncDebugger(g_scriptContext.get(), pageId);   // breakpoints hold from its first script on
    // The parser's scripts, in document order (<head> ones define the
    // globals — ytcfg, __next_f, polyfills — that <body> ones call).
    // script_elements.cpp decides what runs now, after parsing, or once
    // loaded; pumpPageLoad() moves them on from the frame loop.
    // Lines count from the document, so console links land on the page source.
    std::shared_ptr<const std::string> source = load.html;
    auto firstLineOf = [source](DOMElement* script) -> uint32_t {
        if (script->hasAttribute("src")) return 1;
        std::string code = script->textContent();
        const std::string& page = *source;
        size_t at = code.empty() ? std::string::npos : page.find(code);
        if (at == std::string::npos) return 1;
        return 1 + (uint32_t)std::count(page.begin(), page.begin() + (long)at, '\n');
    };
    load.lookahead.reset();
    if (load.parser) g_scriptContext->beginParsing(std::move(load.parser), firstLineOf);
    else g_scriptContext->beginParsing(firstLineOf);
    load.phase = PageLoad::Phase::Scripts;
    ZepraBrowser::LoadTrace::mark("committed; parser scripts start");
}

// =============================================================================
// DIRECT DOM → LAYOUT (Firefox Frame Tree Pattern)
// =============================================================================

// Boxes paint one border colour: the colour of the first side that has a width
static int overflowKind(Zepra::WebCore::OverflowValue value) {
    using Zepra::WebCore::OverflowValue;
    switch (value) {
        case OverflowValue::Hidden: return ZepraBrowser::kOverflowHidden;
        case OverflowValue::Scroll: return ZepraBrowser::kOverflowScroll;
        case OverflowValue::Auto: return ZepraBrowser::kOverflowAuto;
        case OverflowValue::Clip: return ZepraBrowser::kOverflowClip;
        default: return ZepraBrowser::kOverflowVisible;
    }
}

// The border's colours and styles: one of each for the whole border while its
// sides are alike, else each side's own
static void setBorderPaint(LayoutBox* box, const CSSComputedStyle& style) {
    const float widths[4] = {style.borderTopWidth, style.borderRightWidth, style.borderBottomWidth, style.borderLeftWidth};
    const Zepra::WebCore::CSSColor colors[4] = {style.borderTopColor, style.borderRightColor, style.borderBottomColor,
                                                style.borderLeftColor};
    const Zepra::WebCore::BorderStyle styles[4] = {style.borderTopStyle, style.borderRightStyle, style.borderBottomStyle,
                                                   style.borderLeftStyle};
    int first = -1;
    box->sidesDiffer = false;
    for (int i = 0; i < 4; i++) {
        box->sideColor[i] = cssColorToRGB(colors[i]);
        box->sideAlpha[i] = colors[i].a;
        box->sideStyle[i] = (uint8_t)styles[i];
        if (widths[i] <= 0) continue;
        if (first < 0) first = i;
        else if (box->sideAlpha[i] != box->sideAlpha[first] || box->sideStyle[i] != box->sideStyle[first] ||
                 (box->sideAlpha[i] > 0 && box->sideColor[i] != box->sideColor[first]))
            box->sidesDiffer = true;
    }
    if (first < 0) return;
    box->borderColor = box->sideColor[first];
    box->borderAlpha = box->sideAlpha[first];
    box->borderVisible = box->borderAlpha > 0;
    box->borderStyle = box->sideStyle[first];
}

// The corner radii: one for all while the corners are alike, else each
static void setCornerRadii(LayoutBox* box, const CSSComputedStyle& style) {
    const float px[4] = {style.borderTopLeftRadius, style.borderTopRightRadius, style.borderBottomRightRadius,
                         style.borderBottomLeftRadius};
    const float percent[4] = {style.borderTopLeftRadiusPercent, style.borderTopRightRadiusPercent,
                              style.borderBottomRightRadiusPercent, style.borderBottomLeftRadiusPercent};
    const auto* vertical = style.effects && style.effects->verticalRadii ? style.effects.get() : nullptr;
    box->borderRadius = px[0];
    box->borderRadiusPercent = percent[0];
    // (borderRadius is replaced by the used radius when the box is painted, so
    // two radii a corner are always read from the declared ones)
    box->unevenRadii = vertical != nullptr;
    for (int i = 0; i < 4; i++) {
        box->cornerRadius[i] = px[i];
        box->cornerRadiusPercent[i] = percent[i];
        box->cornerRadiusY[i] = vertical ? vertical->verticalRadius[i] : -1;
        box->cornerRadiusPercentY[i] = vertical ? vertical->verticalRadiusPercent[i] : 0;
        if (px[i] != px[0] || percent[i] != percent[0] || box->cornerRadiusY[i] != box->cornerRadiusY[0] ||
            box->cornerRadiusPercentY[i] != box->cornerRadiusPercentY[0])
            box->unevenRadii = true;
    }
}

// outline-* on a box (an outline style of none or hidden draws nothing;
// auto, a focus ring, is drawn solid)
// The box's transform (CSS Transforms 1/2): translate, rotate and scale
// first, then the transform list; paint and hit testing apply it
static void setTransform(LayoutBox* box, const CSSComputedStyle& style) {
    // (each is as declared: the keywords are checked by the resolver)
    box->preserve3d = style.effects && style.effects->transformStyle == "preserve-3d";
    box->backfaceHidden = style.effects && style.effects->backfaceVisibility == "hidden";
    box->perspective = 0;
    if (!style.perspective.empty() && style.perspective != "none") {
        ZepraBrowser::TransformLength distance;
        if (ZepraBrowser::parseTransformLength(style.perspective, style.fontSize, distance) && distance.px >= 0)
            box->perspective = std::max(1.0f, distance.px);
        box->perspectiveOrigin = style.effects ? style.effects->perspectiveOrigin : std::string();
    }
    std::string functions = ZepraBrowser::individualTransformFunctions(style.translate, style.rotate, style.scale);
    std::string list = style.transform;
    std::string lowered = list;
    std::transform(lowered.begin(), lowered.end(), lowered.begin(), ::tolower);
    if (lowered == "none") list.clear();
    if (!functions.empty() && !list.empty()) functions += ' ';
    functions += list;
    // An invalid list is no transform (and no stacking context)
    ZepraBrowser::Affine check;
    if (functions.empty() || !ZepraBrowser::parseTransformList(functions, 0, 0, 16, check)) return;
    box->transform = functions;
    box->transformOrigin = style.transformOrigin;
}

// The blur(N) of a backdrop-filter list ("blur(12px) saturate(1.5)"), in
// px; 0 when it has none.
static float backdropBlurOf(const std::string& filter) {
    size_t at = filter.find("blur(");
    if (at == std::string::npos) return 0;
    const char* start = filter.c_str() + at + 5;
    char* end = nullptr;
    double v = std::strtod(start, &end);
    if (end == start || !std::isfinite(v) || v <= 0) return 0;
    std::string unit(end, std::min<size_t>(3, strlen(end)));
    if (unit.rfind("em", 0) == 0) v *= 16;
    return (float)std::min(v, 100.0);
}

static void setOutline(LayoutBox* box, const CSSComputedStyle& style) {
    Zepra::WebCore::BorderStyle b = Zepra::WebCore::BorderStyle::Solid;
    if (style.outlineStyle != "auto" && !Zepra::WebCore::parseBorderStyle(style.outlineStyle, b)) return;
    // none and hidden (X11 defines None as a macro here)
    if (b == Zepra::WebCore::BorderStyle{} || b == Zepra::WebCore::BorderStyle::Hidden) return;
    if (style.outlineWidth <= 0 || style.outlineColor.a == 0) return;
    // (`auto` is the browser's own ring, which may not be too thin to see)
    box->outlineWidth = style.outlineStyle == "auto" ? std::max(2.0f, (float)style.outlineWidth) : style.outlineWidth;
    box->outlineOffset = style.outlineOffset;
    box->outlineColor = cssColorToRGB(style.outlineColor);
    box->outlineAlpha = style.outlineColor.a;
    box->outlineStyle = (int)b;
}

// Table display values → table box types (CSS 2.1 §17.2)
// What a form control's box takes from the element's own style on top of
// the browser's drawing of the control: opacity, visibility, positioning
// and, for a checkbox or radio with appearance: none, no glyph (the page
// draws it from its own size, background and border). Pages hide a real
// control this way and paint a custom one (Wikipedia's menu toggles:
// position: absolute; opacity: 0 over their label).
static void applyPlacement(LayoutBox* box, const CSSComputedStyle& style);

static void applyControlStyle(LayoutBox* box, DOMElement* element) {
    if (!box || !element || !g_cssEngine) return;
    const CSSComputedStyle* style = g_cssEngine->getComputedStyle(element);
    if (!style) return;
    box->opacity = style->opacity;
    box->visibilityHidden = style->visibility == Visibility::Hidden;
    box->pointerEventsNone = style->pointerEvents == "none";
    box->boxSizing = (style->boxSizing == Zepra::WebCore::BoxSizing::BorderBox) ? 1 : 0;
    switch (style->position) {
        case PositionValue::Static:   box->positionType = 0; break;
        case PositionValue::Relative: box->positionType = 1; break;
        case PositionValue::Absolute: box->positionType = 2; break;
        case PositionValue::Fixed:    box->positionType = 3; break;
        case PositionValue::Sticky:   box->positionType = 4; break;
    }
    if (!style->top.isAuto()) box->cssTop = cssToLayout(style->top);
    if (!style->right.isAuto()) box->cssRight = cssToLayout(style->right);
    if (!style->bottom.isAuto()) box->cssBottom = cssToLayout(style->bottom);
    if (!style->left.isAuto()) box->cssLeft = cssToLayout(style->left);
    box->zIndex = style->zIndex;
    box->zIndexAuto = style->zIndexAuto;
    applyClipRect(box, *style);
    setOutline(box, *style);
    applyPlacement(box, *style);
    deferBoxModelLengths(box, *style);
    // Absolutely positioned boxes are blockified (CSS 2.1 sec. 9.7)
    if (box->positionType == 2 || box->positionType == 3) box->type = LayoutType::Block;

    const bool toggle = box->inputType == "checkbox" || box->inputType == "radio";
    // The size the page gives it, percentages included
    if (!style->width.isAuto() && style->width.value > 0) box->cssWidth = cssToLayout(style->width);
    if (!style->height.isAuto() && style->height.value > 0) box->cssHeight = cssToLayout(style->height);
    // A block of a set width stands by itself, where its margins put it (one
    // of automatic width is as wide as the control, not as its container)
    if (box->type == LayoutType::InlineBlock && box->cssWidth.isSet() && style->display == DisplayValue::Block)
        box->type = LayoutType::Block;
    if (!toggle) return;
    if (style->appearance == "none") {
        // No native look: the element's own box (CSS UI 4 sec. 7.1)
        box->text.clear();
        box->paddingTop = box->paddingRight = box->paddingBottom = box->paddingLeft = 0;
        box->width = style->width.isAuto() ? 0 : box->width;
        box->height = style->height.isAuto() ? 0 : box->height;
        box->hasBgColor = !style->backgroundColor.isTransparent();
        if (box->hasBgColor) {
            box->bgColor = cssColorToRGB(style->backgroundColor);
            box->bgAlpha = style->backgroundColor.a;
        }
        box->borderTop = style->borderTopWidth;
        box->borderRight = style->borderRightWidth;
        box->borderBottom = style->borderBottomWidth;
        box->borderLeft = style->borderLeftWidth;
        setBorderPaint(box, *style);
        setCornerRadii(box, *style);
    }
}

static void applyTableDisplay(LayoutBox* box, DOMElement* element, const std::string& tag,
                              const CSSComputedStyle* style) {
    switch (style->display) {
        case DisplayValue::Table:
        case DisplayValue::InlineTable:
            box->type = LayoutType::Table;
            // border-collapse is drawn as separated borders without spacing
            box->borderSpacingH = style->borderCollapse ? 0 : style->borderSpacingH;
            box->borderSpacingV = style->borderCollapse ? 0 : style->borderSpacingV;
            box->tableLayoutFixed = style->tableLayoutFixed;
            break;
        case DisplayValue::TableRowGroup:
        case DisplayValue::TableHeaderGroup:
        case DisplayValue::TableFooterGroup:
            box->type = LayoutType::TableRowGroup;
            box->rowGroupKind = style->display == DisplayValue::TableHeaderGroup ? 1
                              : style->display == DisplayValue::TableFooterGroup ? 2 : 0;
            break;
        case DisplayValue::TableRow:
            box->type = LayoutType::TableRow;
            break;
        case DisplayValue::TableCell: {
            box->type = LayoutType::TableCell;
            if (tag == "td" || tag == "th") {
                auto spanAttr = [&](const char* name, int fallback) {
                    std::string v = element->getAttribute(name);
                    if (v.empty()) return fallback;
                    try { return std::stoi(v); } catch (...) { return fallback; }
                };
                box->colSpan = std::max(1, spanAttr("colspan", 1));
                box->rowSpan = std::max(0, spanAttr("rowspan", 1));
            }
            const std::string& va = style->verticalAlign;
            box->verticalAlign = va == "top" ? 1 : va == "middle" ? 2 : va == "bottom" ? 3 : 0;
            box->noWrap = style->whiteSpace == "nowrap" || style->whiteSpace == "pre";
            break;
        }
        case DisplayValue::TableCaption:
            box->type = LayoutType::TableCaption;
            box->captionAtBottom = style->captionAtBottom;
            break;
        default:
            break;
    }
}

// Wraps [first, last) of parent's children in a new anonymous box of `type`
// that inherits the parent's text properties. splice keeps every moved box
// at the same address (image loads and focus point at them).
static LayoutBox* wrapInAnonymousBox(LayoutBox* parent, std::list<LayoutBox>::iterator first,
                                     std::list<LayoutBox>::iterator last, LayoutType type,
                                     const CSSComputedStyle* style) {
    auto it = parent->children.emplace(first);
    LayoutBox& box = *it;
    box.type = type;
    box.anonymous = true;
    box.domElement = parent->domElement;
    box.pointerEventsNone = parent->pointerEventsNone;
    box.visibilityHidden = parent->visibilityHidden;
    box.fontSize = parent->fontSize;
    box.lineHeight = parent->lineHeight;
    box.color = parent->color;
    box.colorAlpha = parent->colorAlpha;
    box.bold = parent->bold;
    box.italic = parent->italic;
    box.fontFamily = parent->fontFamily;
    box.fontWeight = parent->fontWeight;
    box.fontAxes = parent->fontAxes;
    box.textAlign = parent->textAlign;
    box.rtl = parent->rtl;
    box.textIndent = parent->textIndent;
    box.alignChildren = parent->alignChildren;
    if (type == LayoutType::Table && style && !style->borderCollapse) {
        box.borderSpacingH = style->borderSpacingH;
        box.borderSpacingV = style->borderSpacingV;
    }
    box.children.splice(box.children.end(), parent->children, first, last);
    return &box;
}

// Each run of text directly in a flex or grid container is an anonymous
// item (CSS Flexbox 1 §4); its elements are all block-level
static void wrapItemText(LayoutBox* container, const CSSComputedStyle* style) {
    auto& kids = container->children;
    for (auto it = kids.begin(); it != kids.end();) {
        if (it->type != LayoutType::Inline) { ++it; continue; }
        auto end = it;
        while (end != kids.end() && end->type == LayoutType::Inline) ++end;
        LayoutBox* item = wrapInAnonymousBox(container, it, end, LayoutType::Block, style);
        item->noWrap = container->noWrap;
        it = end;
    }
}

// X11 headers define None as a macro
#pragma push_macro("None")
#undef None
// CSS 2.1 §17.2.1: anonymous table, row and cell boxes around table parts
// whose parent box is of the wrong kind. Runs once a box's children exist.
static void fixupTableChildren(LayoutBox* parent, const CSSComputedStyle* style) {
    if (!parent) return;
    auto& kids = parent->children;
    auto wrapRuns = [&](auto belongs, LayoutType wrapper) {
        for (auto it = kids.begin(); it != kids.end();) {
            if (!belongs(it->type)) { ++it; continue; }
            auto end = it;
            while (end != kids.end() && belongs(end->type)) ++end;
            LayoutBox* box = wrapInAnonymousBox(parent, it, end, wrapper, style);
            fixupTableChildren(box, style);
            it = end;
        }
    };
    auto isCell = [](LayoutType t) { return t == LayoutType::TableCell; };
    auto isRow = [](LayoutType t) { return t == LayoutType::TableRow; };
    auto isProperTableChild = [](LayoutType t) {
        return t == LayoutType::TableRowGroup || t == LayoutType::TableRow || t == LayoutType::TableCaption;
    };
    switch (parent->type) {
        case LayoutType::Table:
            wrapRuns([&](LayoutType t) { return !isProperTableChild(t) && t != LayoutType::None; },
                     LayoutType::TableRow);
            break;
        case LayoutType::TableRowGroup:
            wrapRuns([&](LayoutType t) { return !isRow(t) && t != LayoutType::None; }, LayoutType::TableRow);
            break;
        case LayoutType::TableRow:
            wrapRuns([&](LayoutType t) { return !isCell(t) && t != LayoutType::None; }, LayoutType::TableCell);
            break;
        default:
            // Stray cells get a row, then stray rows, row groups and captions a table
            wrapRuns(isCell, LayoutType::TableRow);
            wrapRuns(isProperTableChild, LayoutType::Table);
            break;
    }
}

#pragma pop_macro("None")

// aspect-ratio: [ auto || <ratio> ] as width / height, 0 for none. Replaced
// elements with `auto` keep their own ratio once they have one
static float aspectRatioOf(const std::string& value, bool replaced) {
    if (value.empty()) return 0;
    if (replaced && value.find("auto") != std::string::npos) return 0;
    const char* p = value.c_str();
    while (*p && !std::isdigit((unsigned char)*p) && *p != '.') p++;
    char* end = nullptr;
    float w = std::strtof(p, &end);
    if (end == p) return 0;
    float h = 1;
    while (*end == ' ') end++;
    if (*end == '/') {
        const char* q = end + 1;
        h = std::strtof(q, &end);
        if (end == q) return 0;
    }
    return w > 0 && h > 0 && std::isfinite(w) && std::isfinite(h) ? w / h : 0;
}

// text-align as the layout numbers it: 0 left, 1 center, 2 right, 3 justify
static int textAlignOf(const CSSComputedStyle& style) {
    switch (style.textAlign) {
        case TextAlign::Start: return style.rtl ? 2 : 0;
        case TextAlign::End: return style.rtl ? 0 : 2;
        case TextAlign::Center: return 1;
        case TextAlign::Right: return 2;
        case TextAlign::Justify: return 3;
        default: return 0;
    }
}

// Where the box's text may break, and what of its white space is kept
// (white-space, overflow-wrap, word-break, tab-size)
static void setWrapping(LayoutBox* box, const CSSComputedStyle& style) {
    box->preserveSpaces = style.whiteSpace == "pre" || style.whiteSpace == "pre-wrap" ? 1
                        : style.whiteSpace == "break-spaces" ? 2 : 0;
    box->tabSize = style.tabSize;
    box->noWrap = style.whiteSpace == "nowrap" || style.whiteSpace == "pre";
    box->wordBreak = style.wordBreak == "break-all" ? 2
                   : style.wordBreak == "break-word" || style.overflowWrap != "normal" ? 1 : 0;
}

// vertical-align of an inline-level box (table cells have their own field)
static void setInlineAlign(LayoutBox* box, const CSSComputedStyle& style) {
    using ZepraBrowser::InlineAlign;
    const std::string& v = style.verticalAlign;
    static const std::unordered_map<std::string, InlineAlign> kKeywords = {
        {"baseline", InlineAlign::Baseline}, {"sub", InlineAlign::Sub},
        {"super", InlineAlign::Super},       {"text-top", InlineAlign::TextTop},
        {"middle", InlineAlign::Middle},     {"text-bottom", InlineAlign::TextBottom},
        {"top", InlineAlign::Top},           {"bottom", InlineAlign::Bottom}};
    auto found = kKeywords.find(v);
    if (found != kKeywords.end()) { box->inlineAlign = found->second; return; }
    Zepra::WebCore::CSSLengthContext context;
    context.fontSize = style.fontSize;
    auto length = Zepra::WebCore::CSSLength::parse(v, context);
    if (length.isAuto()) return;
    box->inlineAlign = InlineAlign::Length;
    box->inlineAlignLength = cssToLayout(length);
}

// text-shadow and font-variant-caps, which a box's text inherits. The petite
// capitals fonts may have are drawn as small ones.
static void setTextEffects(LayoutBox* box, const CSSComputedStyle& style) {
    using Zepra::WebCore::FontCaps;
    box->textShadow = style.textShadow;
    const FontCaps caps = style.fontCaps;
    box->smallCapsLower = caps == FontCaps::SmallCaps || caps == FontCaps::AllSmallCaps ||
                          caps == FontCaps::PetiteCaps || caps == FontCaps::AllPetiteCaps;
    box->smallCapsUpper = caps == FontCaps::AllSmallCaps || caps == FontCaps::AllPetiteCaps || caps == FontCaps::Unicase;
}

// The decorations on the text being built: those of its element and of the
// elements around it, down to the last box that keeps them out (CSS Text
// Decoration 3 §2)
static std::vector<ZepraBrowser::TextDecorationLines> g_textDecorations;

struct DecorationScope {
    std::vector<ZepraBrowser::TextDecorationLines> saved;
    // Entering an element's (or pseudo-element's) box
    explicit DecorationScope(const CSSComputedStyle* style) : saved(g_textDecorations) {
        using ZepraBrowser::TextDecorationLines;
        if (!style) return;
        const DisplayValue d = style->display;
        const bool atomic = d == DisplayValue::InlineBlock || d == DisplayValue::InlineFlex ||
                            d == DisplayValue::InlineGrid || d == DisplayValue::InlineTable;
        if (d != DisplayValue::Contents && (atomic || style->cssFloat != 0 || style->position == PositionValue::Absolute ||
                                            style->position == PositionValue::Fixed))
            g_textDecorations.clear();
        if (style->textDecoration.empty() || style->textDecoration == "none") return;
        TextDecorationLines own;
        auto has = [&](const char* line) { return style->textDecoration.find(line) != std::string::npos; };
        own.lines = static_cast<uint8_t>((has("underline") ? TextDecorationLines::Underline : 0) |
                                         (has("overline") ? TextDecorationLines::Overline : 0) |
                                         (has("line-through") ? TextDecorationLines::LineThrough : 0));
        if (!own.lines) return;
        own.style = static_cast<uint8_t>(style->textDecorationStyle);   // the same order
        const auto& color = style->textDecorationCurrentColor ? style->color : style->textDecorationColor;
        own.color = cssColorToRGB(color);
        own.alpha = color.a;
        const float em = style->fontSize;
        auto length = [em](const Zepra::WebCore::CSSLength& l) {
            return l.unit == Zepra::WebCore::CSSLength::Unit::Percent ? l.value / 100.0f * em + l.pxOffset : l.value;
        };
        own.thickness = style->textDecorationThickness.isAuto() ? em / 10 : length(style->textDecorationThickness);
        own.hasOffset = !style->textUnderlineOffset.isAuto();
        if (own.hasOffset) own.offset = length(style->textUnderlineOffset);
        g_textDecorations.push_back(own);
    }
    ~DecorationScope() { g_textDecorations = std::move(saved); }
    DecorationScope(const DecorationScope&) = delete;
    DecorationScope& operator=(const DecorationScope&) = delete;
};

// How a box takes its place among others: margins, limits of its size, float,
// and what a flex or grid container reads from its items. The same for every
// box, form controls included.
static void applyPlacement(LayoutBox* box, const CSSComputedStyle& style) {
    using namespace Zepra::WebCore;
    // Margins — transfer values and detect auto for centering
    box->marginTop = style.marginTop.isAuto() ? 0 : style.marginTop.value;
    box->marginBottom = style.marginBottom.isAuto() ? 0 : style.marginBottom.value;
    box->marginLeft = style.marginLeft.isAuto() ? 0 : style.marginLeft.value;
    box->marginRight = style.marginRight.isAuto() ? 0 : style.marginRight.value;
    box->marginLeftAuto = style.marginLeft.isAuto();
    box->marginRightAuto = style.marginRight.isAuto();
    box->marginTopAuto = style.marginTop.isAuto();
    box->marginBottomAuto = style.marginBottom.isAuto();

    // Min/max constraints
    box->cssMinWidth = cssToLayout(style.minWidth);
    box->cssMinHeight = cssToLayout(style.minHeight);
    box->cssMaxWidth = cssToLayout(style.maxWidth);
    box->cssMaxHeight = cssToLayout(style.maxHeight);
    box->aspectRatio = aspectRatioOf(style.aspectRatio, box->isImage);

    // Float
    box->floatType = style.cssFloat;
    box->clearType = style.cssClear;

    // Flex item properties — applied to ALL children of flex containers.
    // The parent type isn't known here, so always store these; they're
    // only consumed when the parent is LayoutType::Flex.
    box->flexGrow = style.flexGrow;
    box->flexShrink = style.flexShrink;
    box->flexBasis = cssToLayout(style.flexBasis);
    box->order = style.order;
    // align-self: map to int (-1=auto, 0=stretch, 1=start, 2=end, 3=center)
    switch (style.alignSelf) {
        case JustifyAlign::Stretch: box->alignSelf = 0; break;
        case JustifyAlign::FlexStart: case JustifyAlign::Start: box->alignSelf = 1; break;
        case JustifyAlign::FlexEnd: case JustifyAlign::End: box->alignSelf = 2; break;
        case JustifyAlign::Center: box->alignSelf = 3; break;
        case JustifyAlign::Baseline: box->alignSelf = 4; break;
        default: box->alignSelf = -1; break; // auto = inherit from parent
    }
    // Grid item placement, consumed when the parent is LayoutType::Grid
    box->gridColumnStart = style.gridColumnStart;
    box->gridColumnEnd = style.gridColumnEnd;
    box->gridRowStart = style.gridRowStart;
    box->gridRowEnd = style.gridRowEnd;
    switch (style.justifySelf) {
        case JustifyAlign::Stretch: box->justifySelf = 0; break;
        case JustifyAlign::FlexStart: case JustifyAlign::Start: case JustifyAlign::Baseline: box->justifySelf = 1; break;
        case JustifyAlign::FlexEnd: case JustifyAlign::End: box->justifySelf = 2; break;
        case JustifyAlign::Center: box->justifySelf = 3; break;
        default: box->justifySelf = -1; break;
    }
}

// The font a box's text is measured and painted in, but for its size
static void setFont(LayoutBox* box, const CSSComputedStyle& style) {
    box->fontWeight = static_cast<int>(style.fontWeight);
    box->fontAxes = style.fontAxes;
    box->fontFamily = style.fontFamily;
    box->bold = box->fontWeight >= 600;
    box->italic = style.fontStyle == FontStyle::Italic;
    box->letterSpacing = style.letterSpacing;
    box->wordSpacing = style.wordSpacing;
}

// Everything a box takes from its element's (or pseudo-element's) computed
// style, whatever the kind of element: an <img>, a ::before and a <div> are
// sized, positioned, floated and painted by the same properties
static void applyBoxStyle(LayoutBox* box, const CSSComputedStyle& style) {
    using namespace Zepra::WebCore;
    box->fontSize = style.fontSize;
    box->lineHeight = style.usedLineHeight();
    box->color = cssColorToRGB(style.color);
    box->colorAlpha = style.color.a;
    setFont(box, style);
    setTextEffects(box, style);
    
    if (!style.backgroundColor.isTransparent()) {
        box->bgColor = cssColorToRGB(style.backgroundColor);
        box->bgAlpha = style.backgroundColor.a;
        box->hasBgColor = true;
    }
    // (the colour is clipped with the images)
    box->bgClip = style.backgroundClip;
    if (!style.backgroundImage.empty() && style.backgroundImage != "none") {
        setBackgroundImage(box, style);
    }
    setMaskImage(box, style);
    box->clipPath = style.effects && style.effects->clipPath != "none" ? style.effects->clipPath : std::string();
    // clip-path: url(#id) of a <clipPath> in the page
    if (box->clipPath.compare(0, 4, "url(") == 0) {
        const std::string url = ZepraBrowser::cssUrl(box->clipPath);
        const DOMElement* named = url.size() > 1 && url[0] == '#' && g_document ? g_document->getElementById(url.substr(1)) : nullptr;
        // (one that names nothing does not clip)
        box->clipPath = named ? Zepra::WebCore::SvgGeometry::clipPathOutline(named, [](const DOMElement* e) -> const CSSComputedStyle* {
            return g_cssEngine ? g_cssEngine->getComputedStyle(const_cast<DOMElement*>(e)) : nullptr;
        }) : std::string();
    }
    
    applyPlacement(box, style);
    setWrapping(box, style);
    setInlineAlign(box, style);
    box->flowRoot = style.flowRoot;
    if (style.textIndent.value != 0 || style.textIndent.pxOffset != 0 || style.textIndent.math)
        box->textIndent = cssToLayout(style.textIndent);
    box->lineClamp = style.lineClamp;
    // (of two values, the second is for the line's end)
    box->textOverflowEllipsis = style.textOverflow.size() >= 8 &&
                                style.textOverflow.compare(style.textOverflow.size() - 8, 8, "ellipsis") == 0;

    // Padding
    box->paddingTop = style.paddingTop.value;
    box->paddingBottom = style.paddingBottom.value;
    box->paddingLeft = style.paddingLeft.value;
    box->paddingRight = style.paddingRight.value;
    deferBoxModelLengths(box, style);
    
    // Dimensions — store raw CSSLength for deferred resolution in layoutBlock
    box->cssWidth = cssToLayout(style.width);
    box->cssHeight = cssToLayout(style.height);
    
    // Border
    box->borderTop = style.borderTopWidth;
    box->borderRight = style.borderRightWidth;
    box->borderBottom = style.borderBottomWidth;
    box->borderLeft = style.borderLeftWidth;
    setBorderPaint(box, style);
    setCornerRadii(box, style);
    box->blendMode = (uint8_t)ZepraBrowser::parseBlendMode(style.mixBlendMode);
    box->bgClipText = style.backgroundClipText;
    box->boxShadow = style.boxShadow;
    // filter: "" unless it lists a function (Tailwind's composed value is
    // only white space when no filter utility is set)
    box->filter.clear();
    if (style.filter.find('(') != std::string::npos) box->filter = style.filter;
    setOutline(box, style);
    
    // Visual
    box->opacity = style.opacity;
    box->pointerEventsNone = style.pointerEvents == "none";
    setTransform(box, style);
    box->backdropBlur = backdropBlurOf(style.backdropFilter);
    // (blur() alone, the usual list, has a quicker way)
    const bool blurOnly = box->backdropBlur > 0 &&
        std::count(style.backdropFilter.begin(), style.backdropFilter.end(), '(') == 1;
    box->backdropFilter = !blurOnly && style.backdropFilter.find('(') != std::string::npos ? style.backdropFilter : std::string();
    box->overflowHidden = (style.overflowX == OverflowValue::Hidden || 
                                style.overflowY == OverflowValue::Hidden);
    // Clipping and scrolling (overflow other than visible): the
    // element's box is a scroll container (see layout_engine.h)
    box->overflowX = overflowKind(style.overflowX);
    box->overflowY = overflowKind(style.overflowY);
    box->hideScrollbarX = box->hideScrollbarY = style.scrollbarWidth == "none";
    if (ZepraBrowser::isScrollContainer(*box) && box->domElement && g_cssEngine && g_cssEngine->getComputedStyle(box->domElement) == &style) {
        const auto hidden = g_cssEngine->hiddenScrollbars(box->domElement);
        box->hideScrollbarX = hidden.horizontal;
        box->hideScrollbarY = hidden.vertical;
    }
    box->visibilityHidden = (style.visibility == Visibility::Hidden);
    box->boxSizing = (style.boxSizing == Zepra::WebCore::BoxSizing::BorderBox) ? 1 : 0;
    
    // CSS Positioning
    switch (style.position) {
        case PositionValue::Static:   box->positionType = 0; break;
        case PositionValue::Relative: box->positionType = 1; break;
        case PositionValue::Absolute: box->positionType = 2; break;
        case PositionValue::Fixed:    box->positionType = 3; break;
        case PositionValue::Sticky:   box->positionType = 4; break;
    }
    
    // Inset offsets (resolve to px and store as LayoutLength{value, Px})
    if (!style.top.isAuto()) box->cssTop = cssToLayout(style.top);
    if (!style.right.isAuto()) box->cssRight = cssToLayout(style.right);
    if (!style.bottom.isAuto()) box->cssBottom = cssToLayout(style.bottom);
    if (!style.left.isAuto()) box->cssLeft = cssToLayout(style.left);
    box->zIndex = style.zIndex;
    box->zIndexAuto = style.zIndexAuto;
    applyClipRect(box, style);
    
    // Text alignment
    box->textAlign = textAlignOf(style);
    
    // Display type overrides
    if (style.display == DisplayValue::Flex || style.display == DisplayValue::InlineFlex) {
        box->type = LayoutType::Flex;
        using namespace Zepra::WebCore;

        // Direction: 0=row, 1=column, 2=row-reverse, 3=column-reverse
        switch (style.flexDirection) {
            case FlexDirection::Row:           box->flexDirection = 0; break;
            case FlexDirection::Column:        box->flexDirection = 1; break;
            case FlexDirection::RowReverse:    box->flexDirection = 2; break;
            case FlexDirection::ColumnReverse: box->flexDirection = 3; break;
        }

        // Wrap
        box->flexWrap = style.flexWrap;
        box->wrapReverse = style.wrapReverse;

        box->rowGap = style.rowGap.toPx(style.fontSize, 16.0f, cssViewportWidth(), cssViewportHeight(), 0);
        box->columnGap = style.columnGap.toPx(style.fontSize, 16.0f, cssViewportWidth(), cssViewportHeight(), 0);

        // justify-content
        switch (style.justifyContent) {
            case JustifyAlign::FlexEnd: case JustifyAlign::End: box->justifyContent = 1; break;
            case JustifyAlign::Center: box->justifyContent = 2; break;
            case JustifyAlign::SpaceBetween: box->justifyContent = 3; break;
            case JustifyAlign::SpaceAround: box->justifyContent = 4; break;
            case JustifyAlign::SpaceEvenly: box->justifyContent = 5; break;
            default: box->justifyContent = 0; break;
        }
        // align-items
        switch (style.alignItems) {
            case JustifyAlign::FlexStart: case JustifyAlign::Start: box->alignItems = 1; break;
            case JustifyAlign::FlexEnd: case JustifyAlign::End: box->alignItems = 2; break;
            case JustifyAlign::Center: box->alignItems = 3; break;
            case JustifyAlign::Baseline: box->alignItems = 4; break;
            default: box->alignItems = 0; break; // stretch
        }
        // align-content (multi-line)
        switch (style.alignContent) {
            case JustifyAlign::FlexStart: case JustifyAlign::Start: box->alignContent = 1; break;
            case JustifyAlign::FlexEnd: case JustifyAlign::End: box->alignContent = 2; break;
            case JustifyAlign::Center: box->alignContent = 3; break;
            case JustifyAlign::SpaceBetween: box->alignContent = 4; break;
            case JustifyAlign::SpaceAround: box->alignContent = 5; break;
            default: box->alignContent = 0; break; // stretch
        }
    } else if (style.display == DisplayValue::Grid ||
               style.display == DisplayValue::InlineGrid) {
        box->type = LayoutType::Grid;
        using namespace Zepra::WebCore;
        box->rowGap = style.rowGap.toPx(style.fontSize, 16.0f, cssViewportWidth(), cssViewportHeight(), 0);
        box->columnGap = style.columnGap.toPx(style.fontSize, 16.0f, cssViewportWidth(), cssViewportHeight(), 0);
        box->gridTemplateColumns = style.gridTemplateColumns;
        box->gridTemplateRows = style.gridTemplateRows;
        box->gridTemplateAreas = style.gridTemplateAreas;
        box->gridAutoColumns = style.gridAutoColumns;
        box->gridAutoRows = style.gridAutoRows;
        box->gridAutoFlowColumn = style.gridAutoFlowColumn;
        box->gridAutoFlowDense = style.gridAutoFlowDense;
        // justify-content: 0 normal (auto tracks stretch), then as flex; 6 = start
        switch (style.justifyContent) {
            case JustifyAlign::FlexEnd: case JustifyAlign::End: box->justifyContent = 1; break;
            case JustifyAlign::Center: box->justifyContent = 2; break;
            case JustifyAlign::SpaceBetween: box->justifyContent = 3; break;
            case JustifyAlign::SpaceAround: box->justifyContent = 4; break;
            case JustifyAlign::SpaceEvenly: box->justifyContent = 5; break;
            default: box->justifyContent = style.justifyContentNormal ? 0 : 6; break;
        }
        auto selfAlign = [](JustifyAlign a) {
            switch (a) {
                case JustifyAlign::FlexStart: case JustifyAlign::Start: case JustifyAlign::Baseline: return 1;
                case JustifyAlign::FlexEnd: case JustifyAlign::End: return 2;
                case JustifyAlign::Center: return 3;
                default: return 0;
            }
        };
        box->alignItems = selfAlign(style.alignItems);
        box->justifyItems = selfAlign(style.justifyItems);
        switch (style.alignContent) {
            case JustifyAlign::FlexStart: case JustifyAlign::Start: box->alignContent = 1; break;
            case JustifyAlign::FlexEnd: case JustifyAlign::End: box->alignContent = 2; break;
            case JustifyAlign::Center: box->alignContent = 3; break;
            case JustifyAlign::SpaceBetween: box->alignContent = 4; break;
            case JustifyAlign::SpaceAround: box->alignContent = 5; break;
            case JustifyAlign::SpaceEvenly: box->alignContent = 6; break;
            default: box->alignContent = 0; break;
        }
    } else if (style.display == DisplayValue::InlineBlock) {
        box->type = LayoutType::InlineBlock;
    }
    if (box->type != LayoutType::Flex && box->type != LayoutType::Grid) {
        // A block container aligns its content too (CSS Align 3 §5.1.1)
        using namespace Zepra::WebCore;
        switch (style.alignContent) {
            case JustifyAlign::FlexEnd: case JustifyAlign::End: box->alignContent = 2; break;
            case JustifyAlign::Center: case JustifyAlign::SpaceAround: case JustifyAlign::SpaceEvenly:
                box->alignContent = 3; break;
            default: break;
        }
    }
    box->alignChildren = style.legacyAlign;

    box->rtl = style.rtl;
    box->bidiIsolate = style.bidiIsolate;
    // What else holds absolutely positioned descendants (Filter Effects 1
    // §5, CSS Containment 2 §3.2, CSS Will Change 1 §3)
    auto named = [](const std::string& list, std::initializer_list<const char*> names) {
        for (const char* name : names)
            if (list.find(name) != std::string::npos) return true;
        return false;
    };
    box->absoluteContainer = (!style.filter.empty() && style.filter != "none") ||
                             (!style.backdropFilter.empty() && style.backdropFilter != "none") ||
                             (!style.perspective.empty() && style.perspective != "none") || box->preserve3d ||
                             named(style.contain, {"layout", "paint", "strict", "content"}) ||
                             named(style.willChange, {"transform", "filter", "perspective"});
    // What else starts a stacking context (Compositing 1 §3.2, Filter Effects
    // 2 §2, CSS Containment 2 §3, CSS Will Change 1 §3), by whole words
    auto lists = [](const std::string& list, std::initializer_list<std::string_view> names) {
        for (size_t end = 0, start; (start = list.find_first_not_of(" ,\t\r\n", end)) != std::string::npos;) {
            end = std::min(list.find_first_of(" ,\t\r\n", start), list.size());
            std::string word = list.substr(start, end - start);
            for (char& c : word) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
            if (std::find(names.begin(), names.end(), word) != names.end()) return true;
        }
        return false;
    };
    // (containment does not apply to a box that stays inline)
    const bool plainInline = style.display == DisplayValue::Inline && style.cssFloat == 0 &&
                             style.position != PositionValue::Absolute && style.position != PositionValue::Fixed;
    box->isolates = lists(style.isolation, {"isolate"}) ||
                    (!style.backdropFilter.empty() && style.backdropFilter != "none") ||
                    (!plainInline && lists(style.contain, {"layout", "paint", "strict", "content"})) ||
                    lists(style.willChange, {"transform", "-webkit-transform", "transform-style", "translate", "rotate", "scale",
                                             "perspective", "-webkit-perspective", "opacity", "-webkit-opacity", "filter",
                                             "-webkit-filter", "backdrop-filter", "-webkit-backdrop-filter", "clip-path",
                                             "-webkit-clip-path", "mask", "-webkit-mask", "mask-image", "-webkit-mask-image",
                                             "mix-blend-mode", "isolation", "contain", "z-index", "position"});
}

// Blockification (CSS Display 3 §2.7): flex and grid items, floats and
// absolutely positioned boxes are block-level whatever their display says.
// Otherwise the inline-* types are placed on a line
static bool isBlockified(const CSSComputedStyle& style, const LayoutBox& parent) {
    return parent.type == LayoutType::Flex || parent.type == LayoutType::Grid || style.cssFloat != 0 ||
           style.position == PositionValue::Absolute || style.position == PositionValue::Fixed;
}

// Leaves an inline box only what applies to one: no sizes, vertical
// margins, transform or overflow (CSS 2.1 §10.3.1, CSS Transforms 1 §3)
static void makeInlineBox(LayoutBox* box) {
    box->type = LayoutType::Inline;
    box->cssWidth = box->cssHeight = box->cssMinWidth = box->cssMinHeight = box->cssMaxWidth = box->cssMaxHeight =
        ZepraBrowser::LayoutLength::none();
    box->aspectRatio = 0;
    box->marginTop = box->marginBottom = 0;
    box->cssMargin[0] = box->cssMargin[2] = ZepraBrowser::LayoutLength::none();
    box->marginTopAuto = box->marginBottomAuto = box->marginLeftAuto = box->marginRightAuto = false;
    box->textAlign = box->alignChildren = 0;
    box->transform.clear();
    box->preserve3d = box->backfaceHidden = false;
    box->perspective = 0;
    box->overflowHidden = false;
    box->overflowX = box->overflowY = ZepraBrowser::kOverflowVisible;
}

// Whether display puts the box on lines of its own
static bool isBlockOutside(const CSSComputedStyle& style) {
    switch (style.display) {
        case DisplayValue::Inline: case DisplayValue::InlineBlock: case DisplayValue::InlineFlex:
        case DisplayValue::InlineGrid: case DisplayValue::InlineTable:
            return false;
        default:
            return true;
    }
}

static void placeInFlow(LayoutBox* box, const CSSComputedStyle& style, const LayoutBox& parent) {
    const bool outOfFlow = box->positionType == 2 || box->positionType == 3;
    // An absolutely positioned box or a flex or grid item does not float
    if (outOfFlow || parent.type == LayoutType::Flex || parent.type == LayoutType::Grid) box->floatType = 0;
    const DisplayValue d = style.display;
    const bool inlineOutside = d == DisplayValue::Inline || d == DisplayValue::InlineBlock || d == DisplayValue::InlineFlex ||
                               d == DisplayValue::InlineGrid || d == DisplayValue::InlineTable;
    box->staticInline = outOfFlow && inlineOutside;
    if (isBlockified(style, parent)) {
        box->inlineLevel = false;
        if (box->type == LayoutType::InlineBlock || box->type == LayoutType::Inline) box->type = LayoutType::Block;
    } else {
        box->inlineLevel = inlineOutside && isBlockLevel(box->type);
    }
    // Only block-level boxes clear
    if (inlineOutside && !box->floatType) box->clearType = 0;
}

// The text a ::before/::after `content` value generates: its strings (CSS
// escapes such as "\f101" decoded, the icon fonts' way) and attr(name)
// values, in order. Other parts (counter(), url(), quotes) add nothing yet.
// Empty when the value generates no box: none, normal, or nothing usable.
static std::optional<std::string> generatedContentText(const std::string& value, DOMElement* element) {
    if (value.empty() || value == "none" || value == "normal") return std::nullopt;
    std::string out;
    bool generates = false;
    for (size_t i = 0; i < value.size(); i++) {
        char c = value[i];
        if (c == '"' || c == '\'') {
            const char quote = c;
            generates = true;
            for (i++; i < value.size() && value[i] != quote;) {
                if (value[i] == '\\' && i + 1 < value.size()) Zepra::WebCore::appendCssEscape(value, i, out);
                else out += value[i++];
            }
        } else if (value.compare(i, 5, "attr(") == 0) {
            size_t close = value.find(')', i);
            if (close == std::string::npos) break;
            std::string name = value.substr(i + 5, close - i - 5);
            name.erase(0, name.find_first_not_of(" \t"));
            name.erase(name.find_last_not_of(" \t") + 1);
            if (element) out += element->getAttribute(name);
            generates = true;
            i = close;
        } else if (std::isalpha(static_cast<unsigned char>(c))) {
            // counter(), url(), open-quote ...: skip the function or keyword
            size_t j = i;
            while (j < value.size() && (std::isalnum(static_cast<unsigned char>(value[j])) || value[j] == '-')) j++;
            if (j < value.size() && value[j] == '(') {
                size_t close = value.find(')', j);
                j = close == std::string::npos ? value.size() : close + 1;
            }
            i = j - 1;
        }
    }
    if (!generates) return std::nullopt;
    return out;
}

// Text in an anonymous inline run of the block or inline-block that holds it
static void addTextRun(LayoutBox* box, DOMElement* element, const std::string& text) {
    LayoutBox* run = addChild(box);
    *run = LayoutBox();
    run->domElement = element;
    run->pointerEventsNone = box->pointerEventsNone;
    run->visibilityHidden = box->visibilityHidden;
    run->type = LayoutType::Inline;
    run->text = text;
    run->fontSize = box->fontSize;
    run->lineHeight = box->lineHeight;
    run->color = box->color;
    run->colorAlpha = box->colorAlpha;
    run->fontWeight = box->fontWeight;
    run->fontAxes = box->fontAxes;
    run->fontFamily = box->fontFamily;
    run->bold = box->bold;
    run->italic = box->italic;
    run->decorations = g_textDecorations;
    run->textShadow = box->textShadow;
    run->smallCapsLower = box->smallCapsLower;
    run->smallCapsUpper = box->smallCapsUpper;
    run->letterSpacing = box->letterSpacing;
    run->noWrap = true;
    run->preserveSpaces = box->preserveSpaces;
    run->tabSize = box->tabSize;
    run->textAlign = box->textAlign;
}

// What makes a box a button's (HTML 15.5.2): its content is centred in its
// height, and an auto width fits the content even where a block would fill
// its container
static void applyButtonLayout(LayoutBox* box, const CSSComputedStyle& style, const LayoutBox& parent) {
    if (box->type != LayoutType::Flex && box->type != LayoutType::Grid && !box->alignContent) box->alignContent = 3;
    const bool fills = !box->inlineLevel && isBlockLevel(box->type) && !isBlockified(style, parent);
    if (fills && style.width.isAuto()) box->cssWidth = {0, ZepraBrowser::LayoutLength::Unit::FitContent};
}

// A ::before or ::after box (CSS 2.1 §12.1): the element's first or last
// child, with the pseudo-element's style. Covers what pages lean on: the
// clearfix's empty `display: table; clear: both` box, icon-font glyphs and
// short decorative text
static void addGeneratedContentBox(DOMElement* element, LayoutBox* parentBox, const char* which) {
    if (!g_cssEngine || !element || !parentBox) return;
    // Pages whose sheets never mention ::before/::after skip the matching
    if (!g_cssEngine->usesGeneratedContentSelectors()) return;
    const CSSComputedStyle* ps = g_cssEngine->getPseudoElementStyle(element, which);
    if (!ps) return;
#pragma push_macro("None")
#undef None
    if (ps->display == DisplayValue::None || ps->display == DisplayValue::Contents) return;
#pragma pop_macro("None")
    std::optional<std::string> text = generatedContentText(ps->content, element);
    if (!text) return;
    if (!ps->textTransform.empty()) *text = ZepraBrowser::applyTextTransform(*text, ps->textTransform);

    DOMElement* savedOwner = g_layoutOwner;
    g_layoutOwner = element;
    LayoutBox* box = addChild(parentBox);
    g_layoutOwner = savedOwner;

    applyBoxStyle(box, *ps);
    switch (ps->display) {
        case DisplayValue::Flex: case DisplayValue::InlineFlex: case DisplayValue::Grid: case DisplayValue::InlineGrid:
        case DisplayValue::InlineBlock:
            break;
        case DisplayValue::Inline:
            // (a blockified one keeps its sizes, margins and transform)
            if (isBlockified(*ps, *parentBox)) box->type = LayoutType::Block;
            else makeInlineBox(box);
            break;
        default:
            box->type = LayoutType::Block;
            break;
    }
    placeInFlow(box, *ps, *parentBox);
    DecorationScope decorations(ps);
    box->noWrap = true;   // a generated glyph or label does not break

    // White space collapses as in any text (content: " " is an empty line)
    const bool preserveSpace = ps->whiteSpace == "pre" || ps->whiteSpace == "pre-wrap" ||
                               ps->whiteSpace == "pre-line" || ps->whiteSpace == "break-spaces";
    if (!preserveSpace && text->find_first_not_of(" \t\n\r\f") == std::string::npos) text->clear();
    if (text->empty()) return;
    if (box->type == LayoutType::Inline) {
        box->text = *text;
        box->decorations = g_textDecorations;
        return;
    }
    addTextRun(box, element, *text);
}

// ---------------------------------------------------------------------------
// List items (CSS Lists 3)
// ---------------------------------------------------------------------------

static bool isListElement(const DOMElement* element) {
    const std::string& tag = element->tagName();
    auto is = [&tag](const char* name) { return strcasecmp(tag.c_str(), name) == 0; };
    return is("ol") || is("ul") || is("menu") || is("dir");
}

// An integer attribute (HTML's rules: leading white space, trailing junk)
static std::optional<int> integerAttribute(DOMElement* element, const char* name) {
    if (!element->hasAttribute(name)) return std::nullopt;
    const std::string value = element->getAttribute(name);
    char* end = nullptr;
    const long number = std::strtol(value.c_str(), &end, 10);
    if (end == value.c_str()) return std::nullopt;
    return static_cast<int>(std::clamp(number, -2147483647L, 2147483647L));
}

// The items a reversed list counts down from: its own, not a nested list's.
// (The summary of a <details> is a list item only for its triangle: HTML
// Rendering has counter-increment: list-item 0 for it.)
static int countListItems(DOMElement* list) {
    int count = 0;
    for (DOMNode* node : Zepra::WebCore::flatTreeChildren(list)) {
        auto* child = dynamic_cast<DOMElement*>(node);
        const CSSComputedStyle* style = child ? g_cssEngine->getComputedStyle(child) : nullptr;
#pragma push_macro("None")
#undef None
        if (!style || style->display == DisplayValue::None) continue;
#pragma pop_macro("None")
        if (style->display == DisplayValue::ListItem && !Zepra::WebCore::isDetailsSummary(child)) count++;
        if (!isListElement(child)) count += countListItems(child);
    }
    return count;
}

// The number of a list item, the next of its list's (HTML §4.4.8): that of
// the nearest list around it, or without one, of its parent
static int listItemOrdinal(DOMElement* item) {
    auto parentOf = [](DOMElement* element) { return dynamic_cast<DOMElement*>(element->parentNode()); };
    DOMElement* owner = parentOf(item);
    for (DOMElement* at = owner; at; at = parentOf(at)) {
        if (isListElement(at)) { owner = at; break; }
    }
    auto [entry, fresh] = g_listNumbering.try_emplace(owner);
    ListNumbering& numbering = entry->second;
    if (fresh && owner && strcasecmp(owner->tagName().c_str(), "ol") == 0) {
        const bool reversed = owner->hasAttribute("reversed");
        if (reversed) numbering.step = -1;
        if (std::optional<int> start = integerAttribute(owner, "start")) numbering.next = *start;
        else if (reversed) numbering.next = countListItems(owner);
    }
    if (strcasecmp(item->tagName().c_str(), "li") == 0) {
        if (std::optional<int> value = integerAttribute(item, "value")) numbering.next = *value;
    }
    const int ordinal = numbering.next;
    // (a value may be the largest int)
    numbering.next = static_cast<int>(std::clamp<long long>((long long)ordinal + numbering.step, -2147483647, 2147483647));
    return ordinal;
}

// The marker of a display: list-item box: beside it, or its first inline
// content (list-style-position: inside)
static void addListMarker(DOMElement* item, LayoutBox* itemBox, const CSSComputedStyle& style) {
    using ZepraBrowser::MarkerSymbol;
    // (an item without a marker counts as well)
    const int ordinal = Zepra::WebCore::isDetailsSummary(item) ? 0 : listItemOrdinal(item);
    const CSSComputedStyle* own = g_cssEngine->usesMarkerSelectors() ? g_cssEngine->getPseudoElementStyle(item, "marker")
                                                                     : nullptr;
    const CSSComputedStyle& ms = own ? *own : style;

    std::string text;
    MarkerSymbol symbol = MarkerSymbol::Text;
    std::string image;
    if (own && !own->content.empty() && own->content != "normal") {
        // ::marker { content } replaces what the list would show
        std::optional<std::string> generated = generatedContentText(own->content, item);
        if (!generated || generated->empty()) return;
        text = *generated;
    } else {
        const std::string& type = style.listStyleType;
        if (!style.listStyleImage.empty()) image = ZepraBrowser::cssUrl(style.listStyleImage);
        if (!type.empty() && (type.front() == '"' || type.front() == '\'')) {
            text = generatedContentText(type, item).value_or("");
        } else if (type == "disclosure-open" || type == "disclosure-closed") {
            text = type == "disclosure-open" ? "\xE2\x96\xBE " : style.rtl ? "\xE2\x97\x82 " : "\xE2\x96\xB8 ";
        } else if (type != "none") {
            symbol = ZepraBrowser::markerSymbolOf(type);
            text = symbol != MarkerSymbol::Text ? "\xE2\x80\xA2" : ZepraBrowser::counterText(type, ordinal) + ". ";
        }
        if (text.empty() && image.empty()) return;
    }

    LayoutBox* marker;
    if (style.listStyleInside) {
        DOMElement* savedOwner = g_layoutOwner;
        g_layoutOwner = item;
        marker = addChild(itemBox);
        g_layoutOwner = savedOwner;
    } else {
        itemBox->marker = std::make_shared<LayoutBox>();
        marker = itemBox->marker.get();
        marker->domElement = item;
    }
    marker->type = LayoutType::Inline;
    marker->isMarker = true;
    marker->markerSymbol = symbol;
    marker->text = text.empty() ? " " : text;   // an image alone still needs a run to stand for it
    marker->fontSize = ms.fontSize;
    marker->lineHeight = ms.usedLineHeight();
    marker->color = cssColorToRGB(ms.color);
    marker->colorAlpha = ms.color.a;
    marker->fontWeight = static_cast<int>(ms.fontWeight);
    marker->fontAxes = ms.fontAxes;
    marker->fontFamily = ms.fontFamily;
    marker->bold = marker->fontWeight >= 600;
    marker->italic = ms.fontStyle == FontStyle::Italic;
    marker->letterSpacing = ms.letterSpacing;
    marker->wordSpacing = ms.wordSpacing;
    marker->rtl = style.rtl;
    marker->preserveSpaces = 1;
    marker->noWrap = true;
    setTextEffects(marker, ms);
    if (!image.empty())
        ZepraBrowser::g_lazyImageLoader.queueBackground(marker, resolveUrl(g_currentUrl, image), g_activeTabId, imageRequester());
}

// Recursively build LayoutBox tree directly from DOM (Firefox pattern)
void buildLayoutFromDOM(DOMElement* element, LayoutBox* parentBox, bool inLink, 
                        const std::string& linkHref, const std::string& linkTarget) {
    if (!element || !parentBox) return;
    
    std::string tag = element->tagName();
    std::transform(tag.begin(), tag.end(), tag.begin(), ::tolower);
    
    // Skip invisible elements (but keep svg - may contain visible content)
    if (tag == "script" || tag == "style" || tag == "head" || tag == "meta" || 
        tag == "link" || tag == "title" || tag == "template") {
        return;
    }
    // (its content is shown where the page's scripts are disabled)
    if (tag == "noscript" && (!element->ownerDocument() || !element->ownerDocument()->scriptingDisabled())) return;
    
    // Get computed style
    const CSSComputedStyle* style = g_cssEngine ? g_cssEngine->getComputedStyle(element) : nullptr;
    
    // Skip display:none
#pragma push_macro("None")
#undef None
    if (style && style->display == DisplayValue::None) return;
#pragma pop_macro("None")
    
    // Check if this is an anchor tag
    bool isAnchor = (tag == "a");
    std::string href = isAnchor ? element->getAttribute("href") : linkHref;
    std::string target = isAnchor ? element->getAttribute("target") : linkTarget;
    bool nowInLink = inLink || isAnchor;

    DecorationScope decorations(style);
    
    // Process child nodes, as rendered: a shadow host's shadow tree, with
    // each <slot> replaced by the host children assigned to it
    addGeneratedContentBox(element, parentBox, "before");
    std::vector<DOMNode*> flatChildren = Zepra::WebCore::flatTreeChildren(element);
    // A <slot> that is display: none (hidden, or styled so) renders nothing:
    // the host children assigned to it (and its fallback) are left out
    {
        const DOMNode* source = element->shadowRoot() ? static_cast<const DOMNode*>(element->shadowRoot()) : element;
        std::unordered_set<const DOMNode*> hiddenSlotted;
        for (const auto& child : source->childNodes()) {
            auto* slot = dynamic_cast<DOMElement*>(child.get());
            if (!slot) continue;
            std::string tag = slot->tagName();
            if (tag != "SLOT" && tag != "slot") continue;
            const CSSComputedStyle* slotStyle = g_cssEngine ? g_cssEngine->getComputedStyle(slot) : nullptr;
#pragma push_macro("None")
#undef None
            if (!slotStyle || slotStyle->display != DisplayValue::None) continue;
#pragma pop_macro("None")
            for (DOMNode* assigned : Zepra::WebCore::assignedNodes(slot, true)) hiddenSlotted.insert(assigned);
        }
        if (!hiddenSlotted.empty()) {
            flatChildren.erase(std::remove_if(flatChildren.begin(), flatChildren.end(),
                                              [&](DOMNode* n) { return hiddenSlotted.count(n) > 0; }),
                               flatChildren.end());
        }
    }
    // A closed <details> shows its first <summary> alone: the rest, text
    // included, is in a slot that is not rendered (HTML Rendering §15.5.4)
    if (tag == "details" && !element->hasAttribute("open")) {
        flatChildren.erase(std::remove_if(flatChildren.begin(), flatChildren.end(), [](DOMNode* n) {
            auto* e = dynamic_cast<DOMElement*>(n);
            return !e || !Zepra::WebCore::isDetailsSummary(e);
        }), flatChildren.end());
    }
    for (size_t i = 0; i < flatChildren.size(); i++) {
        DOMNode* child = flatChildren[i];
        // Text boxes belong to this element; element children own their boxes
        auto* childAsElement = dynamic_cast<DOMElement*>(child);
        g_layoutOwner = childAsElement ? childAsElement : element;
        
        if (auto* textNode = dynamic_cast<DOMText*>(child)) {
            // TEXT NODE → Create LayoutBox directly
            std::string text = textNode->data();
            
            // White space (CSS Text 3 §4.1.1): pre, pre-wrap and break-spaces
            // keep all of it, pre-line only the newlines (as '\n', which the
            // layout breaks lines at), without the spaces around them.
            // Where text would be an item or a table part of its own, white
            // space alone makes no box whatever its white-space
            const bool whiteSpaceOnly = text.find_first_not_of(" \t\n\r\f") == std::string::npos;
            const bool noSpaceBoxes = parentBox->type == LayoutType::Flex || parentBox->type == LayoutType::Grid ||
                                      parentBox->type == LayoutType::Table || parentBox->type == LayoutType::TableRow ||
                                      parentBox->type == LayoutType::TableRowGroup;
            const bool keep = style && !(whiteSpaceOnly && noSpaceBoxes);
            const bool keepSpaces = keep && (style->whiteSpace == "pre" || style->whiteSpace == "pre-wrap" ||
                                             style->whiteSpace == "break-spaces");
            const bool keepNewlines = keep && style->whiteSpace == "pre-line";
            std::string normalized;
            bool lastSpace = true;
            for (char c : text) {
                if (keepSpaces) {
                    if (c != '\r') normalized += c;
                    continue;
                }
                if (c == '\n' && keepNewlines) {
                    while (!normalized.empty() && normalized.back() == ' ') normalized.pop_back();
                    normalized += '\n';
                    lastSpace = true;
                } else if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                    if (!lastSpace) { normalized += ' '; lastSpace = true; }
                } else {
                    normalized += c; lastSpace = false;
                }
            }
            // White space at either end collapses into one space between this
            // run and its neighbours on the line (CSS Text 3 §4.1.1); the
            // inline layout adds that space's width
            auto isSpace = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
            bool leadingSpace = !keepSpaces && !text.empty() && isSpace(text.front()) &&
                                (normalized.empty() || normalized.front() != '\n');
            bool trailingSpace = !keepSpaces && !normalized.empty() && normalized.back() == ' ';
            if (trailingSpace) normalized.pop_back();
            
            // Every text node is page text: <script>, <style> and the like
            // never get here, so nothing is guessed away by its content
            if (normalized.empty()) {
                // Only white space: a space after whatever came before
                if (leadingSpace && !parentBox->children.empty()) parentBox->children.back().spaceAfter = true;
                continue;
            }
            
            if (style && !style->textTransform.empty())
                normalized = ZepraBrowser::applyTextTransform(normalized, style->textTransform);
            
            // CREATE LAYOUTBOX
            LayoutBox* box = addChild(parentBox);
            box->text = normalized;
            box->textNode = textNode;
            box->type = LayoutType::Inline;
            box->spaceBefore = leadingSpace;
            box->spaceAfter = trailingSpace;
            if (style) setWrapping(box, *style);
            
            // Apply ALL CSS styles from computed style
            if (style) {
                // (of its element, which may be display: contents)
                box->visibilityHidden = style->visibility == Visibility::Hidden;
                // Typography
                box->fontSize = style->fontSize;
                box->lineHeight = style->usedLineHeight();
                box->color = cssColorToRGB(style->color);
                box->colorAlpha = style->color.a;
                if (style->hasTextFillColor) {
                    // -webkit-text-fill-color paints the glyphs instead of color
                    if (style->textFillColor.a == 0) box->textFillTransparent = true;
                    else box->color = cssColorToRGB(style->textFillColor);
                    box->colorAlpha = style->textFillColor.a;
                } else if (style->color.a == 0) {
                    // color: transparent: the glyphs show a background-clip:
                    // text ancestor's background, or nothing
                    box->textFillTransparent = true;
                }
                if (style->textStrokeWidth > 0) {
                    const auto& stroke = style->hasTextStrokeColor ? style->textStrokeColor : style->color;
                    box->textStrokeWidth = style->textStrokeWidth;
                    box->textStrokeColor = cssColorToRGB(stroke);
                    box->textStrokeAlpha = stroke.a;
                }
                box->fontWeight = static_cast<int>(style->fontWeight);
                box->fontAxes = style->fontAxes;
                box->fontFamily = style->fontFamily;
                box->letterSpacing = style->letterSpacing;
                box->wordSpacing = style->wordSpacing;
                box->bold = (box->fontWeight >= 600);
                box->italic = (style->fontStyle == FontStyle::Italic);
                box->decorations = g_textDecorations;
                setTextEffects(box, *style);
                
                // A text run is an anonymous inline box: it inherits the text
                // properties only. Margins, padding, borders and backgrounds
                // belong to (and are painted by) the element's own box
                // (CSS 2.1 §9.2.2.1).
                
                // A text run has no opacity of its own: its element's (and
                // their ancestors') applies when it is painted
                box->opacity = 1.0f;
                
                // Overflow
                box->overflowHidden = (style->overflowX == OverflowValue::Hidden || 
                                       style->overflowY == OverflowValue::Hidden);
                box->boxSizing = (style->boxSizing == Zepra::WebCore::BoxSizing::BorderBox) ? 1 : 0;
                
                // Text nodes always stay LayoutType::Inline — display type from CSS
                // only applies to element nodes (containers), not text runs.
                // Only check for display:none to hide text in hidden parents.
#pragma push_macro("None")
#undef None
                if (style->display == DisplayValue::None)
                    box->type = LayoutType::None;
#pragma pop_macro("None")
                
                // Text alignment (inherited from parent)
                box->textAlign = textAlignOf(*style);
            }
            
            // Link styling
            if (nowInLink && !href.empty()) {
                box->isLink = true;
                box->href = href;
                box->target = target;
            }
            
            // Fallback margins for common tags (only when CSS engine had no computed style)
            if (!style) {
                if (tag == "h1") { box->marginTop = 16; box->marginBottom = 16; box->type = LayoutType::Block; }
                else if (tag == "h2") { box->marginTop = 12; box->marginBottom = 12; box->type = LayoutType::Block; }
                else if (tag == "h3") { box->marginTop = 10; box->marginBottom = 10; box->type = LayoutType::Block; }
                else if (tag == "p" || tag == "div") { box->marginTop = 8; box->marginBottom = 8; box->type = LayoutType::Block; }
                else if (tag == "li") { box->marginTop = 4; box->marginBottom = 4; }
            }
            
        } else if (auto* childElement = dynamic_cast<DOMElement*>(child)) {
            // ELEMENT NODE → Recurse
            std::string childTag = childElement->tagName();
            // std::cout << "[Layout] Visiting tag: " << childTag << std::endl;
            std::transform(childTag.begin(), childTag.end(), childTag.begin(), ::tolower);

            // display: none makes no box, form controls and replaced
            // elements included (their own paths below never check it)
            if (g_cssEngine) {
#pragma push_macro("None")
#undef None
                const CSSComputedStyle* hiddenStyle = g_cssEngine->getComputedStyle(childElement);
                if (hiddenStyle && hiddenStyle->display == DisplayValue::None) continue;
#pragma pop_macro("None")
            }
            
            // Handle input elements
            if (childTag == "input") {
                std::string inputType = childElement->getAttribute("type");
                std::transform(inputType.begin(), inputType.end(), inputType.begin(), ::tolower);
                if (inputType.empty()) inputType = "text";
                if (inputType == "hidden") continue;
                
                // Route button-like inputs to button handler below
                if (inputType == "submit" || inputType == "button" || inputType == "reset") {
                    // Fall through — handled by button handler below
                }
                // Checkbox rendering
                else if (inputType == "checkbox") {
                    LayoutBox* cbBox = addChild(parentBox);
                    cbBox->type = LayoutType::InlineBlock;
                    bool checked = Zepra::WebCore::formControlChecked(childElement);
                    cbBox->text = checked ? "\xe2\x98\x91" : "\xe2\x98\x90"; // ☑ or ☐
                    
                    const CSSComputedStyle* style = g_cssEngine->getComputedStyle(childElement);
                    if (style && !style->backgroundColor.isTransparent()) {
                        cbBox->bgColor = cssColorToRGB(style->backgroundColor);
                        cbBox->hasBgColor = true;
                    }
                    cbBox->color = style ? cssColorToRGB(style->color) : 0x333333;
                    cbBox->fontSize = 16;
                    cbBox->width = 18; cbBox->height = 18;
                    cbBox->paddingLeft = 2; cbBox->paddingRight = 2;
                    cbBox->paddingTop = 1; cbBox->paddingBottom = 1;
                    cbBox->isInput = true;
                    cbBox->inputType = inputType;
                    applyControlStyle(cbBox, childElement);
                    continue;
                }
                // Radio button rendering
                else if (inputType == "radio") {
                    LayoutBox* rbBox = addChild(parentBox);
                    rbBox->type = LayoutType::InlineBlock;
                    bool checked = Zepra::WebCore::formControlChecked(childElement);
                    rbBox->text = checked ? "\xe2\x97\x89" : "\xe2\x97\x8b"; // ◉ or ○
                    
                    const CSSComputedStyle* style = g_cssEngine->getComputedStyle(childElement);
                    if (style && !style->backgroundColor.isTransparent()) {
                        rbBox->bgColor = cssColorToRGB(style->backgroundColor);
                        rbBox->hasBgColor = true;
                    }
                    rbBox->color = style ? cssColorToRGB(style->color) : 0x333333;
                    rbBox->fontSize = 16;
                    rbBox->width = 18; rbBox->height = 18;
                    rbBox->paddingLeft = 2; rbBox->paddingRight = 2;
                    rbBox->paddingTop = 1; rbBox->paddingBottom = 1;
                    rbBox->isInput = true;
                    rbBox->inputType = inputType;
                    applyControlStyle(rbBox, childElement);
                    continue;
                }
                // Range slider (simplified bar)
                else if (inputType == "range") {
                    LayoutBox* rangeBox = addChild(parentBox);
                    rangeBox->type = LayoutType::InlineBlock;
                    rangeBox->text = "";
                    rangeBox->width = 150; rangeBox->height = 20;
                    rangeBox->bgColor = 0x444444;
                    rangeBox->hasBgColor = true;
                    rangeBox->borderRadius = 4;
                    rangeBox->borderTop = 1; rangeBox->borderColor = 0x666666;
                    rangeBox->isInput = true;
                    rangeBox->inputType = inputType;
                    applyControlStyle(rangeBox, childElement);
                    continue;
                }
                // Color picker (swatch)
                else if (inputType == "color") {
                    LayoutBox* colorBox = addChild(parentBox);
                    colorBox->type = LayoutType::InlineBlock;
                    colorBox->text = "";
                    std::string val = childElement->getAttribute("value");
                    uint32_t swatchColor = 0x000000;
                    if (!val.empty() && val[0] == '#' && val.size() >= 7) {
                        swatchColor = (uint32_t)std::strtoul(val.substr(1, 6).c_str(), nullptr, 16);   // 0 when it is no colour
                    }
                    colorBox->width = 32; colorBox->height = 24;
                    colorBox->bgColor = swatchColor;
                    colorBox->hasBgColor = true;
                    colorBox->borderTop = 1; colorBox->borderRight = 1;
                    colorBox->borderBottom = 1; colorBox->borderLeft = 1;
                    colorBox->borderColor = 0x888888;
                    colorBox->borderRadius = 3;
                    colorBox->isInput = true;
                    colorBox->inputType = inputType;
                    applyControlStyle(colorBox, childElement);
                    continue;
                }
                // File upload
                else if (inputType == "file") {
                    LayoutBox* fileBox = addChild(parentBox);
                    fileBox->type = LayoutType::InlineBlock;
                    fileBox->text = "Choose File";
                    fileBox->fontSize = 13;
                    fileBox->color = 0xDDDDDD;
                    fileBox->bgColor = 0x444444;
                    fileBox->hasBgColor = true;
                    fileBox->paddingTop = 4; fileBox->paddingBottom = 4;
                    fileBox->paddingLeft = 10; fileBox->paddingRight = 10;
                    fileBox->borderTop = 1; fileBox->borderRight = 1;
                    fileBox->borderBottom = 1; fileBox->borderLeft = 1;
                    fileBox->borderColor = 0x666666;
                    fileBox->borderRadius = 3;
                    fileBox->isInput = true;
                    fileBox->inputType = inputType;
                    applyControlStyle(fileBox, childElement);
                    continue;
                }
                // Text-like inputs: text, password, email, search, url, tel, number, date, datetime-local, month, week, time
                else {
                    LayoutBox* inputBox = addChild(parentBox);
                    inputBox->type = LayoutType::InlineBlock;
                    
                    // Display value or placeholder
                    std::string value = Zepra::WebCore::formControlValue(childElement);
                    if (inputType == "password" && !value.empty()) {
                        // A bullet per character
                        std::string dots;
                        for (char c : value) {
                            if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) dots += "\u2022";
                        }
                        value = dots;
                    }
                    inputBox->text = value;
                    inputBox->placeholder = childElement->getAttribute("placeholder");
                    // A picker without a value says what it picks; an empty
                    // text field is empty
                    if (inputBox->text.empty() && inputBox->placeholder.empty() &&
                        (inputType == "date" || inputType == "time" || inputType == "datetime-local" ||
                         inputType == "month" || inputType == "week")) {
                        inputBox->placeholder = inputType;
                    }
                    
                    const CSSComputedStyle* style = g_cssEngine ? g_cssEngine->getComputedStyle(childElement) : nullptr;
                    if (style) {
                        // Typography — always from CSS
                        inputBox->color = cssColorToRGB(style->color);
                        inputBox->fontSize = style->fontSize > 0 ? style->fontSize : 14;
                        setFont(inputBox, *style);
                        
                        // White comes from the UA sheet; a page's `transparent` stays
                        inputBox->hasBgColor = !style->backgroundColor.isTransparent();
                        if (inputBox->hasBgColor) {
                            inputBox->bgColor = cssColorToRGB(style->backgroundColor);
                            inputBox->bgAlpha = style->backgroundColor.a;
                        }
                        
                        // Padding — always use CSS values (padding:0 from * reset is valid)
                        inputBox->paddingTop = style->paddingTop.value;
                        inputBox->paddingBottom = style->paddingBottom.value;
                        inputBox->paddingLeft = style->paddingLeft.value;
                        inputBox->paddingRight = style->paddingRight.value;
                        
                        // Border — from CSS, with UA fallback only when CSS specifies none
                        inputBox->borderTop = style->borderTopWidth;
                        inputBox->borderRight = style->borderRightWidth;
                        inputBox->borderBottom = style->borderBottomWidth;
                        inputBox->borderLeft = style->borderLeftWidth;
                        if (style->borderTopWidth > 0 || style->borderRightWidth > 0 ||
                            style->borderBottomWidth > 0 || style->borderLeftWidth > 0) {
                            setBorderPaint(inputBox, *style);
                        } else {
                            inputBox->borderColor = 0xCCCCCC;
                        }
                        
                        // Border radius — from CSS
                        setCornerRadii(inputBox, *style);
                        
                        // Dimensions — CSS first, then size attribute, then type-based defaults
                        // Store deferred lengths for layout engine to resolve with viewport
                        if (!style->width.isAuto() && style->width.value > 0) {
                            inputBox->cssWidth = cssToLayout(style->width);
                            // Pre-resolve px for immediate use
                            if (style->width.unit == Zepra::WebCore::CSSLength::Unit::Px)
                                inputBox->width = style->width.value;
                            else
                                inputBox->width = style->width.toPx(style->fontSize, 16.0f, cssViewportWidth(), cssViewportHeight(), 0);
                        } else {
                            std::string sizeAttr = childElement->getAttribute("size");
                            if (!sizeAttr.empty()) {
                                try { int sz = std::stoi(sizeAttr);
                                    inputBox->width = sz * inputBox->fontSize * 0.6f + inputBox->paddingLeft + inputBox->paddingRight;
                                } catch (...) { inputBox->width = 180; }
                            } else if (inputType == "number" || inputType == "time") {
                                inputBox->width = 80;
                            } else if (inputType == "date" || inputType == "month" || inputType == "week" || inputType == "datetime-local") {
                                inputBox->width = 160;
                            } else {
                                inputBox->width = 180;
                            }
                        }
                        
                        // Max-width constraint (e.g. max-width: 90vw)
                        if (!style->maxWidth.isAuto() && style->maxWidth.value > 0) {
                            inputBox->cssMaxWidth = cssToLayout(style->maxWidth);
                            float maxW = style->maxWidth.toPx(style->fontSize, 16.0f, cssViewportWidth(), cssViewportHeight(), 0);
                            if (maxW > 0 && inputBox->width > maxW)
                                inputBox->width = maxW;
                        }
                        
                        // Height — CSS first, then content-based
                        if (!style->height.isAuto() && style->height.value > 0) {
                            inputBox->cssHeight = cssToLayout(style->height);
                            if (style->height.unit == Zepra::WebCore::CSSLength::Unit::Px)
                                inputBox->height = style->height.value;
                            else
                                inputBox->height = style->height.toPx(style->fontSize, 16.0f, cssViewportWidth(), cssViewportHeight(), 0);
                        } else {
                            inputBox->height = inputBox->fontSize + inputBox->paddingTop + inputBox->paddingBottom +
                                               inputBox->borderTop + inputBox->borderBottom;
                            // Ensure minimum usable height
                            if (inputBox->height < inputBox->fontSize + 4)
                                inputBox->height = inputBox->fontSize + 4;
                        }
                    } else {
                        // No computed style — safe defaults
                        inputBox->fontSize = 14;
                        inputBox->color = 0x333333;
                        inputBox->bgColor = 0xFFFFFF;
                        inputBox->hasBgColor = true;
                        inputBox->paddingTop = 4; inputBox->paddingBottom = 4;
                        inputBox->paddingLeft = 8; inputBox->paddingRight = 8;
                        inputBox->borderTop = 1; inputBox->borderRight = 1;
                        inputBox->borderBottom = 1; inputBox->borderLeft = 1;
                        inputBox->borderColor = 0xCCCCCC;
                        inputBox->borderRadius = 3;
                        inputBox->width = 180;
                        inputBox->height = inputBox->fontSize + inputBox->paddingTop + inputBox->paddingBottom +
                                           inputBox->borderTop + inputBox->borderBottom;
                    }
                    
                    inputBox->isInput = true;
                    inputBox->inputType = inputType;
                    applyControlStyle(inputBox, childElement);
                    
                    continue;
                }
            }
            
            // Button-like inputs: a label from their value. (A <button> is an
            // ordinary container: its content, icons included, is laid out
            // below like any element's, with the UA sheet's look.)
            std::string buttonType = childTag == "input" ? childElement->getAttribute("type") : std::string();
            std::transform(buttonType.begin(), buttonType.end(), buttonType.begin(), ::tolower);
            if (buttonType == "submit" || buttonType == "button" || buttonType == "reset") {
                const CSSComputedStyle* style = g_cssEngine->getComputedStyle(childElement);
                LayoutBox* btnBox = addChild(parentBox);
                btnBox->type = LayoutType::Block;
                if (style) {
                    applyBoxStyle(btnBox, *style);
                    btnBox->bgFromStyle = true;   // see applyPaintOnlyChanges
                    if (style->display == DisplayValue::Inline) btnBox->type = LayoutType::InlineBlock;
                    placeInFlow(btnBox, *style, *parentBox);
                    applyButtonLayout(btnBox, *style, *parentBox);
                }
                // Its value, or the default label of its type (a value="" is
                // an empty button)
                std::string label = childElement->getAttribute("value");
                if (!childElement->hasAttribute("value") && buttonType != "button")
                    label = buttonType == "reset" ? "Reset" : "Submit";
                if (style && !style->textTransform.empty())
                    label = ZepraBrowser::applyTextTransform(label, style->textTransform);
                if (!label.empty()) addTextRun(btnBox, childElement, label);
                continue;
            }

            // Handle select element (dropdown)
            if (childTag == "select") {
                LayoutBox* selBox = addChild(parentBox);
                selBox->type = LayoutType::InlineBlock;
                
                // The selected option's label (a user's or script's choice)
                std::string displayText;
                {
                    long index = Zepra::WebCore::selectedIndex(childElement);
                    auto options = Zepra::WebCore::selectOptions(childElement);
                    if (index >= 0) displayText = Zepra::WebCore::optionLabel(options[static_cast<size_t>(index)]);
                }
                if (displayText.empty() && Zepra::WebCore::selectOptions(childElement).empty()) displayText = "Select...";
                selBox->text = displayText;
                
                // Looks like the browser's own control unless the page styles it
                const CSSComputedStyle* style = g_cssEngine->getComputedStyle(childElement);
                selBox->fontSize = style && style->fontSize > 0 ? style->fontSize : 14;
                if (style) setFont(selBox, *style);   // (the options are measured in it)
                selBox->color = style ? cssColorToRGB(style->color) : 0x1D2330;
                // White comes from the UA sheet; a page's `transparent` stays
                selBox->hasBgColor = !style || !style->backgroundColor.isTransparent();
                selBox->bgColor = style && selBox->hasBgColor ? cssColorToRGB(style->backgroundColor) : 0xFFFFFF;
                if (style && selBox->hasBgColor) selBox->bgAlpha = style->backgroundColor.a;
                // Without its native look (CSS UI 4 §7.2) it has the page's
                // paddings alone, and no arrow
                selBox->selectArrow = !style || style->appearance != "none";
                if (selBox->selectArrow) {
                    selBox->paddingTop = style && style->paddingTop.value > 0 ? style->paddingTop.value : 3;
                    selBox->paddingBottom = style && style->paddingBottom.value > 0 ? style->paddingBottom.value : 3;
                    selBox->paddingLeft = style && style->paddingLeft.value > 0 ? style->paddingLeft.value : 6;
                    // Room on the right for the arrow
                    selBox->paddingRight = (style && style->paddingRight.value > 0 ? style->paddingRight.value : 6) + 16;
                } else {
                    selBox->paddingTop = style->paddingTop.value;
                    selBox->paddingBottom = style->paddingBottom.value;
                    selBox->paddingLeft = style->paddingLeft.value;
                    selBox->paddingRight = style->paddingRight.value;
                }
                if (style && (style->borderTopLeftRadius > 0 || style->borderTopLeftRadiusPercent > 0 || !selBox->selectArrow))
                    setCornerRadii(selBox, *style);
                else selBox->borderRadius = 3;
                if (style) {
                    // (the UA sheet has the usual border)
                    selBox->borderTop = style->borderTopWidth;
                    selBox->borderRight = style->borderRightWidth;
                    selBox->borderBottom = style->borderBottomWidth;
                    selBox->borderLeft = style->borderLeftWidth;
                    setBorderPaint(selBox, *style);
                } else {
                    selBox->borderTop = selBox->borderRight = selBox->borderBottom = selBox->borderLeft = 1;
                    selBox->borderColor = 0x8A8F98;
                }
                // As wide as its longest option, as tall as a line
                float widest = 0;
                for (DOMElement* option : Zepra::WebCore::selectOptions(childElement)) {
                    widest = std::max(widest, pageTextWidth(Zepra::WebCore::optionLabel(option), selBox->fontSize, selBox));
                }
                widest = std::max(widest, pageTextWidth(displayText, selBox->fontSize, selBox));
                // (never 0, which the layout takes for "not set")
                selBox->width = std::max(1.0f, widest + selBox->paddingLeft + selBox->paddingRight + selBox->borderLeft +
                                                   selBox->borderRight);
                if (style && !style->width.isAuto() && style->width.value > 0 &&
                    style->width.unit == Zepra::WebCore::CSSLength::Unit::Px) {
                    selBox->width = style->width.value;
                }
                selBox->height = selBox->fontSize + 4 + selBox->paddingTop + selBox->paddingBottom + selBox->borderTop +
                                 selBox->borderBottom;
                selBox->isSelect = true;
                applyControlStyle(selBox, childElement);
                continue;
            }

            // Handle textarea element
            if (childTag == "textarea") {
                LayoutBox* taBox = addChild(parentBox);
                taBox->type = LayoutType::Block;
                taBox->isInput = true;
                taBox->inputType = "textarea";
                taBox->text = Zepra::WebCore::formControlValue(childElement);
                taBox->placeholder = childElement->getAttribute("placeholder");
                applyControlStyle(taBox, childElement);
                if (taBox->text.empty() && !taBox->placeholder.empty())
                    taBox->text = taBox->placeholder;
                
                const CSSComputedStyle* style = g_cssEngine->getComputedStyle(childElement);
                if (style) {
                    taBox->fontSize = style->fontSize;
                    setFont(taBox, *style);
                    taBox->color = cssColorToRGB(style->color);
                    taBox->hasBgColor = !style->backgroundColor.isTransparent();
                    if (taBox->hasBgColor) {
                        taBox->bgColor = cssColorToRGB(style->backgroundColor);
                        taBox->bgAlpha = style->backgroundColor.a;
                    }
                    taBox->paddingTop = style->paddingTop.value;
                    taBox->paddingBottom = style->paddingBottom.value;
                    taBox->paddingLeft = style->paddingLeft.value;
                    taBox->paddingRight = style->paddingRight.value;
                    setCornerRadii(taBox, *style);
                    taBox->borderTop = style->borderTopWidth;
                    taBox->borderRight = style->borderRightWidth;
                    taBox->borderBottom = style->borderBottomWidth;
                    taBox->borderLeft = style->borderLeftWidth;
                    setBorderPaint(taBox, *style);
                } else {
                    taBox->fontSize = 14;
                    taBox->color = 0x333333;
                    taBox->bgColor = 0xFFFFFF;
                    taBox->hasBgColor = true;
                    taBox->paddingTop = 8; taBox->paddingBottom = 8;
                    taBox->paddingLeft = 8; taBox->paddingRight = 8;
                    taBox->borderRadius = 4;
                    taBox->borderTop = 1;
                    taBox->borderColor = 0x555555;
                }
                
                // Textarea default size (rows/cols)
                int rows = 3;
                if (childElement->hasAttribute("rows")) {
                    try { rows = std::stoi(childElement->getAttribute("rows")); } catch (...) {}
                }
                taBox->width = 300;
                taBox->height = std::clamp(rows, 1, 1000) * (taBox->fontSize + 4) + taBox->paddingTop + taBox->paddingBottom;
                // The page's own size wins over rows and the default width
                if (style && !style->width.isAuto() && style->width.value > 0) taBox->cssWidth = cssToLayout(style->width);
                if (style && !style->height.isAuto() && style->height.value > 0) taBox->cssHeight = cssToLayout(style->height);

                continue;
            }
            if (childTag == "img") {
                // <picture> sources, srcset and sizes pick it for the viewport and DPR
                std::string src = Zepra::WebCore::selectImageSource(childElement);
                // std::cout << "[Layout] processing img src=" << src << std::endl;
                {
                    // Without a source it is a box as large as its style
                    // says (a script gives it one later), or its text
                    LayoutBox* imgBox = addChild(parentBox);
                    imgBox->type = LayoutType::InlineBlock;
                    imgBox->isImage = true;
                    imgBox->text = src.empty() ? "[IMG: No source]" : "[IMG: Loading...]";
                    imgBox->placeholder = childElement->getAttribute("alt");
                    if (const CSSComputedStyle* imgStyle = g_cssEngine ? g_cssEngine->getComputedStyle(childElement) : nullptr) {
                        // width/height from CSS or the width/height attributes;
                        // layout sizes the box from these and the natural size
                        applyBoxStyle(imgBox, *imgStyle);
                        imgBox->type = isBlockOutside(*imgStyle) ? LayoutType::Block : LayoutType::InlineBlock;
                        placeInFlow(imgBox, *imgStyle, *parentBox);
                    }
                    // What its height will be of a width that the style sets
                    // (percentages say nothing about it)
                    auto dimension = [&](const char* name) {
                        const std::string value = childElement->getAttribute(name);
                        return value.find('%') == std::string::npos ? std::strtof(value.c_str(), nullptr) : 0.0f;
                    };
                    const float ratioW = dimension("width"), ratioH = dimension("height");
                    if (ratioW > 0 && ratioH > 0 && std::isfinite(ratioW / ratioH)) imgBox->expectedRatio = ratioW / ratioH;
                    if (src.empty()) continue;
                    src = resolveUrl(g_currentUrl, src);

                    // The most CSS px the box can be, when its style fixes it: a
                    // much larger image is decoded smaller
                    auto pxLimit = [](const ZepraBrowser::LayoutLength& size, const ZepraBrowser::LayoutLength& max) {
                        using U = ZepraBrowser::LayoutLength::Unit;
                        float limit = size.unit == U::Px ? size.value : 0;
                        if (max.unit == U::Px && max.value > 0 && (limit <= 0 || max.value < limit)) limit = max.value;
                        return limit;
                    };
                    ZepraBrowser::g_lazyImageLoader.queueImage(imgBox, src, 0, g_activeTabId, imageRequester(),
                                                               pxLimit(imgBox->cssWidth, imgBox->cssMaxWidth),
                                                               pxLimit(imgBox->cssHeight, imgBox->cssMaxHeight));
                }
                continue;
            }
            // <canvas>: a replaced box the size of its bitmap; scripts draw into it
            // <video> and <audio controls> are replaced boxes painted like a
            // canvas (layout_gfx_canvas hands them to the media controls);
            // <audio> without controls isn't rendered
            const bool mediaBox = childTag == "video" || childTag == "audio";
            if (mediaBox && !ZepraBrowser::Media::Controls::rendered(childElement)) continue;
            if (childTag == "canvas" || mediaBox) {
                LayoutBox* canvasBox = addChild(parentBox);
                canvasBox->type = LayoutType::InlineBlock;
                canvasBox->isImage = true;
                canvasBox->isCanvas = true;
                if (mediaBox) {
                    auto* media = g_scriptContext ? g_scriptContext->media() : nullptr;
                    if (media) media->ensure(childElement);
                    ZepraBrowser::Media::Controls::naturalSize(media, childElement, canvasBox->naturalWidth,
                                                               canvasBox->naturalHeight);
                } else {
                canvasBox->naturalWidth = Zepra::WebCore::CanvasRegistry::attributeSize(childElement, "width");
                canvasBox->naturalHeight = Zepra::WebCore::CanvasRegistry::attributeSize(childElement, "height");
                }
                if (const CSSComputedStyle* cs = g_cssEngine ? g_cssEngine->getComputedStyle(childElement) : nullptr) {
                    applyBoxStyle(canvasBox, *cs);
                    canvasBox->type = isBlockOutside(*cs) ? LayoutType::Block : LayoutType::InlineBlock;
                    placeInFlow(canvasBox, *cs, *parentBox);
                }
                continue;
            }
            // <iframe>: a replaced box 300 by 150 without a ratio, whose page
            // layout_gfx_canvas paints (page_frames.hpp)
            if (childTag == "iframe" || childTag == "frame") {
                LayoutBox* frameBox = addChild(parentBox);
                frameBox->type = LayoutType::InlineBlock;
                frameBox->isImage = true;
                frameBox->isCanvas = true;
                frameBox->noNaturalRatio = true;
                frameBox->naturalWidth = 300;
                frameBox->naturalHeight = 150;
                if (const CSSComputedStyle* cs = g_cssEngine ? g_cssEngine->getComputedStyle(childElement) : nullptr) {
                    applyBoxStyle(frameBox, *cs);
                    frameBox->type = isBlockOutside(*cs) ? LayoutType::Block : LayoutType::InlineBlock;
                    placeInFlow(frameBox, *cs, *parentBox);
                }
                continue;
            }
            // Embedded <svg> — extract and render via nxsvg
            if (childTag == "svg") {
                auto dim = ZepraBrowser::UI::getSvgDimensions(childElement);
                // The subtree with the painting properties each element computes to
                // (fill, stroke, ... from CSS rules, attributes and inheritance)
                std::string svgStr = Zepra::WebCore::SvgInline::serialize(childElement, g_cssEngine.get());
                
                if (!svgStr.empty()) {
                    LayoutBox* svgBox = addChild(parentBox);
                    svgBox->type = LayoutType::InlineBlock;
                    svgBox->isImage = true;
                    svgBox->svgData = svgStr;
                    svgBox->naturalWidth = dim.width;
                    svgBox->naturalHeight = dim.height;
                    svgBox->naturalRatioOnly = dim.ratioOnly;
                    if (const CSSComputedStyle* svgStyle = g_cssEngine ? g_cssEngine->getComputedStyle(childElement) : nullptr) {
                        applyBoxStyle(svgBox, *svgStyle);  // its color is currentColor
                        svgBox->type = isBlockOutside(*svgStyle) ? LayoutType::Block : LayoutType::InlineBlock;
                        placeInFlow(svgBox, *svgStyle, *parentBox);
                    }
                }
                continue;
            }
            // Determine if this is a block-level element that needs its own container
            // Following Firefox's frame tree pattern: block elements create their own frame
            bool isBlockElement = false;
            
            // Get child's computed style for display property check
            const CSSComputedStyle* childStyle = g_cssEngine ? 
                g_cssEngine->getComputedStyle(childElement) : nullptr;
            
            // Columns and column groups make no boxes (their widths aren't used yet),
            // nor does display: none (<div hidden> under Tailwind's preflight, whose
            // [hidden] rule is !important, was a block with an empty line's height)
#pragma push_macro("None")
#undef None
            if (childStyle && (childStyle->display == DisplayValue::TableColumn ||
                               childStyle->display == DisplayValue::TableColumnGroup ||
                               childStyle->display == DisplayValue::None)) {
                continue;
            }
#pragma pop_macro("None")

            // display: contents: the element makes no box, its children are
            // laid out as its parent's (CSS Display 3 §2.5)
            if (childStyle && childStyle->display == DisplayValue::Contents) {
                buildLayoutFromDOM(childElement, parentBox, nowInLink, href, target);
                continue;
            }

            // <br> ends its line and <wbr> is where one may end, whatever
            // their display (HTML Rendering §15.3.4)
            if (childTag == "br" || childTag == "wbr") {
                LayoutBox* brk = addChild(parentBox);
                brk->type = LayoutType::Inline;
                if (childStyle) applyBoxStyle(brk, *childStyle);
                brk->lineBreak = childTag == "br" ? 1 : 2;
                brk->positionType = 0;
                brk->floatType = 0;
                continue;
            }

            // 1. CSS display property (highest priority)
            if (childStyle) {
                isBlockElement = isBlockified(*childStyle, *parentBox);
                switch (childStyle->display) {
                    case DisplayValue::Table:
                    case DisplayValue::InlineTable:
                    case DisplayValue::TableRowGroup:
                    case DisplayValue::TableHeaderGroup:
                    case DisplayValue::TableFooterGroup:
                    case DisplayValue::TableRow:
                    case DisplayValue::TableCell:
                    case DisplayValue::TableCaption:
                    case DisplayValue::Block:
                    case DisplayValue::Flex:
                    case DisplayValue::InlineFlex:
                    case DisplayValue::Grid:
                    case DisplayValue::InlineGrid:
                    case DisplayValue::InlineBlock:
                    case DisplayValue::ListItem:
                        isBlockElement = true;
                        break;
                    default:
                        break;
                }
            }
            
            // A button's box holds its content even where the page sets it
            // `display: inline` (it is then an inline-block)
            const bool inlineButton = childTag == "button" && !isBlockElement;
            if (inlineButton) isBlockElement = true;

            // 2. HTML5 block elements fallback (when CSS doesn't specify)
            if (!isBlockElement) {
                if (childTag == "div" || childTag == "p" || childTag == "article" ||
                    childTag == "section" || childTag == "header" || childTag == "footer" ||
                    childTag == "nav" || childTag == "main" || childTag == "aside" ||
                    childTag == "h1" || childTag == "h2" || childTag == "h3" ||
                    childTag == "h4" || childTag == "h5" || childTag == "h6" ||
                    childTag == "ul" || childTag == "ol" || childTag == "li" ||
                    childTag == "pre" || childTag == "blockquote" || childTag == "form" ||
                    childTag == "table" || childTag == "figure" || childTag == "figcaption" ||
                    childTag == "address" || childTag == "details" || childTag == "summary") {
                    isBlockElement = true;
                }
            }
            
            if (isBlockElement) {
                // Create a Block container for this element (Firefox pattern)
                LayoutBox* blockBox = addChild(parentBox);
                blockBox->type = LayoutType::Block;
                
                // Apply CSS styles to this block container
                if (childStyle) {
                    applyBoxStyle(blockBox, *childStyle);
                    blockBox->bgFromStyle = true;   // see applyPaintOnlyChanges
                    switch (childStyle->display) {
                        case DisplayValue::Flex: case DisplayValue::InlineFlex:
                        case DisplayValue::Grid: case DisplayValue::InlineGrid:
                        case DisplayValue::InlineBlock:
                            break;
                        default:
                            applyTableDisplay(blockBox, childElement, childTag, childStyle);
                            break;
                    }
                    if (inlineButton) blockBox->type = LayoutType::InlineBlock;
                    placeInFlow(blockBox, *childStyle, *parentBox);
                    if (childTag == "button") applyButtonLayout(blockBox, *childStyle, *parentBox);
                    if (childStyle->display == DisplayValue::ListItem) addListMarker(childElement, blockBox, *childStyle);
                } else {
                    // Fallback margins for common block tags (no CSS engine available)
                    if (childTag == "h1") { blockBox->marginTop = 16; blockBox->marginBottom = 16; blockBox->fontSize = 32; blockBox->bold = true; }
                    else if (childTag == "h2") { blockBox->marginTop = 12; blockBox->marginBottom = 12; blockBox->fontSize = 24; blockBox->bold = true; }
                    else if (childTag == "h3") { blockBox->marginTop = 10; blockBox->marginBottom = 10; blockBox->fontSize = 20; blockBox->bold = true; }
                    else if (childTag == "p" || childTag == "div") { blockBox->marginTop = 8; blockBox->marginBottom = 8; }
                    else if (childTag == "li") { blockBox->marginTop = 4; blockBox->marginBottom = 4; }
                }
                
                // Recurse into this block container (children become its children)
                buildLayoutFromDOM(childElement, blockBox, nowInLink, href, target);
            } else {
                // Inline element: create its own LayoutBox for proper style containment
                LayoutBox* inlineBox = addChild(parentBox);
                inlineBox->type = LayoutType::Inline;
                
                if (childStyle) {
                    applyBoxStyle(inlineBox, *childStyle);
                    inlineBox->bgFromStyle = true;   // see applyPaintOnlyChanges
                    makeInlineBox(inlineBox);
                }
                
                // Link styling on the inline box itself
                if (nowInLink && !href.empty()) {
                    inlineBox->isLink = true;
                    inlineBox->href = href;
                    inlineBox->target = target;
                }
                
                // Recurse into this inline box (children become its children)
                buildLayoutFromDOM(childElement, inlineBox, nowInLink, href, target);
            }
        }
    }
    addGeneratedContentBox(element, parentBox, "after");

    // (a display: contents element leaves these to the one that has the box)
    if (style && style->display == DisplayValue::Contents && element != g_document->body()) return;
    if (parentBox->type == LayoutType::Flex || parentBox->type == LayoutType::Grid) wrapItemText(parentBox, style);
    fixupTableChildren(parentBox, style);
}
#endif

// ============================================================================
// GFX PRIMITIVES (NXRender Integration)
// ============================================================================

// Using NXRender GpuContext for all graphics operations
// Provides abstraction layer over OpenGL for future backends

static NXRender::GpuContext g_nxGpu;  // NXRender GPU context

namespace gfx {

void init(int w, int h) {
    // Initialize NXRender GpuContext
    g_nxGpu.init(w, h);
    g_nxGpu.setViewport(0, 0, w, h);
}

void resize(int w, int h) { 
    g_nxGpu.setViewport(0, 0, w, h);
}

void set2D() {
    g_nxGpu.beginFrame();
}

void clear(uint32_t c) {
    g_nxGpu.clear(NXRender::Color(c));
}

// Test hook: with ZEPRA_CAPTURE=<file.bmp> set, the first frame drawn after
// ZEPRA_CAPTURE_MS milliseconds (default 8000, counted from process start) is
// written to that file. It reads the GL frame itself, so it works when the
// screen is off or covered.
// ZEPRA_OFFSCREEN=1 (Linux) is its companion: the browser draws without a
// window or a display, in software. See platform/linux_offscreen_platform.h.
static const auto g_captureClockStart = std::chrono::steady_clock::now();
static void captureFrameIfRequested() {
    static const char* path = std::getenv("ZEPRA_CAPTURE");
    static bool done = false;
    if (!path || !*path || done) return;
    const char* delayEnv = std::getenv("ZEPRA_CAPTURE_MS");
    long delayMs = delayEnv ? std::atol(delayEnv) : 8000;
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - g_captureClockStart).count();
    if (elapsed < delayMs) return;
    done = true;

    int w = g_nxGpu.width(), h = g_nxGpu.height();
    std::vector<uint8_t> rgb;
    if (!g_nxGpu.readPixels(0, 0, w, h, rgb)) {
        std::cerr << "[Capture] glReadPixels failed" << std::endl;
        return;
    }
    // 24-bit BMP: rows bottom-up (as GL returns them), BGR, padded to 4 bytes
    int rowBytes = (w * 3 + 3) & ~3;
    uint32_t dataSize = (uint32_t)rowBytes * h, fileSize = 54 + dataSize;
    uint8_t header[54] = {'B', 'M'};
    auto put32 = [&](int at, uint32_t v) { for (int i = 0; i < 4; i++) header[at + i] = (v >> (8 * i)) & 0xFF; };
    put32(2, fileSize); put32(10, 54); put32(14, 40); put32(18, (uint32_t)w); put32(22, (uint32_t)h);
    header[26] = 1; header[28] = 24; put32(34, dataSize);
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(header), sizeof(header));
    std::vector<uint8_t> row(rowBytes, 0);
    for (int y = 0; y < h; y++) {
        const uint8_t* src = rgb.data() + (size_t)y * w * 3;
        for (int x = 0; x < w; x++) {
            row[x * 3] = src[x * 3 + 2];
            row[x * 3 + 1] = src[x * 3 + 1];
            row[x * 3 + 2] = src[x * 3];
        }
        out.write(reinterpret_cast<const char*>(row.data()), rowBytes);
    }
    std::cout << "[Capture] wrote " << path << " (" << w << "x" << h << ")" << std::endl;
}

void present() { 
    g_nxGpu.endFrame();
    captureFrameIfRequested();
    // glXSwapBuffers(g_display, g_window); // Handled by NXRender Platform
}

void rect(float x, float y, float w, float h, uint32_t c, uint8_t a = 255) {
    g_nxGpu.fillRect(NXRender::Rect(x, y, w, h), NXRender::Color(c).withAlpha(a));
}

void rrect(float x, float y, float w, float h, float rad, uint32_t c, uint8_t a = 255) {
    // The GPU's rounded rect places corner vertices at (x + r ± r): a radius
    // past half the box (border-radius: 9999px) must be clamped first
    rad = std::max(0.0f, std::min({rad, w / 2, h / 2}));
    g_nxGpu.fillRoundedRect(NXRender::Rect(x, y, w, h), NXRender::Color(c).withAlpha(a), rad);
}

void circle(float cx, float cy, float rad, uint32_t c, uint8_t a = 255) {
    g_nxGpu.fillCircle(cx, cy, rad, NXRender::Color(c).withAlpha(a));
}

void gradient(float x, float y, float w, float h, uint32_t c1, uint32_t c2) {
    g_nxGpu.fillRectGradient(NXRender::Rect(x, y, w, h), 
                              NXRender::Color(c1).withAlpha(255), NXRender::Color(c2).withAlpha(255), 
                              false);  // vertical gradient
}

void border(float x, float y, float w, float h, float thick, uint32_t c) {
    g_nxGpu.strokeRect(NXRender::Rect(x, y, w, h), NXRender::Color(c).withAlpha(255), thick);
}

void texture(float x, float y, float w, float h, uint32_t textureId) {
    g_nxGpu.drawTexture(textureId, NXRender::Rect(x, y, w, h));
}

// SVGs are rasterized (nanosvg, via SvgRaster) at the size they are drawn and
// kept as textures, least recently used dropped past kSvgCacheBytes.
struct SvgTexture {
    uint32_t id = 0;   // 0 = rasterizing failed; not retried for this key
    size_t bytes = 0;
    uint64_t lastUse = 0;
};
static std::unordered_map<std::string, SvgTexture> g_svgTextures;
static size_t g_svgTextureBytes = 0;
static uint64_t g_svgUseClock = 0;
static constexpr size_t kSvgCacheBytes = 48u << 20;

static auto dropSvgTexture(std::unordered_map<std::string, SvgTexture>::iterator it) {
    if (it->second.id) g_nxGpu.destroyTexture(it->second.id);
    g_svgTextureBytes -= it->second.bytes;
    return g_svgTextures.erase(it);
}

static void keepSvgBudget() {
    while (g_svgTextureBytes > kSvgCacheBytes && !g_svgTextures.empty()) {
        auto oldest = g_svgTextures.begin();
        for (auto e = g_svgTextures.begin(); e != g_svgTextures.end(); ++e)
            if (e->second.lastUse < oldest->second.lastUse) oldest = e;
        dropSvgTexture(oldest);
    }
}

/// Drops what was last drawn at or before `clock` (g_svgUseClock then)
static void dropSvgTexturesUnusedSince(uint64_t clock) {
    for (auto it = g_svgTextures.begin(); it != g_svgTextures.end();)
        it = it->second.lastUse <= clock ? dropSvgTexture(it) : std::next(it);
}

// `cssWidth`, `cssHeight`: the box in CSS px for a page's SVG (an inline
// <svg> without a viewBox draws its user units as these px); 0 otherwise
void svgImage(const std::string& key, const std::string& svgText, float x, float y, float w, float h,
              uint32_t currentColor, bool whiteIsCurrentColor, float cssWidth = 0, float cssHeight = 0) {
    int px = (int)std::lround(x), py = (int)std::lround(y);
    int pw = (int)std::lround(w), ph = (int)std::lround(h);
    if (pw <= 0 || ph <= 0 || svgText.empty()) return;
    std::string cacheKey = key + "|" + std::to_string(pw) + "x" + std::to_string(ph) + "|" +
                           std::to_string(currentColor & 0xFFFFFF) + (whiteIsCurrentColor ? "t" : "");
    if (cssWidth > 0 && cssHeight > 0) {
        cacheKey += "|" + std::to_string((int)std::lround(cssWidth * 16)) + "x" +
                    std::to_string((int)std::lround(cssHeight * 16));
    }
    auto it = g_svgTextures.find(cacheKey);
    if (it == g_svgTextures.end()) {
        SvgTexture tex;
        std::vector<uint8_t> rgba;
        ZepraBrowser::SvgRaster::Options options;
        options.currentColor = currentColor & 0xFFFFFF;
        options.whiteIsCurrentColor = whiteIsCurrentColor;
        options.viewportWidth = cssWidth;
        options.viewportHeight = cssHeight;
        if (ZepraBrowser::SvgRaster::rasterize(svgText, pw, ph, options, rgba)) {
            tex.id = g_nxGpu.createTexture(pw, ph, rgba.data());
            tex.bytes = rgba.size();
        }
        g_svgTextureBytes += tex.bytes;
        keepSvgBudget();
        it = g_svgTextures.emplace(cacheKey, tex).first;
    }
    it->second.lastUse = ++g_svgUseClock;
    if (it->second.id) g_nxGpu.drawTexture(it->second.id, NXRender::Rect((float)px, (float)py, (float)pw, (float)ph));
}

// mask-image over a background colour: the SVG's alpha, filled with `color`
// at `alpha`, rasterized per size and cached with the other SVG textures
void svgMaskImage(const std::string& key, const std::string& svgText, float x, float y, float w, float h,
                  uint32_t color, uint8_t alpha) {
    int pw = (int)std::lround(w), ph = (int)std::lround(h);
    if (pw <= 0 || ph <= 0 || svgText.empty() || alpha == 0) return;
    std::string cacheKey = key + "|" + std::to_string(pw) + "x" + std::to_string(ph) + "|m" +
                           std::to_string(color & 0xFFFFFF) + "/" + std::to_string(alpha);
    auto it = g_svgTextures.find(cacheKey);
    if (it == g_svgTextures.end()) {
        SvgTexture tex;
        std::vector<uint8_t> rgba;
        ZepraBrowser::SvgRaster::Options options;
        options.currentColor = color & 0xFFFFFF;
        if (ZepraBrowser::SvgRaster::rasterize(svgText, pw, ph, options, rgba)) {
            const uint8_t r = (color >> 16) & 0xFF, g = (color >> 8) & 0xFF, b = color & 0xFF;
            for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
                rgba[i] = r;
                rgba[i + 1] = g;
                rgba[i + 2] = b;
                rgba[i + 3] = (uint8_t)((rgba[i + 3] * alpha + 127) / 255);
            }
            tex.id = g_nxGpu.createTexture(pw, ph, rgba.data());
            tex.bytes = rgba.size();
        }
        g_svgTextureBytes += tex.bytes;
        keepSvgBudget();
        it = g_svgTextures.emplace(cacheKey, tex).first;
    }
    it->second.lastUse = ++g_svgUseClock;
    if (it->second.id) {
        g_nxGpu.drawTexture(it->second.id, NXRender::Rect((float)std::lround(x), (float)std::lround(y), (float)pw, (float)ph));
    }
}

// A gradient background, drawn on the CPU once per size and kept as a
// texture (sharing the SVG textures' memory budget)
// A bitmap drawn on the CPU once per key and kept as a texture (sharing the
// SVG textures' memory budget); `draw` fills it, false when it is empty
static void cachedRaster(const std::string& cacheKey, int pw, int ph, const NXRender::Rect& dest,
                         const std::function<bool(std::vector<uint8_t>&)>& draw) {
    auto it = g_svgTextures.find(cacheKey);
    if (it == g_svgTextures.end()) {
        SvgTexture tex;
        std::vector<uint8_t> rgba;
        if (draw(rgba)) {
            tex.id = g_nxGpu.createTexture(pw, ph, rgba.data());
            tex.bytes = rgba.size();
        }
        g_svgTextureBytes += tex.bytes;
        keepSvgBudget();
        it = g_svgTextures.emplace(cacheKey, tex).first;
    }
    it->second.lastUse = ++g_svgUseClock;
    if (it->second.id) g_nxGpu.drawTexture(it->second.id, dest);
}

// A gradient background (gradient_raster.cpp)
void gradientBackground(float x, float y, const ZepraBrowser::GradientBackground& bg, float zoom = 1) {
    int pw = 0, ph = 0;
    ZepraBrowser::gradientPixelSize(bg.width, bg.height, pw, ph);
    cachedRaster("grad|" + ZepraBrowser::gradientBackgroundKey(bg, pw, ph), pw, ph,
                 NXRender::Rect(x, y, bg.width * zoom, bg.height * zoom),
                 [&](std::vector<uint8_t>& rgba) { return ZepraBrowser::rasterizeGradientBackground(bg, pw, ph, rgba); });
}

// One box-shadow (box_shadow.cpp)
void boxShadow(float x, float y, const ZepraBrowser::ShadowBox& box, const ZepraBrowser::BoxShadow& shadow,
               float zoom = 1) {
    ZepraBrowser::ShadowRect r = ZepraBrowser::shadowRect(box, shadow);
    int pw = 0, ph = 0;
    ZepraBrowser::shadowPixelSize(r, pw, ph);
    cachedRaster(ZepraBrowser::shadowKey(box, shadow, pw, ph), pw, ph, 
                 NXRender::Rect(x + r.x * zoom, y + r.y * zoom, r.width * zoom, r.height * zoom),
                 [&](std::vector<uint8_t>& rgba) { return ZepraBrowser::rasterizeShadow(box, shadow, pw, ph, rgba); });
}

// One text-shadow of a run whose baseline starts at (x, y), in window
// pixels: the glyphs in the shadow's colour, or blurred, a bitmap of them
void textShadow(const std::string& str, float x, float y, nxfont::Font* font, float letter, float word, float blur,
                uint32_t color, uint8_t alpha) {
    if (!font || alpha == 0) return;
    if (blur < 0.5f) {
        font->drawText(str, x, y, R(color), G(color), B(color), letter, word, alpha);
        return;
    }
    const int pad = (int)std::ceil(blur * 1.5f) + 1;
    const nxfont::TextInk ink = font->textInk(str, letter, word);
    const int w = ink.right - ink.left + 2 * pad, h = ink.bottom - ink.top + 2 * pad;
    if (ink.right <= ink.left || ink.bottom <= ink.top || (double)w * h > 4.0e6) return;
    char key[96];
    std::snprintf(key, sizeof key, "textshadow:%p:%d:%.2f:%.2f:%.2f:%06x:%d:", (void*)font, font->getSize(), letter, word,
                  blur, color, (int)alpha);
    cachedRaster(key + str, w, h, NXRender::Rect(std::round(x) + ink.left - pad, std::round(y) + ink.top - pad, w, h),
                 [&](std::vector<uint8_t>& rgba) {
        std::vector<float> coverage((size_t)w * h);
        font->drawCoverage(str, letter, word, pad - ink.left, pad - ink.top, w, h, coverage);
        ZepraBrowser::blurCoverage(coverage, w, h, blur / 2);
        rgba.resize((size_t)w * h * 4);
        for (size_t i = 0; i < coverage.size(); i++) {
            rgba[i * 4] = R(color);
            rgba[i * 4 + 1] = G(color);
            rgba[i * 4 + 2] = B(color);
            rgba[i * 4 + 3] = (uint8_t)std::lround(std::clamp(coverage[i], 0.0f, 1.0f) * alpha);
        }
        return true;
    });
}

// A background colour with a mix-blend-mode: the pixels under it are read
// back, mixed on the CPU (blend_modes.cpp) and drawn over as a texture
void blendFill(float x, float y, float w, float h, float radius, uint32_t color, uint8_t alpha, uint8_t mode) {
    // Window pixels (the GL framebuffer may be larger on HiDPI screens)
    float scale = g_width > 0 ? (float)g_nxGpu.width() / (float)g_width : 1.0f;
    int px = (int)std::floor(x * scale), py = (int)std::floor(y * scale);
    int pw = (int)std::ceil((x + w) * scale) - px, ph = (int)std::ceil((y + h) * scale) - py;
    int fbw = g_nxGpu.width(), fbh = g_nxGpu.height();
    int x0 = std::max(0, px), y0 = std::max(0, py), x1 = std::min(fbw, px + pw), y1 = std::min(fbh, py + ph);
    if (x1 <= x0 || y1 <= y0) return;
    int rw = x1 - x0, rh = y1 - y0;
    std::vector<uint8_t> under;
    if (!g_nxGpu.readPixels(x0, fbh - y1, rw, rh, under)) {
        rrect(x, y, w, h, radius, color, alpha);
        return;
    }
    auto blend = static_cast<ZepraBrowser::BlendMode>(mode);
    float r = std::min({radius, w / 2, h / 2}) * scale;
    std::vector<uint8_t> rgba((size_t)rw * rh * 4);
    for (int j = 0; j < rh; j++) {
        const uint8_t* src = &under[(size_t)(rh - 1 - j) * rw * 3];  // GL rows run bottom-up
        for (int i = 0; i < rw; i++) {
            uint32_t backdrop = ((uint32_t)src[i * 3] << 16) | ((uint32_t)src[i * 3 + 1] << 8) | src[i * 3 + 2];
            uint32_t out = ZepraBrowser::blendPixel(blend, backdrop, color, alpha);
            // Rounded corners: outside them the backdrop stays
            float cx = x0 + i + 0.5f - px, cy = y0 + j + 0.5f - py;
            float inside = 1;
            if (r > 0) {
                float qx = std::clamp(cx, r, pw - r), qy = std::clamp(cy, r, ph - r);
                inside = std::clamp(r - std::hypot(cx - qx, cy - qy) + 0.5f, 0.0f, 1.0f);
            }
            uint8_t* d = &rgba[((size_t)j * rw + i) * 4];
            d[0] = (out >> 16) & 0xFF;
            d[1] = (out >> 8) & 0xFF;
            d[2] = out & 0xFF;
            d[3] = (uint8_t)std::lround(inside * 255);
        }
    }
    uint32_t tex = g_nxGpu.createTexture(rw, rh, rgba.data());
    if (!tex) return;
    g_nxGpu.drawTexture(tex, NXRender::Rect(x0 / scale, y0 / scale, rw / scale, rh / scale));
    g_nxGpu.destroyTexture(tex);
}

// backdrop-filter: blur(): the pixels under the box are read back, blurred
// on the CPU (three box blurs approximate the Gaussian) and drawn back
// inside the box's rounded rectangle, before its background
void backdropBlur(float x, float y, float w, float h, float radius, float blur) {
    float scale = g_width > 0 ? (float)g_nxGpu.width() / (float)g_width : 1.0f;
    int px = (int)std::floor(x * scale), py = (int)std::floor(y * scale);
    int pw = (int)std::ceil((x + w) * scale) - px, ph = (int)std::ceil((y + h) * scale) - py;
    int fbw = g_nxGpu.width(), fbh = g_nxGpu.height();
    int x0 = std::max(0, px), y0 = std::max(0, py), x1 = std::min(fbw, px + pw), y1 = std::min(fbh, py + ph);
    if (x1 <= x0 || y1 <= y0) return;
    int rw = x1 - x0, rh = y1 - y0;
    // Large areas are blurred at a lower resolution
    if ((size_t)rw * rh > (size_t)4000 * 1200) return;
    std::vector<uint8_t> under;
    if (!g_nxGpu.readPixels(x0, fbh - y1, rw, rh, under)) return;
    // Gaussian sigma = blur; box widths for three passes (W3C filter effects)
    float sigma = blur * scale;
    int d = std::max(1, (int)std::floor(sigma * 3.0f * std::sqrt(2.0f * 3.14159265f) / 4.0f + 0.5f));
    std::vector<float> a((size_t)rw * rh * 3), b(a.size());
    for (int j = 0; j < rh; j++) {
        const uint8_t* src = &under[(size_t)(rh - 1 - j) * rw * 3];  // GL rows run bottom-up
        for (int i = 0; i < rw * 3; i++) a[(size_t)j * rw * 3 + i] = src[i];
    }
    auto pass = [&](std::vector<float>& in, std::vector<float>& out, bool horizontal) {
        int n = horizontal ? rw : rh, lines = horizontal ? rh : rw;
        int lo = d / 2, hi = d - lo - 1;  // window [i - lo, i + hi], edges clamped
        for (int l = 0; l < lines; l++) {
            for (int c = 0; c < 3; c++) {
                auto at = [&](int k) -> float& {
                    k = std::clamp(k, 0, n - 1);
                    size_t idx = horizontal ? ((size_t)l * rw + k) : ((size_t)k * rw + l);
                    return in[idx * 3 + c];
                };
                float sum = 0;
                for (int k = -lo; k <= hi; k++) sum += at(k);
                for (int k = 0; k < n; k++) {
                    size_t idx = horizontal ? ((size_t)l * rw + k) : ((size_t)k * rw + l);
                    out[idx * 3 + c] = sum / d;
                    sum += at(k + hi + 1) - at(k - lo);
                }
            }
        }
    };
    for (int k = 0; k < 3; k++) {
        pass(a, b, true);
        pass(b, a, false);
    }
    float r = std::min({radius, w / 2, h / 2}) * scale;
    std::vector<uint8_t> rgba((size_t)rw * rh * 4);
    for (int j = 0; j < rh; j++) {
        for (int i = 0; i < rw; i++) {
            size_t s = ((size_t)j * rw + i) * 3;
            uint8_t* o = &rgba[((size_t)j * rw + i) * 4];
            o[0] = (uint8_t)std::clamp(a[s], 0.0f, 255.0f);
            o[1] = (uint8_t)std::clamp(a[s + 1], 0.0f, 255.0f);
            o[2] = (uint8_t)std::clamp(a[s + 2], 0.0f, 255.0f);
            float inside = 1;
            if (r > 0) {
                float cx = x0 + i + 0.5f - px, cy = y0 + j + 0.5f - py;
                float qx = std::clamp(cx, r, pw - r), qy = std::clamp(cy, r, ph - r);
                inside = std::clamp(r - std::hypot(cx - qx, cy - qy) + 0.5f, 0.0f, 1.0f);
            }
            o[3] = (uint8_t)std::lround(inside * 255);
        }
    }
    uint32_t tex = g_nxGpu.createTexture(rw, rh, rgba.data());
    if (!tex) return;
    g_nxGpu.drawTexture(tex, NXRender::Rect(x0 / scale, y0 / scale, rw / scale, rh / scale));
    g_nxGpu.destroyTexture(tex);
}

// The cell of a mask with `cells` across `pixels` that a pixel is in
static int maskCell(int pixel, int pixels, int cells) {
    return cells == pixels ? pixel : std::clamp((int)(((int64_t)pixel * cells) / std::max(1, pixels)), 0, cells - 1);
}

// backdrop-filter with other functions (setBackdropFilterCallback): the same
// with the whole list applied (css_filter.cpp). `zoom`: window pixels in a CSS px.
// `mask`, columns x rows cells over the rectangle, takes the place of the
// rounded corners.
void backdropFilter(float x, float y, float w, float h, float radius, const std::vector<ZepraBrowser::FilterOp>& ops,
                    float zoom, const std::vector<uint8_t>* mask = nullptr, int columns = 0, int rows = 0) {
    const float scale = g_width > 0 ? (float)g_nxGpu.width() / (float)g_width : 1.0f;
    const int px = (int)std::floor(x * scale), py = (int)std::floor(y * scale);
    const int pw = (int)std::ceil((x + w) * scale) - px, ph = (int)std::ceil((y + h) * scale) - py;
    const int fbw = g_nxGpu.width(), fbh = g_nxGpu.height();
    const int x0 = std::max(0, px), y0 = std::max(0, py), x1 = std::min(fbw, px + pw), y1 = std::min(fbh, py + ph);
    if (x1 <= x0 || y1 <= y0) return;
    const int rw = x1 - x0, rh = y1 - y0;
    if ((size_t)rw * rh > (size_t)4000 * 1200) return;
    std::vector<uint8_t> under;
    if (!g_nxGpu.readPixels(x0, fbh - y1, rw, rh, under) || under.size() < (size_t)rw * rh * 3) return;
    std::vector<float> layer((size_t)rw * rh * 4);
    for (int j = 0; j < rh; j++) {
        const uint8_t* src = &under[(size_t)(rh - 1 - j) * rw * 3];  // GL rows run bottom-up
        float* row = &layer[(size_t)j * rw * 4];
        for (int i = 0; i < rw; i++) {
            for (int c = 0; c < 3; c++) row[i * 4 + c] = src[i * 3 + c] / 255.0f;
            row[i * 4 + 3] = 1;
        }
    }
    ZepraBrowser::applyFilters(layer, rw, rh, ops, scale * zoom);
    const float r = std::min({radius, w / 2, h / 2}) * scale;
    std::vector<uint8_t> rgba((size_t)rw * rh * 4);
    for (int j = 0; j < rh; j++) {
        for (int i = 0; i < rw; i++) {
            const size_t at = ((size_t)j * rw + i) * 4;
            const float alpha = std::clamp(layer[at + 3], 0.0f, 1.0f);
            float inside = 1;
            if (mask) {
                inside = (*mask)[maskCell(x0 + i - px, pw, columns) + (size_t)maskCell(y0 + j - py, ph, rows) * columns] / 255.0f;
            } else if (r > 0) {
                const float cx = x0 + i + 0.5f - px, cy = y0 + j + 0.5f - py;
                const float qx = std::clamp(cx, r, pw - r), qy = std::clamp(cy, r, ph - r);
                inside = std::clamp(r - std::hypot(cx - qx, cy - qy) + 0.5f, 0.0f, 1.0f);
            }
            for (int c = 0; c < 3 && alpha > 0; c++)
                rgba[at + c] = (uint8_t)std::lround(std::clamp(layer[at + c] / alpha, 0.0f, 1.0f) * 255);
            rgba[at + 3] = (uint8_t)std::lround(inside * alpha * 255);
        }
    }
    const uint32_t tex = g_nxGpu.createTexture(rw, rh, rgba.data());
    if (!tex) return;
    g_nxGpu.drawTexture(tex, NXRender::Rect(x0 / scale, y0 / scale, rw / scale, rh / scale));
    g_nxGpu.destroyTexture(tex);
}

// filter (setFilterLayerCallback): the pixels inside the rectangle are kept
// and cleared to black (step 0), the box's paint over black is read and the
// rectangle cleared to white (step 1), then its paint over white is read,
// the box's layer recovered from the two, filtered on the CPU and drawn
// over what was kept (step 2). `zoom`: window pixels in a CSS px.
struct FilterCapture {
    int x0 = 0, y0 = 0, rw = 0, rh = 0;  // framebuffer pixels, y from the top
    float scale = 1;
    std::vector<uint8_t> under, black;   // RGB rows, top row first
};
static std::vector<FilterCapture> g_filterCaptures;

// Reads framebuffer pixels (y from the top) as RGB rows, top row first
static bool readRowsTopDown(int x0, int y0, int rw, int rh, std::vector<uint8_t>& rgb) {
    std::vector<uint8_t> raw;
    if (!g_nxGpu.readPixels(x0, g_nxGpu.height() - (y0 + rh), rw, rh, raw)) return false;
    if (raw.size() < (size_t)rw * rh * 3) return false;
    rgb.resize((size_t)rw * rh * 3);
    for (int j = 0; j < rh; j++)  // GL rows run bottom-up
        std::memcpy(&rgb[(size_t)j * rw * 3], &raw[(size_t)(rh - 1 - j) * rw * 3], (size_t)rw * 3);
    return true;
}

static void drawOpaqueRows(const FilterCapture& c, const std::vector<uint8_t>& rgba) {
    uint32_t tex = g_nxGpu.createTexture(c.rw, c.rh, rgba.data());
    if (!tex) return;
    g_nxGpu.drawTexture(tex, NXRender::Rect(c.x0 / c.scale, c.y0 / c.scale, c.rw / c.scale, c.rh / c.scale));
    g_nxGpu.destroyTexture(tex);
}

bool filterLayer(int step, float x, float y, float w, float h, const std::vector<ZepraBrowser::FilterOp>* ops,
                 float zoom) {
    if (step == 0) {
        FilterCapture c;
        c.scale = g_width > 0 ? (float)g_nxGpu.width() / (float)g_width : 1.0f;
        int px = (int)std::floor(x * c.scale), py = (int)std::floor(y * c.scale);
        int pw = (int)std::ceil((x + w) * c.scale) - px, ph = (int)std::ceil((y + h) * c.scale) - py;
        int fbw = g_nxGpu.width(), fbh = g_nxGpu.height();
        int x0 = std::max(0, px), y0 = std::max(0, py), x1 = std::min(fbw, px + pw), y1 = std::min(fbh, py + ph);
        if (x1 <= x0 || y1 <= y0) return false;
        c.x0 = x0;
        c.y0 = y0;
        c.rw = x1 - x0;
        c.rh = y1 - y0;
        if ((size_t)c.rw * c.rh > (size_t)4000 * 2400 || g_filterCaptures.size() >= 8) return false;
        if (!readRowsTopDown(c.x0, c.y0, c.rw, c.rh, c.under)) return false;
        g_nxGpu.fillRect(NXRender::Rect(c.x0 / c.scale, c.y0 / c.scale, c.rw / c.scale, c.rh / c.scale),
                         NXRender::Color(0x000000).withAlpha(255));
        g_filterCaptures.push_back(std::move(c));
        return true;
    }
    if (g_filterCaptures.empty()) return false;
    if (step == 1) {
        FilterCapture& c = g_filterCaptures.back();
        if (!readRowsTopDown(c.x0, c.y0, c.rw, c.rh, c.black)) c.black.clear();
        g_nxGpu.fillRect(NXRender::Rect(c.x0 / c.scale, c.y0 / c.scale, c.rw / c.scale, c.rh / c.scale),
                         NXRender::Color(0xFFFFFF).withAlpha(255));
        return true;
    }
    FilterCapture c = std::move(g_filterCaptures.back());
    g_filterCaptures.pop_back();
    const size_t pixels = (size_t)c.rw * c.rh;
    std::vector<uint8_t> white, rgba;
    std::vector<float> layer;
    if (c.black.size() == pixels * 3 && readRowsTopDown(c.x0, c.y0, c.rw, c.rh, white)) {
        ZepraBrowser::layerFromBlackAndWhite(c.black.data(), white.data(), pixels, layer);
        if (ops) ZepraBrowser::applyFilters(layer, c.rw, c.rh, *ops, c.scale * zoom);
    }
    // Without a layer (a failed read) what was there is put back
    const bool blend = ops && !ops->empty() && ops->back().kind == ZepraBrowser::FilterOp::Kind::Blend;
    ZepraBrowser::compositeLayerOver(layer, c.under.data(), pixels, rgba, blend ? ops->back().blendMode : 0);
    drawOpaqueRows(c, rgba);
    return !layer.empty();
}

// What was drawn in a rectangle, kept while a group of boxes paints over it
// (setRegionCallbacks): as a texture on the GPU, or read back when a mask
// says how much of it returns
struct SavedRegion {
    int x0 = 0, y0 = 0, rw = 0, rh = 0;  // framebuffer pixels, y from the top
    int px = 0, py = 0, pw = 0, ph = 0;  // the whole rectangle (the part above may be cut)
    float scale = 1;
    uint32_t texture = 0;
    std::vector<uint8_t> rgb;            // top row first
};
static std::vector<SavedRegion> g_savedRegions;

int saveRegion(float x, float y, float w, float h, bool masked) {
    SavedRegion c;
    c.scale = g_width > 0 ? (float)g_nxGpu.width() / (float)g_width : 1.0f;
    c.px = (int)std::floor(x * c.scale + 0.001f);
    c.py = (int)std::floor(y * c.scale + 0.001f);
    c.pw = (int)std::ceil((x + w) * c.scale - 0.001f) - c.px;
    c.ph = (int)std::ceil((y + h) * c.scale - 0.001f) - c.py;
    const int fbw = g_nxGpu.width(), fbh = g_nxGpu.height();
    const int x1 = std::min(fbw, c.px + c.pw), y1 = std::min(fbh, c.py + c.ph);
    c.x0 = std::max(0, c.px);
    c.y0 = std::max(0, c.py);
    c.rw = x1 - c.x0;
    c.rh = y1 - c.y0;
    if (c.rw <= 0 || c.rh <= 0 || g_savedRegions.size() >= 16) return -1;
    if (!masked) c.texture = g_nxGpu.copyPixels(c.x0, fbh - y1, c.rw, c.rh);
    if (!c.texture && ((size_t)c.rw * c.rh > (size_t)4000 * 2400 || !readRowsTopDown(c.x0, c.y0, c.rw, c.rh, c.rgb))) return -1;
    g_savedRegions.push_back(std::move(c));
    return (int)g_savedRegions.size() - 1;
}

void restoreRegion(int token, float opacity, const std::vector<uint8_t>* mask, int columns, int rows) {
    if (token < 0 || token >= (int)g_savedRegions.size()) return;
    // (regions end in the order opposite to the one they began in)
    while ((int)g_savedRegions.size() > token + 1) {
        if (g_savedRegions.back().texture) g_nxGpu.destroyTexture(g_savedRegions.back().texture);
        g_savedRegions.pop_back();
    }
    const SavedRegion c = std::move(g_savedRegions.back());
    g_savedRegions.pop_back();
    const NXRender::Rect at(c.x0 / c.scale, c.y0 / c.scale, c.rw / c.scale, c.rh / c.scale);
    opacity = std::clamp(opacity, 0.0f, 1.0f);
    if (c.texture) {
        g_nxGpu.drawCopy(c.texture, at, 1 - opacity);
        g_nxGpu.destroyTexture(c.texture);
        return;
    }
    if (mask && (columns < 1 || rows < 1 || mask->size() < (size_t)columns * rows)) mask = nullptr;
    std::vector<uint8_t> rgba((size_t)c.rw * c.rh * 4);
    const uint8_t uniform = (uint8_t)std::lround((1 - opacity) * 255);
    bool any = false;
    for (int j = 0; j < c.rh; j++) {
        const uint8_t* src = &c.rgb[(size_t)j * c.rw * 3];
        const uint8_t* line = mask ? &(*mask)[(size_t)maskCell(c.y0 + j - c.py, c.ph, rows) * columns] : nullptr;
        uint8_t* d = &rgba[(size_t)j * c.rw * 4];
        for (int i = 0; i < c.rw; i++, src += 3, d += 4) {
            const uint8_t back = line ? 255 - line[maskCell(c.x0 + i - c.px, c.pw, columns)] : uniform;
            if (!back) continue;
            d[0] = src[0]; d[1] = src[1]; d[2] = src[2]; d[3] = back;
            any = true;
        }
    }
    if (!any) return;
    const uint32_t tex = g_nxGpu.createTexture(c.rw, c.rh, rgba.data());
    if (!tex) return;
    g_nxGpu.drawTexture(tex, at);
    g_nxGpu.destroyTexture(tex);
}

// Rounded overflow clips: the four corner squares of a clipping box, read
// before its content paints and drawn back outside the curve afterwards
struct SavedCorners {
    float x = 0, y = 0, w = 0, h = 0, scale = 1;
    float rx[4] = {}, ry[4] = {};              // top-left, top-right, bottom-right, bottom-left
    int px[4] = {}, py[4] = {}, pw[4] = {}, ph[4] = {};  // framebuffer pixels, y from the top
    std::vector<uint8_t> rgb[4];               // top row first
};
static std::vector<SavedCorners> g_savedCorners;

// `radii`: the horizontal radii in that order, then the vertical ones
int saveCorners4(float x, float y, float w, float h, const float radii[8]) {
    SavedCorners c;
    c.scale = g_width > 0 ? (float)g_nxGpu.width() / (float)g_width : 1.0f;
    c.x = x; c.y = y; c.w = w; c.h = h;
    const int fbw = g_nxGpu.width(), fbh = g_nxGpu.height();
    for (int k = 0; k < 4; k++) {
        c.rx[k] = std::clamp(radii[k], 0.0f, std::max(0.0f, w));
        c.ry[k] = std::clamp(radii[k + 4], 0.0f, std::max(0.0f, h));
        if (c.rx[k] <= 0.5f || c.ry[k] <= 0.5f) continue;  // a square corner
        const bool right = k == 1 || k == 2, bottom = k >= 2;
        const float left = right ? x + w - c.rx[k] : x, top = bottom ? y + h - c.ry[k] : y;
        // The part of it that is in the framebuffer
        const int x0 = std::max(0, (int)std::floor(left * c.scale)), y0 = std::max(0, (int)std::floor(top * c.scale));
        const int x1 = std::min(fbw, (int)std::floor(left * c.scale) + (int)std::ceil(c.rx[k] * c.scale) + 1);
        const int y1 = std::min(fbh, (int)std::floor(top * c.scale) + (int)std::ceil(c.ry[k] * c.scale) + 1);
        if (x1 <= x0 || y1 <= y0) continue;
        c.px[k] = x0;
        c.py[k] = y0;
        c.pw[k] = x1 - x0;
        c.ph[k] = y1 - y0;
        if (!readRowsTopDown(x0, y0, x1 - x0, y1 - y0, c.rgb[k])) c.rgb[k].clear();
    }
    g_savedCorners.push_back(std::move(c));
    return (int)g_savedCorners.size() - 1;
}

int saveCorners(float x, float y, float w, float h, float r) {
    r = std::min({r, w / 2, h / 2});
    const float radii[8] = {r, r, r, r, r, r, r, r};
    return saveCorners4(x, y, w, h, radii);
}

void restoreCorners(int token) {
    if (token < 0 || token >= (int)g_savedCorners.size()) return;
    const SavedCorners& c = g_savedCorners[token];
    float rx[4], ry[4];
    for (int k = 0; k < 4; k++) {
        rx[k] = c.rx[k] * c.scale;
        ry[k] = c.ry[k] * c.scale;
    }
    for (int k = 0; k < 4; k++) {
        if (c.rgb[k].empty()) continue;
        const int columns = c.pw[k], rows = c.ph[k];
        const bool right = k == 1 || k == 2, bottom = k >= 2;
        // The middle of its ellipse in framebuffer pixels
        const float cx = (right ? c.x + c.w - c.rx[k] : c.x + c.rx[k]) * c.scale;
        const float cy = (bottom ? c.y + c.h - c.ry[k] : c.y + c.ry[k]) * c.scale;
        std::vector<uint8_t> rgba((size_t)columns * rows * 4);
        for (int j = 0; j < rows; j++) {
            const uint8_t* src = &c.rgb[k][(size_t)j * columns * 3];
            for (int i = 0; i < columns; i++) {
                const float px = c.px[k] + i + 0.5f, py = c.py[k] + j + 0.5f;
                // Only the part beyond the middle of the ellipse is a corner
                const bool beyond = (right ? px > cx : px < cx) && (bottom ? py > cy : py < cy);
                const float outside = beyond ? 1 - ZepraBrowser::cornerCoverage(px - c.x * c.scale, py - c.y * c.scale,
                                                                                c.w * c.scale, c.h * c.scale, rx, ry)
                                             : 0.0f;
                uint8_t* d = &rgba[((size_t)j * columns + i) * 4];
                d[0] = src[i * 3]; d[1] = src[i * 3 + 1]; d[2] = src[i * 3 + 2];
                d[3] = (uint8_t)std::lround(outside * 255);
            }
        }
        uint32_t tex = g_nxGpu.createTexture(columns, rows, rgba.data());
        if (!tex) continue;
        g_nxGpu.drawTexture(tex, NXRender::Rect(c.px[k] / c.scale, c.py[k] / c.scale, columns / c.scale, rows / c.scale));
        g_nxGpu.destroyTexture(tex);
    }
    g_savedCorners.resize(token);
}

} // namespace gfx

// ============================================================================
// TEXT HELPER
// ============================================================================

// The font for text: the browser's own UI uses the system font; page text
// passes its box, whose CSS font-family, weight and style pick the font
static nxfont::Font* fontFor(float size, const LayoutBox* style) {
    auto& fonts = nxfont::FontManager::instance();
    if (!style || (style->fontFamily.empty() && style->fontWeight < 600 && !style->bold && !style->italic && !style->fontAxes)) {
        return fonts.getSystemFont((int)size);
    }
    int weight = style->bold && style->fontWeight < 600 ? 700 : style->fontWeight;
    return fonts.getFontFor(style->fontFamily, weight, style->italic, (int)size, style->fontAxes.get());
}

// Text in colour `c`. With a page box (`style`), the fill takes the colour's
// own alpha (rgba(), transparent) times the opacity of the box and its
// ancestors, and a -webkit-text-stroke outline is drawn over it.
void text(const std::string& str, float x, float y, uint32_t c, float size = 14.0f, const LayoutBox* style = nullptr) {
    auto* font = fontFor(size, style);
    if (!font) return;
    const float letter = style ? style->letterSpacing : 0, word = style ? style->wordSpacing : 0;
    if (!style) {
        font->drawText(str, x, y, R(c), G(c), B(c), letter, word);
        return;
    }
    const float opacity = std::clamp(style->paintOpacity, 0.0f, 1.0f);
    const uint8_t fillAlpha = (uint8_t)std::lround(style->colorAlpha * opacity);
    if (fillAlpha > 0) font->drawText(str, x, y, R(c), G(c), B(c), letter, word, fillAlpha);
    if (style->textStrokeWidth > 0) {
        const uint32_t sc = style->textStrokeColor;
        const uint8_t strokeAlpha = (uint8_t)std::lround(style->textStrokeAlpha * opacity);
        font->drawTextStroke(str, x, y, R(sc), G(sc), B(sc), strokeAlpha, style->textStrokeWidth, letter, word);
    }
}

// A page box's font metrics for layout (setFontMetricsCallback)
static bool layoutFontMetrics(const LayoutBox& box, float& ascent, float& descent, float& lineGap) {
    auto* font = fontFor(box.fontSize, &box);
    return font && font->verticalMetrics(box.fontSize, ascent, descent, lineGap);
}

float textWidth(const std::string& str, float size = 14.0f, const LayoutBox* style = nullptr) {
    auto* font = fontFor(size, style);
    if (font) return font->measureText(str, style ? style->letterSpacing : 0, style ? style->wordSpacing : 0);
    return str.length() * (size * 0.6f);
}

// Page text: drawn with glyphs of the zoomed size, and measured with the same
// ones, so that lines break where they are drawn to end
static float zoomedFontSize(float size) {
    return g_pageView.zoom == 1 ? size : std::max(1.0f, std::round(size * g_pageView.zoom));
}

static void pageText(const std::string& str, float x, float y, uint32_t c, float size, const LayoutBox* style) {
    const float zoom = g_pageView.zoom;
    if (zoom == 1) return text(str, x, y, c, size, style);
    x = g_pageView.toWindowX(x);
    y = g_pageView.toWindowY(y);
    auto* font = fontFor(zoomedFontSize(size), style);
    if (!font) return;
    if (!style) return text(str, x, y, c, zoomedFontSize(size));
    const float letter = style->letterSpacing * zoom, word = style->wordSpacing * zoom;
    const float opacity = std::clamp(style->paintOpacity, 0.0f, 1.0f);
    const uint8_t fillAlpha = (uint8_t)std::lround(style->colorAlpha * opacity);
    if (fillAlpha > 0) font->drawText(str, x, y, R(c), G(c), B(c), letter, word, fillAlpha);
    if (style->textStrokeWidth > 0) {
        const uint32_t sc = style->textStrokeColor;
        font->drawTextStroke(str, x, y, R(sc), G(sc), B(sc), (uint8_t)std::lround(style->textStrokeAlpha * opacity),
                             style->textStrokeWidth * zoom, letter, word);
    }
}

static float pageTextWidth(const std::string& str, float size, const LayoutBox* style) {
    const float zoom = g_pageView.zoom;
    if (zoom == 1) return textWidth(str, size, style);
    auto* font = fontFor(zoomedFontSize(size), style);
    if (!font) return textWidth(str, size, style);
    return font->measureText(str, style ? style->letterSpacing * zoom : 0, style ? style->wordSpacing * zoom : 0) / zoom;
}

// A rectangle given in page coordinates
static NXRender::Rect zoomed(float x, float y, float w, float h) {
    return NXRender::Rect(g_pageView.toWindowX(x), g_pageView.toWindowY(y), w * g_pageView.zoom, h * g_pageView.zoom);
}
static void pageRect(float x, float y, float w, float h, uint32_t color, uint8_t alpha = 255) {
    g_nxGpu.fillRect(zoomed(x, y, w, h), NXRender::Color(color).withAlpha(alpha));
}

// ============================================================================
// DEVTOOLS BRIDGE: the panel draws with the gfx helpers and reads the active page
// ============================================================================

static ZepraBrowser::DevTools::Painter devToolsPainter() {
    ZepraBrowser::DevTools::Painter p;
    p.rect = [](float x, float y, float w, float h, uint32_t c, uint8_t a) { gfx::rect(x, y, w, h, c, a); };
    p.line = [](float x1, float y1, float x2, float y2, uint32_t c) {
        g_nxGpu.drawLine(x1, y1, x2, y2, NXRender::Color(c).withAlpha(255), 1.0f);
    };
    p.triangle = [](float x1, float y1, float x2, float y2, float x3, float y3, uint32_t c) {
        g_nxGpu.fillPath({NXRender::Point(x1, y1), NXRender::Point(x2, y2), NXRender::Point(x3, y3)},
                         NXRender::Color(c).withAlpha(255));
    };
    p.text = [](const std::string& s, float x, float y, uint32_t c, float size) { text(s, x, y, c, size); };
    p.textWidth = [](const std::string& s, float size) { return textWidth(s, size); };
    p.pushClip = [](float x, float y, float w, float h) { g_nxGpu.pushClip(NXRender::Rect(x, y, w, h)); };
    p.popClip = []() { g_nxGpu.popClip(); };
    return p;
}



// The media player draws with the same helpers
static ZepraBrowser::Media::Controls g_mediaControls;
static ZepraBrowser::Media::Painter mediaPainter() {
    static ZepraBrowser::Media::Painter p = [] {
        ZepraBrowser::Media::Painter m;
        m.rect = [](float x, float y, float w, float h, uint32_t c, uint8_t a) { gfx::rect(x, y, w, h, c, a); };
        m.rrect = [](float x, float y, float w, float h, float r, uint32_t c, uint8_t a) { gfx::rrect(x, y, w, h, r, c, a); };
        m.circle = [](float cx, float cy, float r, uint32_t c, uint8_t a) { gfx::circle(cx, cy, r, c, a); };
        m.text = [](const std::string& s, float x, float y, uint32_t c, float size) { text(s, x, y, c, size); };
        m.textWidth = [](const std::string& s, float size) { return textWidth(s, size); };
        m.icon = [](const std::string& key, const std::string& svg, float x, float y, float size, uint32_t c) {
            gfx::svgImage(key, svg, x, y, size, size, c, false);
        };
        m.upload = [](uint32_t id, int w, int h, const uint8_t* rgba) -> uint32_t {
            NXRender::GpuContext* gpu = NXRender::gpu();
            if (!gpu) return 0;
            if (!id) id = gpu->createTexture(w, h, nullptr);
            if (id) gpu->updateTexture(id, w, h, rgba);
            return id;
        };
        m.texture = [](float x, float y, float w, float h, uint32_t id) { gfx::texture(x, y, w, h, id); };
        m.pushClip = [](float x, float y, float w, float h) { g_nxGpu.pushClip(NXRender::Rect(x, y, w, h)); };
        m.popClip = []() { g_nxGpu.popClip(); };
        return m;
    }();
    return p;
}

static void keepPictureInPicture();   // picture_in_picture.hpp
static void syncPageVisibility();     // tab_media.hpp
static void syncWindowFocus();        // keyboard_focus.hpp
static std::vector<Zepra::WebCore::MediaRegistry*> frameMedia(int tabId);   // page_frames.hpp
static void mediaFrameStart() {
    if (!inPageProcess()) keepPictureInPicture();
    syncPageVisibility();
    syncWindowFocus();
    auto* media = g_scriptContext ? g_scriptContext->media() : nullptr;
    std::vector<Zepra::WebCore::MediaRegistry*> framed = frameMedia(g_activeTabId);
    for (auto* page : framed) page->setTextureReleaser([](uint32_t t) { if (NXRender::gpu()) NXRender::gpu()->destroyTexture(t); });
    g_mediaControls.setFramePages(std::move(framed));
    if (media) media->setTextureReleaser([](uint32_t t) { if (NXRender::gpu()) NXRender::gpu()->destroyTexture(t); });
    g_mediaControls.beginFrame(media, steadyMs() / 1000.0);
}

// The page in front is about to be freed with its media (a new one was loaded)
static void forgetMediaOfPage() {
    if (g_scriptContext) g_mediaControls.forgetPage(g_scriptContext->media());
}

static ZepraBrowser::DevTools::Page devToolsPage() {
    ZepraBrowser::DevTools::Page page;
    page.document = g_document.get();
    page.css = g_cssEngine.get();
    page.layoutRoot = g_layoutRoot.get();
    page.script = g_scriptContext.get();
    page.storage = &storageBroker();
    page.token = pageToken();
    if (const auto record = frameRegistry().lookup(page.token)) page.storageKey = Broker::storageKeyOf(*record);
    page.domVersion = Zepra::WebCore::domMutationVersion();
    for (Tab& t : g_tabs) {
        if (t.id == g_activeTabId) {
            page.consoleLog = t.consoleLog.get();
            page.network = &t.getNetworkMonitor();
            break;
        }
    }
    return page;
}

// ============================================================================
// SVG HELPER
// ============================================================================

// Browser icons: white and currentColor paint take the tint
void svg(const std::string& name, float x, float y, float sz, uint32_t c) {
    const std::string& source = iconSource(name);
    if (!source.empty()) gfx::svgImage("icon:" + name, source, x, y, sz, sz, c, true);
}

// ============================================================================
// LAYOUT ENGINE CALLBACKS (wrappers for modular layout_engine.cpp)
// ============================================================================

// Setup layout engine callbacks
static void layout_gfx_rect(float x, float y, float w, float h, uint32_t color) {
    pageRect(x, y, w, h, color);
}

static void layout_gfx_border(float x, float y, float w, float h, uint32_t color, float thickness) {
    NXRender::Rect at = zoomed(x, y, w, h);
    gfx::border(at.x, at.y, at.width, at.height, thickness * g_pageView.zoom, color);
}

static void layout_gfx_texture(float x, float y, float w, float h, uint32_t textureId) {
    // An animated GIF's box holds its first frame; draw the frame due now
    g_nxGpu.drawTexture(ZepraBrowser::g_lazyImageLoader.currentFrame(textureId), zoomed(x, y, w, h));
}

static void layout_text_render(const std::string& str, float x, float y, uint32_t c, float fontSize,
                               const LayoutBox* font) {
    pageText(str, x, y, c, fontSize, font);
}

static float layout_text_width(const std::string& str, float fontSize, const LayoutBox* font) {
    return pageTextWidth(str, fontSize, font);
}

static void layout_register_link(float x, float y, float w, float h,
                                 const std::string& href, const std::string& target) {
    LinkHitBox box;
    // In window pixels, like the pointer they are compared with
    NXRender::Rect at = zoomed(x, y, w, h);
    box.x = at.x; box.y = at.y; box.w = at.width; box.h = at.height;
    box.href = href; box.target = target;
    g_linkHitBoxes.push_back(box);
}

// Line drawing for underlines
static void layout_gfx_line(float x1, float y1, float x2, float y2, uint32_t color, float thickness) {
    float y = std::min(y1, y2);
    float h = std::max(thickness, 1.0f / g_pageView.zoom);
    pageRect(x1, y, x2 - x1, h, color);
}

// Rounded rect callback for border-radius
static void layout_gfx_rrect(float x, float y, float w, float h, float radius, uint32_t color, uint8_t alpha) {
    NXRender::Rect at = zoomed(x, y, w, h);
    gfx::rrect(at.x, at.y, at.width, at.height, radius * g_pageView.zoom, color, alpha);
}

// Gradient callback for background-image: linear-gradient(...)
static void layout_gfx_gradient(float x, float y, float w, float h, uint32_t c1, uint32_t c2) {
    NXRender::Rect at = zoomed(x, y, w, h);
    gfx::gradient(at.x, at.y, at.width, at.height, c1, c2);
}

static void layout_gfx_hgradient(float x, float y, float w, float h, uint32_t c1, uint32_t c2) {
    g_nxGpu.fillRectGradient(zoomed(x, y, w, h),
                             NXRender::Color(c1).withAlpha(255), NXRender::Color(c2).withAlpha(255),
                             true);
}

static bool isFrameElement(const DOMElement* element);   // page_frames.hpp
static void paintFrame(DOMElement* element, float x, float y, float w, float h);

// Paints a <canvas> of the active page, or what else is painted like one: a
// player, the page in a frame. A canvas's bitmap is uploaded to a texture
// again only when the page has drawn into it since the last upload.
static void layout_gfx_canvas(float x, float y, float w, float h, DOMElement* canvas) {
    if (isFrameElement(canvas)) {
        paintFrame(canvas, x, y, w, h);
        return;
    }
    // From here on in window pixels (the players' controls are not zoomed)
    NXRender::Rect at = zoomed(x, y, w, h);
    x = at.x; y = at.y; w = at.width; h = at.height;
    if (canvas && (canvas->tagName() == "video" || canvas->tagName() == "VIDEO" ||
                   canvas->tagName() == "audio" || canvas->tagName() == "AUDIO")) {
        g_mediaControls.paintElement(mediaPainter(), canvas, x, y, w, h);
        return;
    }
    auto* canvases = g_scriptContext ? g_scriptContext->canvases() : nullptr;
    Zepra::WebCore::CanvasSurface* surface = canvases ? canvases->find(canvas) : nullptr;
    NXRender::GpuContext* gpu = NXRender::gpu();
    if (!surface || !gpu) return;
    canvases->releaseTextures();
    if (surface->webgl) {
        // WebGL: replay what the page recorded since the last paint into the
        // drawing buffer (an FBO), then composite that texture
        NXRender::WebGLRenderingContext& gl = *surface->webgl;
        gl.flush();
        if (gl.texture()) {
            gpu->drawRenderTarget(gl.texture(), NXRender::Rect(x, y, w, h),
                                  gl.attributes().premultipliedAlpha, !gl.attributes().alpha);
        }
        gl.markPresented();
        return;
    }
    if (!surface->context2d) return;
    const NXRender::CanvasRenderingContext2D& bitmap = *surface->context2d;
    if (bitmap.width() == 0 || bitmap.height() == 0) return;
    if (!surface->textureId || surface->textureVersion != bitmap.version()) {
        static std::vector<uint8_t> rgba;
        rgba.resize(size_t(bitmap.width()) * bitmap.height() * 4);
        bitmap.copyUnpremultiplied(rgba.data());
        if (!surface->textureId) {
            surface->textureId = gpu->createTexture(bitmap.width(), bitmap.height(), nullptr);
            canvases->setTextureReleaser([](uint32_t texture) {
                if (NXRender::gpu()) NXRender::gpu()->destroyTexture(texture);
            });
        }
        gpu->updateTexture(surface->textureId, bitmap.width(), bitmap.height(), rgba.data());
        surface->textureVersion = bitmap.version();
    }
    gfx::texture(x, y, w, h, surface->textureId);
}

static void forgetElementOfFrames(DOMElement* element);   // page_frames.hpp
static bool notePaintOnlyInFrame(DOMElement* element);

// Initialize layout engine callbacks
static void initLayoutEngine() {
    ZepraBrowser::setLayoutCallbacks(
        layout_gfx_rect,
        layout_gfx_border,
        layout_text_render,
        layout_text_width,
        layout_register_link,
        layout_gfx_texture,
        layout_gfx_line
    );
    
    ZepraBrowser::setLayoutCallbacks2(
        layout_gfx_rrect,
        layout_gfx_gradient,
        // SVG images (<img>, data: and inline <svg>), rasterized at the box size
        [](float x, float y, float w, float h, const std::string& svgData, const std::string& svgKey,
           uint32_t currentColor) {
            NXRender::Rect at = zoomed(x, y, w, h);
            gfx::svgImage(svgKey, svgData, at.x, at.y, at.width, at.height, currentColor, false, w, h);
        },
        layout_gfx_hgradient
    );
    ZepraBrowser::setLayoutMaskCallback([](float x, float y, float w, float h, const std::string& svgData,
                                           const std::string& svgKey, uint32_t color, uint8_t alpha) {
        NXRender::Rect at = zoomed(x, y, w, h);
        gfx::svgMaskImage(svgKey, svgData, at.x, at.y, at.width, at.height, color, alpha);
    });
    ZepraBrowser::setLayoutClipCallbacks(
        [](float x, float y, float w, float h) { g_nxGpu.pushClip(zoomed(x, y, w, h)); },
        [] { g_nxGpu.popClip(); });
    ZepraBrowser::setCanvasPaintCallback(layout_gfx_canvas);
    ZepraBrowser::setFontMetricsCallback(layoutFontMetrics);
    ZepraBrowser::setPolygonCallback([](const float* xy, int count, uint32_t color, uint8_t alpha) {
        std::vector<NXRender::Point> points;
        points.reserve((size_t)count);
        for (int i = 0; i < count; i++) points.push_back(NXRender::Point(g_pageView.toWindowX(xy[2 * i]), g_pageView.toWindowY(xy[2 * i + 1])));
        g_nxGpu.fillPath(points, NXRender::Color(color).withAlpha(alpha));
    });
    ZepraBrowser::setGradientPaintCallback([](float x, float y, const ZepraBrowser::GradientBackground& bg) {
        gfx::gradientBackground(g_pageView.toWindowX(x), g_pageView.toWindowY(y), bg, g_pageView.zoom);
    });
    ZepraBrowser::setRoundedClipCallbacks([](float x, float y, float w, float h, float radius) {
        NXRender::Rect at = zoomed(x, y, w, h);
        return gfx::saveCorners(at.x, at.y, at.width, at.height, radius * g_pageView.zoom);
    }, gfx::restoreCorners);
    ZepraBrowser::setUnevenRoundedClipCallback([](float x, float y, float w, float h, const float radii[4]) {
        NXRender::Rect at = zoomed(x, y, w, h);
        float scaled[8];
        for (int i = 0; i < 8; i++) scaled[i] = radii[i] * g_pageView.zoom;
        return gfx::saveCorners4(at.x, at.y, at.width, at.height, scaled);
    });
    ZepraBrowser::setBlendFillCallback([](float x, float y, float w, float h, float radius, uint32_t color, uint8_t alpha,
                                          uint8_t mode) {
        NXRender::Rect at = zoomed(x, y, w, h);
        gfx::blendFill(at.x, at.y, at.width, at.height, radius * g_pageView.zoom, color, alpha, mode);
    });
    ZepraBrowser::setShadowPaintCallback([](float x, float y, const ZepraBrowser::ShadowBox& box,
                                            const ZepraBrowser::BoxShadow& shadow) {
        gfx::boxShadow(g_pageView.toWindowX(x), g_pageView.toWindowY(y), box, shadow, g_pageView.zoom);
    });
    ZepraBrowser::setTextShadowCallback([](const std::string& str, float x, float y, float size, const LayoutBox& box,
                                           const ZepraBrowser::BoxShadow& shadow) {
        const float zoom = g_pageView.zoom, opacity = std::clamp(box.paintOpacity, 0.0f, 1.0f);
        gfx::textShadow(str, g_pageView.toWindowX(x), g_pageView.toWindowY(y), fontFor(zoomedFontSize(size), &box),
                        box.letterSpacing * zoom, box.wordSpacing * zoom, shadow.blur * zoom,
                        (uint32_t)shadow.r << 16 | (uint32_t)shadow.g << 8 | shadow.b,
                        (uint8_t)std::lround(shadow.a * opacity));
    });
    ZepraBrowser::setRasterCallback([](const std::string& key, float x, float y, int width, int height,
                                       const std::function<bool(std::vector<uint8_t>&)>& draw) {
        gfx::cachedRaster(key, width, height, zoomed(x, y, (float)width, (float)height), draw);
    });
    ZepraBrowser::setFilterLayerCallback([](int step, float x, float y, float w, float h,
                                            const std::vector<ZepraBrowser::FilterOp>* ops) {
        NXRender::Rect at = zoomed(x, y, w, h);
        return gfx::filterLayer(step, at.x, at.y, at.width, at.height, ops, g_pageView.zoom);
    });
    ZepraBrowser::setBackdropFilterCallback([](float x, float y, float w, float h, float radius,
                                               const std::vector<ZepraBrowser::FilterOp>& ops) {
        NXRender::Rect at = zoomed(x, y, w, h);
        gfx::backdropFilter(at.x, at.y, at.width, at.height, radius * g_pageView.zoom, ops, g_pageView.zoom);
    });
    ZepraBrowser::setBackdropMaskCallback([](float x, float y, float w, float h, const std::vector<ZepraBrowser::FilterOp>& ops,
                                             const std::vector<uint8_t>& mask, int columns, int rows) {
        NXRender::Rect at = zoomed(x, y, w, h);
        gfx::backdropFilter(at.x, at.y, at.width, at.height, 0, ops, g_pageView.zoom, &mask, columns, rows);
    });
    ZepraBrowser::setRegionCallbacks(
        [](float x, float y, float w, float h, bool masked) {
            NXRender::Rect at = zoomed(x, y, w, h);
            return gfx::saveRegion(at.x, at.y, at.width, at.height, masked);
        },
        gfx::restoreRegion);
    ZepraBrowser::setBackdropBlurCallback([](float x, float y, float w, float h, float radius, float blur) {
        NXRender::Rect at = zoomed(x, y, w, h);
        gfx::backdropBlur(at.x, at.y, at.width, at.height, radius * g_pageView.zoom, blur * g_pageView.zoom);
    });
    // CSS transforms: the GL modelview matrix carries every primitive and
    // glyph through them (the scissor clips are mapped by the layout engine)
    // A paint-only style change (see applyPaintOnlyChanges) drops the
    // element's cached style at once, so getComputedStyle() reads it anew
    // CSS animations and transitions run over time (CSSAnimationController)
    Zepra::WebCore::setCssAnimationsDriven(true);
    Zepra::WebCore::setZeroAdvanceSource([](const std::string& family, float size, int weight, bool italic) {
        // The same choice as fontFor() makes for a box
        auto& fonts = nxfont::FontManager::instance();
        auto* font = family.empty() && weight < 600 && !italic ? fonts.getSystemFont((int)size)
                                                               : fonts.getFontFor(family, weight, italic, (int)size);
        return font ? font->measureText("0", 0, 0) : 0.0f;
    });
    Zepra::WebCore::setElementDestroyedListener([](DOMElement* element) {
        g_animations->forget(element);
        ZepraBrowser::elementScrollOffsets().forget(element);
        forgetElementOfFrames(element);
    });
    Zepra::WebCore::setPaintOnlyChangeListener([](DOMElement* element) {
        if (g_document && element && element->ownerDocument() != g_document.get() && notePaintOnlyInFrame(element)) return;
        if (!g_cssEngine) return;
        // Its background before the change, to tell whether that changed
        notePaintOnlyBackground(element, g_cssEngine->getComputedStyle(element));
        g_cssEngine->invalidate(element);
    });
    ZepraBrowser::setTransformCallbacks(
        [](const float m[9]) {
            g_nxGpu.pushTransform();
            // The matrix is for page coordinates, and what it carries comes in
            // window ones (z * page + t): without a perspective only the
            // translation changes
            const float z = g_pageView.zoom, tx = g_pageView.x * (1 - z), ty = g_pageView.y * (1 - z);
            const float e = z * m[4] - m[0] * tx - m[2] * ty, f = z * m[5] - m[1] * tx - m[3] * ty;
            if (m[6] == 0 && m[7] == 0 && m[8] == 1) {
                g_nxGpu.multiplyTransform(m[0], m[1], m[2], m[3], e + tx, f + ty);
                return;
            }
            const float g = m[6] / z, h = m[7] / z, i = m[8] - g * tx - h * ty;
            g_nxGpu.multiplyProjective(m[0] + tx * g, m[1] + ty * g, m[2] + tx * h, m[3] + ty * h, e + tx * i,
                                       f + ty * i, g, h, i);
        },
        [] { g_nxGpu.popTransform(); });
    
    std::cout << "[Layout] Layout engine initialized (rounded rect + gradient support)" << std::endl;
}

// Legacy layout implementation removed - using modular layout_engine.cpp
#endif

// ============================================================================
// HIT TEST
// ============================================================================

bool hit(float x, float y, float w, float h) {
    return g_mouseX >= x && g_mouseX < x+w && g_mouseY >= y && g_mouseY < y+h;
}

// ============================================================================
// UI COMPONENTS (from app.rx)
// ============================================================================

const float TAB_HEIGHT = 40;
const float NAV_HEIGHT = 48;
const float SIDEBAR_WIDTH = 220;

// LEFT floating sidebar layout (per reference design)
// Chrome/Safari-style browser chrome: Tab strip + Toolbar
// The browser's own bar: the tabs, the toolbar with the address field, and
// (Settings > Show bookmarks bar) the bookmarks
const float TAB_STRIP_H     = 42;
const float TOOLBAR_H       = 42;
const float BOOKMARKS_BAR_H = 32;
const float LEFT_SIDEBAR_WIDTH = 56;         // Collapsed (icons + labels)
const float LEFT_SIDEBAR_EXPANDED = 240;     // Expanded with content

// Left sidebar state
static bool g_leftSidebarVisible = true;
static bool g_leftSidebarExpanded = false;

// The user's choice of ready-made layout (appearance.hpp): Classic has the tabs
// in a row of their own; in the others there is one row, of ONE_ROW_H
const float ONE_ROW_H = 44;
const float SIDE_TABS_WIDTH = 224;           // the sidebar with the tabs in it

static ZepraBrowser::Appearance::Layout uiLayout() {
    return ZepraBrowser::Appearance::layoutById(g_settings.layout).layout;
}
static bool classicLayout() { return uiLayout() == ZepraBrowser::Appearance::Layout::Classic; }
static bool compactLayout() { return uiLayout() == ZepraBrowser::Appearance::Layout::Compact; }
static bool sideTabsLayout() { return uiLayout() == ZepraBrowser::Appearance::Layout::SideTabs; }
/// Whether the tabs are along the top (else in the sidebar, or only in the overview)
static bool tabsOnTop() { return classicLayout() || compactLayout(); }

// Helper: Get current sidebar offset (for content area positioning)
// This unifies the old g_sidebarVisible with the new left sidebar system
inline float getSidebarOffset() {
    if (!g_leftSidebarVisible || g_pageFullscreen) return 0;
    if (sideTabsLayout()) return SIDE_TABS_WIDTH;
    return g_leftSidebarExpanded ? LEFT_SIDEBAR_EXPANDED : LEFT_SIDEBAR_WIDTH;
}

/// Where the toolbar's row starts, and the bookmarks bar's below it
static float toolbarTop() { return classicLayout() ? TAB_STRIP_H : 2; }
static float bookmarksBarTop() { return classicLayout() ? TAB_STRIP_H + TOOLBAR_H : ONE_ROW_H; }
static float topBarHeight() { return bookmarksBarTop() + (g_settings.showBookmarksBar ? BOOKMARKS_BAR_H : 0); }

// Where the page starts, and down to where the browser's own bar covers the
// window (in full screen it is shown over the page, when it is)
static float pageTop() { return g_pageFullscreen ? 0 : topBarHeight(); }
static float chromeBottom() { return g_pageFullscreen && !g_topBarRevealed ? 0 : topBarHeight(); }

// Height of the page's content area in the window: below the top bar, above the docked DevTools
static float contentAreaHeight() {
    return (float)g_height - pageTop() - (g_devTools.visible() ? g_devTools.height() : 0.0f);
}

// The page's viewport in CSS pixels: the content area, less for a zoomed page
// (a frame's page: the content box of its element)
static float frameWidth();
static float frameHeight();
static bool pageScrolls();
static float pageViewportHeight() { return g_frame ? frameHeight() : contentAreaHeight() / g_pageView.zoom; }
static float pageViewportWidth() { return g_frame ? frameWidth() : (g_width - getSidebarOffset()) / g_pageView.zoom; }

// How tall the page is for scrolling (pageContentHeight walks every box, so
// once per layout pass, not on each of the frame's several reads)
struct PageHeightCache {
    const LayoutBox* root = nullptr;
    uint64_t pass = ~0ull;
    float height = 0;
};
static PageHeightCache g_pageHeightCache;
static float pageHeight() {
    PageHeightCache& known = g_pageHeightCache;
    if (!g_layoutRoot) return 0;
    if (known.root != g_layoutRoot.get() || known.pass != g_layoutPass)
        known = {g_layoutRoot.get(), g_layoutPass, ZepraBrowser::pageContentHeight(*g_layoutRoot)};
    return known.height;
}

// The page's vertical scrollbar: shown while the page is taller than the
// viewport, over the right edge of the content area. Like a classic
// scrollbar (it is not zoomed) it takes its width from the page's layout width (and from the
// containing block of fixed boxes). The height is the last layout's, which
// runs every frame.
static constexpr float kPageScrollbarWidth = 15;
// `scrollbar-width` of the root element: the viewport's (CSS Scrollbars 1)
static bool pageHidesScrollbar() {
#ifdef USE_WEBCORE
    DOMElement* root = g_document ? g_document->documentElement() : nullptr;
    if (!root || !g_cssEngine) return false;
    if (g_cssEngine->hiddenScrollbars(root).vertical) return true;
    // (browsers also take ::-webkit-scrollbar from <body>, but not scrollbar-width)
    DOMElement* body = g_document->body();
    const auto* style = body ? g_cssEngine->getComputedStyle(body) : nullptr;
    return style && style->scrollbarWidth != "none" && g_cssEngine->hiddenScrollbars(body).vertical;
#else
    return false;
#endif
}
static float pageScrollbarWidth() {
    if (g_layoutRoot && pageHidesScrollbar()) return 0;
    if (g_frame) {
        // (its scroll bar is part of the page around it, and zoomed with that)
        return g_layoutRoot && pageScrolls() && pageHeight() > pageViewportHeight() + 0.5f ? kPageScrollbarWidth : 0;
    }
    bool isStart = g_currentUrl == "zepra://start" || g_currentUrl.empty();
    if (isStart || !g_layoutRoot || !pageScrolls()) return 0;
    return pageHeight() > pageViewportHeight() + 0.5f ? kPageScrollbarWidth / g_pageView.zoom : 0;
}

// Where the root box goes in the content area and the width it is laid out
// at: the content area's top left, as wide as the area less the scrollbar
// (the root's own margins, body's 8px from the UA sheet, place it inside)
struct PageFrame {
    float originX, originY, layoutWidth;
};
static PageFrame pageFrame() {
    return PageFrame{0, 0, std::max(0.0f, pageViewportWidth() - pageScrollbarWidth())};
}

// Tells media queries the page viewport's size (what window.innerWidth/innerHeight
// report). When a query of the page now matches differently, the DOM version is
// bumped and the next frame restyles the page.
static void updateMediaViewport() {
    // Device pixels per CSS pixel: the GL framebuffer's scale over the window
    double dpr = g_width > 0 && g_nxGpu.width() > 0 ? (double)g_nxGpu.width() / (double)g_width : 1.0;
    dpr *= g_pageView.zoom;
    const auto screenNow = [] {
        NXRender::DisplayInfo& info = NXRender::DisplayInfo::instance();
        if (info.screenWidth() <= 0 && !inPageProcess()) info.queryFromOS();
        return std::make_pair((double)std::max(0, (int)info.screenWidth()), (double)std::max(0, (int)info.screenHeight()));
    };
    static std::pair<double, double> screen = screenNow();
    if (inPageProcess()) screen = screenNow();   // (the browser says when it changes)
    OwnChanges ofThisPage;
    ZepraBrowser::updatePageMediaEnvironment(std::max(0.0f, pageViewportWidth()),
                                             std::max(0.0f, pageViewportHeight()), dpr, screen.first, screen.second,
                                             !frameForbidsScripts());
}

// What a layout pass depends on besides the box tree: when none of it
// changed and the tree was not rebuilt, the last layout still holds
struct LayoutInputs {
    float width = -1, height = -1, scrollbar = -1;
    bool operator==(const LayoutInputs& o) const {
        return width == o.width && height == o.height && scrollbar == o.scrollbar;
    }
};
static LayoutInputs currentLayoutInputs() {
    return LayoutInputs{pageViewportWidth(), pageViewportHeight(), pageScrollbarWidth()};
}
static LayoutInputs g_laidOutWith;

static void layoutPage() {
    PageFrame frame = pageFrame();
    g_laidOutWith = currentLayoutInputs();
    ZepraBrowser::setLayoutViewport(pageViewportWidth(), pageViewportHeight(), frame.originX, frame.originY,
                                    pageScrollbarWidth());
    ZepraBrowser::layoutBlock(*g_layoutRoot, frame.layoutWidth, 0);
    g_layoutPending = false;
    g_layoutPass = nextLayoutPass();
    if (ZepraBrowser::Log::enabled(ZepraBrowser::Log::Perf)) {
        std::cout << "[Perf] layout pass " << g_layoutPass << " at " << frame.layoutWidth << "px" << std::endl;
    }
    // Container queries see the containers' new sizes (restyling next frame)
    OwnChanges ofThisPage;
    ZepraBrowser::reportPageContainers(*g_layoutRoot, [](DOMElement* e) { return g_cssEngine ? g_cssEngine->getComputedStyle(e) : nullptr; });
}

// Lays the page out when its tree was rebuilt (or a box changed size: an
// image arrived) or the viewport, scrollbar or zoom changed; an unchanged
// page keeps its layout from frame to frame
static void layoutPageIfNeeded() {
    if (!g_layoutRoot) return;
    if (!g_layoutPending && currentLayoutInputs() == g_laidOutWith) return;
    layoutPage();
    // The page's new height can show or hide the scrollbar, which changes the width
    if (!(currentLayoutInputs() == g_laidOutWith)) layoutPage();
}

static Tab* activeTab() {
    for (Tab& tab : g_tabs) {
        if (tab.id == g_activeTabId) return &tab;
    }
    return nullptr;
}

// The active page's layout as page scripts see it. A query after a DOM
// change restyles and lays the page out first, as other browsers do.
class BrowserPageGeometry : public Zepra::WebCore::PageGeometry {
public:
    /// Of the tab's page, or of the document `documentId` in the frame `pageId`
    /// (which answers nothing once the frame shows another one)
    explicit BrowserPageGeometry(int pageId = 0, uint64_t documentId = 0) : pageId_(pageId), documentId_(documentId) {}

    Zepra::WebCore::ElementGeometry elementGeometry(const DOMElement* element, bool withScrollSize) override {
        PageScope scope(pageId_, documentId_);
        if (!scope || !updateLayout()) return {};
        reindex();
        return index_.geometryOf(currentPage(), element, withScrollSize);
    }
    double viewportWidth() override {
        PageScope scope(pageId_, documentId_);
        return scope ? pageViewportWidth() : 0;
    }
    double scrollbarWidth() override {
        PageScope scope(pageId_, documentId_);
        return scope && updateLayout() ? pageScrollbarWidth() : 0;
    }
    double viewportHeight() override {
        PageScope scope(pageId_, documentId_);
        return scope ? pageViewportHeight() : 0;
    }
    // The monitor's resolution, asked of the OS once (the window when unknown)
    double screenWidth() override { return screenSize().first; }
    double screenHeight() override { return screenSize().second; }
    double scrollX() override { return 0; }
    double scrollY() override {
        PageScope scope(pageId_, documentId_);
        return scope ? pageScrollY() : 0;
    }
    void scrollTo(double, double y) override {
        PageScope scope(pageId_, documentId_);
        if (!scope || std::isnan(y)) return;
        float maxScroll = updateLayout() ? std::max(0.0f, pageHeight() - pageViewportHeight()) : 0.0f;
        setPageScrollY(std::clamp((float)y, 0.0f, maxScroll));
    }
    void scrollElementTo(const DOMElement* element, double x, double y) override {
        PageScope scope(pageId_, documentId_);
        if (!scope || !updateLayout()) return;
        reindex();
        // The next frame paints (and hit-tests) the content at the new position
        if (const LayoutBox* box = index_.principalBox(element)) ZepraBrowser::scrollContainerTo(*box, (float)x, (float)y);
    }
    std::vector<const DOMElement*> elementsAt(double x, double y) override {
        PageScope scope(pageId_, documentId_);
        if (!scope || !updateLayout()) return {};
        reindex();
        return index_.elementsAt(currentPage(), (float)x, (float)y);
    }
    std::vector<Zepra::WebCore::GeometryRect> textRects(const Zepra::WebCore::DOMNode* text, size_t start, size_t end) override {
        PageScope scope(pageId_, documentId_);
        if (!scope || !updateLayout()) return {};
        reindex();
        return index_.textRects(currentPage(), text, start, end);
    }
    Zepra::WebCore::TextPosition caretAt(double x, double y) override {
        PageScope scope(pageId_, documentId_);
        if (!scope || !updateLayout()) return {};
        reindex();
        return index_.caretAt(currentPage(), (float)x, (float)y);
    }

private:
    const int pageId_;
    const uint64_t documentId_;
    ZepraBrowser::LayoutGeometryIndex index_;

    static std::pair<double, double> screenSize() {
        const auto sizeNow = [] {
            NXRender::DisplayInfo& info = NXRender::DisplayInfo::instance();
            if (info.screenWidth() <= 0 && !inPageProcess()) info.queryFromOS();
            if (info.screenWidth() > 0 && info.screenHeight() > 0)
                return std::make_pair((double)info.screenWidth(), (double)info.screenHeight());
            return std::make_pair((double)g_width, (double)g_height);
        };
        static std::pair<double, double> size = sizeNow();
        if (inPageProcess()) size = sizeNow();
        return size;
    }
    const LayoutBox* indexedRoot_ = nullptr;
    uint64_t indexedPass_ = 0;

public:
    /// Drops the index of the page measured last, which may be closed; the
    /// next question builds it again
    void forget() {
        index_ = {};
        indexedRoot_ = nullptr;
        indexedPass_ = 0;
    }

private:
    void reindex() {
        if (indexedRoot_ != g_layoutRoot.get() || indexedPass_ != g_layoutPass) {
            index_.build(currentPage());
            indexedRoot_ = g_layoutRoot.get();
            indexedPass_ = g_layoutPass;
        }
    }

    // Brings the box tree and its positions up to date with the DOM;
    // false when the page has no box tree
    static bool updateLayout() {
        if (!g_layoutRoot || !g_document || !g_cssEngine) return false;
        if (Zepra::WebCore::domMutationVersion() != g_layoutDomVersion) relayoutDocument(false);
        else applyPaintOnlyChanges();
        layoutPageIfNeeded();
        return g_layoutRoot != nullptr;
    }

    static ZepraBrowser::PageLayout currentPage() {
        ZepraBrowser::PageLayout page;
        PageFrame frame = pageFrame();
        page.root = g_layoutRoot.get();
        page.body = g_document ? g_document->body() : nullptr;
        page.documentElement = g_document ? g_document->documentElement() : nullptr;
        page.originX = frame.originX;
        page.originY = frame.originY;
        page.scrollY = pageScrollY();
        page.viewportWidth = pageViewportWidth();
        page.scrollbarWidth = pageScrollbarWidth();
        page.viewportHeight = pageViewportHeight();
        page.viewX = pageOriginX();
        page.viewY = pageOriginY();
        return page;
    }
};

static BrowserPageGeometry& tabGeometry() {
    static BrowserPageGeometry geometry;
    return geometry;
}
static Zepra::WebCore::PageGeometry* pageGeometry() { return &tabGeometry(); }

// A script that read geometry after changing the DOM left a box tree that
// was never painted: give it screen positions so hit-testing works before
// the next frame
static void placeUnpaintedBoxes() {
    if (!g_layoutRoot || g_layoutPainted) return;
    layoutPageIfNeeded();
    PageFrame frame = pageFrame();
    ZepraBrowser::placeBoxes(*g_layoutRoot, pageOriginX() + frame.originX, pageOriginY() + frame.originY, pageScrollY());
    g_layoutPainted = true;
}

// The open drop-down of a <select>, if any
static ZepraBrowser::SelectPopup g_selectPopup;
static int g_selectPopupPage = 0;   // the page the <select> is on

/// Where a box of the page in place is in the window
static NXRender::Rect boxInWindow(const LayoutBox& box);

// Where the page's content area is on screen (the popup stays inside it)
static float pageViewportTop() { return pageTop(); }
static float pageViewportBottom() {
    return g_devTools.visible() ? g_height - g_devTools.height() : (float)g_height;
}

static void openSelectPopup(DOMElement* select) {
    if (!g_layoutRoot || !Zepra::WebCore::isSingleSelect(select) || Zepra::WebCore::isDisabledControl(select)) return;
    LayoutBox* box = findBoxForElement(g_layoutRoot.get(), select);
    if (!box) return;
    NXRender::Rect at = boxInWindow(*box);
    g_selectPopupPage = g_activeTabId;
    g_selectPopup.open(select, at.x, at.y, at.width, at.height, pageViewportTop(), pageViewportBottom(),
                       zoomedFontSize(box->fontSize > 0 ? box->fontSize : 14),
                       [](const std::string& s, float size) { return textWidth(s, size); });
}

// Picks the highlighted option (input and change fire when it changed)
static void pickFromSelectPopup() {
    DOMElement* select = g_selectPopup.select();
    long option = g_selectPopup.highlightedOption();
    g_selectPopup.close();
    PageScope page(g_selectPopupPage);
    if (page && select && option >= 0 && g_scriptContext) {
        g_scriptContext->chooseOption(select, option);
        placeUnpaintedBoxes();
    }
}

// Follows the select's box each frame; closes when the select is gone
static void paintSelectPopup() {
    if (!g_selectPopup.isOpen()) return;
    LayoutBox* box = nullptr;
    NXRender::Rect at(0, 0, 0, 0);
    if (PageScope page(g_selectPopupPage); page) {
        if (g_layoutRoot) box = findBoxForElement(g_layoutRoot.get(), g_selectPopup.select());
        if (box) at = boxInWindow(*box);
    }
    if (!box || at.y + at.height < pageViewportTop() || at.y > pageViewportBottom()) {
        g_selectPopup.close();
        return;
    }
    g_selectPopup.place(at.x, at.y, at.width, at.height, pageViewportTop(), pageViewportBottom());
    g_selectPopup.paint(devToolsPainter());
}

// Sidebar panel enum (matches reference image)
enum class SidebarPanel {
    NoPanel = 0,    // Renamed from None to avoid X11 #define None conflict
    Account,        // Ketivee account: sign up, sign in, sign out
    Bookmarks,      // Saved bookmarks
    History,        // Browsing history
    Tabs,           // Open tabs and recently closed ones
    Downloads,      // Downloads
    Shortcuts,      // Pin pages, add shortcuts
    Settings,       // Browser settings
    WebView,        // Developer WebView tools
    Help,           // Help & support
    SiteInfo,       // The open site: connection, certificate, cookies, permissions
    Customize,      // Layout, colours, glass, the start screen
    About           // Version and build
};
static SidebarPanel g_activeSidebarPanel = SidebarPanel::NoPanel;

std::string parseSmartUrl(const std::string& input);
static float g_findWidth = 0;   // the page width find in page last looked at
#include "../UI/browser/glass.hpp"
#include "../UI/browser/favicon_view.hpp"
#include "../UI/browser/browser_panels.hpp"
#include "../UI/browser/file_chooser.hpp"
#include "../UI/browser/customize_panel.hpp"
#include "../UI/browser/packs_ui.hpp"
#include "../UI/browser/page_text_selection.hpp"
static void forgetClosedSessions(const std::string& storageKey);   // (the closed tabs come later)
#include "../UI/browser/page_frames.hpp"
#include "../UI/browser/page_history.hpp"
#include "../UI/browser/keyboard_focus.hpp"
#include "../UI/browser/site_panel.hpp"
#include "../UI/browser/page_zoom.hpp"
#include "../UI/browser/picture_in_picture.hpp"
#include "../UI/browser/find_bar.hpp"
#include "../UI/browser/address_bar.hpp"
#include "../UI/browser/accounts_ui.hpp"
static DOMElement* pageFocusedElement();
// The speaker in a tab and its click (tab_media.hpp) (RELEASE-HOOK WP6)
static ZepraBrowser::TabAudio::Icon tabAudioIcon(int tabId);
static void toggleTabMuted(int tabId);
static double nextTabAudioCheckMs();
#include "../UI/browser/tab_strip.hpp"
#include "../UI/browser/top_navigation.hpp"
#include "../UI/browser/side_tabs.hpp"
#include "../UI/browser/tab_overview.hpp"
#include "../UI/browser/page_dialogs.hpp"
#include "../UI/browser/script_debugger.hpp"

// The context menus and the app menu (browser_menus.hpp, included before handleKeyPress)
static void renderBrowserMenu();
static bool menuTakesPress(float mx, float my);
static bool browserMenuKey(NXRender::KeyCode key, const std::string& text);


// ============================================================================
// FLOATING RIGHT SIDEBAR
// ============================================================================

// ============================================================================
// LEFT FLOATING SIDEBAR (per reference design)
// ============================================================================

// Sidebar
void renderSidebar() {
    if (!g_sidebarVisible) return;
    
    gfx::rect(0, 0, SIDEBAR_WIDTH, g_height, g_theme.bg_primary);
    gfx::rect(SIDEBAR_WIDTH - 1, 0, 1, g_height, g_theme.border);
    
    float y = TAB_HEIGHT + NAV_HEIGHT + 16;
    
    // Logo (from app.rx: "Z" + "Zepra")
    text("Z", 16, y, g_theme.accent);
    text("Zepra", 36, y, g_theme.text_primary);
    y += 40;
    
    // Items
    struct SidebarItem { const char* icon; const char* label; };
    SidebarItem items[] = {
        {"🏠", "Home"},
        {"⭐", "Bookmarks"},
        {"📜", "History"},
        {"📥", "Downloads"},
        {"🤖", "AI Assistant"},
        {"⚙️", "Settings"}
    };
    
    for (int i = 0; i < 6; i++) {
        bool hover = hit(8, y, SIDEBAR_WIDTH - 16, 40);
        if (hover) {
            gfx::rrect(8, y, SIDEBAR_WIDTH - 16, 40, 6, g_theme.bg_tertiary);
        }
        // Icon (emoji - we'll use text)
        text(items[i].icon, 16, y + 26, g_theme.text_primary);
        text(items[i].label, 48, y + 26, hover ? g_theme.text_primary : g_theme.text_secondary);
        y += 44;
    }
}

static double g_lastInputMs = 0;          // steadyMs() of the last window event

// Free heap pages back to the system. glibc's free() returns memory only from
// the top of the heap: the pages a page's garbage leaves in the middle stay
// resident until malloc_trim (BBC News: about 800 MB of whole free pages after
// a burst of short-lived strings and errors). A trim costs up to about 80 ms
// with 1 GB free, so it runs only after the collector freed a lot. The count
// is the collector's, not live bytes seen at frames: a page can build and
// drop half a gigabyte inside one task.
static size_t g_sweptAtTrim = 0;       // CellHeap::sweptBytes() at the last trim
static double g_trimmedAt = 0;

static void trimHeap() {
    static const bool log = std::getenv("ZEPRA_GC_LOG") && std::atoi(std::getenv("ZEPRA_GC_LOG")) != 0;
    const double started = steadyMs();
    Zepra::Runtime::CellHeap::current().releaseSpareMemory();
#if defined(__GLIBC__)
    malloc_trim(0);
#endif
    Zepra::Runtime::CellBlocks::returnEmptyBlocks();   // small cells have blocks of their own
    auto& heap = Zepra::Runtime::CellHeap::current();
    const size_t swept = heap.sweptBytes() - g_sweptAtTrim;
    g_sweptAtTrim = heap.sweptBytes();
    g_trimmedAt = g_frameTimeMs;
    if (log) {
        std::fprintf(stderr, "[Memory] heap trimmed in %.1f ms (%zu KB of cells freed since the last trim, %zu KB live)\n",
                     steadyMs() - started, swept / 1024, heap.bytes() / 1024);
    }
}

// A page that drops a large live set and goes quiet allocates nothing, so no
// trigger frees it: once nothing has happened for kIdleMs (no input, under
// 1 MB of cells allocated), one major collection runs, its destructors in
// slices over the next frames.
constexpr double kIdleMarkMs = 4.0;   // a slice of the idle collection's marking
static void collectWhenIdle() {
    constexpr double kIdleMs = 2000;
    constexpr size_t kQuietBytes = 1u << 20;
    auto& heap = Zepra::Runtime::CellHeap::current();
    static size_t allocatedAt = 0;
    static double quietSince = 0;
    const double now = steadyMs();
    const size_t allocated = heap.allocatedTotal();
    if (allocated - allocatedAt > kQuietBytes || now - g_lastInputMs < kIdleMs) {
        allocatedAt = allocated;
        quietSince = now;
        return;
    }
    if (now - quietSince < kIdleMs) return;
    heap.collectWhenIdle(kIdleMarkMs);
    allocatedAt = heap.allocatedTotal();
    quietSince = now;
}

static void returnFreedMemory() {
    constexpr size_t kSweptBytes = 64u << 20;   // of cells: their native memory goes with them
    constexpr double kEveryMs = 5000;
    // ZEPRA_HEAP_TRIM=0: neither this nor the idle collection (only closing pages trims)
    static const bool enabled = !std::getenv("ZEPRA_HEAP_TRIM") || std::atoi(std::getenv("ZEPRA_HEAP_TRIM")) != 0;
    if (!enabled) return;
    auto& heap = Zepra::Runtime::CellHeap::current();
    if (heap.pendingFinalization() != 0) {
        heap.finalizeSome();
        return;
    }
    if (heap.majorInProgress()) {
        heap.collectWhenIdle(kIdleMarkMs);   // the next slice of its marking
        return;
    }
    collectWhenIdle();
    if (heap.majorInProgress() || heap.pendingFinalization() != 0) return;   // goes on in slices
    if (heap.sweptBytes() - g_sweptAtTrim < kSweptBytes || g_frameTimeMs - g_trimmedAt < kEveryMs) return;
    trimHeap();
}

// Whether a tab's page plays audio or video (it keeps running in the background)
static bool tabPlaysMedia(Tab& tab) {
    ScriptContext* context = tab.id == g_activeTabId ? g_scriptContext.get() : tab.scriptContext.get();
    std::vector<Zepra::WebCore::MediaRegistry*> pages = frameMedia(tab.id);
    if (context && context->media()) pages.push_back(context->media());
    for (Zepra::WebCore::MediaRegistry* media : pages) {
        for (const auto& entry : media->elements()) {
            if (entry.media && !entry.media->paused() && !entry.media->ended()) return true;
        }
    }
    return false;
}

// ----------------------------------------------------------------------------
// Cookies and HSTS in the profile
// ----------------------------------------------------------------------------

static std::string cookieFilePath() { return ZepraBrowser::UserData::profileDir() + "/cookies.txt"; }
static std::string hstsFilePath() { return ZepraBrowser::UserData::profileDir() + "/hsts.txt"; }
static uint64_t g_savedCookieChanges = 0;
static uint64_t g_savedHstsChanges = 0;

static void loadNetworkState() {
    auto& cookies = Zepra::Networking::getCookieManager();
    cookies.setStore(std::make_unique<Zepra::Networking::FileCookieStore>(cookieFilePath()));
    g_savedCookieChanges = cookies.changeCount();
    auto& hsts = Zepra::Networking::getHstsStore();
    hsts.load(hstsFilePath());
    g_savedHstsChanges = hsts.changeCount();
}

// Writes the cookie jar and the HSTS hosts when they changed: at most every
// 30 s while browsing, and at exit (`force`)
static void saveNetworkState(bool force) {
    static double lastSaveMs = 0;
    const double now = steadyMs();
    if (!force && now - lastSaveMs < 30000) return;
    lastSaveMs = now;
    auto& cookies = Zepra::Networking::getCookieManager();
    uint64_t cookieChanges = cookies.changeCount();
    if (cookieChanges != g_savedCookieChanges && cookies.saveToDisk()) g_savedCookieChanges = cookieChanges;
    auto& hsts = Zepra::Networking::getHstsStore();
    uint64_t hstsChanges = hsts.changeCount();
    if (hstsChanges != g_savedHstsChanges && hsts.save(hstsFilePath())) g_savedHstsChanges = hstsChanges;
}

// Main render
// A closed tab or an abandoned page leaves its script objects behind: frees
// them once no page has closed for a moment (a row of tabs closed one after
// another costs one collection). Then the fonts nothing uses any more go, and
// the empty heap pages are given back.
static void freeClosedPages() {
    constexpr double kQuietMs = 500;
    auto& heap = Zepra::Runtime::CellHeap::current();
    auto& fonts = nxfont::FontManager::instance();
    static double collectAt = 0, tidyAt = 0;
    static uint64_t svgClockAtClose = 0;
    if (tidyAt != 0 && g_frameTimeMs >= tidyAt) {
        tidyAt = 0;
        fonts.dropUnusedFonts();
        ZepraBrowser::g_lazyImageLoader.dropUnused();
        gfx::dropSvgTexturesUnusedSince(svgClockAtClose);   // (drawn again when another page needs one)
        Zepra::WebCore::MediaQueryList::dropExpired();
        tabGeometry().forget();
        if (!inPageProcess()) ZepraBrowser::HttpCache::shared().releaseMemoryCopies();   // the disk still has them
        trimHeap();
    }
    static bool collecting = false;   // the wait is over: its slices run every frame
    if (heap.hasClosedRealm() && !collecting) {
        if (collectAt == 0) {
            collectAt = g_frameTimeMs + kQuietMs;
            svgClockAtClose = gfx::g_svgUseClock;
        }
        if (g_frameTimeMs < collectAt) return;
        collectAt = 0;
        collecting = true;
    }
    bool freed = false;
    // Marking takes longer slices than elsewhere: closing the next tab drops
    // what is marked, and garbage held until the last one is closed leaves
    // more pages that cannot be given back
    constexpr double kMarkMs = 8.0;
    if (heap.collectClosedRealms(4.0, &freed, kMarkMs)) collecting = false;
    if (!freed) return;
    // Only now are all the closed pages done drawing
    fonts.markFonts();
    tidyAt = g_frameTimeMs + kQuietMs;
}

// Background tabs not used for a while (sooner when the system runs low on
// memory) give up their page, unless it holds something a reload would lose
// (tab_unload.hpp). Selecting the tab loads it again (Tab::unloaded).
static Tab::Unloaded pageToReload(const Tab& tab) { return {tab.url, tab.scrollY}; }

static void unloadTab(Tab& tab) {
    ZepraBrowser::g_lazyImageLoader.cancelTab(tab.id);   // its boxes go below
    ZepraBrowser::g_lazyImageLoader.releaseTab(tab.id);
    tab.unloaded = pageToReload(tab);
    keepOwnEntries(tab);
    tab.pendingLoad = true;
    tab.pendingUrl = tab.url;
    tab.pendingInitiator.clear();
    g_pageLoads.erase(tab.id);
    g_pageResources.erase(tab.id);
    revokeDocuments(tab.id);
    dropTabMonitor(tab.id);  // its network log: the reload records a new one
    dropPagesOfTab(tab.id, tab.document, tab.cssEngine, tab.layoutRoot, tab.scriptContext);
    g_pageFrames.erase(tab.id);
    dropRemotePage(tab);
    // As when a tab closes: scripts first, the document they use last
    tab.scriptContext.reset();
    tab.layoutRoot.reset();
    tab.cssEngine.reset();
    tab.document.reset();
    tab.hasRenderedContent = false;
    std::cout << "[Tab] Unloaded tab " << tab.id << ": " << tab.url << std::endl;
}

static void unloadIdleTabs() {
    namespace TU = ZepraBrowser::TabUnload;
    static const TU::Options options = TU::optionsFromEnvironment();
    static double pressureCheckAt = 0;
    if (!g_settings.unloadTabs) return;
    const double now = steadyMs();
    std::vector<TU::TabState> states;
    for (Tab& tab : g_tabs) {
        TU::TabState state;
        state.id = tab.id;
        state.active = tab.id == g_activeTabId;
        state.hasPage = (tab.document || tab.remote) && !tab.pendingLoad;
        if (state.active || !state.hasPage || scriptPausedIn(tab.id)) continue;
        state.idleMs = now - tab.leftAtMs;
        if (state.idleMs < options.pressureIdleMs) continue;
        state.loading = tab.isLoading;
        state.fromPost = tab.fromPost || tab.nextFromPost;
        if (const auto load = g_pageLoads.find(tab.id); load != g_pageLoads.end() && load->second.fromPost) state.fromPost = true;
        state.unsavedInput = tab.pageTookTyping || Zepra::WebCore::hasUnsavedInput(tab.document.get());
        state.openWebSocket = tab.scriptContext && Zepra::WebCore::openWebSocketCount(*tab.scriptContext) > 0;
        if (framesHoldState(tab.id, state.openWebSocket)) state.unsavedInput = true;
        std::vector<Zepra::WebCore::MediaRegistry*> players = frameMedia(tab.id);
        if (tab.scriptContext && tab.scriptContext->media()) players.push_back(tab.scriptContext->media());
        for (Zepra::WebCore::MediaRegistry* media : players) {
            for (const auto& entry : media->elements()) {
                if (entry.media && !entry.media->paused()) state.playingMedia = true;
            }
            if (g_mediaControls.pipIn(media)) state.playingMedia = true;   // paused in its window
        }
        if (const char* why = TU::keptBecause(state); why && state.idleMs >= options.idleLimitMs && !std::exchange(tab.keptNoted, true))
            std::cout << "[Tab] Keeping the page of tab " << tab.id << ": " << why << std::endl;
        states.push_back(state);
    }
    if (states.empty()) return;
    // What the last unload freed shows up a few seconds later: judge pressure again then
    const TU::Memory memory = now >= pressureCheckAt ? TU::systemMemory() : TU::Memory{};
    for (int id : TU::choose(states, memory, options)) {
        for (Tab& tab : g_tabs) {
            if (tab.id == id) { unloadTab(tab); break; }
        }
        pressureCheckAt = now + 5000;
    }
}

// A zoom level, or a taller window, can leave the page scrolled past its end
static void clampPageScroll() {
    if (!std::exchange(g_clampScroll, false)) return;
    if (Tab* tab = activeTab()) {
        tab->scrollY = std::clamp(tab->scrollY, 0.0f, std::max(0.0f, pageHeight() - pageViewportHeight()));
    }
}

// The page a tab came back to: scrolls to where it was once it is tall enough.
// Without a time to wait (a step within the page) it does so once, when a
// frame's scripts have run and the page is laid out.
static void restoreTabScroll(bool afterFrame) {
    Tab* tab = activeTab();
    if (!tab || tab->scrollTo <= 0 || !g_layoutRoot) return;
    if (tab->scrollToUntilMs <= 0) {
        if (!afterFrame) return;
        layoutPageIfNeeded();   // the page's height is that of its last layout
    }
    if (tab->scrollY != tab->scrollFrom) { tab->scrollTo = 0; return; }   // the user, or the page, scrolled already
    float reach = std::max(0.0f, pageHeight() - pageViewportHeight());
    if (reach < tab->scrollTo && steadyMs() < tab->scrollToUntilMs) return;
    tab->scrollY = std::min(reach, tab->scrollTo);
    tab->scrollTo = 0;
}

/// Shows a document that was loaded, or the error page of one that was not, in the tab in front
static void showLoadedDocument(PageLoadResult& result) {
    const std::string& loadedContent = result.content;
    const std::string& loadedTitle = result.title;
    const std::string& loadedUrl = result.url;
    const std::string& loadedError = result.error;
    const DocumentSource source = documentSourceOf(loadedUrl);
    g_displayUrl = getDisplayUrl(loadedUrl);
    if (!g_addressFocused) g_addressInput = g_displayUrl;   // keep what is being typed

    // Before any viewer looks at it
    if (isolating() && loadedError.empty() && source == DocumentSource::Site) {
        g_pageTitle = loadedTitle;
        showSiteDocument(result);
        return;
    }

    if (loadedError.empty()) {
        g_pageTitle = loadedTitle;

        // Detect file type from URL extension
        bool isPdf = false;
        bool isImage = false;
        std::string ext;
        {
            size_t dotPos = loadedUrl.rfind('.');
            size_t slashPos = loadedUrl.rfind('/');
            if (dotPos != std::string::npos && (slashPos == std::string::npos || dotPos > slashPos)) {
                ext = loadedUrl.substr(dotPos);
                std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
                // Strip query string
                size_t qPos = ext.find('?');
                if (qPos != std::string::npos) ext = ext.substr(0, qPos);

                if (ext == ".pdf") isPdf = true;
                else if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".gif" ||
                         ext == ".webp" || ext == ".bmp" || ext == ".ico" || ext == ".svg") isImage = true;
            }
        }

        bool mediaIsVideo = false;
        if (ZepraBrowser::Media::isPlayableMedia(loadedUrl, result.mimeType, &mediaIsVideo)) {
            // A video or audio file: a page with Zepra's player; the
            // player reads the bytes already fetched
            std::string name = loadedUrl.substr(loadedUrl.find_last_of('/') + 1);
            name = name.substr(0, name.find_first_of("?#"));
            Zepra::WebCore::MediaRegistry::stashResource(loadedUrl, loadedContent, result.mimeType);
            g_pageTitle = name.empty() ? loadedTitle : name;
            std::string html = ZepraBrowser::Media::viewerPage(loadedUrl, mediaIsVideo, g_pageTitle);
            g_pageContent = html;
#ifdef USE_WEBCORE
            parseWithWebCore(html, source);
#endif
        } else if (isImage) {
            // (what a sandboxed page asks for goes without SameSite cookies: it gets the bytes that came)
            std::string imgHtml = ZepraBrowser::UI::getImageViewerHTML(
                loadedTitle, nextTabSandbox().flags.opaqueOrigin
                                 ? "data:" + getContentType(ext) + ";base64," + base64Of(loadedContent) : loadedUrl);
            g_pageContent = imgHtml;
#ifdef USE_WEBCORE
            parseWithWebCore(imgHtml, source);
#endif
        } else if (isPdf) {
            std::cout << "[Browser] PDF Document intercepted. Processing natively..." << std::endl;
            auto pdfDoc = nxrender::pdf::Document::OpenFromMemory(loadedContent);
            if (pdfDoc && pdfDoc->GetPageCount() > 0) {
                int pageCount = pdfDoc->GetPageCount();
                auto pdfDocPtr = pdfDoc.get();
                std::string pdfHtml = ZepraBrowser::UI::getPdfViewerHTML(loadedTitle, pageCount,
                    [pdfDocPtr](int page) { return pdfDocPtr->ExtractText(page); });

                g_pageContent = pdfHtml;
#ifdef USE_WEBCORE
                parseWithWebCore(pdfHtml, source);
#endif
            } else {
                g_pageContent = "<html><body><h2>Failed to parse PDF document.</h2></body></html>";
#ifdef USE_WEBCORE
                parseWithWebCore(g_pageContent, source);
#endif
            }
        } else {
            g_pageContent = loadedContent;
#ifdef USE_WEBCORE
            // Parse content (now on main thread, safe for DOM)
            parseWithWebCore(loadedContent, source);
#endif
        }
        std::cout << "[Browser] Async load complete: " << loadedUrl << " (" << loadedContent.size() << " bytes)" << std::endl;
    } else {
        std::cerr << "[Browser] Async load error: " << loadedError << std::endl;
#ifdef USE_WEBCORE
        // The browser's error page, with Try Again and Go Back
        std::string errorHtml = ZepraBrowser::Security::buildErrorPageHtml(result.errorKind, loadedUrl, loadedError);
        g_pageContent = errorHtml;
        g_pageTitle = extractTitle(errorHtml);
        result.title = g_pageTitle;
        g_loadError.clear();
        parseWithWebCore(errorHtml, DocumentSource::ErrorPage);
#else
        g_pageContent = "";
#endif
    }
}

/// A frame's work for the page in front: timers, animation frames, styles and layout
static void runPageTurn() {
    // === SCRIPT TIMERS AND ANIMATION FRAMES ===
    g_frameTimeMs = steadyMs();
    if (g_scriptContext && !pageScriptPaused()) {
        {
            ScriptTurn turn;
            g_scriptContext->processTimers(turn.deadline);
        }
        if (g_traceLoadPending && g_scriptContext->pendingScriptCount() == 0) {
            g_traceLoadPending = false;
            ZepraBrowser::LoadTrace::mark("load");
            ZepraBrowser::LoadTrace::summary("load");
        }
        // The viewport scrolled (wheel, keys, scrollbar, a script): one
        // `scroll` event per frame, before the animation frame callbacks.
        // A new page context starts from where its tab is.
        {
            static const void* reportedContext = nullptr;
            static float reportedScrollY = 0;
            Tab* tab = activeTab();
            float scrollY = tab ? tab->scrollY : 0;
            if (reportedContext != g_scriptContext.get()) {
                reportedContext = g_scriptContext.get();
                reportedScrollY = scrollY;
            } else if (scrollY != reportedScrollY) {
                reportedScrollY = scrollY;
                g_scriptContext->fireViewportScroll();
            } else {
                // The viewport stood still for a frame: `scrollend`
                g_scriptContext->viewportScrollSettled();
            }
            // Scroll containers that moved (wheel, scrollbar, scrollTop):
            // `scroll` at the element, not bubbling
            // (what a listener scrolls waits for the next frame)
            auto& scrolls = ZepraBrowser::elementScrollOffsets();
            for (size_t n = scrolls.queuedScrolls(); n > 0; --n) {
                const DOMElement* element = scrolls.nextScrolled();
                if (!element) break;
                // (a listener paused, and another tab's frames ran meanwhile)
                const int owner = pageOfDocument(element->ownerDocument());
                if (!owner || tabOfPage(owner) != g_activeTabId) continue;
                PageScope page(owner);
                if (page && g_scriptContext)
                    g_scriptContext->fireElementEvent(const_cast<DOMElement*>(element), "scroll");
            }
        }
        g_scriptContext->runAnimationFrames();
        // CSS animations and transitions take this frame's values; their
        // events go out after (CSS Animations 1 §4.2: with the frame)
        if (g_layoutRoot) {
            g_animations->tick(g_frameTimeMs);
            Zepra::WebCore::CSSAnimationEvent event;
            for (size_t n = g_animations->queuedEvents(); n > 0 && g_animations->nextEvent(event); --n)
                g_scriptContext->fireAnimationEvent(event.target, event.type, event.name, event.elapsedSeconds);
        }
        if (g_layoutRoot && Zepra::WebCore::domMutationVersion() != g_layoutDomVersion) {
            relayoutDocument();
        } else {
            // The boxes match the DOM: no box points at a removed node (one a
            // script removed, or whose wrapper a collection found dead)
            g_scriptContext->releaseDetachedNodes();
        }
        syncPageFocus();
    }
    // This frame may show another page, or have opened a panel
    updatePageView();
    // A resized window (or opened DevTools) can change which @media rules apply
    updateMediaViewport();
    if (g_scriptContext) g_scriptContext->evaluateMediaQueries();
    // DevTools edits pages without scripts too
    if (g_layoutRoot && Zepra::WebCore::domMutationVersion() != g_layoutDomVersion) {
        relayoutDocument();
    }
    restoreTabScroll(true);
    // Opacity and transform changes only repaint
    applyPaintOnlyChanges();
    pumpPageFonts();
    if (!pageScriptPaused()) fireLinkEvents();
}

/// The background under the page
static void paintPageCanvas(float contentX, float contentY, float contentW, float contentH) {
    // Render loaded web content. The root's (else the body's) background
    // propagates to the canvas (CSS Backgrounds 3 §2.11.2): it covers the
    // whole viewport, so a dark page has no white gutter or tail.
    uint32_t canvasColor = 0xFFFFFF;
    // (while the next page loads, the current one stays on screen)
    if (g_layoutRoot && g_hasCanvasBg && g_loadError.empty() && !g_pageContent.empty()) {
        uint32_t c = g_canvasBgColor & 0xFFFFFF;
        unsigned a = g_canvasBgAlpha;
        auto blend = [&](unsigned ch) { return (ch * a + 255 * (255 - a)) / 255; };
        canvasColor = (blend((c >> 16) & 0xFF) << 16) | (blend((c >> 8) & 0xFF) << 8) | blend(c & 0xFF);
    }
    gfx::rect(contentX, contentY, contentW, contentH, canvasColor);
}

/// The page's boxes, selection and find matches; its links for the pointer
static void paintPageContent(float contentX, float contentY) {
    // Render with Layout Engine
    float maxY = contentY + pageViewportHeight();

    // Clear link hit boxes for this frame
    g_linkHitBoxes.clear();
    g_cursorIsPointer = false;

    if (g_layoutRoot) {
        // Run layout algorithm (see pageFrame)
        layoutPageIfNeeded();
        clampPageScroll();

        // Paint the layout tree
        float scrollY = 0;
        for (const auto& tab : g_tabs) {
            if (tab.id == g_activeTabId) {
                scrollY = tab.scrollY;
                break;
            }
        }
        PageFrame frame = pageFrame();
        markFocusedTextField();
        ZepraBrowser::setPaintScale(g_pageView.zoom * (g_width > 0 ? (float)g_nxGpu.width() / (float)g_width : 1.0f));
        ZepraBrowser::paintBox(*g_layoutRoot, contentX + frame.originX, contentY + frame.originY, maxY, scrollY);
        g_layoutPainted = true;
        paintPageSelection(contentY, maxY);
        paintFindMatches(contentY, maxY);

        // Check if mouse is over any link hit box for pointer cursor
        for (const auto& hitBox : g_linkHitBoxes) {
            if (g_mouseX >= hitBox.x && g_mouseX < hitBox.x + hitBox.w &&
                g_mouseY >= hitBox.y && g_mouseY < hitBox.y + hitBox.h) {
                g_cursorIsPointer = true;
                break;
            }
        }
    }
}

static void paintPageScrollbar(float contentX, float contentY, float contentW, float contentH) {
    // Draw scrollbar
    const Tab* activeTabPtr = nullptr;
    for (const auto& t : g_tabs) { if (t.id == g_activeTabId) { activeTabPtr = &t; break; } }
    if (g_layoutRoot && activeTabPtr && activeTabPtr->url != "zepra://start") {
        // On screen, in device pixels: the page's height and scroll are zoomed
        float viewportHeight = contentH;
        float pageHeight = ::pageHeight() * g_pageView.zoom;
        if (pageScrollbarWidth() > 0 && pageHeight > viewportHeight) {
            float scrollY = 0;
            for (const auto& tab : g_tabs) {
                if (tab.id == g_activeTabId) { scrollY = tab.scrollY * g_pageView.zoom; break; }
            }
            float thumbHeight = std::max(40.0f, (viewportHeight / pageHeight) * viewportHeight);
            float maxScroll = pageHeight - viewportHeight;
            float scrollPercent = maxScroll > 0 ? (scrollY / maxScroll) : 0;
            if (scrollPercent > 1.0f) scrollPercent = 1.0f;
            if (scrollPercent < 0.0f) scrollPercent = 0.0f;

            float thumbY = contentY + scrollPercent * (viewportHeight - thumbHeight);

            // Track
            gfx::rect(contentX + contentW - kPageScrollbarWidth, contentY, kPageScrollbarWidth, viewportHeight, 0xF5F5F5);
            // Thumb
            gfx::rrect(contentX + contentW - kPageScrollbarWidth + 2, thumbY, kPageScrollbarWidth - 4, thumbHeight, 5,
                       0xCCCCCC);
        }
    }
}

void render() {
  try {
    ZepraBrowser::LoadTrace::frameStart();
    g_cursorBlink = (int)(steadyMs() / (1000.0 / 60.0));
    g_pageCaretShown = false;   // markFocusedTextField sets it when it paints a caret
    noteCrashUrl(g_currentUrl);   // for the crash log
    // Input that waited for a dialog to close (RELEASE-HOOK WP5)
    replayDeferredInput();
    runAfterScriptPause();
    syncDebuggers();

    // While a page's alert/confirm/prompt waits for the user, its script is
    // stopped inside the call: the frame only paints. No loads commit, no
    // timers or media events run, nothing is laid out again from the DOM.
    // (RELEASE-HOOK WP5)
    // A script paused by the debugger stops only its own page (pageScriptPaused):
    // its DOM may still be laid out again, but nothing of it runs or loads.
    if (!jsDialogModalRunning()) {
    mediaFrameStart();

    // === ABOUT ONCE A SECOND (by the clock: idle frames come less often) ===
    static double secondAt = 0;
    if (steadyMs() - secondAt >= 1000) {
        secondAt = steadyMs();
        saveSession(false, false);
        unloadIdleTabs();
    }

    // A locked account shows, runs and loads nothing
    accountsTick();
    if (accountLocked()) {
        gfx::set2D();
        renderLockScreen();
        return;
    }

    updateFullscreen();
    updatePageView();

    // === ASYNC LOAD COMPLETION HANDLER ===
    if (g_asyncLoadComplete.exchange(false)) {
        std::vector<int> closeAfterLoads;
        std::vector<PageLoadResult> results;
        {
            std::lock_guard<std::mutex> lock(g_loadMutex);
            results.swap(g_loadResults);
        }
        for (PageLoadResult& result : results) {
            Tab* loadTab = nullptr;
            for (Tab& tab : g_tabs) {
                if (tab.id == result.tabId) { loadTab = &tab; break; }
            }
            // The tab was closed, navigated somewhere else or stopped while this loaded
            if (!loadTab || result.navigationId != loadTab->navigationId) continue;
            if (scriptPausedIn(loadTab->id)) {   // it would replace the paused page: shown once that goes on
                std::lock_guard<std::mutex> lock(g_loadMutex);
                g_loadResults.push_back(std::move(result));
                continue;
            }
            if (!result.finalUrl.empty()) {
                result.url = result.finalUrl;
                loadTab->url = result.url;
            }
            loadTab->isLoading = false;
            if (ZepraBrowser::Account::isCallbackUrl(result.url)) {
                // The account service answered with a redirect to the browser
                // (the client reports it as an error, with the address). It
                // holds a sign-in code, so tab and history do not keep it
                handleAccountCallback(result.url);
                loadTab->url = "zepra://start";
                loadTab->title = "New Tab";
                navigationAccepted(*loadTab);
                if (loadTab->id == g_activeTabId) {
                    g_asyncLoadPending = false;
                    onNavigate("zepra://start");
                } else {
                    loadTab->pendingLoad = true;
                    loadTab->pendingUrl = loadTab->url;
                    loadTab->pendingInitiator.clear();
                }
                continue;
            }
            // Nothing to show: the page there stays (in this process an empty one takes its place)
            if (isolating() && result.error.empty() && (result.timing.status == 204 || result.timing.status == 205) &&
                (tabHasPage(*loadTab) || (loadTab->id == g_activeTabId && g_document))) {
                dropComingPage(*loadTab);
                loadTab->navigationGestureless = false;
                loadTab->url = loadTab->previousUrl;
                loadTab->title = loadTab->previousTitle;
                navigationDropped(*loadTab);
                if (loadTab->id == g_activeTabId) g_isLoading = g_asyncLoadPending = false;
                continue;
            }
            if (result.download && loadTab->navigationMayNotDownload) {
                logToTab(loadTab->id, "error", "A sandboxed page may not download " + result.url);
            }
            if (result.download) {
                dropComingPage(*loadTab);
                // A file, not a page: save it (unless the site may not
                // download), and the tab stays on the page it showed. One a
                // page started with no click or key waits for the user's
                // Allow (RELEASE-HOOK WP5).
                const bool sandboxed = loadTab->navigationMayNotDownload;
                bool allowed = !sandboxed && siteAllowsDownloads(result.url);
                const bool ask = allowed && loadTab->navigationGestureless;
                if (ask) {
                    DownloadRequest request;
                    request.tabId = loadTab->id;
                    request.url = result.url;
                    request.pageUrl = loadTab->previousUrl;
                    request.haveBody = true;
                    request.mimeType = result.mimeType;
                    request.contentDisposition = result.contentDisposition;
                    request.body = std::make_shared<std::string>(std::move(result.content));
                    askToDownload(std::move(request));
                    allowed = false;
                } else if (allowed) {
                    g_downloads.saveResponse(result.url, result.mimeType, result.contentDisposition,
                                             std::move(result.content));
                } else if (!ask && !sandboxed) {
                    showNotice("Download blocked: " + siteOfUrl(result.url) + " may not download files");
                }
                loadTab->navigationGestureless = false;
                loadTab->url = loadTab->previousUrl;
                loadTab->title = loadTab->previousTitle;
                navigationDropped(*loadTab);
                // A link opened in a background tab that turned out to be a
                // file: the tab has nothing to show, so it goes
                if (loadTab->id != g_activeTabId && loadTab->url.empty() && !tabHasPage(*loadTab)) {
                    closeAfterLoads.push_back(loadTab->id);
                }
                if (loadTab->id == g_activeTabId) {
                    g_isLoading = false;
                    g_asyncLoadPending = false;
                    if (allowed) {
                        g_leftSidebarVisible = true;
                        openPanel(SidebarPanel::Downloads);
                    }
                }
                continue;
            }
            navigationAccepted(*loadTab);
            if (result.error.empty() && !result.replayed) recordHistoryVisit(result.url, fullPageTitle(result.title));
            loadTab->untitledVisit = isolating() && result.error.empty() && !result.replayed ? result.url : std::string();
            // The page's origin for its subresources, and the lock icon
            loadTab->showingErrorPage = !result.error.empty();
            if (result.error.empty()) {
                ZepraBrowser::Security::setTabPage(loadTab->id, result.url);
                loadTab->securityState = ZepraBrowser::Security::securityStateFor(result.url, false);
            } else {
                ZepraBrowser::Security::setTabPage(loadTab->id, "");
                loadTab->securityState = result.errorKind == ZepraBrowser::Security::ErrorKind::Certificate
                                             ? ZepraBrowser::Security::CertError
                                             : ZepraBrowser::Security::NoState;
            }
            if (loadTab->id != g_activeTabId) {
                // The page globals belong to the active tab: keep the page
                // and show it when the tab is selected
                loadTab->pendingLoad = false;
                loadTab->pendingUrl.clear();
                loadTab->pendingInitiator.clear();
                loadTab->title = fullPageTitle(result.title);   // RELEASE-HOOK WP1: cut only when drawn
                if (!result.error.empty()) loadTab->title = displayTitle("", result.url);
                else faviconsPageParked(*loadTab, result.url, result.content, result.mimeType);   // RELEASE-HOOK WP1
                loadTab->parked = std::make_shared<PageLoadResult>(std::move(result));
                continue;
            }

            ZepraBrowser::LoadTrace::mark("document received (" + std::to_string(result.content.size()) + " bytes)");
            const std::string& loadedTitle = result.title;
            const std::string& loadedUrl = result.url;
            const std::string& loadedError = result.error;
            g_loadError = loadedError;

            // Apply loaded content to globals
            g_pageFrames[g_activeTabId].nextPolicies = std::move(result.policies);
            g_pageFrames[g_activeTabId].nextTiming = result.timing;
            g_pageFrames[g_activeTabId].nextReferrer = result.error.empty() ? result.referrer : std::string();
            g_currentUrl = loadedUrl;
            showLoadedDocument(result);
        
            // Update tab state (the page's scripts may have moved the URL
            // with history.pushState or a fragment change while it loaded)
            for (Tab& tab : g_tabs) {
                if (tab.id == g_activeTabId) {
                    tab.url = g_currentUrl;
                    tab.title = fullPageTitle(loadedTitle);   // RELEASE-HOOK WP1: cut only when drawn
                    if (loadedError.empty()) faviconsPageCommitted(tab);   // RELEASE-HOOK WP1
                }
            }
        
            // Reset flags
            g_isLoading = false;
            g_asyncLoadPending = false;
        }
        for (int id : closeAfterLoads) onCloseTab(id);
    }
    
    // === PAGE LOADING: arrived sheets and fonts, the next load step ===
    takeArrivedResources();
    if (!pageScriptPaused()) pumpPageLoad();
    restoreTabScroll(false);

    // Background tabs that play media or show it in picture-in-picture run at their own pace
    stepBackgroundPages();

    // Site icons that arrived; the active tab's title as its scripts set it
    ZepraBrowser::Favicons::service().pump();   // RELEASE-HOOK WP1
    syncActiveTabTitle();                       // RELEASE-HOOK WP1

    runPageTurn();
    // localStorage changes reach the disk (at most once a second per origin)
    storageBroker().flush();
    // and so do committed indexedDB transactions
    idbBroker().flush();
    freeClosedPages();
    returnFreedMemory();
    // Cookies and HSTS hosts that changed (at most every 30 s)
    saveNetworkState(false);
    // A form submitted during the last script task
    if (!g_pendingSubmission.url.empty()) {
        PendingSubmission submission = std::move(g_pendingSubmission);
        g_pendingSubmission = {};
        const NavigationPost* post = submission.isPost ? &submission.post : nullptr;
        if (submission.tabId == g_activeTabId) {
            g_navigationReplaces = submission.replace;
            // (what the tab's own page knows of the user says nothing about a frame's form)
            if (Tab* tab = activeTab(); tab && submission.byFrame) tab->userActed = true;
            navigateFromPage(submission.url, submission.initiator, post);
            g_navigationReplaces = false;
        }
    }
    // A navigation a script asked for during the last script task
    if (!g_pendingScriptNavigation.url.empty()) {
        PendingScriptNavigation navigation = std::move(g_pendingScriptNavigation);
        g_pendingScriptNavigation = {};
        if (navigation.tabId == g_activeTabId) {
            g_navigationReplaces = navigation.replace;
            navigateFromPage(navigation.url, navigation.initiator);
            g_navigationReplaces = false;
        }
    }
    // The steps scripts asked for with history.back(), forward() and go()
    runHistoryTraversals();
    // New tabs come after what the page itself does: they become the tab in front
    if (!g_pendingNewTabs.empty()) {
        for (const PendingSubmission& submission : std::exchange(g_pendingNewTabs, {}))
            openNewTab(submission.url, submission.isPost ? &submission.post : nullptr, submission.initiator);
    }
    // window.open and what WindowProxies asked for (RELEASE-HOOK WP5)
    if (!pageScriptPaused()) runQueuedWindowWork();

    // === LAZY IMAGE LOADER POLL ===
    // Process completed background image loads and create textures
    {
        // Images that arrived change their boxes' sizes: lay the page out again
        const bool imagesCame = ZepraBrowser::g_lazyImageLoader.pollCompleted() > 0;
        if (imagesCame) g_layoutPending = true;
        // Over the texture budget: free images no box shows (at most once a second)
        static double lastTrimMs = 0;
        if (ZepraBrowser::g_lazyImageLoader.texturesOverBudget() && g_frameTimeMs - lastTrimMs > 1000) {
            lastTrimMs = g_frameTimeMs;
            trimImageTextures(false);
        }

        // === FRAMES: the pages in <iframe>s load, run and are laid out ===
        stepFrames(imagesCame);
    }

    }   // !jsDialogModalRunning() (RELEASE-HOOK WP5)

    tellRemotePage();
    // A load or a tab switch above may have changed the page since the frame began
    g_mediaControls.setPage(g_scriptContext ? g_scriptContext->media() : nullptr);

    // A hidden window does its frame's work but paints nothing (RELEASE-HOOK WP8)
    if (!NXRender::windowVisible()) {
        userDataTick();
        return;
    }
    
    ++g_paintSerial;
    gfx::set2D();
    gfx::clear(g_theme.bg_primary);
    
    // Content area MUST start below the unified top bar
    // Use left sidebar offset for proper content positioning
    float contentX = getSidebarOffset();
    float contentY = pageTop();
    float contentW = g_width - contentX;
    float contentH = contentAreaHeight();
    float viewH = pageViewportHeight();   // the same in CSS pixels, for the page
    
    // Render current page
    bool isStart = g_currentUrl == "zepra://start" || g_currentUrl.empty();
    if (paintRemotePage(contentX, contentY, contentW, contentH)) {
        // The page is of another process, which painted it
    } else if (isStart && !g_layoutRoot) {
        // The start page's DOM isn't built yet: leave the content area blank
        gfx::rect(contentX, contentY, contentW, contentH, g_theme.bg_primary);
    } else if (isStart && g_layoutRoot) {
        // Start page rendered through layout engine (DOM-based)
        g_linkHitBoxes.clear();
        g_cursorIsPointer = false;
        // vh is the content area (body's min-height: 100vh fills it)
        layoutPageIfNeeded();
        clampPageScroll();
        // The background covers the whole content area
        if (g_layoutRoot->height < viewH)
            g_layoutRoot->height = viewH;
        float scrollY = 0;
        for (const auto& tab : g_tabs) {
            if (tab.id == g_activeTabId) { scrollY = tab.scrollY; break; }
        }
        markFocusedTextField();
        ZepraBrowser::setPaintScale(g_pageView.zoom * (g_width > 0 ? (float)g_nxGpu.width() / (float)g_width : 1.0f));
        ZepraBrowser::paintBox(*g_layoutRoot, contentX, contentY, contentY + viewH, scrollY);
        g_layoutPainted = true;
        paintPageSelection(contentY, contentY + viewH);
        paintFindMatches(contentY, contentY + viewH);
        for (const auto& hitBox : g_linkHitBoxes) {
            if (g_mouseX >= hitBox.x && g_mouseX < hitBox.x + hitBox.w &&
                g_mouseY >= hitBox.y && g_mouseY < hitBox.y + hitBox.h) {
                g_cursorIsPointer = true;
                break;
            }
        }
    } else {
        paintPageCanvas(contentX, contentY, contentW, contentH);
        
        if (g_isLoading && (g_pageContent.empty() || !g_layoutRoot)) {
            // Nothing to show until the first page arrives
            text("Loading...", contentX + 20, contentY + 40, 0x666666);
        } else if (!g_loadError.empty()) {
            // Error display
            text("Failed to load page", contentX + 20, contentY + 40, 0xCC0000);
            text("Error: " + g_loadError, contentX + 20, contentY + 70, 0x666666);
            text("URL: " + g_currentUrl, contentX + 20, contentY + 100, 0x999999);
        } else if (!g_pageContent.empty()) {
#ifdef USE_WEBCORE
            paintPageContent(contentX, contentY);
            
            // Only without a box tree: a page of coloured boxes, or one its
            // scripts have not filled yet, is shown as it is
            if (!g_layoutRoot) {
                auto nf = ZepraBrowser::UI::NothingFoundLayout::compute(contentX, contentY, contentW, contentH);
                gfx::rrect(nf.iconX, nf.iconY, nf.iconW, nf.iconH, 16, 0xE8E8E8);
                svg("ui-search.svg", nf.searchIconX, nf.searchIconY, nf.searchIconSize, 0xBBBBBB);
                text("Nothing Found", nf.titleX, nf.titleY, 0x333333, 24);
                text("We couldn't find what you're looking for.", nf.sub1X, nf.sub1Y, 0x888888);
                text("Try searching for something else or check the URL.", nf.sub2X, nf.sub2Y, 0x888888);
                gfx::rrect(nf.btnX, nf.btnY, nf.btnW, nf.btnH, 8, g_theme.bg_elevated);
                text("Go back to previous page", nf.btnTextX, nf.btnTextY, g_theme.accent);
            }
#else
            // Fallback rendering
            if (!g_pageContent.empty()) {
                text(g_pageContent, contentX + 20, contentY + 20, 0x1F2328);
            }
#endif
        } else {
             text("Empty page", contentX + 20, contentY + 40, 0x999999);
        }
    }
    
    keepTabPicture(contentX, contentY, contentW, contentH);   // for the tab overview
    paintSelectPopup();

    paintPageScrollbar(contentX, contentY, contentW, contentH);
    
    // DevTools element highlight over the page (clipped to the content area)
    {
        ZepraBrowser::DevTools::Painter page = devToolsPainter();
        page.rect = [](float x, float y, float w, float h, uint32_t c, uint8_t a) { pageRect(x, y, w, h, c, a); };
        page.text = [](const std::string& s, float x, float y, uint32_t c, float size) { pageText(s, x, y, c, size, nullptr); };
        page.textWidth = [](const std::string& s, float size) { return pageTextWidth(s, size, nullptr); };
        page.pushClip = [](float x, float y, float w, float h) { g_nxGpu.pushClip(zoomed(x, y, w, h)); };
        g_devTools.drawPageOverlay(page, devToolsPage(), contentX, contentY, pageViewportWidth(), viewH);
    }

    // Browser UI: the top bar and the left rail register their click regions as they draw
    userDataTick();
    sitePermissionsTick();
    beginChromeFrame();
    Glass::beginFrame();
    {
        const std::string scheme = ZepraBrowser::Security::schemeOf(g_currentUrl);
        const bool web = scheme == "http" || scheme == "https";
        if (const std::optional<uint32_t> tint = remotePageTint()) Glass::setPageTint(g_settings.tintFromPage && web, *tint);
        else Glass::setPageTint(g_settings.tintFromPage && web && g_layoutRoot && g_hasCanvasBg && g_canvasBgAlpha == 255, g_canvasBgColor);
    }
    renderPageFailure();
    if (chromeBottom() > 0) renderTopBar();   // Tabs, toolbar buttons, bookmarks bar
    renderRail();            // Left rail: home, bookmarks, history, downloads, apps, settings
    renderPageBars();        // pop-ups blocked, a download to allow (RELEASE-HOOK WP5)
    renderFindBar();
    
    // Docked DevTools panel (F12)
    if (g_devTools.visible()) {
        float panelX = getSidebarOffset();
        float panelY = g_height - g_devTools.height();
        g_devTools.draw(devToolsPainter(), devToolsPage(), panelX, panelY, g_width - panelX, g_devTools.height(),
                        g_mouseX, g_mouseY, g_mouseDown);
    }

    renderTabOverview();     // every tab as a picture, over the page

    // The rail's panel slides over the page (and DevTools)
    renderPanel();
    renderRailTooltip();
    renderTabTooltip();           // RELEASE-HOOK WP1
    renderAddressSuggestions();   // the address bar's drop-down over everything
    renderNotice();
    endChromeFrame();

    // Full-window and picture-in-picture players over everything
    g_mediaControls.paintOverlays(mediaPainter(), (float)g_width, (float)g_height, chromeBottom());

    // The context menu or app menu over everything (browser_menus.hpp)
    renderBrowserMenu();
    
    // "Open in another app?" for a mailto:/tel: link the page followed
    paintExternalLinkPrompt();

    // "Open this downloaded program?"
    paintOpenFileConfirm();

    paintScriptPauseBar();

    // A page's alert/confirm/prompt over its tab's content (RELEASE-HOOK WP5)
    paintJsDialog();
    
    gfx::present();
    ZepraBrowser::LoadTrace::framePresented(g_layoutRoot && g_layoutPainted);
    
    // Update cursor based on hover state
    bool isOverLink = false;
#ifdef USE_WEBCORE
    for (const auto& linkBox : g_linkHitBoxes) {
        if (g_mouseX >= linkBox.x && g_mouseX <= linkBox.x + linkBox.w &&
            g_mouseY >= linkBox.y && g_mouseY <= linkBox.y + linkBox.h) {
            isOverLink = true;
            break;
        }
    }
    if (!isOverLink) isOverLink = overFrameLink() || overRemoteLink();
#endif
    // Cursor switching based on UI state (the window system is told only on a change)
    NXRender::CursorType cursor = NXRender::CursorType::Arrow;
    if (addressTextHovered() || g_searchFocused || g_devTools.textInputFocused()) {
        cursor = NXRender::CursorType::Text;
    } else if (g_currentCursorIsHand || isOverLink || g_cursorIsPointer || g_uiHoverHand) {
        cursor = NXRender::CursorType::Hand;
    }
    static int shownCursor = -1;
    if ((int)cursor != shownCursor) {
        shownCursor = (int)cursor;
        NXRender::setCursor(cursor);
    }
    g_uiHoverHand = false;  // Reset per frame — set by UI hit-tests
  } catch (const std::exception& e) {
    std::cerr << "[CRASH] render() exception: " << e.what() << std::endl;
  } catch (...) {
    std::cerr << "[CRASH] render() unknown exception — skipping frame" << std::endl;
  }
}

// ============================================================================
// FRAME SCHEDULING
// ============================================================================
// After each frame: ask NXRender for the next one now (something moves) or
// at the next deadline (a script timer, a caret blink, a notice going
// away). Input and background results (NXRender::wake) bring one sooner.
static void scheduleNextFrame() {
    using namespace ZepraBrowser::FrameSchedule;
    const double now = steadyMs();
    static const bool captureRun = std::getenv("ZEPRA_CAPTURE") != nullptr;
    Demand demand;
    // A paused script's page waits: nothing of it asks for frames
    const bool paused = pageScriptPaused();
    demand.animating = captureRun || g_isLoading || (!paused && g_pageLoads.count(g_activeTabId) > 0) ||
                       g_downloads.hasActive() || g_mouseDown || g_mediaControls.animating() ||
                       g_mediaControls.pipActive() ||
                       // a collection's destructors run in slices over the next frames
                       Zepra::Runtime::CellHeap::current().pendingFinalization() != 0 ||
                       Zepra::Runtime::CellHeap::current().majorInProgress() ||   // and its marking
                       !g_pendingSubmission.url.empty() || !g_pendingNewTabs.empty() || !g_pendingScriptNavigation.url.empty() ||
                       (!paused && historyTraversalWaits()) ||
                       (!paused && hasQueuedWindowWork()) ||   // RELEASE-HOOK WP5
                       ZepraBrowser::g_lazyImageLoader.takeAnimationPainted() ||
                       TabStrip::wantsAnimation() ||   // RELEASE-HOOK WP1: a tab's spinner
                       Glass::moving();
    if (g_scriptContext && !paused) {
        demand.animating = demand.animating || g_scriptContext->wantsFrame() ||
                           (g_layoutRoot && g_animations->active());
        if (Tab* tab = activeTab()) demand.animating = demand.animating || tabPlaysMedia(*tab);
        demand.nextDeadlineMs = g_scriptContext->nextTimerDeadlineMs();
    }
    if (!paused) addFramesDemand(demand);
    // A notice (site_panel.hpp) goes away on its own
    if (!g_notice.empty()) {
        double hideAt = now + std::chrono::duration<double, std::milli>(g_noticeUntil - std::chrono::steady_clock::now()).count();
        if (hideAt > now) demand.nextDeadlineMs = std::min(demand.nextDeadlineMs, hideAt + 1);
    }
    demand.nextDeadlineMs = std::min(demand.nextDeadlineMs, TabStrip::nextDeadlineMs());   // RELEASE-HOOK WP1: tab tooltip
    // Background pages that play, a tab's speaker going away (RELEASE-HOOK WP6)
    demand.nextDeadlineMs = std::min(demand.nextDeadlineMs, nextBackgroundStepMs());
    demand.nextDeadlineMs = std::min(demand.nextDeadlineMs, nextTabAudioCheckMs());
    double delay = delayUntilNextFrame(demand, now);
    // The chrome's carets blink on the clock (see g_cursorBlink), the page's
    // from its last edit
    const bool chromeCaret = g_addressFocused || g_searchFocused || g_findFocused || g_devTools.textInputFocused() ||
                             g_panelField != PanelField::NoField;
    if (chromeCaret) {
        Demand caret;
        caret.caretShown = true;
        delay = std::min(delay, delayUntilNextFrame(caret, now));
    }
    if (g_pageCaretShown) {
        Demand caret;
        caret.caretShown = true;
        caret.caretEpochMs = g_pageCaretEpochMs;
        delay = std::min(delay, delayUntilNextFrame(caret, now));
    }
    if (delay <= 0) NXRender::requestFrame();
    else NXRender::scheduleFrameIn(delay);
}

// Recovery mode quits cleanly on SIGTERM/SIGINT, so its temporary profile is
// deleted (NeolyxOS Rescue ends the browser this way). The handler only sets
// the flag and wakes the loop; a second signal ends the process as usual.
static std::atomic<bool> g_terminateRequested{false};

#ifndef _WIN32
static void terminate_signal_handler(int) {
    g_terminateRequested.store(true);
    NXRender::wake();   // a write() to the loop's eventfd
}

static void installTerminateHandlers() {
    NXRender::wake();   // makes the eventfd now, not inside the handler
    struct sigaction action{};
    action.sa_handler = terminate_signal_handler;
    action.sa_flags = SA_RESETHAND;
    sigemptyset(&action.sa_mask);
    for (int sig : {SIGTERM, SIGINT, SIGHUP}) sigaction(sig, &action, nullptr);
}
#endif

static void renderFrame() {
    if (g_terminateRequested.load()) {
        NXRender::requestQuit();
        return;
    }
    ScriptTurn::frameBegins();
    const double start = steadyMs();
    render();
    g_lastFrameMs = steadyMs() - start;
    scheduleNextFrame();
}

// ============================================================================
// SMART URL PARSING
// ============================================================================

// Typed text as a URL to load, or a search (Security::fixupUserInput):
// paths and "~/..." are local files (only the user can type those),
// "localhost:3000", IPv4 and "host:port/path" are http, domains are https
std::string parseSmartUrl(const std::string& input) {
    bool blank = std::all_of(input.begin(), input.end(), [](unsigned char c) { return c <= 0x20; });
    if (blank) return ZepraBrowser::UI::kStartPageUrl;
    std::string url = ZepraBrowser::Security::fixupUserInput(input, Zepra::Platform::getHomeDirectory());
    if (!url.empty()) return url;
    std::string query = input;
    while (!query.empty() && static_cast<unsigned char>(query.front()) <= 0x20) query.erase(query.begin());
    while (!query.empty() && static_cast<unsigned char>(query.back()) <= 0x20) query.pop_back();
    return getSearchUrl(query);
}

// ============================================================================
// EVENT HANDLERS
// ============================================================================

// The active tab's page goes to the background or is closed: it loses focus
// and gets visibilitychange while it is still in front (never paused there:
// the caller is halfway through leaving the tab)
static void hideActivePage() {
    NoScriptPause noPause;
    blurPagesOfTab(g_activeTabId);
    if (g_scriptContext) g_scriptContext->setVisible(false);
    hideFramesOfTab(g_activeTabId);
    hideRemotePage();
}

// Moves the active tab's page (DOM, CSS, layout, scripts) out of the globals into the tab
static void saveActiveTabState() {
    hideActivePage();
    // Changes the page has not been laid out for since
    const bool changed = g_layoutRoot && Zepra::WebCore::domMutationVersion() != g_layoutDomVersion;
    for (Tab& t : g_tabs) {
        if (t.id == g_activeTabId) {
            t.document = std::move(g_document);
            t.cssEngine = std::move(g_cssEngine);
            t.layoutRoot = std::move(g_layoutRoot);
            t.scriptContext = std::move(g_scriptContext);
            t.hasRenderedContent = true;
            t.changedInBackground = changed;
            t.leftAtMs = steadyMs();
            break;
        }
    }
}

// Opens a tab, makes it active and loads url in it
void openNewTab(const std::string& url, const NavigationPost* post, const std::string& initiator) {
    // A page may not open a tab on a URL it may not navigate to
    if (!initiator.empty() && !ZepraBrowser::Security::pageMayLoad(initiator, url,
                                                                  ZepraBrowser::Security::RequestKind::Navigation)) {
        std::cerr << "[Security] blocked a new tab for " << url << " from " << initiator << std::endl;
        return;
    }
    const std::string scheme = ZepraBrowser::Security::schemeOf(url);
    if (!initiator.empty() && (scheme == "mailto" || scheme == "tel" || scheme == "javascript")) {
        navigateFromPage(url, initiator, post);   // no tab: an external app, or script in the page
        return;
    }
    if (inPageProcess()) {
        ToBrowser::navigate(numberOfInitiator(initiator), ToBrowser::Where::NewTab, url, post, false);
        return;
    }
    saveActiveTabState();

    Tab tab;
    tab.id = g_nextTabId++;
    tab.title = "New Tab";
    tab.url = url;
    tab.isStart = (url == ZepraBrowser::UI::kStartPageUrl);
    int newId = tab.id;
    g_tabs.push_back(std::move(tab));
    g_activeTabId = newId;
    g_currentUrl = url;
    g_searchQuery = "";

    // Fresh state for new tab
    g_layoutRoot = nullptr;
    g_document = nullptr;
    g_cssEngine = nullptr;
    g_scriptContext = nullptr;
    g_focusedBox = nullptr;
    Zepra::WebCore::interactionState() = {};

    if (initiator.empty()) onNavigate(url, post);
    else navigateFromPage(url, initiator, post);
}

void onNewTab() {
    openNewTab(ZepraBrowser::UI::kStartPageUrl);
    // A new tab is for going somewhere: type the address right away
    closePanel();
    g_addressFocused = true;
    g_searchFocused = false;
    g_addressInput.clear();
}

// Closed tabs, the last closed newest (Ctrl+Shift+T)
static ZepraBrowser::SessionStore::ClosedTabs g_closedTabs;

static void rememberClosedTab(const Tab& tab, size_t index) {
    const std::string& url = tab.pendingLoad && !tab.pendingUrl.empty() ? tab.pendingUrl : tab.url;
    if (!ZepraBrowser::SessionStore::ClosedTabs::worthKeeping(url)) return;
    const Tab::Unloaded page = tab.unloaded ? *tab.unloaded : pageToReload(tab);
    ZepraBrowser::SessionStore::ClosedTab closed;
    closed.page = {url, tab.title, page.url == url ? page.scrollY : 0.0f};
    ZepraBrowser::PagesAround around = pagesAroundTab(tab);
    closed.back = std::move(around.back);
    closed.forward = std::move(around.forward);
    closed.index = index;
    closed.storageKey = Broker::storageKeyForUrl(url);
    closed.sessionStorage = storageBroker().saveSession(tab.id, closed.storageKey);
    g_closedTabs.push(std::move(closed));
}

/// A tab that loads `page` when it is selected, back where it was scrolled to
static Tab pendingTab(const ZepraBrowser::UserData::SessionPage& page) {
    Tab tab;
    tab.id = g_nextTabId++;
    tab.url = page.url;
    tab.title = page.title.empty() ? displayTitle("", page.url) : page.title;
    tab.isStart = false;
    tab.pendingLoad = true;
    tab.pendingUrl = page.url;
    tab.userActed = true;   // (how the user first came to that page is not known any more)
    tab.leftAtMs = steadyMs();
    Tab::Unloaded unloaded;
    unloaded.url = page.url;
    unloaded.scrollY = page.scrollY;
    tab.unloaded = std::move(unloaded);
    return tab;
}

static void forgetClosedSessions(const std::string& storageKey) { g_closedTabs.forgetSessionStorage(storageKey); }

static size_t closedTabCount() { return g_closedTabs.size(); }
static const ZepraBrowser::UserData::SessionPage& closedTabPage(size_t at) { return g_closedTabs.recent(at).page; }

static void reopenClosedTab() { reopenClosedTabAt(0); }

static void reopenClosedTabAt(size_t at) {
    auto closed = g_closedTabs.take(at);
    if (!closed) return;
    std::cout << "[Tab] Reopening " << closed->page.url << std::endl;
    Tab tab = pendingTab(closed->page);
    tab.backStack = std::move(closed->back);
    tab.forwardStack = std::move(closed->forward);
    const int id = tab.id;
    storageBroker().restoreSession(id, closed->storageKey, closed->sessionStorage);
    g_tabs.insert(g_tabs.begin() + static_cast<std::ptrdiff_t>(std::min(closed->index, g_tabs.size())), std::move(tab));
    onSelectTab(id);
}

void onCloseTab(int tabId) {
    // A page's dialog holds a script mid-call: no tab goes under it (the
    // click or shortcut that asked is replayed once it closes)
    if (jsDialogModalRunning()) return;
    if (afterPausedScript(tabId, [tabId] { onCloseTab(tabId); })) return;
    // The page may ask the user to stay (beforeunload) (RELEASE-HOOK WP5)
    if (tabId == g_activeTabId && !confirmLeavingPage()) return;
    pageAskingTabChanged(tabId, true);
    // Many pages save what they hold when they are hidden: as long as their
    // documents may store something
    if (tabId == g_activeTabId) {
        LeavingPages leaving;
        hideActivePage();
    }
    // What it still wanted to open or save then is dropped
    pageAskingTabChanged(tabId, true);
    std::erase_if(g_pendingNewTabs, [tabId](const PendingSubmission& s) { return s.tabId == tabId; });
    // The tab's layout boxes are destroyed below
    ZepraBrowser::g_lazyImageLoader.cancelTab(tabId);
    ZepraBrowser::g_lazyImageLoader.releaseTab(tabId);
    size_t closedIndex = 0;
    for (auto it = g_tabs.begin(); it != g_tabs.end(); ++it) {
        if (it->id == tabId) {
            if (it->loadCancel) it->loadCancel->store(true);   // its load is not wanted any more
            closedIndex = it - g_tabs.begin();
            rememberClosedTab(*it, closedIndex);
            if (tabId == g_activeTabId) dropPagesOfTab(tabId, g_document, g_cssEngine, g_layoutRoot, g_scriptContext);
            else dropPagesOfTab(tabId, it->document, it->cssEngine, it->layoutRoot, it->scriptContext);
            forgetFramesOfTab(tabId);
            dropRemotePage(*it);
            g_tabs.erase(it);
            dropTabMonitor(tabId);
            break;
        }
    }
    g_pageLoads.erase(tabId);
    g_pageResources.erase(tabId);
    revokeDocuments(tabId);
    storageBroker().dropTab(tabId);
    ZepraBrowser::HttpCache::setTabBypass(tabId, false);
    ZepraBrowser::Security::forgetTab(tabId);
    forgetRemoteTab(tabId);
    // The images only this tab showed are freed once no box shows them (released above)
    if (g_activeTabId != tabId) {
        trimImageTextures(true);
        return;
    }

    // The globals still hold the closed tab's page; nothing may save it back
    g_activeTabId = 0;
    if (g_tabs.empty()) {
        // Last tab closed — open a new start page tab instead of exiting
        onNewTab();
    } else {
        onSelectTab(g_tabs[std::min(closedIndex, g_tabs.size() - 1)].id);
    }
    trimImageTextures(true);
}

// A background tab's previous page, dropped when another takes its place
// before the tab is shown (a parked load, a deferred navigation): its
// picture-in-picture closes while the page still exists, then the scripts
// go first and the document they use last
static void dropBackgroundPage(Tab& tab) {
    dropRemotePage(tab);
    if (!tab.document && !tab.scriptContext && !tab.layoutRoot && !tab.cssEngine) return;
    ZepraBrowser::g_lazyImageLoader.cancelTab(tab.id);   // its boxes go below
    ZepraBrowser::g_lazyImageLoader.releaseTab(tab.id);
    revokeDocuments(tab.id);
    dropPagesOfTab(tab.id, tab.document, tab.cssEngine, tab.layoutRoot, tab.scriptContext);
    std::unique_ptr<DOMDocument> document = std::move(tab.document);
    auto cssEngine = std::move(tab.cssEngine);
    auto layoutRoot = std::move(tab.layoutRoot);
    std::unique_ptr<ScriptContext> scripts = std::move(tab.scriptContext);
    keepPictureInPicture();   // its media is no longer listed: its window closes
    tab.changedInBackground = false;
    scripts.reset();
    layoutRoot.reset();
    cssEngine.reset();
    document.reset();
}

void onSelectTab(int tabId) {
    if (tabId == g_activeTabId) return;  // Already on this tab
    // Never under a script stopped in a page's dialog: the page globals are its own
    if (jsDialogModalRunning()) return;
    g_contextMenu.hide();
    clearPageSelection();
    resetFindBar();
    // Focus belongs to the page and the start page being left
    g_searchFocused = false;
    g_focusedBox = nullptr;

    // Save current tab's DOM/CSS/Layout/script state and styled lines
    saveActiveTabState();

    // Switch to new tab
    int oldTabId = g_activeTabId;
    g_activeTabId = tabId;
    
    // A page that loaded while the tab was in the background: shown from
    // the bytes it already has, through the load completion (next frame)
    for (Tab& tab : g_tabs) {
        if (tab.id != tabId || !tab.parked) continue;
        std::shared_ptr<PageLoadResult> parked = std::move(tab.parked);
        dropBackgroundPage(tab);   // the page the parked one replaces
        if (parked->error.empty()) startRemotePage(tab, parked->url);
        g_scriptContext = nullptr;
        g_layoutRoot = nullptr;
        g_document = nullptr;
        g_cssEngine = nullptr;
        g_focusedBox = nullptr;
        Zepra::WebCore::interactionState() = {};
        g_currentUrl = parked->url;
        g_pageTitle = tab.title;
        g_displayUrl = getDisplayUrl(parked->url);
        g_addressInput = g_displayUrl;
        g_addressFocused = false;
        g_isLoading = true;   // until the next frame commits it
        g_asyncLoadPending = true;
        parked->replayed = true;
        if (parked->timing.responseEnd > 0) parked->timing.shift(steadyMs() - parked->timing.responseEnd);
        parked->navigationId = tab.navigationId;
        {
            std::lock_guard<std::mutex> lock(g_loadMutex);
            g_loadResults.push_back(std::move(*parked));
        }
        g_asyncLoadComplete = true;
        NXRender::wake();
        return;
    }

    // Check if tab has pending load (background tab that wasn't loaded yet)
    for (Tab& tab : g_tabs) {
        if (tab.id == tabId && tab.pendingLoad && !tab.pendingUrl.empty()) {
            std::cout << "[Tab] Triggering deferred load for tab " << tabId 
                      << ": " << tab.pendingUrl << std::endl;
            tab.pendingLoad = false;
            // Nothing of the previous page stays live while this one loads
            dropBackgroundPage(tab);
            g_scriptContext = nullptr;
            g_layoutRoot = nullptr;
            g_document = nullptr;
            g_cssEngine = nullptr;
            Zepra::WebCore::interactionState() = {};
            g_currentUrl = tab.pendingUrl;
            std::string url = tab.pendingUrl;
            const std::string initiator = std::move(tab.pendingInitiator);
            tab.pendingUrl.clear();
            tab.pendingInitiator.clear();
            // A page's navigation stays the page's (cookies, Referer, the
            // download question); the user's own goes as typed
            if (!initiator.empty()) navigateFromPage(url, initiator);
            else onNavigate(url);
            return; // Navigation will handle the rest
        }
    }
    
    // Restore URL, title, and DOM/CSS/Layout from the target tab
    for (Tab& tab : g_tabs) {
        if (tab.id == tabId) {
            g_currentUrl = shownUrl(tab);
            g_pageTitle = tab.title;
            g_isLoading = tab.isLoading;
            // The address bar too: what was typed there belongs to the other tab
            g_displayUrl = getDisplayUrl(g_currentUrl);
            g_addressInput = g_displayUrl;
            g_addressFocused = false;
            
            // Restore per-tab DOM, CSS engine and scripts; hover/focus belong to the old page
            Zepra::WebCore::interactionState() = {};
            g_scriptContext = std::move(tab.scriptContext);
            if (tab.document) {
                g_document = std::move(tab.document);
                g_cssEngine = std::move(tab.cssEngine);
                g_layoutRoot = std::move(tab.layoutRoot);
                g_layoutDomVersion = Zepra::WebCore::domMutationVersion();
                // Changed since its last layout: the next frame does it over
                if (std::exchange(tab.changedInBackground, false)) Zepra::WebCore::noteDomMutation();
            } else {
                g_document = nullptr;
                g_cssEngine = nullptr;
                g_layoutRoot = nullptr;
            }
            break;
        }
    }
    // If layout was restored from per-tab state, just re-layout it at current width
    if (g_layoutRoot) {
        g_focusedBox = nullptr;
        layoutPage();
        std::cout << "[Tab] Switched to tab " << tabId << " (restored DOM layout)" << std::endl;
        return;
    }
    
    if (frontPageIsElsewhere()) return;

    // A tab without a page (its load failed) loads its address again; one
    // whose document waits for its style sheets shows when they are in
    g_focusedBox = nullptr;
    if (!g_currentUrl.empty() && !g_isLoading && !g_pageLoads.count(tabId)) onNavigate(g_currentUrl);
}

// Reopens a saved session's tabs after the active one; each loads when it
// is selected, with its Back/Forward pages and scroll position. A start page
// the user has not used (the one that offered the session) makes way for
// them; any other page (a URL given at start) stays in front.
static void restoreSessionTabs(const ZepraBrowser::UserData::Session& session) {
    if (session.tabs.empty()) return;
    auto at = std::find_if(g_tabs.begin(), g_tabs.end(), [](const Tab& t) { return t.id == g_activeTabId; });
    if (at != g_tabs.end()) ++at;
    std::vector<int> ids;
    std::vector<Tab> restored;
    for (const auto& saved : session.tabs) {
        Tab tab = pendingTab({saved.url, saved.title, saved.scrollY});
        tab.pinned = saved.pinned;
        tab.backStack = saved.back;
        tab.forwardStack = saved.forward;
        ids.push_back(tab.id);
        restored.push_back(std::move(tab));
    }
    g_tabs.insert(at, std::make_move_iterator(restored.begin()), std::make_move_iterator(restored.end()));
    int startTab = 0;
    if (Tab* current = activeTab(); current && current->isStart && current->backStack.empty() &&
                                    current->forwardStack.empty()) {
        startTab = current->id;
    }
    std::cout << "[Session] Restored " << ids.size() << " tabs" << std::endl;
    if (!startTab) return;
    onSelectTab(ids[std::min(session.activeIndex, ids.size() - 1)]);
    onCloseTab(startTab);
}

// zepra://restore-session: the tabs the start page offered
static void restoreOfferedSession() {
    ZepraBrowser::UserData::Session offer = std::move(g_restoreOffer);
    g_restoreOffer = {};
    g_restoreOfferAfterCrash = false;
    std::error_code ec;
    std::filesystem::remove(sessionRestorePath(), ec);
    restoreSessionTabs(offer);
    saveSession(false, true);
}

// A new navigation in `tab`: the one under way (if any) is cancelled, and
// its result will not match the new id
// Set by reload() for the navigation it starts (see beginTabNavigation)
static bool g_reloadKeepsScroll = false;
static bool g_reloadBypassesCache = false;

static uint64_t beginTabNavigation(Tab& tab) {
    // A hard reload skips the HTTP cache until the tab goes somewhere else
    ZepraBrowser::HttpCache::setTabBypass(tab.id, g_reloadBypassesCache);
    tab.keepScrollOnCommit = g_reloadKeepsScroll;
    dropComingPage(tab);
    if (tab.loadCancel) tab.loadCancel->store(true);
    tab.loadCancel = std::make_shared<std::atomic<bool>>(false);
    return ++tab.navigationId;
}

static void navigateTab(std::string url, const NavigationPost* post, const std::string& asker);

/// The Navigation Timing of a document asked for at `asked`, fetched from
/// `started` on and answered by now
static Zepra::WebCore::NavigationTiming timingOfDocument(double asked, double started, bool reload, const HttpResponse& resp) {
    Zepra::WebCore::NavigationTiming t;
    const auto& wire = resp.details.timings;
    const double ended = steadyMs();
    t.navigationStart = asked;
    t.reload = reload;
    t.status = resp.statusCode;
    t.transferSize = resp.details.transferredBytes;
    t.bodySize = resp.data.size();
    t.responseEnd = ended;
    const auto step = [&](double from, double ms) { return std::min(ended, from + std::max(0.0, ms)); };
    // Steps that needed no work (a kept-alive connection) take no time where they would have been
    t.fetchStart = step(started, wire.known ? wire.redirect : 0);
    t.domainLookupStart = t.fetchStart;
    t.domainLookupEnd = step(t.domainLookupStart, wire.dns);
    t.connectStart = t.domainLookupEnd;
    t.connectEnd = step(step(t.connectStart, wire.connect), wire.tls);
    if (wire.tls >= 0) t.secureConnectionStart = step(t.connectStart, wire.connect);
    t.requestStart = t.connectEnd;
    t.responseStart = wire.known ? step(step(t.requestStart, wire.send), wire.wait) : ended;
    return t;
}

// Fetches the document of a navigation on the navigation pool; the result
// goes to g_loadResults for tab `tabId` (the frame loop shows or parks it)
static void startDocumentFetch(const std::string& url, int tabId, std::optional<NavigationPost> postData,
                               const std::string& initiator, uint64_t navigationId,
                               std::shared_ptr<std::atomic<bool>> cancelled, bool revalidateDocument) {
    navigationPool().post(ZepraBrowser::FetchPool::hostOf(url), ZepraBrowser::FetchPool::Priority::High,
                          [url, tabId, postData = std::move(postData), initiator, navigationId, cancelled, revalidateDocument,
                           asked = steadyMs(), reload = g_reloadKeepsScroll || g_reloadBypassesCache]() mutable {
        // Stopped, or another navigation started, before it began
        if (cancelled && cancelled->load()) return;
        HttpResponse resp;
        HttpRequestOptions options;
        options.kind = Zepra::WebCore::ResourceKind::Document;
        options.tabId = tabId;
        options.requester = initiator.empty() ? ZepraBrowser::Broker::Requester::User   // or a page of the browser's
                                              : ZepraBrowser::Broker::Requester::Site;
        options.initiator = initiator;
        if (postData) {
            options.method = "POST";
            options.body = std::move(postData->body);
            options.headers.emplace_back("Content-Type", postData->contentType);
        } else if (revalidateDocument) {
        }
        const double started = steadyMs();
        if (refusedAddress(url)) resp.success = true;   // (the tab says so: showSiteDocument)
        else resp = httpRequest(url, options);
        const auto timing = timingOfDocument(asked, started, reload, resp);
        
        // Prepare data
        std::string pendingTitle;
        std::string pendingContent;
        std::string pendingError;
        // Any HTTP answer is a page to show: a 404, a 429 or a 500 carries
        // the site's own error page (Google's /sorry, php.net's 404 lookup),
        // which browsers render. Only a failed connection is an error.
        bool success = resp.success || (resp.error.empty() && resp.statusCode > 0);
        // Stopped, or another navigation started meanwhile: nobody wants it
        if (cancelled && cancelled->load()) return;

        if (success) {
            // (a page in a process of its own says its title itself: the browser reads nothing of a site's)
            if (!isolating() || documentSourceOf(url) != DocumentSource::Site) pendingTitle = extractTitle(resp.data);
            pendingContent = std::move(resp.data);
            if (pendingTitle.empty()) {
                // No <title>: name the tab after the file, not a cut-off URL
                std::string path = url.substr(0, url.find_first_of("?#"));
                size_t slash = path.find_last_of('/');
                size_t schemeEnd = path.find("://");
                if (slash != std::string::npos && slash + 1 < path.size() &&
                    (schemeEnd == std::string::npos || slash > schemeEnd + 2)) {
                    pendingTitle = path.substr(slash + 1);
                } else {
                    pendingTitle = getDisplayUrl(url);
                }
            }
        } else {
            pendingError = resp.error.empty() ? std::string("The page could not be loaded") : resp.error;
        }
        
        // Store results atomically
        {
            std::lock_guard<std::mutex> lock(g_loadMutex);
            PageLoadResult result;
            result.tabId = tabId;
            result.navigationId = navigationId;
            result.url = url;
            if (resp.finalUrl != url) result.finalUrl = resp.finalUrl;
            result.title = std::move(pendingTitle);
            result.content = std::move(pendingContent);
            result.error = std::move(pendingError);
            result.policies = ZepraBrowser::FramePolicy::policiesOf(resp.headers);
            for (const auto& [name, value] : resp.headers)
                if (strcasecmp(name.c_str(), "Content-Security-Policy") == 0) result.policyHeaders.push_back(value);
            result.referrer = documentReferrer(resp);
            result.timing = timing;
            {
                using NK = Zepra::Networking::NetErrorKind;
                using EK = ZepraBrowser::Security::ErrorKind;
                switch (resp.errorKind) {
                    case NK::Dns: result.errorKind = EK::Dns; break;
                    case NK::Connect: result.errorKind = EK::Connect; break;
                    case NK::Timeout: result.errorKind = EK::Timeout; break;
                    case NK::Tls: result.errorKind = EK::Tls; break;
                    case NK::Certificate: result.errorKind = EK::Certificate; break;
                    default: result.errorKind = resp.blocked ? EK::Blocked : EK::Other; break;
                }
            }
            if (success && !postData) {
                std::string disposition;
                for (const auto& [name, value] : resp.headers) {
                    if (strcasecmp(name.c_str(), "Content-Disposition") == 0) disposition = value;
                }
                std::string dispLower = disposition;
                for (auto& ch : dispLower) ch = (char)std::tolower((unsigned char)ch);
                bool attachment = dispLower.find("attachment") != std::string::npos;
                if (!attachment && ZepraBrowser::Media::isPlayableMedia(url, resp.contentType)) {
                    result.mimeType = resp.contentType;   // a video or audio file: Zepra's player shows it
                } else if (ZepraBrowser::Downloads::isDownloadResponse(resp.contentType, disposition)) {
                    result.download = true;
                    result.mimeType = resp.contentType;
                    result.contentDisposition = disposition;
                }
            }
            g_loadResults.push_back(std::move(result));
        }
        
        // Signal completion
        g_asyncLoadComplete = true;
        NXRender::wake();
    });
}


// A navigation: typed text, bookmarks, history and the toolbar (no
// initiator), or the browser acting for a page (`initiator`). Pages' own
// links, forms and scripts go through navigateFromPage.
void onNavigate(const std::string& input, const NavigationPost* post, const std::string& initiator) {
    navigateTab(parseSmartUrl(input), post, initiator);
}

// The start page with the user's data: Favorites (bookmarks), Frequently
// Visited (history) and the link that reopens the last session
static std::string buildStartPage(std::string html) {
    namespace SS = ZepraBrowser::SessionStore;
    SS::StartPageData data;
    if (g_settings.showFavorites) data.favorites = SS::favoriteTiles(g_bookmarks.all());
    if (g_settings.recordHistory && g_settings.showFrequent) data.frequent = SS::frequentTiles(g_history.all(), 8, data.favorites);
    data.restoreTabs = g_restoreOffer.tabs.size();
    data.afterCrash = g_restoreOfferAfterCrash;
    data.restoreUrl = kRestoreSessionUrl;
    const std::string iconDir = ZepraBrowser::UserData::profileDir() + "/favicons/";
    html = SS::injectStartPage(std::move(html), data, [&iconDir](const std::string& host) {
        if (isolating()) return false;   // (sites made them: not decoded here)
        std::error_code ec;
        return std::filesystem::is_regular_file(iconDir + FI::diskFileName(host), ec);
    });
    html = ZepraBrowser::Appearance::customizeStartPage(std::move(html), startLook());
    // NeolyxOS Rescue: what this session is and where help is (RELEASE-HOOK recovery)
    if (ZepraBrowser::Recovery::active()) html = ZepraBrowser::Recovery::injectBanner(std::move(html));
    return html;
}

// Loads `url` in the active tab. `initiator` is the page that asked (empty:
// the user): it sends the Referer/Origin and decides the SameSite cookies.
/// Notes for unloadIdleTabs() whether the page of a navigation that starts now
/// is the answer to something the user did. The page takes it along when it
/// comes (PageLoad): the load may be stopped, or turn out to be a download.
static void noteWhoActs(Tab& tab, const std::string& url, const NavigationPost* post, const std::string& initiator) {
    using ZepraBrowser::Security::withoutFragment;
    const bool pageShown = g_document || tabHasPage(tab);
    if (!initiator.empty()) {
        tab.nextUserActed = !pageShown || tab.userActed || tab.pageTookTyping || ZepraBrowser::UA::hasBeenActive(tab.id) ||
                            Zepra::WebCore::hasUnsavedInput(g_document.get());
    } else if (g_sessionHistoryNavigation) {
        tab.nextUserActed = true;   // (how the user first came to that page is not known any more)
    } else if (!pageShown) {
        tab.nextUserActed = tab.userActed;   // an unloaded or reopened tab comes back
    } else {
        tab.nextUserActed = false;   // the user asks for an address: from there on
    }
    const std::string to = withoutFragment(url);
    const bool toOwnAddress = to == withoutFragment(g_currentUrl) || to == withoutFragment(tab.loadedFrom);
    tab.nextFromPost = post && ZepraBrowser::TabUnload::answersUser({tab.nextUserActed || !pageShown, toOwnAddress});
}

static void navigateTab(std::string url, const NavigationPost* post, const std::string& asker) {
    if (inPageProcess()) {
        ToBrowser::navigate(numberOfInitiator(asker), ToBrowser::Where::Here, url, post, g_navigationReplaces);
        return;
    }
    if (auto page = g_pageFrames.find(g_activeTabId); page != g_pageFrames.end()) {
        page->second.nextPolicies.clear();
        page->second.nextReferrer.clear();
        page->second.nextTiming = {};
    }
    if (scriptPausedIn(g_activeTabId)) {
        std::optional<NavigationPost> posted;
        if (post) posted = *post;
        afterPausedScript(g_activeTabId, [url, posted, asker, replaces = g_navigationReplaces] {
            g_navigationReplaces = replaces;
            navigateTab(url, posted ? &*posted : nullptr, asker);
            g_navigationReplaces = false;
        });
        return;
    }
    // The browser's own pages act for the user (see pageInitiator)
    const std::string initiator = asker.rfind("zepra:", 0) == 0 ? std::string() : asker;
    // The page may ask the user to stay (beforeunload); Back, Forward and
    // reload asked before they changed the history (RELEASE-HOOK WP5)
    if (!g_sessionHistoryNavigation && !confirmLeavingPage()) return;
    // A download this navigation turns into needs a gesture when a page started it
    const bool gestureless = !g_navigationByUser && downloadNeedsConsent(initiator);
    const bool mayNotDownload = !initiator.empty() && sandboxOf(g_activeTabId).limits.downloads;
    if (Tab* t = activeTab()) {
        t->navigationGestureless = gestureless;
        t->navigationMayNotDownload = mayNotDownload;
    }
    g_contextMenu.hide();
    clearPageSelection();
    resetFindBar();

    if (url == kRestoreSessionUrl) {
        restoreOfferedSession();
        return;
    }

    // The account service sends the sign-in tab back here
    if (ZepraBrowser::Account::isCallbackUrl(url)) {
        if (handleAccountCallback(url)) onNavigate("zepra://start");
        return;
    }

    // Links on the browser's own pages that change a setting (What's New)
    if (handleSettingsLink(url, g_currentUrl)) {
        g_leftSidebarVisible = true;
        openPanel(SidebarPanel::Settings);
        return;
    }
    // The Extensions page's buttons, then the page itself. Only that page's
    // own links act; an action address from anywhere else just opens it.
    if (url.rfind(ZepraBrowser::Packs::kPageUrl, 0) == 0) {
        const bool fromPage = !initiator.empty();   // a web page asked
        if (!fromPage && handlePackAction(url, g_currentUrl)) return;
        url = ZepraBrowser::Recovery::extensionsAllowed() ? ZepraBrowser::Packs::kPageUrl : ZepraBrowser::UI::kStartPageUrl;
    }
    // What's New is a local HTML page
    if (url == kWhatsNewUrl) url = whatsNewFileUrl();
    // Userinfo is never sent from the address bar (and pages' links lose it)
    if (ZepraBrowser::Security::hasUserinfo(url)) url = ZepraBrowser::Security::withoutUserinfo(url);
    
    // The browser's own pages open as panels
    {
        static const std::pair<const char*, SidebarPanel> panelUrls[] = {
            {"zepra://settings", SidebarPanel::Settings}, {"zepra://history", SidebarPanel::History},
            {"zepra://bookmarks", SidebarPanel::Bookmarks}, {"zepra://downloads", SidebarPanel::Downloads},
            {"zepra://help", SidebarPanel::Help}, {"zepra://account", SidebarPanel::Account},
            {"zepra://customize", SidebarPanel::Customize},
        };
        for (const auto& [panelUrl, panel] : panelUrls) {
            if (url == panelUrl) {
                if (panel != SidebarPanel::Customize) g_leftSidebarVisible = true;   // (its Focus layout hides the sidebar)
                openPanel(panel);
                return;
            }
        }
    }
    // A link to a file (.zip, .iso, ...) is downloaded, not loaded as a page
    // (media Zepra can play opens in its player instead)
    if (!post && (url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0) &&
        ZepraBrowser::Downloads::hasDownloadExtension(url) && !ZepraBrowser::Media::isPlayableMedia(url, "")) {
        if (mayNotDownload) {
            logToTab(g_activeTabId, "error", "A sandboxed page may not download " + url);
            return;
        }
        // A page's script, meta refresh or timer: the user allows it first (RELEASE-HOOK WP5)
        if (gestureless) {
            DownloadRequest request;
            request.tabId = g_activeTabId;
            request.url = url;
            request.pageUrl = initiator;
            askToDownload(std::move(request));
            return;
        }
        startDownload(url);
        return;
    }

    // Handle internal URLs
    bool isInternal = (url.find("zepra://") == 0);
    
    if (isInternal) {
        if (Tab* t = activeTab()) {
            noteWhoActs(*t, url, post, initiator);
            noteNavigation(*t, url);
            beginTabNavigation(*t);   // a load still under way in the tab is dropped
            dropRemotePage(*t);
            t->showingErrorPage = false;
            t->securityState = ZepraBrowser::Security::NoState;
            ZepraBrowser::Security::setTabPage(t->id, url);
        }
        g_currentUrl = url;
        g_displayUrl = "";
        g_pageContent = "";
        const bool extensionsPage = url == ZepraBrowser::Packs::kPageUrl;
        const char* title = extensionsPage ? "Extensions" : "New Tab";
        g_pageTitle = title;
        g_isLoading = false;
        g_loadError = "";
        
        // Update tab state synchronously for internal URLs
        for (Tab& tab : g_tabs) {
            if (tab.id == g_activeTabId) {
                tab.url = url;
                tab.isStart = !extensionsPage;
                tab.title = title;
                navigationAccepted(tab);
            }
        }
        
#ifdef USE_WEBCORE
        if (extensionsPage) {
            const std::string html = buildExtensionsPage();
            g_pageContent = html;
            parseWithWebCore(html, DocumentSource::BrowserPage);
        }
        if (url == ZepraBrowser::UI::kStartPageUrl) {
            std::string source;
            std::string startHtml = buildStartPage(ZepraBrowser::UI::loadStartPageHTML(RESOURCE_PATH, &source));
            g_pageContent = startHtml;
            parseWithWebCore(startHtml, DocumentSource::BrowserPage);
            std::cout << "[Browser] Start page DOM built from " << source << std::endl;
        }
#endif
    } else {
        // Async load for external URLs
        // Normalize (auto-add index.html for directories) synchronously
        url = normalizeUrl(url);
        uint64_t navigationId = 0;
        std::shared_ptr<std::atomic<bool>> cancelled;
        if (Tab* t = activeTab()) {
            noteWhoActs(*t, url, post, initiator);
            noteNavigation(*t, url);
            navigationId = beginTabNavigation(*t);
            cancelled = t->loadCancel;
            startRemotePage(*t, url);
        }
        
        g_isLoading = true;
        g_loadError = "";
        g_asyncLoadPending = true;
        for (Tab& tab : g_tabs) {
            if (tab.id == g_activeTabId) tab.clearNetworkLog();   // the Network panel shows one page
        }
        
        std::cout << "[Browser] Loading (async): " << (post ? "POST " : "") << url << std::endl;
        ZepraBrowser::LoadTrace::beginNavigation(url);
        
        // Update tab state to show loading
        for (Tab& tab : g_tabs) {
            if (tab.id == g_activeTabId) {
                tab.url = url;
                tab.isStart = false;
                tab.isLoading = true;
                tab.title = "Loading...";
            }
        }
        
        // Spawn background thread; the result goes to the tab that asked for it
        std::optional<NavigationPost> postData;
        if (post) postData = *post;
        // A normal reload asks the server whether the document changed (its
        // subresources may still come from the cache); a hard reload skips
        // the cache for everything (see beginTabNavigation)
        startDocumentFetch(url, g_activeTabId, postData, initiator, navigationId, cancelled, g_reloadKeepsScroll);
    }
}

int openBackgroundTab(const std::string& rawUrl, const std::string& initiator, int afterTabId) {
    namespace Sec = ZepraBrowser::Security;
    std::string url = rawUrl;
    if (url.empty()) return 0;
    // A page may only open what it may navigate to; mailto:, tel: and
    // javascript: open no tab (another app, or script in the page)
    if (!initiator.empty() && !Sec::pageMayLoad(initiator, url, Sec::RequestKind::Navigation)) {
        std::cerr << "[Security] blocked a background tab for " << url << " from " << initiator << std::endl;
        return 0;
    }
    const std::string scheme = Sec::schemeOf(url);
    if (scheme == "mailto" || scheme == "tel" || scheme == "javascript") {
        if (!initiator.empty()) navigateFromPage(url, initiator);
        return 0;
    }
    if (inPageProcess()) {
        ToBrowser::navigate(numberOfInitiator(initiator), ToBrowser::Where::BackgroundTab, url, nullptr, false);
        return 0;
    }
    if (Sec::hasUserinfo(url)) url = Sec::withoutUserinfo(url);

    Tab tab;
    tab.id = g_nextTabId++;
    tab.isStart = false;
    tab.leftAtMs = steadyMs();
    tab.userActed = tab.nextUserActed = !initiator.empty();   // (what the user did in the page that opened it counts)
    const bool web = scheme == "http" || scheme == "https";
    if (web && ZepraBrowser::Downloads::hasDownloadExtension(url) && !ZepraBrowser::Media::isPlayableMedia(url, "")) {
        startDownload(url);   // a file: no tab to show it in
        return 0;
    }
    if (web) {
        // Fetched now, shown from the parked result when selected
        url = normalizeUrl(url);
        tab.url = url;
        tab.title = "Loading...";
        tab.isLoading = true;
        uint64_t navigationId = beginTabNavigation(tab);
        startDocumentFetch(url, tab.id, std::nullopt, initiator, navigationId, tab.loadCancel, false);
    } else {
        // The browser's own pages, files and downloads: when selected
        tab.url = url;
        tab.title = displayTitle("", url);
        tab.pendingLoad = true;
        tab.pendingUrl = url;
        tab.pendingInitiator = initiator;
    }
    const int id = tab.id;
    auto at = g_tabs.end();
    if (afterTabId) {
        at = std::find_if(g_tabs.begin(), g_tabs.end(), [afterTabId](const Tab& t) { return t.id == afterTabId; });
        if (at != g_tabs.end()) ++at;
    }
    g_tabs.insert(at, std::move(tab));
    return id;
}

// ============================================================================
// PAGE-INITIATED NAVIGATION
// ============================================================================

// The document's base URL: its first <base href>, resolved against the page
// URL (a blank or srcdoc frame's: the base URL of the page that made it)
static std::string documentBaseUrl() {
    const std::string own = pageFallbackBase();
#ifdef USE_WEBCORE
    if (g_document) {
        for (DOMElement* base : g_document->getElementsByTagName("base")) {
            std::string href = base->getAttribute("href");
            if (href.empty()) continue;
            std::string resolved = ZepraBrowser::Security::resolveUrl(own, href);
            // A base may not point the page's links at a privileged scheme
            if (!resolved.empty() && !ZepraBrowser::Security::isPrivilegedScheme(resolved) &&
                ZepraBrowser::Security::schemeOf(resolved) != "javascript" &&
                ZepraBrowser::Security::schemeOf(resolved) != "data") {
                return resolved;
            }
            break;
        }
    }
#endif
    return own;
}

// Scrolls the active page to the element a #fragment names (an id, or an
// <a name>); "#" and "#top" go to the top. False when nothing matches.
static bool scrollToFragment(const std::string& fragment) {
#ifdef USE_WEBCORE
    if (fragment.empty() || strcasecmp(fragment.c_str(), "top") == 0) {
        setPageScrollY(0);
        return true;
    }
    if (!g_document || !g_layoutRoot) return false;
    DOMElement* target = g_document->getElementById(fragment);
    if (!target) {
        for (DOMElement* anchor : g_document->getElementsByTagName("a")) {
            if (anchor->getAttribute("name") == fragment) {
                target = anchor;
                break;
            }
        }
    }
    if (!target) return false;
    Zepra::WebCore::PageGeometry* geometry = geometryOfPage();
    Zepra::WebCore::ElementGeometry box = geometry->elementGeometry(target, false);
    if (!box.hasBox) return false;
    geometry->scrollTo(0, geometry->scrollY() + box.bounds().y);
    return true;
#else
    (void)fragment;
    return false;
#endif
}

// A javascript: URL from a link or location: its code runs in the page. Gives
// the string it ended with, if it did: the HTML of the page to show instead
// (a frame does; a tab's page stays)
static std::optional<std::string> runJavascriptUrl(const std::string& url, const std::string& initiator) {
#ifdef USE_WEBCORE
    if (!g_scriptContext || initiator != g_currentUrl) return std::nullopt;
    std::string code;
    const std::string raw = url.substr(url.find(':') + 1);
    for (size_t i = 0; i < raw.size(); ++i) {
        auto hex = [](char c) {
            return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
                                                  : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        };
        if (raw[i] == '%' && i + 2 < raw.size() && hex(raw[i + 1]) >= 0 && hex(raw[i + 2]) >= 0) {
            code += static_cast<char>(hex(raw[i + 1]) * 16 + hex(raw[i + 2]));
            i += 2;
        } else {
            code += raw[i];
        }
    }
    if (code.empty()) return std::nullopt;
    Zepra::WebCore::ScriptResult result = g_scriptContext->evaluate(code, "javascript:");
    if (result.success && result.returnedString) return std::move(result.value);
#else
    (void)url;
    (void)initiator;
#endif
    return std::nullopt;
}

void navigateFromPage(const std::string& absUrl, const std::string& initiator, const NavigationPost* post) {
    namespace Sec = ZepraBrowser::Security;
    const std::string scheme = Sec::schemeOf(absUrl);
    if (scheme.empty()) return;
    if (scheme == "javascript") {
        runJavascriptUrl(absUrl, initiator);
        return;
    }
    if (scheme == "mailto" || scheme == "tel") {
        // Another application opens it, once the user says so
        if (inPageProcess())
            ToBrowser::navigate(numberOfInitiator(initiator), ToBrowser::Where::OtherApp, absUrl, nullptr, false);
        else g_externalLinkPrompt = absUrl;
        return;
    }
    if (!Sec::pageMayLoad(initiator, absUrl, Sec::RequestKind::Navigation)) {
        std::cerr << "[Security] " << initiator << " may not navigate to " << absUrl << std::endl;
#ifdef USE_WEBCORE
        if (g_scriptContext && initiator == g_currentUrl) {
            logToTab(g_activeTabId, "error", "Not allowed to load local resource: " + absUrl);
        }
#endif
        return;
    }
    // A link to #fragment of the page itself scrolls; nothing loads. A new
    // tab (no document yet) still loads its page.
    bool pageShown = false;
#ifdef USE_WEBCORE
    pageShown = g_document != nullptr && !nextPageWaits(g_activeTabId);
#endif
    if (!post && pageShown && Sec::withoutFragment(absUrl) == Sec::withoutFragment(g_currentUrl) &&
        absUrl.find('#') != std::string::npos) {
        if (absUrl != g_currentUrl) {
            // An entry of the page's own. It comes before the scrolling: the
            // one that is left keeps how far the page was scrolled.
#ifdef USE_WEBCORE
            if (g_scriptContext) g_scriptContext->navigateToFragment(absUrl, g_navigationReplaces);
#endif
            if (Tab* tab = activeTab()) noteShownUrl(*tab, absUrl);
            g_currentUrl = absUrl;
#ifdef USE_WEBCORE
            documentUrlChanged();
#endif
            g_displayUrl = getDisplayUrl(absUrl);
            if (!g_addressFocused) g_addressInput = g_displayUrl;
        }
        scrollToFragment(Sec::fragmentOf(absUrl));
        return;
    }
    navigateTab(absUrl, post, initiator);
}

// The "open in another app" prompt for mailto:/tel: links (drawn over the page)
static void paintExternalLinkPrompt() {
    if (g_externalLinkPrompt.empty()) return;
    const float w = 440, h = 150;
    const float x = (g_width - w) / 2, y = (g_height - h) / 3;
    gfx::rect(0, 0, g_width, g_height, 0x000000, 0x66);
    gfx::rrect(x, y, w, h, 12, g_theme.bg_secondary);
    gfx::border(x, y, w, h, 1, g_theme.border);
    const std::string scheme = ZepraBrowser::Security::schemeOf(g_externalLinkPrompt);
    text(scheme == "tel" ? "Call this number with another app?" : "Open this email link in another app?",
         x + 20, y + 34, g_theme.text_primary, 14.0f);
    std::string target = g_externalLinkPrompt.substr(g_externalLinkPrompt.find(':') + 1);
    target = target.substr(0, target.find('?'));
    if (target.size() > 48) {
        size_t cut = 48;
        while (cut > 0 && (static_cast<unsigned char>(target[cut]) & 0xC0) == 0x80) --cut;
        target = target.substr(0, cut) + "...";
    }
    text(target, x + 20, y + 62, g_theme.text_secondary, 13.0f);
    const float bw = 96, bh = 32, by = y + h - bh - 18;
    const float openX = x + w - bw - 20, cancelX = openX - bw - 12;
    bool overCancel = hit(cancelX, by, bw, bh), overOpen = hit(openX, by, bw, bh);
    gfx::rrect(cancelX, by, bw, bh, 6, overCancel ? g_theme.bg_elevated : g_theme.bg_tertiary);
    text("Cancel", cancelX + 26, by + 21, g_theme.text_primary, 13.0f);
    gfx::rrect(openX, by, bw, bh, 6, g_theme.accent);
    text("Open", openX + 32, by + 21, 0xFFFFFF, 13.0f);
    if (overCancel || overOpen) g_uiHoverHand = true;
}

// A click while the prompt shows: Open hands the link to the desktop, anything else cancels
static bool handleExternalLinkPromptClick(float mx, float my) {
    if (g_externalLinkPrompt.empty()) return false;
    const float w = 440, h = 150;
    const float x = (g_width - w) / 2, y = (g_height - h) / 3;
    const float bw = 96, bh = 32, by = y + h - bh - 18, openX = x + w - bw - 20;
    if (mx >= openX && mx <= openX + bw && my >= by && my <= by + bh) openExternally(g_externalLinkPrompt);
    g_externalLinkPrompt.clear();
    return true;
}

// ============================================================================
// STOP AND PROGRESS
// ============================================================================

static Tab* tabById(int tabId) {
    for (Tab& tab : g_tabs) {
        if (tab.id == tabId) return &tab;
    }
    return nullptr;
}

void reload(bool bypassCache) {
    if (g_currentUrl.empty()) return;
    if (afterPausedScript(g_activeTabId, [bypassCache] { reload(bypassCache); })) return;
    if (!confirmLeavingPage()) return;   // RELEASE-HOOK WP5
    if (ZepraBrowser::Log::enabled(ZepraBrowser::Log::Net))
        std::cout << "[Browser] " << (bypassCache ? "hard reload: " : "reload: ") << g_currentUrl << std::endl;
    g_reloadKeepsScroll = !bypassCache;
    g_reloadBypassesCache = bypassCache;
    // The same history entry: nothing is pushed on the back stack
    const bool wasHistoryNavigation = g_sessionHistoryNavigation;
    g_sessionHistoryNavigation = true;
    const std::string url = g_currentUrl;
    onNavigate(url);
    g_sessionHistoryNavigation = wasHistoryNavigation;
    g_reloadKeepsScroll = false;
    g_reloadBypassesCache = false;
}

// Stops the active tab's load: a document still on its way is dropped and
// the page shown before stays (with its address and title); a document that
// arrived but waits for its style sheets is shown with the sheets it has
void stopLoading() {
    Tab* tab = activeTab();
    if (!tab) return;
    if (tab->isLoading) {
        if (tab->loadCancel) tab->loadCancel->store(true);
        dropComingPage(*tab);
        tab->navigationId++;   // a result that still arrives matches no navigation
        tab->isLoading = false;
        if (!tab->previousUrl.empty()) {
            tab->url = tab->previousUrl;
            tab->title = tab->previousTitle;
        }
        navigationDropped(*tab);
    } else {
        auto load = g_pageLoads.find(tab->id);
        if (load != g_pageLoads.end() && load->second.phase == PageLoad::Phase::Styles && !pageScriptPaused()) {
            commitPageLoad(tab->id, load->second);
        }
    }
    stopFrameLoads(tab->id);
    g_isLoading = false;
    g_asyncLoadPending = false;
    NXRender::requestFrame();
}

double loadProgress(int tabId) {
    const Tab* tab = tabById(tabId);
    if (!tab) return -1;
    if (tab->isLoading) return 0.15;   // waiting for the document
    // Only the tab in front moves its styles and scripts on (pumpPageLoad):
    // a background tab's half-done page is not loading, and spins nothing
    if (tabId != g_activeTabId) return -1;
    if (remotePageLoads(*tab)) return 0.6;
    auto load = g_pageLoads.find(tabId);
    if (load == g_pageLoads.end()) return -1;
    if (load->second.phase == PageLoad::Phase::Styles) {
        // Its render-blocking sheets are on their way
        auto res = g_pageResources.find(tabId);
        size_t pending = res != g_pageResources.end() && res->second.styles ? res->second.styles->pendingFetches() : 0;
        return 0.3 + 0.3 / (1.0 + (double)pending);
    }
    // Its scripts run as their sources arrive
    size_t scripts = tabId == g_activeTabId && g_scriptContext ? g_scriptContext->pendingScriptCount() : 0;
    return 0.6 + 0.35 / (1.0 + (double)scripts);
}

// Find LayoutBox at screen coordinates
static DOMElement* findElementAt(LayoutBox* box, float x, float y);

// Whether the point is inside the box as last placed on screen
static bool boxContains(const LayoutBox* box, float x, float y) {
    return x >= box->screenX && x < box->screenX + box->width &&
           y >= box->screenY && y < box->screenY + box->height;
}

LayoutBox* findBoxAt(LayoutBox* box, float x, float y) {
    return box ? const_cast<LayoutBox*>(ZepraBrowser::boxAtPoint(*box, x, y)) : nullptr;
}

void onSearch(const std::string& query) {
    // parseSmartUrl will handle converting plain text to search URL
    onNavigate(query);
}

static void dropPagePress() { g_pagePress = {}; }

#ifdef USE_WEBCORE
// Follows a link of the page in place (its href and target attributes)
static void followLinkTo(const std::string& href, const std::string& target, const NXRender::Modifiers& mods = {}) {
    if (nextPageWaits(frontTabId())) return;   // a link of the page that is over
    // The error page's own buttons (only on a page the browser generated)
    Tab* tab = activeTab();
    if (tab && tab->showingErrorPage) {
        if (href == ZepraBrowser::Security::kErrorRetryUrl) {
            reload(false);
            return;
        }
        if (href == ZepraBrowser::Security::kErrorBackUrl) {
            if (canGoBack()) goBack();
            else onNavigate(ZepraBrowser::UI::kStartPageUrl);
            return;
        }
    }

    // Resolved against the document's base URL (<base href>, else the page's)
    std::string targetUrl = resolveUrl(documentBaseUrl(), href);
    if (ZepraBrowser::Log::enabled(ZepraBrowser::Log::Net)) {
        std::cout << "[Browser] link " << targetUrl << " (target=" << target << ")" << std::endl;
    }
    if (targetUrl.empty()) return;   // nothing to go to (an href relative to about:blank)
    const std::string initiator = frameHasOpaqueOrigin() ? navigationInitiator(targetUrl) : g_currentUrl;
    const bool newTabKey = ZepraBrowser::Shortcuts::kMac ? mods.meta : mods.ctrl;
    if (g_frame || (!newTabKey && frameTargeted(g_activeTabId, target))) {
        // In a frame, or into one
        const bool newTab = newTabKey && ZepraBrowser::Security::schemeOf(targetUrl) != "javascript";
        followFrameLink(href, targetUrl, target, newTab, mods.shift);
        return;
    }
    const bool blank = newTabKey || strcasecmp(target.c_str(), "_blank") == 0;
    if (blank && ZepraBrowser::Security::schemeOf(targetUrl) != "javascript" && frameMayNotOpenTabs(g_activeTabId, targetUrl)) return;
    if (newTabKey && ZepraBrowser::Security::schemeOf(targetUrl) != "javascript") {
        if (mods.shift) openNewTab(targetUrl, nullptr, initiator);
        else openBackgroundTab(targetUrl, initiator, g_activeTabId);
    } else if (strcasecmp(target.c_str(), "_blank") == 0 &&
        ZepraBrowser::Security::schemeOf(targetUrl) != "javascript") {
        openNewTab(targetUrl, nullptr, initiator);
    } else {
        navigateFromPage(targetUrl, initiator);
    }
}

/// A link the user clicked: its file is saved when it has a download
/// attribute that counts, else it is followed
static void followClickedLink(const std::string& href, const std::string& target, const std::optional<std::string>& download,
                              const NXRender::Modifiers& mods) {
    if (download && !nextPageWaits(frontTabId())) {
        const std::string url = resolveUrl(documentBaseUrl(), href);
        if (!url.empty() && saveLinkedFile(g_activeTabId, frontTabId(), url, *download, false)) return;
    }
    followLinkTo(href, target, mods);
}

// Follows the link under (mx, my) when the press at (pressX, pressY) was on
// that same link; true when one was followed. With Ctrl (Cmd on macOS) held
// the link opens in a background tab, with Shift too in a foreground tab.
// Points are window pixels as the page in place is painted (see windowPoint).
bool followLinkAt(float mx, float my, float pressX, float pressY, const NXRender::Modifiers& mods = {}) {
    // Last painted is on top (fixed headers and overlays paint last)
    for (auto it = g_linkHitBoxes.rbegin(); it != g_linkHitBoxes.rend(); ++it) {
        const auto& linkBox = *it;
        auto inside = [&](float x, float y) {
            return x >= linkBox.x && x <= linkBox.x + linkBox.w && y >= linkBox.y && y <= linkBox.y + linkBox.h;
        };
        if (!inside(mx, my) || !inside(pressX, pressY)) continue;

        followLinkTo(linkBox.href, linkBox.target, mods);
        return true;
    }
    return false;
}

/// The link of the page in place painted on top at (mx, my), resolved; empty when none
static std::string linkUrlAt(float mx, float my) {
    if (nextPageWaits(frontTabId())) return {};
    for (auto it = g_linkHitBoxes.rbegin(); it != g_linkHitBoxes.rend(); ++it) {
        if (mx >= it->x && mx <= it->x + it->w && my >= it->y && my <= it->y + it->h) {
            return resolveUrl(documentBaseUrl(), it->href);
        }
    }
    return {};
}

/// The link under a point of the window, on the tab's page or in a frame.
/// `initiator`: the page it is on
static std::string linkUnderPointer(float mx, float my, std::string* initiator = nullptr) {
    const PagePoint at = pagePointAt(g_pageView.toPageX(mx), g_pageView.toPageY(my));
    PageScope page(at.pageId);
    if (!page) return {};
    if (initiator) *initiator = pageInitiator();
    const NXRender::Point in = windowPoint(at, mx, my);
    return linkUrlAt(in.x, in.y);
}
#endif

/// The left button went down at a point of the window that no part of the browser took.
/// Here and below, `over`: the point is in the page's part of the window
static void pagePress(float mx, float my, bool over) {
    // === HTML BODY INPUT HANDLING ===
    g_addressFocused = false;
    g_searchFocused = false;
    g_focusedBox = nullptr;
    if (remotePress(mx, my, NXRender::MouseButton::Left, g_mouseModifiers)) return;

    // The page gets the press: focus moves to what was pressed (blur, focus,
    // change), then the click and its default action (a checkbox toggles, a
    // submit button submits). preventDefault() on the click keeps links from
    // navigating. Nodes a listener removes stay alive until the next
    // relayout, so the boxes below are safe.
    // In a frame the press is the frame's, and the frame has the focus.
    PagePoint at{0, g_pageView.toPageX(mx), g_pageView.toPageY(my)};
    if (over) {
        at = pagePointAt(at.x, at.y);
        moveFocusToPage(at.pageId);
        g_pressPage = at.pageId;
    }
    PageScope page(at.pageId);
    if (!page) return;
    const float px = at.x, py = at.y;
    const NXRender::Point inWindow = windowPoint(at, mx, my);
    if (over && g_layoutRoot && g_scriptContext) {
        DOMElement* target = findElementAt(g_layoutRoot.get(), px, py);
        bool pressed = false;
        notifyPageActivation(g_activeTabId);   // a trusted press (RELEASE-HOOK WP5)
        if (target) pressed = g_scriptContext->mouseDown(target, px - pageOriginX(), py - pageOriginY());
        else g_scriptContext->focusElement(nullptr);
        // A drop-down opens on the press (unless a listener canceled it)
        DOMElement* control = pressed ? Zepra::WebCore::focusableSelfOrAncestor(target) : nullptr;
        if (Zepra::WebCore::isSingleSelect(control)) {
            placeUnpaintedBoxes();
            openSelectPopup(control);
        }
        // A listener that read geometry after changing the DOM left a box
        // tree that was never painted: place it for the hit-tests below
        placeUnpaintedBoxes();
        syncPageFocus();
        placeCaretAt(px, py);
        // The click, and the link it may follow, wait for the release
        g_pagePress = {true, inWindow.x, inWindow.y};
    }

    // Check web content layout tree for inputs (HTML-rendered search box)
    if (over && g_layoutRoot) {
        LayoutBox* clicked = g_scriptContext ? g_focusedBox : findBoxAt(g_layoutRoot.get(), px, py);
        if (clicked && clicked->isInput) {
            g_focusedBox = clicked;
            // The HTML start page acts as the main search driver (zepra://start)
            if (g_currentUrl == "zepra://start" || g_currentUrl.empty()) {
                g_searchFocused = true;
            }
            std::cout << "[Browser] Focused input type=" << clicked->inputType << std::endl;
            return;
        }
    }
#ifdef USE_WEBCORE
    // Without page scripts a press on a link follows it right away
    if (!g_scriptContext) followLinkAt(inWindow.x, inWindow.y, inWindow.x, inWindow.y, g_mouseModifiers);
#endif
}

void handleClick(float mx, float my) {
    if (handleExternalLinkPromptClick(mx, my)) return;
    if (openFileConfirmClick(mx, my)) return;   // RELEASE-HOOK WP5

    // An open menu takes the press: its row runs on the release, and a
    // press anywhere else only closes it
    if (menuTakesPress(mx, my)) return;

    // ====== BROWSER UI: rail, panels, toolbar buttons, bookmarks bar ======
    g_panelField = PanelField::NoField;   // a field's own region focuses it again
    g_findFocused = false;
    if (handleChromeClick(mx, my)) return;
    if (panelOpen()) {
        // A click outside the panel closes it; on the page that is all it does
        closePanel();
        if (my > chromeBottom()) return;
    }

    // === UNIFIED TOP BAR CLICK HANDLING ===
    if (handleTopBarClick(mx, my)) {
        return;
    }

    pagePress(mx, my, my > chromeBottom());
}

// NXRender KeyCode
using NXRender::KeyCode;

static void syncBrowserTypedField(const std::string* buffer) {
    if (buffer && g_focusedBox && buffer == &g_focusedBox->text && g_focusedBox->domElement &&
        Zepra::WebCore::isTextControl(g_focusedBox->domElement)) {
        Zepra::WebCore::setFormControlValue(g_focusedBox->domElement, *buffer);
    }
}

#include "../UI/browser/browser_shortcuts.hpp"
#include "../UI/browser/browser_menus.hpp"
#include "../UI/browser/tab_media.hpp"
#include "../UI/browser/app_menu.hpp"
#include "../UI/browser/remote_tabs.hpp"

/// A field the browser types into itself (the start page's search box, a
/// field of a page without scripts): Enter, Backspace, Escape and text
static bool browserTypedFieldKey(NXRender::KeyCode key, const std::string& text, bool typing) {
    std::string* buffer = browserTypedBuffer();
    if (!buffer) return false;
    if (key == NXRender::KeyCode::Enter) {
        if (g_searchFocused) {
            std::string query = *buffer;
            g_searchFocused = false;
            if (query.find_first_not_of(" \t") != std::string::npos) onNavigate(query);
        } else {
            g_focusedBox = nullptr;   // a page field without scripts: done editing
        }
        return true;
    }
    if (key == NXRender::KeyCode::Escape) {
        g_searchFocused = false;
        buffer->clear();
        syncBrowserTypedField(buffer);
        return true;
    }
    if (key == NXRender::KeyCode::Backspace && typing) {
        if (!buffer->empty()) Zepra::WebCore::eraseLastCharacter(*buffer);
    } else if (typing && !text.empty()) {
        *buffer += text;
    } else if (typing && key == NXRender::KeyCode::Space) {
        *buffer += " ";
    } else {
        return false;
    }
    syncBrowserTypedField(buffer);
    return true;
}

/// A key for the page: true when a listener canceled it, or its focused element used it
static bool pageKey(NXRender::KeyCode key, const std::string& text, const NXRender::Modifiers& mods, bool typing, bool repeat) {
    // (the page, or the frame in it, that has the focus)
    PageScope page(focusedPageId());
    Zepra::WebCore::KeyResult result;
    if (!page || !g_scriptContext || !g_layoutRoot) {
        // a frame that shows nothing yet
    } else if (key == NXRender::KeyCode::Unknown) {
        // Text without a key (IME, characters outside ASCII)
        result.consumed = g_scriptContext->insertText(text);
    } else {
        // A key the user pressed activates the page, except Escape and bare modifiers (RELEASE-HOOK WP5)
        const bool modifierOnly = key == NXRender::KeyCode::Shift || key == NXRender::KeyCode::Ctrl ||
                                  key == NXRender::KeyCode::Alt || key == NXRender::KeyCode::Meta;
        if (!repeat && !modifierOnly && key != NXRender::KeyCode::Escape)
            notifyPageActivation(g_activeTabId);
        result = g_scriptContext->keyDown(ZepraBrowser::domKeyFor(key, text, mods, repeat), typing ? text : "");
    }
    if (result.canceled && typing && !text.empty()) {
        if (Tab* tab = tabById(frontTabId())) tab->pageTookTyping = true;
    }
    syncPageFocus();
    if (result.openPicker && g_scriptContext) openSelectPopup(g_scriptContext->focusedElement());
#ifdef USE_WEBCORE
    if (result.onLink) followClickedLink(result.linkHref, result.linkTarget, result.linkDownload, mods);
#endif
    return result.canceled || result.consumed;
}

// The keyboard, in this order: the open drop-down and prompts, the context
// menu, the find bar, the shortcuts pages cannot cancel, DevTools and panel
// fields, the page, the address bar (or a field the browser types into),
// the other shortcuts, and last scrolling.
void handleKeyPress(NXRender::KeyCode key, const std::string& text, bool ctrl, bool shift,
                    bool alt = false, bool meta = false, bool repeat = false) {
    using SC::Phase;
    const SC::Table& shortcuts = shortcutTable();
    const bool mac = shortcuts.mac();
    const bool primary = mac ? meta : ctrl;
    NXRender::Modifiers mods;
    mods.ctrl = ctrl; mods.shift = shift; mods.alt = alt; mods.meta = meta;
    // Text is typed only by unmodified or Shift-only keys (Option too on macOS)
    const bool typing = !ctrl && !meta && (!alt || mac);

    // The external-link prompt: Escape cancels, Enter opens
    if (!g_externalLinkPrompt.empty()) {
        if (key == NXRender::KeyCode::Enter) openExternally(g_externalLinkPrompt);
        if (key == NXRender::KeyCode::Enter || key == NXRender::KeyCode::Escape) g_externalLinkPrompt.clear();
        return;
    }
    // An open drop-down takes the keys: arrows move, Enter picks, Escape closes
    if (g_selectPopup.isOpen()) {
        std::string domKey = ZepraBrowser::domKeyFor(key, text, mods, repeat).key;
        if (alt && (domKey == "ArrowUp" || domKey == "ArrowDown")) domKey = "Enter";
        switch (g_selectPopup.key(domKey)) {
            case ZepraBrowser::SelectPopup::KeyAction::Pick: pickFromSelectPopup(); break;
            case ZepraBrowser::SelectPopup::KeyAction::Close: g_selectPopup.close(); break;
            default: break;
        }
        return;
    }
    // The open menu: arrows, Enter, Escape, letters (other keys close it and go on)
    if (browserMenuKey(key, text)) return;
    // "Open this downloaded program?": Enter opens, Escape cancels (RELEASE-HOOK WP5)
    if (openFileConfirmKey(key)) return;

    if (!g_addressFocused && findBarKey(key, text, primary || ctrl, shift, alt)) return;

    // Shortcuts a page cannot cancel: new/close/switch tab, address bar, full screen, quit
    if (shortcuts.dispatch(key, mods, repeat, Phase::PrePage)) return;

    // DevTools text fields (console input, Network filter) and the open panel's field
    if (g_devTools.onKey(key, text, primary, shift, devToolsPage())) return;
    if (!g_addressFocused && handlePanelKey(key, text, primary, shift)) return;
    if (!g_addressFocused && tabOverviewKey(key, primary || alt)) return;

    // Then the page, while nothing in the browser's own UI has focus:
    // keydown/keypress, then typing into its focused field. A key the page
    // canceled or its field used goes no further.
    if (!g_addressFocused && !g_searchFocused && !g_findFocused && g_panelField == PanelField::NoField &&
        !g_devTools.textInputFocused() && remoteKey(key, text, mods, repeat)) {
        return;
    }
    if (!g_addressFocused && !g_searchFocused && !g_findFocused && g_panelField == PanelField::NoField &&
        !g_devTools.textInputFocused() && g_scriptContext && g_layoutRoot) {
        if (pageKey(key, text, mods, typing, repeat)) return;
        // Tab goes to the next element that takes focus, here or in another frame
        if (key == NXRender::KeyCode::Tab && !ctrl && !alt && !meta && !pageScriptPaused()) {
            moveFocusByTab(shift);
            return;
        }
    }

    // The address bar, or a field the browser types into itself
    if (g_addressFocused) {
        if (addressBarKey(key, text, primary, shift, alt, ctrl, mac)) return;
    } else if (!pageScriptPaused() && browserTypedFieldKey(key, text, typing)) {
        return;
    }

    if (shortcuts.dispatch(key, mods, repeat, Phase::PostPage)) return;
    keyboardScroll(key, shift, primary, alt, ctrl, mac);
}

// ============================================================================
// WINDOW MANAGEMENT
// ============================================================================

// Legacy window/event functions removed (handled by NXRender Platform)

bool loadResources() {
    // Icons load on first use (svg())
    if (!nxfont::FontManager::instance().loadSystemFont(14)) {
        std::cerr << "[Error] Failed to load system font\n";
        return false;
    }
    
    // Create initial tab
    Tab initialTab;
    initialTab.id = 1;
    initialTab.title = "New Tab";
    initialTab.url = "zepra://start";
    initialTab.isStart = true;
    g_tabs.push_back(std::move(initialTab));
    g_activeTabId = 1;
    
    std::cout << "[Browser] Created initial tab" << std::endl;
    
    return true;
}

// Event Handler bridge (Correctly placed)
// extern removal

// The DOM element a press at the point lands on (screen coordinates)
static DOMElement* findElementAt(LayoutBox* box, float x, float y) {
    LayoutBox* hit = findBoxAt(box, x, y);
    return hit ? hit->domElement : nullptr;
}

// Records the hovered / pressed / focused elements and, when that changes a
// style the page actually uses (:hover, :active, :focus), restyles and
// rebuilds the box tree. The DOM, scripts and scroll position are kept.
static void setInteractionState(DOMElement* hovered, DOMElement* active, DOMElement* focused) {
    auto& state = Zepra::WebCore::interactionState();
    // Page scripts move focus themselves, so compare with the focus the
    // styles were last computed with
    // (the ring of :focus-visible is in the browser's own style sheet)
    const bool visible = focused && state.focusVisible;
    const bool ring = (visible || state.focusStyledVisible) &&
                      (g_styledFocus != focused || visible != state.focusStyledVisible);
    bool restyle = g_cssEngine && g_document && g_layoutRoot &&
        ((state.hovered != hovered && g_cssEngine->usesHoverSelectors()) ||
         (state.active != active && g_cssEngine->usesActiveSelectors()) ||
         (g_styledFocus != focused && g_cssEngine->usesFocusSelectors()) || ring);
    // The style pass restyles only the elements whose state flipped (and
    // what their selectors reach)
    if (restyle) {
        const DOMDocument* doc = g_document.get();
        if (state.hovered != hovered) Zepra::WebCore::noteInteractionChange(doc, state.hovered, hovered, "hover");
        if (state.active != active) Zepra::WebCore::noteInteractionChange(doc, state.active, active, "active");
        if (g_styledFocus != focused) Zepra::WebCore::noteInteractionChange(doc, g_styledFocus, focused, "focus");
        else if (ring) Zepra::WebCore::noteInteractionChange(doc, focused, nullptr, "focus");
    }
    state.hovered = hovered;
    state.active = active;
    state.focused = focused;
    g_styledFocus = focused;
    state.focusStyledVisible = visible;
    if (!restyle) return;
    relayoutDocument();
}

// The element with keyboard focus: the page's (its scripts move it too), or
// the focused input's when the page runs no scripts
static DOMElement* pageFocusedElement() {
    if (g_scriptContext) return g_scriptContext->focusedElement();
    return g_focusedBox ? g_focusedBox->domElement : nullptr;
}

// Follows the page's focus: restyles for :focus, points g_focusedBox (where
// the caret is drawn) at the focused field's box and shows its value there
static void syncPageFocus() {
    if (!g_layoutRoot || !g_scriptContext || g_searchFocused) return;
    DOMElement* focused = g_scriptContext->focusedElement();
    if (focused != g_styledFocus || (g_focusedBox ? g_focusedBox->domElement : nullptr) != focused) {
        const auto& state = Zepra::WebCore::interactionState();
        setInteractionState(state.hovered, state.active, focused);
        LayoutBox* box = findBoxForElement(g_layoutRoot.get(), focused);
        g_focusedBox = box && box->isInput ? box : nullptr;
    }
    if (g_focusedBox && Zepra::WebCore::isTextControl(focused)) {
        g_focusedBox->text = Zepra::WebCore::formControlValue(focused);
    }
}

// A button released while a page's dialog was open: the press it ended
// neither drags nor clicks (RELEASE-HOOK WP5)
static void resetPagePressAfterDialog() {
    g_mouseDown = false;
    PageScope page(std::exchange(g_pressPage, 0));
    if (!page) return;
    g_pagePress = {};
    g_fieldDrag = {};
    g_selPressed = false;
    if (g_layoutRoot) {
        const auto& state = Zepra::WebCore::interactionState();
        setInteractionState(state.hovered, nullptr, state.focused);
    }
}

static LayoutBox* focusedTextFieldBox() {
    DOMElement* focused = pageFocusedElement();
    if (!g_layoutRoot || !Zepra::WebCore::isTextControl(focused)) return nullptr;
    LayoutBox* box = findBoxForElement(g_layoutRoot.get(), focused);
    return box && box->isInput ? box : nullptr;
}

static void placeCaretAt(float mx, float my) {
    // A second press at the same place takes the word, a third the line
    static double lastPressMs = 0;
    static float lastX = 0, lastY = 0;
    static int presses = 0;
    const bool again = steadyMs() - lastPressMs < 450 && std::fabs(mx - lastX) < 5 && std::fabs(my - lastY) < 5;
    presses = again ? std::min(presses + 1, 3) : 1;
    lastPressMs = steadyMs();
    lastX = mx;
    lastY = my;

    g_fieldDrag = {};
    LayoutBox* box = focusedTextFieldBox();
    if (!box || mx < box->screenX || mx > box->screenX + box->width || my < box->screenY ||
        my > box->screenY + box->height) return;
    size_t offset = ZepraBrowser::textFieldOffsetAt(*box, mx, my);
    if (presses > 1) {
        const std::string value = Zepra::WebCore::formControlValue(box->domElement);
        // (a password is one piece: its words are nobody's business)
        const bool password = Zepra::WebCore::inputType(box->domElement) == "password";
        auto [from, to] = presses == 2 && !password ? SEL::wordAt(value, offset) : SEL::lineAt(value, offset);
        Zepra::WebCore::setFormControlSelection(box->domElement, from, to);
        return;
    }
    Zepra::WebCore::setFormControlSelection(box->domElement, offset, offset);
    g_fieldDrag = {box->domElement, offset};
}

static void dragCaretTo(float mx, float my) {
    LayoutBox* box = focusedTextFieldBox();
    if (!box || box->domElement != g_fieldDrag.field) return;
    Zepra::WebCore::setFormControlCaret(box->domElement, g_fieldDrag.anchor,
                                        ZepraBrowser::textFieldOffsetAt(*box, mx, my));
}

// Tells the painter which field shows the caret. The caret blinks, and stays
// lit for a moment after each edit or move so it is easy to follow.
static void markFocusedTextField() {
    if (g_activeTabId != focusedPageId()) {   // the caret is in another frame
        ZepraBrowser::setFocusedTextField(nullptr, false);
        return;
    }
    static const DOMElement* lastField = nullptr;
    static std::string lastState;
    DOMElement* focused = (g_addressFocused || g_findFocused || g_devTools.textInputFocused()) ? nullptr : pageFocusedElement();
    if (!Zepra::WebCore::isTextControl(focused)) focused = nullptr;
    std::string state;
    if (focused) {
        Zepra::WebCore::TextSelection selection = Zepra::WebCore::formControlSelection(focused);
        state = std::to_string(selection.start) + ":" + std::to_string(selection.end) + ":" +
                Zepra::WebCore::formControlValue(focused);
    }
    const double now = steadyMs();
    if (focused != lastField || state != lastState) g_pageCaretEpochMs = now;
    lastField = focused;
    lastState = state;
    g_pageCaretShown = focused != nullptr;
    ZepraBrowser::setFocusedTextField(focused, ZepraBrowser::FrameSchedule::caretLit(now, g_pageCaretEpochMs));
}

static void handleNXEventUnguarded(const NXRender::Event& event);

// An exception from one event (a page's handler, a bad document) drops that
// event; the browser keeps running
void handleNXEvent(const NXRender::Event& event) {
    try {
        handleNXEventUnguarded(event);
    } catch (const std::exception& e) {
        std::cerr << "[Event] Dropped an event after an error: " << e.what() << std::endl;
    } catch (...) {
        std::cerr << "[Event] Dropped an event after an unknown error" << std::endl;
    }
}

/// The pointer moved
static void pageMove(float x, float y, bool over) {
    if (remoteMove(x, y, g_mouseModifiers)) return;
    const float px = g_pageView.toPageX(x), py = g_pageView.toPageY(y);   // for the page
    // The page under the pointer, or the one a drag started on
    const bool overPage = over && !g_devTools.contains(x, y) && !tabOverviewOpen();
    PagePoint at{0, px, py};
    if (g_mouseDown) at = pointInPage(g_pressPage, px, py);
    else if (overPage && !g_devTools.pickerActive()) at = pagePointAt(px, py);
    if (!g_mouseDown) hoverPage(at, px, py);
    PageScope page(at.pageId);
    if (!page) return;
    if (g_mouseDown) pageSelectionMove(at.x, at.y);

    // :hover state (content area only)
    if (g_layoutRoot && g_layoutPainted) {
        const auto& state = Zepra::WebCore::interactionState();
        DOMElement* hovered = overPage ? elementUnder(at) : nullptr;
        setInteractionState(hovered, state.active, state.focused);
        // mouseover/out, mouseenter/leave and mousemove for the page
        if (g_scriptContext) {
            g_scriptContext->mouseMove(hovered, at.x - pageOriginX(), at.y - pageOriginY(), g_mouseDown);
            placeUnpaintedBoxes();
        }
        if (g_mouseDown && g_fieldDrag.field) dragCaretTo(at.x, at.y);
        if (g_devTools.pickerActive()) g_devTools.pickerHover(hovered);
    }

    // Link hover detection - show URL in status bar
    if (g_layoutRoot && !g_devTools.contains(x, y) && !tabOverviewOpen()) {
        LayoutBox* hoverBox = findBoxAt(g_layoutRoot.get(), at.x, at.y);
        if (hoverBox && hoverBox->isLink && !hoverBox->href.empty()) {
            g_hoverUrl = hoverBox->href;
            g_currentCursorIsHand = true;
        } else {
            g_hoverUrl = "";
            g_currentCursorIsHand = false;
        }
    }
}

/// After pagePress: a text selection may start, and what was pressed is :active.
/// (px, py): the point for the page, as it was before the press
static void pagePressed(float x, float y, float px, float py, bool over) {
    if (frontPageIsElsewhere()) return;
    // Text selection starts on the page, not on a field or a panel over it
    const PagePoint at = pointInPage(g_pressPage, px, py);
    PageScope page(at.pageId);
    if (!page) return;
    bool onPage = over && x > (panelOpen() ? panelX() + kPanelWidth : getSidebarOffset()) &&
                  !g_devTools.contains(x, y) && !g_addressFocused && !tabOverviewOpen() &&
                  !g_findFocused && !(g_focusedBox && g_focusedBox->isInput && boxContains(g_focusedBox, at.x, at.y));
    if (onPage) pageSelectionPress(at.x, at.y);
    else if (over) g_selPressed = false;

    // :active on the pressed element; :focus follows the focused input
    if (g_layoutRoot && g_layoutPainted) {
        const auto& state = Zepra::WebCore::interactionState();
        DOMElement* pressed = (over && !tabOverviewOpen()) ? findElementAt(g_layoutRoot.get(), at.x, at.y) : nullptr;
        setInteractionState(state.hovered, pressed, pageFocusedElement());
    }
}

/// The left button went up
static void pageRelease(float x, float y, bool over, const NXRender::Modifiers& mods) {
    if (remoteRelease(x, y, NXRender::MouseButton::Left, mods)) return;
    const float px = g_pageView.toPageX(x), py = g_pageView.toPageY(y);   // for the page
    // To the page the button went down on
    const PagePoint at = pointInPage(std::exchange(g_pressPage, 0), px, py);
    PageScope page(at.pageId);
    if (!page) return;
    bool selectedByDrag = pageSelectionRelease();
    g_fieldDrag = {};
    // The page press ends: mouseup, then the click where press and
    // release meet, then the link it was on unless a listener
    // canceled the click
    if (g_pagePress.active) {
        PagePress press = g_pagePress;
        g_pagePress = {};
        bool overPage = over && !g_devTools.contains(x, y);
        DOMElement* released = (overPage && g_layoutRoot && g_layoutPainted) ? elementUnder(at) : nullptr;
        Zepra::WebCore::MouseUpResult up;
        if (g_scriptContext) {
            notifyPageActivation(g_activeTabId);   // pointerup (RELEASE-HOOK WP5)
            up = g_scriptContext->mouseUp(released, at.x - pageOriginX(), at.y - pageOriginY());
            placeUnpaintedBoxes();
            syncPageFocus();
        }
#ifdef USE_WEBCORE
        if (overPage && up.clicked && !up.canceled && !selectedByDrag) {
            // With scripts the click's way through the page tells the link, with the
            // address it has now; the painted boxes know neither what lies over them
            // nor a link without text
            const NXRender::Point in = windowPoint(at, x, y);
            if (!g_scriptContext) followLinkAt(in.x, in.y, press.x, press.y, mods);
            else if (up.onLink) followClickedLink(up.linkHref, up.linkTarget, up.linkDownload, mods);
        }
#endif
    }
    if (g_layoutRoot) {
        const auto& state = Zepra::WebCore::interactionState();
        setInteractionState(state.hovered, nullptr, state.focused);
    }
}

static void pageWheel(float x, float y, float delta, bool over) {
    if (remoteWheel(x, y, delta, g_mouseModifiers)) return;
    const float px = g_pageView.toPageX(x), py = g_pageView.toPageY(y);   // for the page
    const float wheelDy = -delta * 40.0f / g_pageView.zoom;
    int innermost = 0;   // the page under the pointer
    // The page hears the wheel first (`wheel`, cancelable): a
    // listener that cancels it does the scrolling itself
    if (g_layoutRoot && g_layoutPainted && g_scriptContext && !pageScriptPaused() && over &&
        !g_devTools.contains(x, y)) {
        const PagePoint at = pagePointAt(px, py);
        innermost = at.pageId;
        PageScope page(at.pageId);
        DOMElement* wheelTarget = page && g_layoutRoot ? findElementAt(g_layoutRoot.get(), at.x, at.y) : nullptr;
        if (wheelTarget && g_scriptContext &&
            !g_scriptContext->wheel(wheelTarget, at.x - pageOriginX(), at.y - pageOriginY(), 0, wheelDy)) {
            placeUnpaintedBoxes();
            return;
        }
        placeUnpaintedBoxes();
    }
    // The innermost scroll container under the pointer that can
    // still move that way scrolls; otherwise the page does, and for
    // a frame at its end the page around it
    for (int id = innermost;; id = pageAround(id)) {
        const PagePoint at = pointInPage(id, px, py);
        PageScope page(at.pageId);
        if ((page && wheelScrollsPage(at.x, at.y, wheelDy)) || at.pageId == 0) break;
    }
}

static void handleNXEventUnguarded(const NXRender::Event& event) {
    if (event.type == NXRender::EventType::Focus || event.type == NXRender::EventType::Blur) {
        g_windowFocused = event.type == NXRender::EventType::Focus;
        NXRender::requestFrame();   // its start tells the page (syncWindowFocus)
        return;
    }
    g_lastInputMs = steadyMs();
    noteAccountUse();
    // A page's dialog takes the input while it is open; what it left for
    // the browser (a tab click, Ctrl+W) comes first afterwards (RELEASE-HOOK WP5).
    // A locked account's lock screen comes before any dialog.
    if (!accountLocked()) {
        if (jsDialogFilterEvent(event)) return;
        replayDeferredInput();
        runAfterScriptPause();
        if (scriptPauseInput(event)) return;
    }
    if (event.type == NXRender::EventType::Close) {
        g_running = false;
    } else if (event.type == NXRender::EventType::Resize) {
        g_width = event.window.width;
        g_height = event.window.height;
        if (g_layoutRoot) g_layoutRoot->width = (float)g_width;
        
        // Update GPU viewport
        g_nxGpu.setViewport(0, 0, g_width, g_height);
        g_clampScroll = true;
        g_contextMenu.hide();   // it was placed for the old size
    } else if (accountLocked()) {
        lockScreenEvent(event);
    } else if (event.isKeyboard()) {
        bool down = (event.type == NXRender::EventType::KeyDown);
        const Zepra::WebCore::MediaRegistry* player = down ? g_mediaControls.pageOfKeys() : nullptr;
        if (down && !g_addressFocused && !g_searchFocused && !g_findFocused && !g_devTools.textInputFocused() &&
            (g_mediaControls.fullscreenActive() || !pageFocusedElement()) &&
            g_mediaControls.key(ZepraBrowser::domKeyFor((NXRender::KeyCode)event.key.key, event.textInput, event.key.modifiers).key,
                                event.key.modifiers.ctrl || event.key.modifiers.meta)) {
            // the player took it: a user gesture on its page (RELEASE-HOOK WP6)
            notifyMediaActivation(player);
        } else if (down) {
            std::string text = event.textInput;
            handleKeyPress((NXRender::KeyCode)event.key.key, text, 
                          event.key.modifiers.ctrl, event.key.modifiers.shift,
                          event.key.modifiers.alt, event.key.modifiers.meta, event.key.repeat);
        } else if (event.type == NXRender::EventType::TextInput && !event.textInput.empty()) {
            // Text that came without a key (IME commits, characters outside ASCII)
            handleKeyPress(NXRender::KeyCode::Unknown, event.textInput, false, false);
        } else if (event.type == NXRender::EventType::KeyUp && frontPageIsElsewhere()) {
            remoteKeyUp((NXRender::KeyCode)event.key.key, event.key.modifiers);
        } else if (event.type == NXRender::EventType::KeyUp && g_scriptContext && g_layoutRoot &&
                   !g_addressFocused && !g_searchFocused && !g_findFocused && !g_devTools.textInputFocused()) {
            PageScope page(focusedPageId());
            if (page && g_scriptContext)
                g_scriptContext->keyUp(ZepraBrowser::domKeyFor((NXRender::KeyCode)event.key.key, "", event.key.modifiers));
        }
    } else if (event.type == NXRender::EventType::FileDrop) {
        // File dropped on browser - navigate to first file
        if (!event.droppedFiles.empty()) {
            std::string filePath = event.droppedFiles[0];
            std::cout << "[Browser] File dropped: " << filePath << std::endl;
            // Navigate to the file with file:// protocol
            onNavigate("file://" + filePath);
        }
    } else if (event.isMouse()) {
        float x = event.mouse.x;
        float y = event.mouse.y;
        g_mouseModifiers = event.mouse.modifiers;
        const float px = g_pageView.toPageX(x), py = g_pageView.toPageY(y);   // for the page

        // The media players' controls come first, unless an open menu, list or
        // panel is over them
        const bool overMedia = g_contextMenu.visible || g_selectPopup.isOpen() || Glass::overPanel(x, y) ||
                               g_devTools.contains(x, y);
        if (overMedia && !g_mediaControls.fullscreenActive() && !g_mediaControls.dragging()) {
            if (event.type == NXRender::EventType::MouseMove)
                g_mediaControls.mouse(ZepraBrowser::Media::MouseAction::Move, -1, -1);   // nothing hovered
        } else {
            using ZepraBrowser::Media::MouseAction;
            bool left = event.mouse.button == NXRender::MouseButton::Left;
            bool used = false;
            const Zepra::WebCore::MediaRegistry* player =
                event.type == NXRender::EventType::MouseDown ? g_mediaControls.pageAt(x, y) : nullptr;
            if (event.type == NXRender::EventType::MouseMove) used = g_mediaControls.mouse(MouseAction::Move, x, y);
            else if (event.type == NXRender::EventType::MouseDown && left) used = g_mediaControls.mouse(MouseAction::Down, x, y);
            else if (event.type == NXRender::EventType::MouseUp && left) used = g_mediaControls.mouse(MouseAction::Up, x, y);
            // A click on a page's player is a user gesture there (it may play sound) (RELEASE-HOOK WP6)
            if (used && event.type == NXRender::EventType::MouseDown) notifyMediaActivation(player);
            if (used || (g_mediaControls.fullscreenActive() && event.type != NXRender::EventType::MouseMove)) {
                g_mouseX = x;
                g_mouseY = y;
                return;
            }
        }
        
        if (event.type == NXRender::EventType::MouseMove) {
             if (g_selectPopup.isOpen()) g_selectPopup.hover(x, y);
             if (g_contextMenu.visible) g_contextMenu.hover(x, y);
             if (tabDragMove(x, y)) return;   // a tab being moved has the pointer
             g_mouseX = x; 
             g_mouseY = y;
             pageMove(x, y, y > chromeBottom());
        } else if (event.type == NXRender::EventType::MouseDown) {
             // CRITICAL: Update mouse position BEFORE calling handlers
             // so hit() uses correct coordinates
             g_mouseX = x;
             g_mouseY = y;
             
             // A press on the open drop-down picks; anywhere else closes it
             bool pickedFromPopup = false;
             if (g_selectPopup.isOpen()) {
                 if (event.mouse.button == NXRender::MouseButton::Left && g_selectPopup.contains(x, y)) {
                     int item = g_selectPopup.itemAt(x, y);
                     if (item >= 0 && !g_selectPopup.items()[item].disabled) {
                         g_selectPopup.hover(x, y);
                         pickFromSelectPopup();
                     }
                     pickedFromPopup = true;
                 } else {
                     g_selectPopup.close();
                 }
             }
             if (pickedFromPopup) {
                 // the press stays with the list
             } else if (menuTakesMouseDown(x, y, event.mouse.button)) {
                 // the open menu has it: a row runs on the release, a press elsewhere closes it
             } else if (event.mouse.button == NXRender::MouseButton::Left) {
                 if (g_devTools.onMouseDown(x, y, devToolsPage())) {
                     // Click inside the DevTools panel
                     g_mouseDown = true;
                 } else if (g_devTools.pickerActive() && y > chromeBottom()) {
                     // Inspect-element picker: the click chooses the element
                     g_devTools.pickerSelect(g_layoutRoot ? findElementAt(g_layoutRoot.get(), px, py) : nullptr);
                     g_mouseDown = true;
                 } else {
                 g_devTools.blurInputs();
                 g_pressPage = 0;   // handleClick sets it
                 // Call main click handler (handles address bar, search, tabs, etc.)
                 extern void handleClick(float, float);
                 handleClick(x, y);
                 g_mouseDown = true;
                 pagePressed(x, y, px, py, y > chromeBottom());
                 }
             } else if (event.mouse.button == NXRender::MouseButton::Right) {
                 if (g_devTools.onRightMouseDown(x, y, devToolsPage())) {
                     // The Inspector tree's own context menu
                 } else {
                     // Tab, address bar, bookmark or page menu (Shift: the browser's even if the page cancels)
                     openContextMenuAt(x, y, event.mouse.modifiers.shift);
                 }
             } else if (event.mouse.button == NXRender::MouseButton::Middle) {
                 middleButtonDown(x, y);
             } else if (event.mouse.button == NXRender::MouseButton::X1) {
                 goBack();
             } else if (event.mouse.button == NXRender::MouseButton::X2) {
                 goForward();
             }
        } else if (event.type == NXRender::EventType::MouseUp) {
             if (event.mouse.button == NXRender::MouseButton::Left) tabDragEnd();
             if (event.mouse.button == NXRender::MouseButton::Left && menuTakesMouseUp(x, y)) {
                 g_mouseDown = false;   // a row of the menu ran
             } else if (event.mouse.button == NXRender::MouseButton::Middle) {
                 middleButtonUp(x, y);
             } else if (event.mouse.button == NXRender::MouseButton::Left) {
                 g_devTools.onMouseUp(x, y);
                 g_mouseDown = false;
                 pageRelease(x, y, y > chromeBottom(), event.mouse.modifiers);
             }
        } else if (event.type == NXRender::EventType::MouseWheel) {
             if (g_contextMenu.visible) g_contextMenu.hide();   // the page moves under it
             if (tabStripWheel(x, y, event.mouse.wheelDelta)) return;
             if (g_selectPopup.contains(x, y)) {
                 g_selectPopup.wheel(-event.mouse.wheelDelta);
                 return;
             }
             if (sideTabsWheel(x, y, event.mouse.wheelDelta)) return;
             if (handlePanelWheel(x, y, event.mouse.wheelDelta)) return;
             if (tabOverviewWheel(x, y, event.mouse.wheelDelta)) return;
             if (g_devTools.onMouseWheel(x, y, event.mouse.wheelDelta)) return;
             if (event.mouse.modifiers.ctrl || (ZepraBrowser::Shortcuts::kMac && event.mouse.modifiers.meta)) {
                 zoomPage(event.mouse.wheelDelta > 0 ? 1 : -1);
                 return;
             }
             pageWheel(x, y, event.mouse.wheelDelta, y > chromeBottom());
        }
    }
}

// ============================================================================
// CRASH HANDLER — Graceful shutdown on fatal signals
// ============================================================================


static void crash_signal_handler(int sig) {
    const char* name = "UNKNOWN";
    switch (sig) {
        case SIGSEGV: name = "SIGSEGV"; break;
        case SIGABRT: name = "SIGABRT"; break;
        case SIGFPE:  name = "SIGFPE"; break;
        case SIGILL:  name = "SIGILL"; break;
#ifdef SIGBUS
        case SIGBUS:  name = "SIGBUS"; break;
#endif
    }
    // To stderr and the profile's crash.log (async-signal-safe)
    namespace CrashLog = ZepraBrowser::CrashLog;
    CrashLog::begin();
    CrashLog::write("\n[FATAL] Signal: ");
    CrashLog::write(name);
    CrashLog::write("\n[FATAL] Version: " ZEPRA_VERSION_STRING "\n");
    if (g_crashUrl[0]) {
        CrashLog::write("[FATAL] Last URL: ");
        CrashLog::write(g_crashUrl);
        CrashLog::write("\n");
    }
#if defined(__linux__)
    // The stack, for the crash log (backtrace_symbols_fd writes without malloc)
    {
        void* frames[64];
        int n = backtrace(frames, 64);
        CrashLog::write("[FATAL] Stack:\n");
        backtrace_symbols_fd(frames, n, STDERR_FILENO);
        if (CrashLog::fd() >= 0) backtrace_symbols_fd(frames, n, CrashLog::fd());
    }
#endif
    // Nothing more runs in a process in this state (a shutdown could wait on
    // a lock the crash left held): the default action ends it, with a core
    // dump where the system keeps them. The handler was reset on entry.
#ifdef _WIN32
    signal(sig, SIG_DFL);
#endif
    raise(sig);
    _exit(128 + sig);
}

static bool validate_startup_resources() {
    struct stat st;
    std::string resPath = RESOURCE_PATH;

    // Check resources directory
    if (stat(resPath.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        std::cerr << "[STARTUP] WARNING: Resources directory not found: " << resPath << std::endl;
        std::cerr << "[STARTUP] Icons will not load. Continuing without icons." << std::endl;
        // Non-fatal — browser can run without icons
    }

    // Check at least one font is available
    const char* font_paths[] = {
#ifdef _WIN32
        "C:\\Windows\\Fonts\\segoeui.ttf",
        "C:\\Windows\\Fonts\\arial.ttf",
        "C:\\Windows\\Fonts\\tahoma.ttf",
#else
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/truetype/freefont/FreeSans.ttf",
#endif
        nullptr
    };
    bool font_found = false;
    for (int i = 0; font_paths[i]; i++) {
        if (stat(font_paths[i], &st) == 0) {
            font_found = true;
            break;
        }
    }
    if (!font_found) {
        std::cerr << "[STARTUP] WARNING: No system fonts found. Text rendering may fail." << std::endl;
    }

    return true; // Always continue — degrade gracefully
}

// The LazyImageLoader's textures and requests, and its threads
static void startImageLoader() {
    ZepraBrowser::g_lazyImageLoader.setTextureCreator([](int w, int h, const uint8_t* pixels) -> uint32_t {
        if (NXRender::gpu()) {
            return NXRender::gpu()->createTexture(w, h, pixels);
        }
        return 0;
    });
    ZepraBrowser::g_lazyImageLoader.setSvgRewriter(&Zepra::WebCore::SvgInline::withTextAsPaths);
    Zepra::WebCore::SvgInline::externalLookup() = &spriteElement;
    ZepraBrowser::g_lazyImageLoader.setTextureUpdater([](uint32_t texture, int w, int h, const uint8_t* pixels) {
        if (NXRender::gpu()) NXRender::gpu()->updateTexture(texture, w, h, pixels);
    });
    ZepraBrowser::g_lazyImageLoader.setTextureDestroyer([](uint32_t texture) {
        if (NXRender::gpu()) NXRender::gpu()->destroyTexture(texture);
    });
    // Images come through the broker on the fetch pool (HTTP cache, cookies,
    // Network panel); the loader's threads only decode
    ZepraBrowser::g_lazyImageLoader.setFetcher([](const std::string& url, int tabId, uint64_t document, bool visible,
                                                  std::function<bool()> wanted,
                                                  std::function<void(ZepraBrowser::ImageFetch)> done) {
        const auto priority = visible ? ZepraBrowser::FetchPool::Priority::Normal : ZepraBrowser::FetchPool::Priority::Low;
        fetchPool().post(ZepraBrowser::FetchPool::hostOf(url), priority,
                         [url, tabId, document, wanted = std::move(wanted), done = std::move(done)] {
            ZepraBrowser::ImageFetch fetch;
            if (!wanted()) {
                fetch.cancelled = true;
                done(std::move(fetch));
                return;
            }
            HttpResponse http =
                asHttpResponse(brokerFetch(FrameToken::fromValue(document), elementRequest(url, "image"), tabId));
            fetch.status = http.statusCode;
            fetch.contentType = http.contentType;
            fetch.error = http.statusCode == 0 ? (http.error.empty() ? std::string("No response") : http.error) : "";
            fetch.body = std::move(http.data);
            done(std::move(fetch));
        });
    });
    ZepraBrowser::g_lazyImageLoader.start(ZepraBrowser::LazyImageLoader::defaultThreadCount());
}

int zepra_main(int argc, char** argv) { // Clean Main - callable from main.cpp
#if defined(__linux__)
    // The ZEPRA_OFFSCREEN test hook, before anything here starts a thread
    if (!NXRender::prepareOffscreenPlatform()) return 1;
#endif
    // zepra_browser [--recovery] [URL | file path]
    const ZepraBrowser::Recovery::CommandLine commandLine = ZepraBrowser::Recovery::parseCommandLine(argc, argv);
    if (commandLine.recovery) {
        // NeolyxOS Rescue: the whole profile lives in a fresh temporary folder,
        // deleted at exit. Without one the browser does not start, rather
        // than touch the real profile.
        std::string error;
        if (!ZepraBrowser::Recovery::enter(ZepraBrowser::Recovery::temporaryBase(), &error)) {
            std::cerr << "[Recovery] Cannot make a temporary profile: " << error << std::endl;
            return 1;
        }
        std::atexit(ZepraBrowser::Recovery::leave);
        std::cout << "[Recovery] NeolyxOS Rescue: temporary profile " << ZepraBrowser::Recovery::profilePath()
                  << std::endl;
    }
    for (const std::string& ignored : commandLine.ignored) {
        std::cerr << "[Startup] Ignoring argument: " << ignored << std::endl;
    }

    // Install crash signal handlers
    initAccounts(argc, argv);   // decides the profile folder
    ZepraBrowser::CrashLog::setPath(ZepraBrowser::UserData::profileDir() + "/crash.log");
#ifdef _WIN32
    signal(SIGSEGV, crash_signal_handler);
    signal(SIGABRT, crash_signal_handler);
    signal(SIGFPE, crash_signal_handler);
#else
    // On a stack of its own: a page that overflows the normal one leaves no
    // room for the handler, and the crash would go unlogged
    {
        static char handlerStack[128 * 1024];
        stack_t stack{};
        stack.ss_sp = handlerStack;
        stack.ss_size = sizeof(handlerStack);
        sigaltstack(&stack, nullptr);
        struct sigaction action{};
        action.sa_handler = crash_signal_handler;
        // Reset on entry and not blocked, so the handler's raise() ends the process
        action.sa_flags = SA_ONSTACK | SA_RESETHAND | SA_NODEFER;
        sigemptyset(&action.sa_mask);
        for (int sig : {SIGSEGV, SIGABRT, SIGFPE, SIGBUS, SIGILL}) sigaction(sig, &action, nullptr);
    }
#endif
#if defined(__linux__)
    // backtrace() loads libgcc on first use: do it now, not in the crash handler
    { void* frame[1]; backtrace(frame, 1); }
#endif

    std::cout << "Starting ZepraBrowser (NXRender Edition)..." << std::endl;

#if defined(__linux__)
    // An update downloaded and verified by the last run is swapped in now
    // (only in builds made with ZEPRA_SELF_UPDATE), then the new build starts
    if (ZepraBrowser::Recovery::updatesAllowed()) {
        std::error_code ec;
        std::filesystem::path exe = std::filesystem::read_symlink("/proc/self/exe", ec);
        std::string error;
        if (!ec && ZepraBrowser::Updates::applyPendingUpdate(
                       ZepraBrowser::UserData::baseProfileDir() + "/updates", exe.string(), &error)) {
            std::cout << "[Updates] Installed the downloaded update, restarting" << std::endl;
            execv(exe.c_str(), argv);
            std::cerr << "[Updates] Restart failed: " << std::strerror(errno) << std::endl;
        } else if (!error.empty()) {
            std::cerr << "[Updates] " << error << std::endl;
        }
    }
#endif

    // The profile: settings, bookmarks, history, downloads list, site permissions
    initUserData();
    initSitePermissions();
    {
        // The HTTP cache: 64 MB in memory, 256 MB on disk in the profile
        ZepraBrowser::HttpCache::Store::Config cacheConfig;
        cacheConfig.diskDir = ZepraBrowser::UserData::profileDir() + "/cache/http";
        ZepraBrowser::HttpCache::configure(cacheConfig);
    }
    // Cookies and HSTS hosts live in the profile (both files 0600)
    loadNetworkState();

    // The tabs of the last run (session.tsv). Read before the window opens:
    // the window comes back at its size
    const ZepraBrowser::UserData::Session lastSession = ZepraBrowser::Recovery::sessionRestoreAllowed()
                                                            ? ZepraBrowser::UserData::Session::load(sessionPath())
                                                            : ZepraBrowser::UserData::Session{};
    if (lastSession.windowWidth >= 480 && lastSession.windowHeight >= 360) {
        g_width = lastSession.windowWidth;
        g_height = lastSession.windowHeight;
    }

    // Initialize NXRender (creates Window & GL Context)
    std::cout << "[Init] Creating NXRender window..." << std::flush;
    NXRender::InitOptions windowOptions;
    windowOptions.width = g_width;
    windowOptions.height = g_height;
    windowOptions.title = ZepraBrowser::Recovery::windowTitle();
    if (!NXRender::initWithOptions(windowOptions)) {
        std::cerr << "Failed to init NXRender" << std::endl;
        return 1;
    }
    std::cout << " OK" << std::endl;
    // The window may have been made smaller than asked (to fit the screen);
    // its resize event came before our handler was registered
    if (NXRender::viewportWidth() > 0 && NXRender::viewportHeight() > 0) {
        g_width = NXRender::viewportWidth();
        g_height = NXRender::viewportHeight();
    }

#ifdef __linux__
    // X11 clipboard: copy() needs our display/window to take selection
    // ownership, and other clients' SelectionRequests must be answered.
    ZepraBrowser::Clipboard::instance().init(
        static_cast<::Display*>(NXRender::nativeDisplay()),
        static_cast<::Window>(NXRender::nativeWindow()));
    NXRender::setNativeEventHook([](void* nativeEvent) {
        XEvent* ev = static_cast<XEvent*>(nativeEvent);
        if (ev->type == SelectionRequest) {
            ZepraBrowser::Clipboard::instance().handleSelectionRequest(ev->xselectionrequest);
        }
    });
#endif

    // Set compositor background to dark theme (prevents white flash)
    if (NXRender::compositor()) {
        NXRender::compositor()->setBackgroundColor(NXRender::Color(0x0D1117));
        std::cout << "[Init] Compositor background set to dark theme" << std::endl;
    }

    // Validate startup resources (fonts, icons)
    validate_startup_resources();
    std::cout << std::flush;

    // Initialize Browser GPU Context (Loads shaders)
    std::cout << "[Init] Initializing GPU context..." << std::flush;
    g_nxGpu.init(g_width, g_height);
    g_nxGpu.setViewport(0, 0, g_width, g_height);
    std::cout << " OK" << std::endl;

    // Set Up Event Handler
    NXRender::setEventHandler(handleNXEvent);
    // A page's alert/confirm/prompt waits in a nested event loop (RELEASE-HOOK WP5)
    JD::controller().setRunner(runJsDialogModal);
    installScriptDebugger();
    std::cout << "[Init] Event handler registered" << std::endl;
    
    // Set Render Callback (Fixes blank screen)
    NXRender::setRenderCallback(renderFrame);
    NXRender::setAfterFrameCallback(paintPictureInPicture);
    // Background results wake the main loop, which sleeps while nothing changes
    Zepra::WebCore::setMainThreadWaker(&wakeForResults);
    // navigator.clipboard writes and reads the system clipboard (text)
    platformBroker().setClipboardAccess(
        {[](const std::string& text) { return ZepraBrowser::Clipboard::instance().copy(text); },
         [](std::string& text) { text = ZepraBrowser::Clipboard::instance().paste(); return true; },
         nullptr});
    fetchPool().setJobDoneHook(&wakeForResults);
    ZepraBrowser::g_lazyImageLoader.setResultNotifier(&wakeForResults);
    std::cout << "[Init] Render callback registered" << std::endl;


    // Icons load on first use (svg()); site icons have their network and folder
    initFavicons();   // RELEASE-HOOK WP1


    // Init layout engine
    std::cout << "[Init] Initializing layout engine..." << std::flush;
    initLayoutEngine();
    std::cout << " OK" << std::endl;
    
    // Start URL from the command line: zepra_browser [URL | file path]
    if (!commandLine.startArg.empty()) {
        std::string startArg = commandLine.startArg;
        std::error_code ec;
        if (startArg.find("://") == std::string::npos &&
            std::filesystem::is_regular_file(startArg, ec)) {
            std::string path = std::filesystem::absolute(startArg, ec).generic_string();
            startArg = (path.front() == '/' ? "file://" : "file:///") + path;
        }
        g_currentUrl = startArg;
    } else if (ZepraBrowser::Recovery::sessionRestoreAllowed() && takeWhatsNewDue()) {
        // First run of this version (a new install or an update): What's New
        g_currentUrl = whatsNewFileUrl();
    }
    if (accountLocked() && g_currentUrl != "zepra://start") {
        g_openAfterUnlock = g_currentUrl;
        g_currentUrl = "zepra://start";
    }

    // localStorage is kept per origin: Main's under the user's config directory,
    // another account's in its own folder
    // (in recovery mode: in the temporary profile)
    if (ZepraBrowser::Recovery::active()) {
        const std::filesystem::path profile = ZepraBrowser::UserData::profileDir();
        storageBroker().setDirectory((profile / "localStorage").string());
        idbBroker().setDirectory((profile / "IndexedDB").string());
    } else if (std::string config = isMainAccount() ? Zepra::Platform::getUserConfigDirectory()
                                                 : ZepraBrowser::UserData::profileDir(); !config.empty()) {
        storageBroker().setDirectory((std::filesystem::path(config) / "localStorage").string());
        idbBroker().setDirectory((std::filesystem::path(config) / "IndexedDB").string());
    }

    // Tabs left open by a run that did not quit normally: offered on the
    // start page (reopening them on their own could crash again). After a
    // clean quit they are reopened (behind a URL from the command line or
    // What's New), or offered when restoreSession is off.
    bool restoreAtStart = false;
    if (ZepraBrowser::Recovery::sessionRestoreAllowed()) {
        g_restoreOffer = ZepraBrowser::UserData::takeCrashedSession(sessionPath(), sessionRestorePath());
    }
    if (!g_restoreOffer.tabs.empty()) {
        g_restoreOfferAfterCrash = true;
        std::cout << "[Session] The last run did not quit normally: offering to restore "
                  << g_restoreOffer.tabs.size() << " tabs" << std::endl;
    } else if (lastSession.cleanExit) {
        g_restoreOffer = lastSession.restorable();
        restoreAtStart = !g_restoreOffer.tabs.empty() && g_settings.restoreSession;
    }

    if (isolating()) RemoteTabs::startHost();   // before the first navigation

    // Create initial tab (CRITICAL: Must be done before entering main loop)
    std::cout << "[Init] Creating initial tab..." << std::flush;
    if (g_tabs.empty()) {
        Tab initialTab;
        initialTab.id = 1;
        initialTab.title = "New Tab";
        initialTab.url = g_currentUrl;
        initialTab.isStart = (g_currentUrl == "zepra://start");
        g_tabs.push_back(std::move(initialTab));
        g_activeTabId = 1;
        std::cout << " tab created, navigating..." << std::flush;
        onNavigate(g_currentUrl);
        std::cout << " OK (" << g_currentUrl << ")" << std::endl;
        if (restoreAtStart) restoreOfferedSession();
    }
    
#ifdef USE_WEBCORE
    std::cout << "[Init] Initializing WebCore..." << std::flush;
    if (!webcore_init()) {
        std::cerr << "[Error] Failed to initialize WebCore" << std::endl;
        return 1;
    }
    std::cout << " OK" << std::endl;
#endif

    Zepra::WebCore::setNetworkRecorder(&g_tabNetworkRecorder);  // before any loader thread runs
    startImageLoader();

    // Start Main Loop via NXRender
    std::cout << "Entering main loop..." << std::endl;
#ifndef _WIN32
    static_assert(std::atomic<bool>::is_always_lock_free, "the signal handler needs a lock-free flag");
    if (ZepraBrowser::Recovery::active()) installTerminateHandlers();   // RELEASE-HOOK recovery
#endif
    NXRender::run();
    // A clean exit: the next start doesn't offer to restore
    saveSession(true, true);
    {
        std::error_code ec;
        std::filesystem::remove(sessionRestorePath(), ec);
    }
    std::cout << "[Session] Saved (clean exit)" << std::endl;
    saveHistoryNow();
    storageBroker().flush(true);
    idbBroker().flush(true);
    saveNetworkState(true);

    // Cleanup: the pages go first, while everything they use still exists.
    // Left to the end of the program, globals and statics are destroyed in
    // an order nothing controls (a page's CSS engine outlived its document)
    ZepraBrowser::g_lazyImageLoader.stop();
    closeAllFrames();
    g_focusedBox = nullptr;
    g_scriptContext.reset();
    g_layoutRoot.reset();
    g_cssEngine.reset();
    g_document.reset();
    for (Tab& tab : g_tabs) {
        tab.scriptContext.reset();
        tab.layoutRoot.reset();
        tab.cssEngine.reset();
        tab.document.reset();
    }
    RemoteTabs::stopHost();
    g_tabs.clear();
    g_pageResources.clear();   // (sprite files are documents too)
    NXRender::shutdown();
    // The temporary profile goes with the run (RELEASE-HOOK recovery)
    ZepraBrowser::Recovery::leave();
    if (g_eraseAccountOnQuit) g_downloads.setHistoryPath("");   // a running download keeps no list
    if (finishAccounts()) {
        // Erased: leave now, before a background thread writes one of its files again
        std::cout << "[Accounts] Erased" << std::endl;
        std::_Exit(0);
    }
    return 0;
}

#include "../UI/browser/page_process.hpp"
