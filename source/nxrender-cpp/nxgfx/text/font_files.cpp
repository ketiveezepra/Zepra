// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file font_files.cpp
 * @brief Font files kept as mappings (see font_files.h)
 */

#include "nxgfx/text/font_files.h"

#if defined(__linux__)
#include "../../../platform/src/os/linux/files/mapped_file.hpp"

#include <mutex>
#include <unordered_map>
#endif

namespace NXRender {

#if defined(__linux__)

namespace {

struct Mapping {
    const FT_Byte* bytes = nullptr;
    FT_Long size = 0;
};

struct MappedFonts {
    std::mutex mutex;
    bool on = false;
    std::unordered_map<std::string, Mapping> files;
};

// Never destroyed: fonts in other statics may outlive any order we could pick
MappedFonts& mapped() {
    static MappedFonts* fonts = new MappedFonts;
    return *fonts;
}

// The file's mapping, made now if there is none. Call with the lock held.
Mapping mappingOf(MappedFonts& fonts, const std::string& path) {
    if (const auto found = fonts.files.find(path); found != fonts.files.end()) return found->second;
    const auto bytes = Zepra::Os::mapFileForGood(path);
    const Mapping made{bytes.data(), static_cast<FT_Long>(bytes.size())};
    if (made.bytes) fonts.files.emplace(path, made);
    return made;
}

} // namespace

FT_Error newFontFace(FT_Library library, const std::string& path, FT_Long index, FT_Face* face) {
    Mapping file;
    {
        MappedFonts& fonts = mapped();
        std::lock_guard<std::mutex> lock(fonts.mutex);
        if (fonts.on) file = mappingOf(fonts, path);
    }
    if (file.bytes) return FT_New_Memory_Face(library, file.bytes, file.size, index, face);
    return FT_New_Face(library, path.c_str(), index, face);
}

void mapFontFiles(const std::vector<std::string>& paths) {
    MappedFonts& fonts = mapped();
    std::lock_guard<std::mutex> lock(fonts.mutex);
    fonts.on = true;
    for (const std::string& path : paths) mappingOf(fonts, path);
}

size_t mappedFontFiles() {
    MappedFonts& fonts = mapped();
    std::lock_guard<std::mutex> lock(fonts.mutex);
    return fonts.files.size();
}

#else

FT_Error newFontFace(FT_Library library, const std::string& path, FT_Long index, FT_Face* face) {
    return FT_New_Face(library, path.c_str(), index, face);
}

void mapFontFiles(const std::vector<std::string>&) {}

size_t mappedFontFiles() { return 0; }

#endif

} // namespace NXRender
