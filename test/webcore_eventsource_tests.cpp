// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * webcore_eventsource_tests.cpp - Server-sent events and beacons
 * (scripting/eventsource_parser.cpp, scripting/eventsource_bindings.cpp):
 * the text/event-stream parser on its own, then EventSource over a stream
 * the test feeds, navigator.sendBeacon over a recording fetch handler, and
 * the network side (scripting/eventsource_stream.cpp): the HTTP response
 * decoder byte by byte, the CORS check, and a stream from a server on the
 * loopback interface.
 */

#include <gtest/gtest.h>

#include "browser/dom.hpp"
#include "html/html_parser.hpp"
#include "scripting/eventsource_bindings.hpp"
#include "scripting/eventsource_parser.hpp"
#include "scripting/eventsource_stream.hpp"
#include "scripting/script_context.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
// Should a header above have brought in windows.h without NOMINMAX
#  undef min
#  undef max
#else
#  include <arpa/inet.h>
#  include <netinet/in.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

// Viewport size the layout engine reads (zepra_browser.cpp defines these)
int g_width = 1280;
int g_height = 800;

using namespace Zepra::WebCore;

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

/// One request the page's EventSource made, and the way to answer it
struct Stream {
    FetchRequest request;
    EventStreamCallbacks callbacks;

    void open(int status = 200, const std::string& contentType = "text/event-stream",
              const std::string& finalUrl = std::string()) const {
        FetchResponse head;
        head.status = status;
        head.statusText = status == 200 ? "OK" : "";
        head.url = finalUrl.empty() ? request.url : finalUrl;
        if (!contentType.empty()) head.headers = {{"Content-Type", contentType}};
        callbacks.opened(std::move(head));
    }
    void networkError() const {
        FetchResponse head;
        head.error = "Connection refused";
        callbacks.opened(std::move(head));
    }
    void send(const std::string& bytes) const { callbacks.data(bytes); }
    void end() const { callbacks.closed(std::string()); }
    bool aborted() const { return request.aborted && request.aborted->load(); }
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
            setEventStreamHandler(*script, [list = streams](const FetchRequest& request, EventStreamCallbacks callbacks) {
                list->push_back({request, std::move(callbacks)});
            });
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
    const FetchRequest& request = page.stream(0).request;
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
    EXPECT_FALSE(page.stream(0).aborted());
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
    EXPECT_EQ(page.stream(0).request.credentials, "include");
    EXPECT_EQ(page.stream(0).request.mode, "cors");
    // To another origin only the safelisted Accept goes: no preflight
    EXPECT_EQ(header(page.stream(0).request, "Accept"), "text/event-stream");
    EXPECT_EQ(header(page.stream(0).request, "Cache-Control"), "<none>");
    EXPECT_EQ(page.stream(1).request.credentials, "same-origin");
    EXPECT_EQ(page.stream(2).request.credentials, "same-origin");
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

    page.stream(0).open(200, "text/event-stream; charset=utf-8");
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
    page.stream(0).open(200, "text/event-stream", "https://feeds.other.test:8443/stream");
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
    const FetchRequest& again = page.stream(1).request;
    EXPECT_EQ(again.url, "https://example.test/events");
    EXPECT_EQ(header(again, "Last-Event-ID"), "42");
    EXPECT_EQ(header(again, "Accept"), "text/event-stream");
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
    EXPECT_EQ(header(page.stream(2).request, "Last-Event-ID"), "<none>");

    page.stream(2).open();
    page.pump();
    EXPECT_EQ(page.eval("take()"), "open 1");
}

TEST(EventSource, WrongStatusOrTypeFailsWithoutReconnecting) {
    struct Case { int status; const char* type; };
    const Case cases[] = {{204, "text/event-stream"}, {404, "text/event-stream"}, {500, "text/event-stream"},
                          {200, "text/plain"}, {200, "application/json"}, {200, ""}, {200, "text/event-streams"}};
    for (const Case& c : cases) {
        SCOPED_TRACE(std::to_string(c.status) + " " + c.type);
        Page page;
        page.eval("var es = watch(new EventSource('/events'));");
        page.stream(0).open(c.status, c.type);
        page.stream(0).send("retry: 1\ndata: never\n\n");
        page.stream(0).end();
        page.pump();
        EXPECT_EQ(page.eval("take()"), "error 2");
        EXPECT_EQ(page.eval("es.readyState"), "2");
        EXPECT_TRUE(page.stream(0).aborted());
        page.pumpFor(30);
        EXPECT_EQ(page.streams->size(), 1u);
        EXPECT_EQ(page.eval("take()"), "");
        EXPECT_EQ(openEventSourceCount(*page.script), 0u);
    }
}

TEST(EventSource, ContentTypeIsComparedAsAMimeType) {
    Page page;
    page.eval("var es = watch(new EventSource('/events'));");
    page.stream(0).open(200, "  Text/Event-Stream ;charset=UTF-8");
    page.pump();
    EXPECT_EQ(page.eval("take()"), "open 1");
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

TEST(EventSource, WithoutAStreamHandlerTheFetchHandlerAnswers) {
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
// The network side: HTTP response decoder, CORS check, a loopback stream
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

TEST(EventStreamCors, AllowOriginAndCredentials) {
    const std::string origin = "https://example.test";
    // Without credentials: the wildcard or the origin itself
    EXPECT_TRUE(eventStreamCorsAllows({"*"}, {}, origin, false));
    EXPECT_TRUE(eventStreamCorsAllows({origin}, {}, origin, false));
    EXPECT_FALSE(eventStreamCorsAllows({}, {}, origin, false));
    EXPECT_FALSE(eventStreamCorsAllows({"https://other.test"}, {}, origin, false));
    EXPECT_FALSE(eventStreamCorsAllows({"https://EXAMPLE.test"}, {}, origin, false));
    EXPECT_FALSE(eventStreamCorsAllows({origin, origin}, {}, origin, false));
    EXPECT_FALSE(eventStreamCorsAllows({origin + ", https://other.test"}, {}, origin, false));
    // With credentials: the origin itself and Access-Control-Allow-Credentials: true
    EXPECT_TRUE(eventStreamCorsAllows({origin}, {"true"}, origin, true));
    EXPECT_FALSE(eventStreamCorsAllows({"*"}, {"true"}, origin, true));
    EXPECT_FALSE(eventStreamCorsAllows({origin}, {}, origin, true));
    EXPECT_FALSE(eventStreamCorsAllows({origin}, {"True"}, origin, true));
    // After a redirect across origins the request's origin is "null"
    EXPECT_TRUE(eventStreamCorsAllows({"null"}, {}, "null", false));
    EXPECT_FALSE(eventStreamCorsAllows({origin}, {}, "null", false));
}

namespace {

/// What a stream handler reported, collected from its thread
struct Reported {
    std::mutex mutex;
    std::condition_variable changed;
    bool opened = false;
    bool closed = false;
    FetchResponse head;
    std::string data;
    std::string closeError;

    EventStreamCallbacks callbacks(const std::shared_ptr<Reported>& self) {
        EventStreamCallbacks out;
        out.opened = [self](FetchResponse response) {
            std::lock_guard<std::mutex> lock(self->mutex);
            self->opened = true;
            self->head = std::move(response);
            self->changed.notify_all();
        };
        out.data = [self](std::string bytes) {
            std::lock_guard<std::mutex> lock(self->mutex);
            self->data += bytes;
            self->changed.notify_all();
        };
        out.closed = [self](std::string error) {
            std::lock_guard<std::mutex> lock(self->mutex);
            self->closed = true;
            self->closeError = std::move(error);
            self->changed.notify_all();
        };
        return out;
    }

    bool waitFor(const std::function<bool()>& condition) {
        std::unique_lock<std::mutex> lock(mutex);
        return changed.wait_for(lock, std::chrono::seconds(20), condition);
    }
};

// The loopback server's sockets. A socket is an int on every platform, as in
// the code under test: Winsock's SOCKET is cast, INVALID_SOCKET comes out -1.
#ifdef _WIN32
const int kSendFlags = 0;
void startSockets() {
    static std::once_flag once;
    std::call_once(once, [] {
        WSADATA data;
        WSAStartup(MAKEWORD(2, 2), &data);
    });
}
void closeSocket(int fd) { ::closesocket(static_cast<SOCKET>(fd)); }
#else
const int kSendFlags = MSG_NOSIGNAL;
void startSockets() {}
void closeSocket(int fd) { ::close(fd); }
#endif

/// A socket listening on a free port of the loopback interface, or -1
int listenOnLoopback(int& port) {
    startSockets();
    const int fd = static_cast<int>(::socket(AF_INET, SOCK_STREAM, 0));
    if (fd < 0) return -1;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    socklen_t length = sizeof(address);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 || ::listen(fd, 4) != 0 ||
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
        closeSocket(fd);
        return -1;
    }
    port = ntohs(address.sin_port);
    return fd;
}

/// The next client of `listener`, or -1
int acceptClient(int listener) { return static_cast<int>(::accept(listener, nullptr, nullptr)); }

/// Ends an accept() on `listener` that nobody connected to
void endAccept(int listener, int port) {
#ifdef _WIN32
    // Winsock does not wake accept() by shutdown(): a client that connects and
    // leaves at once does. A server that already has its client never sees it.
    (void)listener;
    const SOCKET client = ::socket(AF_INET, SOCK_STREAM, 0);
    if (client == INVALID_SOCKET) return;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(static_cast<u_short>(port));
    ::connect(client, reinterpret_cast<sockaddr*>(&address), sizeof(address));
    ::closesocket(client);
#else
    (void)port;
    ::shutdown(listener, SHUT_RDWR);
#endif
}

void sendAll(int fd, const std::string& bytes) {
    size_t sent = 0;
    while (sent < bytes.size()) {
        const auto n = ::send(fd, bytes.data() + sent, bytes.size() - sent, kSendFlags);
        if (n <= 0) return;
        sent += static_cast<size_t>(n);
    }
}

} // namespace

TEST(NetworkEventStream, ReadsAChunkedStreamFromAServer) {
    int port = 0;
    const int listener = listenOnLoopback(port);
    ASSERT_GE(listener, 0);
    std::string seen;   // the request as the server read it; read after join()
    std::thread server([listener, &seen] {
        const int client = acceptClient(listener);
        if (client < 0) return;
        char buffer[2048];
        while (seen.find("\r\n\r\n") == std::string::npos) {
            const auto n = ::recv(client, buffer, sizeof(buffer), 0);
            if (n <= 0) break;
            seen.append(buffer, static_cast<size_t>(n));
        }
        sendAll(client, "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n"
                        "b\r\ndata: one\n\n\r\n");
        sendAll(client, "b\r\ndata: two\n\n\r\n0\r\n\r\n");
        closeSocket(client);
    });

    const std::string origin = "http://127.0.0.1:" + std::to_string(port);
    FetchRequest request;
    request.url = origin + "/stream?x=1";
    request.initiator = origin + "/page.html";
    request.headers = {{"Accept", "text/event-stream"}, {"Last-Event-ID", "7"}};
    request.credentials = "omit";
    request.aborted = std::make_shared<std::atomic<bool>>(false);
    auto reported = std::make_shared<Reported>();
    networkEventStreamHandler()(request, reported->callbacks(reported));

    const bool done = reported->waitFor([&] { return reported->closed || (reported->opened && !reported->head.error.empty()); });
    request.aborted->store(true);
    endAccept(listener, port);
    server.join();
    closeSocket(listener);
    ASSERT_TRUE(done);
    std::lock_guard<std::mutex> lock(reported->mutex);
    EXPECT_EQ(reported->head.error, "");
    EXPECT_EQ(reported->head.status, 200);
    EXPECT_EQ(reported->head.statusText, "OK");
    EXPECT_EQ(reported->head.url, origin + "/stream?x=1");
    EXPECT_EQ(reported->data, "data: one\n\ndata: two\n\n");
    EXPECT_TRUE(reported->closed);
    EXPECT_EQ(reported->closeError, "");

    EXPECT_EQ(seen.rfind("GET /stream?x=1 HTTP/1.1\r\n", 0), 0u) << seen;
    EXPECT_NE(seen.find("\r\nHost: 127.0.0.1:" + std::to_string(port) + "\r\n"), std::string::npos) << seen;
    EXPECT_NE(seen.find("\r\nAccept: text/event-stream\r\n"), std::string::npos) << seen;
    EXPECT_NE(seen.find("\r\nLast-Event-ID: 7\r\n"), std::string::npos) << seen;
    // No cache may answer for the server
    EXPECT_NE(seen.find("\r\nCache-Control: no-cache\r\n"), std::string::npos) << seen;
    // Within the page's origin no Origin header goes, and without credentials no cookies
    EXPECT_EQ(seen.find("\r\nOrigin:"), std::string::npos) << seen;
    EXPECT_EQ(seen.find("\r\nCookie:"), std::string::npos) << seen;
}

TEST(NetworkEventStream, AnotherOriginMustAllowThePage) {
    int port = 0;
    const int listener = listenOnLoopback(port);
    ASSERT_GE(listener, 0);
    std::string seen;
    std::thread server([listener, &seen] {
        const int client = acceptClient(listener);
        if (client < 0) return;
        char buffer[2048];
        while (seen.find("\r\n\r\n") == std::string::npos) {
            const auto n = ::recv(client, buffer, sizeof(buffer), 0);
            if (n <= 0) break;
            seen.append(buffer, static_cast<size_t>(n));
        }
        // No Access-Control-Allow-Origin
        sendAll(client, "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nContent-Length: 14\r\n\r\ndata: secret\n\n");
        closeSocket(client);
    });

    FetchRequest request;
    request.url = "http://127.0.0.1:" + std::to_string(port) + "/str\xC3\xA9" "am";
    request.initiator = "http://page.test/index.html";
    request.headers = {{"Accept", "text/event-stream"}};
    request.credentials = "same-origin";
    request.aborted = std::make_shared<std::atomic<bool>>(false);
    auto reported = std::make_shared<Reported>();
    networkEventStreamHandler()(request, reported->callbacks(reported));

    const bool done = reported->waitFor([&] { return reported->opened; });
    request.aborted->store(true);
    endAccept(listener, port);
    server.join();
    closeSocket(listener);
    ASSERT_TRUE(done);
    std::lock_guard<std::mutex> lock(reported->mutex);
    // The page learns nothing of the response
    EXPECT_NE(reported->head.error, "");
    EXPECT_EQ(reported->head.status, 0);
    EXPECT_EQ(reported->data, "");
    EXPECT_NE(seen.find("\r\nOrigin: http://page.test\r\n"), std::string::npos) << seen;
    EXPECT_EQ(seen.find("\r\nCookie:"), std::string::npos) << seen;
    // Only ASCII goes on the request line
    EXPECT_EQ(seen.rfind("GET /str%C3%A9" "am HTTP/1.1\r\n", 0), 0u) << seen;
}

// The browser says which cookies go with a stream, and takes those it sets
TEST(NetworkEventStream, CookiesComeFromThePolicy) {
    int port = 0;
    const int listener = listenOnLoopback(port);
    ASSERT_GE(listener, 0);
    std::string seen;
    std::thread server([listener, &seen] {
        const int client = acceptClient(listener);
        if (client < 0) return;
        char buffer[2048];
        while (seen.find("\r\n\r\n") == std::string::npos) {
            const auto n = ::recv(client, buffer, sizeof(buffer), 0);
            if (n <= 0) break;
            seen.append(buffer, static_cast<size_t>(n));
        }
        sendAll(client, "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nSet-Cookie: a=1\r\nSet-Cookie: b=2\r\n"
                        "Content-Length: 11\r\n\r\ndata: one\n\n");
        closeSocket(client);
    });

    const std::string origin = "http://127.0.0.1:" + std::to_string(port);
    std::mutex mutex;
    std::vector<std::string> stored;
    EventStreamPolicy policy;
    policy.cookiesFor = [](const std::string& url, const std::string& credentials) {
        return "sid=" + credentials + url.substr(url.rfind('/'));
    };
    policy.storeCookies = [&](const std::string&, const std::string&, const std::vector<std::string>& setCookies) {
        std::lock_guard<std::mutex> lock(mutex);
        stored = setCookies;
    };
    FetchRequest request;
    request.url = origin + "/stream";
    request.initiator = origin + "/";
    request.credentials = "same-origin";
    request.aborted = std::make_shared<std::atomic<bool>>(false);
    auto reported = std::make_shared<Reported>();
    networkEventStreamHandler(policy)(request, reported->callbacks(reported));
    const bool done = reported->waitFor([&] { return reported->closed; });
    request.aborted->store(true);
    endAccept(listener, port);
    server.join();
    closeSocket(listener);
    ASSERT_TRUE(done);
    EXPECT_NE(seen.find("\r\nCookie: sid=same-origin/stream\r\n"), std::string::npos) << seen;
    std::lock_guard<std::mutex> lock(mutex);
    EXPECT_EQ(stored, (std::vector<std::string>{"a=1", "b=2"}));
}

TEST(NetworkEventStream, ARefusedConnectionIsANetworkError) {
    // A port nobody listens on: it was free a moment ago
    int port = 0;
    const int listener = listenOnLoopback(port);
    ASSERT_GE(listener, 0);
    closeSocket(listener);

    FetchRequest request;
    request.url = "http://127.0.0.1:" + std::to_string(port) + "/stream";
    request.initiator = "http://127.0.0.1:" + std::to_string(port) + "/";
    request.credentials = "omit";
    request.aborted = std::make_shared<std::atomic<bool>>(false);
    auto reported = std::make_shared<Reported>();
    networkEventStreamHandler()(request, reported->callbacks(reported));
    ASSERT_TRUE(reported->waitFor([&] { return reported->opened; }));
    std::lock_guard<std::mutex> lock(reported->mutex);
    EXPECT_NE(reported->head.error, "");
    EXPECT_FALSE(reported->closed);
}

TEST(NetworkEventStream, AnHttpsPageGetsNoHttpStream) {
    FetchRequest request;
    request.url = "http://127.0.0.1:9/stream";
    request.initiator = "https://example.test/";
    request.aborted = std::make_shared<std::atomic<bool>>(false);
    auto reported = std::make_shared<Reported>();
    networkEventStreamHandler()(request, reported->callbacks(reported));
    ASSERT_TRUE(reported->waitFor([&] { return reported->opened; }));
    std::lock_guard<std::mutex> lock(reported->mutex);
    EXPECT_NE(reported->head.error, "");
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
