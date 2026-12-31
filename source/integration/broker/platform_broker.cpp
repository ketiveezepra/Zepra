// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file platform_broker.cpp
 * @brief Channels, locks and the clipboard by frame token. See platform_broker.hpp
 */

#include "broker/platform_broker.hpp"

#include "broker/storage_key.hpp"

#include "scripting/web_storage.hpp"

#include <openssl/rand.h>

#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ZepraBrowser::Broker {

namespace Web = Zepra::WebCore;

namespace {

/// What pages see of a client in navigator.locks.query(). Random: a number
/// that counts would tell a site how many pages others have open.
std::string newClientName() {
    unsigned char bytes[8] = {};
    if (RAND_bytes(bytes, sizeof(bytes)) != 1) return {};
    std::string name;
    for (unsigned char byte : bytes) {
        name += "0123456789abcdef"[byte >> 4];
        name += "0123456789abcdef"[byte & 15];
    }
    return name;
}

} // namespace

struct PlatformBroker::State {
    /// A document that has clients: what its record says of it
    struct Document {
        FrameRecord record;       // (as it was at the first client: its URL may have changed since, not its origin)
        std::string storageKey;   // "" when nobody shares its storage
        std::string shareKey;     // of its channels and clipboard text, never ""
        std::string origin;       // as its messages say it
        bool secure = false;
        std::vector<uint64_t> clients;

        bool mayLock() const { return secure && !storageKey.empty(); }
    };

    PlatformWiring wiring;
    Web::PlatformHub hub;
    std::unordered_map<uint64_t, std::shared_ptr<Document>> documents;   // by token

    std::shared_ptr<Document> documentOf(const FrameRegistry& frames, FrameToken token) {
        if (const auto known = documents.find(token.value()); known != documents.end()) return known->second;
        std::optional<FrameRecord> record = frames.lookup(token);
        if (!record) return nullptr;
        auto document = std::make_shared<Document>();
        document->storageKey = storageKeyOf(*record);
        // (no storage key looks like this: they all have "://")
        document->shareKey = document->storageKey.empty() ? "opaque:" + std::to_string(record->documentSeq)
                                                          : document->storageKey;
        document->origin = record->requestOrigin();
        document->secure = Web::isSecureContextUrl(record->documentUrl);
        document->record = std::move(*record);
        documents.emplace(token.value(), document);
        return document;
    }

    /// The document is gone: so are its clients, those of its workers too
    void drop(FrameToken token) {
        const auto found = documents.find(token.value());
        if (found == documents.end()) return;
        const std::shared_ptr<Document> gone = std::move(found->second);
        documents.erase(found);
        hub.removeClients(gone->clients);
    }
};

/// One realm's. Does nothing once the document or the broker is gone.
class PlatformBroker::Host final : public Web::PlatformHost {
public:
    Host(const std::shared_ptr<State>& state, const std::shared_ptr<State::Document>& document, FrameToken token,
         uint64_t client, bool worker)
        : state_(state), document_(document), token_(token), client_(client), worker_(worker) {}

    ~Host() override {
        if (const Access access = open()) {
            std::erase(access.document->clients, client_);
            access.state->hub.removeClient(client_);
        }
    }

    // ---- BroadcastChannel ----

    uint64_t openChannel(const std::string& name) override {
        const Access access = open();
        if (!access || name.size() > access.limits().nameBytes ||
            access.state->hub.openChannels(client_) >= access.limits().channelsPerClient) return 0;
        return access.state->hub.openChannel(client_, access.document->shareKey, name);
    }

    void closeChannel(uint64_t channel) override {
        if (const Access access = open()) access.state->hub.closeChannel(client_, channel);
    }

    void postToChannel(uint64_t channel, const Web::ClonedMessage& message) override {
        if (const Access access = open()) {
            access.state->hub.postToChannel(client_, channel, message, access.document->origin);
        }
    }

    // ---- Web Locks ----

    uint64_t requestLock(const std::string& name, bool shared, bool ifAvailable, bool steal) override {
        const Access access = open();
        if (!access || !access.document->mayLock()) return 0;
        // What the page's script refuses with an error of its own
        if (name.starts_with('-') || (steal && (ifAvailable || shared))) return 0;
        if (name.size() > access.limits().nameBytes ||
            access.state->hub.locksOf(client_) >= access.limits().locksPerClient) return 0;
        return access.state->hub.requestLock(client_, access.document->storageKey, name, shared, ifAvailable, steal);
    }

    void releaseLock(uint64_t request) override {
        if (const Access access = open()) access.state->hub.releaseLock(client_, request);
    }

    Web::LockSnapshot queryLocks() override {
        const Access access = open();
        if (!access || !access.document->mayLock()) return {};
        return access.state->hub.queryLocks(access.document->storageKey);
    }

    // ---- navigator.onLine, .clipboard, .storage.estimate() ----

    bool online() const override {
        const Access access = open();
        return !access || access.state->hub.online();
    }

    Web::ClipboardRead writeClipboard(const std::string& text) override {
        const Access access = open();
        if (!access || !mayUseClipboard(access)) return Web::ClipboardRead::Denied;
        if (text.size() > access.limits().clipboardBytes ||
            !access.state->hub.writeClipboard(access.document->shareKey, text)) return Web::ClipboardRead::Unavailable;
        return Web::ClipboardRead::Ok;
    }

    Web::ClipboardRead readClipboard(std::string& text) override {
        text.clear();
        const Access access = open();
        if (!access || !mayUseClipboard(access)) return Web::ClipboardRead::Denied;
        return access.state->hub.readClipboard(access.document->shareKey, access.document->origin, text);
    }

    bool clipboardReadAsks() const override {
        const Access access = open();
        return access && !worker_ && access.document->secure && access.state->hub.clipboard().allowRead;
    }

    Web::StorageEstimate storageEstimate() override {
        const Access access = open();
        if (!access || access.document->storageKey.empty()) return {};
        const auto& usage = access.state->wiring.storageUsage;
        return {usage ? usage(access.document->storageKey) : 0, Web::StorageArea::kDefaultQuota};
    }

private:
    /// Both, while there are both. Keeps them for the length of a call: this
    /// host may go in one of the callbacks.
    struct Access {
        std::shared_ptr<State> state;
        std::shared_ptr<State::Document> document;
        explicit operator bool() const { return state && document; }
        const PlatformLimits& limits() const { return state->wiring.limits; }
    };

    Access open() const { return {state_.lock(), document_.lock()}; }

    bool mayUseClipboard(const Access& access) const {
        const auto& acted = access.state->wiring.userActed;
        return !worker_ && access.document->secure && acted && acted(access.document->record, token_);
    }

    const std::weak_ptr<State> state_;
    const std::weak_ptr<State::Document> document_;
    const FrameToken token_;
    const uint64_t client_;
    const bool worker_;
};

PlatformBroker::PlatformBroker(FrameRegistry& frames, PlatformWiring wiring)
    : state_(std::make_shared<State>()), frames_(frames) {
    state_->wiring = std::move(wiring);
    listener_ = frames_.onRevoked([weak = std::weak_ptr<State>(state_)](FrameToken token) {
        if (const std::shared_ptr<State> state = weak.lock()) state->drop(token);
    });
}

PlatformBroker::~PlatformBroker() { frames_.dropListener(listener_); }

std::unique_ptr<Web::PlatformHost> PlatformBroker::hostFor(FrameToken token, Web::PlatformClient& client, bool worker) {
    const std::shared_ptr<State::Document> document = state_->documentOf(frames_, token);
    uint64_t id = 0;
    if (document) {
        id = state_->hub.addClient(&client, newClientName());
        document->clients.push_back(id);
    }
    return std::make_unique<Host>(state_, document, token, id, worker);
}

void PlatformBroker::setClipboardAccess(Web::ClipboardAccess access) {
    state_->hub.setClipboardAccess(std::move(access));
}

void PlatformBroker::setOnline(bool online) { state_->hub.setOnline(online); }

} // namespace ZepraBrowser::Broker
