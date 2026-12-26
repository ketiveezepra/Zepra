// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * bidi.h - Lines that mix writing directions (Unicode Bidirectional
 * Algorithm, UAX #9, with the paragraph direction and isolates CSS gives),
 * and the small capitals of font-variant-caps
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ZepraBrowser {

/// What a character does to the order: a left-to-right letter, a
/// right-to-left one, a digit, or nothing of its own (spaces, punctuation)
enum class BidiClass : uint8_t { Left, Right, Number, Neutral };

BidiClass bidiClassOf(uint32_t c);

/// Whether any character of UTF-8 `text` is written right to left
bool hasRightToLeft(const std::string& text);

/// A stretch of text of one class. Marks belong to their letter, and
/// separators between digits ("1,234.5") to the number.
struct BidiSpan {
    size_t start = 0, length = 0;
    BidiClass kind = BidiClass::Neutral;
};
std::vector<BidiSpan> bidiSpans(const std::string& text, size_t start, size_t length);

/// The embedding levels of a sequence in a paragraph (or isolate) whose
/// level is `base`: even is left to right (UAX #9 rules W2-W7, N1-N2, I1-I2)
std::vector<int> bidiLevels(const std::vector<BidiClass>& kinds, int base);

/// The order in which items with these levels go from left to right (rule L2)
std::vector<size_t> visualOrder(const std::vector<int>& levels);

/// Punctuation as a right-to-left line shows it: last character first, with
/// brackets mirrored (rules L2-L4)
std::string reversedText(const std::string& text);

/// `text` with its stretches put in the order they are painted from left to
/// right, in a paragraph of the given direction. Right-to-left words stay as
/// they are: shaping turns them round.
std::string visualText(const std::string& text, bool rtl);

/// Text cut where font-variant-caps changes the size of its letters: `text`
/// is what is drawn, the small capitals already in upper case
struct CapsSegment {
    std::string text;
    bool small = false;
};
/// Synthesized small capitals are this much of the font size
constexpr float kSmallCapsScale = 0.7f;

/// `lower`: small letters become small capitals; `upper`: capitals do
std::vector<CapsSegment> capsSegments(const std::string& text, bool lower, bool upper);

}  // namespace ZepraBrowser
