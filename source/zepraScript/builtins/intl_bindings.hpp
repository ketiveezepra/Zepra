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

/// Which fields a Date method writes when the options name none
enum class DateFields { All, Date, Time };

/// Date.prototype.toLocaleString (All), toLocaleDateString (Date) and
/// toLocaleTimeString (Time): the time value formatted by
/// Intl.DateTimeFormat(locales, options); "Invalid Date" for NaN
std::string dateToLocaleString(double timeValue, const Runtime::Value& locales, const Runtime::Value& options,
                               DateFields fields);

} // namespace Zepra::Builtins
