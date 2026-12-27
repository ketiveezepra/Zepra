// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file bigint.cpp
 * @brief JavaScript BigInt (ECMA-262 21.2)
 */

#include "builtins/bigint.hpp"
#include "builtins/builtin_helpers.hpp"
#include "builtins/intl_bindings.hpp"
#include "runtime/builtins_api/bigint_object.hpp"
#include "runtime/execution/js_error.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/number_conversion.hpp"
#include "runtime/objects/well_known_symbols.hpp"

#include <cmath>

namespace Zepra::Builtins {

using Runtime::BigInt;
using Runtime::BigIntObject;
using Runtime::FunctionCallInfo;
using Runtime::JSError;

namespace {

Value primitiveOf(const Value& value) {
    if (value.isObject() && !value.isBigInt()) {
        if (Runtime::VM* vm = Runtime::VM::current()) return vm->toPrimitiveValue(value, false);
    }
    return value;
}

// thisBigIntValue
Value thisBigIntValue(const FunctionCallInfo& info, const char* method) {
    const Value self = info.thisValue();
    if (self.isBigInt()) return self;
    if (self.isObject()) {
        if (auto* wrapper = dynamic_cast<BigIntWrapper*>(self.asObject())) return wrapper->primitive();
    }
    throw JSError("TypeError", std::string("BigInt.prototype.") + method + " requires that 'this' be a BigInt");
}
const BigInt& thisBigInt(const FunctionCallInfo& info, const char* method) {
    return thisBigIntValue(info, method).asBigInt()->value();
}

// ToIndex for the bit count of asIntN/asUintN
uint64_t toBitCount(const Value& value) {
    double n = value.isUndefined() ? 0 : primitiveOf(value).toNumber();
    if (std::isnan(n)) n = 0;
    n = std::trunc(n);
    if (n < 0 || n > 9007199254740991.0) throw JSError("RangeError", "Invalid value: not (convertible to) a safe integer");
    if (n > (1 << 24)) throw JSError("RangeError", "Maximum BigInt size exceeded");
    return static_cast<uint64_t>(n);
}

} // namespace

Value BigIntBuiltin::toBigInt(const Value& input) {
    Value value = primitiveOf(input);
    if (value.isBigInt()) return value;
    if (value.isBoolean()) return Value::bigint(Runtime::collectable(new BigIntObject(int64_t(value.asBoolean() ? 1 : 0))));
    if (value.isString()) {
        BigInt parsed;
        if (!BigInt::parse(value.asString()->value(), parsed))
            throw JSError("SyntaxError", "Cannot convert " + value.asString()->value() + " to a BigInt");
        return Value::bigint(Runtime::collectable(new BigIntObject(std::move(parsed))));
    }
    if (value.isNumber()) {
        throw JSError("TypeError", "Cannot convert " + value.toString() + " to a BigInt");
    }
    throw JSError("TypeError", "Cannot convert " + std::string(value.isSymbol() ? "a Symbol" : value.toString()) +
                               " to a BigInt");
}

Object* BigIntBuiltin::createBigIntPrototype() {
    auto* prototype = new Object();
    defineMethod(prototype, "toString", [](const FunctionCallInfo& info) -> Value {
        const BigInt& value = thisBigInt(info, "toString");
        int radix = 10;
        if (!info.argument(0).isUndefined()) {
            double r = std::trunc(primitiveOf(info.argument(0)).toNumber());
            if (!(r >= 2 && r <= 36)) throw JSError("RangeError", "toString() radix must be between 2 and 36");
            radix = static_cast<int>(r);
        }
        return makeString(value.toString(radix));
    }, 0);
    defineMethod(prototype, "toLocaleString", [](const FunctionCallInfo& info) -> Value {
        // Intl.NumberFormat(locales, options).format(this), with every digit kept
        return makeString(numberToLocaleString(thisBigIntValue(info, "toLocaleString"), info.argument(0),
                                               info.argument(1)));
    }, 0);
    defineMethod(prototype, "valueOf", [](const FunctionCallInfo& info) -> Value {
        return thisBigIntValue(info, "valueOf");
    }, 0);
    defineConstant(prototype, Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::ToStringTag), makeString("BigInt"));
    return prototype;
}

Function* BigIntBuiltin::createBigIntConstructor(Object* prototype) {
    auto* constructor = Zepra::Runtime::retaining(new Function("BigInt", [prototype](const FunctionCallInfo& info) -> Value {
        // `new BigInt(x)` arrives with a fresh object inheriting from BigInt.prototype
        const Value self = info.thisValue();
        if (self.isObject() && !self.isBigInt() && self.asObject()->prototype() == prototype) {
            throw JSError("TypeError", "BigInt is not a constructor");
        }
        Value value = primitiveOf(info.argument(0));
        if (value.isNumber()) {
            // NumberToBigInt: only integers
            double n = value.asNumber();
            if (!std::isfinite(n) || std::trunc(n) != n) {
                throw JSError("RangeError", "The number " + Runtime::NumberConversion::toString(n) +
                                            " cannot be converted to a BigInt because it is not an integer");
            }
            return Value::bigint(Runtime::collectable(new BigIntObject(BigInt::fromDouble(n))));
        }
        return toBigInt(value);
    }, 1), prototype);
    defineHidden(constructor, "prototype", Value::object(prototype));
    defineHidden(prototype, "constructor", Value::object(constructor));

    defineMethod(constructor, "asUintN", [](const FunctionCallInfo& info) -> Value {
        uint64_t bits = toBitCount(info.argument(0));
        Value big = toBigInt(info.argument(1));
        return Value::bigint(Runtime::collectable(new BigIntObject(big.asBigInt()->value().asUintN(bits))));
    }, 2);
    defineMethod(constructor, "asIntN", [](const FunctionCallInfo& info) -> Value {
        uint64_t bits = toBitCount(info.argument(0));
        Value big = toBigInt(info.argument(1));
        return Value::bigint(Runtime::collectable(new BigIntObject(big.asBigInt()->value().asIntN(bits))));
    }, 2);
    return constructor;
}

} // namespace Zepra::Builtins
