// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file typed_array_prototype.cpp
 * @brief %TypedArray%, its prototype and the twelve constructors (ECMA-262 23.2)
 *
 * The methods read and write elements the way the standard's Get and Set do:
 * a callback or a conversion may shrink or detach the buffer, after which an
 * element reads as undefined and a write is dropped. Loops that run no script
 * work on the bytes directly.
 */

#include "builtins/array.hpp"
#include "builtins/bigint.hpp"
#include "builtins/typed_array_internal.hpp"
#include "builtins/uint8array_text.hpp"
#include "runtime/builtins_api/bigint_object.hpp"
#include "runtime/objects/object_operations.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace Zepra::Builtins {

namespace TypedArrays {

namespace {

Value number(uint64_t value) { return Value::number(static_cast<double>(value)); }

TypedArrayObject* thisArray(const FunctionCallInfo& info, const char* method) {
    return validateTypedArray(info.thisValue(), method);
}

/// The receiver of a method that takes a typed array in any state
TypedArrayObject* thisAnyArray(const FunctionCallInfo& info, const char* method) {
    TypedArrayObject* array = asTypedArray(info.thisValue());
    if (!array) throwType(std::string("%TypedArray%.prototype.") + method + " called on a value that is not a typed array");
    return array;
}

Value element(TypedArrayObject* array, uint64_t index) {
    return index > 0xFFFFFFFEull ? Value::undefined() : array->get(static_cast<uint32_t>(index));
}

void setElement(TypedArrayObject* array, uint64_t index, const Value& value) {
    if (index > 0xFFFFFFFEull) {
        toElementValue(array->type(), value);
        return;
    }
    array->set(static_cast<uint32_t>(index), value);
}

/// obj[index] of an array-like object
Value indexed(VM& vm, const Value& source, uint64_t index) {
    Object* object = source.asObject();
    if (index <= 0xFFFFFFFEull) {
        if (object->objectType() == ObjectType::TypedArray) return object->get(static_cast<uint32_t>(index));
        if (object->isArray() && !object->isArguments() && !object->hasKeyedIndices() && index < object->length() &&
            object->hasElement(static_cast<size_t>(index))) {
            return object->get(static_cast<uint32_t>(index));
        }
    }
    return vm.getMember(source, std::to_string(index));
}

uint64_t lengthOfArrayLike(VM& vm, const Value& object) {
    return toLength(vm.getMember(object, "length"));
}

/// Whether array iterators still step with the built-in next()
bool arrayIteratorIsBuiltin(VM& vm) {
    const Value iterators = vm.intrinsic(VM::Intrinsic::Array)->internalSlot("iterators");
    if (!isObjectValue(iterators)) return false;
    const Value next = iterators.asObject()->get("next");
    if (!isCallableValue(next)) return false;
    const auto* function = static_cast<const Function*>(next.asObject());
    return function->isBuiltin() && function->name() == "next";
}

/// The values the iterator of `source` gives; an array with the built-in
/// iterator is read without making result objects
std::vector<Value> listOf(VM& vm, const Value& source, Function* method) {
    Object* object = source.asObject();
    if (object->isArray() && !object->isArguments() && !object->hasKeyedIndices() && method->isBuiltin()) {
        VM& home = vm.homeOf(object);
        const Value original = home.intrinsic(VM::Intrinsic::Array)->internalSlot("values");
        if (original.isObject() && original.asObject() == method && arrayIteratorIsBuiltin(home)) {
            std::vector<Value> values;
            const size_t count = object->length();
            values.reserve(count);
            for (size_t i = 0; i < count; ++i) values.push_back(indexed(vm, source, i));
            return values;
        }
    }
    return iterateToList(vm, source, method);
}

/// Copies `count` elements between arrays of any two element types of one
/// content type; the ranges may overlap when the types are the same
void copyElements(TypedArrayType sourceType, const uint8_t* source, TypedArrayType targetType, uint8_t* target, size_t count) {
    if (count == 0) return;
    if (sourceType == targetType || (isBigIntType(sourceType) && isBigIntType(targetType))) {
        std::memmove(target, source, count * bytesPerElement(sourceType));
        return;
    }
    const size_t sourceSize = bytesPerElement(sourceType), targetSize = bytesPerElement(targetType);
    for (size_t i = 0; i < count; ++i) {
        writeElement(targetType, target + i * targetSize, readElement(sourceType, source + i * sourceSize));
    }
}

// =============================================================================
// Creation
// =============================================================================

/// InitializeTypedArrayFromArrayBuffer (23.2.5.1.3)
TypedArrayObject* viewOfBuffer(TypedArrayType type, ArrayBufferObject* buffer, const Value& byteOffset,
                               const Value& length, Object* prototype) {
    const uint64_t elementSize = bytesPerElement(type);
    const uint64_t offset = toIndex(byteOffset, "typed array offset");
    if (offset % elementSize != 0) {
        throwRange(std::string("Start offset of ") + typedArrayName(type) + " should be a multiple of " + std::to_string(elementSize));
    }
    uint64_t newLength = 0;
    if (!length.isUndefined()) newLength = toIndex(length, "typed array length");
    if (buffer->isDetached()) throwType("Cannot make a typed array of a detached ArrayBuffer");
    const uint64_t bufferByteLength = buffer->byteLength();

    TypedArrayObject* array;
    if (length.isUndefined() && buffer->isResizable()) {
        if (offset > bufferByteLength) throwRange("Start offset " + std::to_string(offset) + " is outside the bounds of the buffer");
        array = new TypedArrayObject(buffer, type, static_cast<size_t>(offset), TypedArrayObject::LengthTracking{});
    } else if (length.isUndefined()) {
        if (bufferByteLength % elementSize != 0) {
            throwRange(std::string("Byte length of ") + typedArrayName(type) + " should be a multiple of " + std::to_string(elementSize));
        }
        if (offset > bufferByteLength) throwRange("Start offset " + std::to_string(offset) + " is outside the bounds of the buffer");
        array = new TypedArrayObject(buffer, type, static_cast<size_t>(offset),
                                     static_cast<size_t>((bufferByteLength - offset) / elementSize));
    } else {
        if (newLength > kMaxByteLength || offset + newLength * elementSize > bufferByteLength) {
            throwRange("Invalid typed array length: " + std::to_string(newLength));
        }
        array = new TypedArrayObject(buffer, type, static_cast<size_t>(offset), static_cast<size_t>(newLength));
    }
    if (prototype) array->setPrototype(prototype);
    return array;
}

/// TypedArrayCreateFromCtor (23.2.4.2)
TypedArrayObject* createFromConstructor(VM& vm, Function* constructor, const std::vector<Value>& args) {
    const Value made = constructWith(vm, constructor, args);
    TypedArrayObject* array = asTypedArray(made);
    if (!array) throwType("The constructor did not return a typed array");
    if (array->isOutOfBounds()) throwType("The constructor returned a typed array whose buffer is detached or too short");
    if (args.size() == 1 && args[0].isNumber() && static_cast<double>(array->length()) < args[0].asNumber()) {
        throwType("The constructor returned a typed array that is too short");
    }
    return array;
}

/// TypedArraySpeciesCreate (23.2.4.3) with a length
TypedArrayObject* speciesCreate(Realm& realm, VM& vm, TypedArrayObject* exemplar, uint64_t length) {
    const TypedArrayType type = exemplar->type();
    Function* fallback = realm.constructorOf(type);
    Function* constructor = speciesConstructor(vm, Value::object(exemplar), fallback);
    if (constructor == fallback) {
        // Constructing the intrinsic runs no script: the array is made here
        return allocateTypedArray(type, length, realm.prototypeOf(type), realm.arrayBufferPrototype);
    }
    TypedArrayObject* array = createFromConstructor(vm, constructor, {number(length)});
    if (isBigIntType(array->type()) != isBigIntType(type)) {
        throwType("The species constructor returned a typed array of another content type");
    }
    return array;
}

/// TypedArrayCreateSameType (23.2.4.5)
TypedArrayObject* createSameType(Realm& realm, TypedArrayObject* exemplar, uint64_t length) {
    const TypedArrayType type = exemplar->type();
    return allocateTypedArray(type, length, realm.prototypeOf(type), realm.arrayBufferPrototype);
}

// =============================================================================
// %TypedArray%.from and %TypedArray%.of
// =============================================================================

Function* thisConstructor(const FunctionCallInfo& info, const char* method) {
    if (!isConstructorValue(info.thisValue())) throwType(std::string("%TypedArray%.") + method + ": this is not a constructor");
    return static_cast<Function*>(info.thisValue().asObject());
}

Value typedArrayFrom(Realm&, const FunctionCallInfo& info) {
    Function* constructor = thisConstructor(info, "from");
    const Value mapper = info.argument(1);
    Function* map = mapper.isUndefined() ? nullptr : requireCallable(mapper, "%TypedArray%.from");
    const Value thisArg = info.argument(2);
    const Value source = info.argument(0);
    VM& vm = runningVM();

    auto mapped = [&](const Value& value, uint64_t index) {
        return map ? vm.executeCallback(map, thisArg, {value, number(index)}) : value;
    };
    if (source.isNullOrUndefined()) throwType(source.toString() + " is not iterable");
    if (Function* method = getMethod(vm, source, iteratorKey())) {
        const std::vector<Value> values = isObjectValue(source) ? listOf(vm, source, method) : iterateToList(vm, source, method);
        TypedArrayObject* target = createFromConstructor(vm, constructor, {number(values.size())});
        for (size_t k = 0; k < values.size(); ++k) setElement(target, k, mapped(values[k], k));
        return Value::object(target);
    }
    const Value arrayLike = Runtime::Ops::toObject(source);
    const uint64_t length = lengthOfArrayLike(vm, arrayLike);
    TypedArrayObject* target = createFromConstructor(vm, constructor, {number(length)});
    for (uint64_t k = 0; k < length; ++k) setElement(target, k, mapped(indexed(vm, arrayLike, k), k));
    return Value::object(target);
}

Value typedArrayOf(Realm&, const FunctionCallInfo& info) {
    Function* constructor = thisConstructor(info, "of");
    const std::vector<Value> items = info.arguments();
    TypedArrayObject* target = createFromConstructor(runningVM(), constructor, {number(items.size())});
    for (size_t k = 0; k < items.size(); ++k) setElement(target, k, items[k]);
    return Value::object(target);
}

// =============================================================================
// Accessors
// =============================================================================

Value getBuffer(Realm&, const FunctionCallInfo& info) {
    return Value::object(thisAnyArray(info, "buffer")->buffer());
}

Value getByteLength(Realm&, const FunctionCallInfo& info) {
    return number(thisAnyArray(info, "byteLength")->byteLength());
}

Value getByteOffset(Realm&, const FunctionCallInfo& info) {
    TypedArrayObject* array = thisAnyArray(info, "byteOffset");
    return number(array->isOutOfBounds() ? 0 : array->byteOffset());
}

Value getLength(Realm&, const FunctionCallInfo& info) {
    return number(thisAnyArray(info, "length")->length());
}

Value getToStringTag(Realm&, const FunctionCallInfo& info) {
    TypedArrayObject* array = asTypedArray(info.thisValue());
    return array ? makeString(typedArrayName(array->type())) : Value::undefined();
}

// =============================================================================
// Methods that read
// =============================================================================

Value at(Realm&, const FunctionCallInfo& info) {
    TypedArrayObject* array = thisArray(info, "at");
    const double length = static_cast<double>(array->length());
    const double relative = toIntegerOrInfinity(info.argument(0));
    const double k = relative >= 0 ? relative : length + relative;
    if (k < 0 || k >= length) return Value::undefined();
    return element(array, static_cast<uint64_t>(k));
}

enum class Iteration { Every, Some, ForEach, Find, FindIndex, FindLast, FindLastIndex };

template<Iteration kind>
Value iterate(Realm&, const FunctionCallInfo& info) {
    static const char* const names[] = {"every", "some", "forEach", "find", "findIndex", "findLast", "findLastIndex"};
    const char* name = names[static_cast<size_t>(kind)];
    TypedArrayObject* array = thisArray(info, name);
    const uint64_t length = array->length();
    Function* callback = requireCallable(info.argument(0), name);
    const Value thisArg = info.argument(1);
    const Value self = info.thisValue();
    VM& vm = runningVM();
    const bool backwards = kind == Iteration::FindLast || kind == Iteration::FindLastIndex;
    for (uint64_t step = 0; step < length; ++step) {
        const uint64_t k = backwards ? length - 1 - step : step;
        const Value value = element(array, k);
        const Value result = vm.executeCallback(callback, thisArg, {value, number(k), self});
        switch (kind) {
            case Iteration::Every:
                if (!result.toBoolean()) return Value::boolean(false);
                break;
            case Iteration::Some:
                if (result.toBoolean()) return Value::boolean(true);
                break;
            case Iteration::Find:
            case Iteration::FindLast:
                if (result.toBoolean()) return value;
                break;
            case Iteration::FindIndex:
            case Iteration::FindLastIndex:
                if (result.toBoolean()) return number(k);
                break;
            case Iteration::ForEach:
                break;
        }
    }
    switch (kind) {
        case Iteration::Every: return Value::boolean(true);
        case Iteration::Some: return Value::boolean(false);
        case Iteration::FindIndex:
        case Iteration::FindLastIndex: return Value::number(-1);
        default: return Value::undefined();
    }
}

/// Where a search from `fromIndex` starts; `length` when there is nothing to search
uint64_t searchStart(const Value& fromIndex, uint64_t length) {
    double n = toIntegerOrInfinity(fromIndex);
    if (n >= static_cast<double>(length)) return length;
    if (n >= 0) return static_cast<uint64_t>(n);
    n += static_cast<double>(length);
    return n < 0 ? 0 : static_cast<uint64_t>(n);
}

Value includes(Realm&, const FunctionCallInfo& info) {
    TypedArrayObject* array = thisArray(info, "includes");
    const uint64_t length = array->length();
    if (length == 0) return Value::boolean(false);
    const Value search = info.argument(0);
    for (uint64_t k = searchStart(info.argument(1), length); k < length; ++k) {
        if (sameValueZero(element(array, k), search)) return Value::boolean(true);
    }
    return Value::boolean(false);
}

Value indexOf(Realm&, const FunctionCallInfo& info) {
    TypedArrayObject* array = thisArray(info, "indexOf");
    const uint64_t length = array->length();
    if (length == 0) return Value::number(-1);
    const Value search = info.argument(0);
    uint64_t k = searchStart(info.argument(1), length);
    // The conversion above may have made the array shorter
    const uint64_t end = std::min<uint64_t>(length, array->length());
    for (; k < end; ++k) {
        if (element(array, k).strictEquals(search)) return number(k);
    }
    return Value::number(-1);
}

Value lastIndexOf(Realm&, const FunctionCallInfo& info) {
    TypedArrayObject* array = thisArray(info, "lastIndexOf");
    const double length = static_cast<double>(array->length());
    if (length == 0) return Value::number(-1);
    const Value search = info.argument(0);
    const double n = info.argumentCount() > 1 ? toIntegerOrInfinity(info.argument(1)) : length - 1;
    double k = n >= 0 ? std::min(n, length - 1) : length + n;
    k = std::min(k, static_cast<double>(array->length()) - 1);
    for (; k >= 0; --k) {
        if (element(array, static_cast<uint64_t>(k)).strictEquals(search)) return Value::number(k);
    }
    return Value::number(-1);
}

Value join(Realm&, const FunctionCallInfo& info) {
    TypedArrayObject* array = thisArray(info, "join");
    const uint64_t length = array->length();
    const std::string separator = info.argument(0).isUndefined() ? "," : toStringValue(info.argument(0));
    std::string text;
    for (uint64_t k = 0; k < length; ++k) {
        if (k > 0) text += separator;
        const Value value = element(array, k);
        if (!value.isUndefined()) text += value.toString();
    }
    return makeString(text);
}

Value toLocaleString(Realm&, const FunctionCallInfo& info) {
    TypedArrayObject* array = thisArray(info, "toLocaleString");
    const uint64_t length = array->length();
    VM& vm = runningVM();
    std::string text;
    for (uint64_t k = 0; k < length; ++k) {
        if (k > 0) text += ",";
        const Value value = element(array, k);
        if (value.isNullOrUndefined()) continue;
        Function* method = requireCallable(vm.getMember(value, "toLocaleString"), "toLocaleString");
        text += toStringValue(vm.executeCallback(method, value, {info.argument(0), info.argument(1)}));
    }
    return makeString(text);
}

template<bool fromRight>
Value reduce(Realm&, const FunctionCallInfo& info) {
    const char* name = fromRight ? "reduceRight" : "reduce";
    TypedArrayObject* array = thisArray(info, name);
    const uint64_t length = array->length();
    Function* callback = requireCallable(info.argument(0), name);
    if (length == 0 && info.argumentCount() < 2) throwType("Reduce of empty array with no initial value");
    const Value self = info.thisValue();
    VM& vm = runningVM();
    uint64_t step = 0;
    Value accumulator;
    if (info.argumentCount() >= 2) {
        accumulator = info.argument(1);
    } else {
        accumulator = element(array, fromRight ? length - 1 : 0);
        step = 1;
    }
    for (; step < length; ++step) {
        const uint64_t k = fromRight ? length - 1 - step : step;
        accumulator = vm.executeCallback(callback, Value::undefined(), {accumulator, element(array, k), number(k), self});
    }
    return accumulator;
}

template<ArrayBuiltin::IteratorKind kind>
Value iterator(Realm&, const FunctionCallInfo& info) {
    thisArray(info, kind == ArrayBuiltin::IteratorKind::Keys ? "keys"
                  : kind == ArrayBuiltin::IteratorKind::Values ? "values" : "entries");
    return ArrayBuiltin::createIterator(info.thisValue(), kind);
}

// =============================================================================
// Methods that write
// =============================================================================

Value copyWithin(Realm&, const FunctionCallInfo& info) {
    TypedArrayObject* array = thisArray(info, "copyWithin");
    const uint64_t length = array->length();
    const uint64_t to = relativeIndex(info.argument(0), length, 0);
    const uint64_t from = relativeIndex(info.argument(1), length, 0);
    const uint64_t final = relativeIndex(info.argument(2), length, length);
    if (final <= from) return info.thisValue();
    const uint64_t count = std::min(final - from, length - to);
    if (count > 0) {
        // The conversions ran script
        if (array->isOutOfBounds()) throwType("%TypedArray%.prototype.copyWithin: the array's buffer is detached or too short");
        const uint64_t now = array->length();
        if (from < now && to < now) {
            const uint64_t size = array->bytesPerElement();
            const uint64_t copied = std::min({count, now - from, now - to});
            std::memmove(array->data() + to * size, array->data() + from * size, static_cast<size_t>(copied * size));
        }
    }
    return info.thisValue();
}

Value fill(Realm&, const FunctionCallInfo& info) {
    TypedArrayObject* array = thisArray(info, "fill");
    const uint64_t length = array->length();
    const Value value = toElementValue(array->type(), info.argument(0));
    const uint64_t start = relativeIndex(info.argument(1), length, 0);
    uint64_t end = relativeIndex(info.argument(2), length, length);
    if (array->isOutOfBounds()) throwType("%TypedArray%.prototype.fill: the array's buffer is detached or too short");
    end = std::min<uint64_t>(end, array->length());
    const size_t size = array->bytesPerElement();
    uint8_t* bytes = array->data();
    for (uint64_t k = start; k < end; ++k) writeElement(array->type(), bytes + k * size, value);
    return info.thisValue();
}

Value reverse(Realm&, const FunctionCallInfo& info) {
    TypedArrayObject* array = thisArray(info, "reverse");
    const size_t length = array->length();
    const size_t size = array->bytesPerElement();
    uint8_t* bytes = array->data();
    uint8_t held[8];
    for (size_t lower = 0, upper = length; lower + 1 < upper; ++lower) {
        --upper;
        std::memcpy(held, bytes + lower * size, size);
        std::memcpy(bytes + lower * size, bytes + upper * size, size);
        std::memcpy(bytes + upper * size, held, size);
    }
    return info.thisValue();
}

Value set(Realm&, const FunctionCallInfo& info) {
    TypedArrayObject* target = thisAnyArray(info, "set");
    const Value source = info.argument(0);
    const double offset = toIntegerOrInfinity(info.argument(1));
    if (offset < 0) throwRange("%TypedArray%.prototype.set: the offset is negative");
    if (target->isOutOfBounds()) throwType("%TypedArray%.prototype.set: the array's buffer is detached or too short");
    const double targetLength = static_cast<double>(target->length());

    if (TypedArrayObject* from = asTypedArray(source)) {
        if (from->isOutOfBounds()) throwType("%TypedArray%.prototype.set: the source's buffer is detached or too short");
        const size_t count = from->length();
        if (isBigIntType(from->type()) != isBigIntType(target->type())) {
            throwType("%TypedArray%.prototype.set: cannot mix BigInt and Number typed arrays");
        }
        if (static_cast<double>(count) + offset > targetLength) throwRange("%TypedArray%.prototype.set: the source is too large");
        uint8_t* destination = target->data() + static_cast<size_t>(offset) * target->bytesPerElement();
        const bool sameBytes = from->type() == target->type() || isBigIntType(from->type());
        if (from->buffer() == target->buffer() && !sameBytes) {
            // The elements are read before any is written
            const std::vector<uint8_t> copy(from->data(), from->data() + count * from->bytesPerElement());
            copyElements(from->type(), copy.data(), target->type(), destination, count);
        } else {
            copyElements(from->type(), from->data(), target->type(), destination, count);
        }
        return Value::undefined();
    }

    VM& vm = runningVM();
    const Value arrayLike = Runtime::Ops::toObject(source);
    const uint64_t count = lengthOfArrayLike(vm, arrayLike);
    if (static_cast<double>(count) + offset > targetLength) throwRange("%TypedArray%.prototype.set: the source is too large");
    const uint64_t first = static_cast<uint64_t>(offset);
    for (uint64_t k = 0; k < count; ++k) setElement(target, first + k, indexed(vm, arrayLike, k));
    return Value::undefined();
}

// =============================================================================
// Methods that make an array
// =============================================================================

Value filter(Realm& realm, const FunctionCallInfo& info) {
    TypedArrayObject* array = thisArray(info, "filter");
    const uint64_t length = array->length();
    Function* callback = requireCallable(info.argument(0), "filter");
    const Value thisArg = info.argument(1);
    const Value self = info.thisValue();
    VM& vm = runningVM();
    std::vector<Value> kept;
    for (uint64_t k = 0; k < length; ++k) {
        const Value value = element(array, k);
        if (vm.executeCallback(callback, thisArg, {value, number(k), self}).toBoolean()) kept.push_back(value);
    }
    TypedArrayObject* result = speciesCreate(realm, vm, array, kept.size());
    for (size_t n = 0; n < kept.size(); ++n) setElement(result, n, kept[n]);
    return Value::object(result);
}

Value map(Realm& realm, const FunctionCallInfo& info) {
    TypedArrayObject* array = thisArray(info, "map");
    const uint64_t length = array->length();
    Function* callback = requireCallable(info.argument(0), "map");
    const Value thisArg = info.argument(1);
    const Value self = info.thisValue();
    VM& vm = runningVM();
    TypedArrayObject* result = speciesCreate(realm, vm, array, length);
    for (uint64_t k = 0; k < length; ++k) {
        setElement(result, k, vm.executeCallback(callback, thisArg, {element(array, k), number(k), self}));
    }
    return Value::object(result);
}

Value slice(Realm& realm, const FunctionCallInfo& info) {
    TypedArrayObject* array = thisArray(info, "slice");
    const uint64_t length = array->length();
    const uint64_t start = relativeIndex(info.argument(0), length, 0);
    uint64_t final = relativeIndex(info.argument(1), length, length);
    uint64_t count = final > start ? final - start : 0;
    TypedArrayObject* result = speciesCreate(realm, runningVM(), array, count);
    if (count == 0) return Value::object(result);

    // The conversions and the species constructor ran script
    if (array->isOutOfBounds()) throwType("%TypedArray%.prototype.slice: the array's buffer is detached or too short");
    final = std::min<uint64_t>(final, array->length());
    count = final > start ? final - start : 0;
    if (result->type() == array->type()) {
        const size_t size = array->bytesPerElement();
        const uint8_t* from = array->data() + start * size;
        uint8_t* to = result->data();
        const size_t bytes = static_cast<size_t>(std::min<uint64_t>(count, result->length()) * size);
        if (result->buffer() == array->buffer()) {
            // One byte after another, lowest first, also where the ranges overlap
            for (size_t i = 0; i < bytes; ++i) to[i] = from[i];
        } else if (bytes > 0) {
            std::memcpy(to, from, bytes);
        }
    } else {
        for (uint64_t n = 0; n < count; ++n) setElement(result, n, element(array, start + n));
    }
    return Value::object(result);
}

Value subarray(Realm& realm, const FunctionCallInfo& info) {
    TypedArrayObject* array = thisAnyArray(info, "subarray");
    const uint64_t length = array->length();   // 0 when out of bounds
    const uint64_t start = relativeIndex(info.argument(0), length, 0);
    const Value beginByteOffset = number(array->byteOffset() + start * array->bytesPerElement());
    Value newLength = Value::undefined();
    if (!(array->isLengthTracking() && info.argument(1).isUndefined())) {
        const uint64_t end = relativeIndex(info.argument(1), length, length);
        newLength = number(end > start ? end - start : 0);
    }

    const TypedArrayType type = array->type();
    VM& vm = runningVM();
    Function* fallback = realm.constructorOf(type);
    Function* constructor = speciesConstructor(vm, info.thisValue(), fallback);
    if (constructor == fallback) {
        return Value::object(viewOfBuffer(type, array->buffer(), beginByteOffset, newLength, realm.prototypeOf(type)));
    }
    std::vector<Value> args = {Value::object(array->buffer()), beginByteOffset};
    if (!newLength.isUndefined()) args.push_back(newLength);
    TypedArrayObject* result = createFromConstructor(vm, constructor, args);
    if (isBigIntType(result->type()) != isBigIntType(type)) {
        throwType("The species constructor returned a typed array of another content type");
    }
    return Value::object(result);
}

Value toReversed(Realm& realm, const FunctionCallInfo& info) {
    TypedArrayObject* array = thisArray(info, "toReversed");
    const size_t length = array->length();
    TypedArrayObject* result = createSameType(realm, array, length);
    const size_t size = array->bytesPerElement();
    const uint8_t* from = array->data();
    uint8_t* to = result->data();
    for (size_t k = 0; k < length; ++k) std::memcpy(to + k * size, from + (length - 1 - k) * size, size);
    return Value::object(result);
}

Value with(Realm& realm, const FunctionCallInfo& info) {
    TypedArrayObject* array = thisArray(info, "with");
    const uint64_t length = array->length();
    const double relative = toIntegerOrInfinity(info.argument(0));
    const double actual = relative >= 0 ? relative : static_cast<double>(length) + relative;
    const Value value = toElementValue(array->type(), info.argument(1));
    // IsValidIntegerIndex, with the length the array has after the conversions
    if (!(actual >= 0 && actual < static_cast<double>(array->length()))) throwRange("Invalid typed array index");
    TypedArrayObject* result = createSameType(realm, array, length);
    const uint64_t replaced = static_cast<uint64_t>(actual);
    for (uint64_t k = 0; k < length; ++k) setElement(result, k, k == replaced ? value : element(array, k));
    return Value::object(result);
}

// =============================================================================
// Sorting
// =============================================================================

/// The order of two elements without a comparator: by value, -0 before +0, NaN last
int defaultOrder(const Value& x, const Value& y) {
    if (x.isBigInt() && y.isBigInt()) return x.asBigInt()->value().compare(y.asBigInt()->value());
    const double a = x.toNumber(), b = y.toNumber();
    if (std::isnan(a)) return std::isnan(b) ? 0 : 1;
    if (std::isnan(b)) return -1;
    if (a < b) return -1;
    if (a > b) return 1;
    if (a == 0 && b == 0) return static_cast<int>(std::signbit(b)) - static_cast<int>(std::signbit(a));
    return 0;
}

/// A stable merge sort: a comparator that answers inconsistently, or throws,
/// leaves the vector with its values in some order
template<typename Order>
void mergeSort(std::vector<Value>& values, Order order) {
    const size_t count = values.size();
    std::vector<Value> scratch(count);
    for (size_t width = 1; width < count; width *= 2) {
        for (size_t low = 0; low < count; low += 2 * width) {
            const size_t middle = std::min(low + width, count), high = std::min(low + 2 * width, count);
            size_t left = low, right = middle, out = low;
            while (left < middle && right < high) {
                if (order(values[right], values[left]) < 0) scratch[out++] = values[right++];
                else scratch[out++] = values[left++];
            }
            while (left < middle) scratch[out++] = values[left++];
            while (right < high) scratch[out++] = values[right++];
        }
        values.swap(scratch);
    }
}

Function* comparatorArgument(const FunctionCallInfo& info) {
    const Value comparator = info.argument(0);
    if (comparator.isUndefined()) return nullptr;
    if (!isCallableValue(comparator)) throwType("The comparison function must be either a function or undefined");
    return static_cast<Function*>(comparator.asObject());
}

/// SortIndexedProperties: the elements in order
std::vector<Value> sortedElements(TypedArrayObject* array, uint64_t length, Function* comparator) {
    std::vector<Value> values;
    values.reserve(static_cast<size_t>(length));
    for (uint64_t k = 0; k < length; ++k) values.push_back(element(array, k));
    if (comparator) {
        VM& vm = runningVM();
        mergeSort(values, [&](const Value& x, const Value& y) {
            const double order = toNumber(vm.executeCallback(comparator, Value::undefined(), {x, y}));
            return order < 0 ? -1 : order > 0 ? 1 : 0;   // NaN is 0
        });
    } else {
        std::stable_sort(values.begin(), values.end(),
                         [](const Value& x, const Value& y) { return defaultOrder(x, y) < 0; });
    }
    return values;
}

Value sort(Realm&, const FunctionCallInfo& info) {
    Function* comparator = comparatorArgument(info);
    TypedArrayObject* array = thisArray(info, "sort");
    const uint64_t length = array->length();
    const std::vector<Value> values = sortedElements(array, length, comparator);
    // The comparator may have made the array shorter: writes past the end are dropped
    for (uint64_t k = 0; k < length; ++k) setElement(array, k, values[static_cast<size_t>(k)]);
    return info.thisValue();
}

Value toSorted(Realm& realm, const FunctionCallInfo& info) {
    Function* comparator = comparatorArgument(info);
    TypedArrayObject* array = thisArray(info, "toSorted");
    const uint64_t length = array->length();
    TypedArrayObject* result = createSameType(realm, array, length);
    const std::vector<Value> values = sortedElements(array, length, comparator);
    for (uint64_t k = 0; k < length; ++k) setElement(result, k, values[static_cast<size_t>(k)]);
    return Value::object(result);
}

// =============================================================================
// Installation
// =============================================================================

void installConstructor(Object* global, Realm* realm, TypedArrayType type) {
    const char* name = typedArrayName(type);
    auto* prototype = new Object();
    prototype->setPrototype(realm->typedArrayPrototype);
    realm->keep(realm->prototypes[static_cast<size_t>(type)], prototype);

    auto* constructor = new Function(name, [realm, type, name](const FunctionCallInfo& info) -> Value {
        // `new Float32Array()` arrives with a fresh object inheriting from the prototype; a plain call does not
        const Value self = info.thisValue();
        if (!isObjectValue(self) || !inheritsFrom(self.asObject(), realm->prototypeOf(type))) {
            throwType(std::string("Constructor ") + name + " requires 'new'");
        }
        return Value::object(TypedArrayBuiltin::construct(type, info.arguments(), self.asObject()->prototype(),
                                                          realm->arrayBufferPrototype));
    }, 3);
    constructor->retain(realm);
    constructor->setPrototype(realm->typedArrayConstructor);
    realm->keep(realm->constructors[static_cast<size_t>(type)], constructor);

    const Value size = Value::number(static_cast<double>(bytesPerElement(type)));
    defineConstant(constructor, "prototype", Value::object(prototype));
    defineConstant(constructor, "BYTES_PER_ELEMENT", size);
    defineConstant(prototype, "BYTES_PER_ELEMENT", size);
    defineHidden(prototype, "constructor", Value::object(constructor));
    if (type == TypedArrayType::Uint8) installUint8ArrayText(constructor, prototype);
    defineHidden(global, name, Value::object(constructor));
}

} // namespace

void installTypedArrays(Object* global, Realm* realm, Object* arrayPrototype) {
    auto* prototype = new Object();
    prototype->setPrototype(realm->objectPrototype);
    realm->keep(realm->typedArrayPrototype, prototype);

    // %TypedArray% (23.2.1): not a global, and never constructs anything itself
    auto* constructor = new Function("TypedArray", [](const FunctionCallInfo&) -> Value {
        throwType("Abstract class TypedArray not directly constructable");
    }, 0);
    constructor->retain(realm);
    realm->keep(realm->typedArrayConstructor, constructor);
    defineConstant(constructor, "prototype", Value::object(prototype));
    defineHidden(prototype, "constructor", Value::object(constructor));
    defineRealmMethod(constructor, realm, "from", typedArrayFrom, 1);
    defineRealmMethod(constructor, realm, "of", typedArrayOf, 0);
    defineRealmGetter(constructor, realm, speciesKey(), "[Symbol.species]", [](Realm&, const FunctionCallInfo& info) -> Value {
        return info.thisValue();
    });

    defineRealmGetter(prototype, realm, "buffer", "buffer", getBuffer);
    defineRealmGetter(prototype, realm, "byteLength", "byteLength", getByteLength);
    defineRealmGetter(prototype, realm, "byteOffset", "byteOffset", getByteOffset);
    defineRealmGetter(prototype, realm, "length", "length", getLength);
    defineRealmGetter(prototype, realm, toStringTagKey(), "[Symbol.toStringTag]", getToStringTag);

    using IteratorKind = ArrayBuiltin::IteratorKind;
    defineRealmMethod(prototype, realm, "at", at, 1);
    defineRealmMethod(prototype, realm, "copyWithin", copyWithin, 2);
    defineRealmMethod(prototype, realm, "entries", iterator<IteratorKind::Entries>, 0);
    defineRealmMethod(prototype, realm, "every", iterate<Iteration::Every>, 1);
    defineRealmMethod(prototype, realm, "fill", fill, 1);
    defineRealmMethod(prototype, realm, "filter", filter, 1);
    defineRealmMethod(prototype, realm, "find", iterate<Iteration::Find>, 1);
    defineRealmMethod(prototype, realm, "findIndex", iterate<Iteration::FindIndex>, 1);
    defineRealmMethod(prototype, realm, "findLast", iterate<Iteration::FindLast>, 1);
    defineRealmMethod(prototype, realm, "findLastIndex", iterate<Iteration::FindLastIndex>, 1);
    defineRealmMethod(prototype, realm, "forEach", iterate<Iteration::ForEach>, 1);
    defineRealmMethod(prototype, realm, "includes", includes, 1);
    defineRealmMethod(prototype, realm, "indexOf", indexOf, 1);
    defineRealmMethod(prototype, realm, "join", join, 1);
    defineRealmMethod(prototype, realm, "keys", iterator<IteratorKind::Keys>, 0);
    defineRealmMethod(prototype, realm, "lastIndexOf", lastIndexOf, 1);
    defineRealmMethod(prototype, realm, "map", map, 1);
    defineRealmMethod(prototype, realm, "reduce", reduce<false>, 1);
    defineRealmMethod(prototype, realm, "reduceRight", reduce<true>, 1);
    defineRealmMethod(prototype, realm, "reverse", reverse, 0);
    defineRealmMethod(prototype, realm, "set", set, 1);
    defineRealmMethod(prototype, realm, "slice", slice, 2);
    defineRealmMethod(prototype, realm, "some", iterate<Iteration::Some>, 1);
    defineRealmMethod(prototype, realm, "sort", sort, 1);
    defineRealmMethod(prototype, realm, "subarray", subarray, 2);
    defineRealmMethod(prototype, realm, "toLocaleString", toLocaleString, 0);
    defineRealmMethod(prototype, realm, "toReversed", toReversed, 0);
    defineRealmMethod(prototype, realm, "toSorted", toSorted, 1);
    defineRealmMethod(prototype, realm, "with", with, 2);

    // values is also [Symbol.iterator], and toString is Array.prototype's
    Function* values = defineRealmMethod(prototype, realm, "values", iterator<IteratorKind::Values>, 0);
    defineHidden(prototype, iteratorKey(), Value::object(values));
    const Value toString = arrayPrototype ? arrayPrototype->get("toString") : Value::undefined();
    if (isCallableValue(toString)) defineHidden(prototype, "toString", toString);

    for (size_t type = 0; type < kTypedArrayTypeCount; ++type) {
        installConstructor(global, realm, static_cast<TypedArrayType>(type));
    }
}

} // namespace TypedArrays

// =============================================================================
// The constructor (23.2.5.1)
// =============================================================================

TypedArrayObject* TypedArrayBuiltin::construct(TypedArrayType type, const std::vector<Value>& args,
                                               Object* prototype, Object* arrayBufferPrototype) {
    using namespace TypedArrays;
    const Value first = args.empty() ? Value::undefined() : args[0];
    if (!isObjectValue(first)) {
        return allocateTypedArray(type, toIndex(first, "typed array length"), prototype, arrayBufferPrototype);
    }

    if (TypedArrayObject* source = asTypedArray(first)) {
        // InitializeTypedArrayFromTypedArray
        if (source->isOutOfBounds()) throwType("Cannot make a typed array of one whose buffer is detached or too short");
        const size_t length = source->length();
        if (isBigIntType(source->type()) != isBigIntType(type)) {
            throwType("Cannot mix BigInt and Number typed arrays");
        }
        TypedArrayObject* array = allocateTypedArray(type, length, prototype, arrayBufferPrototype);
        copyElements(source->type(), source->data(), type, array->data(), length);
        return array;
    }

    if (ArrayBufferObject* buffer = asArrayBuffer(first)) {
        return viewOfBuffer(type, buffer, args.size() > 1 ? args[1] : Value::undefined(),
                            args.size() > 2 ? args[2] : Value::undefined(), prototype);
    }

    VM& vm = runningVM();
    if (Function* method = getMethod(vm, first, iteratorKey())) {
        const std::vector<Value> values = listOf(vm, first, method);
        TypedArrayObject* array = allocateTypedArray(type, values.size(), prototype, arrayBufferPrototype);
        for (size_t k = 0; k < values.size(); ++k) setElement(array, k, values[k]);
        return array;
    }
    const uint64_t length = lengthOfArrayLike(vm, first);
    TypedArrayObject* array = allocateTypedArray(type, length, prototype, arrayBufferPrototype);
    for (uint64_t k = 0; k < length; ++k) setElement(array, k, indexed(vm, first, k));
    return array;
}

} // namespace Zepra::Builtins
