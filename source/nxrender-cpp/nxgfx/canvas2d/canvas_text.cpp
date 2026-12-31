// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// Canvas text: the CSS font shorthand, font files, and glyph outlines from
// FreeType filled and stroked like any other path (so transforms apply).

#include "canvas_context.h"
#include "canvas_raster.h"
#include "nxgfx/font_variations_freetype.h"
#include "nxgfx/text/font_files.h"
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H
#include <algorithm>
#include <cctype>
#include <initializer_list>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <unordered_map>

namespace NXRender {

namespace {

struct FontSpec {
    float size = 10;
    int weight = 400;
    bool italic = false;
    std::vector<std::string> families;
    bool bold() const { return weight >= 600; }
};

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\n\r\f"), b = s.find_last_not_of(" \t\n\r\f");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

// CSS font shorthand: [style] [variant] [weight] [stretch] size[/line-height] family[, family]*
bool parseFont(const std::string& value, FontSpec& out) {
    std::string s = trim(value);
    if (s.empty()) return false;
    FontSpec spec;
    size_t pos = 0;
    bool haveSize = false;
    while (pos < s.size()) {
        while (pos < s.size() && std::isspace(static_cast<unsigned char>(s[pos]))) pos++;
        size_t end = pos;
        while (end < s.size() && !std::isspace(static_cast<unsigned char>(s[end]))) end++;
        std::string token = lower(s.substr(pos, end - pos));
        if (token.empty()) break;
        if (std::isdigit(static_cast<unsigned char>(token[0])) || token[0] == '.') {
            std::string sizePart = token.substr(0, token.find('/'));
            char* unitStart = nullptr;
            float number = std::strtof(sizePart.c_str(), &unitStart);
            std::string unit = unitStart ? unitStart : "";
            if (unit.empty()) {
                // A bare number before the size is a font-weight
                if (number >= 1 && number <= 1000) spec.weight = static_cast<int>(std::lround(number));
                pos = end;
                continue;
            }
            if (unit == "px") spec.size = number;
            else if (unit == "pt") spec.size = number * 4.0f / 3.0f;
            else if (unit == "pc") spec.size = number * 16.0f;
            else if (unit == "in") spec.size = number * 96.0f;
            else if (unit == "cm") spec.size = number * 96.0f / 2.54f;
            else if (unit == "mm") spec.size = number * 96.0f / 25.4f;
            else if (unit == "em" || unit == "rem") spec.size = number * 16.0f;
            else if (unit == "%") spec.size = number * 16.0f / 100.0f;
            else return false;
            haveSize = true;
            pos = end;
            break;
        }
        if (token == "italic" || token == "oblique") spec.italic = true;
        else if (token == "bold" || token == "bolder") spec.weight = 700;
        else if (token == "normal" || token == "small-caps" || token == "lighter" ||
                 token.find("condensed") != std::string::npos || token.find("expanded") != std::string::npos) {
        } else {
            return false;  // a family before the size
        }
        pos = end;
    }
    if (!haveSize || !(spec.size >= 0) || !std::isfinite(spec.size)) return false;
    std::string rest = s.substr(std::min(pos, s.size()));
    std::stringstream families(rest);
    std::string family;
    while (std::getline(families, family, ',')) {
        family = trim(family);
        if (family.size() >= 2 && (family.front() == '"' || family.front() == '\'')) {
            family = family.substr(1, family.size() - 2);
        }
        if (!family.empty()) spec.families.push_back(lower(family));
    }
    if (spec.families.empty()) return false;
    out = spec;
    return true;
}

// Font files to try for a family, regular/bold/italic/bold-italic
std::vector<std::string> fontCandidates(const std::string& family, bool bold, bool italic) {
    int style = (bold ? 1 : 0) + (italic ? 2 : 0);
    std::vector<std::string> out;
#ifdef _WIN32
    const char* winDir = std::getenv("WINDIR");
    std::string dir = std::string(winDir ? winDir : "C:\\Windows") + "\\Fonts\\";
    struct Family { const char* names[4]; };
    static const std::unordered_map<std::string, Family> files = {
        {"arial", {{"arial.ttf", "arialbd.ttf", "ariali.ttf", "arialbi.ttf"}}},
        {"times new roman", {{"times.ttf", "timesbd.ttf", "timesi.ttf", "timesbi.ttf"}}},
        {"courier new", {{"cour.ttf", "courbd.ttf", "couri.ttf", "courbi.ttf"}}},
        {"consolas", {{"consola.ttf", "consolab.ttf", "consolai.ttf", "consolaz.ttf"}}},
        {"verdana", {{"verdana.ttf", "verdanab.ttf", "verdanai.ttf", "verdanaz.ttf"}}},
        {"georgia", {{"georgia.ttf", "georgiab.ttf", "georgiai.ttf", "georgiaz.ttf"}}},
        {"tahoma", {{"tahoma.ttf", "tahomabd.ttf", "tahoma.ttf", "tahomabd.ttf"}}},
        {"segoe ui", {{"segoeui.ttf", "segoeuib.ttf", "segoeuii.ttf", "segoeuiz.ttf"}}},
        {"trebuchet ms", {{"trebuc.ttf", "trebucbd.ttf", "trebucit.ttf", "trebucbi.ttf"}}},
        {"impact", {{"impact.ttf", "impact.ttf", "impact.ttf", "impact.ttf"}}},
    };
    // Chrome's defaults on Windows
    static const std::unordered_map<std::string, std::string> aliases = {
        {"sans-serif", "arial"}, {"helvetica", "arial"}, {"system-ui", "segoe ui"},
        {"serif", "times new roman"}, {"times", "times new roman"},
        {"monospace", "consolas"}, {"courier", "courier new"},
    };
    std::string name = family;
    auto alias = aliases.find(name);
    if (alias != aliases.end()) name = alias->second;
    auto it = files.find(name);
    if (it != files.end()) {
        out.push_back(dir + it->second.names[style]);
        out.push_back(dir + it->second.names[0]);
    }
#elif defined(__APPLE__)
    struct Family { const char* names[4]; };
    static const std::unordered_map<std::string, Family> files = {
        {"arial", {{"Arial.ttf", "Arial Bold.ttf", "Arial Italic.ttf", "Arial Bold Italic.ttf"}}},
        {"times new roman", {{"Times New Roman.ttf", "Times New Roman Bold.ttf",
                              "Times New Roman Italic.ttf", "Times New Roman Bold Italic.ttf"}}},
        {"courier new", {{"Courier New.ttf", "Courier New Bold.ttf", "Courier New Italic.ttf",
                          "Courier New Bold Italic.ttf"}}},
        {"verdana", {{"Verdana.ttf", "Verdana Bold.ttf", "Verdana Italic.ttf", "Verdana Bold Italic.ttf"}}},
        {"georgia", {{"Georgia.ttf", "Georgia Bold.ttf", "Georgia Italic.ttf", "Georgia Bold Italic.ttf"}}},
    };
    static const std::unordered_map<std::string, std::string> aliases = {
        {"sans-serif", "arial"}, {"helvetica", "arial"}, {"system-ui", "arial"},
        {"serif", "times new roman"}, {"times", "times new roman"},
        {"monospace", "courier new"}, {"courier", "courier new"},
    };
    std::string name = family;
    auto alias = aliases.find(name);
    if (alias != aliases.end()) name = alias->second;
    auto it = files.find(name);
    if (it != files.end()) {
        for (const char* dir : {"/System/Library/Fonts/Supplemental/", "/Library/Fonts/"}) {
            out.push_back(std::string(dir) + it->second.names[style]);
            out.push_back(std::string(dir) + it->second.names[0]);
        }
    }
    if (family == "sans-serif" || family == "helvetica") out.push_back("/System/Library/Fonts/Helvetica.ttc");
#else
    struct Family { const char* names[4]; };
    static const std::unordered_map<std::string, Family> files = {
        {"liberation sans", {{"LiberationSans-Regular.ttf", "LiberationSans-Bold.ttf",
                              "LiberationSans-Italic.ttf", "LiberationSans-BoldItalic.ttf"}}},
        {"liberation serif", {{"LiberationSerif-Regular.ttf", "LiberationSerif-Bold.ttf",
                               "LiberationSerif-Italic.ttf", "LiberationSerif-BoldItalic.ttf"}}},
        {"liberation mono", {{"LiberationMono-Regular.ttf", "LiberationMono-Bold.ttf",
                              "LiberationMono-Italic.ttf", "LiberationMono-BoldItalic.ttf"}}},
        {"dejavu sans", {{"DejaVuSans.ttf", "DejaVuSans-Bold.ttf", "DejaVuSans-Oblique.ttf",
                          "DejaVuSans-BoldOblique.ttf"}}},
        {"dejavu serif", {{"DejaVuSerif.ttf", "DejaVuSerif-Bold.ttf", "DejaVuSerif-Italic.ttf",
                           "DejaVuSerif-BoldItalic.ttf"}}},
        {"dejavu sans mono", {{"DejaVuSansMono.ttf", "DejaVuSansMono-Bold.ttf",
                               "DejaVuSansMono-Oblique.ttf", "DejaVuSansMono-BoldOblique.ttf"}}},
    };
    // Metric-compatible substitutes first, then DejaVu
    static const std::unordered_map<std::string, std::vector<std::string>> aliases = {
        {"sans-serif", {"liberation sans", "dejavu sans"}}, {"arial", {"liberation sans", "dejavu sans"}},
        {"helvetica", {"liberation sans", "dejavu sans"}}, {"system-ui", {"dejavu sans", "liberation sans"}},
        {"serif", {"liberation serif", "dejavu serif"}}, {"times new roman", {"liberation serif", "dejavu serif"}},
        {"times", {"liberation serif", "dejavu serif"}},
        {"monospace", {"liberation mono", "dejavu sans mono"}}, {"courier new", {"liberation mono", "dejavu sans mono"}},
        {"courier", {"liberation mono", "dejavu sans mono"}},
    };
    std::vector<std::string> names{family};
    auto alias = aliases.find(family);
    if (alias != aliases.end()) names = alias->second;
    static const char* dirs[] = {"/usr/share/fonts/truetype/liberation/", "/usr/share/fonts/truetype/liberation2/",
                                 "/usr/share/fonts/liberation/", "/usr/share/fonts/truetype/dejavu/",
                                 "/usr/share/fonts/TTF/", "/usr/share/fonts/dejavu/"};
    for (const auto& name : names) {
        auto it = files.find(name);
        if (it == files.end()) continue;
        for (const char* dir : dirs) {
            out.push_back(std::string(dir) + it->second.names[style]);
            out.push_back(std::string(dir) + it->second.names[0]);
        }
    }
#endif
    return out;
}

Canvas2D::FontResolver& fontResolver() {
    static Canvas2D::FontResolver resolver;
    return resolver;
}

// Faces are loaded once per file and kept for the life of the process; those
// of a page's web fonts until the set of web fonts changes
class FontCache {
public:
    static FontCache& instance() {
        static FontCache cache;
        return cache;
    }

    FT_Face face(const FontSpec& spec) {
        checkGeneration();
        // (text whose size or weight is animated makes a face of a variable
        // font for each: they are not kept without end)
        if (memoryFaces_.size() + variedFaces_.size() > 128) dropFaces();
        std::string key = std::to_string(spec.weight) + std::string(spec.italic ? "i" : "") + ":";
        for (const auto& f : spec.families) key += f + ",";
        auto found = bySpec_.find(key);
        if (found != bySpec_.end()) return found->second;
        // (a font with an optical size axis is one face for each size)
        const std::string sized = key + std::to_string(spec.size);
        if (found = bySpec_.find(sized); found != bySpec_.end()) return found->second;
        bySize_ = false;
        FT_Face result = nullptr;
        std::vector<std::string> families = spec.families;
        families.push_back("sans-serif");
        for (const auto& family : families) {
            // The page's own font of that name stands above an installed one
            if ((result = resolved(family, spec.weight, spec.italic, spec.size, true))) break;
            for (const auto& path : fontCandidates(family, spec.bold(), spec.italic)) {
                if ((result = load(path))) break;
            }
            if (!result) result = resolved(family, spec.weight, spec.italic, spec.size);
            if (result) break;
        }
        if (bySpec_.size() > 512) bySpec_.clear();
        bySpec_[bySize_ ? sized : key] = result;
        return result;
    }

    // A face with a glyph for a character the text's own font has none for; null when there is none
    FT_Face fallback(uint32_t cp) {
        auto found = byCharacter_.find(cp);
        if (found != byCharacter_.end()) return found->second;
        static const char* const kFamilies[] = {
            "dejavu sans", "noto sans symbols2", "noto sans symbols", "noto sans cjk sc", "noto sans devanagari", "noto sans arabic",
            "noto sans hebrew", "noto sans thai", "noto sans bengali", "noto sans tamil", "noto sans math",
            "segoe ui symbol", "microsoft yahei", "nirmala ui", "arial unicode ms"};
        FT_Face result = nullptr;
        for (const char* family : kFamilies) {
            for (const auto& path : fontCandidates(family, false, false)) {
                if ((result = load(path))) break;
            }
            if (!result) result = resolved(family, 400, false, 16);
            if (result && FT_Get_Char_Index(result, cp)) break;
            result = nullptr;
        }
        if (byCharacter_.size() > 4096) byCharacter_.clear();
        byCharacter_[cp] = result;
        return result;
    }

private:
    uint64_t generation_ = 0;
    std::unordered_map<uint32_t, FT_Face> byCharacter_;
    struct MemoryFace {
        std::shared_ptr<const std::vector<uint8_t>> data;  // FreeType reads it as long as the face lives
        FT_Face face;
        FontVariations variations;
    };
    std::vector<MemoryFace> memoryFaces_;

    void checkGeneration() {
        const uint64_t now = fontResolver().generation ? fontResolver().generation() : 0;
        if (now == generation_) return;
        generation_ = now;
        dropFaces();
    }

    // Closes the faces of web fonts and those made for axis values
    void dropFaces() {
        bySpec_.clear();
        byCharacter_.clear();
        for (MemoryFace& m : memoryFaces_) FT_Done_Face(m.face);
        memoryFaces_.clear();
        for (auto& entry : variedFaces_) FT_Done_Face(entry.second);
        variedFaces_.clear();
    }

    bool bySize_ = false;   // the last face resolved() gave depends on the size

    // Sets what the face has of the wanted axis values, and returns it
    FontVariations vary(FT_Face face, const FontVariations& wanted) {
        const FontVariations own = fontVariationsOf(library_, face, wanted);
        if (!own.empty()) setFontVariations(library_, face, own);
        noteSize(own);
        return own;
    }
    void noteSize(const FontVariations& own) {
        for (const FontVariation& v : own) bySize_ = bySize_ || v.tag == fontAxisTag("opsz");
    }

    FT_Face resolved(const std::string& family, int weight, bool italic, float size, bool webFontsOnly = false) {
        if (!fontResolver().find) return nullptr;
        const Canvas2D::FontFile file = fontResolver().find(family, weight, italic, size);
        if (!file.data) return webFontsOnly || file.path.empty() ? nullptr : load(file.path, file.variations);
        for (const MemoryFace& m : memoryFaces_) {
            if (m.data != file.data || !(m.variations == fontVariationsOf(library_, m.face, file.variations))) continue;
            noteSize(m.variations);
            return m.face;
        }
        FT_Face face = nullptr;
        if (!library() || FT_New_Memory_Face(library_, file.data->data(), static_cast<FT_Long>(file.data->size()), 0, &face) != 0)
            return nullptr;
        if (!FT_IS_SCALABLE(face)) {
            FT_Done_Face(face);
            return nullptr;
        }
        memoryFaces_.push_back({file.data, face, vary(face, file.variations)});
        return face;
    }

    FT_Library library() {
        if (!library_ && FT_Init_FreeType(&library_)) library_ = nullptr;
        return library_;
    }

    FT_Library library_ = nullptr;
    std::unordered_map<std::string, FT_Face> byPath_;
    std::unordered_map<std::string, FT_Face> variedFaces_;   // by path and axis values
    std::unordered_map<std::string, FT_Face> bySpec_;

    // A variable font file with these axis values: a face of its own
    FT_Face load(const std::string& path, const FontVariations& wanted) {
        FT_Face plain = load(path);
        const FontVariations own = fontVariationsOf(library_, plain, wanted);
        if (own.empty()) return plain;
        noteSize(own);
        std::string key = path;
        for (const FontVariation& v : own) key += '\x1f' + std::to_string(v.tag) + ' ' + std::to_string(v.value);
        auto it = variedFaces_.find(key);
        if (it != variedFaces_.end()) return it->second;
        FT_Face face = nullptr;
        if (newFontFace(library_, path, 0, &face) != 0) return plain;
        setFontVariations(library_, face, own);
        return variedFaces_[key] = face;
    }

    FT_Face load(const std::string& path) {
        auto it = byPath_.find(path);
        if (it != byPath_.end()) return it->second;
        if (!library()) return nullptr;
        FT_Face face = nullptr;
        if (newFontFace(library_, path, 0, &face) != 0) face = nullptr;
        if (face && !FT_IS_SCALABLE(face)) {
            FT_Done_Face(face);
            face = nullptr;
        }
        byPath_[path] = face;
        return face;
    }
};

// UTF-8 to code points (invalid bytes become U+FFFD)
std::vector<uint32_t> decodeUtf8(const std::string& s) {
    std::vector<uint32_t> out;
    for (size_t i = 0; i < s.size();) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        uint32_t cp;
        int len;
        if (c < 0x80) { cp = c; len = 1; }
        else if ((c >> 5) == 6) { cp = c & 0x1F; len = 2; }
        else if ((c >> 4) == 14) { cp = c & 0x0F; len = 3; }
        else if ((c >> 3) == 30) { cp = c & 0x07; len = 4; }
        else { out.push_back(0xFFFD); i++; continue; }
        if (i + len > s.size()) { out.push_back(0xFFFD); break; }
        bool ok = true;
        for (int k = 1; k < len; k++) {
            unsigned char cc = static_cast<unsigned char>(s[i + k]);
            if ((cc >> 6) != 2) { ok = false; break; }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (!ok) { out.push_back(0xFFFD); i++; continue; }
        out.push_back(cp);
        i += len;
    }
    return out;
}

// Text is laid out at this many units per pixel so outlines keep detail
constexpr float kOutlineScale = 64.0f;  // 26.6 fixed point

struct PlacedGlyph {
    FT_Face face;    // the text's font, or a fallback for this character
    uint32_t index;
    float x;         // the pen, in px
    float scale;     // px per font unit
};

struct LaidOutText {
    FT_Face face = nullptr;
    float size = 10;
    float width = 0;          // advance width in px
    float ascent = 0, descent = 0;  // font ascent/descent in px (descent positive)
    // The ink of the glyphs, in px from the pen origin and the baseline
    // (inkTop above the baseline, inkBottom below it); hasInk is false for
    // text with nothing to draw (spaces)
    bool hasInk = false;
    float inkLeft = 0, inkRight = 0, inkTop = 0, inkBottom = 0;
    std::vector<PlacedGlyph> glyphs;
};

LaidOutText layoutText(const FontSpec& spec, const std::string& text, float letterSpacing = 0,
                       float wordSpacing = 0) {
    LaidOutText out;
    out.size = spec.size;
    out.face = FontCache::instance().face(spec);
    if (!out.face || spec.size <= 0) {
        out.width = text.size() * (spec.size * 0.55f + letterSpacing);
        out.ascent = spec.size * 0.8f;
        out.descent = spec.size * 0.2f;
        return out;
    }
    auto scaleOf = [&spec](FT_Face f) { return spec.size / (f->units_per_EM ? f->units_per_EM : 2048); };
    FT_Face face = out.face;
    float pxPerUnit = scaleOf(face);
    // hhea/OS2 metrics as browsers use them
    out.ascent = face->ascender * pxPerUnit;
    out.descent = -face->descender * pxPerUnit;
    float pen = 0;
    FT_UInt previous = 0;
    FT_Face previousFace = nullptr;
    for (uint32_t cp : decodeUtf8(text)) {
        // White space other than spaces renders as a space
        if (cp == '\t' || cp == '\n' || cp == '\r' || cp == '\f') cp = ' ';
        face = out.face;
        FT_UInt index = FT_Get_Char_Index(face, cp);
        if (!index && cp > 0x20) {
            // Joiners and variation selectors draw nothing
            if ((cp >= 0x200B && cp <= 0x200F) || (cp >= 0xFE00 && cp <= 0xFE0F)) continue;
            if (FT_Face other = FontCache::instance().fallback(cp)) {
                face = other;
                index = FT_Get_Char_Index(face, cp);
            }
        }
        pxPerUnit = scaleOf(face);
        if (previous && index && face == previousFace && FT_HAS_KERNING(face)) {
            FT_Vector delta;
            if (FT_Get_Kerning(face, previous, index, FT_KERNING_UNSCALED, &delta) == 0) {
                pen += delta.x * pxPerUnit;
            }
        }
        if (FT_Load_Glyph(face, index, FT_LOAD_NO_SCALE | FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP) == 0) {
            out.glyphs.push_back({face, index, pen, pxPerUnit});
            const FT_Glyph_Metrics& gm = face->glyph->metrics;
            if (gm.width > 0 && gm.height > 0) {
                const float left = pen + gm.horiBearingX * pxPerUnit, right = left + gm.width * pxPerUnit;
                const float top = gm.horiBearingY * pxPerUnit, bottom = (gm.height - gm.horiBearingY) * pxPerUnit;
                if (!out.hasInk) {
                    out.inkLeft = left; out.inkRight = right; out.inkTop = top; out.inkBottom = bottom;
                    out.hasInk = true;
                } else {
                    out.inkLeft = std::min(out.inkLeft, left);
                    out.inkRight = std::max(out.inkRight, right);
                    out.inkTop = std::max(out.inkTop, top);
                    out.inkBottom = std::max(out.inkBottom, bottom);
                }
            }
            pen += gm.horiAdvance * pxPerUnit;
        }
        // letter-spacing follows every character, word-spacing every space
        pen += letterSpacing;
        if (cp == ' ' || cp == 0xA0) pen += wordSpacing;
        previous = index;
        previousFace = face;
    }
    out.width = pen;
    return out;
}

struct OutlineSink {
    Canvas2D::PathBuilder* builder;
    const CanvasMatrix* matrix;
    float originX, originY, scale;  // glyph units -> user space
    float scaleX;                    // extra horizontal scale (maxWidth)

    void point(const FT_Vector* v, float& x, float& y) const {
        x = originX + v->x * scale * scaleX;
        y = originY - v->y * scale;
    }
};

int sinkMove(const FT_Vector* to, void* user) {
    auto* s = static_cast<OutlineSink*>(user);
    float x, y;
    s->point(to, x, y);
    s->builder->close();
    s->builder->moveTo(*s->matrix, x, y);
    return 0;
}

int sinkLine(const FT_Vector* to, void* user) {
    auto* s = static_cast<OutlineSink*>(user);
    float x, y;
    s->point(to, x, y);
    s->builder->lineTo(*s->matrix, x, y);
    return 0;
}

int sinkConic(const FT_Vector* control, const FT_Vector* to, void* user) {
    auto* s = static_cast<OutlineSink*>(user);
    float cx, cy, x, y;
    s->point(control, cx, cy);
    s->point(to, x, y);
    s->builder->quadTo(*s->matrix, cx, cy, x, y);
    return 0;
}

int sinkCubic(const FT_Vector* c1, const FT_Vector* c2, const FT_Vector* to, void* user) {
    auto* s = static_cast<OutlineSink*>(user);
    float ax, ay, bx, by, x, y;
    s->point(c1, ax, ay);
    s->point(c2, bx, by);
    s->point(to, x, y);
    s->builder->cubicTo(*s->matrix, ax, ay, bx, by, x, y);
    return 0;
}

} // namespace

bool CanvasRenderingContext2D::setFont(const std::string& font) {
    FontSpec spec;
    if (!parseFont(font, spec)) return false;
    state_.font = trim(font);
    return true;
}

void CanvasRenderingContext2D::fillText(const std::string& text, float x, float y, float maxWidth) {
    drawText(text, x, y, maxWidth, false);
}

void CanvasRenderingContext2D::strokeText(const std::string& text, float x, float y, float maxWidth) {
    drawText(text, x, y, maxWidth, true);
}

CanvasTextMetrics CanvasRenderingContext2D::measureText(const std::string& text) {
    FontSpec spec;
    parseFont(state_.font, spec);
    LaidOutText laid = layoutText(spec, text, state_.letterSpacing, state_.wordSpacing);
    CanvasTextMetrics m;
    m.width = laid.width;
    // Where the alignment point sits on the line, and the baseline in use
    // above (+) or below (-) the alphabetic one
    const bool rtl = state_.direction == "rtl";
    float anchor = 0;
    switch (state_.textAlign) {
        case TextAlign2D::Left: break;
        case TextAlign2D::Right: anchor = laid.width; break;
        case TextAlign2D::Center: anchor = laid.width / 2; break;
        case TextAlign2D::Start: if (rtl) anchor = laid.width; break;
        case TextAlign2D::End: if (!rtl) anchor = laid.width; break;
    }
    float total = laid.ascent + laid.descent;
    float emAscent = total > 0 ? laid.size * laid.ascent / total : laid.size * 0.8f;
    float emDescent = laid.size - emAscent;
    float baseline = 0;
    switch (state_.textBaseline) {
        case TextBaseline::Alphabetic: break;
        case TextBaseline::Top: baseline = emAscent; break;
        case TextBaseline::Hanging: baseline = emAscent * 0.8f; break;
        case TextBaseline::Middle: baseline = (emAscent - emDescent) / 2; break;
        case TextBaseline::Ideographic: case TextBaseline::Bottom: baseline = -emDescent; break;
    }
    if (laid.hasInk) {
        m.actualBoundingBoxLeft = anchor - laid.inkLeft;
        m.actualBoundingBoxRight = laid.inkRight - anchor;
        m.actualBoundingBoxAscent = laid.inkTop - baseline;
        m.actualBoundingBoxDescent = laid.inkBottom + baseline;
    } else if (!laid.face) {
        // No font file: the box of the estimated advance
        m.actualBoundingBoxLeft = anchor;
        m.actualBoundingBoxRight = laid.width - anchor;
        m.actualBoundingBoxAscent = laid.ascent - baseline;
        m.actualBoundingBoxDescent = laid.descent + baseline;
    }
    m.fontBoundingBoxAscent = laid.ascent - baseline;
    m.fontBoundingBoxDescent = laid.descent + baseline;
    m.emHeightAscent = emAscent - baseline;
    m.emHeightDescent = emDescent + baseline;
    m.hangingBaseline = emAscent * 0.8f - baseline;
    m.alphabeticBaseline = -baseline;
    m.ideographicBaseline = -emDescent - baseline;
    return m;
}

void CanvasRenderingContext2D::drawText(const std::string& text, float x, float y,
                                        float maxWidth, bool stroke) {
    if (!std::isfinite(x) || !std::isfinite(y)) return;
    if (maxWidth == 0) return;  // negative: no maximum
    FontSpec spec;
    parseFont(state_.font, spec);
    LaidOutText laid = layoutText(spec, text, state_.letterSpacing, state_.wordSpacing);
    if (!laid.face || laid.glyphs.empty()) return;

    float scaleX = 1.0f;
    if (maxWidth > 0 && laid.width > maxWidth) scaleX = maxWidth / laid.width;
    float width = laid.width * scaleX;

    bool rtl = state_.direction == "rtl";
    switch (state_.textAlign) {
        case TextAlign2D::Left: break;
        case TextAlign2D::Right: x -= width; break;
        case TextAlign2D::Center: x -= width / 2; break;
        case TextAlign2D::Start: if (rtl) x -= width; break;
        case TextAlign2D::End: if (!rtl) x -= width; break;
    }
    // Baselines relative to the em box, as Chrome places them
    float total = laid.ascent + laid.descent;
    float emAscent = total > 0 ? laid.size * laid.ascent / total : laid.size * 0.8f;
    float emDescent = laid.size - emAscent;
    switch (state_.textBaseline) {
        case TextBaseline::Alphabetic: break;
        case TextBaseline::Top: y += emAscent; break;
        case TextBaseline::Hanging: y += emAscent * 0.8f; break;
        case TextBaseline::Middle: y += (emAscent - emDescent) / 2; break;
        case TextBaseline::Ideographic: case TextBaseline::Bottom: y -= emDescent; break;
    }

    Canvas2D::FlatPath path;
    Canvas2D::PathBuilder builder(path);
    OutlineSink sink{&builder, &state_.transform, 0, y, 1, scaleX};
    FT_Outline_Funcs funcs{};
    funcs.move_to = sinkMove;
    funcs.line_to = sinkLine;
    funcs.conic_to = sinkConic;
    funcs.cubic_to = sinkCubic;
    for (const PlacedGlyph& glyph : laid.glyphs) {
        FT_Face face = glyph.face;
        if (FT_Load_Glyph(face, glyph.index, FT_LOAD_NO_SCALE | FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP) != 0) continue;
        if (face->glyph->format != FT_GLYPH_FORMAT_OUTLINE) continue;
        sink.originX = x + glyph.x * scaleX;
        sink.scale = glyph.scale;
        FT_Outline_Decompose(&face->glyph->outline, &funcs, &sink);
        builder.close();
    }
    if (stroke) strokePath(path);
    else paintPath(path, FillRule::NonZero, state_.fillStyle);
}

// ==================================================================
// Text as path data
// ==================================================================

namespace Canvas2D {

void setFontResolver(FontResolver resolver) { fontResolver() = std::move(resolver); }

namespace {

struct PathText {
    std::string* out;
    float originX, scale;
    bool open = false;

    void command(char name, std::initializer_list<const FT_Vector*> points) {
        *out += name;
        for (const FT_Vector* p : points) {
            char text[64];
            std::snprintf(text, sizeof text, "%.5g %.5g ", originX + p->x * scale, p->y == 0 ? 0.0 : -p->y * scale);
            *out += text;
        }
    }
    void close() {
        if (open) *out += 'Z';
        open = false;
    }
};

int textMove(const FT_Vector* to, void* user) {
    auto* t = static_cast<PathText*>(user);
    t->close();
    t->command('M', {to});
    t->open = true;
    return 0;
}
int textLine(const FT_Vector* to, void* user) { static_cast<PathText*>(user)->command('L', {to}); return 0; }
int textConic(const FT_Vector* control, const FT_Vector* to, void* user) {
    static_cast<PathText*>(user)->command('Q', {control, to});
    return 0;
}
int textCubic(const FT_Vector* c1, const FT_Vector* c2, const FT_Vector* to, void* user) {
    static_cast<PathText*>(user)->command('C', {c1, c2, to});
    return 0;
}

} // namespace

bool outlineText(const std::string& font, const std::string& text, float letterSpacing, float wordSpacing, TextOutline& out) {
    FontSpec spec;
    if (!parseFont(font, spec)) return false;
    const LaidOutText laid = layoutText(spec, text, letterSpacing, wordSpacing);
    out = {};
    out.width = laid.width;
    out.ascent = laid.ascent;
    out.descent = laid.descent;
    PathText sink{&out.path, 0, 1};
    FT_Outline_Funcs funcs{};
    funcs.move_to = textMove;
    funcs.line_to = textLine;
    funcs.conic_to = textConic;
    funcs.cubic_to = textCubic;
    for (const PlacedGlyph& glyph : laid.glyphs) {
        if (FT_Load_Glyph(glyph.face, glyph.index, FT_LOAD_NO_SCALE | FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP) != 0) continue;
        if (glyph.face->glyph->format != FT_GLYPH_FORMAT_OUTLINE) continue;
        sink.originX = glyph.x;
        sink.scale = glyph.scale;
        FT_Outline_Decompose(&glyph.face->glyph->outline, &funcs, &sink);
        sink.close();
    }
    return true;
}

} // namespace Canvas2D

} // namespace NXRender
