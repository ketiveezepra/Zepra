// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file proxy.cpp
 * @brief JavaScript Proxy and Reflect implementation
 */

#include "runtime/objects/proxy.hpp"
#include <stdexcept>
#include <memory>
#include "runtime/objects/object.hpp"
#include "runtime/execution/vm.hpp"
#include <algorithm>
#include "runtime/objects/function.hpp"
#include "runtime/execution/js_error.hpp"
#include "utils/native_stack.hpp"
#include <unordered_set>

namespace Zepra::Runtime {

// =============================================================================
// Proxy Implementation
// =============================================================================

Proxy::Proxy(Object* target, Object* handler)
    : Object(ObjectType::Proxy)
    , target_(target)
    , handler_(handler) {}

Function* Proxy::trap(const std::string& name) const {
    if (redirects_) return nullptr;
    if (revoked_ || !handler_) {
        throw std::runtime_error(std::string("Cannot perform '") + name + "' on a proxy that has been revoked");
    }
    VM* vm = VM::current();
    Value fn = vm ? vm->getMember(Value::object(handler_), name) : handler_->get(name);
    if (fn.isUndefined() || fn.isNull()) return nullptr;
    if (!fn.isObject() || !fn.asObject()->isFunction()) {
        throw std::runtime_error(std::string("proxy trap '") + name + "' is not a function");
    }
    return static_cast<Function*>(fn.asObject());
}

Value Proxy::callTrap(Function* fn, std::vector<Value> args) const {
    VM* vm = VM::current();
    if (!vm) return Value::undefined();
    return vm->executeCallback(fn, Value::object(handler_), args);
}

[[noreturn]] static void throwInvariant(const char* trap, const std::string& key, const char* problem) {
    throw JSError("TypeError", std::string("'") + trap + "' on proxy: trap result for property '" +
                                   (Ops::isSymbolKey(key) ? "Symbol()" : key) + "' " + problem);
}

[[noreturn]] static void throwInvariant(const char* trap, const char* problem) {
    throw JSError("TypeError", std::string("'") + trap + "' on proxy: " + problem);
}

[[noreturn]] static void throwTooDeep() {
    throw JSError("RangeError", "Maximum call stack size exceeded");
}

// A target may inherit from its own proxy: get, set and has then go round for
// ever, and use no stack where the compiler makes the last call a jump. So
// they are counted too.
class NestedOperation {
public:
    NestedOperation() {
        if (depth_ >= kDeepest) throwTooDeep();
        ++depth_;
    }
    ~NestedOperation() { --depth_; }

private:
    static constexpr uint32_t kDeepest = 100000;
    static inline thread_local uint32_t depth_ = 0;
};

// "0", "17": a key the destination of a redirecting proxy may answer by index alone
static bool isIndexKey(const std::string& key, uint32_t& index) {
    if (key.empty() || key.size() > 9 || key[0] < '0' || key[0] > '9' || (key[0] == '0' && key.size() > 1)) return false;
    index = 0;
    for (char c : key) {
        if (c < '0' || c > '9') return false;
        index = index * 10 + static_cast<uint32_t>(c - '0');
    }
    return true;
}

// The target, read before a trap runs: a trap may revoke its own proxy.
// Every operation starts here, and one without a trap goes on to a target
// that may be, or inherit from, another proxy (or this one)
Object* Proxy::liveTarget(const char* operation) const {
    if (Utils::nativeStackLow()) throwTooDeep();
    if (redirects_) return destination();
    if (revoked_ || !target_) {
        throw JSError("TypeError", std::string("Cannot perform '") + operation + "' on a proxy that has been revoked");
    }
    return target_;
}

Proxy* Proxy::from(Object* object) {
    if (object->isCallableProxy()) return static_cast<CallableProxy*>(object)->inner();
    return dynamic_cast<Proxy*>(object);
}

Value Proxy::getThrough(Object* object, const std::string& key, const Value& receiver) {
    Proxy* proxy = from(object);
    return proxy ? proxy->getFor(key, receiver) : object->get(key);
}

bool Proxy::setThrough(Object* object, const std::string& key, const Value& value, const Value& receiver) {
    Proxy* proxy = from(object);
    return proxy ? proxy->setFor(key, value, receiver) : object->set(key, value);
}

Value Proxy::getFor(const std::string& key, const Value& receiver) const {
    // A class's private names are not properties: a proxy has none
    if (key.compare(0, 10, "@@private:") == 0) {
        if (Object::has(key)) return Object::get(key);
        throw JSError("TypeError", "Cannot read private member from an object whose class did not declare it");
    }
    const NestedOperation nested;
    Object* target = liveTarget("get");
    Function* fn = trap("get");
    if (!fn) {
        uint32_t index;
        if (redirects_ && !target->isAnyProxy() && isIndexKey(key, index) && target->has(index)) return target->get(index);
        VM* vm = VM::current();
        if (!vm) return target->get(key);
        // A getter found on the target runs on the receiver
        return vm->getMember(Value::object(target), key, receiver);
    }
    Value result = callTrap(fn, {Value::object(target), Ops::keyToValue(key), receiver});
    const auto own = Ops::getOwnProperty(target, key);
    if (own && !own->isConfigurable()) {
        if (own->isAccessorDescriptor()) {
            if (own->getter.isUndefined() && !result.isUndefined()) {
                throwInvariant("get", key, "must be undefined: the target's accessor has no getter");
            }
        } else if (!own->isWritable() && !Ops::sameValue(result, own->value)) {
            throwInvariant("get", key, "differs from the target's read-only, non-configurable value");
        }
    }
    return result;
}

bool Proxy::setFor(const std::string& key, const Value& value, const Value& receiver) {
    if (key.compare(0, 10, "@@private:") == 0) return Object::set(key, value);
    const NestedOperation nested;
    Object* target = liveTarget("set");
    Function* fn = trap("set");
    if (!fn) {
        if (VM* vm = VM::current()) return vm->setMember(target, key, value, receiver);
        return target->set(key, value);
    }
    if (!callTrap(fn, {Value::object(target), Ops::keyToValue(key), value, receiver}).toBoolean()) return false;
    const auto own = Ops::getOwnProperty(target, key);
    if (own && !own->isConfigurable()) {
        if (own->isAccessorDescriptor()) {
            if (own->setter.isUndefined()) throwInvariant("set", key, "is true, but the target's accessor has no setter");
        } else if (!own->isWritable() && !Ops::sameValue(value, own->value)) {
            throwInvariant("set", key, "is true, but the target's property is read-only with another value");
        }
    }
    return true;
}

bool Proxy::has(const std::string& key) const {
    if (key.compare(0, 10, "@@private:") == 0) return Object::has(key);
    const NestedOperation nested;
    Object* target = liveTarget("has");
    Function* fn = trap("has");
    if (!fn) {
        uint32_t index;
        if (redirects_ && !target->isAnyProxy() && isIndexKey(key, index) && target->has(index)) return true;
        return Ops::hasProperty(target, key);
    }
    if (callTrap(fn, {Value::object(target), Ops::keyToValue(key)}).toBoolean()) return true;
    if (const auto own = Ops::getOwnProperty(target, key)) {
        if (!own->isConfigurable()) throwInvariant("has", key, "is false, but the target has it as non-configurable");
        if (!Ops::isExtensible(target)) throwInvariant("has", key, "is false, but the non-extensible target has it");
    }
    return false;
}

bool Proxy::deleteProperty(const std::string& key) {
    Object* target = liveTarget("deleteProperty");
    Function* fn = trap("deleteProperty");
    if (!fn) return target->deleteProperty(key);
    if (!callTrap(fn, {Value::object(target), Ops::keyToValue(key)}).toBoolean()) return false;
    if (const auto own = Ops::getOwnProperty(target, key)) {
        if (!own->isConfigurable()) {
            throwInvariant("deleteProperty", key, "is true, but the target's property is non-configurable");
        }
        if (!Ops::isExtensible(target)) {
            throwInvariant("deleteProperty", key, "is true, but the non-extensible target still has it");
        }
    }
    return true;
}

std::optional<PropertyDescriptor> Proxy::getOwn(const std::string& key) const {
    static constexpr const char* kTrap = "getOwnPropertyDescriptor";
    Object* target = liveTarget(kTrap);
    Function* fn = trap(kTrap);
    if (!fn) return Ops::getOwnProperty(target, key);
    const Value answer = callTrap(fn, {Value::object(target), Ops::keyToValue(key)});
    if (!Ops::isObject(answer) && !answer.isUndefined()) throwInvariant(kTrap, key, "is neither an object nor undefined");
    const auto own = Ops::getOwnProperty(target, key);
    if (answer.isUndefined()) {
        if (!own) return std::nullopt;
        if (!own->isConfigurable()) throwInvariant(kTrap, key, "is undefined, but the target has it as non-configurable");
        if (!Ops::isExtensible(target)) throwInvariant(kTrap, key, "is undefined, but the non-extensible target has it");
        return std::nullopt;
    }
    const bool extensible = Ops::isExtensible(target);
    const PropertyDescriptor result = Ops::complete(Ops::toPropertyDescriptor(answer));
    if (!Ops::isCompatible(extensible, Ops::DescriptorFields::of(result), own)) {
        throwInvariant(kTrap, key, "is incompatible with the target's property");
    }
    if (!result.isConfigurable()) {
        if (!own || own->isConfigurable()) {
            throwInvariant(kTrap, key, "is non-configurable, but the target has no such property");
        }
        if (!result.isAccessorDescriptor() && !result.isWritable() && own->isWritable()) {
            throwInvariant(kTrap, key, "is read-only, but the target's property is writable");
        }
    }
    return result;
}

bool Proxy::defineOwn(const std::string& key, const Ops::DescriptorFields& fields) {
    static constexpr const char* kTrap = "defineProperty";
    Object* target = liveTarget(kTrap);
    Function* fn = trap(kTrap);
    if (!fn) return Ops::defineOwnProperty(target, key, fields);
    // FromPropertyDescriptor with the fields that are present
    Object* attributes = Ops::newObject();
    if (fields.hasValue) attributes->set("value", fields.value);
    if (fields.hasWritable) attributes->set("writable", Value::boolean(fields.writable));
    if (fields.hasGet) attributes->set("get", fields.getter);
    if (fields.hasSet) attributes->set("set", fields.setter);
    if (fields.hasEnumerable) attributes->set("enumerable", Value::boolean(fields.enumerable));
    if (fields.hasConfigurable) attributes->set("configurable", Value::boolean(fields.configurable));
    if (!callTrap(fn, {Value::object(target), Ops::keyToValue(key), Value::object(attributes)}).toBoolean()) return false;

    const auto own = Ops::getOwnProperty(target, key);
    const bool extensible = Ops::isExtensible(target);
    const bool locks = fields.hasConfigurable && !fields.configurable;
    if (!own) {
        if (!extensible) throwInvariant(kTrap, key, "is true, but the target is not extensible");
        if (locks) throwInvariant(kTrap, key, "is true for a non-configurable property the target does not have");
        return true;
    }
    if (!Ops::isCompatible(extensible, fields, own)) {
        throwInvariant(kTrap, key, "is true, but incompatible with the target's property");
    }
    if (locks && own->isConfigurable()) {
        throwInvariant(kTrap, key, "is true for a non-configurable property that is configurable on the target");
    }
    if (!own->isAccessorDescriptor() && !own->isConfigurable() && own->isWritable() &&
        fields.hasWritable && !fields.writable) {
        throwInvariant(kTrap, key, "is true for a read-only property that is writable on the target");
    }
    return true;
}

std::vector<std::string> Proxy::ownKeys() const {
    static constexpr const char* kTrap = "ownKeys";
    Object* target = liveTarget(kTrap);
    Function* fn = trap(kTrap);
    if (!fn) return Ops::ownPropertyKeys(target);
    std::vector<std::string> keys;
    std::unordered_set<std::string> seen;
    for (const Value& key : Ops::listFromArrayLike(callTrap(fn, {Value::object(target)}))) {
        if (!key.isString() && !key.isSymbol()) throwInvariant(kTrap, "the trap returned a key that is no string or symbol");
        keys.push_back(Ops::toPropertyKey(key));
        if (!seen.insert(keys.back()).second) throwInvariant(kTrap, "the trap returned duplicate entries");
    }
    const bool extensible = Ops::isExtensible(target);
    std::vector<std::string> configurable, locked;
    for (std::string& key : Ops::ownPropertyKeys(target)) {
        const auto own = Ops::getOwnProperty(target, key);
        (own && !own->isConfigurable() ? locked : configurable).push_back(std::move(key));
    }
    if (extensible && locked.empty()) return keys;
    for (const std::string& key : locked) {
        if (!seen.erase(key)) throwInvariant(kTrap, key, "does not include the target's non-configurable key");
    }
    if (extensible) return keys;
    for (const std::string& key : configurable) {
        if (!seen.erase(key)) throwInvariant(kTrap, key, "does not include a key of the non-extensible target");
    }
    if (!seen.empty()) throwInvariant(kTrap, "the trap returned extra keys, but the target is not extensible");
    return keys;
}

std::vector<uint32_t> Proxy::symbolKeys(bool enumerableOnly) const {
    std::vector<uint32_t> symbols;
    for (const std::string& key : ownKeys()) {
        if (!Ops::isSymbolKey(key)) continue;
        if (enumerableOnly) {
            const auto own = getOwn(key);
            if (!own || !own->isEnumerable()) continue;
        }
        symbols.push_back(Ops::keyToValue(key).asSymbol());
    }
    return symbols;
}

bool Proxy::exoticOwnKeys(std::vector<std::string>& out, bool enumerableOnly) const {
    for (std::string& key : ownKeys()) {
        if (Ops::isSymbolKey(key)) continue;
        if (enumerableOnly) {
            const auto own = getOwn(key);
            if (!own || !own->isEnumerable()) continue;
        }
        out.push_back(std::move(key));
    }
    return true;
}

Object* Proxy::getPrototype() const {
    static constexpr const char* kTrap = "getPrototypeOf";
    Object* target = liveTarget(kTrap);
    Function* fn = trap(kTrap);
    if (!fn) return Ops::getPrototypeOf(target);
    const Value answer = callTrap(fn, {Value::object(target)});
    if (!Ops::isObject(answer) && !answer.isNull()) throwInvariant(kTrap, "the trap returned neither an object nor null");
    Object* prototype = answer.isNull() ? nullptr : answer.asObject();
    if (!Ops::isExtensible(target) && Ops::getPrototypeOf(target) != prototype) {
        throwInvariant(kTrap, "the non-extensible target has another prototype");
    }
    return prototype;
}

bool Proxy::setPrototypeThrough(Object* prototype) {
    static constexpr const char* kTrap = "setPrototypeOf";
    Object* target = liveTarget(kTrap);
    Function* fn = trap(kTrap);
    if (redirects_) return Ops::getPrototypeOf(target) == prototype;   // SetImmutablePrototype (10.4.7.2)
    if (!fn) return Ops::setPrototypeOf(target, prototype);
    const Value value = prototype ? Value::object(prototype) : Value::null();
    if (!callTrap(fn, {Value::object(target), value}).toBoolean()) return false;
    if (!Ops::isExtensible(target) && Ops::getPrototypeOf(target) != prototype) {
        throwInvariant(kTrap, "the trap returned true, but the non-extensible target has another prototype");
    }
    return true;
}

bool Proxy::isExtensibleThrough() const {
    if (redirects_) return true;
    static constexpr const char* kTrap = "isExtensible";
    Object* target = liveTarget(kTrap);
    Function* fn = trap(kTrap);
    if (!fn) return Ops::isExtensible(target);
    const bool answer = callTrap(fn, {Value::object(target)}).toBoolean();
    if (answer != Ops::isExtensible(target)) throwInvariant(kTrap, "the trap result differs from the target's");
    return answer;
}

bool Proxy::preventExtensionsThrough() {
    if (redirects_) return false;
    static constexpr const char* kTrap = "preventExtensions";
    Object* target = liveTarget(kTrap);
    Function* fn = trap(kTrap);
    if (!fn) return Ops::preventExtensions(target);
    if (!callTrap(fn, {Value::object(target)}).toBoolean()) return false;
    if (Ops::isExtensible(target)) throwInvariant(kTrap, "the trap returned true, but the target is extensible");
    return true;
}

Value Proxy::applyThrough(const Value& thisValue, const std::vector<Value>& args) const {
    Object* target = liveTarget("apply");
    Function* fn = trap("apply");
    if (fn) return callTrap(fn, {Value::object(target), thisValue, Value::object(new Array(args))});
    VM* vm = VM::current();
    return vm ? vm->executeCallback(static_cast<Function*>(target), thisValue, args) : Value::undefined();
}

Value Proxy::constructThrough(const std::vector<Value>& args, Object* newTarget) const {
    Object* target = liveTarget("construct");
    Function* fn = trap("construct");
    if (!fn) {
        VM* vm = VM::current();
        return vm ? vm->construct(static_cast<Function*>(target), args, newTarget) : Value::undefined();
    }
    Value result = callTrap(fn, {Value::object(target), Value::object(new Array(args)), Value::object(newTarget)});
    if (!Ops::isObject(result)) throwInvariant("construct", "the trap must return an object");
    return result;
}

// A function target gets a function, whose calls and constructions the VM
// sends to the apply and construct traps of the inner proxy
Object* Proxy::create(Object* target, Object* handler) {
    if (!target->isFunction()) return new Proxy(target, handler);
    auto* targetFn = static_cast<Function*>(target);
    auto* inner = new Proxy(target, handler);
    auto* wrapper = new CallableProxy(targetFn->name(), [inner](const FunctionCallInfo& info) -> Value {
        return inner->applyThrough(info.thisValue(), info.arguments());
    }, targetFn->arity(), inner);
    if (!targetFn->isConstructor()) wrapper->setMethod();
    wrapper->setPrototype(target->prototype());
    return wrapper;
}

CallableProxy::CallableProxy(std::string name, BuiltinFn call, size_t arity, Proxy* inner)
    : Function(std::move(name), std::move(call), arity), inner_(inner) {
    callableProxy_ = true;
    // Kept alive with the wrapper
    setInternalSlot("ProxyInner", Value::object(inner));
}

std::pair<Object*, std::function<void()>> Proxy::createRevocable(Object* target, Object* handler) {
    Object* proxy = create(target, handler);
    auto* plain = dynamic_cast<Proxy*>(proxy);
    if (auto* callable = dynamic_cast<CallableProxy*>(proxy)) plain = callable->inner();
    return {proxy, [plain]() { if (plain) plain->revoke(); }};
}

// =============================================================================
// Reflect Implementation
// =============================================================================

Value Reflect::get(Object* target, const std::string& key, Object*) {
    return target ? target->get(key) : Value::undefined();
}

bool Reflect::set(Object* target, const std::string& key, Value value, Object*) {
    if (target) {
        target->set(key, value);
        return true;
    }
    return false;
}

bool Reflect::has(Object* target, const std::string& key) {
    return target && !target->get(key).isUndefined();
}

bool Reflect::deleteProperty(Object* target, const std::string& key) {
    if (!target) return false;
    // Delete the property from the object
    // Returns true if deletion was successful or property didn't exist
    return target->deleteProperty(key);
}

std::vector<std::string> Reflect::ownKeys(Object* target) {
    return target ? target->keys() : std::vector<std::string>{};
}

Value Reflect::apply(Object* target, Value thisArg, const std::vector<Value>& args) {
    Function* fn = dynamic_cast<Function*>(target);
    if (!fn) return Value::undefined();
    
    // Call the function with the provided thisArg and arguments
    return fn->call(nullptr, thisArg, args);
}

Value Reflect::construct(Object* target, const std::vector<Value>& args) {
    Function* fn = dynamic_cast<Function*>(target);
    if (!fn) return Value::undefined();
    
    // Construct the object using the function as constructor
    return fn->construct(nullptr, args);
}

Value Reflect::getOwnPropertyDescriptor(Object* target, const std::string& key) {
    if (!target) return Value::undefined();
    
    auto desc = target->getOwnPropertyDescriptor(key);
    if (!desc) return Value::undefined();
    
    Object* result = new Object();
    result->set("value", desc->value);
    result->set("writable", Value::boolean(desc->isWritable()));
    result->set("enumerable", Value::boolean(desc->isEnumerable()));
    result->set("configurable", Value::boolean(desc->isConfigurable()));
    
    if (!desc->getter.isUndefined()) {
        result->set("get", desc->getter);
    }
    if (!desc->setter.isUndefined()) {
        result->set("set", desc->setter);
    }
    
    return Value::object(result);
}

bool Reflect::defineProperty(Object* target, const std::string& key, Object* descriptor) {
    if (!target || !descriptor) return false;
    
    PropertyDescriptor desc;
    Value val = descriptor->get("value");
    if (!val.isUndefined()) desc.value = val;
    
    Value writable = descriptor->get("writable");
    Value enumerable = descriptor->get("enumerable");
    Value configurable = descriptor->get("configurable");
    
    PropertyAttribute attrs = PropertyAttribute::None;
    if (writable.isUndefined() || writable.toBoolean()) attrs = attrs | PropertyAttribute::Writable;
    if (enumerable.isUndefined() || enumerable.toBoolean()) attrs = attrs | PropertyAttribute::Enumerable;
    if (configurable.isUndefined() || configurable.toBoolean()) attrs = attrs | PropertyAttribute::Configurable;
    desc.attributes = attrs;
    
    desc.getter = descriptor->get("get");
    desc.setter = descriptor->get("set");
    
    return target->defineProperty(key, desc);
}

Object* Reflect::getPrototypeOf(Object* target) {
    return target ? target->prototype() : nullptr;
}

bool Reflect::setPrototypeOf(Object* target, Object* proto) {
    if (target) {
        target->setPrototype(proto);
        return true;
    }
    return false;
}

bool Reflect::isExtensible(Object*) {
    return true; // Default
}

bool Reflect::preventExtensions(Object* target) {
    if (!target) return false;
    target->preventExtensions();
    return true;
}

// =============================================================================
// ReflectBuiltin Implementation
// =============================================================================

Value ReflectBuiltin::get(Context*, const std::vector<Value>& args) {
    if (args.size() < 2 || !args[0].isObject() || !args[1].isString()) {
        return Value::undefined();
    }
    
    std::string key = static_cast<String*>(args[1].asObject())->value();
    return Reflect::get(args[0].asObject(), key);
}

Value ReflectBuiltin::set(Context*, const std::vector<Value>& args) {
    if (args.size() < 3 || !args[0].isObject() || !args[1].isString()) {
        return Value::boolean(false);
    }
    
    std::string key = static_cast<String*>(args[1].asObject())->value();
    return Value::boolean(Reflect::set(args[0].asObject(), key, args[2]));
}

Value ReflectBuiltin::has(Context*, const std::vector<Value>& args) {
    if (args.size() < 2 || !args[0].isObject() || !args[1].isString()) {
        return Value::boolean(false);
    }
    
    std::string key = static_cast<String*>(args[1].asObject())->value();
    return Value::boolean(Reflect::has(args[0].asObject(), key));
}

Value ReflectBuiltin::deleteProperty(Context*, const std::vector<Value>& args) {
    if (args.size() < 2 || !args[0].isObject() || !args[1].isString()) {
        return Value::boolean(false);
    }
    
    std::string key = static_cast<String*>(args[1].asObject())->value();
    return Value::boolean(Reflect::deleteProperty(args[0].asObject(), key));
}

Value ReflectBuiltin::ownKeys(Context*, const std::vector<Value>& args) {
    if (args.empty() || !args[0].isObject()) {
        return Value::undefined();
    }
    
    std::vector<std::string> keys = Reflect::ownKeys(args[0].asObject());
    Array* result = new Array();
    for (const auto& key : keys) {
        result->push(Value::string(new String(key)));
    }
    return Value::object(result);
}

Value ReflectBuiltin::apply(Context*, const std::vector<Value>& args) {
    if (args.size() < 3 || !args[0].isObject()) {
        return Value::undefined();
    }
    
    std::vector<Value> fnArgs;
    if (args[2].isObject()) {
        Array* argsArray = dynamic_cast<Array*>(args[2].asObject());
        if (argsArray) {
            size_t len = argsArray->length();
            for (size_t i = 0; i < len; i++) {
                fnArgs.push_back(argsArray->get(i));
            }
        }
    }
    return Reflect::apply(args[0].asObject(), args[1], fnArgs);
}

Value ReflectBuiltin::construct(Context*, const std::vector<Value>& args) {
    if (args.size() < 2 || !args[0].isObject()) {
        return Value::undefined();
    }
    
    std::vector<Value> ctorArgs;
    if (args[1].isObject()) {
        Array* argsArray = dynamic_cast<Array*>(args[1].asObject());
        if (argsArray) {
            size_t len = argsArray->length();
            for (size_t i = 0; i < len; i++) {
                ctorArgs.push_back(argsArray->get(i));
            }
        }
    }
    return Reflect::construct(args[0].asObject(), ctorArgs);
}

} // namespace Zepra::Runtime
