// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#include "crash_log.hpp"

#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#ifdef _WIN32
#include <io.h>
#include <sys/stat.h>
#else
#include <unistd.h>
#endif

namespace ZepraBrowser::CrashLog {

namespace {

// Fixed storage: the handler may not allocate
char g_path[4096] = {0};
int g_fd = -1;

constexpr const char* kNewIssue = "https://github.com/ketiveezepra/Zepra/issues/new";
constexpr size_t kMaxLogInUrl = 3000;   // GitHub refuses addresses over about 8 KB, encoded

std::string percentEncode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        const bool plain = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                           c == '-' || c == '_' || c == '.' || c == '~';
        if (plain) { out += static_cast<char>(c); continue; }
        out += '%';
        out += hex[c >> 4];
        out += hex[c & 15];
    }
    return out;
}

void writeAll(int fd, const char* text, size_t length) {
    while (length > 0) {
        const auto n = ::write(fd, text, static_cast<unsigned>(length));
        if (n <= 0) return;
        text += n;
        length -= static_cast<size_t>(n);
    }
}

} // namespace

void setPath(const std::string& path) {
    if (path.size() >= sizeof(g_path)) return;
    std::memcpy(g_path, path.c_str(), path.size() + 1);
}

void begin() {
    if (!g_path[0]) return;
#ifdef _WIN32
    g_fd = ::_open(g_path, _O_WRONLY | _O_CREAT | _O_TRUNC, _S_IREAD | _S_IWRITE);
#else
    g_fd = ::open(g_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
#endif
}

void write(const char* text, size_t length) {
    writeAll(2, text, length);
    if (g_fd >= 0) writeAll(g_fd, text, length);
}

void write(const char* text) { write(text, std::strlen(text)); }

int fd() { return g_fd; }

std::string readLast(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    if (in) out << in.rdbuf();
    return out.str();
}

std::string withoutPrivateData(const std::string& log) {
    std::istringstream in(log);
    std::string out, line;
    while (std::getline(in, line)) {
        if (line.rfind("[FATAL] Last URL:", 0) == 0) continue;
        out += line;
        out += '\n';
    }
    // The stack names the program's file, which can lie in the user's home folder
    const char* home = std::getenv("HOME");
    if (home && std::strlen(home) > 1) {
        for (size_t at = 0; (at = out.find(home, at)) != std::string::npos; ++at) out.replace(at, std::strlen(home), "~");
    }
    return out;
}

std::string systemName() {
#if defined(_WIN32)
    return "Windows";
#elif defined(__APPLE__)
    return "macOS";
#else
    std::ifstream in("/etc/os-release");
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("PRETTY_NAME=", 0) != 0) continue;
        std::string name = line.substr(12);
        if (name.size() >= 2 && name.front() == '"' && name.back() == '"') name = name.substr(1, name.size() - 2);
        return name;
    }
    return "Linux";
#endif
}

Report problemReport(const std::string& version, const std::string& system, const std::string& log) {
    const std::string safeLog = withoutPrivateData(log);
    Report report;
    std::string body = "**What happened?**\n\n\n**What did you do just before?**\n\n\n"
                       "**Which site?** (leave out if it is private)\n\n\n---\n"
                       "Zepra " + version + " on " + system + "\n";
    if (!safeLog.empty()) {
        if (safeLog.size() <= kMaxLogInUrl) {
            body += "\nLast crash:\n```\n" + safeLog + "```\n";
        } else {
            body += "\nLast crash: the log is on your clipboard, please paste it here.\n";
            report.clipboard = safeLog;
        }
    }
    report.url = std::string(kNewIssue) + "?title=" + percentEncode("Problem: ") + "&body=" + percentEncode(body);
    return report;
}

} // namespace ZepraBrowser::CrashLog
