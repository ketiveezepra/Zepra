// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "session_store.hpp"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <cstdint>
#include <unordered_map>

namespace ZepraBrowser::SessionStore {

// ---------------------------------------------------------------------------
// Closed tabs
// ---------------------------------------------------------------------------

bool ClosedTabs::worthKeeping(const std::string& url) {
    return !url.empty() && url.rfind("zepra:", 0) != 0 && url != "about:blank";
}

bool ClosedTabs::push(ClosedTab tab) {
    if (!worthKeeping(tab.page.url)) return false;
    tab.back = trimStack(tab.back);
    tab.forward = trimStack(tab.forward);
    tabs_.push_back(std::move(tab));
    while (tabs_.size() > kMax) tabs_.pop_front();
    return true;
}

std::optional<ClosedTab> ClosedTabs::pop() { return take(0); }

std::optional<ClosedTab> ClosedTabs::take(size_t at) {
    if (at >= tabs_.size()) return std::nullopt;
    auto it = tabs_.end() - 1 - static_cast<std::ptrdiff_t>(at);
    ClosedTab tab = std::move(*it);
    tabs_.erase(it);
    return tab;
}

std::vector<Page> trimStack(const std::vector<Page>& pages, size_t max) {
    if (pages.size() <= max) return pages;
    return std::vector<Page>(pages.end() - static_cast<std::ptrdiff_t>(max), pages.end());
}

// ---------------------------------------------------------------------------
// Tiles
// ---------------------------------------------------------------------------

static std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string tileHost(const std::string& url) {
    size_t colon = url.find("://");
    if (colon == std::string::npos) return {};
    std::string scheme = lower(url.substr(0, colon));
    if (scheme != "http" && scheme != "https") return {};
    size_t start = colon + 3;
    size_t end = url.find_first_of("/?#", start);
    std::string authority = url.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (size_t at = authority.rfind('@'); at != std::string::npos) authority = authority.substr(at + 1);
    std::string host = lower(authority);
    if (!host.empty() && host[0] == '[') {
        size_t close = host.find(']');
        if (close == std::string::npos) return {};
        host = host.substr(0, close + 1);
    } else if (size_t c = host.find(':'); c != std::string::npos) {
        host = host.substr(0, c);
    }
    while (!host.empty() && host.back() == '.') host.pop_back();
    if (host.rfind("www.", 0) == 0 && host.size() > 4) host = host.substr(4);
    return host;
}

std::vector<Tile> favoriteTiles(const std::vector<UserData::Bookmark>& bookmarks, size_t limit) {
    std::vector<Tile> out;
    for (const auto& b : bookmarks) {
        if (out.size() >= limit) break;
        std::string host = tileHost(b.url);
        if (host.empty()) continue;
        out.push_back({b.url, b.title.empty() ? host : b.title, host});
    }
    return out;
}

std::vector<Tile> frequentTiles(const std::vector<UserData::HistoryEntry>& history, size_t limit,
                                const std::vector<Tile>& skip) {
    struct Site {
        long long visits = 0;
        int bestVisits = -1;
        std::time_t lastVisit = 0;
        const UserData::HistoryEntry* best = nullptr;
    };
    std::unordered_map<std::string, Site> sites;
    std::vector<std::string> order;   // first seen first: history is most recent first
    for (const auto& entry : history) {
        std::string host = tileHost(entry.url);
        if (host.empty()) continue;
        auto [it, added] = sites.try_emplace(host);
        if (added) order.push_back(host);
        Site& site = it->second;
        site.visits += std::max(1, entry.visitCount);
        site.lastVisit = std::max(site.lastVisit, entry.lastVisit);
        if (entry.visitCount > site.bestVisits) {
            site.bestVisits = entry.visitCount;
            site.best = &entry;
        }
    }
    for (const Tile& t : skip) sites.erase(t.host);
    order.erase(std::remove_if(order.begin(), order.end(), [&](const std::string& h) { return !sites.count(h); }),
                order.end());
    std::stable_sort(order.begin(), order.end(), [&](const std::string& a, const std::string& b) {
        const Site& x = sites[a];
        const Site& y = sites[b];
        if (x.visits != y.visits) return x.visits > y.visits;
        return x.lastVisit > y.lastVisit;
    });
    std::vector<Tile> out;
    for (const std::string& host : order) {
        if (out.size() >= limit) break;
        const UserData::HistoryEntry* e = sites[host].best;
        out.push_back({e->url, e->title.empty() ? host : e->title, host});
    }
    return out;
}

// ---------------------------------------------------------------------------
// Escaping
// ---------------------------------------------------------------------------

/// The length of the valid UTF-8 sequence at s[i], or 0 when it is not one
static size_t utf8Length(const std::string& s, size_t i) {
    const auto b = [&](size_t k) { return static_cast<unsigned char>(s[k]); };
    unsigned char c = b(i);
    if (c < 0x80) return 1;
    size_t n = 0;
    uint32_t cp = 0;
    if (c >= 0xC2 && c <= 0xDF) { n = 2; cp = c & 0x1F; }
    else if (c >= 0xE0 && c <= 0xEF) { n = 3; cp = c & 0x0F; }
    else if (c >= 0xF0 && c <= 0xF4) { n = 4; cp = c & 0x07; }
    else return 0;
    if (i + n > s.size()) return 0;
    for (size_t k = 1; k < n; ++k) {
        if ((b(i + k) & 0xC0) != 0x80) return 0;
        cp = (cp << 6) | (b(i + k) & 0x3F);
    }
    // Overlong forms, surrogates and values past U+10FFFF
    if ((n == 3 && cp < 0x800) || (n == 4 && (cp < 0x10000 || cp > 0x10FFFF)) || (cp >= 0xD800 && cp <= 0xDFFF))
        return 0;
    return n;
}

std::string jsonString(const std::string& text) {
    static const char* hex = "0123456789abcdef";
    std::string out = "\"";
    for (size_t i = 0; i < text.size();) {
        unsigned char c = static_cast<unsigned char>(text[i]);
        size_t n = utf8Length(text, i);
        if (n == 0) {
            out += "\\ufffd";
            ++i;
            continue;
        }
        if (n > 1) {
            // U+2028 / U+2029 end a line in older script parsers
            if (n == 3 && c == 0xE2 && static_cast<unsigned char>(text[i + 1]) == 0x80 &&
                (static_cast<unsigned char>(text[i + 2]) == 0xA8 || static_cast<unsigned char>(text[i + 2]) == 0xA9)) {
                out += static_cast<unsigned char>(text[i + 2]) == 0xA8 ? "\\u2028" : "\\u2029";
            } else {
                out.append(text, i, n);
            }
            i += n;
            continue;
        }
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20 || c == '<' || c == '>' || c == '&' || c == '\'' || c == 0x7F) {
                    out += "\\u00";
                    out += hex[c >> 4];
                    out += hex[c & 0xF];
                } else {
                    out += static_cast<char>(c);
                }
        }
        ++i;
    }
    out += "\"";
    return out;
}

std::string htmlEscape(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        size_t n = utf8Length(text, i);
        if (n == 0) {
            out += "\xEF\xBF\xBD";
            ++i;
            continue;
        }
        if (n > 1) {
            out.append(text, i, n);
            i += n;
            continue;
        }
        char c = text[i++];
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&#39;"; break;
            default:
                if (static_cast<unsigned char>(c) >= 0x20 || c == '\t' || c == '\n') out += c;
                else out += ' ';
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// The start page
// ---------------------------------------------------------------------------

static std::string tilesJson(const std::vector<Tile>& tiles) {
    std::string out = "[";
    for (size_t i = 0; i < tiles.size(); ++i) {
        if (i) out += ",";
        out += "{\"url\":" + jsonString(tiles[i].url) + ",\"title\":" + jsonString(tiles[i].title) +
               ",\"host\":" + jsonString(tiles[i].host) + "}";
    }
    return out + "]";
}

std::string startPageScript(const StartPageData& data) {
    return "<script>window.__zepra={\"favorites\":" + tilesJson(data.favorites) +
           ",\"frequent\":" + tilesJson(data.frequent) +
           ",\"canRestore\":" + (data.restoreTabs ? "true" : "false") +
           ",\"restoreTabs\":" + std::to_string(data.restoreTabs) +
           ",\"afterCrash\":" + (data.afterCrash ? "true" : "false") + "};</script>";
}

/// The first character of the site's name, upper case when it is a letter
static std::string tileLetter(const std::string& host) {
    if (host.empty()) return "#";
    size_t n = utf8Length(host, 0);
    if (n == 0) return "#";
    std::string letter = host.substr(0, n);
    if (n == 1) letter[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(letter[0])));
    return letter;
}

/// A colour picked from the host, so a site keeps its letter colour
static const char* tileColor(const std::string& host) {
    static const char* colors[] = {"#8B5CF6", "#EC4899", "#3B82F6", "#10B981",
                                   "#F59E0B", "#EF4444", "#14B8A6", "#6366F1"};
    uint32_t h = 0;
    for (char c : host) h = h * 31 + static_cast<unsigned char>(c);
    return colors[h % 8];
}

/// Cuts a title for a tile at a character boundary (the CSS can't ellipsize yet)
static std::string tileTitle(const std::string& title, size_t maxChars = 18) {
    size_t i = 0, chars = 0;
    while (i < title.size() && chars < maxChars) {
        size_t n = utf8Length(title, i);
        i += n ? n : 1;
        ++chars;
    }
    if (i >= title.size()) return title;
    return title.substr(0, i) + "\xE2\x80\xA6";
}

static std::string tileSection(const char* heading, const std::vector<Tile>& tiles,
                               const std::function<bool(const std::string&)>& hasIcon) {
    if (tiles.empty()) return {};
    std::string out = "<section class=\"tiles-section\"><h2 class=\"tiles-heading\">";
    out += heading;
    out += "</h2><div class=\"tiles\">";
    for (const Tile& t : tiles) {
        out += "<a class=\"tile\" href=\"" + htmlEscape(t.url) + "\" title=\"" + htmlEscape(t.title) + "\">";
        if (hasIcon && hasIcon(t.host)) {
            out += "<span class=\"tile-icon\"><img class=\"tile-favicon\" src=\"zepra://favicon/" + htmlEscape(t.host) +
                   "\" alt=\"\"></span>";
        } else {
            out += std::string("<span class=\"tile-icon tile-letter\" style=\"background:") + tileColor(t.host) + "\">" +
                   htmlEscape(tileLetter(t.host)) + "</span>";
        }
        out += "<span class=\"tile-title\">" + htmlEscape(tileTitle(t.title)) + "</span></a>";
    }
    out += "</div></section>";
    return out;
}

std::string startPageSections(const StartPageData& data, const std::function<bool(const std::string&)>& hasIcon) {
    std::string out;
    if (data.restoreTabs && !data.restoreUrl.empty()) {
        const std::string count = std::to_string(data.restoreTabs) + (data.restoreTabs == 1 ? " tab" : " tabs");
        out += "<div class=\"restore-row\">";
        if (data.afterCrash) out += "<span class=\"restore-note\">Zepra didn't close properly last time.</span>";
        out += "<a class=\"restore-link\" href=\"" + htmlEscape(data.restoreUrl) + "\">Reopen last session (" + count +
               ")</a></div>";
    }
    out += tileSection("Favorites", data.favorites, hasIcon);
    out += tileSection("Frequently Visited", data.frequent, hasIcon);
    return out;
}

static size_t findCaseless(const std::string& html, const std::string& needle) {
    std::string lowerHtml = lower(html);
    return lowerHtml.find(needle);
}

std::string injectStartPage(std::string html, const StartPageData& data,
                            const std::function<bool(const std::string&)>& hasIcon) {
    size_t body = findCaseless(html, "<body");
    size_t bodyOpen = body == std::string::npos ? std::string::npos : html.find('>', body);
    if (bodyOpen == std::string::npos) return html;

    const std::string sections = startPageSections(data, hasIcon);
    static const std::string marker = "<!--zepra:sections-->";
    if (size_t at = html.find(marker); at != std::string::npos) {
        html.replace(at, marker.size(), sections);
    } else if (size_t end = findCaseless(html, "</body"); end != std::string::npos && end > bodyOpen) {
        html.insert(end, sections);
    } else {
        html += sections;
    }

    const std::string script = startPageScript(data);
    size_t head = findCaseless(html, "</head");
    if (head != std::string::npos && head < bodyOpen) {
        html.insert(head, script);
    } else {
        html.insert(bodyOpen + 1, script);
    }
    return html;
}

std::string faviconUrlHost(const std::string& url) {
    static const std::string prefix = "zepra://favicon/";
    if (url.size() <= prefix.size() || url.compare(0, prefix.size(), prefix) != 0) return {};
    std::string host = lower(url.substr(prefix.size()));
    host = host.substr(0, host.find_first_of("/?#"));
    // A host name, an IPv4 address or a bracketed IPv6 one: nothing that walks paths
    for (char c : host) {
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_' ||
                  c == '[' || c == ']' || c == ':' || static_cast<unsigned char>(c) >= 0x80;
        if (!ok) return {};
    }
    if (host.empty() || host.find("..") != std::string::npos) return {};
    return host;
}

}  // namespace ZepraBrowser::SessionStore
