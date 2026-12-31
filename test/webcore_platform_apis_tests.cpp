// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * webcore_platform_apis_tests.cpp - The smaller platform APIs
 * (scripting/platform_apis_*.cpp): the hub's channel routing and lock
 * manager, the stream codec, and from script BroadcastChannel across pages
 * and workers, navigator.locks, CompressionStream and DecompressionStream,
 * navigator.clipboard, navigator.storage, navigator.permissions,
 * navigator.onLine and structuredClone with { transfer }.
 */

#include <gtest/gtest.h>

#include "browser/dom.hpp"
#include "html/html_parser.hpp"
#include "scripting/platform_apis_compression.hpp"
#include "scripting/platform_apis_hub.hpp"
#include "scripting/script_context.hpp"

#include "page_services_for_tests.hpp"

#include <algorithm>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

// Viewport size the layout engine reads (zepra_browser.cpp defines these)
int g_width = 1280;
int g_height = 800;

using namespace Zepra::WebCore;

namespace {

// ---------------------------------------------------------------------------
// The hub, without script
// ---------------------------------------------------------------------------

struct FakeClient : PlatformClient {
    PlatformHub& hub;
    uint64_t id = 0;
    std::vector<std::string> log;
    std::function<void()> onAnswer;   // runs inside lockAnswer

    explicit FakeClient(PlatformHub& on, const std::string& name = "someone") : hub(on), id(on.addClient(this, name)) {}
    ~FakeClient() override { hub.removeClient(id); }

    void channelMessage(uint64_t channel, const ClonedMessage&, const std::string& origin) override {
        log.push_back("message " + std::to_string(channel) + " from " + origin);
    }
    void lockAnswer(uint64_t request, LockAnswer answer) override {
        const char* name = answer == LockAnswer::Granted ? "granted" : answer == LockAnswer::NotAvailable ? "unavailable" : "stolen";
        log.push_back(std::string(name) + " " + std::to_string(request));
        if (onAnswer) onAnswer();
    }
    void onlineChanged(bool online) override { log.push_back(online ? "online" : "offline"); }

    std::string joined() const {
        std::string out;
        for (const std::string& line : log) out += (out.empty() ? "" : "; ") + line;
        return out;
    }
};

class Hub : public ::testing::Test {
protected:
    PlatformHub hub;
    const std::string key = "https://example.test";
};

TEST_F(Hub, ChannelMessageReachesEveryOtherChannelOfTheNameAndKey) {
    FakeClient a{hub}, b{hub}, other{hub};
    const uint64_t sender = hub.openChannel(a.id, key, "news");
    const uint64_t sameClient = hub.openChannel(a.id, key, "news");
    const uint64_t peer = hub.openChannel(b.id, key, "news");
    hub.openChannel(b.id, key, "sports");
    hub.openChannel(other.id, "https://other.test", "news");

    EXPECT_TRUE(hub.postToChannel(a.id, sender, nullptr, key));
    EXPECT_EQ(a.joined(), "message " + std::to_string(sameClient) + " from " + key);
    EXPECT_EQ(b.joined(), "message " + std::to_string(peer) + " from " + key);
    EXPECT_TRUE(other.log.empty());
}

TEST_F(Hub, ClosedOrForeignChannelCannotPostAndGetsNothing) {
    FakeClient a{hub}, b{hub};
    hub.openChannel(a.id, key, "another");   // (so that the next one's number is none of b's)
    const uint64_t first = hub.openChannel(a.id, key, "n");
    const uint64_t second = hub.openChannel(b.id, key, "n");
    EXPECT_FALSE(hub.postToChannel(b.id, first, nullptr, key));   // not b's channel
    hub.closeChannel(b.id, second);
    EXPECT_FALSE(hub.postToChannel(b.id, second, nullptr, key));
    EXPECT_TRUE(hub.postToChannel(a.id, first, nullptr, key));
    EXPECT_TRUE(b.log.empty());
    EXPECT_TRUE(a.log.empty());
}

TEST_F(Hub, ExclusiveLocksAreGrantedInRequestOrder) {
    FakeClient a{hub, "A"}, b{hub, "B"};
    const uint64_t first = hub.requestLock(a.id, key, "res", false, false, false);
    const uint64_t second = hub.requestLock(b.id, key, "res", false, false, false);
    const uint64_t third = hub.requestLock(a.id, key, "res", false, false, false);
    EXPECT_EQ(a.joined(), "granted " + std::to_string(first));
    EXPECT_TRUE(b.log.empty());

    LockSnapshot snapshot = hub.queryLocks(key);
    ASSERT_EQ(snapshot.held.size(), 1u);
    ASSERT_EQ(snapshot.pending.size(), 2u);
    EXPECT_EQ(snapshot.held[0].name, "res");
    EXPECT_FALSE(snapshot.held[0].shared);
    EXPECT_EQ(snapshot.held[0].clientId, "A");
    EXPECT_EQ(snapshot.pending[0].clientId, "B");

    hub.releaseLock(a.id, first);
    EXPECT_EQ(b.joined(), "granted " + std::to_string(second));
    hub.releaseLock(b.id, second);
    EXPECT_EQ(a.joined(), "granted " + std::to_string(first) + "; granted " + std::to_string(third));
    hub.releaseLock(a.id, third);
    EXPECT_TRUE(hub.queryLocks(key).held.empty());
}

TEST_F(Hub, SharedLocksAreHeldTogetherButNotPastAWaitingExclusive) {
    FakeClient a{hub}, b{hub}, c{hub};
    const uint64_t s1 = hub.requestLock(a.id, key, "res", true, false, false);
    const uint64_t s2 = hub.requestLock(b.id, key, "res", true, false, false);
    const uint64_t x = hub.requestLock(c.id, key, "res", false, false, false);
    const uint64_t s3 = hub.requestLock(a.id, key, "res", true, false, false);
    EXPECT_EQ(a.joined(), "granted " + std::to_string(s1));
    EXPECT_EQ(b.joined(), "granted " + std::to_string(s2));
    EXPECT_TRUE(c.log.empty());

    hub.releaseLock(a.id, s1);
    EXPECT_TRUE(c.log.empty());
    hub.releaseLock(b.id, s2);
    EXPECT_EQ(c.joined(), "granted " + std::to_string(x));
    hub.releaseLock(c.id, x);
    EXPECT_EQ(a.joined(), "granted " + std::to_string(s1) + "; granted " + std::to_string(s3));
}

TEST_F(Hub, LocksOfOtherNamesAndKeysDoNotWait) {
    FakeClient a{hub}, b{hub};
    hub.requestLock(a.id, key, "one", false, false, false);
    const uint64_t otherName = hub.requestLock(b.id, key, "two", false, false, false);
    const uint64_t otherKey = hub.requestLock(b.id, "https://other.test", "one", false, false, false);
    EXPECT_EQ(b.joined(), "granted " + std::to_string(otherName) + "; granted " + std::to_string(otherKey));
}

TEST_F(Hub, IfAvailableAnswersAtOnce) {
    FakeClient a{hub}, b{hub};
    const uint64_t held = hub.requestLock(a.id, key, "res", false, false, false);
    const uint64_t refused = hub.requestLock(b.id, key, "res", false, true, false);
    EXPECT_EQ(b.joined(), "unavailable " + std::to_string(refused));
    EXPECT_TRUE(hub.queryLocks(key).pending.empty());
    hub.releaseLock(a.id, held);
    const uint64_t taken = hub.requestLock(b.id, key, "res", false, true, false);
    EXPECT_EQ(b.joined(), "unavailable " + std::to_string(refused) + "; granted " + std::to_string(taken));
}

TEST_F(Hub, StealBreaksHeldLocksAndGoesAheadOfTheQueue) {
    FakeClient a{hub}, b{hub}, c{hub};
    const uint64_t held = hub.requestLock(a.id, key, "res", false, false, false);
    const uint64_t waiting = hub.requestLock(b.id, key, "res", false, false, false);
    const uint64_t thief = hub.requestLock(c.id, key, "res", false, false, true);
    EXPECT_EQ(a.joined(), "granted " + std::to_string(held) + "; stolen " + std::to_string(held));
    EXPECT_EQ(c.joined(), "granted " + std::to_string(thief));
    EXPECT_TRUE(b.log.empty());
    EXPECT_EQ(hub.locksOf(a.id), 0u);
    hub.releaseLock(a.id, held);   // releasing a broken lock changes nothing
    EXPECT_TRUE(b.log.empty());
    hub.releaseLock(c.id, thief);
    EXPECT_EQ(b.joined(), "granted " + std::to_string(waiting));
}

TEST_F(Hub, AClientThatGoesAwayReleasesItsLocksAndRequests) {
    FakeClient waiter{hub};
    uint64_t second = 0;
    {
        FakeClient holder{hub};
        hub.requestLock(holder.id, key, "res", false, false, false);
        hub.requestLock(holder.id, key, "res", false, false, false);
        second = hub.requestLock(waiter.id, key, "res", false, false, false);
        EXPECT_TRUE(waiter.log.empty());
    }
    EXPECT_EQ(waiter.joined(), "granted " + std::to_string(second));
    EXPECT_EQ(hub.queryLocks(key).held.size(), 1u);
    EXPECT_TRUE(hub.queryLocks(key).pending.empty());
}

TEST_F(Hub, WithdrawingAWaitingRequestLetsTheNextOneThrough) {
    FakeClient a{hub}, b{hub}, c{hub};
    const uint64_t held = hub.requestLock(a.id, key, "res", true, false, false);
    const uint64_t exclusive = hub.requestLock(b.id, key, "res", false, false, false);
    const uint64_t shared = hub.requestLock(c.id, key, "res", true, false, false);
    EXPECT_TRUE(c.log.empty());
    hub.releaseLock(b.id, exclusive);
    EXPECT_EQ(c.joined(), "granted " + std::to_string(shared));
    EXPECT_TRUE(b.log.empty());
    (void)held;
}

TEST_F(Hub, OnlineChangeReachesEveryClientOnce) {
    FakeClient a{hub};
    EXPECT_TRUE(hub.online());
    hub.setOnline(true);
    EXPECT_TRUE(a.log.empty());
    hub.setOnline(false);
    hub.setOnline(false);
    hub.setOnline(true);
    EXPECT_EQ(a.joined(), "offline; online");
}

TEST_F(Hub, ClipboardTextIsReadBackOnlyByTheOriginThatWroteIt) {
    std::string system = "copied elsewhere";
    hub.setClipboardAccess({[&](const std::string& text) { system = text; return true; },
                            [&](std::string& text) { text = system; return true; }, nullptr});
    std::string text;
    EXPECT_EQ(hub.readClipboard(key, key, text), ClipboardRead::Denied);
    EXPECT_TRUE(text.empty());
    EXPECT_TRUE(hub.writeClipboard(key, "mine"));
    EXPECT_EQ(system, "mine");
    EXPECT_EQ(hub.readClipboard(key, key, text), ClipboardRead::Ok);
    EXPECT_EQ(text, "mine");
    EXPECT_EQ(hub.readClipboard("https://other.test", "https://other.test", text), ClipboardRead::Denied);
    system = "changed by the user";
    EXPECT_EQ(hub.readClipboard(key, key, text), ClipboardRead::Denied);
}

TEST_F(Hub, ClipboardReadFollowsTheBrowsersAnswerAndNeedsAClipboard) {
    std::string text;
    EXPECT_FALSE(hub.writeClipboard(key, "x"));
    EXPECT_EQ(hub.readClipboard(key, key, text), ClipboardRead::Unavailable);
    hub.setClipboardAccess({[](const std::string&) { return true; },
                            [](std::string& out) { out = "anything"; return true; },
                            [](const std::string& origin) { return origin == "https://trusted.test"; }});
    EXPECT_EQ(hub.readClipboard("k", "https://trusted.test", text), ClipboardRead::Ok);
    EXPECT_EQ(text, "anything");
    EXPECT_EQ(hub.readClipboard("k", "https://example.test", text), ClipboardRead::Denied);
}

TEST_F(Hub, NumbersAreEachClientsOwn) {
    FakeClient busy{hub}, quiet{hub};
    for (int i = 0; i < 5; ++i) hub.openChannel(busy.id, key, "n");
    hub.requestLock(busy.id, key, "res", true, false, false);
    EXPECT_EQ(hub.openChannel(quiet.id, "https://other.test", "n"), 1u);
    EXPECT_EQ(hub.requestLock(quiet.id, "https://other.test", "res", true, false, false), 2u);
    // The same number at another client names nothing of it
    hub.closeChannel(quiet.id, 2);
    hub.releaseLock(quiet.id, 6);
    EXPECT_EQ(hub.openChannels(busy.id), 5u);
    EXPECT_EQ(hub.locksOf(busy.id), 1u);
}

TEST_F(Hub, AQueryListsTheLocksOfAllNamesInTheOrderTheyCame) {
    FakeClient a{hub}, b{hub};
    for (const char* name : {"z", "a", "m"}) hub.requestLock(a.id, key, name, false, false, false);
    for (const char* name : {"m", "z", "a"}) hub.requestLock(b.id, key, name, false, false, false);
    hub.requestLock(b.id, key + "0", "elsewhere", false, false, false);
    const auto names = [](const std::vector<LockInfo>& locks) {
        std::string out;
        for (const LockInfo& lock : locks) out += lock.name;
        return out;
    };
    const LockSnapshot snapshot = hub.queryLocks(key);
    EXPECT_EQ(names(snapshot.held), "zam");
    EXPECT_EQ(names(snapshot.pending), "mza");
}

TEST_F(Hub, ClientsThatGoTogetherGetNothingFromEachOther) {
    FakeClient page{hub}, worker{hub}, other{hub};
    hub.requestLock(page.id, key, "res", false, false, false);
    hub.requestLock(worker.id, key, "res", false, false, false);
    const uint64_t waiting = hub.requestLock(other.id, key, "res", false, false, false);
    hub.removeClients({page.id, worker.id});
    EXPECT_TRUE(worker.log.empty());
    EXPECT_EQ(other.joined(), "granted " + std::to_string(waiting));
}

TEST_F(Hub, AClientMayGoInsideAnAnswer) {
    FakeClient holder{hub}, second{hub};
    auto first = std::make_unique<FakeClient>(hub);
    auto third = std::make_unique<FakeClient>(hub);
    const uint64_t held = hub.requestLock(holder.id, key, "res", false, false, false);
    hub.requestLock(first->id, key, "res", true, false, false);
    const uint64_t shared = hub.requestLock(second.id, key, "res", true, false, false);
    hub.requestLock(third->id, key, "res", true, false, false);
    // All three are granted at once; the first answer ends the third, the second one the first
    first->onAnswer = [&] { third.reset(); };
    second.onAnswer = [&] { first.reset(); };
    hub.releaseLock(holder.id, held);
    EXPECT_EQ(second.joined(), "granted " + std::to_string(shared));
    EXPECT_EQ(hub.queryLocks(key).held.size(), 1u);
}

TEST(SecureContext, SchemesAndLoopbackHosts) {
    EXPECT_TRUE(isSecureContextUrl("https://example.test/a"));
    EXPECT_TRUE(isSecureContextUrl("HTTPS://EXAMPLE.TEST"));
    EXPECT_TRUE(isSecureContextUrl("file:///home/user/page.html"));
    EXPECT_TRUE(isSecureContextUrl("http://localhost:8080/"));
    EXPECT_TRUE(isSecureContextUrl("http://app.localhost/"));
    EXPECT_TRUE(isSecureContextUrl("http://127.0.0.1:3000/x"));
    EXPECT_TRUE(isSecureContextUrl("http://[::1]:3000/x"));
    EXPECT_TRUE(isSecureContextUrl("http://user@localhost/"));
    EXPECT_FALSE(isSecureContextUrl("http://example.test/"));
    EXPECT_FALSE(isSecureContextUrl("http://localhost.example.test/"));
    EXPECT_FALSE(isSecureContextUrl("http://127.example.test/"));
    // A backslash ends the authority: the host is example.test, not localhost
    EXPECT_FALSE(isSecureContextUrl("http://example.test\\@localhost/"));
    EXPECT_TRUE(isSecureContextUrl("http://localhost\\path"));
    EXPECT_FALSE(isSecureContextUrl("about:blank"));
    EXPECT_FALSE(isSecureContextUrl("data:text/html,x"));
    EXPECT_FALSE(isSecureContextUrl(""));
}

// ---------------------------------------------------------------------------
// The codec
// ---------------------------------------------------------------------------

std::string sampleText() {
    std::string text;
    for (int i = 0; i < 4000; ++i) text += "line " + std::to_string(i % 97) + " of the sample\n";
    return text;
}

std::string compress(StreamCodec::Format format, const std::string& input, size_t chunk) {
    auto codec = StreamCodec::create(format, false);
    EXPECT_TRUE(codec != nullptr);
    std::string out, error;
    if (!codec) return out;
    for (size_t at = 0; at < input.size(); at += chunk) {
        const size_t n = std::min(chunk, input.size() - at);
        EXPECT_TRUE(codec->write(reinterpret_cast<const uint8_t*>(input.data()) + at, n, out, error)) << error;
    }
    EXPECT_TRUE(codec->finish(out, error)) << error;
    return out;
}

TEST(StreamCodecTest, FormatNames) {
    StreamCodec::Format format;
    EXPECT_TRUE(StreamCodec::parseFormat("gzip", format));
    EXPECT_EQ(format, StreamCodec::Format::Gzip);
    EXPECT_TRUE(StreamCodec::parseFormat("deflate", format));
    EXPECT_EQ(format, StreamCodec::Format::Deflate);
    EXPECT_TRUE(StreamCodec::parseFormat("deflate-raw", format));
    EXPECT_EQ(format, StreamCodec::Format::DeflateRaw);
    EXPECT_FALSE(StreamCodec::parseFormat("GZIP", format));
    EXPECT_FALSE(StreamCodec::parseFormat("br", format));
    EXPECT_FALSE(StreamCodec::parseFormat("", format));
}

TEST(StreamCodecTest, RoundTripInEveryFormatAndChunkSize) {
    if (!StreamCodec::available()) GTEST_SKIP() << "built without zlib";
    const std::string input = sampleText();
    for (StreamCodec::Format format : {StreamCodec::Format::Gzip, StreamCodec::Format::Deflate, StreamCodec::Format::DeflateRaw}) {
        const std::string packed = compress(format, input, 1000);
        ASSERT_FALSE(packed.empty());
        EXPECT_LT(packed.size(), input.size());
        for (size_t chunk : {size_t(1), size_t(7), packed.size()}) {
            auto codec = StreamCodec::create(format, true);
            ASSERT_TRUE(codec != nullptr);
            std::string out, error;
            for (size_t at = 0; at < packed.size(); at += chunk) {
                const size_t n = std::min(chunk, packed.size() - at);
                ASSERT_TRUE(codec->write(reinterpret_cast<const uint8_t*>(packed.data()) + at, n, out, error)) << error;
            }
            EXPECT_TRUE(codec->finish(out, error)) << error;
            EXPECT_EQ(out, input);
        }
    }
}

TEST(StreamCodecTest, HeadersAreTheFormatsOwn) {
    if (!StreamCodec::available()) GTEST_SKIP() << "built without zlib";
    const std::string gzip = compress(StreamCodec::Format::Gzip, "hello", 5);
    ASSERT_GE(gzip.size(), 3u);
    EXPECT_EQ(static_cast<unsigned char>(gzip[0]), 0x1f);
    EXPECT_EQ(static_cast<unsigned char>(gzip[1]), 0x8b);
    EXPECT_EQ(static_cast<unsigned char>(gzip[2]), 8);
    const std::string zlibFormat = compress(StreamCodec::Format::Deflate, "hello", 5);
    ASSERT_GE(zlibFormat.size(), 2u);
    EXPECT_EQ(static_cast<unsigned char>(zlibFormat[0]) & 0x0f, 8);
    EXPECT_EQ(((static_cast<unsigned char>(zlibFormat[0]) << 8) | static_cast<unsigned char>(zlibFormat[1])) % 31, 0);
    // An empty input still makes a complete stream
    const std::string empty = compress(StreamCodec::Format::Gzip, "", 1);
    auto codec = StreamCodec::create(StreamCodec::Format::Gzip, true);
    ASSERT_TRUE(codec != nullptr);
    std::string out, error;
    EXPECT_TRUE(codec->write(reinterpret_cast<const uint8_t*>(empty.data()), empty.size(), out, error));
    EXPECT_TRUE(codec->finish(out, error));
    EXPECT_TRUE(out.empty());
}

TEST(StreamCodecTest, InvalidTruncatedAndTrailingInputFail) {
    if (!StreamCodec::available()) GTEST_SKIP() << "built without zlib";
    const std::string packed = compress(StreamCodec::Format::Gzip, sampleText(), 4096);
    std::string out, error;

    auto garbage = StreamCodec::create(StreamCodec::Format::Gzip, true);
    ASSERT_TRUE(garbage != nullptr);
    const std::string junk = "this is not gzip data at all";
    EXPECT_FALSE(garbage->write(reinterpret_cast<const uint8_t*>(junk.data()), junk.size(), out, error));
    EXPECT_FALSE(error.empty());

    auto truncated = StreamCodec::create(StreamCodec::Format::Gzip, true);
    ASSERT_TRUE(truncated != nullptr);
    error.clear();
    EXPECT_TRUE(truncated->write(reinterpret_cast<const uint8_t*>(packed.data()), packed.size() / 2, out, error));
    EXPECT_FALSE(truncated->finish(out, error));
    EXPECT_FALSE(error.empty());

    auto trailing = StreamCodec::create(StreamCodec::Format::Gzip, true);
    ASSERT_TRUE(trailing != nullptr);
    const std::string extra = packed + "x";
    EXPECT_FALSE(trailing->write(reinterpret_cast<const uint8_t*>(extra.data()), extra.size(), out, error));

    // The formats are not each other's
    auto wrong = StreamCodec::create(StreamCodec::Format::Deflate, true);
    ASSERT_TRUE(wrong != nullptr);
    EXPECT_FALSE(wrong->write(reinterpret_cast<const uint8_t*>(packed.data()), packed.size(), out, error));
}

// ---------------------------------------------------------------------------
// From script
// ---------------------------------------------------------------------------

/// The browser of the test that runs
std::unique_ptr<ZepraBrowser::Broker::TestBrowser> g_browser;

struct Page {
    std::unique_ptr<DOMDocument> doc;
    std::unique_ptr<ScriptContext> script;
    std::vector<std::string> console;
    std::map<std::string, std::string> files;   // path -> worker script body
    ZepraBrowser::Broker::FrameToken token;
    bool active = false;                        // transient user activation, as the page is told

    explicit Page(const std::string& url = "https://example.test/app/index.html", bool withServices = true) {
        HTMLParser parser;
        doc = parser.parse("<html><head></head><body></body></html>");
        script = std::make_unique<ScriptContext>();
        script->setConsoleHandler([this](const std::string& level, const std::string& message) {
            console.push_back(level + ": " + message);
        });
        if (withServices) token = g_browser->commit(*script, url);
        script->initialize(doc.get());
        script->setPageUrl(url);
        script->setActivationQuery([this](bool) { return active; });
        const std::string origin = url.substr(0, url.find('/', url.find("//") + 2));
        script->setScriptFetcher([this, origin](const std::string& target, ScriptFetchDone done) {
            ScriptFetchResult result;
            auto file = target.compare(0, origin.size(), origin) == 0 ? files.find(target.substr(origin.size())) : files.end();
            result.ok = file != files.end();
            if (result.ok) result.body = file->second;
            else result.error = "HTTP 404";
            done(std::move(result));
        });
    }

    /// The user clicks in the page
    void activate() {
        active = true;
        g_browser->acted[token.value()] = true;
    }

    std::string eval(const std::string& code) {
        ScriptResult r = script->evaluate(code, "test.js");
        EXPECT_TRUE(r.success) << r.error << "\n  in: " << code;
        return r.success ? r.value : "<error: " + r.error + ">";
    }

    bool is(const std::string& condition) {
        ScriptResult r = script->evaluate(condition, "cond.js");
        return r.success && r.value == "true";
    }
};

/// Runs the event loops of `pages` until `condition` holds in `watched`
bool pumpUntil(const std::vector<Page*>& pages, Page& watched, const std::string& condition, int timeoutMs = 3000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < end) {
        for (Page* page : pages) page->script->processTimers();
        if (watched.is(condition)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

void pumpFor(const std::vector<Page*>& pages, int ms) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        for (Page* page : pages) page->script->processTimers();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

/// Another document without a page: what its process may send is up to the test
struct Peer : PlatformClient {
    std::unique_ptr<PlatformHost> host;

    explicit Peer(const std::string& url) {
        const auto token = g_browser->frames.commit(ZepraBrowser::Broker::FrameRecord::forDocument(1, 1, url, false, url));
        host = g_browser->platform.hostFor(token, *this, false);
    }
    void channelMessage(uint64_t, const ClonedMessage&, const std::string&) override {}
    void lockAnswer(uint64_t, LockAnswer) override {}
    void onlineChanged(bool) override {}
};

class PlatformApis : public ::testing::Test {
protected:
    void SetUp() override { g_browser = std::make_unique<ZepraBrowser::Broker::TestBrowser>(); }
    void TearDown() override { g_browser.reset(); }
};

// Settles `expression` (a promise) into the global `name`: "ok:<value>" or "<error name>"
std::string settle(const std::string& name, const std::string& expression) {
    return "var " + name + "; (" + expression + ").then(function (v) { " + name + " = 'ok:' + v; }, function (e) { " +
           name + " = e && e.name ? e.name : 'rejected:' + e; }); typeof " + name;
}

TEST_F(PlatformApis, BroadcastChannelInterface) {
    Page page;
    EXPECT_EQ(page.eval(R"JS(
        var c = new BroadcastChannel(42);
        [typeof BroadcastChannel, c.name, c instanceof BroadcastChannel, c instanceof EventTarget,
         c.onmessage, c.onmessageerror, typeof c.postMessage, typeof c.close].join())JS"),
              "function,42,true,true,,,function,function");
    EXPECT_EQ(page.eval("var e1 = ''; try { new BroadcastChannel(); } catch (e) { e1 = e.name; } e1"), "TypeError");
    EXPECT_EQ(page.eval("var e2 = ''; try { BroadcastChannel('x'); } catch (e) { e2 = e.name; } e2"), "TypeError");
    EXPECT_EQ(page.eval("var e3 = ''; try { c.postMessage(); } catch (e) { e3 = e.name; } e3"), "TypeError");
    EXPECT_EQ(page.eval("var e4 = ''; try { c.postMessage(function () {}); } catch (e) { e4 = e.name; } e4"), "DataCloneError");
    EXPECT_EQ(page.eval("c.close(); c.close(); var e5 = ''; try { c.postMessage(1); } catch (e) { e5 = e.name; } e5"),
              "InvalidStateError");
}

// Old polyfills put classes of their own in place of the browser's; what the
// browser makes must not be built from them (LinkedIn's start page, 2026-12-31)
TEST_F(PlatformApis, ClassesThePageReplacesAreNotUsedByTheBrowser) {
    Page page;
    EXPECT_EQ(page.eval(R"JS(
        var Mine = function () { this.listeners = {}; };
        Mine.prototype.addEventListener = function () { throw new Error('the page\'s own'); };
        window.EventTarget = Mine;
        window.Event = function () { throw new Error('the page\'s own'); };
        window.MessageEvent = window.CustomEvent = window.ProgressEvent = window.Event;
        Array.from = function () { return []; };   // Prototype.js's cannot read a Set
        var out = [], heard = [];
        var listen = function (name, make, type) {
            try { make().addEventListener(type, function (e) { heard.push(name + ':' + e.type); }); out.push(name); }
            catch (e) { out.push(name + ' threw ' + e.message); }
        };
        var controller = new AbortController(), reader = new FileReader();
        listen('channel', function () { return new BroadcastChannel('replaced'); }, 'message');
        listen('signal', function () { return controller.signal; }, 'abort');
        listen('reader', function () { return reader; }, 'load');
        listen('port', function () { return new MessageChannel().port1; }, 'message');
        controller.abort();
        var custom = document.createEvent('CustomEvent');
        custom.initCustomEvent('own', false, true, 7);
        out.push(custom.type + custom.detail);
        new MessageChannel().port1.dispatchEvent(custom);
        document.body.appendChild(document.createElement('i'));
        out.push(document.evaluate('//i', document, null, 7, null).snapshotLength);
        out.concat(heard).join())JS"),
              "channel,signal,reader,port,own7,1,signal:abort");
}

TEST_F(PlatformApis, BroadcastChannelReachesOtherChannelsOfTheOriginButNotTheSender) {
    Page a, b("https://example.test/other/page.html"), foreign("https://other.test/index.html");
    const char* listen = R"JS(
        var got = [];
        var ch = new BroadcastChannel('news');
        ch.onmessage = function (e) {
            got.push(JSON.stringify(e.data) + ' ' + e.origin + ' ' + (e instanceof MessageEvent) + ' ' + (e.target === ch));
        };
        got.length)JS";
    EXPECT_EQ(b.eval(listen), "0");
    EXPECT_EQ(foreign.eval(listen), "0");
    EXPECT_EQ(a.eval(R"JS(
        var got = [], second = [], wrongName = [];
        var ch = new BroadcastChannel('news');
        ch.onmessage = function (e) { got.push(e.data); };
        var twin = new BroadcastChannel('news');
        twin.addEventListener('message', function (e) { second.push(e.data.n); });
        var sports = new BroadcastChannel('sports');
        sports.onmessage = function (e) { wrongName.push(e.data); };
        ch.postMessage({ n: 1, list: [1, 2], when: new Date(5) });
        // Delivery is a task: nothing has arrived yet
        second.length)JS"), "0");

    std::vector<Page*> all{&a, &b, &foreign};
    ASSERT_TRUE(pumpUntil(all, b, "got.length === 1"));
    ASSERT_TRUE(pumpUntil(all, a, "second.length === 1"));
    pumpFor(all, 20);
    EXPECT_EQ(b.eval("got[0]"), "{\"n\":1,\"list\":[1,2],\"when\":\"1970-01-01T00:00:00.005Z\"} https://example.test true true");
    EXPECT_EQ(a.eval("second.join() + '|' + got.length + '|' + wrongName.length"), "1|0|0");
    EXPECT_EQ(foreign.eval("got.length"), "0");

    // Messages keep their order, and a closed channel gets none
    a.eval("ch.postMessage('one'); ch.postMessage('two'); twin.close(); ch.postMessage('three');");
    ASSERT_TRUE(pumpUntil(all, b, "got.length === 4"));
    EXPECT_EQ(b.eval("got.slice(1).map(function (s) { return s.split(' ')[0]; }).join()"), "\"one\",\"two\",\"three\"");
    EXPECT_EQ(a.eval("second.length"), "1");
}

TEST_F(PlatformApis, BroadcastChannelStopsWhenClosedBeforeDelivery) {
    Page a, b;
    b.eval("var got = []; var ch = new BroadcastChannel('n'); ch.onmessage = function (e) { got.push(e.data); };");
    a.eval("var ch = new BroadcastChannel('n'); ch.postMessage('late');");
    b.eval("ch.close();");
    pumpFor({&a, &b}, 30);
    EXPECT_EQ(b.eval("got.length"), "0");
}

TEST_F(PlatformApis, MessagesWaitWhileThePagesScriptsAreHeld) {
    Page a, b;
    b.eval("var got = []; var ch = new BroadcastChannel('n');"
           "ch.onmessage = function (e) { got.push(e.data); if (e.data === 'one') console.log('hold now'); };");
    // The first message's task holds the page's scripts; the two behind it must wait, not be lost
    b.script->setConsoleHandler([&b](const std::string&, const std::string& message) {
        if (message.find("hold now") != std::string::npos) b.script->holdScripts(true);
    });
    a.eval("var ch = new BroadcastChannel('n'); ch.postMessage('one'); ch.postMessage('two'); ch.postMessage('three');");
    pumpFor({&a, &b}, 30);
    b.script->holdScripts(false);
    ASSERT_TRUE(pumpUntil({&a, &b}, b, "got.length === 3"));
    EXPECT_EQ(b.eval("got.join()"), "one,two,three");
}

TEST_F(PlatformApis, BroadcastChannelMessageOverTheLimitThrows) {
    Page a, b;
    b.eval("var got = []; var ch = new BroadcastChannel('n'); ch.onmessage = function (e) { got.push(e.data); };");
    // 256 MiB with the few bytes around it
    EXPECT_EQ(a.eval("var ch = new BroadcastChannel('n'), name = 'ok';"
                     "try { ch.postMessage(new ArrayBuffer(268435456 - 13)); } catch (e) { name = e.name + (e instanceof DOMException); } name"),
              "DataCloneErrortrue");
    // One whose digits alone would take minutes to write
    EXPECT_EQ(a.eval("name = 'ok'; try { ch.postMessage(1n << 20000000n); } catch (e) { name = e.name; } name"), "DataCloneError");
    // A file larger than a history state may be
    a.eval("var most = new Uint8Array(70 << 20); most[most.length - 1] = 9; ch.postMessage(new Blob([most])); ch.postMessage('after');");
    ASSERT_TRUE(pumpUntil({&a, &b}, b, "got.length === 2"));
    EXPECT_EQ(b.eval("[got[0].size, got[1]].join()"), "73400320,after");
}

// What waits for a page that does not run is bounded: a message too many comes
// as a messageerror, in its place
TEST_F(PlatformApis, BroadcastChannelMessagesThatWaitAreBounded) {
    Page page;
    page.eval("var got = []; var ch = new BroadcastChannel('n'); ch.onmessage = function (e) { got.push(e.data); };"
              "ch.onmessageerror = function (e) { got.push(e.type); };");
    Peer other("https://example.test/other.html");
    const uint64_t channel = other.host->openChannel("n");
    // One text many times over, which is counted each time it waits
    const auto text = [](uint32_t size) {
        std::string bytes("ZCLN\x01\x01\0\0\0\x04", 10);
        for (int i = 0; i < 4; ++i) bytes += static_cast<char>(static_cast<unsigned char>(size >> (8 * i)));
        return std::make_shared<const std::string>(bytes + std::string(size, 'x'));
    };
    const auto quarter = text((128u << 20) - 14), one = text(1);
    page.eval("ch.onmessage = function (e) { got.push(e.data.length); };");
    for (int i = 0; i < 4; ++i) other.host->postToChannel(channel, quarter);   // 512 MiB
    other.host->postToChannel(channel, one);
    ASSERT_TRUE(pumpUntil({&page}, page, "got.length === 5"));
    EXPECT_EQ(page.eval("got.join()"), "134217714,134217714,134217714,134217714,messageerror");
    other.host->postToChannel(channel, one);
    ASSERT_TRUE(pumpUntil({&page}, page, "got.length === 6"));
    EXPECT_EQ(page.eval("got.pop()"), "1");
}

TEST_F(PlatformApis, BroadcastChannelMessageThatCannotBeReadIsAMessageError) {
    Page page;
    page.eval("var got = []; var ch = new BroadcastChannel('n');"
              "ch.onmessage = function (e) { got.push('message ' + e.data); };"
              "ch.onmessageerror = function (e) { got.push(e.type + ' ' + e.data + ' ' + e.origin); };");
    // Another process of the origin, taken over
    Peer other("https://example.test/other.html");
    const uint64_t channel = other.host->openChannel("n");
    other.host->postToChannel(channel, std::make_shared<const std::string>("no message"));
    other.host->postToChannel(channel, nullptr);
    const std::string yes("ZCLN\x01\x01\0\0\0\x02\x01", 11);   // true
    other.host->postToChannel(channel, std::make_shared<const std::string>(yes));
    ASSERT_TRUE(pumpUntil({&page}, page, "got.length === 3"));
    EXPECT_EQ(page.eval("got.join('; ')"),
              "messageerror null https://example.test; messageerror null https://example.test; message true");
}

TEST_F(PlatformApis, BroadcastChannelSurvivesThePeerPageGoingAway) {
    Page a;
    {
        Page b;
        b.eval("var ch = new BroadcastChannel('n'); ch.onmessage = function () {};");
        a.eval("var ch = new BroadcastChannel('n'); ch.postMessage('to a page that closes');");
    }
    pumpFor({&a}, 20);
    EXPECT_EQ(a.eval("ch.postMessage('nobody listens'); 'still running'"), "still running");
}

TEST_F(PlatformApis, BroadcastChannelBetweenAPageAndItsWorker) {
    Page page;
    page.files["/app/w.js"] =
        "var c = new BroadcastChannel('n');"
        "c.onmessage = function (e) { c.postMessage('echo:' + e.data + ':' + e.origin); };"
        "postMessage('ready');";
    page.eval(R"JS(
        var out = [];
        var bc = new BroadcastChannel('n');
        bc.onmessage = function (e) { out.push(e.data); };
        var w = new Worker('w.js');
        w.onmessage = function () { bc.postMessage('hi'); };)JS");
    ASSERT_TRUE(pumpUntil({&page}, page, "out.length === 1"));
    EXPECT_EQ(page.eval("out[0]"), "echo:hi:https://example.test");
}

TEST_F(PlatformApis, LocksAreExclusiveAcrossPagesAndReleasedWhenTheCallbackSettles) {
    Page a, b;
    std::vector<Page*> both{&a, &b};
    a.eval(R"JS(
        var log = [], release, result;
        navigator.locks.request('res', function (lock) {
            log.push(lock.name + ':' + lock.mode + ':' + (lock instanceof Lock));
            return new Promise(function (resolve) { release = resolve; });
        }).then(function (v) { result = v; });)JS");
    b.eval(R"JS(
        var log = [], result;
        navigator.locks.request('res', function (lock) { log.push('b has ' + lock.name); return 'from b'; })
            .then(function (v) { result = v; });)JS");
    ASSERT_TRUE(pumpUntil(both, a, "log.length === 1"));
    pumpFor(both, 30);
    EXPECT_EQ(a.eval("log[0]"), "res:exclusive:true");
    EXPECT_EQ(b.eval("log.length"), "0");

    b.eval("var state; navigator.locks.query().then(function (s) { state = s; });");
    ASSERT_TRUE(pumpUntil(both, b, "state !== undefined"));
    EXPECT_EQ(b.eval("state.held.length + ':' + state.held[0].name + ':' + state.held[0].mode + ':' + state.pending.length + ':' + "
                     "state.pending[0].mode + ':' + (state.held[0].clientId !== state.pending[0].clientId)"),
              "1:res:exclusive:1:exclusive:true");

    a.eval("release('from a');");
    ASSERT_TRUE(pumpUntil(both, b, "result === 'from b'"));
    EXPECT_EQ(a.eval("result"), "from a");
    EXPECT_EQ(b.eval("log.join()"), "b has res");
    b.eval("state = undefined; navigator.locks.query().then(function (s) { state = s; });");
    ASSERT_TRUE(pumpUntil(both, b, "state !== undefined"));
    EXPECT_EQ(b.eval("state.held.length + ':' + state.pending.length"), "0:0");
}

TEST_F(PlatformApis, LocksOfAnotherOriginDoNotWait) {
    Page a, other("https://other.test/index.html");
    std::vector<Page*> both{&a, &other};
    a.eval("var held = false; navigator.locks.request('res', function () { held = true; return new Promise(function () {}); });");
    other.eval("var held = false; navigator.locks.request('res', function () { held = true; });");
    ASSERT_TRUE(pumpUntil(both, a, "held"));
    ASSERT_TRUE(pumpUntil(both, other, "held"));
}

TEST_F(PlatformApis, SharedLocksIfAvailableAndACallbackThatThrows) {
    Page a, b;
    std::vector<Page*> both{&a, &b};
    a.eval("var mode, done; navigator.locks.request('res', { mode: 'shared' }, function (lock) { mode = lock.mode; return new Promise(function (r) { done = r; }); });");
    b.eval("var mode; navigator.locks.request('res', { mode: 'shared' }, function (lock) { mode = lock.mode; });");
    ASSERT_TRUE(pumpUntil(both, a, "mode === 'shared'"));
    ASSERT_TRUE(pumpUntil(both, b, "mode === 'shared'"));

    // An exclusive lock is not available while page a holds the shared one
    b.eval("var seen = 'unset', answer; navigator.locks.request('res', { ifAvailable: true }, function (lock) { seen = lock; return 'ran'; })"
           ".then(function (v) { answer = v; });");
    ASSERT_TRUE(pumpUntil(both, b, "answer === 'ran'"));
    EXPECT_EQ(b.eval("String(seen)"), "null");

    a.eval("done();");
    b.eval(settle("thrown", "navigator.locks.request('res', function () { throw new RangeError('boom'); })"));
    ASSERT_TRUE(pumpUntil(both, b, "thrown !== undefined"));
    EXPECT_EQ(b.eval("thrown"), "RangeError");
    // The throwing callback's lock was released
    b.eval(settle("after", "navigator.locks.request('res', { ifAvailable: true }, function (lock) { return lock ? 'free' : 'busy'; })"));
    ASSERT_TRUE(pumpUntil(both, b, "after !== undefined"));
    EXPECT_EQ(b.eval("after"), "ok:free");
}

TEST_F(PlatformApis, StealBreaksTheHeldLock) {
    Page a, b;
    std::vector<Page*> both{&a, &b};
    a.eval("var held = false, broken; navigator.locks.request('res', function () { held = true; return new Promise(function () {}); })"
           ".catch(function (e) { broken = e.name; });");
    ASSERT_TRUE(pumpUntil(both, a, "held"));
    b.eval(settle("stolen", "navigator.locks.request('res', { steal: true }, function (lock) { return lock.mode; })"));
    ASSERT_TRUE(pumpUntil(both, b, "stolen !== undefined"));
    EXPECT_EQ(b.eval("stolen"), "ok:exclusive");
    ASSERT_TRUE(pumpUntil(both, a, "broken !== undefined"));
    EXPECT_EQ(a.eval("broken"), "AbortError");
}

TEST_F(PlatformApis, AnAbortedRequestLeavesTheQueue) {
    Page a, b;
    std::vector<Page*> both{&a, &b};
    a.eval("var held = false, release; navigator.locks.request('res', function () { held = true; return new Promise(function (r) { release = r; }); });");
    ASSERT_TRUE(pumpUntil(both, a, "held"));
    b.eval("var controller = new AbortController(), ran = false;");
    b.eval(settle("waiting", "navigator.locks.request('res', { signal: controller.signal }, function () { ran = true; })"));
    pumpFor(both, 20);
    b.eval("controller.abort();");
    ASSERT_TRUE(pumpUntil(both, b, "waiting !== undefined"));
    EXPECT_EQ(b.eval("waiting"), "AbortError");
    b.eval("var state; navigator.locks.query().then(function (s) { state = s; });");
    ASSERT_TRUE(pumpUntil(both, b, "state !== undefined"));
    EXPECT_EQ(b.eval("state.held.length + ':' + state.pending.length"), "1:0");
    a.eval("release();");
    pumpFor(both, 20);
    EXPECT_EQ(b.eval("String(ran)"), "false");

    // A signal that is already aborted never asks
    b.eval("var gone = new AbortController(); gone.abort();");
    b.eval(settle("already", "navigator.locks.request('res', { signal: gone.signal }, function () {})"));
    ASSERT_TRUE(pumpUntil(both, b, "already !== undefined"));
    EXPECT_EQ(b.eval("already"), "AbortError");
}

TEST_F(PlatformApis, LockRequestArgumentsAreChecked) {
    Page page;
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"navigator.locks.request('x')", "TypeError"},
        {"navigator.locks.request('x', {})", "TypeError"},
        {"navigator.locks.request('x', { mode: 'both' }, function () {})", "TypeError"},
        {"navigator.locks.request('x', { signal: {} }, function () {})", "TypeError"},
        {"navigator.locks.request('-x', function () {})", "NotSupportedError"},
        {"navigator.locks.request('x', { steal: true, ifAvailable: true }, function () {})", "NotSupportedError"},
        {"navigator.locks.request('x', { steal: true, mode: 'shared' }, function () {})", "NotSupportedError"},
        {"navigator.locks.request('x', { steal: true, signal: new AbortController().signal }, function () {})", "NotSupportedError"},
        {"navigator.locks.request('x', { ifAvailable: true, signal: new AbortController().signal }, function () {})", "NotSupportedError"},
    };
    int n = 0;
    for (const auto& c : cases) {
        const std::string name = "r" + std::to_string(n++);
        page.eval(settle(name, c.first));
        ASSERT_TRUE(pumpUntil({&page}, page, name + " !== undefined")) << c.first;
        EXPECT_EQ(page.eval(name), c.second) << c.first;
    }
    EXPECT_EQ(page.eval("var le = ''; try { new LockManager(); } catch (e) { le = e.name; } le + (navigator.locks instanceof LockManager)"),
              "TypeErrortrue");
}

TEST_F(PlatformApis, APageThatClosesReleasesItsLocks) {
    Page waiter;
    {
        Page holder;
        std::vector<Page*> both{&holder, &waiter};
        holder.eval("var held = false; navigator.locks.request('res', function () { held = true; return new Promise(function () {}); });");
        ASSERT_TRUE(pumpUntil(both, holder, "held"));
        waiter.eval("var got = false; navigator.locks.request('res', function () { got = true; });");
        pumpFor(both, 20);
        EXPECT_EQ(waiter.eval("String(got)"), "false");
    }
    ASSERT_TRUE(pumpUntil({&waiter}, waiter, "got"));
}

TEST_F(PlatformApis, AWorkerHoldsLocksOfItsPagesOrigin) {
    Page page;
    page.files["/app/w.js"] =
        "navigator.locks.request('res', function (lock) {"
        "  postMessage('worker has ' + lock.name + ('clipboard' in navigator ? ' and a clipboard' : ''));"
        "  return new Promise(function (resolve) { self.onmessage = resolve; });"
        "});";
    page.eval(R"JS(
        var log = [];
        var w = new Worker('w.js');
        w.onmessage = function (e) {
            log.push(e.data);
            navigator.locks.request('res', { ifAvailable: true }, function (lock) { log.push(lock ? 'free' : 'busy'); })
                .then(function () { w.postMessage('let go'); return navigator.locks.request('res', function () { log.push('page has res'); }); });
        };)JS");
    ASSERT_TRUE(pumpUntil({&page}, page, "log.length === 3"));
    EXPECT_EQ(page.eval("log.join()"), "worker has res,busy,page has res");
}

TEST_F(PlatformApis, SecureContextOnlyMembersAreUndefinedOnAnInsecurePage) {
    Page insecure("http://example.test/index.html");
    EXPECT_EQ(insecure.eval("[typeof navigator.locks, typeof navigator.storage, typeof navigator.clipboard, "
                            "typeof navigator.permissions, typeof BroadcastChannel, navigator.onLine].join()"),
              "undefined,undefined,undefined,object,function,true");
    // The members are not there at all, so feature detection with `in` sees none
    EXPECT_EQ(insecure.eval("['locks' in navigator, 'storage' in navigator, 'clipboard' in navigator, 'permissions' in navigator].join()"),
              "false,false,false,true");
    Page local("http://localhost:8080/index.html");
    EXPECT_EQ(local.eval("[typeof navigator.locks, typeof navigator.storage, typeof navigator.clipboard].join()"),
              "object,object,object");
    EXPECT_EQ(local.eval("['locks' in navigator, 'storage' in navigator, 'clipboard' in navigator, navigator.locks === navigator.locks].join()"),
              "true,true,true,true");
}

const char* kStreamHelpers = R"JS(
    function collect(stream, chunks) {
        var writer = stream.writable.getWriter();
        chunks.forEach(function (c) { writer.write(c).catch(function () {}); });
        writer.close().catch(function () {});
        var reader = stream.readable.getReader(), parts = [];
        function step() {
            return reader.read().then(function (r) {
                if (r.done) return parts;
                parts.push(r.value);
                return step();
            });
        }
        return step().then(function (list) {
            var size = 0;
            list.forEach(function (p) { size += p.length; });
            var all = new Uint8Array(size), at = 0;
            list.forEach(function (p) { all.set(p, at); at += p.length; });
            return all;
        });
    }
    function sample(n) {
        var bytes = new Uint8Array(n);
        for (var i = 0; i < n; i++) bytes[i] = (i * 7 + (i >> 5)) % 61;
        return bytes;
    }
    function same(a, b) {
        if (a.length !== b.length) return false;
        for (var i = 0; i < a.length; i++) if (a[i] !== b[i]) return false;
        return true;
    }
)JS";

TEST_F(PlatformApis, CompressionStreamRoundTrip) {
    if (!StreamCodec::available()) GTEST_SKIP() << "built without zlib";
    Page page;
    page.eval(kStreamHelpers);
    EXPECT_EQ(page.eval("var cs = new CompressionStream('gzip'); [typeof CompressionStream, typeof DecompressionStream, "
                        "typeof cs.readable.getReader, typeof cs.writable.getWriter].join()"),
              "function,function,function,function");
    // 30,000 bytes: filling and comparing a larger sample in script passes the 3 s
    // script limit in a sanitizer build on a slow machine
    for (const char* format : {"gzip", "deflate", "deflate-raw"}) {
        page.eval(std::string("var verdict = undefined; var input = sample(30000);") +
                  "collect(new CompressionStream('" + format + "'), [input.subarray(0, 20000), input.subarray(20000).buffer.slice(20000)])"
                  ".then(function (packed) {"
                  "  var smaller = packed.length < input.length, isBytes = packed instanceof Uint8Array, magic = packed[0] + ',' + packed[1];"
                  "  return collect(new DecompressionStream('" + format + "'), [packed.subarray(0, 10), packed.subarray(10)])"
                  "    .then(function (back) { verdict = [smaller, isBytes, same(back, input), magic].join(); });"
                  "}).catch(function (e) { verdict = 'failed: ' + e; });");
        ASSERT_TRUE(pumpUntil({&page}, page, "verdict !== undefined")) << format;
        const std::string verdict = page.eval("verdict");
        EXPECT_EQ(verdict.substr(0, 14), "true,true,true") << format << ": " << verdict;
        if (std::string(format) == "gzip") EXPECT_EQ(verdict, "true,true,true,31,139");
    }
}

TEST_F(PlatformApis, CompressionStreamRejectsWhatTheStandardRejects) {
    if (!StreamCodec::available()) GTEST_SKIP() << "built without zlib";
    Page page;
    page.eval(kStreamHelpers);
    EXPECT_EQ(page.eval("var c1 = ''; try { new CompressionStream('br'); } catch (e) { c1 = e.name; } c1"), "TypeError");
    EXPECT_EQ(page.eval("var c2 = ''; try { new DecompressionStream(); } catch (e) { c2 = e.name; } c2"), "TypeError");
    EXPECT_EQ(page.eval("var c3 = ''; try { CompressionStream('gzip'); } catch (e) { c3 = e.name; } c3"), "TypeError");

    // A chunk that is not a BufferSource, data that is not the format, and a stream cut short
    page.eval(settle("notBytes", "collect(new CompressionStream('gzip'), ['text'])"));
    page.eval(settle("corrupt", "collect(new DecompressionStream('gzip'), [new Uint8Array([1, 2, 3, 4, 5, 6, 7, 8])])"));
    page.eval(settle("cut", "collect(new CompressionStream('deflate'), [sample(5000)]).then(function (packed) {"
                            "  return collect(new DecompressionStream('deflate'), [packed.subarray(0, packed.length - 6)]); })"));
    ASSERT_TRUE(pumpUntil({&page}, page, "notBytes !== undefined && corrupt !== undefined && cut !== undefined"));
    EXPECT_EQ(page.eval("notBytes"), "TypeError");
    EXPECT_EQ(page.eval("corrupt"), "TypeError");
    EXPECT_EQ(page.eval("cut"), "TypeError");
}

TEST_F(PlatformApis, ClipboardNeedsUserActivationAndWritesTheSystemClipboard) {
    std::string system = "the user's own copy";
    g_browser->platform.setClipboardAccess({[&](const std::string& text) { system = text; return true; },
                                            [&](std::string& text) { text = system; return true; }, nullptr});
    Page page;
    EXPECT_EQ(page.eval("[navigator.clipboard instanceof Clipboard, navigator.clipboard instanceof EventTarget, "
                        "typeof ClipboardItem, ClipboardItem.supports('text/plain'), ClipboardItem.supports('image/png')].join()"),
              "true,true,function,true,false");

    page.eval(settle("w0", "navigator.clipboard.writeText('no gesture')"));
    page.eval(settle("r0", "navigator.clipboard.readText()"));
    ASSERT_TRUE(pumpUntil({&page}, page, "w0 !== undefined && r0 !== undefined"));
    EXPECT_EQ(page.eval("w0"), "NotAllowedError");
    EXPECT_EQ(page.eval("r0"), "NotAllowedError");
    EXPECT_EQ(system, "the user's own copy");

    page.activate();
    // What the page did not write is not its to read
    page.eval(settle("r1", "navigator.clipboard.readText()"));
    ASSERT_TRUE(pumpUntil({&page}, page, "r1 !== undefined"));
    EXPECT_EQ(page.eval("r1"), "NotAllowedError");

    page.eval(settle("w1", "navigator.clipboard.writeText('from the page')"));
    ASSERT_TRUE(pumpUntil({&page}, page, "w1 !== undefined"));
    EXPECT_EQ(page.eval("w1"), "ok:undefined");
    EXPECT_EQ(system, "from the page");
    page.eval(settle("r2", "navigator.clipboard.readText()"));
    ASSERT_TRUE(pumpUntil({&page}, page, "r2 !== undefined"));
    EXPECT_EQ(page.eval("r2"), "ok:from the page");

    page.eval(settle("w2", "navigator.clipboard.write([new ClipboardItem({ 'text/plain': new Blob(['as an item'], { type: 'text/plain' }) })])"));
    ASSERT_TRUE(pumpUntil({&page}, page, "w2 !== undefined"));
    EXPECT_EQ(page.eval("w2"), "ok:undefined");
    EXPECT_EQ(system, "as an item");
    page.eval(settle("r3", "navigator.clipboard.read().then(function (items) {"
                           "  return items[0].getType('text/plain').then(function (blob) { return blob.text(); })"
                           "    .then(function (text) { return items.length + ':' + items[0].types.join() + ':' + text; }); })"));
    ASSERT_TRUE(pumpUntil({&page}, page, "r3 !== undefined"));
    EXPECT_EQ(page.eval("r3"), "ok:1:text/plain:as an item");

    page.eval(settle("w3", "navigator.clipboard.write([new ClipboardItem({ 'image/png': new Blob([]) })])"));
    page.eval(settle("w4", "navigator.clipboard.write([{}])"));
    ASSERT_TRUE(pumpUntil({&page}, page, "w3 !== undefined && w4 !== undefined"));
    EXPECT_EQ(page.eval("w3"), "NotAllowedError");
    EXPECT_EQ(page.eval("w4"), "TypeError");
    EXPECT_EQ(system, "as an item");

    // Another origin cannot read what this one wrote
    Page other("https://other.test/index.html");
    other.activate();
    other.eval(settle("r", "navigator.clipboard.readText()"));
    ASSERT_TRUE(pumpUntil({&other}, other, "r !== undefined"));
    EXPECT_EQ(other.eval("r"), "NotAllowedError");
}

TEST_F(PlatformApis, ClipboardNativesRefuseWithoutActivation) {
    std::string system = "secret";
    g_browser->platform.setClipboardAccess({[&](const std::string& text) { system = text; return true; },
                                            [&](std::string& text) { text = system; return true; },
                                            [](const std::string&) { return true; }});
    Page page;
    // A page cannot reach the natives, and the browser decides, whatever the page believes
    page.active = true;
    EXPECT_EQ(page.eval("typeof __zepraPlatform"), "undefined");
    EXPECT_EQ(page.script->evaluate("__zepraPlatform.clipboardRead() + ':' + __zepraPlatform.clipboardWrite('x')", "<zepra-test>").value,
              "1:1");
    EXPECT_EQ(system, "secret");
    Page insecure("http://example.test/index.html");
    insecure.activate();
    EXPECT_EQ(insecure.eval("typeof __zepraPlatform"), "undefined");
    EXPECT_EQ(insecure.script->evaluate("__zepraPlatform.clipboardRead() + ':' + __zepraPlatform.clipboardWrite('x')", "<zepra-test>").value,
              "1:1");
    EXPECT_EQ(system, "secret");
}

TEST_F(PlatformApis, StorageEstimateAndPersistence) {
    Page page;
    page.eval("var est; navigator.storage.estimate().then(function (e) { est = e; });");
    page.eval(settle("persisted", "navigator.storage.persisted()"));
    page.eval(settle("persist", "navigator.storage.persist()"));
    ASSERT_TRUE(pumpUntil({&page}, page, "est !== undefined && persisted !== undefined && persist !== undefined"));
    EXPECT_EQ(page.eval("[typeof est.usage, est.usage >= 0, est.quota, est.usage <= est.quota, navigator.storage instanceof StorageManager].join()"),
              "number,true,5242880,true,true");
    EXPECT_EQ(page.eval("persisted + ',' + persist"), "ok:false,ok:false");

    g_browser->storage.hostOf(page.token)->set(StorageKind::Local, "key", "value");
    Page other("https://other.test/index.html");
    g_browser->storage.hostOf(other.token)->set(StorageKind::Local, "key", "another value");
    page.eval("est = undefined; navigator.storage.estimate().then(function (e) { est = e; });");
    ASSERT_TRUE(pumpUntil({&page}, page, "est !== undefined"));
    EXPECT_EQ(page.eval("est.usage + ':' + est.quota"), "8:5242880");
}

TEST_F(PlatformApis, PermissionsQueryAnswersWhatTheBrowserWouldDo) {
    Page page;
    page.eval(R"JS(
        var states = {}, last;
        ['geolocation', 'notifications', 'camera', 'clipboard-read', 'clipboard-write', 'persistent-storage'].forEach(function (name) {
            navigator.permissions.query({ name: name }).then(function (s) { states[name] = s.state; last = s; });
        });)JS");
    page.eval(settle("unknown", "navigator.permissions.query({ name: 'teleportation' })"));
    page.eval(settle("noName", "navigator.permissions.query({})"));
    page.eval(settle("noArg", "navigator.permissions.query()"));
    ASSERT_TRUE(pumpUntil({&page}, page, "Object.keys(states).length === 6 && unknown !== undefined && noName !== undefined && noArg !== undefined"));
    EXPECT_EQ(page.eval("['geolocation', 'notifications', 'camera', 'clipboard-read', 'clipboard-write', 'persistent-storage']"
                        ".map(function (n) { return states[n]; }).join()"),
              "denied,denied,denied,denied,granted,denied");
    EXPECT_EQ(page.eval("[last instanceof PermissionStatus, last instanceof EventTarget, last.name, last.onchange, "
                        "navigator.permissions instanceof Permissions].join()"),
              "true,true,persistent-storage,,true");
    EXPECT_EQ(page.eval("unknown + ',' + noName + ',' + noArg"), "TypeError,TypeError,TypeError");
    EXPECT_EQ(page.eval("Notification.permission"), "denied");
}

TEST_F(PlatformApis, OnLineFollowsTheBrowserAndFiresEvents) {
    Page page;
    page.eval("var events = []; window.addEventListener('offline', function (e) { events.push(e.type + ':' + navigator.onLine); });"
              "window.ononline = function (e) { events.push(e.type + ':' + navigator.onLine); };");
    EXPECT_EQ(page.eval("String(navigator.onLine)"), "true");
    g_browser->platform.setOnline(false);
    EXPECT_EQ(page.eval("String(navigator.onLine) + events.length"), "false0");
    ASSERT_TRUE(pumpUntil({&page}, page, "events.length === 1"));
    g_browser->platform.setOnline(true);
    ASSERT_TRUE(pumpUntil({&page}, page, "events.length === 2"));
    EXPECT_EQ(page.eval("events.join()"), "offline:false,online:true");
}

TEST_F(PlatformApis, APageThatOnlyListensIsToldThatTheBrowserIsOffline) {
    // (starting a worker reads navigator.onLine, so one page has none)
    Page quiet, page;
    quiet.eval("var events = []; window.addEventListener('offline', function (e) { events.push(e.type); });");
    page.files["/app/w.js"] = "self.addEventListener('offline', function (e) { postMessage(e.type); }); postMessage('ready');";
    page.eval("var events = [], fromWorker = []; window.addEventListener('offline', function (e) { events.push(e.type); });"
              "var w = new Worker('w.js'); w.onmessage = function (e) { fromWorker.push(e.data); };");
    ASSERT_TRUE(pumpUntil({&page}, page, "fromWorker.length === 1"));
    g_browser->platform.setOnline(false);
    ASSERT_TRUE(pumpUntil({&page}, page, "events.length === 1 && fromWorker.length === 2"));
    ASSERT_TRUE(pumpUntil({&quiet}, quiet, "events.length === 1"));
    // One that comes later reads the state, and gets no event for what was before it
    Page late;
    late.eval("var events = []; window.addEventListener('offline', function (e) { events.push(e.type); });"
              "window.addEventListener('online', function (e) { events.push(e.type); });");
    EXPECT_EQ(late.eval("String(navigator.onLine)"), "false");
    pumpFor({&late}, 20);
    g_browser->platform.setOnline(true);
    ASSERT_TRUE(pumpUntil({&late}, late, "events.length === 1"));
    EXPECT_EQ(late.eval("events.join()"), "online");
}

// Services that come after the page has its address: the first use finds them
TEST_F(PlatformApis, ServicesMayComeAfterTheAddress) {
    const std::string url = "https://example.test/app/index.html";
    Page page(url, false), other;
    g_browser->commit(*page.script, url);
    other.eval("var got = []; var ch = new BroadcastChannel('n'); ch.onmessage = function (e) { got.push(e.data); };");
    page.eval("new BroadcastChannel('n').postMessage('here'); var held; navigator.locks.request('res', function () { held = true; });");
    ASSERT_TRUE(pumpUntil({&page, &other}, other, "got.length === 1"));
    ASSERT_TRUE(pumpUntil({&page}, page, "held === true"));
}

TEST_F(PlatformApis, APageWithoutServicesKeepsToItself) {
    Page page("https://example.test/app/index.html", false), other;
    other.eval("var got = []; var ch = new BroadcastChannel('n'); ch.onmessage = function (e) { got.push(e.data); };");
    page.eval("var got = []; var one = new BroadcastChannel('n'), two = new BroadcastChannel('n');"
              "one.onmessage = two.onmessage = function (e) { got.push(e.data); }; one.postMessage('x'); two.close(); one.postMessage('y');"
              "var thrown = ''; try { one.postMessage(function () {}); } catch (e) { thrown = e.name; }");
    page.eval(settle("lock", "navigator.locks.request('res', function () {})"));
    page.eval(settle("query", "navigator.locks.query()"));
    page.eval(settle("copy", "navigator.clipboard.writeText('x')"));
    page.eval(settle("estimate", "navigator.storage.estimate().then(function (e) { return e.usage + '/' + e.quota; })"));
    ASSERT_TRUE(pumpUntil({&page, &other}, page, "[lock, query, copy, estimate].indexOf(undefined) < 0"));
    EXPECT_EQ(page.eval("[thrown, lock, query, copy, estimate, navigator.onLine, got.length].join()"),
              "DataCloneError,SecurityError,SecurityError,NotAllowedError,ok:0/5242880,true,0");
    EXPECT_EQ(other.eval("got.length"), "0");
}

// The browser closes what a document had when it shows another one, whether
// its page is still there or not
TEST_F(PlatformApis, ADocumentThatIsGoneSharesNothing) {
    Page page, other;
    page.eval("var ch = new BroadcastChannel('n'), held = false; navigator.locks.request('res', function () { held = true; return new Promise(function () {}); });");
    ASSERT_TRUE(pumpUntil({&page}, page, "held"));
    other.eval("var got = [], mine = false; var ch = new BroadcastChannel('n'); ch.onmessage = function (e) { got.push(e.data); };"
               "navigator.locks.request('res', function () { mine = true; });");
    g_browser->frames.revoke(page.token);
    ASSERT_TRUE(pumpUntil({&page, &other}, other, "mine"));
    page.eval("ch.postMessage('from the past'); new BroadcastChannel('n').postMessage('again');");
    page.eval(settle("lock", "navigator.locks.request('res', function () {})"));
    ASSERT_TRUE(pumpUntil({&page, &other}, page, "lock !== undefined"));
    EXPECT_EQ(page.eval("lock"), "SecurityError");
    pumpFor({&page, &other}, 20);
    EXPECT_EQ(other.eval("got.length"), "0");
}

TEST_F(PlatformApis, StructuredCloneCopiesBinaryDataAndTransfersBuffers) {
    Page page;
    EXPECT_EQ(page.eval(R"JS(
        var source = { bytes: new Uint8Array([1, 2, 3]), when: new Date(7), map: new Map([['k', [1, 2]]]) };
        source.self = source;
        var copy = structuredClone(source);
        [copy !== source, copy.self === copy, copy.bytes instanceof Uint8Array, copy.bytes !== source.bytes,
         Array.prototype.join.call(copy.bytes), copy.when.getTime(), copy.map.get('k').join('+')].join())JS"),
              "true,true,true,true,1,2,3,7,1+2");
    EXPECT_EQ(page.eval(R"JS(
        var buffer = new Uint8Array([9, 8, 7, 6]).buffer;
        var moved = structuredClone({ data: buffer }, { transfer: [buffer] });
        [buffer.byteLength, buffer.detached, moved.data.byteLength, new Uint8Array(moved.data)[1]].join())JS"),
              "0,true,4,8");
    EXPECT_EQ(page.eval("var s1 = ''; try { structuredClone(function () {}); } catch (e) { s1 = e.name; } s1"), "DataCloneError");
    EXPECT_EQ(page.eval("var s2 = ''; try { structuredClone(1, { transfer: [{}] }); } catch (e) { s2 = e.name; } s2"), "DataCloneError");
    EXPECT_EQ(page.eval("var twice = new ArrayBuffer(2), s3 = ''; try { structuredClone(1, { transfer: [twice, twice] }); } catch (e) { s3 = e.name; } "
                        "s3 + twice.byteLength"),
              "DataCloneError2");
    EXPECT_EQ(page.eval("var s4 = ''; try { structuredClone(1, { transfer: [buffer] }); } catch (e) { s4 = e.name; } s4"), "DataCloneError");
    EXPECT_EQ(page.eval("var s5 = ''; try { structuredClone(); } catch (e) { s5 = e.name; } s5 + structuredClone(5, undefined) + structuredClone('x', {})"),
              "TypeError5x");
}

TEST_F(PlatformApis, AbortSignalAnyTakesAnyIterable) {
    Page page;
    EXPECT_EQ(page.eval("var c1 = new AbortController(), c2 = new AbortController();"
                        "var any = AbortSignal.any(new Set([c1.signal, c2.signal])), before = any.aborted;"
                        "c2.abort(new RangeError('stop'));"
                        "[before, any.aborted, any.reason.name, AbortSignal.any([]).aborted].join()"),
              "false,true,RangeError,false");
}

}  // namespace
