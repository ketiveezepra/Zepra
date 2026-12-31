// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file clone_codec.hpp
 * @brief Structured-serialized values as bytes, and back
 *
 * For values that rest in the browser or pass through it: history.state and
 * BroadcastChannel messages. decodeClone() does not trust its input: it
 * accepts exactly the bytes encodeClone() writes, and refuses records the
 * serializer never makes. A record has one spelling. (A value may have two
 * records: an array can be written as a sparse one though it has no holes.)
 * No script engine, VM or system call is used here.
 *
 * The format. Integers are little-endian and of fixed size: each has one
 * spelling, with no rule for the reader to check (as varints would need).
 *   "ZCLN", version (u8), number of nodes (u32), then each node:
 *   its kind (u8), then by kind
 *     Undefined, Null            nothing
 *     Boolean, BooleanBox        u8, 0 or 1
 *     Number, NumberBox, Date    the double's 64 bits; NaN has one form
 *     String, StringBox, BigInt  text
 *     Object                     properties
 *     Array                      length (u32) when sparse, else 0; items; properties
 *     RegExp                     source, flags
 *     Map, Set                   items (a Map's: key, value, key, value, ...)
 *     ArrayBuffer                text (any bytes)
 *     TypedArray                 element type (u8), buffer (u32), offset (u64), length (u64)
 *     DataView                   buffer (u32), offset (u64), length (u64)
 *     Error                      u8, 1 for a DOMException; name, message, stack
 *     Blob                       u8, 1 for a File; text (any bytes), type; a File: name, lastModified (u64)
 *     Transferred                position in the transfer list (u32)
 *   text: its size (u32), then the bytes, which are WTF-8 (UTF-8 and lone
 *   surrogates, in the one form the engine has for them)
 *   items: their number (u32), then node numbers (u32); kHoleItem for a hole
 *   properties: their number (u32), then for each its key (text) and node
 *   (u32); keys that are array indices first, ascending
 */

#pragma once

#include "scripting/clone_record.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace Zepra::WebCore {

struct CloneLimits {
    size_t maxBytes = 0;
    /// A node takes some 200 bytes in memory and as few as 5 encoded: without
    /// a limit of their own, many small ones would cost the reader 40 times
    /// the message's size. Named properties, some 40 bytes each, are counted
    /// by themselves against the same number.
    size_t maxNodes = 0;
    /// Objects sent along with the message (its Transferred nodes name them)
    size_t transferred = 0;
};

/// history.state: the browser keeps one for each entry, so the limit is
/// Firefox's 16 MiB. Pages keep a few KB there. (A tab has at most 100
/// entries, JointHistory::kMostSteps: 1.6 GiB at the worst.)
constexpr CloneLimits kHistoryStateLimits{size_t(16) << 20, size_t(1) << 20};
/// A BroadcastChannel message: gone once delivered, and pages do send files
/// this way, whose bytes are part of the message. Sending takes three times
/// its size for a moment, and a script may use 1 GiB more than it started with.
constexpr CloneLimits kChannelMessageLimits{size_t(256) << 20, size_t(4) << 20};

/// The digits of a message's BigInts, each number's squared and added up:
/// what converting them costs. One number may have about 63,000 digits.
constexpr uint64_t kMaxBigIntWork = 4'000'000'000;

/// The bytes of all RegExp sources in a message. The receiver compiles them,
/// and a few bytes (\p{L}) can take a thousand times their size.
constexpr size_t kMaxRegExpSource = size_t(256) << 10;

/// How many TypedArrayType there are (this file knows no engine type)
constexpr size_t kCloneElementTypes = 12;
constexpr uint8_t kCloneFormatVersion = 1;

struct EncodedClone {
    enum class Outcome : uint8_t {
        Ok,
        TooLarge,    ///< over the limits
        NotARecord,  ///< no record the serializer makes: decodeClone() would refuse it
    };
    Outcome outcome = Outcome::Ok;
    std::string bytes;   ///< empty unless Ok
};

/// `record` as bytes that decodeClone() takes under the same limits
EncodedClone encodeClone(const Serialized& record, const CloneLimits& limits);

/// Reads `bytes` into `out`. False when they are not exactly what
/// encodeClone() writes, or over the limits; `out` is unchanged then.
bool decodeClone(std::string_view bytes, Serialized& out, const CloneLimits& limits);

} // namespace Zepra::WebCore
