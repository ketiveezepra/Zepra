// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * cookie_store_hsts_test.cpp - what the browser keeps on disk for security:
 * the persistent cookie file (every attribute kept, session cookies dropped,
 * written atomically and readable by the user only) and the HSTS store
 * (RFC 6797 header parsing, subdomains, upgrades, persistence).
 */

#include <gtest/gtest.h>

#include "cookie_manager.hpp"
#include "hsts_store.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#ifndef _WIN32
#include <sys/stat.h>
#endif

using namespace Zepra::Networking;
namespace fs = std::filesystem;

namespace {

class TempDir : public ::testing::Test {
protected:
    void SetUp() override {
        dir_ = fs::temp_directory_path() /
               ("zepra-sec-" + std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()));
        fs::remove_all(dir_);
        fs::create_directories(dir_);
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }
    std::string path(const char* name) const { return (dir_ / name).string(); }
    fs::path dir_;
};

#ifndef _WIN32
unsigned fileMode(const std::string& p) {
    struct stat st {};
    if (::stat(p.c_str(), &st) != 0) return 0;
    return st.st_mode & 0777;
}
#endif

const Cookie* findCookie(const std::vector<Cookie>& cookies, const std::string& name) {
    for (const auto& c : cookies) {
        if (c.name == name) return &c;
    }
    return nullptr;
}

} // namespace

// ---------------------------------------------------------------------------
// Persistent cookies
// ---------------------------------------------------------------------------

using CookieFileTest = TempDir;

TEST_F(CookieFileTest, RoundTripKeepsAttributes) {
    const std::string file = path("cookies.txt");
    {
        CookieManager jar(std::make_unique<FileCookieStore>(file));
        ASSERT_TRUE(jar.setCookie("sid=abc; Max-Age=3600; Secure; HttpOnly; SameSite=Strict; Path=/app",
                                  "https://shop.example.com/app/login"));
        ASSERT_TRUE(jar.setCookie("pref=dark; Max-Age=3600; Domain=example.com; SameSite=None; Secure",
                                  "https://shop.example.com/"));
        ASSERT_TRUE(jar.setCookie("session=1", "https://shop.example.com/"));   // no expiry: not kept
        ASSERT_TRUE(jar.saveToDisk());
    }

    std::vector<Cookie> loaded = FileCookieStore(file).load();
    ASSERT_EQ(loaded.size(), 2u);
    const Cookie* sid = findCookie(loaded, "sid");
    ASSERT_NE(sid, nullptr);
    EXPECT_EQ(sid->value, "abc");
    EXPECT_EQ(sid->domain, "shop.example.com");
    EXPECT_TRUE(sid->hostOnly);
    EXPECT_EQ(sid->path, "/app");
    EXPECT_TRUE(sid->secure);
    EXPECT_TRUE(sid->httpOnly);
    EXPECT_EQ(sid->sameSite, SameSite::Strict);
    EXPECT_TRUE(sid->persistent);
    EXPECT_FALSE(sid->isExpired());

    const Cookie* pref = findCookie(loaded, "pref");
    ASSERT_NE(pref, nullptr);
    EXPECT_FALSE(pref->hostOnly);
    EXPECT_EQ(pref->sameSite, SameSite::None);
    EXPECT_EQ(findCookie(loaded, "session"), nullptr);

    // A new jar on the same file sends them again, by the same rules
    CookieManager again(std::make_unique<FileCookieStore>(file));
    std::string header = again.getCookiesForUrl("https://shop.example.com/app/x");
    EXPECT_NE(header.find("sid=abc"), std::string::npos);
    EXPECT_NE(header.find("pref=dark"), std::string::npos);
    // HttpOnly stays hidden from document.cookie after a restart
    CookieContext script;
    script.initiator = "https://shop.example.com/app/";
    script.script = true;
    EXPECT_EQ(again.getCookiesForUrl("https://shop.example.com/app/x", script).find("sid="), std::string::npos);
    // Secure stays https-only
    EXPECT_EQ(again.getCookiesForUrl("http://shop.example.com/app/x").find("sid="), std::string::npos);
}

#ifndef _WIN32
TEST_F(CookieFileTest, FileIsPrivateAndAtomic) {
    const std::string file = path("cookies.txt");
    {
        // An older file readable by everyone is replaced by a private one
        std::ofstream old(file);
        old << "# Zepra cookies v2\n";
    }
    ::chmod(file.c_str(), 0644);
    CookieManager jar(std::make_unique<FileCookieStore>(file));
    ASSERT_TRUE(jar.setCookie("a=1; Max-Age=600", "https://a.example.org/"));
    ASSERT_TRUE(jar.saveToDisk());
    EXPECT_EQ(fileMode(file), 0600u);
    EXPECT_FALSE(fs::exists(file + ".tmp"));
}
#endif

TEST_F(CookieFileTest, UnknownFormatAndExpiredAreIgnored) {
    const std::string file = path("cookies.txt");
    {
        std::ofstream old(file);
        old << "# Netscape HTTP Cookie File\nexample.com\tFALSE\t/\tFALSE\t9999999999\tx\ty\n";
    }
    EXPECT_TRUE(FileCookieStore(file).load().empty());

    {
        std::ofstream out(file, std::ios::trunc);
        out << "# Zepra cookies v2\n"
            << "old.example.com\tTRUE\t/\tFALSE\tFALSE\tlax\t1000\tgone\tv\n"
            << "new.example.com\tTRUE\t/\tFALSE\tFALSE\tlax\t99999999999\tkept\tv\n"
            << "broken line\n";
    }
    std::vector<Cookie> loaded = FileCookieStore(file).load();
    EXPECT_EQ(findCookie(loaded, "gone"), nullptr);
    EXPECT_NE(findCookie(loaded, "kept"), nullptr);
}

TEST_F(CookieFileTest, ChangeCountTracksEdits) {
    CookieManager jar;
    uint64_t start = jar.changeCount();
    ASSERT_TRUE(jar.setCookie("a=1", "https://a.example.org/"));
    uint64_t afterSet = jar.changeCount();
    EXPECT_GT(afterSet, start);
    EXPECT_FALSE(jar.setCookie("b=1; Domain=com", "https://a.example.org/"));   // refused: no change
    EXPECT_EQ(jar.changeCount(), afterSet);
    jar.deleteAllCookies();
    EXPECT_GT(jar.changeCount(), afterSet);
}

// ---------------------------------------------------------------------------
// HSTS
// ---------------------------------------------------------------------------

TEST(HstsStoreTest, HeaderParsing) {
    HstsStore store;
    const int64_t now = 1'000'000;
    store.noteHeader("Secure.Example", "max-age=31536000; includeSubDomains", now);
    EXPECT_TRUE(store.isKnownHost("secure.example", now));
    EXPECT_TRUE(store.isKnownHost("www.secure.example", now));
    EXPECT_TRUE(store.isKnownHost("a.b.secure.example", now));
    EXPECT_FALSE(store.isKnownHost("other.example", now));
    EXPECT_FALSE(store.isKnownHost("secure.example", now + 31536000 + 1));

    store.noteHeader("plain.example", "max-age=\"600\"", now);
    EXPECT_TRUE(store.isKnownHost("plain.example", now));
    EXPECT_FALSE(store.isKnownHost("www.plain.example", now));   // no includeSubDomains

    // Malformed headers change nothing
    store.noteHeader("bad1.example", "includeSubDomains", now);
    store.noteHeader("bad2.example", "max-age=abc", now);
    store.noteHeader("bad3.example", "max-age=10; max-age=20", now);
    EXPECT_FALSE(store.isKnownHost("bad1.example", now));
    EXPECT_FALSE(store.isKnownHost("bad2.example", now));
    EXPECT_FALSE(store.isKnownHost("bad3.example", now));

    // IP addresses never become HSTS hosts
    store.noteHeader("192.0.2.1", "max-age=600", now);
    EXPECT_FALSE(store.isKnownHost("192.0.2.1", now));

    // max-age=0 forgets the host
    store.noteHeader("plain.example", "max-age=0", now);
    EXPECT_FALSE(store.isKnownHost("plain.example", now));
}

TEST(HstsStoreTest, MaxAgeIsCapped) {
    HstsStore store;
    store.noteHeader("long.example", "max-age=999999999999999999999", 0);
    EXPECT_TRUE(store.isKnownHost("long.example", 365LL * 24 * 3600));
    EXPECT_FALSE(store.isKnownHost("long.example", 3LL * 365 * 24 * 3600));
}

TEST(HstsStoreTest, UpgradeUrl) {
    HstsStore store;
    const int64_t now = 5000;
    store.noteHeader("bank.example", "max-age=600", now);
    EXPECT_EQ(store.upgradeUrl("http://bank.example/login?x=1", now), "https://bank.example/login?x=1");
    EXPECT_EQ(store.upgradeUrl("HTTP://bank.example:80/", now), "https://bank.example/");
    EXPECT_EQ(store.upgradeUrl("http://bank.example:8080/", now), "https://bank.example:8080/");
    EXPECT_EQ(store.upgradeUrl("http://bank.example", now), "https://bank.example");
    EXPECT_EQ(store.upgradeUrl("http://other.example/", now), "http://other.example/");
    EXPECT_EQ(store.upgradeUrl("https://bank.example/", now), "https://bank.example/");
    EXPECT_EQ(store.upgradeUrl("http://[::1]/", now), "http://[::1]/");
}

class HstsFileTest : public TempDir {};

TEST_F(HstsFileTest, SaveAndLoad) {
    const std::string file = path("hsts.txt");
    const int64_t now = hstsNow();
    HstsStore store;
    store.noteHeader("keep.example", "max-age=3600; includeSubDomains", now);
    store.noteHeader("short.example", "max-age=3600", now);
    uint64_t changes = store.changeCount();
    EXPECT_GE(changes, 2u);
    ASSERT_TRUE(store.save(file));
#ifndef _WIN32
    EXPECT_EQ(fileMode(file), 0600u);
#endif
    EXPECT_FALSE(fs::exists(file + ".tmp"));

    HstsStore loaded;
    ASSERT_TRUE(loaded.load(file));
    EXPECT_EQ(loaded.size(), 2u);
    EXPECT_TRUE(loaded.isKnownHost("sub.keep.example", now));
    EXPECT_TRUE(loaded.isKnownHost("short.example", now));
    EXPECT_FALSE(loaded.isKnownHost("sub.short.example", now));

    // Expired and malformed lines are skipped
    {
        std::ofstream out(file, std::ios::trunc);
        out << "# Zepra HSTS hosts\nold.example 10 0\n10.0.0.1 99999999999 0\nnonsense\nok.example "
            << (now + 100) << " 0\n";
    }
    HstsStore filtered;
    ASSERT_TRUE(filtered.load(file));
    EXPECT_EQ(filtered.size(), 1u);
    EXPECT_TRUE(filtered.isKnownHost("ok.example", now));
}
