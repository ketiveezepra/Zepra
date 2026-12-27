// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// How the browser looks: the lists the user picks from, colours that stay
// readable, and what is added to the start page.

#include <gtest/gtest.h>

#include <fstream>
#include <set>
#include <string>

#include "appearance.hpp"

using namespace ZepraBrowser::Appearance;

static bool has(const std::string& text, const std::string& what) { return text.find(what) != std::string::npos; }

static const std::string kPage =
    "<!DOCTYPE html><html><head><title>New Tab</title></head><body class=\"x\"><!--zepra:clock--><p>search</p></body></html>";

TEST(Appearance, UnknownIdsFallBackToTheFirst) {
    EXPECT_EQ(layoutById("nope").layout, Layout::Classic);
    EXPECT_EQ(layoutById("side-tabs").layout, Layout::SideTabs);
    EXPECT_EQ(colorSetById("pack:gone").id, "lavender");
    EXPECT_STREQ(glassLevelById("").id, "light");
    EXPECT_STREQ(wallpaperById("own:x.jpg").id, "plain");
    EXPECT_EQ(clockById("nope"), "digital");
    EXPECT_EQ(clockById("analog"), "analog");
    EXPECT_STREQ(startFontById("nope").id, "system");
}

TEST(Appearance, IdsAreUnique) {
    std::set<std::string> seen;
    for (const auto& l : layouts()) EXPECT_TRUE(seen.insert(l.id).second) << l.id;
    seen.clear();
    for (const auto& w : wallpapers()) EXPECT_TRUE(seen.insert(w.id).second) << w.id;
    seen.clear();
    for (const auto& c : colorSets()) EXPECT_TRUE(seen.insert(c.id).second) << c.id;
}

TEST(Appearance, ParsesColors) {
    uint32_t rgb = 0;
    EXPECT_TRUE(parseColor("#12805F", rgb));
    EXPECT_EQ(rgb, 0x12805Fu);
    EXPECT_TRUE(parseColor("#fa0", rgb));
    EXPECT_EQ(rgb, 0xFFAA00u);
    for (const char* bad : {"", "#", "12805F", "#12805", "#12805G", "#12805F0", "red"}) EXPECT_FALSE(parseColor(bad, rgb)) << bad;
    EXPECT_EQ(colorText(0x00FF0A), "#00FF0A");
}

TEST(Appearance, MixesAndMeasures) {
    EXPECT_EQ(mix(0x000000, 0xFFFFFF, 0), 0x000000u);
    EXPECT_EQ(mix(0x000000, 0xFFFFFF, 1), 0xFFFFFFu);
    EXPECT_EQ(mix(0x000000, 0xFFFFFF, 5), 0xFFFFFFu);
    EXPECT_NEAR(contrast(0x000000, 0xFFFFFF), 21.0, 0.01);
    EXPECT_NEAR(contrast(0x777777, 0x777777), 1.0, 0.001);
}

TEST(Appearance, ColorsStayReadable) {
    for (uint32_t rgb : {0xFFFF00u, 0xFFFFFFu, 0x00FF88u, 0xFF80C0u, 0x000000u})
        EXPECT_GE(contrast(readableAccent(rgb), 0xFFFFFF), 4.5) << colorText(rgb);
    EXPECT_EQ(readableAccent(0x202020), 0x202020u);   // already fine: unchanged
    for (uint32_t rgb : {0x000000u, 0x0000FFu, 0x7F0000u, 0xF0F0F0u}) {
        EXPECT_GE(luminance(readableBackdrop(rgb)), 0.62) << colorText(rgb);
        EXPECT_GE(contrast(readableBackdrop(rgb), 0x2A2233), 4.5) << colorText(rgb);
    }
    for (const auto& set : colorSets()) {
        EXPECT_EQ(readableAccent(set.accent), set.accent) << set.id;
        for (uint32_t c : set.backdrop) EXPECT_EQ(readableBackdrop(c), c) << set.id;
    }
}

TEST(Appearance, PanelTextReadsOverABlackPage) {
    const GlassLevel& level = glassLevels().front();
    const uint32_t frost = mix(0x000000, 0xFFFFFF, level.lift);
    const uint32_t panel = mix(frost, 0xFDFBFF, level.tint / 255.0f);
    EXPECT_GE(contrast(panel, 0x5E5168), 4.5);   // PanelColor::sub, the secondary text
}

TEST(Appearance, WallpaperFilesAreThere) {
    const std::string dir = std::string(ZEPRA_TEST_RESOURCES) + "/start/wallpapers/";
    for (const auto& w : wallpapers()) {
        if (!*w.file) continue;
        EXPECT_TRUE(std::ifstream(dir + w.file).good()) << w.file;
        EXPECT_TRUE(std::ifstream(dir + "small/" + w.file).good()) << w.file;
    }
}

TEST(StartPage, ClockFormats) {
    StartLook look;
    look.now = {0, 5, 6, 27, 11};
    EXPECT_TRUE(has(clockHtml(look), "id=\"zc-h\">00</span>:<span id=\"zc-m\">05"));
    EXPECT_TRUE(has(clockHtml(look), "Saturday, 27 December"));
    look.clock24h = false;
    EXPECT_TRUE(has(clockHtml(look), "id=\"zc-h\">12</span>"));
    EXPECT_TRUE(has(clockHtml(look), ">AM</span>"));
    look.now.hour = 13;
    EXPECT_TRUE(has(clockHtml(look), "id=\"zc-h\">1</span>"));
    EXPECT_TRUE(has(clockHtml(look), ">PM</span>"));
    look.clock = "none";
    EXPECT_EQ(clockHtml(look), "");
    // A clock out of its range does not read past the names
    look.clock = "date";
    look.now = {99, -4, 12, 1, 40};
    EXPECT_TRUE(has(clockHtml(look), "Saturday"));
}

TEST(StartPage, AnalogHandsPoint) {
    StartLook look;
    look.clock = "analog";
    look.now = {15, 31, 0, 1, 0};
    const std::string html = clockHtml(look);
    EXPECT_TRUE(has(html, "id=\"zc-hh\" style=\"transform:rotate(105.5deg)"));
    EXPECT_TRUE(has(html, "id=\"zc-mh\" style=\"transform:rotate(186deg)"));
}

TEST(StartPage, PlacesEveryPart) {
    StartLook look;
    look.wallpaperUrl = "zepra://wallpaper/dusk";
    look.lightText = true;
    const std::string html = customizeStartPage(kPage, look);
    const size_t style = html.find("<style>"), head = html.find("</head>"), body = html.find("<body"), clock = html.find("class=\"zc zc-digital"),
                 text = html.find("<p>search"), button = html.find("zepra://customize"), end = html.find("</body>");
    for (size_t at : {style, head, body, clock, text, button, end}) ASSERT_NE(at, std::string::npos);
    EXPECT_LT(style, head);
    EXPECT_LT(body, clock);
    EXPECT_LT(clock, text);
    EXPECT_LT(text, button);
    EXPECT_LT(button, end);
    EXPECT_FALSE(has(html, "<!--zepra:clock-->"));
    EXPECT_TRUE(has(html, "url(\"zepra://wallpaper/dusk\")"));
}

TEST(StartPage, LogoSuitsThePicture) {
    const std::string page = "<html><head></head><body><img src=\"img/logo.svg\"></body></html>";
    StartLook look;
    look.lightText = true;
    EXPECT_TRUE(has(customizeStartPage(page, look), "img/logo.svg"));   // no picture: the violet one
    look.wallpaperUrl = "zepra://wallpaper/night";
    EXPECT_TRUE(has(customizeStartPage(page, look), "img/logo-light.svg"));
    look.lightText = false;
    EXPECT_TRUE(has(customizeStartPage(page, look), "img/logo.svg"));
}

TEST(StartPage, WithoutMarkerOrBody) {
    StartLook look;
    const std::string html = customizeStartPage("<html><head></head><body><p>x</p></body></html>", look);
    EXPECT_LT(html.find("class=\"zc zc-digital"), html.find("<p>x"));
    EXPECT_FALSE(has(html, "background-image"));   // plain keeps the page's own background
    EXPECT_EQ(customizeStartPage("just text", look), "just text");
}
