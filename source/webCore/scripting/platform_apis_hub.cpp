// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file platform_apis_hub.cpp
 * @brief BroadcastChannel routing, the Web Locks lock manager and the text
 *        clipboard (see platform_apis_hub.hpp)
 */

#include "scripting/platform_apis_hub.hpp"

#include <algorithm>
#include <cctype>
#include <set>

namespace Zepra::WebCore {

uint64_t PlatformHub::addClient(PlatformClient* client, std::string name) {
    const uint64_t id = nextClient_++;
    Client& added = clients_[id];
    added.realm = client;
    added.name = std::move(name);
    return id;
}

PlatformHub::Client* PlatformHub::clientOf(uint64_t id) {
    auto it = clients_.find(id);
    return it == clients_.end() ? nullptr : &it->second;
}

const PlatformHub::Client* PlatformHub::clientOf(uint64_t id) const {
    auto it = clients_.find(id);
    return it == clients_.end() ? nullptr : &it->second;
}

void PlatformHub::removeClients(const std::vector<uint64_t>& clients) {
    // Everything of all of them goes before anything is granted
    std::set<Place> freed;
    for (uint64_t id : clients) {
        const Client* gone = clientOf(id);
        if (!gone) continue;
        const auto ofClient = [id](const auto& entry) { return entry.client == id; };
        std::set<Place> channelPlaces;
        for (const auto& [channel, place] : gone->channels) channelPlaces.insert(place->first);
        for (const Place& name : channelPlaces) {
            const auto place = channels_.find(name);
            std::erase_if(place->second, ofClient);
            if (place->second.empty()) channels_.erase(place);
        }
        std::set<Place> lockPlaces;
        for (const auto& [request, place] : gone->locks) lockPlaces.insert(place->first);
        for (const Place& name : lockPlaces) {
            LockQueue& queue = locks_.find(name)->second;
            std::erase_if(queue.held, ofClient);
            std::erase_if(queue.waiting, ofClient);
        }
        freed.merge(lockPlaces);
        clients_.erase(id);
    }
    std::vector<Answer> answers;
    for (const Place& name : freed) grantNext(locks_.find(name), answers);
    send(answers);
}

// ---------------------------------------------------------------------------
// BroadcastChannel
// ---------------------------------------------------------------------------

uint64_t PlatformHub::openChannel(uint64_t client, const std::string& key, const std::string& name) {
    Client* owner = clientOf(client);
    if (!owner) return 0;
    const uint64_t id = owner->nextId++;
    const auto place = channels_.try_emplace(Place(key, name)).first;
    place->second.push_back({client, id});
    owner->channels.emplace(id, place);
    return id;
}

void PlatformHub::closeChannel(uint64_t client, uint64_t channel) {
    Client* owner = clientOf(client);
    if (!owner) return;
    const auto open = owner->channels.find(channel);
    if (open == owner->channels.end()) return;
    const Channels::iterator place = open->second;
    owner->channels.erase(open);
    std::erase_if(place->second, [&](const ChannelRef& c) { return c.client == client && c.id == channel; });
    if (place->second.empty()) channels_.erase(place);
}

size_t PlatformHub::openChannels(uint64_t client) const {
    const Client* owner = clientOf(client);
    return owner ? owner->channels.size() : 0;
}

bool PlatformHub::postToChannel(uint64_t client, uint64_t channel, const ClonedMessage& message,
                                const std::string& origin) {
    const Client* sender = clientOf(client);
    if (!sender) return false;
    const auto open = sender->channels.find(channel);
    if (open == sender->channels.end()) return false;
    // The destinations as they are now: a client's answer must not change the walk
    const std::vector<ChannelRef> destinations = open->second->second;
    for (const ChannelRef& to : destinations) {
        if (to.client == client && to.id == channel) continue;
        if (const Client* target = clientOf(to.client)) target->realm->channelMessage(to.id, message, origin);
    }
    return true;
}

// ---------------------------------------------------------------------------
// Web Locks
// ---------------------------------------------------------------------------

namespace {

/// Web Locks "grantable", for the request that is first in its name's queue:
/// an exclusive one needs no held lock, a shared one no exclusive held lock
template <class Records>
bool grantable(const Records& held, bool shared) {
    return held.empty() || (shared && held.front().shared);
}

} // namespace

void PlatformHub::grantNext(Locks::iterator place, std::vector<Answer>& answers) {
    LockQueue& queue = place->second;
    while (!queue.waiting.empty() && grantable(queue.held, queue.waiting.front().shared)) {
        LockRecord& granted = queue.held.emplace_back(queue.waiting.front());
        granted.order = nextOrder_++;
        queue.waiting.pop_front();
        answers.push_back({granted.client, granted.id, LockAnswer::Granted});
    }
    if (queue.held.empty() && queue.waiting.empty()) locks_.erase(place);
}

// Comes last in every operation: a client may be gone after any answer
void PlatformHub::send(const std::vector<Answer>& answers) {
    for (const Answer& answer : answers) {
        if (const Client* client = clientOf(answer.client)) client->realm->lockAnswer(answer.request, answer.answer);
    }
}

uint64_t PlatformHub::requestLock(uint64_t client, const std::string& key, const std::string& name, bool shared,
                                  bool ifAvailable, bool steal) {
    Client* requester = clientOf(client);
    if (!requester) return 0;
    const uint64_t id = requester->nextId++;
    std::vector<Answer> answers;
    const auto place = locks_.try_emplace(Place(key, name)).first;
    LockQueue& queue = place->second;

    if (steal) {
        // The held locks of that name are broken, and the request goes
        // ahead of everything that waits for the name
        for (const LockRecord& broken : queue.held) {
            if (Client* holder = clientOf(broken.client)) holder->locks.erase(broken.id);
            answers.push_back({broken.client, broken.id, LockAnswer::Stolen});
        }
        queue.held.clear();
    } else if (ifAvailable && !(queue.waiting.empty() && grantable(queue.held, shared))) {
        send({{client, id, LockAnswer::NotAvailable}});
        return id;
    }

    requester->locks.emplace(id, place);
    const LockRecord request{client, id, shared, nextOrder_++};
    if (steal) queue.waiting.push_front(request);
    else queue.waiting.push_back(request);
    grantNext(place, answers);
    send(answers);
    return id;
}

void PlatformHub::releaseLock(uint64_t client, uint64_t request) {
    Client* owner = clientOf(client);
    if (!owner) return;
    const auto known = owner->locks.find(request);
    if (known == owner->locks.end()) return;
    const Locks::iterator place = known->second;
    owner->locks.erase(known);
    const auto match = [&](const LockRecord& r) { return r.client == client && r.id == request; };
    std::erase_if(place->second.held, match);
    std::erase_if(place->second.waiting, match);
    std::vector<Answer> answers;
    grantNext(place, answers);
    send(answers);
}

size_t PlatformHub::locksOf(uint64_t client) const {
    const Client* owner = clientOf(client);
    return owner ? owner->locks.size() : 0;
}

LockSnapshot PlatformHub::queryLocks(const std::string& key) const {
    using Ordered = std::vector<std::pair<uint64_t, LockInfo>>;
    Ordered held, pending;
    const auto add = [this](Ordered& list, const std::string& name, const LockRecord& r) {
        const Client* client = clientOf(r.client);
        list.push_back({r.order, {name, r.shared, client ? client->name : std::string()}});
    };
    for (auto it = locks_.lower_bound(Place(key, "")); it != locks_.end() && it->first.first == key; ++it) {
        for (const LockRecord& r : it->second.held) add(held, it->first.second, r);
        for (const LockRecord& r : it->second.waiting) add(pending, it->first.second, r);
    }
    const auto inOrder = [](Ordered& list) {
        std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        std::vector<LockInfo> infos;
        infos.reserve(list.size());
        for (auto& entry : list) infos.push_back(std::move(entry.second));
        return infos;
    };
    return {inOrder(held), inOrder(pending)};
}

// ---------------------------------------------------------------------------
// The browser's answers
// ---------------------------------------------------------------------------

void PlatformHub::setOnline(bool online) {
    if (online_ == online) return;
    online_ = online;
    std::vector<uint64_t> ids;
    for (const auto& entry : clients_) ids.push_back(entry.first);
    for (uint64_t id : ids) {
        if (const Client* client = clientOf(id)) client->realm->onlineChanged(online);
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
