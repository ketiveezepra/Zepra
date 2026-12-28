// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file map.cpp
 * @brief JavaScript Map
 */

#include "builtins/map.hpp"
#include "builtins/builtin_helpers.hpp"
#include "builtins/collection_fill.hpp"
#include "builtins/list_iterator.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/well_known_symbols.hpp"

namespace Zepra::Builtins {

using Runtime::Array;
using Runtime::FunctionCallInfo;
using Runtime::JSError;
using Runtime::VM;

// =============================================================================
// MapObject
// =============================================================================

void MapObject::set(const Value& key, const Value& value) {
    const CollectionKey id = CollectionKey::of(key);
    auto found = index_.find(id);
    if (found != index_.end()) {
        entries_[found->second].value = value;
        gcWrite(value);
        return;
    }
    // A -0 key is stored as +0
    Value stored = key;
    if (key.isNumber() && key.asNumber() == 0) stored = Value::number(0);
    index_.emplace(id, entries_.size());
    entries_.push_back({stored, value, true});
    gcWrite(stored);
    gcWrite(value);
    ++live_;
}

Value MapObject::get(const Value& key) const {
    auto found = index_.find(CollectionKey::of(key));
    return found == index_.end() ? Value::undefined() : entries_[found->second].value;
}

bool MapObject::has(const Value& key) const {
    return index_.find(CollectionKey::of(key)) != index_.end();
}

bool MapObject::deleteKey(const Value& key) {
    auto found = index_.find(CollectionKey::of(key));
    if (found == index_.end()) return false;
    Entry& entry = entries_[found->second];
    entry.live = false;
    entry.key = Value::undefined();
    entry.value = Value::undefined();
    index_.erase(found);
    --live_;
    while (firstLive_ < entries_.size() && !entries_[firstLive_].live) ++firstLive_;
    compact();
    return true;
}

void MapObject::clear() {
    if (walking_ > 0) {
        for (Entry& entry : entries_) {
            entry.live = false;
            entry.key = Value::undefined();
            entry.value = Value::undefined();
        }
    } else {
        entries_.clear();
        firstLive_ = 0;
        // An open iterator has nothing left; entries added later are ahead of it
        cursors_.forEach([](size_t& index) { index = 0; });
    }
    index_.clear();
    live_ = 0;
}

// Drops the dead entries once they outnumber the live ones, unless a
// forEach is holding positions in entries_. Open iterators move with their
// entries.
void MapObject::compact() {
    if (walking_ > 0 || entries_.size() < 32 || live_ * 2 >= entries_.size()) return;
    const size_t oldSize = entries_.size();
    // moved[i]: the new index of entry i, or of the next live entry after a dead one
    std::vector<size_t> moved(oldSize + 1);
    std::vector<Entry> kept;
    kept.reserve(live_);
    index_.clear();
    for (size_t i = 0; i < oldSize; ++i) {
        Entry& entry = entries_[i];
        moved[i] = kept.size();
        if (!entry.live) continue;
        index_.emplace(CollectionKey::of(entry.key), kept.size());
        kept.push_back(std::move(entry));
    }
    moved[oldSize] = kept.size();
    entries_ = std::move(kept);
    firstLive_ = 0;
    cursors_.forEach([&](size_t& index) { index = moved[std::min(index, oldSize)]; });
}

bool MapObject::step(CollectionCursor& cursor, Value& key, Value& value) const {
    cursor.index = std::max(cursor.index, firstLive_);
    while (cursor.index < entries_.size()) {
        const Entry& entry = entries_[cursor.index++];
        if (entry.live) {
            key = entry.key;
            value = entry.value;
            return true;
        }
    }
    return false;
}

std::vector<std::pair<Value, Value>> MapObject::entries() const {
    std::vector<std::pair<Value, Value>> result;
    result.reserve(live_);
    for (const Entry& entry : entries_) {
        if (entry.live) result.emplace_back(entry.key, entry.value);
    }
    return result;
}

std::vector<Value> MapObject::keys() const {
    std::vector<Value> result;
    result.reserve(live_);
    for (const Entry& entry : entries_) {
        if (entry.live) result.push_back(entry.key);
    }
    return result;
}

std::vector<Value> MapObject::values() const {
    std::vector<Value> result;
    result.reserve(live_);
    for (const Entry& entry : entries_) {
        if (entry.live) result.push_back(entry.value);
    }
    return result;
}

void MapObject::forEach(const std::function<void(const Value&, const Value&)>& fn) {
    struct Walk {
        int& depth;
        explicit Walk(int& d) : depth(d) { ++depth; }
        ~Walk() { --depth; }
    } walk(walking_);
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (!entries_[i].live) continue;
        const Value key = entries_[i].key;
        const Value value = entries_[i].value;
        fn(key, value);
    }
}

// =============================================================================
// Map built-ins
// =============================================================================

namespace {

MapObject* thisMap(const FunctionCallInfo& info, const char* method) {
    const Value self = info.thisValue();
    auto* map = self.isObject() ? dynamic_cast<MapObject*>(self.asObject()) : nullptr;
    if (!map) {
        throw JSError("TypeError", std::string("Method Map.prototype.") + method +
                                   " called on incompatible receiver " + (self.isObject() ? std::string("#<Object>") : self.toString()));
    }
    return map;
}

VM& runningVM() {
    VM* vm = VM::current();
    if (!vm) throw JSError("TypeError", "Map operation outside a running script");
    return *vm;
}

Runtime::Function* callbackArgument(const Value& value, const char* method) {
    if (!value.isObject() || !value.asObject()->isFunction()) {
        throw JSError("TypeError", std::string(value.toString()) + " is not a function (Map." + method + ")");
    }
    return static_cast<Runtime::Function*>(value.asObject());
}

std::vector<Value> pair(const Value& key, const Value& value) {
    return {key, value};
}

} // namespace

Value MapBuiltin::makeIterator(MapObject* map, IterationKind kind) {
    return IteratorBuiltin::makeLiveIterator(Value::object(map), map->openCursor(),
        [map, kind](CollectionCursor& cursor, Value& out) {
            Value key, value;
            if (!map->step(cursor, key, value)) return false;
            if (kind == IterationKind::Keys) out = key;
            else if (kind == IterationKind::Values) out = value;
            else out = Value::object(new Array(pair(key, value)));
            return true;
        }, ListIteratorKind::Map);
}

Object* MapBuiltin::createMapPrototype() {
    auto* prototype = new Object();

    defineMethod(prototype, "get", [](const FunctionCallInfo& info) -> Value {
        return thisMap(info, "get")->get(info.argument(0));
    }, 1);

    defineMethod(prototype, "set", [](const FunctionCallInfo& info) -> Value {
        thisMap(info, "set")->set(info.argument(0), info.argument(1));
        return info.thisValue();
    }, 2);

    defineStandardMethod(prototype, "getOrInsert", [](const FunctionCallInfo& info) -> Value {
        MapObject* map = thisMap(info, "getOrInsert");
        const Value key = info.argument(0);
        if (!map->has(key)) map->set(key, info.argument(1));
        return map->get(key);
    }, 2);

    defineStandardMethod(prototype, "getOrInsertComputed", [](const FunctionCallInfo& info) -> Value {
        MapObject* map = thisMap(info, "getOrInsertComputed");
        Runtime::Function* callback = callbackArgument(info.argument(1), "getOrInsertComputed");
        Value key = info.argument(0);
        if (key.isNumber() && key.asNumber() == 0) key = Value::number(0);   // -0 is stored as +0
        if (map->has(key)) return map->get(key);
        // The callback may have added the key itself: its result wins
        const Value value = runningVM().executeCallback(callback, Value::undefined(), {key});
        map->set(key, value);
        return value;
    }, 2);

    defineMethod(prototype, "has", [](const FunctionCallInfo& info) -> Value {
        return Value::boolean(thisMap(info, "has")->has(info.argument(0)));
    }, 1);

    defineMethod(prototype, "delete", [](const FunctionCallInfo& info) -> Value {
        return Value::boolean(thisMap(info, "delete")->deleteKey(info.argument(0)));
    }, 1);

    defineMethod(prototype, "clear", [](const FunctionCallInfo& info) -> Value {
        thisMap(info, "clear")->clear();
        return Value::undefined();
    }, 0);

    defineMethod(prototype, "forEach", [](const FunctionCallInfo& info) -> Value {
        MapObject* map = thisMap(info, "forEach");
        Runtime::Function* callback = callbackArgument(info.argument(0), "forEach");
        const Value thisArg = info.argument(1);
        const Value self = info.thisValue();
        VM& vm = runningVM();
        map->forEach([&](const Value& key, const Value& value) {
            vm.executeCallback(callback, thisArg, {value, key, self});
        });
        return Value::undefined();
    }, 1);

    defineMethod(prototype, "keys", [](const FunctionCallInfo& info) -> Value {
        return makeIterator(thisMap(info, "keys"), IterationKind::Keys);
    }, 0);

    defineMethod(prototype, "values", [](const FunctionCallInfo& info) -> Value {
        return makeIterator(thisMap(info, "values"), IterationKind::Values);
    }, 0);

    Function* entries = defineMethod(prototype, "entries", [](const FunctionCallInfo& info) -> Value {
        return makeIterator(thisMap(info, "entries"), IterationKind::Entries);
    }, 0);
    defineHidden(prototype, Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::Iterator), Value::object(entries));

    // size is an accessor on the prototype, not an own data property
    Runtime::PropertyDescriptor size;
    size.getter = Value::object(new Function("get size", [](const FunctionCallInfo& info) -> Value {
        return Value::number(static_cast<double>(thisMap(info, "size")->size()));
    }, 0));
    size.attributes = Runtime::PropertyAttribute::Configurable;
    prototype->defineProperty("size", size);

    defineConstant(prototype, Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::ToStringTag), makeString("Map"));
    return prototype;
}

Function* MapBuiltin::createMapConstructor(Object* prototype) {
    const Value builtinSet = prototype->get("set");
    auto* constructor = Zepra::Runtime::retaining(new Function("Map", [prototype, builtinSet](const FunctionCallInfo& info) -> Value {
        // `new Map()` arrives with a fresh object inheriting from Map.prototype; a plain call does not
        const Value self = info.thisValue();
        if (!self.isObject() || !inheritsFrom(self.asObject(), prototype)) {
            throw JSError("TypeError", "Constructor Map requires 'new'");
        }
        auto* map = Runtime::collectable(new MapObject());
        map->setPrototype(self.asObject()->prototype());

        const Value iterable = info.argument(0);
        if (!iterable.isUndefined() && !iterable.isNull()) {
            VM& vm = runningVM();
            Function* adder = replacedAdder(vm, Value::object(map), "set", builtinSet);
            forEachEntry(vm, iterable, [&](const Value& key, const Value& value) {
                if (adder) vm.executeCallback(adder, Value::object(map), {key, value});
                else map->set(key, value);
            });
        }
        return Value::object(map);
    }, 0), prototype, builtinSet);

    defineHidden(constructor, "prototype", Value::object(prototype));
    defineHidden(prototype, "constructor", Value::object(constructor));

    // get Map[Symbol.species]: the constructor itself (24.1.2.2)
    Runtime::PropertyDescriptor species;
    species.getter = Value::object(new Function("get [Symbol.species]",
        [](const FunctionCallInfo& info) -> Value { return info.thisValue(); }, 0));
    species.attributes = Runtime::PropertyAttribute::Configurable;
    constructor->defineProperty(Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::Species), species);

    // Map.groupBy(items, callback): key -> array of the items that produced it
    Zepra::Runtime::retaining(defineMethod(constructor, "groupBy", [prototype](const FunctionCallInfo& info) -> Value {
        Runtime::Function* callback = callbackArgument(info.argument(1), "groupBy");
        VM& vm = runningVM();
        auto* groups = Runtime::collectable(new MapObject());
        groups->setPrototype(prototype);
        double index = 0;
        vm.forOf(info.argument(0), [&](const Value& item) {
            const Value key = vm.executeCallback(callback, Value::undefined(), {item, Value::number(index++)});
            Value group = groups->get(key);
            if (!group.isObject()) {
                group = Value::object(Runtime::collectable(new Array()));
                groups->set(key, group);
            }
            static_cast<Array*>(group.asObject())->push(item);
            return true;
        });
        return Value::object(groups);
    }, 2), prototype);
    return constructor;
}

} // namespace Zepra::Builtins
