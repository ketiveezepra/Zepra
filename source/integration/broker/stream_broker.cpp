// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file stream_broker.cpp
 * @brief The connections of the pages. See stream_broker.hpp
 */

#include "broker/stream_broker.hpp"

#include "browser/user_agent.hpp"
#include "scripting/page_url.hpp"
#include "scripting/utf8.hpp"

#include "hsts_store.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <ctime>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ZepraBrowser::Broker {

namespace Sec = ZepraBrowser::Security;
namespace Web = Zepra::WebCore;

namespace {

constexpr size_t kMaxCloseReason = 123;   // RFC 6455 section 5.5: 125 bytes with the code

std::string lower(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return text;
}

/// `url` with https for http where the host asked for that (HSTS)
std::string knownSecure(const std::string& url) {
    return Zepra::Networking::getHstsStore().upgradeUrl(url, static_cast<int64_t>(std::time(nullptr)));
}

/// The same for ws and wss
std::string knownSecureSocket(const std::string& url) {
    if (Sec::schemeOf(url) != "ws") return url;
    const std::string upgraded = knownSecure("http" + url.substr(2));
    return Sec::schemeOf(upgraded) == "https" ? "wss" + upgraded.substr(5) : url;
}

/// Whether the wires, which read URLs for themselves, connect to the host
/// that the rules judge
bool wireAgrees(const std::string& url) {
    const Web::PageUrl read = Web::PageUrl::parse(url);
    return hostIsUnambiguous(url) && read.valid && read.origin() == Sec::originOf(url).serialize();
}

/// Subprotocols that can stand in the handshake: tokens, each once
bool protocolsAreValid(const std::vector<std::string>& protocols) {
    std::set<std::string> seen;
    return std::all_of(protocols.begin(), protocols.end(), [&seen](const std::string& protocol) {
        return !protocol.empty() &&
               protocol.find_first_not_of("!#$%&'*+-.^_`|~0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                          "abcdefghijklmnopqrstuvwxyz") == std::string::npos &&
               seen.insert(lower(protocol)).second;
    });
}

/// siteOf() for counting: one share for http and https
std::string siteName(const std::string& site) {
    const size_t scheme = site.find("://");
    return scheme == std::string::npos ? site : site.substr(scheme + 3);
}

/// One of a limited number, for as long as it lives
class Slot {
public:
    using Counter = std::shared_ptr<std::atomic<int>>;
    struct Limit {
        Counter count;
        int max = 0;
    };

    /// null when one of the limits is reached
    static std::shared_ptr<Slot> take(std::vector<Limit> limits) {
        std::shared_ptr<Slot> slot(new Slot(std::move(limits)));
        return slot->free_ ? slot : nullptr;
    }
    ~Slot() {
        for (Limit& limit : limits_) --*limit.count;
    }
    Slot(const Slot&) = delete;
    Slot& operator=(const Slot&) = delete;

private:
    explicit Slot(std::vector<Limit> limits) : limits_(std::move(limits)) {
        for (Limit& limit : limits_) free_ = ++*limit.count <= limit.max && free_;
    }

    std::vector<Limit> limits_;
    bool free_ = true;
};

/// The counters of the sites that have connections, or documents that are still there
class SiteCounters {
public:
    /// The limits for a document: those of the site whose tab it is in, and of
    /// all that other sites (or nobody: data:) show in that site's tabs
    std::vector<Slot::Limit> limitsFor(const FrameRecord& record, int perSite) {
        std::erase_if(counters_, [](const auto& entry) { return entry.second.expired(); });
        const std::string own = siteName(siteOf(record.rulesUrl()));
        const bool frame = record.pageId != record.tabId;
        // (a sandboxed page counts for the site it came from)
        const std::string top = frame ? siteName(record.topSite) : own;
        std::vector<Slot::Limit> limits{{of(top), perSite}};
        if (frame && own != top) limits.push_back({of("others in " + top), (perSite + 1) / 2});
        return limits;
    }

private:
    Slot::Counter of(const std::string& name) {
        std::weak_ptr<std::atomic<int>>& known = counters_[name];
        Slot::Counter counter = known.lock();
        if (!counter) known = counter = std::make_shared<std::atomic<int>>(0);
        return counter;
    }

    std::map<std::string, std::weak_ptr<std::atomic<int>>> counters_;
};

using Finish = std::function<void(const StreamOutcome&)>;

void finish(Finish& done, StreamOutcome outcome) {
    if (Finish call = std::exchange(done, nullptr)) call(outcome);
}

void finishFailed(Finish& done, const std::string& why) {
    StreamOutcome outcome;
    outcome.error = why;
    finish(done, std::move(outcome));
}

struct Socket {
    std::shared_ptr<Web::WebSocketWire> wire;   // null: refused, or it failed here
    std::string url;
    std::string error;                          // why there is no wire
    std::function<void()> news;
    size_t unsent = 0;                          // what the page has not been told was written
    Finish done;                                // null once the panel knows
};

void end(Socket& socket) {
    if (socket.wire) socket.wire->abandon();
    socket.wire.reset();
    finishFailed(socket.done, "The page closed the connection");
}

} // namespace

/// Between an event stream's thread and the page's
struct StreamBroker::Feed {
    std::string url;
    std::function<void()> news;
    size_t maxUnread = 0;

    std::mutex mutex;
    std::condition_variable taken;
    std::vector<Web::StreamNews> waiting;
    size_t unread = 0;
    std::string refusal;   // why it is closed for good, for the console
    std::atomic<bool> cancelled{false};

    void cancel() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            cancelled = true;
            waiting.clear();
        }
        taken.notify_all();
    }

    void push(Web::StreamNews::Kind kind, std::string text = {}) {
        Web::StreamNews item;
        item.kind = kind;
        (kind == Web::StreamNews::Kind::Open ? item.origin : item.bytes) = std::move(text);
        bool first = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (cancelled) return;
            first = waiting.empty();
            unread += item.bytes.size();
            // (small pieces are put together: they would cost more than they hold)
            if (item.kind == Web::StreamNews::Kind::Data && !first && waiting.back().kind == item.kind)
                waiting.back().bytes += item.bytes;
            else
                waiting.push_back(std::move(item));
        }
        if (first && news) news();
    }

    /// Until the page has taken enough for more to be read
    void waitForRoom() {
        std::unique_lock<std::mutex> lock(mutex);
        taken.wait(lock, [this] { return cancelled || unread <= maxUnread; });
    }

    std::vector<Web::StreamNews> take() {
        std::vector<Web::StreamNews> items;
        {
            std::lock_guard<std::mutex> lock(mutex);
            items.swap(waiting);
            unread = 0;
        }
        taken.notify_all();
        return items;
    }
};

struct StreamBroker::State {
    struct Document {
        uint64_t nextId = 1;   // (numbers of its own: they tell nothing about other pages)
        std::map<uint64_t, Socket> sockets;
        std::map<uint64_t, std::shared_ptr<Feed>> streams;
        Slot::Counter socketCount = std::make_shared<std::atomic<int>>(0);
        Slot::Counter streamCount = std::make_shared<std::atomic<int>>(0);
    };

    std::mutex mutex;
    std::unordered_map<uint64_t, Document> documents;
    Slot::Counter socketCount = std::make_shared<std::atomic<int>>(0);
    Slot::Counter streamCount = std::make_shared<std::atomic<int>>(0);
    SiteCounters siteSockets, siteStreams;
    std::condition_variable threadEnded;
    int threads = 0;

    Socket* socket(FrameToken token, uint64_t id) {
        auto document = documents.find(token.value());
        if (document == documents.end()) return nullptr;
        auto found = document->second.sockets.find(id);
        return found == document->second.sockets.end() ? nullptr : &found->second;
    }

    /// The document is gone: so are its connections
    void drop(FrameToken token) {
        Document gone;
        {
            std::lock_guard<std::mutex> lock(mutex);
            auto it = documents.find(token.value());
            if (it == documents.end()) return;
            gone = std::move(it->second);
            documents.erase(it);
        }
        for (auto& [id, socket] : gone.sockets) end(socket);
        for (auto& [id, feed] : gone.streams) feed->cancel();
    }
};

StreamBroker::StreamBroker(FrameRegistry& frames, CookieBroker& cookies, const NetBroker& net, StreamWiring wiring)
    : frames_(frames), cookies_(cookies), net_(net), wiring_([&wiring] {
          if (!wiring.connect) wiring.connect = [](Web::WebSocketRequest request, std::function<void()> notify) {
              return Web::WebSocketConnection::start(std::move(request), std::move(notify));
          };
          if (!wiring.streamWire) wiring.streamWire = &Web::networkEventStreamWire;
          return std::move(wiring);
      }()), state_(std::make_shared<State>()) {
    listener_ = frames_.onRevoked([weak = std::weak_ptr<State>(state_)](FrameToken token) {
        if (const std::shared_ptr<State> state = weak.lock()) state->drop(token);
    });
}

StreamBroker::~StreamBroker() {
    frames_.dropListener(listener_);
    std::unique_lock<std::mutex> lock(state_->mutex);
    while (!state_->documents.empty()) {
        const FrameToken token = FrameToken::fromValue(state_->documents.begin()->first);
        lock.unlock();
        state_->drop(token);
        lock.lock();
    }
    state_->threadEnded.wait(lock, [this] { return state_->threads == 0; });
}

// ---------------------------------------------------------------------------
// WebSocket
// ---------------------------------------------------------------------------

uint64_t StreamBroker::openSocket(FrameToken token, const std::string& url, const std::vector<std::string>& protocols,
                                  std::function<void()> news) {
    const std::optional<FrameRecord> record = frames_.lookup(token);
    if (!record) return 0;

    // ---- May the document connect there? ----
    const std::string rulesUrl = record->rulesUrl();
    const std::string asked = settledUrl(Sec::resolveUrl(rulesUrl, url));
    // Judged as it is used: a ws: URL of a host that wants https is no insecure one
    const std::string target = knownSecureSocket(asked);
    Socket socket;
    socket.url = target;
    socket.news = std::move(news);
    if (const std::string scheme = Sec::schemeOf(asked); scheme != "ws" && scheme != "wss") {
        socket.error = "Not a WebSocket URL";
    } else if (!Sec::pageMayLoad(rulesUrl, asked, Sec::RequestKind::Fetch) ||
               !Sec::pageMayLoad(rulesUrl, target, Sec::RequestKind::Fetch)) {
        socket.error = "Not allowed to load this URL";
    } else if (!wireAgrees(asked) || !wireAgrees(target)) {
        socket.error = "Invalid host in URL";
    } else if (!protocolsAreValid(protocols)) {
        socket.error = "Invalid subprotocol";
    } else if (record->mixedContent(target, Sec::RequestKind::Fetch) != Sec::MixedContent::Allow) {
        Sec::noteMixedContent(record->tabId);
        socket.error = "Mixed content: a secure page asked for an insecure connection";
    } else if (wiring_.blocked) {
        socket.error = wiring_.blocked(rulesUrl, target);
    }

    // ---- In its name ----
    Web::WebSocketRequest request;
    if (socket.error.empty()) {
        request.url = target;
        request.protocols = protocols;
        request.origin = record->requestOrigin();
        request.userAgent = Zepra::Networking::kUserAgent;
        request.cookies = cookies_.headerForHandshake(token, target, "include");
    }
    if (wiring_.record) socket.done = wiring_.record(*record, target, true);

    uint64_t id = 0;
    std::function<void()> tell;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        State::Document& document = state_->documents[token.value()];
        id = document.nextId++;
        if (socket.error.empty()) {
            const StreamLimits& limits = wiring_.limits;
            std::vector<Slot::Limit> places = state_->siteSockets.limitsFor(*record, limits.socketsPerSite);
            places.push_back({document.socketCount, limits.socketsPerDocument});
            places.push_back({state_->socketCount, limits.sockets});
            std::shared_ptr<Slot> slot = Slot::take(std::move(places));
            try {
                // The place is free again when the connection's thread is done
                if (slot) socket.wire = wiring_.connect(std::move(request), [slot, call = socket.news] { if (call) call(); });
                else socket.error = "Too many connections";
            } catch (const std::system_error&) {   // no thread left
                socket.error = "The system has no room for another connection";
            }
        }
        if (!socket.wire) tell = socket.news;
        document.sockets.emplace(id, std::move(socket));
    }
    // (it may have gone meanwhile, before there was anything to end)
    if (!frames_.lookup(token)) {
        state_->drop(token);
        return 0;
    }
    if (tell) tell();
    return id;
}

std::vector<Web::SocketNews> StreamBroker::takeSocket(FrameToken token, uint64_t id) {
    using In = Web::WebSocketEvent::Kind;
    using Out = Web::SocketNews::Kind;
    std::vector<Web::SocketNews> news;
    const std::optional<FrameRecord> record = frames_.lookup(token);
    if (!record) return news;

    std::string failure, url;
    std::vector<std::string> cookies;
    Finish done;
    StreamOutcome outcome;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        Socket* socket = state_->socket(token, id);
        if (!socket) return news;
        url = socket->url;
        std::vector<Web::WebSocketEvent> events;
        if (socket->wire) {
            events = socket->wire->takeEvents();
            // Read after the events: what they answer to has been written
            const size_t unsent = socket->wire->bufferedAmount();
            if (unsent < socket->unsent) {
                Web::SocketNews written;
                written.kind = Out::Written;
                written.bytes = socket->unsent - unsent;
                news.push_back(std::move(written));
                socket->unsent = unsent;
            }
        } else {
            Web::WebSocketEvent closed;
            closed.failed = true;
            closed.error = socket->error;
            events.push_back(std::move(closed));
        }
        bool over = false;
        for (Web::WebSocketEvent& event : events) {
            Web::SocketNews item;
            switch (event.kind) {
                case In::Open:
                    item.kind = Out::Open;
                    item.protocol = std::move(event.protocol);
                    cookies = std::move(event.setCookies);
                    outcome.status = 101;
                    outcome.statusText = "Switching Protocols";
                    done = std::exchange(socket->done, nullptr);
                    break;
                case In::Text:
                case In::Binary:
                    item.kind = event.kind == In::Text ? Out::Text : Out::Binary;
                    item.data = std::move(event.data);
                    break;
                case In::Closing:
                    item.kind = Out::Closing;
                    break;
                case In::Closed:
                    item.kind = Out::Closed;
                    item.data = std::move(event.data);
                    item.code = event.code;
                    item.wasClean = event.wasClean;
                    item.failed = event.failed;
                    if (event.failed) failure = event.error.empty() ? "no reason given" : std::move(event.error);
                    if (socket->done) {
                        outcome.error = failure.empty() ? "Closed" : failure;
                        done = std::exchange(socket->done, nullptr);
                    }
                    over = true;
                    break;
            }
            news.push_back(std::move(item));
        }
        if (over) state_->documents[token.value()].sockets.erase(id);
    }
    if (!cookies.empty()) cookies_.storeFromHandshake(token, url, "include", cookies);
    finish(done, std::move(outcome));
    if (!failure.empty() && wiring_.report) wiring_.report(*record, "WebSocket connection to '" + url + "' failed: " + failure);
    return news;
}

void StreamBroker::sendSocket(FrameToken token, uint64_t id, std::string bytes, bool binary) {
    if (!binary && !Web::isValidUtf8(bytes)) return;
    std::shared_ptr<Web::WebSocketWire> full;
    std::function<void()> tell;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        Socket* socket = state_->socket(token, id);
        if (!socket || !socket->wire) return;
        // (one message alone may be larger)
        const size_t waiting = socket->wire->bufferedAmount();
        if (waiting == 0 || waiting + bytes.size() <= wiring_.limits.unsentBytes) {
            socket->unsent += bytes.size();
            socket->wire->send(std::move(bytes), binary);
            return;
        }
        full = std::move(socket->wire);
        socket->wire.reset();
        socket->error = "Too much waits to be sent";
        tell = socket->news;
    }
    full->abandon();
    if (tell) tell();
}

void StreamBroker::closeSocket(FrameToken token, uint64_t id, int code, const std::string& reason, bool unopened) {
    // What close() of a script may say
    if (code >= 0 && code != 1000 && (code < 3000 || code > 4999)) return;
    if (reason.size() > kMaxCloseReason || !Web::isValidUtf8(reason)) return;
    std::lock_guard<std::mutex> lock(state_->mutex);
    Socket* socket = state_->socket(token, id);
    if (socket && socket->wire) socket->wire->close(code, reason, unopened);
}

void StreamBroker::giveUpSocket(FrameToken token, uint64_t id) {
    Socket gone;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        Socket* socket = state_->socket(token, id);
        if (!socket) return;
        gone = std::move(*socket);
        state_->documents[token.value()].sockets.erase(id);
    }
    end(gone);
}

// ---------------------------------------------------------------------------
// EventSource
// ---------------------------------------------------------------------------

uint64_t StreamBroker::openStream(FrameToken token, const Web::StreamRequest& request, std::function<void()> news) {
    const std::optional<FrameRecord> record = frames_.lookup(token);
    if (!record) return 0;
    auto feed = std::make_shared<Feed>();
    feed->url = request.url;
    feed->news = std::move(news);
    feed->maxUnread = wiring_.limits.unreadStreamBytes;

    uint64_t id = 0;
    bool started = false;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        State::Document& document = state_->documents[token.value()];
        id = document.nextId++;
        document.streams.emplace(id, feed);
        const StreamLimits& limits = wiring_.limits;
        std::vector<Slot::Limit> places = state_->siteStreams.limitsFor(*record, limits.streamsPerSite);
        places.push_back({document.streamCount, limits.streamsPerDocument});
        places.push_back({state_->streamCount, limits.streams});
        if (std::shared_ptr<Slot> slot = Slot::take(std::move(places))) {
            ++state_->threads;
            try {
                std::thread([this, state = state_, slot = std::move(slot), token, request, feed]() mutable {
                    try {
                        runStream(token, request, *feed);
                    } catch (...) {   // out of memory, most likely: this stream is over, not the browser
                        feed->push(Web::StreamNews::Kind::Ended);
                    }
                    slot.reset();
                    // (the last use of the broker is above: its destructor waits for this)
                    std::lock_guard<std::mutex> lock(state->mutex);
                    --state->threads;
                    state->threadEnded.notify_all();
                }).detach();
                started = true;
            } catch (const std::system_error&) {   // no thread left
                --state_->threads;
            }
        }
    }
    if (!frames_.lookup(token)) {
        state_->drop(token);
        return 0;
    }
    if (!started) feed->push(Web::StreamNews::Kind::Ended);   // like a connection that broke: tried again later
    return id;
}

// On the stream's own thread
void StreamBroker::runStream(FrameToken token, const Web::StreamRequest& request, Feed& feed) const {
    using Kind = Web::StreamNews::Kind;
    using Read = Web::EventStreamWire::Read;
    const std::unique_ptr<Web::EventStreamWire> wire = wiring_.streamWire([&feed] { return feed.cancelled.load(); });

    bool recorded = false;
    const auto begin = [&](const std::string& url) {
        recorded = true;
        const std::optional<FrameRecord> record = frames_.lookup(token);
        return record && wiring_.record ? wiring_.record(*record, url, false) : Finish();
    };
    // One exchange; the broker's rules decide about it and about the next
    const auto exchange = [&](const TransportRequest& asked) {
        TransportResponse response;
        const std::string url = knownSecure(asked.url);
        Finish done = begin(url);
        const auto failed = [&](const std::string& why) {
            finishFailed(done, why);
            response = {};
            response.error = why;
            return response;
        };
        if (!wireAgrees(url)) return failed("Invalid host in URL");
        if (wiring_.blocked) {
            if (const std::string why = wiring_.blocked(asked.pageUrl, url); !why.empty()) return failed(why);
        }
        Web::EventStreamWire::Request send;
        send.url = url;
        send.headers = asked.headers;
        send.userAgent = Zepra::Networking::kUserAgent;
        // (whether cookies go at all is decided; the jar decides which)
        if (asked.sendCookies) send.cookies = cookies_.headerForHandshake(token, url, "include");
        Web::EventStreamWire::Answer answer = wire->get(send);
        if (answer.status == 0) return failed(answer.error.empty() ? "No response" : answer.error);

        std::vector<std::string> cookies;
        StreamOutcome outcome;
        outcome.status = answer.status;
        outcome.statusText = answer.statusText;
        for (auto& [name, value] : answer.headers) {
            const std::string key = lower(name);
            if (key == "set-cookie") {
                cookies.push_back(value);
                continue;
            }
            if (key == "content-type") outcome.mimeType = value;
            response.headers.emplace_back(name, value);
        }
        // (nothing is stored for a document that is gone: the cookie broker asks for it)
        if (asked.sendCookies && !cookies.empty()) cookies_.storeFromHandshake(token, url, "include", cookies);
        finish(done, std::move(outcome));
        response.status = answer.status;
        response.statusText = std::move(answer.statusText);
        response.url = url;
        return response;
    };

    std::string reason;
    const StreamAnswer answer =
        net_.openEventStream(token, request.url, request.withCredentials, request.lastEventId, exchange, &reason);
    if (feed.cancelled) return;
    if (!recorded) {
        if (Finish done = begin(request.url)) finishFailed(done, reason);
    }
    if (answer.outcome == StreamAnswer::Outcome::NoAnswer) return feed.push(Kind::Ended);
    if (answer.outcome == StreamAnswer::Outcome::NoStream) {
        {
            std::lock_guard<std::mutex> lock(feed.mutex);
            feed.refusal = reason;
        }
        return feed.push(Kind::Refused);
    }

    // ---- The page may have it: the body as it comes ----
    feed.push(Kind::Open, answer.origin);
    for (;;) {
        feed.waitForRoom();
        if (feed.cancelled) return;
        std::string bytes;
        const Read read = wire->read(bytes);
        if (!bytes.empty()) feed.push(Kind::Data, std::move(bytes));
        if (read == Read::Ended || read == Read::Broken) break;
    }
    feed.push(Kind::Ended);
}

std::vector<Web::StreamNews> StreamBroker::takeStream(FrameToken token, uint64_t id) {
    const std::optional<FrameRecord> record = frames_.lookup(token);
    if (!record) return {};
    std::vector<Web::StreamNews> news;
    std::shared_ptr<Feed> feed;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        auto document = state_->documents.find(token.value());
        if (document == state_->documents.end()) return {};
        auto found = document->second.streams.find(id);
        if (found == document->second.streams.end()) return {};
        feed = found->second;
        news = feed->take();
        if (!news.empty() && (news.back().kind == Web::StreamNews::Kind::Ended ||
                              news.back().kind == Web::StreamNews::Kind::Refused))
            document->second.streams.erase(found);
    }
    if (!news.empty() && news.back().kind == Web::StreamNews::Kind::Refused && wiring_.report) {
        std::string why;
        {
            std::lock_guard<std::mutex> lock(feed->mutex);
            why = feed->refusal;
        }
        wiring_.report(*record, "EventSource connection to '" + feed->url + "' failed: " + why);
    }
    return news;
}

void StreamBroker::giveUpStream(FrameToken token, uint64_t id) {
    std::shared_ptr<Feed> feed;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        auto document = state_->documents.find(token.value());
        if (document == state_->documents.end()) return;
        auto found = document->second.streams.find(id);
        if (found == document->second.streams.end()) return;
        feed = found->second;
        document->second.streams.erase(found);
    }
    feed->cancel();
}

// ---------------------------------------------------------------------------

Web::WebSocketHost StreamBroker::socketsOf(FrameToken token) {
    Web::WebSocketHost host;
    host.open = [this, token](const std::string& url, const std::vector<std::string>& protocols, std::function<void()> news) {
        return openSocket(token, url, protocols, std::move(news));
    };
    host.take = [this, token](uint64_t id) { return takeSocket(token, id); };
    host.send = [this, token](uint64_t id, std::string bytes, bool binary) { sendSocket(token, id, std::move(bytes), binary); };
    host.close = [this, token](uint64_t id, int code, const std::string& reason, bool unopened) {
        closeSocket(token, id, code, reason, unopened);
    };
    host.giveUp = [this, token](uint64_t id) { giveUpSocket(token, id); };
    return host;
}

Web::EventStreamHost StreamBroker::streamsOf(FrameToken token) {
    Web::EventStreamHost host;
    host.open = [this, token](const Web::StreamRequest& request, std::function<void()> news) {
        return openStream(token, request, std::move(news));
    };
    host.take = [this, token](uint64_t id) { return takeStream(token, id); };
    host.giveUp = [this, token](uint64_t id) { giveUpStream(token, id); };
    return host;
}

} // namespace ZepraBrowser::Broker
