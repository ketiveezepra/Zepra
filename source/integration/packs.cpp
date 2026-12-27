// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#include "packs.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>

#include "appearance.hpp"
#include "session_store.hpp"
#include "user_data.hpp"

namespace ZepraBrowser::Packs {

static std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

static std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (unsigned char)s[a] <= 0x20) a++;
    while (b > a && (unsigned char)s[b - 1] <= 0x20) b--;
    return s.substr(a, b - a);
}

static bool startsWith(const std::string& s, const std::string& what) { return s.compare(0, what.size(), what) == 0; }

static bool endsWith(const std::string& s, const std::string& what) {
    return s.size() >= what.size() && s.compare(s.size() - what.size(), what.size(), what) == 0;
}

/// One line of text for people: no control characters, cut at a character boundary
static std::string label(const std::string& s, size_t max) {
    std::string out;
    for (char c : s) out += (unsigned char)c < 0x20 || c == 0x7F ? ' ' : c;
    if (out.size() > max) {
        size_t cut = max;
        while (cut > 0 && ((unsigned char)out[cut] & 0xC0) == 0x80) cut--;
        out.resize(cut);
    }
    return trim(out);
}

// ---------------------------------------------------------------------------
// Checks
// ---------------------------------------------------------------------------

bool validId(const std::string& id) {
    if (id.size() < 2 || id.size() > 40 || id.front() == '-' || id.back() == '-') return false;
    return std::all_of(id.begin(), id.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
    });
}

bool validPath(const std::string& path) {
    if (path.empty() || path.size() > 200 || path.front() == '/' || path.back() == '/') return false;
    for (unsigned char c : path) {
        if (c < 0x20 || c == 0x7F || c == '\\' || c == ':') return false;   // (a colon is a drive or a scheme)
    }
    std::istringstream parts(path);
    std::string part;
    while (std::getline(parts, part, '/')) {
        if (part.empty() || part.front() == '.') return false;   // "..", "." and hidden files
    }
    return true;
}

/// A site's name as rules write it: a host of letters, digits, dots and dashes
static bool validHost(const std::string& host) {
    if (host.empty() || host.size() > 253 || host.front() == '.' || host.back() == '.' || host.front() == '-') return false;
    if (host.find("..") != std::string::npos) return false;
    return std::all_of(host.begin(), host.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c >= 0x80;
    });
}

std::string styleProblem(const std::string& css) {
    // An escape can spell any of the words below, so none is allowed
    if (css.find('\\') != std::string::npos) return "styles may not use backslashes";
    if (css.find('<') != std::string::npos) return "styles may not contain <";
    const std::string text = lower(css);
    for (const char* word : {"url(", "@import", "image-set(", "image(", "src(", "cross-fade(", "element("}) {
        if (text.find(word) != std::string::npos) return std::string("styles may not load anything (") + word + ")";
    }
    return {};
}

static std::string selectorProblem(const std::string& selector) {
    if (selector.size() > 500) return "the selector is too long";
    if (selector.find_first_of("{};@") != std::string::npos || selector.find("/*") != std::string::npos)
        return "not a selector: " + label(selector, 60);
    return styleProblem(selector);
}

// ---------------------------------------------------------------------------
// The manifest
// ---------------------------------------------------------------------------

size_t Pack::blockCount() const {
    return (size_t)std::count_if(rules.begin(), rules.end(), [](const AddressRule& r) { return !r.allow; });
}

size_t Pack::hideCount() const {
    size_t n = 0;
    for (const SiteStyle& s : styles) n += s.hides;
    return n;
}

size_t Pack::styleCount() const {
    return (size_t)std::count_if(styles.begin(), styles.end(), [](const SiteStyle& s) { return s.hides == 0; });
}

/// "example.com", "*.example.com" or an address with * in it
static std::string readAddressRule(const std::string& line, AddressRule& rule) {
    std::string p = lower(line);
    if (startsWith(p, "||")) p = p.substr(2);
    if (startsWith(p, "*.") && validHost(p.substr(2))) p = p.substr(2);
    if (endsWith(p, "^")) p.pop_back();
    if (validHost(p)) {
        if (p.find('.') == std::string::npos) return "not a site: " + label(line, 60);
        rule.pattern = p;
        return {};
    }
    for (const char* scheme : {"https://", "http://"}) {
        if (startsWith(p, scheme)) p = p.substr(std::string(scheme).size());
    }
    if (p.size() > 500 || p.find_first_of(" \t") != std::string::npos) return "not an address: " + label(line, 60);
    if (std::count_if(p.begin(), p.end(), [](char c) { return c != '*'; }) < 4)
        return "this would block nearly everything: " + label(line, 60);
    rule.pattern = p;
    rule.wildcard = true;
    return {};
}

Parsed parse(const std::string& manifest, const ReadFile& read) {
    Parsed out;
    Pack& pack = out.pack;
    int number = 0;
    auto fail = [&](const std::string& why) {
        out.error = (number ? "Line " + std::to_string(number) + ": " : std::string()) + why;
        return out;
    };
    if (manifest.size() > kMaxFileBytes) return fail("the file is too big");

    std::string section, site;
    bool sawPack = false;
    size_t wildcards = 0;
    std::string text = manifest;
    if (startsWith(text, "\xEF\xBB\xBF")) text = text.substr(3);
    std::istringstream in(text);
    std::string raw;
    while (std::getline(in, raw)) {
        number++;
        const std::string line = trim(raw);
        if (line.empty() || line[0] == ';') continue;   // (# begins a selector or a colour)

        // [section] or [section site]
        const bool attribute = section == "hide" && line[0] == '[' && line.find('=') != std::string::npos;   // [data-ad="1"]
        if (line.front() == '[' && line.back() == ']' && !attribute) {
            const std::string inside = trim(line.substr(1, line.size() - 2));
            const size_t gap = inside.find_first_of(" \t");
            section = lower(inside.substr(0, gap));
            site = gap == std::string::npos ? "" : lower(trim(inside.substr(gap)));
            if (site == "*") site.clear();
            if (!site.empty() && !validHost(site)) return fail("not a site: " + label(site, 60));
            const bool rules = section == "block" || section == "allow" || section == "hide" || section == "style";
            if (!rules && section != "pack" && section != "theme") return fail("no section is named [" + label(section, 40) + "]");
            if (!rules && !site.empty()) return fail("[" + section + "] takes no site");
            if (section == "pack") sawPack = true;
            continue;
        }

        if (section == "block" || section == "allow") {
            AddressRule rule;
            if (std::string why = readAddressRule(line, rule); !why.empty()) return fail(why);
            rule.site = site;
            rule.allow = section == "allow";
            if (rule.wildcard && ++wildcards > kMaxWildcards) return fail("too many rules with * or a path");
            if (pack.rules.size() >= kMaxRules) return fail("too many rules");
            pack.rules.push_back(std::move(rule));
            continue;
        }
        if (section == "hide") {
            if (std::string why = selectorProblem(line); !why.empty()) return fail(why);
            // Each its own rule: one the engine cannot read spoils no other
            if (pack.styles.empty() || pack.styles.back().site != site || pack.styles.back().hides == 0)
                pack.styles.push_back({site, "", 0});
            pack.styles.back().css += line + "{display:none !important}\n";
            if (++pack.styles.back().hides > kMaxRules) return fail("too many rules");
            continue;
        }

        // key = value
        const size_t eq = line.find('=');
        if (section.empty() || eq == std::string::npos) return fail("expected key = value");
        const std::string key = lower(trim(line.substr(0, eq)));
        const std::string value = trim(line.substr(eq + 1));
        if (section == "style") {
            if (key != "file") return fail("[style] has only file = name.css");
            if (!validPath(value) || !endsWith(lower(value), ".css")) return fail("not a .css file of the pack: " + label(value, 80));
            std::string css;
            if (!read || !read(value, css)) return fail("cannot read " + value);
            if (css.size() > kMaxFileBytes) return fail(value + " is too big");
            if (std::string why = styleProblem(css); !why.empty()) return fail(value + ": " + why);
            pack.styles.push_back({site, css + "\n", 0});
        } else if (section == "pack") {
            if (key == "format") {
                if (value != std::to_string(kFormat)) return fail("this pack needs a newer Zepra (format " + label(value, 10) + ")");
            } else if (key == "id") {
                if (!validId(value)) return fail("an id has 2 to 40 small letters, digits and dashes");
                pack.id = value;
            } else if (key == "name") pack.name = label(value, 60);
            else if (key == "version") pack.version = label(value, 20);
            else if (key == "author") pack.author = label(value, 60);
            else if (key == "description") pack.description = label(value, 300);
            else return fail("[pack] has no " + label(key, 40));
        } else {   // theme
            Theme& theme = pack.theme;
            if (key == "accent") {
                uint32_t rgb = 0;
                if (!Appearance::parseColor(value, rgb)) return fail("a colour is written #RRGGBB");
                theme.accent = rgb;
            } else if (key == "backdrop") {
                theme.backdrop.clear();
                std::istringstream words(value);
                std::string word;
                while (words >> word) {
                    uint32_t rgb = 0;
                    if (!Appearance::parseColor(word, rgb)) return fail("a colour is written #RRGGBB");
                    theme.backdrop.push_back(rgb);
                }
                if (theme.backdrop.size() != 3) return fail("backdrop has three colours");
            } else if (key == "wallpaper") {
                const std::string name = lower(value);
                const bool picture = endsWith(name, ".jpg") || endsWith(name, ".jpeg") || endsWith(name, ".png");
                if (!validPath(value) || !picture) return fail("not a .jpg or .png file of the pack: " + label(value, 80));
                theme.wallpaper = value;
            } else if (key == "text") {
                if (value != "light" && value != "dark") return fail("text is light or dark");
                theme.lightText = value == "light";
            } else if (key == "clock") {
                if (Appearance::clockById(value) != value) return fail("no clock is named " + label(value, 40));
                theme.clock = value;
            } else if (key == "font") {
                if (Appearance::startFontById(value).id != value) return fail("no font is named " + label(value, 40));
                theme.font = value;
            } else if (key == "layout") {
                if (Appearance::layoutById(value).id != value) return fail("no layout is named " + label(value, 40));
                theme.layout = value;
            } else {
                return fail("[theme] has no " + label(key, 40));
            }
        }
    }
    number = 0;
    if (!sawPack) return fail("There is no [pack] section");
    if (pack.id.empty()) return fail("[pack] needs an id");
    if (pack.name.empty()) return fail("[pack] needs a name");
    if (pack.theme.empty() && pack.rules.empty() && pack.styles.empty()) return fail("The pack changes nothing");
    return out;
}

// ---------------------------------------------------------------------------
// Matching
// ---------------------------------------------------------------------------

std::string hostOf(const std::string& url) {
    const size_t scheme = url.find("://");
    if (scheme == std::string::npos) return {};
    const size_t start = scheme + 3;
    std::string host = url.substr(start, url.find_first_of("/\\?#", start) - start);
    if (size_t at = host.rfind('@'); at != std::string::npos) host = host.substr(at + 1);
    if (!host.empty() && host.front() == '[') host = host.substr(0, host.find(']') + 1);   // IPv6
    else host = host.substr(0, host.find(':'));
    while (!host.empty() && host.back() == '.') host.pop_back();
    return lower(host);
}

bool hostMatches(const std::string& host, const std::string& site) {
    if (site.empty() || host.size() < site.size() || !endsWith(host, site)) return false;
    return host.size() == site.size() || host[host.size() - site.size() - 1] == '.';
}

bool wildcardMatches(const std::string& pattern, const std::string& text) {
    // The last * is the only one that ever has to be tried again
    size_t p = 0, t = 0, star = std::string::npos, from = 0;
    while (t < text.size()) {
        if (p < pattern.size() && pattern[p] == '*') {
            star = p++;
            from = t;
        } else if (p < pattern.size() && pattern[p] == text[t]) {
            p++;
            t++;
        } else if (star != std::string::npos) {
            p = star + 1;
            t = ++from;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*') p++;
    return p == pattern.size();
}

static bool isWebUrl(const std::string& url) { return startsWith(url, "http://") || startsWith(url, "https://"); }

void RuleSet::add(const Pack& pack) {
    const size_t at = names_.size();
    names_.push_back(pack.name);
    for (const AddressRule& r : pack.rules) {
        const size_t index = rules_.size();
        rules_.push_back({r.pattern, r.site, at, r.allow});
        if (r.wildcard) wildcards_.push_back(index);
        else byHost_[r.pattern].push_back(index);
    }
    styles_.insert(styles_.end(), pack.styles.begin(), pack.styles.end());
}

const std::string* RuleSet::blocks(const std::string& pageUrl, const std::string& url) const {
    if (rules_.empty()) return nullptr;
    if (!isWebUrl(pageUrl)) return nullptr;   // the browser's own pages and local files are left alone
    const size_t scheme = url.find("://");
    if (scheme == std::string::npos) return nullptr;
    const std::string kind = lower(url.substr(0, scheme));
    if (kind != "http" && kind != "https" && kind != "ws" && kind != "wss") return nullptr;

    const std::string page = hostOf(pageUrl), host = hostOf(url);
    const Rule* blocked = nullptr;
    // True when an exception settles it
    auto look = [&](const Rule& r) {
        if (!r.site.empty() && !hostMatches(page, r.site)) return false;
        if (r.allow) return true;
        if (!blocked) blocked = &r;
        return false;
    };
    // The host, then each site above it
    for (size_t at = 0; at < host.size();) {
        if (auto it = byHost_.find(host.substr(at)); it != byHost_.end()) {
            for (size_t i : it->second) {
                if (look(rules_[i])) return nullptr;
            }
        }
        const size_t dot = host.find('.', at);
        if (dot == std::string::npos) break;
        at = dot + 1;
    }
    if (!wildcards_.empty()) {
        // The address without its scheme; a very long one is judged by its start
        const std::string address = lower(url.substr(scheme + 3, 2048));
        for (size_t i : wildcards_) {
            if (wildcardMatches(rules_[i].pattern, address) && look(rules_[i])) return nullptr;
        }
    }
    return blocked ? &names_[blocked->pack] : nullptr;
}

std::string RuleSet::styleFor(const std::string& pageUrl) const {
    std::string css;
    if (!isWebUrl(pageUrl)) return css;
    const std::string host = hostOf(pageUrl);
    for (const SiteStyle& s : styles_) {
        if (s.site.empty() || hostMatches(host, s.site)) css += s.css;
    }
    return css;
}

// ---------------------------------------------------------------------------
// The list and the page's links
// ---------------------------------------------------------------------------

std::string serializeList(const std::vector<Installed>& list) {
    std::string out = "# Zepra packs: folder, on or off\n";
    for (const Installed& p : list) out += UserData::escapeField(p.folder) + "\t" + (p.on ? "on" : "off") + "\n";
    return out;
}

std::vector<Installed> parseList(const std::string& text) {
    std::vector<Installed> out;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line) && out.size() < kMaxPacks) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        const std::vector<std::string> fields = UserData::splitFields(line);
        if (fields.empty()) continue;
        Installed p;
        p.folder = UserData::unescapeField(fields[0]);
        p.on = fields.size() < 2 || fields[1] != "off";
        const bool known = std::any_of(out.begin(), out.end(), [&](const Installed& o) { return o.folder == p.folder; });
        if (!p.folder.empty() && !known) out.push_back(std::move(p));
    }
    return out;
}

std::string percentDecode(const std::string& text, bool plusIsSpace) {
    auto hex = [](char c) {
        return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    };
    std::string out;
    for (size_t i = 0; i < text.size(); i++) {
        if (text[i] == '%' && i + 2 < text.size() && hex(text[i + 1]) >= 0 && hex(text[i + 2]) >= 0) {
            out += (char)(hex(text[i + 1]) * 16 + hex(text[i + 2]));
            i += 2;
        } else {
            out += plusIsSpace && text[i] == '+' ? ' ' : text[i];
        }
    }
    return out;
}

bool parseAction(const std::string& url, Action& out) {
    const std::string prefix = std::string(kPageUrl) + "/";
    if (!startsWith(url, prefix)) return false;
    std::string rest = url.substr(prefix.size());
    rest = rest.substr(0, rest.find('#'));
    std::string query;
    if (size_t q = rest.find('?'); q != std::string::npos) {
        query = rest.substr(q + 1);
        rest.resize(q);
    }
    Action action;
    const size_t slash = rest.find('/');
    action.verb = rest.substr(0, slash);
    if (slash != std::string::npos) action.id = rest.substr(slash + 1);
    const bool aboutOne = action.verb == "on" || action.verb == "off" || action.verb == "theme" ||
                          action.verb == "reload" || action.verb == "remove";
    const bool general = action.verb == "choose" || action.verb == "load" || action.verb == "sample";
    if (!aboutOne && !general) return false;
    if (aboutOne != !action.id.empty()) return false;
    std::istringstream fields(query);
    std::string field;
    while (std::getline(fields, field, '&')) {
        if (startsWith(field, "folder=")) action.folder = trim(percentDecode(field.substr(7), true));
    }
    out = std::move(action);
    return true;
}

// ---------------------------------------------------------------------------
// The page
// ---------------------------------------------------------------------------

static std::string count(size_t n, const char* one, const char* many) {
    return std::to_string(n) + " " + (n == 1 ? one : many);
}

static std::string button(const std::string& verb, const std::string& key, const char* text, const char* kind = "") {
    return "<a class=\"button " + std::string(kind) + "\" href=\"" + kPageUrl + "/" + verb + "/" + SessionStore::htmlEscape(key) +
           "\">" + text + "</a>";
}

static std::string cardHtml(const Card& card) {
    using SessionStore::htmlEscape;
    const Pack& pack = card.pack;
    const std::string name = !pack.name.empty() ? pack.name : card.folder;
    std::string out = std::string("<div class=\"pack") + (card.on && card.error.empty() ? "" : " off") + "\">";
    const uint32_t color = pack.theme.accent ? Appearance::readableAccent(*pack.theme.accent) : 0x7C4DEB;
    out += "<div class=\"pack-top\"><div class=\"pack-mark\" style=\"background:" + Appearance::colorText(color) + "\"></div>";
    out += "<div class=\"pack-title\"><div class=\"pack-name\">" + htmlEscape(name) + "</div><div class=\"pack-meta\">";
    std::string meta = pack.version.empty() ? "" : "Version " + pack.version;
    if (!pack.author.empty()) meta += (meta.empty() ? "By " : " by ") + pack.author;
    out += htmlEscape(meta) + "</div></div></div>";

    if (!card.error.empty()) {
        out += "<div class=\"pack-error\">" + htmlEscape(card.error) + "</div>";
    } else {
        if (!pack.description.empty()) out += "<div class=\"pack-about\">" + htmlEscape(pack.description) + "</div>";
        std::vector<std::string> does;
        if (!pack.theme.empty()) does.push_back("Theme");
        if (size_t n = pack.blockCount()) does.push_back("Blocks " + count(n, "address", "addresses"));
        if (size_t n = pack.hideCount()) does.push_back("Hides " + count(n, "page part", "page parts"));
        if (size_t n = pack.styleCount()) does.push_back("Restyles " + count(n, "site", "sites"));
        out += "<div class=\"chips\">";
        for (const std::string& d : does) out += "<span class=\"chip\">" + d + "</span>";
        out += "</div>";
    }
    out += "<div class=\"pack-folder\">" + htmlEscape(card.folder) + "</div><div class=\"buttons\">";
    if (card.error.empty()) {
        out += card.on ? button("off", card.key, "Turn off") : button("on", card.key, "Turn on", "primary");
        if (card.on && !pack.theme.empty())
            out += card.themeInUse ? std::string("<span class=\"in-use\">Theme in use</span>") : button("theme", card.key, "Use theme", "primary");
    }
    out += button("reload", card.key, "Reload") + button("remove", card.key, "Remove", "danger");
    return out + "</div></div>";
}

std::string fillPage(std::string html, const std::vector<Card>& cards, const std::string& notice, bool noticeIsError) {
    auto put = [&html](const std::string& marker, const std::string& with) {
        if (size_t at = html.find(marker); at != std::string::npos) html.replace(at, marker.size(), with);
    };
    std::string list;
    for (const Card& card : cards) list += cardHtml(card);
    if (cards.empty()) {
        list = "<div class=\"empty\"><div class=\"empty-title\">No packs yet</div>"
               "<div>Load a pack's folder, or try the sample.</div></div>";
    }
    const std::string shown = notice.empty() ? "" : std::string("<div class=\"notice") + (noticeIsError ? " error" : "") + "\">" +
                                                        SessionStore::htmlEscape(notice) + "</div>";
    put("<!--zepra:notice-->", shown);
    put("<!--zepra:packs-->", list);
    return html;
}

}  // namespace ZepraBrowser::Packs
