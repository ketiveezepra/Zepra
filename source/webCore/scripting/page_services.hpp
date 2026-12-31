// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_services.hpp
 * @brief What a page keeps and shares with other pages, as the browser gives it
 *
 * localStorage, sessionStorage, indexedDB, BroadcastChannel, Web Locks, the
 * clipboard. The hosts here belong to one document. Whose data that is the
 * browser knows: no call names an origin, so page code cannot ask for another
 * site's. Everything that crosses is a plain value, so that a process boundary
 * can go here later.
 *
 * Rules for both sides:
 *  - Keys, values and names are bytes. Script strings may hold what is no
 *    valid UTF-8, and sites store such text: nobody checks or changes it.
 *  - The browser handles the calls of one document in the order they were
 *    made, whichever host they go through: a page that writes to localStorage
 *    and then releases a lock relies on it.
 *  - A callback (news, wake, PlatformClient) comes while another page's call
 *    is handled. It sets a flag or queues, and calls nothing back.
 *
 * A page without hosts (a unit test, a document the browser does not know)
 * keeps what it stores to itself.
 *
 * Main thread only.
 */

#pragma once

#include "scripting/platform_apis_hub.hpp"

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Zepra::WebCore {

struct IdbCall;     // indexeddb_calls.hpp
struct IdbAnswer;

/// Where a document's data is
enum class StorageUse {
    Kept,      ///< with the browser: the host's calls work
    Private,   ///< the document has no origin others could share: it keeps the data itself, while it lives
    Denied,    ///< the document is gone: SecurityError, never a silent loss
};

enum class StorageKind { Local, Session };

/// A change another document made to an area this one shares
struct StorageChange {
    StorageKind kind = StorageKind::Local;
    bool cleared = false;                           ///< clear(): the fields down to url say nothing
    std::string key;
    std::shared_ptr<const std::string> oldValue;    ///< null: there was no such item
    std::shared_ptr<const std::string> newValue;    ///< null: it was removed
    std::string url;                                ///< of the document that made it
};

class WebStorageHost {
public:
    virtual ~WebStorageHost() = default;
    /// To be asked before every use. The other calls do nothing unless it says Kept.
    virtual StorageUse use() const = 0;
    virtual std::optional<std::string> get(StorageKind kind, const std::string& key) = 0;
    /// False: over the quota, and nothing changed
    virtual bool set(StorageKind kind, const std::string& key, const std::string& value) = 0;
    virtual void remove(StorageKind kind, const std::string& key) = 0;
    virtual void clear(StorageKind kind) = 0;
    virtual std::optional<std::string> key(StorageKind kind, size_t index) = 0;
    virtual size_t length(StorageKind kind) = 0;
    /// What other documents changed since the last call, oldest first
    virtual std::vector<StorageChange> takeChanges() = 0;
    /// `news` is called when takeChanges() has something
    virtual void setNews(std::function<void()> news) = 0;
};

class IdbHost {
public:
    virtual ~IdbHost() = default;
    virtual StorageUse use() const = 0;
    /// One operation on the databases of the document's origin
    virtual IdbAnswer call(const IdbCall& call) = 0;
    /// `wake` is called when something the document may wait for changed. Null:
    /// the page is gone or uses other services, so what it holds is closed and
    /// what it has not finished is undone.
    virtual void setWake(std::function<void()> wake) = 0;
};

/// One realm's (a page's or a worker's) channels, locks and clipboard. When
/// it goes, its channels close and its locks are released.
class PlatformHost {
public:
    virtual ~PlatformHost() = default;
    // ---- BroadcastChannel ----
    /// 0: refused (too many)
    virtual uint64_t openChannel(const std::string& name) = 0;
    virtual void closeChannel(uint64_t channel) = 0;
    virtual void postToChannel(uint64_t channel, const ClonedMessage& message) = 0;
    // ---- Web Locks ----
    /// The answer comes through PlatformClient::lockAnswer. 0: the document may not use locks, or has too many
    virtual uint64_t requestLock(const std::string& name, bool shared, bool ifAvailable, bool steal) = 0;
    virtual void releaseLock(uint64_t request) = 0;
    virtual LockSnapshot queryLocks() = 0;
    // ---- navigator.onLine, .clipboard, .storage.estimate() ----
    virtual bool online() const = 0;
    /// Denied also when the user did nothing in the page just now
    virtual ClipboardRead writeClipboard(const std::string& text) = 0;
    virtual ClipboardRead readClipboard(std::string& text) = 0;
    /// Whether reading would ask the user
    virtual bool clipboardReadAsks() const = 0;
    virtual StorageEstimate storageEstimate() = 0;
};

/// A document's hosts, each may be missing
struct PageServices {
    std::shared_ptr<WebStorageHost> storage;
    std::shared_ptr<IdbHost> indexedDb;
    /// Makes the host of one realm, which `client` outlives. The first is the page's, `worker` those of its workers.
    std::function<std::unique_ptr<PlatformHost>(PlatformClient& client, bool worker)> platform;
};

} // namespace Zepra::WebCore
