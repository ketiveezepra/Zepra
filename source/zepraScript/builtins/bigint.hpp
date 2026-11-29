#pragma once

/**
 * @file bigint.hpp
 * @brief JavaScript BigInt: the BigInt function and BigInt.prototype
 */

#include "../config.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"

namespace Zepra::Builtins {

using Runtime::Function;
using Runtime::Object;
using Runtime::Value;

class BigIntBuiltin {
public:
    /** BigInt.prototype: toString(radix), toLocaleString and valueOf. */
    static Object* createBigIntPrototype();
    /** BigInt(value) (not a constructor), BigInt.asIntN and BigInt.asUintN. */
    static Function* createBigIntConstructor(Object* prototype);
    /** ToBigInt (ECMA-262 7.1.13): throws a TypeError or SyntaxError for values that are none. */
    static Value toBigInt(const Value& value);
};

} // namespace Zepra::Builtins
