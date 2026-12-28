// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file array.cpp
 * @brief The Array constructor, Array.prototype and Array iterators (ECMA-262 23.1)
 *
 * Every method is generic: it reads and writes its receiver through
 * ArrayLike, whose operations go straight to the element storage of an
 * ordinary array and take the steps of the standard for everything else.
 * Callbacks may change the receiver at any time, so that choice is made
 * again for each element.
 */

#include "builtins/array.hpp"
#include "builtins/boolean.hpp"
#include "builtins/builtin_helpers.hpp"
#include "builtins/map.hpp"
#include "builtins/number.hpp"
#include "builtins/object_builtins.hpp"
#include "builtins/set.hpp"
#include "builtins/symbol.hpp"
#include "builtins/typed_array.hpp"
#include "runtime/async/promise.hpp"
#include "runtime/execution/js_error.hpp"
#include "runtime/execution/Sandbox.h"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/object_operations.hpp"
#include "runtime/objects/proxy.hpp"
#include "runtime/objects/string_utf16.hpp"
#include "runtime/objects/value.hpp"
#include "runtime/objects/well_known_symbols.hpp"
#include "utils/native_stack.hpp"
#include <algorithm>
#include <cmath>
#include <functional>
#include <optional>

namespace Zepra::Builtins {

using Runtime::Array;
using Runtime::FunctionCallInfo;
using Runtime::JSError;
using Runtime::ObjectType;
using Runtime::PropertyAttribute;
using Runtime::PropertyDescriptor;
using Runtime::Proxy;
using Runtime::VM;

namespace {

constexpr uint64_t kMaxSafeLength = (uint64_t(1) << 53) - 1;
constexpr uint64_t kMaxArrayLength = (uint64_t(1) << 32) - 1;
// Element storage is dense: a longer array is refused before it is filled
constexpr uint64_t kMaxStoredLength = uint64_t(1) << 26;
constexpr size_t kMaxStringLength = size_t(1) << 29;

[[noreturn]] void throwType(const std::string& message) { throw JSError("TypeError", message); }
[[noreturn]] void throwRange(const std::string& message) { throw JSError("RangeError", message); }

VM& runningVM() {
    VM* vm = VM::current();
    if (!vm) throwType("Array method called outside a running script");
    return *vm;
}

const std::string& symbolKey(uint32_t symbol) {
    static const std::string iterator = Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::Iterator);
    static const std::string asyncIterator = Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::AsyncIterator);
    static const std::string species = Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::Species);
    static const std::string spreadable = Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::IsConcatSpreadable);
    switch (symbol) {
        case Runtime::WellKnownSymbols::Iterator: return iterator;
        case Runtime::WellKnownSymbols::AsyncIterator: return asyncIterator;
        case Runtime::WellKnownSymbols::Species: return species;
        default: return spreadable;
    }
}

bool isObjectValue(const Value& value) { return value.isObject() && !value.isBigInt(); }

Value number(uint64_t n) { return Value::number(static_cast<double>(n)); }

// A value as an error message names it; never runs script
std::string describe(const Value& value) {
    if (value.isString()) return "\"" + value.toString() + "\"";
    if (!value.isObject() || value.isBigInt()) return value.toString();
    return value.asObject()->isFunction() ? "function" : value.asObject()->isArray() ? "[object Array]" : "#<Object>";
}

double toNumber(VM& vm, const Value& value) {
    if (value.isNumber()) return value.asNumber();
    const Value primitive = isObjectValue(value) ? vm.toPrimitiveValue(value, false) : value;
    if (primitive.isSymbol()) throwType("Cannot convert a Symbol value to a number");
    return primitive.toNumber();
}

double toIntegerOrInfinity(VM& vm, const Value& value) {
    const double d = toNumber(vm, value);
    return std::isnan(d) ? 0 : std::trunc(d);
}

uint64_t toLength(VM& vm, const Value& value) {
    const double d = toIntegerOrInfinity(vm, value);
    if (d <= 0) return 0;
    return d >= static_cast<double>(kMaxSafeLength) ? kMaxSafeLength : static_cast<uint64_t>(d);
}

std::string textOf(VM& vm, const Value& value) {
    const Value primitive = isObjectValue(value) ? vm.toPrimitiveValue(value, true) : value;
    if (primitive.isSymbol()) throwType("Cannot convert a Symbol value to a string");
    return primitive.toString();
}

// A relative index argument: negative counts back from the end. Clamped to
// [0, length]; `fallback` when the argument is undefined.
uint64_t relativeIndex(VM& vm, const Value& argument, uint64_t length, uint64_t fallback) {
    if (argument.isUndefined()) return fallback;
    const double d = toIntegerOrInfinity(vm, argument);
    if (d < 0) return d <= -static_cast<double>(length) ? 0 : length - static_cast<uint64_t>(-d);
    return d >= static_cast<double>(length) ? length : static_cast<uint64_t>(d);
}

bool isCallableValue(const Value& value) { return value.isObject() && value.asObject()->isCallable(); }

Function* requireCallable(const Value& value) {
    if (!isCallableValue(value)) throwType(describe(value) + " is not a function");
    return static_cast<Function*>(value.asObject());
}

// GetMethod: null when the property is undefined or null
Function* getMethod(VM& vm, const Value& object, const std::string& key) {
    const Value method = vm.getMember(object, key);
    if (method.isNullOrUndefined()) return nullptr;
    return requireCallable(method);
}

Function* asConstructor(const Value& value) {
    if (!isCallableValue(value)) return nullptr;
    auto* function = static_cast<Function*>(value.asObject());
    const Function* target = function;
    while (target->isBound() && target->boundTarget()) target = target->boundTarget();
    return target->isConstructor() ? function : nullptr;
}

Value toObject(VM&, const Value& value, const char* method) {
    if (Runtime::Ops::isObject(value)) return value;
    if (value.isNullOrUndefined()) {
        throwType(std::string("Array.") + method + " called on null or undefined");
    }
    return Runtime::Ops::toObject(value);
}

/**
 * @brief The receiver of an array method, or an array being filled
 */
class ArrayLike {
public:
    ArrayLike(VM& vm, const Value& object)
        : value(object), vm_(vm), object_(object.asObject()),
          array_(object_->isArray() ? dynamic_cast<Array*>(object_) : nullptr) {}

    const Value value;

    Object* object() const { return object_; }
    Array* array() const { return array_; }

    /// LengthOfArrayLike
    uint64_t length() const {
        if (array_) return array_->length();
        if (object_->objectType() == ObjectType::String) return static_cast<Runtime::String*>(object_)->length();
        return toLength(vm_, vm_.getMember(value, "length"));
    }

    /// The element is a plain data property in the element storage
    bool stored(uint64_t i) const {
        return array_ && i < array_->elements().size() && !array_->hasKeyedIndices() &&
               !array_->isHole(static_cast<size_t>(i));
    }

    Value get(uint64_t i) const {
        if (stored(i)) return array_->elements()[static_cast<size_t>(i)];
        if (lacks(i)) return Value::undefined();
        switch (object_->objectType()) {
            case ObjectType::TypedArray:
                return i < kMaxArrayLength ? object_->get(static_cast<uint32_t>(i)) : Value::undefined();
            case ObjectType::String: {
                const auto* text = static_cast<const Runtime::String*>(object_);
                if (i < text->length()) return text->charAt(static_cast<size_t>(i));
                break;
            }
            default:
                break;
        }
        poll();
        // As value[i] reads it: a host list (classList) answers by number
        if (i < kMaxArrayLength) return vm_.getIndexed(value, static_cast<uint32_t>(i));
        return vm_.getMember(value, std::to_string(i));
    }

    /// HasProperty
    bool has(uint64_t i) const {
        if (stored(i)) return true;
        if (lacks(i)) return false;
        poll();
        const std::string key = std::to_string(i);
        for (Object* o = object_; o; o = vm_.prototypeOf(o)) {
            if (o->isAnyProxy()) {
                // The page's own live objects answer get() alone
                return o->has(key) || (!Proxy::from(o) && !o->get(key).isUndefined());
            }
            if (o->objectType() == ObjectType::TypedArray) {
                return i < kMaxArrayLength && o->has(static_cast<uint32_t>(i));
            }
            if (o->objectType() == ObjectType::String && i < static_cast<Runtime::String*>(o)->length()) return true;
            if (o->describeOwnProperty(key)) return true;
        }
        return !array_ && i < kMaxArrayLength && object_->has(static_cast<uint32_t>(i));
    }

    /// Set(O, i, v, true)
    void set(uint64_t i, const Value& v) {
        // A sealed or frozen array is never extensible
        if (array_ && i < array_->elements().size() && !array_->hasKeyedIndices() && array_->isExtensible() &&
            (!array_->isHole(static_cast<size_t>(i)) || !vm_.inheritsIndices(array_))) {
            store(static_cast<size_t>(i), v);
            return;
        }
        poll();
        const std::string key = std::to_string(i);
        if (object_->objectType() == ObjectType::String && i < static_cast<Runtime::String*>(object_)->length()) {
            throwReadOnly(key);
        }
        // What an array inherits is not on its stored prototype chain
        if (array_ && !array_->prototype() && !array_->getOwnPropertyDescriptor(key)) {
            Value inherited;
            const PropertyDescriptor* accessor = nullptr;
            const Object* prototype = vm_.prototypeOf(array_);   // null after Object.setPrototypeOf(a, null)
            if (prototype && prototype->lookupProperty(key, inherited, accessor) && accessor) {
                if (!isCallableValue(accessor->setter)) throwReadOnly(key);
                vm_.executeCallback(accessor->setter.asFunction(), value, {v});
                return;
            }
        }
        if (!vm_.setMember(object_, key, v, value)) throwReadOnly(key);
    }

    /// DeletePropertyOrThrow
    void remove(uint64_t i) {
        if (lacks(i)) return;
        poll();
        const bool fixed = object_->objectType() == ObjectType::String &&
                           i < static_cast<Runtime::String*>(object_)->length();
        const bool done = !fixed && (i < kMaxArrayLength ? object_->deleteProperty(static_cast<uint32_t>(i))
                                                         : object_->deleteProperty(std::to_string(i)));
        if (!done) throwType("Cannot delete property '" + std::to_string(i) + "' of " + describe(value));
    }

    /// Moves one element down or up the receiver, an absent one staying absent
    void move(uint64_t from, uint64_t to) {
        if (has(from)) set(to, get(from));
        else remove(to);
    }

    /// CreateDataPropertyOrThrow
    void define(uint64_t i, const Value& v) {
        if (array_ && array_->isExtensible() && !array_->hasKeyedIndices() && !array_->isLengthReadOnly() &&
            (i <= array_->length() || i - array_->length() < kMaxStoredLength)) {
            const size_t index = static_cast<size_t>(i);
            if (index > array_->length()) array_->setLength(index);
            if (index == array_->length()) array_->push(v);
            else store(index, v);
            return;
        }
        if (!defineOn(object_, std::to_string(i), i, v)) {
            throwType("Cannot redefine property: " + std::to_string(i));
        }
    }

    /// Set(O, "length", n, true)
    void setLength(uint64_t n) {
        if (object_->objectType() == ObjectType::String ||
            (object_->isFunction() && !object_->isAnyProxy() && !object_->getOwnPropertyDescriptor("length"))) {
            throwReadOnly("length");
        }
        if (array_) {
            if (n > kMaxArrayLength) throwRange("Invalid array length");
            if (array_->isLengthReadOnly()) throwReadOnly("length");
            if (n == array_->length()) return;
            array_->setLength(static_cast<size_t>(n));
            if (array_->length() != n) throwType("Cannot delete property '" + std::to_string(array_->length() - 1) + "' of [object Array]");
            return;
        }
        if (!vm_.setMember(object_, "length", number(n), value)) throwReadOnly("length");
    }

    /**
     * An array whose elements are all in its storage, which may be read and
     * changed as a whole. Not worth asking per element: it looks for holes.
     */
    bool isPlain() const { return isAppendable() && !array_->hasHoles(); }
    /// The same, but for holes it may have: elements can be stored and added
    bool isAppendable() const {
        return readsStorageOnly() && array_->isExtensible() && !array_->isLengthReadOnly();
    }
    /// Its storage holds all there is to read, holes included
    bool readsStorageOnly() const {
        return array_ && !array_->hasKeyedIndices() && !vm_.inheritsIndices(array_);
    }

    /**
     * After an absent element at i: the first index to look at next, `end` if
     * there is none below it. The storage of an ordinary array tells at once.
     * Otherwise one by one at first; after many misses the keys that exist say
     * where to go on, so that { length: 2 ** 53 - 1 } ends.
     * Looking an absent key up runs no script, so none can tell.
     */
    uint64_t nextAfter(uint64_t i, uint64_t end) const {
        if (readsStorageOnly()) return array_->nextElement(static_cast<size_t>(i + 1), static_cast<size_t>(end));
        if (++misses_ < missLimit_) return i + 1;
        return nearest(i, end, true);
    }
    /// The same downwards: one more than the next index to look at, or 0
    uint64_t nextBefore(uint64_t i) const {
        if (readsStorageOnly()) return array_->previousElement(static_cast<size_t>(i));
        if (++misses_ < missLimit_) return i;
        return nearest(i, 0, false);
    }

private:
    [[noreturn]] void throwReadOnly(const std::string& key) const {
        throwType("Cannot assign to read only property '" + key + "' of object '" + describe(value) + "'");
    }

    void store(size_t index, const Value& v) {
        array_->set(index, v);
        if (v.isUndefined()) array_->fillHole(index);
    }

    /// Known to be absent without a search by name
    bool lacks(uint64_t i) const {
        return array_ && !array_->hasKeyedIndices() &&
               (i >= array_->length() || array_->isHole(static_cast<size_t>(i))) && !vm_.inheritsIndices(array_);
    }

    /// Long native loops still end with the script's time limit
    void poll() const {
        if ((++operations_ & 0xFFFFF) == 0 && vm_.shouldTerminate()) {
            throw std::runtime_error("Script execution was terminated");
        }
    }

    // [[DefineOwnProperty]] of a default data property
    bool defineOn(Object* object, const std::string& key, uint64_t i, const Value& v) {
        if (object->isAnyProxy()) {
            Proxy* proxy = Proxy::from(object);
            if (!proxy) return object->set(key, v);
            if (proxy->isRevoked()) throwType("Cannot perform 'defineProperty' on a proxy that has been revoked");
            if (!proxy->handlerObject()) return defineOn(proxy->target(), key, i, v);   // (a host's, without traps)
            const Value handler = Value::object(proxy->handlerObject());
            Object* target = proxy->target();
            Function* trap = getMethod(vm_, handler, "defineProperty");
            if (!trap) return defineOn(target, key, i, v);
            auto* descriptor = new Object();
            descriptor->setPrototype(vm_.intrinsic(VM::Intrinsic::Object));
            descriptor->set("value", v);
            for (const char* flag : {"writable", "enumerable", "configurable"}) descriptor->set(flag, Value::boolean(true));
            return vm_.executeCallback(trap, handler,
                                       {Value::object(target), makeString(key), Value::object(descriptor)}).toBoolean();
        }
        if (object->objectType() == ObjectType::TypedArray) {
            if (i >= object->length()) return false;
            return object->set(static_cast<uint32_t>(i), v);
        }
        const auto own = object->describeOwnProperty(key);
        if (own ? !own->isConfigurable() : !object->isExtensible()) return false;
        if (object->getOwnPropertyDescriptor(key)) {
            PropertyDescriptor descriptor;
            descriptor.value = v;
            return object->defineProperty(key, descriptor);
        }
        return i < kMaxArrayLength ? object->set(static_cast<uint32_t>(i), v) : object->set(key, v);
    }

    static bool parseIndex(const std::string& key, uint64_t& index) {
        if (key.empty() || key.size() > 16 || (key[0] == '0' && key.size() > 1)) return false;
        index = 0;
        for (char c : key) {
            if (c < '0' || c > '9') return false;
            index = index * 10 + static_cast<uint64_t>(c - '0');
        }
        return true;
    }

    uint64_t nearest(uint64_t i, uint64_t end, bool forward) const {
        misses_ = 0;
        uint64_t best = end;
        size_t seen = 0, scanned = 0;
        for (Object* o = object_; o; o = vm_.prototypeOf(o)) {
            if (o->isAnyProxy() || o->objectType() == ObjectType::TypedArray || o->objectType() == ObjectType::String) {
                return forward ? i + 1 : i;   // these answer for themselves
            }
            // The element storage (Object::length is its size) up to the nearest so far
            const uint64_t size = o->Object::length();
            if (forward) {
                const uint64_t stop = std::min(best, size);
                uint64_t k = i + 1;
                while (k < stop && !o->hasElement(static_cast<size_t>(k))) k++;
                scanned += static_cast<size_t>(k - i);
                if (k < stop) best = k;
            } else {
                const uint64_t from = std::min(i, size);
                uint64_t k = from;
                while (k > best && !o->hasElement(static_cast<size_t>(k - 1))) k--;
                scanned += static_cast<size_t>(from - std::min(from, k));
                if (k > best) best = k;
            }
            for (const std::string& key : o->orderedNamedKeys()) {
                uint64_t index;
                seen++;
                if (!parseIndex(key, index)) continue;
                if (forward) {
                    if (index > i && index < best) best = index;
                } else if (index < i && index + 1 > best) {
                    best = index + 1;
                }
            }
        }
        // Listing the keys, and scanning slots without getting on by it, must
        // stay cheaper than the misses it saves
        const uint64_t distance = forward ? best - i : i - best;
        if (scanned > distance) seen += static_cast<size_t>(scanned - distance) / 64;
        missLimit_ = 64 + seen;
        return best;
    }

    VM& vm_;
    Object* object_;
    Array* array_;
    mutable size_t misses_ = 0;
    mutable size_t missLimit_ = 1024;
    mutable uint32_t operations_ = 0;
};

// ============================================================================
// Creating arrays
// ============================================================================

/// The Array constructor. Its own type, so that one check finds the usual case:
/// an array whose constructor and species are the built-in ones.
class ArrayConstructor final : public Function {
public:
    ArrayConstructor(Runtime::BuiltinFn construct, Function* species)
        : Function("Array", std::move(construct), 1), species_(species) {}

    bool hasDefaultSpecies() const {
        Value value;
        const PropertyDescriptor* accessor = nullptr;
        return lookupProperty(symbolKey(Runtime::WellKnownSymbols::Species), value, accessor) && accessor &&
               accessor->getter.isObject() && accessor->getter.asObject() == species_;
    }

    void trace(Runtime::Tracer& tracer) const override {
        Function::trace(tracer);
        tracer.cell(species_);
    }

private:
    Function* species_;
};

ArrayConstructor* asArrayConstructor(const Value& value) {
    return value.isObject() ? dynamic_cast<ArrayConstructor*>(value.asObject()) : nullptr;
}

/// %Array% of another realm than the running one
bool isForeign(const VM& vm, const ArrayConstructor* constructor) {
    return constructor->realm() != vm.realm() && constructor->realm() != 0;
}

/// The running realm's %Array%: what it would make is an ordinary array
bool isDefaultConstructor(const VM& vm, const Value& constructor) {
    const ArrayConstructor* builtin = asArrayConstructor(constructor);
    return builtin && !isForeign(vm, builtin);
}

/**
 * @brief The array a method makes: an ordinary one, built in C++ until it is
 * returned, or the object a species or `this` constructor gave
 */
class NewArray {
public:
    /// ArrayCreate(length)
    static NewArray plain(VM& vm, uint64_t length) {
        if (length > kMaxArrayLength) throwRange("Invalid array length");
        return NewArray(vm, Value::undefined());
    }

    /// Construct(constructor, args), or an ordinary array without a constructor
    static NewArray construct(VM& vm, const Value& constructor, bool withLength, uint64_t length) {
        Function* function = isDefaultConstructor(vm, constructor) ? nullptr : asConstructor(constructor);
        if (!function) return plain(vm, length);
        std::vector<Value> args;
        if (withLength) args.push_back(number(length));
        return NewArray(vm, vm.construct(function, args));
    }

    /// ArraySpeciesCreate
    static NewArray species(VM& vm, const ArrayLike& original, uint64_t length) {
        if (!original.array() && !ArrayBuiltin::isArrayObject(original.object())) return plain(vm, length);
        Value constructor = vm.getMember(original.value, "constructor");
        if (constructor.isObject()) {
            // Another realm's %Array% counts as none, whatever its species is (23.1.3.1.1 step 5)
            const ArrayConstructor* builtin = asArrayConstructor(constructor);
            if (builtin && (isForeign(vm, builtin) || builtin->hasDefaultSpecies())) return plain(vm, length);
            if (isObjectValue(constructor)) {
                constructor = vm.getMember(constructor, symbolKey(Runtime::WellKnownSymbols::Species));
                if (constructor.isNull()) constructor = Value::undefined();
            }
        }
        if (constructor.isUndefined()) return plain(vm, length);
        if (!asConstructor(constructor)) throwType("object.constructor[Symbol.species] is not a constructor");
        return construct(vm, constructor, true, length);
    }

    bool isPlain() const { return !object_; }

    /// CreateDataPropertyOrThrow
    void define(uint64_t i, const Value& v) {
        if (object_) {
            object_->define(i, v);
            return;
        }
        if (i != values_.size()) {
            skipTo(i);
            if (object_) {
                object_->define(i, v);
                return;
            }
        }
        values_.push_back(v);
    }

    void append(std::vector<Value>::const_iterator begin, std::vector<Value>::const_iterator end) {
        values_.insert(values_.end(), begin, end);
    }
    /// Elements [from, to) of an ordinary array, holes included, added to an ordinary one
    void append(Array* source, uint64_t from, uint64_t to) {
        const size_t begin = static_cast<size_t>(from), end = static_cast<size_t>(to), at = values_.size();
        const auto first = source->elements().begin();
        append(first + static_cast<std::ptrdiff_t>(begin), first + static_cast<std::ptrdiff_t>(end));
        for (size_t hole = source->nextHole(begin, end); hole < end;) {
            const size_t next = source->nextElement(hole, end);
            holes_.emplace_back(at + hole - begin, at + next - begin);
            hole = source->nextHole(next, end);
        }
    }
    void reserve(uint64_t n) {
        if (!object_) values_.reserve(static_cast<size_t>(std::min(n, uint64_t(1) << 16)));
    }

    /// Set(A, "length", n, true)
    void setLength(uint64_t n) {
        if (object_) object_->setLength(n);
        else if (n != values_.size()) skipTo(n);
    }

    Value take() {
        if (object_) return object_->value;
        auto* array = new Array(std::move(values_));
        for (const auto& [from, to] : holes_) array->markHoles(from, to);
        return Value::object(array);
    }

    void trace(Runtime::Tracer& tracer) const {
        if (object_) tracer.value(object_->value);
        tracer.values(values_);
    }

private:
    NewArray(VM& vm, const Value& object) {
        if (!object.isUndefined()) object_.emplace(vm, object);
    }

    void skipTo(uint64_t n) {
        if (n > kMaxArrayLength) throwRange("Invalid array length");
        if (n > kMaxStoredLength) {
            // A sparse array from here on, as slice() of one gives
            object_.emplace(runningVM(), take());
            object_->setLength(n);
            return;
        }
        const size_t from = values_.size();
        values_.resize(static_cast<size_t>(n), Value::undefined());
        if (n > from) holes_.emplace_back(from, static_cast<size_t>(n));
    }

    std::optional<ArrayLike> object_;
    std::vector<Value> values_;
    std::vector<std::pair<size_t, size_t>> holes_;
};

ArrayLike receiver(const FunctionCallInfo& info, const char* method) {
    VM& vm = runningVM();
    return ArrayLike(vm, toObject(vm, info.thisValue(), method));
}

/// The callback of map, filter, find, ...: called with (value, index, object)
class Callback {
public:
    Callback(VM& vm, const FunctionCallInfo& info, const Value& object)
        : vm_(vm), function_(requireCallable(info.argument(0))), thisArg_(info.argument(1)),
          args_{Value::undefined(), Value::undefined(), object} {}

    Value operator()(const Value& value, uint64_t index) {
        args_[0] = value;
        args_[1] = number(index);
        return vm_.executeCallback(function_, thisArg_, args_);
    }

private:
    VM& vm_;
    Function* function_;
    Value thisArg_;
    std::vector<Value> args_;
};

// ============================================================================
// Sorting
// ============================================================================

/**
 * A stable merge sort for a comparison that scripts provide: whatever it
 * answers, no access leaves the range (std::stable_sort promises nothing for
 * an inconsistent one such as () => Math.random() - 0.5). `before(a, b)` says
 * whether a must come before b.
 */
template<typename T, typename Before>
void mergeSort(std::vector<T>& items, Before&& before) {
    constexpr size_t kRun = 8;
    const size_t n = items.size();
    for (size_t start = 0; start < n; start += kRun) {
        const size_t end = std::min(start + kRun, n);
        for (size_t i = start + 1; i < end; i++) {
            const T item = items[i];
            size_t low = start, high = i;
            if (!before(item, items[i - 1])) continue;
            high = i - 1;
            while (low < high) {
                const size_t middle = low + (high - low) / 2;
                if (before(item, items[middle])) high = middle;
                else low = middle + 1;
            }
            std::move_backward(items.begin() + static_cast<std::ptrdiff_t>(low),
                               items.begin() + static_cast<std::ptrdiff_t>(i),
                               items.begin() + static_cast<std::ptrdiff_t>(i + 1));
            items[low] = item;
        }
    }
    std::vector<T> merged;
    for (size_t width = kRun; width < n; width *= 2) {
        merged.clear();
        merged.reserve(n);
        for (size_t start = 0; start < n; start += 2 * width) {
            size_t left = start, right = std::min(start + width, n);
            const size_t leftEnd = right, rightEnd = std::min(start + 2 * width, n);
            // Two runs already in order (sorted input) need no merge
            if (right < rightEnd && before(items[right], items[right - 1])) {
                while (left < leftEnd && right < rightEnd) {
                    merged.push_back(before(items[right], items[left]) ? items[right++] : items[left++]);
                }
            }
            while (left < leftEnd) merged.push_back(items[left++]);
            while (right < rightEnd) merged.push_back(items[right++]);
        }
        items.swap(merged);
    }
}

// Whether text a comes before b by UTF-16 code units. UTF-8 bytes give the
// same order but for characters outside the BMP: their surrogates sort before
// U+E000 to U+FFFF.
bool textBefore(const std::string& a, const std::string& b) {
    const size_t common = std::min(a.size(), b.size());
    size_t i = 0;
    while (i < common && a[i] == b[i]) i++;
    if (i == common) return a.size() < b.size();
    const auto x = static_cast<unsigned char>(a[i]), y = static_cast<unsigned char>(b[i]);
    if (std::max(x, y) >= 0xF0 && std::min(x, y) >= 0xED) {
        return Runtime::Utf16::toUtf16(a) < Runtime::Utf16::toUtf16(b);
    }
    return x < y;
}

// SortIndexedProperties' order (CompareArrayElements): undefined values last,
// the others by `compare` or by their string forms
void sortValues(VM& vm, std::vector<Value>& values, const Value& compare) {
    const auto defined = std::stable_partition(values.begin(), values.end(),
                                               [](const Value& v) { return !v.isUndefined(); });
    const size_t undefinedCount = static_cast<size_t>(values.end() - defined);
    values.erase(defined, values.end());

    if (!compare.isUndefined()) {
        auto* function = compare.asFunction();
        std::vector<Value> args(2);
        mergeSort(values, [&](const Value& a, const Value& b) {
            args[0] = a;
            args[1] = b;
            return toNumber(vm, vm.executeCallback(function, Value::undefined(), args)) < 0;
        });
    } else if (std::none_of(values.begin(), values.end(), isObjectValue)) {
        // The strings of primitives are made once
        struct Entry {
            Value value;
            std::string text;
            const std::string* shared;
            const std::string& key() const { return shared ? *shared : text; }
        };
        std::vector<Entry> entries;
        entries.reserve(values.size());
        for (const Value& v : values) {
            if (v.isString()) entries.push_back({v, {}, &v.asString()->value()});
            else entries.push_back({v, textOf(vm, v), nullptr});
        }
        std::vector<const Entry*> order;
        order.reserve(entries.size());
        for (const Entry& e : entries) order.push_back(&e);
        mergeSort(order, [](const Entry* a, const Entry* b) { return textBefore(a->key(), b->key()); });
        for (size_t i = 0; i < order.size(); i++) values[i] = order[i]->value;
    } else {
        mergeSort(values, [&](const Value& a, const Value& b) {
            const std::string x = textOf(vm, a);
            return textBefore(x, textOf(vm, b));
        });
    }
    values.resize(values.size() + undefinedCount, Value::undefined());
}

void requireCompareFunction(const Value& compare) {
    if (!compare.isUndefined() && !isCallableValue(compare)) {
        throwType("The comparison function must be either a function or undefined");
    }
}

// ============================================================================
// Array iterators (ECMA-262 23.1.5)
// ============================================================================

Value iterationResult(VM& vm, const Value& value, bool done) {
    auto* result = new Object();
    result->setPrototype(vm.intrinsic(VM::Intrinsic::Object));
    result->set("value", value);
    result->set("done", Value::boolean(done));
    return Value::object(result);
}

class ArrayIterator final : public Object {
public:
    using Kind = ArrayBuiltin::IteratorKind;

    ArrayIterator(const Value& source, Kind kind) : source_(source), kind_(kind) {}

    Value next(VM& vm) {
        if (source_.isUndefined()) return iterationResult(vm, Value::undefined(), true);
        const ArrayLike source(vm, source_);
        const uint64_t index = index_;   // a length getter may call next()
        if (source.object()->objectType() == ObjectType::TypedArray &&
            static_cast<const TypedArrayObject*>(source.object())->isOutOfBounds()) {
            throwType("The typed array of this iterator is detached or out of bounds");
        }
        const uint64_t length = source.object()->objectType() == ObjectType::TypedArray ? source.object()->length()
                                                                                        : source.length();
        if (index >= length) {
            source_ = Value::undefined();
            return iterationResult(vm, Value::undefined(), true);
        }
        index_ = index + 1;
        if (kind_ == Kind::Keys) return iterationResult(vm, number(index), false);
        const Value value = source.get(index);
        if (kind_ == Kind::Values) return iterationResult(vm, value, false);
        return iterationResult(vm, Value::object(new Array(std::vector<Value>{number(index), value})), false);
    }

    void trace(Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.value(source_);
    }

private:
    Value source_;   // undefined once done
    uint64_t index_ = 0;
    Kind kind_;
};

/// A standard method: not enumerable, and not a constructor
Function* defineBuiltin(Object* target, const char* name, Runtime::BuiltinFn function, size_t arity) {
    Function* method = defineMethod(target, name, std::move(function), arity);
    method->setMethod();
    return method;
}

Object* createArrayIteratorPrototype() {
    auto* prototype = new Object();
    defineBuiltin(prototype, "next", [](const FunctionCallInfo& info) -> Value {
        const Value self = info.thisValue();
        auto* iterator = self.isObject() ? dynamic_cast<ArrayIterator*>(self.asObject()) : nullptr;
        if (!iterator) throwType("next method called on incompatible receiver " + describe(self));
        return iterator->next(runningVM());
    }, 0);
    PropertyDescriptor tag;
    tag.value = makeString("Array Iterator");
    tag.attributes = PropertyAttribute::Configurable;
    prototype->defineProperty(Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::ToStringTag), tag);
    return prototype;
}

// ============================================================================
// Reading iterables
// ============================================================================

/// The iterator protocol for Array.from. `each` returning by an exception
/// closes the iterator; the protocol's own errors do not.
void iterate(VM& vm, const Value& items, Function* method, const std::function<void(const Value&)>& each) {
    const Value iterator = vm.executeCallback(method, items, {});
    if (!isObjectValue(iterator)) throwType("Result of the Symbol.iterator method is not an object");
    const Value next = vm.getMember(iterator, "next");
    for (;;) {
        const Value result = vm.executeCallback(requireCallable(next), iterator, {});
        if (!isObjectValue(result)) throwType("Iterator result " + describe(result) + " is not an object");
        if (vm.getMember(result, "done").toBoolean()) return;
        const Value value = vm.getMember(result, "value");
        try {
            each(value);
        } catch (const Runtime::SecurityError&) {
            throw;  // The script is being stopped: none of its code runs
        } catch (const std::exception&) {
            try {
                if (Function* close = getMethod(vm, iterator, "return")) vm.executeCallback(close, iterator, {});
            } catch (const Runtime::SecurityError&) {
                throw;
            } catch (const std::exception&) {
            }
            throw;
        }
    }
}

// Array.from through the engine's own loops, which make no result objects
bool isBuiltinIteration(VM& vm, const Value& items, Function* method) {
    if (!method->isBuiltin()) return false;
    if (items.isString()) return true;
    Object* object = items.asObject();
    if (object->isArray()) {
        const Value values = vm.homeOf(object).intrinsic(VM::Intrinsic::Array)->internalSlot("values");
        return values.isObject() && values.asObject() == method;
    }
    if (dynamic_cast<MapObject*>(object)) return method->name() == "entries";
    if (dynamic_cast<SetObject*>(object)) return method->name() == "values";
    return false;
}

// ============================================================================
// join and toLocaleString
// ============================================================================

/// An array inside itself joins as "" where it occurs again
class JoinGuard {
public:
    explicit JoinGuard(const Object* object) {
        entered_ = std::find(joining().begin(), joining().end(), object) == joining().end();
        if (entered_) joining().push_back(object);
    }
    ~JoinGuard() { if (entered_) joining().pop_back(); }
    JoinGuard(const JoinGuard&) = delete;
    bool entered() const { return entered_; }

private:
    static std::vector<const Object*>& joining() {
        static thread_local std::vector<const Object*> objects;
        return objects;
    }
    bool entered_;
};

void appendText(std::string& out, const std::string& piece) {
    if (out.size() + piece.size() > kMaxStringLength) throwRange("Invalid string length");
    if (Runtime::Utf16::needsSurrogateJoin(out, piece)) out = Runtime::Utf16::joinSurrogates(out, piece);
    else out += piece;
}

void checkNativeStack() {
    if (Utils::nativeStackLow()) throwRange("Maximum call stack size exceeded");
}

/// FlattenIntoArray; `mapper` for flatMap
uint64_t flattenInto(VM& vm, NewArray& target, const ArrayLike& source, uint64_t length, uint64_t at, double depth,
                     Callback* mapper) {
    // Also what ends flat(Infinity) on an array that contains itself
    checkNativeStack();
    for (uint64_t i = 0; i < length; i++) {
        if (!source.has(i)) {
            i = source.nextAfter(i, length) - 1;
            continue;
        }
        Value element = source.get(i);
        if (mapper) element = (*mapper)(element, i);
        if (depth > 0 && isObjectValue(element) && ArrayBuiltin::isArrayObject(element.asObject())) {
            const ArrayLike nested(vm, element);
            at = flattenInto(vm, target, nested, nested.length(), at, depth - 1, nullptr);
        } else {
            if (at >= kMaxSafeLength) throwType("Invalid array length");
            target.define(at++, element);
        }
    }
    return at;
}

bool isConcatSpreadable(VM& vm, const Value& item) {
    if (!isObjectValue(item)) return false;
    const Value spreadable = vm.getMember(item, symbolKey(Runtime::WellKnownSymbols::IsConcatSpreadable));
    if (!spreadable.isUndefined()) return spreadable.toBoolean();
    return ArrayBuiltin::isArrayObject(item.asObject());
}

/// splice's and toSpliced's (start, deleteCount)
struct SpliceRange {
    uint64_t start = 0;
    uint64_t removed = 0;
    uint64_t inserted = 0;

    SpliceRange(VM& vm, const FunctionCallInfo& info, uint64_t length) {
        start = relativeIndex(vm, info.argument(0), length, 0);
        if (info.argumentCount() == 1) {
            removed = length - start;
        } else if (info.argumentCount() > 1) {
            inserted = info.argumentCount() - 2;
            const double d = toIntegerOrInfinity(vm, info.argument(1));
            removed = d <= 0 ? 0 : d >= static_cast<double>(length - start) ? length - start : static_cast<uint64_t>(d);
        }
        if (length - removed + inserted > kMaxSafeLength) throwType("Invalid array length");
    }
};

bool sameValueZero(const Value& a, const Value& b) {
    if (a.isNumber() && b.isNumber() && std::isnan(a.asNumber()) && std::isnan(b.asNumber())) return true;
    return a.strictEquals(b);
}

// find, findIndex, findLast and findLastIndex: the first index whose element
// satisfies the callback, with the element
struct Found {
    Value value = Value::undefined();
    Value index = Value::number(-1);
};

Found findElement(const FunctionCallInfo& info, const char* method, bool fromEnd) {
    const ArrayLike self = receiver(info, method);
    const uint64_t length = self.length();
    Callback callback(runningVM(), info, self.value);
    for (uint64_t n = 0; n < length; n++) {
        const uint64_t i = fromEnd ? length - 1 - n : n;
        const Value value = self.get(i);
        if (callback(value, i).toBoolean()) return {value, number(i)};
    }
    return {};
}

} // namespace

// ============================================================================
// Array and its static methods
// ============================================================================

bool ArrayBuiltin::isArrayObject(Runtime::Object* object) {
    if (object && object->isArray()) return !object->isArguments();
    for (int depth = 0; depth < 100000 && object; depth++) {
        if (!object->isAnyProxy()) break;
        auto* proxy = Runtime::Proxy::from(object);
        if (!proxy) return false;   // a live object of the page
        object = proxy->target();
        if (!object) throw Runtime::JSError("TypeError", "Cannot perform 'IsArray' on a proxy that has been revoked");
    }
    return object && object->isArray() && !object->isArguments();
}

// Array.isArray(value)
Value ArrayBuiltin::isArray(const FunctionCallInfo& info) {
    const Value argument = info.argument(0);
    return Value::boolean(argument.isObject() && isArrayObject(argument.asObject()));
}

// Array.from(items, mapFn?, thisArg?)
Value ArrayBuiltin::from(const FunctionCallInfo& info) {
    VM& vm = runningVM();
    const Value items = info.argument(0);
    const Value constructor = info.thisValue();
    Function* map = info.argument(1).isUndefined() ? nullptr : requireCallable(info.argument(1));
    const Value thisArg = info.argument(2);
    auto mapped = [&](const Value& value, uint64_t index) {
        return map ? vm.executeCallback(map, thisArg, {value, number(index)}) : value;
    };
    if (items.isNullOrUndefined()) throwType(items.toString() + " is not iterable");

    if (Function* method = getMethod(vm, items, symbolKey(Runtime::WellKnownSymbols::Iterator))) {
        NewArray result = NewArray::construct(vm, constructor, false, 0);
        uint64_t k = 0;
        if (isBuiltinIteration(vm, items, method)) {
            vm.forOf(items, [&](const Value& value) {
                result.define(k, mapped(value, k));
                k++;
                return true;
            });
        } else {
            iterate(vm, items, method, [&](const Value& value) {
                result.define(k, mapped(value, k));
                k++;
            });
        }
        result.setLength(k);
        return result.take();
    }

    const ArrayLike source(vm, toObject(vm, items, "from"));
    const uint64_t length = source.length();
    NewArray result = NewArray::construct(vm, constructor, true, length);
    for (uint64_t k = 0; k < length; k++) result.define(k, mapped(source.get(k), k));
    result.setLength(length);
    return result.take();
}

// Array.of(...items)
Value ArrayBuiltin::of(const FunctionCallInfo& info) {
    const auto& items = info.arguments();
    NewArray result = NewArray::construct(runningVM(), info.thisValue(), true, items.size());
    for (size_t k = 0; k < items.size(); k++) result.define(k, items[k]);
    result.setLength(items.size());
    return result.take();
}

namespace {

/**
 * @brief One call of Array.fromAsync: the body of its async function as
 * steps, each of them ending in an await or in the settled promise
 */
class FromAsync final : public Object {
public:
    FromAsync(VM& vm, const FunctionCallInfo& info)
        : vm_(vm), constructor_(info.thisValue()), items_(info.argument(0)), mapFn_(info.argument(1)),
          thisArg_(info.argument(2)), promise_(new Runtime::Promise()) {}

    Value start() {
        attempt([this] { begin(); });
        return Value::object(promise_);
    }

    void trace(Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        for (const Value* v : {&constructor_, &items_, &mapFn_, &thisArg_, &iterator_, &next_}) tracer.value(*v);
        tracer.cell(promise_);
        if (result_) result_->trace(tracer);
        tracer.value(pending_);
    }

private:
    using Step = void (FromAsync::*)(const Value&);

    template<typename Body>
    void attempt(Body&& body) {
        Value thrown;
        if (!Runtime::catchAsValue(&vm_, body, thrown)) promise_->reject(thrown);
    }

    /// Goes on with one of the steps once `value` has settled
    void await(const Value& value, Step fulfilled, Step rejected) {
        auto resume = [this](Step step) {
            return [this, step](const Value& settled) { attempt([&] { (this->*step)(settled); }); };
        };
        Runtime::Promise::promiseResolve(value)->addNativeReactions(resume(fulfilled), resume(rejected), {this});
    }

    // This cell may be old by the time a step stores in it
    void keep(Value& field, const Value& value) {
        field = value;
        gcWrite(value);
    }

    void begin() {
        if (!mapFn_.isUndefined()) requireCallable(mapFn_);
        if (items_.isNullOrUndefined()) throwType(items_.toString() + " is not iterable");
        Function* method = getMethod(vm_, items_, symbolKey(Runtime::WellKnownSymbols::AsyncIterator));
        if (!method) {
            method = getMethod(vm_, items_, symbolKey(Runtime::WellKnownSymbols::Iterator));
            sync_ = method != nullptr;
        }
        if (method) {
            keep(iterator_, vm_.executeCallback(method, items_, {}));
            if (!isObjectValue(iterator_)) throwType("Result of the iterator method is not an object");
            keep(next_, vm_.getMember(iterator_, "next"));
            setResult(NewArray::construct(vm_, constructor_, false, 0));
            step();
            return;
        }
        keep(items_, toObject(vm_, items_, "fromAsync"));
        length_ = ArrayLike(vm_, items_).length();
        setResult(NewArray::construct(vm_, constructor_, true, length_));
        step();
    }

    void setResult(NewArray result) {
        if (!result.isPlain()) gcWrite(result.take());
        result_.emplace(std::move(result));
    }

    void step() {
        if (!iterator_.isUndefined()) {
            const Value answer = vm_.executeCallback(requireCallable(next_), iterator_, {});
            if (sync_) readSync(answer);
            else await(answer, &FromAsync::readAsync, &FromAsync::fail);
        } else if (index_ < length_) {
            await(ArrayLike(vm_, items_).get(index_), &FromAsync::mapValue, &FromAsync::fail);
        } else {
            finish();
        }
    }

    void readAsync(const Value& answer) {
        if (!isObjectValue(answer)) throwType("Iterator result " + describe(answer) + " is not an object");
        if (vm_.getMember(answer, "done").toBoolean()) finish();
        else mapValue(vm_.getMember(answer, "value"));
    }

    // A sync iterator's values are awaited, as %AsyncFromSyncIteratorPrototype%.next does
    void readSync(const Value& answer) {
        if (!isObjectValue(answer)) throwType("Iterator result " + describe(answer) + " is not an object");
        done_ = vm_.getMember(answer, "done").toBoolean();
        const Value value = vm_.getMember(answer, "value");
        Value thrown;
        if (!Runtime::catchAsValue(&vm_, [&] {
                await(value, &FromAsync::syncValue, &FromAsync::syncRejected);
            }, thrown)) {
            syncRejected(thrown);
        }
    }
    void syncValue(const Value& value) {
        keep(pending_, value);
        await(Value::undefined(), &FromAsync::syncAnswer, &FromAsync::fail);
    }
    void syncAnswer(const Value&) {
        const Value value = pending_;
        pending_ = Value::undefined();
        if (done_) finish();
        else mapValue(value);
    }
    void syncRejected(const Value& reason) {
        if (!done_) callReturn();
        fail(reason);
    }

    void mapValue(const Value& value) {
        if (mapFn_.isUndefined()) {
            store(value);
            return;
        }
        Value thrown;
        if (!Runtime::catchAsValue(&vm_, [&] {
                await(vm_.executeCallback(mapFn_.asFunction(), thisArg_, {value, number(index_)}),
                      &FromAsync::store, &FromAsync::closeAndFail);
            }, thrown)) {
            closeAndFail(thrown);
        }
    }

    void store(const Value& value) {
        Value thrown;
        gcWrite(value);
        if (!Runtime::catchAsValue(&vm_, [&] { result_->define(index_, value); }, thrown)) {
            closeAndFail(thrown);
            return;
        }
        index_++;
        step();
    }

    void finish() {
        result_->setLength(index_);
        promise_->resolve(result_->take());
    }

    void fail(const Value& reason) { promise_->reject(reason); }

    /// Calls the iterator's return(), dropping its errors: what it gave, or undefined
    Value callReturn() {
        Value answer, ignored;
        Runtime::catchAsValue(&vm_, [&] {
            if (Function* close = getMethod(vm_, iterator_, "return")) {
                answer = vm_.executeCallback(close, iterator_, {});
            }
        }, ignored);
        return answer;
    }

    // AsyncIteratorClose with a throw completion
    void closeAndFail(const Value& reason) {
        if (iterator_.isUndefined()) {
            fail(reason);
            return;
        }
        keep(pending_, reason);
        const Value answer = callReturn();
        Value thrown;
        if (!Runtime::catchAsValue(&vm_, [&] {
                await(answer, &FromAsync::failPending, &FromAsync::failPending);
            }, thrown)) {
            fail(reason);
        }
    }
    void failPending(const Value&) { fail(pending_); }

    VM& vm_;
    Value constructor_, items_, mapFn_, thisArg_;
    Value iterator_ = Value::undefined(), next_ = Value::undefined();
    Value pending_ = Value::undefined();   // across an await that gives nothing itself
    Runtime::Promise* promise_;
    std::optional<NewArray> result_;
    uint64_t index_ = 0, length_ = 0;
    bool sync_ = false, done_ = false;
};

} // namespace

// Array.fromAsync(items, mapFn?, thisArg?)
Value ArrayBuiltin::fromAsync(const FunctionCallInfo& info) {
    return (new FromAsync(runningVM(), info))->start();
}

// ============================================================================
// Array.prototype: methods that change their receiver
// ============================================================================

// push(...items)
Value ArrayBuiltin::push(const FunctionCallInfo& info) {
    ArrayLike self = receiver(info, "push");
    const auto& items = info.arguments();
    if (self.isAppendable()) {
        for (const Value& item : items) self.array()->push(item);
        return number(self.array()->length());
    }
    uint64_t length = self.length();
    if (length + items.size() > kMaxSafeLength) throwType("Pushing elements past the maximum length 2 ** 53 - 1");
    for (const Value& item : items) self.set(length++, item);
    self.setLength(length);
    return number(length);
}

// pop()
Value ArrayBuiltin::pop(const FunctionCallInfo& info) {
    ArrayLike self = receiver(info, "pop");
    const uint64_t length = self.length();
    if (length == 0) {
        self.setLength(0);
        return Value::undefined();
    }
    if (self.stored(length - 1) && self.isAppendable()) return self.array()->pop();
    const Value last = self.get(length - 1);
    self.remove(length - 1);
    self.setLength(length - 1);
    return last;
}

// shift()
Value ArrayBuiltin::shift(const FunctionCallInfo& info) {
    ArrayLike self = receiver(info, "shift");
    const uint64_t length = self.length();
    if (length == 0) {
        self.setLength(0);
        return Value::undefined();
    }
    if (self.isAppendable()) return self.array()->shift();
    const Value first = self.get(0);
    for (uint64_t i = 1; i < length; i++) self.move(i, i - 1);
    self.remove(length - 1);
    self.setLength(length - 1);
    return first;
}

// unshift(...items)
Value ArrayBuiltin::unshift(const FunctionCallInfo& info) {
    ArrayLike self = receiver(info, "unshift");
    const uint64_t length = self.length(), count = info.argumentCount();
    if (count > 0) {
        if (self.isAppendable()) {
            self.array()->splice(0, 0, info.arguments());
            return number(self.array()->length());
        }
        if (length + count > kMaxSafeLength) throwType("Inserting elements past the maximum length 2 ** 53 - 1");
        for (uint64_t i = length; i > 0; i--) self.move(i - 1, i - 1 + count);
        for (uint64_t i = 0; i < count; i++) self.set(i, info.argument(static_cast<size_t>(i)));
    }
    self.setLength(length + count);
    return number(length + count);
}

// reverse()
Value ArrayBuiltin::reverse(const FunctionCallInfo& info) {
    ArrayLike self = receiver(info, "reverse");
    const uint64_t length = self.length();
    if (self.isAppendable()) {
        self.array()->reverse();
        return self.value;
    }
    for (uint64_t lower = 0; lower < length / 2; lower++) {
        const uint64_t upper = length - 1 - lower;
        Value low, high;
        const bool hasLower = self.has(lower);
        if (hasLower) low = self.get(lower);
        const bool hasUpper = self.has(upper);
        if (hasUpper) high = self.get(upper);
        if (hasUpper) self.set(lower, high);
        else if (hasLower) self.remove(lower);
        if (hasLower) self.set(upper, low);
        else if (hasUpper) self.remove(upper);
    }
    return self.value;
}

// fill(value, start?, end?)
Value ArrayBuiltin::fill(const FunctionCallInfo& info) {
    ArrayLike self = receiver(info, "fill");
    VM& vm = runningVM();
    const uint64_t length = self.length();
    const uint64_t start = relativeIndex(vm, info.argument(1), length, 0);
    const uint64_t end = relativeIndex(vm, info.argument(2), length, length);
    const Value value = info.argument(0);
    if (self.isAppendable() && end <= self.array()->length()) {
        Array* array = self.array();
        for (uint64_t i = start; i < end; i++) {
            array->set(static_cast<size_t>(i), value);
            if (value.isUndefined()) array->fillHole(static_cast<size_t>(i));
        }
        return self.value;
    }
    for (uint64_t i = start; i < end; i++) self.set(i, value);
    return self.value;
}

// copyWithin(target, start, end?)
Value ArrayBuiltin::copyWithin(const FunctionCallInfo& info) {
    ArrayLike self = receiver(info, "copyWithin");
    VM& vm = runningVM();
    const uint64_t length = self.length();
    const uint64_t to = relativeIndex(vm, info.argument(0), length, 0);
    const uint64_t from = relativeIndex(vm, info.argument(1), length, 0);
    const uint64_t end = relativeIndex(vm, info.argument(2), length, length);
    if (from >= end) return self.value;
    const uint64_t count = std::min(end - from, length - to);
    const bool backwards = from < to && to < from + count;
    for (uint64_t i = 0; i < count; i++) {
        const uint64_t k = backwards ? count - 1 - i : i;
        self.move(from + k, to + k);
    }
    return self.value;
}

// sort(compareFn?)
Value ArrayBuiltin::sort(const FunctionCallInfo& info) {
    const Value compare = info.argument(0);
    requireCompareFunction(compare);
    ArrayLike self = receiver(info, "sort");
    const uint64_t length = self.length();
    std::vector<Value> values;
    if (self.isPlain()) {
        values = self.array()->elements();
    } else {
        for (uint64_t i = 0; i < length; i++) {
            if (self.has(i)) values.push_back(self.get(i));
            else i = self.nextAfter(i, length) - 1;
        }
    }
    sortValues(runningVM(), values, compare);
    for (size_t i = 0; i < values.size(); i++) self.set(i, values[i]);
    for (uint64_t i = values.size(); i < length; i++) {
        // On a proxy a delete is seen, present or not
        if (!self.object()->isAnyProxy() && !self.has(i)) i = self.nextAfter(i, length) - 1;
        else self.remove(i);
    }
    return self.value;
}

// splice(start, deleteCount?, ...items)
Value ArrayBuiltin::splice(const FunctionCallInfo& info) {
    ArrayLike self = receiver(info, "splice");
    VM& vm = runningVM();
    const uint64_t length = self.length();
    const SpliceRange range(vm, info, length);
    const uint64_t start = range.start, removing = range.removed, items = range.inserted;
    NewArray removed = NewArray::species(vm, self, removing);

    if (removed.isPlain() && self.isAppendable() && self.array()->length() == length) {
        removed.append(self.array(), start, start + removing);
        const auto& arguments = info.arguments();
        const std::vector<Value> inserted(arguments.begin() + static_cast<std::ptrdiff_t>(arguments.size() - items),
                                          arguments.end());
        self.array()->splice(static_cast<size_t>(start), static_cast<size_t>(removing), inserted);
        return removed.take();
    }

    for (uint64_t i = 0; i < removing; i++) {
        if (self.has(start + i)) removed.define(i, self.get(start + i));
        else i = self.nextAfter(start + i, start + removing) - start - 1;
    }
    removed.setLength(removing);
    const uint64_t end = length - removing + items;
    if (items < removing) {
        for (uint64_t i = start; i < length - removing; i++) self.move(i + removing, i + items);
        for (uint64_t i = length; i > end; i--) self.remove(i - 1);
    } else if (items > removing) {
        for (uint64_t i = length - removing; i > start; i--) self.move(i - 1 + removing, i - 1 + items);
    }
    for (uint64_t i = 0; i < items; i++) self.set(start + i, info.argument(static_cast<size_t>(i + 2)));
    self.setLength(end);
    return removed.take();
}

// ============================================================================
// Array.prototype: methods that read their receiver
// ============================================================================

// at(index)
Value ArrayBuiltin::at(const FunctionCallInfo& info) {
    const ArrayLike self = receiver(info, "at");
    const uint64_t length = self.length();
    const double relative = toIntegerOrInfinity(runningVM(), info.argument(0));
    const double index = relative < 0 ? static_cast<double>(length) + relative : relative;
    if (index < 0 || index >= static_cast<double>(length)) return Value::undefined();
    return self.get(static_cast<uint64_t>(index));
}

// slice(start?, end?)
Value ArrayBuiltin::slice(const FunctionCallInfo& info) {
    const ArrayLike self = receiver(info, "slice");
    VM& vm = runningVM();
    const uint64_t length = self.length();
    const uint64_t start = relativeIndex(vm, info.argument(0), length, 0);
    const uint64_t end = std::max(start, relativeIndex(vm, info.argument(1), length, length));
    NewArray result = NewArray::species(vm, self, end - start);
    if (result.isPlain() && self.readsStorageOnly() && end <= self.array()->length()) {
        result.append(self.array(), start, end);
        return result.take();
    }
    for (uint64_t i = start; i < end; i++) {
        if (self.has(i)) result.define(i - start, self.get(i));
        else i = self.nextAfter(i, end) - 1;
    }
    result.setLength(end - start);
    return result.take();
}

// concat(...items)
Value ArrayBuiltin::concat(const FunctionCallInfo& info) {
    const ArrayLike self = receiver(info, "concat");
    VM& vm = runningVM();
    NewArray result = NewArray::species(vm, self, 0);
    uint64_t at = 0;
    for (size_t n = 0; n <= info.argumentCount(); n++) {
        const Value item = n == 0 ? self.value : info.argument(n - 1);
        if (!isConcatSpreadable(vm, item)) {
            if (at >= kMaxSafeLength) throwType("Invalid array length");
            result.define(at++, item);
            continue;
        }
        const ArrayLike source(vm, item);
        const uint64_t length = source.length();
        if (at + length > kMaxSafeLength) throwType("Invalid array length");
        const bool stored = source.readsStorageOnly();
        if (stored && result.isPlain()) result.setLength(at);   // may make it a sparse array
        if (stored && result.isPlain()) {
            result.append(source.array(), 0, length);
        } else {
            for (uint64_t i = 0; i < length; i++) {
                if (source.has(i)) result.define(at + i, source.get(i));
                else i = source.nextAfter(i, length) - 1;
            }
        }
        at += length;
    }
    result.setLength(at);
    return result.take();
}

// indexOf(searchElement, fromIndex?)
Value ArrayBuiltin::indexOf(const FunctionCallInfo& info) {
    const ArrayLike self = receiver(info, "indexOf");
    const uint64_t length = self.length();
    if (length == 0) return Value::number(-1);
    const Value wanted = info.argument(0);
    uint64_t i = relativeIndex(runningVM(), info.argument(1), length, 0);
    // Comparing runs no script, so the storage stays as it is
    if (self.readsStorageOnly()) {
        const auto& elements = self.array()->elements();
        for (size_t k = static_cast<size_t>(i); k < elements.size() && k < length; k++) {
            if (elements[k].strictEquals(wanted) && !self.array()->isHole(k)) return number(k);
        }
        return Value::number(-1);
    }
    for (; i < length; i++) {
        if (!self.has(i)) i = self.nextAfter(i, length) - 1;
        else if (self.get(i).strictEquals(wanted)) return number(i);
    }
    return Value::number(-1);
}

// lastIndexOf(searchElement, fromIndex?)
Value ArrayBuiltin::lastIndexOf(const FunctionCallInfo& info) {
    const ArrayLike self = receiver(info, "lastIndexOf");
    const uint64_t length = self.length();
    if (length == 0) return Value::number(-1);
    const Value wanted = info.argument(0);
    uint64_t end = length;   // one past the first index looked at
    if (info.argumentCount() > 1) {
        const double from = toIntegerOrInfinity(runningVM(), info.argument(1));
        if (from >= 0) end = from >= static_cast<double>(length) ? length : static_cast<uint64_t>(from) + 1;
        else end = -from > static_cast<double>(length) ? 0 : length - static_cast<uint64_t>(-from) + 1;
    }
    while (end > 0) {
        const uint64_t i = end - 1;
        if (!self.has(i)) {
            end = self.nextBefore(i);
            continue;
        }
        if (self.get(i).strictEquals(wanted)) return number(i);
        end--;
    }
    return Value::number(-1);
}

// includes(searchElement, fromIndex?)
Value ArrayBuiltin::includes(const FunctionCallInfo& info) {
    const ArrayLike self = receiver(info, "includes");
    const uint64_t length = self.length();
    if (length == 0) return Value::boolean(false);
    const Value wanted = info.argument(0);
    uint64_t i = relativeIndex(runningVM(), info.argument(1), length, 0);
    if (self.readsStorageOnly()) {
        const auto& elements = self.array()->elements();
        for (size_t k = static_cast<size_t>(i); k < length; k++) {
            if (sameValueZero(k < elements.size() ? elements[k] : Value::undefined(), wanted)) return Value::boolean(true);
        }
        return Value::boolean(false);
    }
    for (; i < length; i++) {
        if (sameValueZero(self.get(i), wanted)) return Value::boolean(true);
    }
    return Value::boolean(false);
}

// join(separator?)
Value ArrayBuiltin::join(const FunctionCallInfo& info) {
    checkNativeStack();
    const ArrayLike self = receiver(info, "join");
    VM& vm = runningVM();
    const JoinGuard guard(self.object());
    if (!guard.entered()) return makeString("");
    const uint64_t length = self.length();
    const std::string separator = info.argument(0).isUndefined() ? "," : textOf(vm, info.argument(0));
    if (!separator.empty() && length > kMaxStringLength / separator.size() + 1) throwRange("Invalid string length");
    std::string text;
    for (uint64_t i = 0; i < length; i++) {
        if (i > 0) appendText(text, separator);
        const Value element = self.get(i);
        if (element.isString()) appendText(text, element.asString()->value());
        else if (!element.isNullOrUndefined()) appendText(text, textOf(vm, element));
    }
    return makeString(text);
}

// toString(): what join() gives, whatever join the object has
Value ArrayBuiltin::toString(const FunctionCallInfo& info) {
    checkNativeStack();
    VM& vm = runningVM();
    const Value self = toObject(vm, info.thisValue(), "toString");
    Value method = vm.getMember(self, "join");
    if (!isCallableValue(method)) return ObjectBuiltin::toString(FunctionCallInfo(info.context(), self, {}));
    return vm.executeCallback(requireCallable(method), self, {});
}

// toLocaleString(locales?, options?)
Value ArrayBuiltin::toLocaleString(const FunctionCallInfo& info) {
    checkNativeStack();
    const ArrayLike self = receiver(info, "toLocaleString");
    VM& vm = runningVM();
    const JoinGuard guard(self.object());
    if (!guard.entered()) return makeString("");
    const uint64_t length = self.length();
    if (length > kMaxStringLength) throwRange("Invalid string length");
    std::string text;
    for (uint64_t i = 0; i < length; i++) {
        if (i > 0) text += ",";
        const Value element = self.get(i);
        if (element.isNullOrUndefined()) continue;
        Function* method = requireCallable(vm.getMember(element, "toLocaleString"));
        appendText(text, textOf(vm, vm.executeCallback(method, element, {info.argument(0), info.argument(1)})));
    }
    return makeString(text);
}

// flat(depth?)
Value ArrayBuiltin::flat(const FunctionCallInfo& info) {
    const ArrayLike self = receiver(info, "flat");
    VM& vm = runningVM();
    const uint64_t length = self.length();
    const double depth = info.argument(0).isUndefined() ? 1 : toIntegerOrInfinity(vm, info.argument(0));
    NewArray result = NewArray::species(vm, self, 0);
    flattenInto(vm, result, self, length, 0, depth, nullptr);
    return result.take();
}

// flatMap(callback, thisArg?)
Value ArrayBuiltin::flatMap(const FunctionCallInfo& info) {
    const ArrayLike self = receiver(info, "flatMap");
    VM& vm = runningVM();
    const uint64_t length = self.length();
    Callback callback(vm, info, self.value);
    NewArray result = NewArray::species(vm, self, 0);
    flattenInto(vm, result, self, length, 0, 1, &callback);
    return result.take();
}

// ============================================================================
// Array.prototype: methods that call a function for each element
// ============================================================================

// forEach(callback, thisArg?)
Value ArrayBuiltin::forEach(const FunctionCallInfo& info) {
    const ArrayLike self = receiver(info, "forEach");
    const uint64_t length = self.length();
    Callback callback(runningVM(), info, self.value);
    for (uint64_t i = 0; i < length; i++) {
        if (self.has(i)) callback(self.get(i), i);
        else i = self.nextAfter(i, length) - 1;
    }
    return Value::undefined();
}

// map(callback, thisArg?)
Value ArrayBuiltin::map(const FunctionCallInfo& info) {
    const ArrayLike self = receiver(info, "map");
    const uint64_t length = self.length();
    Callback callback(runningVM(), info, self.value);
    NewArray result = NewArray::species(runningVM(), self, length);
    result.reserve(length);
    for (uint64_t i = 0; i < length; i++) {
        if (self.has(i)) result.define(i, callback(self.get(i), i));
        else i = self.nextAfter(i, length) - 1;
    }
    if (result.isPlain()) result.setLength(length);
    return result.take();
}

// filter(callback, thisArg?)
Value ArrayBuiltin::filter(const FunctionCallInfo& info) {
    const ArrayLike self = receiver(info, "filter");
    const uint64_t length = self.length();
    Callback callback(runningVM(), info, self.value);
    NewArray result = NewArray::species(runningVM(), self, 0);
    uint64_t at = 0;
    for (uint64_t i = 0; i < length; i++) {
        if (!self.has(i)) {
            i = self.nextAfter(i, length) - 1;
            continue;
        }
        const Value element = self.get(i);
        if (callback(element, i).toBoolean()) result.define(at++, element);
    }
    return result.take();
}

// every(callback, thisArg?)
Value ArrayBuiltin::every(const FunctionCallInfo& info) {
    const ArrayLike self = receiver(info, "every");
    const uint64_t length = self.length();
    Callback callback(runningVM(), info, self.value);
    for (uint64_t i = 0; i < length; i++) {
        if (!self.has(i)) i = self.nextAfter(i, length) - 1;
        else if (!callback(self.get(i), i).toBoolean()) return Value::boolean(false);
    }
    return Value::boolean(true);
}

// some(callback, thisArg?)
Value ArrayBuiltin::some(const FunctionCallInfo& info) {
    const ArrayLike self = receiver(info, "some");
    const uint64_t length = self.length();
    Callback callback(runningVM(), info, self.value);
    for (uint64_t i = 0; i < length; i++) {
        if (!self.has(i)) i = self.nextAfter(i, length) - 1;
        else if (callback(self.get(i), i).toBoolean()) return Value::boolean(true);
    }
    return Value::boolean(false);
}

namespace {

Value reduceElements(const FunctionCallInfo& info, const char* method, bool fromEnd) {
    const ArrayLike self = receiver(info, method);
    VM& vm = runningVM();
    const uint64_t length = self.length();
    Function* function = requireCallable(info.argument(0));
    bool started = info.argumentCount() > 1;
    std::vector<Value> args{info.argument(1), Value::undefined(), Value::undefined(), self.value};
    auto visit = [&](uint64_t i) {
        const Value element = self.get(i);
        if (!started) {
            args[0] = element;
            started = true;
            return;
        }
        args[1] = element;
        args[2] = number(i);
        args[0] = vm.executeCallback(function, Value::undefined(), args);
    };
    if (fromEnd) {
        for (uint64_t end = length; end > 0;) {
            if (self.has(end - 1)) visit(--end);
            else end = self.nextBefore(end - 1);
        }
    } else {
        for (uint64_t i = 0; i < length; i++) {
            if (self.has(i)) visit(i);
            else i = self.nextAfter(i, length) - 1;
        }
    }
    if (!started) throwType("Reduce of empty array with no initial value");
    return args[0];
}

} // namespace

// reduce(callback, initialValue?)
Value ArrayBuiltin::reduce(const FunctionCallInfo& info) { return reduceElements(info, "reduce", false); }

// reduceRight(callback, initialValue?)
Value ArrayBuiltin::reduceRight(const FunctionCallInfo& info) { return reduceElements(info, "reduceRight", true); }

// find(callback, thisArg?) and its relatives; holes count as undefined
Value ArrayBuiltin::find(const FunctionCallInfo& info) { return findElement(info, "find", false).value; }
Value ArrayBuiltin::findIndex(const FunctionCallInfo& info) { return findElement(info, "findIndex", false).index; }
Value ArrayBuiltin::findLast(const FunctionCallInfo& info) { return findElement(info, "findLast", true).value; }
Value ArrayBuiltin::findLastIndex(const FunctionCallInfo& info) { return findElement(info, "findLastIndex", true).index; }

// ============================================================================
// Array.prototype: copies (ES2023)
// ============================================================================

// toSorted(compareFn?)
Value ArrayBuiltin::toSorted(const FunctionCallInfo& info) {
    const Value compare = info.argument(0);
    requireCompareFunction(compare);
    const ArrayLike self = receiver(info, "toSorted");
    VM& vm = runningVM();
    const uint64_t length = self.length();
    NewArray result = NewArray::plain(vm, length);
    std::vector<Value> values;
    for (uint64_t i = 0; i < length; i++) values.push_back(self.get(i));
    sortValues(vm, values, compare);
    result.append(values.begin(), values.end());
    return result.take();
}

// toReversed()
Value ArrayBuiltin::toReversed(const FunctionCallInfo& info) {
    const ArrayLike self = receiver(info, "toReversed");
    const uint64_t length = self.length();
    NewArray result = NewArray::plain(runningVM(), length);
    result.reserve(length);
    for (uint64_t i = 0; i < length; i++) result.define(i, self.get(length - 1 - i));
    return result.take();
}

// toSpliced(start, deleteCount, ...items)
Value ArrayBuiltin::toSpliced(const FunctionCallInfo& info) {
    const ArrayLike self = receiver(info, "toSpliced");
    VM& vm = runningVM();
    const uint64_t length = self.length();
    const SpliceRange range(vm, info, length);
    NewArray result = NewArray::plain(vm, length - range.removed + range.inserted);
    uint64_t at = 0;
    for (uint64_t i = 0; i < range.start; i++) result.define(at++, self.get(i));
    for (uint64_t i = 0; i < range.inserted; i++) result.define(at++, info.argument(static_cast<size_t>(i + 2)));
    for (uint64_t i = range.start + range.removed; i < length; i++) result.define(at++, self.get(i));
    return result.take();
}

// with(index, value)
Value ArrayBuiltin::with(const FunctionCallInfo& info) {
    const ArrayLike self = receiver(info, "with");
    VM& vm = runningVM();
    const uint64_t length = self.length();
    const double relative = toIntegerOrInfinity(vm, info.argument(0));
    const double index = relative < 0 ? static_cast<double>(length) + relative : relative;
    if (index < 0 || index >= static_cast<double>(length)) throwRange("Invalid index : " + Value::number(relative).toString());
    NewArray result = NewArray::plain(vm, length);
    result.reserve(length);
    for (uint64_t i = 0; i < length; i++) {
        result.define(i, i == static_cast<uint64_t>(index) ? info.argument(1) : self.get(i));
    }
    return result.take();
}

// ============================================================================
// Creating the prototype and the constructor
// ============================================================================

Value ArrayBuiltin::createIterator(const Value& source, IteratorKind kind) {
    VM& vm = runningVM();
    Object* prototype = vm.intrinsic(VM::Intrinsic::Array)->internalSlot("iterators").asObject();
    // Not when it is made: that is before the VM runs
    if (!prototype->prototype()) prototype->setPrototype(vm.intrinsic(VM::Intrinsic::Iterator));
    auto* iterator = new ArrayIterator(source, kind);
    iterator->setPrototype(prototype);
    return Value::object(iterator);
}

Object* ArrayBuiltin::createArrayPrototype(Runtime::Context*) {
    // An array itself (23.1.3), with length 0
    Object* prototype = new Array();

    defineBuiltin(prototype, "at", at, 1);
    defineBuiltin(prototype, "concat", concat, 1);
    defineBuiltin(prototype, "copyWithin", copyWithin, 2);
    defineBuiltin(prototype, "every", every, 1);
    defineBuiltin(prototype, "fill", fill, 1);
    defineBuiltin(prototype, "filter", filter, 1);
    defineBuiltin(prototype, "find", find, 1);
    defineBuiltin(prototype, "findIndex", findIndex, 1);
    defineBuiltin(prototype, "findLast", findLast, 1);
    defineBuiltin(prototype, "findLastIndex", findLastIndex, 1);
    defineBuiltin(prototype, "flat", flat, 0);
    defineBuiltin(prototype, "flatMap", flatMap, 1);
    defineBuiltin(prototype, "forEach", forEach, 1);
    defineBuiltin(prototype, "includes", includes, 1);
    defineBuiltin(prototype, "indexOf", indexOf, 1);
    defineBuiltin(prototype, "join", join, 1);
    defineBuiltin(prototype, "lastIndexOf", lastIndexOf, 1);
    defineBuiltin(prototype, "map", map, 1);
    defineBuiltin(prototype, "pop", pop, 0);
    defineBuiltin(prototype, "push", push, 1);
    defineBuiltin(prototype, "reduce", reduce, 1);
    defineBuiltin(prototype, "reduceRight", reduceRight, 1);
    defineBuiltin(prototype, "reverse", reverse, 0);
    defineBuiltin(prototype, "shift", shift, 0);
    defineBuiltin(prototype, "slice", slice, 2);
    defineBuiltin(prototype, "some", some, 1);
    defineBuiltin(prototype, "sort", sort, 1);
    defineBuiltin(prototype, "splice", splice, 2);
    defineBuiltin(prototype, "toLocaleString", toLocaleString, 0);
    defineBuiltin(prototype, "toReversed", toReversed, 0);
    defineBuiltin(prototype, "toSorted", toSorted, 1);
    defineBuiltin(prototype, "toSpliced", toSpliced, 2);
    defineBuiltin(prototype, "toString", toString, 0);
    defineBuiltin(prototype, "unshift", unshift, 1);
    defineBuiltin(prototype, "with", with, 2);

    prototype->setInternalSlot("iterators", Value::object(createArrayIteratorPrototype()));
    auto defineIterator = [&](const char* name, ArrayIterator::Kind kind) {
        return defineBuiltin(prototype, name, [kind, name](const FunctionCallInfo& info) -> Value {
            return createIterator(toObject(runningVM(), info.thisValue(), name), kind);
        }, 0);
    };
    defineIterator("entries", ArrayIterator::Kind::Entries);
    defineIterator("keys", ArrayIterator::Kind::Keys);
    const Value values = Value::object(defineIterator("values", ArrayIterator::Kind::Values));
    defineHidden(prototype, Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::Iterator), values);
    prototype->setInternalSlot("values", values);   // the original (isBuiltinIteration)

    auto* unscopables = new Object();
    for (const char* name : {"at", "copyWithin", "entries", "fill", "find", "findIndex", "findLast", "findLastIndex",
                             "flat", "flatMap", "includes", "keys", "toReversed", "toSorted", "toSpliced", "values"}) {
        unscopables->set(name, Value::boolean(true));
    }
    PropertyDescriptor desc;
    desc.value = Value::object(unscopables);
    desc.attributes = PropertyAttribute::Configurable;
    prototype->defineProperty(Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::Unscopables), desc);
    return prototype;
}

Function* ArrayBuiltin::createArrayConstructor(Object* prototype) {
    PropertyDescriptor species;
    auto* getter = new Function("get [Symbol.species]", [](const FunctionCallInfo& info) { return info.thisValue(); }, 0);
    getter->setMethod();
    species.getter = Value::object(getter);
    species.attributes = PropertyAttribute::Configurable;

    auto* constructor = new ArrayConstructor([](const FunctionCallInfo& info) -> Value {
        const auto& args = info.arguments();
        if (args.size() != 1 || !args[0].isNumber()) return Value::object(new Array(args));
        // Array(n): n empty slots
        const double length = args[0].asNumber();
        if (!(length >= 0) || length != std::floor(length) || length > static_cast<double>(kMaxArrayLength)) {
            throwRange("Invalid array length");
        }
        auto* array = new Array();
        array->setLength(static_cast<size_t>(length));
        return Value::object(array);
    }, getter);
    constructor->defineProperty(symbolKey(Runtime::WellKnownSymbols::Species), species);
    defineBuiltin(constructor, "from", from, 1);
    defineBuiltin(constructor, "fromAsync", fromAsync, 1);
    defineBuiltin(constructor, "isArray", isArray, 1);
    defineBuiltin(constructor, "of", of, 0);
    defineConstant(constructor, "prototype", Value::object(prototype));
    defineHidden(prototype, "constructor", Value::object(constructor));
    return constructor;
}

} // namespace Zepra::Builtins
