// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

/**
 * @file intl_text.hpp
 * @brief Plural rules, relative time, lists, collation, text segmentation
 *        and display names for Intl (ECMA-402, CLDR plural rules, UAX #29)
 */

#include "builtins/intl.hpp"

namespace Zepra::IntlCore {

// ---- plural rules ----------------------------------------------------------------

/// The CLDR plural category ("one", "few", "other", ...) of a number written
/// as plain ASCII ("1", "2.50", "-3"), for the language of `locale`
std::string pluralCategory(const std::string& locale, bool ordinal, const std::string& decimal);
/// The categories the language uses, in the order zero, one, two, few, many, other
std::vector<std::string> pluralCategories(const std::string& locale, bool ordinal);
/// The category of the range start..end
std::string pluralRangeCategory(const std::string& locale, bool ordinal, const std::string& start,
                                const std::string& end);

// ---- relative time ---------------------------------------------------------------

struct RelativeTimeOptions {
    std::string locale = "en-US";
    std::string numberingSystem = "latn";
    std::string style = "long";       // long, short, narrow
    std::string numeric = "always";   // always, auto
};

/// "seconds" → "second"; false when `unit` is not a unit of Intl.RelativeTimeFormat
bool singularRelativeTimeUnit(std::string& unit);
/// Parts of type literal, integer, group, decimal, fraction, minusSign
std::vector<Part> formatRelativeTime(const RelativeTimeOptions& options, double value, const std::string& unit);

// ---- lists -----------------------------------------------------------------------

struct ListOptions {
    std::string locale = "en-US";
    std::string type = "conjunction";   // conjunction, disjunction, unit
    std::string style = "long";         // long, short, narrow
};

/// Parts of type element and literal
std::vector<Part> formatList(const ListOptions& options, const std::vector<std::string>& items);

// ---- collation -------------------------------------------------------------------

struct CollatorOptions {
    std::string locale = "en-US";
    std::string usage = "sort";            // sort, search
    std::string sensitivity = "variant";   // base, accent, case, variant
    bool ignorePunctuation = false;
    bool numeric = false;
    std::string caseFirst = "false";       // upper, lower, false
};

/// Negative, zero or positive, as Intl.Collator.prototype.compare
int collate(const CollatorOptions& options, const std::string& a, const std::string& b);

// ---- segmentation ----------------------------------------------------------------

enum class Granularity { Grapheme, Word, Sentence };

struct Segment {
    size_t byteStart = 0;     // into the UTF-8 text
    size_t byteEnd = 0;
    size_t utf16Start = 0;    // the index a script sees
    size_t utf16End = 0;
    bool wordLike = false;    // word granularity: the segment has letters or digits
};

/// The segments of `text`, in order and without gaps (UAX #29 default rules)
std::vector<Segment> segmentText(const std::string& text, Granularity granularity);

// ---- display names -----------------------------------------------------------------

/// The English name of a code; type is language, region, script, currency,
/// calendar or dateTimeField. "" when the table has no name for it
std::string displayName(const std::string& type, const std::string& style, const std::string& code);

} // namespace Zepra::IntlCore
