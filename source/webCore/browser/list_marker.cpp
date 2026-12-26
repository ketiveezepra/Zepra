// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * list_marker.cpp - Counter styles and bullet geometry (see list_marker.h)
 */

#include "list_marker.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <unordered_map>

namespace ZepraBrowser {

namespace {

void appendUtf8(uint32_t c, std::string& out) {
    if (c < 0x80) out += (char)c;
    else if (c < 0x800) { out += (char)(0xC0 | (c >> 6)); out += (char)(0x80 | (c & 0x3F)); }
    else { out += (char)(0xE0 | (c >> 12)); out += (char)(0x80 | ((c >> 6) & 0x3F)); out += (char)(0x80 | (c & 0x3F)); }
}

// Letters as digits without a zero: a ... z, aa, ab, ...
std::string alphabetic(int value, const char32_t* letters, int count) {
    std::string out;
    while (value > 0) {
        value--;
        std::string letter;
        appendUtf8(letters[value % count], letter);
        out.insert(0, letter);
        value /= count;
    }
    return out;
}

std::string roman(int value, bool upper) {
    static const struct { int value; const char* lower; const char* upper; } kParts[] = {
        {1000, "m", "M"}, {900, "cm", "CM"}, {500, "d", "D"}, {400, "cd", "CD"}, {100, "c", "C"},
        {90, "xc", "XC"}, {50, "l", "L"},    {40, "xl", "XL"}, {10, "x", "X"},   {9, "ix", "IX"},
        {5, "v", "V"},    {4, "iv", "IV"},   {1, "i", "I"}};
    std::string out;
    for (const auto& part : kParts)
        for (; value >= part.value; value -= part.value) out += upper ? part.upper : part.lower;
    return out;
}

// The digit 0 of the positional systems other than decimal
uint32_t zeroDigit(const std::string& style) {
    static const std::unordered_map<std::string, uint32_t> kZeros = {
        {"arabic-indic", 0x660}, {"persian", 0x6F0},   {"urdu", 0x6F0},      {"devanagari", 0x966},
        {"bengali", 0x9E6},      {"gurmukhi", 0xA66},  {"gujarati", 0xAE6},  {"oriya", 0xB66},
        {"tamil", 0xBE6},        {"telugu", 0xC66},    {"kannada", 0xCE6},   {"malayalam", 0xD66},
        {"thai", 0xE50},         {"lao", 0xED0},       {"tibetan", 0xF20},   {"myanmar", 0x1040},
        {"khmer", 0x17E0},       {"cambodian", 0x17E0}, {"mongolian", 0x1810}};
    auto found = kZeros.find(style);
    return found == kZeros.end() ? 0 : found->second;
}

}  // namespace

MarkerSymbol markerSymbolOf(const std::string& type) {
    return type == "disc" ? MarkerSymbol::Disc : type == "circle" ? MarkerSymbol::Circle
         : type == "square" ? MarkerSymbol::Square : MarkerSymbol::Text;
}

std::string counterText(const std::string& style, int value) {
    if (value > 0) {
        static const char32_t kLower[] = U"abcdefghijklmnopqrstuvwxyz", kUpper[] = U"ABCDEFGHIJKLMNOPQRSTUVWXYZ";
        static const char32_t kGreek[] = U"αβγδεζηθικλμνξοπρστυφχψω";
        if (style == "lower-alpha" || style == "lower-latin") return alphabetic(value, kLower, 26);
        if (style == "upper-alpha" || style == "upper-latin") return alphabetic(value, kUpper, 26);
        if (style == "lower-greek") return alphabetic(value, kGreek, 24);
        if (value <= 3999 && (style == "lower-roman" || style == "upper-roman"))
            return roman(value, style == "upper-roman");
    }
    const long long magnitude = std::llabs((long long)value);
    std::string digits = std::to_string(magnitude);
    if (style == "decimal-leading-zero" && magnitude < 10) digits.insert(0, "0");
    if (const uint32_t zero = zeroDigit(style)) {
        std::string own;
        for (char d : digits) appendUtf8(zero + (uint32_t)(d - '0'), own);
        digits = own;
    }
    return value < 0 ? "-" + digits : digits;
}

BulletBox bulletBox(float ascent) {
    const int a = (int)ascent;
    BulletBox b;
    b.size = (float)((a * 2 / 3 + 1) / 2);
    b.top = (float)(3 * (a - a * 2 / 3) / 2);
    b.outside = (float)(a * 2 / 3 + 7);
    return b;
}

bool rasterizeBullet(MarkerSymbol symbol, float size, uint32_t color, uint8_t alpha, std::vector<uint8_t>& rgba) {
    const int side = (int)size + 2;
    if (symbol == MarkerSymbol::Text || size <= 0) return false;
    rgba.resize((size_t)side * side * 4);
    const float middle = (float)side / 2, radius = size / 2;
    for (int y = 0; y < side; y++) {
        for (int x = 0; x < side; x++) {
            const float dx = std::fabs((float)x + 0.5f - middle), dy = std::fabs((float)y + 0.5f - middle);
            const float away = std::hypot(dx, dy);
            float inside = symbol == MarkerSymbol::Disc ? radius - away + 0.5f
                         : symbol == MarkerSymbol::Circle ? 1 - std::fabs(away - radius)  // a 1px stroke
                         : radius - std::max(dx, dy) + 0.5f;
            uint8_t* o = &rgba[((size_t)y * side + x) * 4];
            o[0] = (uint8_t)(color >> 16);
            o[1] = (uint8_t)(color >> 8);
            o[2] = (uint8_t)color;
            o[3] = (uint8_t)std::lround(std::clamp(inside, 0.0f, 1.0f) * alpha);
        }
    }
    return true;
}

}  // namespace ZepraBrowser
