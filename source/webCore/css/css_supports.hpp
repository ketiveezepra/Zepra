// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file css_supports.hpp
 * @brief Feature queries for page scripts: CSS.supports() and CSS.escape()
 *        (CSS Conditional 3 §6.1 and §8.1, CSSOM §2.1).
 *
 * A declaration is supported when the style resolver applies its property
 * (custom properties always) and its value parses as a declaration value.
 */

#pragma once

#include <string>

namespace Zepra::WebCore {

/// Whether a declaration's value can be what the property takes, for the
/// properties whose values are checked here (colours, display, position,
/// sizes); any other property's value passes. The parser drops a declaration
/// that fails, so the one before it applies. `quirks`: a number without a
/// unit is a length, as a document in quirks mode takes it.
bool cssValueValid(const std::string& property, const std::string& value, bool quirks = false);

/// The same for a value from a script: one with a top-level ';' or '!', or
/// brackets that do not match, is invalid too
bool cssDeclarationValid(const std::string& property, const std::string& value, bool quirks = false);

/// CSS.supports(property, value)
bool cssSupportsDeclaration(const std::string& property, const std::string& value);

/// CSS.supports(conditionText): "(display: grid) and (not (color: nope))",
/// selector(...), or a bare declaration ("display: grid")
bool cssSupportsCondition(const std::string& conditionText);

/// CSS.escape(ident): the identifier escaped so it can be used in a selector
std::string cssEscapeIdentifier(const std::string& ident);

} // namespace Zepra::WebCore
