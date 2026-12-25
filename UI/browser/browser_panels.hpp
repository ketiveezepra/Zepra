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
// site_panel.hpp
static std::string currentSite();
static bool siteAllowsDownloads(const std::string& pageUrl);
static void showNotice(const std::string& message);
static float drawSiteInfoPanel(float x, float y, float w);
static float drawSiteSettingsSection(float x, float y, float w);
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
}

static void saveHistoryNow() {
    g_history.save();
    g_historyDirty = false;
    g_historySavedAt = std::chrono::steady_clock::now();
}

// Called every frame: history is written at most every few seconds
static void userDataTick() {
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

static bool canGoBack() { Tab* t = activeTab(); return t && !t->backStack.empty(); }
static bool canGoForward() { Tab* t = activeTab(); return t && !t->forwardStack.empty(); }

/// The page a tab shows now, as a Back/Forward entry
static ZepraBrowser::UserData::SessionPage currentHistoryPage(const Tab& tab) {
    return {tab.url, tab.title, tab.scrollY};
}

/// Loads a Back/Forward entry in the active tab; the page goes back to where
/// it was scrolled once it is tall enough (Tab::unloaded, at commit)
static void goToHistoryPage(Tab& t, const ZepraBrowser::UserData::SessionPage& page) {
    Tab::Unloaded where;
    where.url = page.url;
    where.scrollY = page.scrollY;
    t.unloaded = std::move(where);
    g_sessionHistoryNavigation = true;
    onNavigate(page.url);
    g_sessionHistoryNavigation = false;
}

static void goBack() {
    Tab* t = activeTab();
    if (!t || t->backStack.empty()) return;
    if (afterPausedScript(t->id, [] { goBack(); })) return;
    if (!confirmLeavingPage() || !(t = activeTab()) || t->backStack.empty()) return;   // RELEASE-HOOK WP5
    ZepraBrowser::UserData::SessionPage page = std::move(t->backStack.back());
    t->backStack.pop_back();
    t->forwardStack.push_back(currentHistoryPage(*t));
    goToHistoryPage(*t, page);
}

static void goForward() {
    Tab* t = activeTab();
    if (!t || t->forwardStack.empty()) return;
    if (afterPausedScript(t->id, [] { goForward(); })) return;
    if (!confirmLeavingPage() || !(t = activeTab()) || t->forwardStack.empty()) return;   // RELEASE-HOOK WP5
    ZepraBrowser::UserData::SessionPage page = std::move(t->forwardStack.back());
    t->forwardStack.pop_back();
    t->backStack.push_back(currentHistoryPage(*t));
    goToHistoryPage(*t, page);
}

/// Called by onNavigate before the tab's URL changes
static void noteNavigation(Tab& tab, const std::string& url) {
    tab.previousUrl = tab.url;
    tab.previousTitle = tab.title;
    tab.pushedBack = false;
    if (g_sessionHistoryNavigation || tab.url.empty() || tab.url == url) return;
    tab.backStack.push_back(currentHistoryPage(tab));
    if (tab.backStack.size() > 100) tab.backStack.erase(tab.backStack.begin());
    tab.forwardStack.clear();
    tab.pushedBack = true;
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
}

// ---------------------------------------------------------------------------
// Panels
// ---------------------------------------------------------------------------

enum class PanelField { NoField, HistorySearch, HomePage, Account };   // Account: accounts_ui.hpp has its fields
static PanelField g_panelField = PanelField::NoField;
static std::string g_historyQuery;
static std::string g_homePageInput;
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

static float panelX() { return getSidebarOffset(); }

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
static const uint32_t bg = 0xFBF8FC, border = 0xE4D8E6, text = 0x2A2233, sub = 0x7A6F80, faint = 0xA79DAD,
                      hover = 0xF1E8F3, accent = 0x8B5CF6, accentSoft = 0xEDE5FD, danger = 0xD9485F,
                      field = 0xFFFFFF;
}

// A small rounded button with a label; returns its width
static float panelTextButton(float x, float y, const std::string& label, std::function<void()> action,
                             bool primary = false, bool danger = false) {
    float w = textWidth(label, 12.0f) + 20, h = 26;
    bool over = chromeButton(x, y, w, h, std::move(action));
    uint32_t bg = primary ? PanelColor::accent : (over ? PanelColor::hover : 0xFFFFFF);
    gfx::rrect(x, y, w, h, 6, bg);
    if (!primary) gfx::border(x, y, w, h, 1, PanelColor::border);
    uint32_t fg = primary ? 0xFFFFFF : danger ? PanelColor::danger : PanelColor::text;
    text(label, x + 10, y + 17, fg, 12.0f);
    return w;
}

// A one-line text field
static void panelTextField(float x, float y, float w, PanelField field, const std::string& value,
                           const std::string& placeholder) {
    bool focused = g_panelField == field;
    chromeButton(x, y, w, 30, [field]() { g_panelField = field; g_addressFocused = false; });
    gfx::rrect(x, y, w, 30, 7, PanelColor::field);
    gfx::border(x, y, w, 30, focused ? 2 : 1, focused ? PanelColor::accent : PanelColor::border);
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
    if (over) gfx::rrect(x, y, w, h, 8, PanelColor::hover);
    siteIcon(x + 8, y + 11, url);
    float textW = w - 50 - (over && removeAction ? 30 : 0);
    text(fitText(title, textW, 13.0f), x + 42, y + 20, PanelColor::text, 13.0f);
    text(fitText(sub, textW, 11.0f), x + 42, y + 36, PanelColor::sub, 11.0f);
    if (over && removeAction) {
        float bx = x + w - 30, by = y + 11;
        bool overX = chromeButton(bx, by, 24, 24, std::move(removeAction));
        if (overX) gfx::circle(bx + 12, by + 12, 12, 0xE7DAEA);
        svg("close.svg", bx + 5, by + 5, 14, overX ? PanelColor::danger : PanelColor::sub);
    }
    return h;
}

static void panelSectionLabel(float x, float y, const std::string& label) {
    text(label, x, y + 12, PanelColor::sub, 11.0f);
}

// -- Bookmarks ---------------------------------------------------------------

static float drawBookmarksPanel(float x, float y, float w) {
    float y0 = y;
    if (currentPageBookmarkable()) {
        bool marked = isCurrentPageBookmarked();
        panelTextButton(x, y, marked ? "Remove this page" : "Bookmark this page", []() { toggleBookmarkForCurrentPage(); },
                        !marked, marked);
        y += 38;
    }
    if (g_bookmarks.all().empty()) {
        text("No bookmarks yet.", x, y + 16, PanelColor::sub, 12.0f);
        text("Press Ctrl+D or the star to save a page.", x, y + 36, PanelColor::faint, 12.0f);
        return y + 50 - y0;
    }
    for (const auto& b : g_bookmarks.all()) {
        std::string url = b.url;
        y += panelRow(x, y, w, b.url, b.title, UD::hostOf(b.url).empty() ? b.url : UD::hostOf(b.url),
                      [url]() { onNavigate(url); },
                      [url]() { g_bookmarks.remove(url); g_bookmarks.save(); });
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
        gfx::border(x, y, w, h - 6, 1, PanelColor::border);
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
            svg("close.svg", bx + 5, y + 11, 14, overX ? PanelColor::danger : PanelColor::sub);
        } else {
            int id = d.id;
            std::string path = d.path;
            float bx = x + w - 30;
            bool overX = chromeButton(bx, y + 6, 24, 24, [id]() { g_downloads.remove(id); });
            if (over || overX) {
                if (overX) gfx::circle(bx + 12, y + 18, 12, 0xE7DAEA);
                svg("close.svg", bx + 5, y + 11, 14, overX ? PanelColor::danger : PanelColor::faint);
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
    y += drawToggleRow(x, y, w, "Show bookmarks bar", g_settings.showBookmarksBar, []() {
        g_settings.showBookmarksBar = !g_settings.showBookmarksBar;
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
            if (!selected) gfx::border(cx, y + 2, cw, 24, 1, PanelColor::border);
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

static float drawExtensionsPanel(float x, float y, float w) {
    float y0 = y;
    text("Extension marketplace coming soon", x, y + 16, PanelColor::text, 14.0f);
    y += 30;
    text(fitText("Extensions will install from the Zepra marketplace.", w, 12.0f), x, y + 12, PanelColor::sub, 12.0f);
    y += 20;
    return y - y0;
}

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
        case SidebarPanel::Downloads: return "Downloads";
        case SidebarPanel::Settings: return "Settings";
        case SidebarPanel::Help: return "Help";
        case SidebarPanel::Account: return "Account";
        case SidebarPanel::Extensions: return "Extensions";
        case SidebarPanel::About: return "About Zepra";
        default: return "";
    }
}

static void renderPanel() {
    if (!panelOpen() || !g_leftSidebarVisible) return;
    float x = panelX(), y = TOPBAR_HEIGHT, w = kPanelWidth, h = (float)g_height - TOPBAR_HEIGHT;
    // The panel takes every click inside it
    chromeButton(x, y, w, h, nullptr);
    // Shadow, background, border
    for (int i = 1; i <= 8; ++i) gfx::rect(x + w, y, (float)i * 1.5f, h, 0x000000, (uint8_t)(10 - i));
    gfx::rect(x, y, w, h, PanelColor::bg);
    gfx::rect(x + w - 1, y, 1, h, PanelColor::border);

    // Header
    std::string title = panelTitle(g_activeSidebarPanel);
    if (g_activeSidebarPanel == SidebarPanel::SiteInfo) {
        title = currentSite().empty() ? "Site information" : currentSite();
    }
    text(fitText(title, w - 80, 18.0f), x + 20, y + 36, PanelColor::text, 18.0f);
    bool overClose = chromeButton(x + w - 44, y + 16, 28, 28, []() { closePanel(); });
    if (overClose) gfx::circle(x + w - 30, y + 30, 14, PanelColor::hover);
    svg("close.svg", x + w - 39, y + 21, 18, PanelColor::sub);
    float headerH = 56;

    // Header extras: history search and clear, downloads folder
    float cx = x + 20, cw = w - 40;
    if (g_activeSidebarPanel == SidebarPanel::History) {
        panelTextField(cx, y + headerH, cw, PanelField::HistorySearch, g_historyQuery, "Search history");
        headerH += 40;
        float bx = cx;
        bx += panelTextButton(bx, y + headerH, "Clear all history", []() { g_history.clear(); saveHistoryNow(); }, false, true) + 8;
        headerH += 36;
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
    gfx::rect(x, y + headerH, w, 1, PanelColor::border);

    // Scrolling body
    float bodyY = y + headerH + 1, bodyH = h - headerH - 1;
    float maxScroll = std::max(0.0f, g_panelContentHeight + 24 - bodyH);
    g_panelScroll = std::clamp(g_panelScroll, 0.0f, maxScroll);
    g_nxGpu.pushClip(NXRender::Rect(x, bodyY, w, bodyH));
    size_t hitsBefore = g_chromeHitsNext.size();
    float top = bodyY + 12 - g_panelScroll;
    switch (g_activeSidebarPanel) {
        case SidebarPanel::Bookmarks: g_panelContentHeight = drawBookmarksPanel(cx - 6, top, cw + 12); break;
        case SidebarPanel::History: g_panelContentHeight = drawHistoryPanel(cx - 6, top, cw + 12); break;
        case SidebarPanel::Downloads: g_panelContentHeight = drawDownloadsPanel(cx - 6, top, cw + 12); break;
        case SidebarPanel::Settings: g_panelContentHeight = drawSettingsPanel(cx, top, cw); break;
        case SidebarPanel::Help: g_panelContentHeight = drawHelpPanel(cx, top, cw); break;
        case SidebarPanel::Account: g_panelContentHeight = drawAccountPanel(cx, top, cw); break;
        case SidebarPanel::SiteInfo: g_panelContentHeight = drawSiteInfoPanel(cx, top, cw); break;
        case SidebarPanel::Extensions: g_panelContentHeight = drawExtensionsPanel(cx, top, cw); break;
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
    // Scrollbar
    if (maxScroll > 0) {
        float thumbH = std::max(30.0f, bodyH * bodyH / (g_panelContentHeight + 24));
        float thumbY = bodyY + (bodyH - thumbH) * (g_panelScroll / maxScroll);
        gfx::rrect(x + w - 7, thumbY, 4, thumbH, 2, 0xCDBFD2);
    }
}

static bool handlePanelWheel(float mx, float my, float delta) {
    if (!panelOpen() || !g_leftSidebarVisible) return false;
    if (mx < panelX() || mx > panelX() + kPanelWidth || my < TOPBAR_HEIGHT) return false;
    g_panelScroll -= delta * 40.0f;
    return true;
}

/// Keys for a focused panel field and Escape; true when they were used
static bool handlePanelKey(NXRender::KeyCode key, const std::string& txt, bool ctrl, bool shift) {
    if (!panelOpen()) return false;
    if (g_panelField == PanelField::Account) return handleAccountKey(key, txt, ctrl, shift);
    if (g_panelField != PanelField::NoField) {
        std::string& buf = g_panelField == PanelField::HistorySearch ? g_historyQuery : g_homePageInput;
        if (key == NXRender::KeyCode::Escape) {
            if (g_panelField == PanelField::HistorySearch && !buf.empty()) buf.clear();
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

static std::string g_railTooltip;
static float g_railTooltipY = 0;

static void railIcon(float y, const char* icon, const char* label, bool active, std::function<void()> action,
                     int badge = 0, double progress = -2) {
    const float x = 8, size = 40;
    bool over = chromeButton(0, y, LEFT_SIDEBAR_WIDTH, size + 4, std::move(action));
    if (active) {
        gfx::rrect(x, y, size, size, 10, 0xFFFFFF, 150);
        gfx::rrect(0, y + 8, 3, size - 16, 1.5f, PanelColor::accent);
    } else if (over) {
        gfx::rrect(x, y, size, size, 10, 0xFFFFFF, 80);
    }
    svg(icon, x + 9, y + 9, 22, active ? PanelColor::accent : 0x4A3040);
    if (progress > -2) {
        // A download under way: a bar under the icon
        gfx::rrect(x + 8, y + size - 6, size - 16, 3, 1.5f, 0xFFFFFF, 160);
        float p = progress >= 0 ? (float)progress : (float)((g_cursorBlink % 90) / 90.0);
        gfx::rrect(x + 8, y + size - 6, std::max(3.0f, (size - 16) * p), 3, 1.5f, PanelColor::accent);
    }
    if (badge > 0) {
        gfx::circle(x + size - 6, y + 7, 7, PanelColor::danger);
        std::string n = badge > 9 ? "9+" : std::to_string(badge);
        text(n, x + size - 6 - textWidth(n, 9.0f) / 2, y + 10.5f, 0xFFFFFF, 9.0f);
    }
    if (over) {
        g_railTooltip = label;
        g_railTooltipY = y + size / 2;
    }
}

static void renderRail() {
    g_railTooltip.clear();
    if (!g_leftSidebarVisible || g_pageFullscreen) return;
    float w = LEFT_SIDEBAR_WIDTH, top = TOPBAR_HEIGHT, h = (float)g_height - top;
    gfx::gradient(0, top, w, h, 0xD4A5B5, 0xC6A6C8);
    gfx::rect(w - 1, top, 1, h, 0xB898AE);
    chromeButton(0, top, w, h, nullptr);   // the rail's gaps take clicks too

    float y = top + 12;
    railIcon(y, "home.svg", "Home", false, []() { closePanel(); onNavigate(g_settings.homePage); });
    y += 48;
    railIcon(y, "bookmark.svg", "Bookmarks (Ctrl+Shift+B for the bar)", g_activeSidebarPanel == SidebarPanel::Bookmarks,
             []() { togglePanel(SidebarPanel::Bookmarks); });
    y += 48;
    railIcon(y, "history.svg", "History (Ctrl+H)", g_activeSidebarPanel == SidebarPanel::History,
             []() { togglePanel(SidebarPanel::History); });
    y += 48;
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
    railIcon(y, "download.svg", "Downloads (Ctrl+J)", g_activeSidebarPanel == SidebarPanel::Downloads,
             []() { togglePanel(SidebarPanel::Downloads); }, active, progress);
    if (fresh && !active) gfx::circle(8 + 34, y + 7, 4, PanelColor::accent);
    y += 52;

    // Bottom group: account, settings, developer tools, help
    float bottom = (float)g_height - 4 * 48 - 8;
    // Web apps between, when there is room
    struct WebApp { const char* icon; const char* label; const char* url; uint32_t color; };
    static const WebApp apps[] = {
        {"Calendar.svg", "Calendar", "https://calendar.ketivee.com", 0x4285F4},
        {"MialInbox.svg", "Mail", "https://mail.ketivee.com", 0xEA4335},
        {"creative.svg", "Workspace", "https://app.ketivee.com", 0x34A853},
        {"docs.svg", "Docs", "https://docs.ketivee.com", 0x4285F4},
        {"DebitCard.svg", "Pay", "https://pay.ketivee.com", 0xFBBC05},
        {"KetiveeStudio.svg", "Studio", "https://studio.ketivee.com", 0x9B8BBB},
    };
    // (they need a Ketivee account, so only Main shows them)
    if (isMainAccount() && y + 12 + 40 < bottom) {
        gfx::rect(14, y, w - 28, 1, 0xB898AE);
        y += 12;
        for (const WebApp& app : apps) {
            if (y + 40 > bottom - 8) break;
            std::string url = app.url;
            bool over = chromeButton(0, y, w, 40, [url]() { closePanel(); openNewTab(url); });
            gfx::circle(w / 2, y + 18, over ? 15 : 13, app.color);
            svg(app.icon, w / 2 - 9, y + 9, 18, 0xFFFFFF);
            if (over) {
                g_railTooltip = std::string(app.label) + " (opens in a new tab)";
                g_railTooltipY = y + 18;
            }
            y += 40;
        }
    }
    gfx::rect(14, bottom - 6, w - 28, 1, 0xB898AE);
    static std::string accountLabel;   // the tooltip outlives this call
    accountLabel = isMainAccount() ? "Account" : "Account: " + currentAccount().name;
    railIcon(bottom, "avtar.svg", accountLabel.c_str(), g_activeSidebarPanel == SidebarPanel::Account,
             []() { togglePanel(SidebarPanel::Account); });
    if (!isMainAccount()) gfx::circle(8 + 33, bottom + 9, 5, currentAccount().kind == LA::Kind::Local ? 0x0E9F6E : 0x8A8090);
    bottom += 48;
    railIcon(bottom, "settings.svg", "Settings", g_activeSidebarPanel == SidebarPanel::Settings,
             []() { togglePanel(SidebarPanel::Settings); });
    railIcon(bottom + 48, "devtool.svg", "Developer tools (F12)", g_devTools.visible(), []() { g_devTools.toggle(); });
    railIcon(bottom + 96, "help.svg", "Help and shortcuts", g_activeSidebarPanel == SidebarPanel::Help,
             []() { togglePanel(SidebarPanel::Help); });
}

// The rail's tooltip, drawn over everything else
static void renderRailTooltip() {
    if (g_railTooltip.empty()) return;
    float tw = textWidth(g_railTooltip, 12.0f) + 20;
    float tx = LEFT_SIDEBAR_WIDTH + 6, ty = g_railTooltipY - 13;
    gfx::rrect(tx, ty, tw, 26, 6, 0x2A2233, 235);
    text(g_railTooltip, tx + 10, ty + 17.5f, 0xFFFFFF, 12.0f);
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

/// The y of the tab row (it moves up when the bookmarks bar shares the top bar)
static float topBarRowY() { return bookmarksBarShown() ? 8.0f : (TOPBAR_HEIGHT - 28) / 2; }

static void renderBookmarksBar() {
    g_bookmarkChips.clear();
    if (!bookmarksBarShown()) return;
    float y = 50, h = 24;
    float x = (g_leftSidebarVisible ? LEFT_SIDEBAR_WIDTH : 0) + 20;
    float right = (float)g_width - 20;
    if (g_bookmarks.all().empty()) {
        text("Bookmark pages with the star or Ctrl+D to keep them here", x + 4, y + 16, 0x6E5A70, 11.0f);
        return;
    }
    for (const auto& b : g_bookmarks.all()) {
        std::string title = fitText(displayTitle(b.title, b.url), 150, 12.0f);
        float w = textWidth(title, 12.0f) + 34;
        if (x + w > right) {
            text("...", x + 4, y + 16, 0x4A3040, 12.0f);
            break;
        }
        std::string url = b.url;
        bool over = chromeButton(x, y, w, h, [url]() { onNavigate(url); });
        g_bookmarkChips.push_back({x, y, w, h, url});
        gfx::rrect(x, y, w, h, 12, 0xFFFFFF, over ? 110 : 45);
        if (!drawFavicon(b.url, x + 6, y + 5, 14)) {
            std::string host = UD::hostOf(b.url);
            if (host.rfind("www.", 0) == 0) host = host.substr(4);
            gfx::circle(x + 13, y + 12, 7, PanelColor::accent);
            std::string letter = host.empty() ? "#" : host.substr(0, ZepraBrowser::TextFit::nextBoundary(host, 0));
            if (letter.size() == 1) letter[0] = (char)std::toupper((unsigned char)letter[0]);
            text(letter, x + 13 - textWidth(letter, 9.0f) / 2, y + 15.5f, 0xFFFFFF, 9.0f);
        }
        text(title, x + 26, y + 16.5f, 0x2A2233, 12.0f);
        x += w + 6;
    }
}

// ---------------------------------------------------------------------------
// Toolbar buttons (left: back, forward, reload, home; right: star, downloads, settings)
// ---------------------------------------------------------------------------

static void toolbarIcon(float x, float y, const char* icon, bool enabled, bool active, uint32_t tint,
                        std::function<void()> action) {
    bool over = enabled && chromeButton(x, y, 30, 30, std::move(action));
    if (!enabled) chromeButton(x, y, 30, 30, nullptr);
    if (active) gfx::rrect(x, y, 30, 30, 8, 0xFFFFFF, 140);
    else if (over) gfx::rrect(x, y, 30, 30, 8, 0xFFFFFF, 100);
    svg(icon, x + 6, y + 6, 18, enabled ? tint : 0xB8A4B8);
}

/// Draws the left toolbar buttons; returns where the tabs start
static float renderToolbarLeft(float x, float y) {
    toolbarIcon(x, y - 1, "arrow-back.svg", canGoBack(), false, 0x3A2838, []() { goBack(); });
    x += 32;
    toolbarIcon(x, y - 1, "arrow-forward.svg", canGoForward(), false, 0x3A2838, []() { goForward(); });
    x += 32;
    // Reload, or stop while the page loads
    toolbarIcon(x, y - 1, g_isLoading ? "close.svg" : "refresh.svg", g_isLoading || !g_currentUrl.empty(), false,
                0x3A2838, []() {
                    if (g_isLoading) stopLoading();
                    else if (!g_currentUrl.empty()) reload(false);
                });
    x += 32;
    toolbarIcon(x, y - 1, "home.svg", true, false, 0x3A2838, []() { onNavigate(g_settings.homePage); });
    return x + 40;
}

static constexpr float kToolbarRightWidth = 4 * 34 + 12;

static void renderToolbarRight(float y) {
    float x = (float)g_width - kToolbarRightWidth;
    bool marked = isCurrentPageBookmarked();
    toolbarIcon(x, y - 1, "star.svg", currentPageBookmarkable(), marked, marked ? 0xE0A800 : 0x3A2838,
                []() { toggleBookmarkForCurrentPage(); });
    x += 34;
    toolbarIcon(x, y - 1, "download.svg", true, g_activeSidebarPanel == SidebarPanel::Downloads, 0x3A2838,
                []() { togglePanel(SidebarPanel::Downloads); });
    if (g_downloads.hasActive()) gfx::circle(x + 25, y + 4, 4, PanelColor::accent);
    x += 34;
    toolbarIcon(x, y - 1, "settings.svg", true, g_activeSidebarPanel == SidebarPanel::Settings, 0x3A2838,
                []() { togglePanel(SidebarPanel::Settings); });
    x += 34;
    // The app menu: new tab, zoom, find, panels, extensions, settings, about
    float menuRight = x + 30, menuBottom = y + 31;
    toolbarIcon(x, y - 1, "menu.svg", true, appMenuOpen(), 0x3A2838,
                [menuRight, menuBottom]() { toggleAppMenu(menuRight, menuBottom); });
}
