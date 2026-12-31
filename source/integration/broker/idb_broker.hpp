// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file idb_broker.hpp
 * @brief The IndexedDB databases of every page
 *
 * Whose databases a document uses comes from its record (storage_key.hpp).
 * When its token is revoked its connections close and its unfinished
 * transactions are undone.
 *
 * Main thread only.
 */

#pragma once

#include "broker/frame_registry.hpp"

#include "scripting/indexeddb_store.hpp"
#include "scripting/page_services.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace ZepraBrowser::Broker {

class IdbBroker {
public:
    /// Listens to `frames` for revoked tokens; it must outlive the broker
    explicit IdbBroker(FrameRegistry& frames);
    ~IdbBroker();
    IdbBroker(const IdbBroker&) = delete;
    IdbBroker& operator=(const IdbBroker&) = delete;

    /// The document's host. Reads nothing from disk before its first call. It
    /// may outlive the broker and the document: then its use() is Denied. An
    /// unknown token's always is.
    std::shared_ptr<Zepra::WebCore::IdbHost> hostOf(FrameToken token);

    // ---- For the browser itself ----

    /// Where the databases are kept ("" in memory only, the default)
    void setDirectory(const std::string& directory);
    /// Writes what was committed (see IdbOrigins::flush)
    void flush(bool force = false);
    /// Bytes a storage key's databases hold, read from disk when need be
    size_t usage(const std::string& storageKey);
    /// Whether it has any, also without a record
    bool hasDatabases(const std::string& storageKey);
    /// Deletes all databases of a storage key, on disk too. Pages that use them
    /// are told their connections are closed; their unfinished transactions fail.
    void clear(const std::string& storageKey);

private:
    struct State;
    class Host;
    std::shared_ptr<State> state_;
    FrameRegistry& frames_;
    uint64_t listener_ = 0;
};

} // namespace ZepraBrowser::Broker
