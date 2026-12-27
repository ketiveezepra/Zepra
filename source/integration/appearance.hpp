// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// How the browser looks, as the user chose it: the ready-made window layouts,
// the colours of the glass, and the start screen's wallpaper, clock and font.
// This file holds the lists the Customize panel offers and the maths behind
// them. Nothing here draws or reads files; the settings keep the ids
// (user_data.hpp) and an id nobody knows falls back to the first of its list.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ZepraBrowser::Appearance {

// ---------------------------------------------------------------------------
// Window layouts: where the browser's own parts go (not their colours)
// ---------------------------------------------------------------------------

enum class Layout {
    Classic,    // tabs, then the toolbar, icons at the left
    Compact,    // the address field and the tabs share one row
    SideTabs,   // the tabs are a list at the left
    Focus,      // one row and no tabs; the tab overview shows them
};

struct LayoutInfo {
    Layout layout;
    const char* id;
    const char* name;
    const char* about;
};
const std::vector<LayoutInfo>& layouts();
const LayoutInfo& layoutById(const std::string& id);

// ---------------------------------------------------------------------------
// Colours
// ---------------------------------------------------------------------------

struct ColorSet {
    std::string id;
    std::string name;
    uint32_t accent = 0;        // 0xRRGGBB
    uint32_t backdrop[3] = {};  // top left, middle, bottom right
};
const std::vector<ColorSet>& colorSets();
const ColorSet& colorSetById(const std::string& id);

/// How see-through panels are
struct GlassLevel {
    const char* id;
    const char* name;
    uint8_t tint;   // how much of the panel's white covers the frost (0..255)
    float lift;     // how far the frost itself is lightened (0..1)
};
const std::vector<GlassLevel>& glassLevels();
const GlassLevel& glassLevelById(const std::string& id);

uint32_t mix(uint32_t from, uint32_t to, float amount);
/// WCAG relative luminance, 0 (black) to 1 (white)
double luminance(uint32_t rgb);
double contrast(uint32_t a, uint32_t b);
/// The accent, darkened until white text and thin icons in it can be read
uint32_t readableAccent(uint32_t rgb);
/// A backdrop colour, lightened until the browser's dark text on it can be read
uint32_t readableBackdrop(uint32_t rgb);
/// "#RRGGBB" or "#RGB"
bool parseColor(const std::string& text, uint32_t& rgb);
std::string colorText(uint32_t rgb);   // "#RRGGBB"

// ---------------------------------------------------------------------------
// The start screen
// ---------------------------------------------------------------------------

struct Wallpaper {
    const char* id;
    const char* name;
    const char* file;        // in resources/start/wallpapers ("": the start page's own background)
    bool lightText;          // a dark picture: white text on it
    uint32_t swatch[2];      // shown until the picture is read, and under it while it loads
};
const std::vector<Wallpaper>& wallpapers();
const Wallpaper& wallpaperById(const std::string& id);

struct Choice {
    const char* id;
    const char* name;
};
/// Digital, big, thin, card, analog, date only, none
const std::vector<Choice>& clocks();
std::string clockById(const std::string& id);   // the id, or the default one

struct StartFont {
    const char* id;
    const char* name;
    const char* css;   // font-family; "" keeps the page's
};
const std::vector<StartFont>& startFonts();
const StartFont& startFontById(const std::string& id);

/// A moment, for the clock's first drawing (its script keeps it right)
struct ClockTime {
    int hour = 0, minute = 0;
    int weekday = 0;   // 0 Sunday
    int day = 1;
    int month = 0;     // 0 January
};

struct StartLook {
    std::string wallpaperUrl;    // "": the page's own background
    bool lightText = false;
    uint32_t underWallpaper = 0xE9DFF6;
    std::string clock = "digital";
    bool clock24h = true;
    std::string fontCss;
    ClockTime now;
};

/// The clock as HTML ("" for "none")
std::string clockHtml(const StartLook& look);
/// The start page with the look: the styles go before </head>, the clock where
/// <!--zepra:clock--> is (else at the top of <body>), and the Customize button
/// at the end of <body>. A page without <head> and <body> is returned unchanged.
std::string customizeStartPage(std::string html, const StartLook& look);

}  // namespace ZepraBrowser::Appearance
