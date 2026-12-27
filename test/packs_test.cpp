// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Zepra packs: reading pack.zepra, what a pack may not do, matching its rules,
// the list of packs and the Extensions page.

#include <gtest/gtest.h>

#include <fstream>
#include <iterator>
#include <map>
#include <string>

#include "packs.hpp"

using namespace ZepraBrowser::Packs;

static const std::string kHead = "[pack]\nformat = 1\nid = test-pack\nname = Test\n";

static Parsed parsed(const std::string& rest, std::map<std::string, std::string> files = {}) {
    return parse(kHead + rest, [files](const std::string& path, std::string& out) {
        auto it = files.find(path);
        if (it == files.end()) return false;
        out = it->second;
        return true;
    });
}

static bool has(const std::string& text, const std::string& what) { return text.find(what) != std::string::npos; }

TEST(PackFile, ReadsEverySection) {
    const Parsed p = parsed(
        "version = 1.2\r\nauthor = Someone\n; a comment\n"
        "[theme]\naccent = #12805F\nbackdrop = #FFFFFF #EEEEEE #DDDDDD\nwallpaper = art/sea.jpg\ntext = light\nclock = big\nlayout = compact\n"
        "[block]\nads.example.com\n*/banner/*\n[allow news.example]\ngood.ads.example.com\n"
        "[hide example.com]\n#ad\n[data-ad=\"1\"]\n[style example.com]\nfile = a.css\n",
        {{"a.css", "p { color: red }"}});
    ASSERT_TRUE(p.ok()) << p.error;
    EXPECT_EQ(p.pack.id, "test-pack");
    EXPECT_EQ(p.pack.version, "1.2");
    ASSERT_TRUE(p.pack.theme.accent.has_value());
    EXPECT_EQ(*p.pack.theme.accent, 0x12805Fu);
    EXPECT_EQ(p.pack.theme.backdrop.size(), 3u);
    EXPECT_TRUE(p.pack.theme.lightText);
    EXPECT_EQ(p.pack.theme.layout, "compact");
    EXPECT_EQ(p.pack.blockCount(), 2u);
    EXPECT_EQ(p.pack.hideCount(), 2u);
    EXPECT_EQ(p.pack.styleCount(), 1u);
}

TEST(PackFile, SaysWhatIsWrongAndWhere) {
    EXPECT_TRUE(has(parsed("[theme]\naccent = green\n").error, "Line 6"));
    EXPECT_FALSE(parsed("").ok());                                  // changes nothing
    EXPECT_FALSE(parsed("[scripts]\nmain.js\n").ok());              // no such section
    EXPECT_FALSE(parsed("[theme]\nclock = cuckoo\n").ok());
    EXPECT_FALSE(parsed("[theme]\nbackdrop = #FFFFFF\n").ok());
    EXPECT_FALSE(parsed("[style a.com]\nfile = missing.css\n").ok());
    EXPECT_FALSE(parse("[theme]\nclock = big\n", nullptr).ok());    // no [pack]
    EXPECT_FALSE(parse("[pack]\nformat = 2\nid = ab\nname = x\n[theme]\nclock = big\n", nullptr).ok());
    EXPECT_FALSE(parse("[pack]\nid = Bad Id\nname = x\n[theme]\nclock = big\n", nullptr).ok());
}

TEST(PackFile, RefusesRulesThatBlockEverything) {
    for (const char* rule : {"*", "**", "*.*", "com", "*a*"}) EXPECT_FALSE(parsed(std::string("[block]\n") + rule + "\n").ok()) << rule;
}

TEST(PackSafety, PathsStayInTheFolder) {
    for (const char* good : {"a.css", "art/sea.jpg", "a b.png"}) EXPECT_TRUE(validPath(good)) << good;
    for (const char* bad : {"", "/etc/passwd", "../a.css", "a/../../b", "a//b", ".hidden", "a/.git/x", "C:/x", "a\\b", "a/", "./a"})
        EXPECT_FALSE(validPath(bad)) << bad;
    EXPECT_FALSE(parsed("[theme]\nwallpaper = ../../secret.png\n").ok());
}

TEST(PackSafety, StylesLoadNothing) {
    EXPECT_EQ(styleProblem("p { color: red; background: #fff }"), "");
    for (const char* bad : {"p{background:url(https://x.example/a)}", "p{background:URL(x)}", "@import 'x.css';", "p{background:image-set('a' 1x)}",
                            "p{background:u\\72l(x)}", "</style><script>", "@font-face{src:src(x)}"})
        EXPECT_NE(styleProblem(bad), "") << bad;
    EXPECT_FALSE(parsed("[style a.com]\nfile = a.css\n", {{"a.css", "p{background:url(//x)}"}}).ok());
    // A selector cannot close its rule and start another
    EXPECT_FALSE(parsed("[hide a.com]\np{} body\n").ok());
}

TEST(PackRules, Hosts) {
    EXPECT_EQ(hostOf("https://user:pw@Ads.Example.com:8080/x?y"), "ads.example.com");
    EXPECT_EQ(hostOf("https://example.com?x"), "example.com");
    EXPECT_EQ(hostOf("https://example.com./x"), "example.com");
    EXPECT_EQ(hostOf("about:blank"), "");
    EXPECT_TRUE(hostMatches("a.example.com", "example.com"));
    EXPECT_FALSE(hostMatches("badexample.com", "example.com"));
    EXPECT_FALSE(hostMatches("example.com", ""));
}

TEST(PackRules, Wildcards) {
    EXPECT_TRUE(wildcardMatches("*/ads/*", "x.com/ads/1.js"));
    EXPECT_TRUE(wildcardMatches("a*b*c", "aXbXbXc"));
    EXPECT_FALSE(wildcardMatches("a*b", "aXbX"));
    EXPECT_TRUE(wildcardMatches("abc", "abc"));
    // Slow for a matcher that tries every split
    EXPECT_FALSE(wildcardMatches("a*a*a*a*a*a*a*a*b", std::string(2000, 'a')));
}

TEST(PackRules, BlocksAndAllows) {
    const Parsed p = parsed("[block]\nads.example.com\n*/track.js\n[block shop.example]\nvideo.example\n[allow]\ngood.ads.example.com\n");
    ASSERT_TRUE(p.ok()) << p.error;
    RuleSet rules;
    EXPECT_TRUE(rules.empty());
    rules.add(p.pack);
    const std::string page = "https://news.example/";
    ASSERT_NE(rules.blocks(page, "https://ads.example.com/a.js"), nullptr);
    EXPECT_EQ(*rules.blocks(page, "https://ads.example.com/a.js"), "Test");
    EXPECT_NE(rules.blocks(page, "https://x.ads.example.com/"), nullptr);
    EXPECT_NE(rules.blocks(page, "wss://ads.example.com/live"), nullptr);
    EXPECT_NE(rules.blocks(page, "https://cdn.example/js/TRACK.js"), nullptr);
    EXPECT_EQ(rules.blocks(page, "https://good.ads.example.com/"), nullptr);
    EXPECT_EQ(rules.blocks(page, "https://example.com/"), nullptr);
    EXPECT_EQ(rules.blocks(page, "https://video.example/"), nullptr);
    EXPECT_NE(rules.blocks("https://www.shop.example/", "https://video.example/"), nullptr);
    // The browser's own pages are left alone
    EXPECT_EQ(rules.blocks("zepra://start", "https://ads.example.com/a.js"), nullptr);
    EXPECT_EQ(rules.blocks(page, "data:text/plain,ads.example.com"), nullptr);
}

TEST(PackRules, StylesBySite) {
    const Parsed p = parsed("[hide example.com]\n.ad\n[hide *]\n.popup\n");
    ASSERT_TRUE(p.ok()) << p.error;
    RuleSet rules;
    rules.add(p.pack);
    EXPECT_TRUE(has(rules.styleFor("https://www.example.com/x"), ".ad{display:none !important}"));
    EXPECT_FALSE(has(rules.styleFor("https://other.example/"), ".ad{"));
    EXPECT_TRUE(has(rules.styleFor("https://other.example/"), ".popup{"));
    EXPECT_EQ(rules.styleFor("zepra://extensions"), "");
}

TEST(PackList, RoundTrips) {
    const std::vector<Installed> list = {{"/home/a/my pack", true}, {"/tmp/tab\there", false}};
    const std::vector<Installed> back = parseList(serializeList(list));
    ASSERT_EQ(back.size(), 2u);
    EXPECT_EQ(back[0].folder, "/home/a/my pack");
    EXPECT_TRUE(back[0].on);
    EXPECT_EQ(back[1].folder, "/tmp/tab\there");
    EXPECT_FALSE(back[1].on);
    EXPECT_EQ(parseList("/a\ton\n/a\ton\n\n# x\n").size(), 1u);
}

TEST(PackPage, Actions) {
    Action a;
    ASSERT_TRUE(parseAction("zepra://extensions/load?folder=%2Fhome%2Fa+b%2Fpack", a));
    EXPECT_EQ(a.verb, "load");
    EXPECT_EQ(a.folder, "/home/a b/pack");
    ASSERT_TRUE(parseAction("zepra://extensions/remove/2", a));
    EXPECT_EQ(a.id, "2");
    for (const char* bad : {"zepra://extensions", "zepra://extensions/", "zepra://extensions/remove", "zepra://extensions/choose/1",
                            "zepra://extensions/format/1", "https://extensions/remove/1"})
        EXPECT_FALSE(parseAction(bad, a)) << bad;
}

TEST(PackPage, EscapesWhatPacksSay) {
    Card card;
    card.pack.id = "x-y";
    card.pack.name = "<img src=x onerror=alert(1)>";
    card.pack.description = "\"><script>";
    card.pack.theme.clock = "big";
    card.key = "1";
    card.folder = "/tmp/<b>";
    const std::string html = fillPage("<!--zepra:notice-->|<!--zepra:packs-->", {card}, "<i>hi</i>", true);
    for (const char* bad : {"<img", "<script", "<b>", "<i>"}) EXPECT_FALSE(has(html, bad)) << bad;
    EXPECT_TRUE(has(html, "zepra://extensions/off/1"));
    EXPECT_TRUE(has(html, "zepra://extensions/theme/1"));
    EXPECT_TRUE(has(html, "notice error"));
}

TEST(PackPage, ShowsAPackThatCannotBeRead) {
    Card card;
    card.key = "3";
    card.folder = "/gone";
    card.error = "There is no pack.zepra file in this folder.";
    const std::string html = fillPage("<!--zepra:packs-->", {card}, "", false);
    EXPECT_TRUE(has(html, "pack-error"));
    EXPECT_TRUE(has(html, "zepra://extensions/remove/3"));
    EXPECT_FALSE(has(html, "zepra://extensions/theme/3"));
    EXPECT_TRUE(has(fillPage("<!--zepra:packs-->", {}, "", false), "No packs yet"));
}

TEST(PackFile, TheSampleIsGood) {
    const std::string dir = std::string(ZEPRA_TEST_RESOURCES) + "/extensions/sample/";
    auto read = [&dir](const std::string& name, std::string& out) {
        std::ifstream in(dir + name, std::ios::binary);
        if (!in) return false;
        out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        return true;
    };
    std::string manifest;
    ASSERT_TRUE(read(kManifestName, manifest));
    const Parsed p = parse(manifest, read);
    EXPECT_TRUE(p.ok()) << p.error;
}
