// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_client.hpp
 * @brief What a page process asks the browser for: requests, the documents of
 *        frames, cookies and storage
 *
 * The page's code names its documents by number (page_messages.hpp). The
 * browser decides what each of them may have; here its answers only take the
 * form that the brokers' callers know.
 *
 * Calls wait for the browser. Whatever goes wrong, a document that is gone
 * included, is a network error, an empty answer or StorageUse::Denied, and
 * never data the page would keep to itself and lose.
 */

#pragma once

#include "page_messages.hpp"

#include "broker/document_broker.hpp"
#include "broker/net_broker.hpp"
#include "rpc.hpp"
#include "scripting/page_services.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>

namespace Zepra::PageProcess {

/// Whether anybody still wants the answer; asked on the calling thread. Empty: yes.
using Wanted = std::function<bool()>;

struct FrameAsk {
    uint32_t around = 0;
    uint32_t asker = 0;   ///< 0: whoever asked is gone
    ZepraBrowser::Broker::DocumentRequest request;
    bool opaque = false;
};

struct FrameAnswer {
    /// Document, Error: `document` as the DocumentBroker gives it, but for its
    /// `reason`. NoContent: its status is 204.
    FrameDocumentAnswer::Kind kind = FrameDocumentAnswer::Kind::Error;
    /// The number the browser gave the document. 0 for a data: URL, which
    /// needs one from localDocument().
    uint32_t doc = 0;
    ZepraBrowser::Broker::DocumentAnswer document;
};

/// An entry of the tab's page in the session history
struct HistoryEntry {
    bool push = false;   ///< a new one; else it takes the place of the current one
    std::string url;
    std::shared_ptr<const std::string> state;   ///< null: none
    bool manualScroll = false;
    float leftAt = 0;    ///< where the entry before it was scrolled to
};

class PageClient {
public:
    /// On the main thread. The channels outlive it, and it outlives the hosts
    /// it gives out.
    PageClient(Ipc::Channel& events, Ipc::Channel& rpc);
    PageClient(const PageClient&) = delete;
    PageClient& operator=(const PageClient&) = delete;

    // ---- Any thread ----

    /// As NetBroker::fetch(). data: URLs are answered here. `priority` is a
    /// FetchPool::Priority. Once nobody wants the answer its body is not read.
    ZepraBrowser::Broker::PageResponse fetch(uint32_t doc, const ZepraBrowser::Broker::PageRequest& request,
                                             uint8_t priority = 1, bool keepalive = false, const Wanted& wanted = {});

    /// All of a body that came in an answer, or that Commit or ShowEntry names:
    /// {id, size, ""}, and "" for {0, 0, ""}. Nothing when it cannot be had.
    std::optional<std::string> readBody(Body body, const Wanted& wanted = {});

    /// The number for a message to name `bytes` by; 0: too large, or refused
    uint32_t upload(std::string_view bytes);

    /// As DocumentBroker::fetch(). The browser does not see a data: URL: the
    /// caller asks its own DocumentBroker::refusal() first, as for blob:. A
    /// document that is not wanted any more once this returned needs
    /// documentGone().
    FrameAnswer frameDocument(const FrameAsk& ask, const Wanted& wanted = {});

    // ---- Main thread ----

    /// A number for a document that no request is made for; 0: refused
    uint32_t localDocument(const LocalDocument& ask);
    /// Nothing is asked in its name any more: its storage says Denied from now on
    void documentGone(uint32_t doc);
    /// The contents of <meta> policies that are new. Returns once the browser
    /// knows them: call it before making frames. False: make none.
    bool documentPolicies(uint32_t doc, const std::vector<std::string>& contents);

    std::string cookies(uint32_t doc);
    bool setCookie(uint32_t doc, const std::string& text);

    /// `use`: Private for a document whose storage nobody shares (an empty
    /// storageKeyOf()). There is no IndexedDB, no channel, lock or clipboard yet.
    WebCore::PageServices servicesOf(uint32_t doc, WebCore::StorageUse use = WebCore::StorageUse::Kept);
    /// The browser sent StorageChanged
    void storageNews(uint32_t doc);

    /// A message on the Events pipe. False: it does not fit, see encode(). It
    /// waits when the pipe is full, and ends the process when the browser is
    /// gone or takes nothing for 15 seconds.
    template <class T>
    bool send(const T& message) {
        const std::vector<uint8_t> payload = encode(message);
        return !payload.empty() && sendEvent(T::kType, payload);
    }

    /// What became of a key. Without an answer in time the browser may act on it.
    void keyAnswer(uint64_t sequence, bool used) {
        sendEvent(used ? MessageType::InputAck : MessageType::UnhandledKey, encode(UnhandledKey{sequence}));
    }

    /// send() for the console: at most 200 lines a second, for the browser
    /// ends a page that sends too much
    void console(const ConsoleLine& line);

    /// Empty: the browser gets the entry. Else why it does not, and the page
    /// must not have it either. One that takes another's place waits for
    /// sendHistory(), as a script may make thousands of them, or for the next
    /// call: the browser answers each by what it was told before.
    std::string historyEntry(HistoryEntry entry);
    /// The entry that waits goes out: once a turn. What depends on it does this itself.
    void sendHistory();
    void traverse(int32_t delta);
    /// `body`: of a POST. What cannot be asked for gets a line in the console.
    void navigate(NavigateRequest request, std::string_view body = {});

private:
    class RemoteStorage;

    std::optional<std::vector<uint8_t>> call(MessageType type, const std::vector<uint8_t>& request);
    /// Nothing also when the request does not fit
    template <class Answer, class Request>
    std::optional<Answer> ask(const Request& request);
    bool uploadAs(uint32_t id, std::string_view bytes);
    void drop(uint32_t fetchId, uint32_t bodyId);
    bool sendEvent(MessageType type, const std::vector<uint8_t>& payload);
    /// False, and nothing is sent: the state does not get through
    bool sendEntry(const HistoryEntry& entry);
    void complain(std::string text) { console({ConsoleLevel::Error, std::move(text), "", 0}); }
    bool onMainThread() const { return std::this_thread::get_id() == mainThread_; }

    Ipc::Channel& events_;
    Ipc::RpcClient rpc_;
    const std::thread::id mainThread_ = std::this_thread::get_id();

    // The browser ends a page with 64 calls open. The main thread, which has
    // one at most, never waits for the others.
    std::mutex slotMutex_;
    std::condition_variable slotFree_;
    int freeSlots_ = 40;

    std::atomic<uint32_t> nextFetch_{1};
    std::atomic<uint32_t> nextUpload_{1};

    // Main thread
    std::vector<std::weak_ptr<RemoteStorage>> storages_;
    std::unordered_set<uint32_t> storageNews_;   // documents that TakeChanges has something for
    struct PerSecond {
        std::chrono::steady_clock::time_point second{};
        int count = 0;
        /// Counts one more: which one of this second it is
        int next();
    };
    PerSecond consoleLines_, pushes_, navigations_, replacements_;
    std::optional<HistoryEntry> replacing_;   // for sendHistory()
};

} // namespace Zepra::PageProcess
