// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file intl.cpp
 * @brief Locale identifiers, locale negotiation, numbering systems and UTF-8
 *        helpers shared by the Intl services (ECMA-402, UTS #35)
 */

#include "builtins/intl.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace Zepra::IntlCore {

namespace {

bool isAlpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool isDigit(char c) { return c >= '0' && c <= '9'; }

bool allAlpha(const std::string& s) { return !s.empty() && std::all_of(s.begin(), s.end(), isAlpha); }
bool allDigit(const std::string& s) { return !s.empty() && std::all_of(s.begin(), s.end(), isDigit); }
bool allAlnum(const std::string& s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return isAlpha(c) || isDigit(c); });
}

std::string lower(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

std::string upper(std::string s) {
    for (char& c : s) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    return s;
}

bool isLanguageSubtag(const std::string& s) {
    return allAlpha(s) && ((s.size() >= 2 && s.size() <= 3) || (s.size() >= 5 && s.size() <= 8));
}
bool isScriptSubtag(const std::string& s) { return s.size() == 4 && allAlpha(s); }
bool isRegionSubtag(const std::string& s) { return (s.size() == 2 && allAlpha(s)) || (s.size() == 3 && allDigit(s)); }
bool isVariantSubtag(const std::string& s) {
    return allAlnum(s) && ((s.size() >= 5 && s.size() <= 8) || (s.size() == 4 && isDigit(s[0])));
}

struct Alias {
    const char* from;
    const char* to;
};

// Deprecated language subtags and their replacements (CLDR supplemental aliases)
const Alias kLanguageAliases[] = {
    {"iw", "he"}, {"in", "id"}, {"ji", "yi"}, {"jw", "jv"}, {"mo", "ro"}, {"tl", "fil"}, {"no", "nb"},
    {"cmn", "zh"}, {"eng", "en"}, {"hin", "hi"}, {"deu", "de"}, {"ger", "de"}, {"fra", "fr"}, {"fre", "fr"},
    {"spa", "es"}, {"ita", "it"}, {"por", "pt"}, {"rus", "ru"}, {"jpn", "ja"}, {"zho", "zh"}, {"chi", "zh"},
    {"ara", "ar"}, {"ben", "bn"}, {"tam", "ta"}, {"tel", "te"}, {"mar", "mr"}, {"guj", "gu"}, {"kan", "kn"},
    {"mal", "ml"}, {"pan", "pa"}, {"urd", "ur"}, {"kor", "ko"}, {"nld", "nl"}, {"dut", "nl"},
};

const Alias kRegionAliases[] = {
    {"BU", "MM"}, {"DD", "DE"}, {"FX", "FR"}, {"TP", "TL"}, {"YD", "YE"}, {"ZR", "CD"}, {"UK", "GB"},
};

// Whole tags that were registered before BCP 47 and still parse as locale identifiers
const Alias kTagAliases[] = {
    {"art-lojban", "jbo"}, {"cel-gaulish", "xtg"}, {"zh-guoyu", "zh"}, {"zh-hakka", "hak"}, {"zh-xiang", "hsn"},
};

// language[-script|-region] → the likely full form "language-Script-REGION" (CLDR likely subtags)
const Alias kLikelySubtags[] = {
    {"und", "en-Latn-US"}, {"en", "en-Latn-US"}, {"hi", "hi-Deva-IN"}, {"bn", "bn-Beng-BD"}, {"ta", "ta-Taml-IN"},
    {"te", "te-Telu-IN"}, {"mr", "mr-Deva-IN"}, {"gu", "gu-Gujr-IN"}, {"kn", "kn-Knda-IN"}, {"ml", "ml-Mlym-IN"},
    {"pa", "pa-Guru-IN"}, {"pa-PK", "pa-Arab-PK"}, {"pa-Arab", "pa-Arab-PK"}, {"ur", "ur-Arab-PK"},
    {"or", "or-Orya-IN"}, {"as", "as-Beng-IN"}, {"ne", "ne-Deva-NP"}, {"de", "de-Latn-DE"}, {"fr", "fr-Latn-FR"},
    {"es", "es-Latn-ES"}, {"it", "it-Latn-IT"}, {"pt", "pt-Latn-BR"}, {"ru", "ru-Cyrl-RU"}, {"ja", "ja-Jpan-JP"},
    {"zh", "zh-Hans-CN"}, {"zh-TW", "zh-Hant-TW"}, {"zh-HK", "zh-Hant-HK"}, {"zh-MO", "zh-Hant-MO"},
    {"zh-Hant", "zh-Hant-TW"}, {"ar", "ar-Arab-EG"}, {"ko", "ko-Kore-KR"}, {"nl", "nl-Latn-NL"},
    {"tr", "tr-Latn-TR"}, {"pl", "pl-Latn-PL"}, {"sv", "sv-Latn-SE"}, {"id", "id-Latn-ID"}, {"vi", "vi-Latn-VN"},
    {"th", "th-Thai-TH"}, {"fa", "fa-Arab-IR"}, {"he", "he-Hebr-IL"}, {"uk", "uk-Cyrl-UA"}, {"el", "el-Grek-GR"},
    {"sr", "sr-Cyrl-RS"}, {"nb", "nb-Latn-NO"}, {"da", "da-Latn-DK"}, {"fi", "fi-Latn-FI"}, {"cs", "cs-Latn-CZ"},
    {"hu", "hu-Latn-HU"}, {"ro", "ro-Latn-RO"}, {"ms", "ms-Latn-MY"}, {"fil", "fil-Latn-PH"},
    {"si", "si-Sinh-LK"}, {"sa", "sa-Deva-IN"},
};

const char* likely(const std::string& key) {
    for (const Alias& a : kLikelySubtags) {
        if (key == a.from) return a.to;
    }
    return nullptr;
}

// The pieces of "language-Script-REGION"
void splitThree(const char* tag, std::string& language, std::string& script, std::string& region) {
    std::string s = tag;
    const size_t a = s.find('-');
    const size_t b = s.find('-', a + 1);
    language = s.substr(0, a);
    script = s.substr(a + 1, b - a - 1);
    region = s.substr(b + 1);
}

std::vector<std::string> splitDash(const std::string& tag) {
    std::vector<std::string> out;
    size_t start = 0;
    while (true) {
        const size_t dash = tag.find('-', start);
        out.push_back(tag.substr(start, dash == std::string::npos ? std::string::npos : dash - start));
        if (dash == std::string::npos) break;
        start = dash + 1;
    }
    return out;
}

// The locales every table has an entry for, per service
const char* const kNumberLocales =
    "ar|ar-EG|ar-SA|as|as-IN|bn|bn-BD|bn-IN|de|de-DE|en|en-AU|en-CA|en-GB|en-IN|en-US|es|es-ES|fr|fr-FR|gu|gu-IN|"
    "hi|hi-IN|it|it-IT|ja|ja-JP|kn|kn-IN|ml|ml-IN|mr|mr-IN|or|or-IN|pa|pa-IN|pt|pt-BR|pt-PT|ru|ru-RU|ta|ta-IN|"
    "te|te-IN|ur|ur-IN|ur-PK|zh|zh-CN";
const char* const kDateLocales =
    "ar|ar-EG|ar-SA|de|de-DE|en|en-AU|en-CA|en-GB|en-IN|en-US|es|es-ES|fr|fr-FR|hi|hi-IN|it|it-IT|ja|ja-JP|"
    "pt|pt-BR|pt-PT|ru|ru-RU|zh|zh-CN";
const char* const kRelativeTimeLocales =
    "de|de-DE|en|en-AU|en-CA|en-GB|en-IN|en-US|es|es-ES|fr|fr-FR|hi|hi-IN|it|it-IT|ja|ja-JP|pt|pt-BR|pt-PT|"
    "ru|ru-RU|zh|zh-CN";
const char* const kListLocales =
    "ar|ar-EG|ar-SA|bn|bn-BD|bn-IN|de|de-DE|en|en-AU|en-CA|en-GB|en-IN|en-US|es|es-ES|fr|fr-FR|gu|gu-IN|hi|hi-IN|"
    "it|it-IT|ja|ja-JP|kn|kn-IN|mr|mr-IN|pt|pt-BR|pt-PT|ru|ru-RU|ta|ta-IN|te|te-IN|zh|zh-CN";
const char* const kCollatorLocales =
    "de|de-DE|en|en-AU|en-CA|en-GB|en-IN|en-US|es|es-ES|fr|fr-FR|hi|hi-IN|it|it-IT|mr|mr-IN|pt|pt-BR|pt-PT|ru|ru-RU";
const char* const kSegmenterLocales =
    "ar|ar-EG|ar-SA|as|as-IN|bn|bn-BD|bn-IN|de|de-DE|en|en-AU|en-CA|en-GB|en-IN|en-US|es|es-ES|fr|fr-FR|gu|gu-IN|"
    "hi|hi-IN|it|it-IT|kn|kn-IN|ml|ml-IN|mr|mr-IN|or|or-IN|pa|pa-IN|pt|pt-BR|pt-PT|ru|ru-RU|ta|ta-IN|te|te-IN|"
    "ur|ur-IN|ur-PK";
const char* const kDisplayNamesLocales = "en|en-AU|en-CA|en-GB|en-IN|en-US";

struct NumberingSystem {
    const char* name;
    uint32_t zero;   // the code point of digit 0; the other nine follow it
};

// Sorted by name. "hanidec" has no run of ten code points and is handled apart
const NumberingSystem kNumberingSystems[] = {
    {"arab", 0x0660}, {"arabext", 0x06F0}, {"beng", 0x09E6}, {"deva", 0x0966}, {"fullwide", 0xFF10},
    {"gujr", 0x0AE6}, {"guru", 0x0A66}, {"hanidec", 0}, {"khmr", 0x17E0}, {"knda", 0x0CE6}, {"laoo", 0x0ED0},
    {"latn", 0x0030}, {"mlym", 0x0D66}, {"mong", 0x1810}, {"mymr", 0x1040}, {"orya", 0x0B66},
    {"tamldec", 0x0BE6}, {"telu", 0x0C66}, {"thai", 0x0E50}, {"tibt", 0x0F20},
};

const uint32_t kHanidecDigits[10] = {0x3007, 0x4E00, 0x4E8C, 0x4E09, 0x56DB, 0x4E94, 0x516D, 0x4E03, 0x516B, 0x4E5D};

} // namespace

// ---- LocaleId --------------------------------------------------------------------

std::string LocaleId::baseName() const {
    std::string out = language;
    if (!script.empty()) out += "-" + script;
    if (!region.empty()) out += "-" + region;
    for (const auto& v : variants) out += "-" + v;
    return out;
}

std::string LocaleId::toString() const {
    std::vector<std::string> extensions;
    std::string privateUse;
    for (const auto& e : otherExtensions) {
        if (e[0] == 'x') privateUse = e;
        else extensions.push_back(e);
    }
    if (!attributes.empty() || !keywords.empty()) {
        std::string u = "u";
        for (const auto& a : attributes) u += "-" + a;
        for (const auto& [key, value] : keywords) {
            u += "-" + key;
            if (!value.empty()) u += "-" + value;
        }
        extensions.push_back(u);
    }
    std::sort(extensions.begin(), extensions.end(),
              [](const std::string& a, const std::string& b) { return a[0] < b[0]; });
    std::string out = baseName();
    for (const auto& e : extensions) out += "-" + e;
    if (!privateUse.empty()) out += "-" + privateUse;
    return out;
}

const std::string* LocaleId::keyword(const std::string& key) const {
    for (const auto& kv : keywords) {
        if (kv.first == key) return &kv.second;
    }
    return nullptr;
}

void LocaleId::setKeyword(const std::string& key, const std::string& value) {
    const std::string stored = value == "true" ? "" : value;
    for (auto& kv : keywords) {
        if (kv.first == key) { kv.second = stored; return; }
    }
    keywords.emplace_back(key, stored);
    std::sort(keywords.begin(), keywords.end());
}

bool parseLocale(const std::string& tag, LocaleId& out) {
    out = LocaleId();
    if (tag.empty()) return false;
    std::string text = lower(tag);
    for (const Alias& a : kTagAliases) {
        if (text == a.from) text = a.to;
    }
    const std::vector<std::string> parts = splitDash(text);
    for (const auto& p : parts) {
        if (p.empty() || p.size() > 8 || !allAlnum(p)) return false;
    }
    size_t i = 0;
    if (!isLanguageSubtag(parts[0])) return false;
    out.language = parts[i++];
    for (const Alias& a : kLanguageAliases) {
        if (out.language == a.from) out.language = a.to;
    }
    if (i < parts.size() && isScriptSubtag(parts[i])) {
        out.script = parts[i++];
        out.script[0] = static_cast<char>(out.script[0] - 'a' + 'A');
    }
    if (i < parts.size() && isRegionSubtag(parts[i])) {
        out.region = upper(parts[i++]);
        for (const Alias& a : kRegionAliases) {
            if (out.region == a.from) out.region = a.to;
        }
    }
    while (i < parts.size() && isVariantSubtag(parts[i])) {
        if (std::find(out.variants.begin(), out.variants.end(), parts[i]) != out.variants.end()) return false;
        out.variants.push_back(parts[i++]);
    }
    std::sort(out.variants.begin(), out.variants.end());

    std::string seenSingletons;
    while (i < parts.size()) {
        const std::string& singleton = parts[i];
        if (singleton.size() != 1) return false;
        const char s = singleton[0];
        if (seenSingletons.find(s) != std::string::npos) return false;
        seenSingletons += s;
        ++i;
        if (s == 'x') {
            // Private use: everything that is left
            if (i >= parts.size()) return false;
            std::string whole = "x";
            for (; i < parts.size(); ++i) whole += "-" + parts[i];
            out.otherExtensions.push_back(whole);
            break;
        }
        if (s == 'u') {
            const size_t start = i;
            // Attributes come before the first key (a key has two characters)
            while (i < parts.size() && parts[i].size() >= 3) out.attributes.push_back(parts[i++]);
            while (i < parts.size() && parts[i].size() == 2) {
                const std::string key = parts[i++];
                if (!isAlpha(key[1])) return false;
                std::string value;
                while (i < parts.size() && parts[i].size() >= 3) {
                    if (!value.empty()) value += "-";
                    value += parts[i++];
                }
                if (value == "true") value.clear();
                if (key == "ca" && value == "gregorian") value = "gregory";
                if (key == "ca" && value == "islamicc") value = "islamic-civil";
                if (!out.keyword(key)) out.keywords.emplace_back(key, value);
            }
            if (i == start) return false;
            std::sort(out.attributes.begin(), out.attributes.end());
            std::sort(out.keywords.begin(), out.keywords.end());
            continue;
        }
        // Any other extension: at least one subtag of two to eight characters
        std::string whole(1, s);
        const size_t start = i;
        while (i < parts.size() && parts[i].size() >= 2) whole += "-" + parts[i++];
        if (i == start) return false;
        out.otherExtensions.push_back(whole);
    }
    return true;
}

LocaleId maximizeLocale(const LocaleId& locale) {
    LocaleId out = locale;
    const char* full = nullptr;
    if (!locale.region.empty()) full = likely(locale.language + "-" + locale.region);
    if (!full && !locale.script.empty()) full = likely(locale.language + "-" + locale.script);
    if (!full) full = likely(locale.language);
    if (!full) return out;
    std::string language, script, region;
    splitThree(full, language, script, region);
    if (out.language == "und") out.language = language;
    if (out.script.empty()) out.script = script;
    if (out.region.empty()) out.region = region;
    return out;
}

LocaleId minimizeLocale(const LocaleId& locale) {
    const LocaleId max = maximizeLocale(locale);
    auto sameBase = [&max](const LocaleId& trial) {
        const LocaleId m = maximizeLocale(trial);
        return m.language == max.language && m.script == max.script && m.region == max.region;
    };
    LocaleId trial = max;
    trial.script.clear();
    trial.region.clear();
    if (sameBase(trial)) return trial;
    trial.region = max.region;
    if (sameBase(trial)) return trial;
    trial.region.clear();
    trial.script = max.script;
    if (sameBase(trial)) return trial;
    return max;
}

// ---- locale negotiation ------------------------------------------------------------

std::vector<std::string> splitList(const char* text) {
    std::vector<std::string> out;
    const char* start = text;
    for (const char* p = text;; ++p) {
        if (*p == '|' || *p == '\0') {
            out.emplace_back(start, static_cast<size_t>(p - start));
            if (*p == '\0') break;
            start = p + 1;
        }
    }
    return out;
}

const std::vector<std::string>& availableLocales(Service service) {
    static const std::vector<std::string> number = splitList(kNumberLocales);
    static const std::vector<std::string> date = splitList(kDateLocales);
    static const std::vector<std::string> relative = splitList(kRelativeTimeLocales);
    static const std::vector<std::string> list = splitList(kListLocales);
    static const std::vector<std::string> collator = splitList(kCollatorLocales);
    static const std::vector<std::string> segmenter = splitList(kSegmenterLocales);
    static const std::vector<std::string> names = splitList(kDisplayNamesLocales);
    switch (service) {
        case Service::NumberFormat:
        case Service::PluralRules: return number;
        case Service::DateTimeFormat: return date;
        case Service::RelativeTimeFormat: return relative;
        case Service::ListFormat: return list;
        case Service::Collator: return collator;
        case Service::Segmenter: return segmenter;
        case Service::DisplayNames: return names;
    }
    return number;
}

std::string bestAvailableLocale(Service service, const LocaleId& locale) {
    const std::vector<std::string>& available = availableLocales(service);
    std::string candidate = locale.baseName();
    while (!candidate.empty()) {
        if (std::binary_search(available.begin(), available.end(), candidate)) return candidate;
        size_t dash = candidate.rfind('-');
        if (dash == std::string::npos) break;
        // A single-character subtag left at the end goes with the one it introduced
        if (dash >= 2 && candidate[dash - 2] == '-') dash -= 2;
        candidate.resize(dash);
    }
    return "";
}

std::string defaultLocale(Service service) {
    std::string host;
    for (const char* name : {"LC_ALL", "LC_MESSAGES", "LANG"}) {
        const char* value = std::getenv(name);
        if (value && *value) { host = value; break; }
    }
    // "en_IN.UTF-8@euro" → "en-IN"
    const size_t cut = host.find_first_of(".@");
    if (cut != std::string::npos) host.resize(cut);
    std::replace(host.begin(), host.end(), '_', '-');
    LocaleId parsed;
    if (parseLocale(host, parsed)) {
        const std::string best = bestAvailableLocale(service, parsed);
        if (!best.empty()) return best;
    }
    return "en-US";
}

ResolvedLocale resolveLocale(Service service, const std::vector<std::string>& requested) {
    ResolvedLocale out;
    for (const auto& tag : requested) {
        LocaleId parsed;
        if (!parseLocale(tag, parsed)) continue;
        const std::string best = bestAvailableLocale(service, parsed);
        if (best.empty()) continue;
        out.dataLocale = best;
        out.requested = parsed;
        out.matched = true;
        return out;
    }
    out.dataLocale = defaultLocale(service);
    parseLocale(out.dataLocale, out.requested);
    return out;
}

std::vector<std::string> supportedLocales(Service service, const std::vector<std::string>& requested) {
    std::vector<std::string> out;
    for (const auto& tag : requested) {
        LocaleId parsed;
        if (parseLocale(tag, parsed) && !bestAvailableLocale(service, parsed).empty()) out.push_back(tag);
    }
    return out;
}

// ---- numbering systems ---------------------------------------------------------------

const std::vector<std::string>& numberingSystems() {
    static const std::vector<std::string> names = [] {
        std::vector<std::string> out;
        for (const NumberingSystem& n : kNumberingSystems) out.emplace_back(n.name);
        return out;
    }();
    return names;
}

bool isNumberingSystem(const std::string& name) {
    const auto& names = numberingSystems();
    return std::binary_search(names.begin(), names.end(), name);
}

std::string localizeDigits(const std::string& text, const std::string& numberingSystem) {
    if (numberingSystem == "latn" || numberingSystem.empty()) return text;
    const NumberingSystem* system = nullptr;
    for (const NumberingSystem& n : kNumberingSystems) {
        if (numberingSystem == n.name) system = &n;
    }
    if (!system) return text;
    std::string out;
    for (char c : text) {
        if (!isDigit(c)) { out += c; continue; }
        const int d = c - '0';
        appendUtf8(out, system->zero ? system->zero + static_cast<uint32_t>(d) : kHanidecDigits[d]);
    }
    return out;
}

int digitValue(uint32_t codePoint) {
    for (const NumberingSystem& n : kNumberingSystems) {
        if (n.zero && codePoint >= n.zero && codePoint <= n.zero + 9) return static_cast<int>(codePoint - n.zero);
    }
    for (int d = 0; d < 10; ++d) {
        if (codePoint == kHanidecDigits[d]) return d;
    }
    return -1;
}

// ---- UTF-8 -----------------------------------------------------------------------------

std::vector<uint32_t> decodeUtf8(const std::string& text) {
    std::vector<uint32_t> out;
    out.reserve(text.size());
    const size_t n = text.size();
    size_t i = 0;
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        size_t length = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;
        if (length == 0 || i + length > n) { out.push_back(0xFFFD); ++i; continue; }
        uint32_t cp = length == 1 ? c : c & (0xFFu >> (length + 1));
        bool valid = true;
        for (size_t k = 1; k < length; ++k) {
            const unsigned char cc = static_cast<unsigned char>(text[i + k]);
            if ((cc & 0xC0) != 0x80) { valid = false; break; }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (!valid) { out.push_back(0xFFFD); ++i; continue; }
        out.push_back(cp);
        i += length;
    }
    return out;
}

void appendUtf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

std::string encodeUtf8(const std::vector<uint32_t>& codePoints, size_t from, size_t to) {
    std::string out;
    for (size_t i = from; i < to && i < codePoints.size(); ++i) appendUtf8(out, codePoints[i]);
    return out;
}

} // namespace Zepra::IntlCore
