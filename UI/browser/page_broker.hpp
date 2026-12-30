// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_broker.hpp
 * @brief The tokens of the documents shown, and page requests by token.
 *
 * Included into zepra_browser.cpp. Whatever a page loads or asks for goes
 * through brokerFetch() with the token of its document, and its cookies
 * through cookieBroker(): who the document is, the broker looks up
 * (source/integration/broker). httpRequest() is the transport under it, and
 * the browser's own way to the network for documents and what the user starts.
 */

#pragma once

namespace Broker = ZepraBrowser::Broker;
using Broker::FrameToken;

// (never destroyed: fetch threads may be in a request when the browser exits)
static Broker::FrameRegistry& frameRegistry() {
    static auto* registry = new Broker::FrameRegistry();
    return *registry;
}

static Broker::CookieBroker& cookieBroker() {
    static auto* broker = new Broker::CookieBroker(frameRegistry(), Zepra::Networking::getCookieManager());
    return *broker;
}

// ----------------------------------------------------------------------------
// Tokens (UI thread)
// ----------------------------------------------------------------------------

/// The documents of a page, a tab's or a frame's, by page id
struct PageTokens {
    FrameToken shown;    ///< of the document in place
    FrameToken coming;   ///< of the next one, whose style sheets are on their way
};
static std::unordered_map<int, PageTokens> g_pageTokens;

static bool showsErrorPage();   // page_frames.hpp
static int parentOfFrame();      // 0: the page in place is a tab's

static void dropPrefetches(FrameToken token);

/// The document is over: nothing is asked in its name any more
static void forgetDocument(FrameToken token) {
    if (!token) return;
    frameRegistry().revoke(token);
    dropPrefetches(token);
}

/// Registers the document about to be parsed for the page in place, whose
/// address is g_currentUrl
static FrameToken registerDocument() {
    PageTokens& tokens = g_pageTokens[g_activeTabId];
    forgetDocument(tokens.coming);
    dropPrefetches(tokens.shown);   // (the page before is over, though still painted)
    // The browser's error page is nobody's: not of the site that did not
    // answer, and not of the browser when the address is one of its own
    const bool error = showsErrorPage();
    Broker::FrameRecord record = Broker::FrameRecord::forDocument(
        g_activeTabId, tabOfPage(g_activeTabId), error ? "about:blank" : g_currentUrl, error || frameHasOpaqueOrigin(),
        cookieInitiator(g_activeTabId, g_currentUrl));
    // A page opened from the disk shows the pictures, styles and scripts next to it
    record.localFolder = Broker::FrameRecord::folderOf(record.documentUrl);
    if (!record.localFolder.empty()) {
        // (its folder may itself be reached through a link, or the page be one)
        for (const std::string& real : {realFileUrl(Zepra::Platform::fileUrlToPath(record.localFolder)) + "/",
                                        realFileUrl(Zepra::Platform::fileUrlToPath(record.documentUrl))}) {
            if (std::string folder = Broker::FrameRecord::folderOf(real); !folder.empty()) record.realFolders.push_back(std::move(folder));
        }
    }
    if (auto outer = g_pageTokens.find(parentOfFrame()); outer != g_pageTokens.end()) {
        // (the page around is in place as long as its frames are)
        if (const auto around = frameRegistry().lookup(outer->second.shown)) record.setAround(*around);
    }
    return tokens.coming = frameRegistry().commit(std::move(record));
}

/// The registered document takes the place of the one shown
static void documentCommitted(int pageId, FrameToken token) {
    PageTokens& tokens = g_pageTokens[pageId];
    if (tokens.shown != token) forgetDocument(tokens.shown);
    if (tokens.coming != token) forgetDocument(tokens.coming);
    tokens = {token, {}};
}

/// The page's documents are gone (closed, unloaded, or their frame is)
static void revokeDocuments(int pageId) {
    auto it = g_pageTokens.find(pageId);
    if (it == g_pageTokens.end()) return;
    forgetDocument(it->second.shown);
    forgetDocument(it->second.coming);
    g_pageTokens.erase(it);
}

/// The token of the document in place
static FrameToken pageToken() {
    auto it = g_pageTokens.find(g_activeTabId);
    return it == g_pageTokens.end() ? FrameToken() : it->second.shown;
}

/// Whether what the page asks for over http is mixed content, by the pages around it too
static bool pageIsInsideSecurePage(int pageId) {
    auto it = g_pageTokens.find(pageId);
    const auto record = it == g_pageTokens.end() ? std::nullopt : frameRegistry().lookup(it->second.shown);
    return !record || record->insideSecurePage;   // (nobody knows: the strict answer)
}

/// The document in place has another address now (pushState, a fragment)
static void documentUrlChanged() { frameRegistry().setDocumentUrl(pageToken(), g_currentUrl); }

/// The document in place, as the image loader tells pages apart: those of one
/// origin share what is decoded, those with the same site around them
static ZepraBrowser::ImageRequester imageRequester() {
    static FrameToken last;
    static std::string partition;
    const FrameToken token = pageToken();
    if (token != last) {
        const std::optional<Broker::FrameRecord> record = frameRegistry().lookup(token);
        partition = record ? record->imagePartition() : std::string();
        if (partition.empty()) partition = "only " + std::to_string(token.value());
        if (!record) return {token.value(), partition};
        last = token;
    }
    return {token.value(), partition};
}

// ----------------------------------------------------------------------------
// Requests (any thread)
// ----------------------------------------------------------------------------

/// Whether an exchange of the request on this thread is in the Network panel
static thread_local bool t_exchangeRecorded = false;

static Zepra::WebCore::ResourceKind kindOfDestination(const std::string& destination) {
    using K = Zepra::WebCore::ResourceKind;
    if (destination.empty()) return K::Fetch;
    if (destination == "xhr") return K::Xhr;
    if (destination == "image") return K::Image;
    if (destination == "audio" || destination == "video") return K::Media;
    if (destination == "font") return K::Font;
    if (destination == "style") return K::Stylesheet;
    if (destination == "script" || destination == "worker" || destination == "sharedworker") return K::Script;
    return K::Other;
}

/// The type of a local file, for the broker to judge it by: getContentType()
/// and what a page may ask for besides. "" when its name says nothing.
static std::string localFileType(const std::string& url) {
    std::string path = Zepra::Platform::fileUrlToPath(url);
    std::transform(path.begin(), path.end(), path.begin(), ::tolower);
    // Chrome saves a page's scripts as "name.js.download"
    if (path.ends_with(".download")) path.resize(path.size() - 9);
    for (const char* script : {".mjs", ".cjs", ".jsonp"}) if (path.ends_with(script)) return "text/javascript";
    const std::string type = getContentType(path);
    return type == "application/octet-stream" ? std::string() : type;
}

/// One exchange of the broker's
static Broker::TransportResponse brokerTransport(const Broker::TransportRequest& request) {
    Broker::TransportResponse response;
    // (NXNet knows these methods; another one would go out as GET)
    if (httpMethodFromString(request.method) == Zepra::Networking::HttpMethod::GET && request.method != "GET") {
        response.error = "Method " + request.method + " is not supported";
        return response;
    }
    HttpRequestOptions options;
    options.method = request.method;
    options.headers = request.headers;
    options.headersComplete = true;
    options.body = request.body;
    options.kind = kindOfDestination(request.destination);
    options.tabId = request.pageId;
    options.initiator = request.initiator;
    options.pageUrl = request.pageUrl;
    options.useCookies = request.sendCookies;
    options.cookieInitiator = request.cookieInitiator;
    options.cachePartition = request.cachePartition;
    options.dropStored = request.dropStored;
    options.followRedirects = false;
    const bool local = request.url.compare(0, 5, "file:") == 0;
    if (options.kind == Zepra::WebCore::ResourceKind::Image && !ZepraBrowser::HttpCache::hasHeader(options.headers, "Accept"))
        options.headers.emplace_back("Accept", Zepra::Networking::kImageAccept);

    HttpResponse http = httpRequest(request.url, options);
    t_exchangeRecorded = true;
    response.status = http.statusCode;
    response.statusText = std::move(http.statusText);
    response.headers = std::move(http.headers);
    if (local) {   // what the file itself is called, not a link to it
        if (const std::string type = localFileType(http.realFile.empty() ? request.url : http.realFile); !type.empty())
            response.headers.emplace_back("Content-Type", type);
    } else if (response.headers.empty() && !http.contentType.empty())   // a data: URL
        response.headers.emplace_back("Content-Type", http.contentType);
    response.body = std::move(http.data);
    response.url = local ? std::move(http.realFile) : std::move(http.finalUrl);
    response.error = std::move(http.error);
    return response;
}

static const Broker::NetBroker& netBroker() {
    static const auto* broker = new Broker::NetBroker(frameRegistry(), &brokerTransport);
    return *broker;
}

/// A page's request, start to finish. One that the broker refused before
/// anything was sent shows in the Network panel too, as `pageId`'s. `reason`:
/// why it was refused, for the browser's console and not for the page.
static Broker::PageResponse brokerFetch(FrameToken token, const Broker::PageRequest& request, int pageId,
                                        std::string* reason = nullptr) {
    t_exchangeRecorded = false;
    Broker::PageResponse response = netBroker().fetch(token, request, reason);
    if (!response.error.empty() && !t_exchangeRecorded && frameRegistry().lookup(token)) {
        Zepra::WebCore::ResourceRequestInfo info;
        info.tabId = pageId;
        info.method = request.method;
        info.url = request.url;
        info.kind = kindOfDestination(request.destination);
        const uint64_t recordId = g_tabNetworkRecorder.willSendRequest(info);
        Zepra::WebCore::ResourceResponseInfo done;
        done.error = response.error;
        g_tabNetworkRecorder.didFinishRequest(recordId, done);
    }
    return response;
}

/// What an element or style sheet of a page loads: with cookies, and from
/// another origin only what is what it is asked for as (response_filter.hpp)
static Broker::PageRequest elementRequest(const std::string& url, const std::string& destination) {
    Broker::PageRequest request;
    request.url = url;
    request.destination = destination;
    request.mode = "no-cors";
    request.credentials = "include";
    return request;
}

/// A module script or what it imports: script reads what a module exports, so
/// another origin has to allow it (CORS). A local file has no origin that
/// could: it is asked for as a classic script, by the rules for local files.
static Broker::PageRequest moduleRequest(const std::string& url, const std::string& credentials) {
    Broker::PageRequest request = elementRequest(url, "script");
    if (ZepraBrowser::Security::schemeOf(url) == "file") return request;
    request.mode = "cors";
    request.credentials = credentials;
    return request;
}

/// The page's answer as its loaders take one
static HttpResponse asHttpResponse(Broker::PageResponse answer) {
    HttpResponse response;
    response.statusCode = answer.status;
    response.statusText = std::move(answer.statusText);
    response.success = answer.status >= 200 && answer.status < 300;
    response.contentType = contentTypeOf(answer.headers);
    response.headers = std::move(answer.headers);
    response.tainted = answer.tainted;
    response.data = std::move(answer.body);
    response.finalUrl = std::move(answer.url);
    response.error = std::move(answer.error);
    return response;
}
