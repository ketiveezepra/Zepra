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

/** The object made by Object(1n); a BigInt itself is a primitive */
class BigIntWrapper : public Object {
public:
    explicit BigIntWrapper(const Value& value) : value_(value) {}
    const Value& primitive() const { return value_; }
    void trace(Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.value(value_);
    }

private:
    Value value_;
};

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
