// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file stream_broker.hpp
 * @brief The connections of the pages' WebSocket and EventSource objects
 *
 * A page says which URL, what to send and when to close; the connections are
 * here. Whose they are (Origin, cookies, mixed content) comes from the
 * document's record (frame_registry.hpp), and an event stream is asked for by
 * the same rules as a fetch() (NetBroker::openEventStream). A connection has a
 * number that means something only together with the token that opened it:
 * with another token, or one that was revoked, nothing happens.
 *
 * When a token is revoked its connections end (an open WebSocket is told 1001)
 * and nothing more is taken from them, cookies included.
 *
 * What the page gets (scripting/page_connections.hpp) holds no cookies and no
 * reason of a failure: that goes to the browser's own console.
 */

#pragma once

#include "broker/cookie_broker.hpp"
#include "broker/net_broker.hpp"

#include "scripting/eventsource_stream.hpp"
#include "scripting/page_connections.hpp"
#include "scripting/websocket_connection.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ZepraBrowser::Broker {

/// How a connection's opening went, for the Network panel
struct StreamOutcome {
    int status = 0;            ///< 0: no answer, see error
    std::string statusText;
    std::string mimeType;
    std::string error;
};

/// How many connections there may be, and how much they may hold. One more
/// fails like one the network refused. A site's share is that of all its tabs
/// with every frame in them, and well below the total: it cannot take the
/// others' connections. What other sites show in those tabs has half of the
/// share at most. (A socket takes three descriptors: where the system gives a
/// program only 1024, two sites together can still use them up.)
struct StreamLimits {
    int socketsPerDocument = 255;
    int socketsPerSite = 256;
    int sockets = 1024;
    int streamsPerDocument = 64;
    int streamsPerSite = 96;
    int streams = 256;                               ///< each has a thread
    size_t unsentBytes = 256 * 1024 * 1024;          ///< of a WebSocket the server does not read
    size_t unreadStreamBytes = 4 * 1024 * 1024;      ///< of a stream the page does not read: then the server waits
};

/// What the browser (or a test) gives the broker. All may be left out.
struct StreamWiring {
    /// Default: WebSocketConnection::start
    std::function<std::shared_ptr<Zepra::WebCore::WebSocketWire>(Zepra::WebCore::WebSocketRequest,
                                                                 std::function<void()> notify)> connect;
    /// Default: networkEventStreamWire
    std::function<std::unique_ptr<Zepra::WebCore::EventStreamWire>(std::function<bool()> cancelled)> streamWire;
    /// Why the user's packs block `url` for the page, "" when they do not. Any thread.
    std::function<std::string(const std::string& pageUrl, const std::string& url)> blocked;
    /// A line for the console of the document's tab, on the page's thread
    std::function<void(const FrameRecord& record, const std::string& text)> report;
    /// An exchange starts; what it returns is called once, when its head is
    /// here or it failed. Any thread.
    std::function<std::function<void(const StreamOutcome&)>(const FrameRecord& record, const std::string& url,
                                                           bool socket)> record;
    StreamLimits limits;
};

/// The calls with a token are the page's, on its thread. `news` as in
/// scripting/page_connections.hpp.
class StreamBroker {
public:
    /// Listens to `frames` for revoked tokens. All three must outlive it.
    StreamBroker(FrameRegistry& frames, CookieBroker& cookies, const NetBroker& net, StreamWiring wiring = {});
    /// Ends every connection, and waits for the threads of the event streams
    ~StreamBroker();
    StreamBroker(const StreamBroker&) = delete;
    StreamBroker& operator=(const StreamBroker&) = delete;

    // ---- WebSocket ----

    /// 0 for a document that is not there. A connection that is refused has a
    /// number too, and its news is that it failed.
    uint64_t openSocket(FrameToken token, const std::string& url, const std::vector<std::string>& protocols,
                        std::function<void()> news);
    std::vector<Zepra::WebCore::SocketNews> takeSocket(FrameToken token, uint64_t id);
    void sendSocket(FrameToken token, uint64_t id, std::string bytes, bool binary);
    void closeSocket(FrameToken token, uint64_t id, int code, const std::string& reason, bool unopened);
    void giveUpSocket(FrameToken token, uint64_t id);

    // ---- EventSource ----

    /// 0 for a document that is not there
    uint64_t openStream(FrameToken token, const Zepra::WebCore::StreamRequest& request, std::function<void()> news);
    std::vector<Zepra::WebCore::StreamNews> takeStream(FrameToken token, uint64_t id);
    void giveUpStream(FrameToken token, uint64_t id);

    // ---- The same, as a page's bindings take them ----

    Zepra::WebCore::WebSocketHost socketsOf(FrameToken token);
    Zepra::WebCore::EventStreamHost streamsOf(FrameToken token);

private:
    struct Feed;
    struct State;

    void runStream(FrameToken token, const Zepra::WebCore::StreamRequest& request, Feed& feed) const;

    FrameRegistry& frames_;
    CookieBroker& cookies_;
    const NetBroker& net_;
    const StreamWiring wiring_;
    std::shared_ptr<State> state_;
    uint64_t listener_ = 0;   // of frames_
};

} // namespace ZepraBrowser::Broker
