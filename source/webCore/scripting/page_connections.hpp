// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_connections.hpp
 * @brief What a page's WebSocket and EventSource objects say to the browser,
 *        and what they hear back
 *
 * The connections are the browser's (source/integration/broker): the page's
 * side has a number for each of its own and plain values. It does not say who
 * it is, and is not told what script may not have: no cookies, and not why a
 * connection failed. The browser installs a host for each page
 * (setWebSocketHost, setEventStreamHost).
 *
 * `news` of an open call only tells that something waits to be taken. It is
 * called from any thread, also inside the call itself.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace Zepra::WebCore {

/// What happened to a WebSocket
struct SocketNews {
    /// Written: the network took `bytes` of what was sent. Closing: the server
    /// started the closing handshake. Closed: the last one; its number is no more.
    enum class Kind { Open, Text, Binary, Written, Closing, Closed };
    Kind kind = Kind::Closed;
    std::string data;       ///< Text, Binary: the message; Closed: the reason
    std::string protocol;   ///< Open: the subprotocol the server chose
    size_t bytes = 0;       ///< Written
    uint16_t code = 1006;   ///< Closed
    bool wasClean = false;  ///< Closed
    bool failed = false;    ///< Closed: an error event comes first
};

/// The connections of a page's WebSocket objects and of its workers'. Called
/// on the page's thread.
struct WebSocketHost {
    /// Connects to `url` (ws: or wss:); 0 when the page may have no
    /// connections at all. One that is refused fails like any other.
    std::function<uint64_t(const std::string& url, const std::vector<std::string>& protocols,
                           std::function<void()> news)> open;
    /// What happened since the last call, in order. What is not taken makes the
    /// connection wait.
    std::function<std::vector<SocketNews>(uint64_t id)> take;
    std::function<void(uint64_t id, std::string bytes, bool binary)> send;
    /// Starts the closing handshake (code -1: none given). `unopened`: the page
    /// has not seen it open, so it fails.
    std::function<void(uint64_t id, int code, const std::string& reason, bool unopened)> close;
    /// Nobody wants it any more; the number is no more
    std::function<void(uint64_t id)> giveUp;
};

/// What arrived for an EventSource
struct StreamNews {
    /// Open: an event stream answered. Ended: it is over, or there was no
    /// answer; the EventSource asks again. Refused: the answer is no event
    /// stream; it does not. Nothing follows the last two; the number is no more.
    enum class Kind { Open, Data, Ended, Refused };
    Kind kind = Kind::Ended;
    std::string origin;     ///< Open: of the URL that answered, after redirects
    std::string bytes;      ///< Data
};

/// What an EventSource asks for
struct StreamRequest {
    std::string url;             ///< absolute, without fragment
    bool withCredentials = false;
    std::string lastEventId;     ///< empty: none
};

/// The connections of a page's EventSource objects. Called on the page's thread.
struct EventStreamHost {
    std::function<uint64_t(const StreamRequest& request, std::function<void()> news)> open;
    std::function<std::vector<StreamNews>(uint64_t id)> take;
    std::function<void(uint64_t id)> giveUp;
};

} // namespace Zepra::WebCore
