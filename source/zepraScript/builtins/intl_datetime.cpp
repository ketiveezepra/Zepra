// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file intl_datetime.cpp
 * @brief Date and time formatting for Intl.DateTimeFormat (ECMA-402 section 11)
 *
 * Three parts: the tz database reader (TZif files, RFC 8536, with the POSIX
 * rule of the footer for instants after the last transition), the locale
 * tables (names and patterns written from CLDR), and the pattern writer.
 */

#include "builtins/intl_datetime.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>

#include "zepra/os/fs.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace Zepra::IntlCore {

namespace {

// ---- calendar arithmetic (proleptic Gregorian) ------------------------------------------

long long floorDiv(long long a, long long b) {
    long long q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) --q;
    return q;
}

// Days since 1970-01-01 of a date; month is 1..12
long long daysFromCivil(long long y, int m, int d) {
    y -= m <= 2;
    const long long era = floorDiv(y, 400);
    const long long yoe = y - era * 400;
    const long long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

void civilFromDays(long long days, long long& y, int& m, int& d) {
    days += 719468;
    const long long era = floorDiv(days, 146097);
    const long long doe = days - era * 146097;
    const long long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const long long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const long long mp = (5 * doy + 2) / 153;
    d = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
    m = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
    y = yoe + era * 400 + (m <= 2 ? 1 : 0);
}

bool isLeapYear(long long y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

int daysInMonth(long long y, int m) {
    static const int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return m == 2 && isLeapYear(y) ? 29 : days[m - 1];
}

// 0 is Sunday
int weekdayOfDays(long long days) { return static_cast<int>(((days % 7) + 11) % 7); }

// ---- the tz database -----------------------------------------------------------------------

// Windows has no tz database: the browser brings one, in zoneinfo/ beside the program
const std::string& zoneDirectory() {
#ifdef _WIN32
    static const std::string directory = [] {
        const std::string program = zepra::os::executablePath();
        return program.substr(0, program.rfind('/') + 1) + "zoneinfo";
    }();
#else
    static const std::string directory = "/usr/share/zoneinfo";
#endif
    return directory;
}

#ifdef _WIN32
// The tz name of the zone chosen in Windows' settings ("India Standard Time" is
// Asia/Calcutta). The table is in the ICU that Windows 10 1903 and later have.
std::string windowsTimeZone() {
    DYNAMIC_TIME_ZONE_INFORMATION chosen{};
    if (GetDynamicTimeZoneInformation(&chosen) == TIME_ZONE_ID_INVALID || !chosen.TimeZoneKeyName[0]) return "";
    HMODULE icu = LoadLibraryExW(L"icu.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!icu) return "";
    using Lookup = int32_t(__cdecl*)(const wchar_t* windowsId, int32_t length, const char* region, wchar_t* id,
                                     int32_t capacity, int* status);
    const auto lookup =
        reinterpret_cast<Lookup>(reinterpret_cast<void*>(GetProcAddress(icu, "ucal_getTimeZoneIDForWindowsID")));
    std::string name;
    if (lookup) {
        wchar_t id[128] = {};
        int status = 0;   // U_ZERO_ERROR; above it are errors
        const int32_t length = lookup(chosen.TimeZoneKeyName, -1, nullptr, id, 128, &status);
        if (status <= 0 && length > 0 && length < 128) {
            for (int32_t i = 0; i < length; ++i) name += static_cast<char>(id[i]);   // ASCII
        }
    }
    FreeLibrary(icu);
    return name;
}
#endif

struct ZoneType {
    int offset = 0;
    bool daylight = false;
    std::string abbreviation;
};

// A day of the year in a POSIX TZ rule
struct PosixDay {
    char kind = 0;    // 'M' month.week.day, 'J' 1..365 without February 29, 'N' 0..365
    int month = 0, week = 0, day = 0;
    int time = 7200;  // seconds after local midnight
};

struct PosixRule {
    bool valid = false;
    bool hasDaylight = false;
    ZoneType standard, daylight;
    PosixDay start, end;
};

struct ZoneData {
    std::vector<long long> transitions;
    std::vector<unsigned char> indices;
    std::vector<ZoneType> types;
    PosixRule rule;
};

long long readBig(const std::string& data, size_t at, size_t bytes) {
    unsigned long long v = 0;
    for (size_t i = 0; i < bytes; ++i) v = (v << 8) | static_cast<unsigned char>(data[at + i]);
    if (bytes == 4) return static_cast<int>(static_cast<unsigned int>(v));
    return static_cast<long long>(v);
}

// [+-]h[h[h]][:mm[:ss]] in seconds; advances `p`
bool parsePosixTime(const char*& p, int& seconds) {
    int sign = 1;
    if (*p == '+' || *p == '-') sign = *p++ == '-' ? -1 : 1;
    if (*p < '0' || *p > '9') return false;
    int parts[3] = {0, 0, 0};
    for (int k = 0; k < 3; ++k) {
        while (*p >= '0' && *p <= '9') parts[k] = parts[k] * 10 + (*p++ - '0');
        if (*p != ':') break;
        ++p;
    }
    seconds = sign * (parts[0] * 3600 + parts[1] * 60 + parts[2]);
    return true;
}

bool parsePosixName(const char*& p, std::string& name) {
    name.clear();
    if (*p == '<') {
        ++p;
        while (*p && *p != '>') name += *p++;
        if (*p != '>') return false;
        ++p;
    } else {
        while ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z')) name += *p++;
    }
    return name.size() >= 3;
}

bool parsePosixDay(const char*& p, PosixDay& day) {
    auto number = [&p](int& out) {
        if (*p < '0' || *p > '9') return false;
        out = 0;
        while (*p >= '0' && *p <= '9') out = out * 10 + (*p++ - '0');
        return true;
    };
    if (*p == 'M') {
        ++p;
        day.kind = 'M';
        if (!number(day.month) || *p++ != '.' || !number(day.week) || *p++ != '.' || !number(day.day)) return false;
        if (day.month < 1 || day.month > 12 || day.week < 1 || day.week > 5 || day.day > 6) return false;
    } else if (*p == 'J') {
        ++p;
        day.kind = 'J';
        if (!number(day.day) || day.day < 1 || day.day > 365) return false;
    } else {
        day.kind = 'N';
        if (!number(day.day) || day.day > 365) return false;
    }
    if (*p == '/') {
        ++p;
        if (!parsePosixTime(p, day.time)) return false;
    }
    return true;
}

// "IST-5:30", "EST5EDT,M3.2.0,M11.1.0"
PosixRule parsePosixRule(const std::string& text) {
    PosixRule rule;
    const char* p = text.c_str();
    int offset = 0;
    if (!parsePosixName(p, rule.standard.abbreviation) || !parsePosixTime(p, offset)) return rule;
    rule.standard.offset = -offset;
    if (*p == '\0') {
        rule.valid = true;
        return rule;
    }
    if (!parsePosixName(p, rule.daylight.abbreviation)) return rule;
    rule.daylight.daylight = true;
    rule.daylight.offset = rule.standard.offset + 3600;
    if (*p != ',' && *p != '\0') {
        if (!parsePosixTime(p, offset)) return rule;
        rule.daylight.offset = -offset;
    }
    if (*p != ',') return rule;
    ++p;
    if (!parsePosixDay(p, rule.start) || *p != ',') return rule;
    ++p;
    if (!parsePosixDay(p, rule.end) || *p != '\0') return rule;
    rule.hasDaylight = true;
    rule.valid = true;
    return rule;
}

// The instant (seconds since the epoch) of a rule day in `year`, where local time is UTC + offset
long long posixInstant(const PosixDay& day, long long year, int offset) {
    long long days;
    if (day.kind == 'M') {
        const long long first = daysFromCivil(year, day.month, 1);
        int dom = 1 + (day.day - weekdayOfDays(first) + 7) % 7 + (day.week - 1) * 7;
        if (dom > daysInMonth(year, day.month)) dom -= 7;
        days = first + dom - 1;
    } else if (day.kind == 'J') {
        days = daysFromCivil(year, 1, 1) + day.day - 1 + (isLeapYear(year) && day.day >= 60 ? 1 : 0);
    } else {
        days = daysFromCivil(year, 1, 1) + day.day;
    }
    return days * 86400 + day.time - offset;
}

const ZoneType& posixTypeAt(const PosixRule& rule, long long t) {
    if (!rule.hasDaylight) return rule.standard;
    long long year;
    int month, dayOfMonth;
    civilFromDays(floorDiv(t + rule.standard.offset, 86400), year, month, dayOfMonth);
    const long long start = posixInstant(rule.start, year, rule.standard.offset);
    const long long end = posixInstant(rule.end, year, rule.daylight.offset);
    const bool daylight = start < end ? (t >= start && t < end) : !(t >= end && t < start);
    return daylight ? rule.daylight : rule.standard;
}

bool parseTzif(const std::string& data, ZoneData& out) {
    auto headerAt = [&data](size_t at, size_t counts[6], char& version) {
        if (data.size() < at + 44 || data.compare(at, 4, "TZif") != 0) return false;
        version = data[at + 4];
        for (int k = 0; k < 6; ++k) counts[k] = static_cast<size_t>(readBig(data, at + 20 + 4 * static_cast<size_t>(k), 4));
        return true;
    };
    size_t counts[6];   // isut, isstd, leap, time, type, char
    char version = 0;
    if (!headerAt(0, counts, version)) return false;
    size_t at = 44;
    size_t timeBytes = 4;
    if (version >= '2') {
        at += counts[3] * 4 + counts[3] + counts[4] * 6 + counts[5] + counts[2] * 8 + counts[1] + counts[0];
        char second = 0;
        if (!headerAt(at, counts, second)) return false;
        at += 44;
        timeBytes = 8;
    }
    const size_t timeCount = counts[3], typeCount = counts[4], charCount = counts[5];
    const size_t need = timeCount * timeBytes + timeCount + typeCount * 6 + charCount +
                        counts[2] * (timeBytes + 4) + counts[1] + counts[0];
    if (typeCount == 0 || data.size() < at + need) return false;
    for (size_t i = 0; i < timeCount; ++i) out.transitions.push_back(readBig(data, at + i * timeBytes, timeBytes));
    at += timeCount * timeBytes;
    for (size_t i = 0; i < timeCount; ++i) {
        const unsigned char index = static_cast<unsigned char>(data[at + i]);
        if (index >= typeCount) return false;
        out.indices.push_back(index);
    }
    at += timeCount;
    const size_t chars = at + typeCount * 6;
    for (size_t i = 0; i < typeCount; ++i) {
        ZoneType type;
        type.offset = static_cast<int>(readBig(data, at + i * 6, 4));
        type.daylight = data[at + i * 6 + 4] != 0;
        const size_t name = static_cast<unsigned char>(data[at + i * 6 + 5]);
        for (size_t k = name; k < charCount && data[chars + k] != '\0'; ++k) type.abbreviation += data[chars + k];
        out.types.push_back(type);
    }
    at = chars + charCount + counts[2] * (timeBytes + 4) + counts[1] + counts[0];
    if (timeBytes == 8 && at < data.size() && data[at] == '\n') {
        const size_t end = data.find('\n', at + 1);
        if (end != std::string::npos) out.rule = parsePosixRule(data.substr(at + 1, end - at - 1));
    }
    return true;
}

bool readFile(const std::string& path, std::string& out) {
    return zepra::os::readFile(path, out);
}

// The next line of text without its line end; false after the last one
bool nextLine(const std::string& text, size_t& at, std::string& line) {
    if (at >= text.size()) return false;
    size_t end = text.find('\n', at);
    if (end == std::string::npos) end = text.size();
    line.assign(text, at, end - at);
    at = end + 1;
    return true;
}

// The zone's data, read once; null when the tz database has no such zone
std::shared_ptr<const ZoneData> zoneData(const std::string& zone) {
    static std::mutex mutex;
    static std::map<std::string, std::shared_ptr<const ZoneData>> cache;
    std::lock_guard<std::mutex> lock(mutex);
    const auto found = cache.find(zone);
    if (found != cache.end()) return found->second;
    std::shared_ptr<ZoneData> data;
    std::string bytes;
    if (readFile(zoneDirectory() + "/" + zone, bytes)) {
        data = std::make_shared<ZoneData>();
        if (!parseTzif(bytes, *data)) data.reset();
    }
    cache[zone] = data;
    return data;
}

std::string upperAscii(std::string s) {
    for (char& c : s) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    return s;
}

bool isDigitChar(char c) { return c >= '0' && c <= '9'; }

// "+05:30", "+0530" or "+05" as seconds; false for anything else
bool parseOffsetZone(const std::string& name, int& seconds) {
    if (name.size() < 3 || (name[0] != '+' && name[0] != '-') || !isDigitChar(name[1]) || !isDigitChar(name[2])) return false;
    const int hours = (name[1] - '0') * 10 + (name[2] - '0');
    int minutes = 0;
    if (name.size() > 3) {
        const size_t at = name[3] == ':' ? 4 : 3;
        if (name.size() != at + 2 || !isDigitChar(name[at]) || !isDigitChar(name[at + 1])) return false;
        minutes = (name[at] - '0') * 10 + (name[at + 1] - '0');
    }
    if (hours > 23 || minutes > 59) return false;
    seconds = (hours * 3600 + minutes * 60) * (name[0] == '-' ? -1 : 1);
    return true;
}

// The names canonicalTimeZone() found so far: a page that formats many dates asks for the same zone each time
struct ZoneNames {
    std::mutex mutex;
    std::map<std::string, std::string> known;   // as asked for -> as the tz database writes it
    bool preloaded = false;                     // `known` has every zone, in capitals
    std::vector<std::string> listed;            // timeZoneNames(), when preloaded
};

ZoneNames& zoneNames() {
    static ZoneNames names;
    return names;
}

// Whether a file of this name in the tz database can be a zone; `upper` is the name in capitals
bool mayNameZone(const std::string& name, const std::string& upper) {
    for (char c : name) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || isDigitChar(c) || c == '_' || c == '+' ||
                        c == '-' || c == '/';
        if (!ok) return false;
    }
    if (name.front() == '/' || name.back() == '/' || name.find("//") != std::string::npos) return false;
    if (upper.compare(0, 6, "POSIX/") == 0 || upper.compare(0, 6, "RIGHT/") == 0) return false;
    // Files of the tz database directory that are not zones
    if (upper == "LOCALTIME" || upper == "POSIXRULES" || upper == "FACTORY") return false;
    return true;
}

std::string twoDigits(int value) {
    std::string s = std::to_string(value);
    return s.size() < 2 ? "0" + s : s;
}

} // namespace

bool canonicalTimeZone(const std::string& name, std::string& canonical) {
    if (name.empty()) return false;
    int seconds = 0;
    if (parseOffsetZone(name, seconds)) {
        const int magnitude = std::abs(seconds);
        canonical = std::string(seconds < 0 ? "-" : "+") + twoDigits(magnitude / 3600) + ":" + twoDigits(magnitude % 3600 / 60);
        return true;
    }
    const std::string upper = upperAscii(name);
    if (upper == "UTC" || upper == "ETC/UTC" || upper == "ETC/GMT" || upper == "GMT" || upper == "ETC/UCT" ||
        upper == "UCT" || upper == "ETC/UNIVERSAL" || upper == "UNIVERSAL" || upper == "ETC/ZULU" || upper == "ZULU") {
        canonical = "UTC";
        return true;
    }
    if (!mayNameZone(name, upper)) return false;
    ZoneNames& names = zoneNames();
    {
        std::lock_guard<std::mutex> lock(names.mutex);
        auto found = names.known.find(name);
        if (found == names.known.end() && names.preloaded) found = names.known.find(upper);
        if (found != names.known.end()) {
            canonical = found->second;
            return true;
        }
        if (names.preloaded) return false;
    }
    // Each path component in the case the directory has it
    std::string directory = zoneDirectory();
    std::string result;
    size_t start = 0;
    while (start <= name.size()) {
        const size_t slash = name.find('/', start);
        const std::string component = name.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
        const std::string wanted = upperAscii(component);
        std::string actual;
        zepra::os::listDir(directory, [&](const zepra::os::DirEntry& entry) {
            // The name as it was asked for wins over one that differs in case
            if (actual != component && upperAscii(entry.name) == wanted) actual = entry.name;
        });
        if (actual.empty() || actual[0] == '.') return false;
        directory += "/" + actual;
        result += (result.empty() ? "" : "/") + actual;
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    // A zone is a file; zoneData() below refuses one that is not a TZif file
    if (!zepra::os::exists(directory) || zepra::os::isDir(directory)) return false;
    if (!zoneData(result)) return false;
    canonical = result;
    {
        std::lock_guard<std::mutex> lock(names.mutex);
        if (names.known.size() < 4096) names.known[name] = result;
    }
    return true;
}

ZoneOffset zoneOffsetAt(const std::string& zone, double epochMs) {
    ZoneOffset out;
    if (zone == "UTC") {
        out.abbreviation = "UTC";
        return out;
    }
    if (parseOffsetZone(zone, out.seconds)) return out;
    const std::shared_ptr<const ZoneData> data = zoneData(zone);
    if (!data) {
        out.abbreviation = "UTC";
        return out;
    }
    const long long t = static_cast<long long>(std::floor(epochMs / 1000.0));
    const ZoneType* type = nullptr;
    const auto& transitions = data->transitions;
    if (transitions.empty() || t < transitions.front()) {
        // Before the first transition: the first standard time type
        type = &data->types[0];
        for (const ZoneType& candidate : data->types) {
            if (!candidate.daylight) { type = &candidate; break; }
        }
        if (transitions.empty() && data->rule.valid) type = &posixTypeAt(data->rule, t);
    } else if (t >= transitions.back() && data->rule.valid) {
        type = &posixTypeAt(data->rule, t);
    } else {
        const size_t index = static_cast<size_t>(std::upper_bound(transitions.begin(), transitions.end(), t) -
                                                 transitions.begin()) - 1;
        type = &data->types[data->indices[index]];
    }
    out.seconds = type->offset;
    out.daylight = type->daylight;
    out.abbreviation = type->abbreviation;
    return out;
}

std::string hostTimeZone() {
    static const std::string cached = [] {
        std::string name;
        if (const char* tz = std::getenv("TZ")) {
            name = tz;
            if (!name.empty() && name[0] == ':') name.erase(0, 1);
        }
#ifdef _WIN32
        if (name.empty()) name = windowsTimeZone();
#endif
        if (name.empty()) {
            std::string link;
            if (zepra::os::readLink("/etc/localtime", link)) {
                const size_t at = link.find("zoneinfo/");
                if (at != std::string::npos) name = link.substr(at + 9);
            }
        }
        if (name.empty()) {
            std::string text;
            size_t at = 0;
            if (readFile("/etc/timezone", text)) nextLine(text, at, name);
            while (!name.empty() && (name.back() == ' ' || name.back() == '\t' || name.back() == '\r')) name.pop_back();
        }
        if (name.empty()) {
            // /etc/localtime is a copy of a zone file, not a link to it: the zone with the same bytes
            std::string local;
            if (readFile("/etc/localtime", local) && !local.empty()) {
                for (const std::string& candidate : timeZoneNames()) {
                    std::string bytes;
                    if (candidate != "UTC" && readFile(zoneDirectory() + "/" + candidate, bytes) &&
                        bytes == local) {
                        name = candidate;
                        break;
                    }
                }
            }
        }
        std::string canonical;
        return canonicalTimeZone(name, canonical) ? canonical : std::string("UTC");
    }();
    return cached;
}

std::vector<std::string> timeZoneNames() {
    {
        ZoneNames& kept = zoneNames();
        std::lock_guard<std::mutex> lock(kept.mutex);
        if (kept.preloaded) return kept.listed;
    }
    std::vector<std::string> names = {"UTC"};
    // tzdata.zi lists every zone on a line "Z <name> ..."
    std::string text;
    std::string line;
    size_t at = 0;
    bool any = false;
    readFile(zoneDirectory() + "/tzdata.zi", text);
    while (nextLine(text, at, line)) {
        if (line.size() > 2 && line[0] == 'Z' && line[1] == ' ') {
            names.push_back(line.substr(2, line.find(' ', 2) - 2));
            any = true;
        }
    }
    if (!any) {
        // zone1970.tab: country codes, coordinates, zone name, comment
        at = 0;
        readFile(zoneDirectory() + "/zone1970.tab", text);
        while (nextLine(text, at, line)) {
            if (line.empty() || line[0] == '#') continue;
            const size_t first = line.find('\t');
            const size_t second = first == std::string::npos ? first : line.find('\t', first + 1);
            if (second == std::string::npos) continue;
            names.push_back(line.substr(second + 1, line.find('\t', second + 1) - second - 1));
        }
    }
    std::vector<std::string> out;
    for (const std::string& name : names) {
        if (name.compare(0, 4, "Etc/") == 0 || name == "Factory" || name.find('/') == std::string::npos) {
            if (name != "UTC") continue;
        }
        out.push_back(name);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

void preloadTimeZones() {
    hostTimeZone();
    std::vector<std::string> listed = timeZoneNames();
    std::vector<std::string> found;
    const std::function<void(const std::string&)> visit = [&](const std::string& prefix) {
        std::vector<std::string> directories;
        zepra::os::listDir(zoneDirectory() + "/" + prefix, [&](const zepra::os::DirEntry& entry) {
            if (entry.isDir) directories.push_back(entry.name);
            else found.push_back(prefix + entry.name);
        });
        for (const std::string& name : directories) {
            // (copies of the database, which are not names of zones)
            if (name[0] == '.' || (prefix.empty() && (name == "posix" || name == "right"))) continue;
            visit(prefix + name + "/");
        }
    };
    visit("");
    std::map<std::string, std::string> known;
    for (const std::string& name : found) {
        const std::string upper = upperAscii(name);
        if (mayNameZone(name, upper) && zoneData(name)) known[upper] = name;
    }
    ZoneNames& names = zoneNames();
    std::lock_guard<std::mutex> lock(names.mutex);
    names.known.merge(known);
    names.listed = std::move(listed);
    names.preloaded = true;
}

// ---- locale data ------------------------------------------------------------------------------

namespace {

struct DateLocale {
    std::string months, monthsStandalone, monthsShort, weekdays, weekdaysShort;   // split by '|'
    std::string am = "AM", pm = "PM";
    std::string eras = "BC|AD";
    // Patterns for the component options, by the fields that are present
    std::string yMd, yM, Md;                  // numeric month
    std::string yMMMd, yMMM, MMMd;            // abbreviated month
    std::string yMMMMd, yMMMM, MMMMd;         // full month
    std::string weekdayDate = "{E}, {D}";
    std::string yearOnly = "y", monthOnly = "L", dayOnly = "d";
    std::string dateStyle[4];                 // full, long, medium, short
    std::string time12 = "h:mm:ss a", time24 = "HH:mm:ss";
    std::string hour12Only = "h a", hour24Only = "HH";
    bool twelveHour = false;                  // the clock the locale uses by default
    bool zoneFirst = false;                   // the time zone name goes before the time
    std::string join = "{D}, {T}";            // date and time together
    std::string joinLong = "{D}, {T}";        // the same for dateStyle full and long
    std::string gmt = "GMT";
    std::string decimal = ".";
    std::string numberingSystem = "latn";
};

// Sets the three patterns of a month width from the full one and its parts
void setTextual(DateLocale& l, const std::string& yMd, const std::string& yM, const std::string& Md) {
    l.yMMMd = yMd;
    l.yMMM = yM;
    l.MMMd = Md;
    auto widen = [](std::string p) {
        const size_t at = p.find("MMM");
        if (at != std::string::npos) p.insert(at, "M");
        const size_t standalone = p.find("LLL");
        if (standalone != std::string::npos) p.insert(standalone, "L");
        return p;
    };
    l.yMMMMd = widen(yMd);
    l.yMMMM = widen(yM);
    l.MMMMd = widen(Md);
}

std::map<std::string, DateLocale> buildDateLocales() {
    std::map<std::string, DateLocale> t;

    DateLocale en;
    en.months = "January|February|March|April|May|June|July|August|September|October|November|December";
    en.monthsStandalone = en.months;
    en.monthsShort = "Jan|Feb|Mar|Apr|May|Jun|Jul|Aug|Sep|Oct|Nov|Dec";
    en.weekdays = "Sunday|Monday|Tuesday|Wednesday|Thursday|Friday|Saturday";
    en.weekdaysShort = "Sun|Mon|Tue|Wed|Thu|Fri|Sat";
    en.yMd = "M/d/y"; en.yM = "M/y"; en.Md = "M/d";
    setTextual(en, "MMM d, y", "MMM y", "MMM d");
    en.dateStyle[0] = "EEEE, MMMM d, y"; en.dateStyle[1] = "MMMM d, y"; en.dateStyle[2] = "MMM d, y"; en.dateStyle[3] = "M/d/yy";
    // A plain space before AM/PM. CLDR 42 has U+202F there, which every browser
    // turned back into a space: scripts split and parse this text
    en.time12 = "h:mm:ss a";
    en.hour12Only = "h a";
    en.twelveHour = true;
    en.joinLong = "{D} 'at' {T}";
    t["en"] = en;

    DateLocale gb = en;
    gb.am = "am"; gb.pm = "pm";
    gb.yMd = "dd/MM/y"; gb.yM = "MM/y"; gb.Md = "dd/MM";
    setTextual(gb, "d MMM y", "MMM y", "d MMM");
    gb.dateStyle[0] = "EEEE, d MMMM y"; gb.dateStyle[1] = "d MMMM y"; gb.dateStyle[2] = "d MMM y"; gb.dateStyle[3] = "dd/MM/y";
    gb.twelveHour = false;
    t["en-GB"] = gb;

    DateLocale in = gb;
    in.yMd = "d/M/y"; in.yM = "M/y"; in.Md = "d/M";
    in.dateStyle[3] = "dd/MM/yy";
    in.twelveHour = true;
    t["en-IN"] = in;

    DateLocale au = gb;
    au.dateStyle[3] = "d/M/yy";
    au.twelveHour = true;
    t["en-AU"] = au;

    DateLocale ca = en;
    ca.am = "a.m."; ca.pm = "p.m.";
    ca.yMd = "y-MM-dd"; ca.yM = "y-MM"; ca.Md = "MM-dd";
    ca.dateStyle[3] = "y-MM-dd";
    t["en-CA"] = ca;

    DateLocale hi;
    hi.months = "जनवरी|फ़रवरी|मार्च|अप्रैल|मई|जून|जुलाई|अगस्त|सितंबर|अक्तूबर|नवंबर|दिसंबर";
    hi.monthsStandalone = hi.months;
    hi.monthsShort = "जन॰|फ़र॰|मार्च|अप्रैल|मई|जून|जुल॰|अग॰|सित॰|अक्तू॰|नव॰|दिस॰";
    hi.weekdays = "रविवार|सोमवार|मंगलवार|बुधवार|गुरुवार|शुक्रवार|शनिवार";
    hi.weekdaysShort = "रवि|सोम|मंगल|बुध|गुरु|शुक्र|शनि";
    hi.am = "am"; hi.pm = "pm";
    hi.eras = "ईसा-पूर्व|ईस्वी";
    hi.yMd = "d/M/y"; hi.yM = "M/y"; hi.Md = "d/M";
    setTextual(hi, "d MMM y", "MMM y", "d MMM");
    hi.dateStyle[0] = "EEEE, d MMMM y"; hi.dateStyle[1] = "d MMMM y"; hi.dateStyle[2] = "d MMM y"; hi.dateStyle[3] = "d/M/yy";
    hi.time12 = "a h:mm:ss";
    hi.hour12Only = "a h";
    hi.twelveHour = true;
    hi.joinLong = "{D} को {T}";
    t["hi"] = hi;

    DateLocale de;
    de.months = "Januar|Februar|März|April|Mai|Juni|Juli|August|September|Oktober|November|Dezember";
    de.monthsStandalone = de.months;
    de.monthsShort = "Jan.|Feb.|März|Apr.|Mai|Juni|Juli|Aug.|Sept.|Okt.|Nov.|Dez.";
    de.weekdays = "Sonntag|Montag|Dienstag|Mittwoch|Donnerstag|Freitag|Samstag";
    de.weekdaysShort = "So.|Mo.|Di.|Mi.|Do.|Fr.|Sa.";
    de.eras = "v. Chr.|n. Chr.";
    de.yMd = "d.M.y"; de.yM = "M/y"; de.Md = "d.M.";
    setTextual(de, "d. MMM y", "MMM y", "d. MMM");
    de.dateStyle[0] = "EEEE, d. MMMM y"; de.dateStyle[1] = "d. MMMM y"; de.dateStyle[2] = "dd.MM.y"; de.dateStyle[3] = "dd.MM.yy";
    de.hour24Only = "HH 'Uhr'";
    de.joinLong = "{D} 'um' {T}";
    de.decimal = ",";
    t["de"] = de;

    DateLocale fr;
    fr.months = "janvier|février|mars|avril|mai|juin|juillet|août|septembre|octobre|novembre|décembre";
    fr.monthsStandalone = fr.months;
    fr.monthsShort = "janv.|févr.|mars|avr.|mai|juin|juil.|août|sept.|oct.|nov.|déc.";
    fr.weekdays = "dimanche|lundi|mardi|mercredi|jeudi|vendredi|samedi";
    fr.weekdaysShort = "dim.|lun.|mar.|mer.|jeu.|ven.|sam.";
    fr.eras = "av. J.-C.|ap. J.-C.";
    fr.yMd = "dd/MM/y"; fr.yM = "MM/y"; fr.Md = "dd/MM";
    setTextual(fr, "d MMM y", "MMM y", "d MMM");
    fr.weekdayDate = "{E} {D}";
    fr.dateStyle[0] = "EEEE d MMMM y"; fr.dateStyle[1] = "d MMMM y"; fr.dateStyle[2] = "d MMM y"; fr.dateStyle[3] = "dd/MM/y";
    fr.hour24Only = "HH 'h'";
    fr.join = "{D} {T}";
    fr.joinLong = "{D} 'à' {T}";
    fr.gmt = "UTC";
    fr.decimal = ",";
    t["fr"] = fr;

    DateLocale es;
    es.months = "enero|febrero|marzo|abril|mayo|junio|julio|agosto|septiembre|octubre|noviembre|diciembre";
    es.monthsStandalone = es.months;
    es.monthsShort = "ene|feb|mar|abr|may|jun|jul|ago|sept|oct|nov|dic";
    es.weekdays = "domingo|lunes|martes|miércoles|jueves|viernes|sábado";
    es.weekdaysShort = "dom|lun|mar|mié|jue|vie|sáb";
    es.am = "a.\xC2\xA0m."; es.pm = "p.\xC2\xA0m.";
    es.eras = "a. C.|d. C.";
    es.yMd = "d/M/y"; es.yM = "M/y"; es.Md = "d/M";
    es.yMMMd = "d MMM y"; es.yMMM = "MMM y"; es.MMMd = "d MMM";
    es.yMMMMd = "d 'de' MMMM 'de' y"; es.yMMMM = "MMMM 'de' y"; es.MMMMd = "d 'de' MMMM";
    es.dateStyle[0] = "EEEE, d 'de' MMMM 'de' y"; es.dateStyle[1] = "d 'de' MMMM 'de' y"; es.dateStyle[2] = "d MMM y"; es.dateStyle[3] = "d/M/yy";
    es.time24 = "H:mm:ss";
    es.hour24Only = "H";
    es.decimal = ",";
    t["es"] = es;

    DateLocale it;
    it.months = "gennaio|febbraio|marzo|aprile|maggio|giugno|luglio|agosto|settembre|ottobre|novembre|dicembre";
    it.monthsStandalone = it.months;
    it.monthsShort = "gen|feb|mar|apr|mag|giu|lug|ago|set|ott|nov|dic";
    it.weekdays = "domenica|lunedì|martedì|mercoledì|giovedì|venerdì|sabato";
    it.weekdaysShort = "dom|lun|mar|mer|gio|ven|sab";
    it.eras = "a.C.|d.C.";
    it.yMd = "d/M/y"; it.yM = "M/y"; it.Md = "d/M";
    setTextual(it, "d MMM y", "MMM y", "d MMM");
    it.weekdayDate = "{E} {D}";
    it.dateStyle[0] = "EEEE d MMMM y"; it.dateStyle[1] = "d MMMM y"; it.dateStyle[2] = "d MMM y"; it.dateStyle[3] = "dd/MM/yy";
    it.joinLong = "{D} 'alle' 'ore' {T}";
    it.decimal = ",";
    t["it"] = it;

    DateLocale pt;
    pt.months = "janeiro|fevereiro|março|abril|maio|junho|julho|agosto|setembro|outubro|novembro|dezembro";
    pt.monthsStandalone = pt.months;
    pt.monthsShort = "jan.|fev.|mar.|abr.|mai.|jun.|jul.|ago.|set.|out.|nov.|dez.";
    pt.weekdays = "domingo|segunda-feira|terça-feira|quarta-feira|quinta-feira|sexta-feira|sábado";
    pt.weekdaysShort = "dom.|seg.|ter.|qua.|qui.|sex.|sáb.";
    pt.eras = "a.C.|d.C.";
    pt.yMd = "dd/MM/y"; pt.yM = "MM/y"; pt.Md = "dd/MM";
    setTextual(pt, "d 'de' MMM 'de' y", "MMM 'de' y", "d 'de' MMM");
    pt.dateStyle[0] = "EEEE, d 'de' MMMM 'de' y"; pt.dateStyle[1] = "d 'de' MMMM 'de' y"; pt.dateStyle[2] = "d 'de' MMM 'de' y"; pt.dateStyle[3] = "dd/MM/y";
    pt.joinLong = "{D} 'às' {T}";
    pt.decimal = ",";
    t["pt"] = pt;

    DateLocale ptPT = pt;
    ptPT.dateStyle[2] = "dd/MM/y"; ptPT.dateStyle[3] = "dd/MM/yy";
    t["pt-PT"] = ptPT;

    DateLocale ru;
    ru.months = "января|февраля|марта|апреля|мая|июня|июля|августа|сентября|октября|ноября|декабря";
    ru.monthsStandalone = "январь|февраль|март|апрель|май|июнь|июль|август|сентябрь|октябрь|ноябрь|декабрь";
    ru.monthsShort = "янв.|февр.|мар.|апр.|мая|июн.|июл.|авг.|сент.|окт.|нояб.|дек.";
    ru.weekdays = "воскресенье|понедельник|вторник|среда|четверг|пятница|суббота";
    ru.weekdaysShort = "вс|пн|вт|ср|чт|пт|сб";
    ru.eras = "до н. э.|н. э.";
    ru.yMd = "dd.MM.y"; ru.yM = "MM.y"; ru.Md = "dd.MM";
    setTextual(ru, "d MMM y 'г'.", "LLL y 'г'.", "d MMM");
    ru.dateStyle[0] = "EEEE, d MMMM y 'г'."; ru.dateStyle[1] = "d MMMM y 'г'."; ru.dateStyle[2] = "d MMM y 'г'."; ru.dateStyle[3] = "dd.MM.y";
    ru.joinLong = "{D} в {T}";
    ru.decimal = ",";
    t["ru"] = ru;

    DateLocale ja;
    ja.months = "1月|2月|3月|4月|5月|6月|7月|8月|9月|10月|11月|12月";
    ja.monthsStandalone = ja.months;
    ja.monthsShort = ja.months;
    ja.weekdays = "日曜日|月曜日|火曜日|水曜日|木曜日|金曜日|土曜日";
    ja.weekdaysShort = "日|月|火|水|木|金|土";
    ja.am = "午前"; ja.pm = "午後";
    ja.eras = "紀元前|西暦";
    ja.yMd = "y/M/d"; ja.yM = "y/M"; ja.Md = "M/d";
    setTextual(ja, "y年MMMd日", "y年MMM", "MMMd日");
    ja.weekdayDate = "{D}({E})";
    ja.yearOnly = "y年"; ja.monthOnly = "M月"; ja.dayOnly = "d日";
    ja.dateStyle[0] = "y年M月d日EEEE"; ja.dateStyle[1] = "y年M月d日"; ja.dateStyle[2] = "y/MM/dd"; ja.dateStyle[3] = "y/MM/dd";
    ja.time12 = "aK:mm:ss"; ja.time24 = "H:mm:ss";
    ja.hour12Only = "aK時"; ja.hour24Only = "H時";
    ja.join = "{D} {T}"; ja.joinLong = "{D} {T}";
    t["ja"] = ja;

    DateLocale zh;
    zh.months = ja.months;
    zh.monthsStandalone = "一月|二月|三月|四月|五月|六月|七月|八月|九月|十月|十一月|十二月";
    zh.monthsShort = ja.months;
    zh.weekdays = "星期日|星期一|星期二|星期三|星期四|星期五|星期六";
    zh.weekdaysShort = "周日|周一|周二|周三|周四|周五|周六";
    zh.am = "上午"; zh.pm = "下午";
    zh.eras = "公元前|公元";
    zh.yMd = "y/M/d"; zh.yM = "y年M月"; zh.Md = "M/d";
    setTextual(zh, "y年MMMd日", "y年MMM", "MMMd日");
    zh.weekdayDate = "{D}{E}";
    zh.yearOnly = "y年"; zh.monthOnly = "M月"; zh.dayOnly = "d日";
    zh.dateStyle[0] = "y年M月d日EEEE"; zh.dateStyle[1] = "y年M月d日"; zh.dateStyle[2] = "y年M月d日"; zh.dateStyle[3] = "y/M/d";
    zh.time12 = "ah:mm:ss"; zh.time24 = "HH:mm:ss";
    zh.hour12Only = "ah时"; zh.hour24Only = "H时";
    zh.zoneFirst = true;
    zh.join = "{D} {T}"; zh.joinLong = "{D} {T}";
    t["zh"] = zh;

    DateLocale ar;
    const std::string rlm = "\xE2\x80\x8F";   // U+200F
    ar.months = "يناير|فبراير|مارس|أبريل|مايو|يونيو|يوليو|أغسطس|سبتمبر|أكتوبر|نوفمبر|ديسمبر";
    ar.monthsStandalone = ar.months;
    ar.monthsShort = ar.months;
    ar.weekdays = "الأحد|الاثنين|الثلاثاء|الأربعاء|الخميس|الجمعة|السبت";
    ar.weekdaysShort = ar.weekdays;
    ar.am = "ص"; ar.pm = "م";
    ar.eras = "ق.م|م";
    ar.yMd = "d" + rlm + "/M" + rlm + "/y"; ar.yM = "M" + rlm + "/y"; ar.Md = "d/" + rlm + "M";
    setTextual(ar, "d MMM y", "MMM y", "d MMM");
    ar.weekdayDate = "{E}، {D}";
    ar.dateStyle[0] = "EEEE، d MMMM y"; ar.dateStyle[1] = "d MMMM y";
    ar.dateStyle[2] = "dd" + rlm + "/MM" + rlm + "/y"; ar.dateStyle[3] = ar.yMd;
    ar.twelveHour = true;
    ar.join = "{D}، {T}"; ar.joinLong = "{D}، {T}";
    t["ar"] = ar;
    ar.numberingSystem = "arab";
    t["ar-EG"] = ar;
    t["ar-SA"] = ar;
    return t;
}

const DateLocale& dateLocale(const std::string& locale) {
    static const std::map<std::string, DateLocale> table = buildDateLocales();
    auto it = table.find(locale);
    if (it == table.end()) it = table.find(locale.substr(0, locale.find('-')));
    if (it == table.end()) it = table.find("en");
    return it->second;
}

// ---- patterns ----------------------------------------------------------------------------------

bool isPatternLetter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

// Calls field(letter, count) for each run of pattern letters and literal(text) for the rest
template <typename Field, typename Literal>
void walkPattern(const std::string& pattern, Field field, Literal literal) {
    size_t i = 0;
    const size_t n = pattern.size();
    while (i < n) {
        const char c = pattern[i];
        if (c == '\'') {
            // Quoted text; '' is one quote
            if (i + 1 < n && pattern[i + 1] == '\'') { literal(std::string("'")); i += 2; continue; }
            const size_t end = pattern.find('\'', i + 1);
            literal(pattern.substr(i + 1, end == std::string::npos ? std::string::npos : end - i - 1));
            i = end == std::string::npos ? n : end + 1;
        } else if (isPatternLetter(c)) {
            size_t j = i;
            while (j < n && pattern[j] == c) ++j;
            field(c, static_cast<int>(j - i));
            i = j;
        } else {
            size_t j = i;
            while (j < n && pattern[j] != '\'' && !isPatternLetter(pattern[j])) ++j;
            literal(pattern.substr(i, j - i));
            i = j;
        }
    }
}

// The pattern with every run of a letter in `letters` written `width` times (as `letter` when it is not 0)
std::string setWidth(const std::string& pattern, const char* letters, int width, char letter = 0) {
    std::string out;
    walkPattern(pattern,
        [&](char c, int count) {
            if (std::strchr(letters, c)) out.append(static_cast<size_t>(width > 0 ? width : count), letter ? letter : c);
            else out.append(static_cast<size_t>(count), c);
        },
        [&](const std::string& text) {
            // Text with letters or quotes has to stay quoted
            const bool quote = std::any_of(text.begin(), text.end(), [](char c) { return isPatternLetter(c) || c == '\''; });
            if (!quote) { out += text; return; }
            out += '\'';
            for (char c : text) { out += c; if (c == '\'') out += '\''; }
            out += '\'';
        });
    return out;
}

std::string replaceAll(std::string text, const std::string& what, const std::string& with) {
    size_t at = 0;
    while ((at = text.find(what, at)) != std::string::npos) {
        text.replace(at, what.size(), with);
        at += with.size();
    }
    return text;
}

std::string joinDateTime(const std::string& tmpl, const std::string& date, const std::string& time) {
    return replaceAll(replaceAll(tmpl, "{D}", date), "{T}", time);
}

std::string withZone(const DateLocale& locale, const std::string& time, const std::string& zone) {
    return locale.zoneFirst ? zone + " " + time : time + " " + zone;
}

std::string firstCharacter(const std::string& text) {
    if (text.empty()) return text;
    const unsigned char c = static_cast<unsigned char>(text[0]);
    const size_t length = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : 4;
    return text.substr(0, length);
}

std::string listItem(const std::string& list, int index) {
    const std::vector<std::string> items = splitList(list.c_str());
    return index >= 0 && static_cast<size_t>(index) < items.size() ? items[static_cast<size_t>(index)] : "";
}

std::string padded(long long value, int width) {
    std::string s = std::to_string(value);
    if (s.size() < static_cast<size_t>(width)) s.insert(0, static_cast<size_t>(width) - s.size(), '0');
    return s;
}

// "GMT+5:30" (short) or "GMT+05:30" (long); just "GMT" at offset zero
std::string offsetName(const DateLocale& locale, int seconds, bool longForm, const std::string& numberingSystem) {
    if (seconds == 0) return locale.gmt;
    const int magnitude = std::abs(seconds);
    const int hours = magnitude / 3600, minutes = magnitude % 3600 / 60;
    std::string text = longForm ? padded(hours, 2) : std::to_string(hours);
    if (longForm || minutes != 0) text += ":" + padded(minutes, 2);
    return locale.gmt + (seconds < 0 ? "-" : "+") + localizeDigits(text, numberingSystem);
}

struct ZoneName {
    const char* language;   // "" for any
    const char* zonePrefix; // the zone identifier starts with this
    const char* abbreviation;   // as the tz database writes it; "" for any
    const char* name;
};

// Long names of the zones pages meet most; any other zone is written as its offset
const ZoneName kZoneNames[] = {
    {"en", "UTC", "", "Coordinated Universal Time"},
    {"en", "Asia/Kolkata", "", "India Standard Time"}, {"en", "Asia/Calcutta", "", "India Standard Time"},
    {"en", "America/", "EST", "Eastern Standard Time"}, {"en", "America/", "EDT", "Eastern Daylight Time"},
    {"en", "America/", "CST", "Central Standard Time"}, {"en", "America/", "CDT", "Central Daylight Time"},
    {"en", "America/", "MST", "Mountain Standard Time"}, {"en", "America/", "MDT", "Mountain Daylight Time"},
    {"en", "America/", "PST", "Pacific Standard Time"}, {"en", "America/", "PDT", "Pacific Daylight Time"},
    {"en", "America/", "AKST", "Alaska Standard Time"}, {"en", "America/", "AKDT", "Alaska Daylight Time"},
    {"en", "Pacific/Honolulu", "HST", "Hawaii-Aleutian Standard Time"},
    {"en", "Europe/London", "GMT", "Greenwich Mean Time"}, {"en", "Europe/London", "BST", "British Summer Time"},
    {"en", "Europe/", "CET", "Central European Standard Time"}, {"en", "Europe/", "CEST", "Central European Summer Time"},
    {"en", "Europe/", "EET", "Eastern European Standard Time"}, {"en", "Europe/", "EEST", "Eastern European Summer Time"},
    {"en", "Europe/", "WET", "Western European Standard Time"}, {"en", "Europe/", "WEST", "Western European Summer Time"},
    {"en", "Asia/Tokyo", "", "Japan Standard Time"}, {"en", "Asia/Shanghai", "", "China Standard Time"},
    {"hi", "UTC", "", "समन्वित वैश्विक समय"},
    {"hi", "Asia/Kolkata", "", "भारतीय मानक समय"}, {"hi", "Asia/Calcutta", "", "भारतीय मानक समय"},
    {"de", "UTC", "", "Koordinierte Weltzeit"},
    {"de", "Europe/", "CET", "Mitteleuropäische Normalzeit"}, {"de", "Europe/", "CEST", "Mitteleuropäische Sommerzeit"},
    {"fr", "UTC", "", "temps universel coordonné"},
    {"fr", "Europe/", "CET", "heure normale d’Europe centrale"}, {"fr", "Europe/", "CEST", "heure d’été d’Europe centrale"},
};

bool startsWith(const std::string& text, const char* prefix) { return text.compare(0, std::strlen(prefix), prefix) == 0; }

bool isAlphabetic(const std::string& text) {
    return !text.empty() && std::all_of(text.begin(), text.end(), [](char c) { return c >= 'A' && c <= 'Z'; });
}

std::string zoneName(const DateTimeOptions& o, const DateLocale& locale, const ZoneOffset& offset, char letter, int count) {
    const std::string language = o.locale.substr(0, o.locale.find('-'));
    const std::string& zone = o.timeZone;
    if (letter == 'O' || letter == 'v') return offsetName(locale, offset.seconds, count >= 4, o.numberingSystem);
    if (count >= 4) {
        for (const ZoneName& row : kZoneNames) {
            if (language == row.language && startsWith(zone, row.zonePrefix) &&
                (*row.abbreviation == '\0' || offset.abbreviation == row.abbreviation)) {
                return row.name;
            }
        }
        return offsetName(locale, offset.seconds, true, o.numberingSystem);
    }
    if (zone == "UTC") return "UTC";
    // The abbreviations a region uses for its own zones
    if (language == "en" && isAlphabetic(offset.abbreviation)) {
        const bool american = o.locale == "en" || o.locale == "en-US" || o.locale == "en-CA";
        if (american && (startsWith(zone, "America/") || zone == "Pacific/Honolulu")) return offset.abbreviation;
        if (o.locale == "en-IN" && (zone == "Asia/Kolkata" || zone == "Asia/Calcutta")) return offset.abbreviation;
        if (o.locale == "en-GB" && zone == "Europe/London") return offset.abbreviation;
        if (o.locale == "en-AU" && startsWith(zone, "Australia/")) return offset.abbreviation;
    }
    return offsetName(locale, offset.seconds, false, o.numberingSystem);
}

struct Fields {
    long long year = 1970;
    int month = 1, day = 1, weekday = 4;
    int hour = 0, minute = 0, second = 0, millisecond = 0;
};

Fields fieldsAt(double epochMs, int offsetSeconds) {
    Fields f;
    const double local = std::floor(epochMs) + static_cast<double>(offsetSeconds) * 1000.0;
    const double dayNumber = std::floor(local / 86400000.0);
    const long long days = static_cast<long long>(dayNumber);
    long long ms = static_cast<long long>(local - dayNumber * 86400000.0);
    civilFromDays(days, f.year, f.month, f.day);
    f.weekday = weekdayOfDays(days);
    f.hour = static_cast<int>(ms / 3600000);
    ms %= 3600000;
    f.minute = static_cast<int>(ms / 60000);
    ms %= 60000;
    f.second = static_cast<int>(ms / 1000);
    f.millisecond = static_cast<int>(ms % 1000);
    return f;
}

void addPart(std::vector<Part>& out, const char* type, const std::string& value) {
    if (value.empty()) return;
    if (!out.empty() && out.back().first == "literal" && std::strcmp(type, "literal") == 0) {
        out.back().second += value;
        return;
    }
    out.emplace_back(type, value);
}

} // namespace

std::string defaultDateNumberingSystem(const std::string& dataLocale) { return dateLocale(dataLocale).numberingSystem; }

DateTimeFormatter makeDateTimeFormatter(const DateTimeOptions& o) {
    DateTimeFormatter formatter;
    formatter.requested = o;
    const DateLocale& locale = dateLocale(o.locale);

    // The clock: hour12 wins over hourCycle, which wins over the locale's habit
    std::string cycle = o.hourCycle;
    bool twelve = locale.twelveHour;
    if (o.hour12 == 1) { cycle.clear(); twelve = true; }
    else if (o.hour12 == 0) { cycle = "h23"; twelve = false; }
    else if (!cycle.empty()) twelve = cycle == "h11" || cycle == "h12";
    std::string timeBase = twelve ? locale.time12 : locale.time24;
    std::string hourOnly = twelve ? locale.hour12Only : locale.hour24Only;
    if (!cycle.empty()) {
        const char letter = cycle == "h11" ? 'K' : cycle == "h12" ? 'h' : cycle == "h23" ? 'H' : 'k';
        timeBase = setWidth(timeBase, "hHKk", 0, letter);
        hourOnly = setWidth(hourOnly, "hHKk", 0, letter);
    }

    std::string date, time;
    const bool styled = !o.dateStyle.empty() || !o.timeStyle.empty();
    if (styled) {
        if (!o.dateStyle.empty()) {
            const int index = o.dateStyle == "full" ? 0 : o.dateStyle == "long" ? 1 : o.dateStyle == "medium" ? 2 : 3;
            date = locale.dateStyle[index];
        }
        if (!o.timeStyle.empty()) {
            time = timeBase;
            if (o.timeStyle == "short") time = replaceAll(time, ":ss", "");
            else if (o.timeStyle == "long") time = withZone(locale, time, "z");
            else if (o.timeStyle == "full") time = withZone(locale, time, "zzzz");
        }
    } else {
        const bool y = !o.year.empty(), m = !o.month.empty(), d = !o.day.empty();
        const bool textual = o.month == "short" || o.month == "long" || o.month == "narrow";
        if (m && textual) {
            const bool full = o.month == "long";
            if (y && d) date = full ? locale.yMMMMd : locale.yMMMd;
            else if (y) date = full ? locale.yMMMM : locale.yMMM;
            else if (d) date = full ? locale.MMMMd : locale.MMMd;
            else date = "LLLL";
            date = setWidth(date, "ML", o.month == "short" ? 3 : full ? 4 : 5);
        } else if (m) {
            date = y && d ? locale.yMd : y ? locale.yM : d ? locale.Md : locale.monthOnly;
            if (o.month == "2-digit") date = setWidth(date, "ML", 2);
        } else if (y && d) {
            date = locale.yearOnly + " " + locale.dayOnly;
        } else if (y) {
            date = locale.yearOnly;
        } else if (d) {
            date = locale.dayOnly;
        }
        if (y) date = setWidth(date, "y", o.year == "2-digit" ? 2 : 1);
        if (d && o.day == "2-digit") date = setWidth(date, "d", 2);
        if (!o.weekday.empty()) {
            const std::string token = o.weekday == "long" ? "EEEE" : o.weekday == "narrow" ? "EEEEE" : "EEE";
            date = date.empty() ? token : replaceAll(replaceAll(locale.weekdayDate, "{E}", token), "{D}", date);
        }
        if (!o.era.empty()) {
            const std::string token = o.era == "long" ? "GGGG" : o.era == "narrow" ? "GGGGG" : "G";
            date = date.empty() ? token : date + " " + token;
        }

        const bool hasMinute = !o.minute.empty(), hasSecond = !o.second.empty();
        if (!o.hour.empty()) {
            time = hasSecond ? timeBase : hasMinute ? replaceAll(timeBase, ":ss", "") : hourOnly;
            if (o.hour == "2-digit") time = setWidth(time, "hHKk", 2);
            else if (twelve) time = setWidth(time, "hHKk", 1);
        } else if (hasMinute && hasSecond) {
            time = "mm:ss";
        } else if (hasMinute) {
            time = o.minute == "2-digit" ? "mm" : "m";
        } else if (hasSecond) {
            time = o.second == "2-digit" ? "ss" : "s";
        }
        if (o.fractionalSecondDigits > 0) {
            const std::string fraction(static_cast<size_t>(o.fractionalSecondDigits), 'S');
            const size_t seconds = time.rfind('s');
            if (seconds == std::string::npos) time += fraction;
            else time.insert(seconds + 1, locale.decimal + fraction);
        }
        if (!o.timeZoneName.empty()) {
            const std::string token = o.timeZoneName == "long" ? "zzzz" : o.timeZoneName == "shortOffset" ? "O"
                                    : o.timeZoneName == "longOffset" ? "OOOO" : o.timeZoneName == "shortGeneric" ? "v"
                                    : o.timeZoneName == "longGeneric" ? "vvvv" : "z";
            time = time.empty() ? token : withZone(locale, time, token);
        }
    }
    const bool longJoin = o.dateStyle == "full" || o.dateStyle == "long";
    formatter.pattern = date.empty() ? time : time.empty() ? date
                      : joinDateTime(longJoin ? locale.joinLong : locale.join, date, time);

    // What the pattern writes
    DateTimeOptions& r = formatter.resolved;
    r = DateTimeOptions();
    r.locale = o.locale;
    r.numberingSystem = o.numberingSystem;
    r.timeZone = o.timeZone;
    walkPattern(formatter.pattern,
        [&](char c, int count) {
            const char* numeric = count == 2 ? "2-digit" : "numeric";
            switch (c) {
                case 'G': r.era = count == 4 ? "long" : count == 5 ? "narrow" : "short"; break;
                case 'y': r.year = numeric; break;
                case 'M': case 'L':
                    r.month = count <= 2 ? numeric : count == 3 ? "short" : count == 4 ? "long" : "narrow";
                    break;
                case 'd': r.day = numeric; break;
                case 'E': r.weekday = count == 4 ? "long" : count == 5 ? "narrow" : "short"; break;
                case 'h': r.hour = numeric; r.hourCycle = "h12"; break;
                case 'K': r.hour = numeric; r.hourCycle = "h11"; break;
                case 'H': r.hour = numeric; r.hourCycle = "h23"; break;
                case 'k': r.hour = numeric; r.hourCycle = "h24"; break;
                case 'm': r.minute = numeric; break;
                case 's': r.second = numeric; break;
                case 'S': r.fractionalSecondDigits = count; break;
                case 'z': r.timeZoneName = count == 4 ? "long" : "short"; break;
                case 'O': r.timeZoneName = count == 4 ? "longOffset" : "shortOffset"; break;
                case 'v': r.timeZoneName = count == 4 ? "longGeneric" : "shortGeneric"; break;
                default: break;
            }
        },
        [](const std::string&) {});
    if (styled) {
        // With styles the components are not reported, only the clock
        const std::string cycleUsed = r.hourCycle;
        const std::string zone = r.timeZone;
        r = DateTimeOptions();
        r.locale = o.locale;
        r.numberingSystem = o.numberingSystem;
        r.timeZone = zone;
        r.hourCycle = cycleUsed;
        r.dateStyle = o.dateStyle;
        r.timeStyle = o.timeStyle;
    }
    return formatter;
}

std::vector<Part> formatDateTimeToParts(const DateTimeFormatter& formatter, double epochMs) {
    const DateTimeOptions& o = formatter.requested;
    const DateLocale& locale = dateLocale(o.locale);
    const ZoneOffset offset = zoneOffsetAt(o.timeZone, epochMs);
    const Fields f = fieldsAt(epochMs, offset.seconds);
    const std::string& nu = o.numberingSystem;
    auto number = [&nu](long long value, int width) { return localizeDigits(padded(value, width), nu); };

    std::vector<Part> out;
    walkPattern(formatter.pattern,
        [&](char c, int count) {
            switch (c) {
                case 'G': addPart(out, "era", listItem(locale.eras, f.year > 0 ? 1 : 0)); break;
                case 'y': {
                    const long long year = f.year > 0 ? f.year : 1 - f.year;
                    addPart(out, "year", count == 2 ? number(year % 100, 2) : number(year, 1));
                    break;
                }
                case 'M': case 'L': {
                    std::string text;
                    if (count <= 2) text = number(f.month, count);
                    else if (count == 3) text = listItem(locale.monthsShort, f.month - 1);
                    else if (count == 4) text = listItem(c == 'L' ? locale.monthsStandalone : locale.months, f.month - 1);
                    else text = firstCharacter(listItem(locale.monthsStandalone, f.month - 1));
                    addPart(out, "month", text);
                    break;
                }
                case 'd': addPart(out, "day", number(f.day, count)); break;
                case 'E': {
                    std::string text = listItem(count == 4 ? locale.weekdays : locale.weekdaysShort, f.weekday);
                    if (count == 5) text = firstCharacter(listItem(locale.weekdays, f.weekday));
                    addPart(out, "weekday", text);
                    break;
                }
                case 'a': addPart(out, "dayPeriod", f.hour < 12 ? locale.am : locale.pm); break;
                case 'h': addPart(out, "hour", number(f.hour % 12 == 0 ? 12 : f.hour % 12, count)); break;
                case 'K': addPart(out, "hour", number(f.hour % 12, count)); break;
                case 'H': addPart(out, "hour", number(f.hour, count)); break;
                case 'k': addPart(out, "hour", number(f.hour == 0 ? 24 : f.hour, count)); break;
                case 'm': addPart(out, "minute", number(f.minute, count)); break;
                case 's': addPart(out, "second", number(f.second, count)); break;
                case 'S': addPart(out, "fractionalSecond", localizeDigits(padded(f.millisecond, 3).substr(0, static_cast<size_t>(std::min(count, 3))), nu)); break;
                case 'z': case 'O': case 'v': addPart(out, "timeZoneName", zoneName(o, locale, offset, c, count)); break;
                default: addPart(out, "literal", std::string(static_cast<size_t>(count), c)); break;
            }
        },
        [&](const std::string& text) { addPart(out, "literal", text); });
    return out;
}

std::vector<RangePart> formatDateTimeRangeToParts(const DateTimeFormatter& formatter, double startMs, double endMs) {
    const std::vector<Part> a = formatDateTimeToParts(formatter, startMs);
    const std::vector<Part> b = formatDateTimeToParts(formatter, endMs);
    std::vector<RangePart> out;
    if (a == b) {
        for (const Part& p : a) out.push_back({p.first, p.second, "shared"});
        return out;
    }
    for (const Part& p : a) out.push_back({p.first, p.second, "startRange"});
    out.push_back({"literal", " \xE2\x80\x93 ", "shared"});
    for (const Part& p : b) out.push_back({p.first, p.second, "endRange"});
    return out;
}

} // namespace Zepra::IntlCore
