// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file storage_broker.hpp
 * @brief The localStorage and sessionStorage of every page
 *
 * A page names its token and a key; whose area that is comes from the
 * document's record (storage_key.hpp). A document that is gone reads and
 * writes nothing. What one document changes the others that share the area
 * are told, which is where their `storage` events come from.
 *
 * localStorage goes by storage key and is kept on disk; sessionStorage goes by
 * tab and key, outlives the documents and ends with the tab.
 *
 * Main thread only.
 */

#pragma once

#include "broker/frame_registry.hpp"

#include "scripting/page_services.hpp"
#include "scripting/web_storage.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace ZepraBrowser {
class PageMemory;   // page_memory.hpp
}

namespace ZepraBrowser::Broker {

/// What may wait for a document that does not look (a tab behind, a page whose
/// scripts are held). At a limit the changes of one key become one, and no
/// longer say which document made them.
struct StorageLimits {
    size_t waitingChanges = 1024;
    size_t waitingBytes = 10 * 1024 * 1024;
    size_t sessionBytesPerTab = 64 * 1024 * 1024;   ///< of all sites the tab showed, together
};

class StorageBroker {
public:
    /// Listens to `frames` for revoked tokens; it must outlive the broker
    explicit StorageBroker(FrameRegistry& frames, StorageLimits limits = {});
    ~StorageBroker();
    StorageBroker(const StorageBroker&) = delete;
    StorageBroker& operator=(const StorageBroker&) = delete;

    // ---- For pages ----

    /// The document's host. From now on it is told what others change, also
    /// when it never uses its storage. It may outlive the broker and the
    /// document: then its use() is Denied. An unknown token's always is.
    /// `memory`, for a document in a page process: counts what others are
    /// still to be told of its changes; without room they are not told. And no
    /// more than waitingChanges ever wait for it: the oldest is then lost.
    std::shared_ptr<Zepra::WebCore::WebStorageHost> hostOf(FrameToken token, std::shared_ptr<PageMemory> memory = nullptr);

    // ---- For the browser itself ----

    /// Where localStorage is kept ("" in memory only, the default)
    void setDirectory(const std::string& directory);
    /// Writes what changed: at most once a second per area, unless `force`.
    /// Then an area no document uses any more leaves memory.
    void flush(bool force = false);

    /// Items and bytes of a storage key's localStorage. For panels, which take the key from storageKeyForUrl().
    std::pair<size_t, size_t> localUsage(const std::string& storageKey);
    void clearLocal(const std::string& storageKey);
    /// In every tab
    void clearSession(const std::string& storageKey);

    /// The tab `to` starts with a copy of what `from` has; an area it has already stays
    void copySession(int from, int to);
    /// The tab is closed
    void dropTab(int tabId);
    /// A tab's sessionStorage of one storage key as bytes ("" for none), and back into another tab
    std::string saveSession(int tabId, const std::string& storageKey) const;
    void restoreSession(int tabId, const std::string& storageKey, const std::string& bytes);

    /// Whether a document of the tab has changes waiting
    bool newsWaitsFor(int tabId) const;

    /// What a shown document uses, for DevTools: null for a document without a
    /// storage key. Only to look at; good until the next call of the broker.
    const Zepra::WebCore::StorageArea* inspect(FrameToken token, Zepra::WebCore::StorageKind kind);
    /// The user's edits there. Every document that shares the area is told, that one too.
    bool inspectorSet(FrameToken token, Zepra::WebCore::StorageKind kind, const std::string& key, const std::string& value);
    void inspectorRemove(FrameToken token, Zepra::WebCore::StorageKind kind, const std::string& key);
    void inspectorClear(FrameToken token, Zepra::WebCore::StorageKind kind);

private:
    struct State;
    class Host;
    std::shared_ptr<State> state_;
    FrameRegistry& frames_;
    uint64_t listener_ = 0;
};

} // namespace ZepraBrowser::Broker
