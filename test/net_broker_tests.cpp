// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * net_broker_tests.cpp - the network and cookie broker
 * (source/integration/broker): tokens, what each kind of document may ask for,
 * headers, redirects, preflights, credentials, and that a refused or opaque
 * answer tells the page nothing. The transport is a fake: a table of answers
 * and a list of what was sent.
 */

#include <gtest/gtest.h>

#include "broker/cookie_broker.hpp"
#include "broker/frame_registry.hpp"
#include "broker/net_broker.hpp"

#include "cookie_manager.hpp"

#include <algorithm>
#include <atomic>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace ZepraBrowser::Broker;
using ZepraBrowser::Security::HeaderList;
namespace Sec = ZepraBrowser::Security;

namespace {

const std::string kPage = "https://a.test/dir/page.html";
const std::string kPng("\x89PNG\r\n\x1a\n\0\0\0\rIHDR", 16);

std::string header(const HeaderList& headers, const std::string& name) {
    for (const auto& [n, v] : headers) {
        if (n == name) return v;
    }
    return "(none)";
}

bool has(const HeaderList& headers, const std::string& name) { return header(headers, name) != "(none)"; }

TransportResponse answer(const std::string& body, HeaderList headers = {}, int status = 200) {
    TransportResponse response;
    response.status = status;
    response.statusText = "Text";
    response.headers = std::move(headers);
    response.body = body;
    return response;
}

TransportResponse redirect(const std::string& to, int status = 302, HeaderList headers = {}) {
    headers.emplace_back("Location", to);
    return answer("redirect body", std::move(headers), status);
}

HeaderList allow(const std::string& origin, bool credentials = false) {
    HeaderList headers{{"Access-Control-Allow-Origin", origin}};
    if (credentials) headers.emplace_back("Access-Control-Allow-Credentials", "true");
    return headers;
}

HeaderList with(HeaderList headers, const std::string& name, const std::string& value) {
    headers.emplace_back(name, value);
    return headers;
}

class NetBrokerTest : public ::testing::Test {
protected:
    FrameToken site(const std::string& url = kPage, bool opaque = false) {
        return frames.commit(FrameRecord::forDocument(1, 1, url, opaque, url));
    }

    PageResponse get(FrameToken token, const std::string& url, const std::string& mode = "cors",
                     const std::string& destination = "", const std::string& credentials = "same-origin") {
        PageRequest request;
        request.url = url;
        request.mode = mode;
        request.destination = destination;
        request.credentials = credentials;
        return broker.fetch(token, request);
    }

    static void expectNothingIn(const PageResponse& response) {
        EXPECT_EQ(response.status, 0);
        EXPECT_EQ(response.statusText, "");
        EXPECT_TRUE(response.headers.empty());
        EXPECT_EQ(response.body, "");
        EXPECT_EQ(response.url, "");
        EXPECT_FALSE(response.tainted);
    }

    static void expectRefused(const PageResponse& response) {
        EXPECT_NE(response.error, "");
        EXPECT_FALSE(response.opaque);
        expectNothingIn(response);
        // Script reads the error: it names no URL
        EXPECT_EQ(response.error.find("://"), std::string::npos) << response.error;
        EXPECT_EQ(response.error.find(".test"), std::string::npos) << response.error;
    }

    void expectRefusedUnsent(const PageResponse& response) {
        expectRefused(response);
        EXPECT_TRUE(sent.empty()) << sent.front().url;
        sent.clear();
    }

    FrameRegistry frames;
    std::map<std::string, TransportResponse> answers;   // by "METHOD url", else by URL
    std::vector<TransportRequest> sent;
    std::function<void()> whileSending;
    NetBroker broker{frames, [this](const TransportRequest& request) {
                         sent.push_back(request);
                         if (whileSending) whileSending();
                         auto it = answers.find(request.method + " " + request.url);
                         if (it == answers.end()) it = answers.find(request.url);
                         if (it != answers.end()) return it->second;
                         TransportResponse none;
                         none.error = "no route to " + request.url;
                         return none;
                     }};
};

} // namespace

// ---------------------------------------------------------------------------
// Tokens and records
// ---------------------------------------------------------------------------

TEST(FrameRegistryTest, TokensAreDistinctNonZeroAndNeverReused) {
    FrameRegistry frames;
    std::set<uint64_t> seen;
    uint64_t lastSeq = 0;
    for (int i = 0; i < 2000; ++i) {
        const FrameToken token = frames.commit(FrameRecord::forDocument(1, 1, kPage, false, kPage));
        ASSERT_TRUE(token);
        EXPECT_TRUE(seen.insert(token.value()).second);
        const auto record = frames.lookup(token);
        ASSERT_TRUE(record);
        EXPECT_GT(record->documentSeq, lastSeq);
        lastSeq = record->documentSeq;
        frames.revoke(token);
        EXPECT_FALSE(frames.lookup(token));
    }
}

TEST(FrameRegistryTest, ZeroAndForgedTokensNameNothing) {
    FrameRegistry frames;
    const FrameToken token = frames.commit(FrameRecord::forDocument(1, 1, kPage, false, kPage));
    EXPECT_FALSE(frames.lookup(FrameToken()));
    EXPECT_FALSE(frames.lookup(FrameToken::fromValue(token.value() + 1)));
    EXPECT_FALSE(frames.lookup(FrameToken::fromValue(token.value() ^ 1)));
    EXPECT_FALSE(frames.lookup(FrameToken::fromValue(1)));
    EXPECT_TRUE(frames.lookup(FrameToken::fromValue(token.value())));
}

TEST(FrameRegistryTest, ImpossibleRecordsGetNoToken) {
    FrameRegistry frames;
    auto commit = [&](Requester kind, const std::string& url, const std::string& originUrl, int pageId = 1) {
        FrameRecord record;
        record.kind = kind;
        record.pageId = pageId;
        record.documentUrl = url;
        record.origin = Sec::originOf(originUrl);
        record.cookieInitiator = url;
        return static_cast<bool>(frames.commit(record));
    };
    EXPECT_TRUE(commit(Requester::Site, kPage, kPage));
    EXPECT_FALSE(commit(Requester::Site, "", ""));
    EXPECT_FALSE(commit(Requester::Site, "zepra://start", "zepra://start"));
    EXPECT_FALSE(commit(Requester::Site, "file:///etc/passwd", "file:///etc/passwd"));
    EXPECT_FALSE(commit(Requester::Site, kPage, "https://bank.test/"));
    EXPECT_FALSE(commit(Requester::Site, "about:blank", "zepra://start"));
    EXPECT_FALSE(commit(Requester::BrowserPage, kPage, kPage));
    EXPECT_FALSE(commit(Requester::File, kPage, kPage));
    EXPECT_FALSE(commit(Requester::User, kPage, kPage));
    EXPECT_FALSE(commit(Requester::User, "", ""));
    EXPECT_FALSE(commit(Requester::Site, kPage, kPage, -1));
    // A host that the policy and the network read differently
    ASSERT_FALSE(hostIsUnambiguous("https://a.test:1:2/"));
    EXPECT_FALSE(commit(Requester::Site, "https://a.test:1:2/", "https://a.test:1:2/"));
}

// Whose answers a document's requests may find in the HTTP cache
TEST(FrameRegistryTest, CachePartitions) {
    FrameRegistry frames;
    auto commit = [&](int pageId, const std::string& url, bool opaque, const std::string& initiator,
                      const FrameRecord* around = nullptr) {
        FrameRecord record = FrameRecord::forDocument(pageId, 1, url, opaque, initiator);
        if (around) record.setAround(*around);
        return *frames.lookup(frames.commit(record));
    };
    const FrameRecord page = commit(1, kPage, false, kPage);
    EXPECT_EQ(page.cachePartition(), documentCachePartition("https://www.a.test/other"));   // the site's, whichever host
    std::set<std::string> different{page.cachePartition()};
    auto expectNew = [&](const FrameRecord& record) {
        EXPECT_NE(record.cachePartition(), "");
        EXPECT_TRUE(different.insert(record.cachePartition()).second) << record.cachePartition();
    };
    const FrameRecord evil = commit(1, "https://evil.test/", false, "https://evil.test/");
    expectNew(evil);
    expectNew(commit(1, "http://a.test/", false, "http://a.test/"));
    // a.test in evil.test, and evil.test in a.test
    const FrameRecord inEvil = commit(2, kPage, false, Sec::kOpaqueInitiator, &evil);
    expectNew(inEvil);
    const FrameRecord evilInside = commit(2, "https://evil.test/", false, Sec::kOpaqueInitiator, &page);
    expectNew(evilInside);
    // a.test in evil.test in a.test: its requests carry no SameSite cookies
    expectNew(commit(3, kPage, false, Sec::kOpaqueInitiator, &evilInside));
    // ...but its own frame in a.test is of the same site all the way
    EXPECT_EQ(commit(4, "https://b.a.test/", false, "https://b.a.test/", &page).cachePartition(), page.cachePartition());
    expectNew(commit(1, "file:///home/u/a.html", false, ""));
    expectNew(commit(1, "zepra://start", false, ""));
    // An opaque origin shares with nobody, not even with another one, and
    // a frame of which nobody said what is around it is not guessed at
    EXPECT_EQ(commit(1, kPage, true, kPage).cachePartition(), "");
    EXPECT_EQ(commit(2, kPage, true, kPage, &page).cachePartition(), "");
    EXPECT_EQ(commit(2, "data:text/html,x", false, "", &page).cachePartition(), "");
    EXPECT_EQ(commit(2, kPage, false, kPage).cachePartition(), "");
    // The address may change, its part of the cache does not
    const FrameToken token = frames.commit(FrameRecord::forDocument(1, 1, kPage, false, kPage));
    EXPECT_TRUE(frames.setDocumentUrl(token, "https://a.test/pushed#x"));
    EXPECT_EQ(frames.lookup(token)->cachePartition(), page.cachePartition());
}

// Whose decoded pictures a document may be shown: those of its origin with the
// same site around them
TEST(FrameRegistryTest, ImagePartitions) {
    FrameRegistry frames;
    auto commit = [&](const std::string& url, bool opaque, const FrameRecord* around, bool across = false) {
        FrameRecord record = FrameRecord::forDocument(around ? 2 : 1, 1, url, opaque, across ? Sec::kOpaqueInitiator : url);
        if (around) record.setAround(*around);
        return *frames.lookup(frames.commit(record));
    };
    const FrameRecord page = commit(kPage, false, nullptr), evil = commit("https://evil.test/", false, nullptr);
    const FrameRecord other = commit("https://other.test/", false, nullptr);
    EXPECT_EQ(commit("https://a.test/frame", false, &page).imagePartition(), page.imagePartition());
    EXPECT_NE(commit("https://b.a.test/", false, &page).imagePartition(), page.imagePartition());
    const std::string inEvil = commit(kPage, false, &evil, true).imagePartition();
    EXPECT_NE(inEvil, page.imagePartition());
    EXPECT_NE(inEvil, commit(kPage, false, &other, true).imagePartition());
    EXPECT_EQ(inEvil, commit(kPage, false, &evil, true).imagePartition());
    // a.test in evil.test in a.test: the site around both is a.test, but its requests carry no SameSite cookies
    const FrameRecord evilInside = commit("https://evil.test/", false, &page, true);
    EXPECT_NE(commit(kPage, false, &evilInside, true).imagePartition(), page.imagePartition());
    // One that shares with no other document
    EXPECT_EQ(commit(kPage, true, nullptr).imagePartition(), "");
    EXPECT_EQ(commit("data:text/html,x", false, &page).imagePartition(), "");
}

TEST(FrameRegistryTest, TheSiteForCookiesIsNeverEmptyOrAnothers) {
    FrameRegistry frames;
    auto initiatorOf = [&](const std::string& url, bool opaque, const std::string& initiator) {
        return frames.lookup(frames.commit(FrameRecord::forDocument(1, 1, url, opaque, initiator)))->cookieInitiator;
    };
    EXPECT_EQ(initiatorOf(kPage, false, kPage), kPage);
    EXPECT_EQ(initiatorOf(kPage, false, ""), Sec::kOpaqueInitiator);
    EXPECT_EQ(initiatorOf(kPage, false, "https://bank.test/"), Sec::kOpaqueInitiator);
    EXPECT_EQ(initiatorOf(kPage, true, kPage), Sec::kOpaqueInitiator);
    EXPECT_EQ(initiatorOf("zepra://start", false, ""), Sec::kOpaqueInitiator);
    EXPECT_EQ(initiatorOf("data:text/html,x", false, ""), Sec::kOpaqueInitiator);
}

TEST(FrameRegistryTest, ManyThreads) {
    FrameRegistry frames;
    std::atomic<int> wrong{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < 500; ++i) {
                const FrameToken token = frames.commit(FrameRecord::forDocument(t, t, kPage, false, kPage));
                const auto record = frames.lookup(token);
                if (!record || record->pageId != t) ++wrong;
                frames.revoke(token);
                if (frames.lookup(token)) ++wrong;
            }
        });
    }
    for (std::thread& thread : threads) thread.join();
    EXPECT_EQ(wrong, 0);
}

TEST_F(NetBrokerTest, UnknownTokensAreRefused) {
    const FrameToken token = site();
    answers["https://a.test/x"] = answer("secret");
    expectRefusedUnsent(get(FrameToken(), "https://a.test/x"));
    expectRefusedUnsent(get(FrameToken::fromValue(token.value() + 1), "https://a.test/x"));
    EXPECT_EQ(get(token, "https://a.test/x").body, "secret");
    sent.clear();
    frames.revoke(token);
    expectRefusedUnsent(get(token, "https://a.test/x"));
    // Nor does a new document at the same place bring the old token back
    site();
    expectRefusedUnsent(get(token, "https://a.test/x"));
}

// A beacon or click pixel that the page sent before it went still arrives
// where it was meant to, by the rules of the page that sent it; the answer
// reaches nobody
TEST_F(NetBrokerTest, ADocumentGoneMeanwhileGetsNoAnswer) {
    FrameToken token = site();
    answers["https://a.test/x"] = redirect("https://a.test/y");
    answers["https://a.test/y"] = answer("secret");
    whileSending = [&] { frames.revoke(token); };
    expectRefused(get(token, "https://a.test/x"));
    ASSERT_EQ(sent.size(), 2u);
    EXPECT_TRUE(sent[1].sendCookies);
    EXPECT_EQ(sent[1].cookieInitiator, kPage);
    sent.clear();
    expectRefusedUnsent(get(token, "https://a.test/x"));   // (a new one is not sent)

    // Gone during the preflight
    PageRequest beacon;
    beacon.url = "https://b.test/beacon";
    beacon.method = "POST";
    beacon.body = "{}";
    beacon.headers = {{"Content-Type", "application/json"}};
    answers["OPTIONS https://b.test/beacon"] =
        answer("", with(allow("https://a.test"), "Access-Control-Allow-Headers", "content-type"), 204);
    answers["POST https://b.test/beacon"] = answer("secret", allow("https://a.test"));
    token = site();
    expectRefused(broker.fetch(token, beacon));
    ASSERT_EQ(sent.size(), 2u);
    EXPECT_EQ(sent[1].body, "{}");
    // The rules still hold for it
    answers["OPTIONS https://b.test/beacon"] = answer("", {}, 204);
    sent.clear();
    token = site();
    expectRefused(broker.fetch(token, beacon));
    EXPECT_EQ(sent.size(), 1u);
    answers["https://a.test/x"] = redirect("file:///etc/passwd");
    sent.clear();
    token = site();
    expectRefused(get(token, "https://a.test/x", "no-cors", "image"));
    EXPECT_EQ(sent.size(), 1u);
}

// ---------------------------------------------------------------------------
// What may be asked for
// ---------------------------------------------------------------------------

TEST_F(NetBrokerTest, SameOriginAnswer) {
    answers["https://a.test/dir/x?q=1"] =
        answer("body", {{"Content-Type", "text/plain"}, {"X-Own", "1"}, {"Set-Cookie", "s=1; HttpOnly"}});
    const PageResponse response = get(site(), "x?q=1#frag");
    EXPECT_EQ(response.error, "");
    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.statusText, "Text");
    EXPECT_EQ(response.body, "body");
    EXPECT_EQ(response.url, "https://a.test/dir/x?q=1");
    EXPECT_TRUE(has(response.headers, "X-Own"));
    EXPECT_FALSE(has(response.headers, "Set-Cookie"));
    EXPECT_FALSE(response.opaque);
    EXPECT_FALSE(response.tainted);
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_TRUE(sent[0].sendCookies);
    EXPECT_EQ(sent[0].cookieInitiator, kPage);
    EXPECT_EQ(header(sent[0].headers, "Referer"), kPage);
    EXPECT_FALSE(has(sent[0].headers, "Origin"));
}

TEST_F(NetBrokerTest, TheRefererIsTheAddressItAskedFrom) {
    PageRequest request;
    request.url = "https://a.test/x";
    for (const auto& [from, referer] : {std::pair<std::string, std::string>{"https://a.test/before", "https://a.test/before"},
                                        {"https://b.test/other", kPage}, {"http://a.test/", kPage}, {"nonsense", kPage}}) {
        request.askedFrom = from;
        broker.fetch(site(), request);
        EXPECT_EQ(header(sent.back().headers, "Referer"), referer) << from;
    }
}

TEST_F(NetBrokerTest, ASiteReachesNoLocalOrBrowserUrl) {
    const FrameToken token = site();
    for (const char* url : {"file:///etc/passwd", "FILE:///etc/passwd", " file:///etc/passwd", "fi\nle:///etc/passwd",
                            "zepra://settings", "view-source:https://a.test/", "chrome://x", "about:config", "about:blank",
                            "javascript:1", "blob:https://a.test/id", "ws://a.test/", "ftp://a.test/", "mailto:x@a.test"}) {
        for (const char* mode : {"cors", "no-cors", "same-origin"}) {
            for (const char* destination : {"", "xhr", "image", "video", "script", "style", "font", "worker"}) {
                SCOPED_TRACE(std::string(url) + " " + mode + " " + destination);
                expectRefusedUnsent(get(token, url, mode, destination));
            }
        }
    }
}

TEST_F(NetBrokerTest, AFilePageGetsNoOtherFile) {
    const FrameToken token = frames.commit(FrameRecord::forDocument(1, 1, "file:///home/u/clip.png", false, ""));
    answers["file:///home/u/clip.png"] = answer(kPng, {{"Content-Type", "image/png"}});
    for (const char* destination : {"", "xhr", "image", "video", "script", "style", "font"}) {
        SCOPED_TRACE(destination);
        for (const char* mode : {"cors", "no-cors", "same-origin"}) {
            expectRefusedUnsent(get(token, "secret.txt", mode, destination));
            expectRefusedUnsent(get(token, "file:///etc/passwd", mode, destination));
            expectRefusedUnsent(get(token, "file:///home/u/x/../clip.png/../secret.txt", mode, destination));
        }
    }
    // Its own bytes, for showing, never for script
    expectRefusedUnsent(get(token, "clip.png", "cors", ""));
    expectRefusedUnsent(get(token, "clip.png", "no-cors", "xhr"));
    const PageResponse own = get(token, "clip.png#t=1", "no-cors", "image");
    EXPECT_EQ(own.body, kPng);
    EXPECT_TRUE(own.tainted);
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_FALSE(sent[0].sendCookies);
}

// A saved page with its pictures next to it: shown, never read, and nothing
// from outside the folder the browser granted
TEST_F(NetBrokerTest, AFilePageShowsItsFolderWhenGranted) {
    FrameRecord record = FrameRecord::forDocument(1, 1, "file:///home/u/saved/page.html", false, "");
    record.localFolder = FrameRecord::folderOf(record.documentUrl);
    const FrameToken token = frames.commit(record);
    const HeaderList text{{"Content-Type", "text/plain"}}, script{{"Content-Type", "application/javascript"}};
    answers["file:///home/u/saved/img/a.png"] = answer(kPng, {{"Content-Type", "image/png"}});
    answers["file:///home/u/saved/page.js"] = answer("var a = 1;", script);
    answers["file:///home/u/saved/notes.txt"] = answer("var secret = 1;", text);
    answers["file:///home/u/saved/keys.json"] = answer("[\"secret\"]", {{"Content-Type", "application/json"}});

    const PageResponse image = get(token, "img/a.png", "no-cors", "image");
    EXPECT_EQ(image.body, kPng);
    EXPECT_TRUE(image.tainted);
    EXPECT_EQ(get(token, "page.js?v=1#x", "no-cors", "script").error, "No response");   // (asked for with its query)
    EXPECT_EQ(get(token, "page.js", "no-cors", "script").body, "var a = 1;");
    // What it is not cannot be had by asking for it as something else
    for (const char* destination : {"script", "style", "image", "video", "font"}) {
        expectRefused(get(token, "notes.txt", "no-cors", destination));
        expectRefused(get(token, "keys.json", "no-cors", destination));
    }
    sent.clear();
    for (const char* mode : {"cors", "no-cors", "same-origin"}) {
        expectRefusedUnsent(get(token, "img/a.png", mode, ""));
        expectRefusedUnsent(get(token, "page.js", mode, "xhr"));
        expectRefusedUnsent(get(token, "page.js", mode, "worker"));
    }
    for (const char* url : {"../other.png", "file:///home/u/other.png", "file:///home/u/saved", "file:///home/u/saved/",
                            "%2e%2e/other.png", "img/%2E%2e/%2e./other.png", "..%2fother.png", "..%5cother.png",
                            "a.png%00.html", "file:///home/u/savedx/a.png", "file://host/home/u/saved/a.png",
                            "file:////host/home/u/saved/a.png"}) {
        SCOPED_TRACE(url);
        expectRefusedUnsent(get(token, url, "no-cors", "script"));
        expectRefusedUnsent(get(token, url, "no-cors", "worker"));
        expectRefusedUnsent(get(token, url, "no-cors", "track"));
    }
}

// Offline documentation: the pictures and styles of a page in a folder are
// in another folder above it. What is not a picture or style stays out.
TEST_F(NetBrokerTest, AFilePageShowsPicturesFromOutsideItsFolder) {
    FrameRecord record = FrameRecord::forDocument(1, 1, "file:///home/u/docs/api/page.html", false, "");
    record.localFolder = FrameRecord::folderOf(record.documentUrl);
    const FrameToken token = frames.commit(record);
    answers["file:///home/u/docs/static/a.png"] = answer(kPng, {{"Content-Type", "image/png"}});
    answers["file:///home/u/docs/static/a.css"] = answer("p { color: red }", {{"Content-Type", "text/css"}});
    answers["file:///home/u/docs/static/a.js"] = answer("var a = 1;", {{"Content-Type", "text/javascript"}});
    answers["file:///home/u/.ssh/id"] = answer("var secret = 1;");
    answers["file:///home/u/keys.json"] = answer("[\"secret\"]", {{"Content-Type", "application/json"}});
    const PageResponse image = get(token, "../static/a.png", "no-cors", "image");
    EXPECT_EQ(image.body, kPng);
    EXPECT_TRUE(image.tainted);
    EXPECT_EQ(get(token, "../static/a.css", "no-cors", "style").body, "p { color: red }");
    for (const char* url : {"../../.ssh/id", "../../keys.json", "../static/a.js"}) {
        for (const char* destination : {"image", "style", "video", "font"}) {
            SCOPED_TRACE(std::string(url) + " " + destination);
            expectRefused(get(token, url, "no-cors", destination));
        }
    }
    sent.clear();
    for (const char* destination : {"script", "worker", "track"})
        expectRefusedUnsent(get(token, "../static/a.js", "no-cors", destination));
    for (const char* mode : {"cors", "no-cors", "same-origin"}) {
        for (const char* destination : {"", "xhr"}) expectRefusedUnsent(get(token, "../static/a.png", mode, destination));
        if (mode != std::string("no-cors")) expectRefusedUnsent(get(token, "../static/a.png", mode, "image"));
    }
    for (const char* url : {"file://host/share/a.png", "file:////host/share/a.png", "..%2fstatic/a.png",
                            "../static%5c..%5ca.png", "../static/a.png%00"})
        expectRefusedUnsent(get(token, url, "no-cors", "image"));
}

// Google Fonts' style sheet, saved with a page, is just "css2"
TEST_F(NetBrokerTest, ALocalStyleSheetMayHaveANameWithoutAType) {
    FrameRecord record = FrameRecord::forDocument(1, 1, "file:///home/u/saved/page.html", false, "");
    record.localFolder = FrameRecord::folderOf(record.documentUrl);
    const FrameToken token = frames.commit(record);
    answers["file:///home/u/saved/css2"] = answer("@font-face { font-family: A; }");
    answers["file:///home/u/saved/env"] = answer("API_KEY = 'secret'");
    EXPECT_EQ(get(token, "css2", "no-cors", "style").body, "@font-face { font-family: A; }");
    for (const char* destination : {"script", "style", "image", "video", "font"}) {
        SCOPED_TRACE(destination);
        expectRefused(get(token, "env", "no-cors", destination));   // (it would run)
    }
}

// The transport says which file it read: a link in the folder may lead anywhere
TEST_F(NetBrokerTest, ALocalScriptIsJudgedByTheFileItIs) {
    FrameRecord record = FrameRecord::forDocument(1, 1, "file:///home/u/link/page.html", false, "");
    record.localFolder = FrameRecord::folderOf(record.documentUrl);
    record.realFolders = {"file:///srv/real/", "file:///srv/shared/"};   // of the folder, and of page.html
    const FrameToken token = frames.commit(record);
    const std::string type = "text/javascript";
    auto lead = [&](const std::string& name, const std::string& real, const std::string& kind) {
        TransportResponse file = answer("run()", kind.empty() ? HeaderList{} : HeaderList{{"Content-Type", kind}});
        file.url = real;
        answers["file:///home/u/link/" + name] = file;
    };
    lead("own.js", "file:///srv/real/own.js", type);
    lead("shared.js", "file:///srv/shared/lib/a.js", type);
    for (const char* name : {"own.js", "shared.js"}) EXPECT_EQ(get(token, name, "no-cors", "script").body, "run()") << name;
    lead("out.js", "file:///home/u/.env", type);
    lead("near.js", "file:///srv/realistic/a.js", type);
    lead("text.js", "file:///srv/real/notes.txt", "text/plain");
    for (const char* name : {"out.js", "near.js", "text.js"}) {
        SCOPED_TRACE(name);
        expectRefused(get(token, name, "no-cors", "script"));
    }
    // A picture may be anywhere, as when its own address says so
    TransportResponse picture = answer(kPng, {{"Content-Type", "image/png"}});
    picture.url = "file:///home/u/pictures/a.png";
    answers["file:///home/u/link/a.png"] = picture;
    EXPECT_EQ(get(token, "a.png", "no-cors", "image").body, kPng);
}

// "Save page as" keeps the last part of a script's address as its name
TEST_F(NetBrokerTest, AScriptSavedWithThePageMayHaveANameThatSaysNothing) {
    auto page = [&](const std::string& url) {
        FrameRecord record = FrameRecord::forDocument(1, 1, url, false, "");
        record.localFolder = FrameRecord::folderOf(record.documentUrl);
        return frames.commit(record);
    };
    const std::string script = "(function () { run(); })();", folder = "file:///home/u/";
    const FrameToken token = page(folder + "A%20page.html");
    for (const char* name : {"A%20page_files/js", "A%20page_files/load.php", "A%20page.files/saved_resource", "A%20page_files/sub/js"}) {
        answers[folder + name] = answer(script);
        EXPECT_EQ(get(token, name, "no-cors", "script").body, script) << name;
    }
    // Not what is no script, what its name says is something else, or what lies elsewhere
    answers[folder + "A%20page_files/env"] = answer("API_KEY = 'secret'");
    answers[folder + "A%20page_files/notes.txt"] = answer(script, {{"Content-Type", "text/plain"}});
    answers[folder + "js"] = answers[folder + "B_files/js"] = answers[folder + "page_files/js"] = answer(script);
    for (const char* name : {"A%20page_files/env", "A%20page_files/notes.txt", "js", "B_files/js", "page_files/js"}) {
        SCOPED_TRACE(name);
        expectRefused(get(token, name, "no-cors", "script"));
    }
    // A frame saved with the page is in that folder itself
    EXPECT_EQ(get(page(folder + "A%20page_files/frame.html"), "js", "no-cors", "script").body, script);
}

TEST(FrameRegistryTest, OnlyALocalPageHasAFolderAndOnlyItsOwn) {
    FrameRegistry frames;
    auto folderAfter = [&](const std::string& url, const std::string& folder) {
        FrameRecord record = FrameRecord::forDocument(1, 1, url, false, url);
        record.localFolder = folder;
        return frames.lookup(frames.commit(record))->localFolder;
    };
    EXPECT_EQ(folderAfter("file:///home/u/a.html?x=/y/#/z/", "file:///home/u/"), "file:///home/u/");
    EXPECT_EQ(folderAfter("file:///home/u/a.html", "file:///"), "");
    EXPECT_EQ(folderAfter("file:///home/u/a.html", "file:///etc/"), "");
    EXPECT_EQ(folderAfter(kPage, "file:///home/u/"), "");
    EXPECT_EQ(folderAfter("zepra://start", "file:///home/u/"), "");
    EXPECT_EQ(FrameRecord::folderOf("file:///a.html"), "");   // the whole disk
    EXPECT_EQ(FrameRecord::folderOf(kPage), "");
}

TEST(FrameRegistryTest, ADocumentMovesOnlyWithinItsOrigin) {
    FrameRegistry frames;
    const FrameToken token = frames.commit(FrameRecord::forDocument(1, 1, kPage, false, kPage));
    auto urlOf = [&](FrameToken of) { return frames.lookup(of)->documentUrl; };
    EXPECT_TRUE(frames.setDocumentUrl(token, "https://a.test/other?x#y"));
    EXPECT_EQ(urlOf(token), "https://a.test/other?x#y");
    for (const char* url : {"https://bank.test/", "http://a.test/", "https://a.test:8443/", "file:///etc/passwd",
                            "zepra://start", "about:blank", "javascript:1", ""}) {
        EXPECT_FALSE(frames.setDocumentUrl(token, url)) << url;
        EXPECT_EQ(urlOf(token), "https://a.test/other?x#y");
    }
    EXPECT_EQ(frames.lookup(token)->cookieInitiator, kPage);

    // A sandboxed page may still change its address, and stays without an origin
    const FrameToken sandboxed = frames.commit(FrameRecord::forDocument(2, 1, kPage, true, kPage));
    EXPECT_TRUE(frames.setDocumentUrl(sandboxed, "https://a.test/other"));
    EXPECT_TRUE(frames.lookup(sandboxed)->origin.opaque);
    EXPECT_FALSE(frames.setDocumentUrl(sandboxed, "https://bank.test/"));

    const FrameToken file = frames.commit(FrameRecord::forDocument(3, 1, "file:///home/u/a.html", false, ""));
    EXPECT_TRUE(frames.setDocumentUrl(file, "file:///home/u/a.html#part"));
    EXPECT_FALSE(frames.setDocumentUrl(file, "file:///home/u/secret.html"));
    const FrameToken blank = frames.commit(FrameRecord::forDocument(4, 1, "about:blank", true, ""));
    EXPECT_FALSE(frames.setDocumentUrl(blank, kPage));

    frames.revoke(token);
    EXPECT_FALSE(frames.setDocumentUrl(token, kPage));
    EXPECT_FALSE(frames.setDocumentUrl(FrameToken(), kPage));
}

TEST_F(NetBrokerTest, AFilePageHasNoOriginOnTheWeb) {
    const FrameToken token = frames.commit(FrameRecord::forDocument(1, 1, "file:///home/u/x.html", false, ""));
    answers["https://b.test/open"] = answer("open", allow("*"));
    answers["https://b.test/closed"] = answer("closed");
    EXPECT_EQ(get(token, "https://b.test/open").body, "open");
    EXPECT_EQ(header(sent[0].headers, "Origin"), "null");
    EXPECT_FALSE(has(sent[0].headers, "Referer"));
    EXPECT_FALSE(sent[0].sendCookies);
    expectRefused(get(token, "https://b.test/closed"));
}

TEST_F(NetBrokerTest, ABrowserPageIsNotAllPowerful) {
    const FrameToken token = frames.commit(FrameRecord::forDocument(1, 1, "zepra://start", false, ""));
    answers["file:///home/u/wall.png"] = answer(kPng, {{"Content-Type", "image/png"}});
    answers["https://b.test/closed"] = answer("closed");
    EXPECT_EQ(get(token, "file:///home/u/wall.png", "no-cors", "image").body, kPng);
    sent.clear();
    expectRefusedUnsent(get(token, "file:///home/u/wall.png", "cors", ""));
    expectRefusedUnsent(get(token, "zepra://settings", "no-cors", "image"));
    expectRefused(get(token, "https://b.test/closed"));
    EXPECT_EQ(header(sent[0].headers, "Origin"), "null");
    // It does not speak for the user to the cookie jar
    EXPECT_EQ(sent[0].cookieInitiator, Sec::kOpaqueInitiator);
}

TEST_F(NetBrokerTest, DocumentsModesAndMethodsThatAreRefused) {
    const FrameToken token = site();
    for (const char* destination : {"document", "iframe", "frame", "embed", "object", "Image", "nonsense"})
        expectRefusedUnsent(get(token, "https://a.test/x", "no-cors", destination));
    for (const char* mode : {"", "navigate", "websocket", "CORS"}) expectRefusedUnsent(get(token, "https://a.test/x", mode));
    for (const char* credentials : {"", "all", "Include"})
        expectRefusedUnsent(get(token, "https://a.test/x", "cors", "", credentials));
    for (const char* method : {"", "CONNECT", "trace", "Track", "GET /evil HTTP/1.1\r\nHost:", "G ET"}) {
        PageRequest request;
        request.url = "https://a.test/x";
        request.method = method;
        expectRefusedUnsent(broker.fetch(token, request));
    }
}

TEST_F(NetBrokerTest, HostsThatReadTwoWaysAreRefusedOrSettled) {
    const FrameToken token = site();
    // "\" is a "/": the host is a.test, as the policy judged it
    answers["https://a.test/@b.test/x"] = answer("own");
    EXPECT_EQ(get(token, "https://a.test\\@b.test/x").body, "own");
    EXPECT_EQ(sent.back().url, "https://a.test/@b.test/x");
    sent.clear();
    expectRefusedUnsent(get(token, "https:///x"));
    expectRefusedUnsent(get(token, "https://"));
    // Credentials in the URL are not sent
    answers["https://a.test/x"] = answer("own");
    EXPECT_EQ(get(token, "https://user:pw@a.test/x").url, "https://a.test/x");
    EXPECT_EQ(sent.back().url, "https://a.test/x");
}

TEST_F(NetBrokerTest, MixedContent) {
    const FrameToken token = site();
    answers["https://b.test/i.png"] = answer(kPng, {{"Content-Type", "image/png"}});
    for (const char* destination : {"", "xhr", "script", "style", "font", "track"})
        expectRefusedUnsent(get(token, "http://b.test/x", "no-cors", destination));
    EXPECT_EQ(get(token, "http://b.test/i.png", "no-cors", "image").body, kPng);
    EXPECT_EQ(sent[0].url, "https://b.test/i.png");
    // A blank frame's document has its origin's rules
    FrameRecord blank = FrameRecord::forDocument(2, 1, "about:blank", false, kPage);
    blank.origin = Sec::originOf(kPage);
    const FrameToken inner = frames.commit(blank);
    ASSERT_TRUE(inner);
    sent.clear();
    expectRefusedUnsent(get(inner, "http://b.test/x"));
}

// A document without an address of its own is as secure as the page around it
TEST_F(NetBrokerTest, MixedContentInsideASecurePage) {
    const std::string dataUrl = "data:text/html,x", http = "http://b.test/s.js";
    answers[http] = answer("run()", {{"Content-Type", "text/javascript"}});
    auto record = [&](int pageId, const std::string& url, const FrameRecord* around) {
        FrameRecord made = FrameRecord::forDocument(pageId, 1, url, false, url);
        if (around) made.setAround(*around);
        return frames.commit(made);
    };
    const FrameRecord secure = *frames.lookup(record(1, kPage, nullptr));
    const FrameRecord plain = *frames.lookup(record(1, "http://a.test/", nullptr));
    const FrameToken inSecure = record(2, dataUrl, &secure);
    expectRefusedUnsent(get(inSecure, http, "no-cors", "script"));
    EXPECT_TRUE(get(record(2, dataUrl, &plain), http, "no-cors", "script").body == "run()");
    // At any depth, also for a page of http://localhost, which may be there
    const FrameRecord outer = *frames.lookup(inSecure);
    const FrameRecord local = *frames.lookup(record(3, "http://localhost/", &outer));
    sent.clear();
    expectRefusedUnsent(get(record(4, dataUrl, &local), http, "no-cors", "script"));
    expectRefusedUnsent(get(record(3, "http://localhost/", &outer), http, "no-cors", "script"));
    // Nobody said what is around it
    expectRefusedUnsent(get(record(2, dataUrl, nullptr), http, "no-cors", "script"));
}

// A page around it that has no site is known not to be secure
TEST_F(NetBrokerTest, AFrameInAPageWithoutAnAddressIsNotInASecureOne) {
    const std::string http = "http://b.test/s.js";
    answers[http] = answer("run()", {{"Content-Type", "text/javascript"}});
    for (const char* top : {"data:text/html,x", "about:blank"}) {
        SCOPED_TRACE(top);
        const FrameRecord around = *frames.lookup(site(top));
        FrameRecord frame = FrameRecord::forDocument(2, 1, "http://b.test/", false, Sec::kOpaqueInitiator);
        frame.setAround(around);
        const FrameToken token = frames.commit(frame);
        EXPECT_FALSE(frames.lookup(token)->insideSecurePage);
        EXPECT_EQ(frames.lookup(token)->cachePartition(), "");
        EXPECT_EQ(get(token, http, "no-cors", "script").body, "run()");
        // At the next depth too
        FrameRecord inner = FrameRecord::forDocument(3, 1, "http://b.test/", false, Sec::kOpaqueInitiator);
        inner.setAround(*frames.lookup(token));
        EXPECT_EQ(get(frames.commit(inner), http, "no-cors", "script").body, "run()");
    }
}

TEST_F(NetBrokerTest, DataUrls) {
    const std::string url = "data:text/plain,hi";
    answers[url] = answer("hi", {{"Content-Type", "text/plain"}});
    const PageResponse response = get(site(kPage, true), url);
    EXPECT_EQ(response.body, "hi");
    EXPECT_FALSE(response.tainted);
    EXPECT_FALSE(sent[0].sendCookies);
    EXPECT_TRUE(sent[0].headers.empty());
}

// ---------------------------------------------------------------------------
// Headers
// ---------------------------------------------------------------------------

TEST_F(NetBrokerTest, ForbiddenHeadersAreDropped) {
    answers["https://a.test/x"] = answer("ok");
    PageRequest request;
    request.url = "https://a.test/x";
    request.method = "post";
    request.body = "12345";
    request.headers = {{"Content-Length", "0"}, {"content-length", "3"}, {"Transfer-Encoding", "chunked"},
                       {"Host", "b.test"}, {"Cookie", "s=1"}, {"Origin", "https://b.test"},
                       {"Referer", "https://b.test/"}, {"Sec-Fetch-Site", "none"}, {"Proxy-Authorization", "x"},
                       {"Connection", "close"}, {"X-Fine", "1"}};
    EXPECT_EQ(broker.fetch(site(), request).body, "ok");
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent[0].method, "POST");
    EXPECT_EQ(sent[0].body, "12345");
    const HeaderList expected{{"X-Fine", "1"}, {"Referer", kPage}, {"Origin", "https://a.test"}};
    EXPECT_EQ(sent[0].headers, expected);
}

TEST_F(NetBrokerTest, HeadersThatWouldSplitTheRequestAreRefused) {
    const FrameToken token = site();
    const std::vector<std::pair<std::string, std::string>> bad = {
        {"X-A", "1\r\nCookie: s=1"}, {"X-A", "1\nHost: b.test"}, {"X-A", std::string("1\0" "2", 3)},
        {"X-A: 1\r\nCookie", "s=1"}, {"Cookie ", "s=1"}, {" Cookie", "s=1"}, {"Content-Length:", "0"}, {"", "x"}};
    for (const auto& one : bad) {
        PageRequest request;
        request.url = "https://a.test/x";
        request.headers = {one};
        expectRefusedUnsent(broker.fetch(token, request));
    }
}

TEST_F(NetBrokerTest, AGetHasNoBody) {
    answers["https://a.test/x"] = answer("ok");
    PageRequest request;
    request.url = "https://a.test/x";
    request.body = "GET /smuggled HTTP/1.1";
    broker.fetch(site(), request);
    EXPECT_EQ(sent[0].body, "");
}

// ---------------------------------------------------------------------------
// Other origins: cors, no-cors, same-origin
// ---------------------------------------------------------------------------

TEST_F(NetBrokerTest, CorsAnswers) {
    const FrameToken token = site();
    answers["https://b.test/closed"] = answer("secret", {{"X-Secret", "1"}});
    answers["https://b.test/other"] = answer("secret", allow("https://c.test"));
    answers["https://b.test/open"] = answer("open", with(allow("https://a.test"), "X-Hidden", "1"));
    expectRefused(get(token, "https://b.test/closed"));
    expectRefused(get(token, "https://b.test/other"));
    const PageResponse open = get(token, "https://b.test/open");
    EXPECT_EQ(open.body, "open");
    EXPECT_FALSE(has(open.headers, "X-Hidden"));
    EXPECT_FALSE(open.tainted);
    EXPECT_EQ(header(sent.back().headers, "Origin"), "https://a.test");
    EXPECT_EQ(header(sent.back().headers, "Referer"), "https://a.test/");
    sent.clear();
    expectRefusedUnsent(get(token, "https://b.test/open", "same-origin"));
    expectRefusedUnsent(get(token, "https://b.test/open", "cors", "worker"));
    // The port and the scheme are part of an origin, the case of the host is not
    expectRefusedUnsent(get(token, "https://a.test:8443/", "same-origin"));
    answers["https://A.TEST/x"] = answer("own");
    EXPECT_EQ(get(token, "https://A.TEST/x", "same-origin").body, "own");
}

TEST_F(NetBrokerTest, AnOpaqueAnswerIsEmpty) {
    answers["https://b.test/x"] = answer("secret", {{"X-Secret", "1"}}, 404);
    for (const char* destination : {"", "xhr"}) {
        const PageResponse response = get(site(), "https://b.test/x", "no-cors", destination, "include");
        EXPECT_TRUE(response.opaque);
        EXPECT_EQ(response.error, "");
        expectNothingIn(response);
    }
}

TEST_F(NetBrokerTest, NoCorsAllowsOnlySimpleRequests) {
    PageRequest request;
    request.url = "https://b.test/x";
    request.mode = "no-cors";
    request.headers = {{"X-Custom", "1"}};
    expectRefusedUnsent(broker.fetch(site(), request));
    request.headers = {{"Content-Type", "application/json"}};
    request.method = "POST";
    expectRefusedUnsent(broker.fetch(site(), request));
    // Pieces of another site's file could be passed off as something else
    request.headers = {{"Range", "bytes=100-"}};
    request.method = "GET";
    request.destination = "video";
    expectRefusedUnsent(broker.fetch(site(), request));
    request.headers.clear();
    request.method = "PUT";
    expectRefusedUnsent(broker.fetch(site(), request));
}

// ...nor what a server may read as something else than the form it seems
TEST_F(NetBrokerTest, UnsafeHeaderValuesNeedAPreflight) {
    PageRequest request;
    request.url = "https://b.test/x";
    request.method = "POST";
    request.headers = {{"Content-Type", "text/plain; {\"(<>@\":1}"}};
    request.mode = "no-cors";
    expectRefusedUnsent(broker.fetch(site(), request));
    request.mode = "cors";
    expectRefused(broker.fetch(site(), request));
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_TRUE(sent[0].preflight);
    EXPECT_EQ(header(sent[0].headers, "Access-Control-Request-Headers"), "content-type");
}

// Where another site's redirect went and what its server said besides the
// bytes could name the user
TEST_F(NetBrokerTest, ATaintedAnswerTellsNothingButItsType) {
    const FrameToken token = site();
    answers["https://b.test/me"] = redirect("https://b.test/i.png?user=alice");
    answers["https://b.test/i.png?user=alice"] =
        answer(kPng, {{"Content-Type", "image/png"}, {"Content-Length", "16"}, {"Last-Modified", "today"}}, 203);
    const PageResponse image = get(token, "https://b.test/me#x", "no-cors", "image", "include");
    EXPECT_EQ(image.body, kPng);
    EXPECT_TRUE(image.tainted);
    EXPECT_EQ(image.url, "https://b.test/me");
    EXPECT_EQ(image.status, 200);
    EXPECT_EQ(image.statusText, "");
    EXPECT_EQ(image.headers, (HeaderList{{"Content-Type", "image/png"}}));
    // An error page is an error, whatever it shows
    answers["https://b.test/404.png"] = answer(kPng, {{"Content-Type", "image/png"}}, 404);
    expectRefused(get(token, "https://b.test/404.png", "no-cors", "image"));
    // A style sheet's relative URLs are those of its last address
    answers["https://b.test/lib.css"] = redirect("https://b.test/lib@2/dist/lib.css");
    answers["https://b.test/lib@2/dist/lib.css"] = answer("p { color: red }", {{"Content-Type", "text/css"}});
    EXPECT_EQ(get(token, "https://b.test/lib.css", "no-cors", "style").url, "https://b.test/lib@2/dist/lib.css");
}

TEST_F(NetBrokerTest, OpaqueResponseBlocking) {
    const FrameToken token = site();
    answers["https://b.test/i.png"] =
        answer(kPng, {{"Content-Type", "image/png"}, {"X-Secret", "1"}, {"Access-Control-Expose-Headers", "X-Secret"}});
    answers["https://b.test/s.js"] = answer("var a = 1;", {{"Content-Type", "text/javascript"}});
    answers["https://b.test/me.json"] = answer("{\"name\":\"secret\"}", {{"Content-Type", "application/json"}});
    answers["https://b.test/inbox"] = answer("<!doctype html><title>secret</title>", {{"Content-Type", "text/html"}});
    const PageResponse image = get(token, "https://b.test/i.png", "no-cors", "image", "include");
    EXPECT_EQ(image.body, kPng);
    EXPECT_TRUE(image.tainted);
    EXPECT_FALSE(image.opaque);
    EXPECT_FALSE(has(image.headers, "X-Secret"));
    EXPECT_EQ(get(token, "https://b.test/s.js", "no-cors", "script").body, "var a = 1;");
    for (const char* destination : {"script", "image", "style", "video", "font"}) {
        SCOPED_TRACE(destination);
        expectRefused(get(token, "https://b.test/me.json", "no-cors", destination, "include"));
        expectRefused(get(token, "https://b.test/inbox", "no-cors", destination, "include"));
    }
    // Cross-Origin-Resource-Policy is judged by the document's own origin
    const HeaderList sameSite{{"Content-Type", "image/png"}, {"Cross-Origin-Resource-Policy", "same-site"}};
    answers["https://cdn.a.test/i.png"] = answer(kPng, sameSite);
    answers["https://b.test/own.png"] = answer(kPng, sameSite);
    EXPECT_EQ(get(token, "https://cdn.a.test/i.png", "no-cors", "image").body, kPng);
    expectRefused(get(token, "https://b.test/own.png", "no-cors", "image"));
    expectRefused(get(site(kPage, true), "https://cdn.a.test/i.png", "no-cors", "image"));
    // Its own site's are its own
    answers["https://a.test/me.json"] = answer("{}", {{"Content-Type", "application/json"}});
    EXPECT_EQ(get(token, "https://a.test/me.json", "no-cors", "script").body, "{}");
}

// ---------------------------------------------------------------------------
// Credentials
// ---------------------------------------------------------------------------

TEST_F(NetBrokerTest, CredentialsModes) {
    const FrameToken token = site();
    auto cookiesGoTo = [&](const std::string& url, const std::string& credentials) {
        sent.clear();
        get(token, url, "no-cors", "", credentials);
        return sent.at(0).sendCookies;
    };
    EXPECT_TRUE(cookiesGoTo("https://a.test/x", "same-origin"));
    EXPECT_TRUE(cookiesGoTo("https://a.test/x", "include"));
    EXPECT_FALSE(cookiesGoTo("https://a.test/x", "omit"));
    EXPECT_FALSE(cookiesGoTo("https://b.test/x", "same-origin"));
    EXPECT_TRUE(cookiesGoTo("https://b.test/x", "include"));
    EXPECT_FALSE(cookiesGoTo("https://b.test/x", "omit"));
}

TEST_F(NetBrokerTest, CredentialsNeedTheServersWord) {
    const FrameToken token = site();
    answers["https://b.test/star"] = answer("x", allow("*"));
    answers["https://b.test/named"] = answer("x", allow("https://a.test"));
    answers["https://b.test/both"] = answer("x", allow("https://a.test", true));
    EXPECT_EQ(get(token, "https://b.test/star").body, "x");
    expectRefused(get(token, "https://b.test/star", "cors", "", "include"));
    expectRefused(get(token, "https://b.test/named", "cors", "", "include"));
    EXPECT_EQ(get(token, "https://b.test/both", "cors", "", "include").body, "x");
}

TEST_F(NetBrokerTest, TwoAllowedOriginsAreNone) {
    const FrameToken token = site();
    for (const HeaderList& headers : {with(allow("https://a.test"), "Access-Control-Allow-Origin", "https://c.test"),
                                      with(allow("*"), "access-control-allow-origin", "*")}) {
        answers["https://b.test/x"] = answer("secret", headers);
        expectRefused(get(token, "https://b.test/x"));
        PageRequest request;
        request.url = "https://b.test/x";
        request.method = "DELETE";
        answers["OPTIONS https://b.test/x"] = answer("", with(headers, "Access-Control-Allow-Methods", "DELETE"), 204);
        sent.clear();
        expectRefused(broker.fetch(token, request));
        EXPECT_EQ(sent.size(), 1u);
    }
}

TEST_F(NetBrokerTest, RequestsNameTheirPartOfTheCache) {
    get(site(), "https://b.test/x", "no-cors", "script", "include");
    EXPECT_EQ(sent.at(0).cachePartition, documentCachePartition(kPage));
    get(site(kPage, true), "https://b.test/x", "no-cors", "script", "include");
    EXPECT_EQ(sent.at(1).cachePartition, "");
}

TEST_F(NetBrokerTest, AFrameInsideAnotherSiteIsNotItsOwnForCookies) {
    const FrameToken token = frames.commit(FrameRecord::forDocument(7, 1, kPage, false, Sec::kOpaqueInitiator));
    get(token, "https://a.test/x");
    EXPECT_EQ(sent.at(0).cookieInitiator, Sec::kOpaqueInitiator);
    EXPECT_EQ(sent[0].initiator, kPage);
    EXPECT_EQ(sent[0].pageId, 7);
}

// What a POST changed is not answered with what was stored before it
TEST_F(NetBrokerTest, ARedirectedPostDropsWhatIsStored) {
    answers["POST https://a.test/save"] = redirect("/list", 303);
    answers["https://a.test/list"] = answer("new");
    answers["https://a.test/get"] = redirect("/list");
    answers["POST https://a.test/away"] = redirect("https://b.test/list", 303);
    answers["https://b.test/list"] = answer("open", allow("*"));
    auto lastDrops = [&](const std::string& method, const std::string& url) {
        PageRequest request;
        request.url = url;
        request.method = method;
        sent.clear();
        EXPECT_EQ(broker.fetch(site(), request).error, "");
        EXPECT_EQ(sent.size(), 2u);
        EXPECT_FALSE(sent.front().dropStored);
        return sent.back().dropStored;
    };
    EXPECT_TRUE(lastDrops("POST", "/save"));
    EXPECT_FALSE(lastDrops("GET", "/get"));
    EXPECT_FALSE(lastDrops("POST", "/away"));   // another origin's store is not a page's to empty
}

TEST_F(NetBrokerTest, AnOpaqueOriginIsLikeNoOther) {
    const FrameToken token = site(kPage, true);
    answers["https://a.test/x"] = answer("own?");
    answers["https://a.test/null"] = answer("open", allow("null"));
    expectRefused(get(token, "https://a.test/x"));
    EXPECT_FALSE(sent[0].sendCookies);
    EXPECT_EQ(header(sent[0].headers, "Origin"), "null");
    EXPECT_FALSE(has(sent[0].headers, "Referer"));
    EXPECT_EQ(sent[0].cookieInitiator, Sec::kOpaqueInitiator);
    EXPECT_EQ(get(token, "https://a.test/null").body, "open");
    EXPECT_TRUE(get(token, "https://a.test/x", "no-cors").opaque);
    sent.clear();
    expectRefusedUnsent(get(token, "https://a.test/x", "same-origin"));
}

// ---------------------------------------------------------------------------
// Preflight
// ---------------------------------------------------------------------------

TEST_F(NetBrokerTest, PreflightComesFirst) {
    PageRequest request;
    request.url = "https://b.test/api";
    request.method = "PUT";
    request.body = "{}";
    request.credentials = "include";
    request.headers = {{"X-Two", "2"}, {"Content-Type", "application/json"}, {"Accept", "*/*"}, {"X-One", "1"}};
    HeaderList yes = with(allow("https://a.test", true), "Access-Control-Allow-Methods", "PUT");
    yes.emplace_back("Access-Control-Allow-Headers", "content-type, x-one, x-two");
    answers["OPTIONS https://b.test/api"] = answer("", yes, 204);
    answers["PUT https://b.test/api"] = answer("done", allow("https://a.test", true));
    EXPECT_EQ(broker.fetch(site(), request).body, "done");
    ASSERT_EQ(sent.size(), 2u);
    EXPECT_TRUE(sent[0].preflight);
    EXPECT_EQ(sent[0].method, "OPTIONS");
    EXPECT_FALSE(sent[0].sendCookies);
    EXPECT_EQ(sent[0].body, "");
    EXPECT_EQ(header(sent[0].headers, "Origin"), "https://a.test");
    EXPECT_EQ(header(sent[0].headers, "Access-Control-Request-Method"), "PUT");
    EXPECT_EQ(header(sent[0].headers, "Access-Control-Request-Headers"), "content-type,x-one,x-two");
    EXPECT_FALSE(has(sent[0].headers, "X-One"));
    EXPECT_FALSE(sent[1].preflight);
    EXPECT_TRUE(sent[1].sendCookies);
    EXPECT_EQ(sent[1].body, "{}");
}

TEST_F(NetBrokerTest, ARefusedPreflightStopsTheRequest) {
    PageRequest request;
    request.url = "https://b.test/api";
    request.method = "DELETE";
    const HeaderList yes = with(allow("https://a.test"), "Access-Control-Allow-Methods", "DELETE");
    const std::vector<TransportResponse> refusals = {
        answer("", {}, 204),                              // says nothing
        answer("", allow("https://a.test"), 204),         // not this method
        answer("", yes, 403),                             // not a success
        redirect("https://b.test/else", 307, yes),        // a redirect is no permission
        TransportResponse{},                              // no answer
        [&] {                                             // another host's
            TransportResponse elsewhere = answer("", yes, 204);
            elsewhere.url = "https://c.test/api";
            return elsewhere;
        }(),
    };
    for (const TransportResponse& refusal : refusals) {
        sent.clear();
        answers["OPTIONS https://b.test/api"] = refusal;
        expectRefused(broker.fetch(site(), request));
        ASSERT_EQ(sent.size(), 1u);
        EXPECT_EQ(sent[0].method, "OPTIONS");
    }
}

// ---------------------------------------------------------------------------
// Redirects
// ---------------------------------------------------------------------------

TEST_F(NetBrokerTest, RedirectWithinTheOrigin) {
    answers["https://a.test/x"] = redirect("/y");
    answers["https://a.test/y"] = answer("y");
    PageRequest request;
    request.url = "/x";
    request.method = "POST";
    request.body = "form";
    request.headers = {{"Content-Type", "application/json"}, {"X-Keep", "1"}, {"Authorization", "Bearer t"}};
    const PageResponse response = broker.fetch(site(), request);
    EXPECT_EQ(response.body, "y");
    EXPECT_EQ(response.url, "https://a.test/y");
    ASSERT_EQ(sent.size(), 2u);
    EXPECT_EQ(sent[1].method, "GET");
    EXPECT_EQ(sent[1].body, "");
    EXPECT_FALSE(has(sent[1].headers, "Content-Type"));
    EXPECT_TRUE(has(sent[1].headers, "X-Keep"));
    EXPECT_TRUE(has(sent[1].headers, "Authorization"));
    EXPECT_TRUE(sent[1].sendCookies);
    // 307 keeps the method and the body
    sent.clear();
    answers["https://a.test/x"] = redirect("/y", 307);
    broker.fetch(site(), request);
    EXPECT_EQ(sent.at(1).method, "POST");
    EXPECT_EQ(sent[1].body, "form");
    EXPECT_TRUE(has(sent[1].headers, "Content-Type"));
}

TEST_F(NetBrokerTest, RedirectToAnotherOriginIsJudgedAsOne) {
    const FrameToken token = site();
    answers["https://a.test/out"] = redirect("https://b.test/x?token=1");
    answers["https://b.test/x?token=1"] = answer("secret");
    // Refused, and without a word about where it went
    expectRefused(get(token, "/out"));
    ASSERT_EQ(sent.size(), 2u);
    EXPECT_TRUE(sent[0].sendCookies);
    EXPECT_FALSE(sent[1].sendCookies);
    EXPECT_EQ(header(sent[1].headers, "Origin"), "https://a.test");
    EXPECT_TRUE(get(token, "/out", "no-cors").opaque);
    sent.clear();
    expectRefused(get(token, "/out", "same-origin"));
    EXPECT_EQ(sent.size(), 1u);
    answers["https://b.test/x?token=1"] = answer("open", allow("https://a.test"));
    EXPECT_EQ(get(token, "/out").body, "open");
}

TEST_F(NetBrokerTest, RedirectBackStaysAnotherOriginsRequest) {
    const FrameToken token = site();
    answers["https://b.test/in"] = redirect("https://a.test/me", 302, allow("*"));
    answers["https://a.test/me"] = answer("secret");
    expectRefused(get(token, "https://b.test/in"));
    ASSERT_EQ(sent.size(), 2u);
    EXPECT_FALSE(sent[1].sendCookies);
    EXPECT_EQ(header(sent[1].headers, "Origin"), "null");   // b.test sent it there
    // Out and back: the same
    answers["https://a.test/out"] = redirect("https://b.test/in");
    expectRefused(get(token, "/out"));
    EXPECT_TRUE(get(token, "/out", "no-cors").opaque);
}

TEST_F(NetBrokerTest, EveryOriginOnTheWayMustAllowIt) {
    const FrameToken token = site();
    answers["https://b.test/in"] = redirect("https://c.test/x");
    answers["https://c.test/x"] = answer("open", allow("*"));
    expectRefused(get(token, "https://b.test/in"));
    EXPECT_EQ(sent.size(), 1u);
    answers["https://b.test/in"] = redirect("https://c.test/x", 302, allow("https://a.test"));
    EXPECT_EQ(get(token, "https://b.test/in").body, "open");
    // c.test hears "null", so naming the page is not enough
    answers["https://c.test/x"] = answer("named", allow("https://a.test"));
    expectRefused(get(token, "https://b.test/in"));
}

TEST_F(NetBrokerTest, RedirectsCannotReachLocalResources) {
    for (const char* target : {"file:///etc/passwd", "zepra://settings", "data:text/plain,x", "about:blank",
                               "blob:https://a.test/1", "javascript:1", "http://b.test/x"}) {
        SCOPED_TRACE(target);
        answers["https://a.test/x"] = redirect(target);
        answers[target] = answer("secret");
        for (const char* destination : {"", "script"}) {
            sent.clear();
            expectRefused(get(site(), "/x", "no-cors", destination));
            EXPECT_EQ(sent.size(), 1u);
        }
    }
    // Why is the browser's to know: a page would learn where another site sends its visitors
    answers["https://b.test/gone"] = TransportResponse{};
    const std::string unreachable = get(site(), "https://b.test/gone", "no-cors").error;
    std::set<std::string> reasons;
    for (const char* target : {"file:///etc/passwd", "data:text/plain,x", "tel:1", "https://b.test/x", "http://b.test/x", "https://["}) {
        SCOPED_TRACE(target);
        answers["https://b.test/x"] = redirect(target);
        PageRequest request;
        request.url = "https://b.test/x";
        request.mode = "no-cors";
        std::string reason;
        EXPECT_EQ(broker.fetch(site(), request, &reason).error, unreachable);
        reasons.insert(reason);
    }
    EXPECT_GE(reasons.size(), 3u);
    // Neither can a local page's
    const FrameToken file = frames.commit(FrameRecord::forDocument(1, 1, "file:///home/u/a.png", false, ""));
    answers["https://b.test/x"] = redirect("file:///home/u/a.png");
    expectRefused(get(file, "https://b.test/x", "no-cors", "image"));
}

TEST_F(NetBrokerTest, RedirectWithWhatNeedsAPreflight) {
    PageRequest request;
    request.url = "/x";
    request.method = "PUT";
    request.body = "data";
    request.headers = {{"X-Token", "t"}, {"Authorization", "Bearer t"}};
    answers["https://a.test/x"] = redirect("https://b.test/y", 307);
    answers["PUT https://b.test/y"] = answer("done", allow("https://a.test"));
    expectRefused(broker.fetch(site(), request));
    ASSERT_EQ(sent.size(), 2u);
    EXPECT_TRUE(sent[1].preflight);
    HeaderList yes = with(allow("https://a.test"), "Access-Control-Allow-Methods", "PUT");
    yes.emplace_back("Access-Control-Allow-Headers", "x-token");
    answers["OPTIONS https://b.test/y"] = answer("", yes, 204);
    sent.clear();
    EXPECT_EQ(broker.fetch(site(), request).body, "done");
    ASSERT_EQ(sent.size(), 3u);
    // The page's credentials for one origin do not go to the next
    EXPECT_FALSE(has(sent[2].headers, "Authorization"));
    EXPECT_TRUE(has(sent[2].headers, "X-Token"));
    // no-cors has no preflight to ask with
    request.mode = "no-cors";
    sent.clear();
    expectRefused(broker.fetch(site(), request));
    EXPECT_EQ(sent.size(), 1u);
}

TEST_F(NetBrokerTest, RedirectToCredentialsInTheUrl) {
    answers["https://a.test/x"] = redirect("https://user:pw@b.test/y");
    answers["https://b.test/y"] = answer("open", allow("*"));
    expectRefused(get(site(), "/x"));
    EXPECT_EQ(sent.size(), 1u);
}

TEST_F(NetBrokerTest, ARedirectToTwoPlacesGoesToNeither) {
    answers["https://a.test/x"] = redirect("/y", 302, {{"Location", "/z"}});
    answers["https://a.test/y"] = answers["https://a.test/z"] = answer("open");
    expectRefused(get(site(), "/x"));
    EXPECT_EQ(sent.size(), 1u);
    answers["https://a.test/x"] = redirect("/y", 302, {{"Location", "/y"}});
    EXPECT_EQ(get(site(), "/x").body, "open");
}

TEST_F(NetBrokerTest, RedirectsEnd) {
    answers["https://a.test/x"] = redirect("/x");
    expectRefused(get(site(), "/x"));
    EXPECT_EQ(sent.size(), 21u);
}

TEST_F(NetBrokerTest, ATransportThatFollowedARedirectIsNotBelieved) {
    TransportResponse moved = answer("secret", allow("*"));
    moved.url = "https://b.test/x";
    answers["https://a.test/x"] = moved;
    expectRefused(get(site(), "/x"));
    // HSTS makes http https; the answer is then another origin's
    TransportResponse secured = answer("own");
    secured.url = "https://c.test/x";
    answers["http://c.test/x"] = secured;
    expectRefused(get(site("http://c.test/"), "/x"));
    EXPECT_TRUE(get(site("http://c.test/"), "/x", "no-cors").opaque);
}

TEST_F(NetBrokerTest, ANetworkErrorSaysNothing) {
    for (const char* mode : {"cors", "no-cors"}) expectRefused(get(site(), "https://10.0.0.1:22/", mode));
}

// ---------------------------------------------------------------------------
// Event streams (more in stream_broker_tests.cpp)
// ---------------------------------------------------------------------------

TEST_F(NetBrokerTest, AStreamGoesByTheRulesOverItsOwnTransport) {
    std::vector<TransportRequest> asked;
    std::function<void()> meanwhile;
    const NetBroker::Transport wire = [&](const TransportRequest& request) {
        asked.push_back(request);
        if (meanwhile) meanwhile();
        return answer("", {{"Content-Type", "text/event-stream"}, {"Access-Control-Allow-Origin", "*"}});
    };
    using Outcome = StreamAnswer::Outcome;
    const auto open = [&](FrameToken token, const std::string& url, std::string* why = nullptr) {
        return broker.openEventStream(token, url, false, "9", wire, why);
    };
    const FrameToken token = site();
    StreamAnswer got = open(token, "https://b.test/events");
    EXPECT_EQ(got.outcome, Outcome::Open);
    EXPECT_EQ(got.origin, "https://b.test");
    ASSERT_EQ(asked.size(), 1u);   // (Last-Event-ID asks for no preflight)
    EXPECT_EQ(header(asked[0].headers, "Origin"), "https://a.test");
    EXPECT_FALSE(asked[0].sendCookies);
    asked.clear();

    // Only the web has streams, also for a page that may show local files
    FrameRecord local = FrameRecord::forDocument(1, 1, "file:///home/me/page.html", true, "file:///home/me/page.html");
    local.localFolder = "file:///home/me/";
    const FrameToken file = frames.commit(local);
    for (const FrameToken asker : {token, file}) {
        for (const char* url : {"data:text/event-stream,data:x", "file:///home/me/events", "http://b.test/events", "blob:x"}) {
            if (asker == file && std::string(url).rfind("http", 0) == 0) continue;   // (not a secure page)
            std::string why;
            EXPECT_EQ(open(asker, url, &why).outcome, Outcome::NoAnswer) << url;
            EXPECT_NE(why, "");
        }
    }
    EXPECT_EQ(open(FrameToken(), "https://a.test/events").outcome, Outcome::NoAnswer);
    EXPECT_TRUE(asked.empty());

    meanwhile = [&] { frames.revoke(token); };
    got = open(token, "https://a.test/events");
    EXPECT_EQ(got.outcome, Outcome::NoAnswer);
    EXPECT_EQ(got.origin, "");
    EXPECT_TRUE(sent.empty());   // nothing went over the other transport
}

// ---------------------------------------------------------------------------
// Cookies
// ---------------------------------------------------------------------------

namespace {

class CookieBrokerTest : public ::testing::Test {
protected:
    CookieBrokerTest() {
        jar.setCookie("plain=1", "https://a.test/");
        jar.setCookie("secret=1; HttpOnly", "https://a.test/");
        jar.setCookie("strict=1; SameSite=Strict", "https://a.test/");
        jar.setCookie("any=1; SameSite=None; Secure", "https://a.test/");
        jar.setCookie("bank=1", "https://bank.test/");
    }
    FrameToken document(const std::string& url, bool opaque, const std::string& initiator) {
        return frames.commit(FrameRecord::forDocument(1, 1, url, opaque, initiator));
    }
    static std::set<std::string> names(const std::string& header) {
        std::set<std::string> out;
        size_t start = 0;
        while (start < header.size()) {
            size_t end = std::min(header.find("; ", start), header.size());
            const std::string cookie = header.substr(start, end - start);
            out.insert(cookie.substr(0, cookie.find('=')));
            start = end + 2;
        }
        return out;
    }
    using Names = std::set<std::string>;

    Zepra::Networking::CookieManager jar;
    FrameRegistry frames;
    CookieBroker cookies{frames, jar};
};

} // namespace

TEST_F(CookieBrokerTest, ScriptSeesItsOwnWithoutHttpOnly) {
    const FrameToken page = document(kPage, false, kPage);
    EXPECT_EQ(names(cookies.readForScript(page)), (Names{"plain", "strict", "any"}));
    EXPECT_TRUE(cookies.writeFromScript(page, "mine=1"));
    EXPECT_TRUE(names(cookies.readForScript(page)).count("mine"));
    EXPECT_FALSE(cookies.writeFromScript(page, "x=1; Domain=bank.test"));
    cookies.writeFromScript(page, "secret=stolen; HttpOnly");
    EXPECT_NE(jar.getCookiesForUrl(kPage).find("secret=1"), std::string::npos);
}

TEST_F(CookieBrokerTest, NoTokenNoCookies) {
    const FrameToken page = document(kPage, false, kPage);
    const FrameToken forged = FrameToken::fromValue(page.value() + 1);
    frames.revoke(page);
    const size_t before = jar.count();
    for (FrameToken token : {FrameToken(), forged, page}) {
        EXPECT_EQ(cookies.readForScript(token), "");
        EXPECT_FALSE(cookies.writeFromScript(token, "x=1"));
        EXPECT_EQ(cookies.headerForHandshake(token, "wss://a.test/", "include"), "");
        cookies.storeFromHandshake(token, "wss://a.test/", "include", {"x=1"});
    }
    EXPECT_EQ(jar.count(), before);
}

TEST_F(CookieBrokerTest, DocumentsWithoutASiteHaveNone) {
    for (FrameToken token : {document(kPage, true, kPage), document("file:///home/u/x.html", false, ""),
                             document("zepra://start", false, ""), document("data:text/html,x", false, "")}) {
        ASSERT_TRUE(token);
        EXPECT_EQ(cookies.readForScript(token), "");
        EXPECT_FALSE(cookies.writeFromScript(token, "x=1"));
    }
}

// Also when the jar has some that such a page would be given
TEST_F(CookieBrokerTest, OnlySitesHaveScriptCookies) {
    for (const char* url : {"file:///home/u/x.html", "zepra://start"}) {
        SCOPED_TRACE(url);
        jar.setCookie("local=1", url);
        const FrameToken page = document(url, false, "");
        const size_t before = jar.count();
        EXPECT_EQ(cookies.readForScript(page), "");
        EXPECT_FALSE(cookies.writeFromScript(page, "x=1"));
        EXPECT_EQ(jar.count(), before);
    }
}

TEST_F(CookieBrokerTest, AFrameInsideAnotherSite) {
    const FrameToken frame = document(kPage, false, Sec::kOpaqueInitiator);
    EXPECT_EQ(names(cookies.readForScript(frame)), (Names{"any"}));
    EXPECT_EQ(names(cookies.headerForHandshake(frame, "wss://a.test/", "include")), (Names{"any"}));
}

TEST_F(CookieBrokerTest, ABlankFrameSharesItsOrigins) {
    FrameRecord blank = FrameRecord::forDocument(2, 1, "about:blank", false, kPage);
    blank.origin = Sec::originOf(kPage);
    EXPECT_EQ(names(cookies.readForScript(frames.commit(blank))), (Names{"plain", "strict", "any"}));
}

TEST_F(CookieBrokerTest, Handshakes) {
    const FrameToken page = document(kPage, false, kPage);
    const Names all{"plain", "secret", "strict", "any"};
    EXPECT_EQ(names(cookies.headerForHandshake(page, "wss://a.test/socket", "include")), all);
    EXPECT_EQ(names(cookies.headerForHandshake(page, "https://a.test/events", "same-origin")), all);
    EXPECT_EQ(cookies.headerForHandshake(page, "https://a.test/events", "omit"), "");
    EXPECT_EQ(cookies.headerForHandshake(page, "https://a.test/events", ""), "");
    // Another site's: only what it marked for that
    const FrameToken other = document("https://evil.test/", false, "https://evil.test/");
    EXPECT_EQ(names(cookies.headerForHandshake(other, "wss://a.test/", "include")), (Names{"any"}));
    EXPECT_EQ(cookies.headerForHandshake(other, "https://a.test/events", "same-origin"), "");
    // Mixed content, and what is no handshake at all
    EXPECT_EQ(cookies.headerForHandshake(page, "ws://a.test/", "include"), "");
    EXPECT_EQ(cookies.headerForHandshake(page, "file:///a.test/", "include"), "");
    EXPECT_EQ(cookies.headerForHandshake(page, "https://a.test\\@bank.test/", "include").find("bank"), std::string::npos);
    // A host that the policy and the jar read differently
    for (const char* url : {"https://a.test:1:2/", "wss://a.test:1:2/"}) {
        ASSERT_NE(jar.getCookiesForUrl("https" + std::string(url).substr(std::string(url).find(':'))), "");
        EXPECT_EQ(cookies.headerForHandshake(page, url, "include"), "") << url;
    }
    // Not from a secure page's frame without an address either
    jar.setCookie("clear=1; SameSite=None", "http://plain.test/");
    jar.setCookie("clear=1", "http://plain.test/");
    FrameRecord data = FrameRecord::forDocument(2, 1, "http://plain.test/", false, "http://plain.test/");
    data.setAround(*frames.lookup(document("http://plain.test/", false, "http://plain.test/")));
    EXPECT_EQ(names(cookies.headerForHandshake(frames.commit(data), "ws://plain.test/", "include")), (Names{"clear"}));
    data.setAround(*frames.lookup(page));
    EXPECT_EQ(cookies.headerForHandshake(frames.commit(data), "ws://plain.test/", "include"), "");
    // ftp:, file: and the browser's own have no handshakes, whoever asks
    for (const char* url : {"ftp://a.test/", "file:///home/u/x.html", "zepra://start", "a.test"}) {
        jar.setCookie("odd=1", url);
        EXPECT_EQ(cookies.headerForHandshake(page, url, "include"), "") << url;
        EXPECT_EQ(cookies.headerForHandshake(document("zepra://start", false, ""), url, "include"), "") << url;
    }

    cookies.storeFromHandshake(page, "wss://a.test/socket", "include", {"fromws=1; HttpOnly", "no=1; Domain=bank.test"});
    EXPECT_TRUE(names(cookies.headerForHandshake(page, "wss://a.test/", "include")).count("fromws"));
    EXPECT_FALSE(names(cookies.readForScript(page)).count("fromws"));
    cookies.storeFromHandshake(page, "https://a.test/events", "omit", {"omitted=1"});
    EXPECT_FALSE(names(cookies.readForScript(page)).count("omitted"));
    // Another site's page cannot plant a cookie that a.test takes for its own
    cookies.storeFromHandshake(other, "wss://a.test/", "include", {"planted=1"});
    EXPECT_FALSE(names(jar.getCookiesForUrl(kPage)).count("planted"));
}
