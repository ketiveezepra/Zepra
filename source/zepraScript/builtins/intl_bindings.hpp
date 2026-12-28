#pragma once
// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file intl_bindings.hpp
 * @brief The script-facing Intl namespace object, and the locale-sensitive
 *        methods of Number, BigInt and Date that are defined through it
 */

#include "runtime/objects/object.hpp"

#include <string>

namespace Zepra::Builtins {

// Builds the global `Intl` object (constructors inherit Object.prototype)
Runtime::Object* createIntlObject(Runtime::Object* objectPrototype);

/// Number.prototype.toLocaleString and BigInt.prototype.toLocaleString:
/// `value` (a number or a BigInt) formatted by Intl.NumberFormat(locales, options)
std::string numberToLocaleString(const Runtime::Value& value, const Runtime::Value& locales,
                                 const Runtime::Value& options);

/// String.prototype.localeCompare: negative, zero or positive, as
/// Intl.Collator(locales, options).compare(a, b)
int compareStringsInLocale(const std::string& a, const std::string& b, const Runtime::Value& locales,
                           const Runtime::Value& options);

/// The language ("tr") of the first of the locales asked for, "" for an empty
/// list; a RangeError for an invalid tag
std::string requestedLanguage(const Runtime::Value& locales);

/// Which fields a Date method writes when the options name none
enum class DateFields { All, Date, Time };

/// Date.prototype.toLocaleString (All), toLocaleDateString (Date) and
/// toLocaleTimeString (Time): the time value formatted by
/// Intl.DateTimeFormat(locales, options); "Invalid Date" for NaN
std::string dateToLocaleString(double timeValue, const Runtime::Value& locales, const Runtime::Value& options,
                               DateFields fields);

} // namespace Zepra::Builtins
