// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file value.cpp
 * @brief JavaScript value implementation
 */

#include "runtime/objects/value.hpp"
#include "runtime/objects/string_utf16.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/number_conversion.hpp"
#include "runtime/objects/symbol.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/builtins_api/bigint_object.hpp"
#include "runtime/execution/js_error.hpp"
#include <algorithm>
#include <sstream>
#include <cmath>
#include <limits>

namespace Zepra::Runtime {

ValueType Value::type() const {
    if (isUndefined()) return ValueType::Undefined;
    if (isNull()) return ValueType::Null;
    if (isBoolean()) return ValueType::Boolean;
    if (isNumber()) return ValueType::Number;
    if (isString()) return ValueType::String;
    if (isSymbol()) return ValueType::Symbol;
    if (isBigInt()) return ValueType::BigInt;
    if (isObject()) return ValueType::Object;
    return ValueType::Undefined;
}

bool Value::isFalsy() const {
    if (isUndefined() || isNull()) return true;
    if (isBigInt()) return asBigInt()->isZero();
    if (isBoolean()) return !asBoolean();
    if (isNumber()) {
        double n = asNumber();
        return n == 0.0 || std::isnan(n);
    }
    if (isString()) return asString()->value().empty();
    if (isObject()) {
        Object* obj = asObject();
        return obj && obj->isHTMLDDA();
    }
    return false;
}

Function* Value::asFunction() const {
    if (!isObject()) return nullptr;
    Object* obj = asObject();
    if (!obj->isFunction()) return nullptr;
    return static_cast<Function*>(obj);
}

Array* Value::asArray() const {
    if (!isObject()) return nullptr;
    Object* obj = asObject();
    if (!obj->isArray()) return nullptr;
    return static_cast<Array*>(obj);
}

bool Value::isBigInt() const {
    if (!isObject()) return false;
    Object* obj = asObject();
    return obj && obj->objectType() == ObjectType::BigInt;
}

BigIntObject* Value::asBigInt() const {
    if (!isBigInt()) return nullptr;
    return static_cast<BigIntObject*>(asObject());
}

Value Value::bigint(BigIntObject* bi) {
    return Value::object(static_cast<Object*>(bi));
}

bool Value::toBoolean() const {
    return !isFalsy();
}

double Value::toNumber() const {
    // ToNumber (ECMA-262 7.1.4): a Symbol has no numeric value
    if (isSymbol()) throw JSError("TypeError", "Cannot convert a Symbol value to a number");
    switch (type()) {
        case ValueType::Undefined:
            return std::nan("");
        case ValueType::Null:
            return 0.0;
        case ValueType::Boolean:
            return asBoolean() ? 1.0 : 0.0;
        case ValueType::Number:
            return asNumber();
        case ValueType::String:
            return NumberConversion::stringToNumber(asString()->value());
        case ValueType::BigInt:
            throw JSError("TypeError", "Cannot convert a BigInt value to a number");
        case ValueType::Object: {
            // ToPrimitive → valueOf → toString coercion chain
            Object* obj = asObject();
            if (obj && obj->objectType() != ObjectType::Proxy) {
                // ToPrimitive with the number hint, then convert that
                if (VM* vm = VM::current()) {
                    const Value primitive = vm->toPrimitiveValue(*this, false);
                    return primitive.isObject() ? std::nan("") : primitive.toNumber();
                }
            }
            if (obj) {
                Value valueOf = obj->get("valueOf");
                if (valueOf.isObject() && valueOf.asObject()->isFunction()) {
                    // Call valueOf on the object
                    Function* fn = static_cast<Function*>(valueOf.asObject());
                    Value result = fn->call(nullptr, Value::object(obj), {});
                    if (result.isNumber()) return result.asNumber();
                    if (result.isString()) return NumberConversion::stringToNumber(result.toString());
                }
            }
            return std::nan("");
        }
        default:
            return std::nan("");
    }
}

std::string Value::toString() const {
    if (isSymbol()) return symbolDescriptiveString(asSymbol());
    switch (type()) {
        case ValueType::Undefined:
            return "undefined";
        case ValueType::Null:
            return "null";
        case ValueType::Boolean:
            return asBoolean() ? "true" : "false";
        case ValueType::Number:
            return NumberConversion::toString(asNumber());
        case ValueType::String:
            return asString()->value();
        case ValueType::BigInt:
            return asBigInt()->toString(10);
        case ValueType::Object: {
            // ToString of an object runs its toString()/valueOf(): "1,2" for
            // [1, 2], "Error: x" for an error
            Object* obj = asObject();
            if (obj && obj->objectType() != ObjectType::Proxy) {
                if (VM* vm = VM::current()) {
                    const Value primitive = vm->toPrimitiveValue(*this, true);
                    if (!primitive.isObject()) return primitive.toString();
                }
            }
            if (obj && obj->isArray()) return "[object Array]";
            if (obj && obj->isFunction()) return "[object Function]";
            return "[object Object]";
        }
        default:
            return "";
    }
}

Object* Value::toObject() const {
    if (isObject()) return asObject();
    
    // Boxing for primitives - wrap primitive values in objects
    // This is used when treating primitives as objects (e.g., "hello".length)
    if (isString()) {
        // String primitive is already a String object in our implementation
        return asObject();
    }
    if (isNumber()) {
        // Box number into a Number wrapper object
        Object* wrapper = new Object();
        wrapper->set("__primitiveValue__", Value::number(asNumber()));
        return wrapper;
    }
    if (isBoolean()) {
        // Box boolean into a Boolean wrapper object
        Object* wrapper = new Object();
        wrapper->set("__primitiveValue__", Value::boolean(asBoolean()));
        return wrapper;
    }
    
    // undefined and null throw TypeError in strict mode
    return nullptr;
}

namespace {

[[noreturn]] void throwMixedTypes() {
    throw JSError("TypeError", "Cannot mix BigInt and other types, use explicit conversions");
}

Value makeBigInt(BigInt value) { return Value::bigint(collectable(new BigIntObject(std::move(value)))); }

// Both operands BigInts: true; one of them: a TypeError; neither: false
bool bigIntOperands(const Value& left, const Value& right) {
    bool a = left.isBigInt(), b = right.isBigInt();
    if (a && b) return true;
    if (a || b) throwMixedTypes();
    return false;
}

// A BigInt against a number: -1, 0 or 1, or 2 when the number is NaN
int compareBigIntNumber(const BigInt& big, double number) {
    if (std::isnan(number)) return 2;
    if (std::isinf(number)) return number > 0 ? -1 : 1;
    double floor = std::floor(number);
    int cmp = big.compare(BigInt::fromDouble(floor));
    if (cmp != 0) return cmp;
    return floor < number ? -1 : 0;   // big == floor(number) < number
}

// IsLessThan for a BigInt on one side (ECMA-262 7.2.13 steps 3-4): the
// other side, a string, is read as a BigInt (undefined if it is not one)
// and anything else as a number. -1/0/1, or 2 for undefined.
int compareWithBigInt(const Value& left, const Value& right) {
    if (left.isBigInt() && right.isBigInt()) return left.asBigInt()->value().compare(right.asBigInt()->value());
    bool leftBig = left.isBigInt();
    const BigInt& big = (leftBig ? left : right).asBigInt()->value();
    const Value& other = leftBig ? right : left;
    int cmp;
    if (other.isString()) {
        BigInt parsed;
        if (!BigInt::parse(other.asString()->value(), parsed)) return 2;
        cmp = big.compare(parsed);
    } else {
        cmp = compareBigIntNumber(big, other.toNumber());
        if (cmp == 2) return 2;
    }
    return leftBig ? cmp : -cmp;
}

int32_t shiftCount(const BigInt& count) {
    if (count.bitLength() > 30) throw JSError("RangeError", "Maximum BigInt size exceeded");
    return static_cast<int32_t>(count.toInt64());
}

} // namespace

bool Value::equals(const Value& other) const {
    // Same type, use strict equality
    if (type() == other.type()) {
        return strictEquals(other);
    }
    
    // null == undefined
    if ((isNull() && other.isUndefined()) ||
        (isUndefined() && other.isNull())) {
        return true;
    }
    // Annex B: an [[IsHTMLDDA]] object == null and == undefined
    if ((isNull() || isUndefined()) && other.isObject() && other.asObject() && other.asObject()->isHTMLDDA()) {
        return true;
    }
    if ((other.isNull() || other.isUndefined()) && isObject() && asObject() && asObject()->isHTMLDDA()) {
        return true;
    }
    
    // Number comparisons
    if (isNumber() && other.isNumber()) {
        return asNumber() == other.asNumber();
    }

    // BigInt == number / string (booleans become numbers below)
    if (isBigInt() || other.isBigInt()) {
        const Value& other2 = isBigInt() ? other : *this;
        if (other2.isNumber() || other2.isString()) return compareWithBigInt(*this, other) == 0;
    }
    
    // String to number
    if (isNumber() && other.isString()) {
        return asNumber() == other.toNumber();
    }
    if (isString() && other.isNumber()) {
        return toNumber() == other.asNumber();
    }
    
    // Boolean to number
    if (isBoolean()) {
        return Value::number(toNumber()).equals(other);
    }
    if (other.isBoolean()) {
        return equals(Value::number(other.toNumber()));
    }
    
    return false;
}

bool Value::strictEquals(const Value& other) const {
    if (type() != other.type()) return false;
    
    switch (type()) {
        case ValueType::Undefined:
        case ValueType::Null:
            return true;
        case ValueType::Boolean:
            return asBoolean() == other.asBoolean();
        case ValueType::Number: {
            double a = asNumber(), b = other.asNumber();
            if (std::isnan(a) || std::isnan(b)) return false;
            return a == b;
        }
        case ValueType::String:
            return asString()->value() == other.asString()->value();
        case ValueType::Object:
            return asObject() == other.asObject();
        case ValueType::Symbol:
            return asSymbol() == other.asSymbol();
        case ValueType::BigInt:
            return asBigInt()->value() == other.asBigInt()->value();
        default:
            return false;
    }
}

// Arithmetic operations
Value Value::add(const Value& left, const Value& right) {
    // String concatenation (the VM has applied ToPrimitive already). Strings
    // are joined by String::concatenate, which makes long results ropes
    // instead of copying both sides on every `s += piece`.
    if (left.isString() || right.isString()) {
        if (left.isString() && right.isString()) {
            return Value::string(String::concatenate(left.asString(), right.asString()));
        }
        // One side is not a string: its text is short unless it is huge
        // itself, so a String is made for it only when the other is long
        const String* text = left.isString() ? left.asString() : right.asString();
        std::string other = left.isString() ? right.toString() : left.toString();
        if (text->byteLength() >= 256) {
            auto* piece = collectable(new String(std::move(other)));
            return Value::string(left.isString() ? String::concatenate(text, piece)
                                                 : String::concatenate(piece, text));
        }
        std::string joined = left.isString() ? text->value() : std::move(other);
        const std::string& tail = left.isString() ? other : text->value();
        if (Utf16::needsSurrogateJoin(joined, tail)) {
            return Value::string(collectable(new String(Utf16::joinSurrogates(joined, tail))));
        }
        joined += tail;
        return Value::string(collectable(new String(std::move(joined))));
    }
    
    // Numeric addition
    if (bigIntOperands(left, right)) return makeBigInt(left.asBigInt()->value() + right.asBigInt()->value());
    return Value::number(left.toNumber() + right.toNumber());
}

Value Value::subtract(const Value& left, const Value& right) {
    if (bigIntOperands(left, right)) return makeBigInt(left.asBigInt()->value() - right.asBigInt()->value());
    return Value::number(left.toNumber() - right.toNumber());
}

Value Value::multiply(const Value& left, const Value& right) {
    if (bigIntOperands(left, right)) return makeBigInt(left.asBigInt()->value() * right.asBigInt()->value());
    return Value::number(left.toNumber() * right.toNumber());
}

Value Value::divide(const Value& left, const Value& right) {
    if (bigIntOperands(left, right)) {
        if (right.asBigInt()->isZero()) throw JSError("RangeError", "Division by zero");
        return makeBigInt(left.asBigInt()->value() / right.asBigInt()->value());
    }
    double a = left.toNumber();
    double b = right.toNumber();
    
    // IEEE 754 division: x/0 and x/-0 are signed infinities, 0/0 and NaN/0 NaN
    return Value::number(a / b);
}

Value Value::modulo(const Value& left, const Value& right) {
    if (bigIntOperands(left, right)) {
        if (right.asBigInt()->isZero()) throw JSError("RangeError", "Division by zero");
        return makeBigInt(left.asBigInt()->value() % right.asBigInt()->value());
    }
    double a = left.toNumber();
    double b = right.toNumber();
    return Value::number(std::fmod(a, b));
}

Value Value::power(const Value& left, const Value& right) {
    if (bigIntOperands(left, right)) {
        const BigInt& exponent = right.asBigInt()->value();
        if (exponent.isNegative()) throw JSError("RangeError", "Exponent must be non-negative");
        const BigInt& base = left.asBigInt()->value();
        if (exponent.bitLength() > 32 && !(base.isZero() || base.abs() == BigInt(1)))
            throw JSError("RangeError", "Maximum BigInt size exceeded");
        return makeBigInt(base.pow(exponent));
    }
    // Number::exponentiate (6.1.6.1.3) differs from C's pow: a NaN exponent
    // gives NaN (also for base 1), and so does (+-1) ** (+-Infinity)
    const double base = left.toNumber();
    const double exponent = right.toNumber();
    if (std::isnan(exponent)) return Value::number(std::nan(""));
    if (std::isinf(exponent) && std::fabs(base) == 1.0) return Value::number(std::nan(""));
    return Value::number(std::pow(base, exponent));
}

namespace {

// ToUint32 / ToInt32 (ES2024 §7.1.7, §7.1.6): truncate, then wrap modulo
// 2^32. A plain static_cast saturates (or is undefined) past the int32
// range: 0xffffffff & 1 gave 0 and 4294967295 | 0 gave -2147483648.
uint32_t toUint32Bits(double d) {
    if (!std::isfinite(d) || d == 0) return 0;
    double t = std::trunc(d);
    double m = std::fmod(t, 4294967296.0);
    if (m < 0) m += 4294967296.0;
    return static_cast<uint32_t>(m);
}

int32_t toInt32Bits(double d) { return static_cast<int32_t>(toUint32Bits(d)); }

} // namespace

Value Value::bitwiseAnd(const Value& left, const Value& right) {
    if (bigIntOperands(left, right)) return makeBigInt(left.asBigInt()->value() & right.asBigInt()->value());
    return Value::number(static_cast<double>(toInt32Bits(left.toNumber()) & toInt32Bits(right.toNumber())));
}

Value Value::bitwiseOr(const Value& left, const Value& right) {
    if (bigIntOperands(left, right)) return makeBigInt(left.asBigInt()->value() | right.asBigInt()->value());
    return Value::number(static_cast<double>(toInt32Bits(left.toNumber()) | toInt32Bits(right.toNumber())));
}

Value Value::bitwiseXor(const Value& left, const Value& right) {
    if (bigIntOperands(left, right)) return makeBigInt(left.asBigInt()->value() ^ right.asBigInt()->value());
    return Value::number(static_cast<double>(toInt32Bits(left.toNumber()) ^ toInt32Bits(right.toNumber())));
}

Value Value::bitwiseNot(const Value& val) {
    if (val.isBigInt()) return makeBigInt(~val.asBigInt()->value());
    return Value::number(static_cast<double>(~toInt32Bits(val.toNumber())));
}

Value Value::leftShift(const Value& left, const Value& right) {
    if (bigIntOperands(left, right)) {
        return makeBigInt(left.asBigInt()->value() << shiftCount(right.asBigInt()->value()));
    }
    uint32_t a = toUint32Bits(left.toNumber());
    uint32_t b = toUint32Bits(right.toNumber()) & 0x1F;
    return Value::number(static_cast<double>(static_cast<int32_t>(a << b)));
}

Value Value::rightShift(const Value& left, const Value& right) {
    if (bigIntOperands(left, right)) {
        return makeBigInt(left.asBigInt()->value() >> shiftCount(right.asBigInt()->value()));
    }
    int32_t a = toInt32Bits(left.toNumber());
    uint32_t b = toUint32Bits(right.toNumber()) & 0x1F;
    return Value::number(static_cast<double>(a >> b));
}

Value Value::unsignedRightShift(const Value& left, const Value& right) {
    if (bigIntOperands(left, right)) throw JSError("TypeError", "BigInts have no unsigned right shift, use >> instead");
    uint32_t a = toUint32Bits(left.toNumber());
    uint32_t b = toUint32Bits(right.toNumber()) & 0x1F;
    return Value::number(static_cast<double>(a >> b));
}

Value Value::negate(const Value& val) {
    if (val.isBigInt()) return makeBigInt(val.asBigInt()->value().negate());
    return Value::number(-val.toNumber());
}

Value Value::logicalNot(const Value& val) {
    return Value::boolean(!val.toBoolean());
}

// In UTF-16 code unit order (ECMA-262 7.2.12). The text is WTF-8, whose byte
// order is code point order: they differ only where a character past U+FFFF
// (lead byte F0, code units D800-DFFF) meets one from U+E000 to U+FFFF (EE, EF)
// or a lone surrogate (ED)
static int compareStrings(const String& left, const String& right) {
    const std::string& a = left.value();
    const std::string& b = right.value();
    const int order = a.compare(b);
    if (order == 0 || left.isAscii() || right.isAscii()) return order;
    const size_t common = std::min(a.size(), b.size());
    for (size_t i = 0; i < common; i++) {
        const auto x = static_cast<unsigned char>(a[i]), y = static_cast<unsigned char>(b[i]);
        if (x == y) continue;
        if ((x >= 0xF0) == (y >= 0xF0)) return order;
        const unsigned char other = std::min(x, y);
        if (other >= 0xEE) return -order;
        return other == 0xED ? left.utf16().compare(right.utf16()) : order;
    }
    return order;
}

Value Value::lessThan(const Value& left, const Value& right) {
    if (left.isBigInt() || right.isBigInt()) {
        int c = compareWithBigInt(left, right);
        return Value::boolean(c != 2 && c < 0);
    }
    if (left.isString() && right.isString()) {
        return Value::boolean(compareStrings(*left.asString(), *right.asString()) < 0);
    }
    return Value::boolean(left.toNumber() < right.toNumber());
}

Value Value::lessEqual(const Value& left, const Value& right) {
    if (left.isBigInt() || right.isBigInt()) {
        int c = compareWithBigInt(left, right);
        return Value::boolean(c != 2 && c <= 0);
    }
    if (left.isString() && right.isString()) {
        return Value::boolean(compareStrings(*left.asString(), *right.asString()) <= 0);
    }
    return Value::boolean(left.toNumber() <= right.toNumber());
}

Value Value::greaterThan(const Value& left, const Value& right) {
    if (left.isBigInt() || right.isBigInt()) {
        int c = compareWithBigInt(left, right);
        return Value::boolean(c != 2 && c > 0);
    }
    if (left.isString() && right.isString()) {
        return Value::boolean(compareStrings(*left.asString(), *right.asString()) > 0);
    }
    return Value::boolean(left.toNumber() > right.toNumber());
}

Value Value::greaterEqual(const Value& left, const Value& right) {
    if (left.isBigInt() || right.isBigInt()) {
        int c = compareWithBigInt(left, right);
        return Value::boolean(c != 2 && c >= 0);
    }
    if (left.isString() && right.isString()) {
        return Value::boolean(compareStrings(*left.asString(), *right.asString()) >= 0);
    }
    return Value::boolean(left.toNumber() >= right.toNumber());
}

} // namespace Zepra::Runtime
