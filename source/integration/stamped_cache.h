// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>

namespace ZepraBrowser {

/// A cache that knows what was used lately. mark() starts a period; dropUnused()
/// frees every entry nobody asked for since the last mark(). What is dropped is
/// made again when it is next needed. Several keys may share one value: it is
/// freed with the last of them.
template <typename T>
class StampedCache {
public:
    /// The entry for `key`, or null if there is none. A cached null (a lookup
    /// that failed) is an entry too.
    std::shared_ptr<T>* find(const std::string& key) {
        auto it = entries_.find(key);
        if (it == entries_.end()) return nullptr;
        it->second.period = period_;
        return &it->second.value;
    }

    T* put(const std::string& key, std::shared_ptr<T> value) {
        Entry& e = entries_[key];
        e.value = std::move(value);
        e.period = period_;
        return e.value.get();
    }

    void mark() { ++period_; }

    size_t dropUnused() {
        return std::erase_if(entries_, [this](const auto& e) { return e.second.period != period_; });
    }

    void clear() { entries_.clear(); }
    size_t size() const { return entries_.size(); }

private:
    struct Entry {
        std::shared_ptr<T> value;
        uint64_t period = 0;
    };
    std::unordered_map<std::string, Entry> entries_;
    uint64_t period_ = 0;
};

} // namespace ZepraBrowser
