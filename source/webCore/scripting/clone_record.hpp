// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file clone_record.hpp
 * @brief A structured-serialized value (HTML 2.7) as a record in memory
 *
 * The record is tied to no realm and names no engine type, so the browser can
 * hold one without a VM. worker_bindings.cpp makes it from a script value and
 * makes a value from it; clone_codec.hpp turns it into bytes and back.
 *
 * It is for the two ends of one process: a worker's messages, postMessage(),
 * structuredClone(). What rests in the browser or may leave the process is
 * bytes (ClonedMessage, HistoryRecord::state), a type of its own.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Zepra::WebCore {

struct SNode {
    // The numbers are part of the byte format: new kinds go at the end
    enum class Kind : uint8_t {
        Undefined, Null, Boolean, Number, String, BigInt, Object, Array, Date, RegExp, Map, Set,
        ArrayBuffer, TypedArray, DataView, Error, Blob, NumberBox, BooleanBox, StringBox,
        Transferred   // the transfer list's object number `length`
    };
    Kind kind = Kind::Undefined;
    double number = 0;
    bool boolean = false;
    std::string text;    // string, BigInt digits, regexp source, error name, blob bytes
    std::string text2;   // regexp flags, error message, blob type
    std::string text3;   // error stack, file name
    std::vector<std::pair<std::string, uint32_t>> props;   // named properties
    std::vector<uint32_t> items;                           // elements, entries, a view's buffer
    std::shared_ptr<std::vector<uint8_t>> bytes;           // ArrayBuffer contents
    uint8_t subtype = 0;                                   // TypedArrayType; 1 for a DOMException
    uint64_t offset = 0;   // a view's byte offset, a file's lastModified
    uint64_t length = 0;   // a view's, a sparse array's (0: every element is in items)
    bool isFile = false;
};

/// In an Array node's items: no element here (a hole), instead of a node index
constexpr uint32_t kHoleItem = UINT32_MAX;

/// How deep values nest: the root is level 0. Both ends recurse, so both keep to it
constexpr size_t kMaxCloneDepth = 512;

/// The largest File.lastModified: the last double in WebIDL's long long
constexpr uint64_t kMaxLastModified = 9223372036854774784;

/**
 * A serialized value: nodes[0] is the root; nodes refer to each other by
 * index. They are numbered as the serializer meets them, depth first, and
 * only objects are referred to twice.
 */
struct Serialized {
    std::vector<SNode> nodes;
};

using ClonedRecord = std::shared_ptr<const Serialized>;

/// The array index `key` is ("17", not "017"), or UINT32_MAX, which is none.
/// Properties are listed with these first, ascending (ECMA-262 10.1.11.1).
inline uint32_t arrayIndexOf(std::string_view key) {
    if (key.empty() || key.size() > 10 || (key.size() > 1 && key[0] == '0')) return UINT32_MAX;
    uint64_t index = 0;
    for (char c : key) {
        if (c < '0' || c > '9') return UINT32_MAX;
        index = index * 10 + static_cast<uint64_t>(c - '0');
    }
    return index < UINT32_MAX ? static_cast<uint32_t>(index) : UINT32_MAX;
}

} // namespace Zepra::WebCore
