// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file indexeddb_store.hpp
 * @brief The data behind indexedDB: the databases of one origin, with their
 *        object stores, indexes, connections and transactions.
 *
 * Keys and values are opaque text here. The script side (indexeddb_script.cpp)
 * encodes a key so that comparing the text byte by byte orders keys as the
 * Indexed Database API does, and serializes values itself; it also works out
 * which index keys a record has. This file keeps records in order, enforces
 * uniqueness, schedules transactions (two that write the same store never
 * run together, whichever pages they belong to), undoes an aborted
 * transaction and keeps the databases on disk.
 *
 * The origins of the process are shared by every page (idbOriginFor), like
 * localStorage areas. With a directory set (setIndexedDbDirectory) an origin
 * is read from its file on first use and written back by flushIndexedDb()
 * after a transaction that changed it committed. Without one (unit tests)
 * it stays in memory.
 *
 * Used from the main thread only.
 */

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Zepra::WebCore {

/// A range of keys; an empty bound is no bound (an encoded key is never empty)
struct IdbRange {
    std::string lower;
    std::string upper;
    bool lowerOpen = false;
    bool upperOpen = false;

    bool contains(const std::string& key) const;
};

enum class IdbMode { ReadOnly = 0, ReadWrite = 1, VersionChange = 2 };

/// What IdbOrigin::put and addIndexKey answer (the numbers are what the script sees)
enum class IdbPut {
    Stored = 0,
    KeyExists = 1,       ///< add() of a key the store already holds
    NotUnique = 2,       ///< a unique index already holds one of the keys for another record
    QuotaExceeded = 3,
    Failed = 4,          ///< no such transaction, store or index, or a read-only transaction
};

/// Where a cursor moves: the store's or index's order, or against it; the
/// unique ones visit each index key once (its first record)
enum class IdbDirection { Next = 0, NextUnique = 1, Prev = 2, PrevUnique = 3 };

struct IdbFound {
    std::string key;         ///< the store key, or the index key
    std::string primaryKey;  ///< the store key of the record
    std::string value;
};

/// A versionchange event waiting for a connection (newVersion < 0: the database is being deleted)
struct IdbNotice {
    uint64_t connection = 0;
    double oldVersion = 0;
    double newVersion = 0;
};

struct IdbStoreInfo {
    std::string keyPath;
    bool autoIncrement = false;
};

struct IdbIndexInfo {
    std::string keyPath;
    bool unique = false;
    bool multiEntry = false;
};

/**
 * @brief The databases of one origin.
 *
 * A client is one page. Everything a client opens (connections,
 * transactions, places in a database's open queue) goes when the client is
 * removed, and an unfinished transaction is undone. Ids are never reused;
 * 0 is no id. A call naming an id the client does not own does nothing.
 */
class IdbOrigin {
public:
    /// Bytes of keys and values an origin may hold
    static constexpr size_t kDefaultQuota = 512u * 1024u * 1024u;

    /// `path`: the origin's file, read now when it exists; empty keeps it in memory
    explicit IdbOrigin(std::string path = {});
    ~IdbOrigin();
    IdbOrigin(const IdbOrigin&) = delete;
    IdbOrigin& operator=(const IdbOrigin&) = delete;

    // ---- clients ----
    /// `wake` is called (on the main thread, from inside another client's
    /// call) when something this client may wait for changed
    uint64_t addClient(std::function<void()> wake);
    void removeClient(uint64_t client);

    // ---- databases ----
    /// Name and version of every database that exists, by name
    std::vector<std::pair<std::string, double>> databases() const;
    /// 0 when there is no such database
    double version(const std::string& name) const;
    /// A place in the queue of open and delete requests of `name`
    uint64_t enqueue(uint64_t client, const std::string& name);
    bool isFront(uint64_t ticket) const;
    void dequeue(uint64_t client, uint64_t ticket);
    /// A connection to `name`, which is made (version 0, no stores) when missing
    uint64_t connect(uint64_t client, const std::string& name);
    /// Open connections to `name` other than `connection`
    size_t otherConnections(const std::string& name, uint64_t connection) const;
    /// Queues a versionchange event for every other connection that is not closing
    size_t notify(uint64_t client, const std::string& name, uint64_t connection, double oldVersion, double newVersion);
    std::vector<IdbNotice> takeNotices(uint64_t client);
    /// Versionchange events of `name` not taken yet
    size_t pendingNotices(const std::string& name) const;
    bool ownsConnection(uint64_t client, uint64_t connection) const;
    void setClosing(uint64_t client, uint64_t connection);
    void close(uint64_t client, uint64_t connection);
    /// False while a connection to it is open
    bool deleteDatabase(uint64_t client, const std::string& name);

    // ---- schema, as a connection sees it ----
    std::optional<std::vector<std::string>> storeNames(uint64_t connection) const;
    std::optional<IdbStoreInfo> storeInfo(uint64_t connection, const std::string& store) const;
    std::optional<std::vector<std::string>> indexNames(uint64_t connection, const std::string& store) const;
    std::optional<IdbIndexInfo> indexInfo(uint64_t connection, const std::string& store, const std::string& index) const;

    // ---- transactions ----
    uint64_t begin(uint64_t client, uint64_t connection, IdbMode mode, const std::vector<std::string>& scope);
    /// Whether the transaction may run: no transaction made before it that
    /// is still live shares a store with it, unless both only read. Once
    /// true it stays true.
    bool canStart(uint64_t client, uint64_t transaction);
    void commit(uint64_t client, uint64_t transaction);
    /// Undoes everything the transaction did
    void abort(uint64_t client, uint64_t transaction);

    // ---- a versionchange transaction changes the schema ----
    bool setVersion(uint64_t client, uint64_t transaction, double version);
    bool createStore(uint64_t client, uint64_t transaction, const std::string& name, const std::string& keyPath, bool autoIncrement);
    bool deleteStore(uint64_t client, uint64_t transaction, const std::string& name);
    bool renameStore(uint64_t client, uint64_t transaction, const std::string& from, const std::string& to);
    bool createIndex(uint64_t client, uint64_t transaction, const std::string& store, const std::string& name,
                     const std::string& keyPath, bool unique, bool multiEntry);
    bool deleteIndex(uint64_t client, uint64_t transaction, const std::string& store, const std::string& name);
    bool renameIndex(uint64_t client, uint64_t transaction, const std::string& store, const std::string& from, const std::string& to);
    /// One index key of an existing record (filling an index made over a store that has records)
    IdbPut addIndexKey(uint64_t client, uint64_t transaction, const std::string& store, const std::string& index,
                       const std::string& key, const std::string& primaryKey);

    // ---- records ----
    /// `indexKeys`: (index name, key) for every key the record has in an index
    IdbPut put(uint64_t client, uint64_t transaction, const std::string& store, const std::string& key, const std::string& value,
               bool noOverwrite, const std::vector<std::pair<std::string, std::string>>& indexKeys);
    /**
     * @brief The record a cursor reaches next. `index` empty: the store's
     * own records. `positionKey`/`positionPrimary`: where the cursor is (the
     * record must lie past it); `targetKey`/`targetPrimary`: continue(key)
     * and continuePrimaryKey() (the record must lie at or past it). Empty
     * strings leave a condition out.
     */
    std::optional<IdbFound> seek(uint64_t client, uint64_t transaction, const std::string& store, const std::string& index,
                                 const IdbRange& range, IdbDirection direction, const std::string& positionKey,
                                 const std::string& positionPrimary, const std::string& targetKey,
                                 const std::string& targetPrimary, bool wantValue) const;
    /// Values, or with `keys` the store keys, of the records in `range` in order; `count` 0 is no limit
    std::optional<std::vector<std::string>> getAll(uint64_t client, uint64_t transaction, const std::string& store,
                                                   const std::string& index, const IdbRange& range, size_t count, bool keys) const;
    size_t count(uint64_t client, uint64_t transaction, const std::string& store, const std::string& index, const IdbRange& range) const;
    bool remove(uint64_t client, uint64_t transaction, const std::string& store, const IdbRange& range);
    bool clear(uint64_t client, uint64_t transaction, const std::string& store);
    /// The key generator's next number (0: no such store)
    double generator(uint64_t client, uint64_t transaction, const std::string& store) const;
    void setGenerator(uint64_t client, uint64_t transaction, const std::string& store, double next);

    // ---- keeping ----
    size_t usedBytes() const { return bytes_; }
    void setQuota(size_t quota) { quota_ = quota; }
    bool dirty() const { return dirty_; }
    bool hasClients() const { return !clients_.empty(); }
    /// Whether a live transaction has changed something: the databases then
    /// hold what is not committed, and are not written
    bool hasUncommittedChanges() const;
    /// Undoes and ends those transactions (the process is exiting)
    void abortUncommitted();
    /// Writes the origin's file (temporary file, then rename); false when it could not
    bool save();
    std::chrono::steady_clock::time_point lastSave() const { return lastSave_; }

    /// The databases as bytes and back (false: not this format, nothing changed)
    std::string serialize() const;
    bool deserialize(const std::string& bytes);

private:
    struct Index {
        uint64_t id = 0;
        std::string keyPath;
        bool unique = false;
        bool multiEntry = false;
        std::set<std::pair<std::string, std::string>> entries;  // (index key, store key)
    };
    struct Record {
        std::string value;
        std::vector<std::pair<uint64_t, std::string>> indexKeys;  // (index id, index key)
    };
    struct Store {
        std::string keyPath;
        bool autoIncrement = false;
        double generator = 1;
        std::map<std::string, Record> records;
        std::map<std::string, Index> indexes;  // by name

        Index* indexById(uint64_t id);
    };
    struct Data {
        double version = 0;
        std::map<std::string, Store> stores;
    };
    struct Database {
        Data data;
        std::deque<uint64_t> tickets;
    };
    struct Connection {
        uint64_t client = 0;
        std::string database;
        bool closing = false;
    };
    struct Undo {
        enum class Kind { Record, Generator, Clear } kind = Kind::Record;
        std::string store;
        std::string key;
        bool had = false;
        Record old;
        double generator = 0;
        std::map<std::string, Record> records;
    };
    struct Transaction {
        uint64_t client = 0;
        uint64_t connection = 0;
        std::string database;
        IdbMode mode = IdbMode::ReadOnly;
        std::set<std::string> scope;
        bool started = false;
        bool changed = false;
        std::vector<Undo> undo;          // what a readwrite transaction did, oldest first
        std::unique_ptr<Data> snapshot;  // the database as a versionchange transaction found it
    };
    struct Ticket {
        uint64_t client = 0;
        std::string database;
    };
    struct Notice {
        uint64_t client = 0;
        std::string database;
        IdbNotice notice;
    };

    Transaction* live(uint64_t client, uint64_t transaction);
    const Transaction* live(uint64_t client, uint64_t transaction) const;
    Transaction* upgrade(uint64_t client, uint64_t transaction);
    Store* storeOf(Transaction& tx, const std::string& name, bool writes);
    const Store* storeOf(const Transaction& tx, const std::string& name) const;
    const Store* storeOfConnection(uint64_t connection, const std::string& name) const;
    void insertRecord(Store& store, const std::string& key, Record record);
    void removeRecord(Store& store, const std::string& key);
    void rebuildIndexes(Store& store);
    void rollBack(Transaction& tx);
    void finish(uint64_t client, uint64_t transaction, bool commits);
    void dropIfUnused(const std::string& name);
    void recount();
    void wakeOthers(uint64_t client);
    void wake(uint64_t client);

    std::string path_;
    std::map<std::string, Database> databases_;
    std::map<uint64_t, Connection> connections_;
    std::map<uint64_t, Transaction> transactions_;  // by id, which is the order they were made in
    std::map<uint64_t, Ticket> tickets_;
    std::vector<Notice> notices_;
    std::map<uint64_t, std::function<void()>> clients_;
    uint64_t nextId_ = 1;
    size_t bytes_ = 0;
    size_t quota_ = kDefaultQuota;
    bool dirty_ = false;
    std::chrono::steady_clock::time_point lastSave_{};
};

/// Where indexedDB is kept ("" keeps it in memory only, the default)
void setIndexedDbDirectory(const std::string& directory);
/// The process-wide databases of `origin` (storageOriginOf() of a page; read
/// from disk on first use). An empty origin gets databases of its own that
/// nobody else sees and that are never written.
std::shared_ptr<IdbOrigin> idbOriginFor(const std::string& origin);
/// Writes the changed origins to disk. Unless `force`, an origin is written
/// at most once a second however often it changes, and not while one of its
/// transactions is part-way through its changes. On exit pass true: such
/// transactions are undone first, so the file holds committed data only. An
/// origin no page uses any more leaves memory once it is written.
void flushIndexedDb(bool force = false);
/// Forgets every origin in memory (tests); does not touch the disk
void resetIndexedDbForTesting();

} // namespace Zepra::WebCore
