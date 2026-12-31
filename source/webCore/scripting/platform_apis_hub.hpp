// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file platform_apis_hub.hpp
 * @brief What pages and workers share for BroadcastChannel and Web Locks,
 *        the text clipboard, and navigator.onLine
 *
 * The hub holds no script value. A realm (a page or a worker) registers as a
 * PlatformClient; the hub tells it about a channel message or a lock answer
 * by calling it, and the client queues that for a task of its own event
 * loop: nothing is ever delivered inside the call that caused it.
 *
 * Channels and locks are partitioned by storage key. The hub believes the key
 * and origin it is given: only the browser (broker/platform_broker.hpp) calls
 * it, never a page.
 *
 * Used from the main thread only (every script realm runs there).
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace Zepra::WebCore {

/// A structured-serialized value as bytes (clone_codec.hpp), which every
/// receiver checks for itself. Not a ClonedRecord on purpose: what goes
/// through the browser must be able to leave the process.
using ClonedMessage = std::shared_ptr<const std::string>;

/// What became of a lock request
enum class LockAnswer {
    Granted,        ///< the lock is held from now until releaseLock()
    NotAvailable,   ///< an ifAvailable request that could not be granted at once: it is over
    Stolen,         ///< a held lock was taken away by a `steal` request: it is over
};

/// A realm as the hub sees it. The calls come while another realm's script
/// may be running: an implementation only queues.
class PlatformClient {
public:
    virtual ~PlatformClient() = default;
    /// A message for the client's open channel `channel`, sent from `origin`
    virtual void channelMessage(uint64_t channel, const ClonedMessage& message, const std::string& origin) = 0;
    virtual void lockAnswer(uint64_t request, LockAnswer answer) = 0;
    virtual void onlineChanged(bool online) = 0;
};

/// One entry of LockManager.query()
struct LockInfo {
    std::string name;
    bool shared = false;
    std::string clientId;
};
struct LockSnapshot {
    std::vector<LockInfo> held;
    std::vector<LockInfo> pending;
};

/// The system clipboard as the browser reaches it (text only). Either
/// function returns false when the clipboard could not be used.
struct ClipboardAccess {
    std::function<bool(const std::string& text)> write;
    std::function<bool(std::string& text)> read;
    /// Whether a page of `origin` may read text that it did not put on the
    /// clipboard itself (the browser asked the user). Without it only text
    /// the same origin wrote through navigator.clipboard can be read back.
    std::function<bool(const std::string& origin)> allowRead;
};

/// What became of a clipboard read
enum class ClipboardRead {
    Ok,
    Denied,        ///< the text is not the page's to read
    Unavailable,   ///< the browser gave no clipboard, or it could not be used
};

struct StorageEstimate {
    uint64_t usage = 0;   ///< bytes the origin stores now
    uint64_t quota = 0;   ///< bytes it may store
};

class PlatformHub {
public:
    PlatformHub() = default;
    PlatformHub(const PlatformHub&) = delete;
    PlatformHub& operator=(const PlatformHub&) = delete;

    /// Registers a realm; the id names it in every other call. `name` is what
    /// pages see of it (LockInfo::clientId).
    uint64_t addClient(PlatformClient* client, std::string name);
    /// The realm is gone: its channels close, its locks are released and its
    /// requests dropped, which may grant other realms' requests
    void removeClient(uint64_t client) { removeClients({client}); }
    /// Several at once: none of them gets what another one held
    void removeClients(const std::vector<uint64_t>& clients);

    // ---- BroadcastChannel (HTML §9.6) ----
    /// The numbers of channels and lock requests are each client's own: they
    /// tell it nothing about the others. 0 for an unknown client.
    uint64_t openChannel(uint64_t client, const std::string& key, const std::string& name);
    void closeChannel(uint64_t client, uint64_t channel);
    size_t openChannels(uint64_t client) const;
    /// Hands `message` to every other open channel with the sender's key and
    /// name, oldest channel first. False when `channel` is not an open
    /// channel of `client`.
    bool postToChannel(uint64_t client, uint64_t channel, const ClonedMessage& message, const std::string& origin);

    // ---- Web Locks (W3C Web Locks API) ----
    /// Starts a request and returns its id. The answer comes through
    /// PlatformClient::lockAnswer, also when it is known at once.
    uint64_t requestLock(uint64_t client, const std::string& key, const std::string& name, bool shared,
                         bool ifAvailable, bool steal);
    /// Releases a held lock or withdraws a waiting request of `client`
    void releaseLock(uint64_t client, uint64_t request);
    /// The locks a client holds and waits for
    size_t locksOf(uint64_t client) const;
    LockSnapshot queryLocks(const std::string& key) const;

    // ---- navigator.onLine ----
    bool online() const { return online_; }
    /// The browser's network state changed: every realm gets `online` or `offline`
    void setOnline(bool online);

    // ---- navigator.clipboard ----
    void setClipboardAccess(ClipboardAccess access) { clipboard_ = std::move(access); }
    const ClipboardAccess& clipboard() const { return clipboard_; }
    /// Puts `text` on the clipboard for a page of storage key `key`; false
    /// when the clipboard could not be used
    bool writeClipboard(const std::string& key, const std::string& text);
    /// The clipboard's text for a page of storage key `key` and origin `origin`
    ClipboardRead readClipboard(const std::string& key, const std::string& origin, std::string& text);

private:
    /// The channels, or the locks, of one name of a storage key
    using Place = std::pair<std::string, std::string>;   // storage key, name

    struct ChannelRef {
        uint64_t client = 0;
        uint64_t id = 0;
    };
    using Channels = std::map<Place, std::vector<ChannelRef>>;   // oldest first; no empty entry

    struct LockRecord {
        uint64_t client = 0;
        uint64_t id = 0;
        bool shared = false;
        uint64_t order = 0;   // when it was asked for, or granted: a query lists them by it
    };
    struct LockQueue {
        std::vector<LockRecord> held;      // several only when all are shared
        std::deque<LockRecord> waiting;    // in the order they are served
    };
    using Locks = std::map<Place, LockQueue>;   // no empty entry

    struct Client {
        PlatformClient* realm = nullptr;
        std::string name;
        uint64_t nextId = 1;
        std::map<uint64_t, Channels::iterator> channels;
        std::map<uint64_t, Locks::iterator> locks;
    };
    struct Answer {
        uint64_t client = 0;
        uint64_t request = 0;
        LockAnswer answer = LockAnswer::Granted;
    };

    Client* clientOf(uint64_t id);
    const Client* clientOf(uint64_t id) const;
    /// Grants what can be granted now at `place`; an entry with nothing left goes
    void grantNext(Locks::iterator place, std::vector<Answer>& answers);
    void send(const std::vector<Answer>& answers);

    std::map<uint64_t, Client> clients_;   // in the order they came
    Channels channels_;
    Locks locks_;
    uint64_t nextClient_ = 1;
    uint64_t nextOrder_ = 1;
    bool online_ = true;
    ClipboardAccess clipboard_;
    // The last text a page wrote, and that page's storage key
    bool clipboardWritten_ = false;
    std::string clipboardKey_;
    std::string clipboardText_;
};

/// Whether a page at `url` is a secure context (Secure Contexts §3.1, for a
/// top-level page): https, wss, file, or a loopback host
bool isSecureContextUrl(const std::string& url);

} // namespace Zepra::WebCore
