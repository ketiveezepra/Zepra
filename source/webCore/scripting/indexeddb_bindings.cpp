// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file indexeddb_bindings.cpp
 * @brief The natives behind indexedDB (__zepraIdbBackend) and the page's
 *        place among the clients of its origin's databases.
 */

#include "scripting/indexeddb_bindings.hpp"
#include "scripting/indexeddb_script.hpp"
#include "scripting/indexeddb_store.hpp"
#include "scripting/main_thread_wake.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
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

}  // namespace

class IndexedDbHost : public std::enable_shared_from_this<IndexedDbHost> {
public:
    IndexedDbHost(VM* vm, IndexedDbPageHooks hooks)
        : vm_(vm), hooks_(std::move(hooks)), woken_(std::make_shared<bool>(false)) {}

    ~IndexedDbHost() {
        // Connections close and unfinished transactions are undone; no script runs
        if (origin_) origin_->removeClient(client_);
    }

    void install();
    void pump();

private:
    /// The databases of the page's origin; the page becomes a client on first use
    IdbOrigin& origin() {
        if (!origin_) {
            origin_ = idbOriginFor(hooks_.origin ? hooks_.origin() : std::string());
            // The flag outlives the host inside the store's copy of the callback
            client_ = origin_->addClient([woken = woken_] {
                *woken = true;
                wakeMainThread();
            });
        }
        return *origin_;
    }

    VM* vm_;
    IndexedDbPageHooks hooks_;
    std::shared_ptr<IdbOrigin> origin_;
    uint64_t client_ = 0;
    std::shared_ptr<bool> woken_;
};

void IndexedDbHost::install() {
    auto* backend = new Object();
    backend->setPrototype(vm_->intrinsic(VM::Intrinsic::Object));
    vm_->setGlobal(kGlobalName, Value::object(backend));

    std::weak_ptr<IndexedDbHost> weak = weak_from_this();
    using Args = const std::vector<Value>&;
    using Body = std::function<Value(IdbOrigin&, uint64_t, Args)>;
    // Every native works on the page's origin as the page's client; after
    // the host is gone (the page is closing) it does nothing
    auto method = [&](const char* name, size_t arity, Body body) {
        PropertyDescriptor desc;
        desc.value = Value::object(createNativeFunction(name,
            [weak, body = std::move(body)](Context*, const std::vector<Value>& args) -> Value {
                auto host = weak.lock();
                if (!host) return Value::undefined();
                IdbOrigin& origin = host->origin();
                return body(origin, host->client_, args);
            }, arity));
        desc.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable;
        backend->defineProperty(name, desc);
    };

    // ---- keys ----
    method("numKey", 1, [](IdbOrigin&, uint64_t, Args a) { return str(numberKey(argNumber(a, 0))); });
    method("keyNum", 1, [](IdbOrigin&, uint64_t, Args a) { return number(keyNumber(argText(a, 0))); });

    // ---- databases, connections, the open queue ----
    // list(): name, version, name, version, ...
    method("list", 0, [](IdbOrigin& o, uint64_t, Args) {
        auto* array = new Array();
        for (const auto& [name, version] : o.databases()) {
            array->push(str(name));
            array->push(number(version));
        }
        return Value::object(array);
    });
    method("dbVersion", 1, [](IdbOrigin& o, uint64_t, Args a) { return number(o.version(argText(a, 0))); });
    method("enqueue", 1, [](IdbOrigin& o, uint64_t c, Args a) { return number(static_cast<double>(o.enqueue(c, argText(a, 0)))); });
    method("isFront", 1, [](IdbOrigin& o, uint64_t, Args a) { return Value::boolean(o.isFront(argId(a, 0))); });
    method("dequeue", 1, [](IdbOrigin& o, uint64_t c, Args a) {
        o.dequeue(c, argId(a, 0));
        return Value::undefined();
    });
    method("connect", 1, [](IdbOrigin& o, uint64_t c, Args a) { return number(static_cast<double>(o.connect(c, argText(a, 0)))); });
    method("others", 2, [](IdbOrigin& o, uint64_t, Args a) {
        return number(static_cast<double>(o.otherConnections(argText(a, 0), argId(a, 1))));
    });
    // notify(name, connection, oldVersion, newVersion): newVersion < 0 for a deletion
    method("notify", 4, [](IdbOrigin& o, uint64_t c, Args a) {
        return number(static_cast<double>(o.notify(c, argText(a, 0), argId(a, 1), argNumber(a, 2), argNumber(a, 3))));
    });
    // notices(): connection, oldVersion, newVersion, ... for this page's connections
    method("notices", 0, [](IdbOrigin& o, uint64_t c, Args) {
        auto* array = new Array();
        for (const IdbNotice& notice : o.takeNotices(c)) {
            array->push(number(static_cast<double>(notice.connection)));
            array->push(number(notice.oldVersion));
            array->push(number(notice.newVersion));
        }
        return Value::object(array);
    });
    method("pendingNotices", 1, [](IdbOrigin& o, uint64_t, Args a) {
        return number(static_cast<double>(o.pendingNotices(argText(a, 0))));
    });
    method("closing", 1, [](IdbOrigin& o, uint64_t c, Args a) {
        o.setClosing(c, argId(a, 0));
        return Value::undefined();
    });
    method("close", 1, [](IdbOrigin& o, uint64_t c, Args a) {
        o.close(c, argId(a, 0));
        return Value::undefined();
    });
    method("deleteDb", 1, [](IdbOrigin& o, uint64_t c, Args a) { return Value::boolean(o.deleteDatabase(c, argText(a, 0))); });

    // ---- schema, as a connection sees it (undefined: no such connection, store or index) ----
    auto owns = [](IdbOrigin& o, uint64_t c, uint64_t connection) {
        // A page reads only through its own connections
        return o.ownsConnection(c, connection);
    };
    method("storeNames", 1, [owns](IdbOrigin& o, uint64_t c, Args a) {
        const uint64_t connection = argId(a, 0);
        auto names = owns(o, c, connection) ? o.storeNames(connection) : std::nullopt;
        return names ? listOf(*names) : Value::undefined();
    });
    // storeInfo(connection, store): [key path, autoIncrement]
    method("storeInfo", 2, [owns](IdbOrigin& o, uint64_t c, Args a) {
        const uint64_t connection = argId(a, 0);
        auto info = owns(o, c, connection) ? o.storeInfo(connection, argText(a, 1)) : std::nullopt;
        if (!info) return Value::undefined();
        auto* array = new Array();
        array->push(str(info->keyPath));
        array->push(Value::boolean(info->autoIncrement));
        return Value::object(array);
    });
    method("indexNames", 2, [owns](IdbOrigin& o, uint64_t c, Args a) {
        const uint64_t connection = argId(a, 0);
        auto names = owns(o, c, connection) ? o.indexNames(connection, argText(a, 1)) : std::nullopt;
        return names ? listOf(*names) : Value::undefined();
    });
    // indexInfo(connection, store, index): [key path, unique, multiEntry]
    method("indexInfo", 3, [owns](IdbOrigin& o, uint64_t c, Args a) {
        const uint64_t connection = argId(a, 0);
        auto info = owns(o, c, connection) ? o.indexInfo(connection, argText(a, 1), argText(a, 2)) : std::nullopt;
        if (!info) return Value::undefined();
        auto* array = new Array();
        array->push(str(info->keyPath));
        array->push(Value::boolean(info->unique));
        array->push(Value::boolean(info->multiEntry));
        return Value::object(array);
    });

    // ---- transactions ----
    // txBegin(connection, mode, [store names]): mode 0 readonly, 1 readwrite, 2 versionchange
    method("txBegin", 3, [](IdbOrigin& o, uint64_t c, Args a) {
        const double mode = argNumber(a, 1);
        const IdbMode as = mode == 2 ? IdbMode::VersionChange : mode == 1 ? IdbMode::ReadWrite : IdbMode::ReadOnly;
        return number(static_cast<double>(o.begin(c, argId(a, 0), as, argList(a, 2))));
    });
    method("txCanStart", 1, [](IdbOrigin& o, uint64_t c, Args a) { return Value::boolean(o.canStart(c, argId(a, 0))); });
    method("txCommit", 1, [](IdbOrigin& o, uint64_t c, Args a) {
        o.commit(c, argId(a, 0));
        return Value::undefined();
    });
    method("txAbort", 1, [](IdbOrigin& o, uint64_t c, Args a) {
        o.abort(c, argId(a, 0));
        return Value::undefined();
    });

    // ---- schema changes of a versionchange transaction ----
    method("setVersion", 2, [](IdbOrigin& o, uint64_t c, Args a) {
        return Value::boolean(o.setVersion(c, argId(a, 0), std::floor(argNumber(a, 1))));
    });
    method("storeCreate", 4, [](IdbOrigin& o, uint64_t c, Args a) {
        return Value::boolean(o.createStore(c, argId(a, 0), argText(a, 1), argText(a, 2), argFlag(a, 3)));
    });
    method("storeDelete", 2, [](IdbOrigin& o, uint64_t c, Args a) {
        return Value::boolean(o.deleteStore(c, argId(a, 0), argText(a, 1)));
    });
    method("storeRename", 3, [](IdbOrigin& o, uint64_t c, Args a) {
        return Value::boolean(o.renameStore(c, argId(a, 0), argText(a, 1), argText(a, 2)));
    });
    method("indexCreate", 6, [](IdbOrigin& o, uint64_t c, Args a) {
        return Value::boolean(o.createIndex(c, argId(a, 0), argText(a, 1), argText(a, 2), argText(a, 3), argFlag(a, 4), argFlag(a, 5)));
    });
    method("indexDelete", 3, [](IdbOrigin& o, uint64_t c, Args a) {
        return Value::boolean(o.deleteIndex(c, argId(a, 0), argText(a, 1), argText(a, 2)));
    });
    method("indexRename", 4, [](IdbOrigin& o, uint64_t c, Args a) {
        return Value::boolean(o.renameIndex(c, argId(a, 0), argText(a, 1), argText(a, 2), argText(a, 3)));
    });
    // indexAdd(transaction, store, index, index key, store key): 0 added, 2 not unique, 4 failed
    method("indexAdd", 5, [](IdbOrigin& o, uint64_t c, Args a) {
        return number(static_cast<double>(o.addIndexKey(c, argId(a, 0), argText(a, 1), argText(a, 2), argText(a, 3), argText(a, 4))));
    });

    // ---- records ----
    // put(transaction, store, key, value, noOverwrite, [index name, index key, ...]): an IdbPut number
    method("put", 6, [](IdbOrigin& o, uint64_t c, Args a) {
        const std::vector<std::string> flat = argList(a, 5);
        std::vector<std::pair<std::string, std::string>> indexKeys;
        indexKeys.reserve(flat.size() / 2);
        for (size_t i = 0; i + 1 < flat.size(); i += 2) indexKeys.emplace_back(flat[i], flat[i + 1]);
        return number(static_cast<double>(o.put(c, argId(a, 0), argText(a, 1), argText(a, 2), argText(a, 3), argFlag(a, 4), indexKeys)));
    });
    // seek(transaction, store, index, lower, lowerOpen, upper, upperOpen, direction, position key,
    //      position store key, target key, target store key, wantValue): [key, store key, value] or undefined
    method("seek", 13, [](IdbOrigin& o, uint64_t c, Args a) {
        const double d = argNumber(a, 7);
        const IdbDirection direction = d == 1 ? IdbDirection::NextUnique : d == 2 ? IdbDirection::Prev
                                     : d == 3 ? IdbDirection::PrevUnique : IdbDirection::Next;
        auto found = o.seek(c, argId(a, 0), argText(a, 1), argText(a, 2), argRange(a, 3), direction, argText(a, 8), argText(a, 9),
                            argText(a, 10), argText(a, 11), argFlag(a, 12));
        if (!found) return Value::undefined();
        auto* array = new Array();
        array->push(str(found->key));
        array->push(str(found->primaryKey));
        array->push(str(found->value));
        return Value::object(array);
    });
    // getAll(transaction, store, index, lower, lowerOpen, upper, upperOpen, count, keys)
    method("getAll", 9, [](IdbOrigin& o, uint64_t c, Args a) {
        const double limit = argNumber(a, 7);
        const size_t count = limit >= 1 && limit <= 4294967295.0 ? static_cast<size_t>(limit) : 0;
        auto all = o.getAll(c, argId(a, 0), argText(a, 1), argText(a, 2), argRange(a, 3), count, argFlag(a, 8));
        return all ? listOf(*all) : Value::undefined();
    });
    method("count", 7, [](IdbOrigin& o, uint64_t c, Args a) {
        return number(static_cast<double>(o.count(c, argId(a, 0), argText(a, 1), argText(a, 2), argRange(a, 3))));
    });
    method("del", 6, [](IdbOrigin& o, uint64_t c, Args a) {
        return Value::boolean(o.remove(c, argId(a, 0), argText(a, 1), argRange(a, 2)));
    });
    method("clear", 2, [](IdbOrigin& o, uint64_t c, Args a) { return Value::boolean(o.clear(c, argId(a, 0), argText(a, 1))); });
    method("genGet", 2, [](IdbOrigin& o, uint64_t c, Args a) { return number(o.generator(c, argId(a, 0), argText(a, 1))); });
    method("genSet", 3, [](IdbOrigin& o, uint64_t c, Args a) {
        o.setGenerator(c, argId(a, 0), argText(a, 1), std::floor(argNumber(a, 2)));
        return Value::undefined();
    });
}

void IndexedDbHost::pump() {
    if (!*woken_ || !hooks_.runTask) return;
    *woken_ = false;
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
    auto host = std::make_shared<IndexedDbHost>(vm, std::move(hooks));
    host->install();
    ScriptResult result = page.evaluate(indexedDbScript(), "<zepra-indexeddb>");
    if (!result.success) std::cerr << "[IndexedDB] page bindings failed to install: " << result.error << std::endl;
    return host;
}

void pumpIndexedDb(IndexedDbHost* host) {
    if (host) host->pump();
}

} // namespace Zepra::WebCore
