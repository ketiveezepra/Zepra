#pragma once

// The site panel: what the browser knows about the open site and what the
// user allows it. It opens from the icon at the left of the address bar and
// shows the connection (and the site's certificate), its cookies and stored
// data, and its permissions. Included once into zepra_browser.cpp, after
// browser_panels.hpp.

#include <map>
#include <set>

namespace SI = ZepraBrowser::SiteInfo;
namespace NET = Zepra::Networking;

static UD::SitePermissionStore g_sitePermissions;
static void loadSiteZoom();   // page_zoom.hpp

// The page's site: its host for web pages, "" for the browser's own pages
static std::string siteOfUrl(const std::string& url) {
    if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) return "";
    return UD::hostOf(url);
}
static std::string currentSite() { return siteOfUrl(g_currentUrl); }

// -- Certificates ---------------------------------------------------------------

struct CertCheck {
    std::mutex mutex;
    bool done = false;
    SI::Report report;
};
static std::map<std::string, std::shared_ptr<CertCheck>> g_certChecks;   // by "host:port"

// The certificate check for a https URL, started in the background the first time
static std::shared_ptr<CertCheck> certCheckFor(const std::string& url, bool again = false) {
    std::string host = UD::hostOf(url);
    int port = SI::portOf(url);
    std::string key = host + ":" + std::to_string(port);
    auto it = g_certChecks.find(key);
    if (it != g_certChecks.end() && !again) return it->second;
    auto check = std::make_shared<CertCheck>();
    g_certChecks[key] = check;
    std::thread([check, host, port]() {
        SI::Report r = SI::fetchCertificate(host, port);
        std::lock_guard<std::mutex> lock(check->mutex);
        check->report = std::move(r);
        check->done = true;
    }).detach();
    return check;
}

// 1: the site's certificate checked out, 0: it has a problem, -1: not checked yet
static int certStateOf(const std::string& url) {
    auto it = g_certChecks.find(UD::hostOf(url) + ":" + std::to_string(SI::portOf(url)));
    if (it == g_certChecks.end()) return -1;
    std::lock_guard<std::mutex> lock(it->second->mutex);
    if (!it->second->done) return -1;
    return it->second->report.connected && it->second->report.trusted ? 1 : 0;
}

// -- Cookies ------------------------------------------------------------------

// Whether a cookie for `domain` ("example.com" or ".example.com") belongs to `site`
static bool cookieBelongsTo(std::string domain, const std::string& site) {
    if (!domain.empty() && domain[0] == '.') domain.erase(0, 1);
    auto endsWith = [](const std::string& s, const std::string& tail) {
        return s.size() > tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0 &&
               s[s.size() - tail.size() - 1] == '.';
    };
    return domain == site || endsWith(site, domain) || endsWith(domain, site);
}

static std::vector<NET::Cookie> cookiesOfSite(const std::string& site) {
    std::vector<NET::Cookie> out;
    for (auto& c : NET::getCookieManager().getAllCookies()) {
        if (!c.isExpired() && cookieBelongsTo(c.domain, site)) out.push_back(std::move(c));
    }
    std::sort(out.begin(), out.end(), [](const NET::Cookie& a, const NET::Cookie& b) { return a.name < b.name; });
    return out;
}

static void deleteCookiesOfSite(const std::string& site) {
    for (const auto& c : cookiesOfSite(site)) NET::getCookieManager().deleteCookie(c.domain, c.name, c.path);
}

// Cookies a blocked site sets are deleted on the next frame (the cookie
// store reports them while it holds its own lock, so not from inside that call)
static std::mutex g_blockedCookiesMutex;
static std::vector<NET::Cookie> g_blockedCookies;

static bool siteBlocksCookies(const std::string& cookieDomain) {
    for (const std::string& site : g_sitePermissions.sites()) {
        if (g_sitePermissions.get(site, UD::SitePermission::Cookies) == UD::PermissionSetting::Block &&
            cookieBelongsTo(cookieDomain, site))
            return true;
    }
    return false;
}

static void initSitePermissions() {
    g_sitePermissions = UD::SitePermissionStore(UD::profileDir() + "/site_permissions.tsv");
    g_sitePermissions.load();
    loadSiteZoom();
    NET::getCookieManager().setChangeCallback([](const NET::Cookie& cookie, bool removed) {
        if (removed) return;
        std::lock_guard<std::mutex> lock(g_blockedCookiesMutex);
        g_blockedCookies.push_back(cookie);   // checked against the permissions on the main thread
    });
}

static void sitePermissionsTick() {
    std::vector<NET::Cookie> fresh;
    {
        std::lock_guard<std::mutex> lock(g_blockedCookiesMutex);
        fresh.swap(g_blockedCookies);
    }
    for (const auto& c : fresh) {
        if (siteBlocksCookies(c.domain)) {
            NET::getCookieManager().deleteCookie(c.domain, c.name, c.path);
            std::cout << "[Cookies] Blocked " << c.name << " from " << c.domain << std::endl;
        }
    }
}

// Whether the site of `pageUrl` may start a download
static bool siteAllowsDownloads(const std::string& pageUrl) {
    std::string site = siteOfUrl(pageUrl);
    return site.empty() ||
           g_sitePermissions.get(site, UD::SitePermission::Downloads) != UD::PermissionSetting::Block;
}

// -- A short notice at the bottom of the window ----------------------------------

static std::string g_notice;
static auto g_noticeUntil = std::chrono::steady_clock::now();

static void showNotice(const std::string& message) {
    g_notice = message;
    g_noticeUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
}

static void renderNotice() {
    if (g_notice.empty() || std::chrono::steady_clock::now() > g_noticeUntil) return;
    float w = textWidth(g_notice, 13.0f) + 32, h = 36;
    float x = ((float)g_width - w) / 2, y = (float)g_height - h - 24;
    gfx::rrect(x, y, w, h, 10, 0x2A2233, 235);
    text(g_notice, x + 16, y + 23, 0xFFFFFF, 13.0f);
}

// -- The panel ----------------------------------------------------------------

static float detailRow(float x, float y, float w, const std::string& label, const std::string& value) {
    text(label, x, y + 13, PanelColor::faint, 11.0f);
    text(fitText(value, w - 96, 12.0f), x + 96, y + 13, PanelColor::text, 12.0f);
    return 20;
}

static float drawPermissionRow(float x, float y, float w, const std::string& site, UD::SitePermission p) {
    text(UD::permissionLabel(p), x, y + 18, PanelColor::text, 13.0f);
    UD::PermissionSetting current = g_sitePermissions.get(site, p);
    auto choices = UD::settingChoices(p);
    float cx = x + w;
    for (auto it = choices.rbegin(); it != choices.rend(); ++it) {
        UD::PermissionSetting s = *it;
        std::string label = UD::settingLabel(s);
        float cw = textWidth(label, 12.0f) + 18;
        cx -= cw;
        bool selected = s == current;
        bool over = chromeButton(cx, y + 3, cw, 24, [site, p, s]() {
            g_sitePermissions.set(site, p, s);
            g_sitePermissions.save();
            if (p == UD::SitePermission::Cookies && s == UD::PermissionSetting::Block) deleteCookiesOfSite(site);
        });
        uint32_t bg = selected ? (s == UD::PermissionSetting::Block ? PanelColor::danger : PanelColor::accent)
                               : over ? PanelColor::hover : 0xFFFFFF;
        gfx::rrect(cx, y + 3, cw, 24, 6, bg);
        if (!selected) Glass::outline(cx, y + 3, cw, 24, 6, PanelColor::border);
        text(label, cx + 9, y + 19, selected ? 0xFFFFFF : PanelColor::text, 12.0f);
        cx -= 4;
    }
    return 32;
}

/// What a storage key's localStorage and databases hold
struct SiteStorage {
    size_t items = 0, itemBytes = 0, databaseBytes = 0;
    bool databases = false;   // (one may hold nothing yet)
};
static double g_siteStorageReadMs = -1e18;   // when siteStorage() asks the brokers again

/// (Read again after a second, or later when it takes long: the panel is drawn
/// every frame, and what no page uses comes from the disk)
static const SiteStorage& siteStorage(const std::string& storageKey) {
    static SiteStorage last;
    static std::string lastKey;
    if (storageKey == lastKey && steadyMs() < g_siteStorageReadMs) return last;
    lastKey = storageKey;
    last = {};
    if (storageKey.empty()) return last;
    const double start = steadyMs();
    std::tie(last.items, last.itemBytes) = storageBroker().localUsage(storageKey);
    last.databaseBytes = idbBroker().usage(storageKey);
    last.databases = idbBroker().hasDatabases(storageKey);
    g_siteStorageReadMs = steadyMs() + std::max(1000.0, 20 * (steadyMs() - start));
    return last;
}

/// Empties a storage key's localStorage and databases, on disk too
static void clearKeptStorage(const std::string& storageKey) {
    if (storageKey.empty()) return;
    storageBroker().clearLocal(storageKey);
    storageBroker().flush(true);
    idbBroker().clear(storageKey);
    idbBroker().flush(true);
    g_siteStorageReadMs = -1e18;
}

static float drawSiteInfoPanel(float x, float y, float w) {
    float y0 = y;
    std::string url = g_currentUrl;
    std::string site = currentSite();
    bool https = url.rfind("https://", 0) == 0;

    if (site.empty()) {
        bool file = url.rfind("file://", 0) == 0;
        text(file ? "This is a file on your computer." : "This is one of Zepra's own pages.", x, y + 14,
             PanelColor::text, 13.0f);
        text(fitText(file ? "Files don't use connections, cookies or permissions." : "It has no cookies or permissions.",
                     w, 11.0f), x, y + 34, PanelColor::faint, 11.0f);
        return 48;
    }

    // Connection
    panelSectionLabel(x, y, "CONNECTION");
    y += 24;
    if (!https) {
        gfx::circle(x + 8, y + 10, 8, PanelColor::danger);
        text("!", x + 6, y + 15, 0xFFFFFF, 12.0f);
        text("Not secure", x + 26, y + 15, PanelColor::danger, 14.0f);
        y += 24;
        text(fitText("This page uses plain HTTP: what you send it,", w, 11.0f), x, y + 10, PanelColor::sub, 11.0f);
        text(fitText("like passwords, can be read on the way.", w, 11.0f), x, y + 25, PanelColor::sub, 11.0f);
        y += 40;
    } else {
        auto check = certCheckFor(url);
        bool done;
        SI::Report r;
        {
            std::lock_guard<std::mutex> lock(check->mutex);
            done = check->done;
            if (done) r = check->report;
        }
        if (!done) {
            text("Checking the certificate…", x, y + 15, PanelColor::sub, 13.0f);
            y += 28;
        } else {
            bool good = r.connected && r.trusted;
            uint32_t color = good ? 0x15803D : PanelColor::danger;
            gfx::circle(x + 8, y + 10, 8, color);
            if (good) {
                gfx::rect(x + 4, y + 9, 3, 2, 0xFFFFFF);   // a small tick
                gfx::rect(x + 6, y + 11, 2, 2, 0xFFFFFF);
                gfx::rect(x + 8, y + 7, 2, 4, 0xFFFFFF);
                gfx::rect(x + 10, y + 5, 2, 3, 0xFFFFFF);
            } else {
                text("!", x + 6, y + 15, 0xFFFFFF, 12.0f);
            }
            text(good ? "Connection is secure" : r.connected ? "Certificate problem" : "Couldn't check the certificate",
                 x + 26, y + 15, color, 14.0f);
            y += 24;
            if (!good) {
                text(fitText(r.problem, w, 11.0f), x, y + 10, PanelColor::sub, 11.0f);
                y += 20;
            }
            if (!r.chain.empty()) {
                const SI::Certificate& c = r.chain[0];
                y += 4;
                panelSectionLabel(x, y, "CERTIFICATE");
                y += 22;
                y += detailRow(x, y, w, "Issued to", c.commonName.empty() ? c.subject : c.commonName);
                y += detailRow(x, y, w, "Issued by", c.issuerName.empty() ? c.issuer : c.issuerName);
                std::string valid = c.validFrom + " to " + c.validUntil;
                y += detailRow(x, y, w, "Valid", valid);
                y += detailRow(x, y, w, "Expires in", c.daysLeft < 0 ? "Expired" : std::to_string(c.daysLeft) + " days");
                if (!c.altNames.empty()) {
                    std::string covers = c.altNames[0];
                    if (c.altNames.size() > 1) covers += " and " + std::to_string(c.altNames.size() - 1) + " more";
                    y += detailRow(x, y, w, "Covers", covers);
                }
                if (!c.keyType.empty()) y += detailRow(x, y, w, "Key", c.keyType);
                y += detailRow(x, y, w, "Protocol", r.protocol + (r.cipher.empty() ? "" : ", " + r.cipher));
                if (r.chain.size() > 1) {
                    std::string chain;
                    for (size_t i = 1; i < r.chain.size(); i++) {
                        if (i > 1) chain += " > ";
                        chain += r.chain[i].commonName.empty() ? r.chain[i].issuerName : r.chain[i].commonName;
                    }
                    y += detailRow(x, y, w, "Chain", chain);
                }
                text("SHA-256 fingerprint", x, y + 13, PanelColor::faint, 11.0f);
                y += 18;
                // 95 characters: two lines of 16 bytes
                text(c.sha256.substr(0, 48), x, y + 12, PanelColor::sub, 10.0f);
                text(c.sha256.size() > 48 ? c.sha256.substr(48) : "", x, y + 26, PanelColor::sub, 10.0f);
                y += 34;
            }
            float bx = x;
            bx += panelTextButton(bx, y, "Check again", [url]() { certCheckFor(url, true); }) + 8;
            if (!r.chain.empty()) {
                std::string fp = r.chain[0].sha256;
                panelTextButton(bx, y, "Copy fingerprint", [fp]() {
                    ZepraBrowser::Clipboard::instance().copy(fp);
                    showNotice("Fingerprint copied");
                });
            }
            y += 36;
        }
    }

    // Cookies
    y += 10;
    auto cookies = cookiesOfSite(site);
    panelSectionLabel(x, y, "COOKIES  (" + std::to_string(cookies.size()) + ")");
    y += 22;
    if (cookies.empty()) {
        text(g_sitePermissions.get(site, UD::SitePermission::Cookies) == UD::PermissionSetting::Block
                 ? "Cookies are blocked for this site." : "This site has no cookies.",
             x, y + 12, PanelColor::faint, 12.0f);
        y += 24;
    }
    size_t shown = 0;
    for (const auto& c : cookies) {
        if (shown++ == 25) {
            text("and " + std::to_string(cookies.size() - 25) + " more", x, y + 12, PanelColor::faint, 11.0f);
            y += 20;
            break;
        }
        text(fitText(c.name, w - 40, 12.0f), x, y + 13, PanelColor::text, 12.0f);
        std::string meta = c.domain;
        if (c.persistent) {
            std::time_t t = std::chrono::system_clock::to_time_t(c.expires);
            char buf[32];
            std::strftime(buf, sizeof buf, "%Y-%m-%d", std::localtime(&t));
            meta += "  -  until " + std::string(buf);
        } else {
            meta += "  -  this session";
        }
        if (c.secure) meta += "  -  Secure";
        if (c.httpOnly) meta += "  -  HttpOnly";
        text(fitText(meta, w - 40, 10.0f), x, y + 28, PanelColor::faint, 10.0f);
        NET::Cookie copy = c;
        bool over = chromeButton(x + w - 26, y + 6, 22, 22, [copy]() {
            NET::getCookieManager().deleteCookie(copy.domain, copy.name, copy.path);
        });
        if (over) gfx::circle(x + w - 15, y + 17, 11, PanelColor::hover);
        svg("ui-close.svg", x + w - 22, y + 10, 14, PanelColor::sub);
        y += 38;
    }
    if (!cookies.empty()) {
        panelTextButton(x, y, "Delete cookies for this site", [site]() {
            deleteCookiesOfSite(site);
            showNotice("Cookies deleted for " + site);
        }, false, true);
        y += 34;
    }
    text(fitText("Cookies last until Zepra closes.", w, 10.0f), x, y + 10, PanelColor::faint, 10.0f);
    y += 22;

    // Site data (localStorage and IndexedDB)
    y += 8;
    panelSectionLabel(x, y, "SITE DATA");
    y += 22;
    const std::string storageKey = Broker::storageKeyForUrl(url);
    const SiteStorage stored = siteStorage(storageKey);
    const bool any = stored.items || stored.databases;
    const float clearWidth = textWidth("Clear", 12.0f) + 20;
    text(fitText(any ? "Local storage: " + std::to_string(stored.items) + " items, " + DL::formatBytes((int64_t)stored.itemBytes) +
                           "; databases: " + DL::formatBytes((int64_t)stored.databaseBytes)
                     : std::string("No local storage or databases"),
                 any ? w - clearWidth - 8 : w, 12.0f), x, y + 14, PanelColor::text, 12.0f);
    if (any) {
        panelTextButton(x + w - clearWidth, y, "Clear", [storageKey]() {
            clearKeptStorage(storageKey);
            showNotice("Local storage and databases cleared");
        }, false, true);
    }
    y += 34;

    // Permissions
    y += 8;
    panelSectionLabel(x, y, "PERMISSIONS");
    y += 22;
    bool notice = false;
    for (UD::SitePermission p : UD::allSitePermissions()) {
        if (!UD::permissionEnforced(p) && !notice) {
            notice = true;
            text(fitText("Pages can't ask for these yet. Your choice is kept.", w, 10.0f), x, y + 10,
                 PanelColor::faint, 10.0f);
            y += 18;
        }
        y += drawPermissionRow(x, y, w, site, p);
    }
    if (g_sitePermissions.customized(site)) {
        y += 4;
        panelTextButton(x, y, "Reset permissions", [site]() {
            g_sitePermissions.reset(site);
            g_sitePermissions.save();
        });
        y += 34;
    }
    y += 8;
    panelTextButton(x, y, "Clear all data for this site", [site, storageKey]() {
        deleteCookiesOfSite(site);
        clearKeptStorage(storageKey);
        // The sessionStorage of its pages is the tabs', and outlives them
        storageBroker().clearSession(storageKey);
        forgetClosedSessions(storageKey);
        showNotice("Cookies and storage cleared for " + site);
    }, false, true);
    y += 40;
    return y - y0;
}

// Site settings in the settings panel: every site with its own permissions
static float drawSiteSettingsSection(float x, float y, float w) {
    float y0 = y;
    panelSectionLabel(x, y, "SITE SETTINGS");
    y += 22;
    auto all = NET::getCookieManager().getAllCookies();
    std::set<std::string> domains;
    for (const auto& c : all) domains.insert(c.domain);
    text(std::to_string(all.size()) + " cookies from " + std::to_string(domains.size()) + " sites", x, y + 14,
         PanelColor::text, 12.0f);
    if (!all.empty()) {
        panelTextButton(x + w - textWidth("Delete all", 12.0f) - 20, y, "Delete all", []() {
            NET::getCookieManager().deleteAllCookies();
            showNotice("All cookies deleted");
        }, false, true);
    }
    y += 32;
    auto sites = g_sitePermissions.sites();
    if (sites.empty()) {
        text(fitText("No site has its own permissions. Open a site's panel", w, 11.0f), x, y + 10, PanelColor::faint, 11.0f);
        text(fitText("from the icon left of the address to change them.", w, 11.0f), x, y + 25, PanelColor::faint, 11.0f);
        y += 36;
    }
    for (const std::string& s : sites) {
        std::string summary;
        for (UD::SitePermission p : UD::allSitePermissions()) {
            UD::PermissionSetting v = g_sitePermissions.get(s, p);
            if (v == UD::defaultSetting(p)) continue;
            if (!summary.empty()) summary += ", ";
            summary += std::string(UD::permissionLabel(p)) + ": " + UD::settingLabel(v);
        }
        text(fitText(s, w - 70, 12.0f), x, y + 13, PanelColor::text, 12.0f);
        text(fitText(summary, w - 70, 10.0f), x, y + 28, PanelColor::faint, 10.0f);
        panelTextButton(x + w - textWidth("Reset", 12.0f) - 20, y + 4, "Reset", [s]() {
            g_sitePermissions.reset(s);
            g_sitePermissions.save();
        });
        y += 40;
    }
    return y - y0;
}
