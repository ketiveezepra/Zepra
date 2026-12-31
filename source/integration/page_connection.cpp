// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_connection.cpp
 * @brief The channels of a page process, what it is told, and the messages it
 *        gets no answer to
 */

#include "page_connection.hpp"

#include "page_address.hpp"
#include "page_process_sandbox.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>

namespace ZepraBrowser {

namespace PP = Zepra::PageProcess;
using Zepra::Ipc::MessageType;
using Zepra::Ipc::ReceiveResult;
using Zepra::Ipc::SendResult;

namespace {

constexpr size_t kMostInRound = 256;       // messages of one page before the next page's turn
constexpr int kMostEvents = 20000;         // in a second
constexpr int kMostLines = 200;            // console lines in a second
constexpr size_t kMostLinesWaiting = 2000;
constexpr size_t kMostAsked = 1000;        // waiting for the main thread
constexpr size_t kMostPrinted = 1024 * 1024;
constexpr size_t kMostPrintedLine = 4096;
constexpr size_t kMostOpenCalls = 64;
// Messages to a page without room. What the user can do in PageLimits::stuck is far less.
constexpr size_t kMostWaiting = 2000;
constexpr size_t kMostWaitingBytes = 4 * 1024 * 1024;

Zepra::Ipc::ChannelOptions channelOptions(Zepra::Ipc::Pipe pipe) {
    Zepra::Ipc::ChannelOptions options{Zepra::Ipc::Side::Browser, pipe, Zepra::Ipc::LockKind::Web};
    // Full answers to all calls that can be open
    if (pipe == Zepra::Ipc::Pipe::Rpc) options.mostQueuedBytes = 8 * 1024 * 1024;
    return options;
}

/// Counts an event; false when there were too many in this second
bool within(PageConnection::Clock::time_point& second, int& count, int most) {
    const auto now = PageConnection::Clock::now();
    if (now - second >= std::chrono::seconds(1)) {
        second = now;
        count = 0;
    }
    return ++count <= most;
}

} // namespace

PageConnection::PageConnection(Shared<PageHostWiring> wiring, std::shared_ptr<PageQueues> queues,
                               std::shared_ptr<PageMemory> all, int tabId, PageEnds& ends)
    : wiring_(std::move(wiring)),
      queues_(std::move(queues)),
      tabId_(tabId),
      outputPrefix_("[page " + std::to_string(ends.process.pid()) + "] "),
      memory_(std::make_shared<PageMemory>(wiring_->limits.processBytes, std::move(all), wiring_->limits.leastBytes)),
      uploadMemory_(std::make_shared<PageMemory>(wiring_->limits.uploadBytes, memory_)),
      copyMemory_(std::make_shared<PageMemory>(wiring_->limits.copyBytes)),
      events_(std::move(ends.events), channelOptions(Zepra::Ipc::Pipe::Events)),
      rpc_(std::move(ends.rpc), channelOptions(Zepra::Ipc::Pipe::Rpc)),
      askedHeld_(memory_),
      output_(std::move(ends.output)),
      requests_(kMostOpenCalls) {}

// ---------------------------------------------------------------------------
// The end
// ---------------------------------------------------------------------------

void PageConnection::shut() {
    closed_ = true;
    events_.close();
    rpc_.close();
    queues_->waiter().wake();
}

void PageConnection::fail(PageFailure why, std::string detail) {
    {
        std::lock_guard lock(mutex_);
        if (status_.failure == PageFailure::None) {
            status_.failure = why;
            status_.detail = std::move(detail);
        }
    }
    shut();
    queues_->wakeMain(true);
}

bool PageConnection::finished() {
    if (closed_ && !finished_) {
        printOutput(true);
        finished_ = true;
    }
    return finished_;
}

// ---------------------------------------------------------------------------
// To the page
// ---------------------------------------------------------------------------

/// With outMutex_ held: what waited goes to the channel as far as it has room
void PageConnection::pushOut() {
    events_.flush();
    while (!waiting_.empty()) {
        const Waiting& next = waiting_.front();
        if (events_.send(next.type, next.payload) == SendResult::QueueFull) return;
        waitingBytes_ -= next.payload.size();
        waiting_.pop_front();
    }
    for (auto it = newest_.begin(); it != newest_.end(); it = newest_.erase(it))
        if (events_.send(it->first, it->second) == SendResult::QueueFull) return;
}

void PageConnection::sendPayload(MessageType type, std::vector<uint8_t> payload, Keep keep, uint32_t body) {
    if (closed_) return;
    if (payload.empty() && type != MessageType::Unload) {
        std::cerr << "[Isolation] a message of type " << static_cast<int>(type) << " does not fit\n";
        return;
    }
    uint32_t unread = 0;
    bool tooMuch = false;
    {
        std::lock_guard lock(outMutex_);
        const bool wasFree = waiting_.empty();
        if (keep == Keep::Newest) {
            newest_[type] = std::move(payload);
        } else if (keep == Keep::Always) {
            // A state that waits is older
            waitingBytes_ += payload.size();
            if (type == MessageType::ShowEntry && !wasFree && waiting_.back().type == type) {
                // Only the entry where it ends counts. How long it waits already stays.
                Waiting& before = waiting_.back();
                waitingBytes_ -= before.payload.size();
                before.payload = std::move(payload);
                unread = std::exchange(before.body, body);
            } else {
                waiting_.push_back({type, std::move(payload), body, Clock::now()});
            }
        } else if (wasFree) {
            events_.send(type, payload);
        }
        pushOut();
        tooMuch = waiting_.size() > kMostWaiting || waitingBytes_ > kMostWaitingBytes;
        if (wasFree && !waiting_.empty()) queues_->wakeMainAt(waiting_.front().since + wiring_->limits.stuck);
    }
    if (unread != 0) dropBody(unread);
    if (tooMuch) return fail(PageFailure::Stuck, "it does not read its messages, and too many wait");
    if (events_.wantsWrite() || events_.wantsRetry()) queues_->waiter().wake();
}

void PageConnection::sendUnload() { sendPayload(MessageType::Unload, {}, Keep::Always); }

void PageConnection::sendEntry(const PP::ShowEntry& entry) {
    sendPayload(PP::ShowEntry::kType, PP::encode(entry), Keep::Always, entry.stateId);
}

bool PageConnection::sendBuffer(const PP::SurfaceBuffer& buffer, int descriptor) {
    {
        std::lock_guard lock(mutex_);
        withPage_[buffer.generation][buffer.index] = true;
    }
    std::lock_guard lock(outMutex_);
    const SendResult result = events_.send(PP::SurfaceBuffer::kType, PP::encode(buffer), descriptor);
    if (result == SendResult::Queued) queues_->waiter().wake();
    return result != SendResult::QueueFull;
}

void PageConnection::giveBack(const PP::FrameReady& frame) {
    {
        std::lock_guard lock(mutex_);
        const auto found = withPage_.find(frame.generation);
        if (found == withPage_.end()) return;   // the page has newer ones
        found->second[frame.index] = true;
    }
    send(PP::FrameDone{frame.generation, frame.index});
}

std::optional<PageConnection::Clock::time_point> PageConnection::stuckSince() const {
    std::lock_guard lock(outMutex_);
    return waiting_.empty() ? std::nullopt : std::optional(waiting_.front().since);
}

// ---------------------------------------------------------------------------
// The io thread's work
// ---------------------------------------------------------------------------

std::array<Watch, PageConnection::kWatches> PageConnection::watches() const {
    return {{{events_.fd(), events_.wantsWrite()}, {rpc_.fd(), rpc_.wantsWrite()}, {output_.get()}}};
}

bool PageConnection::wantsRetry() const { return events_.wantsRetry() || rpc_.wantsRetry(); }

void PageConnection::work(std::span<const Watch> watches, Clock::duration time) {
    if (closed_) return;
    if (watches[0].ready || events_.wantsRetry()) {
        std::lock_guard lock(outMutex_);
        pushOut();
    }
    if (watches[1].ready || rpc_.wantsRetry()) flushAnswers();
    if (watches[2].ready) printOutput(false);
    if (!watches[0].ready && !watches[1].ready && !call_) return;

    const auto end = Clock::now() + time;
    bool eventsEnded = false, callsEnded = false, more = true;
    // Calls first: a process that fails to start says so in an event before it
    // closes both, and that event is then read before the end is believed.
    // For a call the same holds: what the page sent before it is in the other
    // pipe by now, and has to be read until there is nothing left (pushState(),
    // then document.cookie).
    for (size_t round = 0; more && !closed_ && round < kMostInRound; ++round) {
        const bool call = !call_ && readCall(callsEnded);
        const bool event = readEvent(eventsEnded);
        if (call_ && !event && !closed_) handleCall(*std::exchange(call_, std::nullopt));
        more = event || call;
        if (Clock::now() >= end) break;
    }
    if (!closed_ && (eventsEnded || (callsEnded && !more)))
        fail(PageFailure::Ended, "the process closed its connection");
    if (call_ && !closed_) queues_->waiter().wake();   // the pipes may say nothing more
}

bool PageConnection::readEvent(bool& ended) {
    Zepra::Ipc::Message message;
    const ReceiveResult result = closed_ || ended ? ReceiveResult::Empty : events_.receive(message);
    ended = ended || result == ReceiveResult::Closed;
    if (result == ReceiveResult::Violation) breach(events_.violation());
    if (result != ReceiveResult::Message) return false;
    handleEvent(message);
    return true;
}

bool PageConnection::readCall(bool& ended) {
    Zepra::Ipc::Message message;
    const ReceiveResult result = closed_ || ended ? ReceiveResult::Empty : rpc_.receive(message);
    ended = ended || result == ReceiveResult::Closed;
    if (result == ReceiveResult::Violation) breach(rpc_.violation());
    if (result != ReceiveResult::Message) return false;
    Zepra::Ipc::RpcRequests::Request request;
    switch (requests_.accept(std::move(message), request)) {
        case Zepra::Ipc::RpcRequests::Accept::Ok: call_ = std::move(request); break;
        case Zepra::Ipc::RpcRequests::Accept::Malformed: breach("a call without a number"); break;
        case Zepra::Ipc::RpcRequests::Accept::RepeatedId: breach("a call number twice"); break;
        case Zepra::Ipc::RpcRequests::Accept::TooManyOpen: breach("too many calls at once"); break;
    }
    return true;
}

/// What the process prints: a page may put anything there, so each line says
/// whose it is and has no control characters for a terminal
void PageConnection::printOutput(bool last) {
    if (!output_) return;
    if (readOutput(output_.get(), outputLine_) == OutputRead::Ended) {
        output_.reset();
        last = true;
    }
    std::string out;
    size_t start = 0;
    while (start < outputLine_.size()) {
        size_t end = outputLine_.find('\n', start);
        const bool whole = end != std::string::npos;
        if (!whole) end = outputLine_.size();
        if (end - start > kMostPrintedLine) end = start + kMostPrintedLine;
        else if (!whole && !last) break;
        const std::string_view text = std::string_view(outputLine_).substr(start, end - start);
        start = end + (end < outputLine_.size() && outputLine_[end] == '\n' ? 1 : 0);
        if (printed_ > kMostPrinted) continue;
        const std::string line = plainLine(PP::fitText(text, 2 * kMostPrintedLine));
        printed_ += line.size() + 1;
        out += outputPrefix_ + line + "\n";
        if (printed_ > kMostPrinted) out += outputPrefix_ + "(more is not shown)\n";
    }
    outputLine_.erase(0, start);
    if (out.empty()) return;
    if (wiring_->print) wiring_->print(out);
    else std::cerr << out;
}

// ---------------------------------------------------------------------------
// Events
// ---------------------------------------------------------------------------

void PageConnection::readyCame(const Zepra::Ipc::Message& message) {
    if (message.type != MessageType::Ready) return breach("a message before Ready");
    PP::Ready ready;
    if (!read(message.payload, ready)) return;
    if (ready.buildId != PP::buildId()) return fail(PageFailure::OtherBuild, "build " + plainLine(ready.buildId));
    const auto failure = static_cast<Zepra::PageSandbox::Failure>(ready.failure);
    if (failure != Zepra::PageSandbox::Failure::None) {
        std::string why = Zepra::PageSandbox::describe(failure);
        if (const std::string number = describeErrno(ready.errorNumber); !number.empty()) why += ": " + number;
        if (!ready.detail.empty()) why += ": " + plainLine(ready.detail);
        return fail(PageFailure::Sandbox, why);
    }
    {
        std::lock_guard lock(mutex_);
        status_.ready = true;
        status_.detail = std::string("landlock: ") +
                         Zepra::PageSandbox::describe(static_cast<Zepra::PageSandbox::LandlockState>(ready.landlock));
    }
    queues_->wakeMain(false);
}

void PageConnection::handleEvent(const Zepra::Ipc::Message& message) {
    if (!within(eventSecond_, eventsInSecond_, kMostEvents)) return breach("too many messages");
    {
        std::unique_lock lock(mutex_);
        if (!status_.ready) {
            lock.unlock();
            return readyCame(message);
        }
        if (origin_.empty()) {
            lock.unlock();
            return breach("a message before there is a document");
        }
    }
    // Any thread may read the look; it changes only here
    const auto look = [this](auto change) {
        PageLook now = look_;
        change(now);
        if (now == look_) return;
        {
            std::lock_guard lock(mutex_);
            look_ = std::move(now);
        }
        haveNews(true);
    };
    const auto payload = std::span<const uint8_t>(message.payload);
    switch (message.type) {
        case MessageType::FrameReady: {
            PP::FrameReady frame;
            if (read(payload, frame)) frameReady(frame);
            return;
        }
        case MessageType::Title: {
            PP::Title title;
            if (read(payload, title)) look([&](PageLook& now) { now.title = plainLine(title.title); });
            return;
        }
        case MessageType::Cursor: {
            PP::Cursor cursor;
            if (read(payload, cursor)) look([&](PageLook& now) { now.overLink = cursor.link; });
            return;
        }
        case MessageType::Tint: {
            PP::Tint tint;
            if (read(payload, tint)) look([&](PageLook& now) { now.tint = tint.has ? std::optional(tint.rgb) : std::nullopt; });
            return;
        }
        case MessageType::ScrollState: {
            PP::ScrollState scroll;
            if (!read(payload, scroll)) return;
            look([&](PageLook& now) {
                now.pageHeight = std::max(0.0f, scroll.pageHeight);
                now.scrollY = std::clamp(scroll.y, 0.0f, now.pageHeight);
            });
            return;
        }
        case MessageType::LoadState: {
            PP::LoadState load;
            if (!read(payload, load)) return;
            look([&](PageLook& now) {
                now.loading = load.loading;
                now.tookTyping = load.tookTyping;
            });
            return;
        }
        case MessageType::UnhandledKey:
        case MessageType::InputAck: {   // (of a key too: the page did something with it)
            PP::UnhandledKey key;
            if (!read(payload, key)) return;
            {
                std::lock_guard lock(mutex_);
                if (!keyAnswer_ || key.sequence > keyAnswer_->sequence)
                    keyAnswer_ = {key.sequence, message.type == MessageType::InputAck};
            }
            haveNews(false);
            return;
        }
        case MessageType::Console: {
            PP::ConsoleLine line;
            if (read(payload, line)) addLine(std::move(line));
            return;
        }
        case MessageType::NavigateRequest: {
            PP::NavigateRequest request;
            if (read(payload, request)) navigate(std::move(request));
            return;
        }
        case MessageType::HistoryUpdate: {
            PP::HistoryUpdate update;
            if (read(payload, update)) history(update);
            return;
        }
        case MessageType::HistoryTraverse: {
            PP::HistoryTraverse traverse;
            if (read(payload, traverse)) add(PageTraversal{traverse.delta, false}, 0);
            return;
        }
        case MessageType::CopyText: {
            PP::CopyText text;
            if (read(payload, text)) copy(text);
            return;
        }
        case MessageType::DocumentGone: {
            PP::DocumentGone gone;
            if (read(payload, gone)) documentGone(gone.doc);
            return;
        }
        default: return breach(std::string("no handler for ") + Zepra::Ipc::ruleFor(static_cast<uint16_t>(message.type))->name);
    }
}

void PageConnection::frameReady(const PP::FrameReady& frame) {
    {
        std::unique_lock lock(mutex_);
        const auto found = withPage_.find(frame.generation);
        if (found == withPage_.end() || !found->second[frame.index]) {
            lock.unlock();
            return breach("a picture in a buffer that it does not have");
        }
        found->second[frame.index] = false;
        // It draws in this generation now, and never again in those before
        withPage_.erase(withPage_.begin(), found);
        frames_.push_back(frame);
    }
    haveNews(true);
}

/// Something for the main thread to decide on
void PageConnection::add(Asked asked, size_t bytes) {
    if (leaving_) return;
    bool dropped = false;
    {
        std::lock_guard lock(mutex_);
        if (asked_.size() - linesWaiting_ >= kMostAsked || !askedHeld_.resize(askedHeld_.bytes() + bytes)) {
            dropped = true;
        } else {
            auto* entry = std::get_if<History>(&asked);
            auto* last = asked_.empty() ? nullptr : std::get_if<History>(&asked_.back());
            if (entry && last && !entry->entry.push) {   // one that nobody has seen yet is replaced
                entry->entry.push = last->entry.push;
                entry->entry.leftAt = last->entry.leftAt;
                *last = std::move(*entry);
            } else {
                asked_.push_back(std::move(asked));
            }
        }
    }
    if (dropped) note("The page asks for more than the browser can do: something was left out.");
    haveNews(false);
}

void PageConnection::navigate(PP::NavigateRequest request) {
    std::shared_ptr<PageUpload> body = takeUpload(request.uploadId);
    if (!body) return;
    Document from;
    switch (find(request.fromDoc, from)) {
        case Known::Never: return breach("a document that never was");
        case Known::Gone: return;
        case Known::Yes: break;
    }
    const std::optional<std::string> url = browserUrl(request.url);
    const std::string scheme = url ? Security::schemeOf(*url) : std::string();
    const bool http = scheme == "http" || scheme == "https", other = scheme == "mailto" || scheme == "tel";
    if (!(http && request.where != PP::NavigateWhere::OtherApp) && !(other && !request.post))
        return note("Not allowed to open " + PP::fitText(plainLine(request.url), 300));

    Navigation navigation;
    navigation.fromDoc = request.fromDoc;
    navigation.what.where = other ? PP::NavigateWhere::OtherApp : request.where;
    navigation.what.url = *url;
    navigation.what.post = request.post;
    navigation.what.contentType = std::move(request.contentType);
    navigation.what.replace = request.replace;
    navigation.body = std::move(body);
    add(std::move(navigation), url->size());
}

void PageConnection::history(const PP::HistoryUpdate& update) {
    History history;
    PageHistoryEntry& entry = history.entry;
    if (update.hasState && !(history.state = takeUpload(update.uploadId))) return;
    const std::optional<std::string> url = browserUrl(update.url);
    if (!url) return note("Not a valid address for the history: " + PP::fitText(plainLine(update.url), 300));
    // Here and not on the main thread: the page's next call goes by it
    if (!wiring_->frames->setDocumentUrl(tokenOf(PP::kTabDocument), *url))
        return note("Not allowed in the history: " + PP::fitText(*url, 300));
    entry.push = update.push;
    entry.url = *url;
    entry.manualScroll = update.manualScroll;
    entry.leftAt = std::max(0.0f, update.leftAt);
    add(std::move(history), url->size());
}

void PageConnection::copy(const PP::CopyText& copy) {
    std::shared_ptr<PageUpload> text = takeUpload(copy.uploadId);
    if (!text) return;
    if (text->size() != copy.size) return breach("a copied text of another size");
    add(Copy{std::move(text)}, 0);
}

void PageConnection::addLine(PP::ConsoleLine line) {
    {
        std::lock_guard lock(mutex_);
        if (linesWaiting_ >= kMostLinesWaiting) return;
        if (!within(lineSecond_, linesInSecond_, kMostLines)) {
            if (linesInSecond_ != kMostLines + 1) return;
            line = {PP::ConsoleLevel::Warn, "Too many console lines: the rest of this second is left out", "", 0};
        }
        if (!askedHeld_.resize(askedHeld_.bytes() + line.text.size() + line.source.size())) return;
        ++linesWaiting_;
        asked_.push_back(std::move(line));
    }
    haveNews(false);
}

void PageConnection::note(std::string text) {
    addLine({PP::ConsoleLevel::Error, PP::fitText(text, PP::kMostConsoleText), "", 0});
}

// ---------------------------------------------------------------------------
// For the main thread
// ---------------------------------------------------------------------------

void PageConnection::haveNews(bool paint) {
    const bool before = news_.exchange(true);
    if (front_) queues_->wakeMain(paint);
    else if (!before) queues_->wakeMain(false);
}

PageConnection::Status PageConnection::status() const {
    std::lock_guard lock(mutex_);
    return status_;
}

std::vector<PageConnection::Asked> PageConnection::takeAsked() {
    std::lock_guard lock(mutex_);
    askedHeld_.resize(0);
    linesWaiting_ = 0;
    return std::exchange(asked_, {});
}

std::optional<PageConnection::KeyAnswer> PageConnection::takeKeyAnswer() {
    std::lock_guard lock(mutex_);
    return std::exchange(keyAnswer_, std::nullopt);
}

std::vector<PP::FrameReady> PageConnection::takeFrames() {
    std::lock_guard lock(mutex_);
    return std::exchange(frames_, {});
}

PageLook PageConnection::look() const {
    std::lock_guard lock(mutex_);
    return look_;
}

} // namespace ZepraBrowser
