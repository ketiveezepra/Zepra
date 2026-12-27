// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file typed_array.cpp
 * @brief ArrayBuffer (ECMA-262 25.1), the typed array object and the element conversions
 *
 * %TypedArray% and the constructors are in typed_array_prototype.cpp.
 */

#include "builtins/typed_array.hpp"
#include "builtins/bigint.hpp"
#include "builtins/builtin_helpers.hpp"
#include "builtins/typed_array_internal.hpp"
#include "runtime/builtins_api/bigint_object.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object_operations.hpp"
#include "runtime/objects/well_known_symbols.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <exception>

namespace Zepra::Builtins {

using Runtime::FunctionCallInfo;
using Runtime::JSError;
using Runtime::VM;

// =============================================================================
// Element types
// =============================================================================

size_t bytesPerElement(TypedArrayType type) {
    switch (type) {
        case TypedArrayType::Int8:
        case TypedArrayType::Uint8:
        case TypedArrayType::Uint8Clamped:
            return 1;
        case TypedArrayType::Int16:
        case TypedArrayType::Uint16:
        case TypedArrayType::Float16:
            return 2;
        case TypedArrayType::Int32:
        case TypedArrayType::Uint32:
        case TypedArrayType::Float32:
            return 4;
        case TypedArrayType::Float64:
        case TypedArrayType::BigInt64:
        case TypedArrayType::BigUint64:
            return 8;
    }
    return 1;
}

const char* typedArrayName(TypedArrayType type) {
    switch (type) {
        case TypedArrayType::Int8: return "Int8Array";
        case TypedArrayType::Uint8: return "Uint8Array";
        case TypedArrayType::Uint8Clamped: return "Uint8ClampedArray";
        case TypedArrayType::Int16: return "Int16Array";
        case TypedArrayType::Uint16: return "Uint16Array";
        case TypedArrayType::Int32: return "Int32Array";
        case TypedArrayType::Uint32: return "Uint32Array";
        case TypedArrayType::Float32: return "Float32Array";
        case TypedArrayType::Float64: return "Float64Array";
        case TypedArrayType::BigInt64: return "BigInt64Array";
        case TypedArrayType::BigUint64: return "BigUint64Array";
        case TypedArrayType::Float16: return "Float16Array";
    }
    return "TypedArray";
}

namespace {

// ToInt32-style modular conversion into an unsigned `bits`-wide integer
uint64_t toModular(double num, int bits) {
    if (!std::isfinite(num)) return 0;
    double t = std::trunc(num);
    const double modulus = std::ldexp(1.0, bits);
    t = std::fmod(t, modulus);
    if (t < 0) t += modulus;
    return static_cast<uint64_t>(t);
}

// ToUint8Clamp: round half to even, NaN is 0
uint8_t toUint8Clamp(double num) {
    if (!(num > 0)) return 0;
    if (num >= 255) return 255;
    const double f = std::floor(num);
    if (f + 0.5 < num) return static_cast<uint8_t>(f + 1);
    if (num < f + 0.5) return static_cast<uint8_t>(f);
    const auto i = static_cast<uint8_t>(f);
    return (i % 2) ? static_cast<uint8_t>(i + 1) : i;
}

// A canonical array index string ("0", "17"; not "01" or "-1")
bool parseIndex(const std::string& key, uint32_t& index) {
    if (key.empty() || key.size() > 10 || (key.size() > 1 && key[0] == '0')) return false;
    uint64_t value = 0;
    for (char c : key) {
        if (c < '0' || c > '9') return false;
        value = value * 10 + static_cast<uint64_t>(c - '0');
    }
    if (value > 0xFFFFFFFEull) return false;
    index = static_cast<uint32_t>(value);
    return true;
}

// CanonicalNumericIndexString says the key is a number's text. Property names
// seldom start like a number, so most keys are answered by their first character.
bool isNumericName(const std::string& key) {
    if (key.empty()) return false;
    const char c = key[0];
    if (!((c >= '0' && c <= '9') || c == '-' || c == 'I' || c == 'N')) return false;
    double number;
    return Runtime::Ops::isNumericKey(key, number);
}

} // namespace

uint16_t doubleToFloat16Bits(double value) {
    if (std::isnan(value)) return 0x7E00;
    const uint16_t sign = std::signbit(value) ? 0x8000 : 0;
    const double magnitude = std::fabs(value);
    if (magnitude == 0) return sign;
    // 65520 is halfway between the largest value (65504) and 2^16: the tie goes
    // to the even side, which is infinity
    if (magnitude >= 65520.0) return sign | 0x7C00;
    int exponent;
    std::frexp(magnitude, &exponent);   // magnitude = m * 2^exponent, m in [0.5, 1)
    exponent -= 1;                      // magnitude = 1.f * 2^exponent
    if (exponent < -14) {
        // Subnormal: a count of 2^-24 steps. 1024 steps is the smallest normal
        // value, whose bits are that same number.
        const double steps = std::nearbyint(std::ldexp(magnitude, 24));
        return sign | static_cast<uint16_t>(steps);
    }
    // 1.f as an integer in [1024, 2048], rounded to nearest, ties to even
    double fraction = std::nearbyint(std::ldexp(magnitude, 10 - exponent));
    if (fraction == 2048.0) {
        fraction = 1024.0;
        ++exponent;
    }
    if (exponent > 15) return sign | 0x7C00;
    return sign | static_cast<uint16_t>((exponent + 15) << 10) | static_cast<uint16_t>(static_cast<int>(fraction) - 1024);
}

double float16BitsToDouble(uint16_t bits) {
    const int exponent = (bits >> 10) & 0x1F;
    const int fraction = bits & 0x3FF;
    double magnitude;
    if (exponent == 0) magnitude = std::ldexp(static_cast<double>(fraction), -24);
    else if (exponent == 31) magnitude = fraction ? std::nan("") : HUGE_VAL;
    else magnitude = std::ldexp(static_cast<double>(fraction + 1024), exponent - 25);
    return (bits & 0x8000) ? -magnitude : magnitude;
}

Value readElement(TypedArrayType type, const uint8_t* ptr) {
    switch (type) {
        case TypedArrayType::Int8: {
            int8_t v; std::memcpy(&v, ptr, 1); return Value::number(v);
        }
        case TypedArrayType::Uint8:
        case TypedArrayType::Uint8Clamped:
            return Value::number(*ptr);
        case TypedArrayType::Int16: {
            int16_t v; std::memcpy(&v, ptr, 2); return Value::number(v);
        }
        case TypedArrayType::Uint16: {
            uint16_t v; std::memcpy(&v, ptr, 2); return Value::number(v);
        }
        case TypedArrayType::Int32: {
            int32_t v; std::memcpy(&v, ptr, 4); return Value::number(v);
        }
        case TypedArrayType::Uint32: {
            uint32_t v; std::memcpy(&v, ptr, 4); return Value::number(v);
        }
        case TypedArrayType::Float16: {
            uint16_t v; std::memcpy(&v, ptr, 2); return Value::number(float16BitsToDouble(v));
        }
        case TypedArrayType::Float32: {
            float v; std::memcpy(&v, ptr, 4); return Value::number(v);
        }
        case TypedArrayType::Float64: {
            double v; std::memcpy(&v, ptr, 8); return Value::number(v);
        }
        case TypedArrayType::BigInt64: {
            int64_t v; std::memcpy(&v, ptr, 8);
            return Value::bigint(new Runtime::BigIntObject(v));
        }
        case TypedArrayType::BigUint64: {
            uint64_t v; std::memcpy(&v, ptr, 8);
            return Value::bigint(new Runtime::BigIntObject(Runtime::BigInt::fromUint64(v)));
        }
    }
    return Value::undefined();
}

void writeElement(TypedArrayType type, uint8_t* ptr, const Value& numeric) {
    if (isBigIntType(type)) {
        // The low 64 bits in two's complement serve both: BigInt64 reads them signed
        const uint64_t v = numeric.isBigInt() ? numeric.asBigInt()->value().toUint64() : 0;
        std::memcpy(ptr, &v, 8);
        return;
    }
    const double num = numeric.isNumber() ? numeric.asNumber() : 0;
    switch (type) {
        case TypedArrayType::Int8:
        case TypedArrayType::Uint8:
            *ptr = static_cast<uint8_t>(toModular(num, 8));
            break;
        case TypedArrayType::Uint8Clamped:
            *ptr = toUint8Clamp(num);
            break;
        case TypedArrayType::Int16:
        case TypedArrayType::Uint16: {
            const auto v = static_cast<uint16_t>(toModular(num, 16));
            std::memcpy(ptr, &v, 2);
            break;
        }
        case TypedArrayType::Int32:
        case TypedArrayType::Uint32: {
            const auto v = static_cast<uint32_t>(toModular(num, 32));
            std::memcpy(ptr, &v, 4);
            break;
        }
        case TypedArrayType::Float16: {
            const uint16_t v = doubleToFloat16Bits(num);
            std::memcpy(ptr, &v, 2);
            break;
        }
        case TypedArrayType::Float32: {
            const auto v = static_cast<float>(num);
            std::memcpy(ptr, &v, 4);
            break;
        }
        case TypedArrayType::Float64:
            std::memcpy(ptr, &num, 8);
            break;
        default:
            break;
    }
}

Value toElementValue(TypedArrayType type, const Value& value) {
    if (isBigIntType(type)) return value.isBigInt() ? value : BigIntBuiltin::toBigInt(value);
    return value.isNumber() ? value : Value::number(TypedArrays::toNumber(value));
}

// =============================================================================
// Abstract operations
// =============================================================================

namespace TypedArrays {

void throwType(const std::string& message) { throw JSError("TypeError", message); }
void throwRange(const std::string& message) { throw JSError("RangeError", message); }

VM& runningVM() {
    VM* vm = VM::current();
    if (!vm) throwType("Typed array method called outside a running script");
    return *vm;
}

double toNumber(const Value& value) {
    if (value.isNumber()) return value.asNumber();
    Value primitive = value;
    if (isObjectValue(value)) {
        primitive = runningVM().toPrimitiveValue(value, false);
        if (isObjectValue(primitive)) throwType("Cannot convert object to primitive value");
    }
    if (primitive.isSymbol()) throwType("Cannot convert a Symbol value to a number");
    if (primitive.isBigInt()) throwType("Cannot convert a BigInt value to a number");
    return primitive.toNumber();
}

double toIntegerOrInfinity(const Value& value) {
    const double d = toNumber(value);
    if (std::isnan(d)) return 0;
    return std::trunc(d) + 0.0;   // -0 becomes +0
}

uint64_t toIndex(const Value& value, const char* what) {
    if (value.isUndefined()) return 0;
    const double d = toIntegerOrInfinity(value);
    if (d < 0 || d > 9007199254740991.0) throwRange(std::string("Invalid ") + what);
    return static_cast<uint64_t>(d);
}

uint64_t toLength(const Value& value) {
    const double d = toIntegerOrInfinity(value);
    if (d <= 0) return 0;
    return d >= 9007199254740991.0 ? 9007199254740991ull : static_cast<uint64_t>(d);
}

std::string toStringValue(const Value& value) {
    if (value.isString()) return value.asString()->value();
    Value primitive = value;
    if (isObjectValue(value)) {
        primitive = runningVM().toPrimitiveValue(value, true);
        if (isObjectValue(primitive)) throwType("Cannot convert object to primitive value");
    }
    if (primitive.isSymbol()) throwType("Cannot convert a Symbol value to a string");
    return primitive.toString();
}

bool sameValueZero(const Value& a, const Value& b) {
    if (a.isNumber() && b.isNumber()) {
        const double x = a.asNumber(), y = b.asNumber();
        return x == y || (std::isnan(x) && std::isnan(y));
    }
    return a.strictEquals(b);
}

uint64_t relativeIndex(const Value& argument, uint64_t length, uint64_t fallback) {
    if (argument.isUndefined()) return fallback;
    const double d = toIntegerOrInfinity(argument);
    const double len = static_cast<double>(length);
    if (d < 0) return d <= -len ? 0 : length - static_cast<uint64_t>(-d);
    return d >= len ? length : static_cast<uint64_t>(d);
}

Function* requireCallable(const Value& value, const char* what) {
    if (!isCallableValue(value)) {
        throwType(std::string(what) + ": " + (isObjectValue(value) ? std::string("object") : value.isSymbol() ? std::string("Symbol()") : value.toString()) +
                  " is not a function");
    }
    return static_cast<Function*>(value.asObject());
}

Function* getMethod(VM& vm, const Value& object, const std::string& key) {
    const Value method = vm.getMember(object, key);
    if (method.isNullOrUndefined()) return nullptr;
    if (!isCallableValue(method)) throwType("The method is not a function");
    return static_cast<Function*>(method.asObject());
}

std::vector<Value> iterateToList(VM& vm, const Value& iterable, Function* method) {
    const Value iterator = vm.executeCallback(method, iterable, {});
    if (!isObjectValue(iterator)) throwType("Result of the Symbol.iterator method is not an object");
    const Value next = vm.getMember(iterator, "next");
    std::vector<Value> values;
    for (;;) {
        if (!isCallableValue(next)) throwType("The iterator's next is not a function");
        const Value result = vm.executeCallback(static_cast<Function*>(next.asObject()), iterator, {});
        if (!isObjectValue(result)) throwType("Iterator result is not an object");
        if (vm.getMember(result, "done").toBoolean()) break;
        values.push_back(vm.getMember(result, "value"));
        if (values.size() > kMaxByteLength) throwRange("Invalid typed array length");
    }
    return values;
}

Function* speciesConstructor(VM& vm, const Value& object, Function* fallback) {
    const Value constructor = vm.getMember(object, "constructor");
    if (constructor.isUndefined()) return fallback;
    if (!isObjectValue(constructor)) throwType("object.constructor is not an object");
    const Value species = vm.getMember(constructor, speciesKey());
    if (species.isNullOrUndefined()) return fallback;
    if (!isConstructorValue(species)) throwType("object.constructor[Symbol.species] is not a constructor");
    return static_cast<Function*>(species.asObject());
}

Value constructWith(VM& vm, Function* constructor, const std::vector<Value>& args) {
    if (!constructor || !constructor->isConstructor()) throwType("The value is not a constructor");
    return vm.construct(constructor, args);
}

Function* makeFunction(Realm* realm, const std::string& name, RealmFn fn, size_t arity) {
    auto* function = new Function(name, [realm, fn](const FunctionCallInfo& info) -> Value {
        return fn(*realm, info);
    }, arity);
    function->setMethod();
    function->retain(realm);
    return function;
}

Function* defineRealmMethod(Object* target, Realm* realm, const std::string& key, const std::string& name,
                            RealmFn fn, size_t arity) {
    Function* function = makeFunction(realm, name, fn, arity);
    defineHidden(target, key, Value::object(function));
    return function;
}

void defineRealmGetter(Object* target, Realm* realm, const std::string& key, const std::string& name, RealmFn fn) {
    Runtime::PropertyDescriptor desc;
    desc.accessor = true;
    desc.getter = Value::object(makeFunction(realm, "get " + name, fn, 0));
    desc.attributes = Runtime::PropertyAttribute::Configurable;
    target->defineProperty(key, desc);
}

const std::string& iteratorKey() {
    static const std::string key = Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::Iterator);
    return key;
}

const std::string& speciesKey() {
    static const std::string key = Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::Species);
    return key;
}

const std::string& toStringTagKey() {
    static const std::string key = Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::ToStringTag);
    return key;
}

ArrayBufferObject* allocateBuffer(uint64_t byteLength, std::optional<uint64_t> maxByteLength, Object* prototype) {
    if (byteLength > kMaxByteLength || (maxByteLength && *maxByteLength > kMaxByteLength)) {
        throwRange("Array buffer allocation failed");
    }
    // The bytes first: a cell is made only once they are there
    std::vector<uint8_t> bytes;
    try {
        bytes.resize(static_cast<size_t>(byteLength));
    } catch (const std::exception&) {
        throwRange("Array buffer allocation failed");
    }
    auto* buffer = maxByteLength ? new ArrayBufferObject(std::move(bytes), static_cast<size_t>(*maxByteLength))
                                 : new ArrayBufferObject(std::move(bytes));
    if (prototype) buffer->setPrototype(prototype);
    return buffer;
}

TypedArrayObject* allocateTypedArray(TypedArrayType type, uint64_t length, Object* prototype, Object* bufferPrototype) {
    const uint64_t elementSize = bytesPerElement(type);
    if (length > kMaxByteLength / elementSize) throwRange("Invalid typed array length: " + std::to_string(length));
    ArrayBufferObject* buffer = allocateBuffer(length * elementSize, std::nullopt, bufferPrototype);
    auto* array = new TypedArrayObject(buffer, type, 0, static_cast<size_t>(length));
    if (prototype) array->setPrototype(prototype);
    return array;
}

TypedArrayObject* validateTypedArray(const Value& value, const char* method) {
    TypedArrayObject* array = asTypedArray(value);
    if (!array) throwType(std::string("%TypedArray%.prototype.") + method + " called on a value that is not a typed array");
    if (array->isOutOfBounds()) {
        throwType(std::string("%TypedArray%.prototype.") + method + ": the array's buffer is detached or too short");
    }
    return array;
}

} // namespace TypedArrays

using namespace TypedArrays;

// =============================================================================
// ArrayBufferObject Implementation
// =============================================================================

ArrayBufferObject::ArrayBufferObject(size_t byteLength)
    : Object(ObjectType::ArrayBuffer)
    , data_(byteLength, 0) {
    countBytes();
}

ArrayBufferObject::ArrayBufferObject(std::vector<uint8_t>&& bytes)
    : Object(ObjectType::ArrayBuffer)
    , data_(std::move(bytes)) {
    countBytes();
}

ArrayBufferObject::ArrayBufferObject(std::vector<uint8_t>&& bytes, size_t maxByteLength)
    : Object(ObjectType::ArrayBuffer)
    , data_(std::move(bytes))
    , maxByteLength_(maxByteLength)
    , resizable_(true) {
    countBytes();
}

void ArrayBufferObject::countBytes() {
    if (data_.capacity() <= countedBytes_) return;
    gcAddOwned(data_.capacity() - countedBytes_);
    countedBytes_ = data_.capacity();
}

void ArrayBufferObject::detach() {
    std::vector<uint8_t>().swap(data_);
    maxByteLength_ = 0;
    detached_ = true;
}

bool ArrayBufferObject::resize(size_t byteLength) {
    try {
        data_.resize(byteLength);   // bytes past the old length are zero
    } catch (const std::exception&) {
        return false;
    }
    countBytes();
    return true;
}

void ArrayBufferObject::slice(size_t begin, size_t end, ArrayBufferObject* target) const {
    if (begin >= data_.size()) return;
    if (end > data_.size()) end = data_.size();
    if (begin >= end) return;

    size_t len = end - begin;
    if (target->byteLength() >= len) {
        std::memcpy(target->data(), data_.data() + begin, len);
    }
}

// =============================================================================
// TypedArrayObject Implementation
// =============================================================================

TypedArrayObject::TypedArrayObject(ArrayBufferObject* buffer, TypedArrayType type,
                                   size_t byteOffset, size_t length)
    : Object(ObjectType::TypedArray)
    , buffer_(buffer ? buffer : new ArrayBufferObject(size_t(0)))
    , byteOffset_(byteOffset)
    , length_(length)
    , type_(type)
    , elementSize_(static_cast<uint8_t>(Builtins::bytesPerElement(type)))
    , lengthTracking_(false) {
    gcWrite(buffer_);
}

TypedArrayObject::TypedArrayObject(ArrayBufferObject* buffer, TypedArrayType type,
                                   size_t byteOffset, LengthTracking)
    : Object(ObjectType::TypedArray)
    , buffer_(buffer ? buffer : new ArrayBufferObject(size_t(0)))
    , byteOffset_(byteOffset)
    , length_(0)
    , type_(type)
    , elementSize_(static_cast<uint8_t>(Builtins::bytesPerElement(type)))
    , lengthTracking_(true) {
    gcWrite(buffer_);
}

Value TypedArrayObject::get(uint32_t index) const {
    if (index >= length()) return Value::undefined();
    return readElement(type_, data() + static_cast<size_t>(index) * elementSize_);
}

bool TypedArrayObject::set(uint32_t index, Value value) {
    // The conversion comes first and may run script, which may shrink or
    // detach the buffer; a write past the end is then ignored like any other
    if (!value.isNumber() || isBigIntType(type_)) value = toElementValue(type_, value);
    if (index < length()) writeElement(type_, data() + static_cast<size_t>(index) * elementSize_, value);
    return true;
}

bool TypedArrayObject::has(uint32_t index) const {
    return index < length();
}

bool TypedArrayObject::deleteProperty(uint32_t index) {
    return index >= length();   // an element cannot be deleted; what is none is gone already
}

Value TypedArrayObject::get(const std::string& key) const {
    uint32_t index;
    if (parseIndex(key, index)) return get(index);
    if (isNumericName(key)) return Value::undefined();
    if (key == "length" && !hasOwnProperty(key)) return Value::number(static_cast<double>(length()));
    return Object::get(key);
}

bool TypedArrayObject::set(const std::string& key, Value value) {
    uint32_t index;
    if (parseIndex(key, index)) return set(index, value);
    if (isNumericName(key)) {
        toElementValue(type_, value);   // converted, then dropped: no such element
        return true;
    }
    return Object::set(key, value);
}

bool TypedArrayObject::has(const std::string& key) const {
    uint32_t index;
    if (parseIndex(key, index)) return index < length();
    if (isNumericName(key)) return false;
    return Object::has(key);
}

bool TypedArrayObject::deleteProperty(const std::string& key) {
    uint32_t index;
    if (parseIndex(key, index)) return index >= length();
    if (isNumericName(key)) return true;
    return Object::deleteProperty(key);
}

TypedArrayObject* TypedArrayObject::subarray(size_t begin, size_t end) const {
    const size_t count = length();
    if (begin >= count) begin = count;
    if (end > count) end = count;
    if (begin > end) begin = end;

    auto* view = new TypedArrayObject(buffer_, type_,
                                      byteOffset_ + begin * elementSize_,
                                      end - begin);
    view->setPrototype(prototype());
    return view;
}

// =============================================================================
// ArrayBuffer
// =============================================================================

namespace {

ArrayBufferObject* thisArrayBuffer(const FunctionCallInfo& info, const char* method) {
    ArrayBufferObject* buffer = asArrayBuffer(info.thisValue());
    if (!buffer) {
        throwType(std::string("Method ArrayBuffer.prototype.") + method + " called on incompatible receiver");
    }
    return buffer;
}

// ArrayBufferCopyAndDetach (25.1.3.14)
Value copyAndDetach(Realm& realm, const FunctionCallInfo& info, const char* method, bool preserveResizability) {
    ArrayBufferObject* buffer = thisArrayBuffer(info, method);
    const Value newLength = info.argument(0);
    const uint64_t newByteLength = newLength.isUndefined() ? buffer->byteLength() : toIndex(newLength, "array buffer length");
    if (buffer->isDetached()) throwType(std::string("ArrayBuffer.prototype.") + method + ": the buffer is detached");
    std::optional<uint64_t> maxByteLength;
    if (preserveResizability && buffer->isResizable()) {
        maxByteLength = buffer->maxByteLength();
        if (newByteLength > *maxByteLength) throwRange("Invalid array buffer length");
    }
    ArrayBufferObject* copy = allocateBuffer(newByteLength, maxByteLength, realm.arrayBufferPrototype);
    const size_t count = std::min<size_t>(static_cast<size_t>(newByteLength), buffer->byteLength());
    if (count > 0) std::memcpy(copy->data(), buffer->data(), count);
    buffer->detach();
    return Value::object(copy);
}

Value arrayBufferConstruct(Realm& realm, const FunctionCallInfo& info) {
    // `new ArrayBuffer()` arrives with a fresh object inheriting from the prototype; a plain call does not
    const Value self = info.thisValue();
    if (!self.isObject() || !inheritsFrom(self.asObject(), realm.arrayBufferPrototype)) {
        throwType("Constructor ArrayBuffer requires 'new'");
    }
    const uint64_t byteLength = toIndex(info.argument(0), "array buffer length");
    // GetArrayBufferMaxByteLengthOption
    std::optional<uint64_t> maxByteLength;
    const Value options = info.argument(1);
    if (isObjectValue(options)) {
        const Value max = runningVM().getMember(options, "maxByteLength");
        if (!max.isUndefined()) maxByteLength = toIndex(max, "array buffer max length");
    }
    if (maxByteLength && byteLength > *maxByteLength) throwRange("Invalid array buffer max length");
    return Value::object(allocateBuffer(byteLength, maxByteLength, self.asObject()->prototype()));
}

Value arrayBufferSlice(Realm& realm, const FunctionCallInfo& info) {
    ArrayBufferObject* buffer = thisArrayBuffer(info, "slice");
    if (buffer->isDetached()) throwType("ArrayBuffer.prototype.slice: the buffer is detached");
    const uint64_t length = buffer->byteLength();
    const uint64_t first = relativeIndex(info.argument(0), length, 0);
    const uint64_t last = relativeIndex(info.argument(1), length, length);
    const uint64_t newLength = last > first ? last - first : 0;

    VM& vm = runningVM();
    Function* constructor = speciesConstructor(vm, info.thisValue(), realm.arrayBufferConstructor);
    ArrayBufferObject* copy;
    if (constructor == realm.arrayBufferConstructor) {
        copy = allocateBuffer(newLength, std::nullopt, realm.arrayBufferPrototype);
    } else {
        const Value made = constructWith(vm, constructor, {Value::number(static_cast<double>(newLength))});
        copy = asArrayBuffer(made);
        if (!copy) throwType("ArrayBuffer.prototype.slice: the species constructor did not return an ArrayBuffer");
        if (copy->isDetached()) throwType("ArrayBuffer.prototype.slice: the new buffer is detached");
        if (copy == buffer) throwType("ArrayBuffer.prototype.slice: the species constructor returned the same buffer");
        if (copy->byteLength() < newLength) throwType("ArrayBuffer.prototype.slice: the new buffer is too short");
        // The constructor ran script
        if (buffer->isDetached()) throwType("ArrayBuffer.prototype.slice: the buffer is detached");
    }
    const uint64_t current = buffer->byteLength();
    if (first < current) {
        const size_t count = static_cast<size_t>(std::min(newLength, current - first));
        if (count > 0) std::memcpy(copy->data(), buffer->data() + first, count);
    }
    return Value::object(copy);
}

Value arrayBufferResize(Realm&, const FunctionCallInfo& info) {
    ArrayBufferObject* buffer = thisArrayBuffer(info, "resize");
    if (!buffer->isResizable()) throwType("ArrayBuffer.prototype.resize: the buffer is not resizable");
    const uint64_t newByteLength = toIndex(info.argument(0), "array buffer length");
    if (buffer->isDetached()) throwType("ArrayBuffer.prototype.resize: the buffer is detached");
    if (newByteLength > buffer->maxByteLength()) throwRange("Invalid array buffer length");
    if (!buffer->resize(static_cast<size_t>(newByteLength))) throwRange("Array buffer allocation failed");
    return Value::undefined();
}

void installArrayBuffer(Object* global, Realm* realm) {
    Object* proto = new Object();
    proto->setPrototype(realm->objectPrototype);
    realm->keep(realm->arrayBufferPrototype, proto);

    auto* constructor = new Function("ArrayBuffer", [realm](const FunctionCallInfo& info) -> Value {
        return arrayBufferConstruct(*realm, info);
    }, 1);
    constructor->retain(realm);
    realm->keep(realm->arrayBufferConstructor, constructor);
    defineConstant(constructor, "prototype", Value::object(proto));
    defineHidden(proto, "constructor", Value::object(constructor));

    defineRealmMethod(constructor, realm, "isView", [](Realm&, const FunctionCallInfo& info) -> Value {
        const Value arg = info.argument(0);
        return Value::boolean(arg.isObject() &&
            (arg.asObject()->objectType() == ObjectType::TypedArray ||
             arg.asObject()->objectType() == ObjectType::DataView));
    }, 1);
    defineRealmGetter(constructor, realm, speciesKey(), "[Symbol.species]", [](Realm&, const FunctionCallInfo& info) -> Value {
        return info.thisValue();
    });

    defineRealmGetter(proto, realm, "byteLength", "byteLength", [](Realm&, const FunctionCallInfo& info) -> Value {
        return Value::number(static_cast<double>(thisArrayBuffer(info, "byteLength")->byteLength()));
    });
    defineRealmGetter(proto, realm, "maxByteLength", "maxByteLength", [](Realm&, const FunctionCallInfo& info) -> Value {
        return Value::number(static_cast<double>(thisArrayBuffer(info, "maxByteLength")->maxByteLength()));
    });
    defineRealmGetter(proto, realm, "resizable", "resizable", [](Realm&, const FunctionCallInfo& info) -> Value {
        return Value::boolean(thisArrayBuffer(info, "resizable")->isResizable());
    });
    defineRealmGetter(proto, realm, "detached", "detached", [](Realm&, const FunctionCallInfo& info) -> Value {
        return Value::boolean(thisArrayBuffer(info, "detached")->isDetached());
    });

    defineRealmMethod(proto, realm, "slice", arrayBufferSlice, 2);
    defineRealmMethod(proto, realm, "resize", arrayBufferResize, 1);
    defineRealmMethod(proto, realm, "transfer", [](Realm& r, const FunctionCallInfo& info) -> Value {
        return copyAndDetach(r, info, "transfer", true);
    }, 0);
    defineRealmMethod(proto, realm, "transferToFixedLength", [](Realm& r, const FunctionCallInfo& info) -> Value {
        return copyAndDetach(r, info, "transferToFixedLength", false);
    }, 0);

    defineHiddenReadOnly(proto, toStringTagKey(), makeString("ArrayBuffer"));
    defineHidden(global, "ArrayBuffer", Value::object(constructor));
}

} // namespace

// =============================================================================
// Installation
// =============================================================================

void TypedArrayBuiltin::install(Object* global, Object* objectPrototype, Object* arrayPrototype) {
    auto* realm = new Realm();
    realm->keep(realm->objectPrototype, objectPrototype);
    installArrayBuffer(global, realm);
    installTypedArrays(global, realm, arrayPrototype);
    installDataView(global, realm);
    installAtomics(global, realm);
}

} // namespace Zepra::Builtins
