// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file reflect.cpp
 * @brief The Reflect object (ECMA-262 28.1)
 *
 * Each function is one internal method of the target; see
 * runtime/objects/object_operations.hpp.
 */

#include "builtins/reflect.hpp"
#include "builtins/builtin_helpers.hpp"
#include "runtime/execution/js_error.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/object_operations.hpp"
#include "runtime/objects/value.hpp"
#include "runtime/objects/well_known_symbols.hpp"

namespace Zepra::Builtins {

using Runtime::FunctionCallInfo;
using Runtime::JSError;
using Runtime::VM;
namespace Ops = Runtime::Ops;

namespace {

VM& runningVM() {
    VM* vm = VM::current();
    if (!vm) throw std::runtime_error("No script is running");
    return *vm;
}

Object* targetOf(const FunctionCallInfo& info, const char* method) {
    const Value target = info.argument(0);
    if (!Ops::isObject(target)) {
        throw JSError("TypeError", std::string("Reflect.") + method + ": target must be an object");
    }
    return target.asObject();
}

Function* constructorOf(const Value& value, const char* what) {
    if (!Ops::isCallable(value) || !value.asObject()->isConstructor()) {
        throw JSError("TypeError", std::string("Reflect.construct: ") + what + " is not a constructor");
    }
    return static_cast<Function*>(value.asObject());
}

} // namespace

// Reflect.apply(target, thisArgument, argumentsList)
Value ReflectBuiltin::apply(const FunctionCallInfo& info) {
    if (!Ops::isCallable(info.argument(0))) throw JSError("TypeError", "Reflect.apply: target must be callable");
    const std::vector<Value> args = Ops::listFromArrayLike(info.argument(2));
    return runningVM().executeCallback(static_cast<Function*>(info.argument(0).asObject()), info.argument(1), args);
}

// Reflect.construct(target, argumentsList[, newTarget])
Value ReflectBuiltin::construct(const FunctionCallInfo& info) {
    Function* target = constructorOf(info.argument(0), "target");
    Function* newTarget = info.argumentCount() > 2 ? constructorOf(info.argument(2), "newTarget") : target;
    const std::vector<Value> args = Ops::listFromArrayLike(info.argument(1));
    return runningVM().construct(target, args, newTarget);
}

// Reflect.defineProperty(target, propertyKey, attributes)
Value ReflectBuiltin::defineProperty(const FunctionCallInfo& info) {
    Object* target = targetOf(info, "defineProperty");
    const std::string key = Ops::toPropertyKey(info.argument(1));
    return Value::boolean(Ops::defineOwnProperty(target, key, Ops::toPropertyDescriptor(info.argument(2))));
}

// Reflect.deleteProperty(target, propertyKey)
Value ReflectBuiltin::deleteProperty(const FunctionCallInfo& info) {
    Object* target = targetOf(info, "deleteProperty");
    return Value::boolean(target->deleteProperty(Ops::toPropertyKey(info.argument(1))));
}

// Reflect.get(target, propertyKey[, receiver]): through the VM, where arrays
// and functions inherit their built-in prototype without storing it (every
// Proxy handler that forwards reads, Vue's included, needs them), and a
// getter runs with the receiver as `this`
Value ReflectBuiltin::get(const FunctionCallInfo& info) {
    targetOf(info, "get");
    const std::string key = Ops::toPropertyKey(info.argument(1));
    const Value receiver = info.argumentCount() > 2 ? info.argument(2) : info.argument(0);
    return runningVM().getMember(info.argument(0), key, receiver);
}

// Reflect.getOwnPropertyDescriptor(target, propertyKey)
Value ReflectBuiltin::getOwnPropertyDescriptor(const FunctionCallInfo& info) {
    Object* target = targetOf(info, "getOwnPropertyDescriptor");
    return Ops::fromPropertyDescriptor(Ops::getOwnProperty(target, Ops::toPropertyKey(info.argument(1))));
}

// Reflect.getPrototypeOf(target)
Value ReflectBuiltin::getPrototypeOf(const FunctionCallInfo& info) {
    Object* proto = Ops::getPrototypeOf(targetOf(info, "getPrototypeOf"));
    return proto ? Value::object(proto) : Value::null();
}

// Reflect.has(target, propertyKey)
Value ReflectBuiltin::has(const FunctionCallInfo& info) {
    Object* target = targetOf(info, "has");
    return Value::boolean(Ops::hasProperty(target, Ops::toPropertyKey(info.argument(1))));
}

// Reflect.isExtensible(target)
Value ReflectBuiltin::isExtensible(const FunctionCallInfo& info) {
    return Value::boolean(Ops::isExtensible(targetOf(info, "isExtensible")));
}

// Reflect.ownKeys(target)
Value ReflectBuiltin::ownKeys(const FunctionCallInfo& info) {
    std::vector<Value> keys;
    for (const std::string& key : Ops::ownPropertyKeys(targetOf(info, "ownKeys"))) keys.push_back(Ops::keyToValue(key));
    return Value::object(new Runtime::Array(std::move(keys)));
}

// Reflect.preventExtensions(target)
Value ReflectBuiltin::preventExtensions(const FunctionCallInfo& info) {
    return Value::boolean(Ops::preventExtensions(targetOf(info, "preventExtensions")));
}

// Reflect.set(target, propertyKey, V[, receiver]): a setter runs on the receiver
Value ReflectBuiltin::set(const FunctionCallInfo& info) {
    Object* target = targetOf(info, "set");
    const std::string key = Ops::toPropertyKey(info.argument(1));
    const Value receiver = info.argumentCount() > 3 ? info.argument(3) : info.argument(0);
    return Value::boolean(runningVM().setMember(target, key, info.argument(2), receiver));
}

// Reflect.setPrototypeOf(target, proto)
Value ReflectBuiltin::setPrototypeOf(const FunctionCallInfo& info) {
    Object* target = targetOf(info, "setPrototypeOf");
    const Value proto = info.argument(1);
    if (!Ops::isObject(proto) && !proto.isNull()) {
        throw JSError("TypeError", "Reflect.setPrototypeOf: proto must be an object or null");
    }
    return Value::boolean(Ops::setPrototypeOf(target, proto.isNull() ? nullptr : proto.asObject()));
}

// Create Reflect global object
Object* ReflectBuiltin::createReflectObject(Runtime::Context*) {
    Object* reflect = Ops::newObject();
    defineMethod(reflect, "defineProperty", defineProperty, 3);
    defineMethod(reflect, "deleteProperty", deleteProperty, 2);
    defineMethod(reflect, "apply", apply, 3);
    defineMethod(reflect, "construct", construct, 2);
    defineMethod(reflect, "get", get, 2);
    defineMethod(reflect, "getOwnPropertyDescriptor", getOwnPropertyDescriptor, 2);
    defineMethod(reflect, "getPrototypeOf", getPrototypeOf, 1);
    defineMethod(reflect, "has", has, 2);
    defineMethod(reflect, "isExtensible", isExtensible, 1);
    defineMethod(reflect, "ownKeys", ownKeys, 1);
    defineMethod(reflect, "preventExtensions", preventExtensions, 1);
    defineMethod(reflect, "set", set, 3);
    defineMethod(reflect, "setPrototypeOf", setPrototypeOf, 2);

    Runtime::PropertyDescriptor tag;
    tag.value = makeString("Reflect");
    tag.attributes = Runtime::PropertyAttribute::Configurable;
    reflect->defineProperty(Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::ToStringTag), tag);
    return reflect;
}

} // namespace Zepra::Builtins
