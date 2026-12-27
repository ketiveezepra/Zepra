// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

/**
 * @file intl_unicode_data.hpp
 * @brief Unicode property tables for Intl.Segmenter and Intl.Collator
 *
 * The tables are in intl_unicode_data.cpp, generated from the Unicode
 * Character Database 15.0.0.
 */

#include <cstddef>
#include <cstdint>

namespace Zepra::IntlCore {

/// Code points first..last have break class `value` (an enum below)
struct BreakRange {
    uint32_t first;
    uint32_t last;
    uint8_t value;
};

/// Grapheme_Cluster_Break, with Extended_Pictographic as one more class
enum class GraphemeBreak : uint8_t {
    Other, CR, LF, Control, Extend, ZWJ, RegionalIndicator, Prepend, SpacingMark, L, V, T, LV, LVT, ExtPict
};

/// Word_Break; ExtPictLetter is Extended_Pictographic and ALetter at once
enum class WordBreak : uint8_t {
    Other, CR, LF, Newline, Extend, ZWJ, RegionalIndicator, Format, Katakana, HebrewLetter, ALetter,
    SingleQuote, DoubleQuote, MidNumLet, MidLetter, MidNum, Numeric, ExtendNumLet, WSegSpace, ExtPict, ExtPictLetter
};

/// Sentence_Break
enum class SentenceBreak : uint8_t {
    Other, CR, LF, Extend, Sep, Format, Sp, Lower, Upper, OLetter, Numeric, ATerm, SContinue, STerm, Close
};

extern const BreakRange kGraphemeBreakRanges[];
extern const size_t kGraphemeBreakRangesCount;
extern const BreakRange kWordBreakRanges[];
extern const size_t kWordBreakRangesCount;
extern const BreakRange kSentenceBreakRanges[];
extern const size_t kSentenceBreakRangesCount;

/// A Latin letter that is an ASCII letter plus marks: `base` keeps the case,
/// `accent` (never 0) tells the marks of one base letter apart
struct LatinDecomposition {
    uint32_t codePoint;
    char base;
    uint8_t accent;
};
extern const LatinDecomposition kLatinDecompositions[];
extern const size_t kLatinDecompositionsCount;

} // namespace Zepra::IntlCore
