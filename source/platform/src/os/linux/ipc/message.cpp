// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file message.cpp
 * @brief Message types, encoding and strict parsing
 */

#include "message.hpp"

namespace Zepra::Ipc {

namespace {

constexpr uint32_t kMagic = 0x3149505A;   // "ZPI1"
constexpr uint32_t kSmall = 1024;         // fixed fields only
constexpr uint32_t kText = 16 * 1024;     // a title, a console line, a URL with its fields
constexpr uint32_t kFull = kMaxPayloadSize;

constexpr Side kBrowser = Side::Browser;
constexpr Side kPage = Side::Page;
constexpr Pipe kEvents = Pipe::Events;
constexpr Pipe kRpc = Pipe::Rpc;

constexpr MessageRule kRules[] = {
    {MessageType::Hello, "Hello", kBrowser, kEvents, kSmall, false},
    {MessageType::Lock, "Lock", kBrowser, kEvents, kText, false},
    {MessageType::Commit, "Commit", kBrowser, kEvents, kFull, false},
    {MessageType::BodyChunk, "BodyChunk", kBrowser, kEvents, kFull, false},
    {MessageType::Input, "Input", kBrowser, kEvents, kText, false},
    {MessageType::Resize, "Resize", kBrowser, kEvents, kSmall, false},
    {MessageType::Visibility, "Visibility", kBrowser, kEvents, kSmall, false},
    {MessageType::SurfaceBuffer, "SurfaceBuffer", kBrowser, kEvents, kSmall, true},
    {MessageType::FontData, "FontData", kBrowser, kEvents, kText, true},
    {MessageType::ZoneData, "ZoneData", kBrowser, kEvents, kSmall, true},
    {MessageType::StorageChanged, "StorageChanged", kBrowser, kEvents, kFull, false},
    {MessageType::FrameTree, "FrameTree", kBrowser, kEvents, kFull, false},
    {MessageType::PostedMessage, "PostedMessage", kBrowser, kEvents, kFull, false},
    {MessageType::Find, "Find", kBrowser, kEvents, kText, false},
    {MessageType::Unload, "Unload", kBrowser, kEvents, kSmall, false},
    {MessageType::FrameDone, "FrameDone", kBrowser, kEvents, kSmall, false},
    {MessageType::Environment, "Environment", kBrowser, kEvents, kSmall, false},
    {MessageType::ShowEntry, "ShowEntry", kBrowser, kEvents, kFull, false},
    {MessageType::EditCommand, "EditCommand", kBrowser, kEvents, kText, false},

    {MessageType::Ready, "Ready", kPage, kEvents, kSmall, false},
    {MessageType::FrameReady, "FrameReady", kPage, kEvents, kSmall, false},
    {MessageType::Title, "Title", kPage, kEvents, kText, false},
    {MessageType::Cursor, "Cursor", kPage, kEvents, kSmall, false},
    {MessageType::Tint, "Tint", kPage, kEvents, kSmall, false},
    {MessageType::ScrollState, "ScrollState", kPage, kEvents, kSmall, false},
    {MessageType::UnhandledKey, "UnhandledKey", kPage, kEvents, kSmall, false},
    {MessageType::InputAck, "InputAck", kPage, kEvents, kSmall, false},
    {MessageType::Console, "Console", kPage, kEvents, kText, false},
    {MessageType::FaviconBitmap, "FaviconBitmap", kPage, kEvents, kFull, false},
    {MessageType::NavigateRequest, "NavigateRequest", kPage, kEvents, kFull, false},
    {MessageType::PopupRequest, "PopupRequest", kPage, kEvents, kText, false},
    {MessageType::FrameCreated, "FrameCreated", kPage, kEvents, kText, false},
    {MessageType::FrameGeometry, "FrameGeometry", kPage, kEvents, kText, false},
    {MessageType::PostMessage, "PostMessage", kPage, kEvents, kFull, false},
    {MessageType::HistoryUpdate, "HistoryUpdate", kPage, kEvents, kFull, false},
    {MessageType::StorageWrite, "StorageWrite", kPage, kEvents, kFull, false},
    {MessageType::AudioRequest, "AudioRequest", kPage, kEvents, kFull, false},
    {MessageType::HistoryTraverse, "HistoryTraverse", kPage, kEvents, kSmall, false},
    {MessageType::CopyText, "CopyText", kPage, kEvents, kSmall, false},
    {MessageType::LoadState, "LoadState", kPage, kEvents, kSmall, false},
    {MessageType::DocumentGone, "DocumentGone", kPage, kEvents, kSmall, false},

    {MessageType::Fetch, "Fetch", kPage, kRpc, kFull, false},
    {MessageType::FetchCancel, "FetchCancel", kPage, kRpc, kSmall, false},
    {MessageType::CookieGet, "CookieGet", kPage, kRpc, kText, false},
    {MessageType::CookieSet, "CookieSet", kPage, kRpc, kText, false},
    {MessageType::StorageSnapshot, "StorageSnapshot", kPage, kRpc, kSmall, false},
    {MessageType::IdbOp, "IdbOp", kPage, kRpc, kFull, false},
    {MessageType::FontQuery, "FontQuery", kPage, kRpc, kText, false},
    {MessageType::ClipboardRead, "ClipboardRead", kPage, kRpc, kSmall, false},
    {MessageType::ClipboardWrite, "ClipboardWrite", kPage, kRpc, kFull, false},
    {MessageType::Dialog, "Dialog", kPage, kRpc, kText, false},
    {MessageType::WebSocketOpen, "WebSocketOpen", kPage, kRpc, kText, false},
    {MessageType::EventSourceOpen, "EventSourceOpen", kPage, kRpc, kText, false},
    {MessageType::LockRequest, "LockRequest", kPage, kRpc, kText, false},
    {MessageType::BodyRead, "BodyRead", kPage, kRpc, kSmall, false},
    {MessageType::UploadChunk, "UploadChunk", kPage, kRpc, kFull, false},
    {MessageType::FrameDocument, "FrameDocument", kPage, kRpc, kFull, false},
    {MessageType::LocalDocument, "LocalDocument", kPage, kRpc, kSmall, false},
    {MessageType::StorageOp, "StorageOp", kPage, kRpc, kFull, false},
    {MessageType::DocumentPolicies, "DocumentPolicies", kPage, kRpc, kFull, false},

    {MessageType::Reply, "Reply", kBrowser, kRpc, kFull, false},
};

constexpr bool rulesAreSound() {
    for (const MessageRule& rule : kRules) {
        if (static_cast<size_t>(rule.type) >= kMessageTypeLimit || rule.maxPayload > kMaxPayloadSize) return false;
        if (rule.carriesDescriptor && rule.sender == Side::Page) return false;
    }
    return true;
}
static_assert(rulesAreSound(), "a page process never sends descriptors, and every type fits the set and the packet");

void putNumber(std::vector<uint8_t>& out, uint64_t value, int size) {
    for (int i = 0; i < size; ++i) out.push_back(static_cast<uint8_t>(value >> (8 * i)));
}

uint64_t getNumber(std::span<const uint8_t> bytes) {
    uint64_t value = 0;
    for (size_t i = 0; i < bytes.size(); ++i) value |= static_cast<uint64_t>(bytes[i]) << (8 * i);
    return value;
}

} // namespace

const MessageRule* ruleFor(uint16_t type) {
    for (const MessageRule& rule : kRules)
        if (static_cast<uint16_t>(rule.type) == type) return &rule;
    return nullptr;
}

TypeSet acceptedTypes(Side receiver, Pipe pipe, LockKind lock) {
    TypeSet types;
    for (const MessageRule& rule : kRules)
        if (rule.sender != receiver && rule.pipe == pipe) types.set(static_cast<size_t>(rule.type));
    const auto refuse = [&](MessageType type) { types.reset(static_cast<size_t>(type)); };
    if (receiver == Side::Browser && lock != LockKind::Web) {
        refuse(MessageType::CookieGet);
        refuse(MessageType::CookieSet);
    }
    if (receiver == Side::Browser && lock == LockKind::Opaque) {
        refuse(MessageType::StorageSnapshot);
        refuse(MessageType::StorageWrite);
        refuse(MessageType::StorageOp);
        refuse(MessageType::IdbOp);
        refuse(MessageType::LockRequest);
    }
    return types;
}

const char* describe(ParseError error) {
    switch (error) {
        case ParseError::None: return "no error";
        case ParseError::TooShort: return "shorter than a header";
        case ParseError::TooLong: return "longer than a message may be";
        case ParseError::BadMagic: return "wrong magic number";
        case ParseError::BadReserved: return "reserved field not zero";
        case ParseError::BadLength: return "length field does not match the packet";
        case ParseError::UnknownType: return "unknown message type";
        case ParseError::RefusedType: return "message type not accepted here";
        case ParseError::PayloadTooLarge: return "payload larger than its type allows";
        case ParseError::BadSequence: return "wrong sequence number";
    }
    return "unknown error";
}

std::vector<uint8_t> encodeMessage(MessageType type, uint64_t sequence, std::span<const uint8_t> payload) {
    std::vector<uint8_t> out;
    const MessageRule* rule = ruleFor(static_cast<uint16_t>(type));
    if (!rule || payload.size() > rule->maxPayload) return out;
    out.reserve(kHeaderSize + payload.size());
    putNumber(out, kMagic, 4);
    putNumber(out, static_cast<uint16_t>(type), 2);
    putNumber(out, 0, 2);
    putNumber(out, payload.size(), 4);
    putNumber(out, sequence, 8);
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

ParseError parseMessage(std::span<const uint8_t> bytes, const TypeSet& accepted, uint64_t expectedSequence,
                        Message& out) {
    if (bytes.size() < kHeaderSize) return ParseError::TooShort;
    if (bytes.size() > kMaxMessageSize) return ParseError::TooLong;
    if (getNumber(bytes.subspan(0, 4)) != kMagic) return ParseError::BadMagic;
    const auto type = static_cast<uint16_t>(getNumber(bytes.subspan(4, 2)));
    if (getNumber(bytes.subspan(6, 2)) != 0) return ParseError::BadReserved;
    const std::span<const uint8_t> payload = bytes.subspan(kHeaderSize);
    if (getNumber(bytes.subspan(8, 4)) != payload.size()) return ParseError::BadLength;
    const MessageRule* rule = ruleFor(type);
    if (!rule) return ParseError::UnknownType;
    if (!accepted.test(type)) return ParseError::RefusedType;
    if (payload.size() > rule->maxPayload) return ParseError::PayloadTooLarge;
    const uint64_t sequence = getNumber(bytes.subspan(12, 8));
    if (sequence != expectedSequence) return ParseError::BadSequence;

    out.type = rule->type;
    out.sequence = sequence;
    out.payload.assign(payload.begin(), payload.end());
    out.descriptor.reset();
    return ParseError::None;
}

bool isValidUtf8(std::string_view text) {
    size_t i = 0;
    while (i < text.size()) {
        const auto lead = static_cast<uint8_t>(text[i]);
        if (lead < 0x80) {
            ++i;
            continue;
        }
        size_t more = 0;
        uint32_t code = 0, least = 0;
        if (lead >= 0xC2 && lead <= 0xDF) more = 1, code = lead & 0x1Fu, least = 0x80;
        else if ((lead & 0xF0) == 0xE0) more = 2, code = lead & 0x0Fu, least = 0x800;
        else if (lead >= 0xF0 && lead <= 0xF4) more = 3, code = lead & 0x07u, least = 0x10000;
        else return false;
        if (text.size() - i <= more) return false;
        for (size_t k = 1; k <= more; ++k) {
            const auto next = static_cast<uint8_t>(text[i + k]);
            if ((next & 0xC0) != 0x80) return false;
            code = (code << 6) | (next & 0x3Fu);
        }
        if (code < least || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF)) return false;
        i += more + 1;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Payload fields
// ---------------------------------------------------------------------------

void Writer::number(uint64_t value, int size) {
    if (!ok_ || kMaxPayloadSize - payload_.size() < static_cast<size_t>(size)) {
        ok_ = false;
        return;
    }
    putNumber(payload_, value, size);
}

Writer& Writer::u8(uint8_t value) { return number(value, 1), *this; }
Writer& Writer::u32(uint32_t value) { return number(value, 4), *this; }
Writer& Writer::u64(uint64_t value) { return number(value, 8), *this; }

Writer& Writer::bytes(std::span<const uint8_t> value) {
    if (!ok_ || value.size() > kMaxPayloadSize || kMaxPayloadSize - payload_.size() < value.size() + 4) {
        ok_ = false;
        return *this;
    }
    putNumber(payload_, value.size(), 4);
    payload_.insert(payload_.end(), value.begin(), value.end());
    return *this;
}

Writer& Writer::string(std::string_view value) {
    if (!isValidUtf8(value)) {
        ok_ = false;
        return *this;
    }
    return bytes({reinterpret_cast<const uint8_t*>(value.data()), value.size()});
}

std::span<const uint8_t> Reader::take(size_t size) {
    if (!ok_ || left_.size() < size) {
        ok_ = false;
        return {};
    }
    const std::span<const uint8_t> taken = left_.first(size);
    left_ = left_.subspan(size);
    return taken;
}

uint64_t Reader::number(size_t size) { return getNumber(take(size)); }

bool Reader::boolean() {
    const uint8_t value = u8();
    if (value > 1) ok_ = false;
    return ok_ && value == 1;
}

std::vector<uint8_t> Reader::bytes(size_t most) {
    const uint32_t size = u32();
    if (size > most) ok_ = false;
    const std::span<const uint8_t> taken = take(size);
    return {taken.begin(), taken.end()};
}

std::string Reader::string(size_t most) {
    const uint32_t size = u32();
    if (size > most) ok_ = false;
    const std::span<const uint8_t> taken = take(size);
    std::string text(taken.begin(), taken.end());
    if (!isValidUtf8(text)) {
        ok_ = false;
        text.clear();
    }
    return text;
}

} // namespace Zepra::Ipc
