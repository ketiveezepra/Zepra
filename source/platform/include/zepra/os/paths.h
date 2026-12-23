// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// Where Zepra keeps its profile, cache and downloads, and where it looks for
// fonts. Command-line options (--profile=, --font-dir=) override the
// defaults through setOverride(); NeolyxOS has no environment variables, so
// its defaults are fixed paths.
//
// Defaults:
//   Linux    $XDG_CONFIG_HOME/zepra (~/.config/zepra), cache $XDG_CACHE_HOME/zepra
//   macOS    ~/Library/Application Support/Zepra
//   NeolyxOS /Users/<user>/Library/Application Support/Zepra when /Users/<user>
//            exists (user from setUserName or --user=), otherwise /tmp/zepra;
//            fonts /System/Fonts and /Library/Fonts

#pragma once

#include <string>
#include <vector>

namespace zepra::os {

enum class PathKind { Profile, Cache, Downloads, FontDir };

std::string profileDir();
std::string cacheDir();
std::string downloadsDir();
/// The override from --font-dir= first (when set), then the system folders
std::vector<std::string> fontDirs();

/// Empty value removes the override
void setOverride(PathKind kind, std::string value);
/// NeolyxOS: the account name for /Users/<name>; ignored elsewhere
void setUserName(std::string name);

/// Applies --profile=, --cache=, --downloads=, --font-dir= and --user= from
/// argv; returns how many it used. Other arguments are left alone.
int applyPathArguments(int argc, const char* const* argv);

namespace detail {
// Shared by every system's implementation
const std::string* overrideFor(PathKind kind);
const std::string& userName();
}

} // namespace zepra::os
