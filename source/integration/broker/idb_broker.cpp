// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file idb_broker.cpp
 * @brief The databases of the pages. See idb_broker.hpp
 */

#include "broker/idb_broker.hpp"

#include "broker/storage_key.hpp"

#include "scripting/indexeddb_calls.hpp"

#include <functional>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ZepraBrowser::Broker {

namespace Web = Zepra::WebCore;

struct IdbBroker::State {
    /// What one host has, from hostOf() until the document or the host goes
    struct Document {
        FrameToken token;
        std::string key;                          // "": shares with nobody, and uses its own databases
        std::shared_ptr<Web::IdbOrigin> origin;   // from its first call on
        uint64_t client = 0;
        std::function<void()> wake;
    };

    Web::IdbOrigins origins;
    std::unordered_map<uint64_t, Document> documents;   // by host
    uint64_t nextHost = 1;

    void drop(uint64_t host) {
        auto it = documents.find(host);
        if (it == documents.end()) return;
        const Document gone = std::move(it->second);
        // Forgotten first: other pages are woken when what it held is free
        documents.erase(it);
        if (gone.origin) gone.origin->removeClient(gone.client);
    }

    void drop(FrameToken token) {
        std::vector<uint64_t> hosts;
        for (const auto& [host, document] : documents) {
            if (document.token == token) hosts.push_back(host);
        }
        for (uint64_t host : hosts) drop(host);
    }
};

class IdbBroker::Host : public Web::IdbHost {
public:
    Host(std::weak_ptr<State> state, uint64_t id) : state_(std::move(state)), id_(id) {}
    ~Host() override {
        if (const std::shared_ptr<State> state = state_.lock()) state->drop(id_);
    }

    Web::StorageUse use() const override {
        const std::shared_ptr<State> state = state_.lock();
        if (!state) return Web::StorageUse::Denied;
        auto it = state->documents.find(id_);
        if (it == state->documents.end()) return Web::StorageUse::Denied;
        return it->second.key.empty() ? Web::StorageUse::Private : Web::StorageUse::Kept;
    }

    Web::IdbAnswer call(const Web::IdbCall& call) override {
        const std::shared_ptr<State> state = state_.lock();
        if (!state) return {};
        auto it = state->documents.find(id_);
        if (it == state->documents.end() || it->second.key.empty()) return {};
        State::Document& document = it->second;
        if (!document.origin) {
            document.origin = state->origins.origin(document.key);
            document.client = document.origin->addClient([weak = state_, id = id_] {
                const std::shared_ptr<State> state = weak.lock();
                if (!state) return;
                auto it = state->documents.find(id);
                if (it == state->documents.end()) return;
                const std::function<void()> wake = it->second.wake;
                if (wake) wake();
            });
        }
        // Copies: a page woken by the call may be why this document goes
        const std::shared_ptr<Web::IdbOrigin> origin = document.origin;
        const uint64_t client = document.client;
        return Web::runIdbCall(*origin, client, call);
    }

    void setWake(std::function<void()> wake) override {
        const std::shared_ptr<State> state = state_.lock();
        if (!state) return;
        auto it = state->documents.find(id_);
        if (it == state->documents.end()) return;
        State::Document& document = it->second;
        const bool leaves = !wake;
        document.wake = std::move(wake);
        if (!leaves || !document.origin) return;
        // The page's side is gone, though the document is not yet: it holds nothing any more
        const std::shared_ptr<Web::IdbOrigin> origin = std::move(document.origin);
        document.origin.reset();
        origin->removeClient(std::exchange(document.client, 0));
    }

private:
    const std::weak_ptr<State> state_;
    const uint64_t id_;   // 0: of no document
};

IdbBroker::IdbBroker(FrameRegistry& frames) : state_(std::make_shared<State>()), frames_(frames) {
    listener_ = frames_.onRevoked([weak = std::weak_ptr<State>(state_)](FrameToken token) {
        if (const std::shared_ptr<State> state = weak.lock()) state->drop(token);
    });
}

IdbBroker::~IdbBroker() { frames_.dropListener(listener_); }

std::shared_ptr<Web::IdbHost> IdbBroker::hostOf(FrameToken token) {
    const std::optional<FrameRecord> record = frames_.lookup(token);
    if (!record) return std::make_shared<Host>(state_, 0);
    const uint64_t id = state_->nextHost++;
    State::Document& document = state_->documents[id];
    document.token = token;
    document.key = storageKeyOf(*record);
    return std::make_shared<Host>(state_, id);
}

void IdbBroker::setDirectory(const std::string& directory) { state_->origins.setDirectory(directory); }

void IdbBroker::flush(bool force) { state_->origins.flush(force); }

size_t IdbBroker::usage(const std::string& storageKey) { return state_->origins.usage(storageKey); }

bool IdbBroker::hasDatabases(const std::string& storageKey) { return state_->origins.hasDatabases(storageKey); }

void IdbBroker::clear(const std::string& storageKey) { state_->origins.clear(storageKey); }

} // namespace ZepraBrowser::Broker
