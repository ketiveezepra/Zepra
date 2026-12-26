// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file weakmap.cpp
 * @brief JavaScript WeakMap builtin implementation
 */

#include "builtins/weakmap.hpp"
#include "builtins/builtin_helpers.hpp"
#include "builtins/collection_fill.hpp"
#include "builtins/list_iterator.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/symbol.hpp"
#include "runtime/objects/well_known_symbols.hpp"

namespace Zepra::Builtins {

// =============================================================================
// WeakMapObject Implementation
// =============================================================================

void WeakMapObject::set(Object* key, const Value& value) {
    if (key) {
        entries_[key] = value;
        gcWrite(key);  // the entry is traced with its key (an ephemeron)
        gcWrite(value);
    }
}

Value WeakMapObject::get(Object* key) const {
    if (!key) return Value::undefined();
    
    auto it = entries_.find(key);
    if (it != entries_.end()) {
        return it->second;
    }
    return Value::undefined();
}

bool WeakMapObject::has(Object* key) const {
    if (!key) return false;
    return entries_.find(key) != entries_.end();
}

bool WeakMapObject::deleteKey(Object* key) {
    if (!key) return false;
    return entries_.erase(key) > 0;
}

bool WeakMapObject::acceptsKey(const Value& key) {
    if (key.isSymbol()) return !Runtime::SymbolRegistry::instance().symbolKeyFor(key);
    return key.isObject() && !key.isBigInt();
}

void WeakMapObject::set(const Value& key, const Value& value) {
    if (key.isSymbol()) {
        symbolEntries_[key.asSymbol()] = value;
        gcWrite(value);
    } else {
        set(key.asObject(), value);
    }
}

Value WeakMapObject::get(const Value& key) const {
    if (key.isSymbol()) {
        auto it = symbolEntries_.find(key.asSymbol());
        return it == symbolEntries_.end() ? Value::undefined() : it->second;
    }
    return key.isObject() ? get(key.asObject()) : Value::undefined();
}

bool WeakMapObject::has(const Value& key) const {
    if (key.isSymbol()) return symbolEntries_.count(key.asSymbol()) != 0;
    return key.isObject() && has(key.asObject());
}

bool WeakMapObject::deleteKey(const Value& key) {
    if (key.isSymbol()) return symbolEntries_.erase(key.asSymbol()) != 0;
    return key.isObject() && deleteKey(key.asObject());
}

// =============================================================================
// WeakMapBuiltin Implementation
// =============================================================================

Value WeakMapBuiltin::constructor(Runtime::Context*, const std::vector<Value>&) {
    return Value::object(new WeakMapObject());
}

Value WeakMapBuiltin::get(Runtime::Context*, const std::vector<Value>& args) {
    if (args.size() < 2 || !args[0].isObject()) return Value::undefined();
    
    WeakMapObject* wm = dynamic_cast<WeakMapObject*>(args[0].asObject());
    if (!wm) return Value::undefined();
    
    if (!args[1].isObject()) return Value::undefined();
    return wm->get(args[1].asObject());
}

Value WeakMapBuiltin::set(Runtime::Context*, const std::vector<Value>& args) {
    if (args.size() < 3 || !args[0].isObject()) return Value::undefined();
    
    WeakMapObject* wm = dynamic_cast<WeakMapObject*>(args[0].asObject());
    if (!wm) return Value::undefined();
    
    if (!args[1].isObject()) return Value::undefined();
    wm->set(args[1].asObject(), args[2]);
    return args[0]; // Return WeakMap for chaining
}

Value WeakMapBuiltin::has(Runtime::Context*, const std::vector<Value>& args) {
    if (args.size() < 2 || !args[0].isObject()) return Value::boolean(false);
    
    WeakMapObject* wm = dynamic_cast<WeakMapObject*>(args[0].asObject());
    if (!wm) return Value::boolean(false);
    
    if (!args[1].isObject()) return Value::boolean(false);
    return Value::boolean(wm->has(args[1].asObject()));
}

Value WeakMapBuiltin::deleteMethod(Runtime::Context*, const std::vector<Value>& args) {
    if (args.size() < 2 || !args[0].isObject()) return Value::boolean(false);
    
    WeakMapObject* wm = dynamic_cast<WeakMapObject*>(args[0].asObject());
    if (!wm) return Value::boolean(false);
    
    if (!args[1].isObject()) return Value::boolean(false);
    return Value::boolean(wm->deleteKey(args[1].asObject()));
}

namespace {

WeakMapObject& thisWeakMap(const Runtime::FunctionCallInfo& info, const char* method) {
    const Value self = info.thisValue();
    auto* map = self.isObject() ? dynamic_cast<WeakMapObject*>(self.asObject()) : nullptr;
    if (!map) {
        throw Runtime::JSError("TypeError", std::string("Method WeakMap.prototype.") + method +
                                            " called on an incompatible receiver");
    }
    return *map;
}

void requireKey(const Value& key) {
    if (!WeakMapObject::acceptsKey(key)) throw Runtime::JSError("TypeError", "Invalid value used as weak map key");
}

} // namespace

Object* WeakMapBuiltin::createWeakMapPrototype() {
    Object* proto = new Object();

    defineStandardMethod(proto, "get", [](const Runtime::FunctionCallInfo& info) -> Value {
        return thisWeakMap(info, "get").get(info.argument(0));
    }, 1);

    defineStandardMethod(proto, "set", [](const Runtime::FunctionCallInfo& info) -> Value {
        WeakMapObject& map = thisWeakMap(info, "set");
        requireKey(info.argument(0));
        map.set(info.argument(0), info.argument(1));
        return info.thisValue();
    }, 2);

    defineStandardMethod(proto, "has", [](const Runtime::FunctionCallInfo& info) -> Value {
        return Value::boolean(thisWeakMap(info, "has").has(info.argument(0)));
    }, 1);

    defineStandardMethod(proto, "delete", [](const Runtime::FunctionCallInfo& info) -> Value {
        return Value::boolean(thisWeakMap(info, "delete").deleteKey(info.argument(0)));
    }, 1);

    defineStandardMethod(proto, "getOrInsert", [](const Runtime::FunctionCallInfo& info) -> Value {
        WeakMapObject& map = thisWeakMap(info, "getOrInsert");
        const Value key = info.argument(0);
        requireKey(key);
        if (!map.has(key)) map.set(key, info.argument(1));
        return map.get(key);
    }, 2);

    defineStandardMethod(proto, "getOrInsertComputed", [](const Runtime::FunctionCallInfo& info) -> Value {
        WeakMapObject& map = thisWeakMap(info, "getOrInsertComputed");
        const Value key = info.argument(0);
        const Value callback = info.argument(1);
        requireKey(key);
        if (!callback.isObject() || !callback.asObject()->isFunction()) {
            throw Runtime::JSError("TypeError", "WeakMap.prototype.getOrInsertComputed needs a function");
        }
        if (map.has(key)) return map.get(key);
        // The callback may have added the key itself: its result wins
        const Value value = Runtime::VM::current()->executeCallback(
            static_cast<Runtime::Function*>(callback.asObject()), Value::undefined(), {key});
        map.set(key, value);
        return value;
    }, 2);

    Runtime::PropertyDescriptor tag;
    tag.value = makeString("WeakMap");
    tag.attributes = Runtime::PropertyAttribute::Configurable;
    proto->defineProperty(Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::ToStringTag), tag);
    return proto;
}

Runtime::Function* WeakMapBuiltin::createWeakMapConstructor(Object* prototype) {
    const Value builtinSet = prototype->get("set");
    auto* constructor = Zepra::Runtime::retaining(new Runtime::Function("WeakMap", [prototype, builtinSet](const Runtime::FunctionCallInfo& info) -> Value {
        const Value self = info.thisValue();
        if (!self.isObject() || !inheritsFrom(self.asObject(), prototype)) {
            throw Runtime::JSError("TypeError", "Constructor WeakMap requires 'new'");
        }
        auto* map = new WeakMapObject();
        map->setPrototype(self.asObject()->prototype());

        const Value iterable = info.argument(0);
        if (!iterable.isUndefined() && !iterable.isNull()) {
            Runtime::VM* vm = Runtime::VM::current();
            if (!vm) throw Runtime::JSError("TypeError", "WeakMap constructed outside a running script");
            Function* adder = replacedAdder(*vm, Value::object(map), "set", builtinSet);
            forEachEntry(*vm, iterable, [&](const Value& key, const Value& value) {
                if (adder) {
                    vm->executeCallback(adder, Value::object(map), {key, value});
                    return;
                }
                requireKey(key);
                map->set(key, value);
            });
        }
        return Value::object(map);
    }, 0), prototype, builtinSet);
    defineHidden(constructor, "prototype", Value::object(prototype));
    defineHidden(prototype, "constructor", Value::object(constructor));
    return constructor;
}

} // namespace Zepra::Builtins
