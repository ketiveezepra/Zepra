// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file security_policy.hpp
 * @brief The browser's web security rules, in one place
 *
 * Origins and the scheme gate (what a page may load or navigate to), mixed
 * content, CORS for fetch()/XHR, forbidden request headers, Origin and
 * Referer, URL resolution and the address bar's display form, user-input
 * fixup, and the HTML error pages. Everything here is pure (no browser
 * globals) except the small per-tab page registry, which fetch threads read.
 */

#pragma once

#include <string>
#include <utility>
#include <vector>

namespace ZepraBrowser::Security {

using HeaderList = std::vector<std::pair<std::string, std::string>>;

// ---------------------------------------------------------------------------
// URLs and origins
// ---------------------------------------------------------------------------

/// True when `s` starts with a URL scheme: [A-Za-z][A-Za-z0-9+.-]*: before any '/', '?' or '#'
bool hasScheme(const std::string& s);

/// The scheme of `url`, lowercased, without ':'; "" when it has none
std::string schemeOf(const std::string& url);

/// An origin (HTML section 7.5). file: URLs and URLs without a host are
/// opaque; each opaque origin is equal only to itself (compared by `opaqueId`,
/// the URL without query and fragment).
struct Origin {
    std::string scheme;
    std::string host;   ///< lowercased, IPv6 in brackets
    int port = 0;       ///< the default port of the scheme when none is written
    bool opaque = true;
    std::string opaqueId;

    /// "https://example.com", "http://h:8080"; "null" for an opaque origin
    std::string serialize() const;
    bool sameOriginWith(const Origin& other) const;
};

Origin originOf(const std::string& url);
bool sameOrigin(const std::string& a, const std::string& b);

/// The browser's own and local schemes, which web pages may not load or
/// navigate to: file:, zepra:, view-source:, chrome:, and about: other than about:blank
bool isPrivilegedScheme(const std::string& url);

/// http: or https:
bool isHttpScheme(const std::string& url);

/// Resolves `href` against `base` (WHATWG URL basic parsing, the common
/// cases): absolute URLs (a scheme before any '/', '?', '#') stay as they are,
/// "//host/x" takes the base's scheme, "/x", "x", "../x", "?q" and "#f" use the
/// base's origin and path, and dot segments are removed. Tabs and newlines
/// are dropped and surrounding spaces trimmed. "" when `href` is relative and
/// `base` cannot be a base (about:blank, data:).
std::string resolveUrl(const std::string& base, const std::string& href);

/// `url` without its #fragment
std::string withoutFragment(const std::string& url);

/// The #fragment of `url` without '#', percent-decoded; "" when it has none
std::string fragmentOf(const std::string& url);

// ---------------------------------------------------------------------------
// What a page may load
// ---------------------------------------------------------------------------

enum class RequestKind { Navigation, Script, Stylesheet, Image, Media, Font, Fetch, Xhr, Worker, Frame, Other };

/// Scripts, styles, fetch/XHR, workers and frames: content that can act on the page
bool isActiveContent(RequestKind kind);

/// Whether a page at `initiator` may load (or navigate to) `target`:
/// privileged schemes only from a page of the same scheme or from the
/// browser's own pages (zepra:), never from web pages. data: is allowed for
/// subresources but not as a navigation from a page (top-level data: is a
/// phishing tool). An empty initiator is the browser itself and may load anything.
bool pageMayLoad(const std::string& initiator, const std::string& target, RequestKind kind);

/// The initiator of what a page with an opaque origin (a sandboxed frame's)
/// asks for, instead of its URL: its requests say `Origin: null`, have no
/// Referer, and are of another site than anything
inline constexpr const char* kOpaqueInitiator = "about:srcdoc";

/// Mixed content (W3C Mixed Content): an https page's http subresources
enum class MixedContent { Allow, Block, Upgrade };
MixedContent mixedContentCheck(const std::string& pageUrl, const std::string& target, RequestKind kind);

/// "http://x/y" as "https://x/y" (a default port :80 dropped)
std::string upgradeToHttps(const std::string& url);

// ---------------------------------------------------------------------------
// Request and response headers (Fetch)
// ---------------------------------------------------------------------------

/// Headers a page may not set: Cookie, Host, Origin, Referer, Content-Length,
/// Connection, ... and every Proxy- and Sec- name (Fetch "forbidden request-header")
bool isForbiddenRequestHeader(const std::string& name);

/// `headers` without the forbidden ones
HeaderList withoutForbiddenHeaders(const HeaderList& headers);

/// A "simple" request needs no CORS preflight: GET, HEAD or POST with only
/// CORS-safelisted headers (Accept, Accept-Language, Content-Language, and a
/// Content-Type of form, multipart or text/plain), each of at most 128 bytes
/// and without the characters that Fetch calls CORS-unsafe
bool isSimpleCorsRequest(const std::string& method, const HeaderList& headers);

/// Whether a cross-origin response may be shown to a page of `pageOrigin`
/// ("https://a.test"): Access-Control-Allow-Origin is "*" (without credentials)
/// or that origin, and with credentials Access-Control-Allow-Credentials is "true"
bool corsAllows(const HeaderList& responseHeaders, const std::string& pageOrigin, bool withCredentials);

/// Whether a preflight (OPTIONS) answer allows the actual request
bool preflightAllows(const HeaderList& responseHeaders, const std::string& pageOrigin, bool withCredentials,
                     const std::string& method, const HeaderList& requestHeaders);

/// The response headers script may read: never Set-Cookie/Set-Cookie2; for a
/// cross-origin response only the CORS-safelisted ones plus those named in
/// Access-Control-Expose-Headers
HeaderList responseHeadersForScript(const HeaderList& headers, bool crossOrigin);

/// The Referer for a request from `initiatorUrl` to `targetUrl`
/// (strict-origin-when-cross-origin): the full URL same-origin, the origin
/// cross-origin, nothing on an https to http downgrade or from a non-http page
std::string referrerFor(const std::string& initiatorUrl, const std::string& targetUrl);

/// The same under a Referrer Policy ("no-referrer", "origin", ...; section
/// 8.3); an empty or unknown policy is the default one of referrerFor()
std::string referrerUnder(const std::string& policy, const std::string& initiatorUrl, const std::string& targetUrl);

/// Adds Referer and, for non-GET/HEAD requests and cross-origin fetch/XHR,
/// Origin to `headers` (unless already there)
void applyInitiatorHeaders(HeaderList& headers, const std::string& method, const std::string& initiatorUrl,
                           const std::string& targetUrl, RequestKind kind);

// ---------------------------------------------------------------------------
// Address bar
// ---------------------------------------------------------------------------

/// What typed text means: a URL to load, or "" for a search. Absolute URLs,
/// "/path" and "~/path" (local files), "localhost[:port]", IPv4/IPv6 hosts,
/// "host:port/path" and "domain.tld[/path]" are URLs; anything with spaces,
/// a javascript: URL or a bare word is a search.
std::string fixupUserInput(const std::string& input, const std::string& homeDir);

/// The address bar's form of `url`: userinfo removed (`hadUserinfo` says it
/// had one), a punycode host shown in Unicode only when it is a single script,
/// a trailing "/index.html" and a path's trailing slash left out
std::string displayUrl(const std::string& url, bool* hadUserinfo = nullptr);

/// True when `url` names credentials before its host (https://user@host/)
bool hasUserinfo(const std::string& url);

/// `url` without its userinfo
std::string withoutUserinfo(const std::string& url);

// ---------------------------------------------------------------------------
// Security state and error pages
// ---------------------------------------------------------------------------

/// Tab::securityState values (the lock icon)
enum SecurityState : int { NoState = 0, Secure = 1, Mixed = 2, Insecure = 3, CertError = 4 };

/// The state of a committed page: Secure for https without mixed content,
/// Mixed with it, Insecure for http, NoState for the browser's own and local pages
int securityStateFor(const std::string& url, bool hadMixedContent);

enum class ErrorKind { Dns, Connect, Timeout, Tls, Certificate, Offline, Blocked, TooLarge, Other };

/// "zepra://error/retry" and "zepra://error/back": the error page's buttons
extern const char* const kErrorRetryUrl;
extern const char* const kErrorBackUrl;

/// A complete HTML error page for a load of `url` that failed: what went
/// wrong in plain words, `detail` (escaped) and Try Again / Go Back buttons.
/// Certificate errors get the red "not private" page and no way past it.
std::string buildErrorPageHtml(ErrorKind kind, const std::string& url, const std::string& detail);

// ---------------------------------------------------------------------------
// Pages by tab (read from fetch threads)
// ---------------------------------------------------------------------------

/// The URL of the page a tab shows, for subresource checks (mixed content,
/// the scheme gate) made on loader threads. Set when a page commits.
void setTabPage(int tabId, const std::string& url);
std::string tabPage(int tabId);
void forgetTab(int tabId);
/// Passive mixed content (an image upgraded or loaded over http) seen on the tab's page
void noteMixedContent(int tabId);
bool tabHadMixedContent(int tabId);

} // namespace ZepraBrowser::Security
