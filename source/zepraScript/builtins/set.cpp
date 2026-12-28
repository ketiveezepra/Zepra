// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file set.cpp
 * @brief JavaScript Set and WeakSet
 */

#include "builtins/set.hpp"
#include "builtins/builtin_helpers.hpp"
#include "builtins/collection_fill.hpp"
#include "builtins/list_iterator.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/object_operations.hpp"
#include "runtime/objects/symbol.hpp"
#include "runtime/objects/well_known_symbols.hpp"

#include <cmath>

namespace Zepra::Builtins {

using Runtime::Array;
using Runtime::FunctionCallInfo;
using Runtime::JSError;
using Runtime::VM;

// =============================================================================
// SetObject
// =============================================================================

void SetObject::add(const Value& value) {
    const CollectionKey id = CollectionKey::of(value);
    if (index_.find(id) != index_.end()) return;
    // A -0 member is stored as +0
    Value stored = value;
    if (value.isNumber() && value.asNumber() == 0) stored = Value::number(0);
    index_.emplace(id, entries_.size());
    entries_.push_back({stored, true});
    gcWrite(stored);
    ++live_;
}

bool SetObject::has(const Value& value) const {
    return index_.find(CollectionKey::of(value)) != index_.end();
}

bool SetObject::deleteValue(const Value& value) {
    auto found = index_.find(CollectionKey::of(value));
    if (found == index_.end()) return false;
    Entry& entry = entries_[found->second];
    entry.live = false;
    entry.value = Value::undefined();
    index_.erase(found);
    --live_;
    while (firstLive_ < entries_.size() && !entries_[firstLive_].live) ++firstLive_;
    compact();
    return true;
}

void SetObject::clear() {
    if (walking_ > 0) {
        for (Entry& entry : entries_) {
            entry.live = false;
            entry.value = Value::undefined();
        }
    } else {
        entries_.clear();
        firstLive_ = 0;
        // An open iterator has nothing left; values added later are ahead of it
        cursors_.forEach([](size_t& index) { index = 0; });
    }
    index_.clear();
    live_ = 0;
}

// Drops the dead entries once they outnumber the live ones, unless a forEach
// is holding positions in entries_. Open iterators move with their entries.
void SetObject::compact() {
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
        index_.emplace(CollectionKey::of(entry.value), kept.size());
        kept.push_back(std::move(entry));
    }
    moved[oldSize] = kept.size();
    entries_ = std::move(kept);
    firstLive_ = 0;
    cursors_.forEach([&](size_t& index) { index = moved[std::min(index, oldSize)]; });
}

bool SetObject::step(CollectionCursor& cursor, Value& out) const {
    cursor.index = std::max(cursor.index, firstLive_);
    while (cursor.index < entries_.size()) {
        const Entry& entry = entries_[cursor.index++];
        if (entry.live) {
            out = entry.value;
            return true;
        }
    }
    return false;
}

std::vector<Value> SetObject::values() const {
    std::vector<Value> result;
    result.reserve(live_);
    for (const Entry& entry : entries_) {
        if (entry.live) result.push_back(entry.value);
    }
    return result;
}

void SetObject::forEach(const std::function<void(const Value&)>& fn) {
    struct Walk {
        int& depth;
        explicit Walk(int& d) : depth(d) { ++depth; }
        ~Walk() { --depth; }
    } walk(walking_);
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (!entries_[i].live) continue;
        const Value value = entries_[i].value;
        fn(value);
    }
}

// =============================================================================
// Set built-ins
// =============================================================================

namespace {

VM& runningVM() {
    VM* vm = VM::current();
    if (!vm) throw JSError("TypeError", "Set operation outside a running script");
    return *vm;
}

SetObject* thisSet(const FunctionCallInfo& info, const char* method) {
    const Value self = info.thisValue();
    auto* set = self.isObject() ? dynamic_cast<SetObject*>(self.asObject()) : nullptr;
    if (!set) {
        throw JSError("TypeError", std::string("Method Set.prototype.") + method +
                                   " called on incompatible receiver " + (self.isObject() ? std::string("#<Object>") : self.toString()));
    }
    return set;
}

Runtime::Function* callbackArgument(const Value& value) {
    if (!value.isObject() || !value.asObject()->isFunction()) {
        throw JSError("TypeError", value.toString() + " is not a function");
    }
    return static_cast<Runtime::Function*>(value.asObject());
}

Runtime::Function* asFunction(const Value& value) { return static_cast<Runtime::Function*>(value.asObject()); }

// A Set or any set-like object: a size, has() and keys() (GetSetRecord, ECMA-262 24.2.1.2)
struct SetRecord {
    Value object;
    double size = 0;
    Runtime::Function* hasFunction = nullptr;
    Runtime::Function* keysFunction = nullptr;
    // A real Set whose has and keys are the built-in ones is read directly
    SetObject* native = nullptr;

    SetRecord(const Value& other, const Value& builtinHas, const Value& builtinKeys) : object(other) {
        if (!Runtime::Ops::isObject(other)) {
            throw JSError("TypeError", "The argument must be set-like, got " + other.toString());
        }
        VM& vm = runningVM();
        const double rawSize = vm.getMember(other, "size").toNumber();
        if (std::isnan(rawSize)) throw JSError("TypeError", "The 'size' property must be a number");
        size = std::trunc(rawSize);
        if (size < 0) throw JSError("RangeError", "'" + std::to_string(size) + "' is an invalid size");
        const Value has = vm.getMember(other, "has");
        hasFunction = callbackArgument(has);
        const Value keys = vm.getMember(other, "keys");
        keysFunction = callbackArgument(keys);
        if (auto* set = dynamic_cast<SetObject*>(other.asObject())) {
            if (builtinHas.isObject() && has.asObject() == builtinHas.asObject() &&
                builtinKeys.isObject() && keys.asObject() == builtinKeys.asObject()) {
                native = set;
            }
        }
    }

    bool contains(const Value& value) const {
        if (native) return native->has(value);
        return runningVM().executeCallback(hasFunction, object, {value}).toBoolean();
    }
};

// The walk over other.keys(): GetIteratorFromMethod (7.4.4), then one
// IteratorStepValue per step(). The result of keys() only needs a next().
class KeyWalk {
public:
    explicit KeyWalk(const SetRecord& record) {
        if (record.native) {
            native_ = record.native;
            cursor_ = native_->openCursor();
            return;
        }
        VM& vm = runningVM();
        iterator_ = vm.executeCallback(record.keysFunction, record.object, {});
        if (!Runtime::Ops::isObject(iterator_)) throw JSError("TypeError", "The result of keys() is not an object");
        next_ = vm.getMember(iterator_, "next");
    }

    bool step(Value& out) {
        if (native_) return native_->step(*cursor_, out);
        VM& vm = runningVM();
        if (!Runtime::Ops::isCallable(next_)) throw JSError("TypeError", "The keys() iterator has no next method");
        const Value result = vm.executeCallback(asFunction(next_), iterator_, {});
        if (!Runtime::Ops::isObject(result)) throw JSError("TypeError", "Iterator result is not an object");
        if (vm.getMember(result, "done").toBoolean()) return false;
        out = vm.getMember(result, "value");
        return true;
    }

    // IteratorClose (7.4.11) when the answer is known before the keys end
    void close() {
        if (native_) return;
        VM& vm = runningVM();
        const Value method = vm.getMember(iterator_, "return");
        if (method.isUndefined() || method.isNull()) return;
        if (!Runtime::Ops::isCallable(method)) throw JSError("TypeError", "The iterator's return is not a function");
        const Value result = vm.executeCallback(asFunction(method), iterator_, {});
        if (!Runtime::Ops::isObject(result)) throw JSError("TypeError", "Iterator result is not an object");
    }

private:
    SetObject* native_ = nullptr;
    std::shared_ptr<CollectionCursor> cursor_;
    Value iterator_;
    Value next_;
};

// Visits the receiver's members as they are at each step: `visit` runs
// other.has(), which may add to and delete from the receiver. False stops.
template <typename Visit>
bool walkMembers(SetObject* self, Visit visit) {
    const std::shared_ptr<CollectionCursor> cursor = self->openCursor();
    Value member;
    while (self->step(*cursor, member)) {
        if (!visit(member)) return false;
    }
    return true;
}

// The result of a set method is a plain Set (it inherits from %Set.prototype%,
// whatever the receiver's class), here with a copy of the receiver's members
SetObject* newResult(Object* prototype, const SetObject* copyOf = nullptr) {
    auto* set = new SetObject();
    set->setPrototype(prototype);
    if (copyOf) {
        for (const Value& value : copyOf->values()) set->add(value);
    }
    return set;
}

} // namespace

Value SetBuiltin::makeIterator(SetObject* set, bool entries) {
    return IteratorBuiltin::makeLiveIterator(Value::object(set), set->openCursor(),
        [set, entries](CollectionCursor& cursor, Value& out) {
            if (!set->step(cursor, out)) return false;
            if (entries) out = Value::object(new Array(std::vector<Value>{out, out}));
            return true;
        }, ListIteratorKind::Set);
}

Object* SetBuiltin::createSetPrototype() {
    auto* prototype = new Object();

    defineMethod(prototype, "add", [](const FunctionCallInfo& info) -> Value {
        thisSet(info, "add")->add(info.argument(0));
        return info.thisValue();
    }, 1);

    const Value builtinHas = Value::object(defineMethod(prototype, "has", [](const FunctionCallInfo& info) -> Value {
        return Value::boolean(thisSet(info, "has")->has(info.argument(0)));
    }, 1));

    defineMethod(prototype, "delete", [](const FunctionCallInfo& info) -> Value {
        return Value::boolean(thisSet(info, "delete")->deleteValue(info.argument(0)));
    }, 1);

    defineMethod(prototype, "clear", [](const FunctionCallInfo& info) -> Value {
        thisSet(info, "clear")->clear();
        return Value::undefined();
    }, 0);

    defineMethod(prototype, "forEach", [](const FunctionCallInfo& info) -> Value {
        SetObject* set = thisSet(info, "forEach");
        Runtime::Function* callback = callbackArgument(info.argument(0));
        const Value thisArg = info.argument(1);
        const Value self = info.thisValue();
        VM& vm = runningVM();
        set->forEach([&](const Value& value) { vm.executeCallback(callback, thisArg, {value, value, self}); });
        return Value::undefined();
    }, 1);

    Function* values = defineMethod(prototype, "values", [](const FunctionCallInfo& info) -> Value {
        return makeIterator(thisSet(info, "values"));
    }, 0);
    const Value builtinKeys = Value::object(values);
    defineHidden(prototype, "keys", builtinKeys);
    defineHidden(prototype, Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::Iterator), builtinKeys);

    defineMethod(prototype, "entries", [](const FunctionCallInfo& info) -> Value {
        return makeIterator(thisSet(info, "entries"), true);
    }, 0);

    Runtime::PropertyDescriptor size;
    size.getter = Value::object(new Function("get size", [](const FunctionCallInfo& info) -> Value {
        return Value::number(static_cast<double>(thisSet(info, "size")->size()));
    }, 0));
    size.attributes = Runtime::PropertyAttribute::Configurable;
    prototype->defineProperty("size", size);

    // ---- set algebra (ES2025, ECMA-262 24.2.4) ----
    // Each method reads `other` in the order the specification gives (size,
    // has, keys), walks whichever side it names, and returns a plain Set.

    auto method = [&](const char* name, std::function<Value(SetObject*, const SetRecord&, Object*)> body) {
        Runtime::retaining(defineMethod(prototype, name,
            [name, body, prototype, builtinHas, builtinKeys](const FunctionCallInfo& info) -> Value {
                SetObject* self = thisSet(info, name);
                const SetRecord other(info.argument(0), builtinHas, builtinKeys);
                return body(self, other, prototype);
            }, 1), prototype, builtinHas, builtinKeys);
    };

    method("union", [](SetObject* self, const SetRecord& other, Object* proto) -> Value {
        KeyWalk keys(other);
        SetObject* result = newResult(proto, self);
        Value key;
        while (keys.step(key)) result->add(key);
        return Value::object(result);
    });

    method("intersection", [](SetObject* self, const SetRecord& other, Object* proto) -> Value {
        SetObject* result = newResult(proto);
        if (static_cast<double>(self->size()) <= other.size) {
            walkMembers(self, [&](const Value& member) {
                if (other.contains(member)) result->add(member);
                return true;
            });
        } else {
            KeyWalk keys(other);
            Value key;
            while (keys.step(key)) {
                if (self->has(key)) result->add(key);
            }
        }
        return Value::object(result);
    });

    method("difference", [](SetObject* self, const SetRecord& other, Object* proto) -> Value {
        SetObject* result = newResult(proto, self);
        if (static_cast<double>(self->size()) <= other.size) {
            walkMembers(self, [&](const Value& member) {
                if (other.contains(member)) result->deleteValue(member);
                return true;
            });
        } else {
            KeyWalk keys(other);
            Value key;
            while (keys.step(key)) result->deleteValue(key);
        }
        return Value::object(result);
    });

    method("symmetricDifference", [](SetObject* self, const SetRecord& other, Object* proto) -> Value {
        KeyWalk keys(other);
        SetObject* result = newResult(proto, self);
        Value key;
        while (keys.step(key)) {
            if (self->has(key)) result->deleteValue(key);
            else result->add(key);
        }
        return Value::object(result);
    });

    method("isSubsetOf", [](SetObject* self, const SetRecord& other, Object*) -> Value {
        if (static_cast<double>(self->size()) > other.size) return Value::boolean(false);
        return Value::boolean(walkMembers(self, [&](const Value& member) { return other.contains(member); }));
    });

    method("isSupersetOf", [](SetObject* self, const SetRecord& other, Object*) -> Value {
        if (static_cast<double>(self->size()) < other.size) return Value::boolean(false);
        KeyWalk keys(other);
        Value key;
        while (keys.step(key)) {
            if (!self->has(key)) {
                keys.close();
                return Value::boolean(false);
            }
        }
        return Value::boolean(true);
    });

    method("isDisjointFrom", [](SetObject* self, const SetRecord& other, Object*) -> Value {
        if (static_cast<double>(self->size()) <= other.size) {
            return Value::boolean(walkMembers(self, [&](const Value& member) { return !other.contains(member); }));
        }
        KeyWalk keys(other);
        Value key;
        while (keys.step(key)) {
            if (self->has(key)) {
                keys.close();
                return Value::boolean(false);
            }
        }
        return Value::boolean(true);
    });

    defineConstant(prototype, Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::ToStringTag), makeString("Set"));
    return prototype;
}

Function* SetBuiltin::createSetConstructor(Object* prototype) {
    const Value builtinAdd = prototype->get("add");
    auto* constructor = Zepra::Runtime::retaining(new Function("Set", [prototype, builtinAdd](const FunctionCallInfo& info) -> Value {
        const Value self = info.thisValue();
        if (!self.isObject() || !inheritsFrom(self.asObject(), prototype)) {
            throw JSError("TypeError", "Constructor Set requires 'new'");
        }
        auto* set = Runtime::collectable(new SetObject());
        set->setPrototype(self.asObject()->prototype());

        const Value iterable = info.argument(0);
        if (!iterable.isUndefined() && !iterable.isNull()) {
            VM& vm = runningVM();
            Function* adder = replacedAdder(vm, Value::object(set), "add", builtinAdd);
            vm.forOf(iterable, [&](const Value& value) {
                if (adder) vm.executeCallback(adder, Value::object(set), {value});
                else set->add(value);
                return true;
            });
        }
        return Value::object(set);
    }, 0), prototype, builtinAdd);
    defineHidden(constructor, "prototype", Value::object(prototype));
    defineHidden(prototype, "constructor", Value::object(constructor));

    // get Set[Symbol.species]: the constructor itself (24.2.3.2)
    Runtime::PropertyDescriptor species;
    species.getter = Value::object(new Function("get [Symbol.species]",
        [](const FunctionCallInfo& info) -> Value { return info.thisValue(); }, 0));
    species.attributes = Runtime::PropertyAttribute::Configurable;
    constructor->defineProperty(Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::Species), species);
    return constructor;
}

// =============================================================================
// WeakSet
// =============================================================================

bool WeakSetObject::accepts(const Value& value) {
    if (value.isSymbol()) return !Runtime::SymbolRegistry::instance().symbolKeyFor(value);
    return Runtime::Ops::isObject(value);
}

void WeakSetObject::add(const Value& value) {
    if (value.isSymbol()) symbolMembers_.insert(value.asSymbol());
    else add(value.asObject());
}

bool WeakSetObject::has(const Value& value) const {
    if (value.isSymbol()) return symbolMembers_.count(value.asSymbol()) != 0;
    return Runtime::Ops::isObject(value) && has(value.asObject());
}

bool WeakSetObject::deleteValue(const Value& value) {
    if (value.isSymbol()) return symbolMembers_.erase(value.asSymbol()) != 0;
    return Runtime::Ops::isObject(value) && deleteValue(value.asObject());
}

namespace {

WeakSetObject* thisWeakSet(const FunctionCallInfo& info, const char* method) {
    const Value self = info.thisValue();
    auto* set = self.isObject() ? dynamic_cast<WeakSetObject*>(self.asObject()) : nullptr;
    if (!set) {
        throw JSError("TypeError", std::string("Method WeakSet.prototype.") + method +
                                   " called on incompatible receiver " + (self.isObject() ? std::string("#<Object>") : self.toString()));
    }
    return set;
}

} // namespace

Object* SetBuiltin::createWeakSetPrototype() {
    auto* prototype = new Object();

    defineMethod(prototype, "add", [](const FunctionCallInfo& info) -> Value {
        WeakSetObject* set = thisWeakSet(info, "add");
        if (!WeakSetObject::accepts(info.argument(0))) {
            throw JSError("TypeError", "Invalid value used in weak set");
        }
        set->add(info.argument(0));
        return info.thisValue();
    }, 1);
    defineMethod(prototype, "has", [](const FunctionCallInfo& info) -> Value {
        WeakSetObject* set = thisWeakSet(info, "has");
        return Value::boolean(set->has(info.argument(0)));
    }, 1);
    defineMethod(prototype, "delete", [](const FunctionCallInfo& info) -> Value {
        WeakSetObject* set = thisWeakSet(info, "delete");
        return Value::boolean(set->deleteValue(info.argument(0)));
    }, 1);
    defineConstant(prototype, Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::ToStringTag), makeString("WeakSet"));
    return prototype;
}

Function* SetBuiltin::createWeakSetConstructor(Object* prototype) {
    const Value builtinAdd = prototype->get("add");
    auto* constructor = Zepra::Runtime::retaining(new Function("WeakSet", [prototype, builtinAdd](const FunctionCallInfo& info) -> Value {
        const Value self = info.thisValue();
        if (!self.isObject() || !inheritsFrom(self.asObject(), prototype)) {
            throw JSError("TypeError", "Constructor WeakSet requires 'new'");
        }
        auto* set = new WeakSetObject();
        set->setPrototype(self.asObject()->prototype());

        const Value iterable = info.argument(0);
        if (!iterable.isUndefined() && !iterable.isNull()) {
            VM& vm = runningVM();
            Function* adder = replacedAdder(vm, Value::object(set), "add", builtinAdd);
            vm.forOf(iterable, [&](const Value& value) {
                if (adder) {
                    vm.executeCallback(adder, Value::object(set), {value});
                    return true;
                }
                if (!WeakSetObject::accepts(value)) throw JSError("TypeError", "Invalid value used in weak set");
                set->add(value);
                return true;
            });
        }
        return Value::object(set);
    }, 0), prototype, builtinAdd);
    defineHidden(constructor, "prototype", Value::object(prototype));
    defineHidden(prototype, "constructor", Value::object(constructor));
    return constructor;
}

} // namespace Zepra::Builtins
