// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Release 1 caches: the HTTP cache (freshness, revalidation, no-store,
// private, Vary, memory LRU and the disk cache) and the image texture cache
// (byte budget, live textures, closed tabs, decode-time downscaling).

#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

#include "browser/image_texture_cache.h"
#include "http_cache_glue.hpp"

using namespace ZepraBrowser;
using namespace ZepraBrowser::HttpCache;

namespace {

constexpr int64_t kNow = 1767225600;   // 2026-01-01 00:00:00 UTC

StoredResponse response(Headers headers, std::string body = "body", int status = 200) {
    StoredResponse r;
    r.status = status;
    r.statusText = "OK";
    r.headers = std::move(headers);
    r.body = std::move(body);
    r.requestTime = kNow;
    r.responseTime = kNow;
    return r;
}

Store::Config memoryOnly(size_t memoryBytes = size_t(64) << 20) {
    Store::Config config;
    config.memoryBytes = memoryBytes;
    return config;
}

class TempDir {
public:
    TempDir() {
        path_ = (std::filesystem::temp_directory_path() /
                 ("zepra-http-cache-test-" + std::to_string(::getpid()) + "-" + std::to_string(counter_++)))
                    .string();
        std::filesystem::remove_all(path_);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    const std::string& path() const { return path_; }

private:
    std::string path_;
    static inline int counter_ = 0;
};

}  // namespace

// ---------------------------------------------------------------------------
// Parsing
// ---------------------------------------------------------------------------

TEST(HttpCacheParse, CacheControlDirectives) {
    CacheControl cc = parseCacheControl("public, Max-Age=600, must-revalidate, immutable");
    EXPECT_TRUE(cc.isPublic);
    EXPECT_TRUE(cc.mustRevalidate);
    EXPECT_TRUE(cc.immutable);
    EXPECT_EQ(cc.maxAge, 600);
    cc = parseCacheControl("no-store");
    EXPECT_TRUE(cc.noStore);
    EXPECT_EQ(cc.maxAge, -1);
    cc = parseCacheControl("private=\"set-cookie, x-a\", no-cache");
    EXPECT_TRUE(cc.isPrivate);
    EXPECT_TRUE(cc.noCache);
    EXPECT_EQ(parseCacheControl("max-age=abc").maxAge, 0);   // invalid: stale
}

TEST(HttpCacheParse, HttpDates) {
    // The three formats of RFC 9110 §5.6.7 name the same instant
    const int64_t t = 784111777;   // Sun, 06 Nov 1994 08:49:37 GMT
    EXPECT_EQ(parseHttpDate("Sun, 06 Nov 1994 08:49:37 GMT"), t);
    EXPECT_EQ(parseHttpDate("Sunday, 06-Nov-94 08:49:37 GMT"), t);
    EXPECT_EQ(parseHttpDate("Sun Nov  6 08:49:37 1994"), t);
    EXPECT_EQ(parseHttpDate("Thu, 01 Jan 2026 00:00:00 GMT"), kNow);
    EXPECT_EQ(parseHttpDate("0"), -1);
    EXPECT_EQ(parseHttpDate("-1"), -1);
    EXPECT_EQ(parseHttpDate("Sun, 32 Nov 1994 08:49:37 GMT"), -1);
}

// ---------------------------------------------------------------------------
// Freshness
// ---------------------------------------------------------------------------

TEST(HttpCacheFreshness, MaxAge) {
    StoredResponse r = response({{"Cache-Control", "max-age=60"}});
    EXPECT_EQ(freshnessLifetime(r), 60);
    EXPECT_TRUE(isFresh(r, kNow + 59));
    EXPECT_FALSE(isFresh(r, kNow + 60));
}

TEST(HttpCacheFreshness, AgeHeaderCounts) {
    StoredResponse r = response({{"Cache-Control", "max-age=60"}, {"Age", "50"}});
    EXPECT_EQ(currentAge(r, kNow + 5), 55);
    EXPECT_TRUE(isFresh(r, kNow + 9));
    EXPECT_FALSE(isFresh(r, kNow + 10));
}

TEST(HttpCacheFreshness, ExpiresAgainstDate) {
    StoredResponse r = response({{"Date", "Thu, 01 Jan 2026 00:00:00 GMT"},
                                 {"Expires", "Thu, 01 Jan 2026 01:00:00 GMT"}});
    EXPECT_EQ(freshnessLifetime(r), 3600);
    EXPECT_TRUE(isFresh(r, kNow + 3599));
    EXPECT_FALSE(isFresh(r, kNow + 3600));
    // max-age wins over Expires
    r.headers.emplace_back("Cache-Control", "max-age=10");
    EXPECT_EQ(freshnessLifetime(r), 10);
    // An Expires that is not a date has already expired
    StoredResponse invalid = response({{"Expires", "0"}});
    EXPECT_FALSE(isFresh(invalid, kNow));
}

TEST(HttpCacheFreshness, HeuristicFromLastModified) {
    // Modified 10 days before: fresh for a tenth of that, one day
    StoredResponse r = response({{"Date", "Thu, 01 Jan 2026 00:00:00 GMT"},
                                 {"Last-Modified", "Mon, 22 Dec 2025 00:00:00 GMT"}});
    EXPECT_EQ(freshnessLifetime(r), 86400);
    // ... at most a week
    StoredResponse old = response({{"Date", "Thu, 01 Jan 2026 00:00:00 GMT"},
                                   {"Last-Modified", "Mon, 01 Jan 2024 00:00:00 GMT"}});
    EXPECT_EQ(freshnessLifetime(old), 7 * 86400);
}

TEST(HttpCacheFreshness, NoCacheIsNeverFresh) {
    EXPECT_FALSE(isFresh(response({{"Cache-Control", "no-cache, max-age=600"}}), kNow));
    EXPECT_FALSE(isFresh(response({{"Pragma", "no-cache"}, {"Expires", "Thu, 01 Jan 2026 01:00:00 GMT"}}), kNow));
}

TEST(HttpCacheStorable, Rules) {
    EXPECT_TRUE(isStorable("GET", {}, 200, {{"Cache-Control", "max-age=60"}}));
    EXPECT_TRUE(isStorable("GET", {}, 200, {{"ETag", "\"a\""}}));
    EXPECT_FALSE(isStorable("POST", {}, 200, {{"Cache-Control", "max-age=60"}}));
    EXPECT_FALSE(isStorable("GET", {}, 200, {{"Cache-Control", "no-store, max-age=60"}}));
    EXPECT_FALSE(isStorable("GET", {{"Cache-Control", "no-store"}}, 200, {{"Cache-Control", "max-age=60"}}));
    EXPECT_FALSE(isStorable("GET", {}, 200, {}));   // nothing to gain
    EXPECT_FALSE(isStorable("GET", {}, 206, {{"Cache-Control", "max-age=60"}}));
    EXPECT_FALSE(isStorable("GET", {}, 500, {{"Cache-Control", "max-age=60"}}));
    EXPECT_FALSE(isStorable("GET", {}, 404, {{"ETag", "\"a\""}}));   // an error needs explicit freshness
    EXPECT_TRUE(isStorable("GET", {}, 404, {{"Cache-Control", "max-age=60"}}));
    EXPECT_FALSE(isStorable("GET", {}, 200, {{"Cache-Control", "max-age=60"}, {"Vary", "*"}}));
    EXPECT_FALSE(isStorable("GET", {}, 200, {{"Cache-Control", "max-age=60"}, {"Vary", "Cookie"}}));
    EXPECT_FALSE(isStorable("GET", {{"Authorization", "Basic x"}}, 200, {{"Cache-Control", "max-age=60"}}));
    EXPECT_TRUE(isStorable("GET", {{"Authorization", "Basic x"}}, 200, {{"Cache-Control", "public, max-age=60"}}));
}

// ---------------------------------------------------------------------------
// The store
// ---------------------------------------------------------------------------

TEST(HttpCacheStore, FreshHitWithoutRequest) {
    Store store(memoryOnly());
    store.store("https://a.test/x.css#frag", {}, response({{"Cache-Control", "max-age=60"}}, "p{}"));
    Store::Lookup hit = store.lookup("https://a.test/x.css", {}, kNow + 30);
    ASSERT_EQ(hit.result, Store::Result::Fresh);
    EXPECT_EQ(hit.response.body, "p{}");
    EXPECT_EQ(hit.response.status, 200);
    // The fragment is not part of the key
    EXPECT_EQ(store.lookup("https://a.test/x.css#other", {}, kNow + 30).result, Store::Result::Fresh);
    EXPECT_EQ(store.lookup("https://a.test/y.css", {}, kNow + 30).result, Store::Result::Miss);
}

// One site's page never finds what another site's stored, in memory or on disk
TEST(HttpCacheStore, PartsOfTheCacheAreSeparate) {
    TempDir dir;
    Store::Config config = memoryOnly();
    config.diskDir = dir.path();
    const std::string url = "https://a.test/me.js", own = "https://a.test https://a.test", evil = "https://evil.test https://evil.test";
    {
        Store store(config);
        store.store(cacheKey(own, url), {}, response({{"Cache-Control", "max-age=600"}}, "alice"));
        store.store(cacheKey(evil, url), {}, response({{"Cache-Control", "max-age=600"}}, "nobody"));
        EXPECT_EQ(store.lookup(cacheKey(own, url + "#x"), {}, kNow).response.body, "alice");
        EXPECT_EQ(store.lookup(cacheKey(evil, url), {}, kNow).response.body, "nobody");
        EXPECT_EQ(store.lookup(url, {}, kNow).result, Store::Result::Miss);
        store.invalidate(cacheKey(evil, url));
    }
    Store reopened(config);
    EXPECT_EQ(reopened.lookup(cacheKey(own, url), {}, kNow).response.body, "alice");
    EXPECT_EQ(reopened.lookup(cacheKey(evil, url), {}, kNow).result, Store::Result::Miss);
}

TEST(HttpCacheStore, NoStoreIsNotKeptAndDropsTheOldEntry) {
    Store store(memoryOnly());
    store.store("https://a.test/x", {}, response({{"Cache-Control", "max-age=60"}}));
    ASSERT_EQ(store.lookup("https://a.test/x", {}, kNow).result, Store::Result::Fresh);
    store.store("https://a.test/x", {}, response({{"Cache-Control", "no-store"}}));
    EXPECT_EQ(store.lookup("https://a.test/x", {}, kNow).result, Store::Result::Miss);
    EXPECT_EQ(store.memoryEntries(), 0u);
}

TEST(HttpCacheStore, StaleEntryIsRevalidatedAnd304Freshens) {
    Store store(memoryOnly());
    store.store("https://a.test/app.js", {},
                response({{"Cache-Control", "max-age=60"},
                          {"ETag", "\"v1\""},
                          {"Last-Modified", "Wed, 31 Dec 2025 00:00:00 GMT"},
                          {"Content-Type", "text/javascript"}},
                         "run()"));
    Store::Lookup stale = store.lookup("https://a.test/app.js", {}, kNow + 120);
    ASSERT_EQ(stale.result, Store::Result::Validate);
    EXPECT_EQ(headerValue(stale.conditionalHeaders, "If-None-Match"), "\"v1\"");
    EXPECT_EQ(headerValue(stale.conditionalHeaders, "If-Modified-Since"), "Wed, 31 Dec 2025 00:00:00 GMT");

    // 304: the stored body, the new headers, a fresh age
    StoredResponse full;
    ASSERT_TRUE(store.freshen("https://a.test/app.js", {}, {{"Cache-Control", "max-age=300"}, {"Content-Length", "0"}},
                              kNow + 120, kNow + 121, full));
    EXPECT_EQ(full.status, 200);
    EXPECT_EQ(full.body, "run()");
    EXPECT_EQ(headerValue(full.headers, "Cache-Control"), "max-age=300");
    EXPECT_EQ(headerValue(full.headers, "Content-Type"), "text/javascript");
    EXPECT_FALSE(hasHeader(full.headers, "Content-Length"));
    Store::Lookup again = store.lookup("https://a.test/app.js", {}, kNow + 200);
    EXPECT_EQ(again.result, Store::Result::Fresh);
    EXPECT_EQ(again.response.body, "run()");
}

TEST(HttpCacheStore, RevalidateRequestTurnsFreshIntoValidate) {
    Store store(memoryOnly());
    store.store("https://a.test/p", {}, response({{"Cache-Control", "max-age=600"}, {"ETag", "W/\"1\""}}));
    EXPECT_EQ(store.lookup("https://a.test/p", {}, kNow, true).result, Store::Result::Validate);
}

TEST(HttpCacheStore, StaleWithoutValidatorsIsAMiss) {
    Store store(memoryOnly());
    store.store("https://a.test/p", {}, response({{"Cache-Control", "max-age=10"}}));
    EXPECT_EQ(store.lookup("https://a.test/p", {}, kNow + 11).result, Store::Result::Miss);
}

TEST(HttpCacheStore, NoCacheResponseAlwaysValidates) {
    Store store(memoryOnly());
    store.store("https://a.test/p", {}, response({{"Cache-Control", "no-cache"}, {"ETag", "\"e\""}}));
    EXPECT_EQ(store.lookup("https://a.test/p", {}, kNow).result, Store::Result::Validate);
}

TEST(HttpCacheStore, StoredHeadersDropEncodingAndCookies) {
    Store store(memoryOnly());
    store.store("https://a.test/p", {},
                response({{"Cache-Control", "max-age=60"},
                          {"Content-Encoding", "gzip"},
                          {"Content-Length", "12"},
                          {"Set-Cookie", "id=1"},
                          {"Connection", "keep-alive"},
                          {"X-Kept", "yes"}}));
    Store::Lookup hit = store.lookup("https://a.test/p", {}, kNow);
    ASSERT_EQ(hit.result, Store::Result::Fresh);
    EXPECT_FALSE(hasHeader(hit.response.headers, "Content-Encoding"));
    EXPECT_FALSE(hasHeader(hit.response.headers, "Content-Length"));
    EXPECT_FALSE(hasHeader(hit.response.headers, "Set-Cookie"));
    EXPECT_FALSE(hasHeader(hit.response.headers, "Connection"));
    EXPECT_EQ(headerValue(hit.response.headers, "X-Kept"), "yes");
}

TEST(HttpCacheStore, VaryMatchesRequestHeaders) {
    Store store(memoryOnly());
    store.store("https://a.test/api", {{"Accept", "application/json"}},
                response({{"Cache-Control", "max-age=60"}, {"Vary", "Accept, Accept-Encoding"}}, "{}"));
    EXPECT_EQ(store.lookup("https://a.test/api", {{"accept", "application/json"}}, kNow).result,
              Store::Result::Fresh);
    EXPECT_EQ(store.lookup("https://a.test/api", {{"Accept", "text/html"}}, kNow).result, Store::Result::Miss);
    EXPECT_EQ(store.lookup("https://a.test/api", {}, kNow).result, Store::Result::Miss);
}

TEST(HttpCacheStore, InvalidateAfterUnsafeRequest) {
    Store store(memoryOnly());
    store.store("https://a.test/item", {}, response({{"Cache-Control", "max-age=60"}}));
    store.invalidate("https://a.test/item");
    EXPECT_EQ(store.lookup("https://a.test/item", {}, kNow).result, Store::Result::Miss);
}

// Whoever asks next, from any part of the cache: what the POST changed is out of date for all
TEST(HttpCacheStore, InvalidateInEveryPart) {
    TempDir dir;
    Store::Config config;
    config.diskDir = dir.path();
    const std::string url = "https://a.test/item?x=1";
    const std::vector<std::string> keys{url, cacheKey("https://a.test", url), cacheKey("https://b.test https://a.test", url)};
    const std::string other = cacheKey("https://a.test", "https://a.test/item");
    const auto fill = [&](Store& store) {
        for (const std::string& key : keys) store.store(key, {}, response({{"Cache-Control", "max-age=600"}}));
        store.store(other, {}, response({{"Cache-Control", "max-age=600"}}));
        ASSERT_EQ(store.diskEntries(), 4u);
    };
    const auto expectGone = [&](Store& store) {
        store.invalidateUrl(url + "#part");
        for (const std::string& key : keys) EXPECT_EQ(store.lookup(key, {}, kNow).result, Store::Result::Miss) << key;
        EXPECT_EQ(store.lookup(other, {}, kNow).result, Store::Result::Fresh);
        EXPECT_EQ(store.diskEntries(), 1u);
    };
    {
        Store store(config);
        fill(store);
        expectGone(store);
        fill(store);
    }
    Store reopened(config);   // on the disk only
    EXPECT_EQ(reopened.memoryEntries(), 0u);
    expectGone(reopened);
}

// An older browser's files are named by the key alone: they could not be found by their URL
TEST(HttpCacheDisk, FilesNamedAnotherWayAreRemoved) {
    TempDir dir;
    std::filesystem::create_directories(dir.path());
    const std::string old = dir.path() + "/0123456789abcdef.zc";
    std::ofstream(old) << "ZEPRA-HTTP-CACHE-1\n";
    Store::Config config;
    config.diskDir = dir.path();
    Store store(config);
    store.lookup("https://a.test/", {}, kNow);   // (the folder is read when it is first needed)
    EXPECT_EQ(store.diskEntries(), 0u);
    EXPECT_FALSE(std::filesystem::exists(old));
}

TEST(HttpCacheStore, MemoryLruEvictsTheLeastRecentlyUsed) {
    // Room for four entries of about 1 KB
    Store store(memoryOnly(4000));
    const std::string kb(800, 'x');
    for (const char* name : {"a", "b", "c", "d"})
        store.store(std::string("https://a.test/") + name, {}, response({{"Cache-Control", "max-age=60"}}, kb));
    EXPECT_EQ(store.memoryEntries(), 4u);
    // Use "a", then add "e": "b" is the least recently used
    ASSERT_EQ(store.lookup("https://a.test/a", {}, kNow).result, Store::Result::Fresh);
    store.store("https://a.test/e", {}, response({{"Cache-Control", "max-age=60"}}, kb));
    EXPECT_LE(store.memoryBytes(), 4000u);
    EXPECT_EQ(store.memoryEntries(), 4u);
    EXPECT_EQ(store.lookup("https://a.test/a", {}, kNow).result, Store::Result::Fresh);
    EXPECT_EQ(store.lookup("https://a.test/b", {}, kNow).result, Store::Result::Miss);
    EXPECT_EQ(store.lookup("https://a.test/e", {}, kNow).result, Store::Result::Fresh);
}

TEST(HttpCacheStore, EntriesLargerThanTheLimitAreNotStored) {
    Store::Config config = memoryOnly();
    config.maxEntryBytes = 100;
    Store store(config);
    store.store("https://a.test/big", {}, response({{"Cache-Control", "max-age=60"}}, std::string(101, 'x')));
    EXPECT_EQ(store.lookup("https://a.test/big", {}, kNow).result, Store::Result::Miss);
}

TEST(HttpCacheDisk, SurvivesARestart) {
    TempDir dir;
    Store::Config config;
    config.diskDir = dir.path();
    {
        Store store(config);
        StoredResponse r = response({{"Cache-Control", "max-age=600"}, {"ETag", "\"x\""}, {"Content-Type", "image/png"}},
                                    std::string("\x89PNG\0\n\r binary", 15));
        r.finalUrl = "https://a.test/i.png";
        store.store("https://a.test/i.png", {}, r);
        EXPECT_EQ(store.diskEntries(), 1u);
    }
    Store reopened(config);
    Store::Lookup hit = reopened.lookup("https://a.test/i.png", {}, kNow + 10);
    ASSERT_EQ(hit.result, Store::Result::Fresh);
    EXPECT_EQ(hit.response.body, std::string("\x89PNG\0\n\r binary", 15));
    EXPECT_EQ(headerValue(hit.response.headers, "Content-Type"), "image/png");
    EXPECT_EQ(hit.response.finalUrl, "https://a.test/i.png");
    // Read from disk once, then from memory
    EXPECT_EQ(reopened.memoryEntries(), 1u);
}

TEST(HttpCacheDisk, PrivateStaysInMemory) {
    TempDir dir;
    Store::Config config;
    config.diskDir = dir.path();
    Store store(config);
    store.store("https://a.test/me", {}, response({{"Cache-Control", "private, max-age=60"}}, "secret"));
    EXPECT_EQ(store.lookup("https://a.test/me", {}, kNow).result, Store::Result::Fresh);
    EXPECT_EQ(store.diskEntries(), 0u);
    Store reopened(config);
    EXPECT_EQ(reopened.lookup("https://a.test/me", {}, kNow).result, Store::Result::Miss);
}

TEST(HttpCacheDisk, ReleasedMemoryIsReadBackFromDisk) {
    TempDir dir;
    Store::Config config;
    config.diskDir = dir.path();
    Store store(config);
    const std::string body(5000, 'x');
    store.store("https://a.example/app.js", {}, response({{"Cache-Control", "max-age=600"}}, body));
    store.store("https://a.example/me", {}, response({{"Cache-Control", "private, max-age=600"}}, "mine"));
    ASSERT_EQ(store.memoryEntries(), 2u);

    EXPECT_GE(store.releaseMemoryCopies(), body.size());
    EXPECT_EQ(store.memoryEntries(), 1u);   // the private one has no other copy
    EXPECT_LT(store.memoryBytes(), body.size());
    EXPECT_EQ(store.lookup("https://a.example/me", {}, kNow).response.body, "mine");

    // Read back from its file, and released again
    for (int i = 0; i < 2; i++) {
        const auto hit = store.lookup("https://a.example/app.js", {}, kNow);
        EXPECT_EQ(hit.result, Store::Result::Fresh);
        EXPECT_EQ(hit.response.body, body);
        EXPECT_EQ(store.memoryEntries(), 2u);
        EXPECT_GE(store.releaseMemoryCopies(), body.size());
    }
}

TEST(HttpCacheDisk, ReleaseKeepsWhatTheDiskDoesNotHave) {
    Store memoryStore(memoryOnly());
    memoryStore.store("https://a.example/", {}, response({{"Cache-Control", "max-age=600"}}));
    EXPECT_EQ(memoryStore.releaseMemoryCopies(), 0u);
    EXPECT_EQ(memoryStore.memoryEntries(), 1u);

    // The file cannot be written: the directory's path is a file
    TempDir dir;
    { std::ofstream(dir.path()) << "x"; }
    Store::Config config;
    config.diskDir = dir.path();
    Store store(config);
    store.store("https://a.example/", {}, response({{"Cache-Control", "max-age=600"}}));
    EXPECT_EQ(store.releaseMemoryCopies(), 0u);
    EXPECT_EQ(store.lookup("https://a.example/", {}, kNow).result, Store::Result::Fresh);
}

TEST(HttpCacheDisk, BudgetEvictsOldFiles) {
    TempDir dir;
    Store::Config config;
    config.diskDir = dir.path();
    config.diskBytes = 5000;
    config.memoryBytes = 1;   // nothing fits in memory: every hit is a disk read
    Store store(config);
    const std::string body(1500, 'y');
    for (int i = 0; i < 6; i++)
        store.store("https://a.test/" + std::to_string(i), {}, response({{"Cache-Control", "max-age=60"}}, body));
    EXPECT_LE(store.diskBytes(), 5000u);
    EXPECT_LT(store.diskEntries(), 6u);
    EXPECT_EQ(store.lookup("https://a.test/5", {}, kNow).result, Store::Result::Fresh);
}

TEST(HttpCacheDisk, DamagedFileIsAMiss) {
    TempDir dir;
    Store::Config config;
    config.diskDir = dir.path();
    {
        Store store(config);
        store.store("https://a.test/x", {}, response({{"Cache-Control", "max-age=60"}}, "hello"));
    }
    for (const auto& entry : std::filesystem::directory_iterator(dir.path())) {
        std::ofstream(entry.path(), std::ios::binary | std::ios::trunc) << "ZEPRA-HTTP-CACHE-1\n99999:short";
    }
    Store reopened(config);
    EXPECT_EQ(reopened.lookup("https://a.test/x", {}, kNow).result, Store::Result::Miss);
    EXPECT_EQ(reopened.diskEntries(), 0u);
}

TEST(HttpCacheDisk, ClearRemovesEverything) {
    TempDir dir;
    Store::Config config;
    config.diskDir = dir.path();
    Store store(config);
    store.store("https://a.test/x", {}, response({{"Cache-Control", "max-age=60"}}));
    store.clear();
    EXPECT_EQ(store.lookup("https://a.test/x", {}, kNow).result, Store::Result::Miss);
    EXPECT_EQ(store.diskBytes(), 0u);
    EXPECT_TRUE(std::filesystem::is_empty(dir.path()));
}

TEST(HttpCacheBypass, PerTab) {
    EXPECT_FALSE(tabBypass(7));
    setTabBypass(7, true);
    EXPECT_TRUE(tabBypass(7));
    EXPECT_FALSE(tabBypass(8));
    setTabBypass(7, false);
    EXPECT_FALSE(tabBypass(7));
}

// ---------------------------------------------------------------------------
// Image texture cache
// ---------------------------------------------------------------------------

namespace {
ImageCacheEntry texture(uint32_t id, int w, int h) {
    ImageCacheEntry e;
    e.textureId = id;
    e.width = e.textureWidth = w;
    e.height = e.textureHeight = h;
    e.bytes = ImageTextureCache::textureBytes(w, h);
    return e;
}
}  // namespace

TEST(ImageTextureCache, EvictsLeastRecentlyUsedOverBudget) {
    // 100x100 RGBA = 40000 bytes; room for two
    ImageTextureCache cache(90000);
    cache.put("a", texture(1, 100, 100), 1);
    cache.put("b", texture(2, 100, 100), 1);
    cache.put("c", texture(3, 100, 100), 1);
    EXPECT_TRUE(cache.overBudget());
    cache.use("a", 1);   // "b" is now the oldest
    auto evicted = cache.evict([](uint32_t) { return false; }, false);
    ASSERT_EQ(evicted.size(), 1u);
    EXPECT_EQ(evicted[0].url, "b");
    ASSERT_EQ(evicted[0].textures.size(), 1u);
    EXPECT_EQ(evicted[0].textures[0], 2u);
    EXPECT_FALSE(cache.overBudget());
    EXPECT_NE(cache.peek("a"), nullptr);
    EXPECT_EQ(cache.peek("b"), nullptr);
}

TEST(ImageTextureCache, NeverEvictsWhatABoxShows) {
    ImageTextureCache cache(10);
    cache.put("a", texture(1, 10, 10), 1);
    cache.put("b", texture(2, 10, 10), 1);
    auto evicted = cache.evict([](uint32_t id) { return id == 1; }, false);
    ASSERT_EQ(evicted.size(), 1u);
    EXPECT_EQ(evicted[0].url, "b");
    EXPECT_NE(cache.peek("a"), nullptr);   // still over budget, but shown
}

TEST(ImageTextureCache, ClosedTabsImagesGo) {
    ImageTextureCache cache;
    cache.put("only-tab-1", texture(1, 10, 10), 1);
    cache.put("shared", texture(2, 10, 10), 1);
    cache.use("shared", 2);
    cache.put("unowned", texture(3, 10, 10), -1);
    cache.releaseTab(1);
    auto evicted = cache.evict([](uint32_t) { return false; }, true);
    ASSERT_EQ(evicted.size(), 1u);
    EXPECT_EQ(evicted[0].url, "only-tab-1");
    EXPECT_NE(cache.peek("shared"), nullptr);
    EXPECT_NE(cache.peek("unowned"), nullptr);
}

TEST(ImageTextureCache, ReplacingReturnsTheTexturesNotKept) {
    ImageTextureCache cache;
    ImageCacheEntry gif = texture(1, 10, 10);
    gif.textures = {1, 2, 3};
    gif.animated = true;
    cache.put("x", gif, 1);
    auto dropped = cache.put("x", texture(1, 20, 20), 1);   // same first texture, updated in place
    EXPECT_EQ(dropped, (std::vector<uint32_t>{2, 3}));
    EXPECT_EQ(cache.bytes(), ImageTextureCache::textureBytes(20, 20));
    EXPECT_EQ(cache.size(), 1u);
}

TEST(ImageDownscale, TargetIsTwiceTheBox) {
    int w = 0, h = 0;
    EXPECT_TRUE(downscaleTarget(4000, 3000, 100, 0, w, h));
    EXPECT_EQ(w, 200);
    EXPECT_EQ(h, 150);
    // Both sides known: the side that needs more pixels decides (object-fit: cover)
    EXPECT_TRUE(downscaleTarget(1000, 200, 100, 30, w, h));
    EXPECT_EQ(w, 300);
    EXPECT_EQ(h, 60);
    EXPECT_FALSE(downscaleTarget(300, 300, 200, 200, w, h));   // not more than twice
    EXPECT_FALSE(downscaleTarget(4000, 3000, 0, 0, w, h));     // box size unknown
    EXPECT_EQ(w, 4000);
}

TEST(ImageDownscale, AveragesWithAlphaWeight) {
    // 2x2: opaque red, transparent (black), opaque blue, opaque blue -> 1x1
    const uint8_t src[16] = {255, 0, 0, 255, 0, 0, 0, 0, 0, 0, 255, 255, 0, 0, 255, 255};
    std::vector<uint8_t> out;
    downscaleRgba(src, 2, 2, 1, 1, out);
    ASSERT_EQ(out.size(), 4u);
    EXPECT_EQ(out[0], 85);    // red: one of three opaque pixels
    EXPECT_EQ(out[1], 0);
    EXPECT_EQ(out[2], 170);   // blue: two of three; the transparent pixel adds no black
    EXPECT_EQ(out[3], 191);   // alpha: average of 255, 0, 255, 255
}
