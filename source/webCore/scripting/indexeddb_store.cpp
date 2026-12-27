// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file indexeddb_store.cpp
 * @brief The databases of an origin: records in key order, indexes,
 *        transactions with undo, the open queue, and the file they are kept in.
 */

#include "scripting/indexeddb_store.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <unordered_map>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace Zepra::WebCore {

namespace {

using Clock = std::chrono::steady_clock;
using Entry = std::pair<std::string, std::string>;  // (index key, store key)

const char kFileHeader[] = "ZepraIndexedDB 1\n";

/// The smallest text that sorts after `text`
std::string justAfter(const std::string& text) {
    std::string next = text;
    next.push_back('\0');
    return next;
}

bool belowRange(const IdbRange& range, const std::string& key) {
    return !range.lower.empty() && (key < range.lower || (range.lowerOpen && key == range.lower));
}

bool aboveRange(const IdbRange& range, const std::string& key) {
    return !range.upper.empty() && (key > range.upper || (range.upperOpen && key == range.upper));
}

// ---- the file: every field as "<byte length>:<bytes>" ----

void putText(std::string& out, const std::string& text) {
    out += std::to_string(text.size());
    out += ':';
    out += text;
}

void putCount(std::string& out, uint64_t n) { putText(out, std::to_string(n)); }

void putNumber(std::string& out, double value) {
    char text[40];
    std::snprintf(text, sizeof(text), "%.17g", value);
    putText(out, text);
}

struct Reader {
    const std::string& bytes;
    size_t at;

    bool text(std::string& out) {
        size_t colon = bytes.find(':', at);
        if (colon == std::string::npos || colon == at || colon - at > 19) return false;
        uint64_t length = 0;
        for (size_t i = at; i < colon; ++i) {
            if (bytes[i] < '0' || bytes[i] > '9') return false;
            length = length * 10 + static_cast<uint64_t>(bytes[i] - '0');
        }
        if (length > bytes.size() - (colon + 1)) return false;
        out.assign(bytes, colon + 1, static_cast<size_t>(length));
        at = colon + 1 + static_cast<size_t>(length);
        return true;
    }
    bool count(uint64_t& out) {
        std::string field;
        if (!text(field) || field.empty() || field.size() > 19) return false;
        out = 0;
        for (char c : field) {
            if (c < '0' || c > '9') return false;
            out = out * 10 + static_cast<uint64_t>(c - '0');
        }
        return true;
    }
    bool number(double& out) {
        std::string field;
        if (!text(field) || field.empty()) return false;
        char* end = nullptr;
        out = std::strtod(field.c_str(), &end);
        return end && *end == '\0';
    }
    bool flag(bool& out) {
        uint64_t n = 0;
        if (!count(n) || n > 1) return false;
        out = n == 1;
        return true;
    }
};

// ---- the origins of the process ----

struct Registry {
    std::string directory;
    std::unordered_map<std::string, std::shared_ptr<IdbOrigin>> origins;
};

Registry& registry() {
    static Registry r;
    return r;
}

/// "https://a.test:8080" -> "https%3A%2F%2Fa.test%3A8080.indexeddb": a file
/// name on every platform that no other origin maps to
std::string fileNameFor(const std::string& origin) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string name;
    for (unsigned char c : origin) {
        if (std::isalnum(c) || c == '.' || c == '-' || c == '_') {
            name += static_cast<char>(c);
        } else {
            name += '%';
            name += kHex[c >> 4];
            name += kHex[c & 15];
        }
    }
    return name + ".indexeddb";
}

}  // namespace

bool IdbRange::contains(const std::string& key) const {
    return !belowRange(*this, key) && !aboveRange(*this, key);
}

IdbOrigin::Index* IdbOrigin::Store::indexById(uint64_t id) {
    for (auto& [name, index] : indexes) {
        if (index.id == id) return &index;
    }
    return nullptr;
}

IdbOrigin::IdbOrigin(std::string path) : path_(std::move(path)) {
    if (path_.empty()) return;
    std::ifstream in(fs::path(path_), std::ios::binary);
    if (!in) return;
    std::stringstream bytes;
    bytes << in.rdbuf();
    if (!deserialize(bytes.str())) {
        std::cerr << "[IndexedDB] unreadable file " << path_ << ", starting empty" << std::endl;
    }
}

IdbOrigin::~IdbOrigin() = default;

// ----------------------------------------------------------------------------
// Clients
// ----------------------------------------------------------------------------

uint64_t IdbOrigin::addClient(std::function<void()> wake) {
    const uint64_t id = nextId_++;
    clients_[id] = std::move(wake);
    return id;
}

void IdbOrigin::removeClient(uint64_t client) {
    if (!clients_.count(client)) return;
    std::vector<uint64_t> ids;
    for (const auto& [id, tx] : transactions_) {
        if (tx.client == client) ids.push_back(id);
    }
    for (uint64_t id : ids) abort(client, id);
    ids.clear();
    for (const auto& [id, connection] : connections_) {
        if (connection.client == client) ids.push_back(id);
    }
    for (uint64_t id : ids) close(client, id);
    ids.clear();
    for (const auto& [id, ticket] : tickets_) {
        if (ticket.client == client) ids.push_back(id);
    }
    for (uint64_t id : ids) dequeue(client, id);
    notices_.erase(std::remove_if(notices_.begin(), notices_.end(), [client](const Notice& n) { return n.client == client; }),
                   notices_.end());
    clients_.erase(client);
    wakeOthers(client);
}

void IdbOrigin::wake(uint64_t client) {
    auto it = clients_.find(client);
    if (it != clients_.end() && it->second) it->second();
}

void IdbOrigin::wakeOthers(uint64_t client) {
    for (const auto& [id, wakeClient] : clients_) {
        if (id != client && wakeClient) wakeClient();
    }
}

// ----------------------------------------------------------------------------
// Databases, connections, the open queue
// ----------------------------------------------------------------------------

std::vector<std::pair<std::string, double>> IdbOrigin::databases() const {
    std::vector<std::pair<std::string, double>> list;
    for (const auto& [name, database] : databases_) {
        if (database.data.version > 0) list.emplace_back(name, database.data.version);
    }
    return list;
}

double IdbOrigin::version(const std::string& name) const {
    auto it = databases_.find(name);
    return it == databases_.end() ? 0 : it->second.data.version;
}

uint64_t IdbOrigin::enqueue(uint64_t client, const std::string& name) {
    if (!clients_.count(client)) return 0;
    const uint64_t id = nextId_++;
    databases_[name].tickets.push_back(id);
    tickets_[id] = Ticket{client, name};
    return id;
}

bool IdbOrigin::isFront(uint64_t ticket) const {
    auto it = tickets_.find(ticket);
    if (it == tickets_.end()) return false;
    auto database = databases_.find(it->second.database);
    return database != databases_.end() && !database->second.tickets.empty() && database->second.tickets.front() == ticket;
}

void IdbOrigin::dequeue(uint64_t client, uint64_t ticket) {
    auto it = tickets_.find(ticket);
    if (it == tickets_.end() || it->second.client != client) return;
    const std::string name = it->second.database;
    tickets_.erase(it);
    auto database = databases_.find(name);
    if (database != databases_.end()) {
        auto& queue = database->second.tickets;
        queue.erase(std::remove(queue.begin(), queue.end(), ticket), queue.end());
    }
    dropIfUnused(name);
    wakeOthers(client);
}

uint64_t IdbOrigin::connect(uint64_t client, const std::string& name) {
    if (!clients_.count(client)) return 0;
    databases_[name];
    const uint64_t id = nextId_++;
    Connection connection;
    connection.client = client;
    connection.database = name;
    connections_[id] = std::move(connection);
    return id;
}

size_t IdbOrigin::otherConnections(const std::string& name, uint64_t connection) const {
    size_t n = 0;
    for (const auto& [id, open] : connections_) {
        if (id != connection && open.database == name) ++n;
    }
    return n;
}

size_t IdbOrigin::notify(uint64_t client, const std::string& name, uint64_t connection, double oldVersion, double newVersion) {
    size_t n = 0;
    std::vector<uint64_t> toWake;
    for (const auto& [id, open] : connections_) {
        if (id == connection || open.database != name || open.closing) continue;
        Notice notice;
        notice.client = open.client;
        notice.database = name;
        notice.notice.connection = id;
        notice.notice.oldVersion = oldVersion;
        notice.notice.newVersion = newVersion;
        notices_.push_back(std::move(notice));
        if (open.client != client) toWake.push_back(open.client);
        ++n;
    }
    for (uint64_t other : toWake) wake(other);
    return n;
}

std::vector<IdbNotice> IdbOrigin::takeNotices(uint64_t client) {
    std::vector<IdbNotice> mine;
    std::vector<Notice> rest;
    for (auto& notice : notices_) {
        if (notice.client == client) mine.push_back(notice.notice);
        else rest.push_back(std::move(notice));
    }
    const bool took = !mine.empty();
    notices_ = std::move(rest);
    // Whoever asked for the version change waits for these to be delivered
    if (took) wakeOthers(client);
    return mine;
}

size_t IdbOrigin::pendingNotices(const std::string& name) const {
    size_t n = 0;
    for (const auto& notice : notices_) {
        if (notice.database == name) ++n;
    }
    return n;
}

bool IdbOrigin::ownsConnection(uint64_t client, uint64_t connection) const {
    auto it = connections_.find(connection);
    return it != connections_.end() && it->second.client == client;
}

void IdbOrigin::setClosing(uint64_t client, uint64_t connection) {
    auto it = connections_.find(connection);
    if (it != connections_.end() && it->second.client == client) it->second.closing = true;
}

void IdbOrigin::close(uint64_t client, uint64_t connection) {
    auto it = connections_.find(connection);
    if (it == connections_.end() || it->second.client != client) return;
    std::vector<uint64_t> ids;
    for (const auto& [id, tx] : transactions_) {
        if (tx.connection == connection) ids.push_back(id);
    }
    for (uint64_t id : ids) abort(client, id);
    const std::string name = it->second.database;
    connections_.erase(connection);
    notices_.erase(std::remove_if(notices_.begin(), notices_.end(),
                                  [connection](const Notice& n) { return n.notice.connection == connection; }),
                   notices_.end());
    dropIfUnused(name);
    wakeOthers(client);
}

bool IdbOrigin::deleteDatabase(uint64_t client, const std::string& name) {
    if (!clients_.count(client)) return false;
    if (otherConnections(name, 0) > 0) return false;
    auto it = databases_.find(name);
    if (it == databases_.end()) return true;
    if (it->second.data.version > 0) dirty_ = true;
    it->second.data = Data{};
    dropIfUnused(name);
    recount();
    return true;
}

void IdbOrigin::dropIfUnused(const std::string& name) {
    auto it = databases_.find(name);
    if (it == databases_.end() || it->second.data.version > 0 || !it->second.tickets.empty()) return;
    if (otherConnections(name, 0) > 0) return;
    databases_.erase(it);
}

void IdbOrigin::recount() {
    size_t total = 0;
    for (const auto& [name, database] : databases_) {
        for (const auto& [storeName, store] : database.data.stores) {
            for (const auto& [key, record] : store.records) total += key.size() + record.value.size();
        }
    }
    bytes_ = total;
}

// ----------------------------------------------------------------------------
// Schema, as a connection sees it
// ----------------------------------------------------------------------------

const IdbOrigin::Store* IdbOrigin::storeOfConnection(uint64_t connection, const std::string& name) const {
    auto open = connections_.find(connection);
    if (open == connections_.end()) return nullptr;
    auto database = databases_.find(open->second.database);
    if (database == databases_.end()) return nullptr;
    auto store = database->second.data.stores.find(name);
    return store == database->second.data.stores.end() ? nullptr : &store->second;
}

std::optional<std::vector<std::string>> IdbOrigin::storeNames(uint64_t connection) const {
    auto open = connections_.find(connection);
    if (open == connections_.end()) return std::nullopt;
    std::vector<std::string> names;
    auto database = databases_.find(open->second.database);
    if (database != databases_.end()) {
        for (const auto& [name, store] : database->second.data.stores) names.push_back(name);
    }
    return names;
}

std::optional<IdbStoreInfo> IdbOrigin::storeInfo(uint64_t connection, const std::string& store) const {
    const Store* found = storeOfConnection(connection, store);
    if (!found) return std::nullopt;
    return IdbStoreInfo{found->keyPath, found->autoIncrement};
}

std::optional<std::vector<std::string>> IdbOrigin::indexNames(uint64_t connection, const std::string& store) const {
    const Store* found = storeOfConnection(connection, store);
    if (!found) return std::nullopt;
    std::vector<std::string> names;
    for (const auto& [name, index] : found->indexes) names.push_back(name);
    return names;
}

std::optional<IdbIndexInfo> IdbOrigin::indexInfo(uint64_t connection, const std::string& store, const std::string& index) const {
    const Store* found = storeOfConnection(connection, store);
    if (!found) return std::nullopt;
    auto it = found->indexes.find(index);
    if (it == found->indexes.end()) return std::nullopt;
    return IdbIndexInfo{it->second.keyPath, it->second.unique, it->second.multiEntry};
}

// ----------------------------------------------------------------------------
// Transactions
// ----------------------------------------------------------------------------

IdbOrigin::Transaction* IdbOrigin::live(uint64_t client, uint64_t transaction) {
    auto it = transactions_.find(transaction);
    return it == transactions_.end() || it->second.client != client ? nullptr : &it->second;
}

const IdbOrigin::Transaction* IdbOrigin::live(uint64_t client, uint64_t transaction) const {
    auto it = transactions_.find(transaction);
    return it == transactions_.end() || it->second.client != client ? nullptr : &it->second;
}

IdbOrigin::Transaction* IdbOrigin::upgrade(uint64_t client, uint64_t transaction) {
    Transaction* tx = live(client, transaction);
    return tx && tx->mode == IdbMode::VersionChange ? tx : nullptr;
}

uint64_t IdbOrigin::begin(uint64_t client, uint64_t connection, IdbMode mode, const std::vector<std::string>& scope) {
    auto open = connections_.find(connection);
    if (open == connections_.end() || open->second.client != client) return 0;
    auto database = databases_.find(open->second.database);
    if (database == databases_.end()) return 0;
    const uint64_t id = nextId_++;
    Transaction tx;
    tx.client = client;
    tx.connection = connection;
    tx.database = open->second.database;
    tx.mode = mode;
    tx.scope.insert(scope.begin(), scope.end());
    if (mode == IdbMode::VersionChange) tx.snapshot = std::make_unique<Data>(database->second.data);
    transactions_.emplace(id, std::move(tx));
    return id;
}

bool IdbOrigin::canStart(uint64_t client, uint64_t transaction) {
    Transaction* tx = live(client, transaction);
    if (!tx) return false;
    if (tx->started) return true;
    for (const auto& [id, other] : transactions_) {
        if (id >= transaction) break;
        if (other.database != tx->database) continue;
        if (tx->mode == IdbMode::ReadOnly && other.mode == IdbMode::ReadOnly) continue;
        bool shares = tx->mode == IdbMode::VersionChange || other.mode == IdbMode::VersionChange;
        for (auto name = tx->scope.begin(); !shares && name != tx->scope.end(); ++name) shares = other.scope.count(*name) > 0;
        if (shares) return false;
    }
    tx->started = true;
    return true;
}

void IdbOrigin::commit(uint64_t client, uint64_t transaction) { finish(client, transaction, true); }

void IdbOrigin::abort(uint64_t client, uint64_t transaction) { finish(client, transaction, false); }

void IdbOrigin::finish(uint64_t client, uint64_t transaction, bool commits) {
    auto it = transactions_.find(transaction);
    if (it == transactions_.end() || it->second.client != client) return;
    if (commits) {
        if (it->second.changed) dirty_ = true;
    } else {
        rollBack(it->second);
    }
    transactions_.erase(it);
    wakeOthers(client);
}

void IdbOrigin::rollBack(Transaction& tx) {
    auto database = databases_.find(tx.database);
    if (database == databases_.end()) return;
    if (tx.snapshot) {
        database->second.data = std::move(*tx.snapshot);
        tx.snapshot.reset();
        recount();
        return;
    }
    if (tx.undo.empty()) return;
    auto& stores = database->second.data.stores;
    for (auto step = tx.undo.rbegin(); step != tx.undo.rend(); ++step) {
        auto found = stores.find(step->store);
        if (found == stores.end()) continue;
        Store& store = found->second;
        switch (step->kind) {
            case Undo::Kind::Record:
                removeRecord(store, step->key);
                if (step->had) insertRecord(store, step->key, std::move(step->old));
                break;
            case Undo::Kind::Generator:
                store.generator = step->generator;
                break;
            case Undo::Kind::Clear:
                store.records = std::move(step->records);
                rebuildIndexes(store);
                break;
        }
    }
    tx.undo.clear();
    recount();
}

IdbOrigin::Store* IdbOrigin::storeOf(Transaction& tx, const std::string& name, bool writes) {
    if (writes && tx.mode == IdbMode::ReadOnly) return nullptr;
    if (tx.mode != IdbMode::VersionChange && !tx.scope.count(name)) return nullptr;
    auto database = databases_.find(tx.database);
    if (database == databases_.end()) return nullptr;
    auto store = database->second.data.stores.find(name);
    return store == database->second.data.stores.end() ? nullptr : &store->second;
}

const IdbOrigin::Store* IdbOrigin::storeOf(const Transaction& tx, const std::string& name) const {
    if (tx.mode != IdbMode::VersionChange && !tx.scope.count(name)) return nullptr;
    auto database = databases_.find(tx.database);
    if (database == databases_.end()) return nullptr;
    auto store = database->second.data.stores.find(name);
    return store == database->second.data.stores.end() ? nullptr : &store->second;
}

// ----------------------------------------------------------------------------
// Schema changes (versionchange transactions)
// ----------------------------------------------------------------------------

bool IdbOrigin::setVersion(uint64_t client, uint64_t transaction, double version) {
    Transaction* tx = upgrade(client, transaction);
    if (!tx || !(version >= 1)) return false;
    databases_[tx->database].data.version = version;
    tx->changed = true;
    return true;
}

bool IdbOrigin::createStore(uint64_t client, uint64_t transaction, const std::string& name, const std::string& keyPath, bool autoIncrement) {
    Transaction* tx = upgrade(client, transaction);
    if (!tx) return false;
    auto& stores = databases_[tx->database].data.stores;
    if (stores.count(name)) return false;
    Store store;
    store.keyPath = keyPath;
    store.autoIncrement = autoIncrement;
    stores.emplace(name, std::move(store));
    tx->changed = true;
    return true;
}

bool IdbOrigin::deleteStore(uint64_t client, uint64_t transaction, const std::string& name) {
    Transaction* tx = upgrade(client, transaction);
    if (!tx) return false;
    if (databases_[tx->database].data.stores.erase(name) == 0) return false;
    recount();
    tx->changed = true;
    return true;
}

bool IdbOrigin::renameStore(uint64_t client, uint64_t transaction, const std::string& from, const std::string& to) {
    Transaction* tx = upgrade(client, transaction);
    if (!tx) return false;
    auto& stores = databases_[tx->database].data.stores;
    if (!stores.count(from) || stores.count(to)) return false;
    auto node = stores.extract(from);
    node.key() = to;
    stores.insert(std::move(node));
    tx->changed = true;
    return true;
}

bool IdbOrigin::createIndex(uint64_t client, uint64_t transaction, const std::string& store, const std::string& name,
                            const std::string& keyPath, bool unique, bool multiEntry) {
    Transaction* tx = upgrade(client, transaction);
    Store* target = tx ? storeOf(*tx, store, true) : nullptr;
    if (!target || target->indexes.count(name)) return false;
    Index index;
    index.id = nextId_++;
    index.keyPath = keyPath;
    index.unique = unique;
    index.multiEntry = multiEntry;
    target->indexes.emplace(name, std::move(index));
    tx->changed = true;
    return true;
}

bool IdbOrigin::deleteIndex(uint64_t client, uint64_t transaction, const std::string& store, const std::string& name) {
    Transaction* tx = upgrade(client, transaction);
    Store* target = tx ? storeOf(*tx, store, true) : nullptr;
    if (!target) return false;
    auto it = target->indexes.find(name);
    if (it == target->indexes.end()) return false;
    const uint64_t id = it->second.id;
    target->indexes.erase(it);
    for (auto& [key, record] : target->records) {
        auto& keys = record.indexKeys;
        keys.erase(std::remove_if(keys.begin(), keys.end(), [id](const std::pair<uint64_t, std::string>& k) { return k.first == id; }),
                   keys.end());
    }
    tx->changed = true;
    return true;
}

bool IdbOrigin::renameIndex(uint64_t client, uint64_t transaction, const std::string& store, const std::string& from, const std::string& to) {
    Transaction* tx = upgrade(client, transaction);
    Store* target = tx ? storeOf(*tx, store, true) : nullptr;
    if (!target || !target->indexes.count(from) || target->indexes.count(to)) return false;
    auto node = target->indexes.extract(from);
    node.key() = to;
    target->indexes.insert(std::move(node));
    tx->changed = true;
    return true;
}

IdbPut IdbOrigin::addIndexKey(uint64_t client, uint64_t transaction, const std::string& store, const std::string& index,
                              const std::string& key, const std::string& primaryKey) {
    Transaction* tx = upgrade(client, transaction);
    Store* target = tx ? storeOf(*tx, store, true) : nullptr;
    if (!target) return IdbPut::Failed;
    auto found = target->indexes.find(index);
    auto record = target->records.find(primaryKey);
    if (found == target->indexes.end() || record == target->records.end()) return IdbPut::Failed;
    Index& into = found->second;
    if (into.unique) {
        for (auto entry = into.entries.lower_bound(Entry(key, std::string())); entry != into.entries.end() && entry->first == key; ++entry) {
            if (entry->second != primaryKey) return IdbPut::NotUnique;
        }
    }
    if (into.entries.emplace(key, primaryKey).second) record->second.indexKeys.emplace_back(into.id, key);
    tx->changed = true;
    return IdbPut::Stored;
}

// ----------------------------------------------------------------------------
// Records
// ----------------------------------------------------------------------------

void IdbOrigin::insertRecord(Store& store, const std::string& key, Record record) {
    for (const auto& [id, indexKey] : record.indexKeys) {
        if (Index* index = store.indexById(id)) index->entries.emplace(indexKey, key);
    }
    bytes_ += key.size() + record.value.size();
    store.records[key] = std::move(record);
}

void IdbOrigin::removeRecord(Store& store, const std::string& key) {
    auto it = store.records.find(key);
    if (it == store.records.end()) return;
    for (const auto& [id, indexKey] : it->second.indexKeys) {
        if (Index* index = store.indexById(id)) index->entries.erase(Entry(indexKey, key));
    }
    const size_t size = key.size() + it->second.value.size();
    bytes_ = bytes_ > size ? bytes_ - size : 0;
    store.records.erase(it);
}

void IdbOrigin::rebuildIndexes(Store& store) {
    for (auto& [name, index] : store.indexes) index.entries.clear();
    for (const auto& [key, record] : store.records) {
        for (const auto& [id, indexKey] : record.indexKeys) {
            if (Index* index = store.indexById(id)) index->entries.emplace(indexKey, key);
        }
    }
}

IdbPut IdbOrigin::put(uint64_t client, uint64_t transaction, const std::string& store, const std::string& key, const std::string& value,
                      bool noOverwrite, const std::vector<std::pair<std::string, std::string>>& indexKeys) {
    Transaction* tx = live(client, transaction);
    Store* target = tx ? storeOf(*tx, store, true) : nullptr;
    if (!target || key.empty()) return IdbPut::Failed;
    auto existing = target->records.find(key);
    if (existing != target->records.end() && noOverwrite) return IdbPut::KeyExists;

    std::vector<std::pair<uint64_t, std::string>> keys;
    for (const auto& [indexName, indexKey] : indexKeys) {
        auto found = target->indexes.find(indexName);
        if (found == target->indexes.end()) continue;
        const Index& index = found->second;
        if (index.unique) {
            for (auto entry = index.entries.lower_bound(Entry(indexKey, std::string()));
                 entry != index.entries.end() && entry->first == indexKey; ++entry) {
                if (entry->second != key) return IdbPut::NotUnique;
            }
        }
        keys.emplace_back(index.id, indexKey);
    }

    const size_t oldBytes = existing != target->records.end() ? key.size() + existing->second.value.size() : 0;
    const size_t newBytes = key.size() + value.size();
    const size_t others = bytes_ > oldBytes ? bytes_ - oldBytes : 0;
    if (newBytes > oldBytes && others + newBytes > quota_) return IdbPut::QuotaExceeded;

    if (tx->mode != IdbMode::VersionChange) {
        Undo step;
        step.kind = Undo::Kind::Record;
        step.store = store;
        step.key = key;
        step.had = existing != target->records.end();
        if (step.had) step.old = existing->second;
        tx->undo.push_back(std::move(step));
    }
    removeRecord(*target, key);
    Record record;
    record.value = value;
    record.indexKeys = std::move(keys);
    insertRecord(*target, key, std::move(record));
    tx->changed = true;
    return IdbPut::Stored;
}

std::optional<IdbFound> IdbOrigin::seek(uint64_t client, uint64_t transaction, const std::string& store, const std::string& index,
                                        const IdbRange& range, IdbDirection direction, const std::string& positionKey,
                                        const std::string& positionPrimary, const std::string& targetKey,
                                        const std::string& targetPrimary, bool wantValue) const {
    const Transaction* tx = live(client, transaction);
    const Store* source = tx ? storeOf(*tx, store) : nullptr;
    if (!source) return std::nullopt;
    const bool forward = direction == IdbDirection::Next || direction == IdbDirection::NextUnique;
    const bool unique = direction == IdbDirection::NextUnique || direction == IdbDirection::PrevUnique;
    IdbFound found;

    if (index.empty()) {
        const auto& records = source->records;
        auto at = records.end();
        if (forward) {
            // The record is at or after each of these
            std::string from;
            if (!range.lower.empty()) from = range.lowerOpen ? justAfter(range.lower) : range.lower;
            if (!targetKey.empty() && targetKey > from) from = targetKey;
            if (!positionKey.empty()) {
                std::string past = justAfter(positionKey);
                if (past > from) from = std::move(past);
            }
            at = records.lower_bound(from);
            if (at == records.end() || aboveRange(range, at->first)) return std::nullopt;
        } else {
            // The record is before each of these
            bool bounded = false;
            std::string before;
            auto limit = [&](std::string text) {
                if (!bounded || text < before) before = std::move(text);
                bounded = true;
            };
            if (!range.upper.empty()) limit(range.upperOpen ? range.upper : justAfter(range.upper));
            if (!targetKey.empty()) limit(justAfter(targetKey));
            if (!positionKey.empty()) limit(positionKey);
            at = bounded ? records.lower_bound(before) : records.end();
            if (at == records.begin()) return std::nullopt;
            --at;
            if (belowRange(range, at->first)) return std::nullopt;
        }
        found.key = at->first;
        found.primaryKey = at->first;
        if (wantValue) found.value = at->second.value;
        return found;
    }

    auto named = source->indexes.find(index);
    if (named == source->indexes.end()) return std::nullopt;
    const auto& entries = named->second.entries;
    auto at = entries.end();
    if (forward) {
        Entry from;
        auto raise = [&](Entry entry) {
            if (entry > from) from = std::move(entry);
        };
        if (!range.lower.empty()) raise(Entry(range.lowerOpen ? justAfter(range.lower) : range.lower, std::string()));
        if (!targetKey.empty()) raise(Entry(targetKey, targetPrimary));
        if (!positionKey.empty()) {
            // Past the cursor's record, or with a unique direction past its key
            raise(unique ? Entry(justAfter(positionKey), std::string()) : Entry(positionKey, justAfter(positionPrimary)));
        }
        at = entries.lower_bound(from);
        if (at == entries.end() || aboveRange(range, at->first)) return std::nullopt;
    } else {
        bool bounded = false;
        Entry before;
        auto limit = [&](Entry entry) {
            if (!bounded || entry < before) before = std::move(entry);
            bounded = true;
        };
        if (!range.upper.empty()) limit(Entry(range.upperOpen ? range.upper : justAfter(range.upper), std::string()));
        if (!targetKey.empty()) {
            limit(targetPrimary.empty() ? Entry(justAfter(targetKey), std::string()) : Entry(targetKey, justAfter(targetPrimary)));
        }
        if (!positionKey.empty()) limit(unique ? Entry(positionKey, std::string()) : Entry(positionKey, positionPrimary));
        at = bounded ? entries.lower_bound(before) : entries.end();
        if (at == entries.begin()) return std::nullopt;
        --at;
        if (belowRange(range, at->first)) return std::nullopt;
        // The first record of that key
        if (unique) at = entries.lower_bound(Entry(at->first, std::string()));
    }
    found.key = at->first;
    found.primaryKey = at->second;
    if (wantValue) {
        auto record = source->records.find(at->second);
        if (record != source->records.end()) found.value = record->second.value;
    }
    return found;
}

std::optional<std::vector<std::string>> IdbOrigin::getAll(uint64_t client, uint64_t transaction, const std::string& store,
                                                          const std::string& index, const IdbRange& range, size_t count,
                                                          bool keys) const {
    const Transaction* tx = live(client, transaction);
    const Store* source = tx ? storeOf(*tx, store) : nullptr;
    if (!source) return std::nullopt;
    std::vector<std::string> out;
    if (index.empty()) {
        auto at = range.lower.empty() ? source->records.begin()
                                      : range.lowerOpen ? source->records.upper_bound(range.lower)
                                                        : source->records.lower_bound(range.lower);
        for (; at != source->records.end() && !aboveRange(range, at->first); ++at) {
            out.push_back(keys ? at->first : at->second.value);
            if (count != 0 && out.size() >= count) break;
        }
        return out;
    }
    auto named = source->indexes.find(index);
    if (named == source->indexes.end()) return std::nullopt;
    const auto& entries = named->second.entries;
    auto at = range.lower.empty() ? entries.begin()
                                  : entries.lower_bound(Entry(range.lowerOpen ? justAfter(range.lower) : range.lower, std::string()));
    for (; at != entries.end() && !aboveRange(range, at->first); ++at) {
        if (keys) {
            out.push_back(at->second);
        } else {
            auto record = source->records.find(at->second);
            out.push_back(record == source->records.end() ? std::string() : record->second.value);
        }
        if (count != 0 && out.size() >= count) break;
    }
    return out;
}

size_t IdbOrigin::count(uint64_t client, uint64_t transaction, const std::string& store, const std::string& index,
                        const IdbRange& range) const {
    const Transaction* tx = live(client, transaction);
    const Store* source = tx ? storeOf(*tx, store) : nullptr;
    if (!source) return 0;
    size_t n = 0;
    if (index.empty()) {
        auto at = range.lower.empty() ? source->records.begin()
                                      : range.lowerOpen ? source->records.upper_bound(range.lower)
                                                        : source->records.lower_bound(range.lower);
        for (; at != source->records.end() && !aboveRange(range, at->first); ++at) ++n;
        return n;
    }
    auto named = source->indexes.find(index);
    if (named == source->indexes.end()) return 0;
    const auto& entries = named->second.entries;
    auto at = range.lower.empty() ? entries.begin()
                                  : entries.lower_bound(Entry(range.lowerOpen ? justAfter(range.lower) : range.lower, std::string()));
    for (; at != entries.end() && !aboveRange(range, at->first); ++at) ++n;
    return n;
}

bool IdbOrigin::remove(uint64_t client, uint64_t transaction, const std::string& store, const IdbRange& range) {
    Transaction* tx = live(client, transaction);
    Store* target = tx ? storeOf(*tx, store, true) : nullptr;
    if (!target) return false;
    std::vector<std::string> keys;
    auto at = range.lower.empty() ? target->records.begin()
                                  : range.lowerOpen ? target->records.upper_bound(range.lower)
                                                    : target->records.lower_bound(range.lower);
    for (; at != target->records.end() && !aboveRange(range, at->first); ++at) keys.push_back(at->first);
    for (const std::string& key : keys) {
        if (tx->mode != IdbMode::VersionChange) {
            Undo step;
            step.kind = Undo::Kind::Record;
            step.store = store;
            step.key = key;
            step.had = true;
            step.old = target->records[key];
            tx->undo.push_back(std::move(step));
        }
        removeRecord(*target, key);
    }
    if (!keys.empty()) tx->changed = true;
    return true;
}

bool IdbOrigin::clear(uint64_t client, uint64_t transaction, const std::string& store) {
    Transaction* tx = live(client, transaction);
    Store* target = tx ? storeOf(*tx, store, true) : nullptr;
    if (!target) return false;
    if (target->records.empty()) return true;
    size_t size = 0;
    for (const auto& [key, record] : target->records) size += key.size() + record.value.size();
    bytes_ = bytes_ > size ? bytes_ - size : 0;
    for (auto& [name, index] : target->indexes) index.entries.clear();
    if (tx->mode != IdbMode::VersionChange) {
        Undo step;
        step.kind = Undo::Kind::Clear;
        step.store = store;
        step.records = std::move(target->records);
        tx->undo.push_back(std::move(step));
    }
    target->records.clear();
    tx->changed = true;
    return true;
}

double IdbOrigin::generator(uint64_t client, uint64_t transaction, const std::string& store) const {
    const Transaction* tx = live(client, transaction);
    const Store* source = tx ? storeOf(*tx, store) : nullptr;
    return source ? source->generator : 0;
}

void IdbOrigin::setGenerator(uint64_t client, uint64_t transaction, const std::string& store, double next) {
    Transaction* tx = live(client, transaction);
    Store* target = tx ? storeOf(*tx, store, true) : nullptr;
    if (!target || !(next >= 1)) return;
    if (tx->mode != IdbMode::VersionChange) {
        Undo step;
        step.kind = Undo::Kind::Generator;
        step.store = store;
        step.generator = target->generator;
        tx->undo.push_back(std::move(step));
    }
    target->generator = next;
    tx->changed = true;
}

// ----------------------------------------------------------------------------
// The file
// ----------------------------------------------------------------------------

// The header line, the number of databases, then per database: name,
// version, the number of stores, and per store: name, key path,
// autoIncrement, the generator's next number, its indexes (id, name, key
// path, unique, multiEntry) and its records (key, value, and per index key
// the index id and the key). A database that is only being made (version 0)
// is not written.
std::string IdbOrigin::serialize() const {
    std::string out = kFileHeader;
    uint64_t existing = 0;
    for (const auto& [name, database] : databases_) {
        if (database.data.version > 0) ++existing;
    }
    putCount(out, existing);
    for (const auto& [name, database] : databases_) {
        if (!(database.data.version > 0)) continue;
        putText(out, name);
        putNumber(out, database.data.version);
        putCount(out, database.data.stores.size());
        for (const auto& [storeName, store] : database.data.stores) {
            putText(out, storeName);
            putText(out, store.keyPath);
            putCount(out, store.autoIncrement ? 1 : 0);
            putNumber(out, store.generator);
            putCount(out, store.indexes.size());
            for (const auto& [indexName, index] : store.indexes) {
                putCount(out, index.id);
                putText(out, indexName);
                putText(out, index.keyPath);
                putCount(out, index.unique ? 1 : 0);
                putCount(out, index.multiEntry ? 1 : 0);
            }
            putCount(out, store.records.size());
            for (const auto& [key, record] : store.records) {
                putText(out, key);
                putText(out, record.value);
                putCount(out, record.indexKeys.size());
                for (const auto& [id, indexKey] : record.indexKeys) {
                    putCount(out, id);
                    putText(out, indexKey);
                }
            }
        }
    }
    return out;
}

bool IdbOrigin::deserialize(const std::string& bytes) {
    const size_t headerSize = sizeof(kFileHeader) - 1;
    if (bytes.compare(0, headerSize, kFileHeader) != 0) return false;
    Reader in{bytes, headerSize};
    std::map<std::string, Data> loaded;
    uint64_t highestId = 0;
    uint64_t databaseCount = 0;
    if (!in.count(databaseCount)) return false;
    for (uint64_t d = 0; d < databaseCount; ++d) {
        std::string name;
        Data data;
        uint64_t storeCount = 0;
        if (!in.text(name) || !in.number(data.version) || !(data.version >= 1) || !in.count(storeCount)) return false;
        for (uint64_t s = 0; s < storeCount; ++s) {
            std::string storeName;
            Store store;
            uint64_t indexCount = 0, recordCount = 0;
            if (!in.text(storeName) || !in.text(store.keyPath) || !in.flag(store.autoIncrement) || !in.number(store.generator) ||
                !(store.generator >= 1) || !in.count(indexCount)) {
                return false;
            }
            for (uint64_t i = 0; i < indexCount; ++i) {
                std::string indexName;
                Index index;
                if (!in.count(index.id) || !in.text(indexName) || !in.text(index.keyPath) || !in.flag(index.unique) ||
                    !in.flag(index.multiEntry)) {
                    return false;
                }
                highestId = std::max(highestId, index.id);
                store.indexes.emplace(std::move(indexName), std::move(index));
            }
            if (!in.count(recordCount)) return false;
            for (uint64_t r = 0; r < recordCount; ++r) {
                std::string key;
                Record record;
                uint64_t keyCount = 0;
                if (!in.text(key) || key.empty() || !in.text(record.value) || !in.count(keyCount)) return false;
                for (uint64_t k = 0; k < keyCount; ++k) {
                    uint64_t id = 0;
                    std::string indexKey;
                    if (!in.count(id) || !in.text(indexKey)) return false;
                    record.indexKeys.emplace_back(id, std::move(indexKey));
                }
                store.records.emplace(std::move(key), std::move(record));
            }
            rebuildIndexes(store);
            data.stores.emplace(std::move(storeName), std::move(store));
        }
        loaded.emplace(std::move(name), std::move(data));
    }
    if (in.at != bytes.size()) return false;

    // The databases that exist are replaced; one being opened keeps its queue
    for (auto& [name, database] : databases_) database.data = Data{};
    for (auto& [name, data] : loaded) databases_[name].data = std::move(data);
    std::vector<std::string> names;
    for (const auto& [name, database] : databases_) names.push_back(name);
    for (const std::string& name : names) dropIfUnused(name);
    if (nextId_ <= highestId) nextId_ = highestId + 1;
    recount();
    return true;
}

bool IdbOrigin::hasUncommittedChanges() const {
    for (const auto& [id, tx] : transactions_) {
        if (tx.changed) return true;
    }
    return false;
}

void IdbOrigin::abortUncommitted() {
    std::vector<std::pair<uint64_t, uint64_t>> changed;  // (client, transaction)
    for (const auto& [id, tx] : transactions_) {
        if (tx.changed) changed.emplace_back(tx.client, id);
    }
    // The newest first: each undoes its own changes on top of the older ones'
    for (auto it = changed.rbegin(); it != changed.rend(); ++it) abort(it->first, it->second);
}

bool IdbOrigin::save() {
    if (path_.empty()) {
        dirty_ = false;
        return true;
    }
    std::error_code ec;
    const fs::path path(path_);
    const fs::path dir = path.parent_path();
    if (!dir.empty() && fs::create_directories(dir, ec)) fs::permissions(dir, fs::perms::owner_all, fs::perm_options::replace, ec);
    fs::path temp = path;
    temp += ".tmp";
    {
        const std::string bytes = serialize();
#ifdef _WIN32
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!out) return false;
#else
        // Readable by the user only: other local accounts must not see site data
        int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0) return false;
        ::fchmod(fd, 0600);
        size_t off = 0;
        while (off < bytes.size()) {
            ssize_t n = ::write(fd, bytes.data() + off, bytes.size() - off);
            if (n <= 0) {
                ::close(fd);
                fs::remove(temp, ec);
                return false;
            }
            off += static_cast<size_t>(n);
        }
        ::close(fd);
#endif
    }
    // Replace in one step: a crash mid-write leaves the old file
    fs::rename(temp, path, ec);
    if (ec) {
        fs::remove(path, ec);
        fs::rename(temp, path, ec);
        if (ec) return false;
    }
    dirty_ = false;
    lastSave_ = Clock::now();
    return true;
}

// ----------------------------------------------------------------------------
// The process-wide origins
// ----------------------------------------------------------------------------

void setIndexedDbDirectory(const std::string& directory) {
    flushIndexedDb(true);
    registry().directory = directory;
    registry().origins.clear();
}

std::shared_ptr<IdbOrigin> idbOriginFor(const std::string& origin) {
    if (origin.empty()) return std::make_shared<IdbOrigin>();
    auto& origins = registry().origins;
    auto it = origins.find(origin);
    if (it != origins.end()) return it->second;
    std::string path;
    if (!registry().directory.empty()) path = (fs::path(registry().directory) / fileNameFor(origin)).string();
    auto made = std::make_shared<IdbOrigin>(std::move(path));
    origins.emplace(origin, made);
    return made;
}

void flushIndexedDb(bool force) {
    auto& origins = registry().origins;
    const auto now = Clock::now();
    for (auto it = origins.begin(); it != origins.end();) {
        IdbOrigin& origin = *it->second;
        const bool due = origin.dirty() && !registry().directory.empty() &&
                         (force || now - origin.lastSave() >= std::chrono::seconds(1));
        if (due && force) origin.abortUncommitted();
        if (due && !origin.hasUncommittedChanges()) {
            if (!origin.save()) std::cerr << "[IndexedDB] could not write the databases of " << it->first << std::endl;
        }
        // What no page uses and the disk has is read again when a page asks
        const bool kept = !registry().directory.empty() && !origin.dirty();
        if (kept && !origin.hasClients() && it->second.use_count() == 1) it = origins.erase(it);
        else ++it;
    }
}

void resetIndexedDbForTesting() {
    registry().origins.clear();
}

} // namespace Zepra::WebCore
