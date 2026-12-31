// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file net_broker.cpp
 * @brief The rules for a page's requests, in Fetch's order. See net_broker.hpp
 */

#include "broker/net_broker.hpp"

#include "broker/response_filter.hpp"

#include "idn.hpp"
#include "site.hpp"

#include <algorithm>
#include <initializer_list>
#include <iostream>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace ZepraBrowser::Broker {

namespace {

namespace Sec = ZepraBrowser::Security;
using Sec::HeaderList;
using Sec::RequestKind;

constexpr int kMaxRedirects = 20;   // Fetch, HTTP-redirect fetch

/// What a page is told when its request failed after another server had a say
constexpr const char* kNoResponse = "No response";

std::string lower(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return text;
}

/// RFC 9110 5.6.2: a method or header name
bool isToken(const std::string& text) {
    return !text.empty() && text.find_first_not_of("!#$%&'*+-.^_`|~0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                                   "abcdefghijklmnopqrstuvwxyz") == std::string::npos;
}

/// Every name a token, and no value that could end its line
bool headersAreWellFormed(const HeaderList& headers) {
    return std::all_of(headers.begin(), headers.end(), [](const auto& header) {
        return isToken(header.first) && header.second.find_first_of(std::string("\r\n\0", 3)) == std::string::npos;
    });
}

/// Every value the header has that says something, each once
std::set<std::string> headerValues(const HeaderList& headers, const std::string& lowerName) {
    std::set<std::string> values;
    for (const auto& [name, value] : headers) {
        if (!value.empty() && lower(name) == lowerName) values.insert(value);
    }
    return values;
}

/// The last Content-Type that says something: the one the browser goes by
std::string contentType(const HeaderList& headers) {
    std::string type;
    for (const auto& [name, value] : headers) {
        if (!value.empty() && lower(name) == "content-type") type = value;
    }
    return type;
}

void dropHeaders(HeaderList& headers, std::initializer_list<const char*> lowerNames) {
    std::erase_if(headers, [&](const auto& header) {
        const std::string name = lower(header.first);
        return std::any_of(lowerNames.begin(), lowerNames.end(), [&](const char* n) { return name == n; });
    });
}

/// Fetch, "normalize a method"; "" for one a page may not use
std::string normalizedMethod(const std::string& method) {
    if (!isToken(method)) return {};
    const std::string name = lower(method);
    if (name == "connect" || name == "trace" || name == "track") return {};
    for (const char* known : {"DELETE", "GET", "HEAD", "OPTIONS", "POST", "PUT"}) {
        if (name == lower(known)) return known;
    }
    return method;
}

/// What the security policy calls a request for `destination`; nothing for one a page cannot make
std::optional<RequestKind> kindOf(const std::string& destination) {
    if (destination.empty()) return RequestKind::Fetch;
    if (destination == "xhr") return RequestKind::Xhr;
    if (destination == "image") return RequestKind::Image;
    if (destination == "audio" || destination == "video") return RequestKind::Media;
    if (destination == "font") return RequestKind::Font;
    if (destination == "style") return RequestKind::Stylesheet;
    // (text tracks are not among the mixed content that may be upgraded: as strict as a script)
    if (destination == "script" || destination == "track") return RequestKind::Script;
    if (destination == "worker" || destination == "sharedworker") return RequestKind::Worker;
    return std::nullopt;
}

/// Answers that go to script itself rather than to an element
bool isForScript(RequestKind kind) { return kind == RequestKind::Fetch || kind == RequestKind::Xhr; }

bool isRedirect(int status) {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

/// Whether a file: URL names a file on this computer, and in the one way the
/// file system reads it too ("file:////host/x" is another computer's on Windows)
bool isPlainFileUrl(const std::string& url) {
    const std::string path = lower(url.substr(0, url.find_first_of("?#")));
    if (path.compare(0, 8, "file:///") != 0 || path.compare(0, 9, "file:////") == 0) return false;
    for (const char* trick : {"%2e", "%2f", "%5c", "%00", "\\", "/../", "/./"}) {
        if (path.find(trick) != std::string::npos) return false;
    }
    return true;
}

/// Whether the plain file: URL `url` is in `folder` or below
bool isInFolder(const std::string& folder, const std::string& url) {
    return url.size() > folder.size() && url.compare(0, folder.size(), folder) == 0;
}

/// Whether something of this kind runs in the page or decides for it: that
/// comes only from the page's own folder
bool runs(RequestKind kind) {
    return kind != RequestKind::Image && kind != RequestKind::Media && kind != RequestKind::Font &&
           kind != RequestKind::Stylesheet;
}

/// Whether the file `real` (after symbolic links) is in the folder of the local page
bool isInRealFolder(const FrameRecord& record, const std::string& real) {
    if (record.realFolders.empty()) return isInFolder(record.localFolder, real);
    return std::any_of(record.realFolders.begin(), record.realFolders.end(),
                       [&](const std::string& folder) { return isInFolder(folder, real); });
}

/// A file: URL as text to compare: every %XX undone, however it was written
std::string decoded(const std::string& url) {
    auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
                                   : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    std::string out;
    for (size_t i = 0; i < url.size(); ++i) {
        if (url[i] == '%' && i + 2 < url.size() && digit(url[i + 1]) >= 0 && digit(url[i + 2]) >= 0) {
            out += static_cast<char>(digit(url[i + 1]) * 16 + digit(url[i + 2]));
            i += 2;
        } else {
            out += url[i];
        }
    }
    return out;
}

/// Whether the file is among what a browser saved with the page: "Name.html"
/// has it in "Name_files" next to it, where a frame's page is among the rest.
/// The scripts there keep the last part of their address as a name ("js",
/// "load.php", "saved_resource"), which says nothing about what they are.
bool isSavedWithPage(const FrameRecord& record, const std::string& real) {
    const std::string page = Sec::withoutFragment(record.documentUrl);
    const std::string path = decoded(page.substr(0, page.find('?')));
    const size_t slash = path.rfind('/');
    std::string name = path.substr(slash + 1);
    if (const size_t dot = name.rfind('.'); dot != std::string::npos && dot > 0) name.resize(dot);
    std::vector<std::string> folders = record.realFolders;
    if (folders.empty()) folders.push_back(record.localFolder);
    const std::string file = decoded(real);
    for (const std::string& encoded : folders) {
        const std::string folder = decoded(encoded);
        for (const char* ending : {"_files/", ".files/"}) {
            if (folder.ends_with(ending) ? isInFolder(folder, file) : isInFolder(folder + name + ending, file)) return true;
        }
    }
    return false;
}

/// The file: URL the document may show at `url`, "" when it may not. The
/// browser's pages may any, script none. A local page: its own file (the
/// viewer of an image or video) and, when the browser granted its folder, what
/// runs only from there, but pictures, sound, fonts and style sheets from
/// elsewhere too: offline documentation keeps those of all its pages in one
/// folder above them. fetch() looks at the bytes of all of these.
std::string localFile(const FrameRecord& record, const std::string& url, RequestKind kind, bool noCors) {
    if (isForScript(kind) || !noCors) return {};
    if (record.kind == Requester::BrowserPage) return url;
    if (record.kind != Requester::File) return {};
    const std::string own = Sec::withoutFragment(record.documentUrl);
    if (Sec::withoutFragment(url) == own) return own;
    if (record.localFolder.empty() || !isPlainFileUrl(url)) return {};
    return !runs(kind) || isInFolder(record.localFolder, url) ? Sec::withoutFragment(url) : std::string();
}

/// The one form of a URL that is judged and then sent
std::string settledUrl(const std::string& resolved) {
    return Sec::withoutUserinfo(Sec::withoutFragment(Zepra::Networking::Idn::asciiUrl(resolved)));
}

/// Whether the answer came from where the request went: the same host, over
/// https at most where http was asked for (HSTS)
bool answeredBy(const std::string& asked, const std::string& answered) {
    return Sec::sameOrigin(asked, answered) ||
           (Sec::schemeOf(asked) == "http" && Sec::schemeOf(answered) == "https" && hostIsUnambiguous(answered) &&
            Zepra::Networking::hostOfUrl(asked) == Zepra::Networking::hostOfUrl(answered));
}

} // namespace

NetBroker::NetBroker(const FrameRegistry& frames, Transport transport)
    : frames_(frames), transport_(std::move(transport)) {}

// CORS preflight: may this origin send this method and these headers? It goes
// without cookies, and a redirect is no permission (CORS-preflight fetch).
bool NetBroker::preflightPasses(const FrameRecord& record, const PageRequest& request, const std::string& url,
                                const std::string& requestOrigin, bool include) const {
    TransportRequest check;
    check.url = url;
    check.method = "OPTIONS";
    check.destination = request.destination;
    check.pageId = record.pageId;
    check.pageUrl = record.rulesUrl();
    check.initiator = record.initiatorUrl();
    check.cookieInitiator = record.cookieInitiator;
    check.preflight = true;
    check.headers = {{"Accept", "*/*"}, {"Access-Control-Request-Method", request.method}};
    std::set<std::string> names;
    for (const auto& header : request.headers) {
        if (!Sec::isSimpleCorsRequest("GET", {header})) names.insert(lower(header.first));
    }
    std::string list;
    for (const std::string& name : names) list += (list.empty() ? "" : ",") + name;
    if (!list.empty()) check.headers.emplace_back("Access-Control-Request-Headers", list);
    check.headers.emplace_back("Origin", requestOrigin);
    Sec::applyInitiatorHeaders(check.headers, check.method, check.initiator, url, RequestKind::Fetch);

    const TransportResponse answer = transport_(check);
    return answer.error.empty() && answer.status >= 200 && answer.status < 300 &&
           (answer.url.empty() || answeredBy(url, answer.url)) &&
           Sec::preflightAllows(answer.headers, requestOrigin, include, request.method, request.headers);
}

PageResponse NetBroker::fetch(FrameToken token, const PageRequest& asked, std::string* reason) const {
    std::string why;
    PageResponse response;
    if (const std::optional<FrameRecord> record = frames_.lookup(token); !record) {
        response.error = why = "The document that asked is not there";
    } else {
        response = perform(*record, asked, why);
        if (!frames_.lookup(token)) {
            response = {};
            response.error = why = "The document that asked is gone";
        }
    }
    if (!why.empty()) std::cerr << "[Security] " + why + "\n";
    if (reason) *reason = std::move(why);
    return response;
}

PageResponse NetBroker::perform(const FrameRecord& record, const PageRequest& asked, std::string& reason) const {
    // `why` is for the page, as long as nothing but its own server has had a
    // say in it; `detail` only for the browser
    bool othersAnswered = false;
    const auto refused = [&](const std::string& why, const std::string& detail = {}) {
        reason = why + (detail.empty() ? "" : ": ") + detail;
        PageResponse response;
        response.error = othersAnswered ? kNoResponse : why;
        return response;
    };

    // ---- What is asked for ----
    PageRequest request = asked;
    const std::optional<RequestKind> kind = kindOf(request.destination);
    if (!kind) return refused("Not a request a page can make");
    request.method = normalizedMethod(request.method);
    if (request.method.empty()) return refused("Method not allowed");
    if (request.mode != "cors" && request.mode != "no-cors" && request.mode != "same-origin")
        return refused("Unknown request mode");
    if (request.credentials != "omit" && request.credentials != "same-origin" && request.credentials != "include")
        return refused("Unknown credentials mode");
    if (!headersAreWellFormed(request.headers)) return refused("Invalid request header");
    request.headers = Sec::withoutForbiddenHeaders(request.headers);
    if (request.method == "GET" || request.method == "HEAD") request.body.clear();
    // A worker's script is of the page's own origin
    if (*kind == RequestKind::Worker) request.mode = "same-origin";

    const bool noCors = request.mode == "no-cors";
    const bool include = request.credentials == "include";
    const std::string rulesUrl = record.rulesUrl();
    const std::string initiator = record.initiatorUrl();
    // (a browser page's origin means nothing to a server)
    const std::string ownOrigin = record.kind == Requester::Site ? record.origin.serialize() : std::string("null");

    std::string url = Sec::resolveUrl(rulesUrl, request.url);
    if (url.empty()) return refused("Invalid URL");
    const std::string askedUrl = Sec::withoutFragment(url);

    // Once the request has gone to another origin its answer is judged as
    // another origin's, also when a redirect leads back (Fetch, response tainting)
    bool crossed = false;
    // It has been redirected from one other origin to a second: the first may
    // not make the page speak to the second, so it speaks as "null"
    bool originTainted = false;
    // What the cache has for the next URL is from before what the page just changed
    bool dropStored = false;

    for (int hop = 0;; ++hop) {
        // ---- May the document load this at all? ----
        const std::string scheme = Sec::schemeOf(url);
        if (!Sec::pageMayLoad(rulesUrl, url, *kind)) return refused("Not allowed to load this URL", url);
        const bool local = scheme == "data" || scheme == "file";
        if (local && hop > 0) return refused("The request was redirected to a URL it may not load", url);
        if (scheme == "file") {
            const std::string file = localFile(record, url, *kind, noCors);
            if (file.empty()) return refused("Not allowed to load local resource", url);
            url = file;
        } else if (scheme != "data") {
            if (!Sec::isHttpScheme(url)) return refused("Not a URL that can be fetched", url);
            const bool userinfo = Sec::hasUserinfo(url);
            url = settledUrl(url);
            if (!hostIsUnambiguous(url)) return refused("Invalid host in URL", url);
            switch (record.mixedContent(url, *kind)) {
                case Sec::MixedContent::Block:
                    Sec::noteMixedContent(record.tabId);
                    return refused("Mixed content: a secure page asked for an insecure resource", url);
                case Sec::MixedContent::Upgrade:
                    url = Sec::upgradeToHttps(url);
                    break;
                case Sec::MixedContent::Allow:
                    break;
            }
            const bool crossOrigin = !record.sameOriginAs(url);
            crossed = crossed || crossOrigin;
            if (crossOrigin && request.mode == "same-origin")
                return refused("Mode 'same-origin' does not allow another origin", url);
            if (hop > 0 && userinfo && crossed && !noCors) return refused("Redirected to a URL with credentials", url);
        }

        TransportRequest send;
        send.url = url;
        send.method = request.method;
        send.destination = request.destination;
        send.pageId = record.pageId;
        send.pageUrl = rulesUrl;
        send.initiator = initiator;
        send.cookieInitiator = record.cookieInitiator;
        send.cachePartition = record.cachePartition();
        send.dropStored = dropStored;
        const std::string requestOrigin = originTainted ? std::string("null") : ownOrigin;
        if (!local) {
            // ---- Another origin is asked first for what a form could not send ----
            if (crossed && !Sec::isSimpleCorsRequest(request.method, request.headers)) {
                if (noCors) return refused("Mode 'no-cors' allows only simple requests");
                othersAnswered = true;
                if (!preflightPasses(record, request, url, requestOrigin, include))
                    return refused("CORS: the preflight did not allow the request", url + " from " + requestOrigin);
            }
            send.headers = request.headers;
            send.body = request.body;
            // Origin: with every CORS request, and with a no-cors one only if it may change something
            const bool reads = request.method == "GET" || request.method == "HEAD";
            if (noCors ? originTainted && !reads : crossed) send.headers.emplace_back("Origin", requestOrigin);
            Sec::applyInitiatorHeaders(send.headers, request.method, initiator, url, *kind);
            send.sendCookies = include || (request.credentials == "same-origin" && !crossed);
        }

        TransportResponse answer = transport_(send);
        othersAnswered = othersAnswered || crossed || hop > 0;

        if (!answer.error.empty() || answer.status == 0) return refused(kNoResponse, url + " " + answer.error);
        if (!local && !answer.url.empty()) {
            if (!answeredBy(url, answer.url)) return refused("No valid response", url + " answered as " + answer.url);
            url = Sec::withoutFragment(answer.url);
            crossed = crossed || !record.sameOriginAs(url);
            othersAnswered = othersAnswered || crossed;
        }

        // ---- May the page have this answer? ----
        if (crossed && !noCors && !Sec::corsAllows(answer.headers, requestOrigin, include))
            return refused("CORS: the server does not allow this page to read the answer", url + " for " + requestOrigin);

        if (const std::set<std::string> locations = headerValues(answer.headers, "location");
            !local && isRedirect(answer.status) && !locations.empty()) {
            if (hop >= kMaxRedirects) return refused("Too many redirects", url);
            if (locations.size() > 1) return refused("Redirected to two URLs", url);
            const std::string& location = *locations.begin();
            const std::string next = Sec::resolveUrl(url, location);
            if (next.empty()) return refused("Redirected to an invalid URL", location);
            const bool leaves = !Sec::sameOrigin(url, next);
            if (leaves && !record.sameOriginAs(url)) originTainted = true;
            if (leaves) dropHeaders(request.headers, {"authorization"});
            if (((answer.status == 301 || answer.status == 302) && request.method == "POST") ||
                (answer.status == 303 && request.method != "GET" && request.method != "HEAD")) {
                request.method = "GET";
                request.body.clear();
                dropHeaders(request.headers, {"content-encoding", "content-language", "content-location", "content-type"});
                dropStored = true;
            }
            dropStored = dropStored && !leaves;   // (no site decides about what another one stored)
            url = next;
            continue;
        }

        PageResponse response;
        const bool shownOnly = scheme == "file" || (crossed && noCors);
        if (crossed && noCors) {
            if (isForScript(*kind)) {
                response.opaque = true;
                return response;
            }
            OpaqueRequestFacts facts;
            facts.requesterOrigin = ownOrigin;
            if (judgeOpaqueResponse(request.destination, answer.status, answer.headers, url, answer.body, facts) !=
                Verdict::Allow)
                return refused("The answer is not something this page may load", url);
        }
        // Another file a local page may show has to be what it is asked for as:
        // a private text or JSON file is no script, style sheet or picture. Only
        // a style sheet may have a name that does not say what it is ("css2"),
        // and a script that was saved with the page. The file is the one that
        // symbolic links lead to: the path that was asked for only names it.
        if (scheme == "file" && record.kind == Requester::File && url != Sec::withoutFragment(record.documentUrl)) {
            const std::string& real = answer.url.empty() ? url : answer.url;
            if (runs(*kind) && !isInRealFolder(record, real))
                return refused("Not allowed to load local resource", url + " is " + real);
            HeaderList strict = answer.headers;
            const bool nameMayBeSilent = *kind == RequestKind::Stylesheet || (*kind == RequestKind::Script && isSavedWithPage(record, real));
            if (!nameMayBeSilent || !contentType(strict).empty()) strict.emplace_back("X-Content-Type-Options", "nosniff");
            if (judgeOpaqueResponse(request.destination, answer.status, strict, url, answer.body) != Verdict::Allow)
                return refused("The file is not something this page may load", url);
        }
        if (shownOnly) {
            // Nobody allowed the page to read it: it gets what the element needs
            if (answer.status < 200 || answer.status > 299) return refused("The server did not answer with a file", url);
            response.tainted = true;
            response.status = 200;
            if (const std::string type = contentType(answer.headers); !type.empty())
                response.headers.emplace_back("Content-Type", type);
            response.url = *kind == RequestKind::Stylesheet ? url : askedUrl;
        } else {
            response.headers = Sec::responseHeadersForScript(answer.headers, crossed);
            response.status = answer.status;
            response.statusText = std::move(answer.statusText);
            response.url = url;
        }
        response.body = std::move(answer.body);
        return response;
    }
}

} // namespace ZepraBrowser::Broker
