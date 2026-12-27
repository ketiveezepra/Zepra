// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file intl_number.cpp
 * @brief Number formatting for Intl.NumberFormat (ECMA-402 section 15)
 *
 * The locale tables below are written from CLDR: separators, the grouping of
 * the Indian numbering (12,34,567), the default numbering system, the place of
 * the currency and percent signs, and the compact forms (K/M, lakh/crore, 万/億).
 */

#include "builtins/intl_number.hpp"
#include "builtins/intl_text.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace Zepra::IntlCore {

namespace {

const char* const kNbsp = "\xC2\xA0";          // U+00A0 no-break space
const char* const kNarrowNbsp = "\xE2\x80\xAF"; // U+202F narrow no-break space

// ---- locale data -------------------------------------------------------------------

struct NumberLocale {
    const char* id;
    const char* group;
    const char* decimal;
    bool indianGrouping;         // 3 digits, then groups of 2
    int minimumGroupingDigits;   // 2: "1234" is not grouped, "12.345" is
    const char* numberingSystem;
    const char* percentSpace;    // between the number and the percent sign
    bool currencyBefore;
    const char* currencySpace;   // between the currency and the number
    bool accountingParentheses;  // currencySign "accounting" writes (1.00)
    const char* compact;         // key of the compact table
};

// A locale that is not listed takes the row of its language
const NumberLocale kNumberLocaleRows[] = {
    {"en", ",", ".", false, 1, "latn", "", true, "", true, "en"},
    {"en-IN", ",", ".", true, 1, "latn", "", true, "", true, "en-IN"},
    {"hi", ",", ".", true, 1, "latn", "", true, "", true, "hi"},
    {"bn", ",", ".", true, 1, "beng", "", false, "", true, "bn"},
    {"mr", ",", ".", true, 1, "deva", "", true, "", true, "mr"},
    {"ta", ",", ".", true, 1, "latn", "", true, "", true, "ta"},
    {"te", ",", ".", true, 1, "latn", "", true, "", true, "te"},
    {"gu", ",", ".", true, 1, "latn", "", true, "", true, "gu"},
    {"kn", ",", ".", true, 1, "latn", "", true, "", true, "kn"},
    {"ml", ",", ".", true, 1, "latn", "", true, "", true, "ml"},
    {"pa", ",", ".", true, 1, "latn", "", true, kNbsp, true, "pa"},
    {"or", ",", ".", true, 1, "latn", "", true, "", true, "or"},
    {"as", ",", ".", true, 1, "beng", "", true, kNbsp, true, "as"},
    {"ur", ",", ".", false, 1, "latn", "", true, kNbsp, false, "ur"},
    {"ur-IN", ",", ".", true, 1, "arabext", "", true, kNbsp, false, "ur"},
    {"de", ".", ",", false, 1, "latn", kNbsp, false, kNbsp, false, "de"},
    {"fr", kNarrowNbsp, ",", false, 1, "latn", kNarrowNbsp, false, kNbsp, true, "fr"},
    {"es", ".", ",", false, 2, "latn", kNbsp, false, kNbsp, false, "es"},
    {"it", ".", ",", false, 2, "latn", "", false, kNbsp, false, "it"},
    {"pt", ".", ",", false, 1, "latn", "", true, kNbsp, false, "pt"},
    {"pt-PT", kNbsp, ",", false, 2, "latn", "", false, kNbsp, false, "pt-PT"},
    {"ru", kNbsp, ",", false, 1, "latn", kNbsp, false, kNbsp, false, "ru"},
    {"ja", ",", ".", false, 1, "latn", "", true, "", true, "ja"},
    {"zh", ",", ".", false, 1, "latn", "", true, "", true, "zh"},
    {"ar", ",", ".", false, 1, "latn", "", false, kNbsp, false, "ar"},
    {"ar-EG", ",", ".", false, 1, "arab", "", false, kNbsp, false, "ar"},
    {"ar-SA", ",", ".", false, 1, "arab", "", false, kNbsp, false, "ar"},
};

std::string languageOf(const std::string& locale) { return locale.substr(0, locale.find('-')); }

const NumberLocale& numberLocale(const std::string& locale) {
    for (const NumberLocale& row : kNumberLocaleRows) {
        if (locale == row.id) return row;
    }
    const std::string language = languageOf(locale);
    for (const NumberLocale& row : kNumberLocaleRows) {
        if (language == row.id) return row;
    }
    return kNumberLocaleRows[0];
}

// One step of the compact notation: numbers from 10^exponent on are divided
// by it and get the text. A null text leaves the step out of that display.
// The long text has its plural forms split by '|': one form, "one|other",
// or "one|few|many|other".
struct CompactStep {
    const char* key;
    int exponent;
    const char* shortText;
    const char* longText;
};

const CompactStep kCompactSteps[] = {
    {"en", 3, "K", " thousand"}, {"en", 6, "M", " million"}, {"en", 9, "B", " billion"}, {"en", 12, "T", " trillion"},
    {"en-IN", 3, "K", " thousand"}, {"en-IN", 5, "L", " lakh"}, {"en-IN", 7, "Cr", " crore"},
    {"en-IN", 10, "KCr", nullptr}, {"en-IN", 12, "LCr", " lakh crore"},
    {"hi", 3, " हज़ार", " हज़ार"}, {"hi", 5, " लाख", " लाख"}, {"hi", 7, " क॰", " करोड़"}, {"hi", 9, " अ॰", " अरब"},
    {"hi", 11, " ख॰", " खरब"}, {"hi", 13, " नील", " नील"},
    {"bn", 3, " হা", " হাজার"}, {"bn", 5, " লা", " লাখ"}, {"bn", 7, " কো", " কোটি"},
    {"mr", 3, " ह", " हजार"}, {"mr", 5, " लाख", " लाख"}, {"mr", 7, " कोटी", " कोटी"}, {"mr", 9, " अब्ज", " अब्ज"},
    {"gu", 3, " હજાર", " હજાર"}, {"gu", 5, " લાખ", " લાખ"}, {"gu", 7, " કરોડ", " કરોડ"}, {"gu", 9, " અબજ", " અબજ"},
    {"ta", 3, " ஆயிரம்", " ஆயிரம்"}, {"ta", 5, " லட்சம்", " லட்சம்"}, {"ta", 7, " கோடி", " கோடி"},
    {"te", 3, " వేలు", " వేలు"}, {"te", 5, " లక్షలు", " లక్షలు"}, {"te", 7, " కోట్లు", " కోట్లు"},
    {"kn", 3, " ಸಾವಿರ", " ಸಾವಿರ"}, {"kn", 5, " ಲಕ್ಷ", " ಲಕ್ಷ"}, {"kn", 7, " ಕೋಟಿ", " ಕೋಟಿ"},
    {"ml", 3, " ആയിരം", " ആയിരം"}, {"ml", 5, " ലക്ഷം", " ലക്ഷം"}, {"ml", 7, " കോടി", " കോടി"},
    {"pa", 3, " ਹਜ਼ਾਰ", " ਹਜ਼ਾਰ"}, {"pa", 5, " ਲੱਖ", " ਲੱਖ"}, {"pa", 7, " ਕਰੋੜ", " ਕਰੋੜ"}, {"pa", 9, " ਅਰਬ", " ਅਰਬ"},
    {"or", 3, " ହଜାର", " ହଜାର"}, {"or", 5, " ଲକ୍ଷ", " ଲକ୍ଷ"}, {"or", 7, " କୋଟି", " କୋଟି"},
    {"as", 3, " হাজাৰ", " হাজাৰ"}, {"as", 5, " লাখ", " লাখ"}, {"as", 7, " কোটি", " কোটি"},
    {"ur", 3, " ہزار", " ہزار"}, {"ur", 5, " لاکھ", " لاکھ"}, {"ur", 7, " کروڑ", " کروڑ"}, {"ur", 9, " ارب", " ارب"},
    {"de", 3, nullptr, " Tausend"}, {"de", 6, "\xC2\xA0Mio.", " Million| Millionen"},
    {"de", 9, "\xC2\xA0Mrd.", " Milliarde| Milliarden"}, {"de", 12, "\xC2\xA0" "Bio.", " Billion| Billionen"},
    {"fr", 3, "\xC2\xA0k", " mille"}, {"fr", 6, "\xC2\xA0M", " million| millions"},
    {"fr", 9, "\xC2\xA0Md", " milliard| milliards"}, {"fr", 12, "\xC2\xA0" "Bn", " billion| billions"},
    {"es", 3, "\xC2\xA0mil", " mil"}, {"es", 6, "\xC2\xA0M", " millón| millones"}, {"es", 9, nullptr, " mil millones"},
    {"es", 12, "\xC2\xA0" "B", " billón| billones"},
    {"it", 3, nullptr, " mille| mila"}, {"it", 6, "\xC2\xA0Mln", " milione| milioni"},
    {"it", 9, "\xC2\xA0Mrd", " miliardo| miliardi"}, {"it", 12, "\xC2\xA0" "Bln", " mille miliardi| mila miliardi"},
    {"pt", 3, "\xC2\xA0mil", " mil"}, {"pt", 6, "\xC2\xA0mi", " milhão| milhões"},
    {"pt", 9, "\xC2\xA0" "bi", " bilhão| bilhões"}, {"pt", 12, "\xC2\xA0tri", " trilhão| trilhões"},
    {"pt-PT", 3, "\xC2\xA0mil", " mil"}, {"pt-PT", 6, "\xC2\xA0M", " milhão| milhões"},
    {"pt-PT", 9, "\xC2\xA0mM", " mil milhões"}, {"pt-PT", 12, "\xC2\xA0" "Bi", " bilião| biliões"},
    {"ru", 3, "\xC2\xA0тыс.", " тысяча| тысячи| тысяч| тысячи"},
    {"ru", 6, "\xC2\xA0млн", " миллион| миллиона| миллионов| миллиона"},
    {"ru", 9, "\xC2\xA0млрд", " миллиард| миллиарда| миллиардов| миллиарда"},
    {"ru", 12, "\xC2\xA0трлн", " триллион| триллиона| триллионов| триллиона"},
    {"ja", 4, "万", "万"}, {"ja", 8, "億", "億"}, {"ja", 12, "兆", "兆"},
    {"zh", 4, "万", "万"}, {"zh", 8, "亿", "亿"}, {"zh", 12, "万亿", "万亿"},
    {"ar", 3, "\xC2\xA0ألف", " ألف"}, {"ar", 6, "\xC2\xA0مليون", " مليون"}, {"ar", 9, "\xC2\xA0مليار", " مليار"},
    {"ar", 12, "\xC2\xA0ترليون", " ترليون"},
};

// The step for a number of magnitude `magnitude` (floor of log10), null when none applies
const CompactStep* compactStep(const char* key, bool longDisplay, int magnitude) {
    const CompactStep* best = nullptr;
    for (const CompactStep& step : kCompactSteps) {
        if (std::strcmp(step.key, key) != 0) continue;
        if (!(longDisplay ? step.longText : step.shortText)) continue;
        if (step.exponent <= magnitude) best = &step;
    }
    return best;
}

struct Currency {
    const char* code;
    int digits;
    const char* symbol;
    const char* narrow;
    const char* name;      // English, "one|other"
    const char* title;     // English display name
};

// Sorted by code
const Currency kCurrencies[] = {
    {"AED", 2, "AED", "AED", "UAE dirham|UAE dirhams", "United Arab Emirates Dirham"},
    {"AUD", 2, "A$", "$", "Australian dollar|Australian dollars", "Australian Dollar"},
    {"BDT", 2, "BDT", "৳", "Bangladeshi taka|Bangladeshi takas", "Bangladeshi Taka"},
    {"BHD", 3, "BHD", "BHD", "Bahraini dinar|Bahraini dinars", "Bahraini Dinar"},
    {"BRL", 2, "R$", "R$", "Brazilian real|Brazilian reals", "Brazilian Real"},
    {"CAD", 2, "CA$", "$", "Canadian dollar|Canadian dollars", "Canadian Dollar"},
    {"CHF", 2, "CHF", "CHF", "Swiss franc|Swiss francs", "Swiss Franc"},
    {"CNY", 2, "CN¥", "¥", "Chinese yuan|Chinese yuan", "Chinese Yuan"},
    {"CZK", 2, "CZK", "Kč", "Czech koruna|Czech korunas", "Czech Koruna"},
    {"DKK", 2, "DKK", "kr", "Danish krone|Danish kroner", "Danish Krone"},
    {"EGP", 2, "EGP", "E£", "Egyptian pound|Egyptian pounds", "Egyptian Pound"},
    {"EUR", 2, "€", "€", "euro|euros", "Euro"},
    {"GBP", 2, "£", "£", "British pound|British pounds", "British Pound"},
    {"HKD", 2, "HK$", "$", "Hong Kong dollar|Hong Kong dollars", "Hong Kong Dollar"},
    {"HUF", 2, "HUF", "Ft", "Hungarian forint|Hungarian forints", "Hungarian Forint"},
    {"IDR", 2, "IDR", "Rp", "Indonesian rupiah|Indonesian rupiahs", "Indonesian Rupiah"},
    {"ILS", 2, "₪", "₪", "Israeli new shekel|Israeli new shekels", "Israeli New Shekel"},
    {"INR", 2, "₹", "₹", "Indian rupee|Indian rupees", "Indian Rupee"},
    {"JPY", 0, "¥", "¥", "Japanese yen|Japanese yen", "Japanese Yen"},
    {"KRW", 0, "₩", "₩", "South Korean won|South Korean won", "South Korean Won"},
    {"KWD", 3, "KWD", "KWD", "Kuwaiti dinar|Kuwaiti dinars", "Kuwaiti Dinar"},
    {"LKR", 2, "LKR", "Rs", "Sri Lankan rupee|Sri Lankan rupees", "Sri Lankan Rupee"},
    {"MXN", 2, "MX$", "$", "Mexican peso|Mexican pesos", "Mexican Peso"},
    {"MYR", 2, "MYR", "RM", "Malaysian ringgit|Malaysian ringgits", "Malaysian Ringgit"},
    {"NGN", 2, "NGN", "₦", "Nigerian naira|Nigerian nairas", "Nigerian Naira"},
    {"NOK", 2, "NOK", "kr", "Norwegian krone|Norwegian kroner", "Norwegian Krone"},
    {"NPR", 2, "NPR", "Rs", "Nepalese rupee|Nepalese rupees", "Nepalese Rupee"},
    {"NZD", 2, "NZ$", "$", "New Zealand dollar|New Zealand dollars", "New Zealand Dollar"},
    {"PHP", 2, "₱", "₱", "Philippine peso|Philippine pesos", "Philippine Peso"},
    {"PKR", 2, "PKR", "Rs", "Pakistani rupee|Pakistani rupees", "Pakistani Rupee"},
    {"PLN", 2, "PLN", "zł", "Polish zloty|Polish zlotys", "Polish Zloty"},
    {"RUB", 2, "RUB", "₽", "Russian ruble|Russian rubles", "Russian Ruble"},
    {"SAR", 2, "SAR", "SAR", "Saudi riyal|Saudi riyals", "Saudi Riyal"},
    {"SEK", 2, "SEK", "kr", "Swedish krona|Swedish kronor", "Swedish Krona"},
    {"SGD", 2, "SGD", "$", "Singapore dollar|Singapore dollars", "Singapore Dollar"},
    {"THB", 2, "THB", "฿", "Thai baht|Thai baht", "Thai Baht"},
    {"TRY", 2, "TRY", "₺", "Turkish Lira|Turkish Lira", "Turkish Lira"},
    {"TWD", 2, "NT$", "$", "New Taiwan dollar|New Taiwan dollars", "New Taiwan Dollar"},
    {"UAH", 2, "UAH", "₴", "Ukrainian hryvnia|Ukrainian hryvnias", "Ukrainian Hryvnia"},
    {"USD", 2, "$", "$", "US dollar|US dollars", "US Dollar"},
    {"VND", 0, "₫", "₫", "Vietnamese dong|Vietnamese dong", "Vietnamese Dong"},
    {"ZAR", 2, "ZAR", "R", "South African rand|South African rand", "South African Rand"},
};

const Currency* findCurrency(const std::string& code) {
    for (const Currency& c : kCurrencies) {
        if (code == c.code) return &c;
    }
    return nullptr;
}

struct LocaleText {
    const char* locale;   // a locale, or a language for all its regions
    const char* code;
    const char* text;
};

// The symbol a locale writes instead of the one in kCurrencies
const LocaleText kCurrencySymbols[] = {
    {"en-AU", "AUD", "$"}, {"en-AU", "USD", "USD"}, {"en-CA", "CAD", "$"}, {"en-CA", "USD", "US$"},
    {"en-GB", "USD", "US$"}, {"fr", "USD", "$US"}, {"es", "USD", "US$"}, {"pt", "USD", "US$"},
    {"zh", "USD", "US$"}, {"zh", "CNY", "¥"}, {"zh", "JPY", "JP¥"}, {"ja", "JPY", "￥"}, {"ja", "CNY", "元"},
    {"it", "USD", "USD"}, {"ar", "USD", "US$"}, {"ru", "RUB", "₽"}, {"bn", "BDT", "৳"}, {"ur-PK", "PKR", "Rs"},
};

// Currency names for currencyDisplay "name", as "one|other"
const LocaleText kCurrencyNames[] = {
    {"hi", "INR", "भारतीय रुपया|भारतीय रुपए"}, {"hi", "USD", "अमेरिकी डॉलर"}, {"hi", "EUR", "यूरो"},
    {"de", "USD", "US-Dollar"}, {"de", "EUR", "Euro"}, {"de", "INR", "Indische Rupie|Indische Rupien"},
    {"de", "GBP", "Britisches Pfund|Britische Pfund"},
    {"fr", "USD", "dollar des États-Unis|dollars des États-Unis"}, {"fr", "EUR", "euro|euros"},
    {"fr", "INR", "roupie indienne|roupies indiennes"}, {"fr", "GBP", "livre sterling|livres sterling"},
    {"es", "USD", "dólar estadounidense|dólares estadounidenses"}, {"es", "EUR", "euro|euros"},
    {"es", "INR", "rupia india|rupias indias"},
};

const char* localeText(const LocaleText* rows, size_t count, const std::string& locale, const std::string& code) {
    const std::string language = languageOf(locale);
    const char* byLanguage = nullptr;
    for (size_t i = 0; i < count; ++i) {
        if (code != rows[i].code) continue;
        if (locale == rows[i].locale) return rows[i].text;
        if (language == rows[i].locale) byLanguage = rows[i].text;
    }
    return byLanguage;
}

// The form of "one|other" or "one|few|many|other" text for a plural category
std::string pluralForm(const char* forms, const std::string& category) {
    const std::vector<std::string> list = splitList(forms);
    if (list.size() == 1) return list[0];
    if (list.size() == 2) return category == "one" ? list[0] : list[1];
    if (category == "one") return list[0];
    if (category == "few") return list[1];
    if (category == "many") return list[2];
    return list.back();
}

// id|short one|short other|narrow|long one|long other, in English; sorted by id
const char* const kUnits[] = {
    "acre|ac|ac|ac|acre|acres",
    "bit|bit|bit|bit|bit|bits",
    "byte|byte|byte|B|byte|bytes",
    "celsius|°C|°C|°C|degree Celsius|degrees Celsius",
    "centimeter|cm|cm|cm|centimeter|centimeters",
    "day|day|days|d|day|days",
    "degree|deg|deg|°|degree|degrees",
    "fahrenheit|°F|°F|°|degree Fahrenheit|degrees Fahrenheit",
    "fluid-ounce|fl oz|fl oz|fl oz|fluid ounce|fluid ounces",
    "foot|ft|ft|′|foot|feet",
    "gallon|gal|gal|gal|gallon|gallons",
    "gigabit|Gb|Gb|Gb|gigabit|gigabits",
    "gigabyte|GB|GB|GB|gigabyte|gigabytes",
    "gram|g|g|g|gram|grams",
    "hectare|ha|ha|ha|hectare|hectares",
    "hour|hr|hr|h|hour|hours",
    "inch|in|in|″|inch|inches",
    "kilobit|kb|kb|kb|kilobit|kilobits",
    "kilobyte|kB|kB|kB|kilobyte|kilobytes",
    "kilogram|kg|kg|kg|kilogram|kilograms",
    "kilometer|km|km|km|kilometer|kilometers",
    "liter|L|L|L|liter|liters",
    "megabit|Mb|Mb|Mb|megabit|megabits",
    "megabyte|MB|MB|MB|megabyte|megabytes",
    "meter|m|m|m|meter|meters",
    "microsecond|μs|μs|μs|microsecond|microseconds",
    "mile|mi|mi|mi|mile|miles",
    "mile-scandinavian|smi|smi|smi|mile-scandinavian|miles-scandinavian",
    "milliliter|mL|mL|mL|milliliter|milliliters",
    "millimeter|mm|mm|mm|millimeter|millimeters",
    "millisecond|ms|ms|ms|millisecond|milliseconds",
    "minute|min|min|m|minute|minutes",
    "month|mth|mths|m|month|months",
    "nanosecond|ns|ns|ns|nanosecond|nanoseconds",
    "ounce|oz|oz|oz|ounce|ounces",
    "percent|%|%|%|percent|percent",
    "petabyte|PB|PB|PB|petabyte|petabytes",
    "pound|lb|lb|#|pound|pounds",
    "second|sec|sec|s|second|seconds",
    "stone|st|st|st|stone|stones",
    "terabit|Tb|Tb|Tb|terabit|terabits",
    "terabyte|TB|TB|TB|terabyte|terabytes",
    "week|wk|wks|w|week|weeks",
    "yard|yd|yd|yd|yard|yards",
    "year|yr|yrs|y|year|years",
};

// The six fields of a unit row, empty when `id` is not a sanctioned unit
std::vector<std::string> unitRow(const std::string& id) {
    for (const char* row : kUnits) {
        const size_t n = id.size();
        if (std::strncmp(row, id.c_str(), n) == 0 && row[n] == '|') return splitList(row);
    }
    return {};
}

bool isDurationUnit(const std::string& id) {
    return id == "second" || id == "hour" || id == "day" || id == "week" || id == "month" || id == "year";
}

// ---- digit string arithmetic ---------------------------------------------------------

bool anyNonZero(const std::string& digits, size_t from) {
    for (size_t i = from; i < digits.size(); ++i) {
        if (digits[i] != '0') return true;
    }
    return false;
}

std::string stripLeadingZeros(const std::string& digits) {
    size_t i = 0;
    while (i + 1 < digits.size() && digits[i] == '0') ++i;
    return digits.empty() ? "0" : digits.substr(i);
}

// digits / divisor, remainder in `remainder`
std::string divideSmall(const std::string& digits, int divisor, int& remainder) {
    std::string quotient;
    long carry = 0;
    for (char c : digits) {
        carry = carry * 10 + (c - '0');
        quotient += static_cast<char>('0' + carry / divisor);
        carry %= divisor;
    }
    remainder = static_cast<int>(carry);
    return stripLeadingZeros(quotient);
}

std::string multiplySmall(const std::string& digits, int factor) {
    std::string out(digits.size(), '0');
    long carry = 0;
    for (size_t i = digits.size(); i-- > 0;) {
        const long v = static_cast<long>(digits[i] - '0') * factor + carry;
        out[i] = static_cast<char>('0' + v % 10);
        carry = v / 10;
    }
    std::string head;
    while (carry > 0) {
        head.insert(head.begin(), static_cast<char>('0' + carry % 10));
        carry /= 10;
    }
    return stripLeadingZeros(head + out);
}

std::string addOne(std::string digits) {
    for (size_t i = digits.size(); i-- > 0;) {
        if (digits[i] != '9') { ++digits[i]; return digits; }
        digits[i] = '0';
    }
    return "1" + digits;
}

bool allZeros(const std::string& digits) { return !anyNonZero(digits, 0); }

// ---- rounding (ECMA-402 15.5.8 to 15.5.11) --------------------------------------------

// |d| × 10^fractionDigits rounded to a multiple of `increment`, as an integer
std::string roundToPlace(const Decimal& d, int fractionDigits, int increment, const std::string& mode) {
    const std::string& digits = d.digits;
    const long keep = static_cast<long>(d.exponent) + fractionDigits;
    std::string n;
    int first = 0;        // the first digit that is dropped
    bool rest = false;    // a non-zero digit after it
    if (keep <= 0) {
        n = "0";
        if (keep == 0) {
            first = digits.empty() ? 0 : digits[0] - '0';
            rest = anyNonZero(digits, 1);
        } else {
            rest = anyNonZero(digits, 0);
        }
    } else {
        const size_t kept = static_cast<size_t>(keep);
        n = digits.substr(0, std::min(kept, digits.size()));
        n.append(kept - n.size(), '0');
        if (kept < digits.size()) {
            first = digits[kept] - '0';
            rest = anyNonZero(digits, kept + 1);
        }
        n = stripLeadingZeros(n);
    }

    int remainder = 0;
    std::string quotient = increment == 1 ? n : divideSmall(n, increment, remainder);
    const bool fractionZero = first == 0 && !rest;
    // Where the value lies between two neighbouring multiples
    enum { Exact, Below, Tie, Above } half;
    if (remainder == 0 && fractionZero) {
        half = Exact;
    } else if (2 * remainder > increment) {
        half = Above;
    } else if (2 * remainder == increment) {
        half = fractionZero ? Tie : Above;
    } else if (2 * remainder + 1 == increment) {
        half = first > 5 || (first == 5 && rest) ? Above : first == 5 ? Tie : Below;
    } else {
        half = Below;
    }

    bool up;
    const bool negative = d.negative;
    if (half == Exact) up = false;
    else if (mode == "ceil") up = !negative;
    else if (mode == "floor") up = negative;
    else if (mode == "expand") up = true;
    else if (mode == "trunc") up = false;
    else if (half != Tie) up = half == Above;
    else if (mode == "halfCeil") up = !negative;
    else if (mode == "halfFloor") up = negative;
    else if (mode == "halfTrunc") up = false;
    else if (mode == "halfEven") up = (quotient.back() - '0') % 2 == 1;
    else up = true;   // halfExpand

    if (up) quotient = addOne(quotient);
    return increment == 1 ? stripLeadingZeros(quotient) : multiplySmall(quotient, increment);
}

struct Digits {
    std::string integer;      // at least "0"
    std::string fraction;
    int roundingMagnitude = 0;
};

// n × 10^-fractionDigits split at the decimal point
void splitAt(const std::string& n, int fractionDigits, Digits& out) {
    if (fractionDigits <= 0) {
        out.integer = n == "0" ? n : n + std::string(static_cast<size_t>(-fractionDigits), '0');
        out.fraction.clear();
        return;
    }
    const size_t f = static_cast<size_t>(fractionDigits);
    std::string padded = n.size() <= f ? std::string(f + 1 - n.size(), '0') + n : n;
    out.integer = padded.substr(0, padded.size() - f);
    out.fraction = padded.substr(padded.size() - f);
}

void trimFraction(std::string& fraction, int minimum) {
    while (fraction.size() > static_cast<size_t>(std::max(0, minimum)) && fraction.back() == '0') fraction.pop_back();
}

// ToRawFixed
Digits roundFixed(const Decimal& d, int minFraction, int maxFraction, int increment, const std::string& mode) {
    Digits out;
    splitAt(roundToPlace(d, maxFraction, increment, mode), maxFraction, out);
    trimFraction(out.fraction, minFraction);
    out.roundingMagnitude = -maxFraction;
    return out;
}

// ToRawPrecision
Digits roundPrecision(const Decimal& d, int minPrecision, int maxPrecision, const std::string& mode) {
    Digits out;
    if (d.digits.empty()) {
        out.integer = "0";
        out.fraction.assign(static_cast<size_t>(std::max(0, minPrecision - 1)), '0');
        out.roundingMagnitude = 1 - maxPrecision;
        return out;
    }
    int e = d.exponent - 1;
    int f = maxPrecision - 1 - e;
    std::string n = roundToPlace(d, f, 1, mode);
    if (n.size() > static_cast<size_t>(maxPrecision)) {
        // Rounded up to the next power of ten
        ++e;
        --f;
        n.pop_back();
    }
    splitAt(n, f, out);
    trimFraction(out.fraction, minPrecision - 1 - e);
    out.roundingMagnitude = -f;
    return out;
}

// FormatNumericToString without the sign and without minimumIntegerDigits
Digits roundNumber(const NumberOptions& o, const Decimal& d) {
    Digits out;
    if (o.roundingType == "significantDigits") {
        out = roundPrecision(d, o.minimumSignificantDigits, o.maximumSignificantDigits, o.roundingMode);
    } else if (o.roundingType == "fractionDigits") {
        out = roundFixed(d, o.minimumFractionDigits, o.maximumFractionDigits, o.roundingIncrement, o.roundingMode);
    } else {
        Digits s = roundPrecision(d, o.minimumSignificantDigits, o.maximumSignificantDigits, o.roundingMode);
        Digits f = roundFixed(d, o.minimumFractionDigits, o.maximumFractionDigits, o.roundingIncrement, o.roundingMode);
        const bool significantFirst = s.roundingMagnitude <= f.roundingMagnitude;
        if (o.roundingType == "morePrecision") out = significantFirst ? s : f;
        else out = significantFirst ? f : s;
    }
    if (o.trailingZeroDisplay == "stripIfInteger" && allZeros(out.fraction)) out.fraction.clear();
    return out;
}

void padInteger(std::string& integer, int minimum) {
    if (integer.size() < static_cast<size_t>(minimum)) integer.insert(0, static_cast<size_t>(minimum) - integer.size(), '0');
}

int floorDivide(int a, int b) {
    int q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) --q;
    return q;
}

// ---- writing the parts ------------------------------------------------------------------

struct Symbols {
    std::string group, decimal, minus, plus, percent;
};

Symbols symbolsFor(const NumberLocale& locale, const std::string& numberingSystem) {
    Symbols s;
    s.group = locale.group;
    s.decimal = locale.decimal;
    s.minus = "-";
    s.plus = "+";
    s.percent = "%";
    const std::string language = languageOf(locale.id);
    const bool arabicScript = language == "ar" || language == "ur";
    if (numberingSystem == "arab" || numberingSystem == "arabext") {
        s.group = "\xD9\xAC";     // U+066C
        s.decimal = "\xD9\xAB";   // U+066B
        if (numberingSystem == "arab") {
            s.minus = "\xD8\x9C-";            // U+061C before the sign
            s.plus = "\xD8\x9C+";
            s.percent = "\xD9\xAA\xD8\x9C";   // U+066A U+061C
        } else {
            s.minus = "\xE2\x80\x8E-\xE2\x80\x8E";
            s.plus = "\xE2\x80\x8E+\xE2\x80\x8E";
            s.percent = "\xD9\xAA";
        }
    } else if (arabicScript) {
        s.minus = "\xE2\x80\x8E-";            // U+200E before the sign
        s.plus = "\xE2\x80\x8E+";
        s.percent = "\xE2\x80\x8E%\xE2\x80\x8E";
    }
    return s;
}

void appendInteger(std::vector<Part>& out, const std::string& integer, const NumberLocale& locale,
                   const NumberOptions& o, const Symbols& symbols) {
    size_t minimumGrouping = static_cast<size_t>(locale.minimumGroupingDigits);
    if (o.useGrouping == "always") minimumGrouping = 1;
    else if (o.useGrouping == "min2") minimumGrouping = std::max<size_t>(2, minimumGrouping);
    if (o.useGrouping == "false" || integer.size() < 3 + minimumGrouping) {
        out.emplace_back("integer", localizeDigits(integer, o.numberingSystem));
        return;
    }
    std::vector<std::string> groups;
    size_t end = integer.size();
    size_t size = 3;
    while (end > size) {
        groups.push_back(integer.substr(end - size, size));
        end -= size;
        size = locale.indianGrouping ? 2 : 3;
    }
    groups.push_back(integer.substr(0, end));
    for (size_t i = groups.size(); i-- > 0;) {
        out.emplace_back("integer", localizeDigits(groups[i], o.numberingSystem));
        if (i > 0) out.emplace_back("group", symbols.group);
    }
}

bool isAsciiAlnum(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool startsWithAsciiAlnum(const std::string& s) { return !s.empty() && isAsciiAlnum(s.front()); }
bool endsWithAsciiAlnum(const std::string& s) { return !s.empty() && isAsciiAlnum(s.back()); }

// A text that starts with spaces: the spaces as a literal part, the rest as `type`
void appendSpaced(std::vector<Part>& out, const std::string& text, const char* type) {
    size_t i = 0;
    while (i < text.size()) {
        if (text[i] == ' ') ++i;
        else if (text.compare(i, 2, kNbsp) == 0) i += 2;
        else if (text.compare(i, 3, kNarrowNbsp) == 0) i += 3;
        else break;
    }
    if (i > 0) out.emplace_back("literal", text.substr(0, i));
    if (i < text.size()) out.emplace_back(type, text.substr(i));
}

// The text of a unit for a number of plural category `category`, with the
// space that goes between the number and it
std::string unitText(const NumberOptions& o, const std::string& category) {
    // Unit names are English; other languages get the short international symbol
    const bool english = languageOf(o.locale) == "en";
    const std::string display = !english && o.unitDisplay == "long" ? "short" : o.unitDisplay;
    const bool one = category == "one";
    auto field = [&](const std::vector<std::string>& row, const std::string& how, bool singular) {
        if (how == "narrow") return row[3];
        if (how == "long") return row[singular ? 4 : 5];
        return row[singular ? 1 : 2];
    };

    std::string text;
    const size_t per = o.unit.find("-per-");
    if (per == std::string::npos) {
        const std::vector<std::string> row = unitRow(o.unit);
        if (row.empty()) return " " + o.unit;
        text = field(row, display, one);
    } else {
        const std::string numerator = o.unit.substr(0, per);
        const std::string denominator = o.unit.substr(per + 5);
        if (numerator == "mile" && denominator == "hour" && display != "long") {
            text = "mph";
        } else {
            const std::vector<std::string> top = unitRow(numerator);
            const std::vector<std::string> bottom = unitRow(denominator);
            if (top.empty() || bottom.empty()) return " " + o.unit;
            if (display == "long") {
                text = field(top, "long", one) + " per " + field(bottom, "long", true);
            } else {
                const std::string under = denominator == "minute" ? "min"
                                        : isDurationUnit(denominator) ? bottom[3] : bottom[2];
                text = field(top, display, one) + "/" + under;
            }
        }
    }
    const bool glued = display == "narrow" || text == "%" || text.compare(0, 2, "°") == 0;
    return glued ? text : " " + text;
}

std::string plainDecimal(const Digits& digits) {
    return digits.fraction.empty() ? digits.integer : digits.integer + "." + digits.fraction;
}

} // namespace

// ---- Decimal -------------------------------------------------------------------------------

namespace {

// Removes leading and trailing zeros of the digits
void normalize(Decimal& d) {
    size_t lead = 0;
    while (lead < d.digits.size() && d.digits[lead] == '0') ++lead;
    d.digits.erase(0, lead);
    d.exponent -= static_cast<int>(lead);
    while (!d.digits.empty() && d.digits.back() == '0') d.digits.pop_back();
    if (d.digits.empty()) d.exponent = 0;
}

} // namespace

Decimal Decimal::fromDouble(double value) {
    Decimal d;
    if (std::isnan(value)) {
        d.kind = Kind::NaN;
        return d;
    }
    d.negative = std::signbit(value);
    if (std::isinf(value)) {
        d.kind = Kind::Infinity;
        return d;
    }
    const double magnitude = std::fabs(value);
    if (magnitude == 0) return d;
    char buf[64];
    for (int precision = 1; precision <= 17; ++precision) {
        std::snprintf(buf, sizeof(buf), "%.*e", precision - 1, magnitude);
        if (std::strtod(buf, nullptr) == magnitude) break;
    }
    // "d.ddddde±xx"
    const char* e = std::strchr(buf, 'e');
    for (const char* p = buf; p < e; ++p) {
        if (*p >= '0' && *p <= '9') d.digits += *p;
    }
    d.exponent = std::atoi(e + 1) + 1;
    normalize(d);
    return d;
}

bool Decimal::fromString(const std::string& text, Decimal& out) {
    out = Decimal();
    size_t i = 0;
    size_t end = text.size();
    auto isSpace = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; };
    while (i < end && isSpace(text[i])) ++i;
    while (end > i && isSpace(text[end - 1])) --end;
    if (i == end) return true;   // the empty string is 0
    if (text[i] == '+' || text[i] == '-') {
        out.negative = text[i] == '-';
        ++i;
    }
    if (text.compare(i, end - i, "Infinity") == 0) {
        out.kind = Kind::Infinity;
        return true;
    }
    size_t integerDigits = 0;
    size_t count = 0;
    while (i < end && text[i] >= '0' && text[i] <= '9') {
        out.digits += text[i++];
        ++integerDigits;
        ++count;
    }
    if (i < end && text[i] == '.') {
        ++i;
        while (i < end && text[i] >= '0' && text[i] <= '9') {
            out.digits += text[i++];
            ++count;
        }
    }
    if (count == 0) return false;
    long exponent = 0;
    if (i < end && (text[i] == 'e' || text[i] == 'E')) {
        ++i;
        bool negativeExponent = false;
        if (i < end && (text[i] == '+' || text[i] == '-')) negativeExponent = text[i++] == '-';
        if (i == end) return false;
        while (i < end && text[i] >= '0' && text[i] <= '9') {
            if (exponent < 100000) exponent = exponent * 10 + (text[i] - '0');
            ++i;
        }
        if (negativeExponent) exponent = -exponent;
    }
    if (i != end) return false;
    out.exponent = static_cast<int>(static_cast<long>(integerDigits) + exponent);
    normalize(out);
    return true;
}

// ---- formatting ------------------------------------------------------------------------------

std::vector<Part> formatNumberToParts(const NumberOptions& o, const Decimal& value) {
    const NumberLocale& locale = numberLocale(o.locale);
    const Symbols symbols = symbolsFor(locale, o.numberingSystem);

    Decimal d = value;
    if (o.style == "percent" && d.kind == Decimal::Kind::Finite && !d.digits.empty()) d.exponent += 2;

    std::vector<Part> number;
    std::string compactText;
    std::string plain = "0";    // the rounded number in ASCII, for plural forms
    bool zero = false;
    if (d.kind == Decimal::Kind::NaN) {
        number.emplace_back("nan", "NaN");
    } else if (d.kind == Decimal::Kind::Infinity) {
        number.emplace_back("infinity", "\xE2\x88\x9E");
    } else {
        Digits digits;
        int exponent = 0;
        const bool scientific = o.notation == "scientific" || o.notation == "engineering";
        const int magnitude = d.digits.empty() ? 0 : d.exponent - 1;
        if (scientific) {
            const int step = o.notation == "scientific" ? 1 : 3;
            exponent = floorDivide(magnitude, step) * step;
            for (int attempt = 0; attempt < 2; ++attempt) {
                Decimal scaled = d;
                scaled.exponent -= exponent;
                digits = roundNumber(o, scaled);
                // Rounding up to the next power of ten moves the exponent
                if (attempt == 0 && digits.integer.size() > static_cast<size_t>(step)) exponent += step;
                else break;
            }
        } else if (o.notation == "compact") {
            int m = magnitude;
            const bool longDisplay = o.compactDisplay == "long";
            for (int attempt = 0; attempt < 2; ++attempt) {
                const CompactStep* step = compactStep(locale.compact, longDisplay, m);
                Decimal scaled = d;
                if (step) scaled.exponent -= step->exponent;
                digits = roundNumber(o, scaled);
                const int rounded = (step ? step->exponent : 0) + static_cast<int>(digits.integer.size()) - 1;
                if (attempt == 0 && digits.integer != "0" && rounded > m) {
                    m = rounded;
                    continue;
                }
                if (step) {
                    const std::string category = pluralCategory(o.locale, false, plainDecimal(digits));
                    compactText = longDisplay ? pluralForm(step->longText, category) : step->shortText;
                }
                break;
            }
        } else {
            digits = roundNumber(o, d);
        }
        zero = allZeros(digits.integer) && allZeros(digits.fraction);
        plain = plainDecimal(digits);
        padInteger(digits.integer, o.minimumIntegerDigits);
        appendInteger(number, digits.integer, locale, o, symbols);
        if (!digits.fraction.empty()) {
            number.emplace_back("decimal", symbols.decimal);
            number.emplace_back("fraction", localizeDigits(digits.fraction, o.numberingSystem));
        }
        if (scientific) {
            number.emplace_back("exponentSeparator", "E");
            if (exponent < 0) number.emplace_back("exponentMinusSign", symbols.minus);
            number.emplace_back("exponentInteger", localizeDigits(std::to_string(std::abs(exponent)), o.numberingSystem));
        }
    }

    // The sign (GetNumberFormatPattern)
    const bool isNaN = d.kind == Decimal::Kind::NaN;
    const bool negative = !isNaN && d.negative;
    bool minus = false;
    bool plus = false;
    if (o.signDisplay == "auto") {
        minus = negative;
    } else if (o.signDisplay == "always") {
        minus = negative;
        plus = !negative;
    } else if (o.signDisplay == "exceptZero") {
        minus = negative && !zero;
        plus = !negative && !zero && !isNaN;
    } else if (o.signDisplay == "negative") {
        minus = negative && !zero;
    }

    std::vector<Part> out;
    const bool parentheses = minus && o.style == "currency" && o.currencySign == "accounting" &&
                             locale.accountingParentheses;
    if (parentheses) out.emplace_back("literal", "(");
    else if (minus) out.emplace_back("minusSign", symbols.minus);
    else if (plus) out.emplace_back("plusSign", symbols.plus);

    const std::string category = pluralCategory(o.locale, false, plain);
    auto appendNumber = [&] {
        out.insert(out.end(), number.begin(), number.end());
        if (!compactText.empty()) appendSpaced(out, compactText, "compact");
    };

    if (o.style == "currency") {
        const Currency* currency = findCurrency(o.currency);
        if (o.currencyDisplay == "name") {
            std::string name;
            if (const char* local = localeText(kCurrencyNames, sizeof(kCurrencyNames) / sizeof(kCurrencyNames[0]),
                                               o.locale, o.currency)) {
                name = pluralForm(local, category);
            } else if (currency && languageOf(o.locale) == "en") {
                name = pluralForm(currency->name, category);
            } else {
                name = o.currency;
            }
            appendNumber();
            const std::string language = languageOf(o.locale);
            if (language != "ja" && language != "zh") out.emplace_back("literal", " ");
            out.emplace_back("currency", name);
        } else {
            std::string symbol = o.currency;
            if (o.currencyDisplay == "narrowSymbol") {
                if (currency) symbol = currency->narrow;
            } else if (o.currencyDisplay == "symbol") {
                if (const char* local = localeText(kCurrencySymbols,
                                                   sizeof(kCurrencySymbols) / sizeof(kCurrencySymbols[0]),
                                                   o.locale, o.currency)) {
                    symbol = local;
                } else if (currency) {
                    symbol = currency->symbol;
                }
            }
            std::string space = locale.currencySpace;
            if (locale.currencyBefore) {
                // A symbol that ends in a letter is kept apart from the digits
                if (space.empty() && endsWithAsciiAlnum(symbol)) space = kNbsp;
                out.emplace_back("currency", symbol);
                if (!space.empty()) out.emplace_back("literal", space);
                appendNumber();
            } else {
                if (space.empty() && startsWithAsciiAlnum(symbol)) space = kNbsp;
                appendNumber();
                if (!space.empty()) out.emplace_back("literal", space);
                out.emplace_back("currency", symbol);
            }
        }
    } else if (o.style == "percent") {
        appendNumber();
        if (*locale.percentSpace) out.emplace_back("literal", locale.percentSpace);
        out.emplace_back("percentSign", symbols.percent);
    } else if (o.style == "unit") {
        appendNumber();
        appendSpaced(out, unitText(o, category), "unit");
    } else {
        appendNumber();
    }
    if (parentheses) out.emplace_back("literal", ")");
    return out;
}

std::string formatNumber(const NumberOptions& options, const Decimal& value) {
    std::string out;
    for (const Part& part : formatNumberToParts(options, value)) out += part.second;
    return out;
}

std::vector<RangePart> formatNumberRangeToParts(const NumberOptions& options, const Decimal& start,
                                                const Decimal& end) {
    const std::vector<Part> a = formatNumberToParts(options, start);
    const std::vector<Part> b = formatNumberToParts(options, end);
    std::vector<RangePart> out;
    if (a == b) {
        out.push_back({"approximatelySign", "~", "shared"});
        for (const Part& p : a) out.push_back({p.first, p.second, "shared"});
        return out;
    }
    // Bare numbers are joined closely ("3–5"), anything with a sign, a currency or a unit with spaces
    auto bare = [](const std::vector<Part>& parts) {
        return std::all_of(parts.begin(), parts.end(), [](const Part& p) {
            return p.first == "integer" || p.first == "group" || p.first == "decimal" || p.first == "fraction";
        });
    };
    for (const Part& p : a) out.push_back({p.first, p.second, "startRange"});
    out.push_back({"literal", bare(a) && bare(b) ? "\xE2\x80\x93" : " \xE2\x80\x93 ", "shared"});
    for (const Part& p : b) out.push_back({p.first, p.second, "endRange"});
    return out;
}

std::string roundedDecimalString(const NumberOptions& options, const Decimal& value) {
    if (value.kind != Decimal::Kind::Finite) return value.kind == Decimal::Kind::NaN ? "NaN" : "Infinity";
    Digits digits = roundNumber(options, value);
    padInteger(digits.integer, options.minimumIntegerDigits);
    return plainDecimal(digits);
}

std::string defaultNumberingSystem(const std::string& dataLocale) { return numberLocale(dataLocale).numberingSystem; }

int currencyDigits(const std::string& code) {
    const Currency* currency = findCurrency(code);
    return currency ? currency->digits : 2;
}

const std::vector<std::string>& knownCurrencies() {
    static const std::vector<std::string> codes = [] {
        std::vector<std::string> out;
        for (const Currency& c : kCurrencies) out.emplace_back(c.code);
        return out;
    }();
    return codes;
}

std::string currencyEnglishName(const std::string& code) {
    const Currency* currency = findCurrency(code);
    return currency ? currency->title : "";
}

const std::vector<std::string>& sanctionedUnits() {
    static const std::vector<std::string> units = [] {
        std::vector<std::string> out;
        for (const char* row : kUnits) out.push_back(splitList(row)[0]);
        return out;
    }();
    return units;
}

bool isWellFormedUnit(const std::string& unit) {
    const auto& units = sanctionedUnits();
    auto sanctioned = [&units](const std::string& u) { return std::binary_search(units.begin(), units.end(), u); };
    if (sanctioned(unit)) return true;
    const size_t per = unit.find("-per-");
    return per != std::string::npos && sanctioned(unit.substr(0, per)) && sanctioned(unit.substr(per + 5));
}

} // namespace Zepra::IntlCore
