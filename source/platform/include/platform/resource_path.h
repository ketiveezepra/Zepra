// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
// Where the browser's own files (icons, start page, What's New) are.
//
// An installed browser has them next to its bin directory:
//   <prefix>/bin/zepra_browser
//   <prefix>/resources/
// The prefix is found at run time, because an AppImage is mounted at a new path
// on every start. A developer build has no resources folder there and uses the
// source tree's (ZEPRA_SOURCE_RESOURCES, set by CMake). A portable copy may
// keep resources/ right beside the binary.

#pragma once

#include <filesystem>
#include <string>
#include <system_error>
#if defined(__APPLE__)
#  include <mach-o/dyld.h>
#  include <cstdint>
#endif

#ifndef ZEPRA_SOURCE_RESOURCES
#  define ZEPRA_SOURCE_RESOURCES "resources"
#endif

namespace Zepra {
namespace Platform {

// <dir of exe>/../resources if it holds the icons, else <dir of exe>/resources,
// otherwise `fallback`
inline std::string resourceDirectoryFor(const std::filesystem::path& exe, const std::string& fallback) {
    std::error_code ec;
    if (!exe.empty()) {
        const std::filesystem::path installed = exe.parent_path().parent_path() / "resources";
        if (std::filesystem::is_directory(installed / "icons", ec)) return installed.string();
        const std::filesystem::path beside = exe.parent_path() / "resources";
        if (std::filesystem::is_directory(beside / "icons", ec)) return beside.string();
    }
    return fallback;
}

inline const std::string& resourceDirectory() {
    static const std::string dir = [] {
        std::filesystem::path exe;
#if defined(__linux__)
        std::error_code ec;
        exe = std::filesystem::read_symlink("/proc/self/exe", ec);   // follows /usr/bin/zepra-browser
#elif defined(__APPLE__)
        uint32_t size = 0;
        _NSGetExecutablePath(nullptr, &size);   // asks for the size
        std::string path(size, '\0');
        if (size > 0 && _NSGetExecutablePath(&path[0], &size) == 0) {
            path.resize(std::char_traits<char>::length(path.c_str()));
            std::error_code ec;
            exe = std::filesystem::weakly_canonical(path, ec);   // symlinks into the app bundle resolved
            if (ec) exe = path;
        }
#endif
        return resourceDirectoryFor(exe, ZEPRA_SOURCE_RESOURCES);
    }();
    return dir;
}

} // namespace Platform
} // namespace Zepra

#ifndef RESOURCE_PATH
#  define RESOURCE_PATH ::Zepra::Platform::resourceDirectory()
#endif
