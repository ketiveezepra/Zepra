// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file clone_codec.cpp
 * @brief The byte format of structured-serialized values (see clone_codec.hpp)
 *
 * Reading has two steps: the bytes into nodes (Reader), which finds what is
 * cut short or spelled in another way, then RecordCheck, which finds nodes
 * the serializer never makes. Writing runs the same check first, so a sender
 * learns at once what no receiver would take.
 */

#include "scripting/clone_codec.hpp"

#include "runtime/objects/string_utf16.hpp"   // text functions only, no engine

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <tuple>
#include <utility>
#include <vector>

namespace Zepra::WebCore {

namespace {

using Kind = SNode::Kind;

constexpr char kMagic[] = {'Z', 'C', 'L', 'N'};
constexpr size_t kHeaderSize = sizeof(kMagic) + 1 + 4;
constexpr uint64_t kNaNBits = 0x7FF8000000000000;
constexpr double kMaxTime = 8.64e15;                  // ECMA-262 21.4.1.1
constexpr uint64_t kMaxArrayLength = 0xFFFFFFFF;

/// WTF-8 in its one form: shortest sequences, up to U+10FFFF, and no lead
/// surrogate right before a trail one (that pair is a 4-byte character)
bool isWtf8(std::string_view text) {
    if (Runtime::Utf16::isAscii(text.data(), text.size())) return true;
    const auto byte = [&](size_t i) { return static_cast<unsigned char>(text[i]); };
    bool afterLead = false;
    for (size_t i = 0; i < text.size();) {
        const unsigned char first = byte(i);
        if (first < 0x80) {
            ++i;
            afterLead = false;
            continue;
        }
        const size_t size = first >= 0xC2 && first <= 0xDF ? 2 : (first & 0xF0) == 0xE0 ? 3
                          : first >= 0xF0 && first <= 0xF4 ? 4 : 0;
        if (size == 0 || text.size() - i < size) return false;
        uint32_t code = first & (0x7Fu >> size);
        for (size_t k = 1; k < size; ++k) {
            if ((byte(i + k) & 0xC0) != 0x80) return false;
            code = code << 6 | (byte(i + k) & 0x3Fu);
        }
        if ((size == 3 && code < 0x800) || (size == 4 && (code < 0x10000 || code > 0x10FFFF))) return false;
        if (afterLead && Runtime::Utf16::isTrailSurrogate(code)) return false;
        afterLead = Runtime::Utf16::isLeadSurrogate(code);
        i += size;
    }
    return true;
}

/// Property names the engine keeps symbols and private fields under: a page
/// that could name one would reach into the receiver's objects
bool isReservedKey(std::string_view key) {
    return key.substr(0, 9) == "@@symbol:" || key.substr(0, 10) == "@@private:";
}

/// Integers as BigInt.prototype.toString() writes them
bool isBigIntText(std::string_view digits) {
    if (digits == "0") return true;
    if (!digits.empty() && digits[0] == '-') digits.remove_prefix(1);
    if (digits.empty() || digits[0] == '0') return false;
    return std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; });
}

bool areRegExpFlags(std::string_view flags) {
    constexpr std::string_view known = "dgimsuvy";
    for (size_t i = 0; i < flags.size(); ++i) {
        if (known.find(flags[i]) == std::string_view::npos || flags.find(flags[i]) != i) return false;
    }
    return flags.find('u') == std::string_view::npos || flags.find('v') == std::string_view::npos;
}

/// What DateObject keeps: whole milliseconds in range and no -0, or NaN
bool isTimeValue(double time) {
    if (std::isnan(time)) return true;
    return std::fabs(time) <= kMaxTime && std::trunc(time) == time && !(time == 0 && std::signbit(time));
}

size_t elementSize(uint8_t type) {
    // Int8 Uint8 Uint8Clamped Int16 Uint16 Int32 Uint32 Float32 Float64 BigInt64 BigUint64 Float16
    static constexpr uint8_t sizes[kCloneElementTypes] = {1, 1, 1, 2, 2, 4, 4, 4, 8, 8, 8, 2};
    return sizes[type];
}

bool isPrimitive(Kind kind) { return kind <= Kind::BigInt; }

// ============================================================================
// Whether the serializer could have made a record
// ============================================================================

class RecordCheck {
public:
    RecordCheck(const std::vector<SNode>& nodes, const CloneLimits& limits)
        : nodes_(nodes), limits_(limits) {}

    // Walks the record as the serializer made it and the deserializer will
    // rebuild it: depth first, a node's children in their order. Each node is
    // entered once, where it is first named, so the walk is linear, and its
    // stack is as deep as the deserializer's recursion gets.
    bool run() {
        if (nodes_.empty() || !checkNode(0)) return false;
        met_ = 1;
        path_.push_back({0, 0});
        while (!path_.empty()) {
            const uint32_t node = path_.back().node;
            const size_t child = path_.back().child;
            if (child == childCount(nodes_[node])) {
                path_.pop_back();
                continue;
            }
            ++path_.back().child;
            if (!meet(nodes_[node], child)) return false;
        }
        return met_ == nodes_.size();   // else some node is named by none
    }

private:
    struct Place {
        uint32_t node;
        size_t child;
    };

    static size_t childCount(const SNode& n) { return n.items.size() + n.props.size(); }
    static uint32_t childOf(const SNode& n, size_t i) {
        return i < n.items.size() ? n.items[i] : n.props[i - n.items.size()].second;
    }

    bool meet(const SNode& parent, size_t child) {
        const uint32_t index = childOf(parent, child);
        if (index == kHoleItem) return parent.kind == Kind::Array && child < parent.items.size();
        // New nodes come in the order of their numbers; each primitive is new
        const bool isNew = index == met_;
        if (index > met_ || index >= nodes_.size()) return false;
        if (!isNew && isPrimitive(nodes_[index].kind)) return false;
        if (parent.kind == Kind::TypedArray || parent.kind == Kind::DataView) {
            if (!checkView(parent, nodes_[index])) return false;
        }
        if (!isNew) return true;
        if (path_.size() > kMaxCloneDepth || !checkNode(index)) return false;
        ++met_;
        if (childCount(nodes_[index]) > 0) path_.push_back({index, 0});
        return true;
    }

    // The node by itself
    bool checkNode(uint32_t index) {
        const SNode& n = nodes_[index];
        const bool list = n.kind == Kind::Array || n.kind == Kind::Map || n.kind == Kind::Set;
        const bool view = n.kind == Kind::TypedArray || n.kind == Kind::DataView;
        if (!n.props.empty() && n.kind != Kind::Object && n.kind != Kind::Array) return false;
        if (n.items.size() != (view ? 1 : 0) && !list) return false;
        switch (n.kind) {
        case Kind::Undefined:
        case Kind::Null:
        case Kind::Boolean:
        case Kind::Number:
        case Kind::String:
        case Kind::DataView:
        case Kind::ArrayBuffer:
        case Kind::NumberBox:
        case Kind::BooleanBox:
        case Kind::StringBox:
            return true;
        case Kind::BigInt: {
            const uint64_t digits = n.text.size();
            if (digits * digits > kMaxBigIntWork - bigIntWork_) return false;
            bigIntWork_ += digits * digits;
            return isBigIntText(n.text);
        }
        case Kind::Object: return checkKeys(n);
        case Kind::Array: return checkArray(n);
        case Kind::Date: return isTimeValue(n.number);
        case Kind::RegExp:
            if (n.text.size() > kMaxRegExpSource - regExpSource_) return false;
            regExpSource_ += n.text.size();
            return !n.text.empty() && areRegExpFlags(n.text2);
        case Kind::Map: return n.items.size() % 2 == 0 && checkEntries(n, 2);
        case Kind::Set: return checkEntries(n, 1);
        case Kind::TypedArray: return n.subtype < kCloneElementTypes;
        case Kind::Error: return n.subtype <= 1;
        case Kind::Blob:   // (the time comes from a double)
            return !n.isFile || (n.offset <= kMaxLastModified && static_cast<uint64_t>(static_cast<double>(n.offset)) == n.offset);
        case Kind::Transferred: {
            if (n.length >= limits_.transferred) return false;
            // An object is written once, so its position comes once
            if (transferred_.empty()) transferred_.resize(limits_.transferred, false);
            if (transferred_[static_cast<size_t>(n.length)]) return false;
            transferred_[static_cast<size_t>(n.length)] = true;
            return true;
        }
        }
        return false;
    }

    static bool checkView(const SNode& view, const SNode& buffer) {
        const uint64_t size = view.kind == Kind::TypedArray ? elementSize(view.subtype) : 1;
        if (view.offset % size != 0) return false;
        // How long a transferred buffer is shows when it is there: the
        // deserializer checks then. Here only that the sum cannot overflow.
        const uint64_t available = buffer.kind == Kind::ArrayBuffer ? (buffer.bytes ? buffer.bytes->size() : 0)
                                 : buffer.kind == Kind::Transferred ? uint64_t(1) << 53
                                                                    : 0;
        if (buffer.kind != Kind::ArrayBuffer && buffer.kind != Kind::Transferred) return false;
        return view.offset <= available && view.length <= (available - view.offset) / size;
    }

    static bool checkArray(const SNode& n) {
        // A sparse array has its elements among the properties, a dense one none
        if (n.length > kMaxArrayLength || (n.length > 0 && !n.items.empty())) return false;
        for (const auto& prop : n.props) {
            if (prop.first == "length") return false;
            const uint32_t index = arrayIndexOf(prop.first);
            if (index != UINT32_MAX && index >= n.length) return false;
        }
        return checkKeys(n);
    }

    // Indices first and ascending, no key twice, and none of the engine's own
    static bool checkKeys(const SNode& n) {
        std::vector<std::string_view> names;
        uint64_t nextIndex = 0;   // the least the next index may be
        for (const auto& prop : n.props) {
            if (isReservedKey(prop.first)) return false;
            const uint32_t index = arrayIndexOf(prop.first);
            if (index == UINT32_MAX) {
                names.push_back(prop.first);
                continue;
            }
            if (index < nextIndex || !names.empty()) return false;
            nextIndex = uint64_t(index) + 1;
        }
        std::sort(names.begin(), names.end());
        return std::adjacent_find(names.begin(), names.end()) == names.end();
    }

    // No Map key and no Set member twice (SameValueZero), and none is -0:
    // the collections store +0
    bool checkEntries(const SNode& n, size_t step) const {
        std::vector<std::tuple<Kind, uint64_t, std::string_view>> keys;
        keys.reserve(n.items.size() / step);
        for (size_t i = 0; i < n.items.size(); i += step) {
            const uint32_t index = n.items[i];
            if (index >= nodes_.size()) return false;
            const SNode& key = nodes_[index];
            uint64_t bits = 0;
            if (key.kind == Kind::Number) {
                if (key.number == 0 && std::signbit(key.number)) return false;
                if (std::isnan(key.number)) bits = kNaNBits;
                else std::memcpy(&bits, &key.number, sizeof(bits));
            } else if (key.kind == Kind::Boolean) {
                bits = key.boolean ? 1 : 0;
            } else if (!isPrimitive(key.kind)) {
                bits = index;
            }
            const bool hasText = key.kind == Kind::String || key.kind == Kind::BigInt;
            keys.emplace_back(key.kind, bits, hasText ? std::string_view(key.text) : std::string_view());
        }
        std::sort(keys.begin(), keys.end());
        return std::adjacent_find(keys.begin(), keys.end()) == keys.end();
    }

    const std::vector<SNode>& nodes_;
    const CloneLimits& limits_;
    std::vector<Place> path_;   // from the root to the node being walked
    uint32_t met_ = 0;          // nodes met so far: the number the next new one has
    uint64_t bigIntWork_ = 0;
    size_t regExpSource_ = 0;
    std::vector<bool> transferred_;
};

// ============================================================================
// Bytes to nodes
// ============================================================================

class Reader {
public:
    Reader(std::string_view bytes, size_t maxProps) : in_(bytes), propsLeft_(maxProps) {}

    bool header(uint32_t& nodes) {
        if (in_.size() < kHeaderSize || std::memcmp(in_.data(), kMagic, sizeof(kMagic)) != 0) return false;
        in_.remove_prefix(sizeof(kMagic));
        uint8_t version = 0;
        return u8(version) && version == kCloneFormatVersion && u32(nodes);
    }
    bool atEnd() const { return in_.empty(); }

    bool node(SNode& n) {
        uint8_t kind = 0;
        if (!u8(kind)) return false;
        n.kind = static_cast<Kind>(kind);   // one that does not exist is refused below
        switch (n.kind) {
        case Kind::Undefined:
        case Kind::Null: return true;
        case Kind::Boolean:
        case Kind::BooleanBox: return flag(n.boolean);
        case Kind::Number:
        case Kind::NumberBox:
        case Kind::Date: return number(n.number);
        case Kind::String:
        case Kind::StringBox:
        case Kind::BigInt: return text(n.text);
        case Kind::Object: return props(n);
        case Kind::Array: {
            uint32_t length = 0;
            if (!u32(length)) return false;
            n.length = length;
            return items(n) && props(n);
        }
        case Kind::RegExp: return text(n.text) && text(n.text2);
        case Kind::Map:
        case Kind::Set: return items(n);
        case Kind::ArrayBuffer: {
            std::string_view data;
            if (!block(data)) return false;
            n.bytes = std::make_shared<std::vector<uint8_t>>(data.begin(), data.end());
            return true;
        }
        case Kind::TypedArray: return u8(n.subtype) && view(n);
        case Kind::DataView: return view(n);
        case Kind::Error: return u8(n.subtype) && text(n.text) && text(n.text2) && text(n.text3);
        case Kind::Blob: {
            std::string_view data;
            if (!flag(n.isFile) || !block(data)) return false;
            n.text.assign(data);
            return text(n.text2) && (!n.isFile || (text(n.text3) && u64(n.offset)));
        }
        case Kind::Transferred: {
            uint32_t position = 0;
            if (!u32(position)) return false;
            n.length = position;
            return true;
        }
        }
        return false;
    }

private:
    bool take(size_t size, std::string_view& out) {
        if (in_.size() < size) return false;
        out = in_.substr(0, size);
        in_.remove_prefix(size);
        return true;
    }
    template <typename T>
    bool integer(T& out) {
        std::string_view data;
        if (!take(sizeof(T), data)) return false;
        uint64_t value = 0;
        for (size_t i = 0; i < sizeof(T); ++i) value |= uint64_t(static_cast<unsigned char>(data[i])) << (8 * i);
        out = static_cast<T>(value);
        return true;
    }
    bool u8(uint8_t& out) { return integer(out); }
    bool u32(uint32_t& out) { return integer(out); }
    bool u64(uint64_t& out) { return integer(out); }
    bool flag(bool& out) {
        uint8_t value = 0;
        if (!u8(value) || value > 1) return false;
        out = value == 1;
        return true;
    }
    // The engine keeps pointers in the payloads of other NaNs (value.hpp): one
    // that came in as a number would be a forged object
    bool number(double& out) {
        uint64_t bits = 0;
        if (!u64(bits)) return false;
        std::memcpy(&out, &bits, sizeof(out));
        return !std::isnan(out) || bits == kNaNBits;
    }
    bool block(std::string_view& out) {
        uint32_t size = 0;
        return u32(size) && take(size, out);
    }
    bool text(std::string& out) {
        std::string_view data;
        if (!block(data) || !isWtf8(data)) return false;
        out.assign(data);
        return true;
    }
    // A number of things is believed only when the input has room for them all
    bool count(uint32_t& out, size_t eachAtLeast) { return u32(out) && out <= in_.size() / eachAtLeast; }
    bool items(SNode& n) {
        uint32_t size = 0;
        if (!count(size, 4)) return false;
        n.items.resize(size);
        for (uint32_t& item : n.items) {
            if (!u32(item)) return false;
        }
        return true;
    }
    bool props(SNode& n) {
        uint32_t size = 0;
        if (!count(size, 8) || size > propsLeft_) return false;
        propsLeft_ -= size;
        n.props.resize(size);
        for (auto& prop : n.props) {
            if (!text(prop.first) || !u32(prop.second)) return false;
        }
        return true;
    }
    bool view(SNode& n) {
        n.items.resize(1);
        return u32(n.items[0]) && u64(n.offset) && u64(n.length);
    }

    std::string_view in_;
    size_t propsLeft_;
};

// ============================================================================
// Nodes to bytes
// ============================================================================

/// The bytes a node takes, its texts as they are. No sum here can overflow:
/// each part of it is in memory already.
uint64_t encodedSize(const SNode& n) {
    const auto items = [&] { return 4 + 4 * uint64_t(n.items.size()); };
    const auto props = [&] {
        uint64_t size = 4;
        for (const auto& prop : n.props) size += 8 + uint64_t(prop.first.size());
        return size;
    };
    switch (n.kind) {
    case Kind::Undefined:
    case Kind::Null: return 1;
    case Kind::Boolean:
    case Kind::BooleanBox: return 2;
    case Kind::Number:
    case Kind::NumberBox:
    case Kind::Date: return 9;
    case Kind::String:
    case Kind::StringBox:
    case Kind::BigInt: return 5 + uint64_t(n.text.size());
    case Kind::Object: return 1 + props();
    case Kind::Array: return 5 + items() + props();
    case Kind::RegExp: return 9 + uint64_t(n.text.size()) + n.text2.size();
    case Kind::Map:
    case Kind::Set: return 1 + items();
    case Kind::ArrayBuffer: return 5 + uint64_t(n.bytes ? n.bytes->size() : 0);
    case Kind::TypedArray: return 22;
    case Kind::DataView: return 21;
    case Kind::Error: return 14 + uint64_t(n.text.size()) + n.text2.size() + n.text3.size();
    case Kind::Blob: return 10 + uint64_t(n.text.size()) + n.text2.size() + (n.isFile ? 12 + uint64_t(n.text3.size()) : 0);
    case Kind::Transferred: return 5;
    }
    return 1;
}

class Writer {
public:
    explicit Writer(size_t size) { out_.reserve(size); }

    void header(size_t nodes) {
        out_.append(kMagic, sizeof(kMagic));
        u8(kCloneFormatVersion);
        size32(nodes);
    }
    void node(const SNode& n) {
        u8(static_cast<uint8_t>(n.kind));
        switch (n.kind) {
        case Kind::Undefined:
        case Kind::Null: return;
        case Kind::Boolean:
        case Kind::BooleanBox: return u8(n.boolean ? 1 : 0);
        case Kind::Number:
        case Kind::NumberBox:
        case Kind::Date: return number(n.number);
        case Kind::String:
        case Kind::StringBox:
        case Kind::BigInt: return text(n.text);
        case Kind::Object: return props(n);
        case Kind::Array:
            size32(static_cast<size_t>(n.length));
            items(n);
            return props(n);
        case Kind::RegExp:
            text(n.text);
            return text(n.text2);
        case Kind::Map:
        case Kind::Set: return items(n);
        case Kind::ArrayBuffer: {
            const size_t size = n.bytes ? n.bytes->size() : 0;
            size32(size);
            if (size) out_.append(reinterpret_cast<const char*>(n.bytes->data()), size);
            return;
        }
        case Kind::TypedArray:
            u8(n.subtype);
            return view(n);
        case Kind::DataView: return view(n);
        case Kind::Error:
            u8(n.subtype);
            text(n.text);
            text(n.text2);
            return text(n.text3);
        case Kind::Blob:
            u8(n.isFile ? 1 : 0);
            size32(n.text.size());
            out_ += n.text;
            text(n.text2);
            if (n.isFile) {
                text(n.text3);
                integer(n.offset, 8);
            }
            return;
        case Kind::Transferred: return size32(static_cast<size_t>(n.length));
        }
    }

    /// Whether some text was written in another form than it had
    bool rewroteText() const { return rewroteText_; }
    std::string take() { return std::move(out_); }

private:
    void integer(uint64_t value, size_t size) {
        char bytes[8];
        for (size_t i = 0; i < size; ++i) bytes[i] = static_cast<char>(static_cast<unsigned char>(value >> (8 * i) & 0xFF));
        out_.append(bytes, size);
    }
    void u8(uint8_t value) { integer(value, 1); }
    void size32(size_t value) { integer(value, 4); }
    void number(double value) {
        uint64_t bits = kNaNBits;
        if (!std::isnan(value)) std::memcpy(&bits, &value, sizeof(bits));
        integer(bits, 8);
    }
    // The engine's strings can hold bytes that are no WTF-8 (what a server
    // sent, read with text()). Script sees each such byte as one code unit;
    // the text is written as the WTF-8 of what script sees.
    void text(const std::string& value) {
        if (isWtf8(value)) {
            size32(value.size());
            out_ += value;
            return;
        }
        rewroteText_ = true;
        const std::string form = Runtime::Utf16::fromUtf16(Runtime::Utf16::toUtf16(value));
        size32(form.size());
        out_ += form;
    }
    void items(const SNode& n) {
        size32(n.items.size());
        for (uint32_t item : n.items) integer(item, 4);
    }
    void props(const SNode& n) {
        size32(n.props.size());
        for (const auto& prop : n.props) {
            text(prop.first);
            integer(prop.second, 4);
        }
    }
    void view(const SNode& n) {
        integer(n.items[0], 4);
        integer(n.offset, 8);
        integer(n.length, 8);
    }

    std::string out_;
    bool rewroteText_ = false;
};

} // namespace

EncodedClone encodeClone(const Serialized& record, const CloneLimits& limits) {
    using Outcome = EncodedClone::Outcome;
    if (record.nodes.size() > limits.maxNodes) return {Outcome::TooLarge, {}};
    uint64_t size = kHeaderSize, bigIntWork = 0, regExpSource = 0, props = 0;
    for (const SNode& n : record.nodes) {
        size += encodedSize(n);
        props += n.props.size();
        if (n.kind == Kind::RegExp) regExpSource += n.text.size();
        if (n.kind == Kind::BigInt) {
            const uint64_t digits = std::min<uint64_t>(n.text.size(), UINT32_MAX);
            bigIntWork = std::min(kMaxBigIntWork + 1, bigIntWork + std::min(kMaxBigIntWork + 1, digits * digits));
        }
    }
    // (sizes are written in 32 bits, whatever the limit)
    const uint64_t most = std::min<uint64_t>(limits.maxBytes, UINT32_MAX);
    if (size > most || props > limits.maxNodes || bigIntWork > kMaxBigIntWork || regExpSource > kMaxRegExpSource) {
        return {Outcome::TooLarge, {}};
    }
    if (!RecordCheck(record.nodes, limits).run()) return {Outcome::NotARecord, {}};

    Writer writer(static_cast<size_t>(size));
    writer.header(record.nodes.size());
    for (const SNode& n : record.nodes) writer.node(n);
    const bool rewroteText = writer.rewroteText();
    EncodedClone made{Outcome::Ok, writer.take()};
    if (rewroteText) {
        // Longer than counted, and two keys may have become one
        if (made.bytes.size() > most) return {Outcome::TooLarge, {}};
        Serialized again;
        if (!decodeClone(made.bytes, again, limits)) return {Outcome::NotARecord, {}};
    }
    return made;
}

bool decodeClone(std::string_view bytes, Serialized& out, const CloneLimits& limits) {
    if (bytes.size() > limits.maxBytes) return false;
    Reader reader(bytes, limits.maxNodes);
    uint32_t count = 0;
    if (!reader.header(count) || count > limits.maxNodes) return false;
    // Each node takes a byte, and each but the root is named somewhere, in
    // four: a number the input has no room for allocates nothing
    if (count > (bytes.size() - kHeaderSize + 4) / 5) return false;
    std::vector<SNode> nodes(count);
    for (SNode& n : nodes) {
        if (!reader.node(n)) return false;
    }
    if (!reader.atEnd() || !RecordCheck(nodes, limits).run()) return false;
    out.nodes = std::move(nodes);
    return true;
}

} // namespace Zepra::WebCore
