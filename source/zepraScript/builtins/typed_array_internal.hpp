// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

/**
 * @file typed_array_internal.hpp
 * @brief What the ArrayBuffer, TypedArray, DataView and Atomics builtins share
 *
 * The abstract operations of ECMA-262 these builtins are written with
 * (ToIndex, SpeciesConstructor, ValidateTypedArray, ...) and the record of a
 * realm's constructors and prototypes. Not for use outside builtins/.
 */

#include "builtins/builtin_helpers.hpp"
#include "builtins/typed_array.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace Zepra::Builtins::TypedArrays {

using Runtime::Function;
using Runtime::FunctionCallInfo;
using Runtime::JSError;
using Runtime::VM;

/// No buffer is longer: a larger request is a RangeError before it is tried
constexpr uint64_t kMaxByteLength = uint64_t(1) << 31;

[[noreturn]] void throwType(const std::string& message);
[[noreturn]] void throwRange(const std::string& message);

/// The VM running the script that called the builtin; TypeError without one
VM& runningVM();

/// An object as scripts mean it (a BigInt is stored as a cell, but is none)
inline bool isObjectValue(const Value& value) { return value.isObject() && !value.isBigInt(); }
inline bool isCallableValue(const Value& value) { return isObjectValue(value) && value.asObject()->isCallable(); }
inline bool isConstructorValue(const Value& value) { return isObjectValue(value) && value.asObject()->isConstructor(); }

double toNumber(const Value& value);               // 7.1.4; runs script for an object
double toIntegerOrInfinity(const Value& value);    // 7.1.5
uint64_t toIndex(const Value& value, const char* what);   // 7.1.22; RangeError outside [0, 2^53 - 1]
uint64_t toLength(const Value& value);             // 7.1.20
std::string toStringValue(const Value& value);     // 7.1.17; TypeError for a Symbol
bool sameValueZero(const Value& a, const Value& b);

/// A relative index argument (negative counts from the end), clamped to
/// [0, length]; `fallback` when the argument is undefined
uint64_t relativeIndex(const Value& argument, uint64_t length, uint64_t fallback);

/// The callable `value`, or a TypeError naming `what`
Function* requireCallable(const Value& value, const char* what);

/// GetMethod (7.3.11): null when the property is undefined or null
Function* getMethod(VM& vm, const Value& object, const std::string& key);

/// IteratorToList(GetIteratorFromMethod(iterable, method))
std::vector<Value> iterateToList(VM& vm, const Value& iterable, Function* method);

/// SpeciesConstructor (7.3.22)
Function* speciesConstructor(VM& vm, const Value& object, Function* fallback);

/// Construct(constructor, args), with a TypeError for what is no constructor
Value constructWith(VM& vm, Function* constructor, const std::vector<Value>& args);

/**
 * @brief The constructors and prototypes of one global object
 *
 * Every builtin function of the global retains it, so a method finds the
 * intrinsics of its own realm whatever a script did to the globals
 * (TypedArraySpeciesCreate's default constructor, the prototype of a buffer
 * that transfer() makes).
 */
class Realm final : public Object {
public:
    Object* objectPrototype = nullptr;
    Object* arrayBufferPrototype = nullptr;
    Function* arrayBufferConstructor = nullptr;
    Object* typedArrayPrototype = nullptr;       // %TypedArray%.prototype
    Function* typedArrayConstructor = nullptr;   // %TypedArray%
    Object* prototypes[kTypedArrayTypeCount] = {};
    Function* constructors[kTypedArrayTypeCount] = {};

    /// Stores a cell in one of the fields above
    template<typename T>
    void keep(T*& field, T* cell) {
        field = cell;
        gcWrite(cell);
    }

    Object* prototypeOf(TypedArrayType type) const { return prototypes[static_cast<size_t>(type)]; }
    Function* constructorOf(TypedArrayType type) const { return constructors[static_cast<size_t>(type)]; }

    void trace(Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.cell(objectPrototype);
        tracer.cell(arrayBufferPrototype);
        tracer.cell(arrayBufferConstructor);
        tracer.cell(typedArrayPrototype);
        tracer.cell(typedArrayConstructor);
        for (const Object* prototype : prototypes) tracer.cell(prototype);
        for (const Function* constructor : constructors) tracer.cell(constructor);
    }
};

/// A builtin function's code, given the realm it was made in
using RealmFn = Value (*)(Realm&, const FunctionCallInfo&);

/// A builtin function (no constructor) that runs `fn` with `realm`
Function* makeFunction(Realm* realm, const std::string& name, RealmFn fn, size_t arity);
/// The same, defined as the method `key` of `target` (writable, configurable, not enumerable)
Function* defineRealmMethod(Object* target, Realm* realm, const std::string& key, const std::string& name,
                            RealmFn fn, size_t arity);
inline Function* defineRealmMethod(Object* target, Realm* realm, const std::string& name, RealmFn fn, size_t arity) {
    return defineRealmMethod(target, realm, name, name, fn, arity);
}
/// An accessor without a setter (configurable, not enumerable) named "get <name>"
void defineRealmGetter(Object* target, Realm* realm, const std::string& key, const std::string& name, RealmFn fn);

const std::string& iteratorKey();
const std::string& speciesKey();
const std::string& toStringTagKey();

/// A zeroed buffer of `byteLength` bytes, resizable up to `maxByteLength`
/// when that is given; RangeError when it cannot be had
ArrayBufferObject* allocateBuffer(uint64_t byteLength, std::optional<uint64_t> maxByteLength, Object* prototype);

/// AllocateTypedArray with a length: a zeroed array over a buffer of its own
TypedArrayObject* allocateTypedArray(TypedArrayType type, uint64_t length, Object* prototype, Object* bufferPrototype);

/// The typed array `value` is, or null
inline TypedArrayObject* asTypedArray(const Value& value) {
    return value.isObject() && value.asObject()->objectType() == ObjectType::TypedArray
        ? dynamic_cast<TypedArrayObject*>(value.asObject()) : nullptr;
}
inline ArrayBufferObject* asArrayBuffer(const Value& value) {
    return value.isObject() && value.asObject()->objectType() == ObjectType::ArrayBuffer
        ? dynamic_cast<ArrayBufferObject*>(value.asObject()) : nullptr;
}

/// ValidateTypedArray (23.2.4.4): TypeError for what is no typed array, or
/// one whose buffer is detached or too short
TypedArrayObject* validateTypedArray(const Value& value, const char* method);

// Defined in typed_array_prototype.cpp, data_view.cpp and atomics.cpp
void installTypedArrays(Object* global, Realm* realm, Object* arrayPrototype);
void installDataView(Object* global, Realm* realm);
void installAtomics(Object* global, Realm* realm);

} // namespace Zepra::Builtins::TypedArrays
