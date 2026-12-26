// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

/**
 * @file list_iterator.hpp
 * @brief %IteratorPrototype%, and iterator objects over a fixed list of values
 *
 * A list iterator is what String.prototype.matchAll, Map.prototype.entries,
 * Set.prototype.values and friends return: an object with next() that is also
 * iterable, so both `for (x of it)` and manual `it.next()` work.
 */

#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"
#include <array>
#include <vector>

namespace Zepra::Runtime { class VM; }

namespace Zepra::Builtins {

using Runtime::Object;
using Runtime::Value;

/** Whose iterator it is: each kind has a prototype of its own (%ArrayIteratorPrototype%, ...) */
enum class ListIteratorKind : uint8_t { Array, Map, Set, String, RegExpString, Segments, Count };

class ListIterator : public Object {
public:
    explicit ListIterator(std::vector<Value> items, ListIteratorKind kind = ListIteratorKind::Array)
        : items_(std::move(items)), kind_(kind) {}

    /** The next value, false once the list is exhausted. */
    bool next(Value& out) {
        if (index_ >= items_.size()) return false;
        out = items_[index_++];
        return true;
    }

    const std::vector<Value>& items() const { return items_; }
    ListIteratorKind kind() const { return kind_; }

private:
    std::vector<Value> items_;
    size_t index_ = 0;
    ListIteratorKind kind_;

public:
    // Every cell and value this object holds (the GC traces through it)
    void trace(Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.values(items_);
    }
};

/**
 * @brief %IteratorPrototype%, which also keeps the prototypes made from it
 *
 * Arrays, maps, sets, strings, generators and iterator helpers all inherit
 * from this one object; a script reads it as Iterator.prototype.
 */
class IteratorPrototype : public Object {
public:
    /** The running VM's (VM::Intrinsic::Iterator) */
    static IteratorPrototype* of(Runtime::VM& vm);

    /** %ArrayIteratorPrototype%, %MapIteratorPrototype%, ...: made on first use */
    Object* listPrototype(ListIteratorKind kind);

    // Set by createIteratorConstructor (iterator_helpers.hpp)
    Object* helperPrototype() const { return helper_; }
    Object* wrapPrototype() const { return wrap_; }
    void setHelperPrototypes(Object* helper, Object* wrap);

    void trace(Runtime::Tracer& tracer) const override;

private:
    std::array<Object*, static_cast<size_t>(ListIteratorKind::Count)> lists_{};
    Object* helper_ = nullptr;   // %IteratorHelperPrototype%
    Object* wrap_ = nullptr;     // %WrapForValidIteratorPrototype%
};

class IteratorBuiltin {
public:
    /** %IteratorPrototype%, without a prototype of its own yet. */
    static Object* createIteratorPrototype();

    /** A new iterator over `items`, inheriting from the running VM's prototype for its kind. */
    static Value makeListIterator(std::vector<Value> items, ListIteratorKind kind = ListIteratorKind::Array);
};

/** CreateIteratorResultObject: { value, done } */
Value iterationResult(Runtime::VM& vm, const Value& value, bool done);

/**
 * A built-in function as ECMA-262 18 describes it: own `length` and `name`,
 * and no [[Construct]].
 */
Runtime::Function* standardFunction(const std::string& name, Runtime::BuiltinFn fn, size_t arity);

/** Defines standardFunction(name) on `target`, under `key` when that is not its name (a symbol). */
Runtime::Function* defineStandardMethod(Object* target, const std::string& name, Runtime::BuiltinFn fn, size_t arity,
                                        const std::string& key = std::string());

} // namespace Zepra::Builtins
