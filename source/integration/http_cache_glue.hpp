// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file http_cache_glue.hpp
 * @brief The browser's HTTP cache (a private cache in the sense of RFC 9111)
 *
 * httpRequest looks every GET up here before it goes to the network:
 *  - a fresh entry is the answer (no request is sent);
 *  - a stale entry with an ETag or Last-Modified is revalidated with
 *    If-None-Match / If-Modified-Since, and a 304 makes it the answer again;
 *  - an answer that may be stored is kept in a memory LRU (64 MB) and on
 *    disk (256 MB, one file per entry in the profile). The memory copies of
 *    what is on disk go when pages close (releaseMemoryCopies).
 *
 * Freshness follows Cache-Control max-age (no-cache: always revalidate),
 * Expires and Date, with the usual heuristic (10% of the time since
 * Last-Modified, at most a week) when a response states nothing. no-store
 * is never kept; private is kept in memory only, never written to disk.
 * Vary on headers the request carries is honoured; Vary: * or on headers the
 * network layer adds itself (Cookie, Authorization) is not stored.
 *
 * Bodies are stored decoded (after Content-Encoding), so the stored
 * headers drop Content-Encoding and Content-Length, as well as Set-Cookie
 * and the hop-by-hop ones.
 *
 * Everything here is thread safe and does no network I/O; disk I/O runs on
 * the caller's (network) thread.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ZepraBrowser::HttpCache {

using Headers = std::vector<std::pair<std::string, std::string>>;

/// The value of the first header named `name` (any case), "" when absent
std::string headerValue(const Headers& headers, const std::string& name);
bool hasHeader(const Headers& headers, const std::string& name);

/// Cache-Control directives (RFC 9111 §5.2); unknown ones are ignored
struct CacheControl {
    bool noStore = false;
    bool noCache = false;
    bool isPrivate = false;
    bool isPublic = false;
    bool mustRevalidate = false;
    bool immutable = false;
    int64_t maxAge = -1;   // seconds, -1 when absent
};
CacheControl parseCacheControl(const std::string& value);

/// An HTTP date (IMF-fixdate, RFC 850 or asctime) as seconds since the
/// epoch, -1 when it does not parse
int64_t parseHttpDate(const std::string& value);

/// One stored answer
struct StoredResponse {
    int status = 0;
    std::string statusText;
    Headers headers;          // as received, minus the ones listed in the file comment
    std::string body;         // decoded
    std::string finalUrl;
    int64_t requestTime = 0;  // seconds since the epoch: when the request went out
    int64_t responseTime = 0; // ... and when its answer arrived
    Headers varyRequest;      // the request's values of the headers Vary names
    bool memoryOnly = false;  // Cache-Control: private
};

/// How long the response stays fresh after it was generated, in seconds
int64_t freshnessLifetime(const StoredResponse& response);
/// Its age now (RFC 9111 §4.2.3), in seconds
int64_t currentAge(const StoredResponse& response, int64_t now);
/// Fresh, and allowed to answer without asking the server
bool isFresh(const StoredResponse& response, int64_t now);

/// Whether a response may be stored for a request at all
bool isStorable(const std::string& method, const Headers& requestHeaders, int status, const Headers& responseHeaders);

/// The cache key of a URL: the URL without its fragment
std::string cacheKey(const std::string& url);
/// The key of a URL in a part of the cache (FrameRecord::cachePartition): a
/// Store takes it wherever it takes a URL. Answers in one part are never
/// found from another.
std::string cacheKey(const std::string& partition, const std::string& url);

class Store {
public:
    struct Config {
        size_t memoryBytes = size_t(64) << 20;
        size_t diskBytes = size_t(256) << 20;
        std::string diskDir;              // "" keeps the cache in memory only
        size_t maxEntryBytes = size_t(32) << 20;
    };

    enum class Result { Miss, Fresh, Validate };
    struct Lookup {
        Result result = Result::Miss;
        StoredResponse response;          // Fresh and Validate: the stored answer
        Headers conditionalHeaders;       // Validate: If-None-Match / If-Modified-Since to send
    };

    explicit Store(Config config);
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;

    /// The stored answer for a GET of `url` with these request headers.
    /// `revalidate` (the request said no-cache, or max-age=0) turns a fresh
    /// entry into one to validate.
    Lookup lookup(const std::string& url, const Headers& requestHeaders, int64_t now, bool revalidate = false);

    /// Keeps the answer to a GET when it may be stored; otherwise any entry
    /// for the URL is dropped (a no-store answer replaces nothing)
    void store(const std::string& url, const Headers& requestHeaders, StoredResponse response);

    /// A 304 for a revalidated entry: its headers are updated from the 304
    /// and its age starts again. `out` is the full answer to use (status 200
    /// or as stored). False when the entry went away meanwhile.
    bool freshen(const std::string& url, const Headers& requestHeaders, const Headers& notModifiedHeaders,
                 int64_t requestTime, int64_t responseTime, StoredResponse& out);

    /// An unsafe request (POST, PUT, DELETE, PATCH) succeeded: what was
    /// stored for its URL is out of date (RFC 9111 §4.4)
    void invalidate(const std::string& url);
    /// The same in every part of the cache: `url` is a plain URL here. What a
    /// POST changed is out of date for whoever asks for it next.
    void invalidateUrl(const std::string& url);
    void clear();

    /// Drops the answers in memory that the disk has too: the next request
    /// for one reads the file. The others stay (private ones, and any whose
    /// file is not written yet). Returns the bytes dropped.
    size_t releaseMemoryCopies();

    size_t memoryBytes() const;
    size_t diskBytes() const;
    size_t memoryEntries() const;
    size_t diskEntries() const;

private:
    struct MemoryEntry {
        std::shared_ptr<const StoredResponse> response;
        size_t bytes = 0;
        std::list<std::string>::iterator lru;
        bool onDisk = false;   // this very answer has been written to its file
    };
    struct DiskEntry {
        size_t bytes = 0;
        int64_t lastUse = 0;
    };

    std::shared_ptr<const StoredResponse> findLocked(const std::string& key);
    void putMemoryLocked(const std::string& key, std::shared_ptr<const StoredResponse> response);
    void eraseMemoryLocked(const std::string& key);
    void markOnDiskLocked(const std::string& key, const std::shared_ptr<const StoredResponse>& response);
    void ensureDiskIndexLocked();
    void evictDiskLocked();
    std::string diskPath(const std::string& key) const;
    std::shared_ptr<const StoredResponse> readDisk(const std::string& key);
    bool writeDisk(const std::string& key, const StoredResponse& response);
    void removeDiskLocked(const std::string& key);
    void removeDiskFileLocked(const std::string& name);

    const Config config_;
    mutable std::mutex mutex_;
    std::list<std::string> lru_;   // most recently used first
    std::unordered_map<std::string, MemoryEntry> memory_;
    size_t memoryBytes_ = 0;
    bool diskIndexed_ = false;
    std::unordered_map<std::string, DiskEntry> disk_;   // by file name
    size_t diskBytes_ = 0;
    uint64_t tempCounter_ = 0;
};

/// The browser's cache. configure() sets where it lives before the first
/// request; without it the cache is in memory only.
void configure(const Store::Config& config);
Store& shared();

/// A hard reload of a tab: its requests skip the cache (and refresh it)
/// until its next ordinary navigation
void setTabBypass(int tabId, bool bypass);
bool tabBypass(int tabId);

/// Seconds since the epoch (system clock)
int64_t nowSeconds();

}  // namespace ZepraBrowser::HttpCache
