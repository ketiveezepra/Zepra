// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file regex_unicode.cpp
 * @brief Unicode data of the regex engine: case mappings and property sets
 */

#include "regex/regex_unicode.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <utility>

namespace Zepra::Regex::Unicode {

namespace {

struct CasePair {
    uint32_t from;
    uint32_t to;
};

// What a property name stands for; the values the generator writes
enum PropertyKind : uint8_t { kGeneralCategory = 0, kBinary = 1, kScript = 2, kScriptExtensions = 3 };

struct PropertyEntry {
    const char* name;
    uint8_t kind;
    uint32_t offset;  // into kPropertyData
    uint32_t count;   // ranges
};

struct StringPropertyEntry {
    const char* name;
    uint32_t offset;  // into kStringData
    uint32_t count;   // strings
};

#include "regex/regex_unicode_data.inc"

// One LEB128 number of `data` at `at`, which moves past it
uint32_t readNumber(const uint8_t* data, size_t& at) {
    uint32_t value = 0;
    for (int shift = 0;; shift += 7) {
        const uint8_t byte = data[at++];
        value |= static_cast<uint32_t>(byte & 0x7F) << shift;
        if (!(byte & 0x80)) return value;
    }
}

template <size_t N>
char32_t mapped(const CasePair (&table)[N], char32_t c) {
    const CasePair* end = table + N;
    const CasePair* found = std::lower_bound(table, end, c, [](const CasePair& pair, char32_t code) {
        return pair.from < code;
    });
    return found != end && found->from == c ? static_cast<char32_t>(found->to) : c;
}

// A case table turned round: (canonical form, a code point that maps to it),
// sorted, so that the code points of one canonical form are neighbours
template <size_t N>
std::vector<CasePair> reversed(const CasePair (&table)[N]) {
    std::vector<CasePair> out;
    out.reserve(N);
    for (const CasePair& pair : table) out.push_back({pair.to, pair.from});
    std::sort(out.begin(), out.end(), [](const CasePair& a, const CasePair& b) {
        return a.from != b.from ? a.from < b.from : a.to < b.to;
    });
    return out;
}

const std::vector<CasePair>& sourcesByCanonical(bool unicode) {
    static const std::vector<CasePair> fold = reversed(kSimpleFold);
    static const std::vector<CasePair> upper = reversed(kLegacyUpper);
    return unicode ? fold : upper;
}

bool contains(const std::vector<CharRange>& ranges, char32_t c) {
    auto after = std::upper_bound(ranges.begin(), ranges.end(), c, [](char32_t code, const CharRange& range) {
        return code < range.lo;
    });
    return after != ranges.begin() && std::prev(after)->hi >= c;
}

const PropertyEntry* findProperty(uint8_t kind, std::string_view name) {
    const PropertyEntry* end = std::end(kProperties);
    const PropertyEntry* found = std::lower_bound(std::begin(kProperties), end, std::pair(kind, name),
        [](const PropertyEntry& entry, const std::pair<uint8_t, std::string_view>& key) {
            if (entry.kind != key.first) return entry.kind < key.first;
            return std::string_view(entry.name) < key.second;
        });
    return found != end && found->kind == kind && name == found->name ? found : nullptr;
}

} // namespace

char32_t simpleFold(char32_t c) {
    if (c < 0x80) return (c >= 'A' && c <= 'Z') ? c + 32 : c;
    return mapped(kSimpleFold, c);
}

char32_t legacyUpper(char32_t c) {
    if (c < 0x80) return (c >= 'a' && c <= 'z') ? c - 32 : c;
    if (c > 0xFFFF) return c;
    return mapped(kLegacyUpper, c);
}

void caseVariants(char32_t c, bool unicode, std::vector<char32_t>& out) {
    const char32_t canonical = canonicalize(c, unicode);
    out.push_back(canonical);
    const std::vector<CasePair>& sources = sourcesByCanonical(unicode);
    auto it = std::lower_bound(sources.begin(), sources.end(), canonical, [](const CasePair& pair, char32_t code) {
        return pair.from < code;
    });
    for (; it != sources.end() && it->from == canonical; ++it) out.push_back(static_cast<char32_t>(it->to));
}

void normalize(std::vector<CharRange>& ranges) {
    if (ranges.size() < 2) return;
    std::sort(ranges.begin(), ranges.end(), [](const CharRange& a, const CharRange& b) { return a.lo < b.lo; });
    size_t last = 0;
    for (size_t i = 1; i < ranges.size(); ++i) {
        if (ranges[i].lo <= ranges[last].hi + 1) {
            if (ranges[i].hi > ranges[last].hi) ranges[last].hi = ranges[i].hi;
        } else {
            ranges[++last] = ranges[i];
        }
    }
    ranges.resize(last + 1);
}

void closeOverCase(std::vector<CharRange>& ranges, bool unicode) {
    normalize(ranges);
    if (ranges.empty()) return;
    const std::vector<CasePair>& sources = sourcesByCanonical(unicode);
    std::vector<CharRange> added;
    for (size_t i = 0; i < sources.size();) {
        // [i, end): the code points that map to one canonical form
        size_t end = i;
        while (end < sources.size() && sources[end].from == sources[i].from) ++end;
        const char32_t canonical = static_cast<char32_t>(sources[i].from);
        bool present = contains(ranges, canonical);
        bool all = present;
        for (size_t k = i; k < end; ++k) {
            const bool member = contains(ranges, static_cast<char32_t>(sources[k].to));
            present = present || member;
            all = all && member;
        }
        if (present && !all) {
            added.push_back({canonical, canonical});
            for (size_t k = i; k < end; ++k) {
                const char32_t source = static_cast<char32_t>(sources[k].to);
                added.push_back({source, source});
            }
        }
        i = end;
    }
    if (added.empty()) return;
    ranges.insert(ranges.end(), added.begin(), added.end());
    normalize(ranges);
}

std::vector<CharRange> complement(const std::vector<CharRange>& ranges) {
    std::vector<CharRange> out;
    char32_t next = 0;
    for (const CharRange& range : ranges) {
        if (range.lo > next) out.push_back({next, range.lo - 1});
        next = range.hi + 1;
    }
    if (next <= 0x10FFFF) out.push_back({next, 0x10FFFF});
    return out;
}

std::vector<CharRange> intersect(const std::vector<CharRange>& a, const std::vector<CharRange>& b) {
    std::vector<CharRange> out;
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        const char32_t lo = std::max(a[i].lo, b[j].lo);
        const char32_t hi = std::min(a[i].hi, b[j].hi);
        if (lo <= hi) out.push_back({lo, hi});
        if (a[i].hi < b[j].hi) ++i; else ++j;
    }
    return out;
}

std::vector<CharRange> subtract(const std::vector<CharRange>& a, const std::vector<CharRange>& b) {
    return intersect(a, complement(b));
}

bool propertySet(std::string_view name, std::string_view value, std::vector<CharRange>& out) {
    const PropertyEntry* entry = nullptr;
    if (value.empty()) {
        entry = findProperty(kGeneralCategory, name);
        if (!entry) entry = findProperty(kBinary, name);
    } else if (name == "General_Category" || name == "gc") {
        entry = findProperty(kGeneralCategory, value);
    } else if (name == "Script" || name == "sc") {
        entry = findProperty(kScript, value);
    } else if (name == "Script_Extensions" || name == "scx") {
        entry = findProperty(kScriptExtensions, value);
    }
    if (!entry) return false;

    out.clear();
    out.reserve(entry->count);
    size_t at = entry->offset;
    char32_t previousEnd = 0;
    for (uint32_t i = 0; i < entry->count; ++i) {
        const char32_t lo = previousEnd + readNumber(kPropertyData, at);
        const char32_t hi = lo + readNumber(kPropertyData, at);
        out.push_back({lo, hi});
        previousEnd = hi;
    }
    return true;
}

bool stringPropertySet(std::string_view name, std::vector<std::u32string>& out) {
    // RGI_Emoji is the union of the other properties of strings
    const bool all = name == "RGI_Emoji";
    bool found = false;
    for (const StringPropertyEntry& entry : kStringProperties) {
        if (!all && name != entry.name) continue;
        found = true;
        size_t at = entry.offset;
        for (uint32_t i = 0; i < entry.count; ++i) {
            std::u32string text;
            const uint32_t length = readNumber(kStringData, at);
            text.reserve(length);
            for (uint32_t k = 0; k < length; ++k) text.push_back(static_cast<char32_t>(readNumber(kStringData, at)));
            out.push_back(std::move(text));
        }
    }
    return found;
}

} // namespace Zepra::Regex::Unicode
