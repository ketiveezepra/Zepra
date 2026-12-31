// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file message.hpp
 * @brief The messages between the browser and a page process: their types,
 *        their bytes and the checks a received one must pass
 *
 * One message is one SOCK_SEQPACKET packet of at most 64 KB:
 *
 *   magic u32 | type u16 | zero u16 | payload length u32 | sequence u64 | payload
 *
 * All numbers are little-endian. Payloads are written and read field by field
 * (Writer, Reader); no struct or pointer ever crosses. Nothing here trusts
 * the sender: a reader must treat every failure as a broken peer.
 */

#pragma once

#include "unique_fd.hpp"

#include <bitset>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Zepra::Ipc {

constexpr size_t kHeaderSize = 20;
constexpr size_t kMaxMessageSize = 64 * 1024;   // header included
constexpr size_t kMaxPayloadSize = kMaxMessageSize - kHeaderSize;
constexpr uint64_t kFirstSequence = 1;

/// The numbers are the wire format: add at the end of a group, never renumber
enum class MessageType : uint16_t {
    // Browser to page
    Hello = 1, Lock, Commit, BodyChunk, Input, Resize, Visibility, SurfaceBuffer, FontData, ZoneData,
    StorageChanged, FrameTree, PostedMessage, Find, Unload, FrameDone, Environment, ShowEntry, EditCommand,
    // Page to browser, not answered
    Ready = 40, FrameReady, Title, Cursor, Tint, ScrollState, UnhandledKey, InputAck, Console, FaviconBitmap,
    NavigateRequest, PopupRequest, FrameCreated, FrameGeometry, PostMessage, HistoryUpdate, StorageWrite,
    AudioRequest, HistoryTraverse, CopyText, LoadState, DocumentGone,
    // Page to browser, answered with Reply
    Fetch = 80, FetchCancel, CookieGet, CookieSet, StorageSnapshot, IdbOp, FontQuery, ClipboardRead,
    ClipboardWrite, Dialog, WebSocketOpen, EventSourceOpen, LockRequest, BodyRead, UploadChunk, FrameDocument,
    LocalDocument, StorageOp, DocumentPolicies,
    // Browser to page, the answer
    Reply = 110,
};
constexpr size_t kMessageTypeLimit = 128;
using TypeSet = std::bitset<kMessageTypeLimit>;

enum class Side { Browser, Page };
enum class Pipe { Events, Rpc };   // each process has one socket pair of each
enum class LockKind { Web, Opaque, File };

struct MessageRule {
    MessageType type;
    const char* name;
    Side sender;
    Pipe pipe;
    uint32_t maxPayload;
    bool carriesDescriptor;   // exactly one descriptor, or none; only the browser sends them
};

/// The rule of a type number, null when there is no such type
const MessageRule* ruleFor(uint16_t type);

/**
 * @brief The types `receiver` accepts on `pipe` for a process with this lock.
 *
 * A page without a real origin (Opaque) has no cookies or storage, and a file
 * page has no cookies, so those requests are not even parsed.
 */
TypeSet acceptedTypes(Side receiver, Pipe pipe, LockKind lock);

struct Message {
    MessageType type{};
    uint64_t sequence = 0;
    std::vector<uint8_t> payload;
    UniqueFd descriptor;
};

enum class ParseError {
    None, TooShort, TooLong, BadMagic, BadReserved, BadLength, UnknownType, RefusedType, PayloadTooLarge,
    BadSequence,
};
const char* describe(ParseError error);

/// The bytes of one message; empty when the payload is larger than the type allows
std::vector<uint8_t> encodeMessage(MessageType type, uint64_t sequence, std::span<const uint8_t> payload);

/// Checks and splits one packet. `out` changes only on success.
ParseError parseMessage(std::span<const uint8_t> bytes, const TypeSet& accepted, uint64_t expectedSequence,
                        Message& out);

/// Strict UTF-8: no overlong forms, surrogates or values above U+10FFFF
bool isValidUtf8(std::string_view text);

/// Writes payload fields. After a failure ok() stays false and nothing is added.
class Writer {
public:
    Writer& u8(uint8_t value);
    Writer& u32(uint32_t value);
    Writer& u64(uint64_t value);
    Writer& boolean(bool value) { return u8(value ? 1 : 0); }
    Writer& bytes(std::span<const uint8_t> value);
    Writer& string(std::string_view value);   // must be UTF-8

    bool ok() const { return ok_; }
    const std::vector<uint8_t>& payload() const { return payload_; }

private:
    void number(uint64_t value, int size);

    std::vector<uint8_t> payload_;
    bool ok_ = true;
};

/**
 * @brief Reads payload fields in the order they were written.
 *
 * The first failure is final: later reads give zero or empty values and
 * finished() stays false. A handler checks finished() before it uses any
 * field; it also fails when bytes are left over.
 */
class Reader {
public:
    explicit Reader(std::span<const uint8_t> payload) : left_(payload) {}

    uint8_t u8() { return static_cast<uint8_t>(number(1)); }
    uint32_t u32() { return static_cast<uint32_t>(number(4)); }
    uint64_t u64() { return number(8); }
    bool boolean();   // only 0 and 1
    std::vector<uint8_t> bytes(size_t most);
    std::string string(size_t most);

    bool ok() const { return ok_; }
    bool finished() const { return ok_ && left_.empty(); }

private:
    uint64_t number(size_t size);
    std::span<const uint8_t> take(size_t size);

    std::span<const uint8_t> left_;
    bool ok_ = true;
};

} // namespace Zepra::Ipc
