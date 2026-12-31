// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * stream_broker_tests.cpp - the connections of WebSocket and EventSource
 * (source/integration/broker/stream_broker.cpp): whose they are, where they
 * may go, what the page gets of them, and that they end with their document.
 * First over wires the test holds, then pages with script against a server on
 * the loopback interface.
 */

#include <gtest/gtest.h>

#include "broker/stream_broker.hpp"

#include "browser/dom.hpp"
#include "html/html_parser.hpp"
#include "scripting/eventsource_bindings.hpp"
#include "scripting/script_context.hpp"
#include "scripting/websocket_bindings.hpp"

#include "cookie_manager.hpp"
#include "hsts_store.hpp"

#include "loopback_server.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

// Viewport size the layout engine reads (zepra_browser.cpp defines these)
int g_width = 1280;
int g_height = 800;

using namespace ZepraBrowser::Broker;
using namespace Zepra::WebCore;
namespace Sec = ZepraBrowser::Security;

namespace {

using Headers = std::vector<std::pair<std::string, std::string>>;
using SocketKind = SocketNews::Kind;
using StreamKind = StreamNews::Kind;

const std::string kPage = "https://a.test/dir/page.html";

/// A connection that the test plays the server of
struct FakeSocket : WebSocketWire {
    WebSocketRequest request;
    std::function<void()> notify;
    std::vector<std::string> sent;
    std::vector<std::string> closed;
    std::vector<WebSocketEvent> events;
    size_t buffered = 0;
    bool abandoned = false;

    void send(std::string payload, bool binary) override {
        buffered += payload.size();
        sent.push_back((binary ? "binary " : "text ") + payload);
    }
    void close(int code, const std::string& reason, bool unopened) override {
        closed.push_back(std::to_string(code) + " " + reason + (unopened ? " unopened" : ""));
    }
    void abandon() override { abandoned = true; }
    size_t bufferedAmount() const override { return buffered; }
    std::vector<WebSocketEvent> takeEvents() override { return std::exchange(events, {}); }

    void happens(WebSocketEvent::Kind kind, const std::string& data = {}) {
        WebSocketEvent event;
        event.kind = kind;
        event.data = data;
        events.push_back(std::move(event));
        notify();
    }
    void opens(std::vector<std::string> setCookies = {}) {
        WebSocketEvent event;
        event.kind = WebSocketEvent::Kind::Open;
        event.protocol = "chat";
        event.setCookies = std::move(setCookies);
        events.push_back(std::move(event));
        notify();
    }
    void fails(const std::string& why) {
        WebSocketEvent event;
        event.failed = true;
        event.error = why;
        events.push_back(std::move(event));
        notify();
    }
};

/// What the servers of the event streams say, by URL, and what they were asked
struct FakeServers {
    struct Reply {
        EventStreamWire::Answer answer;
        std::vector<std::string> body;   ///< in the pieces it comes in
        bool stays = false;              ///< the connection stays open after them
    };
    std::mutex mutex;
    std::map<std::string, Reply> replies;
    std::vector<EventStreamWire::Request> asked;
    std::function<void()> whileAnswering;
    std::atomic<int> piecesRead{0};
    std::atomic<bool> readsFail{false};

    std::vector<EventStreamWire::Request> requests() {
        std::lock_guard<std::mutex> lock(mutex);
        return asked;
    }
};

struct FakeStreamWire : EventStreamWire {
    FakeStreamWire(FakeServers& from, std::function<bool()> stop) : servers(from), cancelled(std::move(stop)) {}

    Answer get(const Request& request) override {
        next = 0;
        std::function<void()> meanwhile;
        {
            std::lock_guard<std::mutex> lock(servers.mutex);
            servers.asked.push_back(request);
            auto it = servers.replies.find(request.url);
            reply = it == servers.replies.end() ? FakeServers::Reply() : it->second;
            meanwhile = servers.whileAnswering;
        }
        if (meanwhile) meanwhile();
        if (reply.answer.status == 0) reply.answer.error = "no route";
        return reply.answer;
    }
    Read read(std::string& body) override {
        if (cancelled()) return Read::Broken;
        if (servers.readsFail) throw std::bad_alloc();
        if (next < reply.body.size()) {
            body += reply.body[next++];
            ++servers.piecesRead;
            return Read::Data;
        }
        if (!reply.stays) return Read::Ended;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return Read::Nothing;
    }

    FakeServers& servers;
    std::function<bool()> cancelled;
    FakeServers::Reply reply;
    size_t next = 0;
};

FakeServers::Reply stream(Headers headers = {}, std::vector<std::string> body = {"data: x\n\n"}) {
    FakeServers::Reply reply;
    reply.answer.status = 200;
    reply.answer.statusText = "OK";
    reply.answer.headers = std::move(headers);
    reply.answer.headers.emplace_back("Content-Type", "text/event-stream");
    reply.body = std::move(body);
    return reply;
}

FakeServers::Reply redirectTo(const std::string& url, Headers headers = {}) {
    FakeServers::Reply reply;
    reply.answer.status = 302;
    reply.answer.headers = std::move(headers);
    reply.answer.headers.emplace_back("Location", url);
    return reply;
}

std::string header(const EventStreamWire::Request& request, const std::string& name) {
    for (const auto& [n, value] : request.headers) {
        if (n == name) return value;
    }
    return "(none)";
}

class StreamBrokerTest : public ::testing::Test {
protected:
    FrameToken site(const std::string& url = kPage, bool opaque = false) {
        return frames.commit(FrameRecord::forDocument(1, 1, url, opaque, url));
    }

    StreamBroker& broker() {
        if (!broker_) {
            StreamWiring wiring;
            wiring.connect = [this](WebSocketRequest request, std::function<void()> notify) {
                auto socket = std::make_shared<FakeSocket>();
                socket->request = std::move(request);
                socket->notify = std::move(notify);
                sockets.push_back(socket);
                if (whileConnecting) whileConnecting();
                return socket;
            };
            wiring.streamWire = [this](std::function<bool()> cancelled) {
                return std::make_unique<FakeStreamWire>(servers, std::move(cancelled));
            };
            wiring.blocked = [this](const std::string& page, const std::string& url) {
                std::lock_guard<std::mutex> lock(mutex);
                asksPack.push_back(page + " > " + url);
                return !blockedPart.empty() && url.find(blockedPart) != std::string::npos ? "Blocked by a pack: " + url
                                                                                          : std::string();
            };
            wiring.report = [this](const FrameRecord& record, const std::string& text) {
                console.push_back(std::to_string(record.tabId) + " " + text);
            };
            wiring.record = [this](const FrameRecord&, const std::string& url, bool socket) {
                return [this, line = (socket ? "socket " : "stream ") + url](const StreamOutcome& outcome) {
                    std::lock_guard<std::mutex> lock(mutex);
                    network.push_back(line + " " + std::to_string(outcome.status) + " " + outcome.error);
                };
            };
            wiring.limits = limits;
            broker_ = std::make_unique<StreamBroker>(frames, cookies, net, std::move(wiring));
        }
        return *broker_;
    }

    uint64_t open(FrameToken token, const std::string& url, const std::vector<std::string>& protocols = {}) {
        return broker().openSocket(token, url, protocols, [this] { ++news; });
    }

    /// The connection was not made, and fails like any other
    void expectRefused(FrameToken token, const std::string& url, const std::vector<std::string>& protocols = {}) {
        SCOPED_TRACE(url);
        const size_t before = sockets.size();
        const uint64_t id = open(token, url, protocols);
        ASSERT_NE(id, 0u);
        EXPECT_EQ(sockets.size(), before);
        const std::vector<SocketNews> got = broker().takeSocket(token, id);
        ASSERT_EQ(got.size(), 1u);
        expectPlainFailure(got[0]);
        EXPECT_TRUE(broker().takeSocket(token, id).empty());
    }

    /// Nothing that says why
    static void expectPlainFailure(const SocketNews& item) {
        EXPECT_EQ(item.kind, SocketKind::Closed);
        EXPECT_TRUE(item.failed);
        EXPECT_FALSE(item.wasClean);
        EXPECT_EQ(item.code, 1006);
        EXPECT_EQ(item.data, "");
        EXPECT_EQ(item.protocol, "");
    }

    /// Everything an event stream tells the page, until it is over
    std::string streamed(FrameToken token, const StreamRequest& request) {
        const uint64_t id = broker().openStream(token, request, [] {});
        return id ? drain(token, id) : "none";
    }
    std::string streamed(FrameToken token, const std::string& url, bool withCredentials = false) {
        StreamRequest request;
        request.url = url;
        request.withCredentials = withCredentials;
        return streamed(token, request);
    }
    std::string drain(FrameToken token, uint64_t id) {
        std::string out;
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < end) {
            for (const StreamNews& item : broker().takeStream(token, id)) {
                switch (item.kind) {
                    case StreamKind::Open: out += "open " + item.origin + "|"; break;
                    case StreamKind::Data: out += item.bytes; break;
                    case StreamKind::Ended: return out + "ended";
                    case StreamKind::Refused: return out + "refused";
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return out + "timeout";
    }

    bool waitFor(const std::function<bool()>& condition) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!condition()) {
            if (std::chrono::steady_clock::now() > end) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    std::string jarFor(const std::string& url) { return jar.getCookiesForUrl(url); }

    FrameRegistry frames;
    Zepra::Networking::CookieManager jar;
    CookieBroker cookies{frames, jar};
    std::atomic<int> otherRequests{0};   // what the streams must never cause: preflights, cached answers
    NetBroker net{frames, [this](const TransportRequest&) {
                      ++otherRequests;
                      return TransportResponse();
                  }};
    std::vector<std::shared_ptr<FakeSocket>> sockets;
    std::function<void()> whileConnecting;
    FakeServers servers;
    std::mutex mutex;
    std::string blockedPart;
    std::vector<std::string> asksPack;
    std::vector<std::string> console;
    std::vector<std::string> network;
    std::atomic<int> news{0};
    StreamLimits limits;

private:
    std::unique_ptr<StreamBroker> broker_;   // last: its threads use what is above
};

} // namespace

// ---------------------------------------------------------------------------
// WebSocket
// ---------------------------------------------------------------------------

TEST_F(StreamBrokerTest, ASocketIsItsDocuments) {
    jar.setCookie("sid=1; Path=/; HttpOnly; Secure; SameSite=None", "https://a.test/");
    const struct { FrameToken token; const char* origin; const char* cookies; } cases[] = {
        {site(), "https://a.test", "sid=1"},
        {site("http://a.test:8080/"), "http://a.test:8080", "sid=1"},
        {site(kPage, true), "null", "sid=1"},
        {site("file:///home/me/page.html"), "null", ""},
        {site("zepra://start"), "null", ""},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.origin);
        open(c.token, "wss://a.test/chat", {"chat", "super.chat"});
        const WebSocketRequest& request = sockets.back()->request;
        EXPECT_EQ(request.url, "wss://a.test/chat");
        EXPECT_EQ(request.origin, c.origin);
        EXPECT_EQ(request.protocols, (std::vector<std::string>{"chat", "super.chat"}));
        EXPECT_FALSE(request.userAgent.empty());
        if (std::string(c.origin) != "null") EXPECT_EQ(request.cookies, c.cookies);
        EXPECT_EQ(request.cookies, cookies.headerForHandshake(c.token, "wss://a.test/chat", "include"));
    }
}

TEST_F(StreamBrokerTest, AnotherSitesSocketGetsNoStrictCookies) {
    jar.setCookie("strict=1; Path=/; SameSite=Strict", "https://b.test/");
    jar.setCookie("any=1; Path=/; SameSite=None; Secure", "https://b.test/");
    open(site(), "wss://b.test/");
    EXPECT_EQ(sockets.back()->request.cookies, "any=1");
    open(site("https://b.test/"), "wss://b.test/");
    EXPECT_NE(sockets.back()->request.cookies.find("strict=1"), std::string::npos);
}

TEST_F(StreamBrokerTest, ASocketsNewsHoldsNoCookies) {
    const FrameToken token = site();
    const uint64_t id = open(token, "wss://a.test/");
    EXPECT_TRUE(broker().takeSocket(token, id).empty());
    sockets[0]->opens({"secret=1; HttpOnly; Path=/"});
    sockets[0]->happens(WebSocketEvent::Kind::Text, "hello");
    sockets[0]->happens(WebSocketEvent::Kind::Binary, "bytes");
    EXPECT_EQ(news.load(), 3);
    const std::vector<SocketNews> got = broker().takeSocket(token, id);
    ASSERT_EQ(got.size(), 3u);
    EXPECT_EQ(got[0].kind, SocketKind::Open);
    EXPECT_EQ(got[0].protocol, "chat");
    EXPECT_EQ(got[1].data, "hello");
    EXPECT_EQ(got[2].kind, SocketKind::Binary);
    for (const SocketNews& item : got) EXPECT_EQ((item.data + item.protocol).find("secret"), std::string::npos);
    // It is in the jar, and script does not see it there
    EXPECT_EQ(jarFor("https://a.test/"), "secret=1");
    EXPECT_EQ(cookies.readForScript(token), "");
    EXPECT_EQ(network, (std::vector<std::string>{"socket wss://a.test/ 101 "}));
}

TEST_F(StreamBrokerTest, AFailedSocketTellsThePageNotWhy) {
    const FrameToken token = site();
    const uint64_t id = open(token, "wss://a.test/");
    sockets[0]->fails("the server answered 401");
    const std::vector<SocketNews> got = broker().takeSocket(token, id);
    ASSERT_EQ(got.size(), 1u);
    expectPlainFailure(got[0]);
    EXPECT_EQ(console, (std::vector<std::string>{"1 WebSocket connection to 'wss://a.test/' failed: the server answered 401"}));
    EXPECT_EQ(network, (std::vector<std::string>{"socket wss://a.test/ 0 the server answered 401"}));
}

TEST_F(StreamBrokerTest, InsecureSocketsOfSecurePagesAreRefused) {
    expectRefused(site(), "ws://b.test/");
    // A plain page inside a secure one is held to the same
    FrameRecord inner = FrameRecord::forDocument(2, 1, "http://c.test/", false, "http://c.test/");
    inner.setAround(*frames.lookup(site()));
    expectRefused(frames.commit(inner), "ws://b.test/");
    // This machine is as good as secure
    open(site(), "ws://127.0.0.1:9/");
    ASSERT_EQ(sockets.size(), 1u);
    EXPECT_EQ(sockets[0]->request.url, "ws://127.0.0.1:9/");
    open(site("http://c.test/"), "ws://b.test/");
    EXPECT_EQ(sockets.size(), 2u);
}

TEST_F(StreamBrokerTest, AHostThatWantsHttpsGetsWss) {
    Zepra::Networking::getHstsStore().noteHeader("strict.test", "max-age=1000", static_cast<int64_t>(std::time(nullptr)));
    open(site(), "ws://strict.test/x");
    ASSERT_EQ(sockets.size(), 1u);
    EXPECT_EQ(sockets[0]->request.url, "wss://strict.test/x");
}

TEST_F(StreamBrokerTest, OnlySocketUrlsAreConnectedTo) {
    const FrameToken token = site("http://a.test/");
    for (const char* url : {"http://a.test/", "https://a.test/", "file:///etc/passwd", "zepra://settings", "a.test", "",
                            "javascript:1", "ws:", "ws://", "ws://a.test:80:90/", "ws://a b.test/"}) {
        expectRefused(token, url);
    }
    expectRefused(token, "ws://a.test/", {"chat", "chat"});
    expectRefused(token, "ws://a.test/", {"chat\r\nCookie: x=1"});
    expectRefused(token, "ws://a.test/", {""});
    expectRefused(token, "ws://a.test/", {"a,b"});
    EXPECT_TRUE(sockets.empty());

    open(token, "ws://user:secret@b.test/x#part");
    ASSERT_EQ(sockets.size(), 1u);
    EXPECT_EQ(sockets[0]->request.url, "ws://b.test/x");
    // The host ends at a backslash, for the rules and for the connection
    open(token, "ws://a.test\\@b.test/");
    ASSERT_EQ(sockets.size(), 2u);
    EXPECT_EQ(sockets[1]->request.url, "ws://a.test/@b.test/");
    // Hosts in all their forms
    for (const char* url : {"ws://[::1]:8080/", "WS://B.TEST/", "ws://b.test:80/", "wss://b.test:443/x", "ws://b.test./",
                            "ws://127.1/", "ws://b\xC3\xBC" "cher.test/", "ws://under_score.test/", "ws://b.test?q"}) {
        SCOPED_TRACE(url);
        const size_t before = sockets.size();
        open(token, url);
        EXPECT_EQ(sockets.size(), before + 1);
    }
}

TEST_F(StreamBrokerTest, ANumberIsNothingWithoutItsToken) {
    const FrameToken mine = site(), other = site("https://b.test/");
    const uint64_t id = open(mine, "wss://a.test/");
    const uint64_t second = open(mine, "wss://a.test/2");
    const uint64_t theirs = open(other, "wss://b.test/");
    // (each document counts for itself, so the numbers say nothing about others)
    EXPECT_EQ(id, theirs);
    sockets[1]->opens();
    sockets[1]->happens(WebSocketEvent::Kind::Text, "private");
    for (const FrameToken token : {other, FrameToken(), FrameToken::fromValue(mine.value() + 1)}) {
        EXPECT_TRUE(broker().takeSocket(token, second).empty());
        broker().sendSocket(token, second, "forged", false);
        broker().closeSocket(token, second, 1000, "", false);
        broker().giveUpSocket(token, second);
    }
    EXPECT_TRUE(broker().takeSocket(mine, 77).empty());
    broker().sendSocket(mine, 77, "x", false);
    EXPECT_TRUE(sockets[1]->sent.empty());
    EXPECT_TRUE(sockets[1]->closed.empty());
    EXPECT_FALSE(sockets[1]->abandoned);
    EXPECT_EQ(broker().takeSocket(mine, second).size(), 2u);
    EXPECT_EQ(open(FrameToken(), "wss://a.test/"), 0u);
    EXPECT_EQ(open(FrameToken::fromValue(12345), "wss://a.test/"), 0u);
}

TEST_F(StreamBrokerTest, ADocumentThatIsGoneHasNoConnections) {
    const FrameToken token = site(), stays = site();
    const uint64_t id = open(token, "wss://a.test/"), kept = open(stays, "wss://a.test/");
    sockets[0]->opens({"late=1; Path=/"});
    frames.revoke(token);
    EXPECT_TRUE(sockets[0]->abandoned);
    EXPECT_FALSE(sockets[1]->abandoned);
    EXPECT_TRUE(broker().takeSocket(token, id).empty());
    EXPECT_EQ(jarFor("https://a.test/"), "");
    broker().sendSocket(token, id, "x", false);
    EXPECT_TRUE(sockets[0]->sent.empty());
    EXPECT_EQ(open(token, "wss://a.test/"), 0u);
    EXPECT_EQ(sockets.size(), 2u);
    broker().sendSocket(stays, kept, "x", false);
    EXPECT_EQ(sockets[1]->sent.size(), 1u);
}

TEST_F(StreamBrokerTest, OneThatGoesWhileItsSocketOpensLeavesNone) {
    // (the listener cannot end what is not there yet)
    const FrameToken token = site();
    std::thread leaves;
    whileConnecting = [&] {
        leaves = std::thread([&] { frames.revoke(token); });
        while (frames.lookup(token)) std::this_thread::yield();
    };
    EXPECT_EQ(open(token, "wss://a.test/"), 0u);
    leaves.join();
    ASSERT_EQ(sockets.size(), 1u);
    EXPECT_TRUE(sockets[0]->abandoned);
}

TEST_F(StreamBrokerTest, WhatIsWrittenIsTold) {
    const FrameToken token = site();
    const uint64_t id = open(token, "wss://a.test/");
    broker().sendSocket(token, id, "12345", false);
    broker().sendSocket(token, id, "678", true);
    EXPECT_EQ(sockets[0]->sent, (std::vector<std::string>{"text 12345", "binary 678"}));
    EXPECT_TRUE(broker().takeSocket(token, id).empty());
    sockets[0]->buffered = 3;
    std::vector<SocketNews> got = broker().takeSocket(token, id);
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].kind, SocketKind::Written);
    EXPECT_EQ(got[0].bytes, 5u);
    // Before the message that answers to it
    sockets[0]->buffered = 0;
    sockets[0]->happens(WebSocketEvent::Kind::Text, "echo");
    got = broker().takeSocket(token, id);
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got[0].bytes, 3u);
    EXPECT_EQ(got[1].data, "echo");
}

TEST_F(StreamBrokerTest, SendAndCloseTakeOnlyWhatScriptCouldGive) {
    const FrameToken token = site();
    const uint64_t id = open(token, "wss://a.test/");
    broker().sendSocket(token, id, "\xFF", false);
    EXPECT_TRUE(sockets[0]->sent.empty());
    broker().sendSocket(token, id, "\xFF", true);
    EXPECT_EQ(sockets[0]->sent.size(), 1u);
    for (int code : {0, 999, 1001, 1006, 2999, 5000, 70000}) broker().closeSocket(token, id, code, "", false);
    broker().closeSocket(token, id, 1000, std::string(124, 'x'), false);
    broker().closeSocket(token, id, 1000, "\xFF", false);
    EXPECT_TRUE(sockets[0]->closed.empty());
    broker().closeSocket(token, id, 4999, "bye", false);
    broker().closeSocket(token, id, -1, "", true);
    EXPECT_EQ(sockets[0]->closed, (std::vector<std::string>{"4999 bye", "-1  unopened"}));
}

TEST_F(StreamBrokerTest, SocketsAreLimited) {
    limits.socketsPerDocument = 2;
    limits.sockets = 3;
    const FrameToken one = site(), two = site("https://b.test/");
    const uint64_t first = open(one, "wss://a.test/1");
    open(one, "wss://a.test/2");
    expectRefused(one, "wss://a.test/3");
    open(two, "wss://b.test/1");
    expectRefused(two, "wss://b.test/2");
    // A place is free once the connection itself is gone
    broker().giveUpSocket(one, first);
    EXPECT_TRUE(sockets[0]->abandoned);
    expectRefused(one, "wss://a.test/3");
    sockets[0].reset();
    open(one, "wss://a.test/4");
    EXPECT_EQ(sockets.back()->request.url, "wss://a.test/4");
}

TEST_F(StreamBrokerTest, ASiteHasAShareOfTheSockets) {
    limits.socketsPerSite = 4;
    limits.sockets = 7;
    const auto inside = [this](FrameToken around, const std::string& url, bool opaque = false) {
        FrameRecord record = FrameRecord::forDocument(2, 1, url, opaque, url);
        record.setAround(*frames.lookup(around));
        return frames.commit(record);
    };
    const FrameToken page = site(), other = site("https://b.test/");
    const uint64_t first = open(page, "wss://a.test/");
    open(inside(page, "https://www.a.test/"), "wss://a.test/");
    // Its tabs' frames of all other sites, and of none, have half of it together
    open(inside(page, "https://c.test/"), "wss://c.test/");
    open(inside(page, "data:text/html,x", true), "wss://c.test/");
    expectRefused(inside(page, "https://d.test/"), "wss://d.test/");
    // Neither another scheme nor a sandbox makes it another site
    for (const FrameToken token : {page, site("http://a.test/"), site("https://a.test/box", true), site()})
        expectRefused(token, "wss://a.test/");
    // The others still have theirs, a page without a site too; so does this
    // site's frame in another's page
    open(other, "wss://b.test/");
    open(inside(other, "https://a.test/"), "wss://a.test/");
    open(site("data:text/html,x", true), "wss://b.test/");
    EXPECT_EQ(sockets.size(), 7u);
    expectRefused(site("https://c.test/"), "wss://c.test/");
    broker().giveUpSocket(page, first);
    sockets[0].reset();
    open(page, "wss://a.test/");
    EXPECT_EQ(sockets.size(), 8u);
}

TEST_F(StreamBrokerTest, FramesOfOtherSitesLeaveThePageItsSockets) {
    limits.socketsPerSite = 4;
    const FrameToken page = site();
    FrameRecord advert = FrameRecord::forDocument(2, 1, "https://ads.test/", false, "https://ads.test/");
    advert.setAround(*frames.lookup(page));
    const FrameToken frame = frames.commit(advert);
    open(frame, "wss://ads.test/");
    open(frame, "wss://ads.test/");
    expectRefused(frame, "wss://ads.test/");
    open(page, "wss://a.test/");
    open(page, "wss://a.test/");
    EXPECT_EQ(sockets.size(), 4u);
}

// With the limits of the browser: whatever one tab's page puts into it
TEST_F(StreamBrokerTest, NoTabTakesAllStreams) {
    const FrameToken page = site("http://evil.test/");
    StreamRequest asked;
    asked.url = "http://evil.test/";
    // (the threads outlive this function; one that failed must not keep them)
    const auto over = std::make_shared<std::atomic<bool>>(false);
    servers.whileAnswering = [over] {
        for (int i = 0; i < 5000 && !*over; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    };
    for (int i = 0; i < 9; ++i) {
        const std::string url = i % 3 == 0 ? "http://evil.test/" : i % 3 == 1 ? "https://evil.test/" : "data:text/html,x";
        FrameRecord record = FrameRecord::forDocument(10 + i, 1, url, i % 3 == 2, url);
        record.setAround(*frames.lookup(page));
        const FrameToken token = frames.commit(record);
        asked.url = url[0] == 'd' ? "https://evil.test/" : url;
        for (int n = 0; n < limits.streamsPerDocument; ++n) broker().openStream(token, asked, [] {});
    }
    ASSERT_TRUE(waitFor([&] { return servers.requests().size() == size_t(limits.streamsPerSite); }));
    asked.url = "https://bank.test/";
    broker().openStream(site("https://bank.test/"), asked, [] {});
    EXPECT_TRUE(waitFor([&] { return servers.requests().back().url == "https://bank.test/"; }));
    *over = true;
}

TEST(StreamLimitsTest, NoSiteHasThemAll) {
    const StreamLimits limits;
    EXPECT_LE(limits.socketsPerSite * 2, limits.sockets);
    EXPECT_LE(limits.streamsPerSite * 2, limits.streams);
}

TEST_F(StreamBrokerTest, ASystemWithoutRoomForAThreadFailsTheSocket) {
    limits.sockets = 1;
    whileConnecting = [] { throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again)); };
    const FrameToken token = site();
    const uint64_t id = open(token, "wss://a.test/");
    const std::vector<SocketNews> got = broker().takeSocket(token, id);
    ASSERT_EQ(got.size(), 1u);
    expectPlainFailure(got[0]);
    // It takes no place
    whileConnecting = nullptr;
    sockets.clear();
    open(token, "wss://a.test/");
    EXPECT_EQ(sockets.size(), 1u);
}

TEST_F(StreamBrokerTest, AServerThatReadsNothingEndsTheSocket) {
    limits.unsentBytes = 10;
    const FrameToken token = site();
    const uint64_t id = open(token, "wss://a.test/");
    broker().sendSocket(token, id, std::string(50, 'x'), true);   // (alone it may be larger)
    EXPECT_FALSE(sockets[0]->abandoned);
    broker().sendSocket(token, id, "y", true);
    EXPECT_TRUE(sockets[0]->abandoned);
    EXPECT_EQ(sockets[0]->sent.size(), 1u);
    const std::vector<SocketNews> got = broker().takeSocket(token, id);
    ASSERT_EQ(got.size(), 1u);
    expectPlainFailure(got[0]);
}

TEST_F(StreamBrokerTest, PacksBlockSocketsAndStreams) {
    blockedPart = "ads";
    expectRefused(site(), "wss://ads.test/");
    EXPECT_EQ(asksPack, (std::vector<std::string>{kPage + " > wss://ads.test/"}));
    EXPECT_EQ(console, (std::vector<std::string>{"1 WebSocket connection to 'wss://ads.test/' failed: "
                                                 "Blocked by a pack: wss://ads.test/"}));
    EXPECT_EQ(streamed(site(), "https://ads.test/"), "ended");
    EXPECT_TRUE(servers.requests().empty());
    // Also where a redirect leads
    servers.replies["https://a.test/r"] = redirectTo("https://a.test/ads");
    servers.replies["https://a.test/ads"] = stream();
    EXPECT_EQ(streamed(site(), "https://a.test/r"), "ended");
    EXPECT_EQ(servers.requests().size(), 1u);
}

// ---------------------------------------------------------------------------
// EventSource
// ---------------------------------------------------------------------------

TEST_F(StreamBrokerTest, AStreamIsAskedForInTheDocumentsName) {
    jar.setCookie("sid=1; Path=/; HttpOnly", "https://a.test/");
    servers.replies["https://a.test/events"] = stream({{"Set-Cookie", "seen=1; HttpOnly; Path=/"}}, {"data: 1\n\n", "data: 2\n\n"});
    StreamRequest asked;
    asked.url = "https://a.test/events";
    asked.lastEventId = "42";
    const FrameToken token = site();
    EXPECT_EQ(streamed(token, asked), "open https://a.test|data: 1\n\ndata: 2\n\nended");
    const std::vector<EventStreamWire::Request> sent = servers.requests();
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent[0].cookies, "sid=1");
    EXPECT_EQ(header(sent[0], "Accept"), "text/event-stream");
    EXPECT_EQ(header(sent[0], "Cache-Control"), "no-cache");
    EXPECT_EQ(header(sent[0], "Last-Event-ID"), "42");
    EXPECT_EQ(header(sent[0], "Origin"), "(none)");
    EXPECT_EQ(header(sent[0], "Referer"), "(none)");   // (the page may have forbidden it)
    EXPECT_FALSE(sent[0].userAgent.empty());
    EXPECT_NE(jarFor("https://a.test/").find("seen=1"), std::string::npos);
    EXPECT_EQ(cookies.readForScript(token), "");
    EXPECT_EQ(network, (std::vector<std::string>{"stream https://a.test/events 200 "}));
}

TEST_F(StreamBrokerTest, AnotherOriginMustAllowThePage) {
    const std::string origin = "https://a.test";
    const struct { Headers headers; bool credentials; bool allowed; } cases[] = {
        // Without credentials: the wildcard or the origin itself
        {{{"Access-Control-Allow-Origin", "*"}}, false, true},
        {{{"Access-Control-Allow-Origin", origin}}, false, true},
        {{}, false, false},
        {{{"Access-Control-Allow-Origin", "https://other.test"}}, false, false},
        {{{"Access-Control-Allow-Origin", "https://A.test"}}, false, false},
        {{{"Access-Control-Allow-Origin", origin}, {"Access-Control-Allow-Origin", origin}}, false, false},
        {{{"Access-Control-Allow-Origin", origin + ", https://other.test"}}, false, false},
        // With credentials: the origin itself and Access-Control-Allow-Credentials: true
        {{{"Access-Control-Allow-Origin", origin}, {"Access-Control-Allow-Credentials", "true"}}, true, true},
        {{{"Access-Control-Allow-Origin", "*"}, {"Access-Control-Allow-Credentials", "true"}}, true, false},
        {{{"Access-Control-Allow-Origin", origin}}, true, false},
        {{{"Access-Control-Allow-Origin", origin}, {"Access-Control-Allow-Credentials", "True"}}, true, false},
    };
    jar.setCookie("sid=1; Path=/; SameSite=None; Secure", "https://b.test/");
    for (size_t i = 0; i < std::size(cases); ++i) {
        SCOPED_TRACE(i);
        servers.replies["https://b.test/events"] = stream(cases[i].headers, {"data: secret\n\n"});
        StreamRequest asked;
        asked.url = "https://b.test/events";
        asked.withCredentials = cases[i].credentials;
        asked.lastEventId = "7";
        // The page cannot tell a refusal from a server that did not answer
        EXPECT_EQ(streamed(site(), asked), cases[i].allowed ? "open https://b.test|data: secret\n\nended" : "ended");
        const EventStreamWire::Request sent = servers.requests().back();
        EXPECT_EQ(header(sent, "Origin"), origin);
        EXPECT_EQ(header(sent, "Referer"), "(none)");
        EXPECT_EQ(sent.cookies, cases[i].credentials ? "sid=1" : "");
    }
    // The browser's own headers ask for no preflight
    EXPECT_EQ(otherRequests.load(), 0);
}

TEST_F(StreamBrokerTest, OnlyAnEventStreamIsPassedOn) {
    const struct { int status; const char* type; bool passes; } cases[] = {
        {204, "text/event-stream", false}, {404, "text/event-stream", false}, {500, "text/event-stream", false},
        {200, "text/plain", false},        {200, "application/json", false},  {200, "", false},
        {200, "text/event-streams", false}, {200, "  Text/Event-Stream ;charset=UTF-8", true},
        {200, "text/event-stream; charset=utf-8", true},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(std::to_string(c.status) + " " + c.type);
        FakeServers::Reply reply;
        reply.answer.status = c.status;
        if (*c.type) reply.answer.headers = {{"Content-Type", c.type}};
        reply.body = {"secret"};
        servers.replies["https://a.test/x"] = reply;
        servers.piecesRead = 0;
        console.clear();
        EXPECT_EQ(streamed(site(), "https://a.test/x"), c.passes ? "open https://a.test|secretended" : "refused");
        EXPECT_EQ(servers.piecesRead.load(), c.passes ? 1 : 0);
        EXPECT_EQ(console.size(), c.passes ? 0u : 1u);
    }
    // Of another origin's answer the page learns that much only when it may read it
    FakeServers::Reply foreign;
    foreign.answer.status = 404;
    servers.replies["https://b.test/x"] = foreign;
    EXPECT_EQ(streamed(site(), "https://b.test/x"), "ended");
    foreign.answer.headers = {{"Access-Control-Allow-Origin", "*"}};
    servers.replies["https://b.test/x"] = foreign;
    EXPECT_EQ(streamed(site(), "https://b.test/x"), "refused");
}

TEST_F(StreamBrokerTest, EachRedirectIsJudged) {
    const Headers all{{"Access-Control-Allow-Origin", "*"}};
    jar.setCookie("sid=1; Path=/; SameSite=None; Secure", "https://b.test/");
    jar.setCookie("own=1; Path=/", "https://a.test/");
    servers.replies["https://a.test/r"] = redirectTo("https://b.test/hop");
    servers.replies["https://b.test/hop"] = redirectTo("https://c.test/end", all);
    servers.replies["https://c.test/end"] = stream({{"Access-Control-Allow-Origin", "null"}});
    EXPECT_EQ(streamed(site(), "https://a.test/r"), "open https://c.test|data: x\n\nended");
    std::vector<EventStreamWire::Request> sent = servers.requests();
    ASSERT_EQ(sent.size(), 3u);
    EXPECT_EQ(header(sent[0], "Origin"), "(none)");
    EXPECT_EQ(sent[0].cookies, "own=1");
    EXPECT_EQ(header(sent[1], "Origin"), "https://a.test");
    EXPECT_EQ(sent[1].cookies, "");
    // One other origin may not make the page speak to a second
    EXPECT_EQ(header(sent[2], "Origin"), "null");

    servers.replies["https://c.test/end"] = stream({{"Access-Control-Allow-Origin", "https://a.test"}});
    EXPECT_EQ(streamed(site(), "https://a.test/r"), "ended");
    // A hop that does not allow the page ends it there
    servers.asked.clear();
    servers.replies["https://b.test/hop"] = redirectTo("https://a.test/events");
    servers.replies["https://a.test/events"] = stream();
    EXPECT_EQ(streamed(site(), "https://a.test/r"), "ended");
    EXPECT_EQ(servers.requests().size(), 2u);

    for (const char* to : {"http://a.test/events", "https://user:pw@b.test/x", "file:///etc/passwd", "data:text/event-stream,x",
                           "zepra://settings", "wss://a.test/"}) {
        SCOPED_TRACE(to);
        servers.asked.clear();
        servers.replies["https://a.test/r"] = redirectTo(to);
        servers.replies["https://b.test/x"] = stream(all);
        servers.replies["http://a.test/events"] = stream();
        EXPECT_EQ(streamed(site(), "https://a.test/r"), "ended");
        EXPECT_EQ(servers.requests().size(), 1u);
    }
}

TEST_F(StreamBrokerTest, StreamsThatMayNotBeAskedFor) {
    servers.replies["http://b.test/"] = stream({{"Access-Control-Allow-Origin", "*"}});
    for (const char* url : {"http://b.test/", "file:///etc/passwd", "data:text/event-stream,data:%20x%0A%0A", "wss://a.test/",
                            "zepra://settings", "https://a.test:80:90/", "blob:https://a.test/1"}) {
        SCOPED_TRACE(url);
        EXPECT_EQ(streamed(site(), url), "ended");
    }
    EXPECT_TRUE(servers.requests().empty());
    EXPECT_EQ(otherRequests.load(), 0);
    EXPECT_EQ(network.size(), 7u);
    // The same insecure stream of an insecure page
    EXPECT_EQ(streamed(site("http://a.test/"), "http://b.test/"), "open http://b.test|data: x\n\nended");
    // An opaque origin is nobody's own, not even its URL's
    servers.replies["https://a.test/events"] = stream();
    EXPECT_EQ(streamed(site(kPage, true), "https://a.test/events"), "ended");
    EXPECT_EQ(header(servers.requests().back(), "Origin"), "null");
}

TEST_F(StreamBrokerTest, AStreamsNumberIsNothingWithoutItsToken) {
    FakeServers::Reply reply = stream();
    reply.stays = true;
    servers.replies["https://a.test/events"] = reply;
    const FrameToken mine = site(), other = site("https://b.test/");
    StreamRequest asked;
    asked.url = "https://a.test/events";
    std::atomic<int> told{0};
    const uint64_t id = broker().openStream(mine, asked, [&told] { ++told; });
    ASSERT_TRUE(waitFor([&] { return servers.piecesRead.load() == 1; }));
    EXPECT_EQ(broker().openStream(FrameToken(), asked, [] {}), 0u);
    for (const FrameToken token : {other, FrameToken(), FrameToken::fromValue(mine.value() + 1)}) {
        EXPECT_TRUE(broker().takeStream(token, id).empty());
        broker().giveUpStream(token, id);
    }
    std::string got;
    ASSERT_TRUE(waitFor([&] {
        for (const StreamNews& item : broker().takeStream(mine, id)) got += item.origin + item.bytes;
        return got.size() > 20;
    }));
    EXPECT_EQ(got, "https://a.testdata: x\n\n");
    EXPECT_GE(told.load(), 1);
}

TEST_F(StreamBrokerTest, AStreamEndsWithItsDocument) {
    FakeServers::Reply reply = stream({{"Set-Cookie", "late=1; Path=/"}});
    reply.stays = true;
    servers.replies["https://a.test/events"] = reply;
    const FrameToken token = site();
    // It goes while the server answers
    servers.whileAnswering = [&] { frames.revoke(token); };
    std::atomic<int> told{0};
    StreamRequest asked;
    asked.url = "https://a.test/events";
    const uint64_t id = broker().openStream(token, asked, [&told] { ++told; });
    ASSERT_TRUE(waitFor([&] { return !frames.lookup(token); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_TRUE(broker().takeStream(token, id).empty());
    EXPECT_EQ(told.load(), 0);
    EXPECT_EQ(servers.piecesRead.load(), 0);
    EXPECT_EQ(jarFor("https://a.test/"), "");
    EXPECT_EQ(broker().openStream(token, asked, [] {}), 0u);
}

TEST_F(StreamBrokerTest, StreamsAreLimitedAndTriedAgain) {
    limits.streamsPerDocument = 1;
    limits.streams = 2;
    FakeServers::Reply reply = stream();
    reply.stays = true;
    for (const char* url : {"https://a.test/1", "https://b.test/1"}) servers.replies[url] = reply;
    servers.replies["https://a.test/2"] = stream();
    const FrameToken one = site(), two = site("https://b.test/"), three = site("https://c.test/");
    StreamRequest asked;
    asked.url = "https://a.test/1";
    const uint64_t id = broker().openStream(one, asked, [] {});
    EXPECT_EQ(streamed(one, "https://a.test/2"), "ended");   // not "refused": that would be for good
    asked.url = "https://b.test/1";
    broker().openStream(two, asked, [] {});
    EXPECT_EQ(streamed(three, "https://c.test/"), "ended");
    ASSERT_TRUE(waitFor([&] { return servers.requests().size() == 2; }));
    broker().giveUpStream(one, id);
    ASSERT_TRUE(waitFor([&] { return streamed(one, "https://a.test/2") != "ended"; }));
}

TEST_F(StreamBrokerTest, ASiteHasAShareOfTheStreams) {
    limits.streamsPerSite = 1;
    FakeServers::Reply reply = stream();
    reply.stays = true;
    servers.replies["https://a.test/1"] = reply;
    servers.replies["https://a.test/2"] = servers.replies["https://b.test/2"] = stream();
    StreamRequest asked;
    asked.url = "https://a.test/1";
    const FrameToken one = site();
    const uint64_t id = broker().openStream(one, asked, [] {});
    EXPECT_EQ(streamed(site("https://a.test/other"), "https://a.test/2"), "ended");
    EXPECT_EQ(streamed(site("https://b.test/"), "https://b.test/2"), "open https://b.test|data: x\n\nended");
    broker().giveUpStream(one, id);
    ASSERT_TRUE(waitFor([&] { return streamed(one, "https://a.test/2") != "ended"; }));
}

TEST_F(StreamBrokerTest, AFailureOnAStreamsThreadEndsOnlyTheStream) {
    limits.streams = 1;
    servers.replies["https://a.test/events"] = stream();
    servers.readsFail = true;
    EXPECT_EQ(streamed(site(), "https://a.test/events"), "open https://a.test|ended");
    servers.readsFail = false;
    ASSERT_TRUE(waitFor([&] { return streamed(site(), "https://a.test/events") == "open https://a.test|data: x\n\nended"; }));
}

TEST_F(StreamBrokerTest, AServerWaitsForAPageThatDoesNotRead) {
    limits.unreadStreamBytes = 1000;
    const std::vector<std::string> pieces(100, std::string(300, 'x'));
    servers.replies["https://a.test/events"] = stream({}, pieces);
    const FrameToken token = site();
    StreamRequest asked;
    asked.url = "https://a.test/events";
    const uint64_t id = broker().openStream(token, asked, [] {});
    ASSERT_TRUE(waitFor([&] { return servers.piecesRead.load() >= 4; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(servers.piecesRead.load(), 4);
    EXPECT_EQ(drain(token, id), "open https://a.test|" + std::string(30000, 'x') + "ended");
}

TEST_F(StreamBrokerTest, AStreamsHostThatWantsHttpsGetsIt) {
    Zepra::Networking::getHstsStore().noteHeader("strict.test", "max-age=1000", static_cast<int64_t>(std::time(nullptr)));
    servers.replies["https://strict.test/x"] = stream({{"Access-Control-Allow-Origin", "*"}});
    EXPECT_EQ(streamed(site("http://a.test/"), "http://strict.test/x"), "open https://strict.test|data: x\n\nended");
}

// ---------------------------------------------------------------------------
// Pages
// ---------------------------------------------------------------------------

namespace {

using namespace LoopbackServer;

/// The broker over the real wires
struct Browser {
    FrameRegistry frames;
    Zepra::Networking::CookieManager jar;
    CookieBroker cookies{frames, jar};
    NetBroker net{frames, [](const TransportRequest&) { return TransportResponse(); }};
    std::vector<std::string> console;
    std::unique_ptr<StreamBroker> streams;

    Browser() {
        StreamWiring wiring;
        wiring.report = [this](const FrameRecord&, const std::string& text) { console.push_back(text); };
        streams = std::make_unique<StreamBroker>(frames, cookies, net, std::move(wiring));
    }
};

struct Page {
    Browser& browser;
    FrameToken token;
    std::map<std::string, std::string> files;   // URL -> worker script
    std::unique_ptr<DOMDocument> doc;
    std::unique_ptr<ScriptContext> script;

    Page(Browser& in, const std::string& url) : browser(in) {
        HTMLParser parser;
        doc = parser.parse("<html><head></head><body></body></html>");
        script = std::make_unique<ScriptContext>();
        script->initialize(doc.get());
        script->setPageUrl(url);
        script->setScriptFetcher([this](const std::string& scriptUrl, ScriptFetchDone done) {
            ScriptFetchResult result;
            result.ok = files.count(scriptUrl) > 0;
            if (result.ok) result.body = files[scriptUrl];
            done(std::move(result));
        });
        token = browser.frames.commit(FrameRecord::forDocument(1, 1, url, false, url));
        setWebSocketHost(*script, browser.streams->socketsOf(token));
        setEventStreamHost(*script, browser.streams->streamsOf(token));
        eval("var log = [];"
             "function watch(x) {"
             "  x.onopen = function () { log.push('open'); };"
             "  x.onmessage = function (e) { log.push('message ' + e.data + (e.lastEventId ? ' id=' + e.lastEventId : '')); };"
             "  x.onerror = function () { log.push('error ' + x.readyState); };"
             "  x.onclose = function (e) { log.push('close ' + e.code + ' [' + e.reason + '] ' + e.wasClean); };"
             "  return x;"
             "}"
             "function take() { var out = log.join('|'); log = []; return out; }");
    }

    std::string eval(const std::string& code) {
        ScriptResult r = script->evaluate(code, "test.js");
        EXPECT_TRUE(r.success) << r.error << "\n  in: " << code;
        return r.success ? r.value : "<error: " + r.error + ">";
    }
    bool pumpUntil(const std::string& condition) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(kPatienceMs);
        while (std::chrono::steady_clock::now() < end) {
            script->processTimers();
            if (eval(condition) == "true") return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return false;
    }
};

} // namespace

TEST(StreamBrokerPage, ASecurePageMayNotOpenAnInsecureConnection) {
    // ws: from an https: page is refused unless it leads to this machine
    Browser browser;
    Page page(browser, "https://example.test/app/index.html");
    page.eval("var ws = watch(new WebSocket('ws://example.test/chat'));");
    ASSERT_TRUE(page.pumpUntil("log.length >= 2"));
    EXPECT_EQ(page.eval("take()"), "error 3|close 1006 [] false");
    ASSERT_EQ(browser.console.size(), 1u);
    EXPECT_NE(browser.console[0].find("WebSocket connection to 'ws://example.test/chat' failed: Mixed content"), std::string::npos);

    Server server(echo);
    page.eval("var local = watch(new WebSocket('" + server.url() + "'));");
    ASSERT_TRUE(page.pumpUntil("log.length >= 1"));
    EXPECT_EQ(page.eval("take()"), "open");
    page.eval("local.close()");
    ASSERT_TRUE(page.pumpUntil("log.length >= 1"));
    EXPECT_EQ(page.eval("take()"), "close 1005 [] true");
}

TEST(StreamBrokerPage, SocketsOfAPageAndItsWorker) {
    std::vector<std::string> heads;
    Server server([&heads](Peer& peer) {
        heads.push_back(peer.header("Origin") + " " + peer.header("Cookie"));
        echo(peer);
    }, 2);
    Browser browser;
    browser.jar.setCookie("sid=1; HttpOnly", server.origin() + "/");
    Page page(browser, server.origin() + "/index.html");
    page.eval("var big = new Array(3 * 1024 * 1024 + 1).join('b');"
              "var ws = new WebSocket('" + server.url("/chat") + "');"
              "ws.onopen = function () { ws.send(big); log.push(ws.bufferedAmount === big.length); };"
              "ws.onmessage = function (e) { log.push(e.data === big, ws.bufferedAmount); ws.close(4001, 'enough'); };"
              "ws.onclose = function (e) { log.push(e.code, e.reason, e.wasClean); };");
    ASSERT_TRUE(page.pumpUntil("log.length >= 6"));
    EXPECT_EQ(page.eval("take()"), "true|true|0|4001|enough|true");
    page.files[server.origin() + "/w.js"] =
        "var ws = new WebSocket('" + server.url("/worker") + "');"
        "ws.onopen = function () { ws.send('hi'); };"
        "ws.onmessage = function (e) { postMessage(e.data); ws.close(); };";
    page.eval("var w = new Worker('/w.js'); w.onmessage = function (e) { log.push(e.data); };");
    ASSERT_TRUE(page.pumpUntil("log.length >= 1"));
    EXPECT_EQ(page.eval("take()"), "hi");
    server.join();
    EXPECT_EQ(heads, (std::vector<std::string>(2, server.origin() + " sid=1")));
}

TEST(StreamBrokerPage, ADocumentThatIsGoneTellsItsServer) {
    std::string closeSeen = "none";
    Server server([&closeSeen](Peer& peer) {
        peer.accept();
        const Frame frame = peer.readFrame();
        if (frame.ok && frame.opcode == kOpClose) closeSeen = describeClose(frame.payload);
    });
    Browser browser;
    Page page(browser, server.origin() + "/");
    page.eval("var ws = watch(new WebSocket('" + server.url() + "'));");
    ASSERT_TRUE(page.pumpUntil("log.length >= 1"));
    browser.frames.revoke(page.token);   // (the page's script is still there)
    server.join();
    EXPECT_EQ(closeSeen, "1001 ");
    page.eval("ws.send('late'); new WebSocket('" + server.url() + "');");
    page.script->processTimers();
    EXPECT_EQ(page.eval("take()"), "open");
}

TEST(StreamBrokerPage, AStreamReconnectsWithItsLastId) {
    std::vector<std::string> ids;
    Server server([&ids](Peer& peer) {
        ids.push_back(peer.header("Last-Event-ID"));
        if (ids.size() == 3) {
            peer.sendRaw("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
            return;
        }
        peer.sendRaw("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n");
        const std::string events = "retry: 5\nid: " + std::to_string(ids.size()) + "\ndata: x\n\n";
        char size[32];
        std::snprintf(size, sizeof(size), "%zx\r\n", events.size());
        peer.sendRaw(size + events + "\r\n0\r\n\r\n");
    }, 3);
    Browser browser;
    Page page(browser, server.origin() + "/");
    page.eval("var es = watch(new EventSource('/events'));");
    ASSERT_TRUE(page.pumpUntil("log.length >= 7"));
    EXPECT_EQ(page.eval("take()"), "open|message x id=1|error 0|open|message x id=2|error 0|error 2");
    server.join();
    EXPECT_EQ(ids, (std::vector<std::string>{"", "1", "2"}));
}

TEST(StreamBrokerPage, AnotherOriginsStreamNeedsPermission) {
    std::string seen;
    Server server([&seen](Peer& peer) {
        seen = peer.head;
        // No Access-Control-Allow-Origin
        peer.sendRaw("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nContent-Length: 14\r\n\r\ndata: secret\n\n");
    });
    Browser browser;
    Page page(browser, "http://page.test/index.html");
    page.eval("var es = watch(new EventSource('" + server.origin() + "/stream'));");
    ASSERT_TRUE(page.pumpUntil("log.length >= 1"));
    EXPECT_EQ(page.eval("es.close(); take()"), "error 0");
    server.join();
    EXPECT_NE(seen.find("\r\nOrigin: http://page.test\r\n"), std::string::npos) << seen;
    EXPECT_EQ(seen.find("\r\nCookie:"), std::string::npos) << seen;
}
