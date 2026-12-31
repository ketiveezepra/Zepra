// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * document_broker_tests.cpp - the documents of frames
 * (source/integration/broker/document_broker): who may show which, by the page
 * that asks and the pages around, on every redirect; the cookies' site, the
 * headers, and that a refused document leaves nothing. The transport is a
 * fake: a table of answers and a list of what was sent.
 */

#include <gtest/gtest.h>

#include "broker/document_broker.hpp"

#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

using namespace ZepraBrowser::Broker;
using ZepraBrowser::Security::HeaderList;
namespace FramePolicy = ZepraBrowser::FramePolicy;
namespace Sec = ZepraBrowser::Security;

namespace {

const std::string kPage = "https://a.test/dir/page.html";
const std::string kOpaque = Sec::kOpaqueInitiator;

std::string header(const HeaderList& headers, const std::string& name) {
    std::string found = "(none)";
    for (const auto& [n, v] : headers) {
        if (n == name) found = found == "(none)" ? v : found + " | " + v;
    }
    return found;
}

TransportResponse answer(const std::string& body, HeaderList headers = {}, int status = 200) {
    TransportResponse response;
    response.status = status;
    response.headers = std::move(headers);
    response.body = body;
    return response;
}

TransportResponse redirect(const std::string& to, int status = 302) {
    return answer("redirect body", {{"Location", to}}, status);
}

class DocumentBrokerTest : public ::testing::Test {
protected:
    /// The document of the tab
    FrameToken tab(const std::string& url = kPage, const std::string& csp = {}) {
        FrameRecord record = FrameRecord::forDocument(1, 1, url, false, url);
        if (!csp.empty()) record.framePolicies = {FramePolicy::parsePolicy(csp)};
        return frames.commit(record);
    }

    /// The document of a frame in `around`; its site for cookies as the browser finds it
    FrameToken frame(FrameToken around, const std::string& url, bool opaque = false, bool ownSite = false) {
        FrameRecord record = FrameRecord::forDocument(nextFrame++, 1, url, opaque, ownSite ? url : kOpaque);
        if (const auto outer = frames.lookup(around)) record.setAround(*outer);
        return frames.commit(record);
    }

    DocumentAnswer load(FrameToken asker, FrameToken around, const std::string& url) {
        DocumentRequest request;
        request.url = url;
        return broker.fetch(frames.lookup(asker), around, 9, request);
    }
    /// The page's own frame
    DocumentAnswer load(FrameToken page, const std::string& url) { return load(page, page, url); }

    DocumentAnswer post(FrameToken page, const std::string& url, const std::string& type = "text/plain") {
        DocumentRequest request;
        request.url = url;
        request.method = "POST";
        request.body = "a=1";
        request.contentType = type;
        return broker.fetch(frames.lookup(page), page, 9, request);
    }

    static void expectNothingIn(const DocumentAnswer& got) {
        EXPECT_NE(got.error, "");
        EXPECT_EQ(got.status, 0);
        EXPECT_EQ(got.body, "");
        EXPECT_EQ(got.contentType, "");
        EXPECT_EQ(got.disposition, "");
        EXPECT_EQ(got.referrer, "");
        EXPECT_TRUE(got.policies.empty());
    }

    /// Refused by the browser after exactly these requests
    void expectRefused(const DocumentAnswer& got, const std::vector<std::string>& asked = {}) {
        expectNothingIn(got);
        EXPECT_NE(got.reason, "");
        EXPECT_EQ(urls(), asked) << got.reason;
        sent.clear();
    }

    void expectShown(const DocumentAnswer& got, const std::string& body) {
        EXPECT_EQ(got.error, "");
        EXPECT_EQ(got.reason, "");
        EXPECT_EQ(got.body, body);
        sent.clear();
    }

    std::vector<std::string> urls() const {
        std::vector<std::string> all;
        for (const TransportRequest& request : sent) all.push_back(request.url);
        return all;
    }

    FrameRegistry frames;
    int nextFrame = 2;
    std::map<std::string, TransportResponse> answers;
    std::vector<TransportRequest> sent;
    std::function<void()> whileSending;
    DocumentBroker broker{frames, [this](const TransportRequest& request) {
                              sent.push_back(request);
                              if (whileSending) whileSending();
                              if (auto it = answers.find(request.url); it != answers.end()) return it->second;
                              TransportResponse none;
                              none.error = "no route to " + request.url;
                              return none;
                          }};
};

} // namespace

// ---------------------------------------------------------------------------
// Who asks, and who is around
// ---------------------------------------------------------------------------

TEST_F(DocumentBrokerTest, WhatTheBrowserSendsAndGivesBack) {
    answers["https://a.test/doc"] = answer("<p>x", {{"Content-Type", "text/html"}, {"Set-Cookie", "secret=1"},
                                                     {"Content-Disposition", "inline"},
                                                     {"Content-Security-Policy", "frame-src 'none'; sandbox"}});
    const DocumentAnswer got = load(tab(), "https://a.test/doc#part");
    EXPECT_EQ(got.status, 200);
    EXPECT_EQ(got.url, "https://a.test/doc#part");
    EXPECT_EQ(got.contentType, "text/html");
    EXPECT_EQ(got.disposition, "inline");
    EXPECT_EQ(got.referrer, kPage);
    ASSERT_EQ(got.policies.size(), 1u);
    EXPECT_TRUE(got.policies[0].sandbox && got.policies[0].frameSources);
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent[0].url, "https://a.test/doc");   // (no fragment on the wire)
    EXPECT_EQ(sent[0].method, "GET");
    EXPECT_EQ(sent[0].destination, "iframe");
    EXPECT_EQ(sent[0].pageId, 9);
    EXPECT_EQ(sent[0].pageUrl, kPage);
    EXPECT_EQ(sent[0].initiator, kPage);
    EXPECT_TRUE(sent[0].sendCookies);
    EXPECT_FALSE(sent[0].forUser);
    EXPECT_EQ(header(sent[0].headers, "Referer"), kPage);
    EXPECT_EQ(header(sent[0].headers, "Origin"), "(none)");
    expectShown(got, "<p>x");
}

TEST_F(DocumentBrokerTest, ATooLargeAnswerSaysWhatItIs) {
    TransportResponse large = answer("", {{"Content-Type", "application/zip"}, {"Content-Disposition", "attachment"}});
    large.error = "too large";
    large.tooLarge = true;
    answers["https://a.test/file"] = large;
    DocumentAnswer got = load(tab(), "https://a.test/file");
    EXPECT_TRUE(got.tooLarge);
    EXPECT_EQ(got.error, "too large");
    EXPECT_EQ(got.contentType, "application/zip");
    EXPECT_EQ(got.disposition, "attachment");
    EXPECT_EQ(got.body, "");

    // What a form sent is not asked for a second time
    got = post(tab(), "https://a.test/file");
    EXPECT_FALSE(got.tooLarge);
    expectNothingIn(got);

    // The rules for frames come first
    large.headers.emplace_back("X-Frame-Options", "DENY");
    answers["https://b.test/file"] = large;
    got = load(tab(), "https://b.test/file");
    EXPECT_FALSE(got.tooLarge);
    expectNothingIn(got);

    large.status = 302;
    large.headers = {{"Location", "https://a.test/doc"}};
    answers["https://a.test/go"] = large;
    expectNothingIn(load(tab(), "https://a.test/go"));
}

TEST_F(DocumentBrokerTest, NobodyAsksOrNobodyIsAround) {
    answers["https://a.test/doc"] = answer("x");
    const FrameToken page = tab();
    expectRefused(load(page, FrameToken(), "https://a.test/doc"));
    expectRefused(load(page, FrameToken::fromValue(12345), "https://a.test/doc"));
    expectRefused(load(FrameToken(), page, "https://a.test/doc"));
    EXPECT_NE(broker.refusal(std::nullopt, page, "blob:https://a.test/1"), "");
    EXPECT_NE(broker.refusal(frames.lookup(page), FrameToken(), "blob:https://a.test/1"), "");
}

TEST_F(DocumentBrokerTest, ADocumentThatIsGoneMayStillHaveAsked) {
    answers["https://b.test/next"] = answer("next");
    const FrameToken page = tab(), inner = frame(page, "https://b.test/inner");
    const auto asker = frames.lookup(inner);
    frames.revoke(inner);   // (session history, or the frame went on meanwhile)
    DocumentRequest request;
    request.url = "https://b.test/next";
    const DocumentAnswer got = broker.fetch(asker, page, 2, request);
    EXPECT_EQ(got.referrer, "https://b.test/inner");
    EXPECT_EQ(sent.at(0).initiator, "https://b.test/inner");
    expectShown(got, "next");
}

TEST_F(DocumentBrokerTest, ThePageAroundIsGoneWhenTheAnswerComes) {
    answers["https://a.test/doc"] = answer("x", {{"Content-Type", "text/html"}});
    const FrameToken page = tab();
    whileSending = [&] { frames.revoke(page); };
    expectRefused(load(page, "https://a.test/doc"), {"https://a.test/doc"});
}

TEST_F(DocumentBrokerTest, TheSchemeGateIsForBothPages) {
    for (const char* url : {"file:///etc/passwd", "zepra://settings", "javascript:alert(1)", "about:config", "ws://a.test/x",
                            "ftp://a.test/x", "about:srcdoc", "blob:https://a.test/1", "view-source:https://a.test/", ""}) {
        answers[url] = answer("x");
        SCOPED_TRACE(url);
        const DocumentAnswer got = load(tab(), url);
        EXPECT_NE(got.error, "");
        if (*url) EXPECT_TRUE(sent.empty());   // ("" is the page's own address)
        sent.clear();
    }
    answers["file:///home/u/other.html"] = answer("local", {{"Content-Type", "text/html"}});
    const FrameToken file = tab("file:///home/u/page.html");
    const FrameToken site = frame(file, "https://b.test/");
    expectShown(load(file, "file:///home/u/other.html#x"), "local");
    // A site in a local page's frame, and a local page's record in a site's
    expectRefused(load(site, file, "file:///home/u/other.html"));
    expectRefused(load(file, site, "file:///home/u/other.html"));
    expectShown(load(tab("zepra://start"), "file:///home/u/other.html"), "local");
}

TEST_F(DocumentBrokerTest, DataDocuments) {
    answers["data:text/html,<p>#x"] = answer("<p>", {{"Content-Type", "text/html"}});
    const DocumentAnswer got = load(tab(), "data:text/html,<p>#x");
    EXPECT_EQ(got.url, "data:text/html,<p>#x");
    EXPECT_EQ(got.referrer, "");
    EXPECT_FALSE(sent.at(0).sendCookies);
    EXPECT_TRUE(sent.at(0).headers.empty());
    EXPECT_EQ(sent.at(0).cachePartition, "");
    expectShown(got, "<p>");

    // One that asks is nobody's: no site, no Referer, a "null" Origin
    answers["https://a.test/form"] = answer("ok");
    const FrameToken page = tab(), data = frame(page, "data:text/html,x");
    DocumentRequest request;
    request.url = "https://a.test/form";
    request.method = "POST";
    request.contentType = "text/plain";
    expectShown(broker.fetch(frames.lookup(data), page, 2, request), "ok");
    load(data, page, "https://a.test/form");
    EXPECT_EQ(sent.at(0).cookieInitiator, kOpaque);
    EXPECT_EQ(header(sent.at(0).headers, "Referer"), "(none)");
    EXPECT_EQ(sent.at(0).cachePartition, "");
    // ... and inside a secure page all the same
    expectRefused(load(data, data, "http://a.test/form"), {"https://a.test/form"});
}

TEST_F(DocumentBrokerTest, HostsAndUserinfo) {
    answers["https://b.test/x"] = answer("x");
    const DocumentAnswer got = load(tab(), "https://user:word@b.test/x#f");
    EXPECT_EQ(got.url, "https://b.test/x#f");
    EXPECT_EQ(urls(), std::vector<std::string>{"https://b.test/x"});
    expectShown(got, "x");
    expectRefused(load(tab(), "https:///x"));
    expectRefused(load(tab(), "https://b.test:80:90/x@"), {});
}

TEST_F(DocumentBrokerTest, OnlyGetAndPostWithHeadersThatStayOne) {
    answers["https://a.test/doc"] = answer("x");
    const FrameToken page = tab();
    DocumentRequest request;
    request.url = "https://a.test/doc";
    request.method = "PUT";
    expectRefused(broker.fetch(frames.lookup(page), page, 2, request));
    expectRefused(post(page, "https://a.test/doc", "text/plain\r\nCookie: a=1"));
}

// ---------------------------------------------------------------------------
// Mixed content and frame-src, on every hop
// ---------------------------------------------------------------------------

TEST_F(DocumentBrokerTest, MixedContent) {
    answers["http://b.test/x"] = answer("x");
    answers["http://localhost:8000/x"] = answer("local");
    answers["https://b.test/down"] = redirect("http://b.test/x");
    expectRefused(load(tab(), "http://b.test/x"));
    expectRefused(load(tab(), "https://b.test/down"), {"https://b.test/down"});
    expectShown(load(tab(), "http://localhost:8000/x"), "local");
    expectShown(load(tab("http://a.test/"), "https://b.test/down"), "x");

    // A page without an address, or an insecure one, inside a secure page
    const FrameToken page = tab();
    for (const FrameToken around : {frame(page, "data:text/html,x"), frame(page, "http://localhost/")})
        expectRefused(load(around, "http://b.test/x"));
    // A secure page in an insecure one that sends its own frame on
    const FrameToken insecure = tab("http://a.test/");
    expectRefused(load(frame(insecure, "https://b.test/"), insecure, "http://b.test/x"));
    // ... and one that has it sent on by the insecure page
    expectRefused(load(insecure, frame(insecure, "https://b.test/"), "http://b.test/x"));
}

TEST_F(DocumentBrokerTest, FrameSourcesOfThePageAround) {
    answers["https://a.test/own"] = answer("own");
    answers["https://b.test/x"] = answer("x");
    answers["https://a.test/leaves"] = redirect("https://b.test/x");
    answers["https://a.test/stays"] = redirect("/own");
    const FrameToken page = tab(kPage, "frame-src 'self'");
    expectShown(load(page, "https://a.test/own"), "own");
    expectShown(load(page, "https://a.test/stays"), "own");
    expectRefused(load(page, "https://b.test/x"));
    expectRefused(load(page, "data:text/html,x"));
    const DocumentAnswer got = load(page, "https://a.test/leaves");
    EXPECT_EQ(got.url, "https://b.test/x");   // (what the error page names)
    expectRefused(got, {"https://a.test/leaves"});

    // It is the page around that counts, not the one that asks
    const FrameToken inner = frame(page, "https://a.test/own");
    expectRefused(load(inner, page, "https://b.test/x"));
    expectShown(load(inner, inner, "https://b.test/x"), "x");
    EXPECT_NE(broker.refusal(frames.lookup(inner), page, "blob:https://a.test/1"), "");
    EXPECT_EQ(broker.refusal(frames.lookup(inner), inner, "blob:https://a.test/1"), "");
}

TEST_F(DocumentBrokerTest, APathInFrameSrcTellsNothingOfARedirect) {
    answers["https://b.test/ok/go"] = redirect("https://b.test/elsewhere");
    answers["https://b.test/elsewhere"] = answer("x");
    const FrameToken page = tab(kPage, "frame-src https://b.test/ok/");
    expectRefused(load(page, "https://b.test/elsewhere"));
    expectShown(load(page, "https://b.test/ok/go"), "x");
}

TEST_F(DocumentBrokerTest, APolicyFoundLaterCountsToo) {
    answers["https://b.test/x"] = answer("x");
    const FrameToken page = tab(), other = tab();
    expectShown(load(page, "https://b.test/x"), "x");
    FramePolicy::ContentPolicies meta;
    FramePolicy::addMetaPolicy(meta, "frame-src 'self'");
    frames.addFramePolicies(page, meta);
    frames.addFramePolicies(FrameToken::fromValue(77), meta);
    expectRefused(load(page, "https://b.test/x"));
    expectShown(load(other, "https://b.test/x"), "x");
}

// ---------------------------------------------------------------------------
// Redirects
// ---------------------------------------------------------------------------

TEST_F(DocumentBrokerTest, RedirectsThatGoNowhere) {
    for (const char* to : {"file:///etc/passwd", "data:text/html,x", "javascript:alert(1)", "about:blank", "zepra://start",
                           "https:///x", "blob:https://a.test/1"}) {
        SCOPED_TRACE(to);
        answers[to] = answer("x");
        answers["https://a.test/go"] = redirect(to);
        expectRefused(load(tab(), "https://a.test/go"), {"https://a.test/go"});
        expectRefused(load(tab("zepra://start"), "https://a.test/go"), {"https://a.test/go"});
    }
    answers["https://a.test/go"] = answer("", {{"Location", "/a"}, {"Location", "/b"}}, 302);
    expectRefused(load(tab(), "https://a.test/go"), {"https://a.test/go"});
    answers["https://a.test/go"] = redirect("/go");
    const DocumentAnswer endless = load(tab(), "https://a.test/go");
    EXPECT_EQ(sent.size(), 21u);
    expectNothingIn(endless);
    sent.clear();
    // Without a Location it is a page like any
    answers["https://a.test/go"] = answer("choose", {}, 302);
    expectShown(load(tab(), "https://a.test/go"), "choose");
}

TEST_F(DocumentBrokerTest, TheFragmentThatCounts) {
    answers["https://a.test/go"] = redirect("/there");
    answers["https://a.test/there"] = answer("x");
    EXPECT_EQ(load(tab(), "https://a.test/go#mine").url, "https://a.test/there#mine");
    answers["https://a.test/go"] = redirect("/there#theirs");
    EXPECT_EQ(load(tab(), "https://a.test/go#mine").url, "https://a.test/there#theirs");
}

TEST_F(DocumentBrokerTest, ARedirectedForm) {
    answers["https://a.test/done"] = answer("done");
    for (const int status : {301, 302, 303}) {
        answers["https://a.test/form"] = redirect("/done", status);
        const DocumentAnswer got = post(tab(), "https://a.test/form");
        ASSERT_EQ(sent.size(), 2u);
        EXPECT_EQ(sent[0].method, "POST");
        EXPECT_EQ(sent[0].body, "a=1");
        EXPECT_EQ(header(sent[0].headers, "Content-Type"), "text/plain");
        EXPECT_EQ(header(sent[0].headers, "Origin"), "https://a.test");
        EXPECT_FALSE(sent[0].dropStored);
        EXPECT_EQ(sent[1].method, "GET");
        EXPECT_EQ(sent[1].body, "");
        EXPECT_EQ(header(sent[1].headers, "Content-Type"), "(none)");
        EXPECT_EQ(header(sent[1].headers, "Origin"), "(none)");
        EXPECT_TRUE(sent[1].dropStored);
        expectShown(got, "done");
    }
    // Kept as it is from one site to the next, which does not learn who asked
    answers["https://a.test/form"] = redirect("https://b.test/form", 307);
    answers["https://b.test/form"] = redirect("https://c.test/form", 308);
    answers["https://c.test/form"] = answer("c");
    const DocumentAnswer got = post(tab(), "https://a.test/form");
    ASSERT_EQ(sent.size(), 3u);
    for (const TransportRequest& request : sent) {
        EXPECT_EQ(request.method + request.body, "POSTa=1");
        EXPECT_EQ(header(request.headers, "Content-Type"), "text/plain");
    }
    EXPECT_EQ(header(sent[1].headers, "Origin"), "https://a.test");
    EXPECT_EQ(header(sent[2].headers, "Origin"), "null");
    expectShown(got, "c");
}

TEST_F(DocumentBrokerTest, ReferrerPolicies) {
    answers["https://a.test/go"] = redirect("https://b.test/go");
    answers["https://b.test/go"] = redirect("https://a.test/end");
    answers["https://a.test/end"] = answer("x");
    const auto referrers = [&](const std::string& policy) {
        const FrameToken page = tab();
        DocumentRequest request;
        request.url = "https://a.test/go";
        request.referrerPolicy = policy;
        std::vector<std::string> all{broker.fetch(frames.lookup(page), page, 2, request).referrer};
        for (const TransportRequest& one : sent) all.push_back(header(one.headers, "Referer"));
        sent.clear();
        return all;
    };
    using Referrers = std::vector<std::string>;
    // (document.referrer first; what one hop left out does not come back)
    // Without a policy of the element's the page may have one that is not known
    // here: another origin that only a redirect leads to is told nothing
    EXPECT_EQ(referrers(""), (Referrers{"", kPage, "(none)", "(none)"}));
    EXPECT_EQ(referrers("no-referrer"), (Referrers{"", "(none)", "(none)", "(none)"}));
    EXPECT_EQ(referrers("same-origin"), (Referrers{"", kPage, "(none)", "(none)"}));
    EXPECT_EQ(referrers("unsafe-url"), (Referrers{kPage, kPage, kPage, kPage}));
    EXPECT_EQ(referrers("origin"), (Referrers{"https://a.test/", "https://a.test/", "https://a.test/", "https://a.test/"}));
}

TEST_F(DocumentBrokerTest, ARedirectsReferrerPolicyHoldsFromThereOn) {
    const auto referrers = [&](HeaderList policy, const std::string& to, const std::string& own = {}) {
        policy.emplace_back("Location", to);
        answers["https://a.test/go"] = answer("", policy, 302);
        answers[to] = answer("x");
        const FrameToken page = tab();
        DocumentRequest request;
        request.url = "https://a.test/go";
        request.referrerPolicy = own;
        const DocumentAnswer got = broker.fetch(frames.lookup(page), page, 2, request);
        const std::vector<std::string> all{got.referrer, header(sent.at(0).headers, "Referer"), header(sent.at(1).headers, "Referer")};
        sent.clear();
        return all;
    };
    using Referrers = std::vector<std::string>;
    const std::string same = "https://a.test/end", other = "https://b.test/end", origin = "https://a.test/";
    EXPECT_EQ(referrers({}, same), (Referrers{kPage, kPage, kPage}));
    EXPECT_EQ(referrers({{"Referrer-Policy", "no-referrer"}}, same), (Referrers{"", kPage, "(none)"}));
    EXPECT_EQ(referrers({{"referrer-policy", "no-referrer"}}, other, "origin"), (Referrers{"", origin, "(none)"}));
    EXPECT_EQ(referrers({{"Referrer-Policy", "Strict-Origin"}}, other), (Referrers{origin, kPage, origin}));
    // The last one that there is; without one the policy stays
    EXPECT_EQ(referrers({{"Referrer-Policy", "origin, no-referrer , someday"}}, same), (Referrers{"", kPage, "(none)"}));
    EXPECT_EQ(referrers({{"Referrer-Policy", "no-referrer"}, {"Referrer-Policy", "origin"}}, same), (Referrers{origin, kPage, origin}));
    EXPECT_EQ(referrers({{"Referrer-Policy", "someday"}}, same, "origin"), (Referrers{origin, origin, origin}));
}

TEST_F(DocumentBrokerTest, NoRedirectIsFollowedForNobody) {
    answers["https://a.test/go"] = redirect("https://a.test/on");
    answers["https://a.test/on"] = redirect("https://a.test/end");
    answers["https://a.test/end"] = answer("x");
    const FrameToken page = tab();
    whileSending = [&] { frames.revoke(page); };
    expectRefused(load(page, "https://a.test/go"), {"https://a.test/go"});

    // The page is there, but the frame has gone elsewhere
    const FrameToken stays = tab();
    whileSending = nullptr;
    DocumentRequest request;
    request.url = "https://a.test/go";
    const auto wanted = [&] { return sent.size() < 2; };
    expectRefused(broker.fetch(frames.lookup(stays), stays, 2, request, wanted), {"https://a.test/go", "https://a.test/on"});
    expectShown(broker.fetch(frames.lookup(stays), stays, 2, request, [] { return true; }), "x");
}

TEST_F(DocumentBrokerTest, HstsAndAnswersFromElsewhere) {
    answers["http://b.test/x"] = answer("x");
    answers["http://b.test/x"].url = "https://b.test/x";
    const DocumentAnswer got = load(tab("http://a.test/"), "http://b.test/x#f");
    EXPECT_EQ(got.url, "https://b.test/x#f");
    expectShown(got, "x");
    answers["http://b.test/x"].url = "http://c.test/x";
    expectRefused(load(tab("http://a.test/"), "http://b.test/x"), {"http://b.test/x"});
}

TEST_F(DocumentBrokerTest, ALoadThatMayNotLeaveItsOrigin) {
    DocumentRequest request;
    request.sameOriginOnly = true;
    const auto go = [&](const std::string& url) {
        const FrameToken page = tab();
        sent.clear();
        request.url = url;
        return broker.fetch(frames.lookup(page), page, 9, request);
    };
    answers["https://a.test/on"] = redirect("https://a.test/end");
    answers["https://a.test/end"] = answer("x");
    EXPECT_FALSE(go("https://a.test/on").leftOrigin);

    // Only that it left: not where to, nor what is there
    for (const char* to : {"https://b.test/secret", "https://www.a.test/", "http://a.test/", "https://a.test:444/"}) {
        answers["https://a.test/go"] = redirect(to);
        const DocumentAnswer got = go("https://a.test/go");
        EXPECT_TRUE(got.leftOrigin) << to;
        EXPECT_EQ(got.url + got.reason, "") << to;
        expectNothingIn(got);
        EXPECT_EQ(sent.size(), 1u) << to << " was asked";
    }
    answers["https://a.test/go"] = answer("secret");
    answers["https://a.test/go"].url = "https://b.test/";
    EXPECT_TRUE(go("https://a.test/go").leftOrigin);
    answers["https://a.test/go"].error = "secret error";
    EXPECT_NE(go("https://a.test/go").error, "secret error");
}

TEST_F(DocumentBrokerTest, ThePolicyHeadersAsTheyCame) {
    answers["https://a.test/x"] = answer("x", {{"Content-Security-Policy", "frame-src 'none', sandbox"},
                                               {"content-security-policy", "default-src 'self'"}, {"X-Other", "y"}});
    const DocumentAnswer got = load(tab(), "https://a.test/x");
    EXPECT_EQ(got.policyHeaders, (std::vector<std::string>{"frame-src 'none', sandbox", "default-src 'self'"}));
    EXPECT_EQ(got.policies.size(), 3u);
}

// ---------------------------------------------------------------------------
// The answer's own word
// ---------------------------------------------------------------------------

TEST_F(DocumentBrokerTest, TheSiteSaysWhoMayShowIt) {
    answers["https://a.test/deny"] = answer("secret", {{"Content-Type", "text/html"}, {"X-Frame-Options", "DENY"}});
    answers["https://a.test/same"] = answer("same", {{"X-Frame-Options", "SAMEORIGIN"}});
    answers["https://a.test/some"] = answer("some", {{"Content-Security-Policy", "frame-ancestors https://a.test"}});
    answers["https://b.test/to-deny"] = redirect("https://a.test/deny");
    const FrameToken page = tab();
    const DocumentAnswer refused = load(page, "https://a.test/deny#f");
    EXPECT_EQ(refused.url, "https://a.test/deny#f");
    expectRefused(refused, {"https://a.test/deny"});
    expectRefused(load(page, "https://b.test/to-deny"), {"https://b.test/to-deny", "https://a.test/deny"});
    for (const std::string url : {"https://a.test/same", "https://a.test/some"}) {
        SCOPED_TRACE(url);
        expectShown(load(page, url), url.substr(url.size() - 4));
        expectRefused(load(tab("https://b.test/"), url), {url});
        // Every page around has to be one of them, not only the next
        const FrameToken inner = frame(page, "https://a.test/", false, true);
        expectShown(load(inner, url), url.substr(url.size() - 4));
        const FrameToken inside = frame(frame(tab("https://b.test/"), "https://a.test/"), "https://a.test/");
        expectRefused(load(inside, url), {url});
        expectRefused(load(frame(page, "https://a.test/", true), url), {url});   // sandboxed
        expectRefused(load(frame(FrameToken(), "https://a.test/"), url), {url});   // nobody said what is around
        expectRefused(load(tab("file:///home/u/page.html"), url), {url});
    }
}

TEST_F(DocumentBrokerTest, NoContentAndErrors) {
    answers["https://a.test/204"] = answer("body", {{"X-Frame-Options", "DENY"}, {"Content-Type", "text/html"}}, 204);
    DocumentAnswer got = load(tab(), "https://a.test/204");
    EXPECT_EQ(got.status, 204);
    expectShown(got, "");
    answers["https://a.test/404"] = answer("not found", {}, 404);
    got = load(tab(), "https://a.test/404");
    EXPECT_EQ(got.status, 404);
    expectShown(got, "not found");
    got = load(tab(), "https://a.test/unreachable#f");
    expectNothingIn(got);
    EXPECT_EQ(got.error, "no route to https://a.test/unreachable");
    EXPECT_EQ(got.reason, "");   // (nobody refused it)
    EXPECT_EQ(got.url, "https://a.test/unreachable#f");
}

// ---------------------------------------------------------------------------
// Cookies and the cache
// ---------------------------------------------------------------------------

TEST_F(DocumentBrokerTest, WhoseRequestItIsForCookies) {
    answers["https://a.test/x"] = answer("x");
    const auto initiator = [&](FrameToken asker, FrameToken around) {
        load(asker, around, "https://a.test/x");
        const TransportRequest request = sent.at(0);
        sent.clear();
        EXPECT_EQ(request.forUser, request.initiator.empty());
        EXPECT_EQ(request.cachePartition, request.cookieInitiator == kOpaque || request.cookieInitiator == "https://b.test/"
                                              ? "" : documentCachePartition("https://a.test/x"));
        return request.cookieInitiator;
    };
    const FrameToken a = tab(), b = tab("https://b.test/");
    EXPECT_EQ(initiator(a, a), kPage);
    EXPECT_EQ(initiator(b, b), "https://b.test/");
    const FrameToken own = frame(a, "https://www.a.test/", false, true);
    EXPECT_EQ(initiator(own, own), "https://www.a.test/");
    EXPECT_EQ(initiator(own, a), "https://www.a.test/");
    // Another site around: next to it, or further out
    const FrameToken inB = frame(b, "https://a.test/");
    EXPECT_EQ(initiator(inB, b), kOpaque);
    EXPECT_EQ(initiator(inB, inB), kOpaque);
    EXPECT_EQ(initiator(frame(a, "https://b.test/"), a), kOpaque);
    // Without an origin, and from the disk
    EXPECT_EQ(initiator(frame(a, "https://a.test/", true), a), kOpaque);
    const FrameToken file = tab("file:///home/u/page.html");
    EXPECT_EQ(initiator(file, file), kOpaque);
    // A browser page is the user, but not inside a site's
    const FrameToken start = tab("zepra://start"), shown = frame(start, "https://a.test/");
    EXPECT_EQ(initiator(start, start), "");
    EXPECT_EQ(initiator(shown, start), kOpaque);
    EXPECT_EQ(initiator(start, shown), kOpaque);
}

TEST_F(DocumentBrokerTest, EveryHopHasItsOwnPartOfTheCache) {
    answers["https://a.test/go"] = redirect("https://b.test/go");
    answers["https://b.test/go"] = redirect("https://a.test/end");
    answers["https://a.test/end"] = answer("x");
    load(tab(), "https://a.test/go");
    ASSERT_EQ(sent.size(), 3u);
    EXPECT_EQ(sent[0].cachePartition, documentCachePartition("https://a.test/"));
    EXPECT_EQ(sent[1].cachePartition, "");
    EXPECT_EQ(sent[2].cachePartition, documentCachePartition("https://a.test/"));
    for (const TransportRequest& request : sent) EXPECT_EQ(request.cookieInitiator, kPage);
}

TEST(FrameRecordTest, ThePagesAround) {
    using Origins = std::vector<std::string>;
    FrameRegistry frames;
    FrameRecord top = FrameRecord::forDocument(1, 1, "https://a.test/", false, "https://a.test/");
    top.ancestorOrigins = {"https://forged.test"};
    top = *frames.lookup(frames.commit(top));
    EXPECT_EQ(top.ancestorOrigins, Origins{});
    EXPECT_EQ(top.frameAncestors(), Origins{"https://a.test"});
    FrameRecord inner = FrameRecord::forDocument(2, 1, "https://b.test/", true, "https://b.test/");
    inner.setAround(top);
    inner = *frames.lookup(frames.commit(inner));
    EXPECT_EQ(inner.ancestorOrigins, Origins{"https://a.test"});
    EXPECT_EQ(inner.frameAncestors(), (Origins{"null", "https://a.test"}));
    const FrameRecord lost = *frames.lookup(frames.commit(FrameRecord::forDocument(3, 1, "https://c.test/", false, "")));
    EXPECT_EQ(lost.frameAncestors(), (Origins{"https://c.test", "null"}));
}
