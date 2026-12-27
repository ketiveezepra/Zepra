// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

/**
 * @file intl_tests.cpp
 * @brief Intl (beta plan step 2.7h): locale negotiation, number formatting
 *        with Indian grouping, lakh/crore and native digits, dates and time
 *        zones, plural rules, relative time, lists, collation, segmentation,
 *        and the same through the script-facing Intl object and the
 *        toLocaleString methods of Number, BigInt and Date
 */

#include <gtest/gtest.h>

#include "builtins/intl.hpp"
#include "builtins/intl_datetime.hpp"
#include "builtins/intl_number.hpp"
#include "builtins/intl_text.hpp"
#include "runtime/execution/context.hpp"
#include "runtime/execution/global_object.hpp"
#include "runtime/execution/vm.hpp"

#include <algorithm>
#include <string>
#include <vector>

using namespace Zepra::IntlCore;

namespace {

const char* const kNbsp = "\xC2\xA0";
const char* const kNarrowNbsp = "\xE2\x80\xAF";

NumberOptions numberOptions(const std::string& locale) {
    NumberOptions o;
    o.locale = locale;
    o.numberingSystem = defaultNumberingSystem(locale);
    return o;
}

// The options Intl.NumberFormat resolves for { notation: "compact" }
NumberOptions compactOptions(const std::string& locale) {
    NumberOptions o = numberOptions(locale);
    o.notation = "compact";
    o.useGrouping = "min2";
    o.minimumFractionDigits = o.maximumFractionDigits = 0;
    o.minimumSignificantDigits = 1;
    o.maximumSignificantDigits = 2;
    o.roundingType = "morePrecision";
    return o;
}

NumberOptions currencyOptions(const std::string& locale, const std::string& currency) {
    NumberOptions o = numberOptions(locale);
    o.style = "currency";
    o.currency = currency;
    o.minimumFractionDigits = o.maximumFractionDigits = currencyDigits(currency);
    return o;
}

std::string format(const NumberOptions& o, double value) { return formatNumber(o, Decimal::fromDouble(value)); }

std::string rounded(double value, const std::string& mode, int fractionDigits = 0) {
    NumberOptions o = numberOptions("en-US");
    o.roundingMode = mode;
    o.minimumFractionDigits = 0;
    o.maximumFractionDigits = fractionDigits;
    return format(o, value);
}

std::string joined(const std::vector<Part>& parts) {
    std::string out;
    for (const Part& p : parts) out += p.second;
    return out;
}

std::string types(const std::vector<Part>& parts) {
    std::string out;
    for (const Part& p : parts) out += (out.empty() ? "" : ",") + p.first;
    return out;
}

// 2020-01-05T00:00:00Z, a Sunday, and the same day at 15:07:09 UTC
const double kJan5 = 1578182400000.0;
const double kJan5Afternoon = 1578236829000.0;

std::string formatDate(DateTimeOptions o, double ms) {
    return joined(formatDateTimeToParts(makeDateTimeFormatter(o), ms));
}

DateTimeOptions dateOptions(const std::string& locale) {
    DateTimeOptions o;
    o.locale = locale;
    o.numberingSystem = defaultDateNumberingSystem(locale);
    o.timeZone = "UTC";
    return o;
}

DateTimeOptions numericDate(const std::string& locale) {
    DateTimeOptions o = dateOptions(locale);
    o.year = o.month = o.day = "numeric";
    return o;
}

std::vector<std::string> pieces(const std::string& text, Granularity granularity) {
    std::vector<std::string> out;
    for (const Segment& s : segmentText(text, granularity)) out.push_back(text.substr(s.byteStart, s.byteEnd - s.byteStart));
    return out;
}

} // namespace

// ---- locales ---------------------------------------------------------------------------

TEST(IntlLocale, CanonicalizesTags) {
    LocaleId id;
    ASSERT_TRUE(parseLocale("EN-latn-us-U-nu-DEVA", id));
    EXPECT_EQ(id.toString(), "en-Latn-US-u-nu-deva");
    EXPECT_EQ(id.baseName(), "en-Latn-US");
    ASSERT_NE(id.keyword("nu"), nullptr);
    EXPECT_EQ(*id.keyword("nu"), "deva");

    ASSERT_TRUE(parseLocale("iw", id));
    EXPECT_EQ(id.toString(), "he");
    ASSERT_TRUE(parseLocale("hi-in-u-nu-deva-ca-gregory", id));
    EXPECT_EQ(id.toString(), "hi-IN-u-ca-gregory-nu-deva");
    ASSERT_TRUE(parseLocale("de-1996-x-private", id));
    EXPECT_EQ(id.toString(), "de-1996-x-private");

    EXPECT_FALSE(parseLocale("", id));
    EXPECT_FALSE(parseLocale("e", id));
    EXPECT_FALSE(parseLocale("en-", id));
    EXPECT_FALSE(parseLocale("en_US", id));
    EXPECT_FALSE(parseLocale("en-u", id));
    EXPECT_FALSE(parseLocale("en-US-US", id));
}

TEST(IntlLocale, MaximizesAndMinimizes) {
    LocaleId id;
    ASSERT_TRUE(parseLocale("hi", id));
    EXPECT_EQ(maximizeLocale(id).toString(), "hi-Deva-IN");
    ASSERT_TRUE(parseLocale("en-GB", id));
    EXPECT_EQ(maximizeLocale(id).toString(), "en-Latn-GB");
    ASSERT_TRUE(parseLocale("zh-TW", id));
    EXPECT_EQ(maximizeLocale(id).toString(), "zh-Hant-TW");
    ASSERT_TRUE(parseLocale("en-Latn-US", id));
    EXPECT_EQ(minimizeLocale(id).toString(), "en");
    ASSERT_TRUE(parseLocale("en-Latn-GB", id));
    EXPECT_EQ(minimizeLocale(id).toString(), "en-GB");
}

TEST(IntlLocale, ReportsOnlyLocalesWithData) {
    const std::vector<std::string> asked = {"en-IN", "xx", "hi-IN-u-nu-deva", "sw", "ta-IN"};
    EXPECT_EQ(supportedLocales(Service::NumberFormat, asked),
              (std::vector<std::string>{"en-IN", "hi-IN-u-nu-deva", "ta-IN"}));
    // There are no Tamil month names, so dates do not claim Tamil
    EXPECT_EQ(supportedLocales(Service::DateTimeFormat, asked), (std::vector<std::string>{"en-IN", "hi-IN-u-nu-deva"}));
    EXPECT_FALSE(resolveLocale(Service::DateTimeFormat, {"ta-IN"}).matched);

    const ResolvedLocale resolved = resolveLocale(Service::NumberFormat, {"sw", "hi-IN-u-nu-deva"});
    EXPECT_TRUE(resolved.matched);
    EXPECT_EQ(resolved.dataLocale, "hi-IN");
    // A region without its own data falls back to the language
    EXPECT_EQ(resolveLocale(Service::NumberFormat, {"en-ZA"}).dataLocale, "en");
    for (Service service : {Service::NumberFormat, Service::DateTimeFormat, Service::ListFormat, Service::Collator,
                            Service::RelativeTimeFormat, Service::Segmenter, Service::DisplayNames}) {
        const std::vector<std::string>& available = availableLocales(service);
        EXPECT_TRUE(std::is_sorted(available.begin(), available.end()));
        EXPECT_TRUE(std::binary_search(available.begin(), available.end(), defaultLocale(service)));
    }
}

// ---- numbers ---------------------------------------------------------------------------

TEST(IntlNumber, GroupsDigitsTheIndianWay) {
    EXPECT_EQ(format(numberOptions("en-IN"), 1234567.89), "12,34,567.89");
    EXPECT_EQ(format(numberOptions("en-IN"), 1000), "1,000");
    EXPECT_EQ(format(numberOptions("en-IN"), 100000), "1,00,000");
    EXPECT_EQ(format(numberOptions("en-IN"), 999), "999");
    EXPECT_EQ(format(numberOptions("hi-IN"), 12345678), "1,23,45,678");
    EXPECT_EQ(format(numberOptions("ta-IN"), 1234567), "12,34,567");
    EXPECT_EQ(format(numberOptions("gu-IN"), -1234567.5), "-12,34,567.5");
    // Bengali and Marathi write their own digits by default
    EXPECT_EQ(format(numberOptions("bn-IN"), 1234567), "১২,৩৪,৫৬৭");
    EXPECT_EQ(format(numberOptions("mr-IN"), 1234567), "१२,३४,५६७");
}

TEST(IntlNumber, UsesEachLocalesSeparators) {
    EXPECT_EQ(format(numberOptions("en-US"), 1234567.891), "1,234,567.891");
    EXPECT_EQ(format(numberOptions("de-DE"), 1234567.89), "1.234.567,89");
    EXPECT_EQ(format(numberOptions("fr-FR"), 1234567.89), std::string("1") + kNarrowNbsp + "234" + kNarrowNbsp + "567,89");
    EXPECT_EQ(format(numberOptions("ru-RU"), 1234567.89), std::string("1") + kNbsp + "234" + kNbsp + "567,89");
    EXPECT_EQ(format(numberOptions("pt-BR"), 1234567.89), "1.234.567,89");
    EXPECT_EQ(format(numberOptions("ja-JP"), 1234567.89), "1,234,567.89");
    // Spanish groups only from five digits on
    EXPECT_EQ(format(numberOptions("es-ES"), 1234), "1234");
    EXPECT_EQ(format(numberOptions("es-ES"), 12345), "12.345");
    NumberOptions always = numberOptions("es-ES");
    always.useGrouping = "always";
    EXPECT_EQ(format(always, 1234), "1.234");
    NumberOptions never = numberOptions("en-US");
    never.useGrouping = "false";
    EXPECT_EQ(format(never, 1234567), "1234567");
}

TEST(IntlNumber, WritesNativeDigits) {
    NumberOptions deva = numberOptions("hi-IN");
    deva.numberingSystem = "deva";
    EXPECT_EQ(format(deva, 1234567.89), "१२,३४,५६७.८९");
    NumberOptions arab = numberOptions("en-US");
    arab.numberingSystem = "arab";
    EXPECT_EQ(format(arab, 123), "١٢٣");
    EXPECT_EQ(localizeDigits("2024", "beng"), "২০২৪");
    EXPECT_EQ(localizeDigits("90", "hanidec"), "九〇");
    EXPECT_TRUE(isNumberingSystem("tamldec"));
    EXPECT_FALSE(isNumberingSystem("roman"));
    EXPECT_EQ(digitValue(0x096B), 5);
    EXPECT_EQ(digitValue('x'), -1);
}

TEST(IntlNumber, CompactNotationKnowsLakhAndCrore) {
    EXPECT_EQ(format(compactOptions("en-IN"), 120000), "1.2L");
    EXPECT_EQ(format(compactOptions("en-IN"), 12000000), "1.2Cr");
    EXPECT_EQ(format(compactOptions("en-IN"), 1500), "1.5K");
    EXPECT_EQ(format(compactOptions("hi-IN"), 120000), "1.2 लाख");
    EXPECT_EQ(format(compactOptions("hi-IN"), 30000000), "3 क॰");
    EXPECT_EQ(format(compactOptions("en-US"), 1234), "1.2K");
    EXPECT_EQ(format(compactOptions("en-US"), 12345), "12K");
    EXPECT_EQ(format(compactOptions("en-US"), 1500000), "1.5M");
    EXPECT_EQ(format(compactOptions("en-US"), 999), "999");
    // Rounding that reaches the next step uses that step
    EXPECT_EQ(format(compactOptions("en-US"), 999999), "1M");
    EXPECT_EQ(format(compactOptions("de-DE"), 1200000), std::string("1,2") + kNbsp + "Mio.");
    EXPECT_EQ(format(compactOptions("ja-JP"), 12000), "1.2万");

    NumberOptions longForm = compactOptions("en-IN");
    longForm.compactDisplay = "long";
    EXPECT_EQ(format(longForm, 250000), "2.5 lakh");
    NumberOptions russian = compactOptions("ru-RU");
    russian.compactDisplay = "long";
    EXPECT_EQ(format(russian, 2000), "2 тысячи");
    EXPECT_EQ(format(russian, 5000), "5 тысяч");
}

TEST(IntlNumber, FormatsCurrencies) {
    EXPECT_EQ(format(currencyOptions("en-IN", "INR"), 1234567.891), "₹12,34,567.89");
    EXPECT_EQ(format(currencyOptions("hi-IN", "INR"), 1500), "₹1,500.00");
    EXPECT_EQ(format(currencyOptions("en-US", "USD"), -5), "-$5.00");
    EXPECT_EQ(format(currencyOptions("de-DE", "EUR"), 1234.5), std::string("1.234,50") + kNbsp + "€");
    EXPECT_EQ(format(currencyOptions("en-US", "JPY"), 1234.5), "¥1,235");

    NumberOptions accounting = currencyOptions("en-US", "USD");
    accounting.currencySign = "accounting";
    EXPECT_EQ(format(accounting, -5), "($5.00)");
    EXPECT_EQ(format(accounting, 5), "$5.00");

    NumberOptions code = currencyOptions("en-US", "USD");
    code.currencyDisplay = "code";
    EXPECT_EQ(format(code, 5), std::string("USD") + kNbsp + "5.00");
    NumberOptions name = currencyOptions("en-US", "USD");
    name.currencyDisplay = "name";
    EXPECT_EQ(format(name, 5), "5.00 US dollars");
    NumberOptions narrow = currencyOptions("en-US", "CAD");
    EXPECT_EQ(format(narrow, 5), "CA$5.00");
    narrow.currencyDisplay = "narrowSymbol";
    EXPECT_EQ(format(narrow, 5), "$5.00");

    EXPECT_EQ(currencyDigits("JPY"), 0);
    EXPECT_EQ(currencyDigits("KWD"), 3);
    EXPECT_EQ(currencyDigits("XXX"), 2);
}

TEST(IntlNumber, RoundsByEveryMode) {
    EXPECT_EQ(rounded(2.5, "halfExpand"), "3");
    EXPECT_EQ(rounded(2.5, "halfEven"), "2");
    EXPECT_EQ(rounded(3.5, "halfEven"), "4");
    EXPECT_EQ(rounded(2.5, "halfTrunc"), "2");
    EXPECT_EQ(rounded(2.1, "ceil"), "3");
    EXPECT_EQ(rounded(2.9, "floor"), "2");
    EXPECT_EQ(rounded(2.1, "expand"), "3");
    EXPECT_EQ(rounded(2.9, "trunc"), "2");
    EXPECT_EQ(rounded(-2.5, "halfExpand"), "-3");
    EXPECT_EQ(rounded(-2.5, "halfCeil"), "-2");
    EXPECT_EQ(rounded(-2.5, "halfFloor"), "-3");
    EXPECT_EQ(rounded(-2.1, "floor"), "-3");
    EXPECT_EQ(rounded(-2.9, "ceil"), "-2");
    // The shortest decimal of the double is what gets rounded
    EXPECT_EQ(rounded(1.005, "halfExpand", 2), "1.01");
    EXPECT_EQ(rounded(0.000001, "halfExpand", 3), "0");

    NumberOptions significant = numberOptions("en-US");
    significant.roundingType = "significantDigits";
    significant.minimumSignificantDigits = 1;
    significant.maximumSignificantDigits = 3;
    EXPECT_EQ(format(significant, 123456), "123,000");
    EXPECT_EQ(format(significant, 0.00012345), "0.000123");
    EXPECT_EQ(format(significant, 999.9), "1,000");
    significant.minimumSignificantDigits = 3;
    EXPECT_EQ(format(significant, 5), "5.00");

    NumberOptions nickel = numberOptions("en-US");
    nickel.minimumFractionDigits = nickel.maximumFractionDigits = 2;
    nickel.roundingIncrement = 5;
    EXPECT_EQ(format(nickel, 1.23), "1.25");
    EXPECT_EQ(format(nickel, 1.22), "1.20");

    NumberOptions strip = numberOptions("en-US");
    strip.minimumFractionDigits = strip.maximumFractionDigits = 2;
    EXPECT_EQ(format(strip, 5), "5.00");
    strip.trailingZeroDisplay = "stripIfInteger";
    EXPECT_EQ(format(strip, 5), "5");
    EXPECT_EQ(format(strip, 5.5), "5.50");
}

TEST(IntlNumber, PercentSignsUnitsAndExponents) {
    NumberOptions percent = numberOptions("en-US");
    percent.style = "percent";
    percent.maximumFractionDigits = 0;
    EXPECT_EQ(format(percent, 0.256), "26%");
    percent.locale = "de-DE";
    EXPECT_EQ(format(percent, 0.256), std::string("26") + kNbsp + "%");

    NumberOptions sign = numberOptions("en-US");
    sign.signDisplay = "always";
    EXPECT_EQ(format(sign, 5), "+5");
    EXPECT_EQ(format(sign, -5), "-5");
    sign.signDisplay = "exceptZero";
    EXPECT_EQ(format(sign, 0), "0");
    EXPECT_EQ(format(sign, 5), "+5");
    sign.signDisplay = "never";
    EXPECT_EQ(format(sign, -5), "5");
    sign.signDisplay = "negative";
    EXPECT_EQ(format(sign, -0.0001), "0");
    EXPECT_EQ(format(numberOptions("en-US"), -0.0), "-0");

    NumberOptions unit = numberOptions("en-US");
    unit.style = "unit";
    unit.unit = "kilometer-per-hour";
    EXPECT_EQ(format(unit, 50), "50 km/h");
    unit.unit = "kilometer";
    unit.unitDisplay = "long";
    EXPECT_EQ(format(unit, 1), "1 kilometer");
    EXPECT_EQ(format(unit, 2), "2 kilometers");
    unit.unit = "celsius";
    unit.unitDisplay = "short";
    EXPECT_EQ(format(unit, 21), "21°C");
    EXPECT_TRUE(isWellFormedUnit("mile-per-gallon"));
    EXPECT_FALSE(isWellFormedUnit("parsec"));

    NumberOptions scientific = numberOptions("en-US");
    scientific.notation = "scientific";
    EXPECT_EQ(format(scientific, 123456), "1.235E5");
    EXPECT_EQ(format(scientific, 0.00012), "1.2E-4");
    scientific.notation = "engineering";
    EXPECT_EQ(format(scientific, 123456), "123.456E3");

    EXPECT_EQ(formatNumber(numberOptions("en-US"), Decimal::fromDouble(std::nan(""))), "NaN");
    EXPECT_EQ(format(numberOptions("en-US"), -1.0 / 0.0), "-∞");
}

TEST(IntlNumber, KeepsEveryDigitOfBigValues) {
    Decimal big;
    ASSERT_TRUE(Decimal::fromString("12345678901234567890", big));
    EXPECT_EQ(formatNumber(numberOptions("en-IN"), big), "1,23,45,67,89,01,23,45,67,890");
    EXPECT_EQ(formatNumber(numberOptions("en-US"), big), "12,345,678,901,234,567,890");
    Decimal fraction;
    ASSERT_TRUE(Decimal::fromString("-0012.5000", fraction));
    EXPECT_EQ(formatNumber(numberOptions("en-US"), fraction), "-12.5");
    ASSERT_TRUE(Decimal::fromString("1.5e3", fraction));
    EXPECT_EQ(formatNumber(numberOptions("en-US"), fraction), "1,500");
    EXPECT_FALSE(Decimal::fromString("12px", fraction));
    EXPECT_FALSE(Decimal::fromString("0x10", fraction));
}

TEST(IntlNumber, GivesPartsAndRanges) {
    const std::vector<Part> parts = formatNumberToParts(numberOptions("en-IN"), Decimal::fromDouble(1234567.5));
    EXPECT_EQ(types(parts), "integer,group,integer,group,integer,decimal,fraction");
    EXPECT_EQ(joined(parts), "12,34,567.5");
    EXPECT_EQ(types(formatNumberToParts(currencyOptions("en-US", "USD"), Decimal::fromDouble(-5))),
              "minusSign,currency,integer,decimal,fraction");
    EXPECT_EQ(types(formatNumberToParts(compactOptions("hi-IN"), Decimal::fromDouble(120000))),
              "integer,decimal,fraction,literal,compact");

    auto range = [](const NumberOptions& o, double a, double b) {
        std::string out;
        for (const RangePart& p : formatNumberRangeToParts(o, Decimal::fromDouble(a), Decimal::fromDouble(b))) out += p.value;
        return out;
    };
    EXPECT_EQ(range(numberOptions("en-US"), 3, 5), "3–5");
    EXPECT_EQ(range(numberOptions("en-US"), 3, 3), "~3");
    EXPECT_EQ(range(currencyOptions("en-US", "USD"), 3, 5), "$3.00 – $5.00");
    const std::vector<RangePart> sources = formatNumberRangeToParts(numberOptions("en-US"), Decimal::fromDouble(3),
                                                                    Decimal::fromDouble(5));
    ASSERT_EQ(sources.size(), 3u);
    EXPECT_EQ(sources[0].source, "startRange");
    EXPECT_EQ(sources[1].source, "shared");
    EXPECT_EQ(sources[2].source, "endRange");
}

// ---- plural rules ---------------------------------------------------------------------

TEST(IntlPlural, FollowsTheCldrRules) {
    EXPECT_EQ(pluralCategory("en", false, "1"), "one");
    EXPECT_EQ(pluralCategory("en", false, "1.0"), "other");
    EXPECT_EQ(pluralCategory("en", false, "0"), "other");
    EXPECT_EQ(pluralCategory("hi", false, "0"), "one");
    EXPECT_EQ(pluralCategory("hi", false, "0.5"), "one");
    EXPECT_EQ(pluralCategory("hi", false, "2"), "other");
    EXPECT_EQ(pluralCategory("fr", false, "1.5"), "one");
    EXPECT_EQ(pluralCategory("fr", false, "2"), "other");
    EXPECT_EQ(pluralCategory("fr", false, "1000000"), "many");
    EXPECT_EQ(pluralCategory("ru", false, "1"), "one");
    EXPECT_EQ(pluralCategory("ru", false, "21"), "one");
    EXPECT_EQ(pluralCategory("ru", false, "2"), "few");
    EXPECT_EQ(pluralCategory("ru", false, "5"), "many");
    EXPECT_EQ(pluralCategory("ru", false, "11"), "many");
    EXPECT_EQ(pluralCategory("ru", false, "1.5"), "other");
    EXPECT_EQ(pluralCategory("ar", false, "0"), "zero");
    EXPECT_EQ(pluralCategory("ar", false, "2"), "two");
    EXPECT_EQ(pluralCategory("ar", false, "7"), "few");
    EXPECT_EQ(pluralCategory("ar", false, "11"), "many");
    EXPECT_EQ(pluralCategory("ar", false, "100"), "other");
    EXPECT_EQ(pluralCategory("ja", false, "1"), "other");

    EXPECT_EQ(pluralCategory("en", true, "1"), "one");
    EXPECT_EQ(pluralCategory("en", true, "2"), "two");
    EXPECT_EQ(pluralCategory("en", true, "3"), "few");
    EXPECT_EQ(pluralCategory("en", true, "4"), "other");
    EXPECT_EQ(pluralCategory("en", true, "11"), "other");
    EXPECT_EQ(pluralCategory("en", true, "22"), "two");
    EXPECT_EQ(pluralCategory("hi", true, "3"), "two");
    EXPECT_EQ(pluralCategory("hi", true, "6"), "many");

    EXPECT_EQ(pluralCategories("en", false), (std::vector<std::string>{"one", "other"}));
    EXPECT_EQ(pluralCategories("ru", false), (std::vector<std::string>{"one", "few", "many", "other"}));
    EXPECT_EQ(pluralCategories("en", true), (std::vector<std::string>{"one", "two", "few", "other"}));
    EXPECT_EQ(pluralCategories("zh", false), (std::vector<std::string>{"other"}));
    EXPECT_EQ(pluralRangeCategory("en", false, "1", "2"), "other");
    EXPECT_EQ(pluralRangeCategory("ru", false, "1", "2"), "few");
}

// ---- dates -----------------------------------------------------------------------------

TEST(IntlDate, WritesNumericDatesInEachLocalesOrder) {
    EXPECT_EQ(formatDate(numericDate("en-US"), kJan5), "1/5/2020");
    EXPECT_EQ(formatDate(numericDate("en-GB"), kJan5), "05/01/2020");
    EXPECT_EQ(formatDate(numericDate("en-IN"), kJan5), "5/1/2020");
    EXPECT_EQ(formatDate(numericDate("hi-IN"), kJan5), "5/1/2020");
    EXPECT_EQ(formatDate(numericDate("de-DE"), kJan5), "5.1.2020");
    EXPECT_EQ(formatDate(numericDate("fr-FR"), kJan5), "05/01/2020");
    EXPECT_EQ(formatDate(numericDate("ru-RU"), kJan5), "05.01.2020");
    EXPECT_EQ(formatDate(numericDate("ja-JP"), kJan5), "2020/1/5");

    DateTimeOptions twoDigit = numericDate("en-US");
    twoDigit.year = twoDigit.month = twoDigit.day = "2-digit";
    EXPECT_EQ(formatDate(twoDigit, kJan5), "01/05/20");
    DateTimeOptions deva = numericDate("hi-IN");
    deva.numberingSystem = "deva";
    EXPECT_EQ(formatDate(deva, kJan5), "५/१/२०२०");

    // resolvedOptions tells what is written: British dates pad the day and the month
    const DateTimeFormatter british = makeDateTimeFormatter(numericDate("en-GB"));
    EXPECT_EQ(british.resolved.day, "2-digit");
    EXPECT_EQ(british.resolved.month, "2-digit");
    EXPECT_EQ(british.resolved.year, "numeric");
    EXPECT_EQ(british.resolved.hour, "");
}

TEST(IntlDate, WritesMonthAndWeekdayNames) {
    DateTimeOptions o = dateOptions("en-US");
    o.year = "numeric";
    o.month = "short";
    o.day = "numeric";
    EXPECT_EQ(formatDate(o, kJan5), "Jan 5, 2020");
    o.month = "long";
    o.weekday = "long";
    EXPECT_EQ(formatDate(o, kJan5), "Sunday, January 5, 2020");
    o.locale = "hi-IN";
    EXPECT_EQ(formatDate(o, kJan5), "रविवार, 5 जनवरी 2020");
    o.locale = "de-DE";
    EXPECT_EQ(formatDate(o, kJan5), "Sonntag, 5. Januar 2020");
    o.locale = "es-ES";
    EXPECT_EQ(formatDate(o, kJan5), "domingo, 5 de enero de 2020");
    o.locale = "ru-RU";
    o.weekday = "";
    EXPECT_EQ(formatDate(o, kJan5), "5 января 2020 г.");
    o.locale = "ja-JP";
    EXPECT_EQ(formatDate(o, kJan5), "2020年1月5日");

    DateTimeOptions month = dateOptions("ru-RU");
    month.month = "long";
    EXPECT_EQ(formatDate(month, kJan5), "январь");
    month.locale = "en-US";
    month.month = "narrow";
    EXPECT_EQ(formatDate(month, kJan5), "J");
    DateTimeOptions weekday = dateOptions("fr-FR");
    weekday.weekday = "short";
    EXPECT_EQ(formatDate(weekday, kJan5), "dim.");
}

TEST(IntlDate, DateAndTimeStyles) {
    DateTimeOptions o = dateOptions("en-US");
    o.dateStyle = "full";
    EXPECT_EQ(formatDate(o, kJan5), "Sunday, January 5, 2020");
    o.dateStyle = "short";
    EXPECT_EQ(formatDate(o, kJan5), "1/5/20");
    o.dateStyle = "medium";
    o.timeStyle = "short";
    EXPECT_EQ(formatDate(o, kJan5Afternoon), std::string("Jan 5, 2020, 3:07") + kNarrowNbsp + "PM");
    o.dateStyle = "long";
    EXPECT_EQ(formatDate(o, kJan5Afternoon), std::string("January 5, 2020 at 3:07") + kNarrowNbsp + "PM");

    DateTimeOptions french = dateOptions("fr-FR");
    french.dateStyle = "full";
    EXPECT_EQ(formatDate(french, kJan5), "dimanche 5 janvier 2020");
    DateTimeOptions hindi = dateOptions("hi-IN");
    hindi.dateStyle = "long";
    EXPECT_EQ(formatDate(hindi, kJan5), "5 जनवरी 2020");
    DateTimeOptions japanese = dateOptions("ja-JP");
    japanese.dateStyle = "full";
    EXPECT_EQ(formatDate(japanese, kJan5), "2020年1月5日日曜日");

    const DateTimeFormatter styled = makeDateTimeFormatter(o);
    EXPECT_EQ(styled.resolved.dateStyle, "long");
    EXPECT_EQ(styled.resolved.timeStyle, "short");
    EXPECT_EQ(styled.resolved.hourCycle, "h12");
    EXPECT_EQ(styled.resolved.year, "");
}

TEST(IntlDate, ClocksAndHourCycles) {
    DateTimeOptions o = dateOptions("en-US");
    o.hour = "numeric";
    o.minute = "2-digit";
    EXPECT_EQ(formatDate(o, kJan5Afternoon), std::string("3:07") + kNarrowNbsp + "PM");
    EXPECT_EQ(makeDateTimeFormatter(o).resolved.hourCycle, "h12");
    o.second = "2-digit";
    EXPECT_EQ(formatDate(o, kJan5Afternoon), std::string("3:07:09") + kNarrowNbsp + "PM");
    o.hourCycle = "h23";
    EXPECT_EQ(formatDate(o, kJan5Afternoon), "15:07:09");
    EXPECT_EQ(makeDateTimeFormatter(o).resolved.hourCycle, "h23");
    o.hourCycle = "";
    o.hour12 = 0;
    EXPECT_EQ(formatDate(o, kJan5), "00:00:00");
    o.hour12 = -1;
    o.hourCycle = "h12";
    o.second = "";
    EXPECT_EQ(formatDate(o, kJan5), std::string("12:00") + kNarrowNbsp + "AM");
    o.hourCycle = "h11";
    EXPECT_EQ(formatDate(o, kJan5), std::string("0:00") + kNarrowNbsp + "AM");

    DateTimeOptions german = dateOptions("de-DE");
    german.hour = german.minute = "numeric";
    EXPECT_EQ(formatDate(german, kJan5Afternoon), "15:07");
    german.hour12 = 1;
    EXPECT_EQ(formatDate(german, kJan5Afternoon), "3:07 PM");
    DateTimeOptions hindi = dateOptions("hi-IN");
    hindi.hour = hindi.minute = "numeric";
    EXPECT_EQ(formatDate(hindi, kJan5Afternoon), "pm 3:07");

    DateTimeOptions fraction = dateOptions("en-US");
    fraction.minute = fraction.second = "2-digit";
    fraction.fractionalSecondDigits = 2;
    EXPECT_EQ(formatDate(fraction, kJan5Afternoon + 456), "07:09.45");

    DateTimeOptions parts = numericDate("en-US");
    parts.hour = "numeric";
    EXPECT_EQ(types(formatDateTimeToParts(makeDateTimeFormatter(parts), kJan5Afternoon)),
              "month,literal,day,literal,year,literal,hour,literal,dayPeriod");
}

TEST(IntlDate, FixedOffsetsAndUtc) {
    std::string zone;
    ASSERT_TRUE(canonicalTimeZone("utc", zone));
    EXPECT_EQ(zone, "UTC");
    ASSERT_TRUE(canonicalTimeZone("Etc/GMT", zone));
    EXPECT_EQ(zone, "UTC");
    ASSERT_TRUE(canonicalTimeZone("+0530", zone));
    EXPECT_EQ(zone, "+05:30");
    ASSERT_TRUE(canonicalTimeZone("-08", zone));
    EXPECT_EQ(zone, "-08:00");
    EXPECT_FALSE(canonicalTimeZone("+25:00", zone));
    EXPECT_FALSE(canonicalTimeZone("", zone));
    EXPECT_FALSE(canonicalTimeZone("../etc/passwd", zone));
    EXPECT_FALSE(canonicalTimeZone("Mars/Phobos", zone));
    // Files of the tz database directory that are not zones
    EXPECT_FALSE(canonicalTimeZone("localtime", zone));
    EXPECT_FALSE(canonicalTimeZone("posixrules", zone));
    EXPECT_FALSE(canonicalTimeZone("posix/Asia/Kolkata", zone));
    EXPECT_EQ(zoneOffsetAt("+05:30", kJan5).seconds, 19800);
    EXPECT_EQ(zoneOffsetAt("-08:00", kJan5).seconds, -28800);
    EXPECT_EQ(zoneOffsetAt("UTC", kJan5).seconds, 0);

    DateTimeOptions o = numericDate("en-US");
    o.timeZone = "+05:30";
    o.hour = o.minute = "numeric";
    o.timeZoneName = "short";
    // 15:07 UTC is 20:37 at +05:30
    EXPECT_EQ(formatDate(o, kJan5Afternoon), std::string("1/5/2020, 8:37") + kNarrowNbsp + "PM GMT+5:30");
    o.timeZoneName = "longOffset";
    EXPECT_EQ(formatDate(o, kJan5Afternoon), std::string("1/5/2020, 8:37") + kNarrowNbsp + "PM GMT+05:30");
    o.timeZone = "UTC";
    o.timeZoneName = "short";
    EXPECT_EQ(formatDate(o, kJan5Afternoon), std::string("1/5/2020, 3:07") + kNarrowNbsp + "PM UTC");
    o.timeZoneName = "long";
    EXPECT_EQ(formatDate(o, kJan5Afternoon), std::string("1/5/2020, 3:07") + kNarrowNbsp + "PM Coordinated Universal Time");
    // A date before 1970
    EXPECT_EQ(formatDate(numericDate("en-US"), -86400000.0), "12/31/1969");
}

TEST(IntlDate, ReadsTheTimeZoneDatabase) {
    std::string kolkata;
    if (!canonicalTimeZone("asia/kolkata", kolkata)) GTEST_SKIP() << "no tz database on this machine";
    EXPECT_EQ(kolkata, "Asia/Kolkata");
    // Asked again, in any case, the answer is the same
    std::string again;
    ASSERT_TRUE(canonicalTimeZone("ASIA/KOLKATA", again));
    EXPECT_EQ(again, "Asia/Kolkata");
    ASSERT_TRUE(canonicalTimeZone("asia/kolkata", again));
    EXPECT_EQ(again, "Asia/Kolkata");
    // The host's zone is one the database knows
    ASSERT_TRUE(canonicalTimeZone(hostTimeZone(), again));
    EXPECT_EQ(again, hostTimeZone());
    const ZoneOffset india = zoneOffsetAt(kolkata, kJan5Afternoon);
    EXPECT_EQ(india.seconds, 19800);
    EXPECT_FALSE(india.daylight);
    EXPECT_EQ(india.abbreviation, "IST");

    std::string newYork;
    ASSERT_TRUE(canonicalTimeZone("America/New_York", newYork));
    EXPECT_EQ(zoneOffsetAt(newYork, kJan5).seconds, -18000);
    // 2020-07-01 and 2045-07-01: summer time, the second one from the rule after the last transition
    const ZoneOffset summer = zoneOffsetAt(newYork, 1593561600000.0);
    EXPECT_EQ(summer.seconds, -14400);
    EXPECT_TRUE(summer.daylight);
    EXPECT_EQ(summer.abbreviation, "EDT");
    EXPECT_EQ(zoneOffsetAt(newYork, 2382480000000.0).seconds, -14400);
    EXPECT_EQ(zoneOffsetAt(newYork, 2366841600000.0).seconds, -18000);   // 2045-01-01

    DateTimeOptions o = dateOptions("en-IN");
    o.timeZone = kolkata;
    o.hour = "numeric";
    o.minute = "2-digit";
    o.timeZoneName = "short";
    EXPECT_EQ(formatDate(o, kJan5Afternoon), std::string("8:37") + kNarrowNbsp + "pm IST");
    o.locale = "en-US";
    EXPECT_EQ(formatDate(o, kJan5Afternoon), std::string("8:37") + kNarrowNbsp + "PM GMT+5:30");
    o.timeZoneName = "long";
    EXPECT_EQ(formatDate(o, kJan5Afternoon), std::string("8:37") + kNarrowNbsp + "PM India Standard Time");
    // The day changes with the zone: 20:00 UTC on the 5th is the 6th in India
    DateTimeOptions day = numericDate("en-IN");
    day.timeZone = kolkata;
    EXPECT_EQ(formatDate(day, kJan5 + 20 * 3600000.0), "6/1/2020");

    const std::vector<std::string> names = timeZoneNames();
    EXPECT_TRUE(std::is_sorted(names.begin(), names.end()));
    EXPECT_TRUE(std::binary_search(names.begin(), names.end(), std::string("UTC")));
}

// ---- relative time, lists, collation ----------------------------------------------------

TEST(IntlText, RelativeTime) {
    RelativeTimeOptions en;
    auto text = [](const RelativeTimeOptions& o, double value, const char* unit) {
        return joined(formatRelativeTime(o, value, unit));
    };
    EXPECT_EQ(text(en, -1, "day"), "1 day ago");
    EXPECT_EQ(text(en, 3, "month"), "in 3 months");
    EXPECT_EQ(text(en, -1500, "second"), "1,500 seconds ago");
    EXPECT_EQ(text(en, -0.0, "hour"), "0 hours ago");
    en.numeric = "auto";
    EXPECT_EQ(text(en, -1, "day"), "yesterday");
    EXPECT_EQ(text(en, 0, "day"), "today");
    EXPECT_EQ(text(en, 1, "year"), "next year");
    EXPECT_EQ(text(en, 2, "day"), "in 2 days");
    EXPECT_EQ(text(en, 0, "second"), "now");
    en.style = "short";
    EXPECT_EQ(text(en, -3, "hour"), "3 hr. ago");

    RelativeTimeOptions hi;
    hi.locale = "hi-IN";
    EXPECT_EQ(text(hi, -2, "day"), "2 दिन पहले");
    EXPECT_EQ(text(hi, 3, "hour"), "3 घंटे में");
    EXPECT_EQ(text(hi, -1, "hour"), "1 घंटे पहले");
    RelativeTimeOptions ru;
    ru.locale = "ru-RU";
    EXPECT_EQ(text(ru, -1, "day"), "1 день назад");
    EXPECT_EQ(text(ru, -3, "day"), "3 дня назад");
    EXPECT_EQ(text(ru, 5, "day"), "через 5 дней");
    RelativeTimeOptions de;
    de.locale = "de-DE";
    de.numeric = "auto";
    EXPECT_EQ(text(de, 1, "day"), "morgen");
    EXPECT_EQ(text(de, -2, "day"), "vor 2 Tagen");

    std::string unit = "days";
    EXPECT_TRUE(singularRelativeTimeUnit(unit));
    EXPECT_EQ(unit, "day");
    unit = "fortnight";
    EXPECT_FALSE(singularRelativeTimeUnit(unit));
    EXPECT_EQ(types(formatRelativeTime(RelativeTimeOptions(), 3, "day")), "literal,integer,literal");
}

TEST(IntlText, Lists) {
    auto list = [](const std::string& locale, const char* type, const char* style, std::vector<std::string> items) {
        ListOptions o;
        o.locale = locale;
        o.type = type;
        o.style = style;
        return joined(formatList(o, items));
    };
    EXPECT_EQ(list("en-US", "conjunction", "long", {"a", "b", "c"}), "a, b, and c");
    EXPECT_EQ(list("en-US", "conjunction", "long", {"a", "b"}), "a and b");
    EXPECT_EQ(list("en-US", "conjunction", "long", {"a"}), "a");
    EXPECT_EQ(list("en-US", "conjunction", "long", {}), "");
    EXPECT_EQ(list("en-GB", "conjunction", "long", {"a", "b", "c"}), "a, b and c");
    EXPECT_EQ(list("en-US", "disjunction", "long", {"a", "b", "c"}), "a, b, or c");
    EXPECT_EQ(list("en-US", "unit", "narrow", {"3 ft", "7 in"}), "3 ft 7 in");
    EXPECT_EQ(list("hi-IN", "conjunction", "long", {"क", "ख"}), "क और ख");
    EXPECT_EQ(list("de-DE", "conjunction", "long", {"a", "b", "c"}), "a, b und c");
    EXPECT_EQ(list("fr-FR", "disjunction", "long", {"a", "b", "c"}), "a, b ou c");
    EXPECT_EQ(list("ja-JP", "conjunction", "long", {"a", "b", "c"}), "a、b、c");
    ListOptions o;
    EXPECT_EQ(types(formatList(o, {"a", "b"})), "element,literal,element");
}

TEST(IntlText, Collation) {
    CollatorOptions en;
    std::vector<std::string> words = {"b", "a", "C", "A", "ä", "z"};
    std::sort(words.begin(), words.end(), [&en](const std::string& x, const std::string& y) { return collate(en, x, y) < 0; });
    EXPECT_EQ(words, (std::vector<std::string>{"a", "A", "ä", "b", "C", "z"}));
    EXPECT_EQ(collate(en, "abc", "abc"), 0);
    EXPECT_LT(collate(en, "ab", "abc"), 0);
    EXPECT_LT(collate(en, "a b", "ab"), 0);

    CollatorOptions base;
    base.sensitivity = "base";
    EXPECT_EQ(collate(base, "a", "Á"), 0);
    EXPECT_NE(collate(base, "a", "b"), 0);
    CollatorOptions accent;
    accent.sensitivity = "accent";
    EXPECT_LT(collate(accent, "a", "á"), 0);
    EXPECT_EQ(collate(accent, "a", "A"), 0);
    CollatorOptions byCase;
    byCase.sensitivity = "case";
    EXPECT_EQ(collate(byCase, "a", "á"), 0);
    EXPECT_LT(collate(byCase, "a", "A"), 0);
    CollatorOptions upperFirst;
    upperFirst.caseFirst = "upper";
    EXPECT_LT(collate(upperFirst, "A", "a"), 0);

    CollatorOptions numeric;
    numeric.numeric = true;
    EXPECT_LT(collate(numeric, "a2", "a10"), 0);
    EXPECT_GT(collate(en, "a2", "a10"), 0);
    EXPECT_EQ(collate(numeric, "007", "7"), 0);
    CollatorOptions noPunctuation;
    noPunctuation.ignorePunctuation = true;
    EXPECT_EQ(collate(noPunctuation, "co-op", "coop"), 0);

    // ñ is a letter of its own in Spanish, an accented n elsewhere
    CollatorOptions es;
    es.locale = "es-ES";
    EXPECT_LT(collate(es, "nz", "ñ"), 0);
    EXPECT_LT(collate(es, "ñ", "o"), 0);
    EXPECT_LT(collate(en, "ñ", "nz"), 0);

    // Devanagari: alphabet order, a nukta letter right after its base letter. Cyrillic: ё with е, small before capital
    CollatorOptions hi;
    hi.locale = "hi-IN";
    EXPECT_LT(collate(hi, "क", "ख"), 0);
    EXPECT_LT(collate(hi, "अ", "क"), 0);
    EXPECT_LT(collate(hi, "क", "क़"), 0);
    EXPECT_LT(collate(hi, "क़", "ख"), 0);
    EXPECT_EQ(collate(hi, "\xE0\xA5\x98", "\xE0\xA4\x95\xE0\xA4\xBC"), 0);   // U+0958 and U+0915 U+093C
    CollatorOptions ru;
    ru.locale = "ru-RU";
    EXPECT_LT(collate(ru, "ёж", "ель"), 0);
    EXPECT_GT(collate(ru, "Я", "я"), 0);
    EXPECT_LT(collate(ru, "а", "Б"), 0);
}

// ---- segmentation ----------------------------------------------------------------------

TEST(IntlSegmenter, GraphemeClusters) {
    using V = std::vector<std::string>;
    EXPECT_EQ(pieces("abc", Granularity::Grapheme), (V{"a", "b", "c"}));
    EXPECT_EQ(pieces("e\xCC\x81x", Granularity::Grapheme), (V{"e\xCC\x81", "x"}));
    EXPECT_EQ(pieces("a\r\nb", Granularity::Grapheme), (V{"a", "\r\n", "b"}));
    // Devanagari: a conjunct joined by a virama is one cluster
    EXPECT_EQ(pieces("नमस्ते", Granularity::Grapheme), (V{"न", "म", "स्ते"}));
    EXPECT_EQ(pieces("क्षत्रिय", Granularity::Grapheme), (V{"क्ष", "त्रि", "य"}));
    EXPECT_EQ(pieces("কিন্তু", Granularity::Grapheme), (V{"কি", "ন্তু"}));
    // Emoji: a family joined by ZWJ, a skin tone, two flags
    EXPECT_EQ(pieces("👨‍👩‍👧!", Granularity::Grapheme), (V{"👨‍👩‍👧", "!"}));
    EXPECT_EQ(pieces("👍🏽a", Granularity::Grapheme), (V{"👍🏽", "a"}));
    EXPECT_EQ(pieces("🇮🇳🇺🇸", Granularity::Grapheme), (V{"🇮🇳", "🇺🇸"}));
    EXPECT_EQ(pieces("한국", Granularity::Grapheme), (V{"한", "국"}));
    EXPECT_TRUE(pieces("", Granularity::Grapheme).empty());

    // Indexes count UTF-16 units: the emoji takes two
    const std::vector<Segment> segments = segmentText("a😀b", Granularity::Grapheme);
    ASSERT_EQ(segments.size(), 3u);
    EXPECT_EQ(segments[1].utf16Start, 1u);
    EXPECT_EQ(segments[2].utf16Start, 3u);
    EXPECT_EQ(segments[2].utf16End, 4u);
}

TEST(IntlSegmenter, WordsAndSentences) {
    using V = std::vector<std::string>;
    EXPECT_EQ(pieces("Hello, world!", Granularity::Word), (V{"Hello", ",", " ", "world", "!"}));
    EXPECT_EQ(pieces("can't stop", Granularity::Word), (V{"can't", " ", "stop"}));
    EXPECT_EQ(pieces("pi is 3.14", Granularity::Word), (V{"pi", " ", "is", " ", "3.14"}));
    EXPECT_EQ(pieces("snake_case x", Granularity::Word), (V{"snake_case", " ", "x"}));
    EXPECT_EQ(pieces("नमस्ते दुनिया", Granularity::Word), (V{"नमस्ते", " ", "दुनिया"}));
    // Spaces in a row are one segment (WB3d); a tab and a no-break space are not spaces of that kind
    EXPECT_EQ(pieces("a  b", Granularity::Word), (V{"a", "  ", "b"}));
    EXPECT_EQ(pieces("a\t b", Granularity::Word), (V{"a", "\t", " ", "b"}));
    EXPECT_EQ(pieces("a\xC2\xA0 b", Granularity::Word), (V{"a", "\xC2\xA0", " ", "b"}));
    const std::vector<Segment> words = segmentText("Hello, world!", Granularity::Word);
    ASSERT_EQ(words.size(), 5u);
    EXPECT_TRUE(words[0].wordLike);
    EXPECT_FALSE(words[1].wordLike);
    EXPECT_FALSE(words[2].wordLike);
    EXPECT_TRUE(words[3].wordLike);
    EXPECT_EQ(words[3].utf16Start, 7u);

    EXPECT_EQ(pieces("Hello world. How are you? Fine.", Granularity::Sentence),
              (V{"Hello world. ", "How are you? ", "Fine."}));
    // A full stop inside a number or before a small letter does not end the sentence
    EXPECT_EQ(pieces("It costs 3.50 today. Yes.", Granularity::Sentence), (V{"It costs 3.50 today. ", "Yes."}));
    EXPECT_EQ(pieces("See e.g. this one. Done", Granularity::Sentence), (V{"See e.g. this one. ", "Done"}));
    EXPECT_EQ(pieces("यह पहला है। यह दूसरा है।", Granularity::Sentence), (V{"यह पहला है। ", "यह दूसरा है।"}));
}

TEST(IntlText, DisplayNames) {
    EXPECT_EQ(displayName("language", "long", "hi"), "Hindi");
    EXPECT_EQ(displayName("language", "long", "en-US"), "American English");
    EXPECT_EQ(displayName("language", "long", "hi-IN"), "Hindi (India)");
    EXPECT_EQ(displayName("region", "long", "IN"), "India");
    EXPECT_EQ(displayName("script", "long", "Deva"), "Devanagari");
    EXPECT_EQ(displayName("currency", "long", "INR"), "Indian Rupee");
    EXPECT_EQ(displayName("region", "long", "ZZ"), "");
}

// ---- through the Intl object -------------------------------------------------------------

namespace {

using namespace Zepra::Runtime;

class IntlScript : public ::testing::Test {
protected:
    IntlScript() : context_(&vm_) {
        global_ = new GlobalObject(&context_);
        global_->initialize();
        global_->installInto(vm_);
        run("function failure(f) { try { f(); return 'no error'; } catch (e) { return e.name; } }"
            "var day = new Date(Date.UTC(2020, 0, 5, 15, 7, 9));");
    }

    // The value of `r` after running `source`, as a string
    std::string run(const std::string& source) {
        void* chunk = vm_.compile("var r;\n" + source, "intl_test");
        EXPECT_NE(chunk, nullptr) << source;
        if (!chunk) return "<syntax error>";
        ExecutionResult result = vm_.execute(static_cast<const Zepra::Bytecode::BytecodeChunk*>(chunk));
        EXPECT_EQ(result.status, ExecutionResult::Status::Success) << result.error << "\n" << source;
        return vm_.getGlobal("r").toString();
    }

    VM vm_{nullptr};
    Context context_;
    GlobalObject* global_ = nullptr;
};

} // namespace

TEST_F(IntlScript, NumberFormat) {
    EXPECT_EQ(run("r = new Intl.NumberFormat('en-IN').format(1234567.89);"), "12,34,567.89");
    EXPECT_EQ(run("r = new Intl.NumberFormat('en-IN', { notation: 'compact' }).format(250000);"), "2.5L");
    EXPECT_EQ(run("r = new Intl.NumberFormat('hi-IN', { notation: 'compact', compactDisplay: 'long' }).format(30000000);"),
              "3 करोड़");
    EXPECT_EQ(run("r = new Intl.NumberFormat('en-IN', { style: 'currency', currency: 'inr', maximumFractionDigits: 0 })"
                  ".format(1234567.5);"), "₹12,34,568");
    EXPECT_EQ(run("r = new Intl.NumberFormat('hi-IN-u-nu-deva').format(1234567);"), "१२,३४,५६७");
    EXPECT_EQ(run("r = new Intl.NumberFormat('hi-IN', { numberingSystem: 'deva' }).format(42);"), "४२");
    EXPECT_EQ(run("r = new Intl.NumberFormat('en-US', { minimumFractionDigits: 2 }).format(5);"), "5.00");
    EXPECT_EQ(run("r = new Intl.NumberFormat('en-US', { maximumSignificantDigits: 2 }).format(12345);"), "12,000");
    EXPECT_EQ(run("r = new Intl.NumberFormat('en-US', { style: 'percent' }).format(0.256);"), "26%");
    EXPECT_EQ(run("r = new Intl.NumberFormat('en-US', { useGrouping: false }).format(1234567);"), "1234567");
    // useGrouping: every falsy value is false, true is "always", the strings "true" and "false" are the default
    EXPECT_EQ(run("r = [0, '', null].map(g => new Intl.NumberFormat('en-US', { useGrouping: g }).format(1234567)).join();"),
              "1234567,1234567,1234567");
    EXPECT_EQ(run("r = ['true', 'false', true, 'min2'].map(g => new Intl.NumberFormat('es-ES', { useGrouping: g })"
                  ".resolvedOptions().useGrouping).join();"), "auto,auto,always,min2");
    EXPECT_EQ(run("r = failure(() => new Intl.NumberFormat('en', { useGrouping: 'sometimes' }));"), "RangeError");
    EXPECT_EQ(run("r = new Intl.NumberFormat('en-IN').format(12345678901234567890n);"), "1,23,45,67,89,01,23,45,67,890");
    EXPECT_EQ(run("r = new Intl.NumberFormat('en-US').format('1234.5');"), "1,234.5");
    EXPECT_EQ(run("r = new Intl.NumberFormat('en-US').formatRange(3, 5);"), "3–5");
    EXPECT_EQ(run("r = new Intl.NumberFormat('en-IN').formatToParts(123456).map(p => p.type + ':' + p.value).join(' ');"),
              "integer:1 group:, integer:23 group:, integer:456");
    EXPECT_EQ(run("r = new Intl.NumberFormat('en-US').formatRangeToParts(3, 5).map(p => p.source).join();"),
              "startRange,shared,endRange");
    // format is an accessor that gives the same bound function each time
    EXPECT_EQ(run("var nf = new Intl.NumberFormat('en-IN'); var f = nf.format;"
                  "r = [f === nf.format, f(100000), [1000, 2000000].map(nf.format).join(' '),"
                  " Object.prototype.hasOwnProperty.call(nf, 'format')].join('|');"),
              "true|1,00,000|1,000 20,00,000|false");
}

TEST_F(IntlScript, NumberFormatResolvedOptionsAndErrors) {
    EXPECT_EQ(run("var o = new Intl.NumberFormat('en-IN-u-nu-deva').resolvedOptions();"
                  "r = [o.locale, o.numberingSystem, o.style, o.minimumFractionDigits, o.maximumFractionDigits,"
                  " o.useGrouping, o.notation, o.signDisplay, o.roundingMode].join('|');"),
              "en-IN-u-nu-deva|deva|decimal|0|3|auto|standard|auto|halfExpand");
    EXPECT_EQ(run("var o = new Intl.NumberFormat('bn-IN').resolvedOptions(); r = o.locale + '|' + o.numberingSystem;"),
              "bn-IN|beng");
    EXPECT_EQ(run("var o = new Intl.NumberFormat('en-US', { style: 'currency', currency: 'JPY' }).resolvedOptions();"
                  "r = [o.currency, o.currencyDisplay, o.minimumFractionDigits, o.maximumFractionDigits].join('|');"),
              "JPY|symbol|0|0");
    EXPECT_EQ(run("var o = new Intl.NumberFormat('en', { notation: 'compact' }).resolvedOptions();"
                  "r = [o.useGrouping, o.compactDisplay, o.roundingPriority, o.maximumSignificantDigits].join('|');"),
              "min2|short|morePrecision|2");
    EXPECT_EQ(run("r = new Intl.NumberFormat('en', { useGrouping: false }).resolvedOptions().useGrouping;"), "false");
    // Only locales with data are reported
    EXPECT_EQ(run("r = Intl.NumberFormat.supportedLocalesOf(['ta-IN', 'xx-XX', 'en-IN', 'sw']).join();"), "ta-IN,en-IN");
    EXPECT_EQ(run("r = Intl.DateTimeFormat.supportedLocalesOf(['ta-IN', 'hi-IN', 'en-IN']).join();"), "hi-IN,en-IN");
    EXPECT_EQ(run("r = new Intl.NumberFormat(['sw', 'hi-IN']).resolvedOptions().locale;"), "hi-IN");
    EXPECT_EQ(run("r = new Intl.NumberFormat('en-ZA').resolvedOptions().locale;"), "en");

    EXPECT_EQ(run("r = failure(() => new Intl.NumberFormat('en', { style: 'currency' }));"), "TypeError");
    EXPECT_EQ(run("r = failure(() => new Intl.NumberFormat('en', { style: 'currency', currency: 'rupee' }));"), "RangeError");
    EXPECT_EQ(run("r = failure(() => new Intl.NumberFormat('en', { style: 'unit', unit: 'parsec' }));"), "RangeError");
    EXPECT_EQ(run("r = failure(() => new Intl.NumberFormat('en_US'));"), "RangeError");
    EXPECT_EQ(run("r = failure(() => new Intl.NumberFormat('en', { maximumFractionDigits: 101 }));"), "RangeError");
    EXPECT_EQ(run("r = failure(() => new Intl.NumberFormat('en', { minimumFractionDigits: 3, maximumFractionDigits: 1 }));"),
              "RangeError");
    EXPECT_EQ(run("r = failure(() => new Intl.NumberFormat('en', { notation: 'tiny' }));"), "RangeError");
    EXPECT_EQ(run("r = failure(() => new Intl.NumberFormat('en', { roundingIncrement: 3 }));"), "RangeError");
    EXPECT_EQ(run("r = failure(() => new Intl.NumberFormat('en').formatRange(1, NaN));"), "RangeError");
    EXPECT_EQ(run("r = failure(() => Intl.NumberFormat.prototype.format);"), "TypeError");
}

TEST_F(IntlScript, ToLocaleStringOfNumberAndBigInt) {
    EXPECT_EQ(run("r = (1234567.891).toLocaleString('en-IN');"), "12,34,567.891");
    EXPECT_EQ(run("r = (1234567.891).toLocaleString('en-US');"), "1,234,567.891");
    EXPECT_EQ(run("r = (1234567.891).toLocaleString('de-DE');"), "1.234.567,891");
    EXPECT_EQ(run("r = (1500).toLocaleString('en-IN', { style: 'currency', currency: 'INR' });"), "₹1,500.00");
    EXPECT_EQ(run("r = (0.5).toLocaleString('en-US', { style: 'percent' });"), "50%");
    EXPECT_EQ(run("r = (12345678n).toLocaleString('en-IN');"), "1,23,45,678");
    EXPECT_EQ(run("r = (123456789012345678901234567890n).toLocaleString('en-US');"),
              "123,456,789,012,345,678,901,234,567,890");
    EXPECT_EQ(run("r = (1234567).toLocaleString('hi-IN-u-nu-deva');"), "१२,३४,५६७");
    EXPECT_EQ(run("r = NaN.toLocaleString('en-US') + '|' + (-Infinity).toLocaleString('en-US');"), "NaN|-∞");
    EXPECT_EQ(run("r = failure(() => (1).toLocaleString('en', { minimumFractionDigits: -1 }));"), "RangeError");
}

TEST_F(IntlScript, DateTimeFormat) {
    EXPECT_EQ(run("r = new Intl.DateTimeFormat('en-US', { timeZone: 'UTC' }).format(day);"), "1/5/2020");
    EXPECT_EQ(run("r = new Intl.DateTimeFormat('en-IN', { timeZone: 'UTC', dateStyle: 'long' }).format(day);"),
              "5 January 2020");
    EXPECT_EQ(run("r = new Intl.DateTimeFormat('hi-IN', { timeZone: 'UTC', day: 'numeric', month: 'long', year: 'numeric',"
                  " weekday: 'long' }).format(day);"), "रविवार, 5 जनवरी 2020");
    EXPECT_EQ(run("r = new Intl.DateTimeFormat('de-DE', { timeZone: 'UTC', hour: '2-digit', minute: '2-digit' }).format(day);"),
              "15:07");
    EXPECT_EQ(run("r = new Intl.DateTimeFormat('en-US', { timeZone: '+05:30', hour: 'numeric', minute: 'numeric',"
                  " hour12: false }).format(day);"), "20:37");
    EXPECT_EQ(run("r = new Intl.DateTimeFormat('en-US', { timeZone: 'UTC', year: 'numeric', month: 'short' })"
                  ".formatToParts(day).map(p => p.type).join();"), "month,literal,year");
    EXPECT_EQ(run("r = new Intl.DateTimeFormat('en-US', { timeZone: 'UTC' }).formatRange(day, day);"), "1/5/2020");
    EXPECT_EQ(run("r = new Intl.DateTimeFormat('en-US', { timeZone: 'UTC' })"
                  ".formatRange(day, new Date(Date.UTC(2020, 0, 9)));"), "1/5/2020 – 1/9/2020");
    EXPECT_EQ(run("var o = new Intl.DateTimeFormat('en-GB', { timeZone: 'utc' }).resolvedOptions();"
                  "r = [o.locale, o.calendar, o.numberingSystem, o.timeZone, o.day, o.month, o.year, o.hour].join('|');"),
              "en-GB|gregory|latn|UTC|2-digit|2-digit|numeric|");
    EXPECT_EQ(run("var o = new Intl.DateTimeFormat('en-US', { timeZone: 'UTC', timeStyle: 'short' }).resolvedOptions();"
                  "r = [o.timeStyle, o.hourCycle, o.hour12, o.hour].join('|');"), "short|h12|true|");
    EXPECT_EQ(run("var o = new Intl.DateTimeFormat('en-US-u-hc-h23', { hour: 'numeric' }).resolvedOptions();"
                  "r = [o.locale, o.hourCycle, o.hour12].join('|');"), "en-US-u-hc-h23|h23|false");
    EXPECT_EQ(run("r = typeof new Intl.DateTimeFormat().resolvedOptions().timeZone;"), "string");
    EXPECT_EQ(run("var f = new Intl.DateTimeFormat('en-US', { timeZone: 'UTC' }); r = f.format === f.format;"), "true");

    EXPECT_EQ(run("r = failure(() => new Intl.DateTimeFormat('en', { timeZone: 'Mars/Phobos' }));"), "RangeError");
    EXPECT_EQ(run("r = failure(() => new Intl.DateTimeFormat('en').format(new Date(NaN)));"), "RangeError");
    EXPECT_EQ(run("r = failure(() => new Intl.DateTimeFormat('en', { dateStyle: 'long', year: 'numeric' }));"), "TypeError");
    EXPECT_EQ(run("r = failure(() => new Intl.DateTimeFormat('en', { month: 'tiny' }));"), "RangeError");
}

TEST_F(IntlScript, ToLocaleStringOfDate) {
    EXPECT_EQ(run("r = day.toLocaleDateString('en-IN', { timeZone: 'UTC' });"), "5/1/2020");
    EXPECT_EQ(run("r = day.toLocaleDateString('en-US', { timeZone: 'UTC' });"), "1/5/2020");
    EXPECT_EQ(run("r = day.toLocaleTimeString('de-DE', { timeZone: 'UTC' });"), "15:07:09");
    EXPECT_EQ(run("r = day.toLocaleString('de-DE', { timeZone: 'UTC' });"), "5.1.2020, 15:07:09");
    EXPECT_EQ(run("r = day.toLocaleString('en-US', { timeZone: 'UTC' });"), "1/5/2020, 3:07:09\xE2\x80\xAFPM");
    EXPECT_EQ(run("r = day.toLocaleDateString('hi-IN', { timeZone: 'UTC', dateStyle: 'full' });"), "रविवार, 5 जनवरी 2020");
    // Asking for one field gives just that field
    EXPECT_EQ(run("r = day.toLocaleDateString('en-US', { timeZone: 'UTC', month: 'long' });"), "January");
    EXPECT_EQ(run("r = day.toLocaleTimeString('en-GB', { timeZone: 'UTC', hour: '2-digit', minute: '2-digit' });"), "15:07");
    EXPECT_EQ(run("r = new Date(NaN).toLocaleString('en-US');"), "Invalid Date");
    EXPECT_EQ(run("r = failure(() => day.toLocaleDateString('en', { timeStyle: 'short' }));"), "TypeError");
    EXPECT_EQ(run("r = typeof day.toLocaleString();"), "string");
}

TEST_F(IntlScript, PluralRulesRelativeTimeAndLists) {
    EXPECT_EQ(run("var p = new Intl.PluralRules('en-US'); r = [p.select(0), p.select(1), p.select(2)].join();"),
              "other,one,other");
    EXPECT_EQ(run("var p = new Intl.PluralRules('en-US', { type: 'ordinal' });"
                  "r = [1, 2, 3, 4, 11, 21].map(n => p.select(n)).join();"), "one,two,few,other,other,one");
    EXPECT_EQ(run("r = new Intl.PluralRules('en-US', { minimumFractionDigits: 1 }).select(1);"), "other");
    EXPECT_EQ(run("r = new Intl.PluralRules('ru').resolvedOptions().pluralCategories.join();"), "one,few,many,other");
    EXPECT_EQ(run("r = new Intl.PluralRules('ru').selectRange(1, 3);"), "few");
    EXPECT_EQ(run("r = new Intl.PluralRules('hi-IN').resolvedOptions().locale;"), "hi-IN");

    EXPECT_EQ(run("r = new Intl.RelativeTimeFormat('en').format(-3, 'days');"), "3 days ago");
    EXPECT_EQ(run("r = new Intl.RelativeTimeFormat('en', { numeric: 'auto' }).format(1, 'day');"), "tomorrow");
    EXPECT_EQ(run("r = new Intl.RelativeTimeFormat('hi').format(2, 'day');"), "2 दिन में");
    EXPECT_EQ(run("r = new Intl.RelativeTimeFormat('en').formatToParts(2, 'hours')"
                  ".map(p => p.type + ':' + (p.unit || '')).join();"), "literal:,integer:hour,literal:");
    EXPECT_EQ(run("r = failure(() => new Intl.RelativeTimeFormat('en').format(1, 'fortnight'));"), "RangeError");
    EXPECT_EQ(run("r = failure(() => new Intl.RelativeTimeFormat('en').format(Infinity, 'day'));"), "RangeError");

    EXPECT_EQ(run("r = new Intl.ListFormat('en-US').format(['a', 'b', 'c']);"), "a, b, and c");
    EXPECT_EQ(run("r = new Intl.ListFormat('hi', { type: 'disjunction' }).format(['क', 'ख']);"), "क या ख");
    EXPECT_EQ(run("r = new Intl.ListFormat('en', { style: 'narrow', type: 'unit' }).formatToParts(['1', '2'])"
                  ".map(p => p.type).join();"), "element,literal,element");
    EXPECT_EQ(run("r = failure(() => new Intl.ListFormat('en').format([1, 2]));"), "TypeError");
    // Any iterable of strings is a list: a Set, a generator, a string (by code point)
    EXPECT_EQ(run("r = new Intl.ListFormat('en-US').format(new Set(['a', 'b', 'c']));"), "a, b, and c");
    EXPECT_EQ(run("function* two() { yield 'x'; yield 'y'; } r = new Intl.ListFormat('en-GB').format(two());"), "x and y");
    EXPECT_EQ(run("r = new Intl.ListFormat('en-US', { type: 'disjunction' }).format('abc');"), "a, b, or c");
    EXPECT_EQ(run("r = new Intl.ListFormat('en').format();"), "");
    EXPECT_EQ(run("r = failure(() => new Intl.ListFormat('en').format(5));"), "TypeError");
}

TEST_F(IntlScript, CollatorSegmenterLocaleAndTheRest) {
    EXPECT_EQ(run("r = ['b', 'a', 'C', 'A', 'ä'].sort(new Intl.Collator('en').compare).join();"), "a,A,ä,b,C");
    EXPECT_EQ(run("r = ['a10', 'a2', 'a1'].sort(new Intl.Collator('en', { numeric: true }).compare).join();"), "a1,a2,a10");
    EXPECT_EQ(run("r = new Intl.Collator('en', { sensitivity: 'base' }).compare('a', 'Á');"), "0");
    EXPECT_EQ(run("var o = new Intl.Collator('en-u-kn').resolvedOptions();"
                  "r = [o.locale, o.numeric, o.sensitivity, o.usage, o.caseFirst, o.collation].join('|');"),
              "en-u-kn|true|variant|sort|false|default");
    EXPECT_EQ(run("r = ['ख', 'क', 'अ'].sort(new Intl.Collator('hi').compare).join('');"), "अकख");

    EXPECT_EQ(run("r = [...new Intl.Segmenter('hi').segment('नमस्ते')].map(s => s.segment + '@' + s.index).join();"),
              "न@0,म@1,स्ते@2");
    EXPECT_EQ(run("r = [...new Intl.Segmenter('en', { granularity: 'word' }).segment('Hi, you')]"
                  ".filter(s => s.isWordLike).map(s => s.segment).join();"), "Hi,you");
    EXPECT_EQ(run("var s = new Intl.Segmenter('en', { granularity: 'word' }).segment('Hi, you');"
                  "r = [s.containing(5).segment, s.containing(5).index, s.containing(2).segment === ',',"
                  " s.containing(99)].join('|');"), "you|4|true|");
    EXPECT_EQ(run("r = [...new Intl.Segmenter('en', { granularity: 'sentence' }).segment('One. Two.')].length;"), "2");
    EXPECT_EQ(run("r = new Intl.Segmenter('en').resolvedOptions().granularity;"), "grapheme");

    EXPECT_EQ(run("var l = new Intl.Locale('EN-latn-us-u-nu-deva-hc-h23');"
                  "r = [l.toString(), l.baseName, l.language, l.script, l.region, l.numberingSystem, l.hourCycle,"
                  " l.calendar, l.numeric].join('|');"),
              "en-Latn-US-u-hc-h23-nu-deva|en-Latn-US|en|Latn|US|deva|h23||false");
    EXPECT_EQ(run("r = new Intl.Locale('hi').maximize().toString() + '|' + new Intl.Locale('en-Latn-US').minimize().toString();"),
              "hi-Deva-IN|en");
    EXPECT_EQ(run("r = new Intl.Locale('en', { region: 'in', numberingSystem: 'deva', calendar: 'gregory' }).toString();"),
              "en-IN-u-ca-gregory-nu-deva");
    EXPECT_EQ(run("r = new Intl.NumberFormat(new Intl.Locale('en-IN')).format(100000);"), "1,00,000");
    EXPECT_EQ(run("r = failure(() => new Intl.Locale('en', { region: 'India' }));"), "RangeError");
    EXPECT_EQ(run("r = failure(() => new Intl.Locale());"), "TypeError");

    EXPECT_EQ(run("r = Intl.getCanonicalLocales(['EN-us', 'hi-in', 'en-US']).join();"), "en-US,hi-IN");
    EXPECT_EQ(run("r = failure(() => Intl.getCanonicalLocales('en_US'));"), "RangeError");
    EXPECT_EQ(run("r = Intl.supportedValuesOf('calendar').join();"), "gregory");
    EXPECT_EQ(run("var n = Intl.supportedValuesOf('numberingSystem');"
                  "r = [n.includes('deva'), n.includes('latn'), n.includes('roman')].join();"), "true,true,false");
    EXPECT_EQ(run("var c = Intl.supportedValuesOf('currency'); r = c.includes('INR') && c.includes('USD');"), "true");
    EXPECT_EQ(run("r = Intl.supportedValuesOf('unit').includes('kilometer');"), "true");
    EXPECT_EQ(run("r = Intl.supportedValuesOf('timeZone').includes('UTC');"), "true");
    EXPECT_EQ(run("r = failure(() => Intl.supportedValuesOf('colour'));"), "RangeError");

    EXPECT_EQ(run("r = new Intl.DisplayNames('en', { type: 'region' }).of('in');"), "India");
    EXPECT_EQ(run("r = new Intl.DisplayNames('en', { type: 'language' }).of('hi-IN');"), "Hindi (India)");
    EXPECT_EQ(run("r = new Intl.DisplayNames('en', { type: 'region' }).of('ZZ');"), "ZZ");
    EXPECT_EQ(run("r = String(new Intl.DisplayNames('en', { type: 'region', fallback: 'none' }).of('ZZ'));"), "undefined");
    EXPECT_EQ(run("r = failure(() => new Intl.DisplayNames('en'));"), "TypeError");
    EXPECT_EQ(run("r = Object.prototype.toString.call(new Intl.NumberFormat('en')) + Object.prototype.toString.call(Intl);"),
              "[object Intl.NumberFormat][object Intl]");
}
