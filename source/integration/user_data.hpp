// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// The browser's own user data: settings, search engines, bookmarks and
// history, each kept in a small text file in the profile folder
// ($ZEPRA_PROFILE_DIR, else $XDG_CONFIG_HOME/zepra, else ~/.config/zepra).
// Nothing here draws; the browser UI reads and changes these stores.
#pragma once

#include <cstdint>
#include <ctime>
#include <map>
#include <string>
#include <vector>

namespace ZepraBrowser::UserData {

// ---------------------------------------------------------------------------
// Profile folder and files
// ---------------------------------------------------------------------------

/// The folder of the account this browser is for (see local_accounts.hpp)
std::string profileDir();
/// Chooses it, once, before anything is read. Until then it is baseProfileDir()
void setProfileDir(const std::string& dir);

/// The browser's own folder, which is also the Main account's (created if missing)
std::string baseProfileDir();

/// Puts the whole profile in `dir` for this run (recovery mode's temporary
/// profile): profileDir() returns it, whatever the environment says, and
/// defaultDownloadDir() is its Downloads folder. An empty dir goes back to
/// the normal profile.
void setTemporaryProfile(const std::string& dir);

/// The folder setTemporaryProfile() set, or "" for the normal profile
const std::string& temporaryProfile();

/// The user's downloads folder: $XDG_DOWNLOAD_DIR, else ~/Downloads
/// (in a temporary profile: its Downloads folder)
std::string defaultDownloadDir();

/// Escapes tab, newline, carriage return and backslash for a one-line field
std::string escapeField(const std::string& value);
std::string unescapeField(const std::string& value);

/// Splits a line on tabs (fields are escaped, so tabs only separate)
std::vector<std::string> splitFields(const std::string& line);

/// Writes text to path through a temporary file and a rename
bool writeFileAtomic(const std::string& path, const std::string& text);

/// Percent-encodes a query for a URL (letters, digits and -._~ stay; space is %20)
std::string percentEncode(const std::string& text);

/// Whitespace runs (newlines, tabs) made one space, trimmed: page titles as one line
std::string cleanTitle(const std::string& title);

/// The host of a URL ("https://www.example.com:8080/a" -> "www.example.com")
std::string hostOf(const std::string& url);

// ---------------------------------------------------------------------------
// Search engines
// ---------------------------------------------------------------------------

struct SearchEngine {
    std::string id;        // "google"
    std::string name;      // "Google"
    std::string queryUrl;  // "https://www.google.com/search?q={query}"
};

/// The engines the browser offers, the default first
const std::vector<SearchEngine>& searchEngines();

/// The engine with this id, or the default one when there is none
const SearchEngine& searchEngineById(const std::string& id);

/// The search URL for a query on an engine: {query} is replaced by the
/// percent-encoded query
std::string buildSearchUrl(const SearchEngine& engine, const std::string& query);

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------

struct Settings {
    std::string searchEngine = "bing";
    std::string homePage = "zepra://start";
    std::string downloadDir;          // empty: defaultDownloadDir()
    bool showBookmarksBar = true;
    /// Frosted, see-through panels (off: solid ones)
    bool glassEffects = true;
    /// Highlights, tabs and panels glide to their place (off: they jump)
    bool smoothMotion = true;
    /// The look (ids of appearance.hpp; an unknown one is the first of its list)
    std::string layout = "classic";
    std::string colors = "lavender";      // or "pack:<id>", a pack's theme
    std::string glassLevel = "light";
    /// The bar takes a little of the page's own colour
    bool tintFromPage = true;
    /// The start screen. wallpaper: an id, "pack:<id>" or "own:<file in the profile>"
    std::string wallpaper = "plain";
    std::string startClock = "digital";
    std::string startFont = "system";
    bool clock24h = true;
    bool showFavorites = true;
    bool showFrequent = true;
    bool recordHistory = true;
    /// Fast downloads: a file is fetched over several connections at once
    /// (like a download accelerator). Off by default: one connection.
    bool fastDownloads = false;
    int downloadConnections = 8;      // used when fastDownloads is on (2..16)
    /// Check for browser updates (on NeolyxOS the App Store does this instead)
    bool autoUpdate = true;
    /// Background tabs give up their page when not used for a while (tab_unload.hpp)
    bool unloadTabs = true;
    /// At start, reopen the tabs that were open when the browser last quit
    bool restoreSession = true;
    /// May pages start playing sound by themselves: "block-audio" (only
    /// after a click or key on the page; muted video may) or "allow"
    std::string autoplay = "block-audio";
    /// The version whose What's New page was last shown ("" before the first run)
    std::string lastSeenVersion;

    static constexpr int kMinConnections = 2;
    static constexpr int kMaxConnections = 16;

    std::string effectiveDownloadDir() const;
    /// How many connections a download uses: 1 unless fast downloads are on
    int effectiveConnections() const;

    /// Reads key=value lines; unknown keys are ignored, missing ones keep defaults
    static Settings parse(const std::string& text);
    std::string serialize() const;

    static Settings load(const std::string& path);
    bool save(const std::string& path) const;
};

// ---------------------------------------------------------------------------
// Bookmarks
// ---------------------------------------------------------------------------

struct Bookmark {
    std::string title;
    std::string url;
    std::time_t added = 0;
};

class BookmarkStore {
public:
    explicit BookmarkStore(std::string path = "") : path_(std::move(path)) {}

    void load();
    bool save() const;

    const std::vector<Bookmark>& all() const { return items_; }
    bool contains(const std::string& url) const;
    /// Adds a bookmark at the end; a URL already bookmarked only gets its title updated.
    /// Returns true when a new bookmark was added.
    bool add(const std::string& url, const std::string& title, std::time_t when = std::time(nullptr));
    bool remove(const std::string& url);
    /// Adds the page when it is not bookmarked, removes it when it is; true when it is now bookmarked
    bool toggle(const std::string& url, const std::string& title);
    void clear() { items_.clear(); }

    std::string serialize() const;
    void parse(const std::string& text);

private:
    std::string path_;
    std::vector<Bookmark> items_;
};

// ---------------------------------------------------------------------------
// History
// ---------------------------------------------------------------------------

struct HistoryEntry {
    std::string url;
    std::string title;
    std::time_t lastVisit = 0;
    int visitCount = 0;
};

class HistoryStore {
public:
    static constexpr size_t kMaxEntries = 5000;

    explicit HistoryStore(std::string path = "") : path_(std::move(path)) {}

    void load();
    bool save() const;

    /// Most recent first
    const std::vector<HistoryEntry>& all() const { return items_; }

    /// Records a visit: the URL moves to the front with the new time and title
    void recordVisit(const std::string& url, const std::string& title, std::time_t when = std::time(nullptr));
    /// Sets the title of the URL's entry (a page's title arrives after its visit)
    void updateTitle(const std::string& url, const std::string& title);
    bool remove(const std::string& url);
    void clear() { items_.clear(); }

    /// Entries whose URL or title contains every word of the query (any case); all when it is empty
    std::vector<HistoryEntry> search(const std::string& query, size_t limit = 500) const;

    std::string serialize() const;
    void parse(const std::string& text);

    /// Whether a URL belongs in history (web and file pages, not zepra:// or data:)
    static bool isRecordable(const std::string& url);

    /// "Today", "Yesterday" or a date such as "Mon 24 Nov 2026", for grouping
    static std::string dayLabel(std::time_t when, std::time_t now = std::time(nullptr));

private:
    std::string path_;
    std::vector<HistoryEntry> items_;
};

// ---------------------------------------------------------------------------
// Site permissions
// ---------------------------------------------------------------------------

enum class SitePermission { Cookies, Downloads, Location, Camera, Microphone, Notifications, Popups, Autoplay };
enum class PermissionSetting { Ask, Allow, Block };

/// Every permission, in the order the site panel lists them
const std::vector<SitePermission>& allSitePermissions();
const char* permissionId(SitePermission p);      // "cookies"
const char* permissionLabel(SitePermission p);   // "Cookies and site data"
const char* settingLabel(PermissionSetting s);   // "Allow"
/// What a site gets until the user chooses: cookies and downloads are
/// allowed, pop-ups without a click and autoplaying sound blocked, the rest ask
PermissionSetting defaultSetting(SitePermission p);
/// Whether the browser itself applies this permission today (cookies,
/// downloads, pop-ups); the others are kept for when pages can ask for them
bool permissionEnforced(SitePermission p);
/// The settings a permission offers: Allow/Block, or Ask/Allow/Block
std::vector<PermissionSetting> settingChoices(SitePermission p);

/// Per-site choices, kept in site_permissions.tsv (site, permission, setting).
/// A site is a URL's host ("www.example.com").
class SitePermissionStore {
public:
    explicit SitePermissionStore(std::string path = "") : path_(std::move(path)) {}

    void load();
    bool save() const;

    PermissionSetting get(const std::string& site, SitePermission p) const;
    /// Setting a permission to its default forgets the choice
    void set(const std::string& site, SitePermission p, PermissionSetting s);
    /// Forgets every choice for a site
    void reset(const std::string& site);
    /// Whether the user changed anything for this site
    bool customized(const std::string& site) const;
    /// Sites with choices, sorted
    std::vector<std::string> sites() const;

    std::string serialize() const;
    void parse(const std::string& text);

private:
    struct Entry {
        std::string site;
        SitePermission permission;
        PermissionSetting setting;
    };
    std::string path_;
    std::vector<Entry> items_;
};

// ---------------------------------------------------------------------------
// Page zoom
// ---------------------------------------------------------------------------

/// The next zoom level in percent, larger (direction > 0) or smaller; the
/// same one at either end (30 to 300)
int nextZoomLevel(int percent, int direction);

/// Zoom levels per site, kept in site_zoom.tsv (site, percent)
class SiteZoomStore {
public:
    explicit SiteZoomStore(std::string path = "") : path_(std::move(path)) {}
    void load();
    bool save() const;
    int get(const std::string& site) const;   // 100 until changed
    void set(const std::string& site, int percent);
    std::string serialize() const;
    void parse(const std::string& text);

private:
    std::string path_;
    std::map<std::string, int> levels_;   // those that are not 100
};

// ---------------------------------------------------------------------------
// Session: the open tabs, saved while the browser runs so a crash loses none
// ---------------------------------------------------------------------------

/// One page of a tab's Back/Forward history
struct SessionPage {
    std::string url;
    std::string title;
    float scrollY = 0;
};

struct SessionTab {
    std::string url;
    std::string title;
    float scrollY = 0;
    bool pinned = false;
    std::vector<SessionPage> back;      // oldest first; back.back() is what Back goes to
    std::vector<SessionPage> forward;   // forward.back() is what Forward goes to
};

struct Session {
    /// Back/Forward pages kept per tab in the file (the nearest ones)
    static constexpr size_t kMaxStack = 50;

    /// True only when the run that wrote it quit normally
    bool cleanExit = false;
    size_t activeIndex = 0;
    std::vector<SessionTab> tabs;
    /// The window's size when it was saved (0: not known)
    int windowWidth = 0;
    int windowHeight = 0;

    /// The tabs worth reopening: not the start page or blank tabs. The active
    /// index follows its tab (or falls back to the first one)
    Session restorable() const;

    std::string serialize() const;
    /// A text without the header line is an empty, clean session
    static Session parse(const std::string& text);
    static Session load(const std::string& path);
    bool save(const std::string& path) const;
};

/// At start-up: the tabs to offer after a run that did not quit normally.
/// They are moved to restorePath, so this run's own saves can't overwrite
/// them before the user decides; tabs offered after an earlier crash stay
/// offered when the last run left nothing new. Empty when there is nothing
/// to offer.
Session takeCrashedSession(const std::string& sessionPath, const std::string& restorePath);

}  // namespace ZepraBrowser::UserData
