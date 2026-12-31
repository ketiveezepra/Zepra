// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * webcore_eventsource_tests.cpp - Server-sent events and beacons
 * (scripting/eventsource_parser.cpp, scripting/eventsource_bindings.cpp):
 * the text/event-stream parser on its own, then EventSource over a stream
 * the test feeds, navigator.sendBeacon over a recording fetch handler, and
 * the wire (scripting/eventsource_stream.cpp): the HTTP response decoder byte
 * by byte, and a stream from a server on the loopback interface. The rules for
 * a page's stream are the browser's: stream_broker_tests.cpp.
 */

#include <gtest/gtest.h>

#include "browser/dom.hpp"
#include "html/html_parser.hpp"
#include "scripting/eventsource_bindings.hpp"
#include "scripting/eventsource_parser.hpp"
#include "scripting/eventsource_stream.hpp"
#include "scripting/page_url.hpp"
#include "scripting/script_context.hpp"

#include "loopback_server.hpp"
#include "tls_loopback.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// Viewport size the layout engine reads (zepra_browser.cpp defines these)
int g_width = 1280;
int g_height = 800;

using namespace Zepra::WebCore;
using namespace LoopbackServer;

namespace {

using Events = std::vector<EventStreamParser::Event>;

const char kReplacement[] = "\xEF\xBF\xBD";   // U+FFFD

/// The events of `stream` given to a new parser in one piece
Events parseWhole(const std::string& stream) {
    EventStreamParser parser;
    Events events;
    parser.feed(stream, events);
    return events;
}

/// The same, one byte at a time
Events parseByteByByte(const std::string& stream) {
    EventStreamParser parser;
    Events events;
    for (char c : stream) parser.feed(&c, 1, events);
    return events;
}

/// "type|data|lastEventId" of each event, joined with ";"
std::string describe(const Events& events) {
    std::string out;
    for (const auto& event : events) {
        if (!out.empty()) out += ";";
        out += event.type + "|" + event.data + "|" + event.lastEventId;
    }
    return out;
}

std::string header(const FetchRequest& request, const std::string& name) {
    for (const auto& [key, value] : request.headers) {
        if (key == name) return value;
    }
    return "<none>";
}

} // namespace

// ---------------------------------------------------------------------------
// The stream parser
// ---------------------------------------------------------------------------

TEST(EventStreamParser, DispatchesOnBlankLine) {
    EventStreamParser parser;
    Events events;
    parser.feed("data: hello\n", events);
    EXPECT_TRUE(events.empty());
    parser.feed("\n", events);
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].type, "message");
    EXPECT_EQ(events[0].data, "hello");
    EXPECT_EQ(events[0].lastEventId, "");
}

TEST(EventStreamParser, AnUnfinishedEventIsNotDispatched) {
    EXPECT_EQ(describe(parseWhole("data: one\n\ndata: two\n")), "message|one|");
    EXPECT_EQ(describe(parseWhole("data: no line end")), "");
}

TEST(EventStreamParser, LineEndings) {
    EXPECT_EQ(describe(parseWhole("data: a\n\ndata: b\n\n")), "message|a|;message|b|");
    EXPECT_EQ(describe(parseWhole("data: a\r\rdata: b\r\r")), "message|a|;message|b|");
    EXPECT_EQ(describe(parseWhole("data: a\r\n\r\ndata: b\r\n\r\n")), "message|a|;message|b|");
    // Mixed in one stream
    EXPECT_EQ(describe(parseWhole("data: a\r\n\ndata: b\r\r\ndata: c\n\r")), "message|a|;message|b|;message|c|");
    // LF then CR are two line ends, not one
    EXPECT_EQ(describe(parseWhole("data: a\n\rdata: b\n\r")), "message|a|;message|b|");
}

TEST(EventStreamParser, CarriageReturnAndLineFeedInDifferentPieces) {
    EventStreamParser parser;
    Events events;
    parser.feed("data: a\r", events);
    EXPECT_TRUE(events.empty());
    // This LF ends the same line as the CR before it
    parser.feed("\n", events);
    EXPECT_TRUE(events.empty());
    parser.feed("\r", events);
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].data, "a");
    parser.feed("\ndata: b\r\n\r\n", events);
    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(events[1].data, "b");
}

TEST(EventStreamParser, ByteByByteGivesTheSameEvents) {
    const std::string stream =
        "\xEF\xBB\xBF: a comment\r\n"
        "retry: 250\r\n"
        "event: add\n"
        "id: 1\n"
        "data: first line\n"
        "data: second \xE2\x82\xAC line\r"
        "\r"
        "data:no space\n"
        "ignored: field\n"
        "\n"
        "id\n"
        "event: gone\n"
        "\n"
        "data\n"
        "data\r\n"
        "\r\n"
        "data: not dispatched";
    const std::string expected =
        "add|first line\nsecond \xE2\x82\xAC line|1;message|no space|1;message|\n|";
    EXPECT_EQ(describe(parseWhole(stream)), expected);
    EXPECT_EQ(describe(parseByteByByte(stream)), expected);
}

TEST(EventStreamParser, ByteOrderMark) {
    EXPECT_EQ(describe(parseWhole("\xEF\xBB\xBF" "data: x\n\n")), "message|x|");
    EXPECT_EQ(describe(parseByteByByte("\xEF\xBB\xBF" "data: x\n\n")), "message|x|");
    // Only one, and only at the very start: a second one is part of the field name
    EXPECT_EQ(describe(parseWhole("\xEF\xBB\xBF\xEF\xBB\xBF" "data: x\n\ndata: y\n\n")), "message|y|");
    EXPECT_EQ(describe(parseWhole("data: x\n\n\xEF\xBB\xBF" "data: y\n\ndata: z\n\n")), "message|x|;message|z|");
    // Bytes that only begin like one are kept
    EXPECT_EQ(describe(parseByteByByte("\xEF\xBB" "data: x\n\ndata: y\n\n")), "message|y|");
    EXPECT_EQ(describe(parseByteByByte("data: x\n\n")), "message|x|");
    EXPECT_EQ(describe(parseByteByByte("d\n\n")), "");
    EXPECT_EQ(describe(parseByteByByte("\n\ndata: x\n\n")), "message|x|");
}

TEST(EventStreamParser, CommentsAreIgnored) {
    EXPECT_EQ(describe(parseWhole(": hello\n\n")), "");
    EXPECT_EQ(describe(parseWhole(":\ndata: x\n: between\ndata: y\n\n")), "message|x\ny|");
    EXPECT_EQ(describe(parseWhole(":data: x\n\n")), "");
}

TEST(EventStreamParser, DataLines) {
    // The standard's examples
    EXPECT_EQ(describe(parseWhole("data: YHOO\ndata: +2\ndata: 10\n\n")), "message|YHOO\n+2\n10|");
    EXPECT_EQ(describe(parseWhole("data\n\ndata\ndata\n\ndata:")), "message||;message|\n|");
    EXPECT_EQ(describe(parseWhole("data:test\n\ndata: test\n\n")), "message|test|;message|test|");
    // Only one space after the colon goes
    EXPECT_EQ(describe(parseWhole("data:  two\n\n")), "message| two|");
    EXPECT_EQ(describe(parseWhole("data:\ttab\n\n")), "message|\ttab|");
    // The value starts after the first colon
    EXPECT_EQ(describe(parseWhole("data: a: b:c\n\n")), "message|a: b:c|");
    EXPECT_EQ(describe(parseWhole("data: \n\n")), "message||");
    EXPECT_EQ(describe(parseWhole("data: x \n\n")), "message|x |");
}

TEST(EventStreamParser, FieldNamesAreExact) {
    EXPECT_EQ(describe(parseWhole("Data: x\n\n")), "");
    EXPECT_EQ(describe(parseWhole(" data: x\n\n")), "");
    EXPECT_EQ(describe(parseWhole("data : x\n\n")), "");
    EXPECT_EQ(describe(parseWhole("datum: x\ndata: y\n\n")), "message|y|");
}

TEST(EventStreamParser, EventType) {
    EXPECT_EQ(describe(parseWhole("event: add\ndata: 1\n\ndata: 2\n\n")), "add|1|;message|2|");
    // The last one counts; an empty one means "message"
    EXPECT_EQ(describe(parseWhole("event: a\nevent: b\ndata: 1\n\n")), "b|1|");
    EXPECT_EQ(describe(parseWhole("event: a\nevent\ndata: 1\n\n")), "message|1|");
    // A block without data dispatches nothing and its type is forgotten
    EXPECT_EQ(describe(parseWhole("event: lost\n\ndata: 1\n\n")), "message|1|");
}

TEST(EventStreamParser, LastEventId) {
    // Kept until another id field changes it
    EXPECT_EQ(describe(parseWhole("id: 1\ndata: a\n\ndata: b\n\nid: 2\ndata: c\n\n")),
              "message|a|1;message|b|1;message|c|2");
    // An empty id resets it
    EXPECT_EQ(describe(parseWhole("id: 1\ndata: a\n\nid\ndata: b\n\n")), "message|a|1;message|b|");
    EXPECT_EQ(describe(parseWhole("id: 1\ndata: a\n\nid:\ndata: b\n\n")), "message|a|1;message|b|");

    // It becomes the last event ID string at the blank line, with or without data
    EventStreamParser parser;
    Events events;
    parser.feed("id: 5\n", events);
    EXPECT_EQ(parser.lastEventId(), "");
    parser.feed("\n", events);
    EXPECT_TRUE(events.empty());
    EXPECT_EQ(parser.lastEventId(), "5");
    parser.feed("data: x\n\n", events);
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].lastEventId, "5");
}

TEST(EventStreamParser, AnIdWithNulIsIgnored) {
    const std::string stream = std::string("id: 1\ndata: a\n\nid: 2") + '\0' + "x\ndata: b\n\n";
    EXPECT_EQ(describe(parseWhole(stream)), "message|a|1;message|b|1");
    // NUL elsewhere is data like any other
    const std::string data = std::string("data: a") + '\0' + "b\n\n";
    Events events = parseWhole(data);
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].data, std::string("a") + '\0' + "b");
}

TEST(EventStreamParser, StartsFromTheGivenLastEventId) {
    EventStreamParser parser("7");
    Events events;
    EXPECT_EQ(parser.lastEventId(), "7");
    parser.feed("data: a\n\nid: 8\ndata: b\n\n", events);
    EXPECT_EQ(describe(events), "message|a|7;message|b|8");
    EXPECT_EQ(parser.lastEventId(), "8");
}

TEST(EventStreamParser, Retry) {
    auto retryOf = [](const std::string& stream) -> std::string {
        EventStreamParser parser;
        Events events;
        parser.feed(stream, events);
        return parser.retryMs() ? std::to_string(*parser.retryMs()) : std::string("none");
    };
    EXPECT_EQ(retryOf("retry: 1000\n"), "1000");
    EXPECT_EQ(retryOf("retry:0\n"), "0");
    EXPECT_EQ(retryOf("retry: 0010\n"), "10");
    // Takes effect with its line, not with the blank line
    EXPECT_EQ(retryOf("retry: 5\ndata: x"), "5");
    // Anything but ASCII digits: ignored
    EXPECT_EQ(retryOf("retry: 10a\n"), "none");
    EXPECT_EQ(retryOf("retry: -1\n"), "none");
    EXPECT_EQ(retryOf("retry: 1.5\n"), "none");
    EXPECT_EQ(retryOf("retry:  7\n"), "none");
    EXPECT_EQ(retryOf("retry\n"), "none");
    EXPECT_EQ(retryOf("retry:\n"), "none");
    EXPECT_EQ(retryOf("retry: 1000\nretry: x\n"), "1000");
    EXPECT_EQ(retryOf("retry: 1000\nretry: 20\n"), "20");
    // Too large for 64 bits: the largest value
    EXPECT_EQ(retryOf("retry: 99999999999999999999999\n"), "18446744073709551615");
    // retry alone dispatches nothing
    EXPECT_EQ(describe(parseWhole("retry: 1000\n\n")), "");
}

TEST(EventStreamParser, DecodesUtf8) {
    const std::string R = kReplacement;
    EXPECT_EQ(EventStreamParser::decodeUtf8("plain"), "plain");
    EXPECT_EQ(EventStreamParser::decodeUtf8("\xC3\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80"), "\xC3\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80");
    EXPECT_EQ(EventStreamParser::decodeUtf8("a\xFF" "b"), "a" + R + "b");
    EXPECT_EQ(EventStreamParser::decodeUtf8("\x80"), R);
    // A sequence cut short is one error; the byte that cut it is read again
    EXPECT_EQ(EventStreamParser::decodeUtf8("\xE2\x82"), R);
    EXPECT_EQ(EventStreamParser::decodeUtf8("\xE2\x82" "A"), R + "A");
    EXPECT_EQ(EventStreamParser::decodeUtf8("\xF0\x9F\x98" "A"), R + "A");
    EXPECT_EQ(EventStreamParser::decodeUtf8("\xC3\xC3\xA9"), R + "\xC3\xA9");
    // Overlong forms, surrogates and code points past U+10FFFF
    EXPECT_EQ(EventStreamParser::decodeUtf8("\xC0\xAF"), R + R);
    EXPECT_EQ(EventStreamParser::decodeUtf8("\xE0\x80\xAF"), R + R + R);
    EXPECT_EQ(EventStreamParser::decodeUtf8("\xED\xA0\x80"), R + R + R);
    EXPECT_EQ(EventStreamParser::decodeUtf8("\xF4\x90\x80\x80"), R + R + R + R);
    EXPECT_EQ(EventStreamParser::decodeUtf8("\xF5\x80"), R + R);
    // The edges that are valid
    EXPECT_EQ(EventStreamParser::decodeUtf8("\xED\x9F\xBF\xEE\x80\x80\xF4\x8F\xBF\xBF"), "\xED\x9F\xBF\xEE\x80\x80\xF4\x8F\xBF\xBF");

    EXPECT_EQ(describe(parseWhole("data: a\xFF" "b\n\n")), "message|a" + R + "b|");
    EXPECT_EQ(describe(parseWhole("event: \xE2\x82\ndata: x\n\n")), R + "|x|");
}

// ---------------------------------------------------------------------------
// EventSource
// ---------------------------------------------------------------------------

namespace {

/// One stream the page's EventSource asked for, and the way to answer it
struct Stream {
    struct Shared {
        std::mutex mutex;
        std::vector<StreamNews> waiting;
        bool givenUp = false;
    };
    StreamRequest request;
    std::function<void()> news;
    std::shared_ptr<Shared> shared = std::make_shared<Shared>();

    void open(const std::string& finalUrl = std::string()) const {
        push(StreamNews::Kind::Open, PageUrl::parse(finalUrl.empty() ? request.url : finalUrl).origin());
    }
    void networkError() const { push(StreamNews::Kind::Ended); }
    void refuse() const { push(StreamNews::Kind::Refused); }
    void send(const std::string& bytes) const { push(StreamNews::Kind::Data, bytes); }
    void end() const { push(StreamNews::Kind::Ended); }
    bool aborted() const {
        std::lock_guard<std::mutex> lock(shared->mutex);
        return shared->givenUp;
    }

private:
    void push(StreamNews::Kind kind, const std::string& text = std::string()) const {
        StreamNews item;
        item.kind = kind;
        (kind == StreamNews::Kind::Open ? item.origin : item.bytes) = text;
        {
            std::lock_guard<std::mutex> lock(shared->mutex);
            shared->waiting.push_back(std::move(item));
        }
        news();
    }
};

struct Page {
    std::unique_ptr<DOMDocument> doc;
    std::unique_ptr<ScriptContext> script;
    std::vector<std::string> console;
    std::shared_ptr<std::vector<Stream>> streams = std::make_shared<std::vector<Stream>>();

    explicit Page(const std::string& url = "https://example.test/app/index.html", bool streaming = true) {
        HTMLParser parser;
        doc = parser.parse("<html><head></head><body></body></html>");
        script = std::make_unique<ScriptContext>();
        script->setConsoleHandler([this](const std::string& level, const std::string& message) {
            console.push_back(level + ": " + message);
        });
        script->initialize(doc.get());
        script->setPageUrl(url);
        if (streaming) {
            // Records the request; the test answers it
            EventStreamHost host;
            host.open = [list = streams](const StreamRequest& request, std::function<void()> news) -> uint64_t {
                Stream stream;
                stream.request = request;
                stream.news = std::move(news);
                list->push_back(std::move(stream));
                return list->size();
            };
            host.take = [list = streams](uint64_t id) {
                Stream::Shared& stream = *list->at(id - 1).shared;
                std::lock_guard<std::mutex> lock(stream.mutex);
                return std::exchange(stream.waiting, {});
            };
            host.giveUp = [list = streams](uint64_t id) {
                Stream::Shared& stream = *list->at(id - 1).shared;
                std::lock_guard<std::mutex> lock(stream.mutex);
                stream.givenUp = true;
            };
            setEventStreamHost(*script, std::move(host));
        }
        eval("var log = [];"
             "function watch(es) {"
             "  es.onopen = function (e) { log.push('open ' + es.readyState); };"
             "  es.onmessage = function (e) { log.push('message ' + e.data + ' id=' + e.lastEventId); };"
             "  es.onerror = function (e) { log.push('error ' + es.readyState); };"
             "  return es;"
             "}"
             "function take() { var out = log.join('|'); log = []; return out; }");
    }

    std::string eval(const std::string& code) {
        ScriptResult r = script->evaluate(code, "test.js");
        EXPECT_TRUE(r.success) << r.error << "\n  in: " << code;
        return r.success ? r.value : "<error: " + r.error + ">";
    }

    /// One turn of the event loop
    void pump() { script->processTimers(); }

    /// Runs the event loop until `condition` holds
    bool pumpUntil(const std::function<bool()>& condition, int timeoutMs = 3000) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < end) {
            script->processTimers();
            if (condition()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    }

    /// Runs the event loop for `ms` milliseconds
    void pumpFor(int ms) {
        pumpUntil([] { return false; }, ms);
    }

    Stream& stream(size_t index) { return streams->at(index); }
};

} // namespace

TEST(EventSource, InterfaceAndRequest) {
    Page page;
    EXPECT_EQ(page.eval("typeof EventSource"), "function");
    EXPECT_EQ(page.eval("[EventSource.CONNECTING, EventSource.OPEN, EventSource.CLOSED].join()"), "0,1,2");
    // Only the URL is required
    EXPECT_EQ(page.eval("EventSource.length"), "1");
    EXPECT_EQ(page.eval("var es = new EventSource('events?x=1#frag');"
                        "[es.url, es.withCredentials, es.readyState, es.CONNECTING, es.OPEN, es.CLOSED,"
                        " es.onopen, es.onmessage, es.onerror, es instanceof EventSource].join()"),
              "https://example.test/app/events?x=1#frag,false,0,0,1,2,,,,true");
    // The attributes cannot be written
    EXPECT_EQ(page.eval("es.readyState = 2; es.url = 'x'; es.withCredentials = true;"
                        "[es.url, es.withCredentials, es.readyState].join()"),
              "https://example.test/app/events?x=1#frag,false,0");

    ASSERT_EQ(page.streams->size(), 1u);
    const StreamRequest& request = page.stream(0).request;
    EXPECT_EQ(request.url, "https://example.test/app/events?x=1");
    EXPECT_FALSE(request.withCredentials);
    EXPECT_EQ(request.lastEventId, "");
    EXPECT_FALSE(page.stream(0).aborted());
    EXPECT_EQ(openEventSourceCount(*page.script), 1u);
}

/// Requests of a page without a stream host, never answered
struct FetchPage : Page {
    std::shared_ptr<std::vector<FetchRequest>> requests = std::make_shared<std::vector<FetchRequest>>();
    FetchPage() : Page("https://example.test/app/index.html", false) {
        script->setFetchHandler([list = requests](const FetchRequest& request, FetchDone) { list->push_back(request); });
    }
};

TEST(EventSource, WithoutAHostTheRequestIsAFetch) {
    FetchPage page;
    page.eval("var es = new EventSource('events?x=1#frag');");
    ASSERT_EQ(page.requests->size(), 1u);
    const FetchRequest& request = page.requests->at(0);
    EXPECT_EQ(request.method, "GET");
    EXPECT_EQ(request.url, "https://example.test/app/events?x=1");
    EXPECT_EQ(header(request, "Accept"), "text/event-stream");
    EXPECT_EQ(header(request, "Cache-Control"), "no-store");
    EXPECT_EQ(header(request, "Last-Event-ID"), "<none>");
    EXPECT_EQ(request.mode, "cors");
    EXPECT_EQ(request.credentials, "same-origin");
    EXPECT_EQ(request.initiator, "https://example.test/app/index.html");
    EXPECT_TRUE(request.body.empty());
    EXPECT_FALSE(request.keepalive);
    ASSERT_NE(request.aborted, nullptr);
    EXPECT_FALSE(request.aborted->load());
    EXPECT_EQ(openEventSourceCount(*page.script), 1u);
}

TEST(EventSource, WithCredentialsAndOtherOrigins) {
    Page page;
    EXPECT_EQ(page.eval("var a = new EventSource('https://other.test/feed', { withCredentials: true });"
                        "var b = new EventSource('//other.test/feed', {});"
                        "var c = new EventSource('/feed', null);"
                        "[a.withCredentials, a.url, b.withCredentials, b.url, c.withCredentials, c.url].join()"),
              "true,https://other.test/feed,false,https://other.test/feed,false,https://example.test/feed");
    ASSERT_EQ(page.streams->size(), 3u);
    EXPECT_TRUE(page.stream(0).request.withCredentials);
    EXPECT_EQ(page.stream(0).request.url, "https://other.test/feed");
    EXPECT_FALSE(page.stream(1).request.withCredentials);
    EXPECT_FALSE(page.stream(2).request.withCredentials);

    // Without a host, as a fetch
    FetchPage fetched;
    fetched.eval("new EventSource('https://other.test/feed', { withCredentials: true });"
                 "new EventSource('//other.test/feed', {}); new EventSource('/feed', null);");
    ASSERT_EQ(fetched.requests->size(), 3u);
    EXPECT_EQ(fetched.requests->at(0).credentials, "include");
    EXPECT_EQ(fetched.requests->at(0).mode, "cors");
    // To another origin only the safelisted Accept goes: no preflight
    EXPECT_EQ(header(fetched.requests->at(0), "Accept"), "text/event-stream");
    EXPECT_EQ(header(fetched.requests->at(0), "Cache-Control"), "<none>");
    EXPECT_EQ(fetched.requests->at(1).credentials, "same-origin");
    EXPECT_EQ(fetched.requests->at(2).credentials, "same-origin");
}

TEST(EventSource, ConstructorErrors) {
    Page page;
    EXPECT_EQ(page.eval("var r; try { new EventSource(); r = 'no error'; } catch (e) { r = e.name; } r"), "TypeError");
    EXPECT_EQ(page.eval("try { EventSource('x'); r = 'no error'; } catch (e) { r = e.name; } r"), "TypeError");
    EXPECT_EQ(page.eval("try { new EventSource('x', 5); r = 'no error'; } catch (e) { r = e.name; } r"), "TypeError");
    EXPECT_TRUE(page.streams->empty());

    // A URL that does not parse: SyntaxError, and no request
    Page blank("about:blank");
    EXPECT_EQ(blank.eval("var r; try { new EventSource('relative/path'); r = 'no error'; } catch (e) { r = e.name; } r"),
              "SyntaxError");
    EXPECT_TRUE(blank.streams->empty());
    EXPECT_EQ(openEventSourceCount(*blank.script), 0u);
}

TEST(EventSource, OpenAndMessages) {
    Page page;
    page.eval("var es = watch(new EventSource('/events'));"
              "var seen = [];"
              "es.addEventListener('message', function (e) {"
              "  seen.push([e.type, e.data, e.origin, e.lastEventId, e.target === es, e instanceof Event].join());"
              "});");
    ASSERT_EQ(page.streams->size(), 1u);
    page.pump();
    EXPECT_EQ(page.eval("take()"), "");

    page.stream(0).open();
    // Nothing happens before the event loop's next turn
    EXPECT_EQ(page.eval("es.readyState"), "0");
    page.pump();
    EXPECT_EQ(page.eval("take()"), "open 1");
    EXPECT_EQ(page.eval("es.readyState"), "1");

    page.stream(0).send("data: one\n\nid: 7\ndata: two\nda");
    page.pump();
    // The second event has no blank line yet
    EXPECT_EQ(page.eval("take()"), "message one id=");
    page.stream(0).send("ta: more\n\n");
    page.pump();
    EXPECT_EQ(page.eval("take()"), "message two\nmore id=7");
    EXPECT_EQ(page.eval("seen[0]"), "message,one,https://example.test,,true,true");
    EXPECT_EQ(page.eval("seen[1]"), "message,two\nmore,https://example.test,7,true,true");
    EXPECT_EQ(page.eval("es.readyState"), "1");
}

TEST(EventSource, NamedEventsGoToTheirListenersOnly) {
    Page page;
    page.eval("var es = watch(new EventSource('/events'));"
              "es.onadd = function () { log.push('onadd must not run'); };"
              "es.addEventListener('add', function (e) { log.push('add ' + e.type + ' ' + e.data); });"
              "es.addEventListener('remove', { handleEvent: function (e) { log.push('remove ' + e.data); } });");
    page.stream(0).open();
    page.stream(0).send("event: add\ndata: 1\n\nevent: remove\ndata: 2\n\nevent: unknown\ndata: 3\n\ndata: 4\n\n");
    page.pump();
    EXPECT_EQ(page.eval("take()"), "open 1|add add 1|remove 2|message 4 id=");
}

TEST(EventSource, ListenersCanBeRemovedAndRunOnce) {
    Page page;
    page.eval("var es = new EventSource('/events');"
              "var a = function (e) { log.push('a ' + e.data); };"
              "var b = function (e) { log.push('b ' + e.data); };"
              "es.addEventListener('message', a); es.addEventListener('message', a);"
              "es.addEventListener('message', b, { once: true });"
              "es.onmessage = function (e) { log.push('on ' + e.data); };");
    page.stream(0).open();
    page.stream(0).send("data: 1\n\n");
    page.pump();
    // The handler attribute is a listener too, placed where it was first set
    EXPECT_EQ(page.eval("take()"), "a 1|b 1|on 1");
    page.eval("es.removeEventListener('message', a); es.onmessage = null;");
    page.stream(0).send("data: 2\n\n");
    page.pump();
    EXPECT_EQ(page.eval("take()"), "");
}

TEST(EventSource, AListenerRemovedDuringDispatchDoesNotRun) {
    Page page;
    page.eval("var es = new EventSource('/events');"
              "var second = function (e) { log.push('second ' + e.data); };"
              "es.addEventListener('message', function (e) {"
              "  log.push('first ' + e.data);"
              "  es.removeEventListener('message', second);"
              "  es.addEventListener('message', function (e2) { log.push('added ' + e2.data); });"
              "});"
              "es.addEventListener('message', second);"
              "es.addEventListener('message', function (e) { log.push('third ' + e.data); });");
    page.stream(0).open();
    page.stream(0).send("data: 1\n\n");
    page.pump();
    // The removed one is skipped; one added meanwhile waits for the next event
    EXPECT_EQ(page.eval("take()"), "first 1|third 1");
}

TEST(EventSource, EachEventIsATaskOfItsOwn) {
    Page page;
    page.eval("var es = new EventSource('/events');"
              "es.onmessage = function (e) {"
              "  log.push('message ' + e.data);"
              "  Promise.resolve().then(function () { log.push('microtask ' + e.data); });"
              "};");
    page.stream(0).open();
    page.stream(0).send("data: 1\n\ndata: 2\n\n");
    page.pump();
    EXPECT_EQ(page.eval("take()"), "message 1|microtask 1|message 2|microtask 2");
}

TEST(EventSource, OriginIsTheFinalUrls) {
    Page page;
    page.eval("var es = new EventSource('/events'); es.onmessage = function (e) { log.push(e.origin); };");
    page.stream(0).open("https://feeds.other.test:8443/stream");
    page.stream(0).send("data: x\n\n");
    page.pump();
    EXPECT_EQ(page.eval("take()"), "https://feeds.other.test:8443");
    EXPECT_EQ(page.eval("es.url"), "https://example.test/events");
}

TEST(EventSource, ReconnectsAfterTheStreamEnds) {
    Page page;
    page.eval("var es = watch(new EventSource('/events'));");
    page.stream(0).open();
    page.stream(0).send("retry: 5\nid: 41\ndata: a\n\nid: 42\n\ndata: lost");
    page.stream(0).end();
    page.pump();
    // The unfinished event is dropped; `id: 42` counted at its blank line
    EXPECT_EQ(page.eval("take()"), "open 1|message a id=41|error 0");
    EXPECT_EQ(page.eval("es.readyState"), "0");

    ASSERT_TRUE(page.pumpUntil([&] { return page.streams->size() == 2; }));
    const StreamRequest& again = page.stream(1).request;
    EXPECT_EQ(again.url, "https://example.test/events");
    EXPECT_EQ(again.lastEventId, "42");
    EXPECT_FALSE(page.stream(1).aborted());

    // What the first connection still sends is ignored
    page.stream(0).send("data: stale\n\n");
    page.stream(1).open();
    page.stream(1).send("data: b\n\n");
    page.pump();
    // Without an id of its own the event carries the last one
    EXPECT_EQ(page.eval("take()"), "open 1|message b id=42");
    EXPECT_EQ(openEventSourceCount(*page.script), 1u);
}

TEST(EventSource, ReconnectsAfterANetworkError) {
    Page page;
    page.eval("var es = watch(new EventSource('/events'));");
    page.stream(0).open();
    page.stream(0).send("retry: 5\n");
    page.stream(0).end();
    page.pump();
    EXPECT_EQ(page.eval("take()"), "open 1|error 0");
    ASSERT_TRUE(page.pumpUntil([&] { return page.streams->size() == 2; }));

    page.stream(1).networkError();
    page.pump();
    EXPECT_EQ(page.eval("take()"), "error 0");
    EXPECT_EQ(page.eval("es.readyState"), "0");
    ASSERT_TRUE(page.pumpUntil([&] { return page.streams->size() == 3; }));
    EXPECT_EQ(page.stream(2).request.lastEventId, "");

    page.stream(2).open();
    page.pump();
    EXPECT_EQ(page.eval("take()"), "open 1");
}

TEST(EventSource, AnAnswerThatIsNoStreamFailsWithoutReconnecting) {
    Page page;
    page.eval("var es = watch(new EventSource('/events'));");
    page.stream(0).refuse();
    page.pump();
    EXPECT_EQ(page.eval("take()"), "error 2");
    EXPECT_EQ(page.eval("es.readyState"), "2");
    EXPECT_TRUE(page.stream(0).aborted());
    page.pumpFor(30);
    EXPECT_EQ(page.streams->size(), 1u);
    EXPECT_EQ(page.eval("take()"), "");
    EXPECT_EQ(openEventSourceCount(*page.script), 0u);
}

// A page without a host judges the answer itself; the browser's broker does
// it for one with a host (stream_broker_tests.cpp has the same cases)
TEST(EventSource, WrongStatusOrTypeFailsWithoutReconnecting) {
    struct Case { int status; const char* type; };
    const Case cases[] = {{204, "text/event-stream"}, {404, "text/event-stream"}, {500, "text/event-stream"},
                          {200, "text/plain"}, {200, "application/json"}, {200, ""}, {200, "text/event-streams"}};
    for (const Case& c : cases) {
        SCOPED_TRACE(std::to_string(c.status) + " " + c.type);
        Page page("https://example.test/app/index.html", false);
        auto requests = std::make_shared<std::vector<FetchRequest>>();
        page.script->setFetchHandler([requests, c](const FetchRequest& request, FetchDone done) {
            requests->push_back(request);
            FetchResponse response;
            response.status = c.status;
            response.url = request.url;
            if (*c.type) response.headers = {{"Content-Type", c.type}};
            response.body = "retry: 1\ndata: never\n\n";
            done(std::move(response));
        });
        page.eval("var es = watch(new EventSource('/events'));");
        page.pump();
        EXPECT_EQ(page.eval("take()"), "error 2");
        EXPECT_EQ(page.eval("es.readyState"), "2");
        ASSERT_EQ(requests->size(), 1u);
        EXPECT_TRUE(requests->at(0).aborted->load());
        page.pumpFor(30);
        EXPECT_EQ(requests->size(), 1u);
        EXPECT_EQ(page.eval("take()"), "");
        EXPECT_EQ(openEventSourceCount(*page.script), 0u);
    }
}

TEST(EventSource, ContentTypeIsComparedAsAMimeType) {
    for (const char* type : {"  Text/Event-Stream ;charset=UTF-8", "text/event-stream; charset=utf-8"}) {
        Page page("https://example.test/app/index.html", false);
        page.script->setFetchHandler([type](const FetchRequest& request, FetchDone done) {
            FetchResponse response;
            response.status = 200;
            response.url = request.url;
            response.headers = {{"Content-Type", type}};
            done(std::move(response));
        });
        page.eval("var es = watch(new EventSource('/events'));");
        page.pump();
        EXPECT_EQ(page.eval("take()"), "open 1|error 0");   // (its body is empty, so it ended)
    }
}

TEST(EventSource, Close) {
    Page page;
    page.eval("var es = watch(new EventSource('/events'));");
    page.stream(0).open();
    page.stream(0).send("retry: 1\ndata: a\n\n");
    page.pump();
    EXPECT_EQ(page.eval("take()"), "open 1|message a id=");

    EXPECT_EQ(page.eval("es.close(); es.readyState"), "2");
    EXPECT_TRUE(page.stream(0).aborted());
    EXPECT_EQ(openEventSourceCount(*page.script), 0u);
    // Nothing more is dispatched and nothing reconnects
    page.stream(0).send("data: b\n\n");
    page.stream(0).end();
    page.pumpFor(30);
    EXPECT_EQ(page.eval("take()"), "");
    EXPECT_EQ(page.streams->size(), 1u);
    EXPECT_EQ(page.eval("es.close(); es.readyState"), "2");
}

TEST(EventSource, CloseBeforeTheResponse) {
    Page page;
    page.eval("var es = watch(new EventSource('/events')); es.close();");
    EXPECT_TRUE(page.stream(0).aborted());
    page.stream(0).open();
    page.stream(0).send("data: a\n\n");
    page.pump();
    EXPECT_EQ(page.eval("take()"), "");
    EXPECT_EQ(page.eval("es.readyState"), "2");
}

TEST(EventSource, CloseInsideAListenerStopsTheRest) {
    Page page;
    page.eval("var es = new EventSource('/events');"
              "es.onmessage = function (e) { log.push(e.data); if (e.data === 'b') es.close(); };"
              "es.onerror = function () { log.push('error'); };");
    page.stream(0).open();
    page.stream(0).send("retry: 1\ndata: a\n\ndata: b\n\ndata: c\n\n");
    page.stream(0).end();
    page.pumpFor(30);
    EXPECT_EQ(page.eval("take()"), "a|b");
    EXPECT_EQ(page.streams->size(), 1u);
}

TEST(EventSource, CloseWhileWaitingToReconnect) {
    Page page;
    page.eval("var es = watch(new EventSource('/events'));"
              "es.addEventListener('error', function () { es.close(); });");
    page.stream(0).open();
    page.stream(0).send("retry: 1\n");
    page.stream(0).end();
    page.pumpFor(30);
    EXPECT_EQ(page.eval("take()"), "open 1|error 0");
    EXPECT_EQ(page.eval("es.readyState"), "2");
    EXPECT_EQ(page.streams->size(), 1u);
}

TEST(EventSource, SeveralSourcesKeepTheirOwnState) {
    Page page;
    page.eval("var a = new EventSource('/a'), b = new EventSource('/b');"
              "a.onmessage = function (e) { log.push('a ' + e.data + ' ' + e.lastEventId); };"
              "b.onmessage = function (e) { log.push('b ' + e.data + ' ' + e.lastEventId); };");
    ASSERT_EQ(page.streams->size(), 2u);
    page.stream(1).open();
    page.stream(0).open();
    page.stream(1).send("id: B\ndata: 1\n\n");
    page.stream(0).send("data: 2\n\n");
    page.pump();
    EXPECT_EQ(page.eval("take()"), "b 1 B|a 2 ");
    EXPECT_EQ(page.eval("[a.readyState, b.readyState].join()"), "1,1");
}

TEST(EventSource, WithoutAHostTheFetchHandlerAnswers) {
    Page page("https://example.test/app/index.html", false);
    auto requests = std::make_shared<std::vector<FetchRequest>>();
    page.script->setFetchHandler([requests](const FetchRequest& request, FetchDone done) {
        requests->push_back(request);
        FetchResponse response;
        response.status = 200;
        response.statusText = "OK";
        response.url = request.url;
        response.headers = {{"content-type", "text/event-stream"}};
        response.body = requests->size() == 1 ? "retry: 5\nid: 1\ndata: first\n\nid: 2\ndata: second\n\n"
                                              : "data: third\n\n";
        done(std::move(response));
    });
    // The handler answered inside the constructor; the events still wait for the event loop
    EXPECT_EQ(page.eval("var es = watch(new EventSource('/events')); log.length"), "0");
    ASSERT_EQ(requests->size(), 1u);
    EXPECT_EQ(header(requests->at(0), "Accept"), "text/event-stream");
    page.pump();
    // The response is complete, so the stream has ended
    EXPECT_EQ(page.eval("take()"), "open 1|message first id=1|message second id=2|error 0");

    ASSERT_TRUE(page.pumpUntil([&] { return requests->size() >= 2; }));
    EXPECT_EQ(header(requests->at(1), "Last-Event-ID"), "2");
    page.pump();
    EXPECT_EQ(page.eval("log.slice(0, 2).join('|')"), "open 1|message third id=2");
    page.eval("es.close();");
}

TEST(EventSource, WithoutAnyNetworkTheConnectionFails) {
    Page page("https://example.test/app/index.html", false);
    page.eval("var es = watch(new EventSource('/events'));");
    EXPECT_EQ(page.eval("es.readyState"), "0");
    page.pump();
    EXPECT_EQ(page.eval("take()"), "error 2");
    EXPECT_EQ(page.eval("es.readyState"), "2");
    EXPECT_EQ(openEventSourceCount(*page.script), 0u);
}

TEST(EventSource, AnswersFromAnotherThread) {
    Page page;
    page.eval("var es = watch(new EventSource('/events'));");
    ASSERT_EQ(page.streams->size(), 1u);
    Stream stream = page.stream(0);
    std::thread network([stream] {
        stream.open();
        stream.send("data: from ");
        stream.send("a thread\n\n");
    });
    network.join();
    page.pump();
    EXPECT_EQ(page.eval("take()"), "open 1|message from a thread id=");
}

TEST(EventSource, APageThatGoesAwayGivesItsStreamsUp) {
    std::vector<Stream> kept;
    {
        Page page;
        page.eval("var a = watch(new EventSource('/a')), b = watch(new EventSource('/b'));");
        page.stream(0).open();
        page.stream(0).send("retry: 1\ndata: x\n\n");
        page.pump();
        // b never got an answer; a ended and waits to reconnect
        page.stream(0).end();
        page.pump();
        kept = *page.streams;
        EXPECT_FALSE(kept[1].aborted());
    }
    ASSERT_EQ(kept.size(), 2u);
    EXPECT_TRUE(kept[0].aborted());
    EXPECT_TRUE(kept[1].aborted());
    // The network may still report: it reaches nobody
    kept[1].open();
    kept[1].send("data: late\n\n");
    kept[1].end();
    kept[0].send("data: late\n\n");
}

TEST(EventSource, HandlerAttributesKeepTheirPlaceAmongListeners) {
    Page page;
    page.eval("var es = new EventSource('/events');"
              "es.onmessage = function (e) { log.push('first ' + e.data); };"
              "es.addEventListener('message', function (e) { log.push('listener ' + e.data); });"
              "es.onmessage = function (e) { log.push('second ' + e.data); };");
    page.stream(0).open();
    page.stream(0).send("data: 1\n\n");
    page.pump();
    // The new handler runs where the first one was set
    EXPECT_EQ(page.eval("take()"), "second 1|listener 1");

    // A value that is no object means none
    EXPECT_EQ(page.eval("es.onmessage = 5; es.onmessage === null"), "true");
    page.stream(0).send("data: 2\n\n");
    page.pump();
    EXPECT_EQ(page.eval("take()"), "listener 2");

    EXPECT_EQ(page.eval("var third = function (e) { log.push('third ' + e.data); };"
                        "es.onmessage = third; es.onmessage === third"), "true");
    page.stream(0).send("data: 3\n\n");
    page.pump();
    EXPECT_EQ(page.eval("take()"), "third 3|listener 3");
}

TEST(EventSource, CaptureIsPartOfAListenersIdentity) {
    Page page;
    page.eval("var es = new EventSource('/events');"
              "var f = function (e) { log.push('f ' + e.data); };"
              "es.addEventListener('message', f);"
              "es.addEventListener('message', f, true);"
              "es.addEventListener('message', f, { capture: true });");
    page.stream(0).open();
    page.stream(0).send("data: 1\n\n");
    page.pump();
    EXPECT_EQ(page.eval("take()"), "f 1|f 1");
    page.eval("es.removeEventListener('message', f);");
    page.stream(0).send("data: 2\n\n");
    page.pump();
    EXPECT_EQ(page.eval("take()"), "f 2");
    page.eval("es.removeEventListener('message', f, { capture: true });");
    page.stream(0).send("data: 3\n\n");
    page.pump();
    EXPECT_EQ(page.eval("take()"), "");
}

TEST(EventSource, EventsWaitWhileThePagesScriptsAreHeld) {
    Page page;
    page.eval("var es = watch(new EventSource('/events'));");
    page.stream(0).open();
    page.stream(0).send("data: a\n\ndata: b\n\n");
    page.script->holdScripts(true);
    page.pump();
    page.stream(0).send("data: c\n\n");
    page.pump();
    page.script->holdScripts(false);
    EXPECT_EQ(page.eval("take()"), "");
    page.pump();
    EXPECT_EQ(page.eval("take()"), "open 1|message a id=|message b id=|message c id=");
}

// ---------------------------------------------------------------------------
// The network side: HTTP response decoder, a loopback stream
// ---------------------------------------------------------------------------

namespace {

using DecoderState = HttpStreamDecoder::State;

/// Feeds `wire` to a new decoder in pieces of `piece` bytes; the body it gave
std::string decode(const std::string& wire, size_t piece, HttpStreamDecoder& decoder) {
    std::string body;
    for (size_t i = 0; i < wire.size(); i += piece) {
        decoder.feed(wire.data() + i, std::min(piece, wire.size() - i), body);
    }
    return body;
}

} // namespace

TEST(HttpStreamDecoder, ContentLength) {
    const std::string wire = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\ncontent-length: 5\r\n\r\nhelloEXTRA";
    for (size_t piece : {size_t(1), size_t(7), wire.size()}) {
        SCOPED_TRACE(piece);
        HttpStreamDecoder decoder;
        EXPECT_EQ(decoder.state(), DecoderState::Head);
        EXPECT_EQ(decode(wire, piece, decoder), "hello");
        EXPECT_EQ(decoder.state(), DecoderState::Done);
        EXPECT_EQ(decoder.status(), 200);
        EXPECT_EQ(decoder.statusText(), "OK");
        ASSERT_EQ(decoder.headers().size(), 2u);
        EXPECT_EQ(decoder.headers()[0].first, "Content-Type");
        EXPECT_EQ(decoder.headers()[0].second, "text/event-stream");
        ASSERT_EQ(decoder.headerValues("Content-Length").size(), 1u);
        EXPECT_EQ(decoder.headerValues("Content-Length")[0], "5");
        EXPECT_TRUE(decoder.headerValues("Location").empty());
    }
}

TEST(HttpStreamDecoder, Chunked) {
    const std::string wire = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                             "5\r\nhello\r\nA;ext=1\r\n0123456789\r\n0\r\nX-Trailer: 1\r\n\r\nEXTRA";
    for (size_t piece : {size_t(1), size_t(3), wire.size()}) {
        SCOPED_TRACE(piece);
        HttpStreamDecoder decoder;
        EXPECT_EQ(decode(wire, piece, decoder), "hello0123456789");
        EXPECT_EQ(decoder.state(), DecoderState::Done);
    }

    // The body is given out as its chunks come
    HttpStreamDecoder decoder;
    std::string body;
    const std::string head = "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, Chunked\r\n\r\n";
    decoder.feed(head.data(), head.size(), body);
    EXPECT_EQ(decoder.state(), DecoderState::Body);
    EXPECT_EQ(body, "");
    decoder.feed("3\r\nab", 5, body);
    EXPECT_EQ(body, "ab");
    decoder.feed("c\r\n", 3, body);
    EXPECT_EQ(body, "abc");
    EXPECT_EQ(decoder.state(), DecoderState::Body);
    // A chunked body that the connection cuts off is broken
    decoder.connectionClosed();
    EXPECT_EQ(decoder.state(), DecoderState::Failed);
}

TEST(HttpStreamDecoder, UntilTheConnectionCloses) {
    HttpStreamDecoder decoder;
    EXPECT_EQ(decode("HTTP/1.0 200 OK\nContent-Type: text/event-stream\n\nabc", 1, decoder), "abc");
    EXPECT_EQ(decoder.state(), DecoderState::Body);
    std::string more;
    decoder.feed("def", 3, more);
    EXPECT_EQ(more, "def");
    decoder.connectionClosed();
    EXPECT_EQ(decoder.state(), DecoderState::Done);
}

TEST(HttpStreamDecoder, ResponsesWithoutABody) {
    HttpStreamDecoder none;
    EXPECT_EQ(decode("HTTP/1.1 204 No Content\r\nContent-Length: 9\r\n\r\n", 1, none), "");
    EXPECT_EQ(none.state(), DecoderState::Done);
    EXPECT_EQ(none.status(), 204);
    EXPECT_EQ(none.statusText(), "No Content");

    HttpStreamDecoder empty;
    EXPECT_EQ(decode("HTTP/1.1 302 Found\r\nLocation: /next\r\nContent-Length: 0\r\n\r\n", 4, empty), "");
    EXPECT_EQ(empty.state(), DecoderState::Done);
    ASSERT_EQ(empty.headerValues("location").size(), 1u);
    EXPECT_EQ(empty.headerValues("location")[0], "/next");

    // An interim response is skipped
    HttpStreamDecoder interim;
    EXPECT_EQ(decode("HTTP/1.1 103 Early Hints\r\nLink: </a>\r\n\r\nHTTP/1.1 200\r\nContent-Length: 2\r\n\r\nok", 1, interim), "ok");
    EXPECT_EQ(interim.state(), DecoderState::Done);
    EXPECT_EQ(interim.status(), 200);
    EXPECT_EQ(interim.statusText(), "");
    EXPECT_TRUE(interim.headerValues("link").empty());
}

TEST(HttpStreamDecoder, BrokenResponses) {
    HttpStreamDecoder garbage;
    decode("garbage\r\n\r\n", 1, garbage);
    EXPECT_EQ(garbage.state(), DecoderState::Failed);

    HttpStreamDecoder badStatus;
    decode("HTTP/1.1 2x0 OK\r\n\r\n", 1, badStatus);
    EXPECT_EQ(badStatus.state(), DecoderState::Failed);

    HttpStreamDecoder badChunk;
    decode("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n", 1, badChunk);
    EXPECT_EQ(badChunk.state(), DecoderState::Failed);

    HttpStreamDecoder badLength;
    decode("HTTP/1.1 200 OK\r\nContent-Length: five\r\n\r\n", 1, badLength);
    EXPECT_EQ(badLength.state(), DecoderState::Failed);

    HttpStreamDecoder cutHead;
    decode("HTTP/1.1 200 OK\r\nContent-Type: te", 1, cutHead);
    EXPECT_EQ(cutHead.state(), DecoderState::Head);
    cutHead.connectionClosed();
    EXPECT_EQ(cutHead.state(), DecoderState::Failed);

    HttpStreamDecoder cutBody;
    EXPECT_EQ(decode("HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nabc", 1, cutBody), "abc");
    EXPECT_EQ(cutBody.state(), DecoderState::Body);
    cutBody.connectionClosed();
    EXPECT_EQ(cutBody.state(), DecoderState::Failed);
}

/// Reads the body of the wire's answer to its end
std::string readAll(EventStreamWire& wire, EventStreamWire::Read& last) {
    std::string body;
    do {
        last = wire.read(body);
    } while (last == EventStreamWire::Read::Data || last == EventStreamWire::Read::Nothing);
    return body;
}

TEST(NetworkEventStream, ReadsAChunkedStreamFromAServer) {
    std::string seen;   // the request as the server read it; read after join()
    Server server([&seen](Peer& peer) {
        seen = peer.head;
        peer.sendRaw("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n"
                     "b\r\ndata: one\n\n\r\n");
        peer.sendRaw("b\r\ndata: two\n\n\r\n0\r\n\r\n");
    });
    const auto wire = networkEventStreamWire([] { return false; });
    EventStreamWire::Request request;
    request.url = server.origin() + "/str\xC3\xA9" "am?x=1";
    // What the wire sets itself, and what would start another header, is left out
    request.headers = {{"Accept", "text/event-stream"}, {"Last-Event-ID", "7"}, {"Cache-Control", "no-cache"},
                       {"Cookie", "forged=1"}, {"Host", "other.test"}, {"X-Bad", "a\r\nInjected: 1"}};
    const EventStreamWire::Answer answer = wire->get(request);
    EXPECT_EQ(answer.error, "");
    EXPECT_EQ(answer.status, 200);
    EXPECT_EQ(answer.statusText, "OK");
    EventStreamWire::Read last;
    EXPECT_EQ(readAll(*wire, last), "data: one\n\ndata: two\n\n");
    EXPECT_EQ(last, EventStreamWire::Read::Ended);

    server.join();
    // Only ASCII goes on the request line
    EXPECT_EQ(seen.rfind("GET /str%C3%A9" "am?x=1 HTTP/1.1\r\n", 0), 0u) << seen;
    EXPECT_NE(seen.find("\r\nHost: 127.0.0.1:" + std::to_string(server.port()) + "\r\n"), std::string::npos) << seen;
    EXPECT_NE(seen.find("\r\nAccept: text/event-stream\r\n"), std::string::npos) << seen;
    EXPECT_NE(seen.find("\r\nLast-Event-ID: 7\r\n"), std::string::npos) << seen;
    // No cache may answer for the server
    EXPECT_NE(seen.find("\r\nCache-Control: no-cache\r\n"), std::string::npos) << seen;
    EXPECT_EQ(seen.find("\r\nOrigin:"), std::string::npos) << seen;
    EXPECT_EQ(seen.find("\r\nCookie:"), std::string::npos) << seen;
    EXPECT_EQ(seen.find("other.test"), std::string::npos) << seen;
    EXPECT_EQ(seen.find("Injected"), std::string::npos) << seen;
}

TEST(NetworkEventStream, TheNextRequestHasAConnectionOfItsOwn) {
    std::vector<std::string> cookies;
    Server server([&cookies](Peer& peer) {
        cookies.push_back(peer.header("Cookie"));
        peer.sendRaw(cookies.size() == 1 ? "HTTP/1.1 302 Found\r\nLocation: /next\r\nContent-Length: 3\r\n\r\nold"
                                         : "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nnew");
    }, 2);
    const auto wire = networkEventStreamWire([] { return false; });
    EventStreamWire::Request request;
    request.url = server.origin() + "/first";
    request.cookies = "sid=1";
    EXPECT_EQ(wire->get(request).status, 302);   // (whether to follow it is not the wire's to say)
    request.url = server.origin() + "/next";
    request.cookies.clear();
    EXPECT_EQ(wire->get(request).status, 200);
    EventStreamWire::Read last;
    EXPECT_EQ(readAll(*wire, last), "new");
    server.join();
    EXPECT_EQ(cookies, (std::vector<std::string>{"sid=1", ""}));
}

TEST(NetworkEventStream, ABodyThatIsCutOffIsBroken) {
    Server server([](Peer& peer) { peer.sendRaw("HTTP/1.1 200 OK\r\nContent-Length: 30\r\n\r\ndata: x\n\n"); });
    const auto wire = networkEventStreamWire([] { return false; });
    EventStreamWire::Request request;
    request.url = server.origin() + "/";
    ASSERT_EQ(wire->get(request).status, 200);
    EventStreamWire::Read last;
    EXPECT_EQ(readAll(*wire, last), "data: x\n\n");
    EXPECT_EQ(last, EventStreamWire::Read::Broken);
}

TEST(NetworkEventStream, ACompressedStreamIsRefused) {
    Server server([](Peer& peer) {
        peer.sendRaw("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nContent-Encoding: gzip\r\n"
                     "Content-Length: 3\r\n\r\nabc");
    });
    const auto wire = networkEventStreamWire([] { return false; });
    EventStreamWire::Request request;
    request.url = server.origin() + "/";
    const EventStreamWire::Answer answer = wire->get(request);
    EXPECT_EQ(answer.status, 0);
    EXPECT_NE(answer.error, "");
}

TEST(NetworkEventStream, ARefusedConnectionIsANetworkError) {
    // A port nobody listens on: it was free a moment ago
    std::string origin;
    {
        Server server([](Peer&) {}, 0);
        origin = server.origin();
    }
    const auto wire = networkEventStreamWire([] { return false; });
    EventStreamWire::Request request;
    request.url = origin + "/stream";
    const EventStreamWire::Answer answer = wire->get(request);
    EXPECT_NE(answer.error, "");
    EXPECT_EQ(answer.status, 0);
}

TEST(NetworkEventStream, ATlsHandshakeThatNeverEndsHoldsNobody) {
    Server server(neverEndingTls, 1, false);
    std::atomic<bool> cancelled{false};
    const auto wire = networkEventStreamWire([&cancelled] { return cancelled.load(); });
    EventStreamWire::Request request;
    request.url = "https" + server.origin().substr(4) + "/";
    std::thread closes([&cancelled] {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        cancelled.store(true);
    });
    const auto started = std::chrono::steady_clock::now();
    EXPECT_EQ(wire->get(request).status, 0);
    EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds(3));
    closes.join();
}

namespace {

/// An event stream over TLS whose server then sends only records without data
Server endlessRecords(bool reads) {
    (void)TestCertificate::get();
    return Server([reads](Peer& peer) {
        TlsPeer tls(peer);
        if (!tls.readHead()) return;
        tls.send("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n\r\n");
        tls.sendKeyUpdates(reads);
    }, 1, false);
}

} // namespace

TEST(NetworkEventStream, RecordsWithoutDataHoldNobody) {
    Server server = endlessRecords(true);
    std::atomic<bool> cancelled{false};
    const auto wire = networkEventStreamWire([&cancelled] { return cancelled.load(); });
    EventStreamWire::Request request;
    request.url = "https://localhost:" + std::to_string(server.port()) + "/";
    ASSERT_EQ(wire->get(request).status, 200);
    std::thread closes([&cancelled] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        cancelled.store(true);
    });
    const auto started = std::chrono::steady_clock::now();
    std::string body;
    EventStreamWire::Read read;
    while ((read = wire->read(body)) == EventStreamWire::Read::Nothing) {}
    EXPECT_EQ(read, EventStreamWire::Read::Broken);
    EXPECT_TRUE(cancelled.load());
    EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds(4));
    closes.join();
}

TEST(NetworkEventStream, AServerThatTakesNoAnswersIsWaitedFor) {
    Server server = endlessRecords(false);
    const auto wire = networkEventStreamWire([] { return false; });
    EventStreamWire::Request request;
    request.url = "https://localhost:" + std::to_string(server.port()) + "/";
    ASSERT_EQ(wire->get(request).status, 200);
    // Once nothing more fits between the two, the reads are far apart
    int reads = 1000;
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(kFillSeconds);
    while (reads > 20 && std::chrono::steady_clock::now() < end) {
        reads = 0;
        const auto second = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        std::string body;
        for (; std::chrono::steady_clock::now() < second; ++reads) ASSERT_EQ(wire->read(body), EventStreamWire::Read::Nothing);
    }
    EXPECT_LE(reads, 20);
}

TEST(NetworkEventStream, OneNobodyWantsAnyMoreEnds) {
    std::atomic<bool> cancelled{false};
    Server server([&cancelled](Peer& peer) {
        peer.sendRaw("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n\r\n");
        cancelled.store(true);
        peer.readFrame();   // returns when the client hangs up
    });
    auto wire = networkEventStreamWire([&cancelled] { return cancelled.load(); });
    EventStreamWire::Request request;
    request.url = server.origin() + "/";
    wire->get(request);
    std::string body;
    while (!cancelled.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    EXPECT_EQ(wire->read(body), EventStreamWire::Read::Broken);
    wire.reset();
    server.join();
}

// ---------------------------------------------------------------------------
// navigator.sendBeacon
// ---------------------------------------------------------------------------

namespace {

struct BeaconPage : Page {
    struct Sent {
        FetchRequest request;
        FetchDone done;
    };
    std::shared_ptr<std::vector<Sent>> sent = std::make_shared<std::vector<Sent>>();

    BeaconPage() {
        // Records the request; it stays "in flight" until the test completes it
        script->setFetchHandler([list = sent](const FetchRequest& request, FetchDone done) {
            list->push_back({request, std::move(done)});
        });
    }

    void complete(size_t index) {
        FetchResponse response;
        response.status = 204;
        sent->at(index).done(std::move(response));
    }
};

} // namespace

TEST(SendBeacon, StringBody) {
    BeaconPage page;
    EXPECT_EQ(page.eval("typeof navigator.sendBeacon"), "function");
    EXPECT_EQ(page.eval("navigator.sendBeacon('/log?a=1#frag', 'h\\u00e9llo')"), "true");
    ASSERT_EQ(page.sent->size(), 1u);
    const FetchRequest& request = page.sent->at(0).request;
    EXPECT_EQ(request.method, "POST");
    EXPECT_EQ(request.url, "https://example.test/log?a=1");
    EXPECT_EQ(request.body, "h\xC3\xA9llo");
    EXPECT_EQ(header(request, "Content-Type"), "text/plain;charset=UTF-8");
    EXPECT_EQ(request.mode, "no-cors");
    EXPECT_EQ(request.credentials, "include");
    EXPECT_TRUE(request.keepalive);
    EXPECT_EQ(request.initiator, "https://example.test/app/index.html");
}

TEST(SendBeacon, NoBody) {
    BeaconPage page;
    EXPECT_EQ(page.eval("[navigator.sendBeacon('/a'), navigator.sendBeacon('/b', null),"
                        " navigator.sendBeacon('/c', undefined)].join()"), "true,true,true");
    ASSERT_EQ(page.sent->size(), 3u);
    for (const auto& sent : *page.sent) {
        EXPECT_EQ(sent.request.method, "POST");
        EXPECT_TRUE(sent.request.body.empty());
        EXPECT_EQ(header(sent.request, "Content-Type"), "<none>");
        EXPECT_EQ(sent.request.mode, "no-cors");
    }
}

TEST(SendBeacon, BodyTypes) {
    BeaconPage page;
    EXPECT_EQ(page.eval("navigator.sendBeacon('/log', new URLSearchParams('a=1&b=two'))"), "true");
    EXPECT_EQ(page.eval("navigator.sendBeacon('/log', new Blob(['{\"n\":1}'], { type: 'application/json' }))"), "true");
    EXPECT_EQ(page.eval("navigator.sendBeacon('/log', new Blob(['plain'], { type: 'text/plain' }))"), "true");
    EXPECT_EQ(page.eval("navigator.sendBeacon('/log', new Blob(['untyped']))"), "true");
    EXPECT_EQ(page.eval("navigator.sendBeacon('/log', new Uint8Array([0, 1, 255, 65]).buffer)"), "true");
    EXPECT_EQ(page.eval("navigator.sendBeacon('/log', new Uint8Array([66, 67]))"), "true");
    EXPECT_EQ(page.eval("var form = new FormData(); form.append('k', 'v'); navigator.sendBeacon('/log', form)"), "true");
    ASSERT_EQ(page.sent->size(), 7u);

    const FetchRequest& params = page.sent->at(0).request;
    EXPECT_EQ(params.body, "a=1&b=two");
    EXPECT_EQ(header(params, "Content-Type"), "application/x-www-form-urlencoded;charset=UTF-8");
    EXPECT_EQ(params.mode, "no-cors");

    // A type no form can send makes the beacon a CORS request
    const FetchRequest& json = page.sent->at(1).request;
    EXPECT_EQ(json.body, "{\"n\":1}");
    EXPECT_EQ(header(json, "Content-Type"), "application/json");
    EXPECT_EQ(json.mode, "cors");

    const FetchRequest& plain = page.sent->at(2).request;
    EXPECT_EQ(plain.body, "plain");
    EXPECT_EQ(header(plain, "Content-Type"), "text/plain");
    EXPECT_EQ(plain.mode, "no-cors");

    const FetchRequest& untyped = page.sent->at(3).request;
    EXPECT_EQ(untyped.body, "untyped");
    EXPECT_EQ(header(untyped, "Content-Type"), "<none>");
    EXPECT_EQ(untyped.mode, "no-cors");

    const FetchRequest& buffer = page.sent->at(4).request;
    EXPECT_EQ(buffer.body, std::string("\x00\x01\xFF\x41", 4));
    EXPECT_EQ(header(buffer, "Content-Type"), "<none>");
    EXPECT_EQ(buffer.mode, "no-cors");

    const FetchRequest& view = page.sent->at(5).request;
    EXPECT_EQ(view.body, "BC");
    EXPECT_EQ(header(view, "Content-Type"), "<none>");

    const FetchRequest& form = page.sent->at(6).request;
    const std::string formType = header(form, "Content-Type");
    EXPECT_EQ(formType.rfind("multipart/form-data; boundary=", 0), 0u) << formType;
    EXPECT_NE(form.body.find("name=\"k\""), std::string::npos);
    EXPECT_EQ(form.mode, "no-cors");
    for (const auto& sent : *page.sent) {
        EXPECT_EQ(sent.request.credentials, "include");
        EXPECT_TRUE(sent.request.keepalive);
    }
}

TEST(SendBeacon, SixtyFourKibibytesAtMost) {
    BeaconPage page;
    EXPECT_EQ(page.eval("navigator.sendBeacon('/log', 'x'.repeat(65537))"), "false");
    EXPECT_TRUE(page.sent->empty());
    EXPECT_EQ(page.eval("navigator.sendBeacon('/log', 'x'.repeat(65536))"), "true");
    ASSERT_EQ(page.sent->size(), 1u);
    EXPECT_EQ(page.sent->at(0).request.body.size(), 65536u);
    // That one is not sent yet: there is no room for another byte
    EXPECT_EQ(page.eval("navigator.sendBeacon('/log', 'y')"), "false");
    EXPECT_EQ(page.eval("navigator.sendBeacon('/log')"), "true");
    EXPECT_EQ(page.sent->size(), 2u);
    page.complete(0);
    EXPECT_EQ(page.eval("navigator.sendBeacon('/log', 'y')"), "true");
    EXPECT_EQ(page.sent->size(), 3u);
}

TEST(SendBeacon, TheLimitCountsBeaconsInFlightTogether) {
    BeaconPage page;
    EXPECT_EQ(page.eval("navigator.sendBeacon('/log', 'x'.repeat(40000))"), "true");
    EXPECT_EQ(page.eval("navigator.sendBeacon('/log', 'x'.repeat(40000))"), "false");
    EXPECT_EQ(page.eval("navigator.sendBeacon('/log', 'x'.repeat(25536))"), "true");
    EXPECT_EQ(page.sent->size(), 2u);
    page.complete(0);
    EXPECT_EQ(page.eval("navigator.sendBeacon('/log', 'x'.repeat(40000))"), "true");
    EXPECT_EQ(page.sent->size(), 3u);
}

TEST(SendBeacon, ARequestDroppedWithoutAnAnswerStopsCounting) {
    BeaconPage page;
    EXPECT_EQ(page.eval("navigator.sendBeacon('/log', 'x'.repeat(65536))"), "true");
    EXPECT_EQ(page.eval("navigator.sendBeacon('/log', 'y')"), "false");
    // The handler gives the request up and never answers
    page.sent->clear();
    EXPECT_EQ(page.eval("navigator.sendBeacon('/log', 'y')"), "true");
    // An answer counts once, however often it is given
    page.complete(0);
    page.complete(0);
    EXPECT_EQ(page.eval("navigator.sendBeacon('/log', 'x'.repeat(65536))"), "true");
    EXPECT_EQ(page.eval("navigator.sendBeacon('/log', 'y')"), "false");
}

TEST(SendBeacon, Errors) {
    BeaconPage page;
    EXPECT_EQ(page.eval("var r; try { navigator.sendBeacon(); r = 'no error'; } catch (e) { r = e.name; } r"), "TypeError");
    EXPECT_EQ(page.eval("try { navigator.sendBeacon('ftp://example.test/x', 'd'); r = 'no error'; } catch (e) { r = e.name; } r"),
              "TypeError");
    EXPECT_EQ(page.eval("try { navigator.sendBeacon('data:text/plain,x', 'd'); r = 'no error'; } catch (e) { r = e.name; } r"),
              "TypeError");
    EXPECT_TRUE(page.sent->empty());
}

TEST(SendBeacon, WithoutANetworkNothingIsQueued) {
    Page page;
    EXPECT_EQ(page.eval("navigator.sendBeacon('/log', 'data')"), "false");
}

TEST(SendBeacon, AResponseAfterThePageIsGone) {
    std::vector<BeaconPage::Sent> kept;
    {
        BeaconPage page;
        EXPECT_EQ(page.eval("navigator.sendBeacon('/log', 'bye')"), "true");
        kept = *page.sent;
    }
    ASSERT_EQ(kept.size(), 1u);
    FetchResponse response;
    response.status = 204;
    kept[0].done(std::move(response));
}
