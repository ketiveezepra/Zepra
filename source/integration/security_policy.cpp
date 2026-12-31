// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file security_policy.cpp
 * @brief Origins, the scheme gate, mixed content, CORS, Referer, URL
 * resolution and display, and the HTML error pages
 */

#include "security_policy.hpp"

#include "idn.hpp"
#include "site.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <mutex>
#include <string_view>
#include <unordered_map>

namespace ZepraBrowser::Security {

namespace Networking = Zepra::Networking;

namespace {

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool equalsIgnoreCase(const std::string& a, const char* b) {
    size_t n = std::strlen(b);
    if (a.size() != n) return false;
    for (size_t i = 0; i < n; ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
            return false;
    }
    return true;
}

bool startsWithIgnoreCase(const std::string& a, const char* prefix) {
    size_t n = std::strlen(prefix);
    if (a.size() < n) return false;
    for (size_t i = 0; i < n; ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(prefix[i])))
            return false;
    }
    return true;
}

std::string trimSpaces(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && static_cast<unsigned char>(s[a]) <= 0x20) ++a;
    while (b > a && static_cast<unsigned char>(s[b - 1]) <= 0x20) --b;
    return s.substr(a, b - a);
}

// The value of `name`, those of repeated ones joined (Fetch, "get" a header):
// two Access-Control-Allow-Origin headers name no origin
std::string headerValue(const HeaderList& headers, const char* name) {
    std::string out;
    bool found = false;
    for (const auto& [n, v] : headers) {
        if (!equalsIgnoreCase(n, name)) continue;
        out += (found ? ", " : "") + v;
        found = true;
    }
    return out;
}

bool hasHeader(const HeaderList& headers, const char* name) {
    for (const auto& [n, v] : headers) {
        if (equalsIgnoreCase(n, name)) return true;
    }
    return false;
}

// Comma-separated tokens, trimmed and lowercased
std::vector<std::string> tokenList(const std::string& value) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= value.size()) {
        size_t comma = value.find(',', start);
        std::string token = lower(trimSpaces(value.substr(start, comma == std::string::npos ? std::string::npos
                                                                                            : comma - start)));
        if (!token.empty()) out.push_back(token);
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return out;
}

bool isSpecialScheme(const std::string& scheme) {
    return scheme == "http" || scheme == "https" || scheme == "ws" || scheme == "wss" || scheme == "ftp" ||
           scheme == "file";
}

int defaultPort(const std::string& scheme) {
    if (scheme == "http" || scheme == "ws") return 80;
    if (scheme == "https" || scheme == "wss") return 443;
    if (scheme == "ftp") return 21;
    return 0;
}

struct Parts {
    std::string scheme;     // lowercased
    std::string userinfo;   // without '@'
    std::string host;       // as written (brackets kept)
    std::string port;       // digits, "" when absent
    std::string rest;       // path, query, fragment
    bool hierarchical = false;   // "scheme://"
};

Parts split(const std::string& url) {
    Parts p;
    if (!hasScheme(url)) return p;
    size_t colon = url.find(':');
    p.scheme = lower(url.substr(0, colon));
    if (url.compare(colon, 3, "://") != 0) {
        p.rest = url.substr(colon + 1);
        return p;
    }
    p.hierarchical = true;
    size_t start = colon + 3;
    size_t end = url.find_first_of("/?#\\", start);
    if (end == std::string::npos) end = url.size();
    std::string authority = url.substr(start, end - start);
    size_t at = authority.rfind('@');
    if (at != std::string::npos) {
        p.userinfo = authority.substr(0, at);
        authority.erase(0, at + 1);
    }
    if (!authority.empty() && authority[0] == '[') {
        size_t close = authority.find(']');
        p.host = authority.substr(0, close == std::string::npos ? std::string::npos : close + 1);
        if (close != std::string::npos && close + 1 < authority.size() && authority[close + 1] == ':') {
            p.port = authority.substr(close + 2);
        }
    } else {
        size_t pc = authority.rfind(':');
        p.host = authority.substr(0, pc);
        if (pc != std::string::npos) p.port = authority.substr(pc + 1);
    }
    p.rest = url.substr(end);
    return p;
}

bool isLocalhost(const std::string& hostIn) {
    std::string host = lower(hostIn);
    if (host == "localhost" || host == "[::1]" || host == "::1") return true;
    if (host.size() > 10 && host.compare(host.size() - 10, 10, ".localhost") == 0) return true;
    return host.rfind("127.", 0) == 0 && Networking::isIpAddress(host);
}

// RFC 3986 5.2.4 remove_dot_segments on the path of origin + rest (rest:
// path [+ ?query][#fragment])
std::string removeDotSegments(const std::string& origin, const std::string& rest) {
    size_t pathEnd = rest.find_first_of("?#");
    std::string path = rest.substr(0, pathEnd);
    std::string tail = pathEnd == std::string::npos ? "" : rest.substr(pathEnd);
    if (path.find("/.") == std::string::npos && (path.empty() || path[0] != '.')) return origin + rest;
    std::vector<std::string> out;
    size_t i = 0;
    bool trailingSlash = false;
    while (i <= path.size()) {
        size_t next = path.find('/', i);
        if (next == std::string::npos) next = path.size();
        std::string seg = path.substr(i, next - i);
        bool last = next >= path.size();
        if (seg == ".." || equalsIgnoreCase(seg, ".%2e") || equalsIgnoreCase(seg, "%2e.") ||
            equalsIgnoreCase(seg, "%2e%2e")) {
            if (out.size() > 1) out.pop_back();
            trailingSlash = last;
        } else if (seg == "." || equalsIgnoreCase(seg, "%2e")) {
            trailingSlash = last;
        } else if (!(i == 0 && seg.empty())) {
            out.push_back(seg);
            trailingSlash = false;
        } else {
            out.push_back("");   // the leading "/"
        }
        i = next + 1;
    }
    std::string result;
    for (size_t k = 0; k < out.size(); k++) {
        if (k > 0) result += '/';
        result += out[k];
    }
    if (result.empty() || result[0] != '/') result = "/" + result;
    if (trailingSlash && result.back() != '/') result += '/';
    return origin + result + tail;
}

std::string htmlEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&#39;"; break;
            default: out += c;
        }
    }
    return out;
}

// At most `maxBytes` of `s`, cut at a UTF-8 character boundary, with "..." when cut
std::string utf8Prefix(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    size_t cut = maxBytes;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
    return s.substr(0, cut) + "...";
}

int hexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

} // namespace

// ---------------------------------------------------------------------------
// URLs and origins
// ---------------------------------------------------------------------------

bool hasScheme(const std::string& s) {
    if (s.empty() || !std::isalpha(static_cast<unsigned char>(s[0]))) return false;
    for (size_t i = 1; i < s.size(); ++i) {
        char c = s[i];
        if (c == ':') return true;
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '+' && c != '-' && c != '.') return false;
    }
    return false;
}

std::string schemeOf(const std::string& url) {
    if (!hasScheme(url)) return "";
    return lower(url.substr(0, url.find(':')));
}

std::string Origin::serialize() const {
    if (opaque) return "null";
    std::string out = scheme + "://" + host;
    if (port != defaultPort(scheme)) out += ":" + std::to_string(port);
    return out;
}

bool Origin::sameOriginWith(const Origin& other) const {
    if (opaque || other.opaque) return opaque && other.opaque && !opaqueId.empty() && opaqueId == other.opaqueId;
    return scheme == other.scheme && host == other.host && port == other.port;
}

Origin originOf(const std::string& url) {
    Origin origin;
    Parts p = split(url);
    origin.scheme = p.scheme;
    if (p.hierarchical && !p.host.empty() && p.scheme != "file" &&
        (p.scheme == "http" || p.scheme == "https" || p.scheme == "ws" || p.scheme == "wss" || p.scheme == "ftp" ||
         p.scheme == "zepra")) {
        origin.opaque = false;
        origin.host = lower(p.host);
        int port = defaultPort(p.scheme);
        if (!p.port.empty() && p.port.size() <= 5 &&
            std::all_of(p.port.begin(), p.port.end(), [](char c) { return c >= '0' && c <= '9'; })) {
            port = std::stoi(p.port);
        }
        origin.port = port;
        return origin;
    }
    origin.opaqueId = withoutFragment(url).substr(0, withoutFragment(url).find('?'));
    return origin;
}

bool sameOrigin(const std::string& a, const std::string& b) {
    return originOf(a).sameOriginWith(originOf(b));
}

bool isPrivilegedScheme(const std::string& url) {
    std::string scheme = schemeOf(url);
    if (scheme == "file" || scheme == "zepra" || scheme == "view-source" || scheme == "chrome") return true;
    if (scheme == "about") {
        std::string what = lower(withoutFragment(url).substr(6));
        what = what.substr(0, what.find('?'));
        return what != "blank" && what != "srcdoc";
    }
    return false;
}

bool isHttpScheme(const std::string& url) {
    std::string scheme = schemeOf(url);
    return scheme == "http" || scheme == "https";
}

std::string withoutFragment(const std::string& url) {
    size_t hash = url.find('#');
    return hash == std::string::npos ? url : url.substr(0, hash);
}

std::string fragmentOf(const std::string& url) {
    size_t hash = url.find('#');
    if (hash == std::string::npos) return "";
    std::string raw = url.substr(hash + 1);
    std::string out;
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '%' && i + 2 < raw.size() && hexValue(raw[i + 1]) >= 0 && hexValue(raw[i + 2]) >= 0) {
            out += static_cast<char>(hexValue(raw[i + 1]) * 16 + hexValue(raw[i + 2]));
            i += 2;
        } else {
            out += raw[i];
        }
    }
    return out;
}

std::string resolveUrl(const std::string& baseIn, const std::string& hrefIn) {
    // URL parsing drops ASCII tab and newline anywhere and trims C0 and space
    std::string href;
    href.reserve(hrefIn.size());
    for (char c : hrefIn) {
        if (c != '\t' && c != '\n' && c != '\r') href += c;
    }
    href = trimSpaces(href);
    const std::string base = trimSpaces(baseIn);
    Parts b = split(base);

    if (hasScheme(href)) {
        size_t colon = href.find(':');
        std::string scheme = lower(href.substr(0, colon));
        std::string rest = href.substr(colon + 1);
        // "http:page.html" on an http page is relative (special schemes only)
        bool relativeSpecial = isSpecialScheme(scheme) && scheme == b.scheme && b.hierarchical &&
                               (rest.empty() || (rest[0] != '/' && rest[0] != '\\'));
        if (!relativeSpecial) {
            if (isSpecialScheme(scheme)) {
                // Backslashes are slashes in special URLs' authority and path
                size_t tail = rest.find_first_of("?#");
                std::replace(rest.begin(), tail == std::string::npos ? rest.end() : rest.begin() + tail, '\\', '/');
                if (rest.rfind("//", 0) == 0) {
                    size_t pathStart = rest.find_first_of("/?#", 2);
                    if (pathStart != std::string::npos && rest[pathStart] == '/') {
                        return removeDotSegments(scheme + ":" + rest.substr(0, pathStart), rest.substr(pathStart));
                    }
                }
            }
            return scheme + ":" + rest;
        }
        href = rest;
    }

    if (!b.hierarchical) {
        // about:blank, data:, mailto: cannot be a base; only a fragment applies
        if (!href.empty() && href[0] == '#' && !base.empty()) return withoutFragment(base) + href;
        return "";
    }

    const bool special = isSpecialScheme(b.scheme);
    if (special) {
        size_t tail = href.find_first_of("?#");
        std::replace(href.begin(), tail == std::string::npos ? href.end() : href.begin() + tail, '\\', '/');
    }

    // Protocol-relative (//host/path)
    if (href.rfind("//", 0) == 0) {
        size_t pathStart = href.find_first_of("/?#", 2);
        if (pathStart == std::string::npos) return b.scheme + ":" + href + (special ? "/" : "");
        if (href[pathStart] != '/') return b.scheme + ":" + href.substr(0, pathStart) + "/" + href.substr(pathStart);
        return removeDotSegments(b.scheme + ":" + href.substr(0, pathStart), href.substr(pathStart));
    }

    std::string origin = b.scheme + "://" + (b.userinfo.empty() ? "" : b.userinfo + "@") + b.host +
                         (b.port.empty() ? "" : ":" + b.port);
    std::string basePath = b.rest.substr(0, b.rest.find_first_of("?#"));
    if (basePath.empty()) basePath = "/";

    if (href.empty()) return withoutFragment(base);
    if (href[0] == '#') return withoutFragment(base) + href;
    if (href[0] == '?') return origin + basePath + href;
    if (href[0] == '/') return removeDotSegments(origin, href);

    // A relative path: the base's directory
    std::string dir = basePath.substr(0, basePath.rfind('/') + 1);
    if (dir.empty()) dir = "/";
    return removeDotSegments(origin, dir + href);
}

// ---------------------------------------------------------------------------
// What a page may load
// ---------------------------------------------------------------------------

bool isActiveContent(RequestKind kind) {
    switch (kind) {
        case RequestKind::Script:
        case RequestKind::Stylesheet:
        case RequestKind::Fetch:
        case RequestKind::Xhr:
        case RequestKind::Worker:
        case RequestKind::Frame:
        case RequestKind::Font:
            return true;
        default:
            return false;
    }
}

bool pageMayLoad(const std::string& initiator, const std::string& target, RequestKind kind) {
    if (initiator.empty()) return true;   // the browser itself (typed address, bookmarks)
    std::string targetScheme = schemeOf(target);
    if (targetScheme.empty() || targetScheme == "javascript") return false;
    std::string initiatorScheme = schemeOf(initiator);
    // The browser's own pages (start page, settings) load their local files
    if (initiatorScheme == "zepra") return true;
    if (isPrivilegedScheme(target)) {
        if (targetScheme != initiatorScheme) return false;
        // A local page may show local files, never read them with script
        if (targetScheme == "file" && (kind == RequestKind::Fetch || kind == RequestKind::Xhr)) return false;
        return targetScheme == "file";
    }
    if (targetScheme == "data") return kind != RequestKind::Navigation;
    if (targetScheme == "http" || targetScheme == "https" || targetScheme == "blob" || targetScheme == "about" ||
        targetScheme == "ws" || targetScheme == "wss") {
        return true;
    }
    // mailto:, tel: and other external schemes leave the browser only by a link
    if (kind == RequestKind::Navigation && (targetScheme == "mailto" || targetScheme == "tel")) return true;
    return false;
}

MixedContent mixedContentCheck(const std::string& pageUrl, const std::string& target, RequestKind kind) {
    if (kind == RequestKind::Navigation) return MixedContent::Allow;
    if (schemeOf(pageUrl) != "https") return MixedContent::Allow;
    std::string scheme = schemeOf(target);
    if (scheme != "http" && scheme != "ws") return MixedContent::Allow;
    // http://localhost is potentially trustworthy (Secure Contexts section 3.2)
    if (isLocalhost(split(target).host)) return MixedContent::Allow;
    if (scheme == "ws") return MixedContent::Block;
    return isActiveContent(kind) ? MixedContent::Block : MixedContent::Upgrade;
}

std::string upgradeToHttps(const std::string& url) {
    if (schemeOf(url) != "http") return url;
    Parts p = split(url);
    std::string port = p.port == "80" ? "" : p.port;
    return "https://" + (p.userinfo.empty() ? "" : p.userinfo + "@") + p.host + (port.empty() ? "" : ":" + port) +
           p.rest;
}

// ---------------------------------------------------------------------------
// Request and response headers
// ---------------------------------------------------------------------------

bool isForbiddenRequestHeader(const std::string& nameIn) {
    std::string name = lower(trimSpaces(nameIn));
    static const char* const kForbidden[] = {
        "accept-charset", "accept-encoding", "access-control-request-headers", "access-control-request-method",
        "connection", "content-length", "cookie", "cookie2", "date", "dnt", "expect", "host", "keep-alive",
        "origin", "referer", "set-cookie", "te", "trailer", "transfer-encoding", "upgrade", "via",
        "x-http-method", "x-http-method-override", "x-method-override",
    };
    for (const char* f : kForbidden) {
        if (name == f) return true;
    }
    return name.rfind("proxy-", 0) == 0 || name.rfind("sec-", 0) == 0;
}

HeaderList withoutForbiddenHeaders(const HeaderList& headers) {
    HeaderList out;
    for (const auto& header : headers) {
        if (!isForbiddenRequestHeader(header.first)) out.push_back(header);
    }
    return out;
}

// Fetch, "CORS-safelisted request-header": what may go to another origin unasked
static bool isSafelistedHeader(const std::string& nameIn, const std::string& value) {
    if (value.size() > 128) return false;
    const std::string name = lower(nameIn);
    if (name == "accept-language" || name == "content-language") {
        return std::all_of(value.begin(), value.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                   std::string_view(" *,-.;=").find(c) != std::string_view::npos;
        });
    }
    if (name != "accept" && name != "content-type") return false;
    // "CORS-unsafe request-header bytes"
    if (std::any_of(value.begin(), value.end(), [](char c) {
            const auto byte = static_cast<unsigned char>(c);
            return (byte < 0x20 && c != '\t') || byte == 0x7F ||
                   std::string_view("\"():<>?@[\\]{}").find(c) != std::string_view::npos;
        }))
        return false;
    if (name == "accept") return true;
    const std::string type = lower(trimSpaces(value.substr(0, value.find(';'))));
    return type == "application/x-www-form-urlencoded" || type == "multipart/form-data" || type == "text/plain";
}

bool isSimpleCorsRequest(const std::string& methodIn, const HeaderList& headers) {
    std::string method = lower(methodIn);
    if (method != "get" && method != "head" && method != "post") return false;
    return std::all_of(headers.begin(), headers.end(),
                       [](const auto& header) { return isSafelistedHeader(header.first, header.second); });
}

bool corsAllows(const HeaderList& responseHeaders, const std::string& pageOrigin, bool withCredentials) {
    std::string allow = trimSpaces(headerValue(responseHeaders, "Access-Control-Allow-Origin"));
    if (allow.empty()) return false;
    if (allow == "*") return !withCredentials;
    if (allow != pageOrigin) return false;
    if (withCredentials) return trimSpaces(headerValue(responseHeaders, "Access-Control-Allow-Credentials")) == "true";
    return true;
}

bool preflightAllows(const HeaderList& responseHeaders, const std::string& pageOrigin, bool withCredentials,
                     const std::string& method, const HeaderList& requestHeaders) {
    if (!corsAllows(responseHeaders, pageOrigin, withCredentials)) return false;
    std::vector<std::string> methods = tokenList(headerValue(responseHeaders, "Access-Control-Allow-Methods"));
    std::string m = lower(method);
    bool methodOk = m == "get" || m == "head" || m == "post" ||
                    std::find(methods.begin(), methods.end(), m) != methods.end() ||
                    (!withCredentials && std::find(methods.begin(), methods.end(), "*") != methods.end());
    if (!methodOk) return false;
    std::vector<std::string> allowed = tokenList(headerValue(responseHeaders, "Access-Control-Allow-Headers"));
    bool wildcard = !withCredentials && std::find(allowed.begin(), allowed.end(), "*") != allowed.end();
    for (const auto& [name, value] : requestHeaders) {
        HeaderList one{{name, value}};
        if (isSimpleCorsRequest("GET", one)) continue;   // a safelisted header
        std::string n = lower(name);
        if (n == "authorization") {
            // Authorization is never covered by "*"
            if (std::find(allowed.begin(), allowed.end(), n) == allowed.end()) return false;
            continue;
        }
        if (!wildcard && std::find(allowed.begin(), allowed.end(), n) == allowed.end()) return false;
    }
    return true;
}

HeaderList responseHeadersForScript(const HeaderList& headers, bool crossOrigin) {
    std::vector<std::string> exposed;
    bool exposeAll = false;
    if (crossOrigin) {
        exposed = tokenList(headerValue(headers, "Access-Control-Expose-Headers"));
        exposeAll = std::find(exposed.begin(), exposed.end(), "*") != exposed.end() &&
                    trimSpaces(headerValue(headers, "Access-Control-Allow-Credentials")) != "true";
    }
    static const char* const kSafelisted[] = {"cache-control", "content-language", "content-length",
                                              "content-type",  "expires",          "last-modified", "pragma"};
    HeaderList out;
    for (const auto& header : headers) {
        std::string n = lower(header.first);
        if (n == "set-cookie" || n == "set-cookie2") continue;
        if (crossOrigin && !exposeAll) {
            bool ok = std::find(exposed.begin(), exposed.end(), n) != exposed.end();
            for (const char* s : kSafelisted) ok = ok || n == s;
            if (!ok) continue;
        }
        out.push_back(header);
    }
    return out;
}

std::string referrerFor(const std::string& initiatorUrl, const std::string& targetUrl) {
    if (!isHttpScheme(initiatorUrl)) return "";
    if (schemeOf(initiatorUrl) == "https" && schemeOf(targetUrl) == "http" && !isLocalhost(split(targetUrl).host))
        return "";
    if (sameOrigin(initiatorUrl, targetUrl)) {
        Parts p = split(withoutFragment(initiatorUrl));
        std::string rest = p.rest.empty() ? "/" : p.rest;
        return p.scheme + "://" + p.host + (p.port.empty() ? "" : ":" + p.port) + rest;
    }
    Origin origin = originOf(initiatorUrl);
    if (origin.opaque) return "";
    return origin.serialize() + "/";
}

std::string referrerUnder(const std::string& policy, const std::string& initiatorUrl, const std::string& targetUrl) {
    if (policy == "no-referrer" || !isHttpScheme(initiatorUrl)) return "";
    const bool same = sameOrigin(initiatorUrl, targetUrl);
    const bool downgrade = schemeOf(initiatorUrl) == "https" && schemeOf(targetUrl) != "https";
    const std::string whole = withoutUserinfo(withoutFragment(initiatorUrl));
    const std::string origin = originOf(initiatorUrl).serialize() + "/";
    if (policy == "unsafe-url") return whole;
    if (policy == "origin") return origin;
    if (policy == "origin-when-cross-origin") return same ? whole : origin;
    if (policy == "same-origin") return same ? whole : "";
    if (policy == "strict-origin") return downgrade ? "" : origin;
    if (policy == "no-referrer-when-downgrade") return downgrade ? "" : whole;
    return referrerFor(initiatorUrl, targetUrl);
}

void applyInitiatorHeaders(HeaderList& headers, const std::string& method, const std::string& initiatorUrl,
                           const std::string& targetUrl, RequestKind kind) {
    if (initiatorUrl.empty()) return;
    if (!hasHeader(headers, "Referer")) {
        std::string referrer = referrerFor(initiatorUrl, targetUrl);
        if (!referrer.empty()) headers.emplace_back("Referer", referrer);
    }
    std::string m = lower(method);
    bool crossOrigin = !sameOrigin(initiatorUrl, targetUrl);
    bool cors = kind == RequestKind::Fetch || kind == RequestKind::Xhr;
    if ((m != "get" && m != "head") || (cors && crossOrigin)) {
        if (!hasHeader(headers, "Origin")) {
            Origin origin = originOf(initiatorUrl);
            // An https page's request to http says "null" (strict-origin-when-cross-origin)
            bool downgrade = schemeOf(initiatorUrl) == "https" && schemeOf(targetUrl) == "http";
            headers.emplace_back("Origin", (origin.opaque || origin.scheme == "zepra" || downgrade)
                                               ? std::string("null") : origin.serialize());
        }
    }
}

// ---------------------------------------------------------------------------
// Address bar
// ---------------------------------------------------------------------------

std::string fixupUserInput(const std::string& input, const std::string& homeDir) {
    std::string text = trimSpaces(input);
    if (text.empty()) return "";
    // "\\" is a "/" in a web address, up to the query (URL Standard): what follows it is
    // never the host, so "http://bank.example\\@evil.example/" stays on bank.example
    const std::string typedScheme = schemeOf(text);
    if (text[0] != '\\' && (typedScheme.empty() || typedScheme == "http" || typedScheme == "https")) {
        const size_t pathEnd = std::min(text.find_first_of("?#"), text.size());
        std::replace(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(pathEnd), '\\', '/');
    }
    bool hasSpace = std::any_of(text.begin(), text.end(), [](char c) { return c == ' ' || c == '\t'; });

    // Local paths
    if (text[0] == '/' && !hasSpace) return text.rfind("//", 0) == 0 ? "https:" + text : "file://" + text;
    if ((text == "~" || text.rfind("~/", 0) == 0) && !homeDir.empty() && !hasSpace) {
        return "file://" + homeDir + text.substr(1);
    }

    if (hasScheme(text)) {
        size_t colon = text.find(':');
        std::string scheme = lower(text.substr(0, colon));
        std::string rest = text.substr(colon + 1);
        // "localhost:8080/x", "myhost:3000": a host and port, not a scheme
        size_t digits = 0;
        while (digits < rest.size() && std::isdigit(static_cast<unsigned char>(rest[digits]))) ++digits;
        if (digits > 0 && digits <= 5 && (digits == rest.size() || rest[digits] == '/' || rest[digits] == '?' ||
                                          rest[digits] == '#')) {
            return hasSpace ? "" : "http://" + text;
        }
        if (scheme == "javascript") return "";   // typed or pasted script never runs from the address bar
        if (rest.rfind("//", 0) == 0) {
            // "https://host/a b": a space in the path is escaped; one in the host makes it a search
            size_t authorityEnd = rest.find_first_of("/?#", 2);
            std::string authority = rest.substr(0, authorityEnd);
            if (authority.find(' ') != std::string::npos || authority.find('\t') != std::string::npos) return "";
            std::string out = scheme + ":";
            for (char c : rest) {
                if (c == ' ') out += "%20";
                else if (c == '\t') out += "%09";
                else out += c;
            }
            return out;
        }
        if (hasSpace) {
            // Only data: URLs may carry spaces
            return scheme == "data" ? text : "";
        }
        if (scheme == "about" || scheme == "data" || scheme == "mailto" || scheme == "tel" || scheme == "view-source")
            return scheme + ":" + rest;
        return "";   // "what:is this" and the like
    }
    if (hasSpace) return "";

    size_t hostEnd = text.find_first_of("/?#");
    std::string authority = text.substr(0, hostEnd);
    std::string host = authority;
    if (size_t at = host.rfind('@'); at != std::string::npos) host = host.substr(at + 1);
    if (!host.empty() && host[0] == '[') return "http://" + text;   // IPv6 literal
    if (size_t colon = host.rfind(':'); colon != std::string::npos) {
        std::string port = host.substr(colon + 1);
        host = host.substr(0, colon);
        if (port.empty() || port.size() > 5 || !std::all_of(port.begin(), port.end(), ::isdigit)) return "";
    }
    std::string lowerHost = lower(host);
    if (lowerHost == "localhost" || Networking::isIpAddress(lowerHost)) return "http://" + text;
    if (host.empty() || host.find('.') == std::string::npos || host.front() == '.' || host.back() == '.') return "";
    // Every label: letters, digits, '-' (or UTF-8 for an international name)
    for (unsigned char c : host) {
        if (!(std::isalnum(c) || c == '-' || c == '.' || c >= 0x80)) return "";
    }
    std::string tld = lowerHost.substr(lowerHost.rfind('.') + 1);
    bool tldOk = tld.size() >= 2 && std::all_of(tld.begin(), tld.end(), [](unsigned char c) {
        return std::isalpha(c) || c >= 0x80 || c == '-';
    });
    if (!tldOk) return "";
    // "index.html" alone is a file name, not a site
    static const char* const kFileExtensions[] = {"html", "htm", "css", "js", "json", "txt", "png", "jpg",
                                                  "jpeg", "gif", "svg", "webp", "pdf", "xml", "cpp", "hpp",
                                                  "mp3", "mp4", "webm", "md5", "tmp", "log"};
    if (hostEnd == std::string::npos) {
        for (const char* ext : kFileExtensions) {
            if (tld == ext) return "";
        }
    }
    return "https://" + text;
}

bool hasUserinfo(const std::string& url) {
    Parts p = split(url);
    return p.hierarchical && url.find('@') != std::string::npos &&
           url.find('@', url.find("://") + 3) < url.find_first_of("/?#\\", url.find("://") + 3);
}

std::string withoutUserinfo(const std::string& url) {
    if (!hasUserinfo(url)) return url;
    size_t start = url.find("://") + 3;
    size_t end = url.find_first_of("/?#\\", start);
    size_t at = url.rfind('@', end == std::string::npos ? std::string::npos : end - 1);
    return url.substr(0, start) + url.substr(at + 1);
}

std::string displayUrl(const std::string& url, bool* hadUserinfo) {
    if (hadUserinfo) *hadUserinfo = false;
    Parts p = split(url);
    if (!p.hierarchical) {
        // data: URLs can be megabytes; the bar shows their start
        return schemeOf(url) == "data" ? utf8Prefix(url, 96) : url;
    }
    if (hadUserinfo) *hadUserinfo = hasUserinfo(url);
    std::string host = p.host;
    if (!host.empty() && host[0] != '[') {
        std::string ascii = Networking::Idn::toAscii(host);
        host = ascii.empty() ? host : Networking::Idn::displayHost(ascii);
    }
    std::string rest = p.rest;
    // A trailing /index.html is the directory itself
    if (rest.size() > 11 && rest.compare(rest.size() - 11, 11, "/index.html") == 0) {
        rest.erase(rest.size() - 10);
    }
    // A path's trailing slash is left out ("https://site/docs"), the root's kept
    if (rest.size() > 1 && rest.back() == '/') rest.pop_back();
    return p.scheme + "://" + host + (p.port.empty() ? "" : ":" + p.port) + rest;
}

// ---------------------------------------------------------------------------
// Security state and error pages
// ---------------------------------------------------------------------------

int securityStateFor(const std::string& url, bool hadMixedContent) {
    std::string scheme = schemeOf(url);
    if (scheme == "https") return hadMixedContent ? Mixed : Secure;
    if (scheme == "http") return isLocalhost(split(url).host) ? NoState : Insecure;
    return NoState;
}

const char* const kErrorRetryUrl = "zepra://error/retry";
const char* const kErrorBackUrl = "zepra://error/back";

std::string buildErrorPageHtml(ErrorKind kind, const std::string& url, const std::string& detail) {
    Parts p = split(url);
    std::string host = p.host.empty() ? url : p.host;
    if (!host.empty() && host[0] != '[') {
        std::string ascii = Networking::Idn::toAscii(host);
        if (!ascii.empty()) host = Networking::Idn::displayHost(ascii);
    }
    const std::string h = htmlEscape(utf8Prefix(host, 120));
    std::string title, heading, explanation, advice;
    bool danger = false;
    switch (kind) {
        case ErrorKind::Dns:
            title = heading = "This site can't be reached";
            explanation = "The server address of <b>" + h + "</b> could not be found.";
            advice = "Check the address for typos, and check your internet connection.";
            break;
        case ErrorKind::Connect:
            title = heading = "This site can't be reached";
            explanation = "<b>" + h + "</b> refused to connect.";
            advice = "The site may be down, or a firewall or proxy may be blocking it.";
            break;
        case ErrorKind::Timeout:
            title = heading = "This site can't be reached";
            explanation = "<b>" + h + "</b> took too long to respond.";
            advice = "Try again in a moment, and check your internet connection.";
            break;
        case ErrorKind::Offline:
            title = heading = "No internet";
            explanation = "Zepra could not reach the network.";
            advice = "Check your network cables, modem and router, or reconnect to Wi-Fi.";
            break;
        case ErrorKind::Tls:
            title = heading = "Secure connection failed";
            explanation = "A secure connection to <b>" + h + "</b> could not be set up.";
            advice = "The site may use an outdated or unsafe TLS setup. Contact the site owner if this continues.";
            break;
        case ErrorKind::Certificate:
            title = "Privacy error";
            heading = "This connection is not private";
            explanation = "Attackers might be trying to steal your information from <b>" + h +
                          "</b> (for example passwords, messages or credit cards).";
            advice = "Zepra did not open the page because the site's certificate was not accepted. "
                     "If your computer's clock is wrong, correct it and try again.";
            danger = true;
            break;
        case ErrorKind::Blocked:
            title = heading = "This page has been blocked";
            explanation = "Zepra blocked this page from opening.";
            advice = "Pages on the web cannot open local files or the browser's own pages.";
            break;
        case ErrorKind::TooLarge:
            title = heading = "This page is too large";
            explanation = "<b>" + h + "</b> sent more than Zepra can show in a page.";
            advice = "If it is a file, download it instead: right-click its link and choose Download Linked File.";
            break;
        case ErrorKind::Other:
            title = heading = "This page isn't working";
            explanation = "<b>" + h + "</b> could not be loaded.";
            advice = "Try again in a moment.";
            break;
    }
    const char* accent = danger ? "#d93025" : "#5f6368";
    std::string html;
    html.reserve(2048);
    html += "<!DOCTYPE html><html><head><meta charset=\"utf-8\"><title>" + htmlEscape(title) + "</title><style>";
    html += "body{margin:0;background:#ffffff;color:#202124;font-family:sans-serif;}";
    html += ".page{max-width:600px;margin:0 auto;padding:96px 32px 48px 32px;}";
    html += ".icon{width:56px;height:56px;border-radius:28px;background:";
    html += accent;
    html += ";color:#ffffff;font-size:32px;font-weight:bold;text-align:center;line-height:56px;}";
    html += "h1{font-size:26px;font-weight:normal;margin:32px 0 16px 0;color:";
    html += danger ? "#d93025" : "#202124";
    html += ";}p{font-size:15px;line-height:22px;color:#5f6368;margin:0 0 12px 0;}";
    html += ".code{font-family:monospace;font-size:12px;color:#80868b;margin-top:20px;}";
    html += ".buttons{margin-top:36px;}";
    html += "a.btn{display:inline-block;padding:9px 22px;border-radius:6px;font-size:14px;text-decoration:none;"
            "margin-right:12px;}";
    html += "a.primary{background:#1a73e8;color:#ffffff;}a.secondary{background:#f1f3f4;color:#1a73e8;}";
    html += "</style></head><body><div class=\"page\"><div class=\"icon\">";
    html += danger ? "!" : "&#8856;";
    html += "</div><h1>" + htmlEscape(heading) + "</h1><p>" + explanation + "</p><p>" + htmlEscape(advice) + "</p>";
    if (!detail.empty()) html += "<p class=\"code\">" + htmlEscape(utf8Prefix(detail, 300)) + "</p>";
    html += "<div class=\"buttons\"><a class=\"btn primary\" href=\"";
    html += kErrorRetryUrl;
    html += "\">Try Again</a><a class=\"btn secondary\" href=\"";
    html += kErrorBackUrl;
    html += "\">Go Back</a></div></div></body></html>";
    return html;
}

// ---------------------------------------------------------------------------
// Pages by tab
// ---------------------------------------------------------------------------

namespace {

struct TabPage {
    std::string url;
    bool mixed = false;
};

std::mutex& tabPagesMutex() {
    static std::mutex* m = new std::mutex();   // fetch threads may use it until exit
    return *m;
}

std::unordered_map<int, TabPage>& tabPages() {
    static auto* pages = new std::unordered_map<int, TabPage>();
    return *pages;
}

} // namespace

void setTabPage(int tabId, const std::string& url) {
    std::lock_guard<std::mutex> lock(tabPagesMutex());
    tabPages()[tabId] = TabPage{url, false};
}

std::string tabPage(int tabId) {
    std::lock_guard<std::mutex> lock(tabPagesMutex());
    auto it = tabPages().find(tabId);
    return it == tabPages().end() ? std::string() : it->second.url;
}

void forgetTab(int tabId) {
    std::lock_guard<std::mutex> lock(tabPagesMutex());
    tabPages().erase(tabId);
}

void noteMixedContent(int tabId) {
    std::lock_guard<std::mutex> lock(tabPagesMutex());
    auto it = tabPages().find(tabId);
    if (it != tabPages().end()) it->second.mixed = true;
}

bool tabHadMixedContent(int tabId) {
    std::lock_guard<std::mutex> lock(tabPagesMutex());
    auto it = tabPages().find(tabId);
    return it != tabPages().end() && it->second.mixed;
}

} // namespace ZepraBrowser::Security
