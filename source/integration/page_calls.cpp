// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_calls.cpp
 * @brief What a page process asks for and gets an answer to: requests, the
 *        documents of its frames, cookies and storage
 *
 * Every call gets exactly one answer, or its process ends. Each function says
 * by its place which thread it is for: the io thread first, the main thread last.
 */

#include "page_connection.hpp"

#include "fetch_pool.hpp"
#include "page_address.hpp"
#include "scripting/frame_host.hpp"
#include "site.hpp"

#include <algorithm>
#include <cstdlib>
#include <iostream>

namespace ZepraBrowser {

namespace PP = Zepra::PageProcess;
using Broker::FrameRecord;
using Broker::FrameToken;
using Zepra::Ipc::MessageType;
using Zepra::Ipc::RpcStatus;
using Zepra::WebCore::StorageKind;

namespace {

constexpr size_t kMostFetches = 10;      // of fetchPool()'s 16 threads: other tabs need some
constexpr size_t kMostFrames = 5;        // of framePool()'s 8
// At a time. A frame has two for a moment, the blank page it starts with and
// the one that comes: enough for a page with 100 frames.
constexpr size_t kMostDocuments = 256;
constexpr size_t kMostPolicies = 2 * PP::kMostPolicies;   // of a document: headers and <meta>, its maker's too
constexpr size_t kMostPolicyMemory = 1024 * 1024;         // of a document
// What a document may cost besides its policies and addresses: above all the
// changes of its storage that wait for it (StorageLimits::waitingChanges)
constexpr size_t kDocumentBytes = 192 * 1024;
constexpr size_t kMostUploads = 1024;
// While a request is sent there is its upload, and so many copies of it: in the
// broker's request and the one for the transport, httpRequest()'s options,
// NXNet's request and the bytes for the socket. PageLimits::copyBytes has room
// for those of the largest upload.
constexpr uint64_t kUploadCopies = 5;
constexpr const char* kNotLoaded = "The page could not be loaded";

} // namespace

bool losesOrigin(const FramePolicy::ContentPolicies& policies) {
    return std::any_of(policies.begin(), policies.end(), [](const FramePolicy::ContentPolicy& policy) {
        return policy.sandbox && Zepra::WebCore::parseFrameSandbox(*policy.sandbox, {}).opaqueOrigin;
    });
}

// ---------------------------------------------------------------------------
// Answers
// ---------------------------------------------------------------------------

void PageConnection::answer(uint64_t call, RpcStatus status, std::vector<uint8_t> payload) {
    if (closed_) return;
    if (answers_.empty()) {
        switch (requests_.answer(rpc_, call, status, payload)) {
            case Zepra::Ipc::SendResult::QueueFull: break;
            case Zepra::Ipc::SendResult::Refused: requests_.answer(rpc_, call, RpcStatus::Failed, {}); return;
            default: return;
        }
    }
    answers_.push_back({call, status, std::move(payload)});
}

void PageConnection::flushAnswers() {
    rpc_.flush();
    while (!answers_.empty()) {
        const Answer& next = answers_.front();
        if (requests_.answer(rpc_, next.call, next.status, next.payload) == Zepra::Ipc::SendResult::QueueFull) return;
        answers_.pop_front();
    }
}

template <class T> bool PageConnection::replyWithBody(uint64_t call, T message, std::string body, HeldBytes held) {
    bool fits = PP::startBody(message, body, 1);
    if (fits && message.body.id != 0) {
        const size_t position = message.body.first.size();
        message.body.id = keepBody(std::make_shared<const std::string>(std::move(body)), position, std::move(held));
        fits = message.body.id != 0;
    }
    if (fits) reply(call, message);
    else answer(call, RpcStatus::Failed);
    return fits;
}

uint32_t PageConnection::keepBody(Shared<std::string> bytes) { return keepBody(std::move(bytes), 0, {}); }

/// `held`: what is counted of it already
uint32_t PageConnection::keepBody(Shared<std::string> bytes, size_t position, HeldBytes held) {
    if (held.bytes() == 0) held = HeldBytes(memory_);
    if (bytes->size() > PP::kMostBody || !held.resize(bytes->size())) return 0;
    std::lock_guard lock(mutex_);
    if (nextBody_ == UINT32_MAX) return 0;
    const uint32_t id = nextBody_++;
    bodies_.emplace(id, Kept{std::move(bytes), position, std::move(held)});
    return id;
}

void PageConnection::dropBody(uint32_t id) {
    std::unique_lock lock(mutex_);
    const auto body = bodies_.extract(id);   // (goes after the lock)
    lock.unlock();
}

void PageConnection::readBody(uint64_t call, const PP::BodyRead& read) {
    PP::BodyReadAnswer message;
    bool never = false, moved = false, last = false;
    {
        std::lock_guard lock(mutex_);
        never = read.bodyId >= nextBody_;
        if (const auto found = bodies_.find(read.bodyId); found != bodies_.end()) {
            Kept& body = found->second;
            moved = read.offset != body.position;
            message.piece = body.bytes->substr(body.position, PP::kBodyPiece);
            body.position += message.piece.size();
            last = body.position == body.bytes->size();
        }
    }
    if (never) return breach("a body that never was");
    if (moved) return breach("a body not read in order");
    if (last) dropBody(read.bodyId);
    if (message.piece.empty()) return answer(call, RpcStatus::Refused);
    reply(call, message);
}

// ---------------------------------------------------------------------------
// Which call it is
// ---------------------------------------------------------------------------

PageConnection::Known PageConnection::find(uint32_t number, Document& out) const {
    std::lock_guard lock(mutex_);
    const auto found = documents_.find(number);
    if (found == documents_.end()) return number != 0 && number < nextDocument_ ? Known::Gone : Known::Never;
    out = found->second;
    return Known::Yes;
}

bool PageConnection::named(uint64_t call, uint32_t number, Document& out) {
    switch (find(number, out)) {
        case Known::Yes: return true;
        case Known::Gone: answer(call, RpcStatus::Refused); return false;
        case Known::Never: break;
    }
    breach("a document that never was");
    return false;
}

void PageConnection::handleCall(Zepra::Ipc::RpcRequests::Request request) {
    {
        std::unique_lock lock(mutex_);
        if (!status_.ready || origin_.empty()) {
            lock.unlock();
            return breach("a call before there is a document");
        }
    }
    const uint64_t call = request.id;
    const auto payload = std::span<const uint8_t>(request.body);
    Document document;
    switch (request.type) {
        case MessageType::Fetch: {
            PP::FetchRequest asked;
            if (read(payload, asked)) startFetch(call, std::move(asked));
            return;
        }
        case MessageType::FetchCancel: {
            PP::FetchCancel cancel;
            if (!read(payload, cancel)) return;
            cancelFetch(cancel);
            return answer(call, RpcStatus::Ok);
        }
        case MessageType::BodyRead: {
            PP::BodyRead asked;
            if (read(payload, asked)) readBody(call, asked);
            return;
        }
        case MessageType::UploadChunk: {
            PP::UploadChunk chunk;
            if (read(payload, chunk)) addUpload(call, std::move(chunk));
            return;
        }
        case MessageType::CookieGet: {
            PP::CookieGet asked;
            if (read(payload, asked) && named(call, asked.doc, document))
                replyWithBody(call, PP::CookieGetAnswer{}, wiring_->cookies->readForScript(document.token));
            return;
        }
        case MessageType::CookieSet: {
            PP::CookieSet asked;
            if (read(payload, asked) && named(call, asked.doc, document))
                reply(call, PP::CookieSetAnswer{wiring_->cookies->writeFromScript(document.token, asked.text)});
            return;
        }
        case MessageType::DocumentPolicies: {
            PP::DocumentPolicies asked;
            if (read(payload, asked)) addPolicies(call, asked);
            return;
        }
        case MessageType::StorageOp: {
            PP::StorageOp op;
            if (!read(payload, op)) return;
            const std::shared_ptr<PageUpload> value = takeUpload(op.uploadId);
            if (!value || !named(call, op.doc, document)) return;
            queues_->toMain([self = shared_from_this(), call, op = std::move(op), value] { self->storageCall(call, op, *value); });
            return;
        }
        case MessageType::FrameDocument: {
            PP::FrameDocument asked;
            if (read(payload, asked)) startFrame(call, std::move(asked));
            return;
        }
        case MessageType::LocalDocument: {
            PP::LocalDocument asked;
            Document maker;
            if (!read(payload, asked) || !named(call, asked.around, document) || !named(call, asked.maker, maker)) return;
            if (leaving_) return answer(call, RpcStatus::Refused);
            queues_->toMain([self = shared_from_this(), call, asked, around = document.token, maker = maker.token] {
                self->localDocument(call, asked, around, maker);
            });
            return;
        }
        default: return breach(std::string("no handler for ") + Zepra::Ipc::ruleFor(static_cast<uint16_t>(request.type))->name);
    }
}

// ---------------------------------------------------------------------------
// Uploads
// ---------------------------------------------------------------------------

void PageConnection::addUpload(uint64_t call, PP::UploadChunk chunk) {
    if (chunk.uploadId == 0) return breach("an upload without a number");
    Upload& upload = uploads_[chunk.uploadId];
    if (upload.complete) return breach("more of an upload that was complete");
    if (!upload.bytes) upload.bytes = std::make_shared<PageUpload>(uploadMemory_);
    upload.complete = chunk.last;
    if (uploads_.size() <= kMostUploads && upload.bytes->size() + chunk.piece.size() <= PP::kMostUpload &&
        upload.bytes->add(std::move(chunk.piece), PP::kBodyPiece))
        return answer(call, RpcStatus::Ok);
    uploads_.erase(chunk.uploadId);
    answer(call, RpcStatus::Refused);
}

std::shared_ptr<PageUpload> PageConnection::takeUpload(uint32_t id) {
    if (id == 0) return std::make_shared<PageUpload>();
    const auto found = uploads_.find(id);
    if (found == uploads_.end() || !found->second.complete) {
        breach("an upload that is not there");
        return nullptr;
    }
    std::shared_ptr<PageUpload> bytes = std::move(found->second.bytes);
    uploads_.erase(found);
    return bytes;
}

// ---------------------------------------------------------------------------
// Bodies under way
// ---------------------------------------------------------------------------

/// Counts the body of the request that this thread works for
class PageConnection::UnderWay {
public:
    UnderWay(const PageConnection& page, Job& job) : page_(page), job_(job) { current = this; }
    ~UnderWay() { current = nullptr; }
    UnderWay(const UnderWay&) = delete;
    UnderWay& operator=(const UnderWay&) = delete;

    bool grows(uint64_t bytes) {
        if (page_.closed_ || job_.cancelled) return false;
        if (bytes <= PP::kMostBody && job_.answer.resize(bytes)) return true;
        job_.tooLarge = true;
        return false;
    }

    static thread_local UnderWay* current;

private:
    const PageConnection& page_;
    Job& job_;
};

thread_local PageConnection::UnderWay* PageConnection::UnderWay::current = nullptr;

bool pageBodyGrows(uint64_t bytes) {
    return !PageConnection::UnderWay::current || PageConnection::UnderWay::current->grows(bytes);
}

bool PageConnection::startUpload(Job& job) {
    job.copies = HeldBytes(copyMemory_);
    return job.copies.resize(job.upload->size() * kUploadCopies);
}

/// `ask` gets the upload in the request's place for it
template <class Answer, class Ask> Answer PageConnection::runJob(Job& job, std::string& upload, Ask ask) {
    Answer answer;
    if (!closed_ && !job.cancelled) {
        UnderWay underWay(*this, job);
        upload = job.upload->join();
        answer = ask();
        // (the transport may have counted a part, or nothing)
        if (!job.tooLarge) underWay.grows(answer.body.size());
        if (job.tooLarge || closed_ || job.cancelled) std::string().swap(answer.body);
    }
    std::string().swap(upload);
    job.upload.reset();
    job.copies.resize(0);
    return answer;
}

// ---------------------------------------------------------------------------
// Requests
// ---------------------------------------------------------------------------

void PageConnection::startFetch(uint64_t call, PP::FetchRequest asked) {
    std::shared_ptr<PageUpload> body = takeUpload(asked.uploadId);
    if (!body) return;
    Document document;
    if (!named(call, asked.doc, document)) return;
    if (leaving_ && !asked.keepalive) return answer(call, RpcStatus::Refused);
    const std::optional<std::string> url = browserUrl(asked.url);
    if (!url) {
        PP::FetchAnswer message;
        message.error = "Not a valid URL";
        return reply(call, message);
    }
    Fetch fetch;
    fetch.fetchId = asked.fetchId;
    fetch.call = call;
    fetch.document = document;
    fetch.request = {*url, std::move(asked.method), std::move(asked.headers), {}, std::move(asked.destination),
                     std::move(asked.mode), std::move(asked.credentials), browserUrl(asked.askedFrom).value_or("")};
    fetch.priority = asked.priority;
    fetch.keepalive = asked.keepalive;
    fetch.job = std::make_shared<Job>();
    fetch.job->upload = std::move(body);
    fetch.job->answer = HeldBytes(memory_);
    fetches_.emplace(nextFetch_++, std::move(fetch));
    runFetches();
}

void PageConnection::runFetches() {
    for (auto& [serial, fetch] : fetches_) fetch.noRoom = false;
    while (!closed_ && fetchesRunning_ < kMostFetches) {
        auto next = fetches_.end();
        for (auto it = fetches_.begin(); it != fetches_.end(); ++it)
            if (!it->second.running && !it->second.noRoom &&
                (next == fetches_.end() || it->second.priority < next->second.priority))
                next = it;
        if (next == fetches_.end()) return;
        Fetch& fetch = next->second;
        // (the end of an upload that runs comes back here)
        if (!startUpload(*fetch.job)) {
            fetch.noRoom = true;
            continue;
        }
        fetch.running = true;
        ++fetchesRunning_;
        const std::string host = FetchPool::hostOf(fetch.request.url);
        wiring_->post(PagePool::Fetch, host, fetch.priority,
                      [self = shared_from_this(), serial = next->first, document = fetch.document, job = fetch.job,
                       request = std::move(fetch.request)]() mutable {
                          std::string reason;
                          auto response = self->runJob<Broker::PageResponse>(*job, request.body, [&] {
                              return self->wiring_->fetch(document.token, request, document.pageId, &reason);
                          });
                          self->queues_->toIo([self, serial, job, response = std::move(response), reason]() mutable {
                              self->fetched(serial, *job, std::move(response), reason);
                          });
                      });
    }
}

void PageConnection::fetched(uint64_t serial, Job& job, Broker::PageResponse response, const std::string& reason) {
    --fetchesRunning_;
    if (const auto found = fetches_.find(serial); found != fetches_.end()) {
        const uint64_t call = found->second.call;
        fetches_.erase(found);
        if (!reason.empty()) note(reason);
        PP::FetchAnswer message;
        message.status = response.status;
        message.statusText = std::move(response.statusText);
        message.headers = std::move(response.headers);
        message.url = std::move(response.url);
        message.opaque = response.opaque;
        message.tainted = response.tainted;
        message.error = std::move(response.error);
        if (job.tooLarge) answer(call, RpcStatus::Failed);
        else replyWithBody(call, std::move(message), std::move(response.body), std::move(job.answer));
    }
    runWaiting();
}

/// Unless the transport asks pageBodyGrows(), one that runs keeps its thread to
/// the end, and what it brings is dropped
void PageConnection::cancelFetch(const PP::FetchCancel& cancel) {
    if (cancel.bodyId != 0) dropBody(cancel.bodyId);
    if (cancel.fetchId == 0) return;
    for (auto it = fetches_.begin(); it != fetches_.end();) {
        if (it->second.fetchId == cancel.fetchId) {
            it->second.job->cancelled = true;
            answer(it->second.call, RpcStatus::Failed);
            it = fetches_.erase(it);
        } else {
            ++it;
        }
    }
}

// ---------------------------------------------------------------------------
// Documents of frames
// ---------------------------------------------------------------------------

void PageConnection::startFrame(uint64_t call, PP::FrameDocument asked) {
    std::shared_ptr<PageUpload> body = takeUpload(asked.uploadId);
    if (!body) return;
    Document around, asker;
    if (!named(call, asked.around, around)) return;
    // Whoever asked may be gone since: then the page around the frame asks
    if (asked.asker == 0) asker = around;
    else if (const Known known = find(asked.asker, asker); known == Known::Never) return breach("a document that never was");
    else if (known == Known::Gone) asker = around;
    if (leaving_) return answer(call, RpcStatus::Refused);

    PP::FrameDocumentAnswer message;
    message.kind = PP::FrameDocumentAnswer::Kind::Error;
    const std::optional<std::string> url = browserUrl(asked.url);
    if (!url || !Security::isHttpScheme(*url)) {   // (the page has the others itself)
        message.error = "The page may not show this address.";
        return reply(call, message);
    }
    if (!Security::sameOrigin(*url, origin_)) {
        message.kind = PP::FrameDocumentAnswer::Kind::OtherOrigin;
        return reply(call, message);
    }
    Frame frame{call, around.token, asker.token, {}, asked.opaque, std::make_shared<Job>()};
    frame.job->upload = std::move(body);
    frame.job->answer = HeldBytes(memory_);
    frame.request.url = *url;
    frame.request.method = asked.post ? "POST" : "GET";
    frame.request.contentType = std::move(asked.contentType);
    frame.request.referrerPolicy = std::move(asked.referrerPolicy);
    frame.request.sameOriginOnly = true;
    framesWaiting_.push_back(std::move(frame));
    runFrames();
}

void PageConnection::runFrames() {
    while (!closed_ && framesRunning_ < kMostFrames && !framesWaiting_.empty() && startUpload(*framesWaiting_.front().job)) {
        ++framesRunning_;
        queues_->toMain([self = shared_from_this(), frame = std::move(framesWaiting_.front())]() mutable {
            self->loadFrame(std::move(frame));
        });
        framesWaiting_.pop_front();
    }
}

void PageConnection::addPolicies(uint64_t call, const PP::DocumentPolicies& asked) {
    Document document;
    if (!named(call, asked.doc, document)) return;
    FramePolicy::ContentPolicies policies;
    for (const std::string& text : asked.policies) FramePolicy::addMetaPolicy(policies, text);
    const size_t bytes = FramePolicy::memoryOf(policies);
    {
        std::lock_guard lock(mutex_);
        const auto found = documents_.find(asked.doc);
        if (found == documents_.end()) return;   // (closed meanwhile)
        Document& known = found->second;
        known.policies += asked.policies.size();
        known.policyBytes += bytes;
        // Once is for good: a policy that the browser does not know is never forgotten
        if (known.policies > kMostPolicies || known.policyBytes > kMostPolicyMemory ||
            !known.held->resize(known.held->bytes() + bytes))
            known.policies = kMostPolicies + 1;
        document.policies = known.policies;
    }
    // Refused, the page makes no frames
    if (document.policies > kMostPolicies) return answer(call, RpcStatus::Refused);
    wiring_->frames->addFramePolicies(document.token, policies);
    answer(call, RpcStatus::Ok);
}

void PageConnection::documentGone(uint32_t number) {
    Document document;
    if (number == PP::kTabDocument) return breach("the tab's document gone without the process");
    switch (find(number, document)) {
        case Known::Never: return breach("a document that never was");
        case Known::Gone: return;
        case Known::Yes: break;
    }
    {
        std::lock_guard lock(mutex_);
        documents_.erase(number);
    }
    queues_->toMain([self = shared_from_this(), number, document] { self->dropDocument(number, document); });
}

// ---------------------------------------------------------------------------
// Main thread
// ---------------------------------------------------------------------------

void PageConnection::loadFrame(Frame frame) {
    const std::optional<FrameRecord> around = wiring_->frames->lookup(frame.around);
    std::optional<FrameRecord> asker = wiring_->frames->lookup(frame.asker);
    if (!asker) asker = around;
    if (closed_ || !around) {
        Broker::DocumentAnswer none;
        none.error = kNotLoaded;
        return frameLoaded(frame, -1, none);
    }
    const int pageId = wiring_->newPageId(tabId_);
    const std::string host = FetchPool::hostOf(frame.request.url);
    wiring_->post(PagePool::Frame, host, 1, [self = shared_from_this(), frame = std::move(frame), asker = std::move(*asker), pageId]() mutable {
        const auto wanted = [&self] { return !self->closed_ && !self->leaving_; };
        auto answer = std::make_shared<Broker::DocumentAnswer>(self->runJob<Broker::DocumentAnswer>(*frame.job, frame.request.body, [&] {
            return self->wiring_->document(asker, frame.around, pageId, frame.request, wanted);
        }));
        self->queues_->toMain([self, frame, pageId, answer] { self->frameLoaded(frame, pageId, *answer); });
    });
}

void PageConnection::frameLoaded(const Frame& frame, int pageId, Broker::DocumentAnswer& answer) {
    using Kind = PP::FrameDocumentAnswer::Kind;
    PP::FrameDocumentAnswer message;
    message.kind = Kind::Error;
    const std::optional<FrameRecord> around = wiring_->frames->lookup(frame.around);
    if (answer.leftOrigin || (answer.error.empty() && !Security::sameOrigin(answer.url, origin_))) {
        message.kind = Kind::OtherOrigin;
    } else if (!answer.error.empty() || !around || closed_ || leaving_ || frame.job->tooLarge) {
        message.error = answer.error.empty() ? kNotLoaded : answer.error;
        if (!answer.reason.empty()) note(answer.reason);
    } else if (answer.status == 204 || answer.status == 205) {
        message.kind = Kind::NoContent;
    } else {
        const std::string site = Zepra::Networking::isSameSite(around->cookieInitiator, answer.url)
                                     ? answer.url : std::string(Security::kOpaqueInitiator);
        FrameRecord record = FrameRecord::forDocument(pageId, tabId_, answer.url, frame.opaque || losesOrigin(answer.policies), site);
        record.framePolicies = answer.policies;
        record.setAround(*around);
        message.doc = addDocument(std::move(record));
        pageId = -1;   // the document's now
        if (message.doc == 0) {
            message.error = kNotLoaded;
        } else {
            message.kind = Kind::Document;
            message.status = answer.status;
            message.url = std::move(answer.url);
            message.contentType = std::move(answer.contentType);
            message.disposition = std::move(answer.disposition);
            message.referrer = std::move(answer.referrer);
            message.policies = PP::headerPolicyTexts(answer.policyHeaders);
        }
    }
    if (pageId != -1) wiring_->forgetPageId(pageId);
    std::string body = message.kind == Kind::Document ? std::move(answer.body) : std::string();
    queues_->toIo([self = shared_from_this(), call = frame.call, job = frame.job, message = std::move(message),
                   body = std::move(body)]() mutable {
        const uint32_t number = message.doc;
        --self->framesRunning_;
        // One that the page never hears of has no use
        if (!self->replyWithBody(call, std::move(message), std::move(body), std::move(job->answer)) && number != 0)
            self->documentGone(number);
        self->runWaiting();
    });
}

void PageConnection::localDocument(uint64_t call, const PP::LocalDocument& asked, FrameToken aroundToken, FrameToken makerToken) {
    const std::optional<FrameRecord> around = wiring_->frames->lookup(aroundToken);
    const std::optional<FrameRecord> maker = wiring_->frames->lookup(makerToken);
    uint32_t number = 0;
    if (around && maker && !closed_) {
        FrameRecord record = FrameRecord::forDocument(wiring_->newPageId(tabId_), tabId_, maker->documentUrl,
                                                      asked.opaque || maker->origin.opaque, maker->cookieInitiator);
        record.framePolicies = maker->framePolicies;
        record.setAround(*around);
        number = addDocument(std::move(record));
    }
    queues_->toIo([self = shared_from_this(), call, number] {
        if (number != 0) self->reply(call, PP::LocalDocumentAnswer{number});
        else self->answer(call, RpcStatus::Refused);
    });
}

void PageConnection::storageCall(uint64_t call, const PP::StorageOp& op, PageUpload& value) {
    if (closed_) return;
    const auto found = storage_.find(op.doc);
    PP::StorageOpAnswer message;
    std::string body;
    const bool kept = found != storage_.end() && found->second.host->use() == Zepra::WebCore::StorageUse::Kept;
    if (kept) {
        Zepra::WebCore::WebStorageHost& host = *found->second.host;
        const StorageKind kind = op.area == PP::StorageArea::Session ? StorageKind::Session : StorageKind::Local;
        const auto text = [&](std::optional<std::string> got) {
            message.found = got.has_value();
            if (got) body = std::move(*got);
        };
        switch (op.op) {
            case PP::StorageOpKind::Get: text(host.get(kind, op.key)); break;
            case PP::StorageOpKind::Set:
                message.ok = value.size() <= Zepra::WebCore::StorageArea::kDefaultQuota &&
                             host.set(kind, op.key, op.uploadId != 0 ? value.join() : op.value);
                break;
            case PP::StorageOpKind::Remove: host.remove(kind, op.key); break;
            case PP::StorageOpKind::Clear: host.clear(kind); break;
            case PP::StorageOpKind::Key: text(host.key(kind, op.index)); break;
            case PP::StorageOpKind::Length: message.number = host.length(kind); break;
            case PP::StorageOpKind::TakeChanges: {
                found->second.told = false;
                std::vector<PP::StorageChange> changes;
                const auto copy = [](const std::shared_ptr<const std::string>& from) {
                    return from ? std::optional(*from) : std::nullopt;
                };
                for (const auto& change : host.takeChanges())
                    changes.push_back({change.kind == StorageKind::Session ? PP::StorageArea::Session : PP::StorageArea::Local,
                                       change.cleared, change.key, copy(change.oldValue), copy(change.newValue), change.url});
                body = PP::packChanges(changes);
                break;
            }
        }
    }
    auto held = std::make_shared<HeldBytes>(memory_);
    const bool fits = held->resize(body.size());
    if (!fits) body = {};
    queues_->toIo([self = shared_from_this(), call, kept, fits, held, message, body = std::move(body)]() mutable {
        if (kept && fits) self->replyWithBody(call, message, std::move(body), std::move(*held));
        else self->answer(call, kept ? RpcStatus::Failed : RpcStatus::Refused);
    });
}

FrameToken PageConnection::begin(FrameRecord record) {
    {
        std::lock_guard lock(mutex_);
        origin_ = record.origin.serialize() + "/";
    }
    addDocument(std::move(record));
    return tokenOf(PP::kTabDocument);
}

FrameToken PageConnection::tokenOf(uint32_t number) const {
    Document document;
    return find(number, document) == Known::Yes ? document.token : FrameToken();
}

uint32_t PageConnection::addDocument(FrameRecord record) {
    const int pageId = record.pageId;
    Document document;
    document.pageId = pageId;
    document.policies = record.framePolicies.size();
    document.policyBytes = FramePolicy::memoryOf(record.framePolicies);
    document.held = std::make_shared<HeldBytes>(memory_);
    size_t bytes = kDocumentBytes + document.policyBytes + record.documentUrl.size() + record.cookieInitiator.size();
    for (const std::string& origin : record.ancestorOrigins) bytes += sizeof(origin) + origin.size();
    uint32_t number = 0;
    FrameToken token;
    {
        std::lock_guard lock(mutex_);
        if (documents_.size() < kMostDocuments && nextDocument_ <= wiring_->limits.documents) number = nextDocument_;
    }
    if (!document.held->resize(bytes)) number = 0;
    if (number != 0) token = wiring_->frames->commit(std::move(record));
    if (!token) {
        if (pageId != tabId_) wiring_->forgetPageId(pageId);
        return 0;
    }
    Storage& storage = storage_[number];
    storage.host = wiring_->storage->hostOf(token, memory_);
    storage.host->setNews([weak = weak_from_this(), number] {
        const auto self = weak.lock();
        if (!self) return;
        const auto found = self->storage_.find(number);
        if (found == self->storage_.end() || found->second.told) return;
        found->second.told = true;
        self->send(PP::StorageChanged{number});
    });
    // Last: from here on the io thread knows it
    std::lock_guard lock(mutex_);
    ++nextDocument_;
    document.token = token;
    documents_[number] = std::move(document);
    return number;
}

/// Brokers free what the document had on the thread that revokes, without locks
void PageConnection::revoke(FrameToken token) {
#if !defined(NDEBUG) || defined(__SANITIZE_ADDRESS__)
    if (!queues_->onMainThread()) {
        std::cerr << "[Isolation] a document revoked on another thread than the main one\n";
        std::abort();
    }
#endif
    wiring_->frames->revoke(token);
}

void PageConnection::dropDocument(uint32_t number, const Document& document) {
    storage_.erase(number);
    revoke(document.token);
    if (document.pageId != tabId_) wiring_->forgetPageId(document.pageId);
}

void PageConnection::leave() {
    leaving_ = true;
    queues_->toIo([self = shared_from_this()] {
        for (auto it = self->fetches_.begin(); it != self->fetches_.end();) {
            if (it->second.keepalive) {
                ++it;
                continue;
            }
            it->second.job->cancelled = true;
            self->answer(it->second.call, RpcStatus::Failed);
            it = self->fetches_.erase(it);
        }
        self->runFetches();
    });
}

void PageConnection::close() {
    shut();
    std::map<uint32_t, Document> documents;
    {
        std::lock_guard lock(mutex_);
        documents.swap(documents_);
        bodies_.clear();
    }
    for (const auto& [number, document] : documents) dropDocument(number, document);
}

} // namespace ZepraBrowser
