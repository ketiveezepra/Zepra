// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * idb_broker_tests.cpp - the databases of the pages without a page: what
 * runIdbCall (scripting/indexeddb_calls.hpp) refuses to a client that does
 * not keep to the order or the limits, the files of IdbOrigins, and whose
 * databases a token opens (broker/idb_broker.hpp).
 */

#include <gtest/gtest.h>

#include "broker/idb_broker.hpp"
#include "broker/storage_key.hpp"
#include "scripting/indexeddb_calls.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace Zepra::WebCore;
using ZepraBrowser::Broker::FrameRecord;
using ZepraBrowser::Broker::FrameRegistry;
using ZepraBrowser::Broker::FrameToken;
using ZepraBrowser::Broker::IdbBroker;

// The layout reads the viewport from the browser; the three files of this
// executable share these
int g_width = 1280;
int g_height = 800;

namespace {

namespace fs = std::filesystem;

using Caller = std::function<IdbAnswer(const IdbCall&)>;
using Fill = std::function<void(IdbCall&)>;

const double kNan = std::numeric_limits<double>::quiet_NaN();
const double kInfinity = std::numeric_limits<double>::infinity();
const double kLargest = 9007199254740992.0;

IdbAnswer ask(const Caller& run, IdbOp op, uint64_t id = 0, const Fill& fill = {}) {
    IdbCall call;
    call.op = op;
    call.id = id;
    call.store = "s";
    if (fill) fill(call);
    return run(call);
}

IdbAnswer named(const Caller& run, IdbOp op, const std::string& name, uint64_t id = 0) {
    return ask(run, op, id, [&](IdbCall& c) { c.name = name; });
}

uint64_t begin(const Caller& run, uint64_t connection, int mode, const std::vector<std::string>& scope = {"s"}) {
    return ask(run, IdbOp::Begin, connection, [&](IdbCall& c) {
        c.mode = mode;
        c.scope = scope;
    }).id;
}

/// A transaction that has started (0: it was refused or has to wait)
uint64_t started(const Caller& run, uint64_t connection, int mode, const std::vector<std::string>& scope = {"s"}) {
    const uint64_t tx = begin(run, connection, mode, scope);
    return ask(run, IdbOp::CanStart, tx).ok ? tx : 0;
}

IdbPut put(const Caller& run, uint64_t tx, const std::string& key, const std::string& value,
           const std::vector<std::pair<std::string, std::string>>& indexKeys = {}) {
    return ask(run, IdbOp::Put, tx, [&](IdbCall& c) {
        c.key = key;
        c.value = value;
        c.indexKeys = indexKeys;
    }).put;
}

/// The values of store "s", or "none"
std::string values(const Caller& run, uint64_t tx, const std::string& index = "") {
    const IdbAnswer all = ask(run, IdbOp::GetAll, tx, [&](IdbCall& c) { c.index = index; });
    if (!all.ok) return "none";
    std::string out;
    for (const std::string& text : all.texts) out += (out.empty() ? "" : ",") + text;
    return out;
}

/// An open upgrade of `name` to version 1 with the store "s" and its index "i"
struct Upgrade {
    uint64_t ticket = 0, connection = 0, tx = 0;
};
Upgrade upgrade(const Caller& run, const std::string& name) {
    Upgrade up;
    up.ticket = named(run, IdbOp::Enqueue, name).id;
    up.connection = named(run, IdbOp::Connect, name).id;
    up.tx = started(run, up.connection, 2, {});
    EXPECT_TRUE(ask(run, IdbOp::SetVersion, up.tx, [](IdbCall& c) { c.number = 1; }).ok);
    EXPECT_TRUE(ask(run, IdbOp::CreateStore, up.tx, [](IdbCall& c) { c.keyPath = "null"; }).ok);
    EXPECT_TRUE(ask(run, IdbOp::CreateIndex, up.tx, [](IdbCall& c) { c.index = "i"; }).ok);
    return up;
}

/// A connection to a new database
uint64_t create(const Caller& run, const std::string& name = "db") {
    const Upgrade up = upgrade(run, name);
    EXPECT_TRUE(ask(run, IdbOp::Commit, up.tx).ok);
    ask(run, IdbOp::Dequeue, up.ticket);
    return up.connection;
}

/// A connection to a database that is there
uint64_t join(const Caller& run, const std::string& name = "db") {
    const uint64_t ticket = named(run, IdbOp::Enqueue, name).id;
    const uint64_t connection = named(run, IdbOp::Connect, name).id;
    ask(run, IdbOp::Dequeue, ticket);
    return connection;
}

Caller clientOf(IdbOrigin& origin, const IdbCallLimits& limits = {}, std::function<void()> wake = {}) {
    const uint64_t client = origin.addClient(std::move(wake));
    return [&origin, client, limits](const IdbCall& call) { return runIdbCall(origin, client, call, limits); };
}

// ---------------------------------------------------------------------------
// What a call may do
// ---------------------------------------------------------------------------

TEST(IdbCalls, AnIdIsItsClientsAlone) {
    IdbOrigin origin;
    const Caller mine = clientOf(origin), other = clientOf(origin);
    const uint64_t connection = create(mine);
    const uint64_t ticket = named(mine, IdbOp::Enqueue, "db").id;
    const uint64_t tx = started(mine, connection, 1);
    ASSERT_NE(tx, 0u);
    ASSERT_EQ(put(mine, tx, "k", "v"), IdbPut::Stored);

    EXPECT_FALSE(ask(other, IdbOp::IsFront, ticket).ok);
    EXPECT_FALSE(ask(other, IdbOp::Dequeue, ticket).ok);
    EXPECT_FALSE(ask(other, IdbOp::StoreNames, connection).ok);
    EXPECT_FALSE(ask(other, IdbOp::StoreInfo, connection).ok);
    EXPECT_FALSE(ask(other, IdbOp::IndexNames, connection).ok);
    EXPECT_FALSE(ask(other, IdbOp::IndexInfo, connection, [](IdbCall& c) { c.index = "i"; }).ok);
    EXPECT_FALSE(ask(other, IdbOp::SetClosing, connection).ok);
    EXPECT_FALSE(ask(other, IdbOp::Close, connection).ok);
    EXPECT_EQ(begin(other, connection, 0), 0u);
    EXPECT_FALSE(ask(other, IdbOp::CanStart, tx).ok);
    EXPECT_EQ(values(other, tx), "none");
    EXPECT_FALSE(ask(other, IdbOp::Seek, tx).ok);
    EXPECT_EQ(put(other, tx, "k", "stolen"), IdbPut::Failed);
    EXPECT_FALSE(ask(other, IdbOp::Delete, tx).ok);
    EXPECT_FALSE(ask(other, IdbOp::Clear, tx).ok);
    ask(other, IdbOp::Abort, tx);
    EXPECT_FALSE(ask(other, IdbOp::Commit, tx).ok);
    // It is another's turn, too
    EXPECT_EQ(named(other, IdbOp::Connect, "db").id, 0u);
    EXPECT_FALSE(named(other, IdbOp::DeleteDatabase, "db").ok);

    EXPECT_TRUE(ask(mine, IdbOp::IsFront, ticket).ok);
    EXPECT_EQ(values(mine, tx), "v");
    EXPECT_TRUE(ask(mine, IdbOp::Commit, tx).ok);
    EXPECT_FALSE(ask(mine, IdbOp::Commit, tx).ok);
}

TEST(IdbCalls, OneVersionChangeAtATime) {
    IdbOrigin origin;
    const Caller a = clientOf(origin), b = clientOf(origin);
    const uint64_t connection = create(a);
    // Out of turn
    EXPECT_EQ(begin(a, connection, 2, {}), 0u);
    const uint64_t ticket = named(a, IdbOp::Enqueue, "db").id;
    const uint64_t tx = begin(a, connection, 2, {});
    ASSERT_NE(tx, 0u);
    // Twice: each would copy the database
    EXPECT_EQ(begin(a, connection, 2, {}), 0u);
    ask(a, IdbOp::Abort, tx);
    ask(a, IdbOp::Dequeue, ticket);

    // While somebody else is connected
    const uint64_t others = join(b);
    ASSERT_NE(others, 0u);
    const uint64_t again = named(a, IdbOp::Enqueue, "db").id;
    EXPECT_EQ(begin(a, connection, 2, {}), 0u);
    ask(b, IdbOp::Close, others);
    // While a transaction is live
    const uint64_t reads = begin(a, connection, 0);
    EXPECT_EQ(begin(a, connection, 2, {}), 0u);
    ask(a, IdbOp::Abort, reads);
    EXPECT_NE(begin(a, connection, 2, {}), 0u);
    // Nobody connects or deletes meanwhile
    const uint64_t behind = named(b, IdbOp::Enqueue, "db").id;
    EXPECT_FALSE(ask(b, IdbOp::IsFront, behind).ok);
    EXPECT_EQ(named(b, IdbOp::Connect, "db").id, 0u);
    EXPECT_FALSE(named(b, IdbOp::DeleteDatabase, "db").ok);
    ask(a, IdbOp::Dequeue, again);
    // At the front, but with a connection open
    EXPECT_FALSE(named(b, IdbOp::DeleteDatabase, "db").ok);
    ask(a, IdbOp::Close, connection);
    EXPECT_FALSE(named(a, IdbOp::DeleteDatabase, "db").ok);   // (it is b's turn)
    EXPECT_TRUE(named(b, IdbOp::DeleteDatabase, "db").ok);
    EXPECT_EQ(origin.version("db"), 0);
}

TEST(IdbCalls, ATransactionThatHasNotStartedDoesNothing) {
    IdbOrigin origin;
    const Caller run = clientOf(origin);
    const uint64_t connection = create(run);
    const uint64_t first = started(run, connection, 1);
    ASSERT_EQ(put(run, first, "k", "first"), IdbPut::Stored);
    const uint64_t second = begin(run, connection, 1);
    ASSERT_NE(second, 0u);
    ASSERT_FALSE(ask(run, IdbOp::CanStart, second).ok);

    EXPECT_EQ(put(run, second, "k", "second"), IdbPut::Failed);
    EXPECT_EQ(values(run, second), "none");
    EXPECT_FALSE(ask(run, IdbOp::Seek, second).ok);
    EXPECT_FALSE(ask(run, IdbOp::Count, second).ok);
    EXPECT_FALSE(ask(run, IdbOp::Delete, second).ok);
    EXPECT_FALSE(ask(run, IdbOp::Clear, second).ok);
    EXPECT_FALSE(ask(run, IdbOp::Generator, second).ok);
    EXPECT_FALSE(ask(run, IdbOp::SetGenerator, second, [](IdbCall& c) { c.number = 5; }).ok);
    EXPECT_FALSE(ask(run, IdbOp::Commit, second).ok);
    EXPECT_EQ(values(run, first), "first");
    ask(run, IdbOp::Abort, first);

    ASSERT_TRUE(ask(run, IdbOp::CanStart, second).ok);
    EXPECT_EQ(values(run, second), "");
    // Schema changes are for a versionchange transaction, and stores for the scope
    EXPECT_FALSE(ask(run, IdbOp::CreateStore, second, [](IdbCall& c) { c.store = "t"; }).ok);
    EXPECT_FALSE(ask(run, IdbOp::SetVersion, second, [](IdbCall& c) { c.number = 9; }).ok);
    EXPECT_EQ(begin(run, connection, 1, {"s", "never made"}), 0u);
    EXPECT_TRUE(ask(run, IdbOp::Commit, second).ok);
}

TEST(IdbCalls, NumbersAreWholeAndInRange) {
    IdbOrigin origin;
    const Caller run = clientOf(origin);
    const Upgrade up = upgrade(run, "db");
    for (double bad : {kNan, kInfinity, -kInfinity, 0.0, -1.0, 1.5, kLargest * 2}) {
        const Fill number = [bad](IdbCall& c) { c.number = bad; };
        EXPECT_FALSE(ask(run, IdbOp::SetVersion, up.tx, number).ok) << bad;
        EXPECT_FALSE(ask(run, IdbOp::SetGenerator, up.tx, number).ok) << bad;
        // (-1 says that the database is being deleted)
        EXPECT_EQ(ask(run, IdbOp::Notify, up.connection, [bad](IdbCall& c) {
            c.name = "db";
            c.number = bad;
        }).ok, bad == -1) << bad;
        if (bad != 0) {
            EXPECT_FALSE(ask(run, IdbOp::Notify, up.connection, [bad](IdbCall& c) {
                c.name = "db";
                c.oldVersion = bad;
                c.number = 2;
            }).ok) << bad;
        }
    }
    EXPECT_EQ(origin.version("db"), 1);
    EXPECT_EQ(ask(run, IdbOp::Generator, up.tx).number, 1);
    EXPECT_TRUE(ask(run, IdbOp::SetGenerator, up.tx, [](IdbCall& c) { c.number = kLargest; }).ok);
    EXPECT_TRUE(ask(run, IdbOp::SetVersion, up.tx, [](IdbCall& c) { c.number = kLargest; }).ok);
    // Neither is a mode or a direction that does not exist one that does
    ASSERT_EQ(put(run, up.tx, "k", "v"), IdbPut::Stored);
    for (int bad : {-1, 4, 1000}) {
        EXPECT_FALSE(ask(run, IdbOp::Seek, up.tx, [bad](IdbCall& c) { c.direction = bad; }).ok) << bad;
    }
    EXPECT_TRUE(ask(run, IdbOp::Seek, up.tx, [](IdbCall& c) { c.direction = 3; }).ok);
    for (int bad : {-1, 3, 1000}) EXPECT_EQ(begin(run, up.connection, bad), 0u) << bad;
}

TEST(IdbCalls, ANoticeWaitsForItsEventAndIsNeverDoubled) {
    IdbOrigin origin;
    int woken = 0;
    const Caller asks = clientOf(origin, {}, [&] { ++woken; }), has = clientOf(origin);
    const uint64_t connection = create(has);
    const auto notify = [&](double version) {
        return ask(asks, IdbOp::Notify, 0, [version](IdbCall& c) {
            c.name = "db";
            c.oldVersion = 1;
            c.number = version;
        });
    };
    EXPECT_FALSE(notify(2).ok);   // not its turn
    named(asks, IdbOp::Enqueue, "db");
    for (int version = 2; version < 100; ++version) EXPECT_EQ(notify(version).number, 1);
    EXPECT_EQ(named(asks, IdbOp::PendingNotices, "db").number, 1);
    const std::vector<IdbNotice> notices = ask(has, IdbOp::TakeNotices).notices;
    ASSERT_EQ(notices.size(), 1u);
    EXPECT_EQ(notices[0].connection, connection);
    EXPECT_EQ(notices[0].newVersion, 99);

    // Its event has not run
    woken = 0;
    EXPECT_EQ(named(asks, IdbOp::PendingNotices, "db").number, 1);
    ask(has, IdbOp::NoticesDone);
    EXPECT_EQ(named(asks, IdbOp::PendingNotices, "db").number, 0);
    EXPECT_EQ(woken, 1);
    // One that came after what was taken is not done with it
    notify(2);
    ask(has, IdbOp::TakeNotices);
    notify(3);
    ask(has, IdbOp::NoticesDone);
    EXPECT_EQ(named(asks, IdbOp::PendingNotices, "db").number, 1);
    // Closing answers it
    ask(has, IdbOp::Close, connection);
    EXPECT_EQ(named(asks, IdbOp::PendingNotices, "db").number, 0);
}

// ---------------------------------------------------------------------------
// Limits
// ---------------------------------------------------------------------------

TEST(IdbCalls, TextsOfTheLongestLength) {
    IdbOrigin origin;
    IdbCallLimits limits;
    limits.name = 8;
    limits.keyPath = 10;
    limits.key = 6;
    limits.value = 12;
    limits.indexKeys = 2;
    const Caller run = clientOf(origin, limits);
    const std::string name(8, 'n'), path(10, 'p'), key(6, 'k'), value(12, 'v');

    EXPECT_EQ(named(run, IdbOp::Enqueue, name + "n").id, 0u);
    const Upgrade up = upgrade(run, name);
    const auto texts = [&](IdbOp op, const std::string& store, const std::string& index, const std::string& newName, const std::string& keyPath) {
        return ask(run, op, up.tx, [&](IdbCall& c) {
            c.store = store;
            c.index = index;
            c.newName = newName;
            c.keyPath = keyPath;
        }).ok;
    };
    EXPECT_FALSE(texts(IdbOp::CreateStore, name + "n", "", "", path));
    EXPECT_FALSE(texts(IdbOp::CreateStore, name, "", "", path + "p"));
    EXPECT_TRUE(texts(IdbOp::CreateStore, name, "", "", path));
    EXPECT_FALSE(texts(IdbOp::RenameStore, name, "", "m" + name, ""));
    EXPECT_FALSE(texts(IdbOp::CreateIndex, "s", name + "n", "", path));
    EXPECT_FALSE(texts(IdbOp::CreateIndex, "s", name, "", path + "p"));
    EXPECT_TRUE(texts(IdbOp::CreateIndex, "s", name, "", path));
    EXPECT_FALSE(texts(IdbOp::RenameIndex, "s", name, "m" + name, ""));

    EXPECT_EQ(put(run, up.tx, key + "k", "v"), IdbPut::QuotaExceeded);
    EXPECT_EQ(put(run, up.tx, key, value + "v"), IdbPut::QuotaExceeded);
    EXPECT_EQ(put(run, up.tx, key, value, {{"i", key + "k"}}), IdbPut::QuotaExceeded);
    EXPECT_EQ(put(run, up.tx, key, value, {{"i", "1"}, {"i", "2"}, {"i", "3"}}), IdbPut::QuotaExceeded);
    EXPECT_EQ(put(run, up.tx, key, value, {{"i", "1"}, {"i", key}}), IdbPut::Stored);
    EXPECT_EQ(ask(run, IdbOp::AddIndexKey, up.tx, [&](IdbCall& c) {
        c.index = "i";
        c.key = key + "k";
        c.primaryKey = key;
    }).put, IdbPut::QuotaExceeded);
    // Any bytes will do
    EXPECT_EQ(put(run, up.tx, std::string("\0\xff\n", 3), std::string("\xed\xa0\x80\0", 4)), IdbPut::Stored);
}

TEST(IdbCalls, ADatabaseWithALongNameIsStillOpened) {
    IdbOrigin origin;
    const std::string name(20, 'n');
    create(clientOf(origin), name);
    IdbCallLimits limits;
    limits.name = 8;
    EXPECT_NE(join(clientOf(origin, limits), name), 0u);
}

TEST(IdbCalls, HowManyThingsAClientHas) {
    IdbOrigin origin;
    IdbLimits limits;
    limits.connections = limits.tickets = limits.transactions = 2;
    limits.stores = limits.indexes = 2;
    origin.setLimits(limits);
    const Caller run = clientOf(origin), other = clientOf(origin);
    const Upgrade up = upgrade(run, "db");
    const auto make = [&](IdbOp op, const std::string& store, const std::string& index) {
        return ask(run, op, up.tx, [&](IdbCall& c) {
            c.store = store;
            c.index = index;
        }).ok;
    };
    EXPECT_TRUE(make(IdbOp::CreateStore, "t", ""));
    EXPECT_FALSE(make(IdbOp::CreateStore, "u", ""));
    EXPECT_TRUE(make(IdbOp::DeleteStore, "t", ""));
    EXPECT_TRUE(make(IdbOp::CreateStore, "u", ""));
    EXPECT_TRUE(make(IdbOp::CreateIndex, "s", "j"));
    EXPECT_FALSE(make(IdbOp::CreateIndex, "s", "k"));
    EXPECT_TRUE(make(IdbOp::CreateIndex, "u", "k"));
    EXPECT_TRUE(ask(run, IdbOp::Commit, up.tx).ok);

    const uint64_t second = named(run, IdbOp::Connect, "db").id;
    EXPECT_NE(second, 0u);
    EXPECT_EQ(named(run, IdbOp::Connect, "db").id, 0u);
    ask(run, IdbOp::Close, second);
    EXPECT_NE(named(run, IdbOp::Connect, "db").id, 0u);

    const uint64_t ticket = named(run, IdbOp::Enqueue, "x").id;
    EXPECT_NE(ticket, 0u);
    EXPECT_EQ(named(run, IdbOp::Enqueue, "x").id, 0u);
    EXPECT_NE(named(other, IdbOp::Enqueue, "x").id, 0u);   // (its own count)
    ask(run, IdbOp::Dequeue, ticket);
    EXPECT_NE(named(run, IdbOp::Enqueue, "x").id, 0u);

    const uint64_t one = begin(run, up.connection, 0), two = begin(run, up.connection, 0);
    EXPECT_NE(two, 0u);
    EXPECT_EQ(begin(run, up.connection, 0), 0u);
    ask(run, IdbOp::Abort, one);
    EXPECT_NE(begin(run, up.connection, 0), 0u);
}

TEST(IdbCalls, TheScopesOfAClientsTransactions) {
    IdbOrigin origin;
    const Caller run = clientOf(origin);
    const uint64_t connection = create(run);
    IdbLimits limits;
    limits.scopeBytes = 200;
    origin.setLimits(limits);
    std::vector<uint64_t> live;
    while (const uint64_t tx = begin(run, connection, 0)) live.push_back(tx);
    EXPECT_GE(live.size(), 1u);
    EXPECT_LT(live.size(), 10u);
    ask(run, IdbOp::Abort, live[0]);
    EXPECT_NE(begin(run, connection, 0), 0u);
}

TEST(IdbCalls, WhatIndexesHoldIsCounted) {
    IdbOrigin origin;
    const Caller run = clientOf(origin);
    const uint64_t connection = create(run);
    const size_t before = origin.indexBytes();
    IdbLimits limits;
    limits.indexBytes = before + 40;
    origin.setLimits(limits);
    uint64_t tx = started(run, connection, 1);
    // The same key twice is one entry
    const std::string twice(25, '1');
    EXPECT_EQ(put(run, tx, "k", "v", {{"i", twice}, {"i", twice}}), IdbPut::Stored);
    EXPECT_EQ(origin.indexBytes(), before + 26);
    EXPECT_EQ(ask(run, IdbOp::Count, tx, [](IdbCall& c) { c.index = "i"; }).number, 1);
    EXPECT_EQ(put(run, tx, "l", "v", {{"i", std::string(14, 'x')}}), IdbPut::QuotaExceeded);
    EXPECT_EQ(put(run, tx, "l", "v", {{"i", std::string(13, 'x')}}), IdbPut::Stored);
    EXPECT_EQ(put(run, tx, "m", "v", {{"i", "y"}}), IdbPut::QuotaExceeded);
    // Records without index keys, and with fewer, still go in
    EXPECT_EQ(put(run, tx, "m", "v"), IdbPut::Stored);
    EXPECT_EQ(put(run, tx, "l", "v", {{"i", "x"}}), IdbPut::Stored);
    EXPECT_EQ(origin.indexBytes(), before + 28);
    ask(run, IdbOp::Abort, tx);
    EXPECT_EQ(origin.indexBytes(), before);
    EXPECT_EQ(origin.usedBytes(), 0u);

    // Names count as well
    named(run, IdbOp::Enqueue, "db");
    tx = started(run, connection, 2, {});
    ASSERT_NE(tx, 0u);
    EXPECT_FALSE(ask(run, IdbOp::CreateStore, tx, [](IdbCall& c) { c.store = "t"; }).ok);
    EXPECT_FALSE(ask(run, IdbOp::RenameStore, tx, [](IdbCall& c) { c.newName = std::string(50, 't'); }).ok);
    EXPECT_TRUE(ask(run, IdbOp::RenameStore, tx, [](IdbCall& c) { c.newName = "store"; }).ok);
    EXPECT_EQ(origin.indexBytes(), before + 4);
    EXPECT_TRUE(ask(run, IdbOp::DeleteIndex, tx, [](IdbCall& c) {
        c.store = "store";
        c.index = "i";
    }).ok);
    EXPECT_LT(origin.indexBytes(), before);
    ask(run, IdbOp::Abort, tx);
    EXPECT_EQ(origin.indexBytes(), before);
}

TEST(IdbCalls, ATransactionKeepsWhatItFoundOnce) {
    IdbOrigin origin;
    const Caller run = clientOf(origin);
    const uint64_t connection = create(run);
    uint64_t tx = started(run, connection, 1);
    ASSERT_EQ(put(run, tx, "k", std::string(100, 'a'), {{"i", "old"}}), IdbPut::Stored);
    ASSERT_TRUE(ask(run, IdbOp::Commit, tx).ok);
    EXPECT_EQ(origin.undoBytes(), 0u);

    tx = started(run, connection, 1);
    for (int i = 0; i < 50; ++i) ASSERT_EQ(put(run, tx, "k", std::string(100, 'b'), {{"i", "new"}}), IdbPut::Stored);
    EXPECT_EQ(origin.undoBytes(), 105u);   // (its index key and the key it leads to count)
    // Clearing and filling again keeps no more either
    for (int i = 0; i < 50; ++i) {
        ASSERT_TRUE(ask(run, IdbOp::Clear, tx).ok);
        ASSERT_EQ(put(run, tx, "k", std::string(100, 'c')), IdbPut::Stored);
        ASSERT_TRUE(ask(run, IdbOp::Delete, tx).ok);
    }
    EXPECT_EQ(origin.undoBytes(), 105u);
    ask(run, IdbOp::Abort, tx);
    EXPECT_EQ(origin.undoBytes(), 0u);
    tx = started(run, connection, 0);
    EXPECT_EQ(values(run, tx), std::string(100, 'a'));
    EXPECT_EQ(values(run, tx, "i"), std::string(100, 'a'));
    EXPECT_EQ(origin.usedBytes(), 101u);
    ask(run, IdbOp::Commit, tx);

    // New keys that are deleted again leave a note each, which counts
    IdbLimits limits;
    limits.undoBytes = 1000;
    origin.setLimits(limits);
    tx = started(run, connection, 1);
    int stored = 0;
    while (stored < 100 && put(run, tx, "n" + std::to_string(stored), "v") == IdbPut::Stored) {
        ask(run, IdbOp::Delete, tx);
        ++stored;
    }
    EXPECT_GT(stored, 1);
    EXPECT_LT(stored, 10);
    // Deleting is never refused
    EXPECT_TRUE(ask(run, IdbOp::Clear, tx).ok);
    ask(run, IdbOp::Abort, tx);
    tx = started(run, connection, 0);
    EXPECT_EQ(values(run, tx), std::string(100, 'a'));
}

TEST(IdbCalls, ManyBytesComeInSeveralAnswers) {
    IdbOrigin origin;
    IdbCallLimits limits;
    limits.answer = 2 * (100 + sizeof(std::string));
    const Caller run = clientOf(origin, limits);
    const uint64_t connection = create(run);
    const uint64_t tx = started(run, connection, 1);
    for (int i = 0; i < 5; ++i) {
        ASSERT_EQ(put(run, tx, "k" + std::to_string(i), std::string(100, static_cast<char>('0' + i)), {{"i", i % 2 ? "odd" : "even"}}),
                  IdbPut::Stored);
    }
    ASSERT_EQ(put(run, tx, "k5", std::string(1000, '5'), {{"i", "odd"}}), IdbPut::Stored);
    const auto all = [&](const std::string& index, size_t count) {
        std::string found, sizes;
        IdbCall call;
        call.op = IdbOp::GetAll;
        call.id = tx;
        call.store = "s";
        call.index = index;
        call.count = count;
        for (int i = 0; i < 10; ++i) {
            const IdbAnswer part = run(call);
            EXPECT_TRUE(part.ok);
            for (const std::string& text : part.texts) found += text[0];
            sizes += std::to_string(part.texts.size());
            if (!part.more) break;
            call.positionKey = part.positionKey;
            call.positionPrimary = part.positionPrimary;
        }
        return found + " " + sizes;
    };
    // One that is larger than an answer comes alone
    EXPECT_EQ(all("", 0), "012345 2211");
    EXPECT_EQ(all("i", 0), "024135 2211");
    EXPECT_EQ(all("", 2), "01 2");
}

// ---------------------------------------------------------------------------
// Pages that go while others are woken
// ---------------------------------------------------------------------------

TEST(IdbCalls, AWakeMayRemoveAnotherClient) {
    // Whatever a client does wakes the next one, which removes the third and itself
    for (const int what : {0, 1, 2, 3}) {
        IdbOrigin origin;
        std::vector<uint64_t> toRemove;
        int woken = 0;
        const uint64_t first = origin.addClient({});
        const Caller run = [&](const IdbCall& call) { return runIdbCall(origin, first, call); };
        const uint64_t connection = create(run);
        const uint64_t second = origin.addClient([&] {
            ++woken;
            for (uint64_t client : std::exchange(toRemove, {})) origin.removeClient(client);
        });
        const uint64_t third = origin.addClient([&] { ADD_FAILURE() << "a client that was removed"; });
        const uint64_t ticket = named(run, IdbOp::Enqueue, "db").id;
        const uint64_t tx = started(run, connection, 1);
        ASSERT_EQ(put(run, tx, "k", "v"), IdbPut::Stored);
        woken = 0;
        // (the one whose call it is as well)
        toRemove = {third, first, second};
        switch (what) {
            case 0: EXPECT_TRUE(ask(run, IdbOp::Commit, tx).ok); break;
            case 1: ask(run, IdbOp::Close, connection); break;
            case 2: ask(run, IdbOp::Dequeue, ticket); break;
            default: origin.clearAll(); break;
        }
        EXPECT_GE(woken, 1) << what;
        EXPECT_FALSE(origin.hasClients()) << what;
        EXPECT_FALSE(origin.hasUncommittedChanges()) << what;
        EXPECT_FALSE(ask(run, IdbOp::StoreNames, connection).ok) << what;
    }
}

// ---------------------------------------------------------------------------
// The files
// ---------------------------------------------------------------------------

struct TempDir {
    fs::path path;
    TempDir() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("zepra-idb-broker-test-" + std::to_string(stamp));
        std::error_code ec;
        fs::create_directories(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    std::vector<std::string> files() const {
        std::vector<std::string> names;
        for (const auto& entry : fs::directory_iterator(path)) names.push_back(entry.path().filename().string());
        std::sort(names.begin(), names.end());
        return names;
    }
    std::string read(const std::string& name) const {
        std::ifstream in(path / name, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }
    void write(const std::string& name, const std::string& bytes) const {
        std::ofstream out(path / name, std::ios::binary | std::ios::trunc);
        out << bytes;
    }
};

const std::string kKey = "https://a.test:8080";
const std::string kFile = "https%3A%2F%2Fa.test%3A8080.indexeddb";

/// Makes a database of one record in `key`'s origin; its client leaves again
void store(IdbOrigins& origins, const std::string& key, const std::string& value = "v") {
    const std::shared_ptr<IdbOrigin> origin = origins.origin(key);
    const uint64_t client = origin->addClient({});
    const Caller run = [&](const IdbCall& call) { return runIdbCall(*origin, client, call); };
    const Upgrade up = upgrade(run, "db");
    EXPECT_EQ(put(run, up.tx, "k", value), IdbPut::Stored);
    EXPECT_TRUE(ask(run, IdbOp::Commit, up.tx).ok);
    origin->removeClient(client);
}

TEST(IdbOrigins, AFilePerOriginThatLeavesMemory) {
    TempDir dir;
    {
        IdbOrigins origins;
        origins.setDirectory(dir.path.string());
        store(origins, kKey);
        EXPECT_EQ(origins.loaded(), 1u);
        origins.flush();
        EXPECT_EQ(dir.files(), std::vector<std::string>{kFile});
        EXPECT_EQ(origins.loaded(), 0u);
        // Read again when asked for
        EXPECT_EQ(origins.usage(kKey), 2u);
        EXPECT_EQ(origins.usage("https://b.test"), 0u);
        EXPECT_EQ(origins.loaded(), 1u);
    }
    IdbOrigins origins;
    origins.setDirectory(dir.path.string());
    EXPECT_EQ(origins.origin(kKey)->version("db"), 1);
    // Deleted without being read, or when in memory
    origins.flush();
    ASSERT_EQ(origins.loaded(), 0u);
    dir.write(kFile + ".bad", "old");
    origins.clear(kKey);
    EXPECT_TRUE(dir.files().empty());
    store(origins, kKey);
    origins.flush(true);
    const auto held = origins.origin(kKey);
    origins.clear(kKey);
    EXPECT_TRUE(dir.files().empty());
    EXPECT_EQ(held->version("db"), 0);
    origins.flush(true);
    EXPECT_TRUE(dir.files().empty());
}

TEST(IdbCalls, IndexKeysThatAreKeptForUndoingCount) {
    IdbOrigin origin;
    const Caller run = clientOf(origin);
    IdbLimits limits;
    limits.undoBytes = 1000;
    origin.setLimits(limits);
    const uint64_t first = create(run, "a"), second = create(run, "b");
    for (const uint64_t connection : {first, second}) {
        const uint64_t tx = started(run, connection, 1);
        ASSERT_EQ(put(run, tx, "k", "", {{"i", std::string(600, 'x')}}), IdbPut::Stored);
        ASSERT_TRUE(ask(run, IdbOp::Commit, tx).ok);
    }
    const uint64_t tx = started(run, first, 1), other = started(run, second, 1);
    ASSERT_TRUE(ask(run, IdbOp::Clear, tx).ok);
    EXPECT_EQ(origin.undoBytes(), 602u);
    EXPECT_EQ(put(run, other, "k", ""), IdbPut::QuotaExceeded);
    ask(run, IdbOp::Abort, tx);
    EXPECT_EQ(put(run, other, "k", ""), IdbPut::Stored);
}

TEST(IdbCalls, TheCopyAnUpgradeKeepsCounts) {
    IdbOrigin origin;
    const Caller run = clientOf(origin);
    for (const char* name : {"a", "b"}) {
        const uint64_t connection = create(run, name), tx = started(run, connection, 1);
        ASSERT_EQ(put(run, tx, "k", std::string(2000, 'v')), IdbPut::Stored);
        ASSERT_TRUE(ask(run, IdbOp::Commit, tx).ok);
        ask(run, IdbOp::Close, connection);
    }
    IdbLimits limits;
    limits.undoBytes = 1000;
    origin.setLimits(limits);
    const auto open = [&](const std::string& name) {
        named(run, IdbOp::Enqueue, name);
        return named(run, IdbOp::Connect, name).id;
    };
    const uint64_t a = open("a"), b = open("b");
    // One there may be, however large the database is
    const uint64_t tx = started(run, a, 2, {});
    ASSERT_NE(tx, 0u);
    EXPECT_GT(origin.undoBytes(), 2000u);
    ASSERT_TRUE(ask(run, IdbOp::DeleteStore, tx).ok);
    EXPECT_EQ(begin(run, b, 2, {}), 0u);
    ask(run, IdbOp::Abort, tx);
    EXPECT_EQ(origin.undoBytes(), 0u);
    EXPECT_NE(begin(run, b, 2, {}), 0u);
}

TEST(IdbCalls, AClientThatGoesTakesOnlyWhatIsItsOwn) {
    IdbOrigin origin;
    const uint64_t client = origin.addClient({});
    const Caller run = [&](const IdbCall& call) { return runIdbCall(origin, client, call, {}); };
    const Caller other = clientOf(origin);
    create(run, "kept");
    const uint64_t held = join(other, "kept");
    const uint64_t tx = started(run, join(run, "kept"), 1);
    ASSERT_EQ(put(run, tx, "k", "undone"), IdbPut::Stored);
    upgrade(run, "unfinished");
    // Both wait for a database that is not there yet, the one that goes first
    named(run, IdbOp::Enqueue, "new");
    const uint64_t waits = named(other, IdbOp::Enqueue, "new").id;
    EXPECT_FALSE(ask(other, IdbOp::IsFront, waits).ok);
    origin.removeClient(client);
    EXPECT_TRUE(ask(other, IdbOp::IsFront, waits).ok);
    EXPECT_EQ(origin.undoBytes(), 0u);
    EXPECT_EQ(origin.version("unfinished"), 0);
    const uint64_t reads = started(other, held, 0);
    ASSERT_NE(reads, 0u);
    EXPECT_EQ(values(other, reads), "");
}

TEST(IdbOrigins, ClearingRemovesWhatWasPutAsideUnderALongName) {
    TempDir dir;
    const std::string key(220, 'a');
    dir.write(key + ".indexeddb", "garbage");
    IdbOrigins origins;
    origins.setDirectory(dir.path.string());
    EXPECT_FALSE(origins.hasDatabases(key));
    origins.flush();
    ASSERT_EQ(origins.loaded(), 0u);
    ASSERT_EQ(dir.files(), std::vector<std::string>{key + ".indexeddb.bad"});
    origins.clear(key);
    EXPECT_TRUE(dir.files().empty());
}

TEST(IdbOrigins, ADatabaseWithoutRecordsIsOne) {
    TempDir dir;
    IdbOrigins origins;
    origins.setDirectory(dir.path.string());
    EXPECT_FALSE(origins.hasDatabases(kKey));
    {
        const auto held = origins.origin(kKey);
        EXPECT_FALSE(origins.hasDatabases(kKey));
        create(clientOf(*held));
    }
    EXPECT_EQ(origins.usage(kKey), 0u);
    EXPECT_TRUE(origins.hasDatabases(kKey));
    origins.setDirectory(dir.path.string());   // (read again)
    EXPECT_TRUE(origins.hasDatabases(kKey));
    origins.clear(kKey);
    EXPECT_FALSE(origins.hasDatabases(kKey));
}

TEST(IdbOrigins, ASaveTakesATenthOfTheTimeAtMost) {
    using std::chrono::milliseconds;
    EXPECT_EQ(idbPauseAfterSave(milliseconds(10)), milliseconds(1000));
    EXPECT_EQ(idbPauseAfterSave(milliseconds(2000)), milliseconds(20000));
}

TEST(IdbOrigins, InMemoryOnlyWithoutADirectory) {
    IdbOrigins origins;
    store(origins, kKey);
    origins.origin("https://empty.test");
    origins.flush(true);
    EXPECT_EQ(origins.usage(kKey), 2u);
    EXPECT_EQ(origins.loaded(), 1u);   // (nothing is lost with the empty one)
    // Nobody shares the empty key's
    store(origins, "");
    EXPECT_EQ(origins.origin("")->version("db"), 0);
}

TEST(IdbOrigins, ADamagedFileIsPutAside) {
    TempDir dir;
    dir.write(kFile, "ZepraIndexedDB 1\n3:broken");
    IdbOrigins origins;
    origins.setDirectory(dir.path.string());
    EXPECT_EQ(origins.origin(kKey)->version("db"), 0);
    EXPECT_EQ(dir.files(), std::vector<std::string>{kFile + ".bad"});
    store(origins, kKey);
    origins.flush(true);
    EXPECT_EQ(dir.files(), (std::vector<std::string>{kFile, kFile + ".bad"}));
    EXPECT_EQ(dir.read(kFile + ".bad"), "ZepraIndexedDB 1\n3:broken");
}

TEST(IdbOrigins, AFileThatCannotBeReadIsNotReplaced) {
    TempDir dir;
    // (a folder: reading it fails for every user, root as well)
    fs::create_directories(dir.path / kFile);
    IdbOrigins origins;
    origins.setDirectory(dir.path.string());
    const auto held = origins.origin(kKey);
    store(origins, kKey);
    origins.flush(true);
    EXPECT_TRUE(fs::is_directory(dir.path / kFile));
    EXPECT_EQ(dir.files(), std::vector<std::string>{kFile});
    // In memory it works
    EXPECT_EQ(held->version("db"), 1);
    EXPECT_FALSE(held->saveDue(true));
    EXPECT_FALSE(held->save());
    EXPECT_TRUE(fs::is_directory(dir.path / kFile));
    // Unless the user has it cleared
    origins.clear(kKey);
    EXPECT_TRUE(dir.files().empty());
    store(origins, kKey);
    origins.flush(true);
    EXPECT_TRUE(fs::is_regular_file(dir.path / kFile));
}

TEST(IdbOrigins, ALongKeyHasAShortFileName) {
    TempDir dir;
    const std::string shared = "https://" + std::string(230, 'a');
    // As it may have been written before names were shortened
    const std::string longer = "https://" + std::string(200, 'b');
    const std::string whole = "https%3A%2F%2F" + std::string(200, 'b') + ".indexeddb";
    {
        IdbOrigin before((dir.path / whole).string());
        const Caller run = clientOf(before);
        create(run);
        ASSERT_TRUE(before.save());
    }
    {
        IdbOrigins origins;
        origins.setDirectory(dir.path.string());
        store(origins, shared + ".one.test", "1");
        store(origins, shared + ".two.test", "two");
        origins.flush(true);
        EXPECT_EQ(origins.origin(longer)->version("db"), 1);
    }
    EXPECT_EQ(dir.files().size(), 3u);
    for (const std::string& name : dir.files()) {
        if (name == whole) continue;
        EXPECT_LE(name.size(), 200u + std::string(".indexeddb").size());
        EXPECT_NE(name.find('~'), std::string::npos);
    }
    IdbOrigins origins;
    origins.setDirectory(dir.path.string());
    EXPECT_EQ(origins.usage(shared + ".one.test"), 2u);
    EXPECT_EQ(origins.usage(shared + ".two.test"), 4u);
}

TEST(IdbOrigins, SavesAreNotRepeatedAtOnce) {
    TempDir dir;
    // The directory cannot be made: a file has its name
    dir.write("taken", "x");
    IdbOrigin origin((dir.path / "taken" / "db").string());
    const Caller run = clientOf(origin);
    const uint64_t connection = create(run);
    EXPECT_TRUE(origin.saveDue(false));
    EXPECT_FALSE(origin.save());
    EXPECT_TRUE(origin.dirty());
    EXPECT_FALSE(origin.saveDue(false));
    EXPECT_TRUE(origin.saveDue(true));
    // The first pause is a second, the next one longer
    std::this_thread::sleep_for(std::chrono::milliseconds(1050));
    EXPECT_TRUE(origin.saveDue(false));
    EXPECT_FALSE(origin.save());
    std::this_thread::sleep_for(std::chrono::milliseconds(1050));
    EXPECT_FALSE(origin.saveDue(false));

    // One that worked is followed by a pause too
    fs::remove(dir.path / "taken");
    EXPECT_TRUE(origin.save());
    EXPECT_FALSE(origin.dirty());
    const uint64_t tx = started(run, connection, 1);
    ASSERT_EQ(put(run, tx, "k", "v"), IdbPut::Stored);
    ASSERT_TRUE(ask(run, IdbOp::Commit, tx).ok);
    EXPECT_FALSE(origin.saveDue(false));
    EXPECT_TRUE(origin.saveDue(true));
}

// ---------------------------------------------------------------------------
// The broker
// ---------------------------------------------------------------------------

struct Browser {
    FrameRegistry frames;
    std::unique_ptr<IdbBroker> broker = std::make_unique<IdbBroker>(frames);
    int nextTab = 1;

    struct Page {
        FrameToken token;
        std::shared_ptr<IdbHost> host;
        std::shared_ptr<int> woken = std::make_shared<int>(0);
        Caller run;
    };

    Page open(const std::string& url, bool opaque = false) {
        Page page;
        const int tab = nextTab++;
        page.token = frames.commit(FrameRecord::forDocument(tab, tab, url, opaque, url));
        page.host = broker->hostOf(page.token);
        page.host->setWake([woken = page.woken] { ++*woken; });
        page.run = [host = page.host.get()](const IdbCall& call) { return host->call(call); };
        return page;
    }
};

double countDatabases(const Caller& run) { return static_cast<double>(ask(run, IdbOp::Databases).texts.size()); }

TEST(IdbBroker, WhoseDatabasesTheRecordSays) {
    Browser browser;
    auto page = browser.open("https://a.test/x"), same = browser.open("https://A.test:443/y");
    auto other = browser.open("https://b.test/"), port = browser.open("https://a.test:444/");
    auto file = browser.open("file:///home/a.html"), nextFile = browser.open("file:///home/b.html");
    create(page.run);
    create(file.run, "f");
    EXPECT_EQ(countDatabases(same.run), 1);
    EXPECT_EQ(countDatabases(other.run), 0);
    EXPECT_EQ(countDatabases(port.run), 0);
    EXPECT_EQ(countDatabases(nextFile.run), 0);
    EXPECT_EQ(page.host->use(), StorageUse::Kept);
    // The ids of the page are nothing to the others, of its own origin or not
    const uint64_t connection = join(page.run);
    EXPECT_FALSE(ask(same.run, IdbOp::StoreNames, connection).ok);
    EXPECT_FALSE(ask(other.run, IdbOp::StoreNames, connection).ok);

    // Nobody shares with these: they keep what they store to themselves
    for (auto& alone : {browser.open("https://a.test/", true), browser.open("file:///home/a.html", true), browser.open("about:blank"),
                        browser.open("data:text/html,x")}) {
        EXPECT_EQ(alone.host->use(), StorageUse::Private);
        EXPECT_FALSE(ask(alone.run, IdbOp::Databases).ok);
        EXPECT_EQ(named(alone.run, IdbOp::Enqueue, "db").id, 0u);
    }
}

TEST(IdbBroker, AnUnknownOrRevokedTokenIsRefused) {
    Browser browser;
    for (const uint64_t value : {uint64_t{0}, uint64_t{1}, uint64_t{12345}}) {
        const auto host = browser.broker->hostOf(FrameToken::fromValue(value));
        ASSERT_TRUE(host);
        EXPECT_EQ(host->use(), StorageUse::Denied);
        EXPECT_FALSE(ask([&](const IdbCall& c) { return host->call(c); }, IdbOp::Databases).ok);
    }
    auto page = browser.open("https://a.test/"), other = browser.open("https://a.test/");
    const uint64_t connection = create(page.run);
    const uint64_t tx = started(page.run, connection, 1);
    ASSERT_EQ(put(page.run, tx, "k", "half done"), IdbPut::Stored);
    const uint64_t behind = started(other.run, join(other.run), 0);
    EXPECT_EQ(behind, 0u);
    const uint64_t theirs = join(other.run);
    *other.woken = *page.woken = 0;

    browser.frames.revoke(page.token);
    EXPECT_EQ(page.host->use(), StorageUse::Denied);
    EXPECT_GT(*other.woken, 0);
    EXPECT_EQ(*page.woken, 0);
    // What it wrote is undone, and its connection does not count any more
    EXPECT_EQ(named(other.run, IdbOp::OtherConnections, "db", theirs).number, 1);
    const uint64_t reads = started(other.run, theirs, 0);
    ASSERT_NE(reads, 0u);
    EXPECT_EQ(values(other.run, reads), "");
    // Nothing it says later does anything, or makes it a client again
    EXPECT_EQ(put(page.run, tx, "k", "late"), IdbPut::Failed);
    EXPECT_FALSE(ask(page.run, IdbOp::Commit, tx).ok);
    EXPECT_EQ(named(page.run, IdbOp::Enqueue, "db").id, 0u);
    EXPECT_FALSE(ask(page.run, IdbOp::Databases).ok);
    page.host->setWake([] { ADD_FAILURE(); });
    ask(other.run, IdbOp::Commit, reads);
    EXPECT_EQ(browser.broker->hostOf(page.token)->use(), StorageUse::Denied);
    page.host.reset();
}

TEST(IdbBroker, AHostThatGoesOrIsLeftClosesWhatItHas) {
    Browser browser;
    auto other = browser.open("https://a.test/");
    create(other.run);
    for (const bool goes : {true, false}) {
        auto page = browser.open("https://a.test/");
        ASSERT_NE(join(page.run), 0u);
        EXPECT_EQ(named(other.run, IdbOp::OtherConnections, "db").number, 2);
        if (goes) page.host.reset();
        else page.host->setWake(nullptr);
        EXPECT_EQ(named(other.run, IdbOp::OtherConnections, "db").number, 1);
        if (!goes) { EXPECT_EQ(countDatabases(page.run), 1); }   // the document may begin again
    }
}

TEST(IdbBroker, AWakeThatClosesAnotherDocument) {
    Browser browser;
    auto page = browser.open("https://a.test/"), waker = browser.open("https://a.test/"), last = browser.open("https://a.test/");
    const uint64_t connection = create(page.run);
    ASSERT_NE(join(waker.run), 0u);
    ASSERT_NE(join(last.run), 0u);
    const uint64_t tx = started(page.run, connection, 1);
    waker.host->setWake([&] {
        browser.frames.revoke(last.token);
        browser.frames.revoke(page.token);
        browser.frames.revoke(waker.token);
    });
    *last.woken = 0;
    EXPECT_TRUE(ask(page.run, IdbOp::Commit, tx).ok);
    EXPECT_EQ(*last.woken, 0);
    for (const auto& gone : {page, waker, last}) EXPECT_EQ(gone.host->use(), StorageUse::Denied);
    auto next = browser.open("https://a.test/");
    EXPECT_EQ(named(next.run, IdbOp::OtherConnections, "db").number, 0);
}

TEST(IdbBroker, AHostMayOutliveTheBroker) {
    Browser browser;
    auto page = browser.open("https://a.test/");
    create(page.run);
    browser.broker.reset();
    EXPECT_EQ(page.host->use(), StorageUse::Denied);
    EXPECT_FALSE(ask(page.run, IdbOp::Databases).ok);
    page.host->setWake(nullptr);
    browser.frames.revoke(page.token);   // (nobody listens any more)
}

TEST(IdbBroker, ClearingWhileAPageWrites) {
    TempDir dir;
    Browser browser;
    browser.broker->setDirectory(dir.path.string());
    auto page = browser.open(kKey + "/x"), waits = browser.open(kKey + "/y"), other = browser.open("https://b.test/");
    const uint64_t connection = create(page.run);
    create(other.run);
    uint64_t tx = started(page.run, connection, 1);
    ASSERT_EQ(put(page.run, tx, "k", "v"), IdbPut::Stored);
    ASSERT_TRUE(ask(page.run, IdbOp::Commit, tx).ok);
    browser.broker->flush(true);
    EXPECT_EQ(dir.files().size(), 2u);
    EXPECT_EQ(browser.broker->usage(kKey), 2u);

    tx = started(page.run, connection, 1);
    ASSERT_EQ(put(page.run, tx, "l", "w"), IdbPut::Stored);
    const uint64_t ticket = named(waits.run, IdbOp::Enqueue, "db").id;
    *page.woken = *waits.woken = *other.woken = 0;
    browser.broker->clear(kKey);
    EXPECT_EQ(dir.files().size(), 1u);
    EXPECT_EQ(browser.broker->usage(kKey), 0u);
    EXPECT_GT(*page.woken, 0);
    EXPECT_GT(*waits.woken, 0);
    EXPECT_EQ(*other.woken, 0);
    EXPECT_EQ(countDatabases(other.run), 1);

    // The page hears of its connection once; the transaction is over, and not kept
    EXPECT_EQ(put(page.run, tx, "m", "x"), IdbPut::Failed);
    EXPECT_FALSE(ask(page.run, IdbOp::Commit, tx).ok);
    EXPECT_FALSE(ask(page.run, IdbOp::StoreNames, connection).ok);
    const std::vector<IdbNotice> notices = ask(page.run, IdbOp::TakeNotices).notices;
    ASSERT_EQ(notices.size(), 1u);
    EXPECT_TRUE(notices[0].closed);
    EXPECT_EQ(notices[0].connection, connection);
    EXPECT_TRUE(ask(page.run, IdbOp::TakeNotices).notices.empty());
    // Who waits in the queue is not held up by it, and finds nothing
    EXPECT_TRUE(ask(waits.run, IdbOp::IsFront, ticket).ok);
    EXPECT_EQ(named(waits.run, IdbOp::PendingNotices, "db").number, 0);
    EXPECT_EQ(named(waits.run, IdbOp::Version, "db").number, 0);
    ask(waits.run, IdbOp::Dequeue, ticket);
    EXPECT_EQ(countDatabases(waits.run), 0);

    browser.broker->flush(true);
    EXPECT_EQ(dir.files().size(), 1u);
    // And both begin again
    EXPECT_NE(create(page.run), 0u);
    browser.broker->flush(true);
    EXPECT_EQ(dir.files().size(), 2u);
}

}  // namespace
