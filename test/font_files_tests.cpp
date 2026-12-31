// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * font_files_tests.cpp - What a page process loads before it gives up opening
 * files: faces made from a font file's mapping are the ones FreeType makes
 * from the file, and fonts and time zones need no file afterwards.
 *
 * No GL context and no sandbox. The last test takes the files away with
 * RLIMIT_NOFILE, in a child process.
 */

#include <gtest/gtest.h>

#include "builtins/intl_datetime.hpp"
#include "nxfont.h"
#include "nxgfx/text/font_files.h"

#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#if defined(__linux__)
#include <sys/resource.h>
#include <unistd.h>
#endif

// Viewport size the layout engine reads (zepra_browser.cpp defines these)
int g_width = 1280;
int g_height = 800;

namespace {

const char* const kSans = "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf";
const char* const kCollection = "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc";

bool isFile(const std::string& path) { return std::ifstream(path).good(); }

struct Library {
    FT_Library ft = nullptr;
    Library() { FT_Init_FreeType(&ft); }
    ~Library() { FT_Done_FreeType(ft); }
};

// What the face and some of its glyphs measure and look like (Latin, Cyrillic, CJK)
std::vector<long> measured(FT_Face face, int size) {
    std::vector<long> out = {face->num_faces, face->face_index, face->num_glyphs, face->units_per_EM};
    FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(size));
    const FT_Size_Metrics& m = face->size->metrics;
    out.insert(out.end(), {m.ascender, m.descender, m.height, m.max_advance});
    for (FT_ULong c : {0x41ul, 0x67ul, 0x416ul, 0x65E5ul, 0x9AA8ul}) {
        const FT_UInt glyph = FT_Get_Char_Index(face, c);
        out.push_back(glyph);
        if (FT_Load_Glyph(face, glyph, FT_LOAD_RENDER) != 0) continue;
        const FT_GlyphSlot slot = face->glyph;
        out.insert(out.end(), {slot->linearHoriAdvance, slot->metrics.width, slot->metrics.height});
        long ink = 0;
        for (unsigned row = 0; row < slot->bitmap.rows; row++)
            for (unsigned x = 0; x < slot->bitmap.width; x++)
                ink = ink * 31 % 1000003 + slot->bitmap.buffer[static_cast<int>(row) * slot->bitmap.pitch + static_cast<int>(x)];
        out.push_back(ink);
    }
    return out;
}

} // namespace

// First: nothing is mapped before mapFontFiles() asks for it
TEST(FontFiles, WithoutAMappingTheFileIsOpened) {
    if (!isFile(kSans)) GTEST_SKIP() << "DejaVu Sans is not installed";
    Library library;
    FT_Face face = nullptr;
    ASSERT_EQ(NXRender::newFontFace(library.ft, kSans, 0, &face), 0);
    EXPECT_EQ(NXRender::mappedFontFiles(), 0u);
    FT_Done_Face(face);
}

TEST(FontFiles, AMappedFaceIsTheSameFace) {
    int compared = 0;
    for (const char* path : {kSans, kCollection}) {
        if (!isFile(path)) continue;
        NXRender::mapFontFiles({path, path});
        Library library;
        for (FT_Long index : {0, 2}) {
            FT_Face file = nullptr, mapped = nullptr;
            const FT_Error expected = FT_New_Face(library.ft, path, index, &file);
            ASSERT_EQ(NXRender::newFontFace(library.ft, path, index, &mapped), expected) << path << " #" << index;
            if (expected) continue;   // the face index is not in the file
            EXPECT_STREQ(mapped->family_name, file->family_name);
            EXPECT_EQ(measured(mapped, 37), measured(file, 37)) << path << " #" << index;
            FT_Done_Face(mapped);
            FT_Done_Face(file);
            compared++;
        }
    }
    if (!compared) GTEST_SKIP() << "none of the fonts is installed";
}

TEST(FontFiles, AFileThatIsNoFontFailsAsBefore) {
    Library library;
    FT_Face face = nullptr;
    const std::string empty = testing::TempDir() + "font_files_empty.ttf";
    std::ofstream(empty).flush();
    NXRender::mapFontFiles({"/no/such/font.ttf", testing::TempDir(), empty});
    for (const std::string& path : {std::string("/no/such/font.ttf"), std::string(testing::TempDir()), empty})
        EXPECT_NE(NXRender::newFontFace(library.ft, path, 0, &face), 0) << path;
    std::remove(empty.c_str());
}

#if defined(__linux__)

namespace {

// Runs in a child: 0 when everything still works with no file to be had
int withoutFiles() {
    using namespace Zepra::IntlCore;
    std::string before;
    const bool zones = canonicalTimeZone("Asia/Tokyo", before);
    nxfont::preloadFontFiles();
    preloadTimeZones();
    const std::vector<std::string> names = timeZoneNames();

    // No new descriptor: open() fails for everything
    const rlimit none{0, 0};
    if (setrlimit(RLIMIT_NOFILE, &none) != 0 || std::ifstream(kSans).good()) return 2;

    nxfont::FontManager& fonts = nxfont::FontManager::instance();
    nxfont::Font* plain = fonts.getFontFor("DejaVu Sans", 400, false, 43);
    if (!plain || plain->path().find("DejaVuSans") == std::string::npos) return 3;
    // A family only fontconfig knows a stand-in for, in a size not used before
    nxfont::Font* other = fonts.getFontFor("Courier New, monospace", 700, false, 47);
    if (!other || other == plain) return 4;
    nxfont::Font* system = fonts.getSystemFont(51);
    if (!system || system == fonts.getSystemFont(52)) return 5;

    if (!zones) return 0;
    std::string zone;
    if (!canonicalTimeZone("america/new_york", zone) || zone != "America/New_York") return 6;
    if (!canonicalTimeZone("Asia/Tokyo", zone) || zone != before || zoneOffsetAt(zone, 0).seconds != 32400) return 7;
    if (canonicalTimeZone("Nope/Zone", zone) || canonicalTimeZone("posixrules", zone) || canonicalTimeZone("tzdata.zi", zone)) return 8;
    if (timeZoneNames() != names || names.size() < 2) return 9;
    if (zoneOffsetAt("America/New_York", 1593561600000.0).seconds != -14400) return 10;
    return 0;
}

} // namespace

TEST(FontFilesDeathTest, FontsAndZonesNeedNoFileAfterPreloading) {
    if (!isFile(kSans)) GTEST_SKIP() << "DejaVu Sans is not installed";
    testing::FLAGS_gtest_death_test_style = "threadsafe";
    EXPECT_EXIT(std::_Exit(withoutFiles()), testing::ExitedWithCode(0), "");
}

#endif
