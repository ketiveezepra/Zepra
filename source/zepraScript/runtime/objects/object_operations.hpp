// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

/**
 * @file object_operations.hpp
 * @brief The essential internal methods of any object (ECMA-262 6.1.7.2)
 *
 * [[GetOwnProperty]], [[DefineOwnProperty]], [[OwnPropertyKeys]] and the rest
 * for ordinary objects, arrays, functions, strings, typed arrays and proxies,
 * and the abstract operations on property descriptors. Object, Reflect and
 * Proxy are built from these. All of them may run script (proxy traps,
 * getters) and throw. Keys are in the form objects store them: a symbol under
 * symbolPropertyKey().
 */

#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"

#include <optional>
#include <string>
#include <unordered_set>
#include <string_view>
#include <vector>

namespace Zepra::Runtime::Ops {

/** A Property Descriptor record in which fields may be absent (6.2.6) */
struct DescriptorFields {
    Value value = Value::undefined();
    Value getter = Value::undefined();
    Value setter = Value::undefined();
    bool hasValue = false, hasGet = false, hasSet = false;
    bool hasWritable = false, hasEnumerable = false, hasConfigurable = false;
    bool writable = false, enumerable = false, configurable = false;

    bool isAccessor() const { return hasGet || hasSet; }
    bool isData() const { return hasValue || hasWritable; }

    /// { value, writable: true, enumerable: true, configurable: true }
    static DescriptorFields data(const Value& value);
    static DescriptorFields of(const PropertyDescriptor& descriptor);
};

/// An object as scripts mean it: Value::isObject() also holds for a BigInt
inline bool isObject(const Value& value) { return value.isObject() && !value.isBigInt(); }
inline bool isCallable(const Value& value) { return value.isObject() && value.asObject()->isFunction(); }

bool sameValue(const Value& a, const Value& b);
Value toObject(const Value& value);                   // 7.1.18; TypeError for undefined and null
std::string toPropertyKey(const Value& value);        // 7.1.19
Value keyToValue(const std::string& key);             // a string or symbol value
inline bool isSymbolKey(std::string_view key) { return key.substr(0, 9) == "@@symbol:"; }

/// A new object that inherits from Object.prototype
Object* newObject();
/// A String object, with its own characters and length
Object* newStringObject(const std::string& text);

DescriptorFields toPropertyDescriptor(const Value& value);                       // 6.2.6.5
Value fromPropertyDescriptor(const std::optional<PropertyDescriptor>& descriptor);  // 6.2.6.4
/// CompletePropertyDescriptor: absent fields get their defaults
PropertyDescriptor complete(const DescriptorFields& fields);
/// IsCompatiblePropertyDescriptor (10.1.6.2): whether the change is allowed
bool isCompatible(bool extensible, const DescriptorFields& fields, const std::optional<PropertyDescriptor>& current);

std::optional<PropertyDescriptor> getOwnProperty(Object* object, const std::string& key);
bool defineOwnProperty(Object* object, const std::string& key, const DescriptorFields& fields);
void definePropertyOrThrow(Object* object, const std::string& key, const DescriptorFields& fields);
bool createDataProperty(Object* object, const std::string& key, const Value& value);
bool hasProperty(Object* object, const std::string& key);
/// Strings (indices first), then symbols
std::vector<std::string> ownPropertyKeys(Object* object);
Object* getPrototypeOf(Object* object);
bool setPrototypeOf(Object* object, Object* prototype);
bool isExtensible(Object* object);
bool preventExtensions(Object* object);
/// SetIntegrityLevel and TestIntegrityLevel (7.3.16, 7.3.17)
bool setIntegrityLevel(Object* object, bool freeze);
bool testIntegrityLevel(Object* object, bool frozen);

/// CanonicalNumericIndexString (7.1.21): the key is a number's own text
bool isNumericKey(const std::string& key, double& number);

/// CopyDataProperties (7.3.25): the own enumerable properties of the source
void copyOwnProperties(Object* target, const Value& source, const std::unordered_set<std::string>& excluded);

/// CreateListFromArrayLike (7.3.19)
std::vector<Value> listFromArrayLike(const Value& list);
/// IsArray (7.2.2): looks through proxies, TypeError for a revoked one
bool isArray(const Value& value);

} // namespace Zepra::Runtime::Ops
