// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * webcore_websocket_tests.cpp - WebSocket (scripting/websocket_connection.cpp,
 * scripting/websocket_bindings.cpp): the pieces of the protocol on their
 * own, a connection against a server on the loopback interface (handshake,
 * masking, fragments, ping/pong, the closing handshake), then the script
 * interface in a page and in a worker against the same kind of server.
 * Nothing leaves this machine: connections to other hosts are refused by
 * the test's WebSocketHost before any network is used. The browser's own is
 * tested in stream_broker_tests.cpp.
 */

#include <gtest/gtest.h>

#include "browser/dom.hpp"
#include "html/html_parser.hpp"
#include "scripting/page_url.hpp"
#include "scripting/script_context.hpp"
#include "scripting/websocket_bindings.hpp"
#include "scripting/websocket_connection.hpp"

#include "loopback_server.hpp"
#include "tls_loopback.hpp"

#include <atomic>
#include <chrono>
#include <ctime>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

// Viewport size the layout engine reads (zepra_browser.cpp defines these)
int g_width = 1280;
int g_height = 800;

using namespace Zepra::WebCore;
using namespace LoopbackServer;

namespace {

/// A connection without script: its events as they come
struct Client {
    struct Signal {
        std::mutex mutex;
        std::condition_variable news;
        int count = 0;
    };
    std::shared_ptr<Signal> signal = std::make_shared<Signal>();
    std::shared_ptr<WebSocketConnection> connection;
    std::vector<WebSocketEvent> events;

    explicit Client(WebSocketRequest request) {
        connection = WebSocketConnection::start(std::move(request), [signal = signal] {
            std::lock_guard<std::mutex> lock(signal->mutex);
            ++signal->count;
            signal->news.notify_all();
        });
    }

    /// Collects events until `condition` holds
    bool waitFor(const std::function<bool()>& condition, int timeoutMs = kPatienceMs) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        for (;;) {
            for (WebSocketEvent& event : connection->takeEvents()) events.push_back(std::move(event));
            if (condition()) return true;
            if (std::chrono::steady_clock::now() >= end) return false;
            std::unique_lock<std::mutex> lock(signal->mutex);
            signal->news.wait_for(lock, std::chrono::milliseconds(20));
        }
    }
    bool waitForCount(size_t count) {
        return waitFor([&] { return events.size() >= count; });
    }
    bool waitClosed() {
        return waitFor([&] { return !events.empty() && events.back().kind == WebSocketEvent::Kind::Closed; });
    }
};

WebSocketRequest requestFor(const Server& server, const std::string& path = "/") {
    WebSocketRequest request;
    request.url = server.url(path);
    request.origin = "https://example.test";
    return request;
}

struct Page {
    // (what the hosts below use comes first: the page gives its connections up when it goes)
    std::vector<std::string> console;
    std::vector<std::string> cookiesStored;
    std::map<std::string, std::string> files;   // path -> worker script body (missing: 404)
    uint64_t lastConnection = 0;
    std::map<uint64_t, std::shared_ptr<WebSocketConnection>> connections;
    std::map<uint64_t, size_t> given;           // bytes sent that the page still counts
    std::unique_ptr<DOMDocument> doc;
    std::unique_ptr<ScriptContext> script;

    explicit Page(const std::string& url = "https://example.test/app/index.html") {
        HTMLParser parser;
        doc = parser.parse("<html><head></head><body></body></html>");
        script = std::make_unique<ScriptContext>();
        script->setConsoleHandler([this](const std::string& level, const std::string& message) {
            console.push_back(level + ": " + message);
        });
        script->initialize(doc.get());
        script->setPageUrl(url);
        // Answers at once, on the calling thread
        script->setScriptFetcher([this](const std::string& scriptUrl, ScriptFetchDone done) {
            const std::string prefix = "https://example.test";
            ScriptFetchResult result;
            auto file = scriptUrl.compare(0, prefix.size(), prefix) == 0 ? files.find(scriptUrl.substr(prefix.size()))
                                                                       : files.end();
            result.ok = file != files.end();
            if (result.ok) result.body = file->second;
            else result.error = "HTTP 404";
            done(std::move(result));
        });
        setWebSocketHost(*script, host(PageUrl::parse(url).origin()));
        eval("var log = [];"
             "function describe(d) {"
             "  if (typeof d === 'string') return d;"
             "  if (d instanceof ArrayBuffer) {"
             "    var bytes = new Uint8Array(d), out = [];"
             "    for (var i = 0; i < bytes.length; i++) out.push(bytes[i]);"
             "    return '[' + out.join(',') + ']';"
             "  }"
             "  if (typeof Blob === 'function' && d instanceof Blob) return 'blob ' + d.size;"
             "  return String(d);"
             "}"
             "function watch(ws) {"
             "  ws.onopen = function (e) { log.push('open ' + ws.readyState + ' ' + (e instanceof Event)); };"
             "  ws.onmessage = function (e) { log.push('message ' + describe(e.data)); };"
             "  ws.onerror = function (e) { log.push('error ' + ws.readyState); };"
             "  ws.onclose = function (e) { log.push('close ' + e.code + ' [' + e.reason + '] ' + e.wasClean); };"
             "  return ws;"
             "}"
             "function take() { var out = log.join('|'); log = []; return out; }"
             "function err(f) { try { f(); return 'none'; } catch (e) { return e.name; } }");
    }

    /// Connects to this machine only, with cookies that come from and go to the test
    WebSocketHost host(const std::string& origin) {
        WebSocketHost out;
        out.open = [this, origin](const std::string& target, const std::vector<std::string>& protocols,
                                  std::function<void()> news) -> uint64_t {
            if (PageUrl::parse(target).hostname != "127.0.0.1") return 0;
            WebSocketRequest request;
            request.url = target;
            request.protocols = protocols;
            request.origin = origin;
            request.cookies = "sid=abc";
            request.userAgent = "ZepraTest/1.0";
            const uint64_t id = ++lastConnection;
            connections[id] = WebSocketConnection::start(std::move(request), std::move(news));
            return id;
        };
        out.take = [this](uint64_t id) {
            std::vector<SocketNews> news;
            WebSocketConnection& connection = *connections.at(id);
            for (WebSocketEvent& event : connection.takeEvents()) {
                using In = WebSocketEvent::Kind;
                using Out = SocketNews::Kind;
                SocketNews item;
                item.kind = event.kind == In::Open ? Out::Open : event.kind == In::Text ? Out::Text
                          : event.kind == In::Binary ? Out::Binary : event.kind == In::Closing ? Out::Closing : Out::Closed;
                cookiesStored.insert(cookiesStored.end(), event.setCookies.begin(), event.setCookies.end());
                if (event.failed) console.push_back("error: failed: " + event.error);
                item.data = std::move(event.data);
                item.protocol = std::move(event.protocol);
                item.code = event.code;
                item.wasClean = event.wasClean;
                item.failed = event.failed;
                news.push_back(std::move(item));
            }
            const size_t unsent = connection.bufferedAmount();
            if (unsent < given[id]) {
                SocketNews written;
                written.kind = SocketNews::Kind::Written;
                written.bytes = given[id] - unsent;
                given[id] = unsent;
                news.insert(news.begin(), std::move(written));
            }
            return news;
        };
        out.send = [this](uint64_t id, std::string bytes, bool binary) {
            given[id] += bytes.size();
            connections.at(id)->send(std::move(bytes), binary);
        };
        out.close = [this](uint64_t id, int code, const std::string& reason, bool unopened) {
            connections.at(id)->close(code, reason, unopened);
        };
        out.giveUp = [this](uint64_t id) { connections.at(id)->abandon(); };
        return out;
    }

    std::string eval(const std::string& code) {
        ScriptResult r = script->evaluate(code, "test.js");
        EXPECT_TRUE(r.success) << r.error << "\n  in: " << code;
        return r.success ? r.value : "<error: " + r.error + ">";
    }

    /// Runs the event loop until `condition` (a script expression) is true
    bool pumpUntil(const std::string& condition, int timeoutMs = kPatienceMs) {
        return pumpUntil([&] {
            ScriptResult r = script->evaluate(condition, "cond.js");
            return r.success && r.value == "true";
        }, timeoutMs);
    }

    bool pumpUntil(const std::function<bool()>& condition, int timeoutMs = kPatienceMs) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < end) {
            script->processTimers();
            if (condition()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return false;
    }

    /// Runs the event loop for `ms` milliseconds
    void pumpFor(int ms) {
        pumpUntil([] { return false; }, ms);
    }

    bool consoleHas(const std::string& text) const {
        for (const auto& line : console) {
            if (line.find(text) != std::string::npos) return true;
        }
        return false;
    }
};

bool contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

} // namespace

// ---------------------------------------------------------------------------
// Pieces of the protocol
// ---------------------------------------------------------------------------

TEST(WebSocketProtocol, AcceptValueOfTheRfcExample) {
    // RFC 6455 section 1.3
    EXPECT_EQ(WebSocketConnection::acceptFor("dGhlIHNhbXBsZSBub25jZQ=="), "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
}

TEST(WebSocketProtocol, Utf8Check) {
    EXPECT_TRUE(WebSocketConnection::isValidUtf8(""));
    EXPECT_TRUE(WebSocketConnection::isValidUtf8("plain"));
    EXPECT_TRUE(WebSocketConnection::isValidUtf8("\xC3\xA9"));               // U+00E9
    EXPECT_TRUE(WebSocketConnection::isValidUtf8("\xE2\x82\xAC"));           // U+20AC
    EXPECT_TRUE(WebSocketConnection::isValidUtf8("\xF0\x9F\x98\x80"));       // U+1F600
    EXPECT_TRUE(WebSocketConnection::isValidUtf8("\xF4\x8F\xBF\xBF"));       // U+10FFFF
    EXPECT_FALSE(WebSocketConnection::isValidUtf8("\x80"));                  // a continuation byte alone
    EXPECT_FALSE(WebSocketConnection::isValidUtf8("\xC3"));                  // cut short
    EXPECT_FALSE(WebSocketConnection::isValidUtf8("\xC0\xAF"));              // overlong
    EXPECT_FALSE(WebSocketConnection::isValidUtf8("\xE0\x80\xAF"));          // overlong
    EXPECT_FALSE(WebSocketConnection::isValidUtf8("\xED\xA0\x80"));          // a surrogate
    EXPECT_FALSE(WebSocketConnection::isValidUtf8("\xF4\x90\x80\x80"));      // above U+10FFFF
    EXPECT_FALSE(WebSocketConnection::isValidUtf8("\xFF"));
}

TEST(WebSocketProtocol, CloseCodesAPeerMaySend) {
    for (int code : {1000, 1001, 1002, 1003, 1007, 1008, 1009, 1010, 1011, 1012, 1013, 1014, 3000, 4000, 4999}) {
        EXPECT_TRUE(WebSocketConnection::isValidCloseCode(code)) << code;
    }
    for (int code : {0, 999, 1004, 1005, 1006, 1015, 1016, 2000, 2999, 5000, 65535}) {
        EXPECT_FALSE(WebSocketConnection::isValidCloseCode(code)) << code;
    }
}

// ---------------------------------------------------------------------------
// A connection against a server on this machine
// ---------------------------------------------------------------------------

TEST(WebSocketConnectionTest, HandshakeFragmentsPingAndClosingHandshake) {
    std::string head;
    std::vector<std::string> frames;   // what the client sent
    bool allMasked = true;
    Server server([&](Peer& peer) {
        head = peer.head;
        peer.accept();
        peer.sendFrame(kOpText, "Hel", false);
        peer.sendFrame(kOpPing, "p");                   // a control frame inside a fragmented message
        peer.sendFrame(kOpContinuation, "lo", true);
        peer.sendFrame(kOpBinary, std::string("\x00\xFF", 2));
        for (;;) {
            Frame frame = peer.readFrame();
            if (!frame.ok) return;
            allMasked = allMasked && frame.masked;
            if (frame.opcode == kOpClose) {
                frames.push_back("close " + describeClose(frame.payload));
                peer.sendFrame(kOpClose, frame.payload);
                return;
            }
            frames.push_back((frame.opcode == kOpPong ? "pong " : frame.opcode == kOpText ? "text " : "other ") +
                             frame.payload);
        }
    });
    WebSocketRequest request = requestFor(server, "/path?q=1");
    request.cookies = "a=b";
    request.userAgent = "ZepraTest/1.0";
    Client client(request);
    ASSERT_TRUE(client.waitForCount(3));
    EXPECT_EQ(client.events[0].kind, WebSocketEvent::Kind::Open);
    EXPECT_EQ(client.events[0].protocol, "");
    EXPECT_EQ(client.events[1].kind, WebSocketEvent::Kind::Text);
    EXPECT_EQ(client.events[1].data, "Hello");
    EXPECT_EQ(client.events[2].kind, WebSocketEvent::Kind::Binary);
    EXPECT_EQ(client.events[2].data, std::string("\x00\xFF", 2));

    client.connection->send("hi", false);
    client.connection->close(1000, "done");
    client.connection->send("too late", false);   // dropped: nothing follows close()
    ASSERT_TRUE(client.waitClosed());
    ASSERT_EQ(client.events.size(), 4u);
    EXPECT_EQ(client.events[3].code, 1000);
    EXPECT_EQ(client.events[3].data, "done");
    EXPECT_TRUE(client.events[3].wasClean);
    EXPECT_FALSE(client.events[3].failed);
    EXPECT_EQ(client.connection->bufferedAmount(), 0u);

    server.join();
    EXPECT_TRUE(contains(head, "GET /path?q=1 HTTP/1.1\r\n")) << head;
    EXPECT_TRUE(contains(head, "\r\nHost: 127.0.0.1:" + std::to_string(server.port()) + "\r\n")) << head;
    EXPECT_TRUE(contains(head, "\r\nUpgrade: websocket\r\n")) << head;
    EXPECT_TRUE(contains(head, "\r\nConnection: Upgrade\r\n")) << head;
    EXPECT_TRUE(contains(head, "\r\nSec-WebSocket-Version: 13\r\n")) << head;
    EXPECT_TRUE(contains(head, "\r\nOrigin: https://example.test\r\n")) << head;
    EXPECT_TRUE(contains(head, "\r\nCookie: a=b\r\n")) << head;
    EXPECT_TRUE(contains(head, "\r\nUser-Agent: ZepraTest/1.0\r\n")) << head;
    EXPECT_FALSE(contains(head, "Sec-WebSocket-Protocol")) << head;
    EXPECT_FALSE(contains(head, "Sec-WebSocket-Extensions")) << head;
    EXPECT_TRUE(allMasked);
    EXPECT_EQ(frames, (std::vector<std::string>{"pong p", "text hi", "close 1000 done"}));
}

TEST(WebSocketConnectionTest, LongMessagesUseTheLongLengthForms) {
    Server server(echo);
    Client client(requestFor(server));
    ASSERT_TRUE(client.waitForCount(1));
    const std::string medium(300, 'm');           // a 16-bit length
    std::string large(70000, '\0');               // a 64-bit length
    for (size_t i = 0; i < large.size(); ++i) large[i] = static_cast<char>(i * 31);
    client.connection->send(medium, false);
    client.connection->send(large, true);
    ASSERT_TRUE(client.waitForCount(3));
    EXPECT_EQ(client.events[1].kind, WebSocketEvent::Kind::Text);
    EXPECT_EQ(client.events[1].data, medium);
    EXPECT_EQ(client.events[2].kind, WebSocketEvent::Kind::Binary);
    EXPECT_TRUE(client.events[2].data == large);
    client.connection->close(-1, "");
    ASSERT_TRUE(client.waitClosed());
    // A Close frame without a code, answered in kind
    EXPECT_EQ(client.events.back().code, 1005);
    EXPECT_TRUE(client.events.back().wasClean);
}

TEST(WebSocketConnectionTest, SubprotocolsAndCookiesOfTheHandshake) {
    std::string offered;
    Server server([&](Peer& peer) {
        offered = peer.header("Sec-WebSocket-Protocol");
        peer.accept("Sec-WebSocket-Protocol: superchat\r\nSet-Cookie: a=1; Path=/\r\nSet-Cookie: b=2\r\n");
        peer.readFrame();   // until the client leaves
    });
    WebSocketRequest request = requestFor(server);
    request.protocols = {"chat", "superchat"};
    Client client(request);
    ASSERT_TRUE(client.waitForCount(1));
    ASSERT_EQ(client.events[0].kind, WebSocketEvent::Kind::Open);
    EXPECT_EQ(client.events[0].protocol, "superchat");
    EXPECT_EQ(client.events[0].extensions, "");
    EXPECT_EQ(client.events[0].setCookies, (std::vector<std::string>{"a=1; Path=/", "b=2"}));
    client.connection->abandon();
    server.join();
    EXPECT_EQ(offered, "chat, superchat");
}

TEST(WebSocketConnectionTest, HandshakesThatMustFail) {
    const std::string okHead = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n";
    struct Case {
        const char* what;
        std::function<void(Peer&)> answer;
        std::vector<std::string> protocols;
    };
    const std::vector<Case> cases = {
        {"not 101", [](Peer& peer) { peer.sendRaw("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n"); }, {}},
        {"wrong accept", [&](Peer& peer) {
             peer.sendRaw(okHead + "Sec-WebSocket-Accept: AAAAAAAAAAAAAAAAAAAAAAAAAAA=\r\n\r\n");
         }, {}},
        {"no accept", [&](Peer& peer) { peer.sendRaw(okHead + "\r\n"); }, {}},
        {"no upgrade", [](Peer& peer) {
             peer.sendRaw("HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " +
                          WebSocketConnection::acceptFor(peer.header("Sec-WebSocket-Key")) + "\r\n\r\n");
         }, {}},
        {"a subprotocol nobody offered", [](Peer& peer) { peer.accept("Sec-WebSocket-Protocol: other\r\n"); }, {"chat"}},
        {"a subprotocol when none was offered", [](Peer& peer) { peer.accept("Sec-WebSocket-Protocol: chat\r\n"); }, {}},
        {"no subprotocol of those offered", [](Peer& peer) { peer.accept(); }, {"chat"}},
        {"an extension nobody offered", [](Peer& peer) {
             peer.accept("Sec-WebSocket-Extensions: permessage-deflate\r\n");
         }, {}},
    };
    for (const Case& test : cases) {
        SCOPED_TRACE(test.what);
        Server server([&](Peer& peer) {
            test.answer(peer);
            peer.readFrame();   // until the client hangs up
        });
        WebSocketRequest request = requestFor(server);
        request.protocols = test.protocols;
        Client client(request);
        ASSERT_TRUE(client.waitClosed());
        ASSERT_EQ(client.events.size(), 1u);   // no Open
        EXPECT_TRUE(client.events[0].failed);
        EXPECT_FALSE(client.events[0].wasClean);
        EXPECT_EQ(client.events[0].code, 1006);
        EXPECT_FALSE(client.events[0].error.empty());
    }
}

TEST(WebSocketConnectionTest, ProtocolErrorsFailTheConnectionWithTheirCode) {
    struct Case {
        const char* what;
        std::function<void(Peer&)> send;
        const char* expectedClose;
    };
    const std::vector<Case> cases = {
        {"text that is not UTF-8", [](Peer& peer) { peer.sendFrame(kOpText, "\xC3\x28"); }, "1007 "},
        {"a masked frame", [](Peer& peer) {
             peer.sendRaw(std::string("\x81\x81\x01\x02\x03\x04\x60", 7));
         }, "1002 "},
        {"a reserved bit", [](Peer& peer) { peer.sendRaw(std::string("\xC1\x01" "a", 3)); }, "1002 "},
        {"an unknown opcode", [](Peer& peer) { peer.sendFrame(0x3, "a"); }, "1002 "},
        {"a continuation of nothing", [](Peer& peer) { peer.sendFrame(kOpContinuation, "a"); }, "1002 "},
        {"a fragmented ping", [](Peer& peer) { peer.sendFrame(kOpPing, "a", false); }, "1002 "},
        {"a Close frame with a code that may not be sent", [](Peer& peer) { peer.sendClose(1005, ""); }, "1002 "},
    };
    for (const Case& test : cases) {
        SCOPED_TRACE(test.what);
        std::string closeSeen = "none";
        Server server([&](Peer& peer) {
            peer.accept();
            test.send(peer);
            Frame frame = peer.readFrame();
            if (frame.ok && frame.opcode == kOpClose) closeSeen = describeClose(frame.payload);
        });
        Client client(requestFor(server));
        ASSERT_TRUE(client.waitClosed());
        ASSERT_EQ(client.events.size(), 2u);   // Open, then Closed without a message between
        EXPECT_EQ(client.events[0].kind, WebSocketEvent::Kind::Open);
        EXPECT_TRUE(client.events[1].failed);
        EXPECT_FALSE(client.events[1].wasClean);
        EXPECT_EQ(client.events[1].code, 1006);
        server.join();
        EXPECT_EQ(closeSeen, test.expectedClose);
    }
}

TEST(WebSocketConnectionTest, ACloseThePeerNeverAnswersIsNotClean) {
    std::string closeSeen = "none";
    Server server([&](Peer& peer) {
        peer.accept();
        Frame frame = peer.readFrame();
        if (frame.ok && frame.opcode == kOpClose) closeSeen = describeClose(frame.payload);
        peer.readFrame();   // says nothing until the client hangs up
    });
    WebSocketRequest request = requestFor(server);
    request.closeTimeoutMs = 100;
    Client client(request);
    ASSERT_TRUE(client.waitForCount(1));
    client.connection->close(3001, "bye");
    ASSERT_TRUE(client.waitClosed());
    EXPECT_FALSE(client.events.back().wasClean);
    EXPECT_FALSE(client.events.back().failed);
    EXPECT_EQ(client.events.back().code, 1006);
    server.join();
    EXPECT_EQ(closeSeen, "3001 bye");
}

TEST(WebSocketConnectionTest, AbandonTellsThePeerGoingAwayAndReportsNothing) {
    std::string closeSeen = "none";
    Server server([&](Peer& peer) {
        peer.accept();
        Frame frame = peer.readFrame();
        if (frame.ok && frame.opcode == kOpClose) closeSeen = describeClose(frame.payload);
    });
    Client client(requestFor(server));
    ASSERT_TRUE(client.waitForCount(1));
    client.connection->abandon();
    server.join();
    EXPECT_EQ(closeSeen, "1001 ");
    EXPECT_TRUE(client.connection->takeEvents().empty());
}

TEST(WebSocketConnectionTest, CloseBeforeTheHandshakeEndsFailsTheConnection) {
    Server server([](Peer& peer) {
        peer.readFrame();   // never answers the handshake; returns when the client hangs up
    });
    Client client(requestFor(server));
    client.connection->close(1000, "");
    ASSERT_TRUE(client.waitClosed());
    ASSERT_EQ(client.events.size(), 1u);
    EXPECT_TRUE(client.events[0].failed);
    EXPECT_EQ(client.events[0].code, 1006);
}

TEST(WebSocketConnectionTest, AClosingHandshakeThePeerStartsIsReportedBeforeItEnds) {
    std::string reply = "none";
    Server server([&](Peer& peer) {
        peer.accept();
        peer.sendFrame(kOpText, "last");
        peer.sendClose(4001, "over");
        Frame frame = peer.readFrame();
        if (frame.ok && frame.opcode == kOpClose) reply = describeClose(frame.payload);
    });
    Client client(requestFor(server));
    ASSERT_TRUE(client.waitClosed());
    ASSERT_EQ(client.events.size(), 4u);
    EXPECT_EQ(client.events[0].kind, WebSocketEvent::Kind::Open);
    EXPECT_EQ(client.events[1].kind, WebSocketEvent::Kind::Text);
    EXPECT_EQ(client.events[2].kind, WebSocketEvent::Kind::Closing);
    EXPECT_EQ(client.events[3].kind, WebSocketEvent::Kind::Closed);
    EXPECT_EQ(client.events[3].code, 4001);
    EXPECT_EQ(client.events[3].data, "over");
    EXPECT_TRUE(client.events[3].wasClean);
    EXPECT_FALSE(client.events[3].failed);
    server.join();
    EXPECT_EQ(reply, "4001 ");
}

TEST(WebSocketConnectionTest, ACloseOfAnOwnerThatHasNotSeenItOpenFailsTheOpenConnection) {
    bool sawFrame = false;
    Server server([&](Peer& peer) {
        peer.accept();
        sawFrame = peer.readFrame().ok;   // returns when the client hangs up
    });
    Client client(requestFor(server));
    // The handshake has ended; the owner closes as if it were still connecting
    ASSERT_TRUE(client.waitForCount(1));
    ASSERT_EQ(client.events[0].kind, WebSocketEvent::Kind::Open);
    client.connection->close(1000, "", true);
    ASSERT_TRUE(client.waitClosed());
    ASSERT_EQ(client.events.size(), 2u);
    EXPECT_TRUE(client.events[1].failed);
    EXPECT_FALSE(client.events[1].wasClean);
    EXPECT_EQ(client.events[1].code, 1006);
    server.join();
    EXPECT_FALSE(sawFrame);   // no closing handshake: the connection was dropped
}

TEST(WebSocketConnectionTest, TheServerWaitsWhileNothingIsTaken) {
    // More than what may wait unread, in messages that each say their number
    constexpr size_t kMessage = 1024 * 1024;
    constexpr int kMessages = 96;
    std::atomic<int> sent{0};
    Server server([&](Peer& peer) {
        peer.accept();
        for (int i = 0; i < kMessages; ++i) {
            peer.sendFrame(kOpBinary, std::string(kMessage, static_cast<char>(i)));
            sent.store(i + 1);
        }
        peer.sendClose(1000, "all");
        peer.readFrame();
    });
    Client client(requestFor(server));
    // It stops: after what may wait and what the system's own buffers take
    int before = -1;
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(kPatienceMs);
    while ((sent.load() == 0 || sent.load() != before) && std::chrono::steady_clock::now() < end) {
        before = sent.load();
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }
    EXPECT_GE(sent.load(), 16);
    EXPECT_LT(sent.load(), kMessages);
    ASSERT_TRUE(client.waitClosed());
    ASSERT_EQ(client.events.size(), static_cast<size_t>(kMessages) + 3);   // open, closing and closed
    bool inOrder = true;
    for (int i = 0; i < kMessages; ++i) {
        const std::string& data = client.events[static_cast<size_t>(i) + 1].data;
        inOrder = inOrder && data.size() == kMessage && data.front() == static_cast<char>(i) && data.back() == data.front();
    }
    EXPECT_TRUE(inOrder);
    EXPECT_TRUE(client.events.back().wasClean);
}

namespace {

/// Whether the connection's thread is done with it soon after its owner let it go
bool threadLetsGo(Client& client, int withinMs = 2000) {
    const std::weak_ptr<WebSocketConnection> left = client.connection;
    client.connection->abandon();
    client.connection.reset();
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(withinMs);
    while (!left.expired() && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return left.expired();
}

} // namespace

TEST(WebSocketConnectionTest, ATlsHandshakeThatNeverEndsHoldsNobody) {
    Server server(neverEndingTls, 2, false);
    WebSocketRequest request = requestFor(server);
    request.url.replace(0, 2, "wss");
    {
        Client client(request);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        EXPECT_TRUE(threadLetsGo(client));
    }
    // Nor for longer than any opening handshake may take
    request.connectTimeoutMs = 300;
    Client client(request);
    ASSERT_TRUE(client.waitFor([&] { return !client.events.empty(); }, 3000));
    EXPECT_EQ(client.events[0].kind, WebSocketEvent::Kind::Closed);
    EXPECT_TRUE(client.events[0].failed);
}

TEST(WebSocketConnectionTest, TlsRecordsWithoutDataHoldNobody) {
    (void)TestCertificate::get();
    for (const bool reads : {true, false}) {
        SCOPED_TRACE(reads);
        Server server([reads](Peer& peer) {
            TlsPeer tls(peer);
            if (!tls.readHead()) return;
            tls.send("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Accept: " + WebSocketConnection::acceptFor(peer.header("Sec-WebSocket-Key")) + "\r\n\r\n");
            tls.sendKeyUpdates(reads);
        }, 1, false);
        WebSocketRequest request = requestFor(server);
        request.url = "wss://localhost:" + std::to_string(server.port()) + "/";
        Client client(request);
        ASSERT_TRUE(client.waitForCount(1));
        ASSERT_EQ(client.events[0].kind, WebSocketEvent::Kind::Open);
#ifndef _WIN32   // (whose clock() is no processor time)
        if (!reads) {
            // Once nothing more fits between the two, both sleep
            double busy = 1;
            for (int second = 0; second < kFillSeconds && busy > 0.2; ++second) {
                const std::clock_t before = std::clock();
                std::this_thread::sleep_for(std::chrono::seconds(1));
                busy = double(std::clock() - before) / CLOCKS_PER_SEC;
            }
            EXPECT_LE(busy, 0.2);
        }
#endif
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        EXPECT_TRUE(threadLetsGo(client));
    }
}

TEST(WebSocketConnectionTest, WhatAnAbandonedConnectionHadToSendIsDropped) {
    std::atomic<bool> over{false};
    Server server([&over](Peer& peer) {
        peer.accept();
        while (!over.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));   // (it reads nothing)
    });
    Client client(requestFor(server));
    for (int i = 0; i < 40; ++i) client.connection->send(std::string(1024 * 1024, 'x'), true);
    ASSERT_TRUE(client.waitForCount(1));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_GT(client.connection->bufferedAmount(), 0u);
    EXPECT_TRUE(threadLetsGo(client));
    over.store(true);
}

TEST(WebSocketConnectionTest, WhatIsSentWhileAMessageIsWrittenFollowsIt) {
    std::atomic<bool> read{false};
    std::vector<size_t> sizes;
    Server server([&](Peer& peer) {
        peer.accept();
        while (!read.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        for (int i = 0; i < 2; ++i) sizes.push_back(peer.readFrame().payload.size());
    });
    Client client(requestFor(server));
    client.connection->send(std::string(16 * 1024 * 1024, 'x'), true);
    ASSERT_TRUE(client.waitForCount(1));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));   // (the thread waits for the server now)
    client.connection->send("next", false);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    read.store(true);
    server.join();
    EXPECT_EQ(sizes, (std::vector<size_t>{16 * 1024 * 1024, 4}));
}

TEST(WebSocketConnectionTest, AFailureOnItsThreadEndsOnlyTheConnection) {
    Server server(echo);
    auto fails = std::make_shared<std::atomic<bool>>(true);
    const auto connection = WebSocketConnection::start(requestFor(server), [fails] {
        if (fails->exchange(false)) throw std::bad_alloc();
    });
    std::vector<WebSocketEvent> events;
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(kPatienceMs);
    while (events.size() < 2 && std::chrono::steady_clock::now() < end) {
        for (WebSocketEvent& event : connection->takeEvents()) events.push_back(std::move(event));
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(events[0].kind, WebSocketEvent::Kind::Open);
    EXPECT_EQ(events[1].kind, WebSocketEvent::Kind::Closed);
    EXPECT_TRUE(events[1].failed);
}

TEST(WebSocketConnectionTest, AUrlThatIsNotAWebSocketUrlFails) {
    for (const char* url : {"http://127.0.0.1/", "ws://", "not a url"}) {
        WebSocketRequest request;
        request.url = url;
        Client client(request);
        ASSERT_TRUE(client.waitClosed()) << url;
        EXPECT_TRUE(client.events[0].failed) << url;
    }
}

// ---------------------------------------------------------------------------
// The script interface
// ---------------------------------------------------------------------------

TEST(WebSocketScript, InterfaceAndConstants) {
    Page page;
    EXPECT_EQ(page.eval("typeof WebSocket + ' ' + typeof CloseEvent + ' ' + WebSocket.length"), "function function 1");
    EXPECT_EQ(page.eval("[WebSocket.CONNECTING, WebSocket.OPEN, WebSocket.CLOSING, WebSocket.CLOSED].join()"), "0,1,2,3");
    EXPECT_EQ(page.eval("var p = WebSocket.prototype; [p.CONNECTING, p.OPEN, p.CLOSING, p.CLOSED].join()"), "0,1,2,3");
    EXPECT_EQ(page.eval("WebSocket.prototype.constructor === WebSocket"), "true");
    EXPECT_EQ(page.eval("['url', 'readyState', 'bufferedAmount', 'extensions', 'protocol', 'binaryType', 'onopen',"
                        " 'onmessage', 'onerror', 'onclose', 'send', 'close', 'addEventListener']"
                        ".filter(function (n) { return !(n in WebSocket.prototype); }).join()"), "");
}

TEST(WebSocketScript, CloseEventInterface) {
    Page page;
    EXPECT_EQ(page.eval("var e = new CloseEvent('close', { wasClean: true, code: 4000, reason: 'over' });"
                        "[e.type, e.wasClean, e.code, e.reason, e instanceof CloseEvent, e instanceof Event].join()"),
              "close,true,4000,over,true,true");
    EXPECT_EQ(page.eval("var d = new CloseEvent('x'); [d.type, d.wasClean, d.code, d.reason === ''].join()"),
              "x,false,0,true");
    EXPECT_EQ(page.eval("err(function () { new CloseEvent(); })"), "TypeError");
    EXPECT_EQ(page.eval("err(function () { CloseEvent('close'); })"), "TypeError");
}

TEST(WebSocketScript, ConstructorArgumentErrors) {
    Page page;
    EXPECT_EQ(page.eval("err(function () { new WebSocket(); })"), "TypeError");
    EXPECT_EQ(page.eval("err(function () { WebSocket('ws://127.0.0.1/'); })"), "TypeError");
    EXPECT_EQ(page.eval("err(function () { new WebSocket('ftp://127.0.0.1/'); })"), "SyntaxError");
    EXPECT_EQ(page.eval("err(function () { new WebSocket('mailto:someone@example.test'); })"), "SyntaxError");
    EXPECT_EQ(page.eval("err(function () { new WebSocket('ws://127.0.0.1/chat#part'); })"), "SyntaxError");
    EXPECT_EQ(page.eval("err(function () { new WebSocket('ws://127.0.0.1/', ['chat', 'chat']); })"), "SyntaxError");
    EXPECT_EQ(page.eval("err(function () { new WebSocket('ws://127.0.0.1/', ['chat', 'CHAT']); })"), "SyntaxError");
    EXPECT_EQ(page.eval("err(function () { new WebSocket('ws://127.0.0.1/', 'two words'); })"), "SyntaxError");
    EXPECT_EQ(page.eval("err(function () { new WebSocket('ws://127.0.0.1/', ['a,b']); })"), "SyntaxError");
    EXPECT_EQ(page.eval("err(function () { new WebSocket('ws://127.0.0.1/', ''); })"), "SyntaxError");
    EXPECT_EQ(page.eval("var thrown = null; try { new WebSocket('ftp://127.0.0.1/'); } catch (e) { thrown = e; }"
                        "thrown instanceof DOMException"), "true");
    // None of them left a socket behind
    EXPECT_EQ(openWebSocketCount(*page.script), 0u);
}

TEST(WebSocketScript, UrlsAreResolvedAndHttpSchemesMapped) {
    Page page;   // at https://example.test/app/index.html; other hosts are refused before any network
    EXPECT_EQ(page.eval("new WebSocket('wss://example.test/chat?x=1').url"), "wss://example.test/chat?x=1");
    EXPECT_EQ(page.eval("new WebSocket('https://example.test/chat').url"), "wss://example.test/chat");
    EXPECT_EQ(page.eval("new WebSocket('http://example.test/chat').url"), "ws://example.test/chat");
    EXPECT_EQ(page.eval("new WebSocket('live?room=2').url"), "wss://example.test/app/live?room=2");
    EXPECT_EQ(page.eval("new WebSocket('/live').url"), "wss://example.test/live");
    EXPECT_EQ(openWebSocketCount(*page.script), 5u);
    page.pumpFor(20);
    EXPECT_EQ(openWebSocketCount(*page.script), 0u);
}

TEST(WebSocketScript, ARefusedConnectionFailsAfterTheConstructorReturned) {
    Page page;
    EXPECT_EQ(page.eval("var ws = watch(new WebSocket('wss://example.test/chat'));"
                        "ws.readyState + ' ' + ws.bufferedAmount + ' ' + ws.binaryType + ' ' + log.length"),
              "0 0 blob 0");
    ASSERT_TRUE(page.pumpUntil("log.length >= 2"));
    EXPECT_EQ(page.eval("take()"), "error 3|close 1006 [] false");
    EXPECT_EQ(page.eval("ws.readyState"), "3");
    EXPECT_TRUE(page.consoleHas("WebSocket connection to 'wss://example.test/chat' failed"));
}

TEST(WebSocketScript, WithoutAHostEveryConnectionFails) {
    Page page;
    setWebSocketHost(*page.script, WebSocketHost{});
    page.eval("var ws = watch(new WebSocket('ws://127.0.0.1:9/chat'));");
    ASSERT_TRUE(page.pumpUntil("log.length >= 2"));
    EXPECT_EQ(page.eval("take()"), "error 3|close 1006 [] false");
}

TEST(WebSocketScript, OpensExchangesMessagesAndCloses) {
    std::string head;
    std::vector<std::string> received;
    bool allMasked = true;
    Server server([&](Peer& peer) {
        head = peer.head;
        peer.accept("Sec-WebSocket-Protocol: superchat\r\nSet-Cookie: seen=1; Path=/\r\n");
        for (;;) {
            Frame frame = peer.readFrame();
            if (!frame.ok) return;
            allMasked = allMasked && frame.masked;
            if (frame.opcode == kOpClose) {
                received.push_back("close " + describeClose(frame.payload));
                peer.sendFrame(kOpClose, frame.payload);
                return;
            }
            received.push_back((frame.opcode == kOpText ? "text " : "binary ") + frame.payload);
            peer.sendFrame(frame.opcode, frame.payload);
        }
    });
    const std::string url = server.url("/chat?room=1");
    const std::string origin = "ws://127.0.0.1:" + std::to_string(server.port());
    Page page;
    page.eval("var meta = [];"
              "var ws = watch(new WebSocket('" + url + "', ['chat', 'superchat']));"
              "ws.binaryType = 'arraybuffer';"
              "ws.addEventListener('message', function (e) {"
              "  meta.push((e instanceof MessageEvent) + ' ' + e.origin + ' ' + (e.target === ws) + ' ' + e.type);"
              "});");
    EXPECT_EQ(page.eval("ws.readyState + ' ' + ws.url + ' [' + ws.protocol + ']'"), "0 " + url + " []");
    EXPECT_EQ(openWebSocketCount(*page.script), 1u);
    ASSERT_TRUE(page.pumpUntil("log.length >= 1"));
    EXPECT_EQ(page.eval("take()"), "open 1 true");
    EXPECT_EQ(page.eval("ws.protocol + '|' + ws.extensions + '|' + ws.binaryType"), "superchat||arraybuffer");
    EXPECT_EQ(page.cookiesStored, (std::vector<std::string>{"seen=1; Path=/"}));

    page.eval("ws.send('hello'); ws.send(new Uint8Array([1, 2, 3])); ws.send(new Uint8Array([9, 8, 7, 6]).buffer);"
              "ws.send(new Blob(['blob'])); ws.send(42);");
    ASSERT_TRUE(page.pumpUntil("log.length >= 5"));
    EXPECT_EQ(page.eval("take()"),
              "message hello|message [1,2,3]|message [9,8,7,6]|message [98,108,111,98]|message 42");
    EXPECT_EQ(page.eval("meta[0]"), "true " + origin + " true message");
    EXPECT_EQ(page.eval("ws.bufferedAmount"), "0");

    EXPECT_EQ(page.eval("ws.close(4000, 'bye'); ws.readyState"), "2");
    EXPECT_EQ(page.eval("log.length"), "0");   // the close event is a task of its own
    ASSERT_TRUE(page.pumpUntil("log.length >= 1"));
    EXPECT_EQ(page.eval("take()"), "close 4000 [bye] true");
    EXPECT_EQ(page.eval("ws.readyState"), "3");
    EXPECT_EQ(openWebSocketCount(*page.script), 0u);

    server.join();
    EXPECT_TRUE(contains(head, "GET /chat?room=1 HTTP/1.1\r\n")) << head;
    EXPECT_TRUE(contains(head, "\r\nOrigin: https://example.test\r\n")) << head;
    EXPECT_TRUE(contains(head, "\r\nCookie: sid=abc\r\n")) << head;
    EXPECT_TRUE(contains(head, "\r\nUser-Agent: ZepraTest/1.0\r\n")) << head;
    EXPECT_TRUE(contains(head, "\r\nSec-WebSocket-Protocol: chat, superchat\r\n")) << head;
    EXPECT_TRUE(allMasked);
    EXPECT_EQ(received, (std::vector<std::string>{"text hello", std::string("binary \x01\x02\x03"),
                                                  std::string("binary \x09\x08\x07\x06"), "binary blob", "text 42",
                                                  "close 4000 bye"}));
}

TEST(WebSocketScript, BinaryMessagesAreBlobsUnlessAskedOtherwise) {
    Server server([](Peer& peer) {
        peer.accept();
        peer.sendFrame(kOpBinary, "abc");
        Frame go = peer.readFrame();   // the page switched binaryType
        if (!go.ok) return;
        peer.sendFrame(kOpBinary, "de");
        peer.readFrame();
    });
    Page page;
    page.eval("var ws = watch(new WebSocket('" + server.url() + "'));");
    ASSERT_TRUE(page.pumpUntil("log.length >= 2"));
    EXPECT_EQ(page.eval("take()"), "open 1 true|message blob 3");
    EXPECT_EQ(page.eval("ws.binaryType = 'text'; ws.binaryType"), "blob");   // not one of the two: ignored
    EXPECT_EQ(page.eval("ws.binaryType = 'arraybuffer'; ws.binaryType"), "arraybuffer");
    page.eval("ws.send('go')");
    ASSERT_TRUE(page.pumpUntil("log.length >= 1"));
    EXPECT_EQ(page.eval("take()"), "message [100,101]");
}

TEST(WebSocketScript, SendAndCloseArgumentChecks) {
    Server server(echo);
    Page page;
    // Still connecting: the page has not run its event loop since the constructor
    page.eval("var ws = watch(new WebSocket('" + server.url() + "'));"
              "function repeat(s, n) { var out = ''; for (var i = 0; i < n; i++) out += s; return out; }");
    EXPECT_EQ(page.eval("err(function () { ws.send('early'); })"), "InvalidStateError");
    EXPECT_EQ(page.eval("err(function () { ws.send(); })"), "TypeError");
    EXPECT_EQ(page.eval("err(function () { ws.close(999); })"), "InvalidAccessError");
    EXPECT_EQ(page.eval("err(function () { ws.close(1001); })"), "InvalidAccessError");
    EXPECT_EQ(page.eval("err(function () { ws.close(2999); })"), "InvalidAccessError");
    EXPECT_EQ(page.eval("err(function () { ws.close(5000); })"), "InvalidAccessError");
    EXPECT_EQ(page.eval("err(function () { ws.close(1000, repeat('x', 124)); })"), "SyntaxError");
    EXPECT_EQ(page.eval("err(function () { ws.close(3000, repeat('\\u00e9', 62)); })"), "SyntaxError");   // 124 bytes
    EXPECT_EQ(page.eval("ws.readyState"), "0");   // none of them closed it

    ASSERT_TRUE(page.pumpUntil("log.length >= 1"));
    EXPECT_EQ(page.eval("take()"), "open 1 true");
    EXPECT_EQ(page.eval("err(function () { ws.close(4999, repeat('x', 123)); }) + ' ' + ws.readyState"), "none 2");
    EXPECT_EQ(page.eval("err(function () { ws.close(1000, 'again'); }) + ' ' + ws.readyState"), "none 2");
    ASSERT_TRUE(page.pumpUntil("log.length >= 1"));
    EXPECT_EQ(page.eval("take()"), "close 4999 [" + std::string(123, 'x') + "] true");
}

TEST(WebSocketScript, BytesGivenToAClosedSocketStayBuffered) {
    Server server(echo);
    Page page;
    page.eval("var ws = watch(new WebSocket('" + server.url() + "'));");
    ASSERT_TRUE(page.pumpUntil("log.length >= 1"));
    page.eval("ws.close()");
    EXPECT_EQ(page.eval("ws.send('abc'); ws.bufferedAmount"), "3");   // closing: counted, never sent
    ASSERT_TRUE(page.pumpUntil("log.length >= 2"));
    EXPECT_EQ(page.eval("take()"), "open 1 true|close 1005 [] true");
    EXPECT_EQ(page.eval("ws.send('\\u00e9'); ws.send(new Uint8Array(10)); ws.bufferedAmount"), "15");
    EXPECT_EQ(page.eval("ws.close(); ws.readyState"), "3");
}

TEST(WebSocketScript, TheServerClosesAfterItsMessages) {
    std::string reply = "none";
    Server server([&](Peer& peer) {
        peer.accept();
        peer.sendFrame(kOpText, "one");
        peer.sendFrame(kOpText, "two");
        peer.sendClose(1000, "done");
        Frame frame = peer.readFrame();
        if (frame.ok && frame.opcode == kOpClose) reply = describeClose(frame.payload);
    });
    Page page;
    page.eval("var ws = watch(new WebSocket('" + server.url() + "'));");
    ASSERT_TRUE(page.pumpUntil("log.length >= 4"));
    EXPECT_EQ(page.eval("take()"), "open 1 true|message one|message two|close 1000 [done] true");
    server.join();
    EXPECT_EQ(reply, "1000 ");   // the answer echoes the code
}

TEST(WebSocketScript, AServerThatIsNoWebSocketServerFailsTheConnection) {
    Server server([](Peer& peer) {
        peer.sendRaw("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
        peer.readFrame();
    });
    Page page;
    page.eval("var ws = watch(new WebSocket('" + server.url() + "'));");
    ASSERT_TRUE(page.pumpUntil("log.length >= 2"));
    EXPECT_EQ(page.eval("take()"), "error 3|close 1006 [] false");
    EXPECT_TRUE(page.consoleHas("failed"));
    EXPECT_EQ(openWebSocketCount(*page.script), 0u);
}

TEST(WebSocketScript, CloseWhileConnectingFailsWithoutOpening) {
    Server server([](Peer& peer) {
        peer.readFrame();   // never answers the handshake
    });
    Page page;
    EXPECT_EQ(page.eval("var ws = watch(new WebSocket('" + server.url() + "')); ws.close(); ws.readyState"), "2");
    ASSERT_TRUE(page.pumpUntil("log.length >= 2"));
    EXPECT_EQ(page.eval("take()"), "error 3|close 1006 [] false");
}

TEST(WebSocketScript, CloseWhileConnectingFailsAlsoWhenTheServerAnswersAtOnce) {
    // Whether the handshake ended before close() was called or not, the page
    // never saw the socket open: it fails, without an open event
    Server server(echo);
    Page page;
    EXPECT_EQ(page.eval("var ws = watch(new WebSocket('" + server.url() + "')); ws.close(1000, 'early'); ws.readyState"), "2");
    ASSERT_TRUE(page.pumpUntil("ws.readyState === 3 && log.length >= 2"));
    EXPECT_EQ(page.eval("take()"), "error 3|close 1006 [] false");
}

TEST(WebSocketScript, AClosingHandshakeTheServerStartsMakesTheSocketClosing) {
    Server server([](Peer& peer) {
        peer.accept();
        peer.readFrame();
    });
    Page page;
    page.eval("var ws = watch(new WebSocket('" + server.url() + "'));");
    ASSERT_TRUE(page.pumpUntil("log.length >= 1"));
    EXPECT_EQ(page.eval("take()"), "open 1 true");
    // What the page's realm reports when the server's Close frame came
    EXPECT_EQ(page.eval("ws.__deliver('closing'); ws.readyState + ' ' + log.length"), "2 0");
    // From here on send() only counts the bytes, and close() changes nothing
    EXPECT_EQ(page.eval("ws.send('abc'); ws.close(); ws.readyState + ' ' + ws.bufferedAmount"), "2 3");
}

TEST(WebSocketScript, ListenersAndHandlers) {
    Page page;
    // A socket that goes nowhere: only the event target is used
    EXPECT_EQ(page.eval(R"JS(
        var ws = new WebSocket('wss://example.test/x'), out = [];
        ws.addEventListener('ping', function () { out.push('a'); }, { once: true });
        var b = function (e) { out.push('b'); e.stopImmediatePropagation(); };
        ws.addEventListener('ping', b);
        ws.addEventListener('ping', b);   // the same listener twice is one
        ws.addEventListener('ping', function () { out.push('c'); });
        ws.dispatchEvent(new Event('ping'));
        ws.dispatchEvent(new Event('ping'));
        ws.removeEventListener('ping', b);
        ws.dispatchEvent(new Event('ping'));
        out.join(''))JS"), "abbc");
    EXPECT_EQ(page.eval(R"JS(
        out = [];
        var seen = null;
        ws.addEventListener('open', function () { out.push('first'); });
        ws.onopen = function () { out.push('old'); };
        ws.addEventListener('open', { handleEvent: function (e) { out.push('object'); seen = e; } });
        ws.onopen = function (e) { out.push('new ' + (this === ws) + ' ' + (e.target === ws)); };
        var same = ws.onopen;
        ws.dispatchEvent(new Event('open'));
        ws.onopen = null;
        ws.dispatchEvent(new Event('open'));
        out.join('|') + ' ' + (ws.onopen === null) + ' ' + (typeof same) + ' ' + (ws.onclose === null))JS"),
              "first|new true true|object|first|object true function true");
}

TEST(WebSocketScript, EventsWaitWhileThePagesScriptsAreHeld) {
    Server server([](Peer& peer) {
        peer.accept();
        peer.sendFrame(kOpText, "a");
        peer.sendFrame(kOpText, "b");
        peer.readFrame();
    });
    Page page;
    page.eval("var ws = watch(new WebSocket('" + server.url() + "'));");
    page.script->holdScripts(true);
    page.pumpFor(100);
    page.script->holdScripts(false);
    EXPECT_EQ(page.eval("take()"), "");
    ASSERT_TRUE(page.pumpUntil("log.length >= 3"));
    EXPECT_EQ(page.eval("take()"), "open 1 true|message a|message b");
}

TEST(WebSocketScript, AnOpenSocketIsNotCollectedWithoutAReference) {
    Server server([](Peer& peer) {
        peer.accept();
        Frame go = peer.readFrame();
        if (!go.ok) return;
        peer.sendFrame(kOpText, "late");
        peer.readFrame();
    });
    Page page;
    // Nothing but its own listeners keeps the socket
    page.eval("(function () {"
              "  var ws = new WebSocket('" + server.url() + "');"
              "  ws.onopen = function () { log.push('open'); ws.send('go'); };"
              "  ws.onmessage = function (e) { log.push('message ' + e.data); };"
              "})();");
    ASSERT_TRUE(page.pumpUntil("log.length >= 2"));
    EXPECT_EQ(page.eval("take()"), "open|message late");
    EXPECT_EQ(openWebSocketCount(*page.script), 1u);
}

TEST(WebSocketScript, AClosedPageTellsTheServerItIsGoingAway) {
    std::string closeSeen = "none";
    Server server([&](Peer& peer) {
        peer.accept();
        Frame frame = peer.readFrame();
        if (frame.ok && frame.opcode == kOpClose) closeSeen = describeClose(frame.payload);
    });
    {
        Page page;
        page.eval("var ws = watch(new WebSocket('" + server.url() + "'));");
        ASSERT_TRUE(page.pumpUntil("log.length >= 1"));
        EXPECT_EQ(page.eval("take()"), "open 1 true");
    }
    server.join();
    EXPECT_EQ(closeSeen, "1001 ");
}

TEST(WebSocketScript, APageClosedWhileConnectingLeavesNothingBehind) {
    Server server([](Peer& peer) {
        peer.readFrame();   // never answers the handshake; returns when the client hangs up
    });
    {
        Page page;
        page.eval("var ws = watch(new WebSocket('" + server.url() + "'));");
        page.pumpFor(20);
    }
    server.join();   // the connection's thread let go of the socket
}

// ---------------------------------------------------------------------------
// Workers
// ---------------------------------------------------------------------------

TEST(WebSocketWorker, AWorkerUsesWebSockets) {
    std::string head;
    Server server([&](Peer& peer) {
        head = peer.head;
        echo(peer);
    });
    Page page;
    page.files["/app/sock.js"] =
        "var ws = new WebSocket('" + server.url("/worker") + "');"
        "ws.binaryType = 'arraybuffer';"
        "ws.onopen = function (e) { postMessage('open ' + ws.readyState + ' ' + (e instanceof Event)); ws.send('from worker'); };"
        "ws.onmessage = function (e) {"
        "  postMessage('message ' + e.data + ' ' + (e instanceof MessageEvent) + ' ' + e.origin);"
        "  ws.close(1000, 'finished');"
        "};"
        "ws.onerror = function () { postMessage('error'); };"
        "ws.onclose = function (e) {"
        "  postMessage('close ' + e.code + ' ' + e.reason + ' ' + e.wasClean + ' ' + (e instanceof CloseEvent) + ' ' + ws.readyState);"
        "};";
    page.eval("var w = new Worker('sock.js'); w.onmessage = function (e) { log.push(e.data); };");
    ASSERT_TRUE(page.pumpUntil("log.length >= 3")) << page.eval("take()");
    EXPECT_EQ(page.eval("take()"),
              "open 1 true|message from worker true ws://127.0.0.1:" + std::to_string(server.port()) +
              "|close 1000 finished true true 3");
    EXPECT_EQ(openWebSocketCount(*page.script), 0u);
    server.join();
    EXPECT_TRUE(contains(head, "GET /worker HTTP/1.1\r\n")) << head;
    EXPECT_TRUE(contains(head, "\r\nOrigin: https://example.test\r\n")) << head;
    EXPECT_TRUE(contains(head, "\r\nCookie: sid=abc\r\n")) << head;
}

TEST(WebSocketWorker, ATerminatedWorkerClosesItsSockets) {
    std::string closeSeen = "none";
    Server server([&](Peer& peer) {
        peer.accept();
        Frame frame = peer.readFrame();
        if (frame.ok && frame.opcode == kOpClose) closeSeen = describeClose(frame.payload);
    });
    Page page;
    page.files["/app/sock.js"] =
        "var ws = new WebSocket('" + server.url() + "');"
        "ws.onopen = function () { postMessage('open'); };";
    page.eval("var w = new Worker('sock.js'); w.onmessage = function (e) { log.push(e.data); };");
    ASSERT_TRUE(page.pumpUntil("log.length >= 1"));
    EXPECT_EQ(openWebSocketCount(*page.script), 1u);   // the worker's socket counts for its page
    page.eval("w.terminate()");
    ASSERT_TRUE(page.pumpUntil([&] { return openWebSocketCount(*page.script) == 0; }));
    server.join();
    EXPECT_EQ(closeSeen, "1001 ");
}
