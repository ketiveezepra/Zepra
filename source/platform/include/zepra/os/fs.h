// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// Files and folders, without std::filesystem (NeolyxOS has no <filesystem>).
// Paths use '/' on every system. Every call returns false (or -1) on failure
// and never throws.

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace zepra::os {

struct DirEntry {
    std::string name;   // no folder part
    bool isDir = false;
    int64_t size = 0;   // -1 when unknown
};

bool exists(std::string_view path);
bool isDir(std::string_view path);
/// Creates the folder and every missing parent; true when it exists afterwards
bool createDirectories(std::string_view path);
/// Removes a file or an empty folder
bool remove(std::string_view path);
bool rename(std::string_view from, std::string_view to);
/// -1 when the file does not exist
int64_t fileSize(std::string_view path);
/// Calls fn for each entry except "." and ".."
bool listDir(std::string_view path, const std::function<void(const DirEntry&)>& fn);
bool readFile(std::string_view path, std::string& out);
/// Writes to path + ".tmp", flushes it to disk, then renames it over path: a
/// crash leaves the old file or the new one. The file is readable by the
/// user only where the system has file modes.
bool writeFileAtomic(std::string_view path, std::string_view data);
/// Where the symbolic link at path points, as it is stored. False when path
/// is not a link or the system has no links (NeolyxOS).
bool readLink(std::string_view path, std::string& target);
/// The running program's file, with symbolic links resolved (/usr/bin/zepra-browser,
/// an app bundle). "" when the system does not say (NeolyxOS).
std::string executablePath();

/// "a/b" + "c" -> "a/b/c"
std::string joinPath(std::string_view a, std::string_view b);

} // namespace zepra::os
