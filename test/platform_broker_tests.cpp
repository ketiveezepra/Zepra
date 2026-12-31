// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * platform_broker_tests.cpp - Channels, locks, the clipboard and the online
 * state by frame token (integration/broker/platform_broker.cpp): who shares
 * with whom, what a document may not do whatever it asks for, and what is
 * left when it is gone.
 */

#include <gtest/gtest.h>

#include "broker/platform_broker.hpp"

#include "scripting/web_storage.hpp"

#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

using namespace ZepraBrowser::Broker;
using Zepra::WebCore::ClipboardRead;
using Zepra::WebCore::ClonedMessage;
using Zepra::WebCore::LockAnswer;
using Zepra::WebCore::PlatformHost;

namespace {

/// One realm: a page's or a worker's
struct Realm : Zepra::WebCore::PlatformClient {
    std::vector<std::string> log;
    std::function<void()> onCall;   // runs inside every callback
    std::unique_ptr<PlatformHost> host;

    void note(std::string line) {
        log.push_back(std::move(line));
        if (onCall) onCall();
    }
    void channelMessage(uint64_t channel, const ClonedMessage& message, const std::string& origin) override {
        note(std::to_string(channel) + " " + (message ? *message : "nothing") + " from " + origin);
    }
    void lockAnswer(uint64_t request, LockAnswer answer) override {
        note((answer == LockAnswer::Granted ? "granted " : answer == LockAnswer::Stolen ? "stolen " : "unavailable ") +
             std::to_string(request));
    }
    void onlineChanged(bool online) override { note(online ? "online" : "offline"); }

    std::string joined() const {
        std::string out;
        for (const std::string& line : log) out += (out.empty() ? "" : "; ") + line;
        return out;
    }

    uint64_t lock(const std::string& name, bool shared = false) { return host->requestLock(name, shared, false, false); }
    void post(uint64_t channel, const std::string& text) {
        host->postToChannel(channel, std::make_shared<const std::string>(text));
    }
};

class PlatformBrokerTest : public ::testing::Test {
protected:
    FrameToken commit(const std::string& url, bool opaque = false) {
        const int page = nextPage++;
        return frames.commit(FrameRecord::forDocument(page, page, url, opaque, url));
    }
    std::unique_ptr<Realm> realm(FrameToken token, bool worker = false) {
        auto made = std::make_unique<Realm>();
        made->host = broker->hostFor(token, *made, worker);
        return made;
    }
    std::unique_ptr<Realm> page(const std::string& url) { return realm(commit(url)); }

    void giveClipboard(std::function<bool(const std::string&)> allowRead = nullptr) {
        broker->setClipboardAccess({[this](const std::string& text) { clipboard = text; return true; },
                                    [this](std::string& text) { ++reads; text = clipboard; return true; },
                                    std::move(allowRead)});
    }

    PlatformWiring wiring() {
        PlatformWiring w;
        w.userActed = [this](const FrameRecord& record, FrameToken token) {
            askedPage = record.pageId;
            return acted.count(token.value()) != 0;
        };
        w.storageUsage = [](const std::string& key) { return key == "https://a.test" ? 1234u : 1u; };
        w.limits.channelsPerClient = 3;
        w.limits.locksPerClient = 3;
        w.limits.nameBytes = 8;
        w.limits.clipboardBytes = 10;
        return w;
    }

    FrameRegistry frames;
    std::set<uint64_t> acted;
    int askedPage = 0;
    std::string clipboard = "the user's";
    int reads = 0;
    int nextPage = 1;
    std::unique_ptr<PlatformBroker> broker = std::make_unique<PlatformBroker>(frames, wiring());
};

// ---------------------------------------------------------------------------
// Who shares with whom
// ---------------------------------------------------------------------------

TEST_F(PlatformBrokerTest, DocumentsOfAnOriginShareAndNoOtherDoes) {
    const auto a = page("https://a.test/one"), b = page("https://a.test:443/two#x");
    const std::vector<std::string> others{"http://a.test/", "https://a.test:8443/", "https://b.a.test/", "https://b.test/",
                                          "file:///home/a.html"};
    std::vector<std::unique_ptr<Realm>> foreign;
    for (const std::string& url : others) foreign.push_back(page(url));

    const uint64_t from = a->host->openChannel("n");
    const uint64_t to = b->host->openChannel("n");
    ASSERT_NE(from, 0u);
    ASSERT_NE(to, 0u);
    for (const auto& other : foreign) ASSERT_NE(other->host->openChannel("n"), 0u);
    a->post(from, "hello");
    EXPECT_EQ(b->joined(), std::to_string(to) + " hello from https://a.test");
    EXPECT_TRUE(a->log.empty());
    for (size_t i = 0; i < others.size(); ++i) EXPECT_TRUE(foreign[i]->log.empty()) << others[i];

    const uint64_t held = a->lock("res");
    EXPECT_EQ(a->joined(), "granted " + std::to_string(held));
    b->log.clear();
    b->lock("res");
    EXPECT_TRUE(b->log.empty());   // waits
    foreign[3]->lock("res");       // https://b.test
    EXPECT_EQ(foreign[3]->log.size(), 1u);
    EXPECT_EQ(foreign[3]->host->queryLocks().held.size(), 1u);
    EXPECT_EQ(a->host->queryLocks().held.size(), 1u);
    EXPECT_EQ(b->host->queryLocks().pending.size(), 1u);
}

TEST_F(PlatformBrokerTest, ALocalFileSharesWithItselfOnlyAndHasNoOriginToName) {
    const auto file = page("file:///home/a.html"), again = page("file:///home/a.html"), other = page("file:///home/b.html");
    const uint64_t from = file->host->openChannel("n"), to = again->host->openChannel("n");
    other->host->openChannel("n");
    file->post(from, "x");
    EXPECT_EQ(again->joined(), std::to_string(to) + " x from null");
    EXPECT_TRUE(other->log.empty());
    EXPECT_NE(file->lock("res"), 0u);
}

TEST_F(PlatformBrokerTest, AnOpaqueDocumentSharesWithItsWorkersOnly) {
    const FrameToken token = commit("https://a.test/", true);
    const auto sandboxed = realm(token), worker = realm(token, true);
    const auto twin = realm(commit("https://a.test/", true));
    const auto site = page("https://a.test/");
    const uint64_t from = sandboxed->host->openChannel("n"), to = worker->host->openChannel("n");
    twin->host->openChannel("n");
    site->host->openChannel("n");
    sandboxed->post(from, "x");
    EXPECT_EQ(worker->joined(), std::to_string(to) + " x from null");
    EXPECT_TRUE(twin->log.empty());
    EXPECT_TRUE(site->log.empty());
    // No locks, and nothing stored
    EXPECT_EQ(sandboxed->lock("res"), 0u);
    EXPECT_EQ(worker->lock("res"), 0u);
    EXPECT_EQ(sandboxed->host->storageEstimate().quota, 0u);
}

TEST_F(PlatformBrokerTest, AWorkerSharesWithItsPagesOrigin) {
    const FrameToken token = commit("https://a.test/");
    const auto a = realm(token), worker = realm(token, true), b = page("https://a.test/");
    const uint64_t held = worker->lock("res");
    EXPECT_EQ(worker->joined(), "granted " + std::to_string(held));
    a->lock("res");
    b->lock("res");
    EXPECT_EQ(a->host->queryLocks().pending.size(), 2u);
    // The worker ends: the page goes on
    worker->host.reset();
    EXPECT_EQ(a->log.size(), 1u);
    EXPECT_TRUE(b->log.empty());
}

// ---------------------------------------------------------------------------
// What a document may not do, whatever it asks for
// ---------------------------------------------------------------------------

TEST_F(PlatformBrokerTest, AnInsecurePageHasNoLocks) {
    const auto insecure = page("http://a.test/"), local = page("http://localhost:8080/");
    EXPECT_EQ(insecure->lock("res"), 0u);
    EXPECT_TRUE(insecure->log.empty());
    EXPECT_TRUE(insecure->host->queryLocks().held.empty());
    EXPECT_NE(local->lock("res"), 0u);
}

TEST_F(PlatformBrokerTest, LockOptionsThatExcludeEachOtherAreRefused) {
    const auto a = page("https://a.test/");
    EXPECT_EQ(a->lock("-res"), 0u);
    EXPECT_EQ(a->host->requestLock("res", false, true, true), 0u);
    EXPECT_EQ(a->host->requestLock("res", true, false, true), 0u);
    EXPECT_TRUE(a->host->queryLocks().held.empty());
    EXPECT_NE(a->host->requestLock("res", true, true, false), 0u);
    EXPECT_NE(a->host->requestLock("other", false, false, true), 0u);
}

TEST_F(PlatformBrokerTest, NumbersOfAnotherClientDoNothing) {
    const FrameToken token = commit("https://a.test/");
    const auto a = realm(token), worker = realm(token, true), b = page("https://a.test/");
    const uint64_t channel = a->host->openChannel("n"), held = a->lock("res");
    a->log.clear();
    for (const auto* other : {&worker, &b}) {
        // (their own numbers start anew, so these are none of theirs)
        (*other)->post(channel, "forged");
        (*other)->host->closeChannel(channel);
        (*other)->host->releaseLock(held);
    }
    EXPECT_TRUE(a->log.empty());
    EXPECT_EQ(b->host->queryLocks().held.size(), 1u);
    const uint64_t from = b->host->openChannel("n");
    b->post(from, "still open");
    EXPECT_EQ(a->joined(), std::to_string(channel) + " still open from https://a.test");
}

TEST_F(PlatformBrokerTest, LimitsHoldForEachClient) {
    const auto a = page("https://a.test/"), b = page("https://a.test/");
    const std::string longest(8, 'x'), tooLong(9, 'x');
    EXPECT_EQ(a->host->openChannel(tooLong), 0u);
    EXPECT_EQ(a->lock(tooLong), 0u);
    const uint64_t first = a->host->openChannel(longest);
    EXPECT_NE(first, 0u);
    for (int i = 0; i < 2; ++i) EXPECT_NE(a->host->openChannel("n"), 0u);
    EXPECT_EQ(a->host->openChannel("n"), 0u);
    EXPECT_NE(b->host->openChannel("n"), 0u);
    a->host->closeChannel(first);
    EXPECT_NE(a->host->openChannel("n"), 0u);

    // Held and waiting ones count
    const uint64_t held = a->lock(longest);
    for (int i = 0; i < 2; ++i) EXPECT_NE(a->lock(longest), 0u);
    EXPECT_EQ(a->lock("n"), 0u);
    EXPECT_NE(b->lock("n"), 0u);
    a->host->releaseLock(held);
    EXPECT_NE(a->lock("m"), 0u);
}

TEST_F(PlatformBrokerTest, ClientNamesDoNotCountPages) {
    const auto a = page("https://a.test/"), b = page("https://a.test/");
    a->lock("one", true);
    a->lock("two", true);
    b->lock("one", true);
    const auto held = a->host->queryLocks().held;
    ASSERT_EQ(held.size(), 3u);
    EXPECT_EQ(held[0].clientId, held[1].clientId);   // the same for as long as the client lives
    EXPECT_NE(held[0].clientId, held[2].clientId);
    // Two made one after the other are 64 random bits, not neighbours
    std::vector<uint64_t> values;
    for (const auto& lock : {held[0], held[2]}) {
        ASSERT_EQ(lock.clientId.size(), 16u);
        ASSERT_EQ(lock.clientId.find_first_not_of("0123456789abcdef"), std::string::npos);
        values.push_back(std::stoull(lock.clientId, nullptr, 16));
    }
    const uint64_t apart = values[0] > values[1] ? values[0] - values[1] : values[1] - values[0];
    EXPECT_GT(apart, 1000000u);
}

// ---------------------------------------------------------------------------
// The clipboard
// ---------------------------------------------------------------------------

TEST_F(PlatformBrokerTest, TheClipboardNeedsTheUserASecurePageAndNoWorker) {
    giveClipboard([](const std::string&) { return true; });
    const FrameToken token = commit("https://a.test/"), insecureToken = commit("http://a.test/");
    const auto a = realm(token), worker = realm(token, true), insecure = realm(insecureToken);
    std::string text = "old";
    EXPECT_EQ(a->host->writeClipboard("x"), ClipboardRead::Denied);
    EXPECT_EQ(a->host->readClipboard(text), ClipboardRead::Denied);
    EXPECT_EQ(text, "");
    EXPECT_EQ(askedPage, 1);

    acted = {token.value(), insecureToken.value()};
    for (const auto* none : {&worker, &insecure}) {
        EXPECT_EQ((*none)->host->writeClipboard("x"), ClipboardRead::Denied);
        EXPECT_EQ((*none)->host->readClipboard(text), ClipboardRead::Denied);
        EXPECT_FALSE((*none)->host->clipboardReadAsks());
    }
    EXPECT_EQ(clipboard, "the user's");
    EXPECT_EQ(reads, 0);

    EXPECT_TRUE(a->host->clipboardReadAsks());
    EXPECT_EQ(a->host->readClipboard(text), ClipboardRead::Ok);
    EXPECT_EQ(text, "the user's");
    EXPECT_EQ(a->host->writeClipboard("0123456789"), ClipboardRead::Ok);
    EXPECT_EQ(a->host->writeClipboard("0123456789a"), ClipboardRead::Unavailable);
    EXPECT_EQ(clipboard, "0123456789");
}

TEST_F(PlatformBrokerTest, OnlyTheOriginThatWroteLastReadsItsText) {
    giveClipboard();
    const FrameToken one = commit("https://a.test/1"), two = commit("https://a.test/2"), other = commit("https://b.test/");
    const FrameToken sandboxed = commit("https://a.test/", true), twin = commit("https://a.test/", true);
    acted = {one.value(), two.value(), other.value(), sandboxed.value(), twin.value()};
    const auto a = realm(one), b = realm(two), foreign = realm(other), box = realm(sandboxed), box2 = realm(twin);
    std::string text;
    EXPECT_EQ(a->host->readClipboard(text), ClipboardRead::Denied);
    ASSERT_EQ(a->host->writeClipboard("mine"), ClipboardRead::Ok);
    EXPECT_FALSE(a->host->clipboardReadAsks());
    EXPECT_EQ(b->host->readClipboard(text), ClipboardRead::Ok);
    EXPECT_EQ(text, "mine");
    const int before = reads;
    EXPECT_EQ(foreign->host->readClipboard(text), ClipboardRead::Denied);
    EXPECT_EQ(box->host->readClipboard(text), ClipboardRead::Denied);
    EXPECT_EQ(reads, before);   // the system clipboard is not even asked
    // The user copied something else
    clipboard = "a password";
    EXPECT_EQ(a->host->readClipboard(text), ClipboardRead::Denied);
    EXPECT_EQ(text, "");
    // Another writer is the last one now
    ASSERT_EQ(foreign->host->writeClipboard("theirs"), ClipboardRead::Ok);
    EXPECT_EQ(a->host->readClipboard(text), ClipboardRead::Denied);
    // What a sandboxed document wrote no other one reads, one of the same address neither
    ASSERT_EQ(box->host->writeClipboard("boxed"), ClipboardRead::Ok);
    EXPECT_EQ(box->host->readClipboard(text), ClipboardRead::Ok);
    EXPECT_EQ(box2->host->readClipboard(text), ClipboardRead::Denied);
    EXPECT_EQ(a->host->readClipboard(text), ClipboardRead::Denied);
}

TEST_F(PlatformBrokerTest, WithoutWiringNobodyHasTheClipboard) {
    PlatformBroker bare(frames);
    bare.setClipboardAccess({[](const std::string&) { return true; }, [](std::string&) { return true; }, nullptr});
    Realm a;
    a.host = bare.hostFor(commit("https://a.test/"), a, false);
    EXPECT_EQ(a.host->writeClipboard("x"), ClipboardRead::Denied);
    EXPECT_EQ(a.host->storageEstimate().usage, 0u);
}

// ---------------------------------------------------------------------------
// The browser's answers
// ---------------------------------------------------------------------------

TEST_F(PlatformBrokerTest, TheEstimateIsThatOfTheDocumentsKey) {
    const auto a = page("https://a.test/x"), b = page("https://b.test/");
    EXPECT_EQ(a->host->storageEstimate().usage, 1234u);
    EXPECT_EQ(a->host->storageEstimate().quota, Zepra::WebCore::StorageArea::kDefaultQuota);
    EXPECT_EQ(b->host->storageEstimate().usage, 1u);
}

TEST_F(PlatformBrokerTest, EveryClientIsToldOnceAndALateOneReadsTheState) {
    const FrameToken token = commit("https://a.test/");
    const auto a = realm(token), worker = realm(token, true);
    broker->setOnline(true);
    broker->setOnline(false);
    broker->setOnline(false);
    EXPECT_EQ(a->joined(), "offline");
    EXPECT_EQ(worker->joined(), "offline");
    const auto late = page("https://b.test/");
    EXPECT_FALSE(late->host->online());
    broker->setOnline(true);
    EXPECT_EQ(late->joined(), "online");
}

// ---------------------------------------------------------------------------
// Documents that are gone
// ---------------------------------------------------------------------------

TEST_F(PlatformBrokerTest, ARevokedDocumentLosesItsChannelsAndLocks) {
    giveClipboard();
    const FrameToken token = commit("https://a.test/");
    acted.insert(token.value());
    const auto a = realm(token), worker = realm(token, true), b = page("https://a.test/");
    const uint64_t channel = a->host->openChannel("n");
    worker->host->openChannel("n");
    const uint64_t from = b->host->openChannel("n");
    a->lock("res");
    worker->lock("res");
    const uint64_t waiting = b->lock("res");
    a->log.clear();

    frames.revoke(token);
    // The page's lock goes to the other document, not to a worker that goes with it
    EXPECT_EQ(b->joined(), "granted " + std::to_string(waiting));
    b->post(from, "anyone");
    broker->setOnline(false);
    EXPECT_TRUE(a->log.empty());
    EXPECT_TRUE(worker->log.empty());

    // Its host does nothing any more, and makes nothing anew
    b->log.clear();
    a->post(channel, "from the past");
    EXPECT_EQ(a->host->openChannel("n"), 0u);
    EXPECT_EQ(a->lock("free"), 0u);
    a->host->releaseLock(waiting);
    EXPECT_TRUE(a->host->queryLocks().held.empty());
    EXPECT_EQ(a->host->writeClipboard("x"), ClipboardRead::Denied);
    EXPECT_EQ(a->host->storageEstimate().quota, 0u);
    EXPECT_TRUE(b->log.empty());
    EXPECT_EQ(b->host->queryLocks().held.size(), 1u);
    const auto again = realm(token);
    EXPECT_EQ(again->host->openChannel("n"), 0u);
}

TEST_F(PlatformBrokerTest, AnUnknownTokenGetsAHostThatDoesNothing) {
    giveClipboard([](const std::string&) { return true; });
    for (const FrameToken token : {FrameToken(), FrameToken::fromValue(12345)}) {
        acted.insert(token.value());
        const auto nobody = realm(token);
        ASSERT_TRUE(nobody->host);
        EXPECT_EQ(nobody->host->openChannel("n"), 0u);
        EXPECT_EQ(nobody->lock("res"), 0u);
        std::string text;
        EXPECT_EQ(nobody->host->readClipboard(text), ClipboardRead::Denied);
        EXPECT_TRUE(nobody->host->online());
    }
}

TEST_F(PlatformBrokerTest, AHostMayOutliveTheBroker) {
    const FrameToken token = commit("https://a.test/");
    const auto a = realm(token), b = page("https://a.test/");
    const uint64_t channel = a->host->openChannel("n");
    b->host->openChannel("n");
    const uint64_t held = a->lock("res");
    b->lock("res");
    a->log.clear();
    broker.reset();
    a->post(channel, "x");
    a->host->closeChannel(channel);
    a->host->releaseLock(held);
    EXPECT_EQ(a->lock("res"), 0u);
    EXPECT_TRUE(a->host->online());
    frames.revoke(token);   // (the broker listens no more)
    EXPECT_TRUE(a->log.empty());
    EXPECT_TRUE(b->log.empty());
}

TEST_F(PlatformBrokerTest, AClientMayGoInsideACallback) {
    const FrameToken gone = commit("https://a.test/");
    const auto sender = page("https://a.test/"), first = page("https://a.test/"), last = page("https://a.test/");
    const auto second = realm(gone);
    const uint64_t from = sender->host->openChannel("n");
    first->host->openChannel("n");
    second->host->openChannel("n");
    const uint64_t to = last->host->openChannel("n");

    // The first receiver ends the second one's document, and the sender's host in the middle of its call
    first->onCall = [&] {
        frames.revoke(gone);
        sender->host.reset();
    };
    sender->post(from, "x");
    EXPECT_EQ(first->log.size(), 1u);
    EXPECT_TRUE(second->log.empty());
    EXPECT_EQ(last->joined(), std::to_string(to) + " x from https://a.test");

    // The same while locks are granted
    first->onCall = nullptr;
    const FrameToken goneToo = commit("https://a.test/");
    const auto holder = page("https://a.test/"), third = realm(goneToo);
    const uint64_t held = holder->lock("res");
    first->lock("res", true);
    third->lock("res", true);
    const uint64_t granted = last->lock("res", true);
    first->onCall = [&] {
        frames.revoke(goneToo);
        first->host.reset();
    };
    holder->host->releaseLock(held);
    EXPECT_TRUE(third->log.empty());
    EXPECT_EQ(last->log.back(), "granted " + std::to_string(granted));
    EXPECT_EQ(last->host->queryLocks().held.size(), 1u);
}

}  // namespace
