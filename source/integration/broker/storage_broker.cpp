// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file storage_broker.cpp
 * @brief localStorage and sessionStorage by frame token. See storage_broker.hpp
 */

#include "broker/storage_broker.hpp"

#include "broker/storage_key.hpp"
#include "page_memory.hpp"

#include <algorithm>
#include <functional>
#include <iterator>
#include <list>
#include <map>
#include <optional>
#include <unordered_map>

namespace ZepraBrowser::Broker {

namespace Web = Zepra::WebCore;
using Web::StorageArea;
using Web::StorageChange;
using Web::StorageKind;
using Web::StorageUse;
using Text = std::shared_ptr<const std::string>;

namespace {

/// `text` for as long as somebody holds it, counted meanwhile. False: there is no room.
bool keep(const std::shared_ptr<PageMemory>& memory, const std::string& text, Text& out) {
    struct Counted {
        HeldBytes held;
        std::string text;
    };
    if (!memory) {
        out = std::make_shared<const std::string>(text);
        return true;
    }
    auto counted = std::make_shared<Counted>(Counted{HeldBytes(memory), {}});
    if (!counted->held.resize(sizeof(Counted) + text.size())) return false;
    counted->text = text;
    out = Text(counted, &counted->text);
    return true;
}

/// As StorageChange. Every document that waits for it shares the texts.
struct Change {
    StorageKind kind = StorageKind::Local;
    bool cleared = false;
    Text key, oldValue, newValue, url;   // null: none
};

/// The changes a document has not taken yet, oldest first
class Waiting {
public:
    bool empty() const { return changes_.empty(); }

    /// `strict`: no more than limits.waitingChanges in any case
    void add(Change change, const StorageLimits& limits, bool strict) {
        if (!merging_ && (changes_.size() >= limits.waitingChanges || bytes_ + sizeOf(change) > limits.waitingBytes)) {
            merging_ = true;
            std::list<Change> all = std::exchange(changes_, {});
            bytes_ = 0;
            for (Change& one : all) merge(std::move(one));
        }
        if (merging_) merge(std::move(change));
        else append(std::move(change));
        while (strict && changes_.size() > limits.waitingChanges) {
            const Change& oldest = changes_.front();
            if (oldest.key) items_.erase({oldest.kind, oldest.key});
            drop(changes_.begin());
        }
    }

    std::vector<StorageChange> take() {
        std::vector<StorageChange> out;
        out.reserve(changes_.size());
        const auto text = [](const Text& from) { return from ? *from : std::string(); };
        for (Change& change : changes_) {
            StorageChange& one = out.emplace_back();
            one.kind = change.kind;
            one.cleared = change.cleared;
            one.key = text(change.key);
            one.oldValue = std::move(change.oldValue);
            one.newValue = std::move(change.newValue);
            one.url = text(change.url);
        }
        *this = {};
        return out;
    }

private:
    using Place = std::list<Change>::iterator;

    static size_t sizeOf(const Change& change) {
        size_t bytes = 0;
        for (const Text* text : {&change.key, &change.oldValue, &change.newValue, &change.url}) bytes += *text ? (*text)->size() : 0;
        return bytes;
    }

    static bool same(const Text& a, const Text& b) { return a == b || (a && b && *a == *b); }

    Place append(Change change) {
        bytes_ += sizeOf(change);
        return changes_.insert(changes_.end(), std::move(change));
    }

    Place drop(Place at) {
        bytes_ -= sizeOf(*at);
        return changes_.erase(at);
    }

    /// One change per item, from what it was at first to what it is now. The
    /// items of an area are limited, so what waits is too: without the
    /// addresses, which a page makes as long as it likes.
    void merge(Change change) {
        change.url.reset();
        if (change.cleared) {
            for (Place at = changes_.begin(); at != changes_.end();) at = at->kind == change.kind ? drop(at) : std::next(at);
            std::erase_if(items_, [&](const auto& item) { return item.first.first == change.kind; });
            append(std::move(change));
            return;
        }
        const Item item{change.kind, change.key};
        if (const auto before = items_.find(item); before != items_.end()) {
            change.oldValue = before->second->oldValue;
            drop(before->second);
            items_.erase(before);
            if (same(change.oldValue, change.newValue)) return;
        }
        items_.emplace(item, append(std::move(change)));
    }

    using Item = std::pair<StorageKind, Text>;
    struct ByName {
        bool operator()(const Item& a, const Item& b) const {
            return a.first != b.first ? a.first < b.first : *a.second < *b.second;
        }
    };

    std::list<Change> changes_;
    size_t bytes_ = 0;
    bool merging_ = false;   // over a limit since the last take()
    std::map<Item, Place, ByName> items_;   // while merging
};

struct Document {
    std::string key;   // "": no data others could share
    int tabId = -1;
    std::shared_ptr<PageMemory> memory;   // of its process, when it is in one of its own
    Waiting waiting;
    std::function<void()> news;
    const void* newsOwner = nullptr;   // the host that set it
};

struct TabAreas {
    std::unordered_map<std::string, StorageArea> areas;   // by storage key
    size_t bytes = 0;                                     // of all of them
};

const StorageArea& emptyArea() {
    static const StorageArea area;
    return area;
}

} // namespace

struct StorageBroker::State {
    State(const FrameRegistry& registry, StorageLimits most) : frames(registry), limits(most) {}

    const FrameRegistry& frames;
    const StorageLimits limits;
    Web::LocalStorageStore local;
    std::unordered_map<int, TabAreas> tabs;
    std::unordered_map<uint64_t, Document> documents;                    // by token
    std::unordered_map<std::string, std::vector<uint64_t>> tokensOfKey;   // the documents that have one

    Document* find(FrameToken token) {
        const auto it = documents.find(token.value());
        return it == documents.end() ? nullptr : &it->second;
    }

    /// The document when it shares its data with others, else null
    Document* sharing(FrameToken token) {
        Document* document = find(token);
        return document && !document->key.empty() ? document : nullptr;
    }

    void add(FrameToken token, std::shared_ptr<PageMemory> memory) {
        if (!token || documents.count(token.value())) return;
        const std::optional<FrameRecord> record = frames.lookup(token);
        if (!record) return;
        Document document;
        document.key = storageKeyOf(*record);
        document.tabId = record->tabId;
        document.memory = std::move(memory);
        if (!document.key.empty()) tokensOfKey[document.key].push_back(token.value());
        documents.emplace(token.value(), std::move(document));
    }

    void drop(uint64_t token) {
        const auto it = documents.find(token);
        if (it == documents.end()) return;
        if (const auto same = tokensOfKey.find(it->second.key); same != tokensOfKey.end()) {
            std::erase(same->second, token);
            if (same->second.empty()) tokensOfKey.erase(same);
        }
        documents.erase(it);
    }

    /// What is there now; nothing is made for a document that only reads
    const StorageArea& read(const Document& document, StorageKind kind) {
        if (kind == StorageKind::Local) return local.areaOf(document.key);
        const auto tab = tabs.find(document.tabId);
        if (tab == tabs.end()) return emptyArea();
        const auto area = tab->second.areas.find(document.key);
        return area == tab->second.areas.end() ? emptyArea() : area->second;
    }

    /// The documents that share the area, in the order they came, but `writer`
    std::vector<uint64_t> others(const std::string& key, StorageKind kind, int tabId, FrameToken writer) {
        std::vector<uint64_t> out;
        const auto same = tokensOfKey.find(key);
        if (same == tokensOfKey.end()) return out;
        for (const uint64_t token : same->second) {
            if (token != writer.value() && (kind == StorageKind::Local || documents.at(token).tabId == tabId))
                out.push_back(token);
        }
        return out;
    }

    void tell(const std::vector<uint64_t>& receivers, const Change& change) {
        for (const uint64_t token : receivers) {
            Document* document = find(FrameToken::fromValue(token));
            if (!document) continue;
            const bool first = document->waiting.empty();
            document->waiting.add(change, limits, document->memory != nullptr);
            // (a copy: what it calls may end the document)
            const std::function<void()> news = first && !document->waiting.empty() ? document->news : nullptr;
            if (news) news();
        }
    }

    /// Of the document that changes something, as the others are told it. (A
    /// blank or srcdoc document has the address of the page that made it.)
    std::string urlOf(FrameToken token) const {
        const std::optional<FrameRecord> record = frames.lookup(token);
        return record ? Security::withoutFragment(record->documentUrl) : std::string();
    }

    /// `quiet`: the document that is not told, the one that writes
    bool set(FrameToken token, StorageKind kind, const std::string& key, const std::string& value, FrameToken quiet) {
        const Document* document = sharing(token);
        if (!document) return true;
        const std::string* before = read(*document, kind).find(key);
        if (before && *before == value) return true;
        const std::vector<uint64_t> receivers = others(document->key, kind, document->tabId, quiet);
        Change change;
        bool told = !receivers.empty() && (!before || keep(document->memory, *before, change.oldValue));
        if (kind == StorageKind::Local) {
            if (!local.areaOf(document->key).setItem(key, value)) return false;
        } else {
            const size_t grows = value.size() + (before ? 0 : key.size()), shrinks = before ? before->size() : 0;
            TabAreas& tab = tabs[document->tabId];
            if (grows > shrinks && tab.bytes + (grows - shrinks) > limits.sessionBytesPerTab) return false;
            if (!tab.areas[document->key].setItem(key, value)) return false;
            tab.bytes = tab.bytes + grows - shrinks;
        }
        told = told && keep(document->memory, key, change.key) && keep(document->memory, value, change.newValue) &&
               keep(document->memory, urlOf(token), change.url);
        if (!told) return true;
        change.kind = kind;
        tell(receivers, change);
        return true;
    }

    void remove(FrameToken token, StorageKind kind, const std::string& key, FrameToken quiet) {
        const Document* document = sharing(token);
        const std::string* before = document ? read(*document, kind).find(key) : nullptr;
        if (!before) return;
        const std::vector<uint64_t> receivers = others(document->key, kind, document->tabId, quiet);
        Change change;
        const bool told = !receivers.empty() && keep(document->memory, *before, change.oldValue) &&
                          keep(document->memory, key, change.key) && keep(document->memory, urlOf(token), change.url);
        if (kind == StorageKind::Local) {
            local.areaOf(document->key).removeItem(key);
        } else {
            TabAreas& tab = tabs[document->tabId];
            tab.bytes -= key.size() + before->size();
            tab.areas[document->key].removeItem(key);
        }
        if (!told) return;
        change.kind = kind;
        tell(receivers, change);
    }

    /// Empties an area. Nobody is told of one that was empty.
    void clear(const std::string& key, StorageKind kind, int tabId, FrameToken quiet, const std::string& url,
               const std::shared_ptr<PageMemory>& memory = nullptr) {
        if (kind == StorageKind::Local) {
            const bool had = local.areaOf(key).length() > 0;
            local.clear(key);
            if (!had) return;
        } else {
            const auto tab = tabs.find(tabId);
            if (tab == tabs.end()) return;
            const auto area = tab->second.areas.find(key);
            if (area == tab->second.areas.end() || area->second.length() == 0) return;
            tab->second.bytes -= area->second.usedBytes();
            area->second.clear();
        }
        Change change;
        change.kind = kind;
        change.cleared = true;
        if (keep(memory, url, change.url)) tell(others(key, kind, tabId, quiet), change);
    }

    void clear(FrameToken token, StorageKind kind, FrameToken quiet) {
        if (const Document* document = sharing(token))
            clear(std::string(document->key), kind, document->tabId, quiet, urlOf(token), std::shared_ptr(document->memory));
    }
};

class StorageBroker::Host final : public Web::WebStorageHost {
    /// What `work` gives for a document that shares its data, else the empty answer
    template <typename Work> auto with(Work&& work) const {
        const auto state = state_.lock();
        Document* document = state ? state->sharing(token_) : nullptr;
        using Answer = decltype(work(*state, *document));
        return document ? work(*state, *document) : Answer{};
    }

public:
    Host(std::weak_ptr<State> state, FrameToken token) : state_(std::move(state)), token_(token) {}

    ~Host() override {
        if (const auto state = state_.lock()) {
            Document* document = state->find(token_);
            if (document && document->newsOwner == this) document->news = nullptr;
        }
    }

    StorageUse use() const override {
        const auto state = state_.lock();
        const Document* document = state ? state->find(token_) : nullptr;
        return !document ? StorageUse::Denied : document->key.empty() ? StorageUse::Private : StorageUse::Kept;
    }

    std::optional<std::string> get(StorageKind kind, const std::string& key) override {
        return with([&](State& state, Document& document) { return state.read(document, kind).getItem(key); });
    }

    bool set(StorageKind kind, const std::string& key, const std::string& value) override {
        const auto state = state_.lock();
        return !state || state->set(token_, kind, key, value, token_);
    }

    void remove(StorageKind kind, const std::string& key) override {
        if (const auto state = state_.lock()) state->remove(token_, kind, key, token_);
    }

    void clear(StorageKind kind) override {
        if (const auto state = state_.lock()) state->clear(token_, kind, token_);
    }

    std::optional<std::string> key(StorageKind kind, size_t index) override {
        return with([&](State& state, Document& document) { return state.read(document, kind).key(index); });
    }

    size_t length(StorageKind kind) override {
        return with([&](State& state, Document& document) { return state.read(document, kind).length(); });
    }

    std::vector<StorageChange> takeChanges() override {
        return with([](State&, Document& document) { return document.waiting.take(); });
    }

    void setNews(std::function<void()> news) override {
        with([&](State&, Document& document) {
            document.news = std::move(news);
            document.newsOwner = this;
            return true;
        });
    }

private:
    const std::weak_ptr<State> state_;
    const FrameToken token_;
};

StorageBroker::StorageBroker(FrameRegistry& frames, StorageLimits limits)
    : state_(std::make_shared<State>(frames, limits)), frames_(frames) {
    listener_ = frames_.onRevoked([weak = std::weak_ptr<State>(state_)](FrameToken token) {
        if (const std::shared_ptr<State> state = weak.lock()) state->drop(token.value());
    });
}

StorageBroker::~StorageBroker() { frames_.dropListener(listener_); }

std::shared_ptr<Web::WebStorageHost> StorageBroker::hostOf(FrameToken token, std::shared_ptr<PageMemory> memory) {
    state_->add(token, std::move(memory));
    return std::make_shared<Host>(state_, token);
}

void StorageBroker::setDirectory(const std::string& directory) { state_->local.setDirectory(directory); }

void StorageBroker::flush(bool force) {
    state_->local.flush(force, [this](const std::string& key) { return state_->tokensOfKey.count(key) != 0; });
}

std::pair<size_t, size_t> StorageBroker::localUsage(const std::string& storageKey) {
    if (storageKey.empty()) return {0, 0};
    const StorageArea& area = state_->local.areaOf(storageKey);
    return {area.length(), area.usedBytes()};
}

void StorageBroker::clearLocal(const std::string& storageKey) {
    if (!storageKey.empty()) state_->clear(storageKey, StorageKind::Local, -1, {}, "");
}

void StorageBroker::clearSession(const std::string& storageKey) {
    std::vector<int> ids;
    for (const auto& [id, tab] : state_->tabs) ids.push_back(id);
    for (const int id : ids) state_->clear(storageKey, StorageKind::Session, id, {}, "");
}

void StorageBroker::copySession(int from, int to) {
    const auto source = state_->tabs.find(from);
    if (from == to || source == state_->tabs.end()) return;
    const TabAreas copied = source->second;   // (the next line may move it)
    TabAreas& target = state_->tabs[to];
    for (const auto& [key, area] : copied.areas) {
        if (area.length() > 0 && target.areas.emplace(key, area).second) target.bytes += area.usedBytes();
    }
}

void StorageBroker::dropTab(int tabId) {
    // (none of its documents may bring the tab back)
    std::vector<uint64_t> gone;
    for (const auto& [token, document] : state_->documents) if (document.tabId == tabId) gone.push_back(token);
    for (const uint64_t token : gone) state_->drop(token);
    state_->tabs.erase(tabId);
}

std::string StorageBroker::saveSession(int tabId, const std::string& storageKey) const {
    const auto tab = state_->tabs.find(tabId);
    if (tab == state_->tabs.end()) return {};
    const auto area = tab->second.areas.find(storageKey);
    return area == tab->second.areas.end() || area->second.length() == 0 ? std::string() : area->second.serialize();
}

void StorageBroker::restoreSession(int tabId, const std::string& storageKey, const std::string& bytes) {
    if (storageKey.empty() || bytes.empty()) return;
    std::optional<StorageArea> saved = StorageArea::deserialize(bytes);
    if (!saved) return;
    TabAreas& tab = state_->tabs[tabId];
    StorageArea& area = tab.areas[storageKey];
    tab.bytes = tab.bytes - area.usedBytes() + saved->usedBytes();
    area = std::move(*saved);
}

bool StorageBroker::newsWaitsFor(int tabId) const {
    return std::any_of(state_->documents.begin(), state_->documents.end(), [tabId](const auto& entry) {
        return entry.second.tabId == tabId && !entry.second.waiting.empty();
    });
}

const StorageArea* StorageBroker::inspect(FrameToken token, StorageKind kind) {
    const Document* document = state_->sharing(token);
    return document ? &state_->read(*document, kind) : nullptr;
}

bool StorageBroker::inspectorSet(FrameToken token, StorageKind kind, const std::string& key, const std::string& value) {
    return state_->sharing(token) && state_->set(token, kind, key, value, {});
}

void StorageBroker::inspectorRemove(FrameToken token, StorageKind kind, const std::string& key) {
    state_->remove(token, kind, key, {});
}

void StorageBroker::inspectorClear(FrameToken token, StorageKind kind) { state_->clear(token, kind, {}); }

} // namespace ZepraBrowser::Broker
