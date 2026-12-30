// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file eventsource_stream.hpp
 * @brief The network side of EventSource: a GET whose response body is
 *        handed on while it arrives
 *
 * networkEventStreamHandler() gives the EventStreamHandler a browser
 * installs with setEventStreamHandler(). Each request runs on a thread of
 * its own: it resolves the host, connects (TLS for https), sends the
 * request over HTTP/1.1, follows redirects, applies the CORS check to a
 * response of another origin and then reports the body piece by piece
 * until the server ends it or the page gives the request up.
 *
 * Cookies come from and go to NXNet's cookie jar under the same rules as a
 * fetch(): always within the page's origin, to another origin only with
 * credentials 'include'.
 */

#pragma once

#include "scripting/eventsource_bindings.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace Zepra::WebCore {

/**
 * @brief Reads one HTTP/1.x response as its bytes arrive: the head, then
 * the body with its framing (Content-Length, chunked, or until the
 * connection closes) removed. Interim 1xx responses are skipped.
 */
class HttpStreamDecoder {
public:
    enum class State {
        Head,     ///< the status line and headers are not complete yet
        Body,     ///< the head is known; body bytes are given out as they come
        Done,     ///< the body ended where its framing said
        Failed    ///< not an HTTP response, or broken framing
    };

    /// Takes the next bytes off the connection and appends the body bytes they hold to `body`
    void feed(const char* bytes, size_t length, std::string& body);
    /// The connection closed: a body that lasts until then is complete now
    void connectionClosed();

    State state() const { return state_; }
    int status() const { return status_; }
    const std::string& statusText() const { return statusText_; }
    /// In arrival order, names as sent
    const std::vector<std::pair<std::string, std::string>>& headers() const { return headers_; }
    /// The values of every header with this name (case-insensitive)
    std::vector<std::string> headerValues(const std::string& name) const;

private:
    enum class Framing { Length, Chunked, UntilClose };
    enum class Chunk { Size, Data, DataEnd, Trailers };

    bool parseHead(const std::string& head);
    void feedChunked(const char* bytes, size_t length, std::string& body);

    State state_ = State::Head;
    std::string head_;             // the bytes of the head read so far
    int status_ = 0;
    std::string statusText_;
    std::vector<std::pair<std::string, std::string>> headers_;
    Framing framing_ = Framing::UntilClose;
    uint64_t remaining_ = 0;       // of the body (Length) or of the chunk (Chunked)
    Chunk chunk_ = Chunk::Size;
    std::string line_;             // a chunk-size or trailer line being read
};

/**
 * @brief Fetch's CORS check for a response of another origin: its
 * Access-Control-Allow-Origin must be `*` (not with credentials) or the
 * request's origin, and with credentials Access-Control-Allow-Credentials
 * must be `true`.
 * @param allowOrigin every Access-Control-Allow-Origin value of the response
 * @param allowCredentials every Access-Control-Allow-Credentials value
 * @param requestOrigin the Origin header the request carried
 */
bool eventStreamCorsAllows(const std::vector<std::string>& allowOrigin,
                           const std::vector<std::string>& allowCredentials,
                           const std::string& requestOrigin, bool withCredentials);

/// What the browser decides for the stream's requests
struct EventStreamPolicy {
    /// Whether the page at `pageUrl` may load `url` at all (mixed content,
    /// blocked schemes). Asked for the first URL and for each redirect.
    /// Without one, only an http: stream of an https: page is refused.
    std::function<bool(const std::string& pageUrl, const std::string& url)> mayLoad;
    /// The Cookie header for `url`, and what takes that answer's Set-Cookie
    /// values; `credentials` is the request's mode. The browser knows whose the
    /// stream is. Without them it goes without cookies. Called on its thread.
    std::function<std::string(const std::string& url, const std::string& credentials)> cookiesFor;
    std::function<void(const std::string& url, const std::string& credentials,
                       const std::vector<std::string>& setCookies)> storeCookies;
    /// User-Agent header; empty sends none
    std::string userAgent;
};

/// The handler described at the top of this file
EventStreamHandler networkEventStreamHandler(EventStreamPolicy policy = EventStreamPolicy());

} // namespace Zepra::WebCore
