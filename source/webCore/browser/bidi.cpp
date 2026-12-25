// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * bidi.cpp - Writing directions and small capitals (see bidi.h)
 */

#include "bidi.h"

#include "css_utils.h"

#include <algorithm>

namespace ZepraBrowser {

namespace {

uint32_t decode(const std::string& s, size_t& i) {
    const unsigned char lead = (unsigned char)s[i];
    const size_t n = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
    if (n == 1 || i + n > s.size()) { i++; return lead; }
    uint32_t c = lead & (0x7Fu >> n);
    for (size_t k = 1; k < n; k++) c = (c << 6) | ((unsigned char)s[i + k] & 0x3F);
    i += n;
    return c;
}

bool isMark(uint32_t c) {
    return (c >= 0x300 && c <= 0x36F) || (c >= 0x591 && c <= 0x5BD) || c == 0x5BF || (c >= 0x5C1 && c <= 0x5C7) ||
           (c >= 0x610 && c <= 0x61A) || (c >= 0x64B && c <= 0x65F) || c == 0x670 || (c >= 0x6D6 && c <= 0x6ED) ||
           c == 0x200C || c == 0x200D || (c >= 0xFE00 && c <= 0xFE0F);
}

bool isSeparator(uint32_t c) { return c == '.' || c == ',' || c == ':' || c == '/' || c == '+' || c == '-' || c == 0xA0; }

}  // namespace

BidiClass bidiClassOf(uint32_t c) {
    if ((c >= '0' && c <= '9') || (c >= 0x660 && c <= 0x669) || (c >= 0x6F0 && c <= 0x6F9)) return BidiClass::Number;
    if (c == 0x200F || c == 0x61C || (c >= 0x590 && c <= 0x8FF) || (c >= 0xFB1D && c <= 0xFDFF) ||
        (c >= 0xFE70 && c <= 0xFEFE) || (c >= 0x10800 && c <= 0x10FFF) || (c >= 0x1E800 && c <= 0x1EFFF))
        return BidiClass::Right;
    if (c < 0x80) return (c | 32) - 'a' < 26u ? BidiClass::Left : BidiClass::Neutral;
    if (c < 0xC0) return c == 0xAA || c == 0xB5 || c == 0xBA ? BidiClass::Left : BidiClass::Neutral;
    if (c == 0xD7 || c == 0xF7 || (c >= 0x2B9 && c <= 0x2BA)) return BidiClass::Neutral;
    // Punctuation, symbols, arrows, box drawing, dingbats, CJK punctuation
    if ((c >= 0x2010 && c <= 0x2070) || (c >= 0x2080 && c <= 0x208E) || (c >= 0x20A0 && c <= 0x20CF) ||
        (c >= 0x2190 && c <= 0x2335) || (c >= 0x237B && c <= 0x2394) || (c >= 0x2396 && c <= 0x249B) ||
        (c >= 0x24EA && c <= 0x27FF) || (c >= 0x2900 && c <= 0x2BFF) || (c >= 0x3001 && c <= 0x3004) ||
        (c >= 0x3008 && c <= 0x3020) || (c >= 0xFF01 && c <= 0xFF20) || (c >= 0x1F000 && c <= 0x1FAFF) || c == 0x2000 ||
        (c > 0x2000 && c <= 0x200A) || c == 0x3000)
        return BidiClass::Neutral;
    return BidiClass::Left;
}

bool hasRightToLeft(const std::string& text) {
    for (size_t i = 0; i < text.size();) {
        if ((unsigned char)text[i] < 0xD6) { i++; continue; }  // nothing before U+0590
        if (bidiClassOf(decode(text, i)) == BidiClass::Right) return true;
    }
    return false;
}

std::vector<BidiSpan> bidiSpans(const std::string& text, size_t start, size_t length) {
    std::vector<BidiSpan> spans;
    const size_t end = std::min(text.size(), start + length);
    for (size_t i = start; i < end;) {
        const size_t from = i;
        const uint32_t c = decode(text, i);
        BidiClass kind = bidiClassOf(c);
        if (!spans.empty()) {
            BidiSpan& last = spans.back();
            if (isMark(c)) kind = last.kind;
            // One separator between two digits
            if (last.kind == BidiClass::Number && isSeparator(c) && i < end) {
                size_t next = i;
                if (bidiClassOf(decode(text, next)) == BidiClass::Number) kind = BidiClass::Number;
            }
            if (last.kind == kind) {
                last.length = i - last.start;
                continue;
            }
        }
        spans.push_back({from, i - from, kind});
    }
    return spans;
}

std::vector<int> bidiLevels(const std::vector<BidiClass>& kinds, int base) {
    const BidiClass embedding = base & 1 ? BidiClass::Right : BidiClass::Left;
    std::vector<BidiClass> resolved = kinds;
    BidiClass strong = embedding;
    for (BidiClass& kind : resolved) {
        if (kind == BidiClass::Left || kind == BidiClass::Right) strong = kind;
        else if (kind == BidiClass::Number && strong == BidiClass::Left) kind = BidiClass::Left;
    }
    // Neutrals between two of one direction go with them; numbers count as
    // right to left here
    auto side = [](BidiClass kind) { return kind == BidiClass::Number ? BidiClass::Right : kind; };
    for (size_t i = 0; i < resolved.size();) {
        if (resolved[i] != BidiClass::Neutral) { i++; continue; }
        size_t end = i;
        while (end < resolved.size() && resolved[end] == BidiClass::Neutral) end++;
        const BidiClass before = i ? side(resolved[i - 1]) : embedding;
        const BidiClass after = end < resolved.size() ? side(resolved[end]) : embedding;
        for (; i < end; i++) resolved[i] = before == after ? before : embedding;
    }
    std::vector<int> levels;
    levels.reserve(resolved.size());
    for (BidiClass kind : resolved) {
        if (base & 1) levels.push_back(kind == BidiClass::Right ? base : base + 1);
        else levels.push_back(kind == BidiClass::Left ? base : kind == BidiClass::Right ? base + 1 : base + 2);
    }
    return levels;
}

std::vector<size_t> visualOrder(const std::vector<int>& levels) {
    std::vector<size_t> order(levels.size());
    for (size_t i = 0; i < order.size(); i++) order[i] = i;
    int highest = 0, lowestOdd = 1 << 20;
    for (int level : levels) {
        highest = std::max(highest, level);
        if (level & 1) lowestOdd = std::min(lowestOdd, level);
    }
    for (int level = highest; level >= lowestOdd; level--) {
        for (size_t i = 0; i < order.size();) {
            if (levels[order[i]] < level) { i++; continue; }
            size_t end = i;
            while (end < order.size() && levels[order[end]] >= level) end++;
            std::reverse(order.begin() + (std::ptrdiff_t)i, order.begin() + (std::ptrdiff_t)end);
            i = end;
        }
    }
    return order;
}

std::string reversedText(const std::string& text) {
    static const char* const kPairs[] = {"(", ")", "[", "]", "{", "}", "<", ">", "«", "»", "‹", "›"};
    std::vector<std::string> characters;
    for (size_t i = 0; i < text.size();) {
        const size_t from = i;
        const uint32_t c = decode(text, i);
        std::string one = text.substr(from, i - from);
        if (isMark(c) && !characters.empty()) { characters.back() += one; continue; }
        for (size_t k = 0; k < std::size(kPairs); k++) {
            if (one == kPairs[k]) { one = kPairs[k ^ 1]; break; }
        }
        characters.push_back(std::move(one));
    }
    std::string out;
    for (size_t i = characters.size(); i-- > 0;) out += characters[i];
    return out;
}

std::string visualText(const std::string& text, bool rtl) {
    const std::vector<BidiSpan> spans = bidiSpans(text, 0, text.size());
    std::vector<BidiClass> kinds;
    for (const BidiSpan& span : spans) kinds.push_back(span.kind);
    const std::vector<int> levels = bidiLevels(kinds, rtl ? 1 : 0);
    std::string out;
    for (size_t i : visualOrder(levels)) {
        const std::string part = text.substr(spans[i].start, spans[i].length);
        out += spans[i].kind == BidiClass::Neutral && (levels[i] & 1) ? reversedText(part) : part;
    }
    return out;
}

std::vector<CapsSegment> capsSegments(const std::string& text, bool lower, bool upper) {
    std::vector<CapsSegment> out;
    for (size_t i = 0; i < text.size();) {
        const size_t from = i;
        decode(text, i);
        std::string one = text.substr(from, i - from);
        std::string capital = applyTextTransform(one, "uppercase");
        bool small = false;
        if (capital != one) small = lower;
        else if (upper) small = applyTextTransform(one, "lowercase") != one;
        if (small) one = std::move(capital);
        if (out.empty() || out.back().small != small) out.push_back({"", small});
        out.back().text += one;
    }
    return out;
}

}  // namespace ZepraBrowser
