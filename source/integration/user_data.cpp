// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#include "user_data.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace ZepraBrowser::UserData {

// ---------------------------------------------------------------------------
// Profile folder and files
// ---------------------------------------------------------------------------

static std::string homeDir() {
    if (const char* home = std::getenv("HOME"); home && *home) return home;
    if (const char* profile = std::getenv("USERPROFILE"); profile && *profile) return profile;
    return ".";
}

static std::string& temporaryProfileDir() {
    static std::string dir;
    return dir;
}

void setTemporaryProfile(const std::string& dir) { temporaryProfileDir() = dir; }

const std::string& temporaryProfile() { return temporaryProfileDir(); }

static std::string g_accountDir;

void setProfileDir(const std::string& dir) { g_accountDir = dir; }

// Recovery mode's temporary profile wins over any account folder: nothing in a
// rescue run reads or writes a real profile.
std::string profileDir() {
    if (!temporaryProfileDir().empty()) return baseProfileDir();
    return g_accountDir.empty() ? baseProfileDir() : g_accountDir;
}

std::string baseProfileDir() {
    std::string dir;
    if (!temporaryProfileDir().empty()) {
        dir = temporaryProfileDir();
    } else if (const char* env = std::getenv("ZEPRA_PROFILE_DIR"); env && *env) {
        dir = env;
    } else if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) {
        dir = std::string(xdg) + "/zepra";
    } else {
        dir = homeDir() + "/.config/zepra";
    }
    // History, cookies and site data: the profile is the user's alone (0700)
    static std::string secured;
    if (secured != dir) {
        std::error_code ec;
        fs::create_directories(dir, ec);
        fs::permissions(dir, fs::perms::owner_all, fs::perm_options::replace, ec);
        if (!ec) secured = dir;
    }
    return dir;
}

std::string defaultDownloadDir() {
    if (!temporaryProfileDir().empty()) return temporaryProfileDir() + "/Downloads";
    if (const char* env = std::getenv("XDG_DOWNLOAD_DIR"); env && *env) return env;
    return homeDir() + "/Downloads";
}

std::string escapeField(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (char c : value) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '\t': out += "\\t"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            default: out += c;
        }
    }
    return out;
}

std::string unescapeField(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i) {
        char c = value[i];
        if (c == '\\' && i + 1 < value.size()) {
            char n = value[++i];
            out += n == 't' ? '\t' : n == 'n' ? '\n' : n == 'r' ? '\r' : n;
        } else {
            out += c;
        }
    }
    return out;
}

std::vector<std::string> splitFields(const std::string& line) {
    std::vector<std::string> fields;
    size_t start = 0;
    while (true) {
        size_t tab = line.find('\t', start);
        fields.push_back(unescapeField(line.substr(start, tab == std::string::npos ? std::string::npos : tab - start)));
        if (tab == std::string::npos) break;
        start = tab + 1;
    }
    return fields;
}

bool writeFileAtomic(const std::string& path, const std::string& text) {
    if (path.empty()) return false;
    std::error_code ec;
    fs::path target(path);
    if (target.has_parent_path()) fs::create_directories(target.parent_path(), ec);
    std::string temp = path + ".tmp";
#ifdef _WIN32
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out << text;
        if (!out.flush()) return false;
    }
#else
    {
        // Created readable by the user only (history, bookmarks, settings)
        int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0) return false;
        ::fchmod(fd, 0600);
        size_t off = 0;
        while (off < text.size()) {
            ssize_t n = ::write(fd, text.data() + off, text.size() - off);
            if (n <= 0) {
                ::close(fd);
                fs::remove(temp, ec);
                return false;
            }
            off += static_cast<size_t>(n);
        }
        ::close(fd);
    }
#endif
    fs::rename(temp, target, ec);
    if (ec) {
        fs::remove(temp, ec);
        return false;
    }
    return true;
}

static std::string readFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return "";
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

std::string percentEncode(const std::string& text) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : text) {
        if (std::isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~') {
            out += (char)c;
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

std::string hostOf(const std::string& url) {
    size_t start = url.find("://");
    start = start == std::string::npos ? 0 : start + 3;
    size_t end = url.find_first_of("/?#", start);
    std::string host = url.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (size_t at = host.rfind('@'); at != std::string::npos) host = host.substr(at + 1);
    if (!host.empty() && host[0] != '[') {
        if (size_t colon = host.find(':'); colon != std::string::npos) host = host.substr(0, colon);
    }
    return host;
}

std::string cleanTitle(const std::string& title) {
    std::string out;
    bool space = false;
    for (unsigned char c : title) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
            space = !out.empty();
            continue;
        }
        if (space) out += ' ';
        space = false;
        out += (char)c;
    }
    return out;
}

static std::string toLower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

// ---------------------------------------------------------------------------
// Search engines
// ---------------------------------------------------------------------------

const std::vector<SearchEngine>& searchEngines() {
    static const std::vector<SearchEngine> engines = {
        // Bing first: it is the default, and it answers this browser with results today
        {"bing", "Bing", "https://www.bing.com/search?q={query}"},
        {"google", "Google", "https://www.google.com/search?q={query}"},
        {"duckduckgo", "DuckDuckGo", "https://html.duckduckgo.com/html/?q={query}"},
        {"brave", "Brave Search", "https://search.brave.com/search?q={query}"},
        {"startpage", "Startpage", "https://www.startpage.com/do/search?q={query}"},
        {"ecosia", "Ecosia", "https://www.ecosia.org/search?q={query}"},
        {"yahoo", "Yahoo", "https://search.yahoo.com/search?p={query}"},
        {"qwant", "Qwant", "https://www.qwant.com/?q={query}"},
        {"wikipedia", "Wikipedia", "https://en.wikipedia.org/w/index.php?search={query}"},
        {"ketivee", "Ketivee", "https://ketivee.com/search?q={query}"},
    };
    return engines;
}

const SearchEngine& searchEngineById(const std::string& id) {
    for (const SearchEngine& engine : searchEngines()) {
        if (engine.id == id) return engine;
    }
    return searchEngines().front();
}

std::string buildSearchUrl(const SearchEngine& engine, const std::string& query) {
    std::string url = engine.queryUrl;
    std::string encoded = percentEncode(query);
    size_t at = url.find("{query}");
    if (at == std::string::npos) return url + encoded;
    return url.replace(at, 7, encoded);
}

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------

std::string Settings::effectiveDownloadDir() const {
    return downloadDir.empty() ? defaultDownloadDir() : downloadDir;
}

static bool parseBool(const std::string& value, bool fallback) {
    std::string v = toLower(value);
    if (v == "1" || v == "true" || v == "yes" || v == "on") return true;
    if (v == "0" || v == "false" || v == "no" || v == "off") return false;
    return fallback;
}

Settings Settings::parse(const std::string& text) {
    Settings settings;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        std::string value = unescapeField(line.substr(eq + 1));
        if (key == "search_engine") settings.searchEngine = searchEngineById(value).id;
        else if (key == "home_page") settings.homePage = value.empty() ? "zepra://start" : value;
        else if (key == "download_dir") settings.downloadDir = value;
        else if (key == "show_bookmarks_bar") settings.showBookmarksBar = parseBool(value, settings.showBookmarksBar);
        else if (key == "glass_effects") settings.glassEffects = parseBool(value, settings.glassEffects);
        else if (key == "smooth_motion") settings.smoothMotion = parseBool(value, settings.smoothMotion);
        else if (key == "layout") settings.layout = value;
        else if (key == "colors") settings.colors = value;
        else if (key == "glass_level") settings.glassLevel = value;
        else if (key == "tint_from_page") settings.tintFromPage = parseBool(value, settings.tintFromPage);
        else if (key == "wallpaper") settings.wallpaper = value;
        else if (key == "start_clock") settings.startClock = value;
        else if (key == "start_font") settings.startFont = value;
        else if (key == "clock_24h") settings.clock24h = parseBool(value, settings.clock24h);
        else if (key == "show_favorites") settings.showFavorites = parseBool(value, settings.showFavorites);
        else if (key == "show_frequent") settings.showFrequent = parseBool(value, settings.showFrequent);
        else if (key == "record_history") settings.recordHistory = parseBool(value, settings.recordHistory);
        else if (key == "fast_downloads") settings.fastDownloads = parseBool(value, settings.fastDownloads);
        else if (key == "download_connections") {
            try {
                settings.downloadConnections = std::clamp(std::stoi(value), kMinConnections, kMaxConnections);
            } catch (...) {
            }
        }
        else if (key == "auto_update") settings.autoUpdate = parseBool(value, settings.autoUpdate);
        else if (key == "unload_tabs") settings.unloadTabs = parseBool(value, settings.unloadTabs);
        else if (key == "restore_session") settings.restoreSession = parseBool(value, settings.restoreSession);
        else if (key == "autoplay") settings.autoplay = value == "allow" ? "allow" : "block-audio";
        else if (key == "last_seen_version") settings.lastSeenVersion = value;
    }
    return settings;
}

std::string Settings::serialize() const {
    std::ostringstream out;
    out << "# Zepra browser settings\n";
    out << "search_engine=" << escapeField(searchEngine) << "\n";
    out << "home_page=" << escapeField(homePage) << "\n";
    out << "download_dir=" << escapeField(downloadDir) << "\n";
    out << "show_bookmarks_bar=" << (showBookmarksBar ? "true" : "false") << "\n";
    out << "glass_effects=" << (glassEffects ? "true" : "false") << "\n";
    out << "smooth_motion=" << (smoothMotion ? "true" : "false") << "\n";
    out << "layout=" << escapeField(layout) << "\n";
    out << "colors=" << escapeField(colors) << "\n";
    out << "glass_level=" << escapeField(glassLevel) << "\n";
    out << "tint_from_page=" << (tintFromPage ? "true" : "false") << "\n";
    out << "wallpaper=" << escapeField(wallpaper) << "\n";
    out << "start_clock=" << escapeField(startClock) << "\n";
    out << "start_font=" << escapeField(startFont) << "\n";
    out << "clock_24h=" << (clock24h ? "true" : "false") << "\n";
    out << "show_favorites=" << (showFavorites ? "true" : "false") << "\n";
    out << "show_frequent=" << (showFrequent ? "true" : "false") << "\n";
    out << "record_history=" << (recordHistory ? "true" : "false") << "\n";
    out << "fast_downloads=" << (fastDownloads ? "true" : "false") << "\n";
    out << "download_connections=" << downloadConnections << "\n";
    out << "auto_update=" << (autoUpdate ? "true" : "false") << "\n";
    out << "unload_tabs=" << (unloadTabs ? "true" : "false") << "\n";
    out << "restore_session=" << (restoreSession ? "true" : "false") << "\n";
    out << "autoplay=" << (autoplay == "allow" ? "allow" : "block-audio") << "\n";
    out << "last_seen_version=" << escapeField(lastSeenVersion) << "\n";
    return out.str();
}

int Settings::effectiveConnections() const {
    return fastDownloads ? std::clamp(downloadConnections, kMinConnections, kMaxConnections) : 1;
}

Settings Settings::load(const std::string& path) { return parse(readFile(path)); }

bool Settings::save(const std::string& path) const { return writeFileAtomic(path, serialize()); }

// ---------------------------------------------------------------------------
// Bookmarks
// ---------------------------------------------------------------------------

void BookmarkStore::load() { parse(readFile(path_)); }

bool BookmarkStore::save() const { return writeFileAtomic(path_, serialize()); }

bool BookmarkStore::contains(const std::string& url) const {
    return std::any_of(items_.begin(), items_.end(), [&](const Bookmark& b) { return b.url == url; });
}

bool BookmarkStore::add(const std::string& url, const std::string& rawTitle, std::time_t when) {
    if (url.empty()) return false;
    std::string title = cleanTitle(rawTitle);
    for (Bookmark& b : items_) {
        if (b.url == url) {
            if (!title.empty()) b.title = title;
            return false;
        }
    }
    items_.push_back({title.empty() ? url : title, url, when});
    return true;
}

bool BookmarkStore::remove(const std::string& url) {
    auto it = std::remove_if(items_.begin(), items_.end(), [&](const Bookmark& b) { return b.url == url; });
    if (it == items_.end()) return false;
    items_.erase(it, items_.end());
    return true;
}

bool BookmarkStore::toggle(const std::string& url, const std::string& title) {
    if (remove(url)) return false;
    add(url, title);
    return true;
}

std::string BookmarkStore::serialize() const {
    std::string out;
    for (const Bookmark& b : items_) {
        out += escapeField(b.url) + "\t" + escapeField(b.title) + "\t" + std::to_string((long long)b.added) + "\n";
    }
    return out;
}

void BookmarkStore::parse(const std::string& text) {
    items_.clear();
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        auto f = splitFields(line);
        if (f[0].empty()) continue;
        Bookmark b;
        b.url = f[0];
        b.title = f.size() > 1 && !f[1].empty() ? f[1] : f[0];
        b.added = f.size() > 2 ? (std::time_t)std::atoll(f[2].c_str()) : 0;
        if (!contains(b.url)) items_.push_back(std::move(b));
    }
}

// ---------------------------------------------------------------------------
// History
// ---------------------------------------------------------------------------

void HistoryStore::load() { parse(readFile(path_)); }

bool HistoryStore::save() const { return writeFileAtomic(path_, serialize()); }

bool HistoryStore::isRecordable(const std::string& url) {
    return url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0 || url.rfind("file://", 0) == 0;
}

void HistoryStore::recordVisit(const std::string& url, const std::string& rawTitle, std::time_t when) {
    if (!isRecordable(url)) return;
    std::string title = cleanTitle(rawTitle);
    HistoryEntry entry;
    entry.url = url;
    auto it = std::find_if(items_.begin(), items_.end(), [&](const HistoryEntry& e) { return e.url == url; });
    if (it != items_.end()) {
        entry = std::move(*it);
        items_.erase(it);
    }
    if (!title.empty()) entry.title = title;
    entry.lastVisit = when;
    entry.visitCount++;
    items_.insert(items_.begin(), std::move(entry));
    if (items_.size() > kMaxEntries) items_.resize(kMaxEntries);
}

void HistoryStore::updateTitle(const std::string& url, const std::string& rawTitle) {
    std::string title = cleanTitle(rawTitle);
    if (title.empty()) return;
    for (HistoryEntry& e : items_) {
        if (e.url == url) {
            e.title = title;
            return;
        }
    }
}

bool HistoryStore::remove(const std::string& url) {
    auto it = std::remove_if(items_.begin(), items_.end(), [&](const HistoryEntry& e) { return e.url == url; });
    if (it == items_.end()) return false;
    items_.erase(it, items_.end());
    return true;
}

std::vector<HistoryEntry> HistoryStore::search(const std::string& query, size_t limit) const {
    std::vector<std::string> words;
    {
        std::istringstream in(toLower(query));
        std::string word;
        while (in >> word) words.push_back(word);
    }
    std::vector<HistoryEntry> out;
    for (const HistoryEntry& e : items_) {
        if (out.size() >= limit) break;
        if (!words.empty()) {
            std::string hay = toLower(e.url) + " " + toLower(e.title);
            bool all = std::all_of(words.begin(), words.end(),
                                   [&](const std::string& w) { return hay.find(w) != std::string::npos; });
            if (!all) continue;
        }
        out.push_back(e);
    }
    return out;
}

std::string HistoryStore::serialize() const {
    std::string out;
    for (const HistoryEntry& e : items_) {
        out += escapeField(e.url) + "\t" + escapeField(e.title) + "\t" + std::to_string((long long)e.lastVisit) +
               "\t" + std::to_string(e.visitCount) + "\n";
    }
    return out;
}

void HistoryStore::parse(const std::string& text) {
    items_.clear();
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line) && items_.size() < kMaxEntries) {
        if (line.empty()) continue;
        auto f = splitFields(line);
        if (f[0].empty()) continue;
        HistoryEntry e;
        e.url = f[0];
        e.title = f.size() > 1 ? f[1] : "";
        e.lastVisit = f.size() > 2 ? (std::time_t)std::atoll(f[2].c_str()) : 0;
        e.visitCount = f.size() > 3 ? std::max(1, std::atoi(f[3].c_str())) : 1;
        items_.push_back(std::move(e));
    }
    std::stable_sort(items_.begin(), items_.end(),
                     [](const HistoryEntry& a, const HistoryEntry& b) { return a.lastVisit > b.lastVisit; });
}

// Thread-safe localtime: localtime_s on Windows takes its arguments the other way round
static void localTime(std::time_t t, std::tm& out) {
#ifdef _WIN32
    localtime_s(&out, &t);
#else
    localtime_r(&t, &out);
#endif
}

std::string HistoryStore::dayLabel(std::time_t when, std::time_t now) {
    std::tm whenTm{}, nowTm{};
    localTime(when, whenTm);
    localTime(now, nowTm);
    // Midnight of each day, so "yesterday" is the calendar day before
    std::tm a = whenTm, b = nowTm;
    a.tm_hour = a.tm_min = a.tm_sec = 0;
    b.tm_hour = b.tm_min = b.tm_sec = 0;
    a.tm_isdst = b.tm_isdst = -1;
    double days = std::difftime(std::mktime(&b), std::mktime(&a)) / 86400.0;
    if (days < 0.5 && days > -0.5) return "Today";
    if (days >= 0.5 && days < 1.5) return "Yesterday";
    char buf[64];
    std::strftime(buf, sizeof buf, "%a %d %b %Y", &whenTm);
    return buf;
}

// ---------------------------------------------------------------------------
// Site permissions
// ---------------------------------------------------------------------------

const std::vector<SitePermission>& allSitePermissions() {
    static const std::vector<SitePermission> all = {
        SitePermission::Cookies,  SitePermission::Downloads,  SitePermission::Location,
        SitePermission::Camera,   SitePermission::Microphone, SitePermission::Notifications,
        SitePermission::Popups,   SitePermission::Autoplay,
    };
    return all;
}

const char* permissionId(SitePermission p) {
    switch (p) {
        case SitePermission::Cookies: return "cookies";
        case SitePermission::Downloads: return "downloads";
        case SitePermission::Location: return "location";
        case SitePermission::Camera: return "camera";
        case SitePermission::Microphone: return "microphone";
        case SitePermission::Notifications: return "notifications";
        case SitePermission::Popups: return "popups";
        case SitePermission::Autoplay: return "autoplay";
    }
    return "";
}

const char* permissionLabel(SitePermission p) {
    switch (p) {
        case SitePermission::Cookies: return "Cookies";
        case SitePermission::Downloads: return "Downloads";
        case SitePermission::Location: return "Location";
        case SitePermission::Camera: return "Camera";
        case SitePermission::Microphone: return "Microphone";
        case SitePermission::Notifications: return "Notifications";
        case SitePermission::Popups: return "Pop-ups";
        case SitePermission::Autoplay: return "Autoplay with sound";
    }
    return "";
}

const char* settingLabel(PermissionSetting s) {
    switch (s) {
        case PermissionSetting::Ask: return "Ask";
        case PermissionSetting::Allow: return "Allow";
        case PermissionSetting::Block: return "Block";
    }
    return "";
}

PermissionSetting defaultSetting(SitePermission p) {
    if (p == SitePermission::Popups) return PermissionSetting::Block;   // a pop-up needs a click
    if (p == SitePermission::Autoplay) return PermissionSetting::Block;   // sound needs a click (Settings::autoplay)
    return (p == SitePermission::Cookies || p == SitePermission::Downloads) ? PermissionSetting::Allow
                                                                           : PermissionSetting::Ask;
}

bool permissionEnforced(SitePermission p) {
    return p == SitePermission::Cookies || p == SitePermission::Downloads || p == SitePermission::Popups ||
           p == SitePermission::Autoplay;
}

std::vector<PermissionSetting> settingChoices(SitePermission p) {
    if (permissionEnforced(p)) return {PermissionSetting::Allow, PermissionSetting::Block};
    return {PermissionSetting::Ask, PermissionSetting::Allow, PermissionSetting::Block};
}

static bool permissionFromId(const std::string& id, SitePermission& out) {
    for (SitePermission p : allSitePermissions()) {
        if (id == permissionId(p)) {
            out = p;
            return true;
        }
    }
    return false;
}

static bool settingFromId(const std::string& id, PermissionSetting& out) {
    if (id == "ask") out = PermissionSetting::Ask;
    else if (id == "allow") out = PermissionSetting::Allow;
    else if (id == "block") out = PermissionSetting::Block;
    else return false;
    return true;
}

void SitePermissionStore::load() { parse(readFile(path_)); }

bool SitePermissionStore::save() const { return writeFileAtomic(path_, serialize()); }

PermissionSetting SitePermissionStore::get(const std::string& site, SitePermission p) const {
    for (const Entry& e : items_) {
        if (e.site == site && e.permission == p) return e.setting;
    }
    return defaultSetting(p);
}

void SitePermissionStore::set(const std::string& site, SitePermission p, PermissionSetting s) {
    if (site.empty()) return;
    items_.erase(std::remove_if(items_.begin(), items_.end(),
                                [&](const Entry& e) { return e.site == site && e.permission == p; }),
                 items_.end());
    if (s != defaultSetting(p)) items_.push_back({site, p, s});
}

void SitePermissionStore::reset(const std::string& site) {
    items_.erase(std::remove_if(items_.begin(), items_.end(), [&](const Entry& e) { return e.site == site; }),
                 items_.end());
}

bool SitePermissionStore::customized(const std::string& site) const {
    return std::any_of(items_.begin(), items_.end(), [&](const Entry& e) { return e.site == site; });
}

std::vector<std::string> SitePermissionStore::sites() const {
    std::vector<std::string> out;
    for (const Entry& e : items_) {
        if (std::find(out.begin(), out.end(), e.site) == out.end()) out.push_back(e.site);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::string SitePermissionStore::serialize() const {
    std::string out;
    for (const Entry& e : items_) {
        std::string setting = e.setting == PermissionSetting::Ask ? "ask"
                            : e.setting == PermissionSetting::Allow ? "allow" : "block";
        out += escapeField(e.site) + "\t" + permissionId(e.permission) + "\t" + setting + "\n";
    }
    return out;
}

void SitePermissionStore::parse(const std::string& text) {
    items_.clear();
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto f = splitFields(line);
        if (f.size() < 3) continue;
        SitePermission p;
        PermissionSetting s;
        std::string site = unescapeField(f[0]);
        if (site.empty() || !permissionFromId(f[1], p) || !settingFromId(f[2], s)) continue;
        set(site, p, s);
    }
}

// ---------------------------------------------------------------------------
// Page zoom
// ---------------------------------------------------------------------------

static constexpr int kZoomLevels[] = {30, 50, 67, 80, 90, 100, 110, 125, 150, 175, 200, 250, 300};

int nextZoomLevel(int percent, int direction) {
    if (direction > 0) {
        for (int level : kZoomLevels) if (level > percent) return level;
        return kZoomLevels[std::size(kZoomLevels) - 1];
    }
    for (size_t i = std::size(kZoomLevels); i > 0; i--) if (kZoomLevels[i - 1] < percent) return kZoomLevels[i - 1];
    return kZoomLevels[0];
}

void SiteZoomStore::load() { parse(readFile(path_)); }
bool SiteZoomStore::save() const { return writeFileAtomic(path_, serialize()); }

int SiteZoomStore::get(const std::string& site) const {
    auto it = levels_.find(site);
    return it == levels_.end() ? 100 : it->second;
}

void SiteZoomStore::set(const std::string& site, int percent) {
    if (site.empty()) return;
    percent = std::clamp(percent, 30, 300);
    if (percent == 100) levels_.erase(site);
    else levels_[site] = percent;
}

std::string SiteZoomStore::serialize() const {
    std::string out;
    for (const auto& [site, percent] : levels_) out += escapeField(site) + "\t" + std::to_string(percent) + "\n";
    return out;
}

void SiteZoomStore::parse(const std::string& text) {
    levels_.clear();
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        auto f = splitFields(line);
        if (f.size() < 2) continue;
        int percent = std::atoi(f[1].c_str());
        if (percent > 0) set(f[0], percent);
    }
}

// ---------------------------------------------------------------------------
// Session
// ---------------------------------------------------------------------------

// Version 1 had only "tab <url> <title>" lines; version 2 adds the scroll
// position, the Back/Forward pages after each tab line and the window size.
static constexpr const char* kSessionHeaderV1 = "zepra-session\t1";
static constexpr const char* kSessionHeader = "zepra-session\t2";

static bool worthRestoring(const std::string& url) {
    return !url.empty() && url != "zepra://start" && url != "about:blank";
}

Session Session::restorable() const {
    Session out;
    out.cleanExit = cleanExit;
    out.windowWidth = windowWidth;
    out.windowHeight = windowHeight;
    for (size_t i = 0; i < tabs.size(); ++i) {
        if (!worthRestoring(tabs[i].url)) continue;
        if (i == activeIndex) out.activeIndex = out.tabs.size();
        out.tabs.push_back(tabs[i]);
    }
    return out;
}

static std::string scrollField(float y) {
    if (!(y > 0) || y > 1e7f) return "0";   // NaN, negative or absurd: the top
    return std::to_string(static_cast<long>(y));
}

static float parseScroll(const std::string& s) {
    char* end = nullptr;
    double v = std::strtod(s.c_str(), &end);
    if (end == s.c_str() || !(v > 0) || v > 1e7) return 0;
    return static_cast<float>(v);
}

static void writePages(std::string& out, const char* kind, const std::vector<SessionPage>& pages) {
    // The nearest pages are at the end of the stack
    size_t from = pages.size() > Session::kMaxStack ? pages.size() - Session::kMaxStack : 0;
    for (size_t i = from; i < pages.size(); ++i) {
        if (pages[i].url.empty()) continue;
        out += std::string(kind) + "\t" + escapeField(pages[i].url) + "\t" + escapeField(cleanTitle(pages[i].title)) +
               "\t" + scrollField(pages[i].scrollY) + "\n";
    }
}

std::string Session::serialize() const {
    std::string out = std::string(kSessionHeader) + "\n";
    out += std::string("clean\t") + (cleanExit ? "1" : "0") + "\n";
    out += "active\t" + std::to_string(activeIndex) + "\n";
    if (windowWidth > 0 && windowHeight > 0) {
        out += "window\t" + std::to_string(windowWidth) + "\t" + std::to_string(windowHeight) + "\n";
    }
    for (const SessionTab& tab : tabs) {
        out += "tab\t" + escapeField(tab.url) + "\t" + escapeField(cleanTitle(tab.title)) + "\t" +
               scrollField(tab.scrollY) + (tab.pinned ? "\tpinned" : "") + "\n";
        writePages(out, "back", tab.back);
        writePages(out, "fwd", tab.forward);
    }
    return out;
}

Session Session::parse(const std::string& text) {
    Session session;
    session.cleanExit = true;
    std::istringstream in(text);
    std::string line;
    if (!std::getline(in, line) || (line != kSessionHeader && line != kSessionHeaderV1)) return session;
    session.cleanExit = false;  // a session without its clean line did not finish
    while (std::getline(in, line)) {
        auto f = splitFields(line);
        if (f.size() >= 2 && f[0] == "clean") {
            session.cleanExit = f[1] == "1";
        } else if (f.size() >= 2 && f[0] == "active") {
            session.activeIndex = static_cast<size_t>(std::strtoull(f[1].c_str(), nullptr, 10));
        } else if (f.size() >= 3 && f[0] == "window") {
            long w = std::strtol(f[1].c_str(), nullptr, 10), h = std::strtol(f[2].c_str(), nullptr, 10);
            if (w > 0 && h > 0 && w <= 32768 && h <= 32768) {
                session.windowWidth = static_cast<int>(w);
                session.windowHeight = static_cast<int>(h);
            }
        } else if (f.size() >= 2 && f[0] == "tab" && !f[1].empty()) {
            SessionTab tab;
            tab.url = f[1];
            if (f.size() > 2) tab.title = f[2];
            if (f.size() > 3) tab.scrollY = parseScroll(f[3]);
            tab.pinned = f.size() > 4 && f[4] == "pinned";
            session.tabs.push_back(std::move(tab));
        } else if (f.size() >= 2 && (f[0] == "back" || f[0] == "fwd") && !f[1].empty() && !session.tabs.empty()) {
            auto& pages = f[0] == "back" ? session.tabs.back().back : session.tabs.back().forward;
            if (pages.size() >= kMaxStack) pages.erase(pages.begin());
            pages.push_back({f[1], f.size() > 2 ? f[2] : "", f.size() > 3 ? parseScroll(f[3]) : 0.0f});
        }
    }
    if (session.activeIndex >= session.tabs.size()) session.activeIndex = 0;
    return session;
}

Session Session::load(const std::string& path) { return parse(readFile(path)); }

bool Session::save(const std::string& path) const { return writeFileAtomic(path, serialize()); }

Session takeCrashedSession(const std::string& sessionPath, const std::string& restorePath) {
    Session last = Session::load(sessionPath).restorable();
    if (!last.cleanExit && !last.tabs.empty()) {
        last.save(restorePath);
        return last;
    }
    // An offer from an earlier crash that was neither taken nor ended by a clean quit
    Session earlier = Session::load(restorePath).restorable();
    if (!earlier.cleanExit && !earlier.tabs.empty()) return earlier;
    return {};
}

}  // namespace ZepraBrowser::UserData

