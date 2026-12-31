// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file indexeddb_calls.hpp
 * @brief One operation on an origin's databases as plain values, and what
 *        checks and runs it
 *
 * The page's side (indexeddb_bindings.cpp) only packs and unpacks these; they
 * reach the databases through IdbHost (page_services.hpp). Nothing in a call
 * is trusted: an id has to be the client's own, a number whole and in range, a
 * text no longer than its limit, and the steps have to come in the order the
 * standard has them: a database is opened, upgraded and deleted by whoever is
 * at the front of its queue, and a transaction does nothing before it has
 * started. A call that fails a check changes nothing. The page's script never
 * makes one that does, except over a limit.
 */

#pragma once

#include "scripting/indexeddb_store.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace Zepra::WebCore {

/// What each takes from IdbCall and gives in IdbAnswer besides `ok`
enum class IdbOp {
    // ---- databases, connections, the open queue ----
    Databases,          ///< -> texts (names), numbers (versions)
    Version,            ///< name -> number
    Enqueue,            ///< name -> id, a ticket
    IsFront,            ///< id (ticket) -> ok
    Dequeue,            ///< id (ticket)
    Connect,            ///< name -> id, a connection. Only at the front of the queue
    OtherConnections,   ///< name, id (connection, 0: none) -> number
    Notify,             ///< name, id (connection, 0: none), oldVersion, number (the new version, -1: deletion) -> number
    TakeNotices,        ///< -> notices
    NoticesDone,        ///< the events of the notices taken have run
    PendingNotices,     ///< name -> number
    SetClosing,         ///< id (connection)
    Close,              ///< id (connection)
    DeleteDatabase,     ///< name. Only at the front of the queue
    // ---- schema, id is the connection ----
    StoreNames,         ///< -> texts
    StoreInfo,          ///< store -> keyPath, autoIncrement
    IndexNames,         ///< store -> texts
    IndexInfo,          ///< store, index -> keyPath, unique, multiEntry
    // ---- transactions, id is the transaction except for Begin ----
    Begin,              ///< id (connection), mode, scope -> id, a transaction
    CanStart,
    Commit,             ///< not ok: there is no such transaction any more, and nothing was kept
    Abort,
    // ---- a versionchange transaction ----
    SetVersion,         ///< number
    CreateStore,        ///< store, keyPath, autoIncrement
    DeleteStore,        ///< store
    RenameStore,        ///< store, newName
    CreateIndex,        ///< store, index, keyPath, unique, multiEntry
    DeleteIndex,        ///< store, index
    RenameIndex,        ///< store, index, newName
    AddIndexKey,        ///< store, index, key, primaryKey -> put
    // ---- records ----
    Put,                ///< store, key, value, noOverwrite, indexKeys -> put
    Seek,               ///< store, index, range, direction, position, target, wantValue -> found
    GetAll,             ///< store, index, range, position, count, wantKeys -> texts, and with `more` the position to go on from
    Count,              ///< store, index, range -> number
    Delete,             ///< store, range
    Clear,              ///< store
    Generator,          ///< store -> number
    SetGenerator,       ///< store, number
};

struct IdbCall {
    IdbOp op = IdbOp::Databases;
    uint64_t id = 0;            ///< a ticket, a connection or a transaction
    std::string name;           ///< of a database
    std::string store;
    std::string index;          ///< empty: the store itself
    std::string newName;
    std::string keyPath;
    std::string key;
    std::string primaryKey;
    std::string value;
    double number = 0;
    double oldVersion = 0;
    int mode = 0;               ///< an IdbMode
    int direction = 0;          ///< an IdbDirection
    bool autoIncrement = false;
    bool unique = false;
    bool multiEntry = false;
    bool noOverwrite = false;
    bool wantValue = false;
    bool wantKeys = false;
    IdbRange range;
    std::string positionKey, positionPrimary;   ///< where a cursor or a getAll is
    std::string targetKey, targetPrimary;
    size_t count = 0;           ///< 0: no limit
    std::vector<std::string> scope;
    std::vector<std::pair<std::string, std::string>> indexKeys;   ///< (index name, key)
};

struct IdbAnswer {
    bool ok = false;
    uint64_t id = 0;
    double number = 0;
    IdbPut put = IdbPut::Failed;
    std::vector<std::string> texts;
    std::vector<double> numbers;
    std::vector<IdbNotice> notices;
    std::string keyPath;
    bool autoIncrement = false;
    bool unique = false;
    bool multiEntry = false;
    IdbFound found;
    bool more = false;          ///< GetAll: ask again from positionKey, positionPrimary
    std::string positionKey, positionPrimary;
};

/// How long the parts of one call may be. More is refused like a full quota.
struct IdbCallLimits {
    size_t name = 4 * 1024;                     ///< of a database, store or index
    size_t keyPath = 16 * 1024;
    size_t key = 1024 * 1024;                   ///< as text, which is about four times what the page gave
    size_t value = 256 * 1024 * 1024;
    size_t indexKeys = 65536;                   ///< of one record
    size_t answer = 32 * 1024 * 1024;           ///< of one GetAll, which then goes on with another
};

IdbAnswer runIdbCall(IdbOrigin& origin, uint64_t client, const IdbCall& call, const IdbCallLimits& limits = {});

} // namespace Zepra::WebCore
