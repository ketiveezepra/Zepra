// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

/**
 * @file collection_fill.hpp
 * @brief How new Map(iterable), new Set(iterable) and their weak forms take
 *        their items (ECMA-262 24.1.1.2 AddEntriesFromIterable)
 */

#include "builtins/builtin_helpers.hpp"
#include "runtime/execution/vm.hpp"

namespace Zepra::Builtins {

/**
 * The method that adds to `collection` ("add" or "set"), which a page may have
 * replaced or a subclass overridden. nullptr when it is still `builtin`: the
 * constructor then adds directly.
 */
inline Function* replacedAdder(Runtime::VM& vm, const Value& collection, const char* name, const Value& builtin) {
    const Value adder = vm.getMember(collection, name);
    if (!adder.isObject() || !adder.asObject()->isFunction()) {
        throw Runtime::JSError("TypeError", std::string("'") + name + "' of the new collection is not a function");
    }
    if (builtin.isObject() && adder.asObject() == builtin.asObject()) return nullptr;
    return static_cast<Function*>(adder.asObject());
}

/** Calls add(key, value) for every [key, value] entry of `iterable`. */
template<typename Add>
void forEachEntry(Runtime::VM& vm, const Value& iterable, Add add) {
    // By name: an indexed read does not run a getter defined on an array's index
    static const std::string kKey = "0";
    static const std::string kValue = "1";
    vm.forOf(iterable, [&](const Value& entry) {
        if (!entry.isObject()) {
            throw Runtime::JSError("TypeError", "Iterator value " + entry.toString() + " is not an entry object");
        }
        const Value key = vm.getMember(entry, kKey);
        add(key, vm.getMember(entry, kValue));
        return true;
    });
}

} // namespace Zepra::Builtins
