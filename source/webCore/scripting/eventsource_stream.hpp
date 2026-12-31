// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file eventsource_stream.hpp
 * @brief The wire under EventSource: a GET over HTTP/1.1 whose response body
 *        is handed on while it arrives
 *
 * It resolves the host, connects (TLS for https), sends the request and reads
 * the response's head, then the body piece by piece. It decides nothing:
 * what may be asked for, with which cookies and Origin, redirects and CORS
 * are the browser's (source/integration/broker).
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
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

/// One connection at a time, used by one thread. An interface, so that a test can have its own.
class EventStreamWire {
public:
    struct Request {
        std::string url;         ///< http(s), without fragment
        /// Host, Connection, Accept-Encoding and the body's framing are the
        /// wire's own, and Cookie is `cookies`: dropped here
        std::vector<std::pair<std::string, std::string>> headers;
        std::string cookies;     ///< Cookie header; empty sends none
        std::string userAgent;   ///< User-Agent header; empty sends none
    };
    /// The head of the response, with all its headers
    struct Answer {
        int status = 0;          ///< 0: no response
        std::string statusText;
        std::vector<std::pair<std::string, std::string>> headers;
        std::string error;       ///< why there is none
    };
    enum class Read {
        Data,      ///< some of the body
        Nothing,   ///< nothing came for a while
        Ended,     ///< the body is complete
        Broken     ///< the connection or the body's framing broke
    };

    virtual ~EventStreamWire() = default;

    /// Asks for `request` on a new connection; the one before is closed. No
    /// redirect is followed.
    virtual Answer get(const Request& request) = 0;
    /// The next piece of the last answer's body, appended to `body`
    virtual Read read(std::string& body) = 0;
};

/// The one that uses the network. `cancelled` is asked often: once it says so,
/// what the wire is at ends with an error.
std::unique_ptr<EventStreamWire> networkEventStreamWire(std::function<bool()> cancelled);

} // namespace Zepra::WebCore
