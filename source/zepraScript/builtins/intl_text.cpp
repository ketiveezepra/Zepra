// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file intl_text.cpp
 * @brief Plural rules, relative time, lists, collation, text segmentation
 *        and display names for Intl
 *
 * Plural rules and the list and relative time patterns are written from
 * CLDR. Segmentation follows the default rules of UAX #29 with the property
 * tables of intl_unicode_data.cpp; there is no dictionary, so text without
 * spaces between words (Chinese, Japanese, Thai) is not split into words.
 */

#include "builtins/intl_text.hpp"
#include "builtins/unicode_normalization.hpp"
#include "builtins/intl_number.hpp"
#include "builtins/intl_unicode_data.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>

namespace Zepra::IntlCore {

namespace {

std::string languageOf(const std::string& locale) { return locale.substr(0, locale.find('-')); }

bool isOneOf(const std::string& value, const char* list) {
    for (const std::string& item : splitList(list)) {
        if (item == value) return true;
    }
    return false;
}

// ---- plural operands (UTS #35) ----------------------------------------------------------

struct Operands {
    unsigned long long i = 0;   // integer digits (the last 15 of them)
    bool bigInteger = false;    // more than 15 integer digits
    int v = 0;                  // number of fraction digits
    unsigned long long t = 0;   // fraction digits without trailing zeros
    bool finite = true;

    bool integerIs(unsigned long long k) const { return !bigInteger && i == k; }
    // n is the absolute value: an integer only when the fraction is zero
    bool nIsInteger() const { return t == 0; }
    bool nIs(unsigned long long k) const { return nIsInteger() && integerIs(k); }
};

Operands operandsOf(const std::string& decimal) {
    Operands o;
    std::string text = decimal;
    if (!text.empty() && (text[0] == '-' || text[0] == '+')) text.erase(0, 1);
    if (text.empty() || text[0] < '0' || text[0] > '9') {
        o.finite = false;
        return o;
    }
    const size_t dot = text.find('.');
    std::string integer = text.substr(0, dot);
    std::string fraction = dot == std::string::npos ? "" : text.substr(dot + 1);
    size_t lead = 0;
    while (lead + 1 < integer.size() && integer[lead] == '0') ++lead;
    integer.erase(0, lead);
    o.bigInteger = integer.size() > 15;
    if (o.bigInteger) integer.erase(0, integer.size() - 15);
    for (char c : integer) o.i = o.i * 10 + static_cast<unsigned long long>(c - '0');
    o.v = static_cast<int>(fraction.size());
    while (!fraction.empty() && fraction.back() == '0') fraction.pop_back();
    if (fraction.size() > 15) fraction.resize(15);
    for (char c : fraction) o.t = o.t * 10 + static_cast<unsigned long long>(c - '0');
    return o;
}

const char* cardinal(const std::string& locale, const Operands& o) {
    const std::string language = languageOf(locale);
    const unsigned long long i10 = o.i % 10, i100 = o.i % 100;
    // Whole millions, which French, Spanish, Italian and Portuguese put in "many"
    const bool millions = !(o.i == 0 && !o.bigInteger) && o.i % 1000000 == 0 && o.v == 0;
    if (isOneOf(language, "en|de|ur")) return o.integerIs(1) && o.v == 0 ? "one" : "other";
    if (isOneOf(language, "hi|bn|gu|kn|as")) return o.integerIs(0) || o.nIs(1) ? "one" : "other";
    if (isOneOf(language, "mr|ta|te|ml|or")) return o.nIs(1) ? "one" : "other";
    if (language == "pa") return o.nIs(0) || o.nIs(1) ? "one" : "other";
    if (language == "es") return o.nIs(1) ? "one" : millions ? "many" : "other";
    if (language == "it" || locale == "pt-PT") return o.integerIs(1) && o.v == 0 ? "one" : millions ? "many" : "other";
    if (language == "fr" || language == "pt") {
        return o.integerIs(0) || o.integerIs(1) ? "one" : millions ? "many" : "other";
    }
    if (language == "ru") {
        if (o.v != 0) return "other";
        if (i10 == 1 && i100 != 11) return "one";
        if (i10 >= 2 && i10 <= 4 && !(i100 >= 12 && i100 <= 14)) return "few";
        return "many";
    }
    if (language == "ar") {
        if (!o.nIsInteger()) return "other";
        if (o.integerIs(0)) return "zero";
        if (o.integerIs(1)) return "one";
        if (o.integerIs(2)) return "two";
        if (i100 >= 3 && i100 <= 10) return "few";
        if (i100 >= 11) return "many";
        return "other";
    }
    return "other";   // ja, zh
}

const char* ordinal(const std::string& locale, const Operands& o) {
    const std::string language = languageOf(locale);
    if (!o.nIsInteger()) return "other";
    const unsigned long long n10 = o.i % 10, n100 = o.i % 100;
    if (language == "en") {
        if (n10 == 1 && n100 != 11) return "one";
        if (n10 == 2 && n100 != 12) return "two";
        if (n10 == 3 && n100 != 13) return "few";
        return "other";
    }
    if (isOneOf(language, "hi|gu|mr")) {
        if (o.integerIs(1)) return "one";
        if (o.integerIs(2) || o.integerIs(3)) return "two";
        if (o.integerIs(4)) return "few";
        if (language != "mr" && o.integerIs(6)) return "many";
        return "other";
    }
    if (isOneOf(language, "bn|as|or")) {
        if (o.integerIs(1) || o.integerIs(5) || o.integerIs(7) || o.integerIs(8) || o.integerIs(9)) return "one";
        if (language != "or" && o.integerIs(10)) return "one";
        if (o.integerIs(2) || o.integerIs(3)) return "two";
        if (o.integerIs(4)) return "few";
        if (o.integerIs(6)) return "many";
        return "other";
    }
    if (language == "fr") return o.integerIs(1) ? "one" : "other";
    if (language == "it") {
        return o.integerIs(8) || o.integerIs(11) || o.integerIs(80) || o.integerIs(800) ? "many" : "other";
    }
    return "other";
}

} // namespace

std::string pluralCategory(const std::string& locale, bool isOrdinal, const std::string& decimal) {
    const Operands o = operandsOf(decimal);
    if (!o.finite) return "other";
    return isOrdinal ? ordinal(locale, o) : cardinal(locale, o);
}

std::vector<std::string> pluralCategories(const std::string& locale, bool isOrdinal) {
    const std::string language = languageOf(locale);
    const char* list = "other";
    if (isOrdinal) {
        if (language == "en") list = "one|two|few|other";
        else if (isOneOf(language, "hi|gu|bn|as|or")) list = "one|two|few|many|other";
        else if (language == "mr") list = "one|two|few|other";
        else if (language == "fr") list = "one|other";
        else if (language == "it") list = "many|other";
    } else {
        if (isOneOf(language, "fr|es|it|pt")) list = "one|many|other";
        else if (language == "ru") list = "one|few|many|other";
        else if (language == "ar") list = "zero|one|two|few|many|other";
        else if (!isOneOf(language, "ja|zh")) list = "one|other";
    }
    return splitList(list);
}

std::string pluralRangeCategory(const std::string& locale, bool isOrdinal, const std::string& start,
                                const std::string& end) {
    (void)start;
    // CLDR plural ranges: English ranges are always "other"; the other languages here take the end's category
    if (languageOf(locale) == "en") return "other";
    return pluralCategory(locale, isOrdinal, end);
}

// ---- relative time -------------------------------------------------------------------------

namespace {

const char* const kRelativeUnits[] = {"second", "minute", "hour", "day", "week", "month", "quarter", "year"};

struct RelativeLocale {
    const char* language;
    const char* past;        // {0} is the number, {u} the unit
    const char* future;
    const char* units[8];    // plural forms as in pluralForm, in the order of kRelativeUnits
    const char* shortUnits[8];   // null: the long ones
    const char* words[8];    // "previous|this|next" for numeric "auto"; "" where there is none
};

const RelativeLocale kRelativeLocales[] = {
    {"en", "{0} {u} ago", "in {0} {u}",
     {"second|seconds", "minute|minutes", "hour|hours", "day|days", "week|weeks", "month|months",
      "quarter|quarters", "year|years"},
     {"sec.", "min.", "hr.", "day|days", "wk.", "mo.", "qtr.|qtrs.", "yr."},
     {"|now|", "|this minute|", "|this hour|", "yesterday|today|tomorrow", "last week|this week|next week",
      "last month|this month|next month", "last quarter|this quarter|next quarter",
      "last year|this year|next year"}},
    {"hi", "{0} {u} पहले", "{0} {u} में",
     {"सेकंड", "मिनट", "घंटे", "दिन", "सप्ताह", "माह", "तिमाही", "वर्ष"},
     {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr},
     {"|अब|", "", "", "कल|आज|कल", "पिछला सप्ताह|इस सप्ताह|अगला सप्ताह", "पिछला माह|इस माह|अगला माह",
      "अंतिम तिमाही|इस तिमाही|अगली तिमाही", "पिछला वर्ष|इस वर्ष|अगला वर्ष"}},
    {"de", "vor {0} {u}", "in {0} {u}",
     {"Sekunde|Sekunden", "Minute|Minuten", "Stunde|Stunden", "Tag|Tagen", "Woche|Wochen", "Monat|Monaten",
      "Quartal|Quartalen", "Jahr|Jahren"},
     {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr},
     {"|jetzt|", "|in dieser Minute|", "|in dieser Stunde|", "gestern|heute|morgen",
      "letzte Woche|diese Woche|nächste Woche", "letzten Monat|diesen Monat|nächsten Monat",
      "letztes Quartal|dieses Quartal|nächstes Quartal", "letztes Jahr|dieses Jahr|nächstes Jahr"}},
    {"fr", "il y a {0} {u}", "dans {0} {u}",
     {"seconde|secondes", "minute|minutes", "heure|heures", "jour|jours", "semaine|semaines", "mois",
      "trimestre|trimestres", "an|ans"},
     {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr},
     {"|maintenant|", "|cette minute-ci|", "|cette heure-ci|", "hier|aujourd’hui|demain",
      "la semaine dernière|cette semaine|la semaine prochaine", "le mois dernier|ce mois-ci|le mois prochain",
      "le trimestre dernier|ce trimestre|le trimestre prochain", "l’année dernière|cette année|l’année prochaine"}},
    {"es", "hace {0} {u}", "dentro de {0} {u}",
     {"segundo|segundos", "minuto|minutos", "hora|horas", "día|días", "semana|semanas", "mes|meses",
      "trimestre|trimestres", "año|años"},
     {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr},
     {"|ahora|", "|este minuto|", "|esta hora|", "ayer|hoy|mañana", "la semana pasada|esta semana|la próxima semana",
      "el mes pasado|este mes|el próximo mes", "el trimestre pasado|este trimestre|el próximo trimestre",
      "el año pasado|este año|el próximo año"}},
    {"it", "{0} {u} fa", "tra {0} {u}",
     {"secondo|secondi", "minuto|minuti", "ora|ore", "giorno|giorni", "settimana|settimane", "mese|mesi",
      "trimestre|trimestri", "anno|anni"},
     {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr},
     {"|ora|", "|questo minuto|", "|quest’ora|", "ieri|oggi|domani",
      "settimana scorsa|questa settimana|settimana prossima", "mese scorso|questo mese|mese prossimo",
      "trimestre scorso|questo trimestre|trimestre prossimo", "anno scorso|quest’anno|anno prossimo"}},
    {"pt", "há {0} {u}", "em {0} {u}",
     {"segundo|segundos", "minuto|minutos", "hora|horas", "dia|dias", "semana|semanas", "mês|meses",
      "trimestre|trimestres", "ano|anos"},
     {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr},
     {"|agora|", "|este minuto|", "|esta hora|", "ontem|hoje|amanhã", "semana passada|esta semana|próxima semana",
      "mês passado|este mês|próximo mês", "último trimestre|este trimestre|próximo trimestre",
      "ano passado|este ano|próximo ano"}},
    {"ru", "{0} {u} назад", "через {0} {u}",
     {"секунду|секунды|секунд|секунды", "минуту|минуты|минут|минуты", "час|часа|часов|часа",
      "день|дня|дней|дня", "неделю|недели|недель|недели", "месяц|месяца|месяцев|месяца",
      "квартал|квартала|кварталов|квартала", "год|года|лет|года"},
     {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr},
     {"|сейчас|", "|в эту минуту|", "|в этот час|", "вчера|сегодня|завтра",
      "на прошлой неделе|на этой неделе|на следующей неделе", "в прошлом месяце|в этом месяце|в следующем месяце",
      "в прошлом квартале|в текущем квартале|в следующем квартале", "в прошлом году|в этом году|в следующем году"}},
    {"ja", "{0} {u}前", "{0} {u}後",
     {"秒", "分", "時間", "日", "週間", "か月", "四半期", "年"},
     {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr},
     {"|今|", "", "", "昨日|今日|明日", "先週|今週|来週", "先月|今月|来月", "", "昨年|今年|来年"}},
    {"zh", "{0}{u}前", "{0}{u}后",
     {"秒钟", "分钟", "小时", "天", "周", "个月", "个季度", "年"},
     {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr},
     {"|现在|", "", "", "昨天|今天|明天", "上周|本周|下周", "上个月|本月|下个月", "上季度|本季度|下季度",
      "去年|今年|明年"}},
};

const RelativeLocale& relativeLocale(const std::string& locale) {
    const std::string language = languageOf(locale);
    for (const RelativeLocale& row : kRelativeLocales) {
        if (language == row.language) return row;
    }
    return kRelativeLocales[0];
}

// The form of "one|other" or "one|few|many|other" text for a plural category
std::string pluralFormOf(const char* forms, const std::string& category) {
    const std::vector<std::string> list = splitList(forms);
    if (list.size() == 1) return list[0];
    if (list.size() == 2) return category == "one" ? list[0] : list[1];
    if (category == "one") return list[0];
    if (category == "few") return list[1];
    if (category == "many") return list[2];
    return list.back();
}

} // namespace

bool singularRelativeTimeUnit(std::string& unit) {
    if (unit.size() > 1 && unit.back() == 's') unit.pop_back();
    for (const char* known : kRelativeUnits) {
        if (unit == known) return true;
    }
    return false;
}

std::vector<Part> formatRelativeTime(const RelativeTimeOptions& options, double value, const std::string& unit) {
    const RelativeLocale& locale = relativeLocale(options.locale);
    size_t index = 0;
    for (size_t k = 0; k < 8; ++k) {
        if (unit == kRelativeUnits[k]) index = k;
    }
    std::vector<Part> out;
    if (options.numeric == "auto" && (value == -1 || value == 0 || value == 1)) {
        const std::vector<std::string> words = splitList(locale.words[index]);
        if (words.size() == 3) {
            const std::string& word = words[static_cast<size_t>(value + 1)];
            if (!word.empty()) {
                out.emplace_back("literal", word);
                return out;
            }
        }
    }

    NumberOptions number;
    number.locale = options.locale;
    number.numberingSystem = options.numberingSystem;
    const Decimal magnitude = Decimal::fromDouble(std::fabs(value));
    const std::string category = pluralCategory(options.locale, false, roundedDecimalString(number, magnitude));
    const char* forms = options.style != "long" && locale.shortUnits[index] ? locale.shortUnits[index]
                                                                              : locale.units[index];
    const std::string word = pluralFormOf(forms, category);
    // -0 counts as the past, as the specification says
    std::string pattern = value < 0 || (value == 0 && std::signbit(value)) ? locale.past : locale.future;
    const size_t u = pattern.find("{u}");
    if (u != std::string::npos) pattern.replace(u, 3, word);
    const size_t at = pattern.find("{0}");
    if (at > 0) out.emplace_back("literal", pattern.substr(0, at));
    for (const Part& part : formatNumberToParts(number, magnitude)) out.push_back(part);
    if (at + 3 < pattern.size()) out.emplace_back("literal", pattern.substr(at + 3));
    return out;
}

// ---- lists -------------------------------------------------------------------------------------

namespace {

struct ListLocale {
    const char* language;
    const char* separator;        // between all but the last two items
    const char* conjunctionEnd;   // between the last two of three or more
    const char* conjunctionPair;  // between two
    const char* disjunctionEnd;
    const char* disjunctionPair;
};

const ListLocale kListLocales[] = {
    {"en", ", ", ", and ", " and ", ", or ", " or "},
    {"hi", ", ", ", और ", " और ", " या ", " या "},
    {"bn", ", ", " এবং ", " এবং ", " বা ", " বা "},
    {"mr", ", ", " आणि ", " आणि ", " किंवा ", " किंवा "},
    {"gu", ", ", " અને ", " અને ", " અથવા ", " અથવા "},
    {"ta", ", ", " மற்றும் ", " மற்றும் ", " அல்லது ", " அல்லது "},
    {"te", ", ", " మరియు ", " మరియు ", " లేదా ", " లేదా "},
    {"kn", ", ", " ಮತ್ತು ", " ಮತ್ತು ", " ಅಥವಾ ", " ಅಥವಾ "},
    {"de", ", ", " und ", " und ", " oder ", " oder "},
    {"fr", ", ", " et ", " et ", " ou ", " ou "},
    {"es", ", ", " y ", " y ", " o ", " o "},
    {"it", ", ", " e ", " e ", " o ", " o "},
    {"pt", ", ", " e ", " e ", " ou ", " ou "},
    {"ru", ", ", " и ", " и ", " или ", " или "},
    {"ja", "、", "、", "、", "、または", "または"},
    {"zh", "、", "和", "和", "或", "或"},
    {"ar", " و", " و", " و", " أو ", " أو "},
};

} // namespace

std::vector<Part> formatList(const ListOptions& options, const std::vector<std::string>& items) {
    const std::string language = languageOf(options.locale);
    const ListLocale* locale = &kListLocales[0];
    for (const ListLocale& row : kListLocales) {
        if (language == row.language) locale = &row;
    }
    std::string separator = locale->separator;
    std::string end, pair;
    if (options.type == "unit") {
        // Units are listed without a word: "3 ft, 7 in", narrow "3 ft 7 in"
        const bool narrow = options.style == "narrow" && language != "ja" && language != "zh";
        if (narrow) separator = " ";
        end = pair = separator;
    } else if (options.type == "disjunction") {
        end = locale->disjunctionEnd;
        pair = locale->disjunctionPair;
        if (language == "ar") separator = end;
    } else {
        end = locale->conjunctionEnd;
        pair = locale->conjunctionPair;
        if (language == "en") {
            // Only American and Canadian English write the comma before "and"
            const bool serialComma = options.locale == "en" || options.locale == "en-US" || options.locale == "en-CA";
            if (options.style == "long") end = serialComma ? ", and " : " and ";
            else if (options.style == "short") { end = serialComma ? ", & " : " and "; pair = serialComma ? " & " : " and "; }
            else { end = ", "; pair = ", "; }
        }
    }
    if (options.type == "disjunction" && language == "en") {
        const bool serialComma = options.locale == "en" || options.locale == "en-US" || options.locale == "en-CA";
        if (!serialComma) end = " or ";
    }

    std::vector<Part> out;
    const size_t n = items.size();
    for (size_t i = 0; i < n; ++i) {
        out.emplace_back("element", items[i]);
        if (i + 1 == n) break;
        if (n == 2) out.emplace_back("literal", pair);
        else if (i + 2 == n) out.emplace_back("literal", end);
        else out.emplace_back("literal", separator);
    }
    return out;
}

// ---- collation -----------------------------------------------------------------------------------

namespace {

// One collation element: equal primaries are the same letter, the secondary
// tells accents apart and the tertiary the case
struct Element {
    uint32_t primary;
    uint32_t secondary;
    uint32_t tertiary;
};

const uint32_t kVariableBase = 0x100;      // spaces, punctuation and symbols
const uint32_t kDigitBase = 0x10000;
const uint32_t kNumberBase = 0x10100;      // a run of digits compared by value
const uint32_t kLatinBase = 0x20000;
const uint32_t kOtherBase = 0x100000;

// The order of the ASCII punctuation and symbols in the root collation
const char* const kAsciiVariableOrder = " _-,;:!?.'\"()[]{}@*/\\&#%`^+<=>|~$";

const LatinDecomposition* latinDecomposition(uint32_t cp) {
    static const std::unordered_map<uint32_t, const LatinDecomposition*> table = [] {
        std::unordered_map<uint32_t, const LatinDecomposition*> out;
        for (size_t i = 0; i < kLatinDecompositionsCount; ++i) out[kLatinDecompositions[i].codePoint] = &kLatinDecompositions[i];
        return out;
    }();
    const auto it = table.find(cp);
    return it == table.end() ? nullptr : it->second;
}

bool isVariable(uint32_t cp) {
    if (cp < 0x80) return !((cp >= '0' && cp <= '9') || (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z'));
    return (cp >= 0xA0 && cp <= 0xBF && cp != 0xAA && cp != 0xB5 && cp != 0xBA) || cp == 0xD7 || cp == 0xF7 ||
           (cp >= 0x2000 && cp <= 0x206F) || (cp >= 0x3000 && cp <= 0x303F) || cp == 0x964 || cp == 0x965;
}

uint32_t latinPrimary(char letter) {
    const char lower = letter >= 'A' && letter <= 'Z' ? static_cast<char>(letter - 'A' + 'a') : letter;
    return kLatinBase + static_cast<uint32_t>(lower - 'a') * 4;
}

struct LetterPair {
    uint32_t codePoint;
    const char* letters;   // what it sorts as
    bool upper;
};

// Latin letters that have no canonical decomposition
const LetterPair kLatinSpecials[] = {
    {0xDF, "ss", false}, {0x1E9E, "ss", true}, {0xE6, "ae", false}, {0xC6, "ae", true}, {0x153, "oe", false},
    {0x152, "oe", true}, {0xF8, "o", false}, {0xD8, "o", true}, {0x142, "l", false}, {0x141, "l", true},
    {0x111, "d", false}, {0x110, "d", true}, {0x131, "i", false},
};

// Devanagari letters that are a base letter with a nukta
uint32_t devanagariBase(uint32_t cp) {
    switch (cp) {
        case 0x929: return 0x928;
        case 0x931: return 0x930;
        case 0x934: return 0x933;
        case 0x958: return 0x915;
        case 0x959: return 0x916;
        case 0x95A: return 0x917;
        case 0x95B: return 0x91C;
        case 0x95C: return 0x921;
        case 0x95D: return 0x922;
        case 0x95E: return 0x92B;
        case 0x95F: return 0x92F;
        default: return 0;
    }
}

std::vector<Element> collationElements(const CollatorOptions& options, const std::string& text) {
    const std::vector<uint32_t> cps = decodeUtf8(text);
    const bool spanish = languageOf(options.locale) == "es";
    std::vector<Element> out;
    out.reserve(cps.size());
    for (size_t i = 0; i < cps.size(); ++i) {
        const uint32_t cp = cps[i];
        // Combining marks and the nukta change the letter before them
        if ((cp >= 0x300 && cp <= 0x36F) || cp == 0x93C) {
            if (!out.empty()) out.back().secondary = out.back().secondary * 256 + (cp == 0x93C ? 1 : cp - 0x2FF);
            continue;
        }
        if (cp == '\t' || cp == '\n' || cp == '\r' || cp == 0x0B || cp == 0x0C) {
            if (!options.ignorePunctuation) out.push_back({kVariableBase - 0x20 + cp, 0, 0});
            continue;
        }
        if (cp < 0x20 || (cp >= 0x7F && cp <= 0x9F) || cp == 0x200B || cp == 0x200C || cp == 0x200D || cp == 0xFEFF) {
            continue;   // ignorable
        }
        if (isVariable(cp)) {
            if (options.ignorePunctuation) continue;
            const char* at = cp < 0x80 ? std::strchr(kAsciiVariableOrder, static_cast<int>(cp)) : nullptr;
            out.push_back({at ? kVariableBase + static_cast<uint32_t>(at - kAsciiVariableOrder) : 0x1000 + cp, 0, 0});
            continue;
        }
        // Arrows, signs and emoji: after the punctuation, before the digits
        if ((cp >= 0x2190 && cp <= 0x2BFF) || (cp >= 0x1F000 && cp <= 0x1FAFF)) {
            out.push_back({cp < 0x3000 ? 0x6000 + cp - 0x2190 : 0x7000 + cp - 0x1F000, 0, 0});
            continue;
        }
        const int digit = digitValue(cp);
        if (digit >= 0) {
            if (!options.numeric) {
                out.push_back({kDigitBase + static_cast<uint32_t>(digit), cp < 0x80 ? 0u : 1u, 0});
                continue;
            }
            // The whole run of digits: its length without leading zeros, then the digits
            std::vector<uint32_t> run;
            size_t j = i;
            for (; j < cps.size(); ++j) {
                const int d = digitValue(cps[j]);
                if (d < 0) break;
                if (run.empty() && d == 0) continue;
                run.push_back(static_cast<uint32_t>(d));
            }
            i = j - 1;
            out.push_back({kNumberBase + static_cast<uint32_t>(std::min<size_t>(run.size(), 0xFFF)), 0, 0});
            for (uint32_t d : run) out.push_back({kDigitBase + d, 0, 0});
            continue;
        }
        if ((cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z')) {
            out.push_back({latinPrimary(static_cast<char>(cp)), 0, cp <= 'Z' ? 1u : 0u});
            continue;
        }
        if (spanish && (cp == 0xF1 || cp == 0xD1)) {
            // ñ is a letter of its own, after n
            out.push_back({latinPrimary('n') + 2, 0, cp == 0xD1 ? 1u : 0u});
            continue;
        }
        if (const LatinDecomposition* latin = latinDecomposition(cp)) {
            out.push_back({latinPrimary(latin->base), latin->accent, latin->base <= 'Z' ? 1u : 0u});
            continue;
        }
        bool special = false;
        for (const LetterPair& pair : kLatinSpecials) {
            if (pair.codePoint != cp) continue;
            for (const char* p = pair.letters; *p; ++p) out.push_back({latinPrimary(*p), 250, pair.upper ? 1u : 0u});
            special = true;
            break;
        }
        if (special) continue;
        if (const uint32_t base = devanagariBase(cp)) {
            out.push_back({kOtherBase + base, 1, 0});
            continue;
        }
        // Cyrillic and Greek capitals sort with their small letters
        if (cp >= 0x410 && cp <= 0x42F) { out.push_back({kOtherBase + cp + 0x20, 0, 1}); continue; }
        if (cp == 0x401 || cp == 0x451) { out.push_back({kOtherBase + 0x435, 1, cp == 0x401 ? 1u : 0u}); continue; }
        if (cp >= 0x400 && cp <= 0x40F) { out.push_back({kOtherBase + cp + 0x50, 0, 1}); continue; }
        if (cp >= 0x391 && cp <= 0x3A9) { out.push_back({kOtherBase + cp + 0x20, 0, 1}); continue; }
        out.push_back({kOtherBase + cp, 0, 0});
    }
    return out;
}

template <typename Level>
int compareLevel(const std::vector<Element>& a, const std::vector<Element>& b, Level level) {
    const size_t n = std::min(a.size(), b.size());
    for (size_t i = 0; i < n; ++i) {
        const uint32_t x = level(a[i]), y = level(b[i]);
        if (x != y) return x < y ? -1 : 1;
    }
    return a.size() == b.size() ? 0 : a.size() < b.size() ? -1 : 1;
}

} // namespace

int collate(const CollatorOptions& options, const std::string& a, const std::string& b) {
    if (a == b) return 0;
    // Canonically equivalent strings are equal: o + U+0308 and U+00F6
    const std::vector<Element> x = collationElements(options, Builtins::normalizeText(a, Builtins::NormalizationForm::NFC));
    const std::vector<Element> y = collationElements(options, Builtins::normalizeText(b, Builtins::NormalizationForm::NFC));
    int result = compareLevel(x, y, [](const Element& e) { return e.primary; });
    if (result != 0) return result;
    const bool accents = options.sensitivity == "accent" || options.sensitivity == "variant";
    const bool cases = options.sensitivity == "case" || options.sensitivity == "variant";
    if (accents) {
        result = compareLevel(x, y, [](const Element& e) { return e.secondary; });
        if (result != 0) return result;
    }
    if (cases) {
        result = compareLevel(x, y, [](const Element& e) { return e.tertiary; });
        if (options.caseFirst == "upper") result = -result;
    }
    return result;
}

// ---- segmentation (UAX #29) --------------------------------------------------------------------------

namespace {

uint8_t breakClass(const BreakRange* ranges, size_t count, uint32_t cp) {
    size_t lo = 0, hi = count;
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (cp < ranges[mid].first) hi = mid;
        else if (cp > ranges[mid].last) lo = mid + 1;
        else return ranges[mid].value;
    }
    return 0;
}

GraphemeBreak graphemeClass(uint32_t cp) {
    if (cp >= 0xAC00 && cp <= 0xD7A3) return (cp - 0xAC00) % 28 == 0 ? GraphemeBreak::LV : GraphemeBreak::LVT;
    return static_cast<GraphemeBreak>(breakClass(kGraphemeBreakRanges, kGraphemeBreakRangesCount, cp));
}

// Indic_Conjunct_Break=Consonant: the consonants of the scripts that join with a virama (rule GB9c)
bool isConjunctConsonant(uint32_t cp) {
    return (cp >= 0x915 && cp <= 0x939) || (cp >= 0x958 && cp <= 0x95F) || (cp >= 0x978 && cp <= 0x97F) ||
           (cp >= 0x995 && cp <= 0x9A8) || (cp >= 0x9AA && cp <= 0x9B0) || cp == 0x9B2 ||
           (cp >= 0x9B6 && cp <= 0x9B9) || cp == 0x9DC || cp == 0x9DD || cp == 0x9DF || cp == 0x9F0 || cp == 0x9F1 ||
           (cp >= 0xA95 && cp <= 0xAA8) || (cp >= 0xAAA && cp <= 0xAB0) || cp == 0xAB2 || cp == 0xAB3 ||
           (cp >= 0xAB5 && cp <= 0xAB9) || cp == 0xAF9 ||
           (cp >= 0xB15 && cp <= 0xB28) || (cp >= 0xB2A && cp <= 0xB30) || cp == 0xB32 || cp == 0xB33 ||
           (cp >= 0xB35 && cp <= 0xB39) || cp == 0xB5C || cp == 0xB5D || cp == 0xB5F || cp == 0xB71 ||
           (cp >= 0xC15 && cp <= 0xC28) || (cp >= 0xC2A && cp <= 0xC39) || (cp >= 0xC58 && cp <= 0xC5A) ||
           (cp >= 0xD15 && cp <= 0xD3A);
}

// Indic_Conjunct_Break=Linker: the viramas of those scripts
bool isConjunctLinker(uint32_t cp) {
    return cp == 0x94D || cp == 0x9CD || cp == 0xACD || cp == 0xB4D || cp == 0xC4D || cp == 0xD4D;
}

struct Text {
    std::vector<uint32_t> cps;
    std::vector<size_t> bytes;    // byte offset of each code point, and the length at the end
    std::vector<size_t> units;    // UTF-16 offset of each code point, and the length at the end
};

// The code points of UTF-8 text with their offsets. Three-byte sequences are
// decoded as they are, so a lone surrogate half stays one code point.
Text decodeText(const std::string& text) {
    Text out;
    const size_t n = text.size();
    size_t i = 0, unit = 0;
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        size_t length = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 1;
        if (i + length > n) length = 1;
        uint32_t cp = length == 1 ? c : c & (0xFFu >> (length + 1));
        for (size_t k = 1; k < length; ++k) cp = (cp << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3F);
        if (length == 1 && c >= 0x80) cp = 0xFFFD;
        out.cps.push_back(cp);
        out.bytes.push_back(i);
        out.units.push_back(unit);
        unit += cp > 0xFFFF ? 2 : 1;
        i += length;
    }
    out.bytes.push_back(n);
    out.units.push_back(unit);
    return out;
}

// boundaries[i] is true when a segment starts at code point i
std::vector<bool> graphemeBoundaries(const std::vector<uint32_t>& cps) {
    using G = GraphemeBreak;
    const size_t n = cps.size();
    std::vector<bool> boundary(n + 1, false);
    if (n == 0) return boundary;
    boundary[0] = boundary[n] = true;
    int emoji = 0;        // 1: a pictograph and its Extend marks, 2: followed by ZWJ
    int conjunct = 0;     // 1: a consonant, 2: followed by a virama
    int regional = 0;     // regional indicators in a row
    auto advance = [&](uint32_t cp, G c) {
        if (c == G::ExtPict) emoji = 1;
        else if (c == G::Extend && emoji == 1) emoji = 1;
        else if (c == G::ZWJ && emoji == 1) emoji = 2;
        else emoji = 0;
        if (isConjunctConsonant(cp)) conjunct = 1;
        else if (isConjunctLinker(cp)) conjunct = conjunct >= 1 ? 2 : 0;
        else if ((c != G::Extend && c != G::ZWJ) || cp == 0x200C) conjunct = 0;   // ZWNJ ends a conjunct
        regional = c == G::RegionalIndicator ? regional + 1 : 0;
    };
    G prev = graphemeClass(cps[0]);
    advance(cps[0], prev);
    for (size_t i = 1; i < n; ++i) {
        const uint32_t cp = cps[i];
        const G cur = graphemeClass(cp);
        bool breakHere = true;
        const bool prevControl = prev == G::Control || prev == G::CR || prev == G::LF;
        const bool curControl = cur == G::Control || cur == G::CR || cur == G::LF;
        if (prev == G::CR && cur == G::LF) breakHere = false;                                   // GB3
        else if (prevControl || curControl) breakHere = true;                                   // GB4, GB5
        else if (prev == G::L && (cur == G::L || cur == G::V || cur == G::LV || cur == G::LVT)) breakHere = false;  // GB6
        else if ((prev == G::LV || prev == G::V) && (cur == G::V || cur == G::T)) breakHere = false;   // GB7
        else if ((prev == G::LVT || prev == G::T) && cur == G::T) breakHere = false;            // GB8
        else if (cur == G::Extend || cur == G::ZWJ || cur == G::SpacingMark) breakHere = false; // GB9, GB9a
        else if (prev == G::Prepend) breakHere = false;                                         // GB9b
        else if (conjunct == 2 && isConjunctConsonant(cp)) breakHere = false;                   // GB9c
        else if (emoji == 2 && cur == G::ExtPict) breakHere = false;                            // GB11
        else if (prev == G::RegionalIndicator && cur == G::RegionalIndicator && regional % 2 == 1) breakHere = false;  // GB12, GB13
        boundary[i] = breakHere;
        advance(cp, cur);
        prev = cur;
    }
    return boundary;
}

WordBreak wordClass(uint32_t cp) {
    return static_cast<WordBreak>(breakClass(kWordBreakRanges, kWordBreakRangesCount, cp));
}

bool wordIgnorable(WordBreak c) { return c == WordBreak::Extend || c == WordBreak::Format || c == WordBreak::ZWJ; }
bool wordNewline(WordBreak c) { return c == WordBreak::CR || c == WordBreak::LF || c == WordBreak::Newline; }
bool wordLetter(WordBreak c) {
    return c == WordBreak::ALetter || c == WordBreak::HebrewLetter || c == WordBreak::ExtPictLetter;
}
bool wordMidNumLetQ(WordBreak c) { return c == WordBreak::MidNumLet || c == WordBreak::SingleQuote; }

std::vector<bool> wordBoundaries(const std::vector<uint32_t>& cps) {
    using W = WordBreak;
    const size_t n = cps.size();
    std::vector<bool> boundary(n + 1, false);
    if (n == 0) return boundary;
    boundary[0] = boundary[n] = true;
    std::vector<W> cls(n);
    for (size_t i = 0; i < n; ++i) cls[i] = wordClass(cps[i]);

    // The class that counts at or before `i`, skipping Extend, Format and ZWJ (WB4); `at` gets its index
    auto before = [&](size_t i, size_t& at) -> W {
        size_t k = i;
        while (true) {
            if (!wordIgnorable(cls[k])) { at = k; return cls[k]; }
            if (k == 0 || wordNewline(cls[k - 1])) break;
            --k;
        }
        at = k;
        return W::Other;
    };
    // The class that counts after `i`
    auto after = [&](size_t i) -> W {
        for (size_t k = i + 1; k < n; ++k) {
            if (!wordIgnorable(cls[k])) return cls[k];
        }
        return W::Other;
    };

    for (size_t i = 1; i < n; ++i) {
        const W prevRaw = cls[i - 1];
        const W cur = cls[i];
        if (prevRaw == W::CR && cur == W::LF) continue;                                  // WB3
        if (wordNewline(prevRaw) || wordNewline(cur)) { boundary[i] = true; continue; }  // WB3a, WB3b
        if (prevRaw == W::ZWJ && (cur == W::ExtPict || cur == W::ExtPictLetter)) continue;  // WB3c
        if (prevRaw == W::WSegSpace && cur == W::WSegSpace) continue;                    // WB3d
        if (wordIgnorable(cur)) continue;                                                // WB4
        size_t leftAt = 0;
        const W left = before(i - 1, leftAt);
        size_t left2At = 0;
        const W left2 = leftAt > 0 && !wordNewline(cls[leftAt - 1]) ? before(leftAt - 1, left2At) : W::Other;
        const W right2 = after(i);
        const bool curLetter = wordLetter(cur);
        bool join = false;
        if (wordLetter(left) && curLetter) join = true;                                                        // WB5
        else if (wordLetter(left) && (cur == W::MidLetter || wordMidNumLetQ(cur)) && wordLetter(right2)) join = true;   // WB6
        else if (wordLetter(left2) && (left == W::MidLetter || wordMidNumLetQ(left)) && curLetter) join = true;         // WB7
        else if (left == W::HebrewLetter && cur == W::SingleQuote) join = true;                                // WB7a
        else if (left == W::HebrewLetter && cur == W::DoubleQuote && right2 == W::HebrewLetter) join = true;   // WB7b
        else if (left2 == W::HebrewLetter && left == W::DoubleQuote && cur == W::HebrewLetter) join = true;    // WB7c
        else if (left == W::Numeric && cur == W::Numeric) join = true;                                         // WB8
        else if (wordLetter(left) && cur == W::Numeric) join = true;                                           // WB9
        else if (left == W::Numeric && curLetter) join = true;                                                 // WB10
        else if (left2 == W::Numeric && (left == W::MidNum || wordMidNumLetQ(left)) && cur == W::Numeric) join = true;    // WB11
        else if (left == W::Numeric && (cur == W::MidNum || wordMidNumLetQ(cur)) && right2 == W::Numeric) join = true;   // WB12
        else if (left == W::Katakana && cur == W::Katakana) join = true;                                       // WB13
        else if ((wordLetter(left) || left == W::Numeric || left == W::Katakana || left == W::ExtendNumLet) &&
                 cur == W::ExtendNumLet) join = true;                                                          // WB13a
        else if (left == W::ExtendNumLet && (curLetter || cur == W::Numeric || cur == W::Katakana)) join = true;   // WB13b
        else if (left == W::RegionalIndicator && cur == W::RegionalIndicator) {                                // WB15, WB16
            size_t count = 0;
            for (size_t k = i; k-- > 0;) {
                if (wordIgnorable(cls[k])) continue;
                if (cls[k] != W::RegionalIndicator) break;
                ++count;
            }
            join = count % 2 == 1;
        }
        boundary[i] = !join;
    }
    return boundary;
}

// Letters of scripts that are written without spaces count as words too
bool isIdeographic(uint32_t cp) {
    return (cp >= 0x3040 && cp <= 0x309F) || (cp >= 0x3400 && cp <= 0x4DBF) || (cp >= 0x4E00 && cp <= 0x9FFF) ||
           (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0x20000 && cp <= 0x2FA1F) || (cp >= 0xE01 && cp <= 0xE3A) ||
           (cp >= 0xE40 && cp <= 0xE4E);
}

bool isWordLike(const std::vector<uint32_t>& cps, size_t from, size_t to) {
    for (size_t i = from; i < to; ++i) {
        const WordBreak c = wordClass(cps[i]);
        if (wordLetter(c) || c == WordBreak::Numeric || c == WordBreak::Katakana || isIdeographic(cps[i])) return true;
    }
    return false;
}

std::vector<bool> sentenceBoundaries(const std::vector<uint32_t>& cps) {
    using S = SentenceBreak;
    const size_t n = cps.size();
    std::vector<bool> boundary(n + 1, false);
    if (n == 0) return boundary;
    boundary[0] = boundary[n] = true;
    auto paraSep = [](S c) { return c == S::Sep || c == S::CR || c == S::LF; };
    auto term = [](S c) { return c == S::ATerm || c == S::STerm; };

    // SB5: Extend and Format go with the character before them
    std::vector<S> cls;
    std::vector<size_t> at;
    for (size_t i = 0; i < n; ++i) {
        const S c = static_cast<S>(breakClass(kSentenceBreakRanges, kSentenceBreakRangesCount, cps[i]));
        if ((c == S::Extend || c == S::Format) && !cls.empty() && !paraSep(cls.back())) continue;
        cls.push_back(c);
        at.push_back(i);
    }
    const size_t m = cls.size();
    for (size_t k = 1; k < m; ++k) {
        const S prev = cls[k - 1];
        const S cur = cls[k];
        if (prev == S::CR && cur == S::LF) continue;                    // SB3
        if (paraSep(prev)) { boundary[at[k]] = true; continue; }        // SB4
        if (prev == S::ATerm && cur == S::Numeric) continue;            // SB6
        if (k >= 2 && (cls[k - 2] == S::Upper || cls[k - 2] == S::Lower) && prev == S::ATerm && cur == S::Upper) continue;   // SB7

        // SATerm Close* Sp* before here, and whether spaces were among them
        size_t j = k;
        bool spaces = false;
        while (j > 0 && cls[j - 1] == S::Sp) { --j; spaces = true; }
        while (j > 0 && cls[j - 1] == S::Close) --j;
        if (j == 0 || !term(cls[j - 1])) continue;                      // SB998
        const S terminator = cls[j - 1];

        if (terminator == S::ATerm) {                                   // SB8
            size_t f = k;
            while (f < m && cls[f] != S::OLetter && cls[f] != S::Upper && cls[f] != S::Lower && !paraSep(cls[f]) &&
                   !term(cls[f])) ++f;
            if (f < m && cls[f] == S::Lower) continue;
        }
        if (cur == S::SContinue || term(cur)) continue;                 // SB8a
        if (!spaces && (cur == S::Close || cur == S::Sp || paraSep(cur))) continue;   // SB9
        if (cur == S::Sp || paraSep(cur)) continue;                     // SB10
        boundary[at[k]] = true;                                         // SB11
    }
    return boundary;
}

} // namespace

std::vector<Segment> segmentText(const std::string& text, Granularity granularity) {
    const Text decoded = decodeText(text);
    const std::vector<uint32_t>& cps = decoded.cps;
    std::vector<bool> boundary;
    switch (granularity) {
        case Granularity::Grapheme: boundary = graphemeBoundaries(cps); break;
        case Granularity::Word: boundary = wordBoundaries(cps); break;
        case Granularity::Sentence: boundary = sentenceBoundaries(cps); break;
    }
    std::vector<Segment> out;
    size_t start = 0;
    for (size_t i = 1; i <= cps.size(); ++i) {
        if (!boundary[i]) continue;
        Segment s;
        s.byteStart = decoded.bytes[start];
        s.byteEnd = decoded.bytes[i];
        s.utf16Start = decoded.units[start];
        s.utf16End = decoded.units[i];
        s.wordLike = granularity == Granularity::Word && isWordLike(cps, start, i);
        out.push_back(s);
        start = i;
    }
    return out;
}

// ---- display names ---------------------------------------------------------------------------------------

namespace {

struct Name {
    const char* code;
    const char* name;
};

const Name kLanguageNames[] = {
    {"en", "English"}, {"hi", "Hindi"}, {"bn", "Bangla"}, {"ta", "Tamil"}, {"te", "Telugu"}, {"mr", "Marathi"},
    {"gu", "Gujarati"}, {"kn", "Kannada"}, {"ml", "Malayalam"}, {"pa", "Punjabi"}, {"ur", "Urdu"}, {"or", "Odia"},
    {"as", "Assamese"}, {"ne", "Nepali"}, {"sa", "Sanskrit"}, {"si", "Sinhala"}, {"de", "German"}, {"fr", "French"},
    {"es", "Spanish"}, {"it", "Italian"}, {"pt", "Portuguese"}, {"ru", "Russian"}, {"ja", "Japanese"},
    {"zh", "Chinese"}, {"ar", "Arabic"}, {"ko", "Korean"}, {"nl", "Dutch"}, {"pl", "Polish"}, {"tr", "Turkish"},
    {"sv", "Swedish"}, {"nb", "Norwegian Bokmål"}, {"da", "Danish"}, {"fi", "Finnish"}, {"cs", "Czech"},
    {"hu", "Hungarian"}, {"ro", "Romanian"}, {"el", "Greek"}, {"he", "Hebrew"}, {"fa", "Persian"},
    {"th", "Thai"}, {"vi", "Vietnamese"}, {"id", "Indonesian"}, {"ms", "Malay"}, {"uk", "Ukrainian"},
    {"fil", "Filipino"}, {"sr", "Serbian"},
    {"en-US", "American English"}, {"en-GB", "British English"}, {"en-AU", "Australian English"},
    {"en-CA", "Canadian English"}, {"es-ES", "European Spanish"}, {"es-MX", "Mexican Spanish"},
    {"fr-CA", "Canadian French"}, {"pt-BR", "Brazilian Portuguese"}, {"pt-PT", "European Portuguese"},
    {"zh-Hans", "Simplified Chinese"}, {"zh-Hant", "Traditional Chinese"},
};

const Name kRegionNames[] = {
    {"IN", "India"}, {"US", "United States"}, {"GB", "United Kingdom"}, {"CA", "Canada"}, {"AU", "Australia"},
    {"NZ", "New Zealand"}, {"DE", "Germany"}, {"FR", "France"}, {"ES", "Spain"}, {"IT", "Italy"},
    {"PT", "Portugal"}, {"BR", "Brazil"}, {"MX", "Mexico"}, {"RU", "Russia"}, {"JP", "Japan"}, {"CN", "China"},
    {"TW", "Taiwan"}, {"HK", "Hong Kong SAR China"}, {"KR", "South Korea"}, {"PK", "Pakistan"},
    {"BD", "Bangladesh"}, {"LK", "Sri Lanka"}, {"NP", "Nepal"}, {"AE", "United Arab Emirates"},
    {"SA", "Saudi Arabia"}, {"EG", "Egypt"}, {"SG", "Singapore"}, {"MY", "Malaysia"}, {"ID", "Indonesia"},
    {"TH", "Thailand"}, {"VN", "Vietnam"}, {"PH", "Philippines"}, {"NL", "Netherlands"}, {"BE", "Belgium"},
    {"CH", "Switzerland"}, {"AT", "Austria"}, {"SE", "Sweden"}, {"NO", "Norway"}, {"DK", "Denmark"},
    {"FI", "Finland"}, {"IE", "Ireland"}, {"PL", "Poland"}, {"TR", "Türkiye"}, {"ZA", "South Africa"},
    {"NG", "Nigeria"}, {"KE", "Kenya"}, {"AR", "Argentina"}, {"CL", "Chile"}, {"CO", "Colombia"},
    {"IL", "Israel"}, {"IR", "Iran"}, {"UA", "Ukraine"}, {"GR", "Greece"},
};

const Name kScriptNames[] = {
    {"Latn", "Latin"}, {"Deva", "Devanagari"}, {"Beng", "Bangla"}, {"Taml", "Tamil"}, {"Telu", "Telugu"},
    {"Gujr", "Gujarati"}, {"Knda", "Kannada"}, {"Mlym", "Malayalam"}, {"Guru", "Gurmukhi"}, {"Orya", "Odia"},
    {"Arab", "Arabic"}, {"Cyrl", "Cyrillic"}, {"Grek", "Greek"}, {"Hebr", "Hebrew"}, {"Hans", "Simplified Han"},
    {"Hant", "Traditional Han"}, {"Jpan", "Japanese"}, {"Kore", "Korean"}, {"Thai", "Thai"}, {"Sinh", "Sinhala"},
};

const Name kFieldNames[] = {
    {"era", "era"}, {"year", "year"}, {"quarter", "quarter"}, {"month", "month"}, {"weekOfYear", "week"},
    {"weekday", "day of the week"}, {"day", "day"}, {"dayPeriod", "AM/PM"}, {"hour", "hour"},
    {"minute", "minute"}, {"second", "second"}, {"timeZoneName", "time zone"},
};

template <size_t N>
const char* findName(const Name (&table)[N], const std::string& code) {
    for (const Name& n : table) {
        if (code == n.code) return n.name;
    }
    return nullptr;
}

} // namespace

std::string displayName(const std::string& type, const std::string& style, const std::string& code) {
    (void)style;
    if (type == "language") {
        LocaleId locale;
        if (!parseLocale(code, locale)) return "";
        const std::string base = locale.baseName();
        if (const char* whole = findName(kLanguageNames, base)) return whole;
        const char* language = findName(kLanguageNames, locale.language);
        if (!language) return "";
        // "Hindi (Devanagari, India)"
        std::string detail;
        if (!locale.script.empty()) {
            const char* script = findName(kScriptNames, locale.script);
            detail = script ? script : locale.script;
        }
        if (!locale.region.empty()) {
            const char* region = findName(kRegionNames, locale.region);
            if (!detail.empty()) detail += ", ";
            detail += region ? region : locale.region;
        }
        return detail.empty() ? language : std::string(language) + " (" + detail + ")";
    }
    const char* name = nullptr;
    if (type == "region") name = findName(kRegionNames, code);
    else if (type == "script") name = findName(kScriptNames, code);
    else if (type == "dateTimeField") name = findName(kFieldNames, code);
    else if (type == "calendar") name = code == "gregory" ? "Gregorian Calendar" : nullptr;
    else if (type == "currency") return currencyEnglishName(code);
    return name ? name : "";
}

} // namespace Zepra::IntlCore
