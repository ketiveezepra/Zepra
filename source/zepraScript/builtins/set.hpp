#pragma once

/**
 * @file set.hpp
 * @brief JavaScript Set and WeakSet
 */

#include "../config.hpp"
#include "builtins/collection_cursor.hpp"
#include "builtins/collection_key.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"
#include <functional>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Zepra::Builtins {

using Runtime::Function;
using Runtime::Object;
using Runtime::ObjectType;
using Runtime::Value;

/**
 * @brief A Set: insertion-ordered values with O(1) lookup by SameValueZero
 */
class SetObject : public Object {
public:
    SetObject() : Object(ObjectType::Set) {}

    void add(const Value& value);
    bool has(const Value& value) const;
    bool deleteValue(const Value& value);
    void clear();
    size_t size() const { return live_; }

    /** Snapshot of the live values in insertion order. */
    std::vector<Value> values() const;

    /** Calls `fn(value)` for every value, including ones `fn` adds and skipping ones it deletes. */
    void forEach(const std::function<void(const Value&)>& fn);

    /**
     * For an iterator: a cursor that stays on its entry while values are
     * added and deleted, and step(), which reads the next live value at or
     * after the cursor and moves it on (false at the end).
     */
    std::shared_ptr<CollectionCursor> openCursor() { return cursors_.open(); }
    bool step(CollectionCursor& cursor, Value& out) const;

    size_t length() const override { return live_; }

private:
    struct Entry {
        Value value;
        bool live = true;
    };

    void compact();

    std::vector<Entry> entries_;
    std::unordered_map<CollectionKey, size_t, CollectionKeyHash> index_;
    size_t live_ = 0;
    int walking_ = 0;
    /// No entry before this one is live. A queue or an LRU cache deletes its
    /// first key again and again; without this each keys().next() would pass
    /// over all the dead ones.
    size_t firstLive_ = 0;
    CursorList cursors_;   // the open iterators' places in entries_

public:
    // Every cell and value this object holds (the GC traces through it)
    void trace(Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        for (const auto& e : entries_) tracer.value(e.value);
    }
};

/**
 * @brief A WeakSet. Without a collector the members are simply held.
 */
class WeakSetObject : public Object {
public:
    WeakSetObject() : Object(ObjectType::WeakSet) {}

    // Weak, but a young member must bring this set to the next minor
    // collection's weak step
    void add(Object* value) {
        members_.insert(value);
        gcWrite(value);
    }
    bool has(Object* value) const { return members_.count(value) != 0; }
    bool deleteValue(Object* value) { return members_.erase(value) != 0; }

    // The same for a value as scripts pass it: an object, or a symbol that is
    // not registered (CanBeHeldWeakly, ECMA-262 9.13). Anything else is never
    // a member. A symbol is an id, not a cell: it stays until deleted.
    static bool accepts(const Value& value);
    void add(const Value& value);
    bool has(const Value& value) const;
    bool deleteValue(const Value& value);

    // Members are weak: a dead one leaves the set
    bool gcHoldsWeak() const override { return true; }
    void sweepWeak(const Runtime::WeakSweep& weak) override {
        for (auto it = members_.begin(); it != members_.end();) {
            if (weak.isLive(*it)) ++it;
            else it = members_.erase(it);
        }
    }

private:
    std::unordered_set<Object*> members_;
    std::unordered_set<uint32_t> symbolMembers_;
};

/**
 * @brief Set and WeakSet built-ins
 */
class SetBuiltin {
public:
    /**
     * Set.prototype: add, has, delete, clear, forEach, values, keys, entries,
     * size, [Symbol.iterator], and the ES2025 set algebra (union, intersection,
     * difference, symmetricDifference, isSubsetOf, isSupersetOf, isDisjointFrom).
     */
    static Object* createSetPrototype();

    /** The Set constructor (`new Set(iterable)`). */
    static Function* createSetConstructor(Object* prototype);

    /** A %SetIteratorPrototype% iterator over the set's values, or [value, value] entries. */
    static Value makeIterator(SetObject* set, bool entries = false);

    /** WeakSet.prototype (add, has, delete) and the WeakSet constructor. */
    static Object* createWeakSetPrototype();
    static Function* createWeakSetConstructor(Object* prototype);
};

} // namespace Zepra::Builtins
