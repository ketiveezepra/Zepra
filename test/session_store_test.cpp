// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Sessions that outlive the window: the session file with Back/Forward
// stacks and scroll positions, the closed-tab stack, and the start page data.

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <chrono>
#include <string>

#include "session_store.hpp"
#include "user_data.hpp"

using namespace ZepraBrowser;
namespace SS = ZepraBrowser::SessionStore;
namespace UD = ZepraBrowser::UserData;

// ---------------------------------------------------------------------------
// Session file
// ---------------------------------------------------------------------------

TEST(SessionFile, RoundTripsStacksScrollAndWindow) {
    UD::Session s;
    s.cleanExit = true;
    s.activeIndex = 1;
    s.windowWidth = 1280;
    s.windowHeight = 800;
    UD::SessionTab a;
    a.url = "https://example.com/a";
    a.title = "A \xE2\x80\x94 page";
    a.scrollY = 420;
    a.back = {{"https://example.com/", "Home", 0}, {"https://example.com/list", "List\twith tab", 1200}};
    a.forward = {{"https://example.com/b", "B", 30}};
    UD::SessionTab b;
    b.url = "file:///tmp/x y.html";
    b.title = "";
    s.tabs = {a, b};

    UD::Session back = UD::Session::parse(s.serialize());
    EXPECT_TRUE(back.cleanExit);
    EXPECT_EQ(back.activeIndex, 1u);
    EXPECT_EQ(back.windowWidth, 1280);
    EXPECT_EQ(back.windowHeight, 800);
    ASSERT_EQ(back.tabs.size(), 2u);
    EXPECT_EQ(back.tabs[0].url, a.url);
    EXPECT_EQ(back.tabs[0].title, a.title);
    EXPECT_FLOAT_EQ(back.tabs[0].scrollY, 420);
    ASSERT_EQ(back.tabs[0].back.size(), 2u);
    EXPECT_EQ(back.tabs[0].back[1].url, "https://example.com/list");
    EXPECT_FLOAT_EQ(back.tabs[0].back[1].scrollY, 1200);
    ASSERT_EQ(back.tabs[0].forward.size(), 1u);
    EXPECT_EQ(back.tabs[0].forward[0].title, "B");
    EXPECT_EQ(back.tabs[1].url, b.url);
    EXPECT_TRUE(back.tabs[1].back.empty());
}

TEST(SessionFile, KeepsTheNearestFiftyPagesOfAStack) {
    UD::Session s;
    UD::SessionTab t;
    t.url = "https://example.com/now";
    for (int i = 0; i < 80; ++i) t.back.push_back({"https://example.com/" + std::to_string(i), "", 0});
    s.tabs = {t};
    UD::Session back = UD::Session::parse(s.serialize());
    ASSERT_EQ(back.tabs.size(), 1u);
    ASSERT_EQ(back.tabs[0].back.size(), UD::Session::kMaxStack);
    EXPECT_EQ(back.tabs[0].back.front().url, "https://example.com/30");
    EXPECT_EQ(back.tabs[0].back.back().url, "https://example.com/79");
}

TEST(SessionFile, ReadsVersionOneFiles) {
    UD::Session s = UD::Session::parse("zepra-session\t1\nclean\t1\nactive\t0\ntab\thttps://a.test/\tA\n");
    EXPECT_TRUE(s.cleanExit);
    ASSERT_EQ(s.tabs.size(), 1u);
    EXPECT_EQ(s.tabs[0].url, "https://a.test/");
    EXPECT_FLOAT_EQ(s.tabs[0].scrollY, 0);
}

TEST(SessionFile, CorruptFilesFallBackToNothing) {
    // A foreign or truncated file: an empty, clean session (nothing offered)
    for (const char* text : {"", "garbage", "\x00\x01\x02", "zepra-session\t9\ntab\thttps://a.test/\n"}) {
        UD::Session s = UD::Session::parse(text);
        EXPECT_TRUE(s.tabs.empty()) << text;
        EXPECT_TRUE(s.cleanExit) << text;
    }
    // Bad lines inside a good file are skipped; bad numbers read as 0
    UD::Session s = UD::Session::parse(
        "zepra-session\t2\nclean\t0\nactive\t99\nwindow\t-5\tbig\nback\thttps://orphan.test/\n"
        "tab\thttps://a.test/\tA\tnan\nfwd\t\nback\thttps://b.test/\tB\t-40\nbogus line\n");
    EXPECT_FALSE(s.cleanExit);
    EXPECT_EQ(s.activeIndex, 0u);
    EXPECT_EQ(s.windowWidth, 0);
    ASSERT_EQ(s.tabs.size(), 1u);
    EXPECT_FLOAT_EQ(s.tabs[0].scrollY, 0);
    ASSERT_EQ(s.tabs[0].back.size(), 1u);
    EXPECT_FLOAT_EQ(s.tabs[0].back[0].scrollY, 0);
    EXPECT_TRUE(s.tabs[0].forward.empty());
}

TEST(SessionFile, SavesAtomicallyAndLoadsBack) {
    auto dir = std::filesystem::temp_directory_path() / ("zepra-session-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir);
    std::string path = (dir / "session.tsv").string();
    UD::Session s;
    s.tabs.push_back({"https://a.test/", "A", 10, {}, {}});
    ASSERT_TRUE(s.save(path));
    EXPECT_FALSE(std::filesystem::exists(path + ".tmp"));
    UD::Session back = UD::Session::load(path);
    ASSERT_EQ(back.tabs.size(), 1u);
    EXPECT_FLOAT_EQ(back.tabs[0].scrollY, 10);
    std::filesystem::remove_all(dir);
}

TEST(SessionFile, RestoreSessionSettingDefaultsOnAndRoundTrips) {
    UD::Settings s;
    EXPECT_TRUE(s.restoreSession);
    s.restoreSession = false;
    EXPECT_FALSE(UD::Settings::parse(s.serialize()).restoreSession);
    EXPECT_TRUE(UD::Settings::parse("").restoreSession);
}

// ---------------------------------------------------------------------------
// Closed tabs
// ---------------------------------------------------------------------------

TEST(ClosedTabs, NewestComesBackFirstWithItsStacks) {
    SS::ClosedTabs closed;
    SS::ClosedTab a;
    a.page = {"https://a.test/", "A", 100};
    a.index = 2;
    a.back = {{"https://a.test/prev", "Prev", 5}};
    SS::ClosedTab b;
    b.page = {"https://b.test/", "B", 0};
    EXPECT_TRUE(closed.push(a));
    EXPECT_TRUE(closed.push(b));
    auto first = closed.pop();
    ASSERT_TRUE(first);
    EXPECT_EQ(first->page.url, "https://b.test/");
    auto second = closed.pop();
    ASSERT_TRUE(second);
    EXPECT_EQ(second->page.url, "https://a.test/");
    EXPECT_FLOAT_EQ(second->page.scrollY, 100);
    EXPECT_EQ(second->index, 2u);
    ASSERT_EQ(second->back.size(), 1u);
    EXPECT_EQ(second->back[0].url, "https://a.test/prev");
    EXPECT_FALSE(closed.pop());
}

// The user cleared the data of a site: a tab of it comes back without any
TEST(ClosedTabs, ForgetTheSessionStorageOfASite) {
    SS::ClosedTabs closed;
    for (const char* site : {"https://a.test", "https://b.test"}) {
        SS::ClosedTab tab;
        tab.page = {std::string(site) + "/", site, 0};
        tab.storageKey = site;
        tab.sessionStorage = "kept";
        ASSERT_TRUE(closed.push(tab));
    }
    closed.forgetSessionStorage("https://a.test");
    ASSERT_EQ(closed.size(), 2u);
    EXPECT_EQ(closed.pop()->sessionStorage, "kept");
    EXPECT_EQ(closed.pop()->sessionStorage, "");
}

TEST(ClosedTabs, ListsAndTakesOneFromTheMiddle) {
    SS::ClosedTabs closed;
    for (const char* url : {"https://a.example/", "https://b.example/", "https://c.example/"}) {
        SS::ClosedTab tab;
        tab.page.url = url;
        ASSERT_TRUE(closed.push(std::move(tab)));
    }
    EXPECT_EQ(closed.recent(0).page.url, "https://c.example/");
    EXPECT_EQ(closed.recent(2).page.url, "https://a.example/");
    auto middle = closed.take(1);
    ASSERT_TRUE(middle.has_value());
    EXPECT_EQ(middle->page.url, "https://b.example/");
    EXPECT_EQ(closed.size(), 2u);
    EXPECT_FALSE(closed.take(2).has_value());
    EXPECT_EQ(closed.pop()->page.url, "https://c.example/");
    EXPECT_EQ(closed.pop()->page.url, "https://a.example/");
}

TEST(ClosedTabs, KeepsTwentyFive) {
    SS::ClosedTabs closed;
    for (int i = 0; i < 40; ++i) {
        SS::ClosedTab t;
        t.page.url = "https://site.test/" + std::to_string(i);
        closed.push(t);
    }
    EXPECT_EQ(closed.size(), SS::ClosedTabs::kMax);
    EXPECT_EQ(closed.newest()->page.url, "https://site.test/39");
    std::string last;
    while (auto t = closed.pop()) last = t->page.url;
    EXPECT_EQ(last, "https://site.test/15");   // the oldest that stayed
}

TEST(ClosedTabs, SkipsBlankAndBrowserPages) {
    SS::ClosedTabs closed;
    for (const char* url : {"", "zepra://start", "zepra://settings", "about:blank"}) {
        SS::ClosedTab t;
        t.page.url = url;
        EXPECT_FALSE(closed.push(t)) << url;
    }
    EXPECT_TRUE(closed.empty());
}

TEST(ClosedTabs, TrimsLongStacks) {
    SS::ClosedTabs closed;
    SS::ClosedTab t;
    t.page.url = "https://a.test/";
    for (int i = 0; i < 70; ++i) t.forward.push_back({"https://a.test/" + std::to_string(i), "", 0});
    closed.push(t);
    auto back = closed.pop();
    ASSERT_EQ(back->forward.size(), UD::Session::kMaxStack);
    EXPECT_EQ(back->forward.back().url, "https://a.test/69");
}

// ---------------------------------------------------------------------------
// Start page data
// ---------------------------------------------------------------------------

TEST(StartPage, TileHostIsTheFaviconKey) {
    EXPECT_EQ(SS::tileHost("https://www.Example.com:8443/a?b#c"), "example.com");
    EXPECT_EQ(SS::tileHost("http://user:pw@host.test./"), "host.test");
    EXPECT_EQ(SS::tileHost("http://[::1]:8080/"), "[::1]");
    EXPECT_EQ(SS::tileHost("file:///etc/passwd"), "");
    EXPECT_EQ(SS::tileHost("zepra://start"), "");
    EXPECT_EQ(SS::tileHost("javascript:alert(1)"), "");
}

TEST(StartPage, FrequentSitesSumVisitsPerHost) {
    std::vector<UD::HistoryEntry> history = {
        {"https://news.test/today", "News today", 300, 2},
        {"https://shop.test/", "Shop", 290, 5},
        {"https://news.test/", "News", 280, 4},
        {"file:///home/me/a.html", "Local", 270, 50},
        {"https://bookmarked.test/", "B", 260, 40},
    };
    std::vector<SS::Tile> skip = {{"https://bookmarked.test/", "B", "bookmarked.test"}};
    auto tiles = SS::frequentTiles(history, 8, skip);
    ASSERT_EQ(tiles.size(), 2u);
    EXPECT_EQ(tiles[0].host, "news.test");       // 6 visits beat 5
    EXPECT_EQ(tiles[0].url, "https://news.test/");   // its most visited page
    EXPECT_EQ(tiles[1].host, "shop.test");
    EXPECT_EQ(SS::frequentTiles(history, 1).size(), 1u);
}

TEST(StartPage, FavoritesAreWebBookmarksInOrder) {
    std::vector<UD::Bookmark> bookmarks = {
        {"Docs", "https://docs.test/", 0}, {"Local", "file:///x.html", 0}, {"", "https://www.untitled.test/", 0}};
    auto tiles = SS::favoriteTiles(bookmarks);
    ASSERT_EQ(tiles.size(), 2u);
    EXPECT_EQ(tiles[0].title, "Docs");
    EXPECT_EQ(tiles[1].title, "untitled.test");
}

TEST(StartPage, JsonStringsCannotEndTheScript) {
    EXPECT_EQ(SS::jsonString("a\"b\\c\n"), "\"a\\\"b\\\\c\\n\"");
    std::string evil = SS::jsonString("</script><script>alert(1)</script>");
    EXPECT_EQ(evil.find('<'), std::string::npos);
    EXPECT_EQ(evil.find('>'), std::string::npos);
    EXPECT_EQ(SS::jsonString("\xE2\x80\xA8"), "\"\\u2028\"");
    EXPECT_EQ(SS::jsonString("caf\xC3\xA9 \xF0\x9F\x98\x80"), "\"caf\xC3\xA9 \xF0\x9F\x98\x80\"");   // UTF-8 kept
    EXPECT_EQ(SS::jsonString("bad\xFF\xC3"), "\"bad\\ufffd\\ufffd\"");
    EXPECT_EQ(SS::jsonString(std::string("\x01", 1)), "\"\\u0001\"");
}

TEST(StartPage, HtmlEscapesAttributesAndText) {
    EXPECT_EQ(SS::htmlEscape("<a href=\"x\">'&'</a>"), "&lt;a href=&quot;x&quot;&gt;&#39;&amp;&#39;&lt;/a&gt;");
    EXPECT_EQ(SS::htmlEscape("\xE6\x97\xA5\xE6\x9C\xAC"), "\xE6\x97\xA5\xE6\x9C\xAC");
    EXPECT_EQ(SS::htmlEscape("x\xFFy"), "x\xEF\xBF\xBDy");
}

TEST(StartPage, InjectsScriptAndSections) {
    SS::StartPageData data;
    data.favorites = {{"https://a.test/?q=\"x\"", "A <b>", "a.test"}};
    data.frequent = {{"https://b.test/", "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E", "b.test"}};
    data.restoreTabs = 3;
    data.restoreUrl = "zepra://restore-session";
    auto hasIcon = [](const std::string& host) { return host == "a.test"; };
    std::string html = SS::injectStartPage(
        "<html><head><title>t</title></head><body><p>x</p><!--zepra:sections--></body></html>", data, hasIcon);
    size_t script = html.find("<script>window.__zepra=");
    ASSERT_NE(script, std::string::npos);
    EXPECT_LT(script, html.find("</head>"));
    EXPECT_NE(html.find("\"canRestore\":true"), std::string::npos);
    EXPECT_NE(html.find("\"restoreTabs\":3"), std::string::npos);
    EXPECT_EQ(html.find("<!--zepra:sections-->"), std::string::npos);
    EXPECT_NE(html.find("Reopen last session (3 tabs)"), std::string::npos);
    EXPECT_NE(html.find("href=\"https://a.test/?q=&quot;x&quot;\""), std::string::npos);
    EXPECT_NE(html.find("A &lt;b&gt;"), std::string::npos);
    EXPECT_EQ(html.find("A <b>"), std::string::npos);
    EXPECT_NE(html.find("src=\"zepra://favicon/a.test\""), std::string::npos);
    EXPECT_EQ(html.find("zepra://favicon/b.test"), std::string::npos);   // no icon: its letter
    EXPECT_NE(html.find("tile-letter"), std::string::npos);
    EXPECT_NE(html.find("Frequently Visited"), std::string::npos);
    EXPECT_LT(html.find("<p>x</p>"), html.find("Favorites"));
}

TEST(StartPage, WithoutMarkerSectionsGoBeforeBodyEnd) {
    SS::StartPageData data;
    data.favorites = {{"https://a.test/", "A", "a.test"}};
    std::string html = SS::injectStartPage("<BODY class=x><p>y</p></BODY>", data, nullptr);
    EXPECT_LT(html.find("<script>"), html.find("<p>y</p>"));   // no <head>: top of <body>
    EXPECT_LT(html.find("Favorites"), html.find("</BODY>"));
    EXPECT_EQ(html.find("restore-link"), std::string::npos);    // nothing to reopen
    EXPECT_EQ(SS::injectStartPage("no body here", data, nullptr), "no body here");
}

TEST(StartPage, LongTitlesAreCutAtCharacters) {
    SS::StartPageData data;
    std::string title;
    for (int i = 0; i < 30; ++i) title += "\xE6\x97\xA5";
    data.frequent = {{"https://a.test/", title, "a.test"}};
    std::string html = SS::startPageSections(data, nullptr);
    std::string expected;
    for (int i = 0; i < 18; ++i) expected += "\xE6\x97\xA5";
    EXPECT_NE(html.find(">" + expected + "\xE2\x80\xA6<"), std::string::npos);
}

TEST(StartPage, FaviconUrlsNameOnlyAHost) {
    EXPECT_EQ(SS::faviconUrlHost("zepra://favicon/Example.com"), "example.com");
    EXPECT_EQ(SS::faviconUrlHost("zepra://favicon/a.test/extra?x"), "a.test");
    EXPECT_EQ(SS::faviconUrlHost("zepra://favicon/../../etc"), "");
    EXPECT_EQ(SS::faviconUrlHost("zepra://favicon/a%2fb"), "");
    EXPECT_EQ(SS::faviconUrlHost("zepra://favicon/"), "");
    EXPECT_EQ(SS::faviconUrlHost("zepra://start"), "");
}
