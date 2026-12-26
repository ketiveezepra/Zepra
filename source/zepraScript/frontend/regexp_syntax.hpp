#pragma once
// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file regexp_syntax.hpp
 * @brief Syntax check of regular expression patterns and flags
 */

#include <string>
#include <string_view>

namespace Zepra::Frontend {

/**
 * Checks `pattern` (WTF-8, without the enclosing slashes) and `flags` against
 * the Pattern grammar of ECMA-262: with Annex B's web-compatible extensions
 * unless the u or v flag is given. Returns the message of the SyntaxError to
 * report, or an empty string when both are valid.
 *
 * This says nothing about whether the regex engine can run the pattern.
 */
std::string regExpSyntaxError(std::string_view pattern, std::string_view flags);

} // namespace Zepra::Frontend
