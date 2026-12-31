// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * security_policy_test.cpp - the browser's web security rules
 * (source/integration/security_policy.cpp): URL resolution, origins, the
 * scheme gate, mixed content, forbidden headers, CORS, Referer/Origin, the
 * address bar's input fixup and display form, and the error pages.
 */

#include <gtest/gtest.h>

#include "security_policy.hpp"

#include <string>

using namespace ZepraBrowser::Security;

namespace {

const std::string kPage = "https://example.com/docs/guide/page.html?x=1#top";

bool hasHeader(const HeaderList& headers, const std::string& name, std::string* value = nullptr) {
    for (const auto& [n, v] : headers) {
        if (n == name) {
            if (value) *value = v;
            return true;
        }
    }
    return false;
}

} // namespace

// ---------------------------------------------------------------------------
// resolveUrl
// ---------------------------------------------------------------------------

TEST(SecurityResolveUrl, RelativeForms) {
    EXPECT_EQ(resolveUrl(kPage, "about.html"), "https://example.com/docs/guide/about.html");
    EXPECT_EQ(resolveUrl(kPage, "../x"), "https://example.com/docs/x");
    EXPECT_EQ(resolveUrl(kPage, "../../../../x"), "https://example.com/x");
    EXPECT_EQ(resolveUrl(kPage, "./a/./b/../c"), "https://example.com/docs/guide/a/c");
    EXPECT_EQ(resolveUrl(kPage, "?q=2"), "https://example.com/docs/guide/page.html?q=2");
    EXPECT_EQ(resolveUrl(kPage, "#f"), "https://example.com/docs/guide/page.html?x=1#f");
    EXPECT_EQ(resolveUrl(kPage, ""), "https://example.com/docs/guide/page.html?x=1");
    EXPECT_EQ(resolveUrl(kPage, "/root"), "https://example.com/root");
}

TEST(SecurityResolveUrl, ProtocolRelativeAndAbsolute) {
    EXPECT_EQ(resolveUrl(kPage, "//cdn.example.net/x.js"), "https://cdn.example.net/x.js");
    EXPECT_EQ(resolveUrl("http://a.test/", "//cdn.test"), "http://cdn.test/");
    EXPECT_EQ(resolveUrl(kPage, "https://other.test/a/../b"), "https://other.test/b");
    // A URL in the query is not a scheme of the href
    EXPECT_EQ(resolveUrl(kPage, "/out?u=https://x.test/"), "https://example.com/out?u=https://x.test/");
    EXPECT_EQ(resolveUrl(kPage, "a:b/c"), "a:b/c");
    // A colon after a slash is a path, not a scheme
    EXPECT_EQ(resolveUrl(kPage, "dir/a:b"), "https://example.com/docs/guide/dir/a:b");
}

TEST(SecurityResolveUrl, SpecialSchemesAndWhitespace) {
    EXPECT_EQ(resolveUrl(kPage, "javascript:alert(1)"), "javascript:alert(1)");
    EXPECT_EQ(resolveUrl(kPage, "mailto:a@b.test"), "mailto:a@b.test");
    EXPECT_EQ(resolveUrl(kPage, "  java\tscript:void(0) "), "javascript:void(0)");
    EXPECT_EQ(resolveUrl(kPage, "a\nb.html"), "https://example.com/docs/guide/ab.html");
    EXPECT_EQ(resolveUrl("http://h.test/a/", "\\x\\y"), "http://h.test/x/y");
}

TEST(SecurityResolveUrl, BaseThatCannotBeABase) {
    EXPECT_EQ(resolveUrl("about:blank", "x.html"), "");
    EXPECT_EQ(resolveUrl("data:text/html,hi", "x.html"), "");
    EXPECT_EQ(resolveUrl("about:blank", "#f"), "about:blank#f");
    EXPECT_EQ(resolveUrl("about:blank", "https://a.test/"), "https://a.test/");
}

TEST(SecurityResolveUrl, BaseHref) {
    // A <base href> is resolved against the page, then links against it
    std::string base = resolveUrl("https://site.test/a/b.html", "https://static.site.test/root/");
    EXPECT_EQ(resolveUrl(base, "img/x.png"), "https://static.site.test/root/img/x.png");
    EXPECT_EQ(resolveUrl(resolveUrl("https://site.test/a/b.html", "/v2/"), "c"), "https://site.test/v2/c");
}

TEST(SecurityUrl, Fragments) {
    EXPECT_EQ(withoutFragment("https://a.test/p#x"), "https://a.test/p");
    EXPECT_EQ(fragmentOf("https://a.test/p#sec%202"), "sec 2");
    EXPECT_EQ(fragmentOf("https://a.test/p"), "");
    EXPECT_EQ(fragmentOf("https://a.test/p#%zz"), "%zz");
}

// ---------------------------------------------------------------------------
// Origins and the scheme gate
// ---------------------------------------------------------------------------

TEST(SecurityOrigin, Serialize) {
    EXPECT_EQ(originOf("https://Example.COM/x").serialize(), "https://example.com");
    EXPECT_EQ(originOf("http://h.test:8080/").serialize(), "http://h.test:8080");
    EXPECT_EQ(originOf("http://h.test:80/").serialize(), "http://h.test");
    EXPECT_EQ(originOf("file:///etc/passwd").serialize(), "null");
    EXPECT_EQ(originOf("data:text/html,x").serialize(), "null");
}

TEST(SecurityOrigin, SameOrigin) {
    EXPECT_TRUE(sameOrigin("https://a.test/x", "https://a.test:443/y?z"));
    EXPECT_FALSE(sameOrigin("https://a.test/", "http://a.test/"));
    EXPECT_FALSE(sameOrigin("https://a.test/", "https://b.a.test/"));
    EXPECT_FALSE(sameOrigin("https://a.test/", "https://a.test:8443/"));
    // Each local file is its own origin
    EXPECT_TRUE(sameOrigin("file:///home/u/a.html", "file:///home/u/a.html#x"));
    EXPECT_FALSE(sameOrigin("file:///home/u/a.html", "file:///home/u/b.html"));
    EXPECT_FALSE(sameOrigin("data:text/html,a", "https://a.test/"));
}

TEST(SecuritySchemeGate, PrivilegedSchemes) {
    EXPECT_TRUE(isPrivilegedScheme("file:///etc/passwd"));
    EXPECT_TRUE(isPrivilegedScheme("zepra://settings"));
    EXPECT_TRUE(isPrivilegedScheme("view-source:https://a.test/"));
    EXPECT_TRUE(isPrivilegedScheme("about:config"));
    EXPECT_TRUE(isPrivilegedScheme("FILE:///x"));
    EXPECT_FALSE(isPrivilegedScheme("about:blank"));
    EXPECT_FALSE(isPrivilegedScheme("https://a.test/"));
    EXPECT_FALSE(isPrivilegedScheme("data:,x"));
}

TEST(SecuritySchemeGate, WebPagesCannotReachLocalSchemes) {
    const std::string web = "https://evil.test/";
    EXPECT_FALSE(pageMayLoad(web, "file:///etc/passwd", RequestKind::Fetch));
    EXPECT_FALSE(pageMayLoad(web, "file:///etc/passwd", RequestKind::Image));
    EXPECT_FALSE(pageMayLoad(web, "file:///etc", RequestKind::Navigation));
    EXPECT_FALSE(pageMayLoad(web, "zepra://settings", RequestKind::Navigation));
    EXPECT_FALSE(pageMayLoad(web, "about:config", RequestKind::Navigation));
    EXPECT_FALSE(pageMayLoad(web, "javascript:alert(1)", RequestKind::Navigation));
    EXPECT_FALSE(pageMayLoad(web, "data:text/html,<script>x</script>", RequestKind::Navigation));
    EXPECT_TRUE(pageMayLoad(web, "data:image/png;base64,AAAA", RequestKind::Image));
    EXPECT_TRUE(pageMayLoad(web, "https://other.test/x.js", RequestKind::Script));
    EXPECT_TRUE(pageMayLoad(web, "about:blank", RequestKind::Navigation));
    EXPECT_TRUE(pageMayLoad(web, "mailto:a@b.test", RequestKind::Navigation));
    EXPECT_FALSE(pageMayLoad(web, "mailto:a@b.test", RequestKind::Fetch));
    EXPECT_FALSE(pageMayLoad(web, "ftp://x.test/", RequestKind::Fetch));
}

TEST(SecuritySchemeGate, LocalAndBrowserPages) {
    // The user (empty initiator) and the browser's own pages may load anything
    EXPECT_TRUE(pageMayLoad("", "file:///etc", RequestKind::Navigation));
    EXPECT_TRUE(pageMayLoad("zepra://start", "file:///usr/share/x.png", RequestKind::Image));
    // A local page shows local images but may not read local files with script
    EXPECT_TRUE(pageMayLoad("file:///home/u/a.html", "file:///home/u/b.png", RequestKind::Image));
    EXPECT_FALSE(pageMayLoad("file:///home/u/a.html", "file:///etc/passwd", RequestKind::Fetch));
    EXPECT_FALSE(pageMayLoad("file:///home/u/a.html", "file:///etc/passwd", RequestKind::Xhr));
    EXPECT_FALSE(pageMayLoad("file:///home/u/a.html", "zepra://settings", RequestKind::Navigation));
}

TEST(SecurityMixedContent, HttpsPageSubresources) {
    const std::string page = "https://bank.test/";
    EXPECT_EQ(mixedContentCheck(page, "http://cdn.test/a.js", RequestKind::Script), MixedContent::Block);
    EXPECT_EQ(mixedContentCheck(page, "http://cdn.test/a.css", RequestKind::Stylesheet), MixedContent::Block);
    EXPECT_EQ(mixedContentCheck(page, "http://api.test/", RequestKind::Fetch), MixedContent::Block);
    EXPECT_EQ(mixedContentCheck(page, "http://api.test/", RequestKind::Xhr), MixedContent::Block);
    EXPECT_EQ(mixedContentCheck(page, "ws://api.test/", RequestKind::Other), MixedContent::Block);
    EXPECT_EQ(mixedContentCheck(page, "http://cdn.test/a.png", RequestKind::Image), MixedContent::Upgrade);
    EXPECT_EQ(mixedContentCheck(page, "http://cdn.test/a.mp4", RequestKind::Media), MixedContent::Upgrade);
    EXPECT_EQ(mixedContentCheck(page, "https://cdn.test/a.js", RequestKind::Script), MixedContent::Allow);
    EXPECT_EQ(mixedContentCheck(page, "http://localhost:3000/a.js", RequestKind::Script), MixedContent::Allow);
    EXPECT_EQ(mixedContentCheck(page, "http://x.test/", RequestKind::Navigation), MixedContent::Allow);
    EXPECT_EQ(mixedContentCheck("http://plain.test/", "http://cdn.test/a.js", RequestKind::Script),
              MixedContent::Allow);
}

TEST(SecurityMixedContent, Upgrade) {
    EXPECT_EQ(upgradeToHttps("http://a.test/x?y"), "https://a.test/x?y");
    EXPECT_EQ(upgradeToHttps("http://a.test:80/x"), "https://a.test/x");
    EXPECT_EQ(upgradeToHttps("http://a.test:8080/x"), "https://a.test:8080/x");
    EXPECT_EQ(upgradeToHttps("https://a.test/"), "https://a.test/");
}

// ---------------------------------------------------------------------------
// Headers and CORS
// ---------------------------------------------------------------------------

TEST(SecurityHeaders, ForbiddenRequestHeaders) {
    for (const char* name : {"Cookie", "cookie", "Host", "Origin", "Referer", "Content-Length", "Connection",
                             "Proxy-Authorization", "Sec-Fetch-Site", "Transfer-Encoding", "X-HTTP-Method-Override"}) {
        EXPECT_TRUE(isForbiddenRequestHeader(name)) << name;
    }
    for (const char* name : {"Content-Type", "Accept", "X-Requested-With", "Authorization"}) {
        EXPECT_FALSE(isForbiddenRequestHeader(name)) << name;
    }
    HeaderList in{{"Cookie", "a=1"}, {"X-Token", "t"}, {"sec-ch-ua", "x"}, {"Accept", "*/*"}};
    HeaderList out = withoutForbiddenHeaders(in);
    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[0].first, "X-Token");
    EXPECT_EQ(out[1].first, "Accept");
}

TEST(SecurityCors, SimpleRequests) {
    EXPECT_TRUE(isSimpleCorsRequest("GET", {}));
    EXPECT_TRUE(isSimpleCorsRequest("post", {{"Content-Type", "application/x-www-form-urlencoded"}}));
    EXPECT_TRUE(isSimpleCorsRequest("POST", {{"Content-Type", "text/plain;charset=UTF-8"}}));
    EXPECT_FALSE(isSimpleCorsRequest("POST", {{"Content-Type", "application/json"}}));
    EXPECT_FALSE(isSimpleCorsRequest("PUT", {}));
    EXPECT_FALSE(isSimpleCorsRequest("GET", {{"X-Token", "t"}}));
}

TEST(SecurityCors, UnsafeHeaderValuesAreNotSimple) {
    EXPECT_TRUE(isSimpleCorsRequest("GET", {{"Accept", "text/html,*/*;q=0.8"}, {"Accept-Language", "en-GB, hi;q=0.5"}}));
    EXPECT_TRUE(isSimpleCorsRequest("POST", {{"Content-Type", "multipart/form-data; boundary=----Zepra1+x'y"}}));
    for (char c : std::string("\"():<>?@[\\]{}\x01\x7f\n")) {
        const std::string byte(1, c);
        EXPECT_FALSE(isSimpleCorsRequest("GET", {{"Accept", "a" + byte}})) << int(c);
        EXPECT_FALSE(isSimpleCorsRequest("POST", {{"Content-Type", "text/plain;" + byte}})) << int(c);
        EXPECT_FALSE(isSimpleCorsRequest("GET", {{"Accept-Language", "en" + byte}})) << int(c);
    }
    EXPECT_FALSE(isSimpleCorsRequest("GET", {{"Content-Language", "en/x"}}));
    const std::string longValue(121, 'x');
    EXPECT_FALSE(isSimpleCorsRequest("POST", {{"Content-Type", "text/plain;" + longValue}}));
    EXPECT_FALSE(isSimpleCorsRequest("GET", {{"Accept", "text/plain;" + longValue}}));
}

TEST(SecurityCors, AllowOrigin) {
    const std::string origin = "https://app.test";
    EXPECT_TRUE(corsAllows({{"Access-Control-Allow-Origin", "*"}}, origin, false));
    EXPECT_FALSE(corsAllows({{"Access-Control-Allow-Origin", "*"}}, origin, true));
    EXPECT_TRUE(corsAllows({{"access-control-allow-origin", "https://app.test"}}, origin, false));
    EXPECT_FALSE(corsAllows({{"Access-Control-Allow-Origin", "https://app.test"}}, origin, true));
    EXPECT_TRUE(corsAllows({{"Access-Control-Allow-Origin", "https://app.test"},
                            {"Access-Control-Allow-Credentials", "true"}},
                           origin, true));
    EXPECT_FALSE(corsAllows({{"Access-Control-Allow-Origin", "https://other.test"}}, origin, false));
    EXPECT_FALSE(corsAllows({}, origin, false));
    // Two headers are one with both values
    EXPECT_FALSE(corsAllows({{"Access-Control-Allow-Origin", origin}, {"Access-Control-Allow-Origin", "https://other.test"}},
                            origin, false));
    EXPECT_FALSE(corsAllows({{"Access-Control-Allow-Origin", "*"}, {"Access-Control-Allow-Origin", "*"}}, origin, false));
}

TEST(SecurityCors, Preflight) {
    const std::string origin = "https://app.test";
    HeaderList answer{{"Access-Control-Allow-Origin", origin},
                      {"Access-Control-Allow-Methods", "PUT, DELETE"},
                      {"Access-Control-Allow-Headers", "X-Token, Content-Type"}};
    EXPECT_TRUE(preflightAllows(answer, origin, false, "PUT", {{"X-Token", "t"}}));
    EXPECT_TRUE(preflightAllows(answer, origin, false, "delete", {{"content-type", "application/json"}}));
    EXPECT_FALSE(preflightAllows(answer, origin, false, "PATCH", {}));
    EXPECT_FALSE(preflightAllows(answer, origin, false, "PUT", {{"X-Other", "o"}}));
    EXPECT_FALSE(preflightAllows(answer, "https://evil.test", false, "PUT", {}));
}

TEST(SecurityCors, ResponseHeadersForScript) {
    HeaderList headers{{"Set-Cookie", "sid=1"}, {"set-cookie2", "x"},    {"Content-Type", "text/plain"},
                       {"X-Secret", "s"},       {"X-Public", "p"},       {"Access-Control-Expose-Headers", "X-Public"}};
    HeaderList same = responseHeadersForScript(headers, false);
    EXPECT_FALSE(hasHeader(same, "Set-Cookie"));
    EXPECT_FALSE(hasHeader(same, "set-cookie2"));
    EXPECT_TRUE(hasHeader(same, "X-Secret"));
    HeaderList cross = responseHeadersForScript(headers, true);
    EXPECT_FALSE(hasHeader(cross, "Set-Cookie"));
    EXPECT_FALSE(hasHeader(cross, "X-Secret"));
    EXPECT_TRUE(hasHeader(cross, "X-Public"));
    EXPECT_TRUE(hasHeader(cross, "Content-Type"));
}

TEST(SecurityReferrer, StrictOriginWhenCrossOrigin) {
    EXPECT_EQ(referrerFor("https://a.test/p?q=1#f", "https://a.test/other"), "https://a.test/p?q=1");
    EXPECT_EQ(referrerFor("https://a.test/p?q=1", "https://b.test/"), "https://a.test/");
    EXPECT_EQ(referrerFor("https://a.test/p", "http://b.test/"), "");
    EXPECT_EQ(referrerFor("http://a.test/p", "https://b.test/"), "http://a.test/");
    EXPECT_EQ(referrerFor("file:///home/u/a.html", "https://b.test/"), "");
    EXPECT_EQ(referrerFor("zepra://start", "https://b.test/"), "");
}

TEST(SecurityReferrer, UnderAPolicy) {
    const std::string page = "https://u:p@a.test/p?q=1#f", whole = "https://a.test/p?q=1", origin = "https://a.test/";
    const std::string same = "https://a.test/x", other = "https://b.test/", insecure = "http://b.test/";
    struct { const char* policy; std::string same, other, insecure; } const cases[] = {
        {"", whole, origin, ""}, {"no-such-policy", whole, origin, ""}, {"strict-origin-when-cross-origin", whole, origin, ""},
        {"no-referrer", "", "", ""}, {"unsafe-url", whole, whole, whole}, {"origin", origin, origin, origin},
        {"origin-when-cross-origin", whole, origin, origin}, {"same-origin", whole, "", ""},
        {"strict-origin", origin, origin, ""}, {"no-referrer-when-downgrade", whole, whole, ""},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.policy);
        EXPECT_EQ(referrerUnder(c.policy, page, same), c.same);
        EXPECT_EQ(referrerUnder(c.policy, page, other), c.other);
        EXPECT_EQ(referrerUnder(c.policy, page, insecure), c.insecure);
        EXPECT_EQ(referrerUnder(c.policy, "file:///home/u/a.html", other), "");
        EXPECT_EQ(referrerUnder(c.policy, "", other), "");
    }
}

TEST(SecurityReferrer, InitiatorHeaders) {
    HeaderList get;
    applyInitiatorHeaders(get, "GET", "https://a.test/p", "https://a.test/q", RequestKind::Navigation);
    std::string referer;
    EXPECT_TRUE(hasHeader(get, "Referer", &referer));
    EXPECT_EQ(referer, "https://a.test/p");
    EXPECT_FALSE(hasHeader(get, "Origin"));

    HeaderList post;
    std::string origin;
    applyInitiatorHeaders(post, "POST", "https://a.test/form", "https://b.test/submit", RequestKind::Navigation);
    EXPECT_TRUE(hasHeader(post, "Origin", &origin));
    EXPECT_EQ(origin, "https://a.test");

    HeaderList cors;
    applyInitiatorHeaders(cors, "GET", "https://a.test/", "https://api.test/x", RequestKind::Fetch);
    EXPECT_TRUE(hasHeader(cors, "Origin", &origin));
    EXPECT_EQ(origin, "https://a.test");

    HeaderList user;
    applyInitiatorHeaders(user, "POST", "", "https://a.test/", RequestKind::Navigation);
    EXPECT_TRUE(user.empty());

    HeaderList local;
    applyInitiatorHeaders(local, "POST", "file:///home/u/a.html", "https://b.test/", RequestKind::Navigation);
    EXPECT_TRUE(hasHeader(local, "Origin", &origin));
    EXPECT_EQ(origin, "null");
    EXPECT_FALSE(hasHeader(local, "Referer"));
}

// ---------------------------------------------------------------------------
// Address bar
// ---------------------------------------------------------------------------

TEST(SecurityAddressBar, FixupUserInput) {
    const std::string home = "/home/u";
    EXPECT_EQ(fixupUserInput("example.com", home), "https://example.com");
    EXPECT_EQ(fixupUserInput("example.com/a?b", home), "https://example.com/a?b");
    EXPECT_EQ(fixupUserInput("localhost:8080/x", home), "http://localhost:8080/x");
    EXPECT_EQ(fixupUserInput("localhost", home), "http://localhost");
    // A backslash ends the host, so what follows it cannot name another one
    EXPECT_EQ(fixupUserInput("http://bank.example\\@evil.example/x", home), "http://bank.example/@evil.example/x");
    EXPECT_EQ(fixupUserInput("bank.example\\@evil.example/x", home), "https://bank.example/@evil.example/x");
    EXPECT_EQ(fixupUserInput("https://bank.example/?a=\\b", home), "https://bank.example/?a=\\b");
    EXPECT_FALSE(hasUserinfo("http://bank.example\\@evil.example/x"));
    EXPECT_EQ(withoutUserinfo("http://bank.example\\@evil.example/x"), "http://bank.example\\@evil.example/x");
    EXPECT_EQ(fixupUserInput("192.168.1.1", home), "http://192.168.1.1");
    EXPECT_EQ(fixupUserInput("myhost:3000", home), "http://myhost:3000");
    EXPECT_EQ(fixupUserInput("https://a.test/a b", home), "https://a.test/a%20b");
    EXPECT_EQ(fixupUserInput("/etc/hosts", home), "file:///etc/hosts");
    EXPECT_EQ(fixupUserInput("~/notes.html", home), "file:///home/u/notes.html");
    // Searches
    EXPECT_EQ(fixupUserInput("how to cook", home), "");
    EXPECT_EQ(fixupUserInput("word", home), "");
    EXPECT_EQ(fixupUserInput("index.html", home), "");
    EXPECT_EQ(fixupUserInput("javascript:alert(1)", home), "");
    EXPECT_EQ(fixupUserInput("   ", home), "");
}

TEST(SecurityAddressBar, Userinfo) {
    EXPECT_TRUE(hasUserinfo("https://user:pw@bank.test/"));
    EXPECT_TRUE(hasUserinfo("https://google.com@evil.test"));
    EXPECT_FALSE(hasUserinfo("https://a.test/path@x"));
    EXPECT_FALSE(hasUserinfo("mailto:a@b.test"));
    EXPECT_EQ(withoutUserinfo("https://user:pw@bank.test/x"), "https://bank.test/x");
    EXPECT_EQ(withoutUserinfo("https://a.test/p@q"), "https://a.test/p@q");
}

TEST(SecurityAddressBar, DisplayUrl) {
    bool had = false;
    EXPECT_EQ(displayUrl("https://google.com@evil.test/login", &had), "https://evil.test/login");
    EXPECT_TRUE(had);
    EXPECT_EQ(displayUrl("https://a.test/docs/", &had), "https://a.test/docs");
    EXPECT_FALSE(had);
    EXPECT_EQ(displayUrl("https://a.test/"), "https://a.test/");
    EXPECT_EQ(displayUrl("https://a.test/site/index.html"), "https://a.test/site");
    // A one-script international name shows in Unicode, a mixed-script one as xn--
    EXPECT_EQ(displayUrl("https://xn--mnchen-3ya.de/"), "https://m\xC3\xBCnchen.de/");
    EXPECT_EQ(displayUrl("https://m\xC3\xBCnchen.de/"), "https://m\xC3\xBCnchen.de/");
    std::string mixed = displayUrl("https://\xD0\xB0pple.com/");   // Cyrillic a + Latin pple
    EXPECT_NE(mixed.find("xn--"), std::string::npos) << mixed;
    // All-Cyrillic or all-Greek names that read as Latin stay xn-- (but not
    // under a TLD of their own script); other one-script names show
    EXPECT_EQ(displayUrl("https://xn--80a7ec7j.com/"), "https://xn--80a7ec7j.com/");   // "visa" in Cyrillic
    EXPECT_EQ(displayUrl("https://xn--vxajf.com/"), "https://xn--vxajf.com/");         // "pok" in Greek
    EXPECT_EQ(displayUrl("https://xn--80a7ec7j.xn--p1ai/"),
              "https://\xD1\xB5\xD1\x96\xD1\x95\xD0\xB0.\xD1\x80\xD1\x84/");
    EXPECT_EQ(displayUrl("https://xn--e1afmkfd.com/"),
              "https://\xD0\xBF\xD1\x80\xD0\xB8\xD0\xBC\xD0\xB5\xD1\x80.com/");   // "пример"
    // data: URLs are shortened on a UTF-8 boundary (96 bytes and an ellipsis)
    std::string data = "data:text/plain," + std::string(200, 'x');
    EXPECT_LE(displayUrl(data).size(), 96u + 3u);
    std::string wide = "data:text/plain,";
    for (int i = 0; i < 40; ++i) wide += "\xE4\xB8\xAD";   // U+4E2D, three bytes each
    std::string shown = displayUrl(wide);
    ASSERT_GE(shown.size(), 3u);
    std::string kept = shown.substr(0, shown.size() - 3);
    EXPECT_EQ((kept.size() - 16) % 3, 0u) << "cut inside a character";
}

// ---------------------------------------------------------------------------
// Security state and error pages
// ---------------------------------------------------------------------------

TEST(SecurityState, ForUrls) {
    EXPECT_EQ(securityStateFor("https://a.test/", false), Secure);
    EXPECT_EQ(securityStateFor("https://a.test/", true), Mixed);
    EXPECT_EQ(securityStateFor("http://a.test/", false), Insecure);
    EXPECT_EQ(securityStateFor("http://localhost:8000/", false), NoState);
    EXPECT_EQ(securityStateFor("zepra://start", false), NoState);
    EXPECT_EQ(securityStateFor("file:///x.html", false), NoState);
}

TEST(SecurityErrorPage, EscapesAndButtons) {
    std::string html = buildErrorPageHtml(ErrorKind::Dns, "https://no.such.test/<x>", "<script>alert(1)</script>");
    EXPECT_EQ(html.find("<script>alert(1)"), std::string::npos);
    EXPECT_NE(html.find("&lt;script&gt;"), std::string::npos);
    EXPECT_NE(html.find(kErrorRetryUrl), std::string::npos);
    EXPECT_NE(html.find(kErrorBackUrl), std::string::npos);
    EXPECT_NE(html.find("Try Again"), std::string::npos);
}

TEST(SecurityErrorPage, CertificateHasNoWayPast) {
    EXPECT_NE(buildErrorPageHtml(ErrorKind::TooLarge, "https://a.test/", "").find("too large"), std::string::npos);
    std::string html = buildErrorPageHtml(ErrorKind::Certificate, "https://expired.test/", "certificate has expired");
    EXPECT_NE(html.find("not private"), std::string::npos);
    EXPECT_EQ(html.find("Proceed"), std::string::npos);
    EXPECT_EQ(html.find("proceed anyway"), std::string::npos);
}

TEST(SecurityTabPages, Registry) {
    setTabPage(7, "https://a.test/");
    EXPECT_EQ(tabPage(7), "https://a.test/");
    EXPECT_FALSE(tabHadMixedContent(7));
    noteMixedContent(7);
    EXPECT_TRUE(tabHadMixedContent(7));
    setTabPage(7, "https://b.test/");   // a new page starts clean
    EXPECT_FALSE(tabHadMixedContent(7));
    forgetTab(7);
    EXPECT_EQ(tabPage(7), "");
}
