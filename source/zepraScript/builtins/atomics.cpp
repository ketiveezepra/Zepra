// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file atomics.cpp
 * @brief The Atomics object (ECMA-262 25.4)
 *
 * No buffer is shared between threads here (there is no SharedArrayBuffer),
 * and script runs on its heap's one thread, so every operation is atomic as
 * it stands. Atomics.wait needs a shared buffer and so always throws;
 * Atomics.notify finds no waiter.
 */

#include "builtins/typed_array_internal.hpp"

#include <cmath>
#include <cstring>

namespace Zepra::Builtins::TypedArrays {

namespace {

/// ValidateIntegerTypedArray (25.4.3.1)
TypedArrayObject* integerArray(const Value& value, const char* method, bool waitable) {
    TypedArrayObject* array = asTypedArray(value);
    if (!array) throwType(std::string("Atomics.") + method + ": the first argument is not a typed array");
    if (array->isOutOfBounds()) throwType(std::string("Atomics.") + method + ": the array's buffer is detached or too short");
    const TypedArrayType type = array->type();
    const bool allowed = waitable
        ? type == TypedArrayType::Int32 || type == TypedArrayType::BigInt64
        : type != TypedArrayType::Float16 && type != TypedArrayType::Float32 && type != TypedArrayType::Float64 &&
          type != TypedArrayType::Uint8Clamped;
    if (!allowed) throwType(std::string("Atomics.") + method + ": the array's element type is not allowed");
    return array;
}

/// ValidateAtomicAccess (25.4.3.2): the element index
uint64_t accessIndex(TypedArrayObject* array, const Value& requestIndex) {
    const uint64_t length = array->length();
    const uint64_t index = toIndex(requestIndex, "atomic access index");
    if (index >= length) throwRange("Invalid atomic access index");
    return index;
}

/// RevalidateAtomicAccess (25.4.3.4): the element's bytes, after conversions ran script
uint8_t* accessBytes(TypedArrayObject* array, uint64_t index, const char* method) {
    if (array->isOutOfBounds()) throwType(std::string("Atomics.") + method + ": the array's buffer is detached or too short");
    if (index >= array->length()) throwRange("Invalid atomic access index");
    return array->data() + index * array->bytesPerElement();
}

/// The value to store: a BigInt, or an integral Number (never -0)
Value integerOperand(TypedArrayType type, const Value& value) {
    if (isBigIntType(type)) return toElementValue(type, value);
    return Value::number(toIntegerOrInfinity(value));
}

uint64_t loadBits(const uint8_t* bytes, size_t size) {
    switch (size) {
        case 1: return *bytes;
        case 2: { uint16_t v; std::memcpy(&v, bytes, 2); return v; }
        case 4: { uint32_t v; std::memcpy(&v, bytes, 4); return v; }
        default: { uint64_t v; std::memcpy(&v, bytes, 8); return v; }
    }
}

void storeBits(uint8_t* bytes, size_t size, uint64_t bits) {
    switch (size) {
        case 1: *bytes = static_cast<uint8_t>(bits); break;
        case 2: { const auto v = static_cast<uint16_t>(bits); std::memcpy(bytes, &v, 2); break; }
        case 4: { const auto v = static_cast<uint32_t>(bits); std::memcpy(bytes, &v, 4); break; }
        default: std::memcpy(bytes, &bits, 8); break;
    }
}

/// `operand` as the bits an element of `type` holds
uint64_t operandBits(TypedArrayType type, const Value& operand) {
    uint8_t raw[8] = {};
    writeElement(type, raw, operand);
    return loadBits(raw, bytesPerElement(type));
}

enum class Operation { Add, And, Exchange, Or, Sub, Xor };

/// AtomicReadModifyWrite (25.4.3.14)
template<Operation operation>
Value readModifyWrite(Realm&, const FunctionCallInfo& info) {
    static const char* const names[] = {"add", "and", "exchange", "or", "sub", "xor"};
    const char* name = names[static_cast<size_t>(operation)];
    TypedArrayObject* array = integerArray(info.argument(0), name, false);
    const uint64_t index = accessIndex(array, info.argument(1));
    const TypedArrayType type = array->type();
    const Value operand = integerOperand(type, info.argument(2));
    uint8_t* bytes = accessBytes(array, index, name);
    const size_t size = bytesPerElement(type);
    const Value old = readElement(type, bytes);
    const uint64_t before = loadBits(bytes, size), bits = operandBits(type, operand);
    uint64_t after = bits;
    switch (operation) {
        case Operation::Add: after = before + bits; break;
        case Operation::And: after = before & bits; break;
        case Operation::Exchange: break;
        case Operation::Or: after = before | bits; break;
        case Operation::Sub: after = before - bits; break;
        case Operation::Xor: after = before ^ bits; break;
    }
    storeBits(bytes, size, after);
    return old;
}

Value compareExchange(Realm&, const FunctionCallInfo& info) {
    TypedArrayObject* array = integerArray(info.argument(0), "compareExchange", false);
    const uint64_t index = accessIndex(array, info.argument(1));
    const TypedArrayType type = array->type();
    const Value expected = integerOperand(type, info.argument(2));
    const Value replacement = integerOperand(type, info.argument(3));
    uint8_t* bytes = accessBytes(array, index, "compareExchange");
    const size_t size = bytesPerElement(type);
    const Value old = readElement(type, bytes);
    if (loadBits(bytes, size) == operandBits(type, expected)) storeBits(bytes, size, operandBits(type, replacement));
    return old;
}

Value load(Realm&, const FunctionCallInfo& info) {
    TypedArrayObject* array = integerArray(info.argument(0), "load", false);
    const uint64_t index = accessIndex(array, info.argument(1));
    return readElement(array->type(), accessBytes(array, index, "load"));
}

Value store(Realm&, const FunctionCallInfo& info) {
    TypedArrayObject* array = integerArray(info.argument(0), "store", false);
    const uint64_t index = accessIndex(array, info.argument(1));
    const Value operand = integerOperand(array->type(), info.argument(2));
    writeElement(array->type(), accessBytes(array, index, "store"), operand);
    return operand;
}

Value isLockFree(Realm&, const FunctionCallInfo& info) {
    const double size = toIntegerOrInfinity(info.argument(0));
    return Value::boolean(size == 1 || size == 2 || size == 4 || size == 8);
}

Value wait(Realm&, const FunctionCallInfo& info) {
    TypedArrayObject* array = integerArray(info.argument(0), "wait", true);
    (void)array;
    throwType("Atomics.wait: the array's buffer is not shared");
}

Value notify(Realm&, const FunctionCallInfo& info) {
    TypedArrayObject* array = integerArray(info.argument(0), "notify", true);
    accessIndex(array, info.argument(1));
    if (!info.argument(2).isUndefined()) toIntegerOrInfinity(info.argument(2));
    return Value::number(0);   // nothing waits on a buffer that is not shared
}

Value pause(Realm&, const FunctionCallInfo& info) {
    const Value iterations = info.argument(0);
    if (!iterations.isUndefined()) {
        if (!iterations.isNumber() || !std::isfinite(iterations.asNumber()) ||
            std::trunc(iterations.asNumber()) != iterations.asNumber()) {
            throwType("Atomics.pause: the argument must be an integral number");
        }
    }
    return Value::undefined();
}

} // namespace

void installAtomics(Object* global, Realm* realm) {
    auto* atomics = new Object();
    atomics->setPrototype(realm->objectPrototype);
    defineRealmMethod(atomics, realm, "add", readModifyWrite<Operation::Add>, 3);
    defineRealmMethod(atomics, realm, "and", readModifyWrite<Operation::And>, 3);
    defineRealmMethod(atomics, realm, "compareExchange", compareExchange, 4);
    defineRealmMethod(atomics, realm, "exchange", readModifyWrite<Operation::Exchange>, 3);
    defineRealmMethod(atomics, realm, "isLockFree", isLockFree, 1);
    defineRealmMethod(atomics, realm, "load", load, 2);
    defineRealmMethod(atomics, realm, "notify", notify, 3);
    defineRealmMethod(atomics, realm, "or", readModifyWrite<Operation::Or>, 3);
    defineRealmMethod(atomics, realm, "pause", pause, 0);
    defineRealmMethod(atomics, realm, "store", store, 3);
    defineRealmMethod(atomics, realm, "sub", readModifyWrite<Operation::Sub>, 3);
    defineRealmMethod(atomics, realm, "wait", wait, 4);
    defineRealmMethod(atomics, realm, "xor", readModifyWrite<Operation::Xor>, 3);
    defineHiddenReadOnly(atomics, toStringTagKey(), makeString("Atomics"));
    defineHidden(global, "Atomics", Value::object(atomics));
}

} // namespace Zepra::Builtins::TypedArrays
