// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

/**
 * @file websocket_connection.hpp
 * @brief One WebSocket connection (RFC 6455) on a thread of its own
 *
 * The connection knows nothing of script. start() returns at once; a thread
 * resolves the host, connects (TLS for wss), performs the opening handshake
 * and then reads and writes frames. What happens is queued as events that
 * the owner collects with takeEvents() on its own thread, after `notify`
 * told it (from the connection's thread) that some wait.
 *
 * The client side of the protocol is all here: Sec-WebSocket-Key/Accept,
 * subprotocol choice, masked frames, fragmented messages, ping/pong, UTF-8
 * checks of text, the closing handshake and its codes. No extension is
 * offered, so a server that names one fails the handshake.
 */

#include "zepra/os/net.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace Zepra::WebCore {

struct WebSocketRequest {
    std::string url;                      ///< absolute ws:// or wss:// URL without fragment
    std::vector<std::string> protocols;   ///< Sec-WebSocket-Protocol, in the page's order
    std::string origin;                   ///< Origin header; empty sends none
    std::string cookies;                  ///< Cookie header; empty sends none
    std::string userAgent;                ///< User-Agent header; empty sends none
    int connectTimeoutMs = 30000;         ///< until the opening handshake is done
    int closeTimeoutMs = 10000;           ///< how long the peer's Close frame is waited for
};

struct WebSocketEvent {
    /// Closing: the peer started the closing handshake (its Close frame came
    /// before one was sent); Closed follows once the connection is over
    enum class Kind { Open, Text, Binary, Closing, Closed };
    Kind kind = Kind::Closed;
    std::string data;                     ///< Text/Binary: the message; Closed: the reason
    std::string protocol;                 ///< Open: the subprotocol the server chose
    std::string extensions;               ///< Open: always empty (none is offered)
    std::vector<std::string> setCookies;  ///< Open: the handshake response's Set-Cookie values
    uint16_t code = 1006;                 ///< Closed: the close code (1005 none given, 1006 no Close frame)
    bool wasClean = false;                ///< Closed: the closing handshake completed
    bool failed = false;                  ///< Closed: the connection failed (an error event comes first)
    std::string error;                    ///< Closed and failed: why, for the console
};

class WebSocketConnection : public std::enable_shared_from_this<WebSocketConnection> {
public:
    /// Starts connecting. `notify` is called on the connection's thread
    /// whenever events were queued; it must be safe to call from there.
    static std::shared_ptr<WebSocketConnection> start(WebSocketRequest request, std::function<void()> notify);

    ~WebSocketConnection();
    WebSocketConnection(const WebSocketConnection&) = delete;
    WebSocketConnection& operator=(const WebSocketConnection&) = delete;

    /// Queues a message. Dropped once close() or abandon() was called.
    void send(std::string payload, bool binary);

    /// Starts the closing handshake with `code` (negative: a Close frame
    /// without a code) and `reason`. Before the connection is established
    /// this fails it instead. `unopened` says the owner has not taken the
    /// Open event yet: the connection then fails even when its handshake
    /// has ended meanwhile, so the owner never sees it open.
    void close(int code, const std::string& reason, bool unopened = false);

    /// The owner is gone: an established connection is told 1001 (going
    /// away), the socket is closed and no further event is queued.
    void abandon();

    /// Bytes of messages queued by send() and not yet written to the network
    size_t bufferedAmount() const { return buffered_.load(); }

    /// The events since the last call, in order. Closed is always the last.
    std::vector<WebSocketEvent> takeEvents();

    // ---- pieces of the protocol, exposed for tests ----

    /// The Sec-WebSocket-Accept value a server answers `key` with
    static std::string acceptFor(const std::string& key);
    /// Whether `text` is well-formed UTF-8 (no surrogates, no overlong forms)
    static bool isValidUtf8(const std::string& text);
    /// Whether a peer may send `code` in a Close frame (RFC 6455 section 7.4)
    static bool isValidCloseCode(int code);

private:
    WebSocketConnection() = default;

    struct Outgoing {
        uint8_t opcode = 0;
        std::string payload;
        bool counted = false;   // part of bufferedAmount
    };

    void run();
    void wake();
    void emit(WebSocketEvent event);

    WebSocketRequest request_;
    std::function<void()> notify_;

    mutable std::mutex mutex_;
    std::deque<Outgoing> outgoing_;
    std::vector<WebSocketEvent> events_;
    bool closeRequested_ = false;
    bool closeFails_ = false;   // close() of an owner that has not seen the connection open
    int closeCode_ = -1;
    std::string closeReason_;

    std::atomic<bool> abandoned_{false};
    std::atomic<size_t> buffered_{0};
    ::zepra::os::WakeChannel wake_;   // ends the thread's wait for the socket
};

} // namespace Zepra::WebCore
