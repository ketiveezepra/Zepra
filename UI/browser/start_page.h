// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
// zepra://start: the new-tab page.
//
// The page is ordinary HTML served from two directories, highest priority first:
//   1. the user's start directory (<user config dir>/start, see
//      Zepra::Platform::getUserConfigDirectory)
//   2. the built-in one, <resources>/start
// Every file the page asks for (index.html, style.css, theme.css, images) is
// looked up in that order, so a user file replaces the built-in file of the same
// name. If neither directory has index.html, getStartPageHTML() is used.
// resources/start/README.md documents this for theme and plugin authors.

#pragma once

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "platform/platform_compat.h"
#include "platform/resource_path.h"
#include "recovery_mode.hpp"

namespace ZepraBrowser {
namespace UI {

constexpr const char* kStartPageUrl = "zepra://start";

// Built-in copy of resources/start (same layout as style.css), used when no
// start directory has an index.html. The logo is the browser's own icon
// (../icons/ reaches <resources>/icons from either start directory).
inline std::string getStartPageHTML() {
    return R"(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<title>New Tab</title>
<style>
* { margin: 0; padding: 0; box-sizing: border-box; }
body {
  background: linear-gradient(to bottom, #F3B4FF, #8A54DE);
  font-family: sans-serif;
  color: #1B1B1F;
  min-height: 100vh;
  padding: 48px 0;
  display: flex;
  flex-direction: column;
  justify-content: center;
}
.logo-row { display: flex; justify-content: center; margin-bottom: 40px; }
.logo { height: 113px; }
.search-pill {
  display: flex;
  justify-content: center;
  align-items: flex-start;
  background: #F7E6FA;
  border-radius: 32px;
  width: calc(100% - 32px);
  max-width: 920px;
  height: 64px;
  padding: 18px 28px;
  margin-left: auto;
  margin-right: auto;
}
.search-input {
  flex: 1;
  min-width: 0;
  height: 28px;
  border: none;
  outline: none;
  background: #F7E6FA;
  font-size: 16px;
  font-weight: 700;
  color: #1B1B1F;
  text-align: center;
}
.restore-row { display: flex; justify-content: center; gap: 12px; margin: 24px auto 0 auto; }
.restore-note { padding-top: 8px; font-size: 14px; }
.restore-link { padding: 8px 18px; background: #8A54DE; color: #FFFFFF; border-radius: 18px; text-decoration: none; }
.tiles-section { width: calc(100% - 32px); max-width: 920px; margin: 32px auto 0 auto; }
.tiles-heading { font-size: 15px; font-weight: 700; margin-bottom: 12px; padding-left: 8px; }
.tiles { display: flex; flex-wrap: wrap; gap: 8px; }
.tile { display: flex; flex-direction: column; width: 104px; padding: 10px 4px; color: #1B1B1F; text-decoration: none; }
.tile-icon { display: flex; width: 56px; height: 56px; margin: 0 auto; padding: 12px; border-radius: 14px; background: #FFFFFF; }
.tile-favicon { width: 32px; height: 32px; }
.tile-letter { justify-content: center; padding: 14px 0 0 0; color: #FFFFFF; font-size: 22px; font-weight: 700; }
.tile-title { margin-top: 8px; font-size: 12px; text-align: center; overflow: hidden; white-space: nowrap; }
@media (prefers-color-scheme: dark) {
  body { background: linear-gradient(to bottom, #2A1F3D, #0F0B17); color: #EDEAF5; }
  .search-pill, .search-input { background: #2A2640; color: #EDEAF5; }
  .tile { color: #EDEAF5; }
  .tile-icon { background: #3A3552; }
}
</style>
</head>
<body>
<div class="logo-row">
  <img class="logo" src="../icons/zepralogo.svg" alt="Zepra">
</div>
<div class="search-pill">
  <input class="search-input" type="text" placeholder="Search or enter website" autofocus>
</div>
<!--zepra:sections-->
</body>
</html>
)";
}

// Directories zepra://start files come from, highest priority first
inline std::vector<std::filesystem::path> startPageDirs(const std::string& resourceDir) {
    std::vector<std::filesystem::path> dirs;
    // Recovery mode reads nothing from the user's profile: the built-in page only
    std::string userDir =
        ZepraBrowser::Recovery::userStartPageAllowed() ? Zepra::Platform::getUserConfigDirectory() : std::string();
    if (!userDir.empty()) dirs.push_back(std::filesystem::path(userDir) / "start");
    std::error_code ec;
    dirs.push_back(std::filesystem::absolute(std::filesystem::path(resourceDir) / "start", ec));
    return dirs;
}

// Maps a URL path relative to zepra://start ("theme.css", "/img/a.svg",
// "../icons/zepra.svg") to the first matching file. When no directory has it,
// returns where the built-in file would be, so load errors name a real path.
inline std::string findStartPageFile(const std::string& resourceDir, const std::string& href) {
    std::string rel = href.substr(0, href.find_first_of("?#"));
    rel = Zepra::Platform::fileUrlToPath(rel);  // decodes %20 and friends
    while (!rel.empty() && (rel[0] == '/' || rel[0] == '\\')) rel.erase(0, 1);
    if (rel.empty()) rel = "index.html";

    std::filesystem::path found;
    std::error_code ec;
    for (const auto& dir : startPageDirs(resourceDir)) {
        found = (dir / rel).lexically_normal();
        if (std::filesystem::is_regular_file(found, ec)) break;
    }
    return found.generic_string();
}

// The start page's HTML: index.html from the start directories, else the built-in copy
inline std::string loadStartPageHTML(const std::string& resourceDir, std::string* source = nullptr) {
    std::string path = findStartPageFile(resourceDir, "index.html");
    std::ifstream file(path, std::ios::binary);
    if (file.is_open()) {
        std::stringstream buffer;
        buffer << file.rdbuf();
        if (source) *source = path;
        return buffer.str();
    }
    if (source) *source = "built-in";
    return getStartPageHTML();
}

} // namespace UI
} // namespace ZepraBrowser
