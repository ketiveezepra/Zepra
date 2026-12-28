// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file unicode_normalization.cpp
 * @brief Decomposition, canonical ordering and composition (UAX #15)
 */

#include "builtins/unicode_normalization.hpp"
#include "runtime/objects/string_utf16.hpp"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <utility>
#include <vector>

namespace Zepra::Builtins {

namespace {

namespace Utf16 = Runtime::Utf16;

struct Decomposition {
    char32_t code;
    uint16_t at;       // in kDecomposed
    uint8_t length;
};

struct CombiningRange {
    char32_t first;
    char32_t last;
    uint8_t combiningClass;
};

struct Composition {
    char32_t first;
    char32_t second;
    char32_t composed;
};

#include "builtins/unicode_normalization_data.inc"

// Hangul syllables are composed of their letters by arithmetic (UAX #15, 16)
constexpr char32_t kSyllables = 0xAC00, kLeading = 0x1100, kVowels = 0x1161, kTrailing = 0x11A7;
constexpr char32_t kLeadingCount = 19, kVowelCount = 21, kTrailingCount = 28;
constexpr char32_t kSyllableCount = kLeadingCount * kVowelCount * kTrailingCount;

// No character below these has a decomposition or a combining class
constexpr char32_t kFirstDecomposable = 0xA0;
constexpr char32_t kFirstCombining = 0x300;

template <size_t N>
const Decomposition* find(const Decomposition (&table)[N], char32_t code) {
    const auto* end = table + N;
    const auto* entry = std::lower_bound(table, end, code,
                                         [](const Decomposition& d, char32_t c) { return d.code < c; });
    return entry != end && entry->code == code ? entry : nullptr;
}

uint8_t combiningClass(char32_t code) {
    if (code < kFirstCombining) return 0;
    const auto* end = std::end(kCombining);
    const auto* range = std::lower_bound(std::begin(kCombining), end, code,
                                         [](const CombiningRange& r, char32_t c) { return r.last < c; });
    return range != end && range->first <= code ? range->combiningClass : 0;
}

struct Character {
    char32_t code;
    uint8_t combiningClass;
};

void appendDecomposed(std::vector<Character>& out, char32_t code, bool compatible) {
    if (code < kFirstDecomposable) {
        out.push_back({code, 0});
        return;
    }
    if (code >= kSyllables && code < kSyllables + kSyllableCount) {
        const char32_t index = code - kSyllables;
        out.push_back({kLeading + index / (kVowelCount * kTrailingCount), 0});
        out.push_back({kVowels + index % (kVowelCount * kTrailingCount) / kTrailingCount, 0});
        if (index % kTrailingCount) out.push_back({kTrailing + index % kTrailingCount, 0});
        return;
    }
    const Decomposition* entry = compatible ? find(kCompatible, code) : nullptr;
    if (!entry) entry = find(kCanonical, code);
    if (!entry) {
        out.push_back({code, combiningClass(code)});
        return;
    }
    for (size_t i = 0; i < entry->length; ++i) {
        const char32_t part = kDecomposed[entry->at + i];
        out.push_back({part, combiningClass(part)});
    }
}

// Marks that follow a character, in the order of their classes
void orderMarks(std::vector<Character>& text) {
    for (size_t i = 0; i < text.size();) {
        if (text[i].combiningClass == 0) {
            ++i;
            continue;
        }
        size_t end = i;
        while (end < text.size() && text[end].combiningClass != 0) ++end;
        std::stable_sort(text.begin() + static_cast<std::ptrdiff_t>(i), text.begin() + static_cast<std::ptrdiff_t>(end),
                         [](const Character& a, const Character& b) { return a.combiningClass < b.combiningClass; });
        i = end;
    }
}

// The one character that a pair stands for, or 0
char32_t composePair(char32_t first, char32_t second) {
    if (first >= kLeading && first < kLeading + kLeadingCount && second >= kVowels && second < kVowels + kVowelCount) {
        return kSyllables + ((first - kLeading) * kVowelCount + (second - kVowels)) * kTrailingCount;
    }
    if (first >= kSyllables && first < kSyllables + kSyllableCount && (first - kSyllables) % kTrailingCount == 0 &&
        second > kTrailing && second < kTrailing + kTrailingCount) {
        return first + (second - kTrailing);
    }
    const auto* end = std::end(kCompositions);
    const auto* entry = std::lower_bound(std::begin(kCompositions), end, std::make_pair(first, second),
                                         [](const Composition& c, const std::pair<char32_t, char32_t>& pair) {
                                             return std::make_pair(c.first, c.second) < pair;
                                         });
    return entry != end && entry->first == first && entry->second == second ? entry->composed : 0;
}

void compose(std::vector<Character>& text) {
    size_t kept = 0;
    size_t starter = SIZE_MAX;
    for (const Character next : text) {
        // Blocked from the starter by a mark of the same or a higher class,
        // or by another starter between them
        const bool adjacent = starter != SIZE_MAX && starter + 1 == kept;
        const bool blocked = starter == SIZE_MAX ||
                             (!adjacent && text[kept - 1].combiningClass >= next.combiningClass);
        if (!blocked) {
            if (const char32_t composed = composePair(text[starter].code, next.code)) {
                text[starter].code = composed;
                continue;
            }
        }
        if (next.combiningClass == 0) starter = kept;
        text[kept++] = next;
    }
    text.resize(kept);
}

} // namespace

uint8_t canonicalCombiningClass(char32_t code) { return combiningClass(code); }

std::string normalizeText(const std::string& text, NormalizationForm form) {
    const bool composes = form == NormalizationForm::NFC || form == NormalizationForm::NFKC;
    const bool compatible = form == NormalizationForm::NFKC || form == NormalizationForm::NFKD;
    // Text below these bounds is in the form already
    const char32_t firstAffected = form == NormalizationForm::NFC ? kFirstCombining : kFirstDecomposable;
    bool affected = false;
    for (size_t i = 0; i < text.size() && !affected;) {
        size_t length = 1;
        const auto lead = static_cast<unsigned char>(text[i]);
        if (lead >= 0x80) affected = Utf16::decodeAt(text.data(), text.size(), i, length) >= firstAffected;
        i += length;
    }
    if (!affected) return text;

    std::vector<Character> characters;
    characters.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        size_t length;
        appendDecomposed(characters, Utf16::decodeAt(text.data(), text.size(), i, length), compatible);
        i += length;
    }
    orderMarks(characters);
    if (composes) compose(characters);

    std::string out;
    out.reserve(text.size());
    for (const Character& character : characters) Utf16::appendWtf8(out, character.code);
    return out;
}

} // namespace Zepra::Builtins
