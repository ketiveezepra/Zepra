// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file object_operations.cpp
 * @brief The essential internal methods of any object (ECMA-262 6.1.7.2)
 */

#include "runtime/objects/object_operations.hpp"
#include "builtins/bigint.hpp"
#include "builtins/boolean.hpp"
#include "builtins/number.hpp"
#include "builtins/symbol.hpp"
#include "builtins/typed_array.hpp"
#include "runtime/execution/js_error.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/number_conversion.hpp"
#include "runtime/objects/proxy.hpp"
#include "runtime/objects/well_known_symbols.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <typeinfo>

namespace Zepra::Runtime::Ops {

namespace {

VM& runningVM() {
    VM* vm = VM::current();
    if (!vm) throw std::runtime_error("No script is running");
    return *vm;
}

/// The script proxy behind the object, or null
Proxy* proxyOf(Object* object) { return object->isAnyProxy() ? Proxy::from(object) : nullptr; }

/// An object literal or the like: all that it has or inherits is stored
bool isPlain(const Object* object) {
    if (typeid(*object) != typeid(Object)) return false;
    const Object* prototype = object->prototype();
    return !prototype || (typeid(*prototype) == typeid(Object) && !prototype->prototype());
}

double toNumber(const Value& value) {
    const Value primitive = isObject(value) ? runningVM().toPrimitiveValue(value, false) : value;
    if (isObject(primitive)) throw JSError("TypeError", "Cannot convert object to primitive value");
    if (primitive.isSymbol()) throw JSError("TypeError", "Cannot convert a Symbol value to a number");
    if (primitive.isBigInt()) throw JSError("TypeError", "Cannot convert a BigInt value to a number");
    return primitive.toNumber();
}

uint32_t toUint32(double number) {
    if (!std::isfinite(number)) return 0;
    double modulo = std::fmod(std::trunc(number), 4294967296.0);
    if (modulo < 0) modulo += 4294967296.0;
    return static_cast<uint32_t>(modulo);
}

// ArraySetLength (10.4.2.4)
bool defineArrayLength(Object* array, const DescriptorFields& fields) {
    uint32_t length = 0;
    if (fields.hasValue) {
        length = toUint32(toNumber(fields.value));
        if (static_cast<double>(length) != toNumber(fields.value)) {
            throw JSError("RangeError", "Invalid array length");
        }
    }
    if (!isCompatible(true, fields, array->describeOwnProperty("length"))) return false;
    bool complete = true;
    if (fields.hasValue) {
        // The storage is dense: a length far beyond the elements would allocate them
        if (length > array->length() + (size_t(1) << 20)) throw JSError("RangeError", "Array length too large");
        array->setLength(length);
        complete = array->length() == length;
    }
    if (fields.hasWritable && !fields.writable) array->setLengthReadOnly();
    return complete;
}

} // namespace

bool isNumericKey(const std::string& key, double& number) {
    if (key.empty() || !((key[0] >= '0' && key[0] <= '9') || key[0] == '-' || key[0] == 'I' || key[0] == 'N')) {
        return false;
    }
    if (key == "-0") {
        number = -0.0;
        return true;
    }
    number = Value::string(new String(key)).toNumber();
    return Value::number(number).toString() == key;
}

// =============================================================================
// Conversions
// =============================================================================

DescriptorFields DescriptorFields::data(const Value& value) {
    DescriptorFields fields;
    fields.value = value;
    fields.hasValue = fields.hasWritable = fields.hasEnumerable = fields.hasConfigurable = true;
    fields.writable = fields.enumerable = fields.configurable = true;
    return fields;
}

DescriptorFields DescriptorFields::of(const PropertyDescriptor& descriptor) {
    DescriptorFields fields;
    if (descriptor.isAccessorDescriptor()) {
        fields.hasGet = fields.hasSet = true;
        fields.getter = descriptor.getter;
        fields.setter = descriptor.setter;
    } else {
        fields.hasValue = fields.hasWritable = true;
        fields.value = descriptor.value;
        fields.writable = descriptor.isWritable();
    }
    fields.hasEnumerable = fields.hasConfigurable = true;
    fields.enumerable = descriptor.isEnumerable();
    fields.configurable = descriptor.isConfigurable();
    return fields;
}

bool sameValue(const Value& a, const Value& b) {
    if (a.isNumber() && b.isNumber()) {
        const double x = a.asNumber(), y = b.asNumber();
        if (std::isnan(x) || std::isnan(y)) return std::isnan(x) && std::isnan(y);
        return x == y && std::signbit(x) == std::signbit(y);
    }
    return a.strictEquals(b);
}

Object* newObject() {
    auto* object = new Object();
    if (VM* vm = VM::current()) object->setPrototype(vm->intrinsic(VM::Intrinsic::Object));
    return object;
}

Object* newStringObject(const std::string& text) {
    auto* wrapper = new String(text);
    wrapper->setPrototype(runningVM().intrinsic(VM::Intrinsic::String));
    return wrapper;
}

Value toObject(const Value& value) {
    if (isObject(value)) return value;
    if (value.isNullOrUndefined()) throw JSError("TypeError", "Cannot convert undefined or null to object");
    if (value.isString()) return Value::object(newStringObject(value.toString()));
    Object* wrapper = nullptr;
    if (value.isNumber()) wrapper = new Builtins::NumberObject(value.asNumber());
    else if (value.isBoolean()) wrapper = new Builtins::BooleanObject(value.asBoolean());
    else if (value.isSymbol()) wrapper = new Builtins::SymbolObject(value.asSymbol());
    else wrapper = new Builtins::BigIntWrapper(value);
    wrapper->setPrototype(runningVM().primitivePrototypeOf(value));
    return Value::object(wrapper);
}

std::string toPropertyKey(const Value& value) {
    if (value.isString()) return static_cast<String*>(value.asObject())->value();
    const Value primitive = isObject(value) ? runningVM().toPrimitiveValue(value, true) : value;
    if (isObject(primitive)) throw JSError("TypeError", "Cannot convert object to primitive value");
    return primitive.isSymbol() ? symbolPropertyKey(primitive.asSymbol()) : primitive.toString();
}

Value keyToValue(const std::string& key) {
    if (isSymbolKey(key)) return Value::symbol(static_cast<uint32_t>(std::strtoul(key.c_str() + 9, nullptr, 10)));
    return Value::string(new String(key));
}

// =============================================================================
// Property descriptors
// =============================================================================

DescriptorFields toPropertyDescriptor(const Value& value) {
    if (!isObject(value)) {
        throw JSError("TypeError", "Property description must be an object: " +
                                       (value.isSymbol() ? std::string("a Symbol") : value.toString()));
    }
    VM& vm = runningVM();
    Object* object = value.asObject();
    DescriptorFields fields;
    const bool plain = isPlain(object);
    auto read = [&](const char* name, bool& present) {
        const std::string key(name);
        if (plain) {
            Value found;
            const PropertyDescriptor* accessor = nullptr;
            present = object->lookupProperty(key, found, accessor);
            if (!accessor) return found;
        }
        present = hasProperty(object, key);
        return present ? vm.getMember(value, key) : Value::undefined();
    };
    fields.enumerable = read("enumerable", fields.hasEnumerable).toBoolean();
    fields.configurable = read("configurable", fields.hasConfigurable).toBoolean();
    fields.value = read("value", fields.hasValue);
    fields.writable = read("writable", fields.hasWritable).toBoolean();
    fields.getter = read("get", fields.hasGet);
    if (!fields.getter.isUndefined() && !isCallable(fields.getter)) {
        throw JSError("TypeError", "Getter must be a function");
    }
    fields.setter = read("set", fields.hasSet);
    if (!fields.setter.isUndefined() && !isCallable(fields.setter)) {
        throw JSError("TypeError", "Setter must be a function");
    }
    if (fields.isAccessor() && fields.isData()) {
        throw JSError("TypeError", "Invalid property descriptor. Cannot both specify accessors and a value or writable attribute");
    }
    return fields;
}

Value fromPropertyDescriptor(const std::optional<PropertyDescriptor>& descriptor) {
    if (!descriptor) return Value::undefined();
    Object* object = newObject();
    if (descriptor->isAccessorDescriptor()) {
        object->set("get", descriptor->getter);
        object->set("set", descriptor->setter);
    } else {
        object->set("value", descriptor->value);
        object->set("writable", Value::boolean(descriptor->isWritable()));
    }
    object->set("enumerable", Value::boolean(descriptor->isEnumerable()));
    object->set("configurable", Value::boolean(descriptor->isConfigurable()));
    return Value::object(object);
}

PropertyDescriptor complete(const DescriptorFields& fields) {
    PropertyDescriptor descriptor;
    descriptor.attributes = PropertyAttribute::None;
    if (fields.isAccessor()) {
        descriptor.accessor = true;
        descriptor.getter = fields.getter;
        descriptor.setter = fields.setter;
    } else {
        descriptor.value = fields.value;
        if (fields.writable) descriptor.attributes = descriptor.attributes | PropertyAttribute::Writable;
    }
    if (fields.enumerable) descriptor.attributes = descriptor.attributes | PropertyAttribute::Enumerable;
    if (fields.configurable) descriptor.attributes = descriptor.attributes | PropertyAttribute::Configurable;
    return descriptor;
}

bool isCompatible(bool extensible, const DescriptorFields& fields, const std::optional<PropertyDescriptor>& current) {
    if (!current) return extensible;
    if (current->isConfigurable()) return true;
    if (fields.hasConfigurable && fields.configurable) return false;
    if (fields.hasEnumerable && fields.enumerable != current->isEnumerable()) return false;
    if (!fields.isAccessor() && !fields.isData()) return true;
    if (fields.isAccessor() != current->isAccessorDescriptor()) return false;
    if (current->isAccessorDescriptor()) {
        return (!fields.hasGet || sameValue(fields.getter, current->getter)) &&
               (!fields.hasSet || sameValue(fields.setter, current->setter));
    }
    if (current->isWritable()) return true;
    if (fields.hasWritable && fields.writable) return false;
    return !fields.hasValue || sameValue(fields.value, current->value);
}

// =============================================================================
// Internal methods
// =============================================================================

std::optional<PropertyDescriptor> getOwnProperty(Object* object, const std::string& key) {
    if (!object->isAnyProxy()) return object->describeOwnProperty(key);
    if (Proxy* proxy = Proxy::from(object)) return proxy->getOwn(key);
    const std::vector<std::string> names = object->keys();
    if (std::find(names.begin(), names.end(), key) == names.end()) return object->describeOwnProperty(key);
    PropertyDescriptor descriptor;
    descriptor.value = object->get(key);
    return descriptor;
}

bool defineOwnProperty(Object* object, const std::string& key, const DescriptorFields& fields) {
    if (object->isAnyProxy()) {
        if (Proxy* proxy = Proxy::from(object)) return proxy->defineOwn(key, fields);
        if (fields.hasValue) return object->set(key, fields.value);
    }
    if (object->isArray() && key == "length") return defineArrayLength(object, fields);
    double number = 0;
    if (object->objectType() == ObjectType::TypedArray && isNumericKey(key, number)) {
        // TypedArray [[DefineOwnProperty]] (10.4.5.3)
        if (!(number >= 0) || std::signbit(number) || number != std::floor(number) ||
            number >= static_cast<double>(object->length())) return false;
        if ((fields.hasConfigurable && !fields.configurable) || (fields.hasEnumerable && !fields.enumerable) ||
            fields.isAccessor() || (fields.hasWritable && !fields.writable)) return false;
        if (fields.hasValue) object->set(static_cast<uint32_t>(number), fields.value);   // converts by element type
        return true;
    }

    // ValidateAndApplyPropertyDescriptor (10.1.6.3)
    const std::optional<PropertyDescriptor> current = object->describeOwnProperty(key);
    if (!isCompatible(object->isExtensible(), fields, current)) return false;
    if (!current) return object->defineProperty(key, complete(fields));

    // A String object's length and characters: a compatible change is none
    if (object->objectType() == ObjectType::String && !current->isConfigurable() &&
        !object->getOwnPropertyDescriptor(key)) return true;

    // Fields left out keep the property's values; a change of kind drops the
    // value or the functions of the old kind
    PropertyDescriptor next = *current;
    if (fields.isAccessor()) {
        if (!current->isAccessorDescriptor()) {
            next.value = Value::undefined();
            next.attributes = next.attributes & ~PropertyAttribute::Writable;
        }
        next.accessor = true;
        if (fields.hasGet) next.getter = fields.getter;
        if (fields.hasSet) next.setter = fields.setter;
    } else if (fields.isData()) {
        if (current->isAccessorDescriptor()) {
            next = PropertyDescriptor{};
            next.attributes = current->attributes & ~PropertyAttribute::Writable;
        }
        if (fields.hasValue) next.value = fields.value;
    }
    auto apply = [&next](bool present, bool on, PropertyAttribute flag) {
        if (present) next.attributes = on ? next.attributes | flag : next.attributes & ~flag;
    };
    apply(fields.hasWritable, fields.writable, PropertyAttribute::Writable);
    apply(fields.hasEnumerable, fields.enumerable, PropertyAttribute::Enumerable);
    apply(fields.hasConfigurable, fields.configurable, PropertyAttribute::Configurable);
    return object->defineProperty(key, next);
}

void definePropertyOrThrow(Object* object, const std::string& key, const DescriptorFields& fields) {
    if (defineOwnProperty(object, key, fields)) return;
    const std::string name = isSymbolKey(key) ? "Symbol()" : key;
    if (!proxyOf(object) && !object->isExtensible() && !getOwnProperty(object, key)) {
        throw JSError("TypeError", "Cannot define property " + name + ", object is not extensible");
    }
    throw JSError("TypeError", "Cannot redefine property: " + name);
}

bool createDataProperty(Object* object, const std::string& key, const Value& value) {
    if (typeid(*object) == typeid(Object) && !object->hasOwnProperty(key)) return object->set(key, value);
    return defineOwnProperty(object, key, DescriptorFields::data(value));
}

bool hasProperty(Object* object, const std::string& key) {
    if (isPlain(object)) return object->has(key);
    VM* vm = VM::current();
    // Own, then what the prototypes have; arrays and functions hold some
    // properties and their prototype without storing them
    for (Object* o = object; o; o = vm ? vm->prototypeOf(o) : o->prototype()) {
        if (o->isAnyProxy()) return o->has(key);
        if (o->hasOwnProperty(key) || o->describeOwnProperty(key)) return true;
    }
    return object->has(key);   // page objects answer names of their own
}

std::vector<std::string> ownPropertyKeys(Object* object) {
    if (Proxy* proxy = proxyOf(object)) return proxy->ownKeys();
    std::vector<std::string> keys = object->ownStringKeys();
    for (uint32_t id : object->ownSymbolKeys()) keys.push_back(symbolPropertyKey(id));
    return keys;
}

Object* getPrototypeOf(Object* object) {
    return runningVM().prototypeOf(object);
}

bool setPrototypeOf(Object* object, Object* prototype) {
    if (Proxy* proxy = proxyOf(object)) return proxy->setPrototypeThrough(prototype);
    // OrdinarySetPrototypeOf (10.1.2.1)
    VM& vm = runningVM();
    if (vm.prototypeOf(object) == prototype) return true;
    if (!object->isExtensible() || object == vm.intrinsic(VM::Intrinsic::Object)) return false;
    for (Object* p = prototype; p; p = vm.prototypeOf(p)) {
        if (p == object) return false;
        if (p->isAnyProxy()) break;
    }
    if (prototype) object->setPrototype(prototype);
    else object->setNullPrototype();
    return true;
}

bool isExtensible(Object* object) {
    Proxy* proxy = proxyOf(object);
    return proxy ? proxy->isExtensibleThrough() : object->isExtensible();
}

bool preventExtensions(Object* object) {
    if (Proxy* proxy = proxyOf(object)) return proxy->preventExtensionsThrough();
    // Made on first use, which would then be too late
    object->storeLazyNameAndLength();
    object->storeLazyPrototype();
    object->preventExtensions();
    return true;
}

bool setIntegrityLevel(Object* object, bool freeze) {
    if (!object->isAnyProxy()) {
        if (object->objectType() == ObjectType::TypedArray && object->length() > 0) {
            object->preventExtensions();
            throw JSError("TypeError", freeze ? "Cannot freeze array buffer views with elements"
                                              : "Cannot seal array buffer views with elements");
        }
        object->lockOwnProperties(freeze);
        return true;
    }
    if (!preventExtensions(object)) return false;
    DescriptorFields fields;
    fields.hasConfigurable = true;
    for (const std::string& key : ownPropertyKeys(object)) {
        if (freeze) {
            const auto current = getOwnProperty(object, key);
            if (!current) continue;
            fields.hasWritable = !current->isAccessorDescriptor();
        }
        definePropertyOrThrow(object, key, fields);
    }
    return true;
}

bool testIntegrityLevel(Object* object, bool frozen) {
    if (isExtensible(object)) return false;
    if (!object->isAnyProxy()) {
        if (object->objectType() == ObjectType::TypedArray && object->length() > 0) return false;
        return object->ownPropertiesLocked(frozen);
    }
    for (const std::string& key : ownPropertyKeys(object)) {
        const auto current = getOwnProperty(object, key);
        if (!current) continue;
        if (current->isConfigurable()) return false;
        if (frozen && !current->isAccessorDescriptor() && current->isWritable()) return false;
    }
    return true;
}

void copyOwnProperties(Object* target, const Value& source, const std::unordered_set<std::string>& excluded) {
    VM& vm = runningVM();
    for (const std::string& key : ownPropertyKeys(source.asObject())) {
        if (excluded.count(key)) continue;
        const auto own = getOwnProperty(source.asObject(), key);
        if (own && own->isEnumerable()) createDataProperty(target, key, vm.getMember(source, key));
    }
}

std::vector<Value> listFromArrayLike(const Value& list) {
    if (!isObject(list)) throw JSError("TypeError", "CreateListFromArrayLike called on non-object");
    Object* object = list.asObject();
    if (object->isArray() && !object->hasKeyedIndices()) {
        if (auto* array = dynamic_cast<Array*>(object)) return array->elements();
    }
    VM& vm = runningVM();
    double length = std::trunc(toNumber(vm.getMember(list, "length")));
    if (!(length > 0)) length = 0;
    // More arguments than any stack takes; without the check a length such
    // as 2 ** 53 would fill the memory first
    if (length > 1 << 22) throw JSError("RangeError", "Invalid array length");
    std::vector<Value> values;
    values.reserve(static_cast<size_t>(length));
    for (size_t i = 0; i < static_cast<size_t>(length); ++i) {
        values.push_back(object->objectType() == ObjectType::TypedArray ? object->get(static_cast<uint32_t>(i))
                                                                        : vm.getMember(list, std::to_string(i)));
    }
    return values;
}

bool isArray(const Value& value) {
    if (!isObject(value)) return false;
    Object* object = value.asObject();
    while (Proxy* proxy = proxyOf(object)) {
        if (proxy->isRevoked()) throw JSError("TypeError", "Cannot perform 'IsArray' on a proxy that has been revoked");
        object = proxy->target();
    }
    return object->isArray() && !object->isArguments();
}

} // namespace Zepra::Runtime::Ops
