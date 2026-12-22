// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

#include <cstddef>
#include <string>

/// The crash log on disk, and the problem report a tester can open from it.
/// Nothing here sends anything: the report is a prefilled GitHub issue page that
/// opens in the system's browser, and the tester decides whether to submit it.
namespace ZepraBrowser::CrashLog {

/// Where the crash handler writes. Call once at start, before a crash can happen.
void setPath(const std::string& path);

/// Async-signal-safe, for the crash handler only: begin() replaces the file,
/// write() goes to it and to stderr.
void begin();
void write(const char* text, size_t length);
void write(const char* text);
/// The file's descriptor (-1 when there is none), for backtrace_symbols_fd
int fd();

/// The last crash's log, "" when there was none
std::string readLast(const std::string& path);

/// The log without what is private: the open page's address and the home folder's name
std::string withoutPrivateData(const std::string& log);

/// "Ubuntu 26.04 LTS", or the platform's name
std::string systemName();

struct Report {
    std::string url;          // the prefilled new-issue page
    std::string clipboard;    // the whole log when it did not fit in the URL, else ""
};
Report problemReport(const std::string& version, const std::string& system, const std::string& log);

} // namespace ZepraBrowser::CrashLog
