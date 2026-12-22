// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * cookie_policy_tests.cpp - RFC 6265bis: what a response or a script may set
 * and which cookies a request or document.cookie gets, plus the hosts and
 * sites those rules compare.
 */

#include <gtest/gtest.h>

#include "cookie_manager.hpp"
#include "site.hpp"

#include <string>
#include <vector>

using namespace Zepra::Networking;

namespace {

CookieContext script(const std::string& page) {
    CookieContext c;
    c.initiator = page;
    c.script = true;
    return c;
}

CookieContext subresource(const std::string& page) {
    CookieContext c;
    c.initiator = page;
    return c;
}

CookieContext navigation(const std::string& from, bool safeMethod = true) {
    CookieContext c;
    c.initiator = from;
    c.topLevelNavigation = true;
    c.safeMethod = safeMethod;
    return c;
}

/// The Cookie header for `readUrl` after `setUrl` answered with `header`
std::string roundTrip(const std::string& header, const std::string& setUrl, const std::string& readUrl) {
    CookieManager jar;
    jar.setCookie(header, setUrl);
    return jar.getCookiesForUrl(readUrl);
}

}  // namespace

// --- Sites ------------------------------------------------------------------

TEST(Site, HostOfUrl) {
    EXPECT_EQ(hostOfUrl("https://User:pw@WWW.Example.com:8443/a?b#c"), "www.example.com");
    EXPECT_EQ(hostOfUrl("https://example.com?x=@evil.test/"), "example.com");
    EXPECT_EQ(hostOfUrl("https://example.com./"), "example.com");
    EXPECT_EQ(hostOfUrl("http://[::1]:80/"), "[::1]");
    EXPECT_EQ(hostOfUrl("data:text/html,x"), "");
    EXPECT_EQ(hostOfUrl("file:///etc/hosts"), "");
}

TEST(Site, RegistrableDomain) {
    EXPECT_EQ(registrableDomain("a.b.example.com"), "example.com");
    EXPECT_EQ(registrableDomain("www.example.co.uk"), "example.co.uk");
    EXPECT_EQ(registrableDomain("shop.example.co.in"), "example.co.in");
    EXPECT_EQ(registrableDomain("me.github.io"), "me.github.io");
    EXPECT_EQ(registrableDomain("www.me.github.io"), "me.github.io");
    EXPECT_EQ(registrableDomain("co.uk"), "co.uk");
    EXPECT_EQ(registrableDomain("127.0.0.1"), "127.0.0.1");
    EXPECT_EQ(registrableDomain("localhost"), "localhost");
}

TEST(Site, SameSite) {
    EXPECT_TRUE(isSameSite("https://a.example.com/", "https://example.com:8443/x"));
    EXPECT_TRUE(isSameSite("https://example.com/", "wss://live.example.com/"));
    EXPECT_FALSE(isSameSite("http://example.com/", "https://example.com/"));
    EXPECT_FALSE(isSameSite("https://a.co.uk/", "https://b.co.uk/"));
    EXPECT_FALSE(isSameSite("https://a.github.io/", "https://b.github.io/"));
    EXPECT_FALSE(isSameSite("http://127.0.0.1/", "http://10.0.0.1/"));
    EXPECT_FALSE(isSameSite("data:text/html,x", "data:text/html,x"));
    EXPECT_FALSE(isSameSite("file:///a", "file:///a"));
}

// --- Domain and path --------------------------------------------------------

TEST(CookiePolicy, NoDomainMeansThisHostOnly) {
    EXPECT_EQ(roundTrip("a=1", "https://example.com/", "https://example.com/"), "a=1");
    EXPECT_EQ(roundTrip("a=1", "https://example.com/", "https://www.example.com/"), "");
}

TEST(CookiePolicy, DomainCoversSubdomains) {
    for (const char* header : {"a=1; Domain=example.com", "a=1; Domain=.example.com", "a=1; domain=EXAMPLE.com"}) {
        EXPECT_EQ(roundTrip(header, "https://www.example.com/", "https://example.com/"), "a=1") << header;
        EXPECT_EQ(roundTrip(header, "https://www.example.com/", "https://shop.example.com/"), "a=1") << header;
        EXPECT_EQ(roundTrip(header, "https://www.example.com/", "https://notexample.com/"), "") << header;
    }
}

TEST(CookiePolicy, ForeignDomainIsRefused) {
    CookieManager jar;
    EXPECT_FALSE(jar.setCookie("a=1; Domain=bank.test", "https://evil.test/"));
    EXPECT_FALSE(jar.setCookie("a=1; Domain=www.example.com", "https://example.com/"));   // a subdomain
    EXPECT_FALSE(jar.setCookie("a=1; Domain=other.example.com", "https://www.example.com/"));
    EXPECT_FALSE(jar.setCookie("a=1; Domain=0.0.1", "http://127.0.0.1/"));
    EXPECT_EQ(jar.count(), 0u);
}

TEST(CookiePolicy, PublicSuffixIsRefused) {
    CookieManager jar;
    EXPECT_FALSE(jar.setCookie("a=1; Domain=com", "https://example.com/"));
    EXPECT_FALSE(jar.setCookie("a=1; Domain=co.uk", "https://example.co.uk/"));
    EXPECT_FALSE(jar.setCookie("a=1; Domain=co.in", "https://example.co.in/"));
    EXPECT_FALSE(jar.setCookie("a=1; Domain=github.io", "https://me.github.io/"));
    EXPECT_EQ(jar.count(), 0u);
    // The suffix's own site may set it, for itself alone
    EXPECT_TRUE(jar.setCookie("a=1; Domain=github.io", "https://github.io/"));
    EXPECT_EQ(jar.getCookiesForUrl("https://github.io/"), "a=1");
    EXPECT_EQ(jar.getCookiesForUrl("https://me.github.io/"), "");
}

TEST(CookiePolicy, Paths) {
    EXPECT_EQ(roundTrip("a=1", "https://example.com/dir/page?x=/b/c", "https://example.com/dir"), "a=1");
    EXPECT_EQ(roundTrip("a=1", "https://example.com/dir/page", "https://example.com/dir/other?q"), "a=1");
    EXPECT_EQ(roundTrip("a=1", "https://example.com/dir/page", "https://example.com/directory"), "");
    EXPECT_EQ(roundTrip("a=1; Path=/x", "https://example.com/", "https://example.com/x?q=1"), "a=1");
    EXPECT_EQ(roundTrip("a=1; Path=x", "https://example.com/", "https://example.com/y"), "a=1");
}

TEST(CookiePolicy, LongerPathsFirstThenOlder) {
    CookieManager jar;
    jar.setCookie("b=1; Path=/", "https://example.com/");
    jar.setCookie("a=2; Path=/", "https://example.com/");
    jar.setCookie("c=3; Path=/deep", "https://example.com/");
    jar.setCookie("b=4; Path=/", "https://example.com/");   // keeps its place
    EXPECT_EQ(jar.getCookiesForUrl("https://example.com/deep/x"), "c=3; b=4; a=2");
}

// --- Expiry and malformed cookies -------------------------------------------

TEST(CookiePolicy, ExpiryDeletes) {
    for (const char* gone : {"a=; Max-Age=0", "a=; Max-Age=-5", "a=; Expires=Thu, 01 Jan 1970 00:00:00 GMT",
                             "a=; Max-Age=0; Expires=Fri, 01 Jan 2100 00:00:00 GMT"}) {
        CookieManager jar;
        jar.setCookie("a=1", "https://example.com/");
        jar.setCookie(gone, "https://example.com/");
        EXPECT_EQ(jar.count(), 0u) << gone;
    }
    EXPECT_EQ(roundTrip("a=1; Max-Age=99999999999999999999", "https://example.com/", "https://example.com/"), "a=1");
    EXPECT_EQ(roundTrip("a=1; Max-Age=soon", "https://example.com/", "https://example.com/"), "a=1");
    EXPECT_EQ(roundTrip("a=1; Expires=Thu, 01 Jan 1970 00:00:00 GMT; Max-Age=60", "https://example.com/",
                        "https://example.com/"), "a=1");
}

TEST(CookiePolicy, Malformed) {
    CookieManager jar;
    EXPECT_FALSE(jar.setCookie("", "https://example.com/"));
    EXPECT_FALSE(jar.setCookie("=; Path=/", "https://example.com/"));
    EXPECT_FALSE(jar.setCookie(std::string("a=1\nX: y"), "https://example.com/"));
    EXPECT_FALSE(jar.setCookie("a=" + std::string(5000, 'x'), "https://example.com/"));
    EXPECT_FALSE(jar.setCookie("a=1", "file:///tmp/x.html"));
    EXPECT_TRUE(jar.setCookie("bare", "https://example.com/"));
    EXPECT_EQ(jar.getCookiesForUrl("https://example.com/"), "bare");
}

// --- Secure -----------------------------------------------------------------

TEST(CookiePolicy, SecureOnlyOverHttps) {
    EXPECT_EQ(roundTrip("a=1; Secure", "https://example.com/", "https://example.com/"), "a=1");
    EXPECT_EQ(roundTrip("a=1; Secure", "https://example.com/", "http://example.com/"), "");
    EXPECT_EQ(roundTrip("a=1; Secure", "http://example.com/", "https://example.com/"), "");
}

TEST(CookiePolicy, PlainHttpCannotReplaceASecureCookie) {
    CookieManager jar;
    jar.setCookie("sid=good; Secure; Domain=example.com", "https://example.com/");
    EXPECT_FALSE(jar.setCookie("sid=evil", "http://example.com/"));
    EXPECT_FALSE(jar.setCookie("sid=evil", "http://www.example.com/"));
    EXPECT_FALSE(jar.setCookie("sid=evil; Domain=example.com; Path=/login", "http://www.example.com/"));
    EXPECT_TRUE(jar.setCookie("other=1", "http://example.com/"));
    EXPECT_EQ(jar.getCookiesForUrl("https://example.com/login"), "sid=good; other=1");
    EXPECT_TRUE(jar.setCookie("sid=new; Secure; Domain=example.com", "https://example.com/"));
}

TEST(CookiePolicy, NamePrefixes) {
    const std::string url = "https://www.example.com/dir/";
    CookieManager jar;
    EXPECT_TRUE(jar.setCookie("__Secure-a=1; Secure; Domain=example.com", url));
    EXPECT_TRUE(jar.setCookie("__Host-a=1; Secure; Path=/", url));
    for (const char* bad : {"__Secure-b=1", "__secure-b=1", "__Host-b=1; Path=/", "__Host-b=1; Secure",
                            "__Host-b=1; Secure; Path=/dir", "__Host-b=1; Secure; Path=/; Domain=example.com",
                            "__HOST-b=1; Secure; Path=/; Domain=www.example.com", "=__Host-b=1; Secure; Path=/"}) {
        EXPECT_FALSE(jar.setCookie(bad, url)) << bad;
    }
    EXPECT_FALSE(jar.setCookie("__Secure-b=1; Secure", "http://www.example.com/"));
    EXPECT_EQ(jar.count(), 2u);
}

// --- HttpOnly ---------------------------------------------------------------

TEST(CookiePolicy, ScriptsNeitherSeeNorTouchHttpOnly) {
    const std::string page = "https://example.com/";
    CookieManager jar;
    jar.setCookie("sid=secret; HttpOnly", page);
    jar.setCookie("theme=dark", page);
    EXPECT_EQ(jar.getCookiesForUrl(page, script(page)), "theme=dark");
    EXPECT_FALSE(jar.setCookie("sid=evil", page, script(page)));
    EXPECT_FALSE(jar.setCookie("sid=; Max-Age=0", page, script(page)));
    EXPECT_FALSE(jar.setCookie("new=1; HttpOnly", page, script(page)));
    EXPECT_TRUE(jar.setCookie("theme=light", page, script(page)));
    EXPECT_EQ(jar.getCookiesForUrl(page), "sid=secret; theme=light");
    EXPECT_TRUE(jar.setCookie("sid=rotated; HttpOnly", page));   // the server may
}

// --- SameSite ---------------------------------------------------------------

TEST(CookiePolicy, SameSiteOnRequests) {
    const std::string site = "https://example.com/", other = "https://other.test/";
    CookieManager jar;
    jar.setCookie("default=1", site);
    jar.setCookie("lax=1; SameSite=Lax", site);
    jar.setCookie("odd=1; SameSite=Whatever", site);   // counts as Lax
    jar.setCookie("strict=1; SameSite=Strict", site);
    jar.setCookie("none=1; SameSite=None; Secure", site);
    const std::string all = "default=1; lax=1; odd=1; strict=1; none=1";

    EXPECT_EQ(jar.getCookiesForUrl(site), all);                                             // typed address
    EXPECT_EQ(jar.getCookiesForUrl(site, subresource("https://www.example.com/")), all);
    EXPECT_EQ(jar.getCookiesForUrl(site, subresource(other)), "none=1");
    EXPECT_EQ(jar.getCookiesForUrl(site, navigation("https://www.example.com/", false)), all);
    EXPECT_EQ(jar.getCookiesForUrl(site, navigation(other)), "default=1; lax=1; odd=1; none=1");
    EXPECT_EQ(jar.getCookiesForUrl(site, navigation(other, false)), "none=1");              // cross-site POST
    EXPECT_EQ(jar.getCookiesForUrl(site, subresource("data:text/html,x")), "none=1");
    EXPECT_EQ(jar.getCookiesForUrl(site, subresource("http://example.com/")), "none=1");    // another scheme
}

TEST(CookiePolicy, SameSiteWhenSet) {
    const std::string site = "https://example.com/", other = "https://other.test/";
    CookieManager jar;
    EXPECT_FALSE(jar.setCookie("a=1", site, subresource(other)));
    EXPECT_FALSE(jar.setCookie("a=1; SameSite=Strict", site, subresource(other)));
    EXPECT_TRUE(jar.setCookie("b=1; SameSite=None; Secure", site, subresource(other)));
    EXPECT_FALSE(jar.setCookie("c=1; SameSite=None", site));   // None needs Secure
    EXPECT_TRUE(jar.setCookie("d=1; SameSite=Strict", site, navigation(other)));
}

// --- The jar ----------------------------------------------------------------

TEST(CookiePolicy, AFullJarDropsInsecureCookiesFirst) {
    CookieManager jar;
    jar.setCookie("sid=1; Secure", "https://example.com/");
    for (int i = 0; i < 80; ++i) jar.setCookie("x" + std::to_string(i) + "=1", "https://example.com/");
    EXPECT_EQ(jar.getCookiesForDomain("example.com").size(), 50u);
    EXPECT_EQ(jar.getCookiesForUrl("https://example.com/").substr(0, 5), "sid=1");
}
