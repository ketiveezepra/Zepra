// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#include "page_find.hpp"

#include <algorithm>
#include <cmath>

namespace ZepraBrowser::Find {

using Selection::Point;
using Selection::Run;

namespace {

/// One character of the page's text, folded, and the range it came from
struct Char {
    char32_t c;
    Point from, to;
};

/// Decodes the UTF-8 character at `i` and moves past it; a stray byte is itself
char32_t nextChar(const std::string& s, size_t& i) {
    unsigned char lead = (unsigned char)s[i];
    size_t n = lead < 0xC0 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
    if (n == 1 || i + n > s.size()) {
        i++;
        return lead;
    }
    char32_t c = lead & (0xFF >> (n + 1));
    for (size_t k = 1; k < n; k++) c = (c << 6) | ((unsigned char)s[i + k] & 0x3F);
    i += n;
    return c;
}

char32_t fold(char32_t c) {
    if (c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == 0xA0 || c == 0x202F || (c >= 0x2000 && c <= 0x200A)) return ' ';
    if (c >= 'A' && c <= 'Z') return c + 32;
    if (c < 0xC0) return c;
    if (c <= 0xDE) return c == 0xD7 ? c : c + 32;
    if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E)) return (c & 1) ? c + 1 : c;
    if ((c >= 0x100 && c <= 0x12F) || (c >= 0x132 && c <= 0x137) || (c >= 0x14A && c <= 0x177)) return c | 1;
    if (c >= 0x391 && c <= 0x3A9) return c + 32;
    if (c == 0x3C2) return 0x3C3;   // final sigma
    if (c >= 0x400 && c <= 0x40F) return c + 80;
    if (c >= 0x410 && c <= 0x42F) return c + 32;
    return c;
}

constexpr char32_t kBlockEnd = '\n';   // fold() never gives it, so no query matches it

std::vector<Char> foldedText(const std::vector<Run>& runs) {
    std::vector<Char> out;
    auto addSpace = [&](Point from, Point to) {
        if (!out.empty() && out.back().c != ' ') out.push_back({' ', from, to});
    };
    for (int n = 0; n < (int)runs.size(); n++) {
        const Run& run = runs[n];
        if (n > 0) {
            // As textBetween() joins runs: a new line of another block ends
            // the text, a wrapped line or a gap on one line is a space
            const Run& prev = runs[n - 1];
            Point before{n - 1, prev.text.size()}, after{n, 0};
            bool sameLine = std::fabs(run.y - prev.y) < std::min(run.h, prev.h) * 0.5f;
            if (!sameLine && run.block != prev.block) out.push_back({kBlockEnd, before, after});
            else if (!sameLine || run.x > prev.x + prev.w + 0.5f) addSpace(before, after);
        }
        for (size_t i = 0; i < run.text.size();) {
            Point from{n, i};
            char32_t c = fold(nextChar(run.text, i));
            if (c == 0xAD || c == 0x200B) continue;   // soft hyphen, zero-width space
            if (c == ' ') addSpace(from, {n, i});
            else out.push_back({c, from, {n, i}});
        }
    }
    return out;
}

}  // namespace

std::vector<Match> findAll(const std::vector<Run>& runs, const std::string& query) {
    std::u32string wanted;
    for (size_t i = 0; i < query.size();) {
        char32_t c = fold(nextChar(query, i));
        if (c != ' ' || wanted.empty() || wanted.back() != ' ') wanted += c;
    }
    std::vector<Match> matches;
    if (wanted.empty() || wanted == U" ") return matches;
    const std::vector<Char> text = foldedText(runs);
    for (size_t i = 0; i + wanted.size() <= text.size();) {
        size_t k = 0;
        while (k < wanted.size() && text[i + k].c == wanted[k]) k++;
        if (k < wanted.size()) {
            i++;
            continue;
        }
        matches.push_back({text[i].from, text[i + k - 1].to});
        i += k;
    }
    return matches;
}

}  // namespace ZepraBrowser::Find
