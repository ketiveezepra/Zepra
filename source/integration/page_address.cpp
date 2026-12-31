// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_address.cpp
 * @brief Addresses and lines from a page process, made fit to show
 */

#include "page_address.hpp"

#include "broker/frame_registry.hpp"
#include "idn.hpp"
#include "page_messages.hpp"
#include "scripting/page_url.hpp"
#include "security_policy.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string_view>
#include <utility>

namespace ZepraBrowser {

namespace {

/// The character at `at` and its length. Of bytes that are no UTF-8 each counts as one.
uint32_t characterAt(std::string_view text, size_t at, size_t& length) {
    const auto byte = [&](size_t i) { return static_cast<uint32_t>(static_cast<unsigned char>(text[i])); };
    const uint32_t first = byte(at);
    length = first >= 0xF0 ? 4 : first >= 0xE0 ? 3 : first >= 0xC0 ? 2 : 1;
    if (length == 1 || at + length > text.size()) {
        length = 1;
        return first;
    }
    uint32_t value = first & (0x7Fu >> length);
    for (size_t i = 1; i < length; ++i) value = value << 6 | (byte(at + i) & 0x3F);
    return value;
}

bool isControl(uint32_t c) { return c < 0x20 || (c >= 0x7F && c <= 0x9F) || c == 0x2028 || c == 0x2029; }

/// Spaces, and what is not seen but changes how the rest is read (Unicode's
/// Default_Ignorable_Code_Point, and the empty letters of Braille and Hangul)
bool isBlankOrMark(uint32_t c) {
    constexpr std::pair<uint32_t, uint32_t> kUnseen[] = {
        {' ', ' '},         {0xA0, 0xA0},       {0xAD, 0xAD},       {0x34F, 0x34F},     {0x61C, 0x61C},     {0x115F, 0x1160},
        {0x1680, 0x1680},   {0x17B4, 0x17B5},   {0x180B, 0x180F},   {0x2000, 0x200F},   {0x202A, 0x202F},   {0x205F, 0x206F},
        {0x2800, 0x2800},   {0x3000, 0x3000},   {0x3164, 0x3164},   {0xFE00, 0xFE0F},   {0xFEFF, 0xFEFF},   {0xFFA0, 0xFFA0},
        {0xFFF0, 0xFFFB},   {0x1BCA0, 0x1BCA3}, {0x1D173, 0x1D17A}, {0xE0000, 0xE0FFF}};
    return std::any_of(std::begin(kUnseen), std::end(kUnseen), [c](const auto& range) { return c >= range.first && c <= range.second; });
}

bool isHostCharacter(char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_';
}

/// Whether its labels and all of it can be as short as DNS wants. Asked before
/// Idn::toAscii(), whose time grows with the square of a label's length.
bool hostMayFit(const std::string& host) {
    size_t label = 0, all = 0;
    for (const char c : host) {
        if ((static_cast<unsigned char>(c) & 0xC0) == 0x80) continue;   // (inside a character)
        label = c == '.' ? 0 : label + 1;
        if (label > 63 || ++all > 254) return false;
    }
    return true;
}

} // namespace

// Letters that are seen stay as they are: location.href in the page does not
// encode them either, and both sides compare addresses.
std::optional<std::string> browserUrl(const std::string& text) {
    // PageUrl takes every backslash for a slash; in a query it is only a character
    std::string prepared = text.substr(0, text.find_first_of("?#"));
    for (const char c : std::string_view(text).substr(prepared.size())) prepared += c == '\\' ? "%5C" : std::string(1, c);

    Zepra::WebCore::PageUrl url = Zepra::WebCore::PageUrl::parse(prepared);
    if (!url.valid) return std::nullopt;
    url.username.clear();
    url.password.clear();
    const bool web = url.protocol == "http:" || url.protocol == "https:";
    if (web) {
        if (url.port == "0" || url.port.size() > 5 || (!url.port.empty() && std::stoi(url.port) > 65535)) return std::nullopt;
        if (url.hostname.front() != '[') {   // (PageUrl has checked an IPv6 address)
            if (!hostMayFit(url.hostname)) return std::nullopt;
            url.hostname = Zepra::Networking::Idn::toAscii(url.hostname);
            if (url.hostname.empty() || !std::all_of(url.hostname.begin(), url.hostname.end(), isHostCharacter))
                return std::nullopt;
        }
    }

    const std::string whole = url.href();
    std::string out;
    out.reserve(whole.size());
    for (size_t at = 0, length = 0; at < whole.size(); at += length) {
        const uint32_t c = characterAt(whole, at, length);
        const bool stray = length == 1 && c >= 0x80;
        if (!stray && !isControl(c) && !isBlankOrMark(c)) {
            out.append(whole, at, length);
            continue;
        }
        for (size_t i = 0; i < length; ++i) {
            const auto byte = static_cast<unsigned char>(whole[at + i]);
            out += {'%', "0123456789ABCDEF"[byte >> 4], "0123456789ABCDEF"[byte & 15]};
        }
    }
    if (out.size() > Zepra::PageProcess::kMostUrl || (web && !Broker::hostIsUnambiguous(out))) return std::nullopt;
    return out;
}

std::string plainLine(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (size_t at = 0, length = 0; at < text.size(); at += length) {
        if (!isControl(characterAt(text, at, length))) out.append(text, at, length);
        else out += ' ';
    }
    return out;
}

} // namespace ZepraBrowser
