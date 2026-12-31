// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file indexeddb_bindings.cpp
 * @brief The natives behind indexedDB (__zepraIdbBackend): each packs its
 *        arguments into an IdbCall and unpacks the answer.
 */

#include "scripting/indexeddb_bindings.hpp"
#include "scripting/dom_bindings.hpp"
#include "scripting/indexeddb_calls.hpp"
#include "scripting/indexeddb_script.hpp"
#include "scripting/main_thread_wake.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <iterator>
#include <utility>
#include <vector>

namespace Zepra::WebCore {

using namespace Zepra::Runtime;

namespace {

const char* const kGlobalName = "__zepraIdbBackend";

Value str(const std::string& text) { return Value::string(new String(text)); }

Value number(double n) { return Value::number(n); }

Value listOf(const std::vector<std::string>& items) {
    auto* array = new Array();
    for (const std::string& item : items) array->push(str(item));
    return Value::object(array);
}

std::string argText(const std::vector<Value>& args, size_t index) {
    return index < args.size() ? args[index].toString() : std::string();
}

double argNumber(const std::vector<Value>& args, size_t index) {
    return index < args.size() ? args[index].toNumber() : 0;
}

bool argFlag(const std::vector<Value>& args, size_t index) {
    return index < args.size() && args[index].toBoolean();
}

/// An id the store gave out earlier (0, which is no id, for anything else)
uint64_t argId(const std::vector<Value>& args, size_t index) {
    const double n = argNumber(args, index);
    if (!(n >= 1) || n > 9007199254740992.0 || n != std::floor(n)) return 0;
    return static_cast<uint64_t>(n);
}

/// The members of an array argument as text (empty for anything else)
std::vector<std::string> argList(const std::vector<Value>& args, size_t index) {
    std::vector<std::string> out;
    if (index >= args.size() || !args[index].isObject() || !args[index].asObject()->isArray()) return out;
    auto* array = static_cast<Array*>(args[index].asObject());
    const size_t length = array->length();
    out.reserve(length);
    for (size_t i = 0; i < length; ++i) out.push_back(array->at(i).toString());
    return out;
}

/// lower, lowerOpen, upper, upperOpen starting at `index`
IdbRange argRange(const std::vector<Value>& args, size_t index) {
    IdbRange range;
    range.lower = argText(args, index);
    range.lowerOpen = argFlag(args, index + 1);
    range.upper = argText(args, index + 2);
    range.upperOpen = argFlag(args, index + 3);
    return range;
}

// A number as 16 hex digits that sort like the number: the bits of the
// double with the sign bit flipped, and for a negative number all of them
std::string numberKey(double value) {
    uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    if (bits & 0x8000000000000000ull) bits = ~bits;
    else bits |= 0x8000000000000000ull;
    static const char kHex[] = "0123456789abcdef";
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i) {
        out[static_cast<size_t>(i)] = kHex[bits & 15];
        bits >>= 4;
    }
    return out;
}

double keyNumber(const std::string& text) {
    if (text.size() != 16) return std::nan("");
    uint64_t bits = 0;
    for (char c : text) {
        uint64_t digit = 0;
        if (c >= '0' && c <= '9') digit = static_cast<uint64_t>(c - '0');
        else if (c >= 'a' && c <= 'f') digit = static_cast<uint64_t>(c - 'a' + 10);
        else return std::nan("");
        bits = (bits << 4) | digit;
    }
    if (bits & 0x8000000000000000ull) bits &= 0x7fffffffffffffffull;
    else bits = ~bits;
    double value = 0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

/// Whether a call only gives up or lets go of something: the page of a
/// document that is gone may do that, and it does nothing
bool onlyLetsGo(IdbOp op) {
    switch (op) {
        case IdbOp::Dequeue:
        case IdbOp::TakeNotices:
        case IdbOp::NoticesDone:
        case IdbOp::SetClosing:
        case IdbOp::Close:
        case IdbOp::Abort:
        case IdbOp::StoreNames:   // (db.close() asks for them last)
            return true;
        default:
            return false;
    }
}

}  // namespace

class IndexedDbHost : public std::enable_shared_from_this<IndexedDbHost> {
public:
    IndexedDbHost(ScriptContext& page, IndexedDbPageHooks hooks)
        : page_(page), vm_(page.vm()), hooks_(std::move(hooks)), woken_(std::make_shared<bool>(false)) {}

    ~IndexedDbHost() { letGo(); }

    void install();
    void pump();

private:
    /// Connections close and unfinished transactions are undone; no script runs
    void letGo() {
        if (host_) host_->setWake(nullptr);
        if (own_) own_->removeClient(ownClient_);
        host_.reset();
        own_.reset();
    }

    /// Runs a call on the databases of the page's origin. Throws a
    /// SecurityError when the document may not have any or is gone.
    IdbAnswer call(const IdbCall& call) {
        if (given_ != page_.services().indexedDb) letGo();   // (the page has other services now)
        if (!host_ && !own_) open();
        if (own_) return runIdbCall(*own_, ownClient_, call);
        if (host_->use() != StorageUse::Kept) {
            if (onlyLetsGo(call.op)) return {};
            refuse();
        }
        return host_->call(call);
    }

    /// Finds out at first use where the databases are
    void open() {
        if (hooks_.origin) hooks_.origin();   // (for what it throws)
        // The flag outlives the host inside the copies of the callback
        auto wake = [woken = woken_] {
            *woken = true;
            wakeMainThread();
        };
        const std::shared_ptr<IdbHost> host = page_.services().indexedDb;
        given_ = host;
        const StorageUse use = host ? host->use() : StorageUse::Private;
        if (use == StorageUse::Denied) refuse();
        if (use == StorageUse::Kept) {
            host_ = host;
            host_->setWake(std::move(wake));
        } else {
            own_ = std::make_unique<IdbOrigin>();
            ownClient_ = own_->addClient(std::move(wake));
        }
    }

    [[noreturn]] void refuse() {
        page_.domBindings()->raise("SecurityError", "Access to indexedDB is denied for this document.");
    }

    ScriptContext& page_;
    VM* vm_;
    IndexedDbPageHooks hooks_;
    std::shared_ptr<IdbHost> given_;    // what the page's services had when it was looked up (may be null)
    std::shared_ptr<IdbHost> host_;     // that one, when it keeps the databases, or
    std::unique_ptr<IdbOrigin> own_;    // databases that nobody shares and that are not kept
    uint64_t ownClient_ = 0;
    std::shared_ptr<bool> woken_;
    bool noticesOut_ = false;           // the script took notices and has not said that their events ran
};

void IndexedDbHost::install() {
    auto* backend = new Object();
    backend->setPrototype(vm_->intrinsic(VM::Intrinsic::Object));
    vm_->setGlobal(kGlobalName, Value::object(backend));

    using Args = const std::vector<Value>&;
    auto define = [backend](const char* name, size_t arity, std::function<Value(Context*, Args)> body) {
        PropertyDescriptor desc;
        desc.value = Value::object(createNativeFunction(name, std::move(body), arity));
        desc.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable;
        backend->defineProperty(name, desc);
    };

    // ---- keys: these need no databases ----
    define("numKey", 1, [](Context*, Args a) { return str(numberKey(argNumber(a, 0))); });
    define("keyNum", 1, [](Context*, Args a) { return number(keyNumber(argText(a, 0))); });

    std::weak_ptr<IndexedDbHost> weak = weak_from_this();
    using Pack = std::function<void(IdbCall&, Args)>;
    using Unpack = std::function<Value(IdbAnswer&)>;
    // After the host is gone (the page is closing) a native does nothing
    auto method = [&](const char* name, size_t arity, IdbOp op, Pack pack, Unpack unpack) {
        define(name, arity, [weak, op, pack = std::move(pack), unpack = std::move(unpack)](Context*, Args args) -> Value {
            auto host = weak.lock();
            if (!host) return Value::undefined();
            IdbCall call;
            call.op = op;
            pack(call, args);
            IdbAnswer answer = host->call(call);
            return unpack(answer);
        });
    };

    // ---- what several of them take and give ----
    const Pack nothing = [](IdbCall&, Args) {};
    const Pack name = [](IdbCall& c, Args a) { c.name = argText(a, 0); };
    const Pack id = [](IdbCall& c, Args a) { c.id = argId(a, 0); };
    const Pack idStore = [](IdbCall& c, Args a) {
        c.id = argId(a, 0);
        c.store = argText(a, 1);
    };
    const Pack idStoreIndex = [](IdbCall& c, Args a) {
        c.id = argId(a, 0);
        c.store = argText(a, 1);
        c.index = argText(a, 2);
    };
    const Unpack undefined = [](IdbAnswer&) { return Value::undefined(); };
    const Unpack ok = [](IdbAnswer& r) { return Value::boolean(r.ok); };
    const Unpack count = [](IdbAnswer& r) { return number(r.number); };
    const Unpack newId = [](IdbAnswer& r) { return number(static_cast<double>(r.id)); };
    const Unpack texts = [](IdbAnswer& r) { return r.ok ? listOf(r.texts) : Value::undefined(); };
    const Unpack put = [](IdbAnswer& r) { return number(static_cast<double>(r.put)); };

    // ---- databases, connections, the open queue ----
    // list(): name, version, name, version, ...
    method("list", 0, IdbOp::Databases, nothing, [](IdbAnswer& r) {
        auto* array = new Array();
        for (size_t i = 0; i < r.texts.size() && i < r.numbers.size(); ++i) {
            array->push(str(r.texts[i]));
            array->push(number(r.numbers[i]));
        }
        return Value::object(array);
    });
    method("dbVersion", 1, IdbOp::Version, name, count);
    method("enqueue", 1, IdbOp::Enqueue, name, newId);
    method("isFront", 1, IdbOp::IsFront, id, ok);
    method("dequeue", 1, IdbOp::Dequeue, id, undefined);
    method("connect", 1, IdbOp::Connect, name, newId);
    method("others", 2, IdbOp::OtherConnections, [](IdbCall& c, Args a) {
        c.name = argText(a, 0);
        c.id = argId(a, 1);
    }, count);
    // notify(name, connection, oldVersion, newVersion): newVersion -1 for a deletion
    method("notify", 4, IdbOp::Notify, [](IdbCall& c, Args a) {
        c.name = argText(a, 0);
        c.id = argId(a, 1);
        c.oldVersion = argNumber(a, 2);
        c.number = argNumber(a, 3);
    }, count);
    // notices(): connection, whether the browser closed it, oldVersion, newVersion, ... for this page's
    // connections. noticesDone() once their events have run.
    method("notices", 0, IdbOp::TakeNotices, nothing, [weak](IdbAnswer& r) {
        if (auto host = weak.lock(); host && !r.notices.empty()) host->noticesOut_ = true;
        auto* array = new Array();
        for (const IdbNotice& notice : r.notices) {
            array->push(number(static_cast<double>(notice.connection)));
            array->push(Value::boolean(notice.closed));
            array->push(number(notice.oldVersion));
            array->push(number(notice.newVersion));
        }
        return Value::object(array);
    });
    method("noticesDone", 0, IdbOp::NoticesDone, nothing, [weak](IdbAnswer&) {
        if (auto host = weak.lock()) host->noticesOut_ = false;
        return Value::undefined();
    });
    method("pendingNotices", 1, IdbOp::PendingNotices, name, count);
    method("closing", 1, IdbOp::SetClosing, id, undefined);
    method("close", 1, IdbOp::Close, id, undefined);
    method("deleteDb", 1, IdbOp::DeleteDatabase, name, ok);

    // ---- schema, as a connection sees it (undefined: no such connection, store or index) ----
    method("storeNames", 1, IdbOp::StoreNames, id, texts);
    // storeInfo(connection, store): [key path, autoIncrement]
    method("storeInfo", 2, IdbOp::StoreInfo, idStore, [](IdbAnswer& r) {
        if (!r.ok) return Value::undefined();
        auto* array = new Array();
        array->push(str(r.keyPath));
        array->push(Value::boolean(r.autoIncrement));
        return Value::object(array);
    });
    method("indexNames", 2, IdbOp::IndexNames, idStore, texts);
    // indexInfo(connection, store, index): [key path, unique, multiEntry]
    method("indexInfo", 3, IdbOp::IndexInfo, idStoreIndex, [](IdbAnswer& r) {
        if (!r.ok) return Value::undefined();
        auto* array = new Array();
        array->push(str(r.keyPath));
        array->push(Value::boolean(r.unique));
        array->push(Value::boolean(r.multiEntry));
        return Value::object(array);
    });

    // ---- transactions ----
    // txBegin(connection, mode, [store names]): mode 0 readonly, 1 readwrite, 2 versionchange
    method("txBegin", 3, IdbOp::Begin, [](IdbCall& c, Args a) {
        const double mode = argNumber(a, 1);
        c.id = argId(a, 0);
        c.mode = mode == 2 ? 2 : mode == 1 ? 1 : 0;
        c.scope = argList(a, 2);
    }, newId);
    method("txCanStart", 1, IdbOp::CanStart, id, ok);
    // txCommit(transaction): false when it ended without the page (the browser closed its connection)
    method("txCommit", 1, IdbOp::Commit, id, ok);
    method("txAbort", 1, IdbOp::Abort, id, undefined);

    // ---- schema changes of a versionchange transaction (false: refused, over a limit) ----
    method("setVersion", 2, IdbOp::SetVersion, [](IdbCall& c, Args a) {
        c.id = argId(a, 0);
        c.number = std::floor(argNumber(a, 1));
    }, ok);
    method("storeCreate", 4, IdbOp::CreateStore, [](IdbCall& c, Args a) {
        c.id = argId(a, 0);
        c.store = argText(a, 1);
        c.keyPath = argText(a, 2);
        c.autoIncrement = argFlag(a, 3);
    }, ok);
    method("storeDelete", 2, IdbOp::DeleteStore, idStore, ok);
    method("storeRename", 3, IdbOp::RenameStore, [](IdbCall& c, Args a) {
        c.id = argId(a, 0);
        c.store = argText(a, 1);
        c.newName = argText(a, 2);
    }, ok);
    method("indexCreate", 6, IdbOp::CreateIndex, [](IdbCall& c, Args a) {
        c.id = argId(a, 0);
        c.store = argText(a, 1);
        c.index = argText(a, 2);
        c.keyPath = argText(a, 3);
        c.unique = argFlag(a, 4);
        c.multiEntry = argFlag(a, 5);
    }, ok);
    method("indexDelete", 3, IdbOp::DeleteIndex, idStoreIndex, ok);
    method("indexRename", 4, IdbOp::RenameIndex, [](IdbCall& c, Args a) {
        c.id = argId(a, 0);
        c.store = argText(a, 1);
        c.index = argText(a, 2);
        c.newName = argText(a, 3);
    }, ok);
    // indexAdd(transaction, store, index, index key, store key): an IdbPut number
    method("indexAdd", 5, IdbOp::AddIndexKey, [](IdbCall& c, Args a) {
        c.id = argId(a, 0);
        c.store = argText(a, 1);
        c.index = argText(a, 2);
        c.key = argText(a, 3);
        c.primaryKey = argText(a, 4);
    }, put);

    // ---- records ----
    // put(transaction, store, key, value, noOverwrite, [index name, index key, ...]): an IdbPut number
    method("put", 6, IdbOp::Put, [](IdbCall& c, Args a) {
        c.id = argId(a, 0);
        c.store = argText(a, 1);
        c.key = argText(a, 2);
        c.value = argText(a, 3);
        c.noOverwrite = argFlag(a, 4);
        std::vector<std::string> flat = argList(a, 5);
        c.indexKeys.reserve(flat.size() / 2);
        for (size_t i = 0; i + 1 < flat.size(); i += 2) c.indexKeys.emplace_back(std::move(flat[i]), std::move(flat[i + 1]));
    }, put);
    // seek(transaction, store, index, lower, lowerOpen, upper, upperOpen, direction, position key,
    //      position store key, target key, target store key, wantValue): [key, store key, value] or undefined
    method("seek", 13, IdbOp::Seek, [](IdbCall& c, Args a) {
        const double d = argNumber(a, 7);
        c.id = argId(a, 0);
        c.store = argText(a, 1);
        c.index = argText(a, 2);
        c.range = argRange(a, 3);
        c.direction = d == 1 ? 1 : d == 2 ? 2 : d == 3 ? 3 : 0;
        c.positionKey = argText(a, 8);
        c.positionPrimary = argText(a, 9);
        c.targetKey = argText(a, 10);
        c.targetPrimary = argText(a, 11);
        c.wantValue = argFlag(a, 12);
    }, [](IdbAnswer& r) {
        if (!r.ok) return Value::undefined();
        auto* array = new Array();
        array->push(str(r.found.key));
        array->push(str(r.found.primaryKey));
        array->push(str(r.found.value));
        return Value::object(array);
    });
    // getAll(transaction, store, index, lower, lowerOpen, upper, upperOpen, count, keys)
    define("getAll", 9, [weak](Context*, Args a) -> Value {
        auto host = weak.lock();
        if (!host) return Value::undefined();
        const double limit = argNumber(a, 7);
        IdbCall call;
        call.op = IdbOp::GetAll;
        call.id = argId(a, 0);
        call.store = argText(a, 1);
        call.index = argText(a, 2);
        call.range = argRange(a, 3);
        call.count = limit >= 1 && limit <= 4294967295.0 ? static_cast<size_t>(limit) : 0;
        call.wantKeys = argFlag(a, 8);
        std::vector<std::string> all;
        for (;;) {   // (many bytes come in several answers)
            IdbAnswer part = host->call(call);
            if (!part.ok) return Value::undefined();
            const size_t got = part.texts.size();
            if (all.empty()) all = std::move(part.texts);
            else all.insert(all.end(), std::make_move_iterator(part.texts.begin()), std::make_move_iterator(part.texts.end()));
            if (!part.more || got == 0) break;
            if (call.count != 0) {
                if (got >= call.count) break;
                call.count -= got;
            }
            call.positionKey = std::move(part.positionKey);
            call.positionPrimary = std::move(part.positionPrimary);
        }
        return listOf(all);
    });
    method("count", 7, IdbOp::Count, [](IdbCall& c, Args a) {
        c.id = argId(a, 0);
        c.store = argText(a, 1);
        c.index = argText(a, 2);
        c.range = argRange(a, 3);
    }, count);
    method("del", 6, IdbOp::Delete, [](IdbCall& c, Args a) {
        c.id = argId(a, 0);
        c.store = argText(a, 1);
        c.range = argRange(a, 2);
    }, ok);
    method("clear", 2, IdbOp::Clear, idStore, ok);
    method("genGet", 2, IdbOp::Generator, idStore, count);
    method("genSet", 3, IdbOp::SetGenerator, [](IdbCall& c, Args a) {
        c.id = argId(a, 0);
        c.store = argText(a, 1);
        c.number = std::floor(argNumber(a, 2));
    }, undefined);
}

void IndexedDbHost::pump() {
    // The events of the notices ran in a task that is over. One that was
    // stopped half-way never said so, and other pages would wait forever.
    if (std::exchange(noticesOut_, false)) {
        IdbCall done;
        done.op = IdbOp::NoticesDone;
        if (own_) runIdbCall(*own_, ownClient_, done);
        else if (host_) host_->call(done);
    }
    if (!*woken_ || !hooks_.runTask) return;
    *woken_ = false;
    // A document that is gone waits for nothing
    if (host_ && host_->use() != StorageUse::Kept) return;
    Value backend = vm_->getGlobal(kGlobalName);
    if (!backend.isObject()) return;
    Value wake = backend.asObject()->get("wake");
    if (!wake.isObject() || !wake.asObject()->isFunction()) return;
    auto* fn = static_cast<Function*>(wake.asObject());
    // fn stays reachable from the backend object, a global, while the task runs
    VM* vm = vm_;
    hooks_.runTask([vm, fn] { vm->callTask(fn, Value::undefined(), {}); }, "indexedDB");
}

std::shared_ptr<IndexedDbHost> installIndexedDb(ScriptContext& page, IndexedDbPageHooks hooks) {
    VM* vm = page.vm();
    if (!vm) return nullptr;
    auto host = std::make_shared<IndexedDbHost>(page, std::move(hooks));
    host->install();
    ScriptResult result = page.evaluate(indexedDbScript(), "<zepra-indexeddb>");
    if (!result.success) std::cerr << "[IndexedDB] page bindings failed to install: " << result.error << std::endl;
    return host;
}

void pumpIndexedDb(IndexedDbHost* host) {
    if (host) host->pump();
}

} // namespace Zepra::WebCore
