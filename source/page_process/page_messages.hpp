// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_messages.hpp
 * @brief What the messages between the browser and a page process say: one
 *        struct per message, its bytes and its limits
 *
 * Plain values only. A struct with a kType is a message, one named ...Answer
 * the body of a Reply with status Ok. (A request without an Answer struct is
 * answered with an empty body.)
 *
 * decode() is strict: every byte is used, no text is longer than its limit,
 * every number is in its range, NaN and infinity are refused. When it says no
 * the sender is broken or hostile. It judges the form alone: whether a
 * document number exists or a URL may be loaded is for the receiver to check.
 * URLs are text here and nothing more.
 *
 * What does not fit:
 *  - Texts that are only shown (titles, console lines, errors) are cut, and
 *    bytes that are no UTF-8 replaced.
 *  - A referrer that is too long is left out, a content type becomes
 *    application/octet-stream, a Content-Disposition is cut at its end.
 *  - Frame policies that are too long become one that allows no frames and
 *    sandboxes the document: a policy is never lost.
 *  - Anything else, a URL above all: encode() gives nothing, and the sender
 *    refuses the load or reports a network error. So Commit and
 *    FrameDocumentAnswer fit whenever their URL does.
 */

#pragma once

#include "message.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Zepra::PageProcess {

using Ipc::MessageType;

constexpr size_t kMostUrl = 32 * 1024;
constexpr size_t kMostReferrer = 4096;
constexpr size_t kMostTitle = 1024;
constexpr size_t kMostHeaderValue = 1024;          // Content-Type, Content-Disposition
constexpr size_t kMostPolicies = 64;
constexpr size_t kMostPolicyText = 16 * 1024;      // all of a document's together
constexpr size_t kMostDirectives = 5;              // of a policy, about frames: each counts once
constexpr size_t kMostHeaders = 256;               // of one request or answer
constexpr size_t kMostTypedText = 4096;
constexpr size_t kMostConsoleText = 15 * 1024;
constexpr size_t kMostPaste = 15 * 1024;
constexpr size_t kMostCookieText = 15 * 1024;
constexpr size_t kMostStorageKey = 32 * 1024;
constexpr size_t kMostInlineValue = 24 * 1024;     // a longer storage value is uploaded first
constexpr size_t kBodyPiece = 60 * 1024;           // of a body or an upload, in one message
constexpr uint64_t kMostBody = 256ull * 1024 * 1024;
constexpr uint64_t kMostUpload = 64ull * 1024 * 1024;
constexpr uint32_t kMostSurfaceSide = 8192;

/// The number of the tab's own document. The browser gives the others, from
/// 2 up; 0 is none.
constexpr uint32_t kTabDocument = 1;

using HeaderList = std::vector<std::pair<std::string, std::string>>;

/// A body in an answer. What is not in `first` the page fetches with BodyRead.
struct Body {
    uint32_t id = 0;       ///< 0: `first` is all of it
    uint64_t size = 0;     ///< of the whole body
    std::string first;
    bool operator==(const Body&) const = default;
};

// ---------------------------------------------------------------------------
// Browser to page
// ---------------------------------------------------------------------------

struct Hello {
    static constexpr MessageType kType = MessageType::Hello;
    std::string buildId;
    bool operator==(const Hello&) const = default;
};

/// The tab's document. Its body, and the style sheet of a pack, are read with BodyRead.
struct Commit {
    static constexpr MessageType kType = MessageType::Commit;
    uint32_t doc = kTabDocument;
    std::string url;
    std::string mimeType;
    std::string title;
    std::string referrer;
    std::vector<std::string> policies;   ///< headerPolicyTexts(); one policy each, for parsePolicy()
    uint32_t bodyId = 0;                 ///< 0: the body is empty
    uint64_t bodySize = 0;
    uint32_t packCssId = 0;              ///< 0: none
    uint64_t packCssSize = 0;
    double scrollTo = 0;
    bool userActed = false;
    bool fromPost = false;
    bool mayPlaySound = false;
    uint32_t historyLength = 1;
    /// NavigationTiming's first ten, navigationStart to responseEnd, in its order
    std::array<double, 10> timing{};
    bool reload = false;
    uint32_t status = 0;
    uint64_t transferSize = 0;
    bool operator==(const Commit&) const = default;
};

enum class InputKind : uint8_t { Move, Down, Up, Wheel, Key, KeyUp, Text };

/// Bits of InputEvent::modifiers
constexpr uint8_t kShift = 1, kCtrl = 2, kAlt = 4, kMeta = 8;

struct InputEvent {
    static constexpr MessageType kType = MessageType::Input;
    uint64_t sequence = 0;     ///< UnhandledKey names it
    InputKind kind = InputKind::Move;
    float x = 0, y = 0;        ///< window pixels from the content area's corner
    uint8_t button = 0;        ///< NXRender::MouseButton
    uint8_t modifiers = 0;
    bool pressed = false;      ///< a button is held down
    bool over = false;         ///< the pointer is over the page, not beside it in a drag
    float wheel = 0;
    uint32_t key = 0;          ///< NXRender::KeyCode
    std::string text;
    bool repeat = false;
    bool operator==(const InputEvent&) const = default;
};

struct ResizeView {
    static constexpr MessageType kType = MessageType::Resize;
    uint32_t width = 0, height = 0;   ///< the content area, in window pixels
    float zoom = 1;
    float scale = 1;                  ///< framebuffer pixels per window pixel
    bool operator==(const ResizeView&) const = default;
};

struct Visibility {
    static constexpr MessageType kType = MessageType::Visibility;
    bool visible = false;
    bool windowFocused = false;
    bool pageFocused = false;
    bool operator==(const Visibility&) const = default;
};

/// Comes with the descriptor of the memory. `index` is 0 or 1.
struct SurfaceBuffer {
    static constexpr MessageType kType = MessageType::SurfaceBuffer;
    uint32_t generation = 0;
    uint8_t index = 0;
    uint32_t width = 0, height = 0;
    uint32_t stride = 0;       ///< bytes per row
    uint64_t size = 0;         ///< bytes of the memory
    bool operator==(const SurfaceBuffer&) const = default;
};

/// Another document changed the storage: TakeChanges says what
struct StorageChanged {
    static constexpr MessageType kType = MessageType::StorageChanged;
    uint32_t doc = 0;
    bool operator==(const StorageChanged&) const = default;
};

/// The browser no longer reads this buffer
struct FrameDone {
    static constexpr MessageType kType = MessageType::FrameDone;
    uint32_t generation = 0;
    uint8_t index = 0;
    bool operator==(const FrameDone&) const = default;
};

enum class Contrast : uint8_t { NoPreference, More, Less, Custom };   // as MediaEnvironment's

struct Environment {
    static constexpr MessageType kType = MessageType::Environment;
    uint32_t screenWidth = 0, screenHeight = 0;
    bool dark = false;
    bool reducedMotion = false;
    Contrast contrast = Contrast::NoPreference;
    bool operator==(const Environment&) const = default;
};

/// The user or script went to another entry of the same document
struct ShowEntry {
    static constexpr MessageType kType = MessageType::ShowEntry;
    std::string url;
    bool hasState = false;
    uint32_t stateId = 0;      ///< a body, as in Commit; 0 without a state
    uint64_t stateSize = 0;
    bool manualScroll = false;
    float scrollY = 0;
    uint32_t historyLength = 1;
    bool operator==(const ShowEntry&) const = default;
};

enum class EditKind : uint8_t { Paste, Copy, Cut, SelectAll };

struct EditCommand {
    static constexpr MessageType kType = MessageType::EditCommand;
    EditKind kind = EditKind::Copy;
    std::string text;          ///< Paste only
    bool operator==(const EditCommand&) const = default;
};

// (Unload has no fields: its payload is empty)

// ---------------------------------------------------------------------------
// Page to browser, not answered
// ---------------------------------------------------------------------------

/// The first message of a page process, and sent once
struct Ready {
    static constexpr MessageType kType = MessageType::Ready;
    std::string buildId;
    uint8_t failure = 0;         ///< PageSandbox::Failure
    int32_t errorNumber = 0;
    std::string detail;
    uint8_t landlock = 0;        ///< PageSandbox::LandlockState
    uint32_t landlockVersion = 0;
    bool operator==(const Ready&) const = default;
};

struct FrameReady {
    static constexpr MessageType kType = MessageType::FrameReady;
    uint32_t generation = 0;
    uint8_t index = 0;
    bool operator==(const FrameReady&) const = default;
};

struct Title {
    static constexpr MessageType kType = MessageType::Title;
    std::string title;
    bool operator==(const Title&) const = default;
};

struct Cursor {
    static constexpr MessageType kType = MessageType::Cursor;
    bool link = false;
    bool operator==(const Cursor&) const = default;
};

struct Tint {
    static constexpr MessageType kType = MessageType::Tint;
    bool has = false;
    uint32_t rgb = 0;            ///< 0xRRGGBB
    bool operator==(const Tint&) const = default;
};

struct ScrollState {
    static constexpr MessageType kType = MessageType::ScrollState;
    float y = 0;
    float pageHeight = 0;
    bool operator==(const ScrollState&) const = default;
};

struct UnhandledKey {
    static constexpr MessageType kType = MessageType::UnhandledKey;
    uint64_t sequence = 0;
    bool operator==(const UnhandledKey&) const = default;
};

enum class ConsoleLevel : uint8_t { Log, Info, Debug, Warn, Error, Trace, Group, Clear };

struct ConsoleLine {
    static constexpr MessageType kType = MessageType::Console;
    ConsoleLevel level = ConsoleLevel::Log;
    std::string text;
    std::string source;
    uint32_t line = 0;
    bool operator==(const ConsoleLine&) const = default;
};

enum class NavigateWhere : uint8_t { Here, NewTab, BackgroundTab, OtherApp };
enum class NavigateCause : uint8_t { Link, Form, Script };

struct NavigateRequest {
    static constexpr MessageType kType = MessageType::NavigateRequest;
    uint32_t fromDoc = 0;
    NavigateWhere where = NavigateWhere::Here;
    NavigateCause cause = NavigateCause::Script;   ///< a label for the console; nothing is decided by it
    std::string url;
    bool post = false;
    std::string contentType;     ///< POST only: see isFormType()
    uint32_t uploadId = 0;       ///< POST only; 0: an empty body
    bool replace = false;
    bool operator==(const NavigateRequest&) const = default;
};

/// history.pushState(), replaceState() or a fragment
struct HistoryUpdate {
    static constexpr MessageType kType = MessageType::HistoryUpdate;
    bool push = false;
    std::string url;
    bool hasState = false;
    uint32_t uploadId = 0;       ///< the state; 0 without one
    bool manualScroll = false;
    float leftAt = 0;
    bool operator==(const HistoryUpdate&) const = default;
};

struct HistoryTraverse {
    static constexpr MessageType kType = MessageType::HistoryTraverse;
    int32_t delta = 0;
    bool operator==(const HistoryTraverse&) const = default;
};

struct CopyText {
    static constexpr MessageType kType = MessageType::CopyText;
    uint32_t uploadId = 0;
    uint64_t size = 0;
    bool operator==(const CopyText&) const = default;
};

struct LoadState {
    static constexpr MessageType kType = MessageType::LoadState;
    bool loading = false;
    bool tookTyping = false;
    bool operator==(const LoadState&) const = default;
};

/// Never the tab's own document
struct DocumentGone {
    static constexpr MessageType kType = MessageType::DocumentGone;
    uint32_t doc = 0;
    bool operator==(const DocumentGone&) const = default;
};

// ---------------------------------------------------------------------------
// Page to browser, answered
// ---------------------------------------------------------------------------

struct FetchRequest {
    static constexpr MessageType kType = MessageType::Fetch;
    uint32_t fetchId = 0;
    uint32_t doc = 0;
    std::string url, method, destination, mode, credentials;   ///< as in Broker::PageRequest
    HeaderList headers;
    uint32_t uploadId = 0;       ///< 0: no body
    uint8_t priority = 1;        ///< FetchPool::Priority
    bool keepalive = false;
    std::string askedFrom = {};  ///< at most kMostReferrer bytes, "" for one that is longer
    bool operator==(const FetchRequest&) const = default;
};
struct FetchAnswer {             ///< as Broker::PageResponse
    int32_t status = 0;
    std::string statusText;
    HeaderList headers;
    std::string url;
    bool opaque = false;
    bool tainted = false;
    std::string error;
    Body body;
    bool operator==(const FetchAnswer&) const = default;
};

/// Drops the request, the body it gave, or both
struct FetchCancel {
    static constexpr MessageType kType = MessageType::FetchCancel;
    uint32_t fetchId = 0;
    uint32_t bodyId = 0;
    bool operator==(const FetchCancel&) const = default;
};

struct CookieGet {
    static constexpr MessageType kType = MessageType::CookieGet;
    uint32_t doc = 0;
    bool operator==(const CookieGet&) const = default;
};
struct CookieGetAnswer {
    Body body;
    bool operator==(const CookieGetAnswer&) const = default;
};

struct CookieSet {
    static constexpr MessageType kType = MessageType::CookieSet;
    uint32_t doc = 0;
    std::string text;
    bool operator==(const CookieSet&) const = default;
};
struct CookieSetAnswer {
    bool taken = false;
    bool operator==(const CookieSetAnswer&) const = default;
};

/// Offsets only go forward; the last piece frees the body
struct BodyRead {
    static constexpr MessageType kType = MessageType::BodyRead;
    uint32_t bodyId = 0;
    uint64_t offset = 0;
    bool operator==(const BodyRead&) const = default;
};
struct BodyReadAnswer {
    std::string piece;
    bool operator==(const BodyReadAnswer&) const = default;
};

/// The page picks the number; a message that uses the upload comes after the last piece
struct UploadChunk {
    static constexpr MessageType kType = MessageType::UploadChunk;
    uint32_t uploadId = 0;
    std::string piece;
    bool last = false;
    bool operator==(const UploadChunk&) const = default;
};

/// The document for a frame in `around`
struct FrameDocument {
    static constexpr MessageType kType = MessageType::FrameDocument;
    uint32_t around = 0;
    uint32_t asker = 0;          ///< 0: whoever asked is gone
    std::string url;
    bool post = false;
    std::string contentType;     ///< as in NavigateRequest
    uint32_t uploadId = 0;
    std::string referrerPolicy;
    bool opaque = false;
    bool operator==(const FrameDocument&) const = default;
};
struct FrameDocumentAnswer {
    /// OtherOrigin says only that: not which one, nor what came of it
    enum class Kind : uint8_t { Document, Error, OtherOrigin, NoContent };
    Kind kind = Kind::OtherOrigin;
    // Document
    uint32_t doc = 0;
    int32_t status = 0;
    std::string url, contentType, disposition, referrer;
    std::vector<std::string> policies;   ///< as in Commit
    Body body;
    // Error: for the user, in place of the document
    std::string error;
    bool operator==(const FrameDocumentAnswer&) const = default;
};

/// A number for a document no request is made for: blank, srcdoc, blob:, javascript:
struct LocalDocument {
    static constexpr MessageType kType = MessageType::LocalDocument;
    uint32_t around = 0;
    uint32_t maker = 0;          ///< whose URL, origin and policies it takes over
    bool opaque = false;
    bool operator==(const LocalDocument&) const = default;
};
struct LocalDocumentAnswer {
    uint32_t doc = 0;
    bool operator==(const LocalDocumentAnswer&) const = default;
};

enum class StorageOpKind : uint8_t { Get, Set, Remove, Clear, Key, Length, TakeChanges };
enum class StorageArea : uint8_t { Local, Session };   // as StorageKind

/// A key longer than kMostStorageKey cannot be asked for; Set reports it as over the quota
struct StorageOp {
    static constexpr MessageType kType = MessageType::StorageOp;
    uint32_t doc = 0;
    StorageOpKind op = StorageOpKind::Get;
    StorageArea area = StorageArea::Local;
    std::string key;
    std::string value;           ///< Set, up to kMostInlineValue
    uint32_t uploadId = 0;       ///< Set: a longer value; then `value` is empty
    uint64_t index = 0;
    bool operator==(const StorageOp&) const = default;
};
struct StorageOpAnswer {
    bool found = false;
    bool ok = false;
    uint64_t number = 0;
    Body body;                   ///< the value or key; for TakeChanges packChanges()
    bool operator==(const StorageOpAnswer&) const = default;
};

/// The page found <meta> policies. Answered, and waited for before the page
/// makes frames: the browser has to know them before it is asked for one.
struct DocumentPolicies {
    static constexpr MessageType kType = MessageType::DocumentPolicies;
    uint32_t doc = 0;
    /// metaPolicyTexts(), of at most kMostDirectives each; for FramePolicy::addMetaPolicy()
    std::vector<std::string> policies;
    bool operator==(const DocumentPolicies&) const = default;
};

// ---------------------------------------------------------------------------

/// The payload (of a request or an answer: without the request number).
/// Empty: it cannot be sent, see above. Defined for every struct here.
template <class T>
std::vector<uint8_t> encode(const T& message);

/// False: a broken peer. `out` changes only on success.
template <class T>
bool decode(std::span<const uint8_t> payload, T& out);

/// Puts `body` in an answer whose other fields are set: all of it when it
/// fits, else its beginning and `id`, and then answer.body.id is not 0. False
/// when the rest alone does not fit, or the body is over kMostBody.
template <class T>
bool startBody(T& answer, std::string_view body, uint32_t id);

/// What another document changed; as Zepra::WebCore::StorageChange
struct StorageChange {
    StorageArea area = StorageArea::Local;
    bool cleared = false;
    std::string key;
    std::optional<std::string> oldValue, newValue;
    std::string url;
    bool operator==(const StorageChange&) const = default;
};
/// The body of TakeChanges' answer, which may be larger than a message
std::string packChanges(const std::vector<StorageChange>& changes);
bool unpackChanges(std::string_view bytes, std::vector<StorageChange>& out);

/// The policies in Content-Security-Policy headers, one text each (a comma
/// separates two in one header), with only what they say about frames: of a
/// directive given twice the first
std::vector<std::string> headerPolicyTexts(const std::vector<std::string>& headerValues);
/// The same for <meta> elements, where a comma separates nothing. Read them with
/// FramePolicy::addMetaPolicy(), not parsePolicy(): some directives do not count there.
std::vector<std::string> metaPolicyTexts(const std::vector<std::string>& contents);

/// One of the three content types a form can send. Any other would let a
/// page make a request to another origin that normally needs a preflight.
bool isFormType(std::string_view contentType);

/// `text` as UTF-8 of at most `most` bytes, cut between characters
std::string fitText(std::string_view text, size_t most);

/// What tells this program from another build: the linker's build id, or the
/// time this was compiled where there is none
const std::string& buildId();

} // namespace Zepra::PageProcess
