// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
// The path of the running program: what the browser ships is found from it.

#pragma once

#include <filesystem>
#include <string>
#include <system_error>
#if defined(__APPLE__)
#  include <mach-o/dyld.h>
#  include <cstdint>
#elif defined(_WIN32)
// As windows.h declares it, without that header's macros in every file that includes this one
struct HINSTANCE__;
extern "C" __declspec(dllimport) unsigned long __stdcall GetModuleFileNameW(HINSTANCE__*, wchar_t*, unsigned long);
#endif

namespace Zepra {
namespace Platform {

/// Symlinks are resolved (/usr/bin/zepra-browser, an app bundle); "" when it cannot be told
inline std::filesystem::path executablePath() {
    std::filesystem::path exe;
#if defined(__linux__)
    std::error_code ec;
    exe = std::filesystem::read_symlink("/proc/self/exe", ec);
#elif defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);   // asks for the size
    std::string path(size, '\0');
    if (size > 0 && _NSGetExecutablePath(&path[0], &size) == 0) {
        path.resize(std::char_traits<char>::length(path.c_str()));
        std::error_code ec;
        exe = std::filesystem::weakly_canonical(path, ec);
        if (ec) exe = path;
    }
#elif defined(_WIN32)
    // A path that does not fit fills the buffer: ask again with a larger one
    for (std::wstring path(260, L'\0'); path.size() <= 32768; path.resize(path.size() * 2)) {
        const unsigned long length = GetModuleFileNameW(nullptr, &path[0], static_cast<unsigned long>(path.size()));
        if (length == 0) break;
        if (length < path.size()) {
            path.resize(length);
            exe = path;
            break;
        }
    }
#endif
    return exe;
}

} // namespace Platform
} // namespace Zepra
