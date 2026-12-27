// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

/**
 * @file intl.hpp
 * @brief Locale identifiers and locale negotiation for Intl (ECMA-402)
 *
 * The engine carries its own locale data (no ICU): a table per service in
 * intl_number.cpp, intl_datetime.cpp and intl_text.cpp. A service only
 * resolves to, and only reports as supported, the locales its table has.
 * Everything here works on UTF-8 text and has no dependency on the VM.
 */

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace Zepra::IntlCore {

/// One piece of formatted output: {type, text}, as formatToParts returns
using Part = std::pair<std::string, std::string>;

/// A Unicode locale identifier (UTS #35) in canonical form
struct LocaleId {
    std::string language;                 // "en", "hi", "und"
    std::string script;                   // "Latn", "" when absent
    std::string region;                   // "IN", "419", "" when absent
    std::vector<std::string> variants;    // sorted
    std::vector<std::string> attributes;  // of the -u- extension
    // -u- keywords sorted by key; a "true" value is kept as ""
    std::vector<std::pair<std::string, std::string>> keywords;
    // Other extensions ("t-...") and the private use part ("x-..."), each whole
    std::vector<std::string> otherExtensions;

    /// language[-script][-region][-variant]*
    std::string baseName() const;
    /// The whole tag
    std::string toString() const;
    /// The value of a -u- keyword, nullptr when the key is absent
    const std::string* keyword(const std::string& key) const;
    void setKeyword(const std::string& key, const std::string& value);
};

/// Parses a BCP 47 language tag; false when it is not structurally valid
bool parseLocale(const std::string& tag, LocaleId& out);

/// Adds or removes the likely script and region (Intl.Locale maximize/minimize)
LocaleId maximizeLocale(const LocaleId& locale);
LocaleId minimizeLocale(const LocaleId& locale);

enum class Service {
    NumberFormat, DateTimeFormat, PluralRules, ListFormat, RelativeTimeFormat, Collator, Segmenter, DisplayNames
};

/// The locales a service has data for (its [[AvailableLocales]])
const std::vector<std::string>& availableLocales(Service service);

/// The longest prefix of `locale` (extensions removed) that `service` has, "" when none
std::string bestAvailableLocale(Service service, const LocaleId& locale);

/// The host's locale when `service` has it, else "en-US"
std::string defaultLocale(Service service);

struct ResolvedLocale {
    std::string dataLocale;   // an entry of availableLocales(service)
    LocaleId requested;       // the request that matched, with its extension keywords
    bool matched = false;     // false: no request matched, dataLocale is the default
};

/// LookupMatcher over canonical tags
ResolvedLocale resolveLocale(Service service, const std::vector<std::string>& requested);

/// The requested tags `service` has data for, in order (supportedLocalesOf)
std::vector<std::string> supportedLocales(Service service, const std::vector<std::string>& requested);

// ---- numbering systems ---------------------------------------------------------

/// Numbering systems with ten digits the engine can write ("latn", "deva", "arab", ...), sorted
const std::vector<std::string>& numberingSystems();
bool isNumberingSystem(const std::string& name);
/// ASCII digits in `text` replaced by the digits of `numberingSystem`
std::string localizeDigits(const std::string& text, const std::string& numberingSystem);
/// The digit value 0..9 of a decimal digit of any known numbering system, -1 otherwise
int digitValue(uint32_t codePoint);

// ---- UTF-8 -----------------------------------------------------------------------

/// The code points of UTF-8 text (an invalid byte becomes U+FFFD)
std::vector<uint32_t> decodeUtf8(const std::string& text);
void appendUtf8(std::string& out, uint32_t codePoint);
std::string encodeUtf8(const std::vector<uint32_t>& codePoints, size_t from, size_t to);

/// "a|b|c" split at '|'
std::vector<std::string> splitList(const char* text);

} // namespace Zepra::IntlCore
