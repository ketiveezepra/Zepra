// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file platform_broker.hpp
 * @brief BroadcastChannel, Web Locks, the clipboard and navigator.onLine by token
 *
 * Which channels and locks a document shares, its origin in a message, whether
 * it is in a secure context and whether the user just acted in it come from
 * the browser's records, never from the page. When a token is revoked its
 * channels close and its locks are released, those of its workers too.
 *
 * Main thread only.
 */

#pragma once

#include "broker/frame_registry.hpp"

#include "scripting/page_services.hpp"
#include "scripting/platform_apis_hub.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace ZepraBrowser::Broker {

struct PlatformLimits {
    size_t channelsPerClient = 1024;
    size_t locksPerClient = 4096;               ///< held and waiting
    size_t nameBytes = 4096;                    ///< of a channel or lock
    size_t clipboardBytes = 64 * 1024 * 1024;
};

/// What the browser (or a test) gives the broker
struct PlatformWiring {
    /// Whether the user just clicked or typed in the document `token` names,
    /// and it is the one its page shows. Without it: never.
    std::function<bool(const FrameRecord& record, FrameToken token)> userActed;
    /// localStorage bytes of a storage key, for navigator.storage.estimate()
    std::function<uint64_t(const std::string& storageKey)> storageUsage;
    PlatformLimits limits;
};

class PlatformBroker {
public:
    /// Listens to `frames` for revoked tokens; it must outlive the broker
    explicit PlatformBroker(FrameRegistry& frames, PlatformWiring wiring = {});
    ~PlatformBroker();
    PlatformBroker(const PlatformBroker&) = delete;
    PlatformBroker& operator=(const PlatformBroker&) = delete;

    /// Makes the host of one realm of the document (PageServices::platform).
    /// It may outlive the broker and the document: then it does nothing.
    std::unique_ptr<Zepra::WebCore::PlatformHost> hostFor(FrameToken token, Zepra::WebCore::PlatformClient& client,
                                                          bool worker);

    // ---- For the browser itself ----

    void setClipboardAccess(Zepra::WebCore::ClipboardAccess access);
    void setOnline(bool online);

private:
    struct State;
    class Host;
    std::shared_ptr<State> state_;
    FrameRegistry& frames_;
    uint64_t listener_ = 0;
};

} // namespace ZepraBrowser::Broker
