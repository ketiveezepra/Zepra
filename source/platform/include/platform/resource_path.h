// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
// Where the browser's own files (icons, start page, What's New) are.
//
// An installed browser has them next to its bin directory:
//   <prefix>/bin/zepra_browser
//   <prefix>/resources/
// The prefix is found at run time, because an AppImage is mounted at a new path
// on every start. A developer build has no resources folder there and uses the
// source tree's (ZEPRA_SOURCE_RESOURCES, set by CMake).

#pragma once

#include <filesystem>
#include <string>
#include <system_error>

#ifndef ZEPRA_SOURCE_RESOURCES
#  define ZEPRA_SOURCE_RESOURCES "resources"
#endif

namespace Zepra {
namespace Platform {

// <dir of exe>/../resources if it holds the icons, otherwise `fallback`
inline std::string resourceDirectoryFor(const std::filesystem::path& exe, const std::string& fallback) {
    std::error_code ec;
    if (!exe.empty()) {
        const std::filesystem::path installed = exe.parent_path().parent_path() / "resources";
        if (std::filesystem::is_directory(installed / "icons", ec)) return installed.string();
    }
    return fallback;
}

inline const std::string& resourceDirectory() {
    static const std::string dir = [] {
        std::filesystem::path exe;
#if defined(__linux__)
        std::error_code ec;
        exe = std::filesystem::read_symlink("/proc/self/exe", ec);   // follows /usr/bin/zepra-browser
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
