// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * webcore_indexeddb_tests.cpp - indexedDB (scripting/indexeddb_*.cpp): the
 * store without script (records and indexes in order, cursor steps,
 * uniqueness, undo of aborted transactions, which transactions may run
 * together, the open queue, the file), and from script the Indexed
 * Database API: key order and key ranges, key paths and the key generator,
 * transactions and aborts, cursors, indexes, versions and upgrades, stored
 * values, two pages of one origin, a page that goes away, and databases
 * kept on disk between pages.
 */

#include <gtest/gtest.h>

#include "page_services_for_tests.hpp"

#include "browser/dom.hpp"
#include "html/html_parser.hpp"
#include "scripting/indexeddb_store.hpp"
#include "scripting/script_context.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// Viewport size the layout engine reads (zepra_browser.cpp defines these)
int g_width = 1280;
int g_height = 800;

using namespace Zepra::WebCore;

namespace {

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// The store, without script. Keys are plain text here: any text orders.
// ---------------------------------------------------------------------------

using IndexKeys = std::vector<std::pair<std::string, std::string>>;

IdbRange rangeOf(const std::string& lower, const std::string& upper, bool lowerOpen = false, bool upperOpen = false) {
    IdbRange range;
    range.lower = lower;
    range.upper = upper;
    range.lowerOpen = lowerOpen;
    range.upperOpen = upperOpen;
    return range;
}

/// "key>primaryKey" of what a cursor step finds, "none" at the end
std::string step(const IdbOrigin& o, uint64_t client, uint64_t tx, const std::string& index, IdbDirection direction,
                 const std::string& positionKey = "", const std::string& positionPrimary = "", const std::string& targetKey = "",
                 const std::string& targetPrimary = "", const IdbRange& range = IdbRange()) {
    auto found = o.seek(client, tx, "s", index, range, direction, positionKey, positionPrimary, targetKey, targetPrimary, true);
    return found ? found->key + ">" + found->primaryKey : "none";
}

std::string joined(const std::optional<std::vector<std::string>>& list) {
    if (!list) return "<none>";
    std::string out;
    for (const std::string& item : *list) out += (out.empty() ? "" : ",") + item;
    return out;
}

/// A database "db" at version 1 with a store "s" (indexes "g" and unique
/// "u") holding k1 (g a, u x), k2 (g b, u y) and k3 (g a, u z); returns the connection
uint64_t makeDatabase(IdbOrigin& o, uint64_t client) {
    const uint64_t connection = o.connect(client, "db");
    const uint64_t up = o.begin(client, connection, IdbMode::VersionChange, {});
    EXPECT_TRUE(o.canStart(client, up));
    EXPECT_TRUE(o.setVersion(client, up, 1));
    EXPECT_TRUE(o.createStore(client, up, "s", "null", false));
    EXPECT_TRUE(o.createStore(client, up, "t", "null", true));
    EXPECT_TRUE(o.createIndex(client, up, "s", "g", "\"g\"", false, false));
    EXPECT_TRUE(o.createIndex(client, up, "s", "u", "\"u\"", true, false));
    EXPECT_EQ(o.put(client, up, "s", "k1", "v1", false, IndexKeys{{"g", "a"}, {"u", "x"}}), IdbPut::Stored);
    EXPECT_EQ(o.put(client, up, "s", "k2", "v2", false, IndexKeys{{"g", "b"}, {"u", "y"}}), IdbPut::Stored);
    EXPECT_EQ(o.put(client, up, "s", "k3", "v3", false, IndexKeys{{"g", "a"}, {"u", "z"}}), IdbPut::Stored);
    o.commit(client, up);
    return connection;
}

TEST(IdbStore, RecordsIndexesAndCursorSteps) {
    IdbOrigin o;
    const uint64_t c = o.addClient({});
    EXPECT_EQ(o.version("db"), 0);
    const uint64_t connection = makeDatabase(o, c);
    EXPECT_EQ(o.version("db"), 1);
    ASSERT_EQ(o.databases().size(), 1u);
    EXPECT_EQ(o.databases()[0].first, "db");
    EXPECT_EQ(joined(o.storeNames(connection)), "s,t");
    EXPECT_EQ(joined(o.indexNames(connection, "s")), "g,u");
    ASSERT_TRUE(o.indexInfo(connection, "s", "u").has_value());
    EXPECT_TRUE(o.indexInfo(connection, "s", "u")->unique);
    EXPECT_FALSE(o.storeInfo(connection, "nope").has_value());
    EXPECT_TRUE(o.storeInfo(connection, "t")->autoIncrement);

    const uint64_t rw = o.begin(c, connection, IdbMode::ReadWrite, {"s"});
    ASSERT_TRUE(o.canStart(c, rw));
    // Another record may not take a unique index's key; add() does not replace
    EXPECT_EQ(o.put(c, rw, "s", "k4", "v4", false, IndexKeys{{"u", "x"}}), IdbPut::NotUnique);
    EXPECT_EQ(o.put(c, rw, "s", "k1", "other", true, IndexKeys{}), IdbPut::KeyExists);
    // The record that holds the key may keep it
    EXPECT_EQ(o.put(c, rw, "s", "k1", "v1b", false, IndexKeys{{"g", "a"}, {"u", "x"}}), IdbPut::Stored);
    // Not in the transaction's scope
    EXPECT_EQ(o.put(c, rw, "t", "k", "v", false, IndexKeys{}), IdbPut::Failed);
    o.commit(c, rw);

    const uint64_t ro = o.begin(c, connection, IdbMode::ReadOnly, {"s"});
    ASSERT_TRUE(o.canStart(c, ro));
    EXPECT_EQ(o.put(c, ro, "s", "k9", "v", false, IndexKeys{}), IdbPut::Failed);

    // The store in key order, both ways
    EXPECT_EQ(step(o, c, ro, "", IdbDirection::Next), "k1>k1");
    EXPECT_EQ(step(o, c, ro, "", IdbDirection::Next, "k1"), "k2>k2");
    EXPECT_EQ(step(o, c, ro, "", IdbDirection::Next, "k3"), "none");
    EXPECT_EQ(step(o, c, ro, "", IdbDirection::Prev), "k3>k3");
    EXPECT_EQ(step(o, c, ro, "", IdbDirection::Prev, "k3"), "k2>k2");
    EXPECT_EQ(step(o, c, ro, "", IdbDirection::Prev, "k1"), "none");
    // continue(key): at or past the key
    EXPECT_EQ(step(o, c, ro, "", IdbDirection::Next, "k1", "", "k3"), "k3>k3");
    EXPECT_EQ(step(o, c, ro, "", IdbDirection::Prev, "k3", "", "k1"), "k1>k1");
    // Ranges: (k1, k3], [k1, k3)
    EXPECT_EQ(step(o, c, ro, "", IdbDirection::Next, "", "", "", "", rangeOf("k1", "k3", true, false)), "k2>k2");
    EXPECT_EQ(step(o, c, ro, "", IdbDirection::Prev, "", "", "", "", rangeOf("k1", "k3", false, true)), "k2>k2");
    EXPECT_EQ(step(o, c, ro, "", IdbDirection::Next, "", "", "", "", rangeOf("k4", "")), "none");

    // The index by (index key, store key): a>k1, a>k3, b>k2
    EXPECT_EQ(step(o, c, ro, "g", IdbDirection::Next), "a>k1");
    EXPECT_EQ(step(o, c, ro, "g", IdbDirection::Next, "a", "k1"), "a>k3");
    EXPECT_EQ(step(o, c, ro, "g", IdbDirection::Next, "a", "k3"), "b>k2");
    EXPECT_EQ(step(o, c, ro, "g", IdbDirection::Next, "b", "k2"), "none");
    EXPECT_EQ(step(o, c, ro, "g", IdbDirection::NextUnique, "a", "k1"), "b>k2");
    EXPECT_EQ(step(o, c, ro, "g", IdbDirection::Prev), "b>k2");
    EXPECT_EQ(step(o, c, ro, "g", IdbDirection::Prev, "b", "k2"), "a>k3");
    EXPECT_EQ(step(o, c, ro, "g", IdbDirection::Prev, "a", "k3"), "a>k1");
    EXPECT_EQ(step(o, c, ro, "g", IdbDirection::Prev, "a", "k1"), "none");
    // prevunique: the first record of each key
    EXPECT_EQ(step(o, c, ro, "g", IdbDirection::PrevUnique, "b", "k2"), "a>k1");
    EXPECT_EQ(step(o, c, ro, "g", IdbDirection::PrevUnique, "a", "k1"), "none");
    // continuePrimaryKey(a, k2): at or past (a, k2) going on, at or before it going back
    EXPECT_EQ(step(o, c, ro, "g", IdbDirection::Next, "a", "k1", "a", "k2"), "a>k3");
    EXPECT_EQ(step(o, c, ro, "g", IdbDirection::Prev, "b", "k2", "a", "k2"), "a>k1");
    EXPECT_EQ(step(o, c, ro, "g", IdbDirection::Next, "", "", "", "", rangeOf("b", "b")), "b>k2");
    EXPECT_EQ(step(o, c, ro, "nope", IdbDirection::Next), "none");

    EXPECT_EQ(joined(o.getAll(c, ro, "s", "", IdbRange(), 0, false)), "v1b,v2,v3");
    EXPECT_EQ(joined(o.getAll(c, ro, "s", "", rangeOf("k2", ""), 1, true)), "k2");
    EXPECT_EQ(joined(o.getAll(c, ro, "s", "g", rangeOf("a", "a"), 0, false)), "v1b,v3");
    EXPECT_EQ(joined(o.getAll(c, ro, "s", "g", IdbRange(), 0, true)), "k1,k3,k2");
    EXPECT_EQ(joined(o.getAll(c, ro, "s", "u", rangeOf("x", "z", true, true), 0, true)), "k2");
    EXPECT_EQ(o.count(c, ro, "s", "", IdbRange()), 3u);
    EXPECT_EQ(o.count(c, ro, "s", "", rangeOf("k2", "")), 2u);
    EXPECT_EQ(o.count(c, ro, "s", "g", rangeOf("a", "a")), 2u);
    EXPECT_FALSE(o.getAll(c, ro, "t", "", IdbRange(), 0, false).has_value());
    // Another client's transaction is not this client's
    const uint64_t stranger = o.addClient({});
    EXPECT_FALSE(o.getAll(stranger, ro, "s", "", IdbRange(), 0, false).has_value());
    o.commit(c, ro);
}

TEST(IdbStore, AbortUndoesEverything) {
    IdbOrigin o;
    const uint64_t c = o.addClient({});
    const uint64_t connection = makeDatabase(o, c);
    const size_t bytes = o.usedBytes();
    EXPECT_EQ(bytes, 3u * 4u);  // three keys and three values of two bytes each

    uint64_t tx = o.begin(c, connection, IdbMode::ReadWrite, {"s", "t"});
    ASSERT_TRUE(o.canStart(c, tx));
    EXPECT_EQ(o.put(c, tx, "s", "k4", "v4", false, IndexKeys{{"g", "c"}}), IdbPut::Stored);
    EXPECT_EQ(o.put(c, tx, "s", "k1", "changed", false, IndexKeys{{"g", "z"}, {"u", "q"}}), IdbPut::Stored);
    EXPECT_TRUE(o.remove(c, tx, "s", rangeOf("k2", "k2")));
    EXPECT_EQ(o.generator(c, tx, "t"), 1);
    o.setGenerator(c, tx, "t", 7);
    EXPECT_EQ(o.generator(c, tx, "t"), 7);
    EXPECT_EQ(joined(o.getAll(c, tx, "s", "g", IdbRange(), 0, true)), "k3,k4,k1");
    EXPECT_TRUE(o.clear(c, tx, "s"));
    EXPECT_EQ(o.count(c, tx, "s", "g", IdbRange()), 0u);
    EXPECT_EQ(o.put(c, tx, "s", "k9", "v9", false, IndexKeys{{"g", "a"}}), IdbPut::Stored);
    EXPECT_TRUE(o.hasUncommittedChanges());
    o.abort(c, tx);
    EXPECT_FALSE(o.hasUncommittedChanges());
    EXPECT_EQ(o.usedBytes(), bytes);

    tx = o.begin(c, connection, IdbMode::ReadOnly, {"s", "t"});
    ASSERT_TRUE(o.canStart(c, tx));
    EXPECT_EQ(joined(o.getAll(c, tx, "s", "", IdbRange(), 0, false)), "v1,v2,v3");
    EXPECT_EQ(joined(o.getAll(c, tx, "s", "g", IdbRange(), 0, true)), "k1,k3,k2");
    EXPECT_EQ(joined(o.getAll(c, tx, "s", "u", IdbRange(), 0, true)), "k1,k2,k3");
    EXPECT_EQ(o.generator(c, tx, "t"), 1);
    o.commit(c, tx);

    // A version change that aborts: version, stores, indexes and records come back
    const uint64_t up = o.begin(c, connection, IdbMode::VersionChange, {});
    ASSERT_TRUE(o.canStart(c, up));
    EXPECT_TRUE(o.setVersion(c, up, 2));
    EXPECT_TRUE(o.deleteIndex(c, up, "s", "g"));
    EXPECT_TRUE(o.renameStore(c, up, "t", "renamed"));
    EXPECT_TRUE(o.deleteStore(c, up, "s"));
    EXPECT_TRUE(o.createStore(c, up, "new", "null", false));
    EXPECT_EQ(joined(o.storeNames(connection)), "new,renamed");
    EXPECT_EQ(o.version("db"), 2);
    o.abort(c, up);
    EXPECT_EQ(o.version("db"), 1);
    EXPECT_EQ(joined(o.storeNames(connection)), "s,t");
    EXPECT_EQ(joined(o.indexNames(connection, "s")), "g,u");
    EXPECT_EQ(o.usedBytes(), bytes);
    tx = o.begin(c, connection, IdbMode::ReadOnly, {"s"});
    ASSERT_TRUE(o.canStart(c, tx));
    EXPECT_EQ(joined(o.getAll(c, tx, "s", "g", IdbRange(), 0, true)), "k1,k3,k2");
    o.commit(c, tx);
}

TEST(IdbStore, SchemaChangesAndIndexFilling) {
    IdbOrigin o;
    const uint64_t c = o.addClient({});
    const uint64_t connection = makeDatabase(o, c);
    // Schema changes need a versionchange transaction
    const uint64_t rw = o.begin(c, connection, IdbMode::ReadWrite, {"s"});
    ASSERT_TRUE(o.canStart(c, rw));
    EXPECT_FALSE(o.createStore(c, rw, "x", "null", false));
    EXPECT_FALSE(o.createIndex(c, rw, "s", "x", "\"x\"", false, false));
    EXPECT_FALSE(o.setVersion(c, rw, 9));
    o.commit(c, rw);

    const uint64_t up = o.begin(c, connection, IdbMode::VersionChange, {});
    ASSERT_TRUE(o.canStart(c, up));
    EXPECT_TRUE(o.setVersion(c, up, 2));
    // An index made over the records the store has
    EXPECT_TRUE(o.createIndex(c, up, "s", "late", "\"late\"", true, false));
    EXPECT_FALSE(o.createIndex(c, up, "s", "late", "\"late\"", true, false));
    EXPECT_EQ(o.addIndexKey(c, up, "s", "late", "m", "k1"), IdbPut::Stored);
    EXPECT_EQ(o.addIndexKey(c, up, "s", "late", "m", "k1"), IdbPut::Stored);
    EXPECT_EQ(o.addIndexKey(c, up, "s", "late", "m", "k2"), IdbPut::NotUnique);
    EXPECT_EQ(o.addIndexKey(c, up, "s", "late", "n", "k2"), IdbPut::Stored);
    EXPECT_EQ(o.addIndexKey(c, up, "s", "late", "n", "missing"), IdbPut::Failed);
    EXPECT_EQ(joined(o.getAll(c, up, "s", "late", IdbRange(), 0, true)), "k1,k2");
    // A record that goes takes its index keys with it
    EXPECT_TRUE(o.remove(c, up, "s", rangeOf("k1", "k1")));
    EXPECT_EQ(joined(o.getAll(c, up, "s", "late", IdbRange(), 0, true)), "k2");
    EXPECT_EQ(joined(o.getAll(c, up, "s", "g", IdbRange(), 0, true)), "k3,k2");
    EXPECT_TRUE(o.renameIndex(c, up, "s", "late", "later"));
    EXPECT_FALSE(o.renameIndex(c, up, "s", "g", "u"));
    EXPECT_TRUE(o.deleteIndex(c, up, "s", "u"));
    EXPECT_TRUE(o.renameStore(c, up, "s", "store"));
    EXPECT_FALSE(o.renameStore(c, up, "store", "t"));
    o.commit(c, up);
    EXPECT_EQ(o.version("db"), 2);
    EXPECT_EQ(joined(o.storeNames(connection)), "store,t");
    EXPECT_EQ(joined(o.indexNames(connection, "store")), "g,later");
    EXPECT_TRUE(o.dirty());
}

TEST(IdbStore, TransactionsThatShareAStoreWait) {
    IdbOrigin o;
    int woken1 = 0, woken2 = 0;
    const uint64_t c1 = o.addClient([&] { ++woken1; });
    const uint64_t c2 = o.addClient([&] { ++woken2; });
    const uint64_t conn1 = makeDatabase(o, c1);
    const uint64_t conn2 = o.connect(c2, "db");
    woken1 = woken2 = 0;

    const uint64_t write1 = o.begin(c1, conn1, IdbMode::ReadWrite, {"s"});
    const uint64_t write2 = o.begin(c2, conn2, IdbMode::ReadWrite, {"s", "t"});
    const uint64_t read3 = o.begin(c1, conn1, IdbMode::ReadOnly, {"t"});
    const uint64_t read4 = o.begin(c2, conn2, IdbMode::ReadOnly, {"s"});
    const uint64_t read5 = o.begin(c1, conn1, IdbMode::ReadOnly, {"t"});
    // Asked out of order: what was made earlier still goes first
    EXPECT_FALSE(o.canStart(c2, read4));
    EXPECT_FALSE(o.canStart(c1, read3));
    EXPECT_FALSE(o.canStart(c2, write2));
    EXPECT_TRUE(o.canStart(c1, write1));
    EXPECT_FALSE(o.canStart(c2, write2));
    // A transaction is its client's alone
    EXPECT_FALSE(o.canStart(c2, write1));

    o.commit(c1, write1);
    EXPECT_EQ(woken2, 1);
    EXPECT_EQ(woken1, 0);
    EXPECT_TRUE(o.canStart(c2, write2));
    EXPECT_FALSE(o.canStart(c1, read3));
    EXPECT_FALSE(o.canStart(c2, read4));
    o.abort(c2, write2);
    EXPECT_EQ(woken1, 1);
    // Readers of one store run together
    EXPECT_TRUE(o.canStart(c1, read3));
    EXPECT_TRUE(o.canStart(c1, read5));
    EXPECT_TRUE(o.canStart(c2, read4));
    // A writer made after them waits for them
    const uint64_t write6 = o.begin(c2, conn2, IdbMode::ReadWrite, {"t"});
    EXPECT_FALSE(o.canStart(c2, write6));
    o.commit(c1, read3);
    EXPECT_FALSE(o.canStart(c2, write6));
    o.commit(c1, read5);
    EXPECT_TRUE(o.canStart(c2, write6));
}

TEST(IdbStore, OpenQueueConnectionsAndNotices) {
    IdbOrigin o;
    int woken1 = 0, woken2 = 0;
    const uint64_t c1 = o.addClient([&] { ++woken1; });
    const uint64_t c2 = o.addClient([&] { ++woken2; });
    const uint64_t first = o.enqueue(c1, "db");
    const uint64_t second = o.enqueue(c2, "db");
    const uint64_t elsewhere = o.enqueue(c2, "other");
    EXPECT_TRUE(o.isFront(first));
    EXPECT_FALSE(o.isFront(second));
    EXPECT_TRUE(o.isFront(elsewhere));
    o.dequeue(c2, first);  // not c2's
    EXPECT_TRUE(o.isFront(first));
    o.dequeue(c1, first);
    EXPECT_TRUE(o.isFront(second));
    EXPECT_EQ(woken2, 1);
    o.dequeue(c2, second);
    o.dequeue(c2, elsewhere);
    // A database nobody made anything of does not exist
    EXPECT_TRUE(o.databases().empty());

    const uint64_t conn1 = o.connect(c1, "db");
    const uint64_t conn2 = o.connect(c2, "db");
    const uint64_t conn3 = o.connect(c2, "db");
    o.setClosing(c2, conn3);
    EXPECT_EQ(o.otherConnections("db", conn1), 2u);
    EXPECT_EQ(o.otherConnections("db", 0), 3u);
    woken1 = woken2 = 0;
    // The closing connection gets no versionchange
    EXPECT_EQ(o.notify(c1, "db", conn1, 1, 2), 1u);
    EXPECT_EQ(woken2, 1);
    EXPECT_EQ(o.pendingNotices("db"), 1u);
    EXPECT_TRUE(o.takeNotices(c1).empty());
    const std::vector<IdbNotice> notices = o.takeNotices(c2);
    ASSERT_EQ(notices.size(), 1u);
    EXPECT_EQ(notices[0].connection, conn2);
    EXPECT_FALSE(notices[0].closed);
    EXPECT_EQ(notices[0].oldVersion, 1);
    EXPECT_EQ(notices[0].newVersion, 2);
    // Taken once, and pending until its event has run
    EXPECT_TRUE(o.takeNotices(c2).empty());
    o.noticesDone(c1);  // not c1's
    EXPECT_EQ(o.pendingNotices("db"), 1u);
    EXPECT_EQ(woken1, 0);
    o.noticesDone(c2);
    EXPECT_EQ(o.pendingNotices("db"), 0u);
    // Whoever asked hears that the events were delivered
    EXPECT_EQ(woken1, 1);
    o.noticesDone(c2);
    EXPECT_EQ(woken1, 1);

    EXPECT_FALSE(o.deleteDatabase(c1, "db"));
    o.close(c1, conn2);  // not c1's
    EXPECT_EQ(o.otherConnections("db", conn1), 2u);
    o.close(c2, conn2);
    o.close(c2, conn3);
    EXPECT_EQ(o.otherConnections("db", conn1), 0u);
    EXPECT_EQ(woken1, 3);
    o.close(c1, conn1);
    EXPECT_TRUE(o.deleteDatabase(c1, "db"));
    EXPECT_TRUE(o.deleteDatabase(c1, "never made"));
}

TEST(IdbStore, AClientThatLeaves) {
    IdbOrigin o;
    int woken2 = 0;
    const uint64_t c1 = o.addClient({});
    const uint64_t c2 = o.addClient([&] { ++woken2; });
    const uint64_t conn1 = makeDatabase(o, c1);
    const uint64_t conn2 = o.connect(c2, "db");
    const uint64_t writing = o.begin(c1, conn1, IdbMode::ReadWrite, {"s"});
    ASSERT_TRUE(o.canStart(c1, writing));
    EXPECT_EQ(o.put(c1, writing, "s", "k1", "half done", false, IndexKeys{}), IdbPut::Stored);
    const uint64_t reading = o.begin(c2, conn2, IdbMode::ReadOnly, {"s"});
    EXPECT_FALSE(o.canStart(c2, reading));
    const uint64_t ticket = o.enqueue(c1, "db");
    EXPECT_TRUE(o.isFront(ticket));
    woken2 = 0;

    o.removeClient(c1);
    EXPECT_GT(woken2, 0);
    EXPECT_FALSE(o.isFront(ticket));
    EXPECT_EQ(o.otherConnections("db", conn2), 0u);
    ASSERT_TRUE(o.canStart(c2, reading));
    EXPECT_EQ(joined(o.getAll(c2, reading, "s", "", IdbRange(), 0, false)), "v1,v2,v3");
    EXPECT_EQ(joined(o.getAll(c2, reading, "s", "u", IdbRange(), 0, true)), "k1,k2,k3");
    // Nothing of the client is left to use
    EXPECT_EQ(o.connect(c1, "db"), 0u);
    EXPECT_EQ(o.begin(c1, conn1, IdbMode::ReadOnly, {"s"}), 0u);
}

TEST(IdbStore, Quota) {
    IdbOrigin o;
    const uint64_t c = o.addClient({});
    const uint64_t connection = makeDatabase(o, c);
    o.setQuota(o.usedBytes() + 10);
    const uint64_t tx = o.begin(c, connection, IdbMode::ReadWrite, {"s"});
    ASSERT_TRUE(o.canStart(c, tx));
    EXPECT_EQ(o.put(c, tx, "s", "k4", "12345678", false, IndexKeys{}), IdbPut::Stored);
    EXPECT_EQ(o.put(c, tx, "s", "k5", "1", false, IndexKeys{}), IdbPut::QuotaExceeded);
    // A record may always shrink
    EXPECT_EQ(o.put(c, tx, "s", "k4", "1", false, IndexKeys{}), IdbPut::Stored);
    EXPECT_EQ(o.put(c, tx, "s", "k5", "1", false, IndexKeys{}), IdbPut::Stored);
    o.commit(c, tx);
}

TEST(IdbStore, TheFileRoundTrips) {
    IdbOrigin o;
    const uint64_t c = o.addClient({});
    const uint64_t connection = makeDatabase(o, c);
    const uint64_t tx = o.begin(c, connection, IdbMode::ReadWrite, {"s", "t"});
    ASSERT_TRUE(o.canStart(c, tx));
    // Any byte may be in a key or a value
    const std::string odd = std::string("a\0b:12:\n\xff", 9);
    EXPECT_EQ(o.put(c, tx, "s", odd, odd + odd, false, IndexKeys{{"g", odd}}), IdbPut::Stored);
    EXPECT_EQ(o.put(c, tx, "t", "1", "", false, IndexKeys{}), IdbPut::Stored);
    o.setGenerator(c, tx, "t", 9007199254740992.0);
    o.commit(c, tx);
    // A database that is only being opened is not written
    const uint64_t pending = o.connect(c, "being made");
    const std::string bytes = o.serialize();
    EXPECT_EQ(bytes.find("being made"), std::string::npos);

    IdbOrigin copy;
    ASSERT_TRUE(copy.deserialize(bytes));
    EXPECT_EQ(copy.serialize(), bytes);
    EXPECT_EQ(copy.usedBytes(), o.usedBytes());
    const uint64_t c2 = copy.addClient({});
    const uint64_t conn2 = copy.connect(c2, "db");
    EXPECT_EQ(copy.version("db"), 1);
    EXPECT_EQ(joined(copy.storeNames(conn2)), "s,t");
    ASSERT_TRUE(copy.indexInfo(conn2, "s", "u").has_value());
    EXPECT_TRUE(copy.indexInfo(conn2, "s", "u")->unique);
    EXPECT_EQ(copy.indexInfo(conn2, "s", "g")->keyPath, "\"g\"");
    const uint64_t read = copy.begin(c2, conn2, IdbMode::ReadWrite, {"s", "t"});
    ASSERT_TRUE(copy.canStart(c2, read));
    EXPECT_EQ(copy.generator(c2, read, "t"), 9007199254740992.0);
    EXPECT_EQ(joined(copy.getAll(c2, read, "s", "g", rangeOf("a", "a"), 0, true)), "k1,k3");
    auto found = copy.seek(c2, read, "s", "g", rangeOf(odd, odd), IdbDirection::Next, "", "", "", "", true);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->primaryKey, odd);
    EXPECT_EQ(found->value, odd + odd);
    // The indexes hold after the round trip: the unique one still refuses
    EXPECT_EQ(copy.put(c2, read, "s", "k7", "v", false, IndexKeys{{"u", "x"}}), IdbPut::NotUnique);
    copy.commit(c2, read);

    // What is not this format changes nothing
    EXPECT_FALSE(copy.deserialize("not a database file"));
    EXPECT_FALSE(copy.deserialize(bytes.substr(0, bytes.size() - 3)));
    EXPECT_FALSE(copy.deserialize(bytes + "1:x"));
    EXPECT_EQ(copy.serialize(), bytes);
    o.close(c, pending);
}

// ---------------------------------------------------------------------------
// From script
// ---------------------------------------------------------------------------

// What every test script uses: `log` collects what happened, `done` ends the wait
const char* const kPrelude = R"JS(
var log = [], done = false;
function errorName(f) { try { f(); return 'no error'; } catch (e) { return e.name; } }
function failed(what) {
  return function (e) {
    var error = e && e.target && e.target.error;
    log.push('FAILED ' + what + (error ? ' ' + error.name : ''));
    done = true;
  };
}
// Opens a database; upgrade(db, tx, event) runs in upgradeneeded, then(db) on success
function openDb(name, version, upgrade, then) {
  var req = version === undefined ? indexedDB.open(name) : indexedDB.open(name, version);
  req.onupgradeneeded = function (e) { if (upgrade) upgrade(req.result, req.transaction, e); };
  req.onsuccess = function () { then(req.result); };
  req.onerror = function (e) { e.preventDefault(); log.push('open error ' + req.error.name); done = true; };
  return req;
}
// Calls then(results) with the results of the requests, once the last one has reported
function all(requests, then) {
  var left = requests.length, results = [];
  requests.forEach(function (req, i) {
    req.onsuccess = function () { results[i] = req.result; if (--left === 0) then(results); };
    req.onerror = failed('request ' + i);
  });
}
)JS";

// The browser of the test that runs (IndexedDb::SetUp)
std::unique_ptr<ZepraBrowser::Broker::TestBrowser> g_browser;

/// The browser is closed without a last save and started again (no page may be open)
void restartBrowser(const std::string& directory = "") {
    g_browser = std::make_unique<ZepraBrowser::Broker::TestBrowser>();
    g_browser->indexedDb.setDirectory(directory);
}

struct Page {
    std::unique_ptr<DOMDocument> doc;
    std::unique_ptr<ScriptContext> script;
    std::vector<std::string> console;
    ZepraBrowser::Broker::FrameToken token;

    explicit Page(const std::string& url = "https://example.test/app/index.html") {
        HTMLParser parser;
        doc = parser.parse("<html><head></head><body></body></html>");
        script = std::make_unique<ScriptContext>();
        script->setConsoleHandler([this](const std::string& level, const std::string& message) {
            console.push_back(level + ": " + message);
        });
        token = g_browser->commit(*script, url);
        script->initialize(doc.get());
        script->setPageUrl(url);
        eval(kPrelude);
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

    std::string log() { return eval("log.join('|')"); }

    std::string consoleText() const {
        std::string out;
        for (const std::string& line : console) out += line + "\n";
        return out;
    }
};

/// Runs the event loops of `pages` until `condition` holds in `watched`
bool pumpUntil(const std::vector<Page*>& pages, Page& watched, const std::string& condition, int timeoutMs = 20000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < end) {
        for (Page* page : pages) page->script->processTimers();
        if (watched.is(condition)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

void pumpFor(const std::vector<Page*>& pages, int ms) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        for (Page* page : pages) page->script->processTimers();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

/// Runs a test script in a page and gives its log once it is done
std::string run(Page& page, const char* code) {
    page.eval(code);
    EXPECT_TRUE(pumpUntil({&page}, page, "done === true")) << "the script did not finish; log so far: " << page.log()
                                                           << "\nconsole:\n" << page.consoleText();
    return page.log();
}

class IndexedDb : public ::testing::Test {
protected:
    void SetUp() override { restartBrowser(); }
    void TearDown() override { g_browser.reset(); }
};

TEST_F(IndexedDb, InterfacesAreDefined) {
    Page page;
    EXPECT_EQ(page.eval("[typeof indexedDB, typeof window.indexedDB, indexedDB instanceof IDBFactory, typeof IDBDatabase, typeof IDBTransaction,"
                        " typeof IDBObjectStore, typeof IDBIndex, typeof IDBCursor, typeof IDBCursorWithValue, typeof IDBKeyRange,"
                        " typeof IDBRequest, typeof IDBOpenDBRequest, typeof IDBVersionChangeEvent].join()"),
              "object,object,true,function,function,function,function,function,function,function,function,function,function");
    EXPECT_EQ(page.eval("[typeof indexedDB.open, typeof indexedDB.deleteDatabase, typeof indexedDB.databases, typeof indexedDB.cmp,"
                        " errorName(function () { new IDBDatabase(); }), errorName(function () { IDBRequest.prototype.result; })].join()"),
              "function,function,function,function,TypeError,TypeError");
}

// The order of keys: number < date < string < binary < array, each by value
const char* const kKeyOrder = R"JS(
var keys = [-Infinity, -5, -0.5, 0, 1, 1.5, 1e21, Infinity, new Date(-1), new Date(0), new Date(1e12), '', 'a', 'a\u0001', 'aa', 'b', '\u00e9', '\uffff',
            new Uint8Array([]).buffer, new Uint8Array([0]), new Uint8Array([0, 0]), new Uint8Array([1]),
            [], [0], [0, 0], [1], ['a'], [[]], [[], 1], [[0]]];
var wrong = 0;
for (var i = 0; i < keys.length; i++) {
  for (var j = 0; j < keys.length; j++) {
    var want = i < j ? -1 : i > j ? 1 : 0;
    if (indexedDB.cmp(keys[i], keys[j]) !== want) { wrong++; if (wrong < 4) log.push('cmp ' + i + ' ' + j); }
  }
}
log.push('wrong ' + wrong, indexedDB.cmp(-0, 0));
var bad = [NaN, new Date(NaN), {}, null, undefined, true, [1, [NaN]], /x/];
bad.forEach(function (value) { log.push(errorName(function () { indexedDB.cmp(value, 1); })); });
var cyclic = []; cyclic.push(cyclic);
log.push(errorName(function () { indexedDB.cmp(cyclic, 1); }));
var r = IDBKeyRange.bound(1, 5, true, false);
log.push([r.lower, r.upper, r.lowerOpen, r.upperOpen, r.includes(5), r.includes(1), r.includes(3)].join());
log.push(errorName(function () { IDBKeyRange.bound(5, 1); }), errorName(function () { IDBKeyRange.bound(1, 1, true); }));
log.push(JSON.stringify(IDBKeyRange.only([1, 'x']).lower), String(IDBKeyRange.lowerBound('q').upper), IDBKeyRange.only(new Date(7)).lower.getTime());
log.push(Array.prototype.join.call(new Uint8Array(IDBKeyRange.only(new Uint8Array([7, 255])).lower), '.'));
log.push(errorName(function () { new IDBKeyRange(); }), errorName(function () { indexedDB.open('x', 0); }));
done = true;
)JS";

TEST_F(IndexedDb, KeysCompareAsTheStandardOrdersThem) {
    Page page;
    EXPECT_EQ(run(page, kKeyOrder),
              "wrong 0|0|DataError|DataError|DataError|DataError|DataError|DataError|DataError|DataError|"
              "DataError|1,5,true,false,true,false,true|DataError|DataError|[1,\"x\"]|undefined|7|7.255|"
              "TypeError|TypeError");
}

// In-line keys, key paths with dots and arrays, the key generator
const char* const kKeyPaths = R"JS(
openDb('paths', 1, function (db) {
  db.createObjectStore('inline', { keyPath: 'id' });
  db.createObjectStore('gen', { autoIncrement: true });
  db.createObjectStore('both', { keyPath: 'a.b', autoIncrement: true });
  db.createObjectStore('arr', { keyPath: ['x', 'y.z'] });
  log.push(errorName(function () { db.createObjectStore('bad', { keyPath: 'a b' }); }),
           errorName(function () { db.createObjectStore('bad', { keyPath: '', autoIncrement: true }); }),
           errorName(function () { db.createObjectStore('inline'); }));
}, function (db) {
  var tx = db.transaction(['inline', 'gen', 'both', 'arr'], 'readwrite');
  var inl = tx.objectStore('inline'), gen = tx.objectStore('gen'), both = tx.objectStore('both'), arr = tx.objectStore('arr');
  log.push(inl.keyPath, String(gen.keyPath), gen.autoIncrement, JSON.stringify(arr.keyPath), both.autoIncrement);
  log.push(errorName(function () { inl.put({ id: 1 }, 2); }), errorName(function () { inl.put({ nope: 1 }); }),
           errorName(function () { inl.put({ id: {} }); }), errorName(function () { inl.put({ id: 1, f: function () {} }); }),
           errorName(function () { both.put({ a: 5 }); }), errorName(function () { gen.put(1, {}); }));
  all([inl.put({ id: 'x', v: 1 }), gen.put('a'), gen.put('b'), gen.put('c', 10), gen.put('d'), gen.put('e', 3.7), gen.put('f'),
       both.put({}), both.put({ a: { b: 7 } }), both.put({ q: 1 }), arr.put({ x: 1, y: { z: 'k' } }), inl.put({ id: 'len', v: 'four' })], function (keys) {
    log.push(JSON.stringify(keys));
    all([both.get(1), both.get(8), inl.getKey('x'), arr.get([1, 'k']), gen.getAllKeys()], function (got) {
      log.push(JSON.stringify(got));
      done = true;
    });
  });
});
)JS";

TEST_F(IndexedDb, KeyPathsAndTheKeyGenerator) {
    Page page;
    EXPECT_EQ(run(page, kKeyPaths),
              "SyntaxError|InvalidAccessError|ConstraintError|id|null|true|[\"x\",\"y.z\"]|true|DataError|"
              "DataError|DataError|DataCloneError|DataError|DataError|"
              "[\"x\",1,2,10,11,3.7,12,1,7,8,[1,\"k\"],\"len\"]|"
              "[{\"a\":{\"b\":1}},{\"q\":1,\"a\":{\"b\":8}},\"x\",{\"x\":1,\"y\":{\"z\":\"k\"}},[1,2,3.7,10,11,12]]");
}

// A failed request aborts its transaction; abort() undoes what was done
const char* const kAborts = R"JS(
openDb('aborts', 1, function (db) {
  var s = db.createObjectStore('s', { autoIncrement: true });
  s.createIndex('v', 'v');
  s.put({ v: 1 }); s.put({ v: 2 });
}, function (db) {
  // A failing add() aborts the transaction: nothing of it stays
  var tx = db.transaction('s', 'readwrite'), s = tx.objectStore('s');
  s.put({ v: 3 });
  var bad = s.add({ v: 4 }, 1);
  var later = s.put({ v: 5 });
  bad.onerror = function (e) { log.push('request ' + bad.error.name + ' ' + (e.target === bad) + ' ' + e.bubbles + ' ' + e.cancelable); };
  later.onerror = function () { log.push('later ' + later.error.name); };
  tx.onerror = function (e) { log.push('tx error ' + (e.target === bad ? 'bad' : 'later') + ' ' + (e.currentTarget === tx)); };
  db.onerror = function () { log.push('db error'); };
  db.onabort = function (e) { log.push('db abort ' + (e.target === tx)); };
  tx.oncomplete = failed('complete');
  tx.onabort = function () {
    log.push('abort ' + tx.error.name);
    db.onerror = db.onabort = null;
    // put, delete, overwrite, clear and the key generator are all undone by abort()
    var t2 = db.transaction('s', 'readwrite'), s2 = t2.objectStore('s');
    s2.put({ v: 6 }); s2.delete(1); s2.put({ v: 9 }, 2); s2.clear(); s2.put({ v: 7 });
    var last = s2.put({ v: 8 });
    last.onsuccess = function () {
      var pending = s2.get(1);
      pending.onerror = function () { log.push('pending ' + pending.error.name); };
      t2.abort();
      log.push(errorName(function () { s2.get(1); }), errorName(function () { t2.abort(); }));
    };
    t2.onabort = function () {
      log.push('aborted ' + t2.error);
      var t3 = db.transaction('s', 'readwrite'), s3 = t3.objectStore('s');
      all([s3.getAll(), s3.index('v').getAllKeys(), s3.put({ v: 10 })], function (got) {
        log.push(JSON.stringify(got));
        // A cancelled error event lets the transaction go on
        var kept = s3.add({ v: 11 }, 1);
        kept.onerror = function (e) { e.preventDefault(); e.stopPropagation(); log.push('prevented'); };
        t3.onerror = failed('t3 error');
        t3.onabort = failed('t3 abort');
        t3.oncomplete = function () {
          var count = db.transaction('s').objectStore('s').count();
          count.onsuccess = function () { log.push('count ' + count.result); done = true; };
        };
      });
    };
  };
});
)JS";

TEST_F(IndexedDb, AbortedTransactionsLeaveNoTrace) {
    Page page;
    EXPECT_EQ(run(page, kAborts),
              "request ConstraintError true true true|tx error bad true|db error|later AbortError|"
              "tx error later true|db error|abort ConstraintError|TransactionInactiveError|InvalidStateError|"
              "pending AbortError|aborted null|[[{\"v\":1},{\"v\":2}],[1,2],3]|prevented|count 3");
}

// Transactions on one store run in the order they were made; commit(); a throwing listener
const char* const kTransactions = R"JS(
openDb('order', 1, function (db) { db.createObjectStore('s'); db.createObjectStore('t'); }, function (db) {
  var t1 = db.transaction('s', 'readwrite'), t2 = db.transaction(['s', 't'], 'readwrite'), t3 = db.transaction('s');
  var n = 0;
  function chain(tx, name, left) {
    var q = tx.objectStore('s').put(n++, name + left);
    q.onsuccess = function () { log.push(name); if (left > 1) chain(tx, name, left - 1); };
  }
  chain(t1, 't1', 3); chain(t2, 't2', 2);
  t3.objectStore('s').count().onsuccess = function (e) { log.push('t3 counts ' + e.target.result); };
  log.push(t2.objectStoreNames.join(), t2.mode, t2.db === db, t3.durability, t3.objectStoreNames.contains('s'), db.objectStoreNames.length);
  log.push(errorName(function () { db.transaction('nope'); }), errorName(function () { db.transaction([]); }),
           errorName(function () { db.transaction('s', 'versionchange'); }), errorName(function () { db.transaction('s').objectStore('t'); }),
           errorName(function () { db.transaction('s').objectStore('s').put(1, 1); }));
  t3.oncomplete = function () {
    log.push(errorName(function () { t3.objectStore('s'); }));
    // commit() ends the transaction once its requests are done; a listener that throws aborts
    var t4 = db.transaction('s', 'readwrite');
    t4.objectStore('s').put('c', 'committed');
    t4.commit();
    log.push(errorName(function () { t4.objectStore('s').put(1, 2); }), errorName(function () { t4.commit(); }));
    t4.oncomplete = function () {
      var t5 = db.transaction('s', 'readwrite');
      t5.objectStore('s').put('x', 'thrown').onsuccess = function () { throw new Error('expected by the test'); };
      t5.onabort = function () {
        log.push('t5 ' + t5.error.name);
        var keys = db.transaction('s').objectStore('s').getAllKeys();
        keys.onsuccess = function () { log.push(keys.result.join()); done = true; };
      };
    };
  };
});
)JS";

TEST_F(IndexedDb, TransactionsRunInOrder) {
    Page page;
    EXPECT_EQ(run(page, kTransactions),
              "s,t|readwrite|true|default|true|2|NotFoundError|InvalidAccessError|TypeError|NotFoundError|"
              "ReadOnlyError|t1|t1|t1|t2|t2|t3 counts 5|InvalidStateError|TransactionInactiveError|"
              "InvalidStateError|t5 AbortError|committed,t11,t12,t13,t21,t22");
}

// Promise wrappers: a transaction stays active through the microtasks of its events
const char* const kPromises = R"JS(
function promised(req) {
  return new Promise(function (resolve, reject) {
    req.onsuccess = function () { resolve(req.result); };
    req.onerror = function () { reject(req.error); };
  });
}
openDb('promises', 1, function (db) { db.createObjectStore('s'); }, function (db) {
  var tx = db.transaction('s', 'readwrite'), s = tx.objectStore('s');
  // Each step runs in a microtask after a request's event: the transaction is still active there
  promised(s.put(1, 'a')).then(function () {
    return promised(s.get('a'));
  }).then(function (v) {
    return Promise.resolve().then(function () { return promised(s.put(v + 1, 'b')); });
  }).then(function () {
    return promised(s.get('b'));
  }).then(function (v) {
    log.push('b ' + v);
  }, failed('promise chain'));
  tx.oncomplete = function () {
    log.push('complete');
    // A transaction nothing was asked of commits by itself in a later task
    var idle = db.transaction('s');
    log.push(errorName(function () { idle.objectStore('s'); }));
    idle.onabort = failed('idle');
    idle.oncomplete = function () {
      log.push(errorName(function () { idle.objectStore('s'); }));
      indexedDB.databases().then(function (list) {
        log.push(JSON.stringify(list));
        done = true;
      });
    };
  };
});
)JS";

TEST_F(IndexedDb, TransactionsStayActiveThroughMicrotasks) {
    Page page;
    EXPECT_EQ(run(page, kPromises),
              "b 2|complete|no error|InvalidStateError|[{\"name\":\"promises\",\"version\":1}]");
}

// unique, multiEntry and compound indexes; indexes made and deleted by an upgrade
const char* const kIndexes = R"JS(
openDb('indexes', 1, function (db) {
  var s = db.createObjectStore('p', { keyPath: 'id' });
  var e = s.createIndex('email', 'email', { unique: true });
  log.push([e.unique, e.multiEntry, e.keyPath, e.objectStore === s, e.name].join());
  s.createIndex('tags', 'tags', { multiEntry: true });
  s.createIndex('name', ['last', 'first']);
  log.push(errorName(function () { s.createIndex('x', ['a'], { multiEntry: true }); }), errorName(function () { s.createIndex('email', 'q'); }),
           errorName(function () { s.createIndex('y', 'not valid'); }), s.indexNames.join());
}, function (db) {
  var tx = db.transaction('p', 'readwrite'), s = tx.objectStore('p');
  s.put({ id: 1, email: 'a@x', tags: ['red', 'blue', 'red', {}], last: 'Z', first: 'A' });
  s.put({ id: 2, email: 'b@x', tags: ['blue'], last: 'A', first: 'B' });
  s.put({ id: 3, tags: 'solo', last: 'A', first: 'A' });
  s.put({ id: 4, email: 'c@x', tags: [] });
  tx.oncomplete = function () {
    var s = db.transaction('p').objectStore('p');
    all([s.index('email').get('b@x'), s.index('email').getKey('c@x'), s.index('tags').getAllKeys('blue'), s.index('tags').count(),
         s.index('name').getAllKeys(), s.index('tags').getAll(IDBKeyRange.bound('r', 't')), s.index('email').count(IDBKeyRange.lowerBound('b@x')),
         s.index('email').get('zz'), s.index('tags').getAllKeys(null, 2)], function (got) {
      log.push(got[0].id, got[1], got[2].join(), got[3], got[4].join(), got[5].map(function (v) { return v.id; }).join(), got[6], String(got[7]), got[8].join());
      // A second record may not take a unique index's key; the record that has it may keep it
      var t2 = db.transaction('p', 'readwrite'), s2 = t2.objectStore('p');
      var clash = s2.put({ id: 9, email: 'a@x' });
      clash.onerror = function (ev) { ev.preventDefault(); log.push('clash ' + clash.error.name); };
      s2.put({ id: 1, email: 'a@x', tags: ['green'] });
      t2.oncomplete = function () {
        var s3 = db.transaction('p').objectStore('p');
        all([s3.index('tags').getAllKeys('red'), s3.index('tags').getAllKeys('green'), s3.count()], function (after) {
          log.push(JSON.stringify(after));
          db.close();
          // An index made over the records the store has; a deleted one is gone
          openDb('indexes', 2, function (db2, upgrade) {
            var p = upgrade.objectStore('p');
            p.createIndex('last', 'last');
            p.deleteIndex('tags');
            log.push(errorName(function () { p.index('tags'); }));
          }, function (db2) {
            var keys = db2.transaction('p').objectStore('p').index('last').getAllKeys('A');
            keys.onsuccess = function () {
              log.push('last A ' + keys.result.join());
              db2.close();
              // A unique index the records do not fit aborts the upgrade
              var req = indexedDB.open('indexes', 3);
              req.onupgradeneeded = function () { req.transaction.objectStore('p').createIndex('ulast', 'last', { unique: true }); };
              req.onsuccess = failed('open 3');
              req.onerror = function (ev) {
                ev.preventDefault();
                log.push('open 3 ' + req.error.name);
                openDb('indexes', undefined, null, function (db3) {
                  log.push(db3.version, db3.transaction('p').objectStore('p').indexNames.join());
                  done = true;
                });
              };
            };
          });
        });
      };
    });
  };
});
)JS";

TEST_F(IndexedDb, Indexes) {
    Page page;
    EXPECT_EQ(run(page, kIndexes),
              "true,false,email,true,email|InvalidAccessError|ConstraintError|SyntaxError|email,name,tags|2|4|"
              "1,2|4|3,2,1|1,3|2|undefined|1,2|clash ConstraintError|[[],[1],4]|NotFoundError|last A 2,3|"
              "open 3 AbortError|2|email,last,name");
}

// Every direction, continue(key), advance(), continuePrimaryKey(), update() and delete()
const char* const kCursors = R"JS(
openDb('cursors', 1, function (db) {
  var s = db.createObjectStore('s', { keyPath: 'id' });
  s.createIndex('g', 'g');
  for (var i = 1; i <= 6; i++) s.put({ id: i, g: i % 3 === 0 ? 'c' : i % 2 ? 'a' : 'b' });
}, function (db) {
  // The index holds a: 1, 5; b: 2, 4; c: 3, 6
  function walk(label, source, range, direction, each, then) {
    var out = [], req = source.openCursor(range, direction);
    req.onerror = failed(label);
    req.onsuccess = function () {
      var c = req.result;
      if (!c) { log.push(label + ' ' + out.join(' ')); then(); return; }
      out.push(c.key + ':' + c.primaryKey);
      if (each) each(c, out.length); else c.continue();
    };
  }
  var s = db.transaction('s').objectStore('s'), g = s.index('g');
  var steps = [
    function (next) { walk('next', s, null, 'next', null, next); },
    function (next) { walk('range prev', s, IDBKeyRange.bound(2, 5, true), 'prev', null, next); },
    function (next) { walk('index', g, null, undefined, null, next); },
    function (next) { walk('nextunique', g, null, 'nextunique', null, next); },
    function (next) { walk('prev', g, null, 'prev', null, next); },
    function (next) { walk('prevunique', g, null, 'prevunique', null, next); },
    function (next) { walk('only prev', g, IDBKeyRange.only('b'), 'prev', null, next); },
    function (next) { walk('continue(4) advance(2)', s, null, 'next', function (c, n) { if (n === 1) c.continue(4); else c.advance(2); }, next); },
    function (next) { walk('continuePrimaryKey', g, null, 'next', function (c, n) { if (n === 1) c.continuePrimaryKey('b', 3); else c.continue(); }, next); },
    function (next) { walk('continuePrimaryKey prev', g, null, 'prev', function (c, n) { if (n === 1) c.continuePrimaryKey('b', 3); else c.continue(); }, next); },
    function () {
      var tx = db.transaction('s', 'readwrite'), s2 = tx.objectStore('s'), g2 = s2.index('g');
      var req = g2.openCursor('a');
      req.onsuccess = function () {
        var c = req.result;
        if (!c) { log.push('end'); return; }
        log.push([c instanceof IDBCursorWithValue, c.source === g2, c.request === req, c.direction, c.value.id].join(),
                 errorName(function () { c.continue('a'); }), errorName(function () { c.advance(0); }),
                 errorName(function () { c.update({ id: 99, g: 'a' }); }), errorName(function () { c.continuePrimaryKey('a', 0); }));
        if (c.primaryKey === 1) {
          var u = c.update({ id: 1, g: 'zz' });
          u.onsuccess = function () { log.push('updated ' + u.result + ' ' + (u.source === c)); };
        } else {
          c.delete().onsuccess = function () { log.push('deleted'); };
        }
        c.continue();
        log.push(errorName(function () { c.continue(); }), req.readyState);
      };
      var keys = s2.openKeyCursor(null, 'prev');
      keys.onsuccess = function () {
        log.push('key cursor ' + keys.result.key + ' ' + (keys.result instanceof IDBCursorWithValue) + ' ' + keys.result.value + ' ' +
                 errorName(function () { s2.openCursor(null, 'sideways'); }));
      };
      tx.oncomplete = function () {
        var s3 = db.transaction('s').objectStore('s');
        var left = s3.index('g').getAllKeys();
        left.onsuccess = function () {
          log.push('left ' + left.result.join());
          var ro = s3.openCursor();
          ro.onsuccess = function () {
            log.push(errorName(function () { ro.result.delete(); }), errorName(function () { ro.result.continuePrimaryKey(1, 1); }));
            done = true;
          };
        };
      };
    }
  ];
  var at = 0;
  (function run() { steps[at++](run); })();
});
)JS";

TEST_F(IndexedDb, Cursors) {
    Page page;
    EXPECT_EQ(run(page, kCursors),
              "next 1:1 2:2 3:3 4:4 5:5 6:6|range prev 5:5 4:4 3:3|index a:1 a:5 b:2 b:4 c:3 c:6|"
              "nextunique a:1 b:2 c:3|prev c:6 c:3 b:4 b:2 a:5 a:1|prevunique c:3 b:2 a:1|only prev b:4 b:2|"
              "continue(4) advance(2) 1:1 4:4 6:6|continuePrimaryKey a:1 b:4 c:3 c:6|"
              "continuePrimaryKey prev c:6 b:2 a:5 a:1|true,true,true,next,1|DataError|TypeError|DataError|"
              "DataError|InvalidStateError|pending|key cursor 6 false undefined TypeError|updated 1 true|"
              "true,true,true,next,5|DataError|TypeError|DataError|DataError|InvalidStateError|pending|deleted|"
              "end|left 2,4,3,6,1|ReadOnlyError|InvalidAccessError");
}

// upgradeneeded, VersionError, an aborted upgrade, versionchange, deleteDatabase()
const char* const kVersions = R"JS(
var req = indexedDB.open('versions', 2);
log.push([req instanceof IDBOpenDBRequest, req instanceof IDBRequest, req.readyState, errorName(function () { return req.result; }), String(req.source), String(req.onsuccess)].join());
req.onupgradeneeded = function (e) {
  var db = req.result, tx = req.transaction;
  log.push(['upgrade', e.oldVersion, e.newVersion, e instanceof IDBVersionChangeEvent, e.target === req, db.version, tx.mode, req.readyState].join(' '));
  var s = db.createObjectStore('s');
  s.put('v', 'k');
  s.name = 'renamed';
  log.push(db.objectStoreNames.join(), tx.objectStore('renamed') === s, errorName(function () { db.transaction('renamed'); }));
};
req.addEventListener('success', function (e) { log.push('listener ' + (e.target === req) + ' ' + (e.currentTarget === req) + ' ' + e.eventPhase); });
req.onerror = failed('open');
req.onsuccess = function () {
  var db = req.result;
  log.push(['open', db.name, db.version, String(req.transaction), String(req.error), Object.prototype.toString.call(db)].join(' '));
  log.push(errorName(function () { db.createObjectStore('late'); }));
  // A lower version than the database has is refused
  var low = indexedDB.open('versions', 1);
  low.onsuccess = failed('open 1');
  low.onerror = function (e) {
    e.preventDefault();
    log.push('low ' + low.error.name);
    db.close();
    db.close();
    log.push(errorName(function () { db.transaction('renamed'); }));
    // An aborted upgrade leaves the database as it was
    var up = indexedDB.open('versions', 3);
    up.onupgradeneeded = function () {
      var db3 = up.result, tx = up.transaction;
      db3.deleteObjectStore('renamed');
      db3.createObjectStore('other');
      tx.onabort = function () { log.push('upgrade aborted ' + db3.version + ' ' + db3.objectStoreNames.join()); };
      tx.abort();
      log.push(errorName(function () { db3.createObjectStore('more'); }));
    };
    up.onsuccess = failed('open 3');
    up.onerror = function (e3) {
      e3.preventDefault();
      log.push('up ' + up.error.name + ' ' + String(up.transaction));
      openDb('versions', undefined, null, function (again) {
        var get = again.transaction('renamed').objectStore('renamed').get('k');
        get.onsuccess = function () {
          log.push(again.version + ' ' + again.objectStoreNames.join() + ' ' + get.result);
          again.onversionchange = function (ev) { log.push('versionchange ' + ev.oldVersion + ' ' + ev.newVersion); again.close(); };
          var del = indexedDB.deleteDatabase('versions');
          del.onerror = failed('delete');
          del.onsuccess = function (ev) {
            log.push('deleted ' + ev.oldVersion + ' ' + ev.newVersion + ' ' + del.result);
            indexedDB.databases().then(function (list) {
              log.push('left ' + list.length);
              openDb('versions', undefined, null, function (fresh) {
                log.push(fresh.version + ' ' + fresh.objectStoreNames.length);
                done = true;
              });
            });
          };
        };
      });
    };
  };
};
)JS";

TEST_F(IndexedDb, VersionsAndUpgrades) {
    Page page;
    EXPECT_EQ(run(page, kVersions),
              "true,true,pending,InvalidStateError,null,null|upgrade 0 2 true true 2 versionchange done|"
              "renamed|true|InvalidStateError|listener true true 2|"
              "open versions 2 null null [object IDBDatabase]|InvalidStateError|low VersionError|"
              "InvalidStateError|TransactionInactiveError|upgrade aborted 2 renamed|up AbortError null|2 renamed v|"
              "versionchange 2 null|deleted 2 null undefined|left 0|1 0");
}

// A request that fails leaves the key generator alone; a cursor's key between continue() and the
// next record, and past the end; an upgrade transaction after abort(), in its abort and complete events
const char* const kLifecycle = R"JS(
openDb('life', 1, function (db) {
  db.createObjectStore('s', { autoIncrement: true }).createIndex('u', 'u', { unique: true });
}, function (db) {
  var tx = db.transaction('s', 'readwrite'), s = tx.objectStore('s'), keys = [];
  function note(req) {
    req.onsuccess = function () { keys.push(req.result); };
    req.onerror = function (e) { e.preventDefault(); keys.push(req.error.name); };
  }
  // The second and fourth clash with the unique index: neither a generated key nor a given one is used up
  note(s.put({ u: 1 })); note(s.put({ u: 1 })); note(s.put({ u: 2 })); note(s.add({ u: 2 }, 20)); note(s.put({ u: 4 }));
  tx.onabort = failed('writes');
  tx.oncomplete = function () {
    log.push(keys.join());
    var seen = [], last = null, req = db.transaction('s').objectStore('s').openCursor();
    req.onerror = failed('cursor');
    req.onsuccess = function () {
      var c = req.result;
      if (c) {
        last = c;
        c.continue();
        // Until the next record is found the cursor is still at this one
        seen.push(c.key + '=' + c.primaryKey + '=' + c.value.u);
        return;
      }
      log.push(seen.join(' '), String(last.key), String(last.primaryKey), String(last.value));
      db.close();
      var up = indexedDB.open('life', 2), db2 = null;
      up.onupgradeneeded = function () {
        db2 = up.result;
        db2.createObjectStore('extra');
        up.transaction.onabort = function () { log.push('in abort ' + errorName(function () { db2.createObjectStore('z'); })); };
        up.transaction.abort();
        log.push('after abort() ' + errorName(function () { db2.createObjectStore('y'); }) + ' ' +
                 errorName(function () { db2.deleteObjectStore('s'); }));
      };
      up.onsuccess = failed('open 2');
      up.onerror = function (e) {
        e.preventDefault();
        // The connection of a failed upgrade is closed and shows the database as it was
        log.push('closed ' + db2.objectStoreNames.join() + ' ' + db2.version);
        var again = indexedDB.open('life', 2);
        again.onupgradeneeded = function () {
          var db3 = again.result;
          again.transaction.oncomplete = function () { log.push('in complete ' + errorName(function () { db3.createObjectStore('z'); })); };
        };
        again.onerror = failed('open again');
        again.onsuccess = function () { log.push('open ' + again.result.version); done = true; };
      };
    };
  };
});
)JS";

TEST_F(IndexedDb, FailedRequestsCursorKeysAndTheUpgradeTransactionsEnd) {
    Page page;
    EXPECT_EQ(run(page, kLifecycle),
              "1,ConstraintError,2,ConstraintError,3|1=1=1 2=2=2 3=3=4|undefined|undefined|undefined|"
              "after abort() TransactionInactiveError TransactionInactiveError|in abort InvalidStateError|"
              "closed s 1|in complete InvalidStateError|open 2");
}

// What a record's value keeps: nesting, shared and cyclic references, special numbers, dates
const char* const kValues = R"JS(
openDb('values', 1, function (db) { db.createObjectStore('s'); }, function (db) {
  var shared = { n: 1 }, cyclic = { shared: shared, again: shared, list: [shared] };
  cyclic.self = cyclic;
  var value = { cyclic: cyclic, list: [1, 'two', [3, { four: 4 }], null, true], nan: NaN, inf: -Infinity, big: 1e21, small: -0.125,
                date: new Date(86400000), text: 'a:b;c 12:xy \u00e9 \ud83d\ude00', none: undefined, nil: null, empty: {}, blank: '' };
  var tx = db.transaction('s', 'readwrite'), s = tx.objectStore('s');
  s.put(value, 1);
  value.changedLater = true;
  s.put('plain text', 2);
  s.put(42, 3);
  all([s.get(1), s.get(2), s.get(3), s.get(4)], function (got) {
    var v = got[0];
    log.push([v !== value, v.changedLater, v.cyclic.self === v.cyclic, v.cyclic.shared === v.cyclic.again, v.cyclic.list[0] === v.cyclic.shared, v.cyclic.shared.n].join());
    log.push(JSON.stringify(v.list), [v.nan !== v.nan, v.inf, v.big, v.small, v.date.getTime(), v.date instanceof Date].join());
    log.push([v.text === value.text, v.text.length, 'none' in v, v.none, v.nil, Object.keys(v.empty).length, v.blank === ''].join());
    log.push(got[1], got[2], String(got[3]), errorName(function () { s.put({ f: function () {} }, 5); }));
    done = true;
  });
});
)JS";

TEST_F(IndexedDb, StoredValuesAreCopies) {
    Page page;
    EXPECT_EQ(run(page, kValues),
              "true,,true,true,true,1|[1,\"two\",[3,{\"four\":4}],null,true]|"
              "true,-Infinity,1e+21,-0.125,86400000,true|true,16,true,,,0,true|plain text|42|undefined|"
              "DataCloneError");
}

// Map, Set, RegExp, boxed primitives, holes, binary data, errors
const char* const kRichValues = R"JS(
openDb('rich', 1, function (db) { db.createObjectStore('s'); }, function (db) {
  var shared = { n: 1 }, sparse = [1, , 'x'];
  var buffer = new Uint8Array([9, 8, 7, 6, 5, 4, 3, 2]).buffer;
  var value = { sparse: sparse, re: /a+/gi, set: new Set([1, 'a', shared]), map: new Map([['k', [1, 2]], [shared, 'object key']]), shared: shared,
                boxed: [new Number(4), new String('s'), new Boolean(false)], zero: -0,
                f64: new Float64Array([1.5, -2]), u16: new Uint16Array(buffer, 2, 2), buffer: buffer, err: new RangeError('bad') };
  var s = db.transaction('s', 'readwrite').objectStore('s');
  s.put(value, 1);
  var get = s.get(1);
  get.onerror = failed('get');
  get.onsuccess = function () {
    var v = get.result;
    log.push([v.set.has(v.shared), v.set.size, v.map.get('k').join('+'), v.map.get(v.shared), v.map.size].join());
    log.push([v.sparse.length, 1 in v.sparse, v.sparse[2], v.re.source, v.re.flags, v.re instanceof RegExp].join());
    log.push([v.boxed[0] instanceof Number, +v.boxed[0], String(v.boxed[1]), v.boxed[2].valueOf(), 1 / v.zero].join());
    log.push([v.f64 instanceof Float64Array, v.f64[0], v.f64[1], v.f64.length, v.u16.buffer === v.buffer, v.u16.length, v.u16.byteOffset,
              v.buffer.byteLength, new Uint8Array(v.buffer)[7], v.err instanceof RangeError, v.err.message].join());
    done = true;
  };
});
)JS";

TEST_F(IndexedDb, StoredValuesOfEveryCloneableKind) {
    Page page;
    EXPECT_EQ(run(page, kRichValues),
              "true,3,1+2,object key,2|3,false,x,a+,gi,true|true,4,s,false,-Infinity|"
              "true,1.5,-2,2,true,2,2,8,2,true,bad");
}

// ---- two pages of one origin ----

const char* const kSharedA = R"JS(
var db = null;
function openTwo() {
  openDb('shared', 2, function (d) { d.createObjectStore('s').put('v', 'k'); }, function (d) { db = d; log.push('a open ' + d.version); done = true; });
}
function upgradeToThree() {
  done = false;
  db.onversionchange = function (e) { log.push('a versionchange ' + e.oldVersion + ' ' + e.newVersion); db.close(); };
  var req = indexedDB.open('shared', 3);
  req.onblocked = function (e) { log.push('blocked ' + e.oldVersion + ' ' + e.newVersion); };
  req.onupgradeneeded = function (e) {
    log.push('upgrade ' + e.oldVersion + ' ' + e.newVersion);
    req.result.deleteObjectStore('s');
    req.result.createObjectStore('n');
  };
  req.onsuccess = function () { db = req.result; log.push('a open ' + db.version + ' ' + db.objectStoreNames.join()); done = true; };
  req.onerror = failed('open 3');
}
)JS";
const char* const kSharedB = R"JS(
var db = null;
function openExisting() {
  openDb('shared', undefined, null, function (d) {
    db = d;
    var get = d.transaction('s').objectStore('s').get('k');
    get.onsuccess = function () { log.push('b open ' + d.version + ' ' + get.result); done = true; };
  });
}
function tooLow() {
  done = false;
  var req = indexedDB.open('shared', 1);
  req.onsuccess = failed('open 1');
  req.onerror = function (e) { e.preventDefault(); log.push('b low ' + req.error.name); done = true; };
}
function watch() { db.onversionchange = function (e) { log.push('b versionchange ' + e.oldVersion + ' ' + e.newVersion); }; }
function closeIt() { db.close(); }
function deleteIt() {
  done = false;
  var req = indexedDB.deleteDatabase('shared');
  req.onblocked = function (e) { log.push('delete blocked ' + e.oldVersion + ' ' + e.newVersion); };
  req.onerror = failed('delete');
  req.onsuccess = function (e) {
    log.push('b deleted ' + e.oldVersion + ' ' + e.newVersion);
    indexedDB.databases().then(function (list) { log.push('left ' + list.length); done = true; });
  };
}
)JS";

TEST_F(IndexedDb, VersionChangeReachesTheOtherPage) {
    auto a = std::make_unique<Page>();
    Page b;
    a->eval(kSharedA);
    b.eval(kSharedB);
    a->eval("openTwo()");
    ASSERT_TRUE(pumpUntil({a.get(), &b}, *a, "done === true")) << a->log();
    b.eval("openExisting()");
    ASSERT_TRUE(pumpUntil({a.get(), &b}, b, "done === true")) << b.log();
    b.eval("tooLow()");
    ASSERT_TRUE(pumpUntil({a.get(), &b}, b, "done === true")) << b.log();
    EXPECT_EQ(b.log(), "b open 2 v|b low VersionError");

    // Page a closes its connection when asked; page b keeps its own, so the upgrade is blocked
    b.eval("watch()");
    a->eval("upgradeToThree()");
    ASSERT_TRUE(pumpUntil({a.get(), &b}, *a, "log.indexOf('blocked 2 3') >= 0")) << a->log() << "\n" << b.log();
    pumpFor({a.get(), &b}, 30);
    EXPECT_EQ(a->log(), "a open 2|a versionchange 2 3|blocked 2 3");
    EXPECT_EQ(b.log(), "b open 2 v|b low VersionError|b versionchange 2 3");
    b.eval("closeIt()");
    ASSERT_TRUE(pumpUntil({a.get(), &b}, *a, "done === true")) << a->log();
    EXPECT_EQ(a->log(), "a open 2|a versionchange 2 3|blocked 2 3|upgrade 2 3|a open 3 n");

    // Page a now ignores versionchange: the deletion waits until the page is gone
    b.eval("deleteIt()");
    ASSERT_TRUE(pumpUntil({a.get(), &b}, b, "log.indexOf('delete blocked 3 null') >= 0")) << b.log();
    pumpFor({a.get(), &b}, 30);
    EXPECT_TRUE(b.is("done === false"));
    a.reset();
    ASSERT_TRUE(pumpUntil({&b}, b, "done === true")) << b.log();
    EXPECT_EQ(b.log(), "b open 2 v|b low VersionError|b versionchange 2 3|delete blocked 3 null|b deleted 3 null|left 0");
}

const char* const kIsolationA = R"JS(
var db = null;
function setup() {
  openDb('iso', 1, function (d) { d.createObjectStore('s').put(1, 'k'); }, function (d) { db = d; done = true; });
}
// Three requests, each made when the one before reports
function writeA() {
  done = false;
  var tx = db.transaction('s', 'readwrite'), s = tx.objectStore('s');
  s.put(2, 'k').onsuccess = function () {
    log.push('a1');
    s.get('k').onsuccess = function (e) {
      log.push('a2 ' + e.target.result);
      s.put(e.target.result + 1, 'k').onsuccess = function () { log.push('a3'); };
    };
  };
  tx.oncomplete = function () { log.push('a complete'); done = true; };
}
// A write transaction that never ends: each result asks again
function holdOpen() {
  done = false;
  var s = db.transaction('s', 'readwrite').objectStore('s');
  s.put(100, 'k').onsuccess = function () {
    log.push('a wrote 100');
    done = true;
    (function again() { s.get('k').onsuccess = again; })();
  };
}
)JS";
const char* const kIsolationB = R"JS(
var db = null;
function setup() { openDb('iso', undefined, null, function (d) { db = d; done = true; }); }
function writeB() {
  done = false;
  var tx = db.transaction('s', 'readwrite'), s = tx.objectStore('s');
  s.get('k').onsuccess = function (e) {
    log.push('b read ' + e.target.result);
    s.put(e.target.result * 10, 'k');
  };
  tx.oncomplete = function () { log.push('b complete'); done = true; };
}
function readB() {
  done = false;
  db.transaction('s').objectStore('s').get('k').onsuccess = function (e) { log.push('b sees ' + e.target.result); done = true; };
}
)JS";

TEST_F(IndexedDb, WritesOfTwoPagesDoNotInterleaveAndAClosedPageIsUndone) {
    auto a = std::make_unique<Page>();
    Page b;
    a->eval(kIsolationA);
    b.eval(kIsolationB);
    a->eval("setup()");
    ASSERT_TRUE(pumpUntil({a.get(), &b}, *a, "done === true")) << a->log();
    b.eval("setup()");
    ASSERT_TRUE(pumpUntil({a.get(), &b}, b, "done === true")) << b.log();

    // b's transaction was made second: it sees all of a's or nothing of it
    a->eval("writeA()");
    b.eval("writeB()");
    ASSERT_TRUE(pumpUntil({a.get(), &b}, b, "done === true")) << a->log() << "\n" << b.log();
    ASSERT_TRUE(pumpUntil({a.get(), &b}, *a, "done === true")) << a->log();
    EXPECT_EQ(a->log(), "a1|a2 2|a3|a complete");
    EXPECT_EQ(b.log(), "b read 3|b complete");

    // a holds a write transaction open; b's read waits for it
    a->eval("holdOpen()");
    ASSERT_TRUE(pumpUntil({a.get(), &b}, *a, "done === true")) << a->log();
    b.eval("readB()");
    pumpFor({a.get(), &b}, 60);
    EXPECT_TRUE(b.is("done === false")) << b.log();
    // The page goes away mid-transaction: its write is undone and b reads what was committed
    a.reset();
    ASSERT_TRUE(pumpUntil({&b}, b, "done === true")) << b.log();
    EXPECT_EQ(b.log(), "b read 3|b complete|b sees 30");
}

// ---- kept on disk ----

const char* const kPersistWrite = R"JS(
openDb('kept', 2, function (db) {
  var s = db.createObjectStore('notes', { keyPath: 'id', autoIncrement: true });
  s.createIndex('tag', 'tag');
  s.put({ tag: 'x', text: 'first' });
  s.put({ tag: 'y', text: 'second: 2;' });
}, function (db) {
  var tx = db.transaction('notes', 'readwrite');
  tx.objectStore('notes').put({ tag: 'x', text: 'third' });
  tx.oncomplete = function () { log.push('saved'); done = true; };
});
)JS";
const char* const kPersistRead = R"JS(
openDb('kept', undefined, function () { log.push('upgraded again'); }, function (db) {
  var s = db.transaction('notes', 'readwrite').objectStore('notes');
  all([s.getAll(), s.index('tag').getAllKeys('x'), s.put({ tag: 'z', text: 'fourth' }), s.count()], function (got) {
    log.push(db.version, db.objectStoreNames.join(), s.keyPath, s.autoIncrement, s.indexNames.join(), JSON.stringify(got));
    done = true;
  });
});
)JS";
const char* const kCountDatabases = R"JS(
indexedDB.databases().then(function (list) { log.push('databases ' + list.length); done = true; });
)JS";
const char* const kOpaque = R"JS(
openDb('private', 1, function (db) { db.createObjectStore('s').put('v', 'k'); }, function (db) {
  var get = db.transaction('s').objectStore('s').get('k');
  get.onsuccess = function () { log.push('opaque ' + get.result); done = true; };
});
)JS";

/// A directory of this test's own under the system's temporary one, removed at the end
struct TempDir {
    fs::path path;
    TempDir() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("zepra-indexeddb-test-" + std::to_string(stamp));
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    size_t files() const {
        std::error_code ec;
        size_t n = 0;
        for (fs::directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec)) ++n;
        return n;
    }
};

TEST_F(IndexedDb, DatabasesAreKeptOnDiskPerOrigin) {
    TempDir dir;
    restartBrowser(dir.path.string());
    {
        Page first;
        EXPECT_EQ(run(first, kPersistWrite), "saved");
    }
    // The page is gone; what it committed is written and leaves memory
    g_browser->indexedDb.flush(true);
    EXPECT_EQ(dir.files(), 1u);
    restartBrowser(dir.path.string());
    {
        Page second("https://example.test/another/page.html");
        EXPECT_EQ(run(second, kPersistRead),
                  "2|notes|id|true|tag|[[{\"tag\":\"x\",\"text\":\"first\",\"id\":1},{\"tag\":\"y\",\"text\":\"second: 2;\",\"id\":2},"
                  "{\"tag\":\"x\",\"text\":\"third\",\"id\":3}],[1,3],4,4]");
        // Another origin has its own databases
        Page other("https://other.test/");
        EXPECT_EQ(run(other, kCountDatabases), "databases 0");
        Page port("https://example.test:8443/");
        EXPECT_EQ(run(port, kCountDatabases), "databases 0");
        Page same("https://EXAMPLE.test:443/x");
        EXPECT_EQ(run(same, kCountDatabases), "databases 1");
    }
    g_browser->indexedDb.flush(true);
    EXPECT_EQ(dir.files(), 1u);
}

TEST_F(IndexedDb, AnUnreadableFileStartsEmpty) {
    TempDir dir;
    restartBrowser(dir.path.string());
    {
        Page first;
        EXPECT_EQ(run(first, kPersistWrite), "saved");
    }
    g_browser->indexedDb.flush(true);
    restartBrowser(dir.path.string());
    ASSERT_EQ(dir.files(), 1u);
    for (const auto& entry : fs::directory_iterator(dir.path)) {
        std::ofstream out(entry.path(), std::ios::binary | std::ios::trunc);
        out << "ZepraIndexedDB 1\n3:broken";
    }
    {
        Page second;
        EXPECT_EQ(run(second, kCountDatabases), "databases 0");
    }
}

TEST_F(IndexedDb, APageWithoutAnOriginKeepsItsDatabasesToItself) {
    TempDir dir;
    restartBrowser(dir.path.string());
    {
        Page blank("about:blank");
        EXPECT_EQ(run(blank, kOpaque), "opaque v");
        blank.eval("done = false; log = [];");
        EXPECT_EQ(run(blank, kCountDatabases), "databases 1");
        Page other("about:blank");
        EXPECT_EQ(run(other, kCountDatabases), "databases 0");
    }
    // Nothing of it reaches the disk
    g_browser->indexedDb.flush(true);
    EXPECT_EQ(dir.files(), 0u);
}

TEST_F(IndexedDb, AnUnfinishedTransactionIsNotWritten) {
    TempDir dir;
    restartBrowser(dir.path.string());
    {
        Page a;
        a.eval(kIsolationA);
        a.eval("setup()");
        ASSERT_TRUE(pumpUntil({&a}, a, "done === true")) << a.log();
        // The write transaction stays open with its change made
        a.eval("holdOpen()");
        ASSERT_TRUE(pumpUntil({&a}, a, "done === true")) << a.log();
        // While it runs nothing is written; at exit it is undone and the file holds what was committed
        g_browser->indexedDb.flush(false);
        EXPECT_EQ(dir.files(), 0u);
        g_browser->indexedDb.flush(true);
        EXPECT_EQ(dir.files(), 1u);
    }
    restartBrowser(dir.path.string());
    Page b;
    b.eval(kIsolationB);
    b.eval("setup()");
    ASSERT_TRUE(pumpUntil({&b}, b, "done === true")) << b.log();
    b.eval("readB()");
    ASSERT_TRUE(pumpUntil({&b}, b, "done === true")) << b.log();
    EXPECT_EQ(b.log(), "b sees 1");
}

TEST_F(IndexedDb, AClosedDocumentIsRefused) {
    Page page;
    page.eval(kIsolationA);
    page.eval("setup()");
    ASSERT_TRUE(pumpUntil({&page}, page, "done === true")) << page.log();
    g_browser->frames.revoke(page.token);
    EXPECT_EQ(page.eval("[errorName(function () { indexedDB.open('x'); }), errorName(function () { db.transaction('s'); }),"
                        " errorName(function () { indexedDB.databases(); }), errorName(function () { db.close(); })].join()"),
              "SecurityError,InvalidStateError,SecurityError,no error");
    // Keys need no databases
    EXPECT_EQ(page.eval("indexedDB.cmp(1, 2) + IDBKeyRange.only(5).lower"), "4");
    pumpFor({&page}, 10);
    EXPECT_EQ(page.consoleText(), "");
}

TEST_F(IndexedDb, AClosedDocumentWaitsForNothing) {
    Page a, b;
    a.eval(kSharedA);
    a.eval("openTwo()");
    ASSERT_TRUE(pumpUntil({&a, &b}, a, "done === true")) << a.log();
    b.eval("indexedDB.open('shared', 3).onblocked = function () { log.push('blocked'); };");
    ASSERT_TRUE(pumpUntil({&a, &b}, b, "log.join() === 'blocked'")) << b.log();
    // It is told that it may go on, and is gone before it does
    a.eval("db.close()");
    g_browser->frames.revoke(b.token);
    pumpFor({&a, &b}, 20);
    EXPECT_EQ(b.log(), "blocked");
    EXPECT_EQ(b.consoleText(), "");
}

TEST_F(IndexedDb, APageWithoutAHostKeepsItsDatabasesToItself) {
    TempDir dir;
    restartBrowser(dir.path.string());
    Page page, other;
    for (Page* p : {&page, &other}) p->script->setPageServices({});
    EXPECT_EQ(run(page, kOpaque), "opaque v");
    EXPECT_EQ(run(other, kCountDatabases), "databases 0");
    g_browser->indexedDb.flush(true);
    EXPECT_EQ(dir.files(), 0u);
}

TEST_F(IndexedDb, OtherServicesAreUsedFromTheNextUseOn) {
    Page page;
    EXPECT_EQ(run(page, kOpaque), "opaque v");
    // As a document of another site: its connections to the first one's databases close
    g_browser->commit(*page.script, "https://other.test/");
    page.eval("done = false; log = [];");
    EXPECT_EQ(run(page, kCountDatabases), "databases 0");
    Page same;
    EXPECT_EQ(run(same, R"JS(
var req = indexedDB.deleteDatabase('private');
req.onblocked = failed('delete');
req.onsuccess = function () { log.push('deleted'); done = true; };
)JS"), "deleted");
}

// The user clears the site's data while a page writes
const char* const kCleared = R"JS(
var db = null;
function setup() {
  openDb('mine', 1, function (d) { d.createObjectStore('s'); }, function (d) { db = d; done = true; });
}
function write() {
  db.onclose = function (e) { log.push('close ' + (e.target === db)); done = true; };
  var tx = db.transaction('s', 'readwrite'), s = tx.objectStore('s');
  tx.oncomplete = function () { log.push('complete'); };
  tx.onabort = function () { log.push('abort ' + tx.error.name); };
  s.put('v', 'k').onsuccess = function () {
    log.push('wrote');
    (function again() { s.get('k').onsuccess = again; })();
  };
}
)JS";

TEST_F(IndexedDb, ClearingTheSitesDataEndsWhatIsOpen) {
    TempDir dir;
    restartBrowser(dir.path.string());
    Page page, other("https://other.test/");
    page.eval(kCleared);
    page.eval("setup()");
    ASSERT_TRUE(pumpUntil({&page}, page, "done === true")) << page.log();
    EXPECT_EQ(run(other, kOpaque), "opaque v");
    g_browser->indexedDb.flush(true);
    EXPECT_EQ(dir.files(), 2u);
    page.eval("done = false; write();");
    ASSERT_TRUE(pumpUntil({&page}, page, "log.join() === 'wrote'")) << page.log();

    g_browser->indexedDb.clear("https://example.test");
    EXPECT_EQ(dir.files(), 1u);
    ASSERT_TRUE(pumpUntil({&page}, page, "done === true")) << page.log();
    pumpFor({&page}, 20);
    // Never complete: nothing was kept
    EXPECT_EQ(page.log(), "wrote|close true|abort AbortError");
    EXPECT_EQ(page.eval("errorName(function () { db.transaction('s'); })"), "InvalidStateError");
    page.eval("done = false; log = [];");
    EXPECT_EQ(run(page, kCountDatabases), "databases 0");
    // And it can begin again
    page.eval("done = false; log = []; setup();");
    ASSERT_TRUE(pumpUntil({&page}, page, "done === true")) << page.log();
    EXPECT_EQ(page.eval("db.objectStoreNames.join() + log.join()"), "s");
}

// Cleared between a transaction's last request and its commit
TEST_F(IndexedDb, ATransactionThatWasNotKeptNeverCompletes) {
    Page page;
    page.eval(kCleared);
    page.eval("setup()");
    ASSERT_TRUE(pumpUntil({&page}, page, "done === true")) << page.log();
    page.script->setConsoleHandler([](const std::string&, const std::string& message) {
        if (message == "now") g_browser->indexedDb.clear("https://example.test");
    });
    page.eval(R"JS(
done = false;
var tx = db.transaction('s', 'readwrite');
tx.oncomplete = function () { log.push('complete'); done = true; };
tx.onabort = function () { log.push('abort ' + tx.error.name); done = true; };
tx.objectStore('s').put('v', 'k').onsuccess = function () { console.log('now'); tx.commit(); };
)JS");
    ASSERT_TRUE(pumpUntil({&page}, page, "done === true")) << page.log();
    EXPECT_EQ(page.log(), "abort AbortError");
}

// A request that waits for another page's connection has one of its own
TEST_F(IndexedDb, ClearingTheSitesDataEndsAnOpenRequest) {
    Page a, b;
    a.eval(kSharedA);
    b.eval(kSharedB);
    a.eval("openTwo()");
    ASSERT_TRUE(pumpUntil({&a, &b}, a, "done === true")) << a.log();
    b.eval(R"JS(
var req = indexedDB.open('shared', 3);
req.onblocked = function () { log.push('blocked'); };
req.onsuccess = failed('open');
req.onerror = function (e) { e.preventDefault(); log.push(req.error.name); done = true; };
)JS");
    ASSERT_TRUE(pumpUntil({&a, &b}, b, "log.join() === 'blocked'")) << b.log();
    g_browser->indexedDb.clear("https://example.test");
    ASSERT_TRUE(pumpUntil({&a, &b}, b, "done === true")) << b.log();
    EXPECT_EQ(b.log(), "blocked|AbortError");
    b.eval("done = false; log = [];");
    EXPECT_EQ(run(b, kCountDatabases), "databases 0");
}

// A page that closes in its versionchange handler never blocks anybody, and a
// request behind a deletion finds the database gone
TEST_F(IndexedDb, TheNextRequestSeesTheDeletion) {
    Page a, b;
    a.eval(kSharedA);
    a.eval("openTwo()");
    ASSERT_TRUE(pumpUntil({&a, &b}, a, "done === true")) << a.log();
    a.eval("db.onversionchange = function () { db.close(); };");
    b.eval(R"JS(
var del = indexedDB.deleteDatabase('shared');
del.onblocked = failed('delete');
del.onsuccess = function (e) { log.push('deleted ' + e.oldVersion); };
)JS");
    a.eval("done = false; log = []; openDb('shared', undefined, function (d, tx, e) { log.push('new ' + e.oldVersion); },"
           " function (d) { log.push('open ' + d.version); done = true; });");
    ASSERT_TRUE(pumpUntil({&a, &b}, a, "done === true")) << a.log() << "\n" << b.log();
    EXPECT_EQ(b.log(), "deleted 2");
    EXPECT_EQ(a.log(), "new 0|open 1");
}

TEST_F(IndexedDb, OverALimitIsAQuotaExceededError) {
    Page page;
    EXPECT_EQ(run(page, R"JS(
var longName = 'n'.repeat(4097);
openDb('limits', 1, function (db, tx) {
  db.createObjectStore(longName.substring(1));
  var s = db.createObjectStore('s');
  log.push(errorName(function () { db.createObjectStore(longName); }), errorName(function () { s.createIndex(longName, 'x'); }),
           errorName(function () { s.name = longName; }), s.name, errorName(function () { s.createIndex('i', longName + longName + longName + longName); }),
           s.indexNames.length);
}, function (db) {
  var req = indexedDB.open(longName);
  req.onsuccess = failed('open');
  req.onerror = function (e) { e.preventDefault(); log.push(req.error.name); done = true; };
});
)JS"), "QuotaExceededError|QuotaExceededError|QuotaExceededError|s|QuotaExceededError|0|QuotaExceededError");
}

TEST_F(IndexedDb, SoIsAKeyThatIsTooLong) {
#ifdef __SANITIZE_ADDRESS__
    GTEST_SKIP() << "the page takes longer to write such a key than a script may run";
#endif
    Page page;
    EXPECT_EQ(run(page, R"JS(
openDb('limits', 1, function (db) { db.createObjectStore('s'); }, function (db) {
  db.transaction('s', 'readwrite').objectStore('s').put(1, 'k'.repeat(299999)).onerror = function (e) {
    e.preventDefault();
    log.push(e.target.error.name);
    done = true;
  };
});
)JS"), "QuotaExceededError");
}

// More than one answer may hold (IdbCallLimits::answer)
TEST_F(IndexedDb, GetAllOfManyBytes) {
    Page page;
    EXPECT_EQ(run(page, R"JS(
openDb('big', 1, function (db) { db.createObjectStore('s').createIndex('i', 'i'); }, function (db) {
  var tx = db.transaction('s', 'readwrite'), s = tx.objectStore('s'), text = 'x'.repeat(9 * 1024 * 1024 - 1);
  for (var i = 0; i < 5; i++) s.put({ i: i % 2, n: i, text: text }, i);
  var ns = function (list) { return list.map(function (r) { return r.n + (r.text.length === text.length ? '' : '!'); }).join(''); };
  all([s.getAll(), s.getAll(undefined, 4), s.index('i').getAll()], function (got) {
    log.push(got.map(ns).join());
    done = true;
  });
});
)JS"), "01234,0123,02413");
}

}  // namespace
