// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file font_files.h
 * @brief Opens font files for FreeType. A page process maps them all before
 *        it gives up opening files, and opens faces from there on.
 */

#pragma once

#include <ft2build.h>
#include FT_FREETYPE_H

#include <cstddef>
#include <string>
#include <vector>

namespace NXRender {

/// FT_New_Face(), or the same face from the file's mapping when there is one
FT_Error newFontFace(FT_Library library, const std::string& path, FT_Long index, FT_Face* face);

/// Maps these files, and from now on every file newFontFace() opens: calling
/// it before the fonts are scanned maps all that the scan finds. The mappings
/// are read-only and stay until the process ends. Does nothing except on
/// Linux. Files that cannot be mapped are left to FreeType.
void mapFontFiles(const std::vector<std::string>& paths);

/// How many files are mapped
size_t mappedFontFiles();

} // namespace NXRender
