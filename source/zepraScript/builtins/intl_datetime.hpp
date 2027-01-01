// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

/**
 * @file intl_datetime.hpp
 * @brief Date and time formatting for Intl.DateTimeFormat (ECMA-402 section 11)
 *
 * Gregorian calendar only. Time zones come from the platform's tz database
 * (/usr/share/zoneinfo; on Windows zoneinfo/ beside the program), read when a
 * zone is first used; where there is none,
 * only UTC and fixed offsets ("+05:30") are known.
 */

#include "builtins/intl.hpp"
#include "builtins/intl_number.hpp"

namespace Zepra::IntlCore {

// ---- time zones --------------------------------------------------------------------

struct ZoneOffset {
    int seconds = 0;              // east of UTC
    bool daylight = false;
    std::string abbreviation;     // "IST", "EDT", "+0530"; "" for a fixed offset
};

/// The identifier in the case the tz database writes it ("asia/kolkata" →
/// "Asia/Kolkata", "utc" → "UTC", "+0530" → "+05:30"); false for an unknown zone
bool canonicalTimeZone(const std::string& name, std::string& canonical);
/// The offset of a canonical zone at an instant (milliseconds since the epoch)
ZoneOffset zoneOffsetAt(const std::string& zone, double epochMs);
/// The zone of the host (TZ, else /etc/localtime or Windows' setting), "UTC" when it cannot be told
std::string hostTimeZone();
/// The zone identifiers of the tz database, sorted; just "UTC" without one
std::vector<std::string> timeZoneNames();
/// Reads the whole tz database and the host's zone now. Afterwards the zones
/// it has need no file again: for a process that may not open any.
void preloadTimeZones();

// ---- formatting ----------------------------------------------------------------------

/// What a script asked for; "" is "not given"
struct DateTimeOptions {
    std::string locale = "en-US";        // an available DateTimeFormat locale
    std::string numberingSystem = "latn";
    std::string timeZone = "UTC";        // canonical
    std::string hourCycle;               // h11, h12, h23, h24
    int hour12 = -1;                     // 1 or 0 when the hour12 option was given
    std::string weekday, era, year, month, day, hour, minute, second, timeZoneName;
    int fractionalSecondDigits = 0;      // 1..3
    std::string dateStyle, timeStyle;
};

struct DateTimeFormatter {
    DateTimeOptions requested;
    std::string pattern;        // CLDR date pattern letters
    // What the pattern really writes, as resolvedOptions reports it
    DateTimeOptions resolved;
};

DateTimeFormatter makeDateTimeFormatter(const DateTimeOptions& options);
std::vector<Part> formatDateTimeToParts(const DateTimeFormatter& formatter, double epochMs);
std::vector<RangePart> formatDateTimeRangeToParts(const DateTimeFormatter& formatter, double startMs, double endMs);

/// The numbering system a locale writes dates in by default
std::string defaultDateNumberingSystem(const std::string& dataLocale);

} // namespace Zepra::IntlCore
