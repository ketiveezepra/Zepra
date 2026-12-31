// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * storage_broker_tests.cpp - localStorage and sessionStorage by frame token
 * (integration/broker/storage_broker.cpp): who shares with whom, who is told
 * of a change, what is left when a document or tab is gone, and the files.
 * Also the storage keys, and what FrameRegistry tells its listeners.
 */

#include <gtest/gtest.h>

#include "broker/storage_broker.hpp"
#include "broker/storage_key.hpp"
#include "page_memory.hpp"

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

using namespace ZepraBrowser::Broker;
using Zepra::WebCore::LocalStorageStore;
using Zepra::WebCore::StorageArea;
using Zepra::WebCore::StorageChange;
using Zepra::WebCore::StorageKind;
using Zepra::WebCore::StorageUse;
using Zepra::WebCore::WebStorageHost;

namespace {

namespace fs = std::filesystem;

constexpr StorageKind kLocal = StorageKind::Local, kSession = StorageKind::Session;

/// "local k: a > b @ url", one after another; "-" for no item
std::string told(WebStorageHost& host) {
    std::string out;
    for (const StorageChange& change : host.takeChanges()) {
        if (!out.empty()) out += "; ";
        out += change.kind == kLocal ? "local " : "session ";
        if (change.cleared) out += "cleared";
        else out += change.key + ": " + (change.oldValue ? *change.oldValue : "-") + " > " + (change.newValue ? *change.newValue : "-");
        if (!change.url.empty()) out += " @ " + change.url;
    }
    return out;
}

class StorageBrokerTest : public ::testing::Test {
protected:
    FrameToken commit(const std::string& url, int tab = 1, bool opaque = false) {
        return frames.commit(FrameRecord::forDocument(nextPage++, tab, url, opaque, url));
    }
    std::shared_ptr<WebStorageHost> open(const std::string& url, int tab = 1) { return broker->hostOf(commit(url, tab)); }
    void limit(StorageLimits limits) { broker = std::make_unique<StorageBroker>(frames, limits); }

    FrameRegistry frames;
    std::unique_ptr<StorageBroker> broker = std::make_unique<StorageBroker>(frames);
    int nextPage = 1;
};

class StorageFiles : public ::testing::Test {
protected:
    StorageFiles() {
        const auto* test = ::testing::UnitTest::GetInstance()->current_test_info();
        dir = fs::temp_directory_path() / ("zepra-storage-broker-" + std::string(test->name()) + "-" +
                                           std::to_string(reinterpret_cast<uintptr_t>(this)));
        fs::remove_all(dir);
        fs::create_directories(dir);
    }
    ~StorageFiles() override {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    std::vector<std::string> files() const {
        std::vector<std::string> names;
        for (const auto& entry : fs::directory_iterator(dir)) names.push_back(entry.path().filename().string());
        return names;
    }
    static std::string read(const fs::path& path) {
        std::ifstream in(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }
    /// What a new run of the browser finds under `key`
    std::string onDisk(const std::string& key, const std::string& item) const {
        LocalStorageStore store;
        store.setDirectory(dir.string());
        return store.areaOf(key).getItem(item).value_or("-");
    }

    fs::path dir;
    const std::string site = "https://a.test";
    const std::string siteFile = "https%3A%2F%2Fa.test.localstorage";
};

const auto kNobody = [](const std::string&) { return false; };

} // namespace

// ---------------------------------------------------------------------------
// Storage keys
// ---------------------------------------------------------------------------

TEST(StorageKeys, AreTheOriginOrTheFile) {
    EXPECT_EQ(storageKeyForUrl("https://a.test/x?y#z"), "https://a.test");
    EXPECT_EQ(storageKeyForUrl("https://A.test:443/"), "https://a.test");
    EXPECT_EQ(storageKeyForUrl("http://a.test:8080/"), "http://a.test:8080");
    EXPECT_NE(storageKeyForUrl("http://a.test/"), storageKeyForUrl("https://a.test/"));
    EXPECT_EQ(storageKeyForUrl("file:///home/a/b%20c.html?q#f"), "file:///home/a/b%20c.html");
    EXPECT_NE(storageKeyForUrl("file:///home/a/b.html"), storageKeyForUrl("file:///home/a/c.html"));
    for (const char* url : {"", "about:blank", "data:text/html,hi", "javascript:1"}) EXPECT_EQ(storageKeyForUrl(url), "") << url;
}

TEST(StorageKeys, ASandboxedDocumentHasNone) {
    for (const char* url : {"https://a.test/", "file:///home/a/b.html", "zepra://start"}) {
        EXPECT_EQ(storageKeyOf(FrameRecord::forDocument(1, 1, url, true, url)), "") << url;
    }
}

// Panels ask by address, documents have records: both have to name the same data
TEST(StorageKeys, AnAddressHasTheKeyOfItsDocument) {
    for (const char* url : {"https://a.test/x", "http://a.test:8080/", "file:///home/a/b.html"}) {
        EXPECT_EQ(storageKeyForUrl(url), storageKeyOf(FrameRecord::forDocument(1, 1, url, false, url))) << url;
    }
}

// ---------------------------------------------------------------------------
// FrameRegistry
// ---------------------------------------------------------------------------

TEST(FrameRegistryListeners, AllHearOfARevokedTokenUntilTheyAreDropped) {
    FrameRegistry frames;
    std::vector<std::string> heard;
    const auto listen = [&](const std::string& name) {
        return frames.onRevoked([&, name](FrameToken token) {
            heard.push_back(name + (frames.lookup(token) ? " known" : ""));
        });
    };
    const uint64_t first = listen("first");
    listen("second");
    const auto commit = [&] { return frames.commit(FrameRecord::forDocument(1, 1, "https://a.test/", false, "https://a.test/")); };
    const FrameToken token = commit();
    frames.revoke(token);
    EXPECT_EQ(heard, (std::vector<std::string>{"first", "second"})) << "and the token is refused by then";
    frames.revoke(token);
    EXPECT_EQ(heard.size(), 2u) << "once";
    frames.dropListener(first);
    frames.revoke(commit());
    EXPECT_EQ(heard, (std::vector<std::string>{"first", "second", "second"}));
}

TEST(FrameRegistryRecords, SayThatTheOriginIsOpaque) {
    FrameRegistry frames;
    for (const bool opaque : {false, true}) {
        const auto record = frames.lookup(frames.commit(FrameRecord::forDocument(1, 1, "file:///home/a/b.html", opaque, "")));
        ASSERT_TRUE(record);
        EXPECT_EQ(record->opaqueOrigin, opaque);
    }
}

// ---------------------------------------------------------------------------
// Whose data it is
// ---------------------------------------------------------------------------

TEST_F(StorageBrokerTest, LocalStorageIsTheOriginsAndSessionStorageTheTabsToo) {
    const auto a = open("https://a.test/1", 1), sameTab = open("https://a.test/2", 1), otherTab = open("https://a.test/3", 2);
    const auto other = open("https://b.test/", 1);
    EXPECT_EQ(a->use(), StorageUse::Kept);
    EXPECT_TRUE(a->set(kLocal, "k", "l"));
    EXPECT_TRUE(a->set(kSession, "k", "s"));
    EXPECT_EQ(sameTab->get(kLocal, "k"), "l");
    EXPECT_EQ(sameTab->get(kSession, "k"), "s");
    EXPECT_EQ(otherTab->get(kLocal, "k"), "l");
    EXPECT_EQ(otherTab->get(kSession, "k"), std::nullopt);
    for (const StorageKind kind : {kLocal, kSession}) {
        EXPECT_EQ(other->get(kind, "k"), std::nullopt);
        EXPECT_EQ(other->length(kind), 0u);
        EXPECT_EQ(a->length(kind), 1u);
        EXPECT_EQ(a->key(kind, 0), "k");
        EXPECT_EQ(a->key(kind, 1), std::nullopt);
        a->remove(kind, "k");
        EXPECT_EQ(a->length(kind), 0u);
        a->set(kind, "x", "1");
        a->clear(kind);
        EXPECT_EQ(sameTab->length(kind), 0u);
    }
}

TEST_F(StorageBrokerTest, ADocumentOfNoOriginKeepsItsDataItself) {
    for (const FrameToken token : {commit("https://a.test/", 1, true), commit("data:text/html,hi"), commit("file:///a.html", 1, true)}) {
        ASSERT_TRUE(token);
        const auto host = broker->hostOf(token);
        EXPECT_EQ(host->use(), StorageUse::Private);
        host->set(kLocal, "k", "v");
        EXPECT_EQ(host->get(kLocal, "k"), std::nullopt);
        EXPECT_EQ(broker->inspect(token, kLocal), nullptr);
    }
    EXPECT_EQ(open("https://a.test/")->length(kLocal), 0u);
}

TEST_F(StorageBrokerTest, ATokenNobodyHandedOutIsRefused) {
    for (const FrameToken token : {FrameToken(), FrameToken::fromValue(12345)}) {
        const auto host = broker->hostOf(token);
        EXPECT_EQ(host->use(), StorageUse::Denied);
        host->set(kLocal, "k", "v");
        EXPECT_EQ(host->length(kLocal), 0u);
        EXPECT_FALSE(broker->inspectorSet(token, kLocal, "k", "v"));
    }
}

TEST_F(StorageBrokerTest, ADocumentThatIsGoneChangesNothingAndHearsNothing) {
    const FrameToken token = commit("https://a.test/");
    const auto gone = broker->hostOf(token);
    const auto other = open("https://a.test/");
    int news = 0;
    gone->setNews([&] { ++news; });
    gone->set(kLocal, "k", "v");
    told(*other);
    frames.revoke(token);
    EXPECT_EQ(gone->use(), StorageUse::Denied);
    gone->set(kLocal, "k", "w");
    gone->remove(kLocal, "k");
    gone->clear(kLocal);
    gone->set(kSession, "k", "w");
    EXPECT_EQ(gone->get(kLocal, "k"), std::nullopt);
    EXPECT_EQ(other->get(kLocal, "k"), "v");
    EXPECT_EQ(other->length(kSession), 0u);
    EXPECT_EQ(told(*other), "");
    other->set(kLocal, "k", "x");
    EXPECT_EQ(news, 0);
    EXPECT_EQ(told(*gone), "");
    EXPECT_FALSE(broker->newsWaitsFor(1));
    // Asked for again, it is not back
    EXPECT_EQ(broker->hostOf(token)->use(), StorageUse::Denied);
}

TEST_F(StorageBrokerTest, AHostMayOutliveTheBroker) {
    const FrameToken token = commit("https://a.test/");
    const auto host = broker->hostOf(token);
    host->setNews([] {});
    broker.reset();
    EXPECT_EQ(host->use(), StorageUse::Denied);
    EXPECT_TRUE(host->set(kLocal, "k", "v"));
    EXPECT_EQ(host->get(kLocal, "k"), std::nullopt);
    frames.revoke(token);
}

// The address may change (history.pushState), and what the document stores stays its own
TEST_F(StorageBrokerTest, TheKeyIsThatOfTheCommit) {
    const FrameToken token = commit("https://a.test/1");
    const auto host = broker->hostOf(token);
    const auto other = open("https://a.test/other");
    ASSERT_TRUE(frames.setDocumentUrl(token, "https://a.test/2?q#part"));
    host->set(kLocal, "k", "v");
    EXPECT_EQ(told(*other), "local k: - > v @ https://a.test/2?q");
}

// ---------------------------------------------------------------------------
// Who is told
// ---------------------------------------------------------------------------

TEST_F(StorageBrokerTest, TheOtherDocumentsThatShareTheAreaAreTold) {
    const auto writer = open("https://a.test/w#x", 1), sameTab = open("https://a.test/2", 1), otherTab = open("https://a.test/3", 2);
    const auto other = open("https://b.test/", 1);
    writer->set(kLocal, "k", "a");
    writer->set(kLocal, "k", "b");
    writer->set(kSession, "s", "1");
    writer->remove(kLocal, "k");
    writer->set(kLocal, "x", "1");
    writer->clear(kLocal);
    const std::string by = " @ https://a.test/w";
    EXPECT_EQ(told(*sameTab), "local k: - > a" + by + "; local k: a > b" + by + "; session s: - > 1" + by + "; local k: b > -" + by +
                                  "; local x: - > 1" + by + "; local cleared" + by);
    EXPECT_EQ(told(*otherTab), "local k: - > a" + by + "; local k: a > b" + by + "; local k: b > -" + by + "; local x: - > 1" + by +
                                   "; local cleared" + by);
    EXPECT_EQ(told(*writer), "");
    EXPECT_EQ(told(*other), "");
    EXPECT_EQ(told(*sameTab), "") << "each change once";
}

TEST_F(StorageBrokerTest, NobodyIsToldOfWhatChangedNothing) {
    const auto writer = open("https://a.test/1"), other = open("https://a.test/2");
    writer->set(kLocal, "k", "v");
    writer->set(kSession, "k", "v");
    told(*other);
    for (const StorageKind kind : {kLocal, kSession}) {
        writer->set(kind, "k", "v");
        writer->remove(kind, "none");
        EXPECT_FALSE(writer->set(kind, "k", std::string(StorageArea::kDefaultQuota, 'x')));
        EXPECT_EQ(told(*other), "");
        writer->clear(kind);
        EXPECT_NE(told(*other), "");
        writer->clear(kind);
        EXPECT_EQ(told(*other), "");
    }
}

TEST_F(StorageBrokerTest, NewsComesOnceUntilTheChangesAreTaken) {
    const auto writer = open("https://a.test/1", 1), other = open("https://a.test/2", 2);
    int news = 0;
    other->setNews([&] { ++news; });
    EXPECT_FALSE(broker->newsWaitsFor(2));
    writer->set(kLocal, "a", "1");
    writer->set(kLocal, "b", "1");
    EXPECT_EQ(news, 1);
    EXPECT_TRUE(broker->newsWaitsFor(2));
    EXPECT_FALSE(broker->newsWaitsFor(1));
    told(*other);
    EXPECT_FALSE(broker->newsWaitsFor(2));
    writer->set(kLocal, "c", "1");
    EXPECT_EQ(news, 2);
}

// A callback may do anything, also end the documents that are told next
TEST_F(StorageBrokerTest, NewsMayRevokeTheOthers) {
    const auto writer = open("https://a.test/1");
    const FrameToken second = commit("https://a.test/2"), third = commit("https://a.test/3");
    const auto a = broker->hostOf(second), b = broker->hostOf(third);
    a->setNews([&] {
        frames.revoke(third);
        frames.revoke(second);
    });
    writer->set(kLocal, "k", "v");
    EXPECT_EQ(b->use(), StorageUse::Denied);
    EXPECT_EQ(writer->get(kLocal, "k"), "v");
}

TEST_F(StorageBrokerTest, AtTheLimitTheChangesOfAnItemBecomeOne) {
    limit({.waitingChanges = 4});
    const auto writer = open("https://a.test/1"), other = open("https://a.test/2");
    writer->set(kLocal, "gone", "1");
    writer->set(kLocal, "a", "1");
    writer->set(kLocal, "b", "1");
    writer->set(kLocal, "a", "2");
    writer->set(kSession, "a", "s");   // over it
    writer->set(kLocal, "a", "3");
    writer->remove(kLocal, "gone");    // as it was at first: nothing to tell
    const std::string by = " @ https://a.test/1";
    EXPECT_EQ(told(*other), "local b: - > 1; session a: - > s; local a: - > 3");
    // From here on each is told again
    writer->set(kLocal, "a", "4");
    writer->set(kLocal, "a", "5");
    EXPECT_EQ(told(*other), "local a: 3 > 4" + by + "; local a: 4 > 5" + by);
    // A clear takes the place of what was before it in its area
    for (int i = 0; i < 5; ++i) writer->set(kLocal, "n" + std::to_string(i), "1");
    writer->set(kSession, "a", "t");
    writer->clear(kLocal);
    writer->set(kLocal, "after", "1");
    EXPECT_EQ(told(*other), "session a: s > t; local cleared; local after: - > 1");
}

TEST_F(StorageBrokerTest, WhatWaitsIsLimitedInBytesToo) {
    limit({.waitingBytes = 100});
    const auto writer = open("https://a.test/1"), other = open("https://a.test/2");
    for (int i = 0; i < 50; ++i) writer->set(kLocal, "k", std::string(40, static_cast<char>('a' + i % 26)));
    EXPECT_EQ(other->takeChanges().size(), 1u);
}

// A page makes its address as long as it likes
TEST_F(StorageBrokerTest, AddressesCountInWhatWaits) {
    limit({.waitingBytes = 10000});
    const auto writer = open("https://a.test/" + std::string(3000, 'x')), other = open("https://a.test/2");
    for (int i = 0; i < 50; ++i) writer->set(kLocal, std::to_string(i), "");
    size_t bytes = 0;
    const std::vector<StorageChange> changes = other->takeChanges();
    for (const StorageChange& change : changes) bytes += change.url.capacity();   // (what it takes, not what it shows)
    EXPECT_EQ(changes.size(), 50u);
    EXPECT_LE(bytes, 10000u);
}

// ---------------------------------------------------------------------------
// Documents in page processes: what waits is counted
// ---------------------------------------------------------------------------

using ZepraBrowser::PageMemory;

TEST_F(StorageBrokerTest, WhatWaitsForManyIsThereOnce) {
    const auto memory = std::make_shared<PageMemory>(100'000'000);
    const auto open = [&](const std::string& url) { return broker->hostOf(commit(url), memory); };
    const auto writer = open("https://a.test/" + std::string(30'000, 'x'));
    std::vector<std::shared_ptr<WebStorageHost>> others;
    for (int i = 0; i < 200; ++i) others.push_back(open("https://a.test/2"));
    for (int i = 0; i < 10; ++i) writer->set(kLocal, std::string(10'000, 'k'), std::string(10'000, static_cast<char>('a' + i)));
    EXPECT_GE(memory->used(), 10 * 50'000u);
    EXPECT_LE(memory->used(), 10 * 61'000u);
    for (const auto& other : others) {
        const std::vector<StorageChange> changes = other->takeChanges();
        ASSERT_EQ(changes.size(), 10u);
        EXPECT_EQ(changes[9].key, std::string(10'000, 'k'));
        EXPECT_EQ(*changes[9].newValue, std::string(10'000, 'j'));
        EXPECT_EQ(changes[9].url.size(), 30'015u);
    }
    EXPECT_EQ(memory->used(), 0u);
}

TEST_F(StorageBrokerTest, WithoutRoomTheOthersAreNotTold) {
    const auto memory = std::make_shared<PageMemory>(10'000);
    const auto writer = broker->hostOf(commit("https://a.test/1"), memory);
    const auto other = broker->hostOf(commit("https://a.test/2"), memory);
    for (int i = 0; i < 50; ++i) EXPECT_TRUE(writer->set(kLocal, "k" + std::to_string(i), std::string(3000, 'v')));
    EXPECT_LE(memory->used(), 10'000u);
    writer->remove(kLocal, "k0");
    EXPECT_EQ(writer->length(kLocal), 49u) << "it is done all the same";
    EXPECT_EQ(other->takeChanges().size(), 3u);
    EXPECT_EQ(memory->used(), 0u);
    writer->set(kLocal, "k", "v");
    EXPECT_EQ(told(*other), "local k: - > v @ https://a.test/1");
}

TEST_F(StorageBrokerTest, OnlySoManyChangesWaitForAPageProcess) {
    limit({.waitingChanges = 4});
    const auto memory = std::make_shared<PageMemory>(1'000'000);
    const auto writer = open("https://a.test/1"), plain = open("https://a.test/2");
    const auto counted = broker->hostOf(commit("https://a.test/3"), memory);
    for (int i = 0; i < 10; ++i) writer->set(kLocal, std::to_string(i), "v");
    writer->set(kLocal, "2", "w");   // (the change before it is lost already)
    EXPECT_EQ(plain->takeChanges().size(), 10u);
    EXPECT_EQ(told(*counted), "local 7: - > v; local 8: - > v; local 9: - > v; local 2: v > w");
}

// ---------------------------------------------------------------------------
// The tabs' sessionStorage
// ---------------------------------------------------------------------------

TEST_F(StorageBrokerTest, ATabsSessionStorageOutlivesItsDocuments) {
    const FrameToken token = commit("https://a.test/", 1);
    broker->hostOf(token)->set(kSession, "k", "v");
    frames.revoke(token);
    EXPECT_EQ(open("https://a.test/next", 1)->get(kSession, "k"), "v");
    const auto last = open("https://a.test/", 1);
    broker->dropTab(1);
    EXPECT_EQ(last->use(), StorageUse::Denied);
    last->set(kSession, "k", "back");
    EXPECT_EQ(open("https://a.test/", 1)->get(kSession, "k"), std::nullopt);
}

TEST_F(StorageBrokerTest, ACopyIsACopy) {
    const auto a = open("https://a.test/", 1), b = open("https://b.test/", 1), copyOfA = open("https://a.test/", 2);
    a->set(kSession, "k", "a");
    b->set(kSession, "k", "b");
    broker->copySession(1, 2);
    EXPECT_EQ(copyOfA->get(kSession, "k"), "a");
    EXPECT_EQ(open("https://b.test/", 2)->get(kSession, "k"), "b");
    copyOfA->set(kSession, "k", "changed");
    EXPECT_EQ(a->get(kSession, "k"), "a");
    broker->copySession(1, 2);
    EXPECT_EQ(copyOfA->get(kSession, "k"), "changed") << "what the tab has stays";
}

TEST_F(StorageBrokerTest, AClosedTabsSessionStorageComesBack) {
    const auto a = open("https://a.test/", 1);
    EXPECT_EQ(broker->saveSession(1, "https://a.test"), "");
    a->set(kSession, "k\n", std::string("v\0w", 3));
    const std::string saved = broker->saveSession(1, "https://a.test");
    EXPECT_EQ(broker->saveSession(1, "https://b.test"), "");
    broker->dropTab(1);
    broker->restoreSession(2, "https://a.test", saved);
    EXPECT_EQ(open("https://a.test/", 2)->get(kSession, "k\n"), std::string("v\0w", 3));
    EXPECT_EQ(open("https://b.test/", 2)->length(kSession), 0u);
    broker->restoreSession(3, "https://a.test", "garbage");
    EXPECT_EQ(open("https://a.test/", 3)->length(kSession), 0u);
}

TEST_F(StorageBrokerTest, ATabsSitesHaveOneLimitTogether) {
    limit({.sessionBytesPerTab = 10});
    const auto a = open("https://a.test/", 1), b = open("https://b.test/", 1), otherTab = open("https://a.test/", 2);
    EXPECT_TRUE(a->set(kSession, "k", "12345"));
    EXPECT_FALSE(b->set(kSession, "k", "1234"));
    EXPECT_EQ(b->length(kSession), 0u);
    EXPECT_TRUE(b->set(kSession, "k", "123"));
    EXPECT_TRUE(b->set(kSession, "k", "12")) << "less is always possible";
    EXPECT_TRUE(otherTab->set(kSession, "k", "123456789"));
    a->remove(kSession, "k");
    EXPECT_TRUE(b->set(kSession, "k", "123456789"));
    b->clear(kSession);
    EXPECT_TRUE(a->set(kSession, "k", "123456789"));
}

// ---------------------------------------------------------------------------
// The browser's panels
// ---------------------------------------------------------------------------

TEST_F(StorageBrokerTest, TheUserClearsASite) {
    const auto a = open("https://a.test/", 1), again = open("https://a.test/", 2), other = open("https://b.test/", 1);
    for (const auto& host : {a, again, other}) host->set(kSession, "s", "1");
    a->set(kLocal, "key", "value");
    other->set(kLocal, "k", "v");
    told(*a);
    told(*again);
    EXPECT_EQ(broker->localUsage("https://a.test"), (std::pair<size_t, size_t>{1, 8}));
    broker->clearLocal("https://a.test");
    EXPECT_EQ(broker->localUsage("https://a.test"), (std::pair<size_t, size_t>{0, 0}));
    EXPECT_EQ(told(*a), "local cleared");
    EXPECT_EQ(told(*again), "local cleared");
    EXPECT_EQ(a->length(kSession), 1u);
    broker->clearSession("https://a.test");
    EXPECT_EQ(told(*a), "session cleared");
    EXPECT_EQ(told(*again), "session cleared");
    EXPECT_EQ(a->length(kSession) + again->length(kSession), 0u);
    EXPECT_EQ(other->length(kSession) + other->length(kLocal), 2u);
}

TEST_F(StorageBrokerTest, WhatTheInspectorChangesEveryDocumentIsTold) {
    const FrameToken token = commit("https://a.test/1");
    const auto shown = broker->hostOf(token), other = open("https://a.test/2");
    ASSERT_NE(broker->inspect(token, kSession), nullptr);
    EXPECT_EQ(broker->inspect(token, kSession)->length(), 0u);
    EXPECT_TRUE(broker->inspectorSet(token, kLocal, "k", "v"));
    EXPECT_EQ(broker->inspect(token, kLocal)->getItem("k"), "v");
    broker->inspectorRemove(token, kLocal, "k");
    broker->inspectorSet(token, kSession, "k", "v");
    broker->inspectorClear(token, kSession);
    const std::string by = " @ https://a.test/1";
    const std::string all = "local k: - > v" + by + "; local k: v > -" + by + "; session k: - > v" + by + "; session cleared" + by;
    EXPECT_EQ(told(*shown), all);
    EXPECT_EQ(told(*other), all);
}

// ---------------------------------------------------------------------------
// The files
// ---------------------------------------------------------------------------

TEST_F(StorageFiles, AnotherRunReadsWhatWasWritten) {
    LocalStorageStore store;
    store.setDirectory(dir.string());
    store.areaOf(site).setItem("k", "v");
    store.flush(false, nullptr);
    EXPECT_EQ(files(), std::vector<std::string>{siteFile});
    EXPECT_EQ(onDisk(site, "k"), "v");
    // Not again right away, unless it has to be
    store.areaOf(site).setItem("k", "w");
    store.flush(false, nullptr);
    EXPECT_EQ(onDisk(site, "k"), "v");
    store.flush(true, nullptr);
    EXPECT_EQ(onDisk(site, "k"), "w");
    store.areaOf(site).removeItem("k");
    store.flush(true, nullptr);
    EXPECT_EQ(onDisk(site, "k"), "-");
    store.areaOf(site).setItem("k", "v");
    store.flush(true, nullptr);
    store.clear(site);
    store.flush(true, nullptr);
    EXPECT_EQ(onDisk(site, "k"), "-");
}

TEST_F(StorageFiles, LongKeysHaveFilesOfTheirOwn) {
    const std::string start = "file:///" + std::string(400, 'a');
    LocalStorageStore store;
    store.setDirectory(dir.string());
    store.areaOf(start + "1").setItem("k", "one");
    store.areaOf(start + "2").setItem("k", "two");
    store.flush(true, nullptr);
    EXPECT_EQ(files().size(), 2u);
    for (const std::string& name : files()) EXPECT_LE(name.size(), 251u);   // (".tmp" fits too)
    EXPECT_EQ(onDisk(start + "1", "k"), "one");
    EXPECT_EQ(onDisk(start + "2", "k"), "two");
}

TEST_F(StorageFiles, AFileUnderAWholeLongNameIsStillRead) {
    // (201 to 238 characters: a file system takes such a name)
    const std::string key(220, 'a'), name = key + ".localstorage";
    {
        LocalStorageStore store;
        store.setDirectory(dir.string());
        store.areaOf(site).setItem("k", "old");
        store.flush(true, nullptr);
    }
    fs::rename(dir / siteFile, dir / name);
    LocalStorageStore store;
    store.setDirectory(dir.string());
    EXPECT_EQ(store.areaOf(key).getItem("k"), "old");
    store.areaOf(key).setItem("k", "new");
    store.flush(true, nullptr);
    EXPECT_EQ(files(), std::vector<std::string>{name});
    EXPECT_EQ(onDisk(key, "k"), "new");
}

TEST_F(StorageFiles, ClearingASiteRemovesWhatWasPutAside) {
    { std::ofstream(dir / siteFile) << "garbage"; }
    LocalStorageStore store;
    store.setDirectory(dir.string());
    store.areaOf(site);
    ASSERT_TRUE(fs::exists(dir / (siteFile + ".bad")));
    store.clear(site);
    EXPECT_FALSE(fs::exists(dir / (siteFile + ".bad")));
    // Also under a whole long name, which a new file no longer gets
    const std::string key(220, 'a');
    { std::ofstream(dir / (key + ".localstorage")) << "garbage"; }
    store.areaOf(key);
    ASSERT_TRUE(fs::exists(dir / (key + ".localstorage.bad")));
    store.clear(key);
    EXPECT_TRUE(files().empty());
}

TEST_F(StorageFiles, ADamagedFileIsPutAside) {
    { std::ofstream(dir / siteFile) << "garbage"; }
    LocalStorageStore store;
    store.setDirectory(dir.string());
    EXPECT_EQ(store.areaOf(site).length(), 0u);
    store.areaOf(site).setItem("k", "v");
    store.flush(true, nullptr);
    EXPECT_EQ(read(dir / (siteFile + ".bad")), "garbage");
    EXPECT_EQ(onDisk(site, "k"), "v");
}

TEST_F(StorageFiles, WhatCannotBeReadIsNotReplaced) {
    fs::create_directories(dir / siteFile);   // (a folder: also root cannot read it as a file)
    LocalStorageStore store;
    store.setDirectory(dir.string());
    store.areaOf(site).setItem("k", "v");
    store.flush(true, kNobody);
    EXPECT_TRUE(fs::is_directory(dir / siteFile));
    EXPECT_EQ(store.areaOf(site).getItem("k"), "v") << "it stays in memory";
    // The user wants the site's data gone: that too
    store.clear(site);
    store.flush(true, kNobody);
    EXPECT_FALSE(fs::is_directory(dir / siteFile));
}

TEST_F(StorageFiles, AFailedWriteIsNotTriedOnEveryFlush) {
    { std::ofstream(dir / "taken") << "a file, where the folder should be"; }
    LocalStorageStore store;
    store.setDirectory((dir / "taken").string());
    store.areaOf(site).setItem("k", "v");
    ::testing::internal::CaptureStderr();
    for (int i = 0; i < 20; ++i) store.flush(false, kNobody);
    const std::string log = ::testing::internal::GetCapturedStderr();
    size_t tries = 0;
    for (size_t at = log.find("could not write"); at != std::string::npos; at = log.find("could not write", at + 1)) ++tries;
    EXPECT_EQ(tries, 1u);
    // Nothing is lost, and the end of the browser tries whatever was before
    fs::remove(dir / "taken");
    store.flush(true, kNobody);
    LocalStorageStore next;
    next.setDirectory((dir / "taken").string());
    EXPECT_EQ(next.areaOf(site).getItem("k"), "v");
}

TEST_F(StorageFiles, WhatNobodyUsesLeavesMemory) {
    LocalStorageStore store;
    store.areaOf(site).setItem("k", "v");
    store.flush(true, kNobody);
    EXPECT_EQ(store.loaded(), 1u) << "without a folder it is nowhere else";
    store.setDirectory(dir.string());
    store.areaOf(site).setItem("k", "v");
    store.areaOf("https://b.test").setItem("k", "v");
    store.flush(true, [&](const std::string& key) { return key == site; });
    EXPECT_EQ(store.loaded(), 1u);
    EXPECT_EQ(store.areaOf("https://b.test").getItem("k"), "v");
}

TEST_F(StorageFiles, AnAreaStaysAsLongAsADocumentHasIt) {
    FrameRegistry frames;
    StorageBroker broker(frames);
    broker.setDirectory(dir.string());
    const FrameToken token = frames.commit(FrameRecord::forDocument(1, 1, "https://a.test/", false, "https://a.test/"));
    const auto host = broker.hostOf(token);
    host->set(kLocal, "k", "v");
    broker.flush(true);
    fs::remove(dir / siteFile);
    EXPECT_EQ(host->get(kLocal, "k"), "v");
    broker.flush(true);
    EXPECT_EQ(host->get(kLocal, "k"), "v");
    frames.revoke(token);
    broker.flush(true);
    EXPECT_EQ(broker.localUsage(site).first, 0u) << "read again, and the file is gone";
}
