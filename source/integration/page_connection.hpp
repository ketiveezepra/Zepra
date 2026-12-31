// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_connection.hpp
 * @brief The browser's end of one page process: its two channels, the
 *        documents it may name, and what it says
 *
 * The page names a document by a number that means nothing outside this
 * connection. A number that was never given out ends the process; one whose
 * document is gone is only refused, for the two pipes do not keep the order
 * between them and a healthy page may be late. Tokens are revoked on the main thread
 * alone: what the brokers do then is not safe on another one.
 *
 * The io thread reads and answers. Pools run the requests. What needs the
 * main thread (storage, page ids, revoking) goes there through PageQueues.
 */

#pragma once

#include "page_io.hpp"
#include "page_memory.hpp"
#include "remote_page.hpp"

#include "channel.hpp"
#include "rpc.hpp"

#include <array>
#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace ZepraBrowser {

/// Whether a policy's sandbox takes the document's origin away
bool losesOrigin(const FramePolicy::ContentPolicies& policies);

class PageConnection : public std::enable_shared_from_this<PageConnection> {
public:
    using Clock = PageQueues::Clock;
    template <class T> using Shared = std::shared_ptr<const T>;

    /// `all`: what all processes hold together
    PageConnection(Shared<PageHostWiring> wiring, std::shared_ptr<PageQueues> queues, std::shared_ptr<PageMemory> all, int tabId,
                   PageEnds& ends);

    /// Any thread. Nothing is read, sent or answered any more.
    bool closed() const { return closed_; }

    // ---- io thread ----
    static constexpr size_t kWatches = 3;
    std::array<Watch, kWatches> watches() const;
    bool wantsRetry() const;
    /// One message at least, and no new one once `time` is over
    void work(std::span<const Watch> watches, Clock::duration time);
    /// Closed, and the last of its output printed
    bool finished();

    // ---- Main thread: to the page ----
    enum class Keep {
        IfRoom,   ///< a move
        Newest,   ///< a state: the last one of its type goes out once there is room
        Always,
    };
    template <class T> void send(const T& message, Keep keep = Keep::Always) {
        sendPayload(T::kType, Zepra::PageProcess::encode(message), keep);
    }
    void sendUnload();
    /// In place of the one before it when that still waits for room
    void sendEntry(const Zepra::PageProcess::ShowEntry& entry);
    /// False: no room now
    bool sendBuffer(const Zepra::PageProcess::SurfaceBuffer& buffer, int descriptor);
    /// The browser has read this buffer: the page may name it again
    void giveBack(const Zepra::PageProcess::FrameReady& frame);
    /// Since when the oldest message that is never dropped finds no room
    std::optional<Clock::time_point> stuckSince() const;
    /// A body for the page to read; 0: there are too many bytes waiting
    uint32_t keepBody(Shared<std::string> bytes);
    /// Nobody reads it any more
    void dropBody(uint32_t id);
    /// Its tab is in front: what it says may need a new frame
    void setFront(bool front) { front_ = front; }

    // ---- Main thread: the document ----
    /// The tab's document. From now on the page may ask, for the record's
    /// origin only. No token: the record is not one of a document.
    Broker::FrameToken begin(Broker::FrameRecord record);
    /// From now on only what ends the page's work is answered
    void leave();
    /// Closes the channels and revokes every token
    void close();

    // ---- Main thread: what the page said ----
    struct Status {
        bool ready = false;
        PageFailure failure = PageFailure::None;
        std::string detail;       ///< of the failure, or of the sandbox
    };
    Status status() const;
    /// (its initiator is still to be found)
    struct Navigation {
        PageNavigation what;      ///< (without its body)
        uint32_t fromDoc = 0;
        std::shared_ptr<PageUpload> body;
    };
    struct History {
        PageHistoryEntry entry;   ///< (without its state)
        std::shared_ptr<PageUpload> state;
    };
    struct Copy {
        std::shared_ptr<PageUpload> text;   ///< any bytes
    };
    using Asked = std::variant<Navigation, History, PageTraversal, Copy, Zepra::PageProcess::ConsoleLine>;
    /// There may be something new to take, or to see in look(). Taking it all starts with newsTaken().
    bool hasNews() const { return news_; }
    void newsTaken() { news_ = false; }
    std::vector<Asked> takeAsked();
    struct KeyAnswer {
        uint64_t sequence = 0;
        bool used = false;        ///< the page did something with it
    };
    std::optional<KeyAnswer> takeKeyAnswer();
    std::vector<Zepra::PageProcess::FrameReady> takeFrames();
    PageLook look() const;
    /// Any thread: a line for the tab's console
    void note(std::string text);
    /// The token of a document; none when it is gone
    Broker::FrameToken tokenOf(uint32_t document) const;

private:
    struct Document {
        Broker::FrameToken token;
        int pageId = -1;
        size_t policies = 0;      // with those it took over
        size_t policyBytes = 0;   // memoryOf() them
        std::shared_ptr<HeldBytes> held;   // grows on the io thread only
    };
    /// What a pool does for the page: the upload it sends, and the answer's body
    struct Job {
        std::shared_ptr<PageUpload> upload;
        HeldBytes answer;
        bool tooLarge = false;   // for the memory there is; it has no body then
        HeldBytes copies;        // of the upload, while it is sent
        std::atomic<bool> cancelled{false};
    };
    struct Fetch {
        uint32_t fetchId = 0;
        uint64_t call = 0;
        Document document;
        Broker::PageRequest request;
        uint8_t priority = 1;
        bool keepalive = false;
        bool running = false;
        bool noRoom = false;   // for its upload, as runFetches() found
        std::shared_ptr<Job> job;
    };
    struct Frame {
        uint64_t call = 0;
        Broker::FrameToken around, asker;
        Broker::DocumentRequest request;
        bool opaque = false;
        std::shared_ptr<Job> job;
    };
    friend bool pageBodyGrows(uint64_t bytes);
    class UnderWay;

    // page_connection.cpp
    void fail(PageFailure why, std::string detail);
    void breach(const std::string& what) { fail(PageFailure::Protocol, what); }
    void shut();
    /// Something for the main thread to look at. `paint`: a page in front needs
    /// a frame for it. One behind is looked at now and then only: State::takeNews().
    void haveNews(bool paint);
    /// `body`: what the message names, for the page to read
    void sendPayload(Zepra::Ipc::MessageType type, std::vector<uint8_t> payload, Keep keep, uint32_t body = 0);
    void pushOut();
    /// One message each. False: there was none
    bool readEvent(bool& ended);
    /// It goes to call_
    bool readCall(bool& ended);
    void readyCame(const Zepra::Ipc::Message& message);
    void handleEvent(const Zepra::Ipc::Message& message);
    void frameReady(const Zepra::PageProcess::FrameReady& frame);
    void navigate(Zepra::PageProcess::NavigateRequest request);
    void history(const Zepra::PageProcess::HistoryUpdate& update);
    void copy(const Zepra::PageProcess::CopyText& copy);
    /// `bytes`: of its texts
    void add(Asked asked, size_t bytes);
    void addLine(Zepra::PageProcess::ConsoleLine line);
    void printOutput(bool last);
    template <class T> bool read(std::span<const uint8_t> payload, T& out) {
        if (Zepra::PageProcess::decode(payload, out)) return true;
        breach(std::string("malformed ") + Zepra::Ipc::ruleFor(static_cast<uint16_t>(T::kType))->name);
        return false;
    }

    // page_calls.cpp, io thread
    void handleCall(Zepra::Ipc::RpcRequests::Request request);
    void answer(uint64_t call, Zepra::Ipc::RpcStatus status, std::vector<uint8_t> payload = {});
    template <class T> void reply(uint64_t call, const T& message) {
        std::vector<uint8_t> payload = Zepra::PageProcess::encode(message);
        if (payload.empty()) answer(call, Zepra::Ipc::RpcStatus::Failed);
        else answer(call, Zepra::Ipc::RpcStatus::Ok, std::move(payload));
    }
    /// False: it does not fit, and the call has failed
    template <class T> bool replyWithBody(uint64_t call, T message, std::string body, HeldBytes held = {});
    uint32_t keepBody(Shared<std::string> bytes, size_t position, HeldBytes held);
    void flushAnswers();
    enum class Known { Yes, Gone, Never };
    Known find(uint32_t number, Document& out) const;
    /// Finds a call's document, or ends the call or the process
    bool named(uint64_t call, uint32_t number, Document& out);
    void startFetch(uint64_t call, Zepra::PageProcess::FetchRequest asked);
    /// What waits and may go now
    void runWaiting() {
        runFetches();
        runFrames();
    }
    void runFetches();
    void fetched(uint64_t serial, Job& job, Broker::PageResponse response, const std::string& reason);
    void cancelFetch(const Zepra::PageProcess::FetchCancel& cancel);
    void readBody(uint64_t call, const Zepra::PageProcess::BodyRead& read);
    void addUpload(uint64_t call, Zepra::PageProcess::UploadChunk chunk);
    /// The whole upload, which has no number any more; an empty one for 0.
    /// Null: there is none, and the process ends.
    std::shared_ptr<PageUpload> takeUpload(uint32_t id);
    /// Counts the copies that sending the upload makes. False: not now, others of the page are sent first
    bool startUpload(Job& job);
    /// On a pool's thread: `ask` for something with the upload, and count what comes
    template <class Answer, class Ask> Answer runJob(Job& job, std::string& upload, Ask ask);
    void startFrame(uint64_t call, Zepra::PageProcess::FrameDocument asked);
    void runFrames();
    void addPolicies(uint64_t call, const Zepra::PageProcess::DocumentPolicies& asked);
    void documentGone(uint32_t number);
    // main thread
    void loadFrame(Frame frame);
    void frameLoaded(const Frame& frame, int pageId, Broker::DocumentAnswer& answer);
    void localDocument(uint64_t call, const Zepra::PageProcess::LocalDocument& asked, Broker::FrameToken around,
                       Broker::FrameToken maker);
    void storageCall(uint64_t call, const Zepra::PageProcess::StorageOp& op, PageUpload& value);
    /// 0: refused, and the record's page id is forgotten
    uint32_t addDocument(Broker::FrameRecord record);
    void dropDocument(uint32_t number, const Document& document);
    void revoke(Broker::FrameToken token);

    const Shared<PageHostWiring> wiring_;
    const std::shared_ptr<PageQueues> queues_;
    const int tabId_;
    const std::string outputPrefix_;
    // Copies only delay the next upload. In memory_ they would refuse what else the page asks for.
    const std::shared_ptr<PageMemory> memory_, uploadMemory_, copyMemory_;
    std::atomic<bool> closed_{false};
    std::atomic<bool> leaving_{false};
    std::atomic<bool> front_{false};
    std::atomic<bool> news_{false};

    // ---- Any thread ----
    Zepra::Ipc::Channel events_, rpc_;
    mutable std::mutex outMutex_;   // before the channel's own
    struct Waiting {
        Zepra::Ipc::MessageType type;
        std::vector<uint8_t> payload;
        uint32_t body;
        Clock::time_point since;
    };
    std::deque<Waiting> waiting_;   // for room, in their order
    size_t waitingBytes_ = 0;
    std::map<Zepra::Ipc::MessageType, std::vector<uint8_t>> newest_;

    mutable std::mutex mutex_;   // for all down to the next line; nothing is called under it
    std::string origin_;         // "" until begin(), then never changed
    std::map<uint32_t, Document> documents_;
    uint32_t nextDocument_ = Zepra::PageProcess::kTabDocument;
    struct Kept {
        Shared<std::string> bytes;
        size_t position = 0;
        HeldBytes held;
    };
    std::unordered_map<uint32_t, Kept> bodies_;
    uint32_t nextBody_ = 1;
    Status status_;
    std::map<uint32_t, std::array<bool, 2>> withPage_;   // generation: the buffers the page has
    std::vector<Zepra::PageProcess::FrameReady> frames_;
    PageLook look_;
    std::vector<Asked> asked_;
    HeldBytes askedHeld_;
    std::optional<KeyAnswer> keyAnswer_;
    Clock::time_point lineSecond_{};
    int linesInSecond_ = 0;
    size_t linesWaiting_ = 0;

    // ---- io thread ----
    Zepra::Ipc::UniqueFd output_;
    std::string outputLine_;
    size_t printed_ = 0;
    bool finished_ = false;
    Clock::time_point eventSecond_{};
    int eventsInSecond_ = 0;
    Zepra::Ipc::RpcRequests requests_;
    std::optional<Zepra::Ipc::RpcRequests::Request> call_;   // read, and waits for the events before it
    struct Answer {
        uint64_t call;
        Zepra::Ipc::RpcStatus status;
        std::vector<uint8_t> payload;
    };
    std::deque<Answer> answers_;   // without room so far
    std::map<uint64_t, Fetch> fetches_;   // by a number of our own, in their order
    uint64_t nextFetch_ = 1;
    size_t fetchesRunning_ = 0;
    std::deque<Frame> framesWaiting_;
    size_t framesRunning_ = 0;
    struct Upload {
        std::shared_ptr<PageUpload> bytes;
        bool complete = false;
    };
    std::unordered_map<uint32_t, Upload> uploads_;

    // ---- Main thread ----
    struct Storage {
        std::shared_ptr<Zepra::WebCore::WebStorageHost> host;
        bool told = false;   // the page knows that there are changes
    };
    std::unordered_map<uint32_t, Storage> storage_;
};

} // namespace ZepraBrowser
