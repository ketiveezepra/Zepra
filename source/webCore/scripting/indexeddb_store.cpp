// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file indexeddb_store.cpp
 * @brief The databases of an origin: records in key order, indexes,
 *        transactions with undo, the open queue, and the file they are kept in.
 */

#include "scripting/indexeddb_store.hpp"

#include "scripting/webcrypto_algorithms.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <limits>

#include "zepra/os/fs.h"

namespace Zepra::WebCore {

namespace {

using Clock = std::chrono::steady_clock;
using Entry = std::pair<std::string, std::string>;  // (index key, store key)

const char kFileHeader[] = "ZepraIndexedDB 1\n";

// What a database, a store or an index takes besides its texts, a store name
// in a transaction's scope, and the note that a record was not there before.
// Counted, as there may be very many small ones.
constexpr size_t kObjectOverhead = 256;
constexpr size_t kScopeOverhead = 64;
constexpr size_t kUndoOverhead = 128;

constexpr size_t kMaxFileName = 200;   // (255 bytes are allowed; ".indexeddb.tmp" comes after it)
const char kBadSuffix[] = ".bad";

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

/// The key with everything but letters, digits, '.', '-' and '_' escaped:
/// "https://a.test:8080" -> "https%3A%2F%2Fa.test%3A8080"
std::string escaped(const std::string& key) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string name;
    for (unsigned char c : key) {
        if (std::isalnum(c) || c == '.' || c == '-' || c == '_') {
            name += static_cast<char>(c);
        } else {
            name += '%';
            name += kHex[c >> 4];
            name += kHex[c & 15];
        }
    }
    return name;
}

/// The beginning of a long escaped name, '~', which no escaped name has, and the key's SHA-256
std::string shortened(std::string name, const std::string& key) {
    static const char kHex[] = "0123456789ABCDEF";
    const auto digest = WebCrypto::digest(WebCrypto::Hash::Sha256, {key.begin(), key.end()});
    name.resize(kMaxFileName - 1 - 2 * digest.size());
    name += '~';
    for (const uint8_t byte : digest) {
        name += kHex[byte >> 4];
        name += kHex[byte & 15];
    }
    return name;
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

void IdbOrigin::Store::rebuildIndexes() {
    for (auto& [name, index] : indexes) index.entries.clear();
    for (const auto& [key, record] : records) {
        for (const auto& [id, indexKey] : record.indexKeys) {
            if (Index* index = indexById(id)) index->entries.emplace(indexKey, key);
        }
    }
}

IdbOrigin::IdbOrigin(std::string path) : path_(std::move(path)) {
    if (path_.empty() || !zepra::os::exists(path_)) return;
    std::string bytes;
    if (!zepra::os::readFile(path_, bytes)) {
        keepsFile_ = true;
        std::cerr << "[IndexedDB] cannot read " << path_ << ": what is stored now is not kept" << std::endl;
        return;
    }
    if (deserialize(bytes)) return;
    keepsFile_ = !zepra::os::rename(path_, path_ + kBadSuffix);
    std::cerr << "[IndexedDB] damaged file " << path_ << ", starting empty" << std::endl;
}

IdbOrigin::~IdbOrigin() = default;

// ----------------------------------------------------------------------------
// Clients
// ----------------------------------------------------------------------------

uint64_t IdbOrigin::addClient(std::function<void()> wake) {
    const uint64_t id = nextId_++;
    clients_[id].wake = std::move(wake);
    return id;
}

void IdbOrigin::removeClient(uint64_t client) {
    if (!clients_.count(client)) return;
    // One pass over each of what the origin has: a client may have thousands
    std::vector<uint64_t> ids;
    for (const auto& [id, tx] : transactions_) {
        if (tx.client == client) ids.push_back(id);
    }
    for (uint64_t id : ids) finish(client, id, false);
    std::set<std::string> left, inUse, queued;
    for (auto it = connections_.begin(); it != connections_.end();) {
        const bool mine = it->second.client == client;
        (mine ? left : inUse).insert(it->second.database);
        it = mine ? connections_.erase(it) : std::next(it);
    }
    for (auto it = tickets_.begin(); it != tickets_.end();) {
        const bool mine = it->second.client == client;
        if (mine) queued.insert(it->second.database);
        it = mine ? tickets_.erase(it) : std::next(it);
    }
    for (const std::string& name : queued) {
        auto database = databases_.find(name);
        if (database == databases_.end()) continue;
        std::erase_if(database->second.tickets, [this](uint64_t ticket) { return !tickets_.count(ticket); });
    }
    left.merge(queued);
    for (const std::string& name : left) {
        auto database = databases_.find(name);
        if (database != databases_.end() && database->second.data.version == 0 && database->second.tickets.empty() && !inUse.count(name))
            databases_.erase(database);
    }
    std::erase_if(notices_, [client](const Notice& n) { return n.client == client; });
    clients_.erase(client);
    wakeOthers(client);
}

void IdbOrigin::wake(uint64_t client) {
    auto it = clients_.find(client);
    if (it == clients_.end()) return;
    // A copy: the call may remove the client
    const std::function<void()> call = it->second.wake;
    if (call) call();
}

void IdbOrigin::wakeOthers(uint64_t client) {
    std::vector<uint64_t> ids;
    for (const auto& [id, other] : clients_) {
        if (id != client && other.wake) ids.push_back(id);
    }
    for (uint64_t id : ids) wake(id);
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
    auto owner = clients_.find(client);
    if (owner == clients_.end() || owner->second.tickets >= limits_.tickets) return 0;
    ++owner->second.tickets;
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

bool IdbOrigin::ownsTicket(uint64_t client, uint64_t ticket) const {
    auto it = tickets_.find(ticket);
    return it != tickets_.end() && it->second.client == client;
}

bool IdbOrigin::holdsFront(uint64_t client, const std::string& name) const {
    auto database = databases_.find(name);
    return database != databases_.end() && !database->second.tickets.empty() &&
           ownsTicket(client, database->second.tickets.front());
}

void IdbOrigin::dequeue(uint64_t client, uint64_t ticket) {
    if (!ownsTicket(client, ticket)) return;
    leave(client, ticket);
    wakeOthers(client);
}

void IdbOrigin::leave(uint64_t client, uint64_t ticket) {
    auto it = tickets_.find(ticket);
    if (it == tickets_.end() || it->second.client != client) return;
    const std::string name = it->second.database;
    tickets_.erase(it);
    if (auto owner = clients_.find(client); owner != clients_.end()) --owner->second.tickets;
    auto database = databases_.find(name);
    if (database != databases_.end()) {
        auto& queue = database->second.tickets;
        queue.erase(std::remove(queue.begin(), queue.end(), ticket), queue.end());
    }
    dropIfUnused(name);
}

uint64_t IdbOrigin::connect(uint64_t client, const std::string& name) {
    auto owner = clients_.find(client);
    if (owner == clients_.end() || owner->second.connections >= limits_.connections) return 0;
    ++owner->second.connections;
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
    // What still waits there is out of date
    notices_.erase(std::remove_if(notices_.begin(), notices_.end(),
                                  [&](const Notice& n) {
                                      return !n.notice.closed && n.database == name && n.notice.connection != connection;
                                  }),
                   notices_.end());
    size_t n = 0;
    std::set<uint64_t> toWake;
    for (const auto& [id, open] : connections_) {
        if (id == connection || open.database != name || open.closing) continue;
        Notice notice;
        notice.client = open.client;
        notice.database = name;
        notice.notice.connection = id;
        notice.notice.oldVersion = oldVersion;
        notice.notice.newVersion = newVersion;
        notices_.push_back(std::move(notice));
        if (open.client != client) toWake.insert(open.client);
        ++n;
    }
    for (uint64_t other : toWake) wake(other);
    return n;
}

std::vector<IdbNotice> IdbOrigin::takeNotices(uint64_t client) {
    std::vector<IdbNotice> mine;
    for (Notice& notice : notices_) {
        if (notice.client != client || notice.taken) continue;
        notice.taken = true;
        mine.push_back(notice.notice);
    }
    // Nobody waits for the news of a closed connection
    notices_.erase(std::remove_if(notices_.begin(), notices_.end(), [](const Notice& n) { return n.taken && n.notice.closed; }),
                   notices_.end());
    return mine;
}

void IdbOrigin::noticesDone(uint64_t client) {
    const auto done = std::remove_if(notices_.begin(), notices_.end(), [client](const Notice& n) { return n.client == client && n.taken; });
    if (done == notices_.end()) return;
    notices_.erase(done, notices_.end());
    // Whoever asked for the version change waits for this
    wakeOthers(client);
}

size_t IdbOrigin::pendingNotices(const std::string& name) const {
    size_t n = 0;
    for (const auto& notice : notices_) {
        if (!notice.notice.closed && notice.database == name) ++n;
    }
    return n;
}

bool IdbOrigin::ownsConnection(uint64_t client, uint64_t connection) const {
    auto it = connections_.find(connection);
    return it != connections_.end() && it->second.client == client;
}

std::string IdbOrigin::databaseOf(uint64_t connection) const {
    auto it = connections_.find(connection);
    return it == connections_.end() ? std::string() : it->second.database;
}

void IdbOrigin::setClosing(uint64_t client, uint64_t connection) {
    auto it = connections_.find(connection);
    if (it != connections_.end() && it->second.client == client) it->second.closing = true;
}

void IdbOrigin::close(uint64_t client, uint64_t connection) {
    if (!ownsConnection(client, connection)) return;
    drop(client, connection);
    wakeOthers(client);
}

void IdbOrigin::drop(uint64_t client, uint64_t connection) {
    auto it = connections_.find(connection);
    if (it == connections_.end() || it->second.client != client) return;
    std::vector<uint64_t> ids;
    for (const auto& [id, tx] : transactions_) {
        if (tx.connection == connection) ids.push_back(id);
    }
    for (uint64_t id : ids) finish(client, id, false);
    const std::string name = it->second.database;
    connections_.erase(it);
    if (auto owner = clients_.find(client); owner != clients_.end()) --owner->second.connections;
    notices_.erase(std::remove_if(notices_.begin(), notices_.end(),
                                  [connection](const Notice& n) { return n.notice.connection == connection; }),
                   notices_.end());
    dropIfUnused(name);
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

void IdbOrigin::clearAll() {
    // (nothing is undone: what it would restore goes too)
    transactions_.clear();
    undoBytes_ = 0;
    notices_.clear();
    for (const auto& [id, connection] : connections_) {
        Notice notice;
        notice.client = connection.client;
        notice.database = connection.database;
        notice.notice.connection = id;
        notice.notice.closed = true;
        notices_.push_back(std::move(notice));
    }
    connections_.clear();
    for (auto& [id, client] : clients_) client.connections = client.transactions = client.scopeBytes = 0;
    std::vector<std::string> names;
    for (auto& [name, database] : databases_) {
        database.data = Data{};
        names.push_back(name);
    }
    for (const std::string& name : names) dropIfUnused(name);
    recount();

    dirty_ = false;
    failedSaves_ = 0;
    nextSave_ = {};
    if (!path_.empty()) {
        zepra::os::remove(path_ + kBadSuffix);
        if (!zepra::os::exists(path_) || zepra::os::remove(path_)) keepsFile_ = false;
        else dirty_ = true;   // then it is written over
    }
    wakeOthers(0);
}

void IdbOrigin::dropIfUnused(const std::string& name) {
    auto it = databases_.find(name);
    if (it == databases_.end() || it->second.data.version > 0 || !it->second.tickets.empty()) return;
    if (otherConnections(name, 0) > 0) return;
    databases_.erase(it);
}

IdbOrigin::Bytes IdbOrigin::bytesOf(const std::string& name, const Data& data) {
    Bytes bytes;
    if (data.version > 0) bytes.inIndexes += name.size() + kObjectOverhead;
    for (const auto& [storeName, store] : data.stores) {
        bytes.inIndexes += storeName.size() + store.keyPath.size() + kObjectOverhead;
        for (const auto& [key, record] : store.records) bytes.values += key.size() + record.value.size();
        for (const auto& [indexName, index] : store.indexes) {
            bytes.inIndexes += indexName.size() + index.keyPath.size() + kObjectOverhead;
            for (const auto& [indexKey, key] : index.entries) bytes.inIndexes += indexKey.size() + key.size();
        }
    }
    return bytes;
}

void IdbOrigin::recount() {
    bytes_ = indexBytes_ = 0;
    for (const auto& [name, database] : databases_) {
        const Bytes bytes = bytesOf(name, database.data);
        bytes_ += bytes.values;
        indexBytes_ += bytes.inIndexes;
    }
}

bool IdbOrigin::roomForNames(size_t bytes) const {
    return bytes <= limits_.indexBytes && indexBytes_ <= limits_.indexBytes - bytes;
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
    auto owner = clients_.find(client);
    if (database == databases_.end() || owner == clients_.end()) return 0;
    size_t scopeBytes = 0;
    for (const std::string& name : scope) scopeBytes += name.size() + kScopeOverhead;
    if (owner->second.transactions >= limits_.transactions || owner->second.scopeBytes + scopeBytes > limits_.scopeBytes) return 0;
    size_t copied = 0;
    if (mode == IdbMode::VersionChange) {
        const Bytes bytes = bytesOf(database->first, database->second.data);
        copied = bytes.values + bytes.inIndexes;
        // (one copy there may always be: a full database could not be upgraded else)
        if (copied && undoBytes_ && undoBytes_ + copied > limits_.undoBytes) return 0;
        undoBytes_ += copied;
    }
    ++owner->second.transactions;
    owner->second.scopeBytes += scopeBytes;
    const uint64_t id = nextId_++;
    Transaction tx;
    tx.client = client;
    tx.connection = connection;
    tx.database = open->second.database;
    tx.mode = mode;
    tx.scope.insert(scope.begin(), scope.end());
    tx.scopeBytes = scopeBytes;
    tx.undoBytes = copied;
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

bool IdbOrigin::isStarted(uint64_t client, uint64_t transaction) const {
    const Transaction* tx = live(client, transaction);
    return tx && tx->started;
}

bool IdbOrigin::hasTransactions(const std::string& name) const {
    return std::any_of(transactions_.begin(), transactions_.end(), [&](const auto& entry) { return entry.second.database == name; });
}

bool IdbOrigin::commit(uint64_t client, uint64_t transaction) {
    if (!finish(client, transaction, true)) return false;
    wakeOthers(client);
    return true;
}

void IdbOrigin::abort(uint64_t client, uint64_t transaction) {
    if (finish(client, transaction, false)) wakeOthers(client);
}

bool IdbOrigin::finish(uint64_t client, uint64_t transaction, bool commits) {
    auto it = transactions_.find(transaction);
    if (it == transactions_.end() || it->second.client != client) return false;
    if (commits) {
        if (it->second.changed) dirty_ = true;
    } else {
        rollBack(it->second);
    }
    undoBytes_ -= it->second.undoBytes;
    if (auto owner = clients_.find(client); owner != clients_.end()) {
        --owner->second.transactions;
        owner->second.scopeBytes -= it->second.scopeBytes;
    }
    transactions_.erase(it);
    return true;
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
    auto& stores = database->second.data.stores;
    for (auto& [storeName, undo] : tx.undo) {
        auto found = stores.find(storeName);
        if (found == stores.end()) continue;
        Store& store = found->second;
        for (auto& [key, old] : undo.records) {
            if (store.records.count(key)) takeRecord(store, key);
            if (old) insertRecord(store, key, std::move(*old));
        }
        if (undo.generator) store.generator = *undo.generator;
    }
    tx.undo.clear();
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
    Data& data = databases_[tx->database].data;
    if (!(data.version > 0)) {
        const size_t bytes = tx->database.size() + kObjectOverhead;
        if (!roomForNames(bytes)) return false;
        indexBytes_ += bytes;
    }
    data.version = version;
    tx->changed = true;
    return true;
}

bool IdbOrigin::createStore(uint64_t client, uint64_t transaction, const std::string& name, const std::string& keyPath, bool autoIncrement) {
    Transaction* tx = upgrade(client, transaction);
    if (!tx) return false;
    auto& stores = databases_[tx->database].data.stores;
    const size_t bytes = name.size() + keyPath.size() + kObjectOverhead;
    if (stores.count(name) || stores.size() >= limits_.stores || !roomForNames(bytes)) return false;
    indexBytes_ += bytes;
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
    if (!stores.count(from) || stores.count(to) || !roomForNames(to.size())) return false;
    indexBytes_ = indexBytes_ + to.size() - from.size();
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
    if (!target || target->indexes.count(name) || target->indexes.size() >= limits_.indexes) return false;
    const size_t bytes = name.size() + keyPath.size() + kObjectOverhead;
    if (!roomForNames(bytes)) return false;
    indexBytes_ += bytes;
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
    indexBytes_ -= name.size() + it->second.keyPath.size() + kObjectOverhead;
    for (const auto& [indexKey, key] : it->second.entries) indexBytes_ -= indexKey.size() + key.size();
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
    if (!target || !target->indexes.count(from) || target->indexes.count(to) || !roomForNames(to.size())) return false;
    indexBytes_ = indexBytes_ + to.size() - from.size();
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
    if (!into.entries.count(Entry(key, primaryKey))) {
        const size_t bytes = key.size() + primaryKey.size();
        if (!roomForNames(bytes)) return IdbPut::QuotaExceeded;
        indexBytes_ += bytes;
        into.entries.emplace(key, primaryKey);
        record->second.indexKeys.emplace_back(into.id, key);
    }
    tx->changed = true;
    return IdbPut::Stored;
}

// ----------------------------------------------------------------------------
// Records
// ----------------------------------------------------------------------------

void IdbOrigin::insertRecord(Store& store, const std::string& key, Record record) {
    for (const auto& [id, indexKey] : record.indexKeys) {
        Index* index = store.indexById(id);
        if (index && index->entries.emplace(indexKey, key).second) indexBytes_ += indexKey.size() + key.size();
    }
    bytes_ += key.size() + record.value.size();
    store.records[key] = std::move(record);
}

IdbOrigin::Record IdbOrigin::takeRecord(Store& store, const std::string& key) {
    auto node = store.records.extract(key);
    Record record = std::move(node.mapped());
    for (const auto& [id, indexKey] : record.indexKeys) {
        Index* index = store.indexById(id);
        if (index && index->entries.erase(Entry(indexKey, key)) > 0) indexBytes_ -= indexKey.size() + key.size();
    }
    bytes_ -= key.size() + record.value.size();
    return record;
}

void IdbOrigin::removeRecord(Transaction& tx, const std::string& storeName, Store& store, const std::string& key) {
    if (!store.records.count(key)) return;
    Record old = takeRecord(store, key);
    if (tx.mode == IdbMode::VersionChange) return;
    // Only what the transaction found is kept, so that this holds no more
    // than the database did
    const size_t bytes = undoBytesOf(key, old);
    if (tx.undo[storeName].records.try_emplace(key, std::move(old)).second) {
        tx.undoBytes += bytes;
        undoBytes_ += bytes;
    }
}

size_t IdbOrigin::undoBytesOf(const std::string& key, const Record& record) {
    size_t bytes = key.size() + record.value.size();
    for (const auto& [id, indexKey] : record.indexKeys) bytes += indexKey.size() + key.size();
    return bytes;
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
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());

    const bool had = existing != target->records.end();
    const size_t oldBytes = had ? key.size() + existing->second.value.size() : 0;
    const size_t newBytes = key.size() + value.size();
    const size_t others = bytes_ > oldBytes ? bytes_ - oldBytes : 0;
    if (newBytes > oldBytes && others + newBytes > limits_.bytes) return IdbPut::QuotaExceeded;

    size_t oldIndexBytes = 0, newIndexBytes = 0;
    if (had) {
        for (const auto& [id, indexKey] : existing->second.indexKeys) {
            if (target->indexById(id)) oldIndexBytes += indexKey.size() + key.size();
        }
    }
    for (const auto& [id, indexKey] : keys) newIndexBytes += indexKey.size() + key.size();
    if (newIndexBytes > oldIndexBytes && !roomForNames(newIndexBytes - oldIndexBytes)) return IdbPut::QuotaExceeded;

    if (tx->mode != IdbMode::VersionChange) {
        auto undone = tx->undo.find(store);
        if (undone == tx->undo.end() || !undone->second.records.count(key)) {
            const size_t undoBytes = had ? undoBytesOf(key, existing->second) : key.size() + kUndoOverhead;
            if (undoBytes_ + undoBytes > limits_.undoBytes) return IdbPut::QuotaExceeded;
            if (!had) {
                tx->undo[store].records.emplace(key, std::nullopt);
                tx->undoBytes += undoBytes;
                undoBytes_ += undoBytes;
            }
        }
    }
    removeRecord(*tx, store, *target, key);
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
    auto page = getSome(client, transaction, store, index, range, {}, {}, count, keys, std::numeric_limits<size_t>::max());
    if (!page) return std::nullopt;
    return std::move(page->items);
}

std::optional<IdbPage> IdbOrigin::getSome(uint64_t client, uint64_t transaction, const std::string& store, const std::string& index,
                                          const IdbRange& range, const std::string& positionKey, const std::string& positionPrimary,
                                          size_t count, bool keys, size_t budget) const {
    const Transaction* tx = live(client, transaction);
    const Store* source = tx ? storeOf(*tx, store) : nullptr;
    if (!source) return std::nullopt;
    IdbPage page;
    size_t used = 0;
    // False once the page is full; then `key` and `primary` are for the next one
    auto take = [&](const std::string& item, const std::string& key, const std::string& primary) {
        if (count != 0 && page.items.size() >= count) return false;
        const size_t bytes = item.size() + sizeof(std::string);
        if (!page.items.empty() && (used >= budget || bytes > budget - used)) {
            page.more = true;
            return false;
        }
        used += bytes;
        page.items.push_back(item);
        page.lastKey = key;
        page.lastPrimary = primary;
        return true;
    };
    if (index.empty()) {
        std::string from = range.lowerOpen && !range.lower.empty() ? justAfter(range.lower) : range.lower;
        if (!positionKey.empty()) from = std::max(from, justAfter(positionKey));
        for (auto at = source->records.lower_bound(from); at != source->records.end() && !aboveRange(range, at->first); ++at) {
            if (!take(keys ? at->first : at->second.value, at->first, at->first)) break;
        }
        return page;
    }
    auto named = source->indexes.find(index);
    if (named == source->indexes.end()) return std::nullopt;
    const auto& entries = named->second.entries;
    Entry from(range.lowerOpen && !range.lower.empty() ? justAfter(range.lower) : range.lower, std::string());
    if (!positionKey.empty()) from = std::max(from, Entry(positionKey, justAfter(positionPrimary)));
    static const std::string kNothing;
    for (auto at = entries.lower_bound(from); at != entries.end() && !aboveRange(range, at->first); ++at) {
        const std::string* item = &at->second;
        if (!keys) {
            auto record = source->records.find(at->second);
            item = record == source->records.end() ? &kNothing : &record->second.value;
        }
        if (!take(*item, at->first, at->second)) break;
    }
    return page;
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
    for (const std::string& key : keys) removeRecord(*tx, store, *target, key);
    if (!keys.empty()) tx->changed = true;
    return true;
}

bool IdbOrigin::clear(uint64_t client, uint64_t transaction, const std::string& store) {
    Transaction* tx = live(client, transaction);
    Store* target = tx ? storeOf(*tx, store, true) : nullptr;
    if (!target) return false;
    if (target->records.empty()) return true;
    if (tx->mode == IdbMode::VersionChange) {
        for (const auto& [key, record] : target->records) bytes_ -= key.size() + record.value.size();
        for (auto& [name, index] : target->indexes) {
            for (const auto& [indexKey, key] : index.entries) indexBytes_ -= indexKey.size() + key.size();
            index.entries.clear();
        }
        target->records.clear();
    }
    while (!target->records.empty()) {
        const std::string key = target->records.begin()->first;
        removeRecord(*tx, store, *target, key);
    }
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
        Undo& undo = tx->undo[store];
        if (!undo.generator) undo.generator = target->generator;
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
            store.rebuildIndexes();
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
    for (const auto& [client, transaction] : changed) abort(client, transaction);
}

bool IdbOrigin::saveDue(bool force) const {
    return dirty_ && !path_.empty() && !keepsFile_ && (force || Clock::now() >= nextSave_);
}

bool IdbOrigin::save() {
    if (path_.empty()) {
        dirty_ = false;
        return true;
    }
    if (keepsFile_) return false;
    const auto start = Clock::now();
    // The folder is made for the user only, and so is the file: other local
    // accounts must not see site data
    const size_t slash = path_.rfind('/');
    if (slash != std::string::npos && slash > 0) zepra::os::createDirectories(path_.substr(0, slash));
    // Written beside the file, flushed to disk and renamed over it in one
    // step: a crash mid-write leaves the old file
    if (!zepra::os::writeFileAtomic(path_, serialize())) {
        nextSave_ = Clock::now() + std::chrono::seconds(failedSaves_ > 5 ? 60 : 1 << failedSaves_);
        ++failedSaves_;
        return false;
    }
    dirty_ = false;
    failedSaves_ = 0;
    const auto end = Clock::now();
    nextSave_ = end + idbPauseAfterSave(end - start);
    return true;
}

// ----------------------------------------------------------------------------
// The origins that pages share
// ----------------------------------------------------------------------------

Clock::duration idbPauseAfterSave(Clock::duration took) {
    return std::max<Clock::duration>(std::chrono::seconds(1), 10 * took);
}

std::string IdbOrigins::pathOf(const std::string& key) const {
    if (directory_.empty()) return {};
    const std::string name = escaped(key);
    std::string path = zepra::os::joinPath(directory_, name + ".indexeddb");
    // (a name that is only a little too long may have been written in full)
    if (name.size() > kMaxFileName && !zepra::os::exists(path)) {
        path = zepra::os::joinPath(directory_, shortened(name, key) + ".indexeddb");
    }
    return path;
}

void IdbOrigins::setDirectory(const std::string& directory) {
    flush(true);
    directory_ = directory;
    origins_.clear();
}

std::shared_ptr<IdbOrigin> IdbOrigins::origin(const std::string& key) {
    if (key.empty()) return std::make_shared<IdbOrigin>();
    auto it = origins_.find(key);
    if (it != origins_.end()) return it->second;
    auto made = std::make_shared<IdbOrigin>(pathOf(key));
    origins_.emplace(key, made);
    return made;
}

void IdbOrigins::flush(bool force) {
    // The keys first: undoing a transaction wakes pages
    std::vector<std::string> keys;
    for (const auto& [key, origin] : origins_) {
        if (origin->dirty() || !origin->hasClients()) keys.push_back(key);
    }
    for (const std::string& key : keys) {
        auto it = origins_.find(key);
        if (it == origins_.end()) continue;
        const std::shared_ptr<IdbOrigin> origin = it->second;
        if (origin->saveDue(force)) {
            if (force) origin->abortUncommitted();
            if (!origin->hasUncommittedChanges() && !origin->save()) {
                std::cerr << "[IndexedDB] could not write the databases of " << key << std::endl;
            }
        }
        // What no page uses and the disk has is read again when a page asks
        // (2: the map's and the one here)
        const bool kept = directory_.empty() ? origin->isEmpty() : !origin->dirty();
        it = origins_.find(key);
        if (kept && it != origins_.end() && !origin->hasClients() && origin.use_count() == 2) origins_.erase(it);
    }
}

std::shared_ptr<IdbOrigin> IdbOrigins::existing(const std::string& key) {
    if (key.empty()) return nullptr;
    if (auto it = origins_.find(key); it != origins_.end()) return it->second;
    const std::string path = pathOf(key);
    return path.empty() || !zepra::os::exists(path) ? nullptr : origin(key);
}

size_t IdbOrigins::usage(const std::string& key) {
    const std::shared_ptr<IdbOrigin> found = existing(key);
    return found ? found->usedBytes() : 0;
}

bool IdbOrigins::hasDatabases(const std::string& key) {
    const std::shared_ptr<IdbOrigin> found = existing(key);
    return found && found->indexBytes() > 0;   // (the name of each is counted there)
}

void IdbOrigins::clear(const std::string& key) {
    if (key.empty()) return;
    auto it = origins_.find(key);
    if (it != origins_.end()) {
        const std::shared_ptr<IdbOrigin> origin = it->second;
        origin->clearAll();
        return;
    }
    const std::string path = pathOf(key);
    if (path.empty()) return;
    zepra::os::remove(path);
    zepra::os::remove(path + kBadSuffix);
    // (one that was put aside under its whole long name)
    zepra::os::remove(zepra::os::joinPath(directory_, escaped(key) + ".indexeddb" + kBadSuffix));
}

} // namespace Zepra::WebCore
