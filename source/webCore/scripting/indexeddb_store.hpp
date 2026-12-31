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
 * IdbOrigins holds the origins that pages share. With a directory an origin
 * is read from its file on first use and written back by flush() after a
 * transaction that changed it committed. Without one it stays in memory.
 *
 * What a page asks for goes through runIdbCall() (indexeddb_calls.hpp), which
 * checks it; the calls here trust their numbers and sizes.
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
#include <unordered_map>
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
    bool closed = false;    ///< instead: the browser closed the connection (clearAll)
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

/// A part of what getAll() finds
struct IdbPage {
    std::vector<std::string> items;
    bool more = false;          ///< there are records after these
    std::string lastKey;        ///< of the last item: the index key, or the store key
    std::string lastPrimary;    ///< its store key
};

/// What an origin and each of its clients may hold
struct IdbLimits {
    size_t bytes = 512u * 1024u * 1024u;        ///< of keys and values
    size_t indexBytes = 512u * 1024u * 1024u;   ///< of what the indexes hold, with the names and key paths of everything
    size_t undoBytes = 512u * 1024u * 1024u;    ///< of what unfinished transactions replaced
    size_t connections = 4096;                  ///< per client, like the next three
    size_t tickets = 4096;
    size_t transactions = 65536;
    size_t scopeBytes = 64u * 1024u * 1024u;    ///< of the store names its transactions list
    size_t stores = 1024;                       ///< per database
    size_t indexes = 256;                       ///< per store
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
    /// `path`: the origin's file, read now when it exists; empty keeps it in
    /// memory. A file that does not parse is renamed to "<path>.bad"; one that
    /// cannot be read stays as it is, and nothing is saved.
    explicit IdbOrigin(std::string path = {});
    ~IdbOrigin();
    IdbOrigin(const IdbOrigin&) = delete;
    IdbOrigin& operator=(const IdbOrigin&) = delete;

    // ---- clients ----
    /// `wake` is called (on the main thread, from inside another client's
    /// call) when something this client may wait for changed. It may remove
    /// clients, but calls nothing else here.
    uint64_t addClient(std::function<void()> wake);
    void removeClient(uint64_t client);

    // ---- databases ----
    /// Name and version of every database that exists, by name
    std::vector<std::pair<std::string, double>> databases() const;
    /// 0 when there is no such database
    double version(const std::string& name) const;
    /// A place in the queue of open and delete requests of `name` (0: too many)
    uint64_t enqueue(uint64_t client, const std::string& name);
    bool isFront(uint64_t ticket) const;
    bool ownsTicket(uint64_t client, uint64_t ticket) const;
    /// Whether it is this client's turn to open or delete `name`
    bool holdsFront(uint64_t client, const std::string& name) const;
    void dequeue(uint64_t client, uint64_t ticket);
    /// A connection to `name`, which is made (version 0, no stores) when missing (0: too many)
    uint64_t connect(uint64_t client, const std::string& name);
    /// Open connections to `name` other than `connection`
    size_t otherConnections(const std::string& name, uint64_t connection) const;
    /// Queues a versionchange event for every other connection that is not
    /// closing, in place of one that still waits there
    size_t notify(uint64_t client, const std::string& name, uint64_t connection, double oldVersion, double newVersion);
    std::vector<IdbNotice> takeNotices(uint64_t client);
    /// The events of what takeNotices() gave have run
    void noticesDone(uint64_t client);
    /// Versionchange events of `name` that have not run yet, taken or not
    size_t pendingNotices(const std::string& name) const;
    bool ownsConnection(uint64_t client, uint64_t connection) const;
    /// The database of a connection, "" for an unknown one
    std::string databaseOf(uint64_t connection) const;
    void setClosing(uint64_t client, uint64_t connection);
    void close(uint64_t client, uint64_t connection);
    /// False while a connection to it is open
    bool deleteDatabase(uint64_t client, const std::string& name);
    /// Deletes every database, in memory and on disk: the user clears the
    /// site's data. Connections close and their clients get a notice of it,
    /// transactions end undone, places in the open queues stay.
    void clearAll();

    // ---- schema, as a connection sees it ----
    std::optional<std::vector<std::string>> storeNames(uint64_t connection) const;
    std::optional<IdbStoreInfo> storeInfo(uint64_t connection, const std::string& store) const;
    std::optional<std::vector<std::string>> indexNames(uint64_t connection, const std::string& store) const;
    std::optional<IdbIndexInfo> indexInfo(uint64_t connection, const std::string& store, const std::string& index) const;

    // ---- transactions ----
    /// 0: not the client's connection, or too many
    uint64_t begin(uint64_t client, uint64_t connection, IdbMode mode, const std::vector<std::string>& scope);
    /// Whether the transaction may run: no transaction made before it that
    /// is still live shares a store with it, unless both only read. Once
    /// true it stays true.
    bool canStart(uint64_t client, uint64_t transaction);
    bool isStarted(uint64_t client, uint64_t transaction) const;
    /// Whether a transaction of the database is live
    bool hasTransactions(const std::string& name) const;
    /// False: there is no such transaction (any more)
    bool commit(uint64_t client, uint64_t transaction);
    /// Undoes everything the transaction did
    void abort(uint64_t client, uint64_t transaction);

    // ---- a versionchange transaction changes the schema (false also at a limit) ----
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
    /// The same from past `positionKey`/`positionPrimary` (empty: from the
    /// start) on, until the items take `budget` bytes. At least one is given.
    std::optional<IdbPage> getSome(uint64_t client, uint64_t transaction, const std::string& store, const std::string& index,
                                   const IdbRange& range, const std::string& positionKey, const std::string& positionPrimary,
                                   size_t count, bool keys, size_t budget) const;
    size_t count(uint64_t client, uint64_t transaction, const std::string& store, const std::string& index, const IdbRange& range) const;
    bool remove(uint64_t client, uint64_t transaction, const std::string& store, const IdbRange& range);
    bool clear(uint64_t client, uint64_t transaction, const std::string& store);
    /// The key generator's next number (0: no such store)
    double generator(uint64_t client, uint64_t transaction, const std::string& store) const;
    void setGenerator(uint64_t client, uint64_t transaction, const std::string& store, double next);

    // ---- keeping ----
    /// Bytes of keys and values
    size_t usedBytes() const { return bytes_; }
    /// Of what the indexes hold, with the names and key paths of everything
    size_t indexBytes() const { return indexBytes_; }
    /// Of what unfinished transactions can put back
    size_t undoBytes() const { return undoBytes_; }
    void setQuota(size_t quota) { limits_.bytes = quota; }
    void setLimits(const IdbLimits& limits) { limits_ = limits; }
    /// Nobody uses it and there is nothing in it
    bool isEmpty() const { return databases_.empty() && clients_.empty(); }
    bool dirty() const { return dirty_; }
    bool hasClients() const { return !clients_.empty(); }
    /// Whether a live transaction has changed something: the databases then
    /// hold what is not committed, and are not written
    bool hasUncommittedChanges() const;
    /// Undoes and ends those transactions (the process is exiting)
    void abortUncommitted();
    /// Writes the origin's file (temporary file, then rename); false when it could not
    bool save();
    /// Whether changes may be written now: not soon after the last time, later
    /// the longer that took, and later still when it failed. `force`: at once.
    bool saveDue(bool force) const;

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
        void rebuildIndexes();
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
    // What a readwrite transaction found in a store, for all it changed there
    struct Undo {
        std::map<std::string, std::optional<Record>> records;  // null: there was no such record
        std::optional<double> generator;
    };
    struct Transaction {
        uint64_t client = 0;
        uint64_t connection = 0;
        std::string database;
        IdbMode mode = IdbMode::ReadOnly;
        std::set<std::string> scope;
        bool started = false;
        bool changed = false;
        size_t scopeBytes = 0;
        std::map<std::string, Undo> undo;  // by store
        size_t undoBytes = 0;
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
        bool taken = false;
    };
    struct Client {
        std::function<void()> wake;
        size_t connections = 0;
        size_t tickets = 0;
        size_t transactions = 0;
        size_t scopeBytes = 0;
    };

    Transaction* live(uint64_t client, uint64_t transaction);
    const Transaction* live(uint64_t client, uint64_t transaction) const;
    Transaction* upgrade(uint64_t client, uint64_t transaction);
    Store* storeOf(Transaction& tx, const std::string& name, bool writes);
    const Store* storeOf(const Transaction& tx, const std::string& name) const;
    const Store* storeOfConnection(uint64_t connection, const std::string& name) const;
    void insertRecord(Store& store, const std::string& key, Record record);
    /// The record as it was (key must be there)
    Record takeRecord(Store& store, const std::string& key);
    void removeRecord(Transaction& tx, const std::string& storeName, Store& store, const std::string& key);
    void rollBack(Transaction& tx);
    // (these three wake nobody)
    bool finish(uint64_t client, uint64_t transaction, bool commits);
    void drop(uint64_t client, uint64_t connection);
    void leave(uint64_t client, uint64_t ticket);
    bool roomForNames(size_t bytes) const;
    void dropIfUnused(const std::string& name);
    void recount();
    /// What is counted for a database: its records, and its names, schema and index entries
    struct Bytes {
        size_t values = 0, inIndexes = 0;
    };
    static Bytes bytesOf(const std::string& name, const Data& data);
    /// What a record that is kept for undoing counts, index keys included
    static size_t undoBytesOf(const std::string& key, const Record& record);
    void wakeOthers(uint64_t client);
    void wake(uint64_t client);

    std::string path_;
    std::map<std::string, Database> databases_;
    std::map<uint64_t, Connection> connections_;
    std::map<uint64_t, Transaction> transactions_;  // by id, which is the order they were made in
    std::map<uint64_t, Ticket> tickets_;
    std::vector<Notice> notices_;
    std::map<uint64_t, Client> clients_;
    uint64_t nextId_ = 1;
    size_t bytes_ = 0;
    size_t indexBytes_ = 0;
    size_t undoBytes_ = 0;
    IdbLimits limits_;
    bool dirty_ = false;
    bool keepsFile_ = false;   // the file is there and cannot be read: it is not replaced
    int failedSaves_ = 0;
    std::chrono::steady_clock::time_point nextSave_{};
};

/// The origins that pages share, by storage key. With a directory each is a
/// file there, read when the origin is first used.
/// How long an origin is not written again after a save that took `took`:
/// every page waits meanwhile, so it takes a tenth of the time at most
std::chrono::steady_clock::duration idbPauseAfterSave(std::chrono::steady_clock::duration took);

class IdbOrigins {
public:
    IdbOrigins() = default;
    IdbOrigins(const IdbOrigins&) = delete;
    IdbOrigins& operator=(const IdbOrigins&) = delete;

    /// Where they are kept ("" in memory only, the default). What is in memory
    /// is written to the old directory first and then forgotten.
    void setDirectory(const std::string& directory);
    /// The databases of `key`. An empty key gets databases of its own that
    /// nobody else sees and that are never written.
    std::shared_ptr<IdbOrigin> origin(const std::string& key);
    /// Writes the changed origins, each when IdbOrigin::saveDue() says so and
    /// not while one of its transactions is part-way through its changes.
    /// `force` (on exit): all now, and such transactions are undone first, so
    /// that the files hold committed data only. An origin no page uses any
    /// more leaves memory once it is written.
    void flush(bool force = false);
    /// Bytes of keys and values, read from disk when need be
    size_t usage(const std::string& key);
    /// Whether it has databases, also without a record
    bool hasDatabases(const std::string& key);
    /// IdbOrigin::clearAll(), also for one that is not in memory
    void clear(const std::string& key);
    /// How many are in memory
    size_t loaded() const { return origins_.size(); }

private:
    /// The databases of `key` when it has some in memory or on disk, else null
    std::shared_ptr<IdbOrigin> existing(const std::string& key);
    /// The file of a key, "" without a directory
    std::string pathOf(const std::string& key) const;

    std::string directory_;
    std::unordered_map<std::string, std::shared_ptr<IdbOrigin>> origins_;
};

} // namespace Zepra::WebCore
