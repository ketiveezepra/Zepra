// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#include "appearance.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>

namespace ZepraBrowser::Appearance {

/// The entry with this id, else the list's first
template <typename T>
static const T& byId(const std::vector<T>& list, const std::string& id) {
    for (const T& item : list) {
        if (id == item.id) return item;
    }
    return list.front();
}

// ---------------------------------------------------------------------------
// Layouts
// ---------------------------------------------------------------------------

const std::vector<LayoutInfo>& layouts() {
    static const std::vector<LayoutInfo> list = {
        {Layout::Classic, "classic", "Classic", "Tabs on top, toolbar below"},
        {Layout::Compact, "compact", "Compact", "Address and tabs in one row"},
        {Layout::SideTabs, "side-tabs", "Side tabs", "Tabs as a list at the left"},
        {Layout::Focus, "focus", "Focus", "One row, no tab strip"},
    };
    return list;
}

const LayoutInfo& layoutById(const std::string& id) { return byId(layouts(), id); }

// ---------------------------------------------------------------------------
// Colours
// ---------------------------------------------------------------------------

const std::vector<ColorSet>& colorSets() {
    static const std::vector<ColorSet> list = {
        {"lavender", "Lavender", 0x7C4DEB, {0xF9EAF3, 0xF1EBFC, 0xE6EEFE}},
        {"rose", "Rose", 0xC93A73, {0xFDE9EF, 0xFCEEF3, 0xF4EBFB}},
        {"sky", "Sky", 0x2368D8, {0xE6F1FE, 0xEAF3FD, 0xE4F6FA}},
        {"mint", "Mint", 0x12805F, {0xE4F7EE, 0xEBF7F2, 0xE5F3FA}},
        {"peach", "Peach", 0xC04F1F, {0xFEEEE2, 0xFDF1E8, 0xFBEAEE}},
        {"silver", "Silver", 0x4A5568, {0xF1F3F6, 0xEDF0F4, 0xE8ECF2}},
    };
    return list;
}

const ColorSet& colorSetById(const std::string& id) { return byId(colorSets(), id); }

const std::vector<GlassLevel>& glassLevels() {
    static const std::vector<GlassLevel> list = {
        {"light", "Light", 186, 0.34f},
        {"clear", "Clear", 150, 0.42f},
        {"frosted", "Frosted", 216, 0.14f},
    };
    return list;
}

const GlassLevel& glassLevelById(const std::string& id) { return byId(glassLevels(), id); }

static double channel(uint32_t rgb, int shift) { return (double)((rgb >> shift) & 0xFF); }

uint32_t mix(uint32_t from, uint32_t to, float amount) {
    amount = std::clamp(amount, 0.0f, 1.0f);
    uint32_t out = 0;
    for (int shift : {16, 8, 0}) {
        const double a = channel(from, shift), b = channel(to, shift);
        out |= (uint32_t)std::lround(a + (b - a) * amount) << shift;
    }
    return out;
}

double luminance(uint32_t rgb) {
    auto linear = [](double c) {
        c /= 255;
        return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * linear(channel(rgb, 16)) + 0.7152 * linear(channel(rgb, 8)) + 0.0722 * linear(channel(rgb, 0));
}

double contrast(uint32_t a, uint32_t b) {
    const double x = luminance(a), y = luminance(b);
    return (std::max(x, y) + 0.05) / (std::min(x, y) + 0.05);
}

uint32_t readableAccent(uint32_t rgb) {
    uint32_t out = rgb & 0xFFFFFF;
    for (int i = 0; i < 40 && contrast(out, 0xFFFFFF) < 4.5; i++) out = mix(out, 0x000000, 0.06f);
    return out;
}

uint32_t readableBackdrop(uint32_t rgb) {
    uint32_t out = rgb & 0xFFFFFF;
    for (int i = 0; i < 60 && luminance(out) < 0.62; i++) out = mix(out, 0xFFFFFF, 0.08f);
    return out;
}

bool parseColor(const std::string& text, uint32_t& rgb) {
    if ((text.size() != 7 && text.size() != 4) || text[0] != '#') return false;
    uint32_t value = 0;
    for (size_t i = 1; i < text.size(); i++) {
        const unsigned char c = (unsigned char)std::tolower((unsigned char)text[i]);
        uint32_t digit = 0;
        if (c >= '0' && c <= '9') digit = c - '0';
        else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
        else return false;
        value = value << 4 | digit;
        if (text.size() == 4) value = value << 4 | digit;
    }
    rgb = value;
    return true;
}

std::string colorText(uint32_t rgb) {
    char out[8];
    std::snprintf(out, sizeof out, "#%06X", (unsigned)(rgb & 0xFFFFFF));
    return out;
}

// ---------------------------------------------------------------------------
// The start screen
// ---------------------------------------------------------------------------

const std::vector<Wallpaper>& wallpapers() {
    static const std::vector<Wallpaper> list = {
        {"plain", "Plain", "", false, {0xFBF1FC, 0xD9CBF6}},
        {"aurora", "Aurora", "aurora.jpg", true, {0x0E1B3D, 0x2C7F86}},
        {"lagoon", "Lagoon", "lagoon.jpg", false, {0xBFE8F2, 0xF3F0DC}},
        {"dunes", "Dunes", "dunes.jpg", false, {0xFBDCC4, 0xD98F63}},
        {"hills", "Hills", "hills.jpg", false, {0xDDEFF0, 0x6FA287}},
        {"dusk", "Dusk", "dusk.jpg", true, {0x3A2B63, 0xD8688B}},
        {"night", "Night", "night.jpg", true, {0x0B1026, 0x232C57}},
        {"silk", "Silk", "silk.jpg", false, {0xF4E7F6, 0xD6E2FB}},
    };
    return list;
}

const Wallpaper& wallpaperById(const std::string& id) { return byId(wallpapers(), id); }

const std::vector<Choice>& clocks() {
    static const std::vector<Choice> list = {
        {"digital", "Digital"}, {"big", "Big"},   {"thin", "Thin"},
        {"card", "Card"},       {"analog", "Analog"}, {"date", "Date"}, {"none", "None"},
    };
    return list;
}

std::string clockById(const std::string& id) { return byId(clocks(), id).id; }

const std::vector<StartFont>& startFonts() {
    static const std::vector<StartFont> list = {
        {"system", "System", ""},
        {"round", "Round", "Quicksand, Nunito, 'Varela Round', 'SF Pro Rounded', 'Arial Rounded MT Bold', sans-serif"},
        {"serif", "Serif", "Georgia, 'Noto Serif', 'Liberation Serif', serif"},
        {"mono", "Mono", "'JetBrains Mono', 'SF Mono', Consolas, 'DejaVu Sans Mono', monospace"},
        {"narrow", "Narrow", "'Avenir Next Condensed', 'Arial Narrow', 'Liberation Sans Narrow', sans-serif"},
    };
    return list;
}

const StartFont& startFontById(const std::string& id) { return byId(startFonts(), id); }

static const char* const kDays[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
static const char* const kMonths[] = {"January", "February", "March",     "April",   "May",      "June",
                                      "July",    "August",   "September", "October", "November", "December"};

static std::string two(int n) { return (n < 10 ? "0" : "") + std::to_string(n); }

std::string clockHtml(const StartLook& look) {
    const std::string kind = clockById(look.clock);
    if (kind == "none") return {};
    const int hour = std::clamp(look.now.hour, 0, 23), minute = std::clamp(look.now.minute, 0, 59);
    const std::string h = look.clock24h ? two(hour) : std::to_string(hour % 12 ? hour % 12 : 12);
    const std::string day = kDays[std::clamp(look.now.weekday, 0, 6)];
    const std::string date = std::to_string(look.now.day) + " " + kMonths[std::clamp(look.now.month, 0, 11)];
    const std::string dateLine = "<div class=\"zc-date\" id=\"zc-d\">" + day + ", " + date + "</div>";
    const std::string ampm = look.clock24h ? "" : std::string("<span class=\"zc-ap\" id=\"zc-ap\">") +
                                                      (hour < 12 ? "AM" : "PM") + "</span>";
    const std::string time = "<div class=\"zc-time\"><span id=\"zc-h\">" + h + "</span>:<span id=\"zc-m\">" + two(minute) +
                             "</span>" + ampm + "</div>";

    std::string out = "<div class=\"zc zc-" + kind + "\">";
    if (kind == "digital" || kind == "card") {
        out += time + dateLine;
    } else if (kind == "thin") {
        out += time;
    } else if (kind == "big") {
        out += "<div class=\"zc-stack\" id=\"zc-h\">" + h + "</div><div class=\"zc-stack zc-min\" id=\"zc-m\">" + two(minute) +
               "</div>" + dateLine;
    } else if (kind == "date") {
        out += "<div class=\"zc-day\" id=\"zc-w\">" + day + "</div><div class=\"zc-date\" id=\"zc-dm\">" + date + "</div>";
    } else {   // analog
        out += "<div class=\"zc-face\">";
        // The hours' marks, turned about the middle of the face
        for (int i = 0; i < 12; i++) {
            out += "<div class=\"zc-mark" + std::string(i % 3 == 0 ? " zc-quarter" : "") + "\" style=\"transform:rotate(" +
                   std::to_string(i * 30) + "deg)\"></div>";
        }
        char turn[32];
        std::snprintf(turn, sizeof turn, "%d.%d", (hour % 12) * 30 + minute / 2, minute % 2 ? 5 : 0);
        out += std::string("<div class=\"zc-hand zc-hour\" id=\"zc-hh\" style=\"transform:rotate(") + turn + "deg)\"></div>";
        out += "<div class=\"zc-hand zc-minute\" id=\"zc-mh\" style=\"transform:rotate(" + std::to_string(minute * 6) +
               "deg)\"></div><div class=\"zc-pin\"></div></div>" + dateLine;
    }
    return out + "</div>";
}

/// Keeps the clock right: it wakes once a minute, as the minute changes
static std::string clockScript(const StartLook& look) {
    if (clockById(look.clock) == "none") return {};
    std::string days, months;
    for (const char* d : kDays) days += std::string(days.empty() ? "'" : ",'") + d + "'";
    for (const char* m : kMonths) months += std::string(months.empty() ? "'" : ",'") + m + "'";
    return "<script>(function(){var h24=" + std::string(look.clock24h ? "true" : "false") + ",days=[" + days +
           "],months=[" + months +
           "];"
           "function two(n){return n<10?'0'+n:''+n;}"
           "function put(id,t){var e=document.getElementById(id);if(e&&e.textContent!==t)e.textContent=t;}"
           "function turn(id,d){var e=document.getElementById(id);if(e)e.style.transform='rotate('+d+'deg)';}"
           "function tick(){var n=new Date(),h=n.getHours(),m=n.getMinutes(),day=days[n.getDay()],"
           "date=n.getDate()+' '+months[n.getMonth()];"
           "put('zc-h',h24?two(h):''+(h%12||12));put('zc-m',two(m));put('zc-ap',h<12?'AM':'PM');"
           "put('zc-d',day+', '+date);put('zc-w',day);put('zc-dm',date);"
           "turn('zc-hh',(h%12)*30+m/2);turn('zc-mh',m*6);"
           "setTimeout(tick,(60-n.getSeconds())*1000+50);}"
           "tick();})();</script>";
}

static std::string startStyles(const StartLook& look) {
    std::string css;
    const bool pictured = !look.wallpaperUrl.empty();
    const std::string ink = pictured && look.lightText ? "#FFFFFF" : "#241C2E";
    if (pictured) {
        css += "body{background-color:" + colorText(look.underWallpaper) + ";background-image:url(\"" + look.wallpaperUrl +
               "\");background-size:cover;background-position:center;background-repeat:no-repeat;color:" + ink + "}\n";
        // Fields and tiles become light glass on the picture
        css += ".search-pill{background:rgba(255,255,255,0.86)}.search-input{background:transparent;color:#1B1B1F}\n";
        css += ".search-input::placeholder{color:#5E5168}\n";
        css += ".tile{color:" + ink + "}.tile:hover{background:" +
               (look.lightText ? "rgba(255,255,255,0.18)" : "rgba(255,255,255,0.55)") + "}\n";
        css += ".tile-icon{background:rgba(255,255,255,0.9)}\n";
        if (look.lightText) css += "body{text-shadow:0 1px 4px rgba(0,0,0,0.6)}.search-input,.restore-link{text-shadow:none}\n";
    }
    if (!look.fontCss.empty()) css += "body,.search-input{font-family:" + look.fontCss + "}\n";
    css += ".zc{width:100%;margin:0 0 32px 0;text-align:center}"
           ".zc-time{font-size:72px;line-height:80px;font-weight:600}"
           ".zc-ap{font-size:22px;font-weight:600;margin-left:8px}"
           ".zc-date{font-size:18px;line-height:26px;font-weight:700}\n";
    css += ".zc-big .zc-stack{font-size:132px;line-height:118px;font-weight:700}.zc-big .zc-min{opacity:0.62}"
           ".zc-big .zc-date{margin-top:18px}\n";
    css += ".zc-thin .zc-time{font-size:96px;line-height:104px;font-weight:300}\n";
    css += ".zc-card{width:300px;margin:0 auto 32px auto;padding:20px 24px;border-radius:26px;"
           "background:rgba(255,255,255,0.72);border:1px solid rgba(255,255,255,0.9);color:#241C2E;text-shadow:none}"
           ".zc-card .zc-time{font-size:54px;line-height:60px}\n";
    css += ".zc-day{font-size:64px;line-height:74px;font-weight:700}\n";
    // The face is 160px; marks and hands turn about its middle (80, 80)
    css += ".zc-face{position:relative;width:160px;height:160px;margin:0 auto 16px auto;border-radius:80px;"
           "background:rgba(255,255,255,0.82)}"
           ".zc-mark{position:absolute;left:79px;top:8px;width:2px;height:8px;background:#8A7F96;transform-origin:1px 72px}"
           ".zc-quarter{height:13px;background:#241C2E}"
           ".zc-hand{position:absolute;border-radius:3px;background:#241C2E}"
           ".zc-hour{left:77px;top:40px;width:6px;height:44px;transform-origin:3px 40px}"
           ".zc-minute{left:78px;top:20px;width:4px;height:64px;transform-origin:2px 60px}"
           ".zc-pin{position:absolute;left:75px;top:75px;width:10px;height:10px;border-radius:5px;background:#7C4DEB}\n";
    css += ".zc-customize{position:fixed;right:20px;bottom:18px;padding:9px 16px;border-radius:18px;font-size:13px;"
           "font-weight:600;color:#241C2E;background:rgba(255,255,255,0.72);text-decoration:none;text-shadow:none}"
           ".zc-customize:hover{background:#FFFFFF}\n";
    return "<style>\n" + css + "</style>";
}

static size_t findTag(const std::string& html, const std::string& tag) {
    std::string lowered = html;
    std::transform(lowered.begin(), lowered.end(), lowered.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return lowered.find(tag);
}

std::string customizeStartPage(std::string html, const StartLook& look) {
    const size_t head = findTag(html, "</head");
    size_t body = findTag(html, "<body");
    if (head == std::string::npos || body == std::string::npos || head > body) return html;
    // From the end of the page to its start, so the places found stay right
    const std::string button = "<a class=\"zc-customize\" href=\"zepra://customize\">Customize</a>";
    const size_t end = findTag(html, "</body");
    const std::string tail = button + clockScript(look);
    if (end != std::string::npos && end > body) html.insert(end, tail);
    else html += tail;

    static const std::string marker = "<!--zepra:clock-->";
    const std::string clock = clockHtml(look);
    if (size_t at = html.find(marker); at != std::string::npos && at > body) {
        html.replace(at, marker.size(), clock);
    } else if (size_t open = html.find('>', body); open != std::string::npos) {
        html.insert(open + 1, clock);
    }
    html.insert(head, startStyles(look));
    // The built-in logo is violet; on a dark picture its white twin
    if (!look.wallpaperUrl.empty() && look.lightText) {
        static const std::string logo = "\"img/logo.svg\"";
        if (size_t at = html.find(logo); at != std::string::npos) html.replace(at, logo.size(), "\"img/logo-light.svg\"");
    }
    return html;
}

}  // namespace ZepraBrowser::Appearance
