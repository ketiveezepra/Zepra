// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file indexeddb_calls.cpp
 * @brief See indexeddb_calls.hpp
 */

#include "scripting/indexeddb_calls.hpp"

#include <algorithm>
#include <cmath>
#include <optional>

namespace Zepra::WebCore {

namespace {

/// A version or a key generator's number, which NaN and the infinities are not
bool isWhole(double n, double least) {
    return n >= least && n <= 9007199254740992.0 && n == std::floor(n);
}

void give(IdbAnswer& answer, std::optional<std::vector<std::string>> texts) {
    if (!texts) return;
    answer.ok = true;
    answer.texts = std::move(*texts);
}

/// The database a versionchange transaction may begin on: its connection's,
/// when that is the client's turn and nobody else is there
bool mayUpgrade(const IdbOrigin& origin, uint64_t client, uint64_t connection) {
    const std::string name = origin.databaseOf(connection);
    return origin.holdsFront(client, name) && origin.otherConnections(name, connection) == 0 && !origin.hasTransactions(name);
}

IdbPut putRecord(IdbOrigin& origin, uint64_t client, const IdbCall& call, const IdbCallLimits& limits) {
    if (call.key.size() > limits.key || call.value.size() > limits.value || call.indexKeys.size() > limits.indexKeys ||
        std::any_of(call.indexKeys.begin(), call.indexKeys.end(), [&](const auto& entry) { return entry.second.size() > limits.key; })) {
        return IdbPut::QuotaExceeded;
    }
    return origin.put(client, call.id, call.store, call.key, call.value, call.noOverwrite, call.indexKeys);
}

void runOnDatabases(IdbOrigin& origin, uint64_t client, const IdbCall& call, const IdbCallLimits& limits, IdbAnswer& answer) {
    switch (call.op) {
        case IdbOp::Databases:
            for (auto& [name, version] : origin.databases()) {
                answer.texts.push_back(name);
                answer.numbers.push_back(version);
            }
            answer.ok = true;
            break;
        case IdbOp::Version:
            answer.number = origin.version(call.name);
            answer.ok = true;
            break;
        case IdbOp::Enqueue:
            // (one that exists has the name it has)
            if (call.name.size() <= limits.name || origin.version(call.name) > 0) answer.id = origin.enqueue(client, call.name);
            answer.ok = answer.id != 0;
            break;
        case IdbOp::IsFront:
            answer.ok = origin.ownsTicket(client, call.id) && origin.isFront(call.id);
            break;
        case IdbOp::Dequeue:
            answer.ok = origin.ownsTicket(client, call.id);
            origin.dequeue(client, call.id);
            break;
        case IdbOp::Connect:
            if (origin.holdsFront(client, call.name)) answer.id = origin.connect(client, call.name);
            answer.ok = answer.id != 0;
            break;
        case IdbOp::OtherConnections:
            answer.number = static_cast<double>(origin.otherConnections(call.name, call.id));
            answer.ok = true;
            break;
        case IdbOp::Notify:
            if (!origin.holdsFront(client, call.name) || !isWhole(call.oldVersion, 0) ||
                (call.number != -1 && !isWhole(call.number, 1)) ||
                (call.id != 0 && (!origin.ownsConnection(client, call.id) || origin.databaseOf(call.id) != call.name))) {
                break;
            }
            answer.number = static_cast<double>(origin.notify(client, call.name, call.id, call.oldVersion, call.number));
            answer.ok = true;
            break;
        case IdbOp::TakeNotices:
            answer.notices = origin.takeNotices(client);
            answer.ok = true;
            break;
        case IdbOp::NoticesDone:
            origin.noticesDone(client);
            answer.ok = true;
            break;
        case IdbOp::PendingNotices:
            answer.number = static_cast<double>(origin.pendingNotices(call.name));
            answer.ok = true;
            break;
        case IdbOp::SetClosing:
            answer.ok = origin.ownsConnection(client, call.id);
            origin.setClosing(client, call.id);
            break;
        case IdbOp::Close:
            answer.ok = origin.ownsConnection(client, call.id);
            origin.close(client, call.id);
            break;
        case IdbOp::DeleteDatabase:
            answer.ok = origin.holdsFront(client, call.name) && origin.deleteDatabase(client, call.name);
            break;
        default:
            break;
    }
}

void runOnSchema(const IdbOrigin& origin, uint64_t client, const IdbCall& call, IdbAnswer& answer) {
    if (!origin.ownsConnection(client, call.id)) return;
    switch (call.op) {
        case IdbOp::StoreNames:
            give(answer, origin.storeNames(call.id));
            break;
        case IdbOp::IndexNames:
            give(answer, origin.indexNames(call.id, call.store));
            break;
        case IdbOp::StoreInfo:
            if (auto info = origin.storeInfo(call.id, call.store)) {
                answer.ok = true;
                answer.keyPath = std::move(info->keyPath);
                answer.autoIncrement = info->autoIncrement;
            }
            break;
        case IdbOp::IndexInfo:
            if (auto info = origin.indexInfo(call.id, call.store, call.index)) {
                answer.ok = true;
                answer.keyPath = std::move(info->keyPath);
                answer.unique = info->unique;
                answer.multiEntry = info->multiEntry;
            }
            break;
        default:
            break;
    }
}

void begin(IdbOrigin& origin, uint64_t client, const IdbCall& call, IdbAnswer& answer) {
    if (!origin.ownsConnection(client, call.id)) return;
    if (call.mode < static_cast<int>(IdbMode::ReadOnly) || call.mode > static_cast<int>(IdbMode::VersionChange)) return;
    const IdbMode mode = static_cast<IdbMode>(call.mode);
    if (mode == IdbMode::VersionChange) {
        if (call.scope.empty() && mayUpgrade(origin, client, call.id)) answer.id = origin.begin(client, call.id, mode, {});
    } else if (std::all_of(call.scope.begin(), call.scope.end(),
                           [&](const std::string& store) { return origin.storeInfo(call.id, store).has_value(); })) {
        answer.id = origin.begin(client, call.id, mode, call.scope);
    }
    answer.ok = answer.id != 0;
}

/// What a transaction does once it has started
void runInTransaction(IdbOrigin& origin, uint64_t client, const IdbCall& call, const IdbCallLimits& limits, IdbAnswer& answer) {
    if (!origin.isStarted(client, call.id)) return;
    const uint64_t tx = call.id;
    switch (call.op) {
        case IdbOp::Commit:
            answer.ok = origin.commit(client, tx);
            break;
        case IdbOp::SetVersion:
            answer.ok = isWhole(call.number, 1) && origin.setVersion(client, tx, call.number);
            break;
        case IdbOp::CreateStore:
            answer.ok = call.store.size() <= limits.name && call.keyPath.size() <= limits.keyPath &&
                        origin.createStore(client, tx, call.store, call.keyPath, call.autoIncrement);
            break;
        case IdbOp::DeleteStore:
            answer.ok = origin.deleteStore(client, tx, call.store);
            break;
        case IdbOp::RenameStore:
            answer.ok = call.newName.size() <= limits.name && origin.renameStore(client, tx, call.store, call.newName);
            break;
        case IdbOp::CreateIndex:
            answer.ok = call.index.size() <= limits.name && call.keyPath.size() <= limits.keyPath &&
                        origin.createIndex(client, tx, call.store, call.index, call.keyPath, call.unique, call.multiEntry);
            break;
        case IdbOp::DeleteIndex:
            answer.ok = origin.deleteIndex(client, tx, call.store, call.index);
            break;
        case IdbOp::RenameIndex:
            answer.ok = call.newName.size() <= limits.name && origin.renameIndex(client, tx, call.store, call.index, call.newName);
            break;
        case IdbOp::AddIndexKey:
            answer.put = call.key.size() > limits.key ? IdbPut::QuotaExceeded
                                                      : origin.addIndexKey(client, tx, call.store, call.index, call.key, call.primaryKey);
            answer.ok = answer.put == IdbPut::Stored;
            break;
        case IdbOp::Put:
            answer.put = putRecord(origin, client, call, limits);
            answer.ok = answer.put == IdbPut::Stored;
            break;
        case IdbOp::Seek: {
            if (call.direction < static_cast<int>(IdbDirection::Next) || call.direction > static_cast<int>(IdbDirection::PrevUnique)) break;
            auto found = origin.seek(client, tx, call.store, call.index, call.range, static_cast<IdbDirection>(call.direction),
                                     call.positionKey, call.positionPrimary, call.targetKey, call.targetPrimary, call.wantValue);
            if (!found) break;
            answer.found = std::move(*found);
            answer.ok = true;
            break;
        }
        case IdbOp::GetAll: {
            auto page = origin.getSome(client, tx, call.store, call.index, call.range, call.positionKey, call.positionPrimary,
                                       call.count, call.wantKeys, limits.answer);
            if (!page) break;
            answer.texts = std::move(page->items);
            answer.more = page->more;
            answer.positionKey = std::move(page->lastKey);
            answer.positionPrimary = std::move(page->lastPrimary);
            answer.ok = true;
            break;
        }
        case IdbOp::Count:
            answer.number = static_cast<double>(origin.count(client, tx, call.store, call.index, call.range));
            answer.ok = true;
            break;
        case IdbOp::Delete:
            answer.ok = origin.remove(client, tx, call.store, call.range);
            break;
        case IdbOp::Clear:
            answer.ok = origin.clear(client, tx, call.store);
            break;
        case IdbOp::Generator:
            answer.number = origin.generator(client, tx, call.store);
            answer.ok = answer.number > 0;
            break;
        case IdbOp::SetGenerator:
            if (!isWhole(call.number, 1)) break;
            origin.setGenerator(client, tx, call.store, call.number);
            answer.ok = true;
            break;
        default:
            break;
    }
}

}  // namespace

IdbAnswer runIdbCall(IdbOrigin& origin, uint64_t client, const IdbCall& call, const IdbCallLimits& limits) {
    IdbAnswer answer;
    switch (call.op) {
        case IdbOp::Databases:
        case IdbOp::Version:
        case IdbOp::Enqueue:
        case IdbOp::IsFront:
        case IdbOp::Dequeue:
        case IdbOp::Connect:
        case IdbOp::OtherConnections:
        case IdbOp::Notify:
        case IdbOp::TakeNotices:
        case IdbOp::NoticesDone:
        case IdbOp::PendingNotices:
        case IdbOp::SetClosing:
        case IdbOp::Close:
        case IdbOp::DeleteDatabase:
            runOnDatabases(origin, client, call, limits, answer);
            break;
        case IdbOp::StoreNames:
        case IdbOp::StoreInfo:
        case IdbOp::IndexNames:
        case IdbOp::IndexInfo:
            runOnSchema(origin, client, call, answer);
            break;
        case IdbOp::Begin:
            begin(origin, client, call, answer);
            break;
        case IdbOp::CanStart:
            answer.ok = origin.canStart(client, call.id);
            break;
        case IdbOp::Abort:
            answer.ok = true;
            origin.abort(client, call.id);
            break;
        default:   // (an op that is none of them does nothing there)
            runInTransaction(origin, client, call, limits, answer);
            break;
    }
    return answer;
}

} // namespace Zepra::WebCore
