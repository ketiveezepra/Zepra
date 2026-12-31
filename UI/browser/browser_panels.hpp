#pragma once

// The browser's own UI around pages: the left rail, the panels it opens
// (bookmarks, history, downloads, settings, help), the bookmarks bar and the
// toolbar buttons. Included once into zepra_browser.cpp, after the gfx
// helpers (text, svg, hit) and the tab model.
//
// Everything clickable here registers its rectangle and action while it is
// drawn (chromeButton); a click runs the action of the topmost rectangle
// drawn in the last frame, so what is drawn and what is clicked never drift
// apart.

#include <cerrno>
#ifdef _WIN32
#include <process.h>
#else
#include <spawn.h>
#include <sys/wait.h>

extern char** environ;
#endif

namespace UD = ZepraBrowser::UserData;
namespace DL = ZepraBrowser::Downloads;
namespace UP = ZepraBrowser::Updates;
namespace AC = ZepraBrowser::Account;
namespace LA = ZepraBrowser::Accounts;

void onNewTab();
void onSelectTab(int tabId);
void onCloseTab(int tabId);
// site_panel.hpp
static std::string currentSite();
static bool siteAllowsDownloads(const std::string& pageUrl);
static void showNotice(const std::string& message);
static float drawSiteInfoPanel(float x, float y, float w);
static float drawSiteSettingsSection(float x, float y, float w);
// browser_shortcuts.hpp
static std::string shortcutKeysFor(const std::string& id);
// tab_strip.hpp, top_navigation.hpp, tab_media.hpp
static bool isStartTab(const Tab& tab);
static void drawTabIcon(const Tab& tab, float x, float y);
static ZepraBrowser::TabAudio::Icon tabAudioIcon(int tabId);
static void toggleTabMuted(int tabId);
// zepra_browser.cpp: the closed tabs, the most recent first
static size_t closedTabCount();
static const ZepraBrowser::UserData::SessionPage& closedTabPage(size_t at);
static void reopenClosedTabAt(size_t at);
// file_chooser.hpp, customize_panel.hpp, packs_ui.hpp, side_tabs.hpp, tab_overview.hpp
static void fileChooserTick();
static void applyAppearance();
static float drawCustomizePanel(float x, float y, float w);
static void loadPacks();
static void renderSideTabs();
static void toggleTabOverview();
// app_menu.hpp
static void toggleAppMenu(float anchorRight, float anchorBottom);
static bool appMenuOpen();
// accounts_ui.hpp
static bool isMainAccount();
static const LA::Info& currentAccount();
static float drawAccountForm(float x, float y, float w);
static bool accountFormOpen();
static void accountPanelClosed();
static float drawOwnAccount(float x, float y, float w);
static float drawAccountList(float x, float y, float w);
static bool handleAccountKey(NXRender::KeyCode key, const std::string& typed, bool ctrl, bool shift);

// ---------------------------------------------------------------------------
// Stores
// ---------------------------------------------------------------------------

static UD::BookmarkStore g_bookmarks;
static UD::HistoryStore g_history;
static std::string g_settingsPath;
static bool g_historyDirty = false;
static uint64_t g_seenDownloadsVersion = 0;   // the downloads list as last seen in its panel
static auto g_historySavedAt = std::chrono::steady_clock::now();
static std::unique_ptr<UP::Updater> g_updater;   // null until initUserData
static std::string g_updatesDir;
static std::unique_ptr<AC::Account> g_account;   // null until initUserData
static auto g_updateCheckedAt = std::chrono::steady_clock::now();

static void saveSettings() {
    if (!g_settings.save(g_settingsPath)) std::cerr << "[Settings] could not save " << g_settingsPath << std::endl;
    g_downloads.setDownloadDir(g_settings.effectiveDownloadDir());
    applyAppearance();
}

static void saveHistoryNow() {
    g_history.save();
    g_historyDirty = false;
    g_historySavedAt = std::chrono::steady_clock::now();
}

// Called every frame: history is written at most every few seconds
static void userDataTick() {
    fileChooserTick();
    if (g_historyDirty && std::chrono::steady_clock::now() - g_historySavedAt > std::chrono::seconds(3)) {
        saveHistoryNow();
    }
    // A browser left open checks again once a day
    if (g_updater && g_settings.autoUpdate &&
        std::chrono::steady_clock::now() - g_updateCheckedAt > std::chrono::hours(24)) {
        g_updateCheckedAt = std::chrono::steady_clock::now();
        g_updater->checkAsync();
    }
}

static DL::RangeResponse fetchDownloadRange(const std::string& url, int64_t from, int64_t to) {
    DL::RangeResponse out;
    try {
        Zepra::Networking::HttpClientConfig config;
        config.connectTimeoutMs = 15000;
        config.readTimeoutMs = 60000;
        config.followRedirects = true;
        config.maxRedirects = 10;
        config.verifySsl = true;
        config.userAgent = "ZepraBrowser/1.0 (NeolyxOS)";
        config.useCookies = true;
        config.cookieContext.initiator = jarInitiator(ZepraBrowser::Broker::Requester::User, {});   // who downloads
        Zepra::Networking::HttpClient client(config);
        Zepra::Networking::HttpRequest request(Zepra::Networking::HttpMethod::GET, url);
        request.setHeader("Accept-Encoding", "identity");   // byte ranges of the file itself
        if (from >= 0) request.setHeader("Range", "bytes=" + std::to_string(from) + "-" + std::to_string(to));
        auto response = client.send(request);
        if (response.hasError()) {
            out.error = response.error();
            return out;
        }
        out.status = response.statusCode();
        out.contentType = response.header("Content-Type");
        out.contentDisposition = response.header("Content-Disposition");
        out.contentRange = response.header("Content-Range");
        out.finalUrl = response.url().empty() ? url : response.url();
        const auto& body = response.body();
        out.body.assign(body.begin(), body.end());
    } catch (const std::exception& e) {
        out.error = e.what();
    }
    return out;
}

// The account's requests: no cookies, since the tokens say who asks, and
// never through httpRequest(), whose log and DevTools records would keep them
static AC::Response sendAccountRequest(const std::string& url, const std::string& form, const std::string& bearer) {
    AC::Response out;
    try {
        Zepra::Networking::HttpClientConfig config;
        config.connectTimeoutMs = 15000;
        config.readTimeoutMs = 30000;
        config.followRedirects = false;   // a token goes to the account service only
        config.verifySsl = true;
        config.useCookies = false;
        config.userAgent = Zepra::Networking::kUserAgent;
        Zepra::Networking::HttpClient client(config);
        Zepra::Networking::HttpRequest request(
            form.empty() ? Zepra::Networking::HttpMethod::GET : Zepra::Networking::HttpMethod::POST, url);
        request.setHeader("Accept", "application/json");
        request.setHeader("Accept-Encoding", "identity");
        if (!bearer.empty()) request.setHeader("Authorization", "Bearer " + bearer);
        if (!form.empty()) {
            request.setHeader("Content-Type", "application/x-www-form-urlencoded");
            request.setBody(form);
        }
        auto response = client.send(request);
        if (response.hasError()) {
            out.error = response.error();
            return out;
        }
        out.status = response.statusCode();
        const auto& body = response.body();
        out.body.assign(body.begin(), body.end());
    } catch (const std::exception& e) {
        out.error = e.what();
    }
    return out;
}

static void initUserData() {
    std::string dir = UD::profileDir();
    g_settingsPath = dir + "/settings.ini";
    g_settings = UD::Settings::load(g_settingsPath);
    loadPacks();   // (a pack's theme may be the one in use)
    applyAppearance();
    if (uiLayout() == ZepraBrowser::Appearance::Layout::Focus) g_leftSidebarVisible = false;
    g_bookmarks = UD::BookmarkStore(dir + "/bookmarks.tsv");
    g_bookmarks.load();
    g_history = UD::HistoryStore(dir + "/history.tsv");
    g_history.load();
    g_downloads.setFetcher(fetchDownloadRange);
    g_downloads.setDownloadDir(g_settings.effectiveDownloadDir());
    g_downloads.setConnections(g_settings.effectiveConnections());
    g_downloads.setHistoryPath(dir + "/downloads.tsv");
    g_seenDownloadsVersion = g_downloads.version();   // the saved list is not news
    std::cout << "[Profile] " << dir << ": " << g_bookmarks.all().size() << " bookmarks, "
              << g_history.all().size() << " history entries, search with "
              << UD::searchEngineById(g_settings.searchEngine).name << std::endl;

    // The Ketivee account (ZEPRA_AUTH_URL in the environment: another account
    // service, https or on this machine, for development). Main only: a Local
    // account and Guest have none, and never ask the service anything
    if (isMainAccount()) {
        const char* authOverride = std::getenv("ZEPRA_AUTH_URL");
        g_account = std::make_unique<AC::Account>(AC::serverUrl(authOverride ? authOverride : ""), dir + "/account.ini",
                                                  sendAccountRequest);
        g_account->load();
    }

    // Updates: the App Store on NeolyxOS, the update manifest elsewhere
    // (ZEPRA_UPDATE_URL in the environment overrides the built-in address)
    // (none in recovery mode: g_updater stays null)
    g_updatesDir = UD::baseProfileDir() + "/updates";   // one browser, whatever the account
    const char* urlOverride = std::getenv("ZEPRA_UPDATE_URL");
    if (ZepraBrowser::Recovery::updatesAllowed()) {
        g_updater = std::make_unique<UP::Updater>(ZEPRA_VERSION_STRING, ZEPRA_BUILD_CHANNEL,
                                                  urlOverride ? urlOverride : ZEPRA_UPDATE_URL, g_updatesDir,
                                                  fetchDownloadRange);
        if (g_settings.autoUpdate) g_updater->checkAsync();
    }
    g_updateCheckedAt = std::chrono::steady_clock::now();
    std::cout << "[Updates] " << ZEPRA_VERSION_STRING << " (" << ZEPRA_BUILD_CHANNEL << "): "
              << (!g_updater ? std::string("off in recovery mode")
                  : UP::isNeolyxOS() ? "updated by the NeolyxOS App Store"
                                   : g_settings.autoUpdate ? "checking " + UP::manifestUrl(
                                         urlOverride ? urlOverride : ZEPRA_UPDATE_URL, ZEPRA_BUILD_CHANNEL)
                                                           : std::string("automatic updates are off"))
              << std::endl;
}

// -- What's New ---------------------------------------------------------------

static constexpr const char* kWhatsNewUrl = "zepra://whatsnew";

// The page itself: <resources>/whatsnew/index.html
static std::string whatsNewFileUrl() {
    std::error_code ec;
    std::string path = std::filesystem::absolute(std::filesystem::path(RESOURCE_PATH) / "whatsnew" / "index.html", ec)
                           .lexically_normal()
                           .generic_string();
    return (path.front() == '/' ? "file://" : "file:///") + path;
}

// True once per version: after the first install and after every update
// (by the App Store or by the browser itself)
static bool takeWhatsNewDue() {
    if (!isMainAccount()) return false;
    if (g_settings.lastSeenVersion == ZEPRA_VERSION_STRING) return false;
    std::error_code ec;
    std::string page = (std::filesystem::path(RESOURCE_PATH) / "whatsnew" / "index.html").string();
    if (!std::filesystem::is_regular_file(page, ec)) return false;
    g_settings.lastSeenVersion = ZEPRA_VERSION_STRING;
    saveSettings();
    return true;
}

static void setFastDownloads(bool on) {
    g_settings.fastDownloads = on;
    g_downloads.setConnections(g_settings.effectiveConnections());
    saveSettings();
}

// zepra://settings/<action> links, which the browser's own pages (What's New)
// use to change a setting. Returns true when url was one; pages from the web
// cannot use them.
static bool handleSettingsLink(const std::string& url, const std::string& fromUrl) {
    static const std::string prefix = "zepra://settings/";
    if (url.rfind(prefix, 0) != 0) return false;
    bool trusted = fromUrl.rfind("zepra://", 0) == 0 || fromUrl == whatsNewFileUrl();
    if (!trusted) {
        std::cout << "[Settings] Ignored " << url << " from " << fromUrl << std::endl;
        return true;
    }
    std::string action = url.substr(prefix.size());
    if (action == "fast-downloads/on") setFastDownloads(true);
    else if (action == "fast-downloads/off") setFastDownloads(false);
    else if (action == "auto-update/on") { g_settings.autoUpdate = true; saveSettings(); }
    else if (action == "auto-update/off") { g_settings.autoUpdate = false; saveSettings(); }
    std::cout << "[Settings] " << action << std::endl;
    return true;
}

static void recordHistoryVisit(const std::string& url, const std::string& title) {
    if (!g_settings.recordHistory || !UD::HistoryStore::isRecordable(url)) return;
    g_history.recordVisit(url, title);
    g_historyDirty = true;
}

/// A downloaded program or script waiting for the user's yes before it opens (page_dialogs.hpp)
static std::string g_openFileConfirm;

/// Opens a file, folder or link with the desktop's default application, now
static void launchExternally(const std::string& path) {
    std::thread([path]() {
#ifdef _WIN32
        // Explorer opens a folder, or a file with its default application.
        // The spawn functions join arguments with spaces, so quote the path.
        std::string quoted = "\"" + path + "\"";
        if (_spawnlp(_P_WAIT, "explorer.exe", "explorer.exe", quoted.c_str(), nullptr) == -1)
            std::cerr << "[Browser] explorer failed for " << path << std::endl;
#else
#ifdef __APPLE__
        const char* opener = "open";
#else
        const char* opener = "xdg-open";
#endif
        pid_t pid;
        const char* argv[] = {opener, path.c_str(), nullptr};
        if (posix_spawnp(&pid, opener, nullptr, nullptr, const_cast<char* const*>(argv), environ) == 0) {
            int status;
            waitpid(pid, &status, 0);
        } else {
            std::cerr << "[Browser] " << opener << " failed for " << path << std::endl;
        }
#endif
    }).detach();
}

/// Opens a file, folder or link with the desktop's default application; a
/// program or script (Downloads::isDangerousFile) asks first
static void openExternally(const std::string& path) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(path, ec) &&
        ZepraBrowser::Downloads::isDangerousFile(std::filesystem::path(path).filename().string())) {
        g_openFileConfirm = path;
        return;
    }
    launchExternally(path);
}

// ---------------------------------------------------------------------------
// Click regions
// ---------------------------------------------------------------------------

struct ChromeHit {
    float x, y, w, h;
    std::function<void()> action;
};
static std::vector<ChromeHit> g_chromeHits;      // last frame's
static std::vector<ChromeHit> g_chromeHitsNext;  // this frame's, while drawing

static void beginChromeFrame() { g_chromeHitsNext.clear(); }
static void endChromeFrame() { g_chromeHits.swap(g_chromeHitsNext); }

/// Registers a clickable rectangle; true while the mouse is over it
static bool chromeButton(float x, float y, float w, float h, std::function<void()> action) {
    g_chromeHitsNext.push_back({x, y, w, h, std::move(action)});
    bool over = hit(x, y, w, h);
    if (over) g_uiHoverHand = true;
    return over;
}

/// Runs the action of the topmost region under the point; true when one was there
static bool handleChromeClick(float mx, float my) {
    for (auto it = g_chromeHits.rbegin(); it != g_chromeHits.rend(); ++it) {
        if (mx >= it->x && mx < it->x + it->w && my >= it->y && my < it->y + it->h) {
            auto action = it->action;   // the action may redraw the list
            if (action) action();
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Text helpers
// ---------------------------------------------------------------------------

/// The string cut (at a UTF-8 boundary, by measured width) with ".." so it fits maxW
static std::string fitText(const std::string& s, float maxW, float size) {
    return ZepraBrowser::TextFit::fit(s, maxW, [size](const std::string& t) { return textWidth(t, size); });
}

static std::string displayTitle(const std::string& rawTitle, const std::string& url) {
    std::string title = UD::cleanTitle(rawTitle);
    if (!title.empty() && title != "Loading..." && title != "New Tab") return title;
    std::string host = UD::hostOf(url);
    return host.empty() ? url : host;
}

static std::string timeOfDay(std::time_t t) {
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[16];
    std::strftime(buf, sizeof buf, "%H:%M", &tm);
    return buf;
}

// ---------------------------------------------------------------------------
// Session history (Back / Forward)
// ---------------------------------------------------------------------------

static bool g_sessionHistoryNavigation = false;   // onNavigate is going back or forward
static int g_sessionHistorySteps = 0;             // how many pages that is; 0: a reload
static bool g_navigationReplaces = false;         // the navigation takes the entry of the page shown (location.replace)
static bool g_navigationByUser = false;           // a click or key in a page process led to it (which used the activation up)

// The steps the shown page and its frames made come first (Tab::joint,
// page_history.hpp): the page stays for those
static bool canStep(int direction) {
    const Tab* t = activeTab();
    if (!t) return false;
    const auto& pages = direction < 0 ? t->backStack : t->forwardStack;
    // On the way to a page back or forward, the next step goes on from there
    if (const int under = t->isLoading ? t->pendingMove.steps : 0)
        return (under < 0) != (direction < 0) || pages.size() > (size_t)std::abs(under);
    return t->joint.canGo(direction) || !pages.empty();
}
static bool canGoBack() { return canStep(-1); }
static bool canGoForward() { return canStep(1); }
/// The user's step back or forward
static void goInHistory(int delta);

// The page in a tab need not be the one of its address: until the next one is
// there it is Tab::previousUrl's
static bool showsPreviousPage(const Tab& tab) { return tab.isLoading || tab.parked || tab.pendingLoad; }

/// The URL of the page that is in a background tab
static const std::string& shownUrl(const Tab& tab) {
    return showsPreviousPage(tab) && tabHasPage(tab) && !tab.previousUrl.empty() ? tab.previousUrl : tab.url;
}

/// The address of the page in the tab changed, not its document
static void noteShownUrl(Tab& tab, const std::string& url) {
    (showsPreviousPage(tab) ? tab.previousUrl : tab.url) = url;
}

/// Loads a Back/Forward entry in the active tab, `steps` from the page shown;
/// the page goes back to where it was scrolled once it is tall enough
/// (Tab::unloaded, at commit)
static void goToHistoryPage(Tab& t, const ZepraBrowser::UserData::SessionPage& page, int steps) {
    Tab::Unloaded where;
    where.url = page.url;
    where.scrollY = page.scrollY;
    t.unloaded = std::move(where);
    g_sessionHistoryNavigation = true;
    g_sessionHistorySteps = steps;
    onNavigate(page.url);
    g_sessionHistorySteps = 0;
    g_sessionHistoryNavigation = false;
}

/// Leaves the page of the active tab for the one `pages` before it (negative)
/// or after it. Nothing happens when there are not that many.
static void goToOtherPage(int pages) {
    Tab* t = activeTab();
    const size_t count = (size_t)std::abs(pages);
    auto from = [pages](Tab& tab) -> auto& { return pages < 0 ? tab.backStack : tab.forwardStack; };
    if (!t || count == 0 || from(*t).size() < count) return;
    if (afterPausedScript(t->id, [pages] { goToOtherPage(pages); })) return;
    if (!confirmLeavingPage() || !(t = activeTab()) || from(*t).size() < count) return;   // RELEASE-HOOK WP5
    const auto& there = from(*t);
    const ZepraBrowser::UserData::SessionPage page = there[there.size() - count];
    goToHistoryPage(*t, page, pages);
}

static void goBack() {
    if (!canGoBack() || afterPausedScript(g_activeTabId, [] { goBack(); })) return;
    goInHistory(-1);
}

static void goForward() {
    if (!canGoForward() || afterPausedScript(g_activeTabId, [] { goForward(); })) return;
    goInHistory(1);
}

/// Called by onNavigate before the tab's URL changes
static void noteNavigation(Tab& tab, const std::string& url) {
    if (!tab.isLoading) {   // (one that was still under way showed nothing)
        tab.previousUrl = tab.url;
        tab.previousTitle = tab.title;
    }
    tab.pendingMove = {};
    if (g_sessionHistoryNavigation) tab.pendingMove.steps = g_sessionHistorySteps;
    else tab.pendingMove.push = !g_navigationReplaces && !tab.previousUrl.empty() && tab.previousUrl != url;
}

/// The page the tab was on its way to is there (its address is Tab::url)
static void navigationAccepted(Tab& tab);   // page_history.hpp
/// The entries the page of a tab made become pages of the tab: it is unloaded
static void keepOwnEntries(Tab& tab);

/// It does not come: the page shown stays (its address is Tab::url again)
static void navigationDropped(Tab& tab) {
    tab.pendingMove = {};
    tab.nextFromPost = tab.fromPost;
    tab.nextUserActed = tab.userActed;
    if (tab.unloaded && tab.unloaded->url != tab.url) tab.unloaded.reset();   // where to scroll in that one
}

// ---------------------------------------------------------------------------
// Bookmarks of the current page
// ---------------------------------------------------------------------------

static bool currentPageBookmarkable() {
    return !g_currentUrl.empty() && g_currentUrl.rfind("zepra://", 0) != 0;
}

static bool isCurrentPageBookmarked() { return currentPageBookmarkable() && g_bookmarks.contains(g_currentUrl); }

static void toggleBookmarkForCurrentPage() {
    if (!currentPageBookmarkable()) return;
    bool now = g_bookmarks.toggle(g_currentUrl, displayTitle(g_pageTitle, g_currentUrl));
    g_bookmarks.save();
    std::cout << "[Bookmarks] " << (now ? "Added " : "Removed ") << g_currentUrl << std::endl;
    // Where it went, for anyone who does not see the bar
    showNotice(!now ? "Bookmark removed"
               : g_settings.showBookmarksBar ? "Saved to your bookmarks bar"
                                             : "Saved. Bookmarks are in the sidebar");
}

// ---------------------------------------------------------------------------
// Panels
// ---------------------------------------------------------------------------

enum class PanelField { NoField, HistorySearch, HomePage, Account, BookmarkSearch, TabSearch };   // Account: accounts_ui.hpp has its fields
static PanelField g_panelField = PanelField::NoField;
static std::string g_historyQuery;
static std::string g_homePageInput;
static std::string g_bookmarkQuery;
static std::string g_tabQuery;
static float g_panelScroll = 0;
static float g_panelContentHeight = 0;
static const float kPanelWidth = 340;

static bool panelOpen() { return g_activeSidebarPanel != SidebarPanel::NoPanel; }

static void openPanel(SidebarPanel panel) {
    accountPanelClosed();
    g_activeSidebarPanel = panel;
    g_panelScroll = 0;
    g_panelField = PanelField::NoField;
    if (panel == SidebarPanel::Settings) g_homePageInput = g_settings.homePage;
    if (panel == SidebarPanel::History) g_panelField = PanelField::HistorySearch;
    if (panel == SidebarPanel::Tabs) {
        g_panelField = PanelField::TabSearch;
        g_tabQuery.clear();
    }
    if (panel == SidebarPanel::Bookmarks) g_bookmarkQuery.clear();
    g_addressFocused = false;
}

static void closePanel() {
    accountPanelClosed();
    g_activeSidebarPanel = SidebarPanel::NoPanel;
    g_panelField = PanelField::NoField;
}

static void togglePanel(SidebarPanel panel) {
    if (g_activeSidebarPanel == panel) closePanel();
    else openPanel(panel);
}

static float panelX() { return getSidebarOffset() + 8; }

/// The button at the top left, and its shortcut
static void toggleSidebar() {
    g_leftSidebarVisible = !g_leftSidebarVisible;
    if (!g_leftSidebarVisible) closePanel();
}

/// The rows of a panel that have a menu of their own, as drawn in the last frame
struct PanelRowRect {
    float x = 0, y = 0, w = 0, h = 0;
    int tabId = 0;
    std::string bookmark;
};
static std::vector<PanelRowRect> g_panelRows;

static PanelRowRect panelRowAt(float mx, float my) {
    for (const PanelRowRect& row : g_panelRows) {
        if (mx >= row.x && mx < row.x + row.w && my >= row.y && my < row.y + row.h) return row;
    }
    return {};
}

/// Starts a download and shows the downloads panel
static void startDownload(const std::string& url) {
    // The page's site decides (a link on it), else the file's own site
    std::string from = (g_currentUrl.rfind("http", 0) == 0) ? g_currentUrl : url;
    if (!siteAllowsDownloads(from)) {
        showNotice("Download blocked: " + UD::hostOf(from) + " may not download files");
        return;
    }
    std::cout << "[Downloads] " << url << std::endl;
    g_downloads.start(url);
    openPanel(SidebarPanel::Downloads);
}

// Colours of the panels (light, with the browser's violet accent)
namespace PanelColor {
static const uint32_t bg = 0xFBF8FC, border = 0xDDD0E3, text = 0x2A2233, sub = 0x5E5168, faint = 0x85778E,
                      hover = 0xF1EAF8, danger = 0xC4304A, field = 0xFFFFFF;
static uint32_t accent = 0x7C4DEB, accentSoft = 0xEDE5FD;   // the user's choice (applyAppearance)
}

// A small rounded button with a label; returns its width
static float panelTextButton(float x, float y, const std::string& label, std::function<void()> action,
                             bool primary = false, bool danger = false) {
    float w = textWidth(label, 12.0f) + 20, h = 26;
    bool over = chromeButton(x, y, w, h, std::move(action));
    uint32_t bg = primary ? PanelColor::accent : (over ? PanelColor::hover : 0xFFFFFF);
    gfx::rrect(x, y, w, h, 8, bg);
    if (!primary) Glass::outline(x, y, w, h, 8, PanelColor::border);
    uint32_t fg = primary ? 0xFFFFFF : danger ? PanelColor::danger : PanelColor::text;
    text(label, x + 10, y + 17, fg, 12.0f);
    return w;
}

// A one-line text field
static void panelTextField(float x, float y, float w, PanelField field, const std::string& value,
                           const std::string& placeholder) {
    bool focused = g_panelField == field;
    chromeButton(x, y, w, 30, [field]() { g_panelField = field; g_addressFocused = false; });
    gfx::rrect(x, y, w, 30, 10, PanelColor::field, 235);
    Glass::outline(x, y, w, 30, 10, focused ? PanelColor::accent : PanelColor::border, 255, focused ? 1.5f : 1);
    float tx = x + 10;
    if (value.empty()) {
        text(placeholder, tx, y + 20, PanelColor::faint, 12.0f);
    } else {
        // The end of a long value stays in view
        std::string shown = value;
        while (textWidth(shown, 12.0f) > w - 22 && !shown.empty()) shown.erase(shown.begin());
        text(shown, tx, y + 20, PanelColor::text, 12.0f);
        tx += textWidth(shown, 12.0f);
    }
    if (focused && (g_cursorBlink++ / 30) % 2 == 0) gfx::rect(value.empty() ? x + 10 : tx + 1, y + 7, 1.5f, 16, PanelColor::text);
}

// A site's icon (its favicon, else a round letter icon), 24px
static void siteIcon(float x, float y, const std::string& url) { drawSiteIcon(url, x, y, 24); }

// A list row: icon, title, a second line, and a remove button on hover. Returns the row height.
static float panelRow(float x, float y, float w, const std::string& url, const std::string& title,
                      const std::string& sub, std::function<void()> open, std::function<void()> removeAction) {
    const float h = 46;
    bool over = chromeButton(x, y, w, h, std::move(open));
    if (over) gfx::rrect(x, y, w, h, 12, 0xFFFFFF, 190);
    siteIcon(x + 8, y + 11, url);
    float textW = w - 50 - (over && removeAction ? 30 : 0);
    text(fitText(title, textW, 13.0f), x + 42, y + 20, PanelColor::text, 13.0f);
    text(fitText(sub, textW, 11.0f), x + 42, y + 36, PanelColor::sub, 11.0f);
    if (over && removeAction) {
        float bx = x + w - 30, by = y + 11;
        bool overX = chromeButton(bx, by, 24, 24, std::move(removeAction));
        if (overX) gfx::circle(bx + 12, by + 12, 12, 0xE7DAEA);
        svg("ui-close.svg", bx + 4, by + 4, 16, overX ? PanelColor::danger : PanelColor::sub);
    }
    return h;
}

static void panelSectionLabel(float x, float y, const std::string& label) {
    text(label, x, y + 12, PanelColor::sub, 11.0f);
}

// -- Bookmarks ---------------------------------------------------------------

static bool containsIgnoringCase(const std::string& where, const std::string& what) {
    auto lower = [](unsigned char c) { return std::tolower(c); };
    return std::search(where.begin(), where.end(), what.begin(), what.end(),
                       [&](char a, char b) { return lower((unsigned char)a) == lower((unsigned char)b); }) != where.end();
}

static float drawToggleRow(float x, float y, float w, const std::string& label, bool on, std::function<void()> toggle);

static void toggleBookmarksBar() {
    g_settings.showBookmarksBar = !g_settings.showBookmarksBar;
    saveSettings();
}

static float drawBookmarksPanel(float x, float y, float w) {
    float y0 = y;
    if (currentPageBookmarkable()) {
        bool marked = isCurrentPageBookmarked();
        panelTextButton(x + 6, y, marked ? "Remove this page" : "Bookmark this page", []() { toggleBookmarkForCurrentPage(); },
                        !marked, marked);
        y += 36;
    }
    y += drawToggleRow(x + 6, y, w - 12, "Show them in a bar at the top", g_settings.showBookmarksBar, []() { toggleBookmarksBar(); });
    y += 8;
    if (g_bookmarks.all().empty()) {
        text("No bookmarks yet.", x + 6, y + 16, PanelColor::text, 13.0f);
        text(fitText("Click the star in the address bar, or press " + shortcutKeysFor("bookmark.toggle") + ".", w - 12, 12.0f),
             x + 6, y + 37, PanelColor::sub, 12.0f);
        return y + 50 - y0;
    }
    bool any = false;
    for (const auto& b : g_bookmarks.all()) {
        if (!g_bookmarkQuery.empty() && !containsIgnoringCase(b.title, g_bookmarkQuery) &&
            !containsIgnoringCase(b.url, g_bookmarkQuery)) {
            continue;
        }
        any = true;
        std::string url = b.url;
        const float h = panelRow(x, y, w, b.url, displayTitle(b.title, b.url), UD::hostOf(b.url).empty() ? b.url : UD::hostOf(b.url),
                                 [url]() { onNavigate(url); },
                                 [url]() { g_bookmarks.remove(url); g_bookmarks.save(); });
        g_panelRows.push_back({x, y, w, h, 0, url});
        y += h;
    }
    if (!any) {
        text("Nothing matches.", x + 6, y + 16, PanelColor::sub, 12.0f);
        y += 30;
    }
    return y - y0;
}

// -- Tabs --------------------------------------------------------------------

static bool tabMatches(const std::string& title, const std::string& url) {
    return g_tabQuery.empty() || containsIgnoringCase(title, g_tabQuery) || containsIgnoringCase(url, g_tabQuery);
}

/// Every open tab (pinned ones first), then the ones closed lately
static float drawTabsPanel(float x, float y, float w) {
    float y0 = y;
    const float h = 42;
    int pinned = 0, shown = 0;
    for (const Tab& tab : g_tabs) pinned += tab.pinned;
    bool openLabel = false, pinnedLabel = false;
    for (const Tab& tab : g_tabs) {
        const std::string title = isStartTab(tab) ? std::string("New Tab") : displayTitle(tab.title, tab.url);
        if (!tabMatches(title, tab.url)) continue;
        if (tab.pinned && !pinnedLabel) {
            pinnedLabel = true;
            panelSectionLabel(x + 6, y, "Pinned");
            y += 20;
        } else if (!tab.pinned && pinned && !openLabel) {
            openLabel = true;
            y += 6;
            panelSectionLabel(x + 6, y, "Open");
            y += 20;
        }
        shown++;
        const int id = tab.id;
        const bool active = id == g_activeTabId;
        const bool over = chromeButton(x, y, w, h, [id]() { closePanel(); onSelectTab(id); });
        g_panelRows.push_back({x, y, w, h, id, ""});
        if (active) {
            gfx::rrect(x, y + 1, w, h - 2, 12, PanelColor::accent, 30);
            Glass::outline(x, y + 1, w, h - 2, 12, PanelColor::accent, 90);
        } else if (over) {
            gfx::rrect(x, y + 1, w, h - 2, 12, 0xFFFFFF, 190);
        }
        drawTabIcon(tab, x + 12, y + 13);
        float right = x + w - 10;
        if (over) {
            const float bx = x + w - 32;
            const bool overX = chromeButton(bx, y + 9, 24, 24, [id]() { onCloseTab(id); });
            if (overX) gfx::circle(bx + 12, y + 21, 12, PanelColor::text, 26);
            svg("ui-close.svg", bx + 4, y + 13, 16, overX ? PanelColor::danger : PanelColor::sub);
            right = bx - 4;
        }
        const auto audio = tabAudioIcon(id);
        if (audio != ZepraBrowser::TabAudio::Icon::Quiet) {
            const float bx = right - 24;
            if (chromeButton(bx, y + 9, 24, 24, [id]() { toggleTabMuted(id); })) gfx::circle(bx + 12, y + 21, 12, PanelColor::text, 26);
            svg(audio == ZepraBrowser::TabAudio::Icon::Muted ? "ui-speaker-muted.svg" : "ui-speaker.svg", bx + 4, y + 13, 16, PanelColor::accent);
            right = bx - 4;
        }
        const std::string host = tab.url.rfind("zepra:", 0) == 0 ? std::string() : UD::hostOf(tab.url);
        text(fitText(title, right - x - 38, 13.0f), x + 38, y + (host.empty() ? 26 : 18), PanelColor::text, 13.0f);
        if (!host.empty()) text(fitText(host, right - x - 38, 11.0f), x + 38, y + 33, PanelColor::sub, 11.0f);
        y += h;
    }
    bool closedLabel = false;
    for (size_t i = 0; i < closedTabCount(); i++) {
        const auto& page = closedTabPage(i);
        const std::string title = displayTitle(page.title, page.url);
        if (!tabMatches(title, page.url)) continue;
        if (!closedLabel) {
            closedLabel = true;
            y += 10;
            panelSectionLabel(x + 6, y, "Recently closed");
            y += 20;
        }
        shown++;
        const bool over = chromeButton(x, y, w, 34, [i]() { closePanel(); reopenClosedTabAt(i); });
        if (over) gfx::rrect(x, y, w, 34, 12, 0xFFFFFF, 190);
        drawSiteIcon(page.url, x + 12, y + 9, 16);
        text(fitText(title, w - 50, 13.0f), x + 38, y + 21.5f, PanelColor::sub, 13.0f);
        y += 34;
    }
    if (!shown) {
        text("No tab matches.", x + 6, y + 16, PanelColor::sub, 12.0f);
        y += 30;
    }
    return y - y0;
}

// -- History -----------------------------------------------------------------

static float drawHistoryPanel(float x, float y, float w) {
    float y0 = y;
    auto entries = g_history.search(g_historyQuery, 400);
    if (entries.empty()) {
        text(g_historyQuery.empty() ? "No history yet." : "Nothing matches.", x, y + 16, PanelColor::sub, 12.0f);
        return 40;
    }
    std::string lastDay;
    std::time_t now = std::time(nullptr);
    for (const auto& e : entries) {
        std::string day = UD::HistoryStore::dayLabel(e.lastVisit, now);
        if (day != lastDay) {
            if (!lastDay.empty()) y += 6;
            panelSectionLabel(x + 4, y, day);
            y += 20;
            lastDay = day;
        }
        std::string url = e.url;
        std::string sub = timeOfDay(e.lastVisit) + "  " + (UD::hostOf(url).empty() ? url : UD::hostOf(url));
        y += panelRow(x, y, w, e.url, displayTitle(e.title, e.url), sub, [url]() { onNavigate(url); },
                      [url]() { g_history.remove(url); saveHistoryNow(); });
    }
    return y - y0;
}

// -- Downloads ---------------------------------------------------------------

static float drawDownloadsPanel(float x, float y, float w) {
    float y0 = y;
    auto list = g_downloads.list();
    g_seenDownloadsVersion = g_downloads.version();
    if (list.empty()) {
        text("No downloads yet.", x, y + 16, PanelColor::sub, 12.0f);
        text("Files you download are saved to", x, y + 40, PanelColor::faint, 12.0f);
        text(fitText(g_downloads.downloadDir(), w, 12.0f), x, y + 58, PanelColor::faint, 12.0f);
        return 70;
    }
    for (const auto& d : list) {
        const float h = 74;
        bool over = hit(x, y, w, h);
        gfx::rrect(x, y, w, h - 6, 8, over ? PanelColor::hover : 0xFFFFFF);
        Glass::outline(x, y, w, h - 6, 8, PanelColor::border);
        // File badge: the extension
        std::string ext = d.filename.find('.') != std::string::npos ? d.filename.substr(d.filename.rfind('.') + 1) : "";
        if (ext.size() > 4) ext = ext.substr(0, 4);
        for (char& c : ext) c = (char)std::toupper((unsigned char)c);
        gfx::rrect(x + 10, y + 12, 34, 40, 5, d.state == DL::State::Completed ? PanelColor::accentSoft : 0xF0ECF2);
        text(ext.empty() ? "FILE" : ext, x + 27 - textWidth(ext.empty() ? "FILE" : ext, 9.0f) / 2, y + 36,
             PanelColor::accent, 9.0f);

        float tx = x + 54, tw = w - 64;
        text(fitText(d.filename.empty() ? d.url : d.filename, tw - 60, 13.0f), tx, y + 22,
             d.state == DL::State::Cancelled || d.state == DL::State::Failed ? PanelColor::sub : PanelColor::text, 13.0f);

        std::string status;
        switch (d.state) {
            case DL::State::Starting: status = "Starting..."; break;
            case DL::State::InProgress:
                status = DL::formatBytes(d.received) + (d.total > 0 ? " of " + DL::formatBytes(d.total) : "");
                if (d.bytesPerSecond > 0) status += "  -  " + DL::formatBytes((int64_t)d.bytesPerSecond) + "/s";
                if (d.connections > 1) status += "  -  " + std::to_string(d.connections) + " at once";
                break;
            case DL::State::Completed:
                status = d.awaitingKeep ? "This type of file can harm your computer"
                                        : DL::formatBytes(d.received) + "  -  " + UD::hostOf(d.url);
                break;
            case DL::State::Failed: status = "Failed: " + d.error; break;
            case DL::State::Cancelled: status = "Cancelled"; break;
        }
        text(fitText(status, tw, 11.0f), tx, y + 40,
             d.state == DL::State::Failed || d.awaitingKeep ? PanelColor::danger : PanelColor::sub, 11.0f);

        if (d.active()) {
            // Progress bar; a sliding stripe while the size is unknown
            float bw = tw - 4, by = y + 50;
            gfx::rrect(tx, by, bw, 5, 2.5f, 0xE6DDEA);
            double p = d.progress();
            if (p >= 0) {
                gfx::rrect(tx, by, std::max(5.0f, (float)(bw * p)), 5, 2.5f, PanelColor::accent);
            } else {
                float t = (float)((g_cursorBlink % 90) / 90.0);
                gfx::rrect(tx + (bw - bw * 0.3f) * t, by, bw * 0.3f, 5, 2.5f, PanelColor::accent);
            }
            int id = d.id;
            float bx = x + w - 30;
            bool overX = chromeButton(bx, y + 6, 24, 24, [id]() { g_downloads.cancel(id); });
            if (overX) gfx::circle(bx + 12, y + 18, 12, 0xE7DAEA);
            svg("ui-close.svg", bx + 5, y + 11, 14, overX ? PanelColor::danger : PanelColor::sub);
        } else {
            int id = d.id;
            std::string path = d.path;
            float bx = x + w - 30;
            bool overX = chromeButton(bx, y + 6, 24, 24, [id]() { g_downloads.remove(id); });
            if (over || overX) {
                if (overX) gfx::circle(bx + 12, y + 18, 12, 0xE7DAEA);
                svg("ui-close.svg", bx + 5, y + 11, 14, overX ? PanelColor::danger : PanelColor::faint);
            }
            if (d.state == DL::State::Completed && d.awaitingKeep) {
                // A program or script: saved as "<name>.part" until the user keeps it
                float kx = tx;
                bool overKeep = chromeButton(kx - 2, y + 44, textWidth("Keep", 11.0f) + 6, 18, [id]() { g_downloads.keep(id); });
                text("Keep", kx, y + 57, overKeep ? PanelColor::accent : PanelColor::text, 11.0f);
                kx += textWidth("Keep", 11.0f) + 18;
                bool overDiscard = chromeButton(kx - 2, y + 44, textWidth("Discard", 11.0f) + 6, 18, [id]() { g_downloads.discard(id); });
                text("Discard", kx, y + 57, overDiscard ? PanelColor::danger : PanelColor::sub, 11.0f);
            } else if (d.state == DL::State::Completed) {
                // The row opens the file; "Show in folder" opens its folder
                float lx = tx + tw - textWidth("Show in folder", 11.0f);
                bool overFolder = chromeButton(lx - 4, y + 44, textWidth("Show in folder", 11.0f) + 8, 18, [path]() {
                    openExternally(std::filesystem::path(path).parent_path().string());
                });
                text("Show in folder", lx, y + 57, overFolder ? PanelColor::accent : PanelColor::sub, 11.0f);
                g_chromeHitsNext.insert(g_chromeHitsNext.end() - 2, ChromeHit{x, y, w, h - 6, [path]() { openExternally(path); }});
            } else {
                std::string url = d.url;
                bool overRetry = chromeButton(tx, y + 44, textWidth("Retry", 11.0f) + 4, 18, [url]() { startDownload(url); });
                text("Retry", tx, y + 57, overRetry ? PanelColor::accent : PanelColor::sub, 11.0f);
            }
        }
        y += h;
    }
    return y - y0;
}

// -- Settings ----------------------------------------------------------------

static float drawToggleRow(float x, float y, float w, const std::string& label, bool on, std::function<void()> flip) {
    bool over = chromeButton(x, y, w, 34, std::move(flip));
    if (over) gfx::rrect(x - 6, y, w + 12, 34, 8, PanelColor::hover);
    text(label, x, y + 22, PanelColor::text, 13.0f);
    float sx = x + w - 40, sy = y + 8;
    gfx::rrect(sx, sy, 36, 18, 9, on ? PanelColor::accent : 0xCFC6D3);
    gfx::circle(on ? sx + 27 : sx + 9, sy + 9, 7, 0xFFFFFF);
    return 36;
}

static float drawSettingsPanel(float x, float y, float w) {
    float y0 = y;
    panelSectionLabel(x, y, "SEARCH ENGINE");
    y += 22;
    text(fitText("Used for searches from the address bar and the start page.", w, 11.0f), x, y + 10,
         PanelColor::faint, 11.0f);
    y += 22;
    for (const auto& engine : UD::searchEngines()) {
        bool selected = engine.id == g_settings.searchEngine;
        std::string id = engine.id;
        bool over = chromeButton(x, y, w, 32, [id]() {
            g_settings.searchEngine = id;
            saveSettings();
        });
        if (selected) gfx::rrect(x - 6, y, w + 12, 32, 8, PanelColor::accentSoft);
        else if (over) gfx::rrect(x - 6, y, w + 12, 32, 8, PanelColor::hover);
        gfx::circle(x + 9, y + 16, 8, selected ? PanelColor::accent : 0xCFC6D3);
        gfx::circle(x + 9, y + 16, selected ? 3.5f : 6.5f, 0xFFFFFF);
        text(engine.name, x + 26, y + 21, PanelColor::text, 13.0f);
        std::string host = UD::hostOf(engine.queryUrl);
        text(fitText(host, w - 140, 11.0f), x + w - textWidth(fitText(host, w - 140, 11.0f), 11.0f), y + 21,
             PanelColor::faint, 11.0f);
        y += 33;
    }

    y += 14;
    panelSectionLabel(x, y, "HOME PAGE");
    y += 22;
    panelTextField(x, y, w, PanelField::HomePage, g_homePageInput, "zepra://start");
    y += 38;
    float bx = x;
    bx += panelTextButton(bx, y, "Save", []() {
        std::string v = g_homePageInput;
        while (!v.empty() && std::isspace((unsigned char)v.back())) v.pop_back();
        while (!v.empty() && std::isspace((unsigned char)v.front())) v.erase(v.begin());
        g_settings.homePage = v.empty() ? "zepra://start" : parseSmartUrl(v);
        g_homePageInput = g_settings.homePage;
        g_panelField = PanelField::NoField;
        saveSettings();
    }, true) + 8;
    bx += panelTextButton(bx, y, "Use start page", []() {
        g_settings.homePage = g_homePageInput = "zepra://start";
        saveSettings();
    }) + 8;
    if (currentPageBookmarkable()) {
        panelTextButton(bx, y, "Use current page", []() {
            g_settings.homePage = g_homePageInput = g_currentUrl;
            saveSettings();
        });
    }
    y += 40;

    y += 10;
    panelSectionLabel(x, y, "APPEARANCE AND PRIVACY");
    y += 22;
    y += drawToggleRow(x, y, w, "Show bookmarks bar", g_settings.showBookmarksBar, []() { toggleBookmarksBar(); });
    {
        const float cw = panelTextButton(x, y + 2, "Customize Zepra", []() { openPanel(SidebarPanel::Customize); }, true);
        if (ZepraBrowser::Recovery::extensionsAllowed())
            panelTextButton(x + cw + 8, y + 2, "Extensions", []() { closePanel(); onNavigate(ZepraBrowser::Packs::kPageUrl); });
    }
    y += 38;
    y += drawToggleRow(x, y, w, "Glass effects", g_settings.glassEffects, []() {
        g_settings.glassEffects = !g_settings.glassEffects;
        saveSettings();
    });
    y += drawToggleRow(x, y, w, "Smooth motion", g_settings.smoothMotion, []() {
        g_settings.smoothMotion = !g_settings.smoothMotion;
        saveSettings();
    });
    y += drawToggleRow(x, y, w, "Save browsing history", g_settings.recordHistory, []() {
        g_settings.recordHistory = !g_settings.recordHistory;
        saveSettings();
    });

    y += 14;
    panelSectionLabel(x, y, "DOWNLOADS");
    y += 22;
    std::string dir = g_settings.effectiveDownloadDir();
    text(fitText(dir, w - 70, 12.0f), x, y + 17, PanelColor::text, 12.0f);
    panelTextButton(x + w - 56, y, "Open", [dir]() {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        openExternally(dir);
    });
    y += 40;
    y += drawToggleRow(x, y, w, "Fast downloads", g_settings.fastDownloads, []() {
        setFastDownloads(!g_settings.fastDownloads);
    });
    text(fitText(g_settings.fastDownloads ? "Big files download over several connections at once."
                                          : "Off: each download uses one connection.", w, 11.0f),
         x, y + 6, PanelColor::faint, 11.0f);
    y += 18;
    if (g_settings.fastDownloads) {
        text("Connections", x, y + 18, PanelColor::text, 12.0f);
        float cx = x + w;
        for (int n : {16, 8, 4, 2}) {
            std::string label = std::to_string(n);
            float cw = textWidth(label, 12.0f) + 20;
            cx -= cw;
            bool selected = g_settings.downloadConnections == n;
            bool over = chromeButton(cx, y + 2, cw, 24, [n]() {
                g_settings.downloadConnections = n;
                g_downloads.setConnections(g_settings.effectiveConnections());
                saveSettings();
            });
            gfx::rrect(cx, y + 2, cw, 24, 6, selected ? PanelColor::accent : over ? PanelColor::hover : 0xFFFFFF);
            if (!selected) Glass::outline(cx, y + 2, cw, 24, 6, PanelColor::border);
            text(label, cx + 10, y + 18, selected ? 0xFFFFFF : PanelColor::text, 12.0f);
            cx -= 6;
        }
        y += 32;
    }

    y += 14;
    panelSectionLabel(x, y, "STARTUP");
    y += 22;
    y += drawToggleRow(x, y, w, "Reopen tabs from last time", g_settings.restoreSession, []() {
        g_settings.restoreSession = !g_settings.restoreSession;
        saveSettings();
    });
    text(fitText("Otherwise the start page offers them.", w, 11.0f), x, y + 6, PanelColor::faint, 11.0f);
    y += 18;

    y += 14;
    panelSectionLabel(x, y, "MEDIA");
    y += 22;
    y += drawToggleRow(x, y, w, "Let sites play sound by themselves", g_settings.autoplay == "allow", []() {
        g_settings.autoplay = g_settings.autoplay == "allow" ? "block-audio" : "allow";
        saveSettings();
    });
    text(fitText("Otherwise sound waits for a click; allow sites one by one in the site panel.", w, 11.0f), x, y + 6,
         PanelColor::faint, 11.0f);
    y += 18;

    y += 14;
    panelSectionLabel(x, y, "MEMORY");
    y += 22;
    y += drawToggleRow(x, y, w, "Unload unused tabs", g_settings.unloadTabs, []() {
        g_settings.unloadTabs = !g_settings.unloadTabs;
        saveSettings();
    });
    text(fitText("After 10 minutes, or sooner when memory is low.", w, 11.0f), x, y + 6, PanelColor::faint, 11.0f);
    y += 18;

    if (ZepraBrowser::Recovery::updatesAllowed()) {
        y += 14;
        panelSectionLabel(x, y, "UPDATES");
        y += 22;
        text(std::string("Zepra ") + ZEPRA_VERSION_STRING + "  (" + ZEPRA_BUILD_CHANNEL + ")", x, y + 14,
             PanelColor::text, 13.0f);
        y += 22;
        UP::State us = g_updater ? g_updater->state() : UP::State{};
        if (us.status == UP::Phase::Idle && !g_settings.autoUpdate && !UP::isNeolyxOS()) us.status = UP::Phase::Disabled;
        uint32_t statusColor = us.status == UP::Phase::Failed ? PanelColor::danger
                             : us.status == UP::Phase::Ready  ? PanelColor::accent
                                                               : PanelColor::sub;
        text(fitText(UP::describe(us), w, 12.0f), x, y + 12, statusColor, 12.0f);
        y += 20;
        if (us.status == UP::Phase::Downloading && us.progress >= 0) {
            gfx::rrect(x, y + 2, w, 4, 2, 0xE7DDF0);
            gfx::rrect(x, y + 2, std::max(4.0f, (float)(w * us.progress)), 4, 2, PanelColor::accent);
            y += 12;
        }
        if (!UP::isNeolyxOS()) {
            y += drawToggleRow(x, y, w, "Update automatically", g_settings.autoUpdate, []() {
                g_settings.autoUpdate = !g_settings.autoUpdate;
                saveSettings();
                if (g_settings.autoUpdate && g_updater) g_updater->checkAsync();
            });
        }
        y += 4;
        bx = x;
        if (!UP::isNeolyxOS() && us.status != UP::Phase::Checking && us.status != UP::Phase::Downloading) {
            bx += panelTextButton(bx, y, "Check now", []() {
                if (g_updater) g_updater->checkAsync();
            }, true) + 8;
        }
        bx += panelTextButton(bx, y, "What's new", []() { onNavigate(kWhatsNewUrl); }) + 8;
        if (us.status == UP::Phase::Ready && !us.packagePath.empty()) {
            std::string folder = std::filesystem::path(us.packagePath).parent_path().string();
            panelTextButton(bx, y, "Show package", [folder]() { openExternally(folder); });
        }
        y += 40;
    }

    y += 10;
    y += drawSiteSettingsSection(x, y, w);

    y += 10;
    panelSectionLabel(x, y, "CLEAR BROWSING DATA");
    y += 22;
    bx = x;
    bx += panelTextButton(bx, y, "Clear history", []() { g_history.clear(); saveHistoryNow(); }, false, true) + 8;
    panelTextButton(bx, y, "Clear downloads list", []() { g_downloads.clearFinished(); }, false, true);
    y += 34;
    bx = x;
    bx += panelTextButton(x, y, "Remove all bookmarks", []() { g_bookmarks.clear(); g_bookmarks.save(); }, false, true) + 8;
    panelTextButton(bx, y, "Clear cached files", []() { ZepraBrowser::HttpCache::shared().clear(); }, false, true);
    y += 44;

    text("Settings are saved in", x, y + 10, PanelColor::faint, 11.0f);
    text(fitText(g_settingsPath, w, 11.0f), x, y + 26, PanelColor::faint, 11.0f);
    y += 36;
    return y - y0;
}

// -- Help --------------------------------------------------------------------

/// A new issue on GitHub, filled in with the version, the system and the last
/// crash, in the system's browser. The tester reads it and submits it, or not.
static void reportProblem() {
    namespace CL = ZepraBrowser::CrashLog;
    CL::Report report = CL::problemReport(ZEPRA_VERSION_STRING, CL::systemName(),
                                          CL::readLast(UD::profileDir() + "/crash.log"));
    if (!report.clipboard.empty()) {
        ZepraBrowser::Clipboard::instance().copy(report.clipboard);
        showNotice("The crash log is on your clipboard: paste it into the report");
    }
    openExternally(report.url);
}

// The shortcut table's rows (browser_shortcuts.hpp): keys, what they do
static std::vector<std::pair<std::string, std::string>> shortcutHelpRows();

static float drawHelpPanel(float x, float y, float w) {
    static const std::vector<std::pair<std::string, std::string>> keys = shortcutHelpRows();
    float y0 = y;
    panelTextButton(x, y, "What's new in Zepra", []() { onNavigate(kWhatsNewUrl); }, true);
    y += 40;
    panelTextButton(x, y, "Report a problem", []() { reportProblem(); });
    y += 40;
    panelSectionLabel(x, y, "KEYBOARD SHORTCUTS");
    y += 24;
    for (const auto& [k, what] : keys) {
        float kw = std::min(textWidth(k, 11.0f) + 12, w * 0.6f);
        text(fitText(what, w - kw - 8, 12.0f), x, y + 14, PanelColor::text, 12.0f);
        gfx::rrect(x + w - kw, y, kw, 20, 5, 0xEFE8F1);
        text(fitText(k, kw - 12, 11.0f), x + w - kw + 6, y + 14, PanelColor::sub, 11.0f);
        y += 28;
    }
    y += 12;
    text("Zepra Browser " ZEPRA_VERSION_STRING, x, y + 10, PanelColor::faint, 11.0f);
    return y + 20 - y0;
}

// -- Account -------------------------------------------------------------------

static void startAccountSignIn(bool signUp) {
    if (!g_account) return;
    std::string url = g_account->begin(signUp);
    if (url.empty()) return;   // the panel says why
    closePanel();              // it would cover the page to fill in
    openNewTab(url);
}

/// zepra://auth/callback was opened; true when it answers the sign-in the user started
static bool handleAccountCallback(const std::string& url) {
    if (!g_account || !g_account->handleCallback(url)) return false;
    g_leftSidebarVisible = true;
    openPanel(SidebarPanel::Account);
    return true;
}

static float drawKetiveeAccount(float x, float y, float w) {
    float y0 = y;
    AC::State account = g_account ? g_account->state() : AC::State{};
    auto line = [&](const std::string& s, uint32_t color) {
        text(fitText(s, w, 12.0f), x, y + 12, color, 12.0f);
        y += 20;
    };

    if (account.phase == AC::Phase::SignedIn) {
        const AC::Profile& who = account.profile;
        std::string name = who.name.empty() ? who.email : who.name;
        gfx::circle(x + 24, y + 26, 24, PanelColor::accent);
        // The first letter, whole when it takes several bytes
        size_t letterEnd = 1;
        while (letterEnd < name.size() && ((unsigned char)name[letterEnd] & 0xC0) == 0x80) letterEnd++;
        std::string letter = name.substr(0, letterEnd);
        if (letter.size() == 1) letter[0] = (char)std::toupper((unsigned char)letter[0]);
        text(letter, x + 24 - textWidth(letter, 20.0f) / 2, y + 33, 0xFFFFFF, 20.0f);
        text(fitText(name, w - 62, 14.0f), x + 62, y + 22, PanelColor::text, 14.0f);
        text(fitText(who.email, w - 62, 12.0f), x + 62, y + 42, PanelColor::sub, 12.0f);
        y += 68;
        float bx = x + panelTextButton(x, y, "Manage account", []() { openNewTab("https://account.ketivee.com"); }) + 8;
        panelTextButton(bx, y, "Sign out", []() { g_account->signOut(); }, false, true);
        y += 40;
        line("Signing out here keeps you signed in on", PanelColor::faint);
        line("Ketivee websites.", PanelColor::faint);
        return y - y0;
    }

    if (account.phase == AC::Phase::SigningIn) {
        line("Signing in...", PanelColor::sub);
        return y - y0;
    }
    if (account.phase == AC::Phase::WaitingForBrowser) {
        line("Finish in the Ketivee tab. Zepra signs you in", PanelColor::sub);
        line("when you are done there.", PanelColor::sub);
        y += 8;
        panelTextButton(x, y, "Cancel", []() { g_account->cancel(); });
        y += 40;
        return y - y0;
    }

    line("Use your Ketivee account in Zepra.", PanelColor::text);
    y += 8;
    float bx = x + panelTextButton(x, y, "Create account", []() { startAccountSignIn(true); }, true) + 8;
    panelTextButton(bx, y, "Sign in", []() { startAccountSignIn(false); });
    y += 40;
    if (!account.error.empty()) {
        // Wrapped at spaces
        std::istringstream words(account.error);
        std::string word, row;
        while (words >> word) {
            std::string longer = row.empty() ? word : row + " " + word;
            if (!row.empty() && textWidth(longer, 12.0f) > w) {
                line(row, PanelColor::danger);
                longer = word;
            }
            row = longer;
        }
        line(row, PanelColor::danger);
    }
    return y - y0;
}

// -- Extensions and About (the app menu opens them) ----------------------------

static float drawAboutPanel(float x, float y, float w) {
    float y0 = y;
    svg("zepralogo.svg", x, y, 40, PanelColor::accent);
    text("Zepra Browser", x + 52, y + 18, PanelColor::text, 16.0f);
    text(fitText(std::string("Version ") + ZEPRA_VERSION_STRING + " (" + ZEPRA_BUILD_CHANNEL + ")", w - 52, 12.0f),
         x + 52, y + 36, PanelColor::sub, 12.0f);
    y += 56;
    panelTextButton(x, y, "What's new in Zepra", []() { onNavigate(kWhatsNewUrl); });
    y += 40;
    text("Copyright KetiveeAI", x, y + 10, PanelColor::faint, 11.0f);
    y += 20;
    return y - y0;
}

static float drawAccountPanel(float x, float y, float w) {
    // NeolyxOS Rescue runs in a temporary profile: no other account opens from it
    if (ZepraBrowser::Recovery::active()) return drawKetiveeAccount(x, y, w);
    if (accountFormOpen()) return drawAccountForm(x, y, w);
    float h = isMainAccount() ? drawKetiveeAccount(x, y, w) : drawOwnAccount(x, y, w);
    return h + drawAccountList(x, y + h, w);
}

// -- Panel frame ---------------------------------------------------------------

static const char* panelTitle(SidebarPanel p) {
    switch (p) {
        case SidebarPanel::Bookmarks: return "Bookmarks";
        case SidebarPanel::History: return "History";
        case SidebarPanel::Tabs: return "Tabs";
        case SidebarPanel::Downloads: return "Downloads";
        case SidebarPanel::Settings: return "Settings";
        case SidebarPanel::Help: return "Help";
        case SidebarPanel::Account: return "Account";
        case SidebarPanel::Customize: return "Customize";
        case SidebarPanel::About: return "About Zepra";
        default: return "";
    }
}

static void renderPanel() {
    g_panelRows.clear();
    if (!panelOpen()) return;
    // A floating sheet that slides out from the sidebar's edge
    const float y = pageTop() + 8, w = kPanelWidth, h = (float)g_height - y - 10;
    if (h < 80) return;
    const float x = panelX() + Glass::glide("panel|slide", 0, 260, -(w + 24));
    g_nxGpu.pushClip(NXRender::Rect(getSidebarOffset(), pageTop(), (float)g_width - getSidebarOffset(), (float)g_height - pageTop()));
    // The panel takes every click inside it
    chromeButton(x, y, w, h, nullptr);
    Glass::panel("panel", x, y, w, h, 18);

    // Header
    std::string title = panelTitle(g_activeSidebarPanel);
    if (g_activeSidebarPanel == SidebarPanel::SiteInfo) {
        title = currentSite().empty() ? "Site information" : currentSite();
    }
    text(fitText(title, w - 80, 18.0f), x + 20, y + 36, PanelColor::text, 18.0f);
    bool overClose = chromeButton(x + w - 44, y + 16, 28, 28, []() { closePanel(); });
    if (overClose) gfx::circle(x + w - 30, y + 30, 14, PanelColor::hover);
    svg("ui-close.svg", x + w - 39, y + 21, 18, PanelColor::sub);
    float headerH = 56;

    // Header extras: history search and clear, downloads folder
    float cx = x + 20, cw = w - 40;
    if (g_activeSidebarPanel == SidebarPanel::History) {
        panelTextField(cx, y + headerH, cw, PanelField::HistorySearch, g_historyQuery, "Search history");
        headerH += 40;
        float bx = cx;
        bx += panelTextButton(bx, y + headerH, "Clear all history", []() { g_history.clear(); saveHistoryNow(); }, false, true) + 8;
        headerH += 36;
    } else if (g_activeSidebarPanel == SidebarPanel::Bookmarks) {
        panelTextField(cx, y + headerH, cw, PanelField::BookmarkSearch, g_bookmarkQuery, "Search bookmarks");
        headerH += 42;
    } else if (g_activeSidebarPanel == SidebarPanel::Tabs) {
        panelTextField(cx, y + headerH, cw, PanelField::TabSearch, g_tabQuery, "Search open and closed tabs");
        headerH += 42;
    } else if (g_activeSidebarPanel == SidebarPanel::Downloads) {
        float bx = cx;
        bx += panelTextButton(bx, y + headerH, "Open downloads folder", []() {
            std::string dir = g_downloads.downloadDir();
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            openExternally(dir);
        }) + 8;
        panelTextButton(bx, y + headerH, "Clear list", []() { g_downloads.clearFinished(); });
        headerH += 36;
    }
    gfx::rect(x + 20, y + headerH, w - 40, 1, 0x4A2F66, 30);

    // Scrolling body
    float bodyY = y + headerH + 1, bodyH = h - headerH - 1 - 8;   // (above the bottom corners)
    float maxScroll = std::max(0.0f, g_panelContentHeight + 24 - bodyH);
    g_panelScroll = std::clamp(g_panelScroll, 0.0f, maxScroll);
    g_nxGpu.pushClip(NXRender::Rect(x, bodyY, w, bodyH));
    size_t hitsBefore = g_chromeHitsNext.size();
    float top = bodyY + 12 - g_panelScroll;
    switch (g_activeSidebarPanel) {
        case SidebarPanel::Bookmarks: g_panelContentHeight = drawBookmarksPanel(cx - 6, top, cw + 12); break;
        case SidebarPanel::History: g_panelContentHeight = drawHistoryPanel(cx - 6, top, cw + 12); break;
        case SidebarPanel::Tabs: g_panelContentHeight = drawTabsPanel(cx - 6, top, cw + 12); break;
        case SidebarPanel::Downloads: g_panelContentHeight = drawDownloadsPanel(cx - 6, top, cw + 12); break;
        case SidebarPanel::Settings: g_panelContentHeight = drawSettingsPanel(cx, top, cw); break;
        case SidebarPanel::Help: g_panelContentHeight = drawHelpPanel(cx, top, cw); break;
        case SidebarPanel::Account: g_panelContentHeight = drawAccountPanel(cx, top, cw); break;
        case SidebarPanel::SiteInfo: g_panelContentHeight = drawSiteInfoPanel(cx, top, cw); break;
        case SidebarPanel::Customize: g_panelContentHeight = drawCustomizePanel(cx, top, cw); break;
        case SidebarPanel::About: g_panelContentHeight = drawAboutPanel(cx, top, cw); break;
        default: g_panelContentHeight = 0; break;
    }
    g_nxGpu.popClip();
    // Clickable rows scrolled out of the body are cut to it
    for (size_t i = hitsBefore; i < g_chromeHitsNext.size(); ++i) {
        ChromeHit& c = g_chromeHitsNext[i];
        float top2 = std::max(c.y, bodyY), bottom = std::min(c.y + c.h, bodyY + bodyH);
        c.y = top2;
        c.h = std::max(0.0f, bottom - top2);
    }
    for (PanelRowRect& row : g_panelRows) {
        float bottom = std::min(row.y + row.h, bodyY + bodyH);
        row.y = std::max(row.y, bodyY);
        row.h = std::max(0.0f, bottom - row.y);
    }
    // Scrollbar
    if (maxScroll > 0) {
        float thumbH = std::max(30.0f, bodyH * bodyH / (g_panelContentHeight + 24));
        float thumbY = bodyY + (bodyH - thumbH) * (g_panelScroll / maxScroll);
        gfx::rrect(x + w - 8, thumbY, 4, thumbH, 2, PanelColor::text, 70);
    }
    g_nxGpu.popClip();
}

static bool handlePanelWheel(float mx, float my, float delta) {
    if (!panelOpen()) return false;
    if (mx < panelX() || mx > panelX() + kPanelWidth || my < pageTop()) return false;
    g_panelScroll -= delta * 40.0f;
    return true;
}

/// Keys for a focused panel field and Escape; true when they were used
static bool handlePanelKey(NXRender::KeyCode key, const std::string& txt, bool ctrl, bool shift) {
    if (!panelOpen()) return false;
    if (g_panelField == PanelField::Account) return handleAccountKey(key, txt, ctrl, shift);
    if (g_panelField != PanelField::NoField) {
        const bool search = g_panelField != PanelField::HomePage;
        std::string& buf = g_panelField == PanelField::HistorySearch    ? g_historyQuery
                           : g_panelField == PanelField::BookmarkSearch ? g_bookmarkQuery
                           : g_panelField == PanelField::TabSearch      ? g_tabQuery
                                                                        : g_homePageInput;
        // Enter goes to the first tab found
        if (key == NXRender::KeyCode::Enter && g_panelField == PanelField::TabSearch) {
            for (const Tab& tab : g_tabs) {
                if (!tabMatches(isStartTab(tab) ? std::string("New Tab") : displayTitle(tab.title, tab.url), tab.url)) continue;
                const int id = tab.id;
                closePanel();
                onSelectTab(id);
                break;
            }
            return true;
        }
        if (key == NXRender::KeyCode::Escape) {
            if (search && !buf.empty()) buf.clear();
            else g_panelField = PanelField::NoField;
            return true;
        }
        if (key == NXRender::KeyCode::Enter) {
            if (g_panelField == PanelField::HomePage) {
                g_settings.homePage = buf.empty() ? "zepra://start" : parseSmartUrl(buf);
                buf = g_settings.homePage;
                saveSettings();
            }
            g_panelField = PanelField::NoField;
            return true;
        }
        if (key == NXRender::KeyCode::Backspace) {
            if (ctrl) buf.clear();
            else if (!buf.empty()) Zepra::WebCore::eraseLastCharacter(buf);
            g_panelScroll = 0;
            return true;
        }
        if (ctrl && key == NXRender::KeyCode::V) {
            std::string paste = ZepraBrowser::Clipboard::instance().paste();
            while (!paste.empty() && (paste.back() == '\n' || paste.back() == '\r')) paste.pop_back();
            buf += paste;
            return true;
        }
        if (!ctrl && !txt.empty() && (unsigned char)txt[0] >= 0x20) {
            buf += txt;
            g_panelScroll = 0;
            return true;
        }
        if (!ctrl && key == NXRender::KeyCode::Space) {
            buf += " ";
            return true;
        }
        // Other keys (shortcuts) go on
        return false;
    }
    if (key == NXRender::KeyCode::Escape) {
        closePanel();
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Left rail
// ---------------------------------------------------------------------------

static std::string g_railTooltip, g_railTooltipKeys;
static float g_railTooltipY = 0;
static constexpr float kRailItem = 42;   // an icon's row
static float g_railActiveY = 0;          // the open panel's icon
static bool g_railHasActive = false;

/// An icon of the sidebar: `shortcut` names the entry of the shortcut table
/// whose keys the tooltip shows, as this system writes them
static void railIcon(float y, const char* icon, const std::string& label, const char* shortcut, bool active,
                     std::function<void()> action, int badge = 0, double progress = -2) {
    const float x = 9, size = 38;
    bool over = chromeButton(0, y, LEFT_SIDEBAR_WIDTH, kRailItem, std::move(action));
    if (active) {
        g_railHasActive = true;
        g_railActiveY = y;
    }
    const float glow = Glass::glide(std::string("rail|") + icon, over && !active ? 0.5f : 0, 140);
    Glass::pane(x, y + 2, size, size, 12, glow);
    svg(icon, x + 8, y + 10, 22, active ? PanelColor::accent : Glass::kInk);
    if (progress > -2) {
        // A download under way: a bar under the icon
        gfx::rrect(x + 8, y + size - 3, size - 16, 3, 1.5f, 0xFFFFFF, 190);
        float p = progress >= 0 ? (float)progress : (float)((g_cursorBlink % 90) / 90.0);
        gfx::rrect(x + 8, y + size - 3, std::max(3.0f, (size - 16) * p), 3, 1.5f, PanelColor::accent);
    }
    if (badge > 0) {
        gfx::circle(x + size - 6, y + 9, 7, PanelColor::danger);
        std::string n = badge > 9 ? "9+" : std::to_string(badge);
        text(n, x + size - 6 - textWidth(n, 9.0f) / 2, y + 12.5f, 0xFFFFFF, 9.0f);
    }
    if (over && !active) {   // (over an open panel's own icon it would cover the panel)
        g_railTooltip = label;
        g_railTooltipKeys = *shortcut ? shortcutKeysFor(shortcut) : "";
        g_railTooltipY = y + kRailItem / 2;
    }
}

static void renderRail() {
    g_railTooltip.clear();
    g_railTooltipKeys.clear();
    if (g_pageFullscreen) return;
    const float top = topBarHeight();
    if (!g_leftSidebarVisible) return;
    if (sideTabsLayout()) {
        renderSideTabs();
        return;
    }
    const float w = LEFT_SIDEBAR_WIDTH, h = (float)g_height - top;
    Glass::backdrop("rail", 0, top, w, h);
    Glass::pageCorner(w, top, 12);
    // The sidebar is a strip of glass on the backdrop
    const float gx = 5, gy = top + 4, gw = w - 10, gh = h - 12;
    if (g_settings.glassEffects) {
        gfx::rrect(gx, gy, gw, gh, 16, 0xFFFFFF, 104);
        Glass::fade(gx + 8, gy + 1, gw - 16, 90, 0xFFFFFF, 90, 0);
        Glass::outline(gx, gy, gw, gh, 16, 0xFFFFFF, 210);
    } else {
        gfx::rrect(gx, gy, gw, gh, 16, 0xFFFFFF, 150);
    }
    chromeButton(0, top, w, h, nullptr);   // the rail's gaps take clicks too

    // The open panel's icon sits on a brighter pane that flows from icon to icon.
    // It is drawn first, where the last frame's icons were.
    const bool hadActive = std::exchange(g_railHasActive, false);
    const float solid = Glass::glide("rail|solid", hadActive ? 1 : 0, 180);
    if (solid > 0.01f) {
        const Glass::Span span = Glass::morph("rail|active", (int)g_railActiveY, g_railActiveY + 2, 38);
        Glass::pane(9, span.at, 38, span.size, 12, solid);
    }

    float y = gy + 7;
    railIcon(y, "ui-home.svg", "Home", "", false, []() { closePanel(); onNavigate(g_settings.homePage); });
    y += kRailItem;
    railIcon(y, "ui-tabs.svg", "Tabs", "panel.tabs", g_activeSidebarPanel == SidebarPanel::Tabs,
             []() { togglePanel(SidebarPanel::Tabs); });
    y += kRailItem;
    railIcon(y, "ui-bookmarks.svg", "Bookmarks", "panel.bookmarks", g_activeSidebarPanel == SidebarPanel::Bookmarks,
             []() { togglePanel(SidebarPanel::Bookmarks); });
    y += kRailItem;
    railIcon(y, "ui-history.svg", "History", "panel.history", g_activeSidebarPanel == SidebarPanel::History,
             []() { togglePanel(SidebarPanel::History); });
    y += kRailItem;
    // Downloads: a bar while one runs, a dot for ones finished since the panel was seen
    int active = 0;
    double progress = -2;
    int64_t got = 0, total = 0;
    bool unknown = false;
    for (const auto& d : g_downloads.list()) {
        if (!d.active()) continue;
        active++;
        if (d.total > 0) { got += d.received; total += d.total; } else unknown = true;
    }
    if (active) progress = (!unknown && total > 0) ? (double)got / (double)total : -1;
    bool fresh = g_activeSidebarPanel != SidebarPanel::Downloads && g_downloads.version() != g_seenDownloadsVersion &&
                 !g_downloads.list().empty();
    railIcon(y, "ui-download.svg", "Downloads", "panel.downloads", g_activeSidebarPanel == SidebarPanel::Downloads,
             []() { togglePanel(SidebarPanel::Downloads); }, active, progress);
    if (fresh && !active) gfx::circle(9 + 32, y + 9, 4, PanelColor::accent);
    y += kRailItem + 6;

    // Bottom group: account, look, extensions, settings, developer tools, help
    // (a low window keeps the four that have no other place in the bar)
    const bool roomy = gh > 11 * kRailItem + 30;
    const bool packs = roomy && ZepraBrowser::Recovery::extensionsAllowed();
    float bottom = gy + gh - (4 + (roomy ? 1 : 0) + (packs ? 1 : 0)) * kRailItem - 7;
    // Web apps between, when there is room
    struct WebApp { const char* icon; const char* label; const char* url; uint32_t color; };
    static const WebApp apps[] = {
        {"ui-calendar.svg", "Calendar", "https://calendar.ketivee.com", 0x4285F4},
        {"ui-mail.svg", "Mail", "https://mail.ketivee.com", 0xEA4335},
        {"ui-workspace.svg", "Workspace", "https://app.ketivee.com", 0x34A853},
        {"ui-docs.svg", "Docs", "https://docs.ketivee.com", 0x4285F4},
        {"ui-pay.svg", "Pay", "https://pay.ketivee.com", 0xFBBC05},
        {"ui-studio.svg", "Studio", "https://studio.ketivee.com", 0x9B8BBB},
    };
    // (they need a Ketivee account, so only Main shows them)
    if (isMainAccount() && y + 10 + 38 < bottom) {
        gfx::rect(18, y, w - 36, 1, Glass::kInk, 36);
        y += 8;
        for (const WebApp& app : apps) {
            if (y + 38 > bottom - 8) break;
            std::string url = app.url;
            bool over = chromeButton(0, y, w, 38, [url]() { closePanel(); openNewTab(url); });
            gfx::circle(w / 2, y + 19, Glass::glide(std::string("app|") + app.icon, over ? 15 : 13, 140), app.color);
            svg(app.icon, w / 2 - 9, y + 10, 18, 0xFFFFFF);
            if (over) {
                g_railTooltip = std::string(app.label) + " (opens in a new tab)";
                g_railTooltipY = y + 19;
            }
            y += 38;
        }
    }
    gfx::rect(18, bottom - 5, w - 36, 1, Glass::kInk, 36);
    railIcon(bottom, "ui-account.svg", isMainAccount() ? std::string("Account") : "Account: " + currentAccount().name, "",
             g_activeSidebarPanel == SidebarPanel::Account, []() { togglePanel(SidebarPanel::Account); });
    if (!isMainAccount()) gfx::circle(9 + 31, bottom + 11, 5, currentAccount().kind == LA::Kind::Local ? 0x0E9F6E : 0x8A8090);
    bottom += kRailItem;
    if (roomy) {
        railIcon(bottom, "ui-customize.svg", "Customize", "panel.customize", g_activeSidebarPanel == SidebarPanel::Customize,
                 []() { togglePanel(SidebarPanel::Customize); });
        bottom += kRailItem;
    }
    if (packs) {
        railIcon(bottom, "ui-extensions.svg", "Extensions", "", false,
                 []() { closePanel(); onNavigate(ZepraBrowser::Packs::kPageUrl); });
        bottom += kRailItem;
    }
    railIcon(bottom, "ui-settings.svg", "Settings", "panel.settings", g_activeSidebarPanel == SidebarPanel::Settings,
             []() { togglePanel(SidebarPanel::Settings); });
    bottom += kRailItem;
    railIcon(bottom, "ui-devtools.svg", "Developer tools", "devtools.toggle", false, []() { g_devTools.toggle(); });
    if (g_devTools.visible()) gfx::circle(9 + 32, bottom + 9, 3.5f, PanelColor::accent);
    bottom += kRailItem;
    railIcon(bottom, "ui-help.svg", "Help and shortcuts", "panel.help", g_activeSidebarPanel == SidebarPanel::Help,
             []() { togglePanel(SidebarPanel::Help); });
    if (g_railHasActive != hadActive) NXRender::requestFrame();   // the pane follows in the next frame
}

// The rail's tooltip, drawn over everything else: the name, then the keys
static void renderRailTooltip() {
    if (g_railTooltip.empty()) return;
    const float labelW = textWidth(g_railTooltip, 12.0f);
    const float keysW = g_railTooltipKeys.empty() ? 0 : textWidth(g_railTooltipKeys, 11.0f) + 24;
    const float tw = labelW + 24 + keysW, tx = LEFT_SIDEBAR_WIDTH + 4, ty = std::round(g_railTooltipY - 15);
    gfx::rrect(tx, ty, tw, 30, 10, 0x2A2233, 238);
    text(g_railTooltip, tx + 12, ty + 19.5f, 0xFFFFFF, 12.0f);
    if (keysW > 0) {
        gfx::rrect(tx + labelW + 20, ty + 6, keysW - 8, 18, 6, 0xFFFFFF, 44);
        text(g_railTooltipKeys, tx + labelW + 28, ty + 19, 0xEDE5FD, 11.0f);
    }
}

// ---------------------------------------------------------------------------
// Bookmarks bar (lower row of the top bar)
// ---------------------------------------------------------------------------

static bool bookmarksBarShown() { return g_settings.showBookmarksBar; }

// The bookmarks bar's chips as drawn in the last frame (their context menu)
struct BookmarkChipRect {
    float x, y, w, h;
    std::string url;
};
static std::vector<BookmarkChipRect> g_bookmarkChips;

static std::string bookmarkChipAt(float mx, float my) {
    for (const BookmarkChipRect& c : g_bookmarkChips) {
        if (mx >= c.x && mx < c.x + c.w && my >= c.y && my < c.y + c.h) return c.url;
    }
    return {};
}

static void renderBookmarksBar() {
    g_bookmarkChips.clear();
    if (!bookmarksBarShown()) return;
    const float y = bookmarksBarTop(), h = 26;

    // At the right end, always: every bookmark, in the sidebar's panel
    const std::string all = "All bookmarks";
    const float allW = textWidth(all, 12.0f) + 40, allX = (float)g_width - 12 - allW;
    const bool open = g_activeSidebarPanel == SidebarPanel::Bookmarks;
    const bool overAll = chromeButton(allX, y, allW, h, []() { togglePanel(SidebarPanel::Bookmarks); });
    Glass::pane(allX, y, allW, h, 9, Glass::glide("bookmarks|all", open ? 0.8f : overAll ? 0.6f : 0.25f, 140));
    svg("ui-bookmarks.svg", allX + 9, y + 5, 16, open ? Glass::kAccent : Glass::kInk);
    text(all, allX + 29, y + 17.5f, Glass::kInk, 12.0f);

    float x = 12;
    const float right = allX - 10;
    if (g_bookmarks.all().empty()) {
        svg("ui-star.svg", x + 6, y + 5, 16, Glass::kInkSoft);
        text(fitText("Your bookmarks show here. Click the star in the address bar, or press " + shortcutKeysFor("bookmark.toggle") + ".",
                     right - x - 28, 12.0f),
             x + 28, y + 17.5f, Glass::kInkSoft, 12.0f);
        return;
    }
    const auto& marks = g_bookmarks.all();
    for (size_t i = 0; i < marks.size(); i++) {
        const auto& b = marks[i];
        const std::string title = fitText(displayTitle(b.title, b.url), 150, 12.0f);
        const float w = textWidth(title, 12.0f) + 38;
        // The rest are counted, and open in the panel
        const std::string more = "+" + std::to_string(marks.size() - i);
        const float moreW = textWidth(more, 12.0f) + 18;
        if (x + w > (i + 1 < marks.size() ? right - moreW - 4 : right)) {
            const bool over = chromeButton(x, y, moreW, h, []() { togglePanel(SidebarPanel::Bookmarks); });
            Glass::pane(x, y, moreW, h, 9, over ? 0.6f : 0.3f);
            text(more, x + 9, y + 17.5f, Glass::kInk, 12.0f);
            break;
        }
        std::string url = b.url;
        bool over = chromeButton(x, y, w, h, [url]() { onNavigate(url); });
        g_bookmarkChips.push_back({x, y, w, h, url});
        Glass::pane(x, y, w, h, 9, Glass::glide("mark|" + url, over ? 0.6f : 0, 140));
        drawSiteIcon(b.url, x + 8, y + 5, 16);
        text(title, x + 29, y + 17.5f, Glass::kInk, 12.0f);
        x += w + 2;
    }
}

// ---------------------------------------------------------------------------
// Toolbar buttons (top_navigation.hpp places them)
// ---------------------------------------------------------------------------

/// A 32px button of the bar; no icon: the caller draws its own
static void toolbarIcon(float x, float y, const char* icon, bool enabled, bool active, std::function<void()> action) {
    const float size = 32;
    const bool over = enabled && chromeButton(x, y, size, size, std::move(action));
    if (!enabled) chromeButton(x, y, size, size, nullptr);
    const std::string key = "tool|" + std::to_string((int)x) + "," + std::to_string((int)y);
    Glass::pane(x, y, size, size, 10, Glass::glide(key, active ? 0.75f : over ? 0.55f : 0, 140));
    if (*icon) svg(icon, x + 7, y + 7, 18, !enabled ? Glass::kInkOff : active ? Glass::kAccent : Glass::kInk);
}
