// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file web_storage.hpp
 * @brief The data behind localStorage and sessionStorage: a storage area per
 *        origin with string keys and values in insertion order and a quota.
 *
 * The browser's broker owns the localStorage areas (LocalStorageStore) and
 * says whose each of them is: page code gets at them only through its
 * WebStorageHost (page_services.hpp).
 *
 * Used from the main thread only.
 */

#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace Zepra::WebCore {

class StorageArea {
public:
    /// Browsers allow about 5 MB per origin (counted here in UTF-8 bytes of
    /// keys and values)
    static constexpr size_t kDefaultQuota = 5 * 1024 * 1024;
    /// More items than this are refused as over the quota: a million short
    /// ones would take many times their bytes. What a file holds is all read.
    static constexpr size_t kMaxItems = 100000;

    explicit StorageArea(size_t quota = kDefaultQuota) : quota_(quota) {}

    std::optional<std::string> getItem(const std::string& key) const;
    /// The value itself, until the next change; null: no such item
    const std::string* find(const std::string& key) const;
    /// False (nothing changes) when the new value would go over the quota
    bool setItem(const std::string& key, const std::string& value);
    void removeItem(const std::string& key);
    void clear();
    std::optional<std::string> key(size_t index) const;
    size_t length() const { return order_.size(); }
    size_t usedBytes() const { return used_; }

    /// Set by every change, cleared by whoever saves the area
    bool dirty = false;

    /// The area as bytes on disk and back: a version line, then each entry's
    /// key and value as "<byte length>:<bytes>" (any byte allowed)
    std::string serialize() const;
    static std::optional<StorageArea> deserialize(const std::string& bytes, size_t quota = kDefaultQuota);

private:
    bool put(const std::string& key, const std::string& value, size_t maxItems);

    std::vector<std::string> order_;
    std::unordered_map<std::string, std::string> values_;
    size_t used_ = 0;
    size_t quota_;
};

/// The origin localStorage uses for a page URL: "scheme://host[:port]" with
/// the scheme and host lowercased and a default port left out; for a local
/// file "file://" plus its path (each file is its own origin); empty for URLs without one
/// (about:blank, data:), whose pages get a storage that is not kept
std::string storageOriginOf(const std::string& url);

/// The localStorage areas by storage key. With a directory each is a file
/// there, read when the area is first used; without one they are in memory only.
class LocalStorageStore {
public:
    /// Writes what changed to the old directory first
    void setDirectory(const std::string& directory);
    /// Good until the next flush() or setDirectory()
    StorageArea& areaOf(const std::string& key);
    /// Empties the area. Its file goes too when it could not be read.
    void clear(const std::string& key);
    /// Writes the changed areas: each at most once a second, and one that
    /// could not be written after a longer and longer pause, unless `force`.
    /// Then those on disk that nobody uses (`inUse`) leave memory.
    void flush(bool force, const std::function<bool(const std::string& key)>& inUse);
    /// How many areas are in memory
    size_t loaded() const { return areas_.size(); }

private:
    struct Entry {
        StorageArea area;
        /// Its file is there and cannot be read: it is not replaced by what is here
        bool keepsFile = false;
        std::chrono::steady_clock::time_point lastTry{};
        int failures = 0;
    };
    void load(const std::string& key, Entry& entry) const;
    bool write(const std::string& key, Entry& entry) const;

    std::string directory_;
    std::unordered_map<std::string, Entry> areas_;
};

} // namespace Zepra::WebCore
