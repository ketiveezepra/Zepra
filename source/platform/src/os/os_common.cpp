// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// The parts of zepra::os that are the same on every system.

#include "zepra/os/fs.h"
#include "zepra/os/net.h"
#include "zepra/os/paths.h"

#include <cstring>
#include <string_view>

// ZEPRA_OS_GENERIC_FILES: the file calls of fs.h through the C++ library, and
// the sockets of net.h from net_sockets.inc (end of this file), for
// the systems that have no os_*.cpp in the build yet (Windows, macOS; see
// source/zepraScript/CMakeLists.txt). Linux uses os_posix.cpp and NeolyxOS
// os_neolyx.cpp, and neither defines it.
#if defined(ZEPRA_OS_GENERIC_FILES)
#include <cstdio>
#include <filesystem>
#include <system_error>
#if defined(_WIN32)
#include <winsock2.h>   // before windows.h, which has an older one
#include <windows.h>
#include <io.h>
#else
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#endif

namespace zepra::os {

namespace {
std::string g_overrides[4];
std::string g_userName;
}

namespace detail {
const std::string* overrideFor(PathKind kind) {
    const std::string& v = g_overrides[static_cast<int>(kind)];
    return v.empty() ? nullptr : &v;
}
const std::string& userName() { return g_userName; }
} // namespace detail

void setOverride(PathKind kind, std::string value) {
    g_overrides[static_cast<int>(kind)] = std::move(value);
}

void setUserName(std::string name) {
    // A path component, never a path: no '/', no "..", nothing empty
    if (name.find('/') != std::string::npos || name == "." || name == "..") name.clear();
    g_userName = std::move(name);
}

int applyPathArguments(int argc, const char* const* argv) {
    struct Opt { const char* prefix; PathKind kind; };
    static const Opt opts[] = {
        {"--profile=", PathKind::Profile},
        {"--cache=", PathKind::Cache},
        {"--downloads=", PathKind::Downloads},
        {"--font-dir=", PathKind::FontDir},
    };
    int used = 0;
    for (int i = 1; i < argc && argv[i]; i++) {
        std::string_view arg(argv[i]);
        bool matched = false;
        for (const auto& o : opts) {
            size_t n = std::strlen(o.prefix);
            if (arg.size() > n && arg.substr(0, n) == o.prefix) {
                setOverride(o.kind, std::string(arg.substr(n)));
                matched = true;
                break;
            }
        }
        if (!matched && arg.size() > 7 && arg.substr(0, 7) == "--user=") {
            setUserName(std::string(arg.substr(7)));
            matched = true;
        }
        if (matched) used++;
    }
    return used;
}

std::string joinPath(std::string_view a, std::string_view b) {
    if (a.empty()) return std::string(b);
    if (b.empty()) return std::string(a);
    std::string out(a);
    if (out.back() != '/') out += '/';
    while (!b.empty() && b.front() == '/') b.remove_prefix(1);
    out += b;
    return out;
}

#if defined(ZEPRA_OS_GENERIC_FILES)

namespace {

std::filesystem::path fsPath(std::string_view p) { return std::filesystem::path(std::string(p)); }

// fs.h promises that no call throws: a path the system cannot convert, or an
// allocation that fails, is a plain failure
template <typename Fn, typename T>
T guarded(T onFailure, Fn&& fn) noexcept {
    try {
        return fn();
    } catch (...) {
        return onFailure;
    }
}

// The temporary file of writeFileAtomic, for the user only where modes exist
std::FILE* openForWrite(const std::string& path) {
#if defined(_WIN32)
    return std::fopen(path.c_str(), "wb");
#else
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return nullptr;
    ::fchmod(fd, 0600);
    std::FILE* file = ::fdopen(fd, "wb");
    if (!file) ::close(fd);
    return file;
#endif
}

bool flushToDisk(std::FILE* file) {
    if (std::fflush(file) != 0) return false;
#if defined(_WIN32)
    return _commit(_fileno(file)) == 0;
#else
    return ::fsync(fileno(file)) == 0;
#endif
}

} // namespace

bool exists(std::string_view path) {
    return guarded(false, [&] {
        std::error_code ec;
        return std::filesystem::exists(fsPath(path), ec);
    });
}

bool isDir(std::string_view path) {
    return guarded(false, [&] {
        std::error_code ec;
        return std::filesystem::is_directory(fsPath(path), ec);
    });
}

bool createDirectories(std::string_view path) {
    if (path.empty()) return false;
    return guarded(false, [&] {
        std::error_code ec;
        const std::filesystem::path dir = fsPath(path);
        if (std::filesystem::create_directories(dir, ec)) {
            std::filesystem::permissions(dir, std::filesystem::perms::owner_all,
                                         std::filesystem::perm_options::replace, ec);
        }
        ec.clear();
        return std::filesystem::is_directory(dir, ec);
    });
}

bool remove(std::string_view path) {
    return guarded(false, [&] {
        std::error_code ec;
        return std::filesystem::remove(fsPath(path), ec);
    });
}

bool rename(std::string_view from, std::string_view to) {
    return guarded(false, [&] {
        std::error_code ec;
        std::filesystem::rename(fsPath(from), fsPath(to), ec);
        return !ec;
    });
}

int64_t fileSize(std::string_view path) {
    return guarded(static_cast<int64_t>(-1), [&] {
        std::error_code ec;
        const auto size = std::filesystem::file_size(fsPath(path), ec);
        return ec ? static_cast<int64_t>(-1) : static_cast<int64_t>(size);
    });
}

bool listDir(std::string_view path, const std::function<void(const DirEntry&)>& fn) {
    return guarded(false, [&] {
        std::error_code ec;
        std::filesystem::directory_iterator it(fsPath(path), ec);
        if (ec) return false;
        for (const std::filesystem::directory_iterator end; it != end; it.increment(ec)) {
            if (ec) break;
            DirEntry entry;
            entry.name = it->path().filename().string();
            std::error_code statEc;
            entry.isDir = it->is_directory(statEc);
            if (statEc) {
                entry.size = -1;
            } else if (!entry.isDir) {
                const auto size = it->file_size(statEc);
                entry.size = statEc ? -1 : static_cast<int64_t>(size);
            }
            fn(entry);
        }
        return true;
    });
}

bool readFile(std::string_view path, std::string& out) {
    out.clear();
    return guarded(false, [&] {
        std::FILE* file = std::fopen(std::string(path).c_str(), "rb");
        if (!file) return false;
        char buf[16384];
        size_t n = 0;
        while ((n = std::fread(buf, 1, sizeof(buf), file)) > 0) out.append(buf, n);
        const bool ok = std::ferror(file) == 0;
        std::fclose(file);
        return ok;
    });
}

bool writeFileAtomic(std::string_view path, std::string_view data) {
    return guarded(false, [&] {
        const std::string target(path);
        const std::string tmp = target + ".tmp";
        std::FILE* file = openForWrite(tmp);
        if (!file) return false;
        bool ok = data.empty() || std::fwrite(data.data(), 1, data.size(), file) == data.size();
        ok = ok && flushToDisk(file);
        ok = (std::fclose(file) == 0) && ok;
        std::error_code ec;
        if (ok) {
            std::filesystem::rename(fsPath(tmp), fsPath(target), ec);
            if (ec) {
                // A system that will not rename over an existing file
                std::filesystem::remove(fsPath(target), ec);
                std::filesystem::rename(fsPath(tmp), fsPath(target), ec);
            }
            ok = !ec;
        }
        if (!ok) std::filesystem::remove(fsPath(tmp), ec);
        return ok;
    });
}

bool readLink(std::string_view path, std::string& target) {
    target.clear();
    return guarded(false, [&] {
        std::error_code ec;
        const std::filesystem::path to = std::filesystem::read_symlink(fsPath(path), ec);
        if (ec) return false;
        target = to.string();
        return !target.empty();
    });
}

std::string executablePath() {
    return guarded(std::string(), [] {
#if defined(_WIN32)
        // A path that does not fit fills the buffer: ask again with a larger one
        for (std::wstring path(260, L'\0'); path.size() <= 65536; path.resize(path.size() * 2)) {
            const DWORD length = ::GetModuleFileNameW(nullptr, &path[0], static_cast<DWORD>(path.size()));
            if (length == 0) break;
            if (length < path.size()) {
                path.resize(length);
                return std::filesystem::path(path).generic_string();
            }
        }
#elif defined(__APPLE__)
        uint32_t size = 0;
        _NSGetExecutablePath(nullptr, &size);   // asks for the size
        std::string path(size, '\0');
        if (size > 0 && _NSGetExecutablePath(&path[0], &size) == 0) {
            path.resize(std::strlen(path.c_str()));
            std::error_code ec;
            const std::filesystem::path resolved = std::filesystem::weakly_canonical(path, ec);
            return ec ? path : resolved.string();
        }
#endif
        return std::string();
    });
}

#endif // ZEPRA_OS_GENERIC_FILES

bool parseIpv4(const std::string& text, Ipv4& out) {
    int part = 0;
    int value = -1;
    for (size_t i = 0; i <= text.size(); i++) {
        char c = i < text.size() ? text[i] : '.';
        if (c >= '0' && c <= '9') {
            if (value > 0 && value * 10 + (c - '0') > 255) return false;
            if (value == 0) return false;  // no leading zeros (octal ambiguity)
            value = (value < 0 ? 0 : value * 10) + (c - '0');
        } else if (c == '.') {
            if (value < 0 || part > 3) return false;
            out.b[part++] = static_cast<uint8_t>(value);
            value = -1;
        } else {
            return false;
        }
    }
    return part == 4;
}

} // namespace zepra::os

// The same systems have no os_*.cpp for their sockets either: Winsock on
// Windows, BSD sockets on macOS.
#if defined(ZEPRA_OS_GENERIC_FILES)
namespace zepra::os {
// Nothing here reads the system's resolver settings yet; resolve() asks the
// system itself, and net.h allows an empty answer
std::vector<Ipv4> dnsServers() { return {}; }
} // namespace zepra::os

#include "net_sockets.inc"
#endif
