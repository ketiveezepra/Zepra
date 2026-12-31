// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_messages.cpp
 * @brief The fields of every message, once for both directions
 */

#include "page_messages.hpp"

#include "rpc.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <concepts>
#include <type_traits>

#if defined(__linux__)
#include <elf.h>
#include <link.h>
#endif

namespace Zepra::PageProcess {

namespace {

constexpr size_t kMostBuildId = 128;
constexpr size_t kMostDetail = 512;
constexpr size_t kMostSource = 1000;
constexpr size_t kMostError = 4096;
constexpr size_t kMostWord = 64;           // a method, a mode, a referrer policy
constexpr uint32_t kMostViewSide = 16384;
constexpr uint8_t kLastButton = 5;         // MouseButton::X2
constexpr uint8_t kLastFailure = 16;       // PageSandbox::Failure::WritableFile
constexpr uint8_t kLastLandlock = 3;       // LandlockState::AllThreads

// Allows no frames, and what the document makes itself is sandboxed
const char* const kStrictestPolicy = "frame-src 'none'; sandbox";

// Each text has a length before it; 256 is more than all other fields take
static_assert(kMostUrl + kMostHeaderValue + kMostTitle + kMostReferrer + kMostPolicyText + 4 * kMostPolicies + 256 <
              Ipc::kMaxPayloadSize, "Commit fits whenever its URL does");
static_assert(kMostUrl + 2 * kMostHeaderValue + kMostReferrer + kMostPolicyText + 4 * kMostPolicies + 256 <
              Ipc::kMaxReplyBody, "and so does the head of a frame's document");
static_assert(kMostStorageKey + kMostInlineValue + 256 < Ipc::kMaxRequestBody);
static_assert(kBodyPiece + 256 < Ipc::kMaxReplyBody);

bool policiesFit(const std::vector<std::string>& policies) {
    size_t total = 0;
    for (const std::string& text : policies) total += text.size();
    return policies.size() <= kMostPolicies && total <= kMostPolicyText;
}

std::span<const uint8_t> bytesOf(std::string_view text) {
    return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}

/// Writes fields, and refuses what In would refuse
class Out {
public:
    void number(uint8_t value) { writer_.u8(value); }
    void number(uint32_t value) { writer_.u32(value); }
    void number(uint64_t value) { writer_.u64(value); }
    void number(int32_t value) { writer_.u32(static_cast<uint32_t>(value)); }
    void number(float value) {
        require(std::isfinite(value));
        writer_.u32(std::bit_cast<uint32_t>(value));
    }
    void number(double value) {
        require(std::isfinite(value));
        writer_.u64(std::bit_cast<uint64_t>(value));
    }
    void flag(bool value) { writer_.boolean(value); }
    template <class E> void choice(E value, E last) {
        require(value <= last);
        writer_.u8(static_cast<uint8_t>(value));
    }
    void text(const std::string& value, size_t most) {
        require(value.size() <= most);
        writer_.string(value);
    }
    void shown(const std::string& value, size_t most) { writer_.string(fitText(value, most)); }
    void bytes(const std::string& value, size_t most) {
        require(value.size() <= most);
        writer_.bytes(bytesOf(value));
    }
    void bytesOr(const std::string& value, size_t most, std::string_view otherwise) {
        writer_.bytes(bytesOf(value.size() <= most ? std::string_view(value) : otherwise));
    }
    template <class T, class Each> void list(const std::vector<T>& values, size_t most, Each each) {
        require(values.size() <= most);
        writer_.u32(static_cast<uint32_t>(values.size()));
        if (!ok_) return;
        for (const T& value : values) each(value);
    }
    void policies(const std::vector<std::string>& values) {
        const auto write = [this](const std::string& text) { bytes(text, kMostPolicyText); };
        if (policiesFit(values)) list(values, kMostPolicies, write);
        else list(std::vector<std::string>{kStrictestPolicy}, 1, write);
    }
    void require(bool holds) { ok_ = ok_ && holds; }

    bool ok() const { return ok_ && writer_.ok(); }
    const std::vector<uint8_t>& payload() const { return writer_.payload(); }

private:
    Ipc::Writer writer_;
    bool ok_ = true;
};

class In {
public:
    explicit In(std::span<const uint8_t> payload) : reader_(payload) {}

    void number(uint8_t& value) { value = reader_.u8(); }
    void number(uint32_t& value) { value = reader_.u32(); }
    void number(uint64_t& value) { value = reader_.u64(); }
    void number(int32_t& value) { value = static_cast<int32_t>(reader_.u32()); }
    void number(float& value) {
        value = std::bit_cast<float>(reader_.u32());
        require(std::isfinite(value));
    }
    void number(double& value) {
        value = std::bit_cast<double>(reader_.u64());
        require(std::isfinite(value));
    }
    void flag(bool& value) { value = reader_.boolean(); }
    template <class E> void choice(E& value, E last) {
        const uint8_t number = reader_.u8();
        require(number <= static_cast<uint8_t>(last));
        value = ok() ? static_cast<E>(number) : E{};
    }
    void text(std::string& value, size_t most) { value = reader_.string(most); }
    void shown(std::string& value, size_t most) { text(value, most); }
    void bytes(std::string& value, size_t most) {
        const std::vector<uint8_t> read = reader_.bytes(most);
        value.assign(read.begin(), read.end());
    }
    void bytesOr(std::string& value, size_t most, std::string_view) { bytes(value, most); }
    template <class T, class Each> void list(std::vector<T>& values, size_t most, Each each) {
        const uint32_t count = reader_.u32();
        require(count <= most);
        for (uint32_t i = 0; i < count && ok(); ++i) each(values.emplace_back());
    }
    void policies(std::vector<std::string>& values) {
        list(values, kMostPolicies, [this](std::string& text) { bytes(text, kMostPolicyText); });
        require(policiesFit(values));
    }
    void require(bool holds) { ok_ = ok_ && holds; }

    bool ok() const { return ok_ && reader_.ok(); }
    bool finished() const { return ok_ && reader_.finished(); }

private:
    Ipc::Reader reader_;
    bool ok_ = true;
};

// ---------------------------------------------------------------------------
// The fields. Out gets the message const, In does not.
// ---------------------------------------------------------------------------

template <class M, class T>
concept Is = std::same_as<std::remove_const_t<M>, T>;

void document(auto& io, auto& number) {
    io.number(number);
    io.require(number != 0);
}

void surface(auto& io, auto& m) {
    io.number(m.generation);
    io.number(m.index);
    io.require(m.index <= 1);
}

/// A body the page reads later: without a number there is nothing to read
void laterBody(auto& io, auto& id, auto& size) {
    io.number(id);
    io.number(size);
    io.require(size <= kMostBody && (id != 0) == (size != 0));
}

void body(auto& io, Is<Body> auto& m) {
    io.number(m.id);
    io.number(m.size);
    io.bytes(m.first, Ipc::kMaxReplyBody);
    io.require(m.size <= kMostBody && (m.id == 0 ? m.size == m.first.size() : m.size > m.first.size()));
}

void headers(auto& io, auto& list) {
    io.list(list, kMostHeaders, [&io](auto& header) {
        io.bytes(header.first, Ipc::kMaxPayloadSize);
        io.bytes(header.second, Ipc::kMaxPayloadSize);
    });
}

void formBody(auto& io, auto& m) {
    io.flag(m.post);
    io.text(m.contentType, kMostHeaderValue);
    io.number(m.uploadId);
    io.require(m.post ? isFormType(m.contentType) : m.contentType.empty() && m.uploadId == 0);
}

void fields(auto& io, Is<Hello> auto& m) { io.text(m.buildId, kMostBuildId); }

void fields(auto& io, Is<Commit> auto& m) {
    io.number(m.doc);
    io.require(m.doc == kTabDocument);
    io.text(m.url, kMostUrl);
    io.bytesOr(m.mimeType, kMostHeaderValue, "application/octet-stream");
    io.shown(m.title, kMostTitle);
    io.bytesOr(m.referrer, kMostReferrer, "");
    io.policies(m.policies);
    laterBody(io, m.bodyId, m.bodySize);
    laterBody(io, m.packCssId, m.packCssSize);
    io.number(m.scrollTo);
    io.flag(m.userActed);
    io.flag(m.fromPost);
    io.flag(m.mayPlaySound);
    io.number(m.historyLength);
    for (auto& mark : m.timing) io.number(mark);
    io.flag(m.reload);
    io.number(m.status);
    io.require(m.status <= 999);
    io.number(m.transferSize);
}

void fields(auto& io, Is<InputEvent> auto& m) {
    io.number(m.sequence);
    io.choice(m.kind, InputKind::Text);
    io.number(m.x);
    io.number(m.y);
    io.number(m.button);
    io.require(m.button <= kLastButton);
    io.number(m.modifiers);
    io.require(m.modifiers <= (kShift | kCtrl | kAlt | kMeta));
    io.flag(m.pressed);
    io.flag(m.over);
    io.number(m.wheel);
    io.number(m.key);
    io.text(m.text, kMostTypedText);
    io.flag(m.repeat);
}

void fields(auto& io, Is<ResizeView> auto& m) {
    io.number(m.width);
    io.number(m.height);
    io.require(m.width <= kMostViewSide && m.height <= kMostViewSide);
    io.number(m.zoom);
    io.number(m.scale);
    io.require(m.zoom > 0 && m.scale > 0);
}

void fields(auto& io, Is<Visibility> auto& m) {
    io.flag(m.visible);
    io.flag(m.windowFocused);
    io.flag(m.pageFocused);
}

void fields(auto& io, Is<SurfaceBuffer> auto& m) {
    surface(io, m);
    io.number(m.width);
    io.number(m.height);
    io.number(m.stride);
    io.number(m.size);
    io.require(m.width >= 1 && m.width <= kMostSurfaceSide && m.height >= 1 && m.height <= kMostSurfaceSide);
    io.require(m.stride >= m.width * 4 && uint64_t{m.stride} * m.height <= m.size);
}

void fields(auto& io, Is<StorageChanged> auto& m) { document(io, m.doc); }
void fields(auto& io, Is<FrameDone> auto& m) { surface(io, m); }

void fields(auto& io, Is<Environment> auto& m) {
    io.number(m.screenWidth);
    io.number(m.screenHeight);
    io.flag(m.dark);
    io.flag(m.reducedMotion);
    io.choice(m.contrast, Contrast::Custom);
}

void fields(auto& io, Is<ShowEntry> auto& m) {
    io.text(m.url, kMostUrl);
    io.flag(m.hasState);
    laterBody(io, m.stateId, m.stateSize);
    io.require(m.hasState == (m.stateId != 0));
    io.flag(m.manualScroll);
    io.number(m.scrollY);
    io.number(m.historyLength);
}

void fields(auto& io, Is<EditCommand> auto& m) {
    io.choice(m.kind, EditKind::SelectAll);
    io.text(m.text, kMostPaste);
    io.require(m.kind == EditKind::Paste || m.text.empty());
}

void fields(auto& io, Is<Ready> auto& m) {
    io.text(m.buildId, kMostBuildId);
    io.number(m.failure);
    io.require(m.failure <= kLastFailure);
    io.number(m.errorNumber);
    io.shown(m.detail, kMostDetail);
    io.number(m.landlock);
    io.require(m.landlock <= kLastLandlock);
    io.number(m.landlockVersion);
}

void fields(auto& io, Is<FrameReady> auto& m) { surface(io, m); }
void fields(auto& io, Is<Title> auto& m) { io.shown(m.title, kMostTitle); }
void fields(auto& io, Is<Cursor> auto& m) { io.flag(m.link); }

void fields(auto& io, Is<Tint> auto& m) {
    io.flag(m.has);
    io.number(m.rgb);
    io.require(m.rgb <= 0xFFFFFF);
}

void fields(auto& io, Is<ScrollState> auto& m) {
    io.number(m.y);
    io.number(m.pageHeight);
}

void fields(auto& io, Is<UnhandledKey> auto& m) { io.number(m.sequence); }

void fields(auto& io, Is<ConsoleLine> auto& m) {
    io.choice(m.level, ConsoleLevel::Clear);
    io.shown(m.text, kMostConsoleText);
    io.shown(m.source, kMostSource);
    io.number(m.line);
}

void fields(auto& io, Is<NavigateRequest> auto& m) {
    document(io, m.fromDoc);
    io.choice(m.where, NavigateWhere::OtherApp);
    io.choice(m.cause, NavigateCause::Script);
    io.text(m.url, kMostUrl);
    formBody(io, m);
    io.flag(m.replace);
}

void fields(auto& io, Is<HistoryUpdate> auto& m) {
    io.flag(m.push);
    io.text(m.url, kMostUrl);
    io.flag(m.hasState);
    io.number(m.uploadId);
    io.require(m.hasState == (m.uploadId != 0));
    io.flag(m.manualScroll);
    io.number(m.leftAt);
}

void fields(auto& io, Is<HistoryTraverse> auto& m) { io.number(m.delta); }

void fields(auto& io, Is<CopyText> auto& m) {
    io.number(m.uploadId);
    io.number(m.size);
    io.require(m.uploadId != 0 && m.size <= kMostUpload);
}

void fields(auto& io, Is<LoadState> auto& m) {
    io.flag(m.loading);
    io.flag(m.tookTyping);
}

void fields(auto& io, Is<DocumentGone> auto& m) {
    document(io, m.doc);
    io.require(m.doc != kTabDocument);
}

void fields(auto& io, Is<FetchRequest> auto& m) {
    io.number(m.fetchId);
    io.require(m.fetchId != 0);
    document(io, m.doc);
    io.text(m.url, kMostUrl);
    for (auto* word : {&m.method, &m.destination, &m.mode, &m.credentials}) io.text(*word, kMostWord);
    headers(io, m.headers);
    io.number(m.uploadId);
    io.number(m.priority);
    io.require(m.priority <= 2);
    io.flag(m.keepalive);
    io.text(m.askedFrom, kMostReferrer);
}

void fields(auto& io, Is<FetchAnswer> auto& m) {
    io.number(m.status);
    io.require(m.status >= 0 && m.status <= 999);
    io.bytes(m.statusText, kMostHeaderValue);
    headers(io, m.headers);
    io.text(m.url, kMostUrl);
    io.flag(m.opaque);
    io.flag(m.tainted);
    io.shown(m.error, kMostError);
    body(io, m.body);
}

void fields(auto& io, Is<FetchCancel> auto& m) {
    io.number(m.fetchId);
    io.number(m.bodyId);
}

void fields(auto& io, Is<CookieGet> auto& m) { document(io, m.doc); }
void fields(auto& io, Is<CookieGetAnswer> auto& m) { body(io, m.body); }

void fields(auto& io, Is<CookieSet> auto& m) {
    document(io, m.doc);
    io.bytes(m.text, kMostCookieText);
}
void fields(auto& io, Is<CookieSetAnswer> auto& m) { io.flag(m.taken); }

void fields(auto& io, Is<BodyRead> auto& m) {
    io.number(m.bodyId);
    io.number(m.offset);
    io.require(m.bodyId != 0 && m.offset <= kMostBody);
}
void fields(auto& io, Is<BodyReadAnswer> auto& m) { io.bytes(m.piece, kBodyPiece); }

void fields(auto& io, Is<UploadChunk> auto& m) {
    io.number(m.uploadId);
    io.require(m.uploadId != 0);
    io.bytes(m.piece, kBodyPiece);
    io.flag(m.last);
}

void fields(auto& io, Is<FrameDocument> auto& m) {
    document(io, m.around);
    io.number(m.asker);
    io.text(m.url, kMostUrl);
    formBody(io, m);
    io.text(m.referrerPolicy, kMostWord);
    io.flag(m.opaque);
}

void fields(auto& io, Is<FrameDocumentAnswer> auto& m) {
    using Kind = FrameDocumentAnswer::Kind;
    io.choice(m.kind, Kind::NoContent);
    if (m.kind == Kind::Error) io.shown(m.error, kMostError);
    if (m.kind != Kind::Document || !io.ok()) return;
    document(io, m.doc);
    io.require(m.doc != kTabDocument);
    io.number(m.status);
    io.require(m.status >= 0 && m.status <= 999);
    io.text(m.url, kMostUrl);
    io.bytesOr(m.contentType, kMostHeaderValue, "application/octet-stream");
    io.bytesOr(m.disposition, kMostHeaderValue, std::string_view(m.disposition).substr(0, kMostHeaderValue));
    io.bytesOr(m.referrer, kMostReferrer, "");
    io.policies(m.policies);
    body(io, m.body);
}

void fields(auto& io, Is<LocalDocument> auto& m) {
    document(io, m.around);
    document(io, m.maker);
    io.flag(m.opaque);
}
void fields(auto& io, Is<LocalDocumentAnswer> auto& m) {
    document(io, m.doc);
    io.require(m.doc != kTabDocument);
}

void fields(auto& io, Is<StorageOp> auto& m) {
    document(io, m.doc);
    io.choice(m.op, StorageOpKind::TakeChanges);
    io.choice(m.area, StorageArea::Session);
    io.bytes(m.key, kMostStorageKey);
    io.bytes(m.value, kMostInlineValue);
    io.number(m.uploadId);
    io.require(m.op == StorageOpKind::Set ? m.uploadId == 0 || m.value.empty() : m.uploadId == 0 && m.value.empty());
    io.number(m.index);
}
void fields(auto& io, Is<StorageOpAnswer> auto& m) {
    io.flag(m.found);
    io.flag(m.ok);
    io.number(m.number);
    body(io, m.body);
}

void fields(auto& io, Is<DocumentPolicies> auto& m) {
    document(io, m.doc);
    io.policies(m.policies);
    for (const std::string& text : m.policies)
        io.require(static_cast<size_t>(std::count(text.begin(), text.end(), ';')) < kMostDirectives);
}

template <class T>
size_t mostBytes() {
    if constexpr (requires { T::kType; }) {
        const Ipc::MessageRule* rule = Ipc::ruleFor(static_cast<uint16_t>(T::kType));
        return rule->pipe == Ipc::Pipe::Rpc ? rule->maxPayload - 8 : rule->maxPayload;   // 8: the request number
    } else {
        return Ipc::kMaxReplyBody;
    }
}

// ---------------------------------------------------------------------------
// Policy texts
// ---------------------------------------------------------------------------

constexpr std::string_view kSpaces = " \t\n\f\r";   // as frame_policy.cpp

template <class Each>
void split(std::string_view text, char separator, Each each) {
    for (;;) {
        const size_t end = text.find(separator);
        each(text.substr(0, end));
        if (end == std::string_view::npos) return;
        text.remove_prefix(end + 1);
    }
}

/// The directives FramePolicy::parsePolicy() reads
std::string aboutFrames(std::string_view policy) {
    constexpr std::array<std::string_view, kMostDirectives> kNames{"frame-ancestors", "frame-src", "child-src", "default-src",
                                                                   "sandbox"};
    std::array<bool, kMostDirectives> seen{};
    std::string kept;
    split(policy, ';', [&](std::string_view directive) {
        const size_t start = directive.find_first_not_of(kSpaces);
        if (start == std::string_view::npos) return;
        directive = directive.substr(start, directive.find_last_not_of(kSpaces) + 1 - start);
        std::string name(directive.substr(0, directive.find_first_of(kSpaces)));
        for (char& c : name)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        const size_t which = std::find(kNames.begin(), kNames.end(), name) - kNames.begin();
        if (which == kNames.size() || std::exchange(seen[which], true)) return;
        if (!kept.empty()) kept += "; ";
        kept += directive;
    });
    return kept;
}

void addPolicy(std::vector<std::string>& policies, std::string_view text) {
    if (std::string kept = aboutFrames(text); !kept.empty()) policies.push_back(std::move(kept));
}

// ---------------------------------------------------------------------------
// Build id
// ---------------------------------------------------------------------------

#if defined(__linux__)
int findBuildId(dl_phdr_info* object, size_t, void* out) {
    for (int i = 0; i < object->dlpi_phnum; ++i) {
        const ElfW(Phdr)& part = object->dlpi_phdr[i];
        if (part.p_type != PT_NOTE) continue;
        const auto* at = reinterpret_cast<const uint8_t*>(object->dlpi_addr + part.p_vaddr);
        const size_t align = part.p_align == 8 ? 8 : 4;
        const auto padded = [align](size_t size) { return (size + align - 1) / align * align; };
        for (size_t left = part.p_memsz; left >= sizeof(ElfW(Nhdr));) {
            const auto& note = *reinterpret_cast<const ElfW(Nhdr)*>(at);
            const size_t value = padded(sizeof(note) + note.n_namesz), next = value + padded(note.n_descsz);
            if (value + note.n_descsz > left) break;
            if (note.n_type == NT_GNU_BUILD_ID && note.n_namesz == 4 &&
                std::equal(at + sizeof(note), at + sizeof(note) + 4, "GNU")) {
                auto& id = *static_cast<std::string*>(out);
                for (size_t k = 0; k < note.n_descsz && id.size() + 2 <= kMostBuildId; ++k)
                    for (int digit : {at[value + k] >> 4, at[value + k] & 15}) id += "0123456789abcdef"[digit];
                return 1;
            }
            if (next >= left) break;
            at += next;
            left -= next;
        }
    }
    return 1;   // the program itself is the first object; libraries do not count
}
#endif

} // namespace

// ---------------------------------------------------------------------------

template <class T>
std::vector<uint8_t> encode(const T& message) {
    Out out;
    fields(out, message);
    if (!out.ok() || out.payload().size() > mostBytes<T>()) return {};
    return out.payload();
}

template <class T>
bool decode(std::span<const uint8_t> payload, T& out) {
    if (payload.size() > mostBytes<T>()) return false;
    In in(payload);
    T message;
    fields(in, message);
    if (!in.finished()) return false;
    out = std::move(message);
    return true;
}

template <class T>
bool startBody(T& answer, std::string_view body, uint32_t id) {
    answer.body = {};
    const size_t head = encode(answer).size();
    if (head == 0 || body.size() > kMostBody) return false;
    const size_t room = std::min(kBodyPiece, mostBytes<T>() - head);
    if (body.size() > room) {
        if (id == 0) return false;
        answer.body.id = id;
    }
    answer.body.size = body.size();
    answer.body.first = body.substr(0, room);
    return true;
}

#define ZEPRA_MESSAGE(T)                                  \
    template std::vector<uint8_t> encode<T>(const T&);    \
    template bool decode<T>(std::span<const uint8_t>, T&);
ZEPRA_MESSAGE(Hello)
ZEPRA_MESSAGE(Commit)
ZEPRA_MESSAGE(InputEvent)
ZEPRA_MESSAGE(ResizeView)
ZEPRA_MESSAGE(Visibility)
ZEPRA_MESSAGE(SurfaceBuffer)
ZEPRA_MESSAGE(StorageChanged)
ZEPRA_MESSAGE(FrameDone)
ZEPRA_MESSAGE(Environment)
ZEPRA_MESSAGE(ShowEntry)
ZEPRA_MESSAGE(EditCommand)
ZEPRA_MESSAGE(Ready)
ZEPRA_MESSAGE(FrameReady)
ZEPRA_MESSAGE(Title)
ZEPRA_MESSAGE(Cursor)
ZEPRA_MESSAGE(Tint)
ZEPRA_MESSAGE(ScrollState)
ZEPRA_MESSAGE(UnhandledKey)
ZEPRA_MESSAGE(ConsoleLine)
ZEPRA_MESSAGE(NavigateRequest)
ZEPRA_MESSAGE(HistoryUpdate)
ZEPRA_MESSAGE(HistoryTraverse)
ZEPRA_MESSAGE(CopyText)
ZEPRA_MESSAGE(LoadState)
ZEPRA_MESSAGE(DocumentGone)
ZEPRA_MESSAGE(FetchRequest)
ZEPRA_MESSAGE(FetchAnswer)
ZEPRA_MESSAGE(FetchCancel)
ZEPRA_MESSAGE(CookieGet)
ZEPRA_MESSAGE(CookieGetAnswer)
ZEPRA_MESSAGE(CookieSet)
ZEPRA_MESSAGE(CookieSetAnswer)
ZEPRA_MESSAGE(BodyRead)
ZEPRA_MESSAGE(BodyReadAnswer)
ZEPRA_MESSAGE(UploadChunk)
ZEPRA_MESSAGE(FrameDocument)
ZEPRA_MESSAGE(FrameDocumentAnswer)
ZEPRA_MESSAGE(LocalDocument)
ZEPRA_MESSAGE(LocalDocumentAnswer)
ZEPRA_MESSAGE(StorageOp)
ZEPRA_MESSAGE(StorageOpAnswer)
ZEPRA_MESSAGE(DocumentPolicies)
#undef ZEPRA_MESSAGE

template bool startBody<FetchAnswer>(FetchAnswer&, std::string_view, uint32_t);
template bool startBody<CookieGetAnswer>(CookieGetAnswer&, std::string_view, uint32_t);
template bool startBody<FrameDocumentAnswer>(FrameDocumentAnswer&, std::string_view, uint32_t);
template bool startBody<StorageOpAnswer>(StorageOpAnswer&, std::string_view, uint32_t);

// ---------------------------------------------------------------------------
// Storage changes. Not a Writer's work: it stops at the size of a message.
// ---------------------------------------------------------------------------

std::string packChanges(const std::vector<StorageChange>& changes) {
    std::string out;
    const auto add = [&out](std::string_view text) {
        for (int i = 0; i < 4; ++i) out += static_cast<char>(text.size() >> (8 * i) & 0xFF);
        out += text;
    };
    for (const StorageChange& change : changes) {
        out += static_cast<char>(change.area);
        out += static_cast<char>(change.cleared);
        add(change.key);
        for (const auto* value : {&change.oldValue, &change.newValue}) {
            out += static_cast<char>(value->has_value());
            if (*value) add(**value);
        }
        add(change.url);
    }
    return out;
}

bool unpackChanges(std::string_view bytes, std::vector<StorageChange>& out) {
    std::vector<StorageChange> changes;
    Ipc::Reader reader(bytesOf(bytes));
    const auto text = [&reader, &bytes] {
        const std::vector<uint8_t> read = reader.bytes(bytes.size());
        return std::string(read.begin(), read.end());
    };
    while (!reader.finished()) {
        StorageChange& change = changes.emplace_back();
        change.area = reader.boolean() ? StorageArea::Session : StorageArea::Local;
        change.cleared = reader.boolean();
        change.key = text();
        if (reader.boolean()) change.oldValue = text();
        if (reader.boolean()) change.newValue = text();
        change.url = text();
        if (!reader.ok()) return false;
    }
    out = std::move(changes);
    return true;
}

std::vector<std::string> headerPolicyTexts(const std::vector<std::string>& headerValues) {
    std::vector<std::string> policies;
    for (const std::string& value : headerValues)
        split(value, ',', [&policies](std::string_view text) { addPolicy(policies, text); });
    return policies;
}

std::vector<std::string> metaPolicyTexts(const std::vector<std::string>& contents) {
    std::vector<std::string> policies;
    for (const std::string& content : contents) addPolicy(policies, content);
    return policies;
}

bool isFormType(std::string_view contentType) {
    if (contentType == "application/x-www-form-urlencoded" || contentType == "text/plain") return true;
    constexpr std::string_view kMultipart = "multipart/form-data; boundary=";
    if (!contentType.starts_with(kMultipart)) return false;
    const std::string_view boundary = contentType.substr(kMultipart.size());
    return !boundary.empty() && boundary.size() <= 70 && std::all_of(boundary.begin(), boundary.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_';
    });
}

std::string fitText(std::string_view text, size_t most) {
    if (text.size() <= most && Ipc::isValidUtf8(text)) return std::string(text);
    std::string out;
    out.reserve(std::min(most, text.size()));
    while (!text.empty()) {
        const auto lead = static_cast<unsigned char>(text.front());
        const size_t size = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
        const bool valid = size == 1 || (size <= text.size() && Ipc::isValidUtf8(text.substr(0, size)));
        const std::string_view next = valid ? text.substr(0, size) : "\xEF\xBF\xBD";
        if (out.size() + next.size() > most) break;
        out += next;
        text.remove_prefix(valid ? size : 1);
    }
    return out;
}

const std::string& buildId() {
    static const std::string id = [] {
        std::string found;
#if defined(__linux__)
        dl_iterate_phdr(findBuildId, &found);
#endif
        return found.empty() ? std::string("compiled " __DATE__ " " __TIME__) : found;
    }();
    return id;
}

} // namespace Zepra::PageProcess
