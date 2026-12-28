// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file object_builtins.cpp
 * @brief The Object constructor's functions and Object.prototype (ECMA-262 20.1)
 *
 * What the functions do to a single object ([[GetOwnProperty]] and so on) is
 * in runtime/objects/object_operations.cpp.
 */

#include "builtins/object_builtins.hpp"
#include "builtins/boolean.hpp"
#include "builtins/builtin_helpers.hpp"
#include "builtins/date.hpp"
#include "builtins/number.hpp"
#include "runtime/execution/js_error.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/object_operations.hpp"
#include "runtime/objects/value.hpp"
#include "runtime/objects/well_known_symbols.hpp"

#include <unordered_map>

namespace Zepra::Builtins {

using Runtime::Array;
using Runtime::FunctionCallInfo;
using Runtime::JSError;
using Runtime::PropertyDescriptor;
using Runtime::VM;
namespace Ops = Runtime::Ops;

namespace {

VM& runningVM() {
    VM* vm = VM::current();
    if (!vm) throw std::runtime_error("No script is running");
    return *vm;
}

Value arrayOf(std::vector<Value> values) { return Value::object(new Array(std::move(values))); }

Value pairOf(const std::string& key, const Value& value) { return arrayOf({makeString(key), value}); }

Object* toObject(const Value& value) { return Ops::toObject(value).asObject(); }

void requireObjectCoercible(const Value& value) {
    if (value.isNullOrUndefined()) throw JSError("TypeError", "Cannot convert undefined or null to object");
}

/// The own property of a value as if converted to an object, without making
/// a wrapper (a string's cell answers for its characters)
std::optional<PropertyDescriptor> ownPropertyOf(const Value& value, const std::string& key) {
    requireObjectCoercible(value);
    if (Ops::isObject(value)) return Ops::getOwnProperty(value.asObject(), key);
    return value.isString() ? value.asObject()->describeOwnProperty(key) : std::nullopt;
}

enum class Listing { Keys, Values, Entries };

// EnumerableOwnProperties (7.3.23)
Value enumerableOwnProperties(const Value& target, Listing kind) {
    Object* object = toObject(target);
    std::vector<Value> result;
    if (kind == Listing::Keys) {
        const std::vector<std::string> keys = object->keys();
        result.reserve(keys.size());
        for (const std::string& key : keys) result.push_back(makeString(key));
        return arrayOf(std::move(result));
    }
    VM& vm = runningVM();
    const Value self = Value::object(object);
    // A getter may delete or hide the keys after it, so each is looked at
    // again. What a proxy says about its keys is asked for once, here.
    std::vector<std::string> keys;
    if (object->isAnyProxy()) {
        for (std::string& key : Ops::ownPropertyKeys(object)) {
            if (!Ops::isSymbolKey(key)) keys.push_back(std::move(key));
        }
    } else {
        keys = object->keys();
    }
    result.reserve(keys.size());
    for (const std::string& key : keys) {
        const auto own = Ops::getOwnProperty(object, key);
        if (!own || !own->isEnumerable()) continue;
        const Value value = own->isAccessorDescriptor() || object->isAnyProxy() ? vm.getMember(self, key) : own->value;
        result.push_back(kind == Listing::Values ? value : pairOf(key, value));
    }
    return arrayOf(std::move(result));
}

/// Set(O, P, V, true): a TypeError when the property cannot be written
void setOrThrow(VM& vm, Object* target, const std::string& key, const Value& value) {
    Value existing;
    const PropertyDescriptor* accessor = nullptr;
    Object* proxy = nullptr;
    // A property no object of the chain has is simply added
    const bool isNew = !target->isAnyProxy() && !target->isArray() && !target->isFunction() &&
                       !target->lookupProperty(key, existing, accessor, &proxy) && !proxy;
    if (isNew ? target->set(key, value) : vm.setMember(target, key, value, Value::object(target))) return;
    const std::string name = Ops::isSymbolKey(key) ? "Symbol()" : key;
    if (isNew) throw JSError("TypeError", "Cannot add property " + name + ", object is not extensible");
    throw JSError("TypeError", "Cannot assign to read only property '" + name + "' of object");
}

std::vector<Value> keyValues(Object* object, bool symbols) {
    std::vector<Value> result;
    if (object->isAnyProxy()) {
        for (const std::string& key : Ops::ownPropertyKeys(object)) {
            if (Ops::isSymbolKey(key) == symbols) result.push_back(Ops::keyToValue(key));
        }
    } else if (symbols) {
        for (uint32_t id : object->ownSymbolKeys()) result.push_back(Value::symbol(id));
    } else {
        for (const std::string& key : object->ownStringKeys()) result.push_back(makeString(key));
    }
    return result;
}

/// Element `index` of an entry such as [key, value]
Value elementOf(VM& vm, const Value& entry, uint32_t index) {
    Object* object = entry.asObject();
    if (object->isArray() && object->hasElement(index)) return object->get(index);
    return vm.getMember(entry, std::to_string(index));
}

// ObjectDefineProperties (20.1.2.3.1)
void definePropertiesOn(Object* object, const Value& properties) {
    VM& vm = runningVM();
    Object* props = toObject(properties);
    const Value source = Value::object(props);
    std::vector<std::pair<std::string, Ops::DescriptorFields>> descriptors;
    for (std::string& key : Ops::ownPropertyKeys(props)) {
        const auto own = Ops::getOwnProperty(props, key);
        if (!own || !own->isEnumerable()) continue;
        Ops::DescriptorFields fields = Ops::toPropertyDescriptor(vm.getMember(source, key));
        descriptors.emplace_back(std::move(key), fields);
    }
    for (const auto& [key, fields] : descriptors) Ops::definePropertyOrThrow(object, key, fields);
}

Value setIntegrityLevel(const Value& target, bool freeze) {
    if (!Ops::isObject(target)) return target;
    if (!Ops::setIntegrityLevel(target.asObject(), freeze)) {
        throw JSError("TypeError", freeze ? "Cannot freeze the object" : "Cannot seal the object");
    }
    return target;
}

} // namespace

// Object.keys(obj)
Value ObjectBuiltin::keys(const FunctionCallInfo& info) {
    return enumerableOwnProperties(info.argument(0), Listing::Keys);
}

// Object.values(obj)
Value ObjectBuiltin::values(const FunctionCallInfo& info) {
    return enumerableOwnProperties(info.argument(0), Listing::Values);
}

// Object.entries(obj)
Value ObjectBuiltin::entries(const FunctionCallInfo& info) {
    return enumerableOwnProperties(info.argument(0), Listing::Entries);
}

// Object.assign(target, ...sources): getters of the source and setters of
// the target run (a module's "default" export getter copied onto its default
// function, as bundlers do)
Value ObjectBuiltin::assign(const FunctionCallInfo& info) {
    const Value target = Ops::toObject(info.argument(0));
    Object* to = target.asObject();
    VM& vm = runningVM();
    for (size_t i = 1; i < info.argumentCount(); i++) {
        if (info.argument(i).isNullOrUndefined()) continue;
        const Value source = Ops::toObject(info.argument(i));
        Object* from = source.asObject();
        for (const std::string& key : Ops::ownPropertyKeys(from)) {
            const auto own = Ops::getOwnProperty(from, key);
            if (!own || !own->isEnumerable()) continue;
            const bool plain = !own->isAccessorDescriptor() && !from->isAnyProxy();
            setOrThrow(vm, to, key, plain ? own->value : vm.getMember(source, key));
        }
    }
    return target;
}

// Object.freeze(obj), Object.seal(obj)
Value ObjectBuiltin::freeze(const FunctionCallInfo& info) { return setIntegrityLevel(info.argument(0), true); }
Value ObjectBuiltin::seal(const FunctionCallInfo& info) { return setIntegrityLevel(info.argument(0), false); }

// Object.isFrozen(obj), Object.isSealed(obj): true for primitives
Value ObjectBuiltin::isFrozen(const FunctionCallInfo& info) {
    const Value target = info.argument(0);
    return Value::boolean(!Ops::isObject(target) || Ops::testIntegrityLevel(target.asObject(), true));
}

Value ObjectBuiltin::isSealed(const FunctionCallInfo& info) {
    const Value target = info.argument(0);
    return Value::boolean(!Ops::isObject(target) || Ops::testIntegrityLevel(target.asObject(), false));
}

// Object.isExtensible(obj): a primitive is not (Vue's reactivity checks every
// object it wraps)
Value ObjectBuiltin::isExtensible(const FunctionCallInfo& info) {
    const Value target = info.argument(0);
    return Value::boolean(Ops::isObject(target) && Ops::isExtensible(target.asObject()));
}

// Object.preventExtensions(obj)
Value ObjectBuiltin::preventExtensions(const FunctionCallInfo& info) {
    const Value target = info.argument(0);
    if (Ops::isObject(target) && !Ops::preventExtensions(target.asObject())) {
        throw JSError("TypeError", "Cannot prevent extensions of the object");
    }
    return target;
}

// Object.create(proto, propertiesObject?)
Value ObjectBuiltin::create(const FunctionCallInfo& info) {
    const Value proto = info.argument(0);
    if (!Ops::isObject(proto) && !proto.isNull()) {
        throw JSError("TypeError", "Object prototype may only be an Object or null");
    }
    auto* object = new Object();
    if (proto.isNull()) object->setNullPrototype();
    else object->setPrototype(proto.asObject());
    // Obfuscated code builds objects with the second argument (an accessor
    // named `prototype`, a `value` data property) and fails in a loop without it
    if (!info.argument(1).isUndefined()) definePropertiesOn(object, info.argument(1));
    return Value::object(object);
}

// Object.getPrototypeOf(obj)
Value ObjectBuiltin::getPrototypeOf(const FunctionCallInfo& info) {
    const Value target = info.argument(0);
    requireObjectCoercible(target);
    // A primitive answers with its wrapper's prototype
    Object* proto = Ops::isObject(target) ? Ops::getPrototypeOf(target.asObject())
                                          : runningVM().primitivePrototypeOf(target);
    return proto ? Value::object(proto) : Value::null();
}

// Object.setPrototypeOf(obj, proto)
Value ObjectBuiltin::setPrototypeOf(const FunctionCallInfo& info) {
    const Value target = info.argument(0);
    const Value proto = info.argument(1);
    requireObjectCoercible(target);
    if (!Ops::isObject(proto) && !proto.isNull()) {
        throw JSError("TypeError", "Object prototype may only be an Object or null");
    }
    if (!Ops::isObject(target)) return target;
    if (!Ops::setPrototypeOf(target.asObject(), proto.isNull() ? nullptr : proto.asObject())) {
        throw JSError("TypeError", target.asObject()->isExtensible() ? "Cyclic or immutable prototype"
                                                                     : "The object is not extensible");
    }
    return target;
}

// Object.getOwnPropertyNames(obj)
Value ObjectBuiltin::getOwnPropertyNames(const FunctionCallInfo& info) {
    return arrayOf(keyValues(toObject(info.argument(0)), false));
}

// Object.getOwnPropertySymbols(obj): Lit reads it for every element class
Value ObjectBuiltin::getOwnPropertySymbols(const FunctionCallInfo& info) {
    return arrayOf(keyValues(toObject(info.argument(0)), true));
}

// Object.getOwnPropertyDescriptor(obj, prop)
Value ObjectBuiltin::getOwnPropertyDescriptor(const FunctionCallInfo& info) {
    const Value target = info.argument(0);
    requireObjectCoercible(target);
    return Ops::fromPropertyDescriptor(ownPropertyOf(target, Ops::toPropertyKey(info.argument(1))));
}

// Object.getOwnPropertyDescriptors(obj)
Value ObjectBuiltin::getOwnPropertyDescriptors(const FunctionCallInfo& info) {
    Object* object = toObject(info.argument(0));
    Object* result = Ops::newObject();
    for (const std::string& key : Ops::ownPropertyKeys(object)) {
        const auto own = Ops::getOwnProperty(object, key);
        if (own) result->set(key, Ops::fromPropertyDescriptor(own));
    }
    return Value::object(result);
}

// Object.defineProperty(obj, prop, descriptor)
Value ObjectBuiltin::defineProperty(const FunctionCallInfo& info) {
    const Value target = info.argument(0);
    if (!Ops::isObject(target)) throw JSError("TypeError", "Object.defineProperty called on non-object");
    const std::string key = Ops::toPropertyKey(info.argument(1));
    Ops::definePropertyOrThrow(target.asObject(), key, Ops::toPropertyDescriptor(info.argument(2)));
    return target;
}

// Object.defineProperties(obj, props)
Value ObjectBuiltin::defineProperties(const FunctionCallInfo& info) {
    const Value target = info.argument(0);
    if (!Ops::isObject(target)) throw JSError("TypeError", "Object.defineProperties called on non-object");
    definePropertiesOn(target.asObject(), info.argument(1));
    return target;
}

// Object.is(value1, value2)
Value ObjectBuiltin::is(const FunctionCallInfo& info) {
    return Value::boolean(Ops::sameValue(info.argument(0), info.argument(1)));
}

// Object.fromEntries(iterable)
Value ObjectBuiltin::fromEntries(const FunctionCallInfo& info) {
    requireObjectCoercible(info.argument(0));
    VM& vm = runningVM();
    Object* result = Ops::newObject();
    vm.forOf(info.argument(0), [&](const Value& entry) {
        if (!Ops::isObject(entry)) {
            throw JSError("TypeError", "Iterator value " + (entry.isSymbol() ? std::string("Symbol()") : entry.toString()) +
                                           " is not an entry object");
        }
        const Value key = elementOf(vm, entry, 0);
        const Value value = elementOf(vm, entry, 1);
        Ops::createDataProperty(result, Ops::toPropertyKey(key), value);
        return true;
    });
    return Value::object(result);
}

// Object.hasOwn(obj, prop)
Value ObjectBuiltin::hasOwn(const FunctionCallInfo& info) {
    const Value target = info.argument(0);
    requireObjectCoercible(target);
    return Value::boolean(ownPropertyOf(target, Ops::toPropertyKey(info.argument(1))).has_value());
}

// Object.groupBy(items, callback)
Value ObjectBuiltin::groupBy(const FunctionCallInfo& info) {
    requireObjectCoercible(info.argument(0));
    const Value callback = info.argument(1);
    if (!Ops::isCallable(callback)) throw JSError("TypeError", "The callback of Object.groupBy is not a function");
    VM& vm = runningVM();
    auto* fn = static_cast<Function*>(callback.asObject());
    auto* result = new Object();
    std::unordered_map<std::string, Array*> groups;
    double index = 0;
    vm.forOf(info.argument(0), [&](const Value& item) {
        const std::string key =
            Ops::toPropertyKey(vm.executeCallback(fn, Value::undefined(), {item, Value::number(index++)}));
        Array*& group = groups[key];
        if (!group) {
            group = new Array();
            result->set(key, Value::object(group));
        }
        group->push(item);
        return true;
    });
    return Value::object(result);
}

// Object.prototype.hasOwnProperty(prop)
Value ObjectBuiltin::hasOwnProperty(const FunctionCallInfo& info) {
    const std::string key = Ops::toPropertyKey(info.argument(0));
    return Value::boolean(ownPropertyOf(info.thisValue(), key).has_value());
}

// Object.prototype.isPrototypeOf(obj)
Value ObjectBuiltin::isPrototypeOf(const FunctionCallInfo& info) {
    const Value value = info.argument(0);
    if (!Ops::isObject(value)) return Value::boolean(false);
    const Value self = info.thisValue();
    requireObjectCoercible(self);
    if (!Ops::isObject(self)) return Value::boolean(false);
    for (Object* o = Ops::getPrototypeOf(value.asObject()); o; o = Ops::getPrototypeOf(o)) {
        if (o == self.asObject()) return Value::boolean(true);
    }
    return Value::boolean(false);
}

// Object.prototype.propertyIsEnumerable(prop)
Value ObjectBuiltin::propertyIsEnumerable(const FunctionCallInfo& info) {
    const std::string key = Ops::toPropertyKey(info.argument(0));
    const auto own = ownPropertyOf(info.thisValue(), key);
    return Value::boolean(own && own->isEnumerable());
}

// Object.prototype.toString()
Value ObjectBuiltin::toString(const FunctionCallInfo& info) {
    const Value self = info.thisValue();
    if (self.isUndefined()) return makeString("[object Undefined]");
    if (self.isNull()) return makeString("[object Null]");

    const char* tag = "Object";
    if (!Ops::isObject(self)) {
        if (self.isString()) tag = "String";
        else if (self.isNumber()) tag = "Number";
        else if (self.isBoolean()) tag = "Boolean";
    } else if (Ops::isArray(self)) {
        tag = "Array";
    } else {
        Object* object = self.asObject();
        if (object->isArguments()) tag = "Arguments";
        switch (object->objectType()) {
            case Runtime::ObjectType::Function:
            case Runtime::ObjectType::BoundFunction: tag = "Function"; break;
            case Runtime::ObjectType::Arguments: tag = "Arguments"; break;
            case Runtime::ObjectType::Date: tag = "Date"; break;
            case Runtime::ObjectType::RegExp: tag = "RegExp"; break;
            case Runtime::ObjectType::Error: tag = "Error"; break;
            case Runtime::ObjectType::String: tag = "String"; break;
            case Runtime::ObjectType::Proxy: break;
            default:
                if (dynamic_cast<NumberObject*>(object)) tag = "Number";
                else if (dynamic_cast<BooleanObject*>(object)) tag = "Boolean";
                else if (dynamic_cast<DateObject*>(object)) tag = "Date";
                break;
        }
    }

    // Symbol.toStringTag names the other kinds (Map, Promise, ...)
    static const std::string toStringTag = Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::ToStringTag);
    const Value custom = runningVM().getMember(self, toStringTag);
    return makeString("[object " + (custom.isString() ? custom.toString() : std::string(tag)) + "]");
}

// Object.prototype.toLocaleString(): this.toString()
Value ObjectBuiltin::toLocaleString(const FunctionCallInfo& info) {
    VM& vm = runningVM();
    const Value method = vm.getMember(info.thisValue(), "toString");
    if (!Ops::isCallable(method)) throw JSError("TypeError", "toString is not a function");
    return vm.executeCallback(static_cast<Function*>(method.asObject()), info.thisValue(), {});
}

// Object.prototype.valueOf()
Value ObjectBuiltin::valueOf(const FunctionCallInfo& info) {
    return Ops::toObject(info.thisValue());
}

namespace {

// Object.prototype.__proto__ (B.2.2.1)
Value getProto(const FunctionCallInfo& info) {
    const Value self = info.thisValue();
    requireObjectCoercible(self);
    Object* proto = Ops::isObject(self) ? Ops::getPrototypeOf(self.asObject()) : runningVM().primitivePrototypeOf(self);
    return proto ? Value::object(proto) : Value::null();
}

Value setProto(const FunctionCallInfo& info) {
    const Value self = info.thisValue();
    const Value proto = info.argument(0);
    requireObjectCoercible(self);
    if (!Ops::isObject(self) || !(Ops::isObject(proto) || proto.isNull())) return Value::undefined();
    if (!Ops::setPrototypeOf(self.asObject(), proto.isNull() ? nullptr : proto.asObject())) {
        throw JSError("TypeError", "Cannot set the prototype: it is cyclic, or the object is not extensible");
    }
    return Value::undefined();
}

// __defineGetter__, __defineSetter__ (B.2.2.2, B.2.2.3)
Value defineAccessor(const FunctionCallInfo& info, bool getter) {
    Object* object = toObject(info.thisValue());
    if (!Ops::isCallable(info.argument(1))) {
        throw JSError("TypeError", std::string("Object.prototype.") + (getter ? "__defineGetter__" : "__defineSetter__") +
                                       ": the second argument is not a function");
    }
    Ops::DescriptorFields fields;
    (getter ? fields.getter : fields.setter) = info.argument(1);
    (getter ? fields.hasGet : fields.hasSet) = true;
    fields.hasEnumerable = fields.enumerable = true;
    fields.hasConfigurable = fields.configurable = true;
    Ops::definePropertyOrThrow(object, Ops::toPropertyKey(info.argument(0)), fields);
    return Value::undefined();
}

// __lookupGetter__, __lookupSetter__ (B.2.2.4, B.2.2.5)
Value lookupAccessor(const FunctionCallInfo& info, bool getter) {
    Object* object = toObject(info.thisValue());
    const std::string key = Ops::toPropertyKey(info.argument(0));
    for (Object* o = object; o; o = Ops::getPrototypeOf(o)) {
        const auto own = Ops::getOwnProperty(o, key);
        if (!own) continue;
        if (!own->isAccessorDescriptor()) return Value::undefined();
        return getter ? own->getter : own->setter;
    }
    return Value::undefined();
}

} // namespace

// Create Object constructor
Object* ObjectBuiltin::createObjectConstructor(Runtime::Context*) {
    auto* constructor = new Object();
    const auto method = [constructor](const char* name, Runtime::BuiltinFn fn, size_t arity) {
        defineMethod(constructor, name, std::move(fn), arity);
    };
    method("assign", assign, 2);
    method("getOwnPropertyDescriptor", getOwnPropertyDescriptor, 2);
    method("getOwnPropertyDescriptors", getOwnPropertyDescriptors, 1);
    method("getOwnPropertyNames", getOwnPropertyNames, 1);
    method("getOwnPropertySymbols", getOwnPropertySymbols, 1);
    method("hasOwn", hasOwn, 2);
    method("is", is, 2);
    method("preventExtensions", preventExtensions, 1);
    method("seal", seal, 1);
    method("create", create, 2);
    method("defineProperties", defineProperties, 2);
    method("defineProperty", defineProperty, 3);
    method("freeze", freeze, 1);
    method("getPrototypeOf", getPrototypeOf, 1);
    method("setPrototypeOf", setPrototypeOf, 2);
    method("isExtensible", isExtensible, 1);
    method("isFrozen", isFrozen, 1);
    method("isSealed", isSealed, 1);
    method("keys", keys, 1);
    method("entries", entries, 1);
    method("fromEntries", fromEntries, 1);
    method("values", values, 1);
    method("groupBy", groupBy, 2);
    return constructor;
}

// Create Object prototype
Object* ObjectBuiltin::createObjectPrototype(Runtime::Context*) {
    auto* prototype = new Object();
    defineMethod(prototype, "__defineGetter__", [](const FunctionCallInfo& info) { return defineAccessor(info, true); }, 2);
    defineMethod(prototype, "__defineSetter__", [](const FunctionCallInfo& info) { return defineAccessor(info, false); }, 2);
    defineMethod(prototype, "hasOwnProperty", hasOwnProperty, 1);
    defineMethod(prototype, "__lookupGetter__", [](const FunctionCallInfo& info) { return lookupAccessor(info, true); }, 1);
    defineMethod(prototype, "__lookupSetter__", [](const FunctionCallInfo& info) { return lookupAccessor(info, false); }, 1);
    defineMethod(prototype, "isPrototypeOf", isPrototypeOf, 1);
    defineMethod(prototype, "propertyIsEnumerable", propertyIsEnumerable, 1);
    defineMethod(prototype, "toString", toString, 0);
    defineMethod(prototype, "valueOf", valueOf, 0);
    defineMethod(prototype, "toLocaleString", toLocaleString, 0);

    PropertyDescriptor proto;
    auto* getter = new Function("get __proto__", getProto, 0);
    auto* setter = new Function("set __proto__", setProto, 1);
    getter->setMethod();
    setter->setMethod();
    proto.getter = Value::object(getter);
    proto.setter = Value::object(setter);
    proto.attributes = Runtime::PropertyAttribute::Configurable;
    prototype->defineProperty("__proto__", proto);
    return prototype;
}

} // namespace Zepra::Builtins
