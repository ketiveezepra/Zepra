// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file regex_unicode.h
 * @brief Unicode data of the regex engine: case mappings and property sets
 *
 * The tables are in regex_unicode_data.inc, written by
 * tools/gen_regex_unicode.py.
 */

#pragma once

#include "regex_bytecode.h"

#include <string>
#include <string_view>
#include <vector>

namespace Zepra::Regex::Unicode {

/** Simple case folding (CaseFolding.txt, status C and S); `c` itself when it has none. */
char32_t simpleFold(char32_t c);

/**
 * Canonicalize of a pattern without the u or v flag (ECMA-262 22.2.2.7.3):
 * the upper case of one UTF-16 code unit, when that is one code unit too and
 * does not turn a non-ASCII character into an ASCII one.
 */
char32_t legacyUpper(char32_t c);

/** Canonicalize(rer, ch) of a case-insensitive pattern. */
inline char32_t canonicalize(char32_t c, bool unicode) {
    if (c < 0x80 && !unicode) return (c >= 'a' && c <= 'z') ? c - 32 : c;
    return unicode ? simpleFold(c) : legacyUpper(c);
}

/** Every code point with the same canonical form as `c`, `c` included, added to `out`. */
void caseVariants(char32_t c, bool unicode, std::vector<char32_t>& out);

/**
 * Sorts and merges `ranges`.
 */
void normalize(std::vector<CharRange>& ranges);

/**
 * Adds to `ranges` every code point whose canonical form is that of one of
 * its members, and normalizes it: a case-insensitive class then matches by
 * plain membership.
 */
void closeOverCase(std::vector<CharRange>& ranges, bool unicode);

/** The code points of [0, 0x10FFFF] not in `ranges` (which must be normalized). */
std::vector<CharRange> complement(const std::vector<CharRange>& ranges);
/** Both operands normalized; so is the result. */
std::vector<CharRange> intersect(const std::vector<CharRange>& a, const std::vector<CharRange>& b);
std::vector<CharRange> subtract(const std::vector<CharRange>& a, const std::vector<CharRange>& b);

/**
 * The code points of \p{name} or \p{name=value} (`value` empty for the lone
 * form: a General_Category value or a binary property). False when the
 * property is not known. The result is normalized.
 */
bool propertySet(std::string_view name, std::string_view value, std::vector<CharRange>& out);

/**
 * The strings of a property of strings (\p{RGI_Emoji} with the v flag), each
 * as code points. False when `name` is not one.
 */
bool stringPropertySet(std::string_view name, std::vector<std::u32string>& out);

} // namespace Zepra::Regex::Unicode
