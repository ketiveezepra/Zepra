// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file net_broker.hpp
 * @brief The only way page content reaches the network
 *
 * A page says what it wants (PageRequest) and which document asks (its
 * FrameToken); everything about who that is comes from the browser's own record.
 * The broker resolves the URL, applies the scheme gate, mixed content,
 * forbidden headers, Origin and Referer, the same-origin, no-cors and cors
 * rules, the preflight, credentials, and all of them again for each redirect.
 * What the page may not have is not in the answer: neither the bytes nor a hint.
 *
 * A request that was admitted goes on when its document goes (a beacon, a
 * click pixel), by the rules of the document it was admitted for: preflight and
 * redirects included. Its answer then reaches nobody.
 *
 * Requests and answers are plain values, so that they can cross to another
 * process later. Today the broker and the page share one: this is a single
 * place for the rules, not yet a wall.
 *
 * Not for what loads a document: a frame's has document_broker.hpp, a tab's
 * and anything the user starts stay the browser's own.
 */

#pragma once

#include "broker/frame_registry.hpp"
#include "security_policy.hpp"

#include <functional>
#include <string>

namespace ZepraBrowser::Broker {

/// What a page asks for. Nothing in it is believed.
struct PageRequest {
    std::string url;             ///< absolute, or relative to the document's URL
    std::string method = "GET";
    Security::HeaderList headers;   ///< the browser's own (Cookie, Origin, Content-Length, ...) are dropped
    std::string body;            ///< not sent with GET and HEAD
    /// Fetch's request destination: "" (fetch, beacon), image, audio, video,
    /// track, font, script, style, worker or sharedworker; and "xhr", which has
    /// the rules of "". Others, documents and frames among them, are refused.
    std::string destination;
    std::string mode = "cors";   ///< cors, no-cors or same-origin
    std::string credentials = "same-origin";   ///< omit, same-origin or include
    /// The document's address when it asked, for the Referer: pushState() may
    /// have changed it since. "" or one of another origin: the address it has now.
    std::string askedFrom = {};
};

/// What the page gets. With an `error` (no response, or a refused one) or as
/// `opaque`, every other field is empty.
struct PageResponse {
    int status = 0;
    std::string statusText;
    Security::HeaderList headers;   ///< those script may read
    std::string body;
    /// After redirects, without fragment. Of a tainted answer the URL asked
    /// for: where another site's redirect went can name the user. (But for a
    /// style sheet, whose own relative URLs need the last one.)
    std::string url;
    /// A no-cors fetch() of another origin: an answer came, and that is all there is to know
    bool opaque = false;
    /// The bytes are for showing, playing or running (an image, a script of
    /// another origin), and script may not read them. Besides them it has only
    /// their Content-Type and the status 200: other answers are refused.
    bool tainted = false;
    /// Why there is no answer. Script sees it in its TypeError, so once
    /// another origin was asked or a redirect followed it is the same for
    /// every reason: that it failed is all the page may know.
    std::string error;
};

/// What became of an event stream's request
struct StreamAnswer {
    /// NoAnswer: a network error, or an answer the page may not have (it cannot
    /// tell which). NoStream: one that is no event stream.
    enum class Outcome { NoAnswer, NoStream, Open };
    Outcome outcome = Outcome::NoAnswer;
    std::string origin;   ///< Open: of the URL that answered
};

/// One exchange the browser makes for the broker. It never leaves the browser.
struct TransportRequest {
    /// http(s), data:, or a file: URL the document may show
    std::string url;
    std::string method;
    Security::HeaderList headers;   ///< complete but for Host, Cookie, Content-Length and the client's defaults
    std::string body;
    std::string destination;
    int pageId = -1;
    std::string pageUrl;         ///< the page the load rules (and packs) go by
    std::string initiator;       ///< whose request it is; differs from cookieInitiator with another site around the page
    bool sendCookies = false;    ///< send and store cookies
    std::string cookieInitiator; ///< the site for cookies; empty only with forUser
    /// A frame of one of the browser's own pages, which act for the user: then
    /// `initiator` is empty, and only then
    bool forUser = false;
    std::string cachePartition;  ///< the part of the HTTP cache to use; empty: none of it
    bool preflight = false;      ///< a CORS preflight: not for the cache
    bool dropStored = false;     ///< a POST or the like led here: what the cache has for the URL is out of date
};

struct TransportResponse {
    int status = 0;              ///< 0: no response
    std::string statusText;
    Security::HeaderList headers;
    std::string body;            ///< content-decoded
    /// The URL that answered (HSTS may have made it https); of a local file
    /// that of the file itself, after symbolic links. Empty: the request's.
    std::string url;
    std::string error;
    bool tooLarge = false;       ///< the error: the status and the headers are there, the body is not
};

class NetBroker {
public:
    /// Makes one exchange and returns when it is over. It must not follow
    /// redirects: each is a new request that the broker judges first.
    using Transport = std::function<TransportResponse(const TransportRequest&)>;

    NetBroker(const FrameRegistry& frames, Transport transport);

    /// Performs the request for the document `token` names. Blocks; safe to
    /// call from several threads at once when the transport is. A document
    /// that is gone by the time the answer comes gets none. `reason`, for the
    /// browser's own console and never for the page: why it was refused.
    PageResponse fetch(FrameToken token, const PageRequest& request, std::string* reason = nullptr) const;

    /// Asks for an EventSource's stream, by the rules of a CORS fetch() but
    /// for the preflight. `transport` returns once a head came and keeps the
    /// connection of the last one: when the outcome is Open that is the stream,
    /// otherwise nobody may read on. Blocks, as fetch() does.
    StreamAnswer openEventStream(FrameToken token, const std::string& url, bool withCredentials,
                                 const std::string& lastEventId, const Transport& transport,
                                 std::string* reason = nullptr) const;

private:
    PageResponse perform(const FrameRecord& record, const PageRequest& asked, const Transport& transport,
                         bool eventStream, std::string& reason) const;
    bool preflightPasses(const FrameRecord& record, const PageRequest& request, const std::string& url,
                         const std::string& requestOrigin, bool include) const;

    const FrameRegistry& frames_;
    const Transport transport_;
};

} // namespace ZepraBrowser::Broker
