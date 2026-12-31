// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_client.cpp
 * @brief The page's calls to the browser, and the hosts made of them
 */

#include "page_client.hpp"

#include "browser/data_url.hpp"
#include "scripting/indexeddb_calls.hpp"
#include "scripting/script_context.hpp"
#include "scripting/web_storage.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace Zepra::PageProcess {

namespace Broker = ZepraBrowser::Broker;
using WebCore::StorageUse;
using std::chrono::steady_clock;

namespace {

constexpr const char* kNoResponse = "No response";                    // as net_broker.cpp
constexpr const char* kNotLoaded = "The page could not be loaded";    // as document_broker.cpp
constexpr std::chrono::seconds kLongestSend{15};
// Each in a second. The browser drops what it is asked for above 1000 at a
// time, and ends a page with 20000 messages.
constexpr int kMostConsoleLines = 200;
constexpr int kMostPushes = 100;
constexpr int kMostNavigations = 100;
constexpr int kMostReplacements = 5000;   // that calls send

// The browser answers every call, or this process ends with it: a time limit
// here would only give up on a slow server
constexpr auto kNoLimit = std::chrono::milliseconds::max();

bool isDataUrl(std::string_view url) {
    constexpr std::string_view kScheme = "data:";
    return url.size() >= kScheme.size() && std::equal(kScheme.begin(), kScheme.end(), url.begin(), [](char want, char c) {
        return want == (c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
    });
}

bool decodeData(const std::string& url, std::string& body, std::string& type) {
    std::vector<uint8_t> bytes;
    if (!WebCore::decodeDataUrl(url, bytes, type)) return false;
    body.assign(bytes.begin(), bytes.end());
    if (type.empty()) type = "text/plain";
    return true;
}

bool unwanted(const Wanted& wanted) { return wanted && !wanted(); }

// ---------------------------------------------------------------------------
// What a page has none of yet
// ---------------------------------------------------------------------------

class DeniedIdb final : public WebCore::IdbHost {
public:
    StorageUse use() const override { return StorageUse::Denied; }
    WebCore::IdbAnswer call(const WebCore::IdbCall&) override { return {}; }
    void setWake(std::function<void()>) override {}
};

class QuietPlatform final : public WebCore::PlatformHost {
public:
    uint64_t openChannel(const std::string&) override { return 0; }
    void closeChannel(uint64_t) override {}
    void postToChannel(uint64_t, const WebCore::ClonedMessage&) override {}
    uint64_t requestLock(const std::string&, bool, bool, bool) override { return 0; }
    void releaseLock(uint64_t) override {}
    WebCore::LockSnapshot queryLocks() override { return {}; }
    bool online() const override { return true; }
    WebCore::ClipboardRead writeClipboard(const std::string&) override { return WebCore::ClipboardRead::Denied; }
    WebCore::ClipboardRead readClipboard(std::string&) override { return WebCore::ClipboardRead::Denied; }
    bool clipboardReadAsks() const override { return false; }
    WebCore::StorageEstimate storageEstimate() override { return {}; }
};

} // namespace

// ---------------------------------------------------------------------------
// localStorage and sessionStorage
// ---------------------------------------------------------------------------

class PageClient::RemoteStorage final : public WebCore::WebStorageHost {
public:
    RemoteStorage(PageClient& client, uint32_t doc, StorageUse use) : client_(client), doc_(doc), use_(use) {}

    StorageUse use() const override { return use_; }

    std::optional<std::string> get(WebCore::StorageKind kind, const std::string& key) override {
        if (key.size() > kMostStorageKey) return std::nullopt;   // set() took no such key
        StorageOp op = operation(StorageOpKind::Get, kind);
        op.key = key;
        return text(op);
    }

    bool set(WebCore::StorageKind kind, const std::string& key, const std::string& value) override {
        if (key.size() > kMostStorageKey || value.size() > WebCore::StorageArea::kDefaultQuota) return false;
        StorageOp op = operation(StorageOpKind::Set, kind);
        op.key = key;
        if (value.size() <= kMostInlineValue) op.value = value;
        else if (use_ != StorageUse::Kept || (op.uploadId = client_.upload(value)) == 0) return false;
        const auto answer = perform(op);
        return answer && answer->ok;   // (without an answer the wrong error is better than none)
    }

    void remove(WebCore::StorageKind kind, const std::string& key) override {
        if (key.size() > kMostStorageKey) return;
        StorageOp op = operation(StorageOpKind::Remove, kind);
        op.key = key;
        perform(op);
    }

    void clear(WebCore::StorageKind kind) override { perform(operation(StorageOpKind::Clear, kind)); }

    std::optional<std::string> key(WebCore::StorageKind kind, size_t index) override {
        StorageOp op = operation(StorageOpKind::Key, kind);
        op.index = index;
        return text(op);
    }

    size_t length(WebCore::StorageKind kind) override {
        const auto answer = perform(operation(StorageOpKind::Length, kind));
        return answer ? static_cast<size_t>(answer->number) : 0;
    }

    // The page asks in every turn, so the browser is only asked after its news
    std::vector<WebCore::StorageChange> takeChanges() override {
        if (use_ != StorageUse::Kept || client_.storageNews_.erase(doc_) == 0) return {};
        std::vector<StorageChange> changes;
        const auto bytes = body(perform(operation(StorageOpKind::TakeChanges, WebCore::StorageKind::Local)));
        if (!bytes || !unpackChanges(*bytes, changes)) return {};
        std::vector<WebCore::StorageChange> out;
        const auto shared = [](std::optional<std::string>& value) {
            return value ? std::make_shared<const std::string>(std::move(*value)) : nullptr;
        };
        for (StorageChange& change : changes)
            out.push_back({change.area == StorageArea::Session ? WebCore::StorageKind::Session : WebCore::StorageKind::Local,
                           change.cleared, std::move(change.key), shared(change.oldValue), shared(change.newValue),
                           std::move(change.url)});
        return out;
    }

    void setNews(std::function<void()> news) override { news_ = std::move(news); }

    uint32_t doc() const { return doc_; }
    void tell() const {
        if (news_) news_();
    }
    void deny() { use_ = StorageUse::Denied; }

private:
    StorageOp operation(StorageOpKind kind, WebCore::StorageKind area) const {
        StorageOp op;
        op.doc = doc_;
        op.op = kind;
        op.area = area == WebCore::StorageKind::Session ? StorageArea::Session : StorageArea::Local;
        return op;
    }

    /// Nothing: the document has no storage any more, which the next use() says
    std::optional<StorageOpAnswer> perform(const StorageOp& op) {
        if (use_ != StorageUse::Kept) return std::nullopt;
        auto answer = client_.ask<StorageOpAnswer>(op);
        if (!answer) use_ = StorageUse::Denied;
        return answer;
    }

    std::optional<std::string> body(std::optional<StorageOpAnswer> answer) {
        if (!answer) return std::nullopt;
        auto whole = client_.readBody(std::move(answer->body));
        if (!whole) use_ = StorageUse::Denied;
        return whole;
    }

    std::optional<std::string> text(const StorageOp& op) {
        auto answer = perform(op);
        if (!answer || !answer->found) return std::nullopt;
        return body(std::move(answer));
    }

    PageClient& client_;
    const uint32_t doc_;
    StorageUse use_;
    std::function<void()> news_;
};

// ---------------------------------------------------------------------------
// Calls
// ---------------------------------------------------------------------------

PageClient::PageClient(Ipc::Channel& events, Ipc::Channel& rpc) : events_(events), rpc_(rpc) {}

std::optional<std::vector<uint8_t>> PageClient::call(MessageType type, const std::vector<uint8_t>& request) {
    const bool main = onMainThread();
    if (main && replacing_ && replacements_.next() <= kMostReplacements) sendHistory();
    const auto started = steady_clock::now();
    if (!main) {
        std::unique_lock lock(slotMutex_);
        slotFree_.wait(lock, [this] { return freeSlots_ > 0; });
        --freeSlots_;
    }
    auto answer = rpc_.call(type, request, kNoLimit);
    if (main) {
        WebCore::excludeWaitFromScriptTime(steady_clock::now() - started);
    } else {
        std::lock_guard lock(slotMutex_);
        ++freeSlots_;
        slotFree_.notify_one();
    }
    if (!answer || answer->status != Ipc::RpcStatus::Ok) return std::nullopt;
    return std::move(answer->body);
}

template <class Answer, class Request>
std::optional<Answer> PageClient::ask(const Request& request) {
    const std::vector<uint8_t> payload = encode(request);
    if (payload.empty()) return std::nullopt;
    const auto bytes = call(Request::kType, payload);
    Answer answer;
    if (!bytes || !decode(*bytes, answer)) return std::nullopt;
    return answer;
}

std::optional<std::string> PageClient::readBody(Body body, const Wanted& wanted) {
    std::string whole = std::move(body.first);
    if (body.id == 0) return whole;
    if (body.size > kMostBody) return std::nullopt;
    whole.reserve(static_cast<size_t>(body.size));
    while (whole.size() < body.size) {
        if (unwanted(wanted)) {
            drop(0, body.id);
            return std::nullopt;
        }
        const auto answer = ask<BodyReadAnswer>(BodyRead{body.id, whole.size()});
        if (!answer || answer->piece.empty() || answer->piece.size() > body.size - whole.size()) return std::nullopt;
        whole += answer->piece;
    }
    return whole;
}

void PageClient::drop(uint32_t fetchId, uint32_t bodyId) { call(FetchCancel::kType, encode(FetchCancel{fetchId, bodyId})); }

uint32_t PageClient::upload(std::string_view bytes) {
    const uint32_t id = nextUpload_++;
    return uploadAs(id, bytes) ? id : 0;
}

bool PageClient::uploadAs(uint32_t id, std::string_view bytes) {
    if (bytes.size() > kMostUpload) return false;
    UploadChunk chunk;
    chunk.uploadId = id;
    do {
        chunk.piece = bytes.substr(0, kBodyPiece);
        bytes.remove_prefix(chunk.piece.size());
        chunk.last = bytes.empty();
        if (!call(UploadChunk::kType, encode(chunk))) return false;
    } while (!chunk.last);
    return true;
}

// ---------------------------------------------------------------------------
// Requests
// ---------------------------------------------------------------------------

Broker::PageResponse PageClient::fetch(uint32_t doc, const Broker::PageRequest& request, uint8_t priority, bool keepalive,
                                       const Wanted& wanted) {
    Broker::PageResponse response;
    const auto failed = [&response](std::string why) {
        response = {};
        response.error = std::move(why);
        return std::move(response);
    };
    if (isDataUrl(request.url)) {
        std::string type;
        if (!decodeData(request.url, response.body, type)) return failed(kNoResponse);
        response.status = 200;
        response.statusText = "OK";
        response.headers = {{"Content-Type", type}};
        response.url = request.url;
        return response;
    }

    FetchRequest message;
    message.fetchId = nextFetch_++;
    message.doc = doc;
    message.url = request.url;
    message.method = request.method;
    message.destination = request.destination;
    message.mode = request.mode;
    message.credentials = request.credentials;
    message.headers = request.headers;
    message.priority = priority;
    message.keepalive = keepalive;
    if (request.askedFrom.size() <= kMostReferrer) message.askedFrom = request.askedFrom;
    const bool hasBody = !request.body.empty() && request.method != "GET" && request.method != "HEAD";
    if (hasBody) message.uploadId = nextUpload_++;
    // Before the upload, which would stay with the browser when nothing asks for it
    if (encode(message).empty()) return failed(kNoResponse);
    if (hasBody && !uploadAs(message.uploadId, request.body)) return failed(kNoResponse);

    auto answer = ask<FetchAnswer>(message);
    if (!answer) return failed(kNoResponse);
    if (!answer->error.empty()) return failed(std::move(answer->error));
    auto body = readBody(std::move(answer->body), wanted);
    if (!body) return failed(kNoResponse);
    response.status = answer->status;
    response.statusText = std::move(answer->statusText);
    response.headers = std::move(answer->headers);
    response.body = std::move(*body);
    response.url = std::move(answer->url);
    response.opaque = answer->opaque;
    response.tainted = answer->tainted;
    return response;
}

FrameAnswer PageClient::frameDocument(const FrameAsk& asked, const Wanted& wanted) {
    using Kind = FrameDocumentAnswer::Kind;
    const Broker::DocumentRequest& request = asked.request;
    FrameAnswer result;
    result.document.url = request.url;
    const auto failed = [&result](std::string why) {
        result.kind = Kind::Error;
        result.document.error = why.empty() ? kNotLoaded : std::move(why);
        return std::move(result);
    };
    if (isDataUrl(request.url)) {
        if (!decodeData(request.url, result.document.body, result.document.contentType)) return failed("Malformed data: URL");
        result.kind = Kind::Document;
        result.document.status = 200;
        return result;
    }

    FrameDocument message;
    message.around = asked.around;
    message.asker = asked.asker;
    message.url = request.url;
    message.post = request.method == "POST";
    message.referrerPolicy = request.referrerPolicy;
    message.opaque = asked.opaque;
    if (message.post) {
        message.contentType = request.contentType;
        if (!request.body.empty()) message.uploadId = nextUpload_++;
    }
    if (encode(message).empty()) return failed({});
    if (message.uploadId != 0 && !uploadAs(message.uploadId, request.body)) return failed({});

    auto answer = ask<FrameDocumentAnswer>(message);
    if (!answer) return failed({});
    result.kind = answer->kind;
    switch (answer->kind) {
        case Kind::Error: return failed(std::move(answer->error));
        case Kind::OtherOrigin: return result;
        case Kind::NoContent: result.document.status = 204; return result;
        case Kind::Document: break;
    }
    auto body = readBody(std::move(answer->body), wanted);
    if (!body) {
        // Nobody else knows of the document
        send(DocumentGone{answer->doc});
        return failed({});
    }
    result.doc = answer->doc;
    result.document.status = answer->status;
    result.document.url = std::move(answer->url);
    result.document.contentType = std::move(answer->contentType);
    result.document.disposition = std::move(answer->disposition);
    result.document.referrer = std::move(answer->referrer);
    for (const std::string& text : answer->policies)
        result.document.policies.push_back(ZepraBrowser::FramePolicy::parsePolicy(text));
    result.document.body = std::move(*body);
    return result;
}

// ---------------------------------------------------------------------------
// Documents, cookies, storage
// ---------------------------------------------------------------------------

uint32_t PageClient::localDocument(const LocalDocument& asked) {
    const auto answer = ask<LocalDocumentAnswer>(asked);
    return answer ? answer->doc : 0;
}

void PageClient::documentGone(uint32_t doc) {
    storageNews_.erase(doc);
    for (const auto& weak : storages_)
        if (const auto storage = weak.lock(); storage && storage->doc() == doc) storage->deny();
    if (doc > kTabDocument) send(DocumentGone{doc});   // the tab's own ends with the process
}

bool PageClient::documentPolicies(uint32_t doc, const std::vector<std::string>& contents) {
    DocumentPolicies message{doc, metaPolicyTexts(contents)};
    return message.policies.empty() || call(DocumentPolicies::kType, encode(message)).has_value();
}

std::string PageClient::cookies(uint32_t doc) {
    auto answer = ask<CookieGetAnswer>(CookieGet{doc});
    return answer ? readBody(std::move(answer->body)).value_or("") : std::string();
}

bool PageClient::setCookie(uint32_t doc, const std::string& text) {
    const auto answer = ask<CookieSetAnswer>(CookieSet{doc, text});
    return answer && answer->taken;
}

WebCore::PageServices PageClient::servicesOf(uint32_t doc, StorageUse use) {
    std::erase_if(storages_, [](const auto& weak) { return weak.expired(); });
    auto storage = std::make_shared<RemoteStorage>(*this, doc, doc == 0 ? StorageUse::Denied : use);
    storages_.push_back(storage);
    return {std::move(storage), std::make_shared<DeniedIdb>(),
            [](WebCore::PlatformClient&, bool) { return std::make_unique<QuietPlatform>(); }};
}

void PageClient::storageNews(uint32_t doc) {
    storageNews_.insert(doc);
    for (const auto& weak : storages_)
        if (const auto storage = weak.lock(); storage && storage->doc() == doc) storage->tell();
}

// ---------------------------------------------------------------------------
// Events
// ---------------------------------------------------------------------------

bool PageClient::sendEvent(MessageType type, const std::vector<uint8_t>& payload) {
    // What stays queued goes out from the main loop, which another thread does
    // not wake: it waits instead. So does a new address: a call on the other
    // pipe must not come before it.
    const bool waits = !onMainThread() || type == MessageType::HistoryUpdate;
    Ipc::SendResult result = waits ? Ipc::SendResult::QueueFull : events_.send(type, payload);
    if (result == Ipc::SendResult::QueueFull) {
        const auto started = steady_clock::now();
        result = events_.sendWaiting(type, payload, kLongestSend);
        WebCore::excludeWaitFromScriptTime(steady_clock::now() - started);
    }
    // _Exit(): other threads still run, and the destructors of static objects
    // would take things away under them
    if (result == Ipc::SendResult::Closed) std::_Exit(0);
    if (result == Ipc::SendResult::QueueFull) {
        std::fprintf(stderr, "[Page] the browser does not read\n");
        std::_Exit(1);
    }
    return result != Ipc::SendResult::Refused;
}

void PageClient::console(const ConsoleLine& line) {
    const int number = consoleLines_.next();
    if (number <= kMostConsoleLines) {
        send(line);
    } else if (number == kMostConsoleLines + 1) {
        send(ConsoleLine{ConsoleLevel::Warn, "Too many console lines: the rest of this second is left out", "", 0});
    }
}

int PageClient::PerSecond::next() {
    const auto now = steady_clock::now();
    if (now - second >= std::chrono::seconds(1)) {
        second = now;
        count = 0;
    }
    return ++count;
}

// ---------------------------------------------------------------------------
// The history, and other pages
// ---------------------------------------------------------------------------

std::string PageClient::historyEntry(HistoryEntry entry) {
    if (encode(HistoryUpdate{entry.push, entry.url}).empty()) return "its address is too long";
    if (!entry.push) {
        replacing_ = std::move(entry);
        return {};
    }
    if (pushes_.next() > kMostPushes) return "the page makes too many in a second";
    sendHistory();
    return sendEntry(entry) ? std::string() : "the browser does not take its state";
}

void PageClient::sendHistory() {
    if (!replacing_) return;
    HistoryEntry entry = std::move(*replacing_);
    replacing_.reset();
    if (sendEntry(entry)) return;
    complain("The browser does not take this history.state: it is lost when the page is left");
    entry.state.reset();
    sendEntry(entry);
}

bool PageClient::sendEntry(const HistoryEntry& entry) {
    HistoryUpdate update{entry.push, entry.url, entry.state != nullptr, 0, entry.manualScroll, entry.leftAt};
    if (entry.state && (update.uploadId = upload(*entry.state)) == 0) return false;
    return send(update);
}

void PageClient::traverse(int32_t delta) {
    sendHistory();
    send(HistoryTraverse{delta});
}

void PageClient::navigate(NavigateRequest request, std::string_view body) {
    sendHistory();
    const std::string to = "Not opened: " + fitText(request.url, 300);
    if (const int number = navigations_.next(); number > kMostNavigations) {
        if (number == kMostNavigations + 1) complain(to + " (and what follows in this second): the page opens too many");
        return;
    }
    // The three types a form has; the browser takes no other
    if (request.post && !isFormType(request.contentType)) return complain(to + ": a form cannot be sent as " + fitText(request.contentType, 100));
    // Before the upload, which would stay with the browser when nothing asks for it
    if (encode(request).empty()) return complain(to + ": the address is too long");
    if (!body.empty() && (request.uploadId = upload(body)) == 0) return complain(to + ": the form is too large to send");
    send(request);
}

} // namespace Zepra::PageProcess
