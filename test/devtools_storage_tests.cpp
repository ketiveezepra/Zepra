// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * devtools_storage_tests.cpp - The DevTools Storage tab's rows: storage
 * items in insertion order, which cookies a host is sent, expiry text and
 * the filter.
 */

#include <gtest/gtest.h>

#include "devtools/storage_view.hpp"
#include "networking/cookie_manager.hpp"
#include "scripting/web_storage.hpp"

using namespace ZepraBrowser::DevTools;
using Zepra::Networking::Cookie;
using Zepra::Networking::SameSite;
using Zepra::WebCore::StorageArea;

namespace {

Cookie cookie(const std::string& name, const std::string& domain, const std::string& path = "/") {
    Cookie c;
    c.name = name;
    c.value = name + "-value";
    c.domain = domain;
    c.path = path;
    return c;
}

} // namespace

TEST(DevToolsStorage, AreaItemsInInsertionOrder) {
    StorageArea area;
    area.setItem("theme", "dark");
    area.setItem("cart", "[1,2]");
    area.setItem("theme", "light");   // an update keeps its place
    auto rows = areaEntries(&area);
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_EQ(rows[0].name, "theme");
    EXPECT_EQ(rows[0].value, "light");
    EXPECT_EQ(rows[1].name, "cart");
    EXPECT_EQ(rows[1].value, "[1,2]");
    EXPECT_TRUE(areaEntries(nullptr).empty());
}

TEST(DevToolsStorage, HostOfOrigin) {
    EXPECT_EQ(hostOfOrigin("https://en.wikipedia.org"), "en.wikipedia.org");
    EXPECT_EQ(hostOfOrigin("http://localhost:8080"), "localhost");
    EXPECT_EQ(hostOfOrigin("https://[::1]:8443"), "[::1]");
    EXPECT_EQ(hostOfOrigin("file://"), "");
    EXPECT_EQ(hostOfOrigin(""), "");
}

TEST(DevToolsStorage, CookieDomainMatch) {
    EXPECT_TRUE(cookieDomainMatches("en.wikipedia.org", "en.wikipedia.org"));
    EXPECT_TRUE(cookieDomainMatches(".wikipedia.org", "en.wikipedia.org"));
    EXPECT_TRUE(cookieDomainMatches("wikipedia.org", "en.wikipedia.org"));
    EXPECT_TRUE(cookieDomainMatches("Example.COM", "www.example.com"));
    EXPECT_FALSE(cookieDomainMatches("wikipedia.org", "notwikipedia.org"));
    EXPECT_FALSE(cookieDomainMatches("en.wikipedia.org", "wikipedia.org"));
    EXPECT_FALSE(cookieDomainMatches("", "a.com"));
    EXPECT_FALSE(cookieDomainMatches(".", "a.com"));
}

TEST(DevToolsStorage, CookiesTheHostIsSentSortedByName) {
    std::vector<Cookie> all{cookie("zeta", ".example.com"), cookie("alpha", "www.example.com", "/app"),
                            cookie("other", "example.org"), cookie("alpha", "www.example.com")};
    all[0].secure = true;
    all[0].httpOnly = true;
    all[0].sameSite = SameSite::Strict;
    auto rows = cookieEntries(all, "www.example.com");
    ASSERT_EQ(rows.size(), 3u);
    EXPECT_EQ(rows[0].name, "alpha");
    EXPECT_EQ(rows[0].path, "/");
    EXPECT_EQ(rows[1].name, "alpha");
    EXPECT_EQ(rows[1].path, "/app");
    EXPECT_EQ(rows[2].name, "zeta");
    EXPECT_EQ(rows[2].value, "zeta-value");
    EXPECT_EQ(rows[2].domain, ".example.com");
    EXPECT_TRUE(rows[2].secure);
    EXPECT_TRUE(rows[2].httpOnly);
    EXPECT_EQ(rows[2].sameSite, "Strict");
    EXPECT_EQ(rows[0].sameSite, "Lax");
}

TEST(DevToolsStorage, CookieExpiry) {
    Cookie c = cookie("a", "a.com");
    EXPECT_EQ(formatCookieExpiry(c), "Session");
    c.persistent = true;
    c.expires = std::chrono::system_clock::from_time_t(1798797600);   // 2027-01-01 10:00:00 UTC
    EXPECT_EQ(formatCookieExpiry(c), "2027-01-01 10:00:00 UTC");
}

TEST(DevToolsStorage, FilterOnNameOrValueIgnoringCase) {
    StorageEntry e;
    e.name = "SessionToken";
    e.value = "abc123";
    EXPECT_TRUE(storageEntryMatches(e, ""));
    EXPECT_TRUE(storageEntryMatches(e, "token"));
    EXPECT_TRUE(storageEntryMatches(e, "ABC"));
    EXPECT_FALSE(storageEntryMatches(e, "xyz"));
}
