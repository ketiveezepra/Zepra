#pragma once

/**
 * @file weakmap.hpp
 * @brief JavaScript WeakMap builtin
 */

#include "../config.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"
#include <unordered_map>

namespace Zepra::Runtime { class Context; }

namespace Zepra::Builtins {

using Runtime::Value;
using Runtime::Object;
using Runtime::ObjectType;

/**
 * @brief JavaScript WeakMap object
 * 
 * Keys must be objects, and entries are weakly held
 * (allow garbage collection of keys).
 */
class WeakMapObject : public Object {
public:
    WeakMapObject() : Object(ObjectType::WeakMap) {}
    
    // WeakMap API
    void set(Object* key, const Value& value);
    Value get(Object* key) const;
    bool has(Object* key) const;
    bool deleteKey(Object* key);

    // The same for a key as scripts pass it: an object, or a symbol that is
    // not registered (CanBeHeldWeakly). Any other key is never in the map.
    static bool acceptsKey(const Value& key);
    void set(const Value& key, const Value& value);
    Value get(const Value& key) const;
    bool has(const Value& key) const;
    bool deleteKey(const Value& key);
    
private:
    // Using raw pointer as key - GC will need to clean up dead entries
    std::unordered_map<Object*, Value> entries_;
    // Known gap: these entries are strong, they stay until deleted or the map
    // dies. A symbol is an id, not a cell, and also lives on as the text of
    // property keys, so the collector cannot tell that one is out of reach
    std::unordered_map<uint32_t, Value> symbolEntries_;

public:
    // Every cell and value this object holds (the GC traces through it)
    // An entry lives while its key does
    void trace(Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        for (const auto& [key, value] : entries_) tracer.ephemeron(key, value);
        for (const auto& [symbol, value] : symbolEntries_) tracer.value(value);
    }
    // An entry goes with its key
    bool gcHoldsWeak() const override { return true; }
    void sweepWeak(const Runtime::WeakSweep& weak) override {
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (weak.isLive(it->first)) ++it;
            else it = entries_.erase(it);
        }
    }
};

/**
 * @brief WeakMap builtin functions
 */
class WeakMapBuiltin {
public:
    static Value constructor(Runtime::Context* ctx, const std::vector<Value>& args);
    static Value get(Runtime::Context* ctx, const std::vector<Value>& args);
    static Value set(Runtime::Context* ctx, const std::vector<Value>& args);
    static Value has(Runtime::Context* ctx, const std::vector<Value>& args);
    static Value deleteMethod(Runtime::Context* ctx, const std::vector<Value>& args);
    
    static Object* createWeakMapPrototype();

    /** The WeakMap constructor (`new WeakMap(iterable)`). */
    static Runtime::Function* createWeakMapConstructor(Object* prototype);
};

} // namespace Zepra::Builtins
