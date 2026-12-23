// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#include "text_fit.hpp"

#include <cstdint>
#include <vector>

namespace ZepraBrowser::TextFit {

size_t codepointStart(const std::string& s, size_t pos) {
    if (pos >= s.size()) return s.size();
    size_t start = pos;
    // At most 3 continuation bytes follow a lead byte
    while (start > 0 && pos - start < 3 && isContinuation((unsigned char)s[start])) --start;
    if (isContinuation((unsigned char)s[start])) return pos;   // stray bytes: each is its own unit
    // The lead byte must reach `pos`: a sequence of n bytes covers start..start+n-1
    unsigned char lead = (unsigned char)s[start];
    size_t len = lead < 0x80 ? 1 : (lead >> 5) == 0x6 ? 2 : (lead >> 4) == 0xE ? 3 : (lead >> 3) == 0x1E ? 4 : 1;
    return pos < start + len ? start : pos;
}

size_t prevBoundary(const std::string& s, size_t pos) {
    if (pos == 0) return 0;
    if (pos > s.size()) pos = s.size();
    return codepointStart(s, pos - 1);
}

size_t nextBoundary(const std::string& s, size_t pos) {
    if (pos >= s.size()) return s.size();
    size_t i = pos + 1;
    while (i < s.size() && codepointStart(s, i) != i) ++i;
    return i;
}

std::string prefixWithin(const std::string& s, size_t maxBytes) {
    if (maxBytes >= s.size()) return s;
    return s.substr(0, codepointStart(s, maxBytes));
}

std::string fit(const std::string& s, float maxW, const Measure& measure, const std::string& ellipsis) {
    if (maxW <= 0 || s.empty()) return maxW <= 0 ? std::string() : s;
    if (measure(s) <= maxW) return s;
    if (measure(ellipsis) > maxW) return {};
    // Every place the string may be cut, then the longest prefix that fits
    std::vector<size_t> cuts;
    for (size_t i = 0; i < s.size(); i = nextBoundary(s, i)) cuts.push_back(i);
    auto candidate = [&](size_t cut) {
        std::string head = s.substr(0, cut);
        while (!head.empty() && (head.back() == ' ' || head.back() == '\t')) head.pop_back();
        return head + ellipsis;
    };
    size_t lo = 0, hi = cuts.size() - 1;   // cuts[0] == 0 always fits (the ellipsis alone)
    while (lo < hi) {
        size_t mid = lo + (hi - lo + 1) / 2;
        if (measure(candidate(cuts[mid])) <= maxW) lo = mid;
        else hi = mid - 1;
    }
    return lo == 0 ? ellipsis : candidate(cuts[lo]);
}

std::string cleanDisplayText(const std::string& s) {
    static const char kReplacement[] = "\xEF\xBF\xBD";
    std::string out;
    out.reserve(s.size());
    bool pendingSpace = false;
    auto emit = [&](const char* bytes, size_t n) {
        if (pendingSpace && !out.empty()) out += ' ';
        pendingSpace = false;
        out.append(bytes, n);
    };
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) {
            if (c <= 0x20 || c == 0x7F) pendingSpace = true;
            else emit(&s[i], 1);
            ++i;
            continue;
        }
        size_t len = 0;
        uint32_t cp = 0;
        if ((c >> 5) == 0x6) { len = 2; cp = c & 0x1F; }
        else if ((c >> 4) == 0xE) { len = 3; cp = c & 0x0F; }
        else if ((c >> 3) == 0x1E) { len = 4; cp = c & 0x07; }
        bool ok = len != 0 && i + len <= s.size();
        for (size_t k = 1; ok && k < len; ++k) {
            unsigned char cc = (unsigned char)s[i + k];
            if (!isContinuation(cc)) ok = false;
            else cp = (cp << 6) | (cc & 0x3F);
        }
        // Overlong forms, UTF-16 surrogates and code points past U+10FFFF are invalid
        if (ok) {
            static const uint32_t kMin[] = {0, 0, 0x80, 0x800, 0x10000};
            if (cp < kMin[len] || (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) ok = false;
        }
        if (!ok) {
            emit(kReplacement, 3);
            ++i;
            continue;
        }
        // C1 controls and the no-break and line/paragraph separators read as spaces
        if ((cp >= 0x80 && cp < 0xA0) || cp == 0xA0 || cp == 0x2028 || cp == 0x2029) pendingSpace = true;
        else emit(&s[i], len);
        i += len;
    }
    return out;
}

static void appendUtf8(std::string& out, uint32_t cp) {
    if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
    if (cp < 0x80) {
        out += (char)cp;
    } else if (cp < 0x800) {
        out += (char)(0xC0 | (cp >> 6));
        out += (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += (char)(0xE0 | (cp >> 12));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    } else {
        out += (char)(0xF0 | (cp >> 18));
        out += (char)(0x80 | ((cp >> 12) & 0x3F));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    }
}

std::string decodeBasicEntities(const std::string& s) {
    if (s.find('&') == std::string::npos) return s;
    static const struct { const char* name; uint32_t cp; } kNamed[] = {
        {"amp", '&'}, {"lt", '<'}, {"gt", '>'}, {"quot", '"'}, {"apos", '\''}, {"nbsp", 0xA0},
        {"ndash", 0x2013}, {"mdash", 0x2014}, {"middot", 0xB7}, {"bull", 0x2022}, {"hellip", 0x2026},
        {"rsquo", 0x2019}, {"lsquo", 0x2018}, {"rdquo", 0x201D}, {"ldquo", 0x201C}, {"copy", 0xA9},
        {"reg", 0xAE}, {"trade", 0x2122}, {"raquo", 0xBB}, {"laquo", 0xAB},
    };
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        if (s[i] != '&') { out += s[i++]; continue; }
        size_t semi = s.find(';', i + 1);
        if (semi == std::string::npos || semi - i > 12) { out += s[i++]; continue; }
        std::string ref = s.substr(i + 1, semi - i - 1);
        bool done = false;
        if (ref.size() >= 2 && ref[0] == '#') {
            bool hex = ref[1] == 'x' || ref[1] == 'X';
            const std::string digits = ref.substr(hex ? 2 : 1);
            uint32_t cp = 0;
            bool ok = !digits.empty() && digits.size() <= 7;
            for (char c : digits) {
                if (!ok) break;
                int d = c >= '0' && c <= '9' ? c - '0'
                      : hex && c >= 'a' && c <= 'f' ? c - 'a' + 10
                      : hex && c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
                if (d < 0) ok = false;
                else cp = cp * (hex ? 16 : 10) + (uint32_t)d;
            }
            if (ok) { appendUtf8(out, cp); done = true; }
        } else {
            for (const auto& n : kNamed) {
                if (ref == n.name) { appendUtf8(out, n.cp); done = true; break; }
            }
        }
        if (done) i = semi + 1;
        else out += s[i++];
    }
    return out;
}

} // namespace ZepraBrowser::TextFit
