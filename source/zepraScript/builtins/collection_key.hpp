// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

/**
 * @file collection_key.hpp
 * @brief Hash key for Map and Set: ECMAScript SameValueZero
 */

#include "runtime/builtins_api/bigint_object.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <random>
#include <string>

namespace Zepra::Builtins {

/**
 * Two values have equal keys exactly when SameValueZero says they are the
 * same: NaN equals NaN, +0 equals -0, strings and BigInts compare by content,
 * everything else by identity.
 */
struct CollectionKey {
    enum class Kind : uint8_t { Undefined, Null, Boolean, Number, String, BigInt, Symbol, Object };

    Kind kind = Kind::Undefined;
    uint64_t bits = 0;   // boolean, number bit pattern, symbol id or object address
    std::string text;    // string or BigInt digits

    static CollectionKey of(const Runtime::Value& value) {
        CollectionKey key;
        if (value.isUndefined()) { key.kind = Kind::Undefined; }
        else if (value.isNull()) { key.kind = Kind::Null; }
        else if (value.isBoolean()) { key.kind = Kind::Boolean; key.bits = value.asBoolean() ? 1 : 0; }
        else if (value.isNumber()) {
            key.kind = Kind::Number;
            double number = value.asNumber();
            if (std::isnan(number)) number = std::nan("");
            if (number == 0) number = 0;  // -0 becomes +0
            std::memcpy(&key.bits, &number, sizeof(number));
        }
        else if (value.isString()) { key.kind = Kind::String; key.text = value.asString()->value(); }
        else if (value.isSymbol()) { key.kind = Kind::Symbol; key.bits = value.asSymbol(); }
        else if (value.isBigInt()) { key.kind = Kind::BigInt; key.text = value.asBigInt()->value().toString(); }
        else {
            key.kind = Kind::Object;
            key.bits = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(value.asObject()));
        }
        return key;
    }

    bool operator==(const CollectionKey& other) const {
        return kind == other.kind && bits == other.bits && text == other.text;
    }
};

/**
 * Numbers are mixed with a secret of the process: from the plain bits a page
 * could choose keys that all land in one bucket, and make the insertions of a
 * message's receiver quadratic. (Order of iteration does not depend on it.)
 */
struct CollectionKeyHash {
    size_t operator()(const CollectionKey& key) const {
        static const uint64_t secret = [] {
            std::random_device random;
            return static_cast<uint64_t>(random()) << 32 | random();
        }();
        uint64_t h = key.bits ^ secret ^ static_cast<uint64_t>(key.kind) * 0x9E3779B97F4A7C15ull;
        if (!key.text.empty()) h ^= std::hash<std::string>()(key.text);
        h = (h ^ h >> 33) * 0xFF51AFD7ED558CCDull;   // MurmurHash3's finalizer
        h = (h ^ h >> 33) * 0xC4CEB9FE1A85EC53ull;
        return static_cast<size_t>(h ^ h >> 33);
    }
};

} // namespace Zepra::Builtins
