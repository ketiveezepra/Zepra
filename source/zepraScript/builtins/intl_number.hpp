// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

/**
 * @file intl_number.hpp
 * @brief Number formatting for Intl.NumberFormat (ECMA-402 section 15)
 *
 * Decimal arithmetic on digit strings, so a BigInt or a decimal string is
 * formatted without passing through a double. The locale data (separators,
 * Indian grouping, compact forms, currencies, units) is in intl_number.cpp.
 */

#include "builtins/intl.hpp"

namespace Zepra::IntlCore {

/// A decimal number: 0.digits × 10^exponent, with a sign
struct Decimal {
    enum class Kind { Finite, NaN, Infinity };
    Kind kind = Kind::Finite;
    bool negative = false;
    std::string digits;   // ASCII digits without leading or trailing zeros; empty for zero
    int exponent = 0;     // number of digits before the decimal point (may be negative)

    bool isZero() const { return kind == Kind::Finite && digits.empty(); }
    /// The shortest decimal that reads back as `value`
    static Decimal fromDouble(double value);
    /// A decimal literal ("-12.50", "1e3", "Infinity"); false for anything else
    static bool fromString(const std::string& text, Decimal& out);
};

/// The resolved options of a NumberFormat (its internal slots)
struct NumberOptions {
    std::string locale = "en-US";            // an available NumberFormat locale
    std::string numberingSystem = "latn";
    std::string style = "decimal";           // decimal, percent, currency, unit
    std::string currency;                    // upper case ISO 4217 code
    std::string currencyDisplay = "symbol";  // symbol, narrowSymbol, code, name
    std::string currencySign = "standard";   // standard, accounting
    std::string unit;                        // "kilometer", "kilometer-per-hour"
    std::string unitDisplay = "short";       // short, narrow, long
    std::string notation = "standard";       // standard, scientific, engineering, compact
    std::string compactDisplay = "short";    // short, long
    std::string signDisplay = "auto";        // auto, never, always, exceptZero, negative
    std::string useGrouping = "auto";        // always, auto, min2, false
    int minimumIntegerDigits = 1;
    int minimumFractionDigits = 0;
    int maximumFractionDigits = 3;
    int minimumSignificantDigits = 0;        // 0 with roundingType "fractionDigits"
    int maximumSignificantDigits = 0;
    std::string roundingType = "fractionDigits";   // fractionDigits, significantDigits, morePrecision, lessPrecision
    std::string roundingPriority = "auto";
    std::string roundingMode = "halfExpand";
    int roundingIncrement = 1;
    std::string trailingZeroDisplay = "auto";      // auto, stripIfInteger
};

/// One piece of a formatted range: source is startRange, endRange or shared
struct RangePart {
    std::string type;
    std::string value;
    std::string source;
};

std::vector<Part> formatNumberToParts(const NumberOptions& options, const Decimal& value);
std::string formatNumber(const NumberOptions& options, const Decimal& value);
std::vector<RangePart> formatNumberRangeToParts(const NumberOptions& options, const Decimal& start, const Decimal& end);

/// `value` rounded by the digit options, as plain ASCII "12.50" (what PluralRules looks at)
std::string roundedDecimalString(const NumberOptions& options, const Decimal& value);

/// The numbering system a locale writes numbers in by default ("latn", "beng", "deva", ...)
std::string defaultNumberingSystem(const std::string& dataLocale);

/// Minor unit digits of a currency (ISO 4217), 2 when it is not in the table
int currencyDigits(const std::string& code);
/// The currencies the table has a symbol and a name for, sorted
const std::vector<std::string>& knownCurrencies();
/// English name of a currency ("US Dollar"), "" when it is not in the table
std::string currencyEnglishName(const std::string& code);

/// The units of ECMA-402 table 2, sorted
const std::vector<std::string>& sanctionedUnits();
/// A sanctioned unit, or two of them joined by "-per-"
bool isWellFormedUnit(const std::string& unit);

} // namespace Zepra::IntlCore
