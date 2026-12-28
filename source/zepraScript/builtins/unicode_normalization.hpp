// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

/**
 * @file unicode_normalization.hpp
 * @brief The Unicode normalization forms (UAX #15) of WTF-8 text
 *
 * Used by String.prototype.normalize (ECMA-262 22.1.3.15) and by collation,
 * where canonically equivalent strings compare as equal.
 */

#include <cstdint>
#include <string>

namespace Zepra::Builtins {

enum class NormalizationForm { NFC, NFD, NFKC, NFKD };

/** The text in the form asked for. A lone surrogate stays as it is. */
std::string normalizeText(const std::string& text, NormalizationForm form);

/** The Canonical_Combining_Class of a code point: 0 for all but marks. */
uint8_t canonicalCombiningClass(char32_t code);

} // namespace Zepra::Builtins
