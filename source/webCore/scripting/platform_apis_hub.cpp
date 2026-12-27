// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file platform_apis_hub.cpp
 * @brief BroadcastChannel routing and the Web Locks lock manager for every
 *        realm of the process (see platform_apis_hub.hpp)
 */

#include "scripting/platform_apis_hub.hpp"
#include "scripting/web_storage.hpp"

#include <algorithm>
#include <cctype>

namespace Zepra::WebCore {

PlatformHub& PlatformHub::instance() {
    static PlatformHub* hub = new PlatformHub();
    return *hub;
}

uint64_t PlatformHub::addClient(PlatformClient* client) {
    const uint64_t id = nextId_++;
    clients_[id] = client;
    return id;
}

std::string PlatformHub::clientName(uint64_t client) { return "zepra-client-" + std::to_string(client); }

PlatformClient* PlatformHub::clientOf(uint64_t id) const {
    auto it = clients_.find(id);
    return it == clients_.end() ? nullptr : it->second;
}

void PlatformHub::removeClient(uint64_t client) {
    if (!clients_.erase(client)) return;
    channels_.erase(std::remove_if(channels_.begin(), channels_.end(),
                                   [client](const Channel& c) { return c.client == client; }),
                    channels_.end());
    std::vector<std::string> changed;
    for (auto& entry : locks_) {
        LockSet& set = entry.second;
        const size_t before = set.held.size() + set.queue.size();
        auto gone = [client](const LockRecord& r) { return r.client == client; };
        set.held.erase(std::remove_if(set.held.begin(), set.held.end(), gone), set.held.end());
        set.queue.erase(std::remove_if(set.queue.begin(), set.queue.end(), gone), set.queue.end());
        if (set.held.size() + set.queue.size() != before) changed.push_back(entry.first);
    }
    for (const std::string& key : changed) processQueue(key);
}

// ---------------------------------------------------------------------------
// BroadcastChannel
// ---------------------------------------------------------------------------

uint64_t PlatformHub::openChannel(uint64_t client, const std::string& key, const std::string& name) {
    if (!clientOf(client)) return 0;
    Channel channel;
    channel.id = nextId_++;
    channel.client = client;
    channel.key = key;
    channel.name = name;
    channels_.push_back(std::move(channel));
    return channels_.back().id;
}

void PlatformHub::closeChannel(uint64_t client, uint64_t channel) {
    channels_.erase(std::remove_if(channels_.begin(), channels_.end(),
                                   [&](const Channel& c) { return c.id == channel && c.client == client; }),
                    channels_.end());
}

bool PlatformHub::postToChannel(uint64_t client, uint64_t channel, const ClonedMessage& message,
                                const std::string& origin) {
    auto sender = std::find_if(channels_.begin(), channels_.end(),
                               [&](const Channel& c) { return c.id == channel && c.client == client; });
    if (sender == channels_.end()) return false;
    // The destinations as they are now: a client's answer must not change the walk
    std::vector<std::pair<uint64_t, uint64_t>> destinations;   // client, channel
    for (const Channel& c : channels_) {
        if (c.id != sender->id && c.key == sender->key && c.name == sender->name) {
            destinations.emplace_back(c.client, c.id);
        }
    }
    for (const auto& destination : destinations) {
        if (PlatformClient* target = clientOf(destination.first)) {
            target->channelMessage(destination.second, message, origin);
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// Web Locks
// ---------------------------------------------------------------------------

// Web Locks "grantable", the held locks' part: an exclusive request needs no
// held lock of its name, a shared one no exclusive held lock of its name.
// `queuedBefore` is the number of waiting requests of that name ahead of it:
// a request is only served when it is first in its name's queue.
bool PlatformHub::grantable(const LockSet& set, const LockRecord& request, size_t queuedBefore) {
    if (queuedBefore > 0) return false;
    for (const LockRecord& held : set.held) {
        if (held.name != request.name) continue;
        if (!request.shared || !held.shared) return false;
    }
    return true;
}

void PlatformHub::processQueue(const std::string& key) {
    auto found = locks_.find(key);
    if (found == locks_.end()) return;
    LockSet& set = found->second;
    std::vector<LockRecord> granted;
    std::vector<std::string> blocked;   // names with a request that still waits
    for (auto it = set.queue.begin(); it != set.queue.end();) {
        const bool waitsBehind = std::find(blocked.begin(), blocked.end(), it->name) != blocked.end();
        if (grantable(set, *it, waitsBehind ? 1 : 0)) {
            set.held.push_back(*it);
            granted.push_back(*it);
            it = set.queue.erase(it);
        } else {
            if (!waitsBehind) blocked.push_back(it->name);
            ++it;
        }
    }
    if (set.held.empty() && set.queue.empty()) locks_.erase(found);
    for (const LockRecord& lock : granted) {
        if (PlatformClient* client = clientOf(lock.client)) client->lockAnswer(lock.id, LockAnswer::Granted);
    }
}

uint64_t PlatformHub::requestLock(uint64_t client, const std::string& key, const std::string& name, bool shared,
                                  bool ifAvailable, bool steal) {
    PlatformClient* requester = clientOf(client);
    if (!requester) return 0;
    LockRecord request;
    request.id = nextId_++;
    request.client = client;
    request.name = name;
    request.shared = shared;
    LockSet& set = locks_[key];

    if (steal) {
        // The held locks of that name are broken, and the request goes
        // ahead of everything that waits for the name
        std::vector<LockRecord> broken;
        for (auto it = set.held.begin(); it != set.held.end();) {
            if (it->name == name) {
                broken.push_back(*it);
                it = set.held.erase(it);
            } else {
                ++it;
            }
        }
        auto first = std::find_if(set.queue.begin(), set.queue.end(),
                                  [&](const LockRecord& r) { return r.name == name; });
        set.queue.insert(first, request);
        for (const LockRecord& lock : broken) {
            if (PlatformClient* holder = clientOf(lock.client)) holder->lockAnswer(lock.id, LockAnswer::Stolen);
        }
        processQueue(key);
        return request.id;
    }

    if (ifAvailable) {
        const size_t queuedBefore = static_cast<size_t>(std::count_if(
            set.queue.begin(), set.queue.end(), [&](const LockRecord& r) { return r.name == name; }));
        if (grantable(set, request, queuedBefore)) {
            set.held.push_back(request);
            requester->lockAnswer(request.id, LockAnswer::Granted);
        } else {
            if (set.held.empty() && set.queue.empty()) locks_.erase(key);
            requester->lockAnswer(request.id, LockAnswer::NotAvailable);
        }
        return request.id;
    }

    set.queue.push_back(request);
    processQueue(key);
    return request.id;
}

void PlatformHub::releaseLock(uint64_t client, uint64_t request) {
    for (auto& entry : locks_) {
        LockSet& set = entry.second;
        auto match = [&](const LockRecord& r) { return r.id == request && r.client == client; };
        auto held = std::find_if(set.held.begin(), set.held.end(), match);
        auto queued = std::find_if(set.queue.begin(), set.queue.end(), match);
        if (held == set.held.end() && queued == set.queue.end()) continue;
        if (held != set.held.end()) set.held.erase(held);
        else set.queue.erase(queued);
        const std::string key = entry.first;   // processQueue may erase the entry
        processQueue(key);
        return;
    }
}

LockSnapshot PlatformHub::queryLocks(const std::string& key) const {
    LockSnapshot snapshot;
    auto found = locks_.find(key);
    if (found == locks_.end()) return snapshot;
    auto info = [](const LockRecord& r) {
        LockInfo i;
        i.name = r.name;
        i.shared = r.shared;
        i.clientId = clientName(r.client);
        return i;
    };
    for (const LockRecord& r : found->second.held) snapshot.held.push_back(info(r));
    for (const LockRecord& r : found->second.queue) snapshot.pending.push_back(info(r));
    return snapshot;
}

// ---------------------------------------------------------------------------
// The browser's answers
// ---------------------------------------------------------------------------

void PlatformHub::setOnline(bool online) {
    if (online_ == online) return;
    online_ = online;
    std::vector<uint64_t> ids;
    for (const auto& entry : clients_) ids.push_back(entry.first);
    std::sort(ids.begin(), ids.end());
    for (uint64_t id : ids) {
        if (PlatformClient* client = clientOf(id)) client->onlineChanged(online);
    }
}

bool PlatformHub::writeClipboard(const std::string& key, const std::string& text) {
    if (!clipboard_.write || !clipboard_.write(text)) return false;
    clipboardWritten_ = true;
    clipboardKey_ = key;
    clipboardText_ = text;
    return true;
}

ClipboardRead PlatformHub::readClipboard(const std::string& key, const std::string& origin, std::string& text) {
    text.clear();
    if (!clipboard_.read) return ClipboardRead::Unavailable;
    // Text the same origin put there is its own; anything else (another
    // site's text, what the user copied elsewhere) needs the browser's yes
    const bool allowed = clipboard_.allowRead && clipboard_.allowRead(origin);
    const bool wroteLast = clipboardWritten_ && clipboardKey_ == key;
    if (!allowed && !wroteLast) return ClipboardRead::Denied;
    std::string current;
    if (!clipboard_.read(current)) return ClipboardRead::Unavailable;
    if (!allowed && current != clipboardText_) return ClipboardRead::Denied;
    text = std::move(current);
    return ClipboardRead::Ok;
}

StorageEstimate PlatformHub::storageEstimate(const std::string& origin) const {
    if (storageEstimator_) return storageEstimator_(origin);
    StorageEstimate estimate;
    estimate.quota = StorageArea::kDefaultQuota;
    if (StorageArea* area = localStorageFor(origin)) estimate.usage = area->usedBytes();
    return estimate;
}

void PlatformHub::resetForTesting() {
    channels_.clear();
    locks_.clear();
    online_ = true;
    clipboard_ = {};
    clipboardWritten_ = false;
    clipboardKey_.clear();
    clipboardText_.clear();
    storageEstimator_ = nullptr;
}

bool isSecureContextUrl(const std::string& url) {
    const size_t colon = url.find(':');
    if (colon == std::string::npos) return false;
    std::string scheme = url.substr(0, colon);
    std::transform(scheme.begin(), scheme.end(), scheme.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (scheme == "https" || scheme == "wss" || scheme == "file") return true;
    if (scheme != "http" && scheme != "ws") return false;
    if (url.compare(colon, 3, "://") != 0) return false;
    const size_t start = colon + 3;
    // In an http(s) URL a backslash ends the authority like a slash (URL Standard)
    std::string authority = url.substr(start, url.find_first_of("/\\?#", start) - start);
    const size_t at = authority.rfind('@');
    if (at != std::string::npos) authority.erase(0, at + 1);
    std::string host = authority;
    if (!host.empty() && host[0] == '[') {
        const size_t close = host.find(']');
        host = close == std::string::npos ? host : host.substr(0, close + 1);
    } else {
        const size_t port = host.rfind(':');
        if (port != std::string::npos) host.erase(port);
    }
    std::transform(host.begin(), host.end(), host.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (!host.empty() && host.back() == '.') host.pop_back();
    if (host == "localhost" || host == "[::1]") return true;
    if (host.size() > 10 && host.compare(host.size() - 10, 10, ".localhost") == 0) return true;
    // 127.0.0.0/8
    if (host.compare(0, 4, "127.") == 0 &&
        std::all_of(host.begin(), host.end(), [](unsigned char c) { return std::isdigit(c) || c == '.'; })) {
        return true;
    }
    return false;
}

} // namespace Zepra::WebCore
