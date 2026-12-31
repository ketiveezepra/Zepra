// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
// NxFont - Custom Font Renderer for Zepra Browser / NeolyxOS
// No SDL dependency - Uses FreeType directly + OpenGL
// 
// FIXED: Proper glyph texture rendering with alpha blending

#pragma once

#include <string>
#include <algorithm>
#include <unordered_map>

#include "stamped_cache.h"

#include <vector>
#include <cmath>
#include <cstdint>
#include <memory>
#include <iostream>

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_TRUETYPE_TABLES_H
#include FT_TRUETYPE_TAGS_H
#include FT_OUTLINE_H
#include FT_GLYPH_H
#include FT_STROKER_H

// Complex scripts (Indic, Arabic, Hebrew, Thai, ...) are shaped with
// HarfBuzz; on Linux, fontconfig finds a font for characters the listed
// fallbacks lack
#include <hb.h>
#include <hb-ft.h>
#if !defined(_WIN32) && !defined(__APPLE__)
#  define NXFONT_FONTCONFIG 1
#  include <fontconfig/fontconfig.h>
#endif
#include <unordered_set>

#include "rendering/font_manager.hpp"
#include "nxgfx/font_variations_freetype.h"
#include "nxgfx/text/font_files.h"

#ifdef __APPLE__
#  ifndef GL_SILENCE_DEPRECATION
#    define GL_SILENCE_DEPRECATION
#  endif
#  include <OpenGL/gl.h>
#else
#  include <GL/gl.h>
#endif

namespace nxfont {

// Glyph info cached for rendering
struct Glyph {
    GLuint textureId = 0;
    int width = 0;
    int height = 0;
    int bearingX = 0;
    int bearingY = 0;
    float advance = 0;   // in pixels, unhinted (fractional, as Chrome lays text out)
    bool color = false;  // a colour bitmap (emoji): drawn as is, not tinted
    float scale = 1;     // bitmap pixels to screen pixels (emoji strikes are big)
};

/// Where a text's glyphs have ink, from its start on the baseline, in px
struct TextInk {
    int left = 0, top = 0, right = 0, bottom = 0;
};

// Font class - loads TTF and renders to OpenGL textures
class Font {
public:
    Font() : ft_(nullptr), face_(nullptr), size_(16) {}
    ~Font() { cleanup(); }

    /// `syntheticBold` / `syntheticItalic` draw the face emboldened or slanted,
    /// for a weight or style the family has no face for
    bool load(const std::string& path, int size = 16, bool syntheticBold = false, bool syntheticItalic = false) {
        return load(path, size, NXRender::FontVariations(), syntheticItalic, [&](const auto&) { return syntheticBold; });
    }
    /// The same with a variable font's axes set; `bold` is given what they
    /// are and says whether the text is emboldened
    template <typename Bold>
    bool load(const std::string& path, int size, const NXRender::FontVariations& variations, bool syntheticItalic, Bold bold) {
        if (FT_Init_FreeType(&ft_)) {
            std::cerr << "[NxFont] Failed to init FreeType\n";
            return false;
        }
        
        if (NXRender::newFontFace(ft_, path, 0, &face_)) {
            std::cerr << "[NxFont] Failed to load font: " << path << "\n";
            FT_Done_FreeType(ft_);
            ft_ = nullptr;
            return false;
        }
        return finishLoad(path, size, bold(NXRender::setFontVariations(ft_, face_, variations)), syntheticItalic);
    }

    /// A font from bytes in memory (a web font), kept as long as the font
    template <typename Bold>
    bool loadMemory(std::shared_ptr<const std::vector<uint8_t>> data, const std::string& name, int size,
                    const NXRender::FontVariations& variations, bool syntheticItalic, Bold bold) {
        if (!data || data->empty() || FT_Init_FreeType(&ft_)) return false;
        if (FT_New_Memory_Face(ft_, data->data(), static_cast<FT_Long>(data->size()), 0, &face_)) {
            FT_Done_FreeType(ft_);
            ft_ = nullptr;
            return false;
        }
        memory_ = std::move(data);
        return finishLoad(name, size, bold(NXRender::setFontVariations(ft_, face_, variations)), syntheticItalic);
    }

private:
    bool finishLoad(const std::string& path, int size, bool syntheticBold, bool syntheticItalic) {
        FT_Set_Pixel_Sizes(face_, 0, size);
        size_ = size;
        path_ = path;
        syntheticBold_ = syntheticBold;
        syntheticItalic_ = syntheticItalic;
        // The face's own space width (a monospace font needs it)
        if (FT_Load_Char(face_, ' ', FT_LOAD_DEFAULT) == 0) {
            spaceAdvance_ = face_->glyph->linearHoriAdvance / 65536.0f + (syntheticBold_ ? emboldenPx() : 0);
        }
        
        // Glyphs are rendered when text first needs them: a texture for each
        // is a lot of memory at a large size
        std::cout << "[NxFont] Loaded: " << path << " @ " << size << "px\n";
        return true;
    }

public:
    
    void cleanup() {
        for (auto& pair : glyphs_) {
            if (pair.second.textureId) {
                glDeleteTextures(1, &pair.second.textureId);
            }
        }
        glyphs_.clear();
        for (auto& pair : strokeGlyphs_) {
            if (pair.second.textureId) glDeleteTextures(1, &pair.second.textureId);
        }
        strokeGlyphs_.clear();
        
        for (auto& pair : shapedGlyphs_) {
            if (pair.second.textureId) glDeleteTextures(1, &pair.second.textureId);
        }
        shapedGlyphs_.clear();
        for (auto& pair : hbFonts_) hb_font_destroy(pair.second);
        hbFonts_.clear();
        if (hbBuffer_) { hb_buffer_destroy(hbBuffer_); hbBuffer_ = nullptr; }
        for (FT_Face face : fallbacks_) FT_Done_Face(face);
        fallbacks_.clear();
        fallbackPaths_.clear();
        measured_.clear();
        fontconfigTried_.clear();
        fallbacksLoaded_ = false;
        if (emojiFace_) { FT_Done_Face(emojiFace_); emojiFace_ = nullptr; }
        emojiLoaded_ = false;
        if (face_) { FT_Done_Face(face_); face_ = nullptr; }
        if (ft_) { FT_Done_FreeType(ft_); ft_ = nullptr; }
        memory_.reset();
    }
    
    // Draw text at position with color
    // Returns width of rendered text
    /// `letterSpacing` is added after every character, `wordSpacing` after
    /// every space (CSS Text 3 §8)
    /// `alpha` scales the glyphs' coverage (a colour's alpha times opacity)
    float drawText(const std::string& text, float x, float y, uint8_t red, uint8_t green, uint8_t blue,
                   float letterSpacing = 0, float wordSpacing = 0, uint8_t alpha = 255) {
        if (!face_) return 0;
        
        // Save OpenGL state
        GLboolean texEnabled, blendEnabled;
        glGetBooleanv(GL_TEXTURE_2D, &texEnabled);
        glGetBooleanv(GL_BLEND, &blendEnabled);
        
        glEnable(GL_TEXTURE_2D);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        
        float startX = x;
        
        eachGlyph(text, [&](const Glyph* found) {
            if (!found) { x += spaceAdvance() + letterSpacing + wordSpacing; return; }
            const Glyph& glyph = *found;
            
            if (glyph.textureId && glyph.width > 0 && glyph.height > 0) {
                // Calculate position
                // x is pen position, bearingX is horizontal offset
                // y is baseline, bearingY is distance from baseline to top of glyph
                // The pen and the baseline are fractional; the bitmap goes on whole
                // pixels (between two, its first or last row would be lost)
                float xpos = std::round(x + glyph.bearingX * glyph.scale);
                float ypos = std::round(y) - glyph.bearingY * glyph.scale;  // Baseline - bearingY = top of glyph
                float w = (float)glyph.width * glyph.scale;
                float h = (float)glyph.height * glyph.scale;
                
                glBindTexture(GL_TEXTURE_2D, glyph.textureId);
                if (glyph.color) glColor4ub(255, 255, 255, alpha);
                else glColor4ub(red, green, blue, alpha);
                
                // Render textured quad
                glBegin(GL_QUADS);
                // Top-left
                glTexCoord2f(0.0f, 0.0f);
                glVertex2f(xpos, ypos);
                // Top-right
                glTexCoord2f(1.0f, 0.0f);
                glVertex2f(xpos + w, ypos);
                // Bottom-right
                glTexCoord2f(1.0f, 1.0f);
                glVertex2f(xpos + w, ypos + h);
                // Bottom-left
                glTexCoord2f(0.0f, 1.0f);
                glVertex2f(xpos, ypos + h);
                glEnd();
            }
            
            x += glyph.advance + letterSpacing;
        });
        
        // Restore OpenGL state
        glBindTexture(GL_TEXTURE_2D, 0);
        if (!texEnabled) glDisable(GL_TEXTURE_2D);
        if (!blendEnabled) glDisable(GL_BLEND);
        
        return x - startX;
    }
    
    TextInk textInk(const std::string& text, float letterSpacing = 0, float wordSpacing = 0) {
        TextInk ink;
        bool any = false;
        eachPlacedGlyph(text, letterSpacing, wordSpacing, [&](const Glyph& glyph, int left, int top, int width, int height) {
            (void)glyph;
            if (!any) ink = {left, top, left + width, top + height};
            any = true;
            ink.left = std::min(ink.left, left);
            ink.top = std::min(ink.top, top);
            ink.right = std::max(ink.right, left + width);
            ink.bottom = std::max(ink.bottom, top + height);
        });
        return ink;
    }

    /// Adds the glyphs' coverage (0 to 1) to a width x height map in which
    /// the text starts at (originX, originY). Reads the glyphs' textures
    /// back: for bitmaps that are kept (a blurred text-shadow).
    void drawCoverage(const std::string& text, float letterSpacing, float wordSpacing, int originX, int originY, int width,
                      int height, std::vector<float>& coverage) {
        std::vector<uint8_t> pixels;
        eachPlacedGlyph(text, letterSpacing, wordSpacing, [&](const Glyph& glyph, int left, int top, int w, int h) {
            pixels.resize(static_cast<size_t>(glyph.width) * glyph.height * 4);
            glBindTexture(GL_TEXTURE_2D, glyph.textureId);
            glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
            for (int row = 0; row < h; row++) {
                const int y = originY + top + row;
                if (y < 0 || y >= height) continue;
                const int sourceRow = std::min(glyph.height - 1, static_cast<int>(row / glyph.scale));
                for (int col = 0; col < w; col++) {
                    const int x = originX + left + col;
                    if (x < 0 || x >= width) continue;
                    const int sourceCol = std::min(glyph.width - 1, static_cast<int>(col / glyph.scale));
                    const float a = pixels[(static_cast<size_t>(sourceRow) * glyph.width + sourceCol) * 4 + 3] / 255.0f;
                    float& out = coverage[static_cast<size_t>(y) * width + x];
                    out += a * (1 - out);
                }
            }
        });
        glBindTexture(GL_TEXTURE_2D, 0);
    }

    /// The outline of `text`'s glyphs, `strokeWidth` px wide and centred on
    /// the glyph edges (-webkit-text-stroke), drawn with FreeType's stroker.
    /// Advances are the plain glyphs', so it lines up with drawText.
    void drawTextStroke(const std::string& text, float x, float y, uint8_t red, uint8_t green, uint8_t blue,
                        uint8_t alpha, float strokeWidth, float letterSpacing = 0, float wordSpacing = 0) {
        if (!face_ || strokeWidth <= 0 || alpha == 0) return;
        GLboolean texEnabled, blendEnabled;
        glGetBooleanv(GL_TEXTURE_2D, &texEnabled);
        glGetBooleanv(GL_BLEND, &blendEnabled);
        glEnable(GL_TEXTURE_2D);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        for (size_t i = 0; i < text.size();) {
            uint32_t c = nextCodepoint(text, i);
            if (c == ' ') { x += spaceAdvance() + letterSpacing + wordSpacing; continue; }
            const Glyph* plain = glyphFor(c);
            if (!plain) continue;
            const Glyph* outline = strokeGlyphFor(c, strokeWidth);
            if (outline && outline->textureId) {
                float xpos = std::round(x + outline->bearingX), ypos = std::round(y) - outline->bearingY;
                glBindTexture(GL_TEXTURE_2D, outline->textureId);
                glColor4ub(red, green, blue, alpha);
                glBegin(GL_QUADS);
                glTexCoord2f(0, 0); glVertex2f(xpos, ypos);
                glTexCoord2f(1, 0); glVertex2f(xpos + outline->width, ypos);
                glTexCoord2f(1, 1); glVertex2f(xpos + outline->width, ypos + outline->height);
                glTexCoord2f(0, 1); glVertex2f(xpos, ypos + outline->height);
                glEnd();
            }
            x += plain->advance + letterSpacing;
        }
        glBindTexture(GL_TEXTURE_2D, 0);
        if (!texEnabled) glDisable(GL_TEXTURE_2D);
        if (!blendEnabled) glDisable(GL_BLEND);
    }

    /// Calls `f(glyph)` for each glyph of `text` in order (nullptr for a space),
    /// emoji sequences shaped into their ligatures
    template <typename F>
    void eachGlyph(const std::string& text, F f) {
        for (size_t i = 0; i < text.size();) {
            const size_t start = i;
            uint32_t c = nextCodepoint(text, i);
            if (needsShaping(c)) {
                // The run of this script: shaped as one (marks, conjuncts,
                // joining forms, reordering), spaces and joiners inside it
                size_t end = i, scan = i;
                while (scan < text.size()) {
                    size_t next = scan;
                    uint32_t d = nextCodepoint(text, next);
                    if (needsShaping(d)) end = next;
                    else if (!staysInRun(d)) break;
                    scan = next;
                }
                if (shapeRun(c, text.substr(start, end - start), f)) {
                    i = end;
                    continue;
                }
            }
            if (c == ' ') { f(nullptr); continue; }
            const bool emoji = wantsEmoji(c, text, i) && emojiFace();
            if (!emoji && FT_Get_Char_Index(face_, c)) {
                // A word of this font's letters: shaped, for its kerning and
                // ligatures (Chrome shapes all text)
                size_t end = i;
                while (end < text.size()) {
                    size_t next = end;
                    uint32_t d = nextCodepoint(text, next);
                    if (d == ' ' || needsShaping(d) || !FT_Get_Char_Index(face_, d) ||
                        (wantsEmoji(d, text, next) && emojiFace()))
                        break;
                    end = next;
                }
                if (end > i && shapeRun(c, text.substr(start, end - start), f)) {
                    i = end;
                    continue;
                }
            }
            if (emoji) {
                size_t j = i;
                std::vector<const Glyph*> seq = emojiSequence(c, text, j);
                if (!seq.empty()) {
                    i = j;
                    for (const Glyph* g : seq) if (g) f(g);
                    continue;
                }
            }
            if (const Glyph* g = glyphFor(c)) f(g);
        }
    }

    // Measure text width, with the same spacing as drawText
    float measureText(const std::string& text, float letterSpacing = 0, float wordSpacing = 0) {
        const TextMeasure m = measure(text);
        return m.advance + (m.glyphs + m.spaces) * letterSpacing + m.spaces * wordSpacing;
    }
    
    int getLineHeight() const { return (int)(size_ * 1.2f); }
    const std::string& path() const { return path_; }

    /// The face's ascent, descent and line gap at `size` px, each rounded to
    /// whole pixels as Chrome rounds them: hhea's values (FreeType's
    /// ascender/descender/height), or OS/2's typo ones when the font sets
    /// USE_TYPO_METRICS. False for a face without them.
    bool verticalMetrics(float size, float& ascent, float& descent, float& lineGap) const {
        if (!face_ || !FT_IS_SCALABLE(face_) || face_->units_per_EM == 0) return false;
        float a = face_->ascender, d = -face_->descender, g = face_->height - (face_->ascender - face_->descender);
        auto* os2 = static_cast<TT_OS2*>(FT_Get_Sfnt_Table(face_, FT_SFNT_OS2));
        if (os2 && os2->version != 0xFFFF && (os2->fsSelection & (1 << 7))) {
            a = os2->sTypoAscender;
            d = -os2->sTypoDescender;
            g = os2->sTypoLineGap;
        }
        const float scale = size / face_->units_per_EM;
        ascent = std::round(a * scale);
        descent = std::round(d * scale);
        lineGap = std::max(0.0f, std::round(g * scale));
        return ascent + descent > 0;
    }
    int getSize() const { return size_; }
    /// How many glyphs have been rendered so far
    size_t renderedGlyphs() const { return glyphs_.size() + shapedGlyphs_.size() + strokeGlyphs_.size(); }

private:
    /// A text without letter and word spacing: how wide, and what takes some
    struct TextMeasure {
        float advance = 0;
        int glyphs = 0, spaces = 0;
    };
    /// Kept by text: a page measures the same words at each layout, and
    /// shaping them takes most of its time
    TextMeasure measure(const std::string& text) {
        constexpr size_t kLongest = 64, kMost = 4096;
        const bool keep = text.size() <= kLongest;
        if (keep) {
            if (auto it = measured_.find(text); it != measured_.end()) return it->second;
        }
        TextMeasure m;
        eachGlyph(text, [&](const Glyph* glyph) {
            m.advance += glyph ? glyph->advance : spaceAdvance();
            ++(glyph ? m.glyphs : m.spaces);
        });
        if (keep) {
            if (measured_.size() >= kMost) measured_.clear();
            measured_.emplace(text, m);
        }
        return m;
    }

    /// Calls f(glyph, left, top, width, height) for each glyph with ink, its
    /// place in whole px from the text's start on the baseline (as drawText
    /// puts it)
    template <typename F>
    void eachPlacedGlyph(const std::string& text, float letterSpacing, float wordSpacing, F f) {
        if (!face_) return;
        float x = 0;
        eachGlyph(text, [&](const Glyph* glyph) {
            if (!glyph) { x += spaceAdvance() + letterSpacing + wordSpacing; return; }
            if (glyph->textureId && glyph->width > 0 && glyph->height > 0) {
                f(*glyph, static_cast<int>(std::lround(x + glyph->bearingX * glyph->scale)),
                  static_cast<int>(std::lround(-glyph->bearingY * glyph->scale)),
                  static_cast<int>(std::lround(glyph->width * glyph->scale)),
                  static_cast<int>(std::lround(glyph->height * glyph->scale)));
            }
            x += glyph->advance + letterSpacing;
        });
    }

    /// The next character of UTF-8 `text` at `i` (advanced past it); a
    /// broken sequence gives U+FFFD and moves one byte
    static uint32_t nextCodepoint(const std::string& text, size_t& i) {
        unsigned char lead = static_cast<unsigned char>(text[i]);
        int extra = lead < 0x80 ? 0 : (lead >> 5) == 0x6 ? 1 : (lead >> 4) == 0xE ? 2 : (lead >> 3) == 0x1E ? 3 : -1;
        if (extra == 0) {
            i++;
            return lead;
        }
        if (extra < 0 || i + extra >= text.size()) {
            i++;
            return 0xFFFD;
        }
        uint32_t c = lead & (0x3F >> extra);
        for (int k = 1; k <= extra; k++) {
            unsigned char b = static_cast<unsigned char>(text[i + k]);
            if ((b & 0xC0) != 0x80) {
                i++;
                return 0xFFFD;
            }
            c = (c << 6) | (b & 0x3F);
        }
        i += extra + 1;
        return c;
    }

    float spaceAdvance() const { return spaceAdvance_ > 0 ? spaceAdvance_ : size_ * 0.3f; }
    /// How far synthetic bold thickens strokes, in pixels
    int emboldenPx() const { return std::max(1, size_ / 24); }

    /// Characters of scripts that need shaping: their glyphs depend on their
    /// neighbours (Unicode chapters 9-16: South and Southeast Asian scripts,
    /// Arabic, Hebrew, Syriac, Thaana, Tibetan, Mongolian)
    static bool needsShaping(uint32_t c) {
        return (c >= 0x0590 && c <= 0x08FF) || (c >= 0x0900 && c <= 0x0DFF) || (c >= 0x0E00 && c <= 0x0FFF) ||
               (c >= 0x1000 && c <= 0x109F) || (c >= 0x1780 && c <= 0x18AF) || (c >= 0x1900 && c <= 0x1AAF) ||
               (c >= 0x1B00 && c <= 0x1C4F) || (c >= 0xA800 && c <= 0xA8FF) || (c >= 0xA980 && c <= 0xAAFF) ||
               (c >= 0xFB1D && c <= 0xFDFF) || (c >= 0xFE70 && c <= 0xFEFF) || (c >= 0x11000 && c <= 0x111FF);
    }

    /// Characters that do not end a shaped run between two of its letters:
    /// spaces (Arabic words are shaped with their spaces), joiners and
    /// combining marks
    static bool staysInRun(uint32_t c) {
        return c == ' ' || c == 0xA0 || c == 0x200C || c == 0x200D || c == 0x25CC || (c >= 0x0300 && c <= 0x036F);
    }

    /// The HarfBuzz font of one of our faces, made once
    hb_font_t* hbFontFor(FT_Face face) {
        auto it = hbFonts_.find(face);
        if (it != hbFonts_.end()) return it->second;
        hb_font_t* font = hb_ft_font_create_referenced(face);
        hb_ft_font_set_load_flags(font, FT_LOAD_DEFAULT | FT_LOAD_NO_HINTING);
        return hbFonts_[face] = font;
    }

    /// Shapes one run with the face that has its first letter (this font
    /// first) and calls `f` with each glyph, its advance and mark offsets as
    /// HarfBuzz placed them. An RTL run comes out in visual order. False when
    /// no font has the letter (the caller draws it as it can).
    template <typename F>
    bool shapeRun(uint32_t first, const std::string& run, F& f) {
        FT_Face face = FT_Get_Char_Index(face_, first) ? face_ : faceWith(first);
        if (!face) return false;
        if (!hbBuffer_) hbBuffer_ = hb_buffer_create();
        hb_buffer_clear_contents(hbBuffer_);
        hb_buffer_add_utf8(hbBuffer_, run.data(), static_cast<int>(run.size()), 0, static_cast<int>(run.size()));
        hb_buffer_guess_segment_properties(hbBuffer_);
        hb_shape(hbFontFor(face), hbBuffer_, nullptr, 0);
        unsigned int count = 0;
        const hb_glyph_info_t* infos = hb_buffer_get_glyph_infos(hbBuffer_, &count);
        const hb_glyph_position_t* positions = hb_buffer_get_glyph_positions(hbBuffer_, &count);
        const int faceSlot = faceSlotOf(face);
        const int bold = syntheticBold_ ? emboldenPx() : 0;
        // Advances as HarfBuzz gives them (unhinted 26.6), kept fractional
        for (unsigned int k = 0; k < count; k++) {
            const Glyph* cached = shapedGlyph(face, faceSlot, infos[k].codepoint);
            Glyph placed = cached ? *cached : Glyph();
            placed.bearingX += static_cast<int>(std::lround(positions[k].x_offset / 64.0));
            placed.bearingY += static_cast<int>(std::lround(positions[k].y_offset / 64.0));
            placed.advance = positions[k].x_advance / 64.0f + (positions[k].x_advance > 0 ? bold : 0);
            f(&placed);
        }
        return true;
    }

    /// 0 for this font, 1 + n for fallbacks_[n]
    int faceSlotOf(FT_Face face) const {
        if (face == face_) return 0;
        for (size_t n = 0; n < fallbacks_.size(); n++)
            if (fallbacks_[n] == face) return static_cast<int>(n) + 1;
        return 0;
    }

    /// A glyph of `face` by glyph index (what shaping gives), cached
    const Glyph* shapedGlyph(FT_Face face, int faceSlot, uint32_t index) {
        const uint64_t key = (static_cast<uint64_t>(faceSlot) << 32) | index;
        auto it = shapedGlyphs_.find(key);
        if (it != shapedGlyphs_.end()) return &it->second;
        Glyph glyph;
        renderGlyph(face, index, glyph);
        return &(shapedGlyphs_[key] = glyph);
    }

    /// The glyph for a character: from this font, else from the first
    /// fallback font that has it, else the font's missing-glyph box. Null
    /// for control characters, which draw nothing.
    const Glyph* glyphFor(uint32_t key) {
        uint32_t c = key & ~kEmojiVariant;
        if (c < 32 || c == 0x7F || (c >= 0x80 && c < 0xA0)) return nullptr;
        // Variation selectors and the zero-width joiner shape emoji; alone
        // they draw nothing
        if ((c >= 0xFE00 && c <= 0xFE0F) || c == 0x200D || (c >= 0xE0020 && c <= 0xE007F)) return nullptr;
        c = key;
        auto it = glyphs_.find(c);
        if (it == glyphs_.end()) {
            cacheGlyph(c);
            it = glyphs_.find(c);
            if (it == glyphs_.end()) return nullptr;
        }
        return &it->second;
    }

    /// Fonts tried for characters this one lacks (symbols, scripts it does
    /// not cover), opened at this size the first time one is needed
    FT_Face faceWith(uint32_t c) {
        if (FT_Get_Char_Index(face_, c)) return face_;
        if (!fallbacksLoaded_) {
            fallbacksLoaded_ = true;
            static const char* const kFallbacks[] = {
#ifdef _WIN32
                "C:\\Windows\\Fonts\\seguisym.ttf",
                "C:\\Windows\\Fonts\\arialuni.ttf",
                "C:\\Windows\\Fonts\\msyh.ttc",
                "C:\\Windows\\Fonts\\meiryo.ttc",
                "C:\\Windows\\Fonts\\malgun.ttf",
                "C:\\Windows\\Fonts\\Nirmala.ttf",       // Indic scripts
                "C:\\Windows\\Fonts\\NirmalaS.ttf",
                "C:\\Windows\\Fonts\\arial.ttf",         // Arabic, Hebrew
                "C:\\Windows\\Fonts\\tahoma.ttf",
                "C:\\Windows\\Fonts\\LeelawUI.ttf",      // Thai, Lao, Khmer
                "C:\\Windows\\Fonts\\himalaya.ttf",      // Tibetan
                "C:\\Windows\\Fonts\\mmrtext.ttf",       // Myanmar
#elif defined(__APPLE__)
                "/System/Library/Fonts/Supplemental/Arial Unicode.ttf",
                "/System/Library/Fonts/Apple Symbols.ttf",
                "/System/Library/Fonts/PingFang.ttc",
                "/System/Library/Fonts/Hiragino Sans GB.ttc",
                "/System/Library/Fonts/AppleSDGothicNeo.ttc",
                "/System/Library/Fonts/Kohinoor.ttc",                       // Devanagari
                "/System/Library/Fonts/Supplemental/Devanagari Sangam MN.ttc",
                "/System/Library/Fonts/KohinoorBangla.ttc",
                "/System/Library/Fonts/Supplemental/Tamil Sangam MN.ttc",
                "/System/Library/Fonts/Supplemental/Telugu Sangam MN.ttc",
                "/System/Library/Fonts/Supplemental/Gujarati Sangam MN.ttc",
                "/System/Library/Fonts/Supplemental/Gurmukhi Sangam MN.ttc",
                "/System/Library/Fonts/Supplemental/Kannada Sangam MN.ttc",
                "/System/Library/Fonts/Supplemental/Malayalam Sangam MN.ttc",
                "/System/Library/Fonts/GeezaPro.ttc",                       // Arabic
                "/System/Library/Fonts/SFHebrew.ttf",
                "/System/Library/Fonts/Thonburi.ttc",                       // Thai
#else
                "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                "/usr/share/fonts/TTF/DejaVuSans.ttf",
                "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
                "/usr/share/fonts/noto/NotoSans-Regular.ttf",
                "/usr/share/fonts/truetype/noto/NotoSansSymbols-Regular.ttf",
                "/usr/share/fonts/truetype/noto/NotoSansSymbols2-Regular.ttf",
                "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
                "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
                "/usr/share/fonts/google-noto-cjk/NotoSansCJK-Regular.ttc",
                "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
                "/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc",
                "/usr/share/fonts/wenquanyi/wqy-zenhei/wqy-zenhei.ttc",
                "/usr/share/fonts/opentype/ipafont-gothic/ipag.ttf",
                "/usr/share/fonts/truetype/fonts-japanese-gothic.ttf",
                "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf",
                "/usr/share/fonts/truetype/freefont/FreeSans.ttf",
                "/usr/share/fonts/truetype/unifont/unifont.ttf",
                "/usr/share/fonts/opentype/unifont/unifont.otf",
#endif
                nullptr
            };
            for (int i = 0; kFallbacks[i]; i++) {
                if (path_ == kFallbacks[i] || !fallbackPaths_.insert(std::string(kFallbacks[i]) + "#0").second) continue;
                FT_Face face = nullptr;
                if (NXRender::newFontFace(ft_, kFallbacks[i], 0, &face) == 0) {
                    FT_Set_Pixel_Sizes(face, 0, size_);
                    fallbacks_.push_back(face);
                }
            }
        }
        for (FT_Face face : fallbacks_) {
            if (FT_Get_Char_Index(face, c)) return face;
        }
        return fontconfigFaceWith(c);
    }

    /// The system's best font with `c` (fontconfig), opened at this size and
    /// kept with the fallbacks: Devanagari, Bengali, Tamil, Arabic, Thai, ...
    /// text in a page whose fonts lack it. Asked once per character.
    FT_Face fontconfigFaceWith(uint32_t c) {
#ifdef NXFONT_FONTCONFIG
        if (!fontconfigTried_.insert(c).second || fontconfigTried_.size() > 4096) return nullptr;
        static const bool ready = FcInit() == FcTrue;
        if (!ready) return nullptr;
        FcPattern* pattern = FcPatternCreate();
        FcCharSet* wanted = FcCharSetCreate();
        FcCharSetAddChar(wanted, c);
        FcPatternAddCharSet(pattern, FC_CHARSET, wanted);
        FcPatternAddBool(pattern, FC_SCALABLE, FcTrue);
        FcConfigSubstitute(nullptr, pattern, FcMatchPattern);
        FcDefaultSubstitute(pattern);
        FcResult result = FcResultNoMatch;
        FcPattern* match = FcFontMatch(nullptr, pattern, &result);
        FT_Face found = nullptr;
        FcChar8* file = nullptr;
        FcCharSet* has = nullptr;
        int index = 0;
        if (match && FcPatternGetString(match, FC_FILE, 0, &file) == FcResultMatch &&
            FcPatternGetCharSet(match, FC_CHARSET, 0, &has) == FcResultMatch && FcCharSetHasChar(has, c)) {
            FcPatternGetInteger(match, FC_INDEX, 0, &index);
            const std::string path = reinterpret_cast<const char*>(file);
            if (path != path_ && fallbackPaths_.insert(path + "#" + std::to_string(index)).second) {
                FT_Face face = nullptr;
                if (NXRender::newFontFace(ft_, path, index, &face) == 0) {
                    if (FT_IS_SCALABLE(face)) FT_Set_Pixel_Sizes(face, 0, size_);
                    else if (face->num_fixed_sizes > 0) FT_Select_Size(face, 0);
                    fallbacks_.push_back(face);
                    if (FT_Get_Char_Index(face, c)) found = face;
                }
            }
        }
        if (match) FcPatternDestroy(match);
        FcCharSetDestroy(wanted);
        FcPatternDestroy(pattern);
        return found;
#else
        (void)c;
        return nullptr;
#endif
    }

    /// Characters drawn from the colour emoji font when there is one: those
    /// whose default presentation is emoji (Unicode TR51, Emoji_Presentation),
    /// the pictographs of U+1F000-1FAFF and these in the BMP
    /// Glyph-cache key bit for a character drawn in emoji presentation
    static constexpr uint32_t kEmojiVariant = 0x80000000u;

    static bool isEmoji(uint32_t c) {
        if (c >= 0x1F000 && c <= 0x1FAFF) return true;
        if (c < 0x231A || c > 0x2B55) return false;
        static const uint32_t kRanges[][2] = {
            {0x231A, 0x231B}, {0x23E9, 0x23EC}, {0x23F0, 0x23F0}, {0x23F3, 0x23F3}, {0x25FD, 0x25FE},
            {0x2614, 0x2615}, {0x2648, 0x2653}, {0x267F, 0x267F}, {0x2693, 0x2693}, {0x26A1, 0x26A1},
            {0x26AA, 0x26AB}, {0x26BD, 0x26BE}, {0x26C4, 0x26C5}, {0x26CE, 0x26CE}, {0x26D4, 0x26D4},
            {0x26EA, 0x26EA}, {0x26F2, 0x26F3}, {0x26F5, 0x26F5}, {0x26FA, 0x26FA}, {0x26FD, 0x26FD},
            {0x2705, 0x2705}, {0x270A, 0x270B}, {0x2728, 0x2728}, {0x274C, 0x274C}, {0x274E, 0x274E},
            {0x2753, 0x2755}, {0x2757, 0x2757}, {0x2795, 0x2797}, {0x27B0, 0x27B0}, {0x27BF, 0x27BF},
            {0x2B1B, 0x2B1C}, {0x2B50, 0x2B50}, {0x2B55, 0x2B55},
        };
        for (const auto& r : kRanges)
            if (c >= r[0] && c <= r[1]) return true;
        return false;
    }

    /// The character at `i` asks for emoji presentation: one that has it by
    /// default, or any followed by U+FE0F (VARIATION SELECTOR-16, as in ❤️)
    static bool wantsEmoji(uint32_t c, const std::string& text, size_t next) {
        if (isEmoji(c)) return true;
        return next + 3 <= text.size() && (unsigned char)text[next] == 0xEF &&
               (unsigned char)text[next + 1] == 0xB8 && (unsigned char)text[next + 2] == 0x8F;
    }

    /// The system's colour emoji font, opened once (CBDT/sbix bitmap
    /// strikes, or COLR layers that FreeType renders in colour)
    FT_Face emojiFace() {
        if (emojiLoaded_) return emojiFace_;
        emojiLoaded_ = true;
        static const char* const kEmojiFonts[] = {
#ifdef _WIN32
            "C:\\Windows\\Fonts\\seguiemj.ttf",
#elif defined(__APPLE__)
            "/System/Library/Fonts/Apple Color Emoji.ttc",
#else
            "/usr/share/fonts/truetype/noto/NotoColorEmoji.ttf",
            "/usr/share/fonts/noto/NotoColorEmoji.ttf",
            "/usr/share/fonts/google-noto-emoji/NotoColorEmoji.ttf",
            "/usr/share/fonts/noto-emoji/NotoColorEmoji.ttf",
            "/usr/share/fonts/TTF/NotoColorEmoji.ttf",
            "/usr/share/fonts/truetype/twemoji/TwitterColorEmoji-SVGinOT.ttf",
#endif
            nullptr
        };
        for (int i = 0; kEmojiFonts[i]; i++) {
            FT_Face face = nullptr;
            if (NXRender::newFontFace(ft_, kEmojiFonts[i], 0, &face) != 0) continue;
            if (FT_HAS_FIXED_SIZES(face) && !FT_IS_SCALABLE(face)) {
                // Bitmap strikes: the one closest above the text size
                int best = 0;
                for (int k = 0; k < face->num_fixed_sizes; k++) {
                    int h = face->available_sizes[k].height, bh = face->available_sizes[best].height;
                    if ((h >= size_ && (bh < size_ || h < bh)) || (bh < size_ && h > bh)) best = k;
                }
                FT_Select_Size(face, best);
            } else {
                FT_Set_Pixel_Sizes(face, 0, size_);
            }
            emojiFace_ = face;
            break;
        }
        return emojiFace_;
    }

    /// A colour emoji glyph: its BGRA (premultiplied) bitmap as a straight
    /// RGBA texture, scaled to the text size. False when there is none.
    bool cacheColorGlyph(uint32_t c) {
        FT_Face face = emojiFace();
        FT_UInt index = face ? FT_Get_Char_Index(face, c) : 0;
        if (!index) return false;
        return cacheColorGlyphIndex(index, c | kEmojiVariant);
    }

    /// The emoji font's glyph `index` as a colour glyph, cached under `key`
    bool cacheColorGlyphIndex(FT_UInt index, uint32_t key) {
        FT_Face face = emojiFace();
        if (!face || FT_Load_Glyph(face, index, FT_LOAD_COLOR | FT_LOAD_RENDER)) return false;
        FT_GlyphSlot slot = face->glyph;
        FT_Bitmap& bitmap = slot->bitmap;
        if (bitmap.pixel_mode != FT_PIXEL_MODE_BGRA || !bitmap.buffer || bitmap.width == 0) return false;
        Glyph glyph;
        glyph.color = true;
        glyph.width = (int)bitmap.width;
        glyph.height = (int)bitmap.rows;
        glyph.bearingX = slot->bitmap_left;
        glyph.bearingY = slot->bitmap_top;
        // A strike drawn at about the text's em, as other browsers size emoji
        float strike = face->size->metrics.y_ppem > 0 ? (float)face->size->metrics.y_ppem : (float)glyph.height;
        glyph.scale = std::min(1.0f, (float)size_ * 1.15f / strike);
        glyph.advance = (int)std::lround((slot->advance.x >> 6) * glyph.scale);
        std::vector<uint8_t> rgba((size_t)glyph.width * glyph.height * 4);
        for (int row = 0; row < glyph.height; row++) {
            const uint8_t* src = bitmap.buffer + (size_t)row * bitmap.pitch;
            for (int col = 0; col < glyph.width; col++) {
                uint8_t b = src[col * 4], g = src[col * 4 + 1], r = src[col * 4 + 2], a = src[col * 4 + 3];
                uint8_t* d = &rgba[((size_t)row * glyph.width + col) * 4];
                d[0] = a ? (uint8_t)std::min(255, r * 255 / a) : 0;
                d[1] = a ? (uint8_t)std::min(255, g * 255 / a) : 0;
                d[2] = a ? (uint8_t)std::min(255, b * 255 / a) : 0;
                d[3] = a;
            }
        }
        glGenTextures(1, &glyph.textureId);
        glBindTexture(GL_TEXTURE_2D, glyph.textureId);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, glyph.width, glyph.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glBindTexture(GL_TEXTURE_2D, 0);
        glyphs_[key] = glyph;
        return true;
    }

    /// Cache key for a glyph of the emoji font by index (after ligatures)
    static constexpr uint32_t kEmojiGlyphIndex = 0x40000000u;

    const Glyph* emojiGlyphByIndex(FT_UInt index) {
        uint32_t key = kEmojiGlyphIndex | index;
        auto it = glyphs_.find(key);
        if (it == glyphs_.end()) {
            if (!cacheColorGlyphIndex(index, key)) glyphs_[key] = Glyph();  // remember the miss
            it = glyphs_.find(key);
        }
        return &it->second;
    }

    // -------------------------------------------------------------------------
    // Emoji sequences: skin tones, flags, ZWJ families and keycaps are
    // ligatures in the emoji font (OpenType GSUB lookup type 4, possibly in
    // type 7 extensions). They are read once and applied to each sequence.
    // -------------------------------------------------------------------------

    struct Ligature {
        std::vector<uint16_t> rest;  // the components after the first
        uint16_t glyph = 0;
    };

    static uint16_t be16(const std::vector<uint8_t>& t, size_t at) {
        return at + 1 < t.size() ? (uint16_t)((t[at] << 8) | t[at + 1]) : 0;
    }
    static uint32_t be32(const std::vector<uint8_t>& t, size_t at) {
        return ((uint32_t)be16(t, at) << 16) | be16(t, at + 2);
    }

    /// The glyphs an OpenType coverage table lists, in coverage-index order
    static std::vector<uint16_t> coverageGlyphs(const std::vector<uint8_t>& t, size_t at) {
        std::vector<uint16_t> out;
        uint16_t format = be16(t, at);
        if (format == 1) {
            uint16_t n = be16(t, at + 2);
            for (uint16_t i = 0; i < n; i++) out.push_back(be16(t, at + 4 + 2 * i));
        } else if (format == 2) {
            uint16_t n = be16(t, at + 2);
            for (uint16_t i = 0; i < n; i++) {
                size_t r = at + 4 + 6 * i;
                uint16_t first = be16(t, r), last = be16(t, r + 2), startIndex = be16(t, r + 4);
                if (last < first || last - first > 0x4000) continue;
                if (out.size() < (size_t)startIndex + (last - first + 1)) out.resize((size_t)startIndex + (last - first + 1));
                for (uint32_t g = first; g <= last; g++) out[startIndex + (g - first)] = (uint16_t)g;
            }
        }
        return out;
    }

    void loadEmojiLigatures() {
        if (ligaturesLoaded_) return;
        ligaturesLoaded_ = true;
        FT_Face face = emojiFace();
        if (!face) return;
        FT_ULong length = 0;
        if (FT_Load_Sfnt_Table(face, TTAG_GSUB, 0, nullptr, &length) || length < 10) return;
        std::vector<uint8_t> t(length);
        if (FT_Load_Sfnt_Table(face, TTAG_GSUB, 0, t.data(), &length)) return;
        size_t lookupList = be16(t, 8);
        uint16_t lookups = be16(t, lookupList);
        for (uint16_t l = 0; l < lookups; l++) {
            size_t lookup = lookupList + be16(t, lookupList + 2 + 2 * l);
            uint16_t type = be16(t, lookup), subtables = be16(t, lookup + 4);
            for (uint16_t k = 0; k < subtables; k++) {
                size_t sub = lookup + be16(t, lookup + 6 + 2 * k);
                uint16_t subType = type;
                if (type == 7) {  // extension: the real subtable is further away
                    subType = be16(t, sub + 2);
                    sub += be32(t, sub + 4);
                }
                if (subType != 4 || be16(t, sub) != 1 || sub >= t.size()) continue;
                std::vector<uint16_t> firsts = coverageGlyphs(t, sub + be16(t, sub + 2));
                uint16_t sets = be16(t, sub + 4);
                for (uint16_t i = 0; i < sets && i < firsts.size(); i++) {
                    size_t set = sub + be16(t, sub + 6 + 2 * i);
                    uint16_t count = be16(t, set);
                    for (uint16_t j = 0; j < count; j++) {
                        size_t lig = set + be16(t, set + 2 + 2 * j);
                        Ligature L;
                        L.glyph = be16(t, lig);
                        uint16_t components = be16(t, lig + 2);
                        for (uint16_t c = 1; c < components; c++) L.rest.push_back(be16(t, lig + 4 + 2 * (c - 1)));
                        ligatures_[firsts[i]].push_back(std::move(L));
                    }
                }
            }
        }
    }

    /// Glyph indices for a sequence of glyphs, with the font's ligatures
    /// applied left to right, the longest match first
    std::vector<uint16_t> applyLigatures(std::vector<uint16_t> glyphs) {
        loadEmojiLigatures();
        for (size_t i = 0; i < glyphs.size();) {
            auto it = ligatures_.find(glyphs[i]);
            const Ligature* best = nullptr;
            if (it != ligatures_.end()) {
                for (const Ligature& L : it->second) {
                    if (L.rest.empty() || i + 1 + L.rest.size() > glyphs.size()) continue;
                    if (!std::equal(L.rest.begin(), L.rest.end(), glyphs.begin() + (long)i + 1)) continue;
                    if (!best || L.rest.size() > best->rest.size()) best = &L;
                }
            }
            if (!best) { i++; continue; }
            // Replace the matched run and look again here: a ligature's result
            // can start a longer one (ZWJ families are built up that way)
            glyphs.erase(glyphs.begin() + (long)i + 1, glyphs.begin() + (long)(i + 1 + best->rest.size()));
            glyphs[i] = best->glyph;
        }
        return glyphs;
    }

    static bool isRegionalIndicator(uint32_t c) { return c >= 0x1F1E6 && c <= 0x1F1FF; }
    static bool isSkinTone(uint32_t c) { return c >= 0x1F3FB && c <= 0x1F3FF; }

    /// An emoji sequence starting with `first` (its following characters
    /// read from `text` at `i`, which moves past them): its glyphs after the
    /// font's ligatures. Empty when the emoji font lacks the first character.
    std::vector<const Glyph*> emojiSequence(uint32_t first, const std::string& text, size_t& i) {
        FT_Face face = emojiFace();
        std::vector<uint16_t> gids;
        auto add = [&](uint32_t c) {
            if (FT_UInt g = FT_Get_Char_Index(face, c)) gids.push_back((uint16_t)g);
        };
        add(first);
        if (gids.empty()) return {};
        bool flag = isRegionalIndicator(first);
        size_t j = i;
        while (j < text.size()) {
            size_t k = j;
            uint32_t c = nextCodepoint(text, k);
            bool part = false;
            if (flag) {
                part = isRegionalIndicator(c);
                flag = false;
            } else if (c == 0xFE0F || c == 0x20E3 || isSkinTone(c) || (c >= 0xE0020 && c <= 0xE007F)) {
                part = true;
            } else if (c == 0x200D && k < text.size()) {
                // A joiner and the character after it
                add(c);
                j = k;
                c = nextCodepoint(text, k);
                part = true;
            }
            if (!part) break;
            if (c != 0xFE0F) add(c);
            j = k;
        }
        i = j;
        std::vector<const Glyph*> out;
        for (uint16_t g : applyLigatures(gids)) out.push_back(emojiGlyphByIndex(g));
        return out;
    }

    void cacheGlyph(uint32_t c) {
        if (!face_) return;
        if (c & kEmojiVariant) {
            // A colour glyph, else the plain one
            if (cacheColorGlyph(c & ~kEmojiVariant)) return;
            const Glyph* plain = glyphFor(c & ~kEmojiVariant);
            if (plain) glyphs_[c] = *plain;
            return;
        }
        
        // A character no font has shows the missing-glyph box rather than
        // vanishing
        FT_Face face = faceWith(c);
        const FT_UInt index = face ? FT_Get_Char_Index(face, c) : 0;
        Glyph glyph;
        if (!renderGlyph(face ? face : face_, index, glyph)) return;
        glyphs_[c] = glyph;
    }

    /// Glyph `index` of `face` rendered into a texture, with the synthetic
    /// bold and italic of this font. False when FreeType cannot load it.
    bool renderGlyph(FT_Face face, FT_UInt index, Glyph& glyph) {
        bool synthetic = syntheticBold_ || syntheticItalic_;
        FT_Int32 flags = synthetic ? (FT_LOAD_DEFAULT | FT_LOAD_NO_BITMAP) : FT_LOAD_RENDER;
        if (FT_Load_Glyph(face, index, flags)) return false;

        FT_GlyphSlot slot = face->glyph;
        if (synthetic && slot->format == FT_GLYPH_FORMAT_OUTLINE) {
            if (syntheticItalic_) {
                FT_Matrix shear = {0x10000, 0x0366A, 0, 0x10000};  // about 12 degrees
                FT_Outline_Transform(&slot->outline, &shear);
            }
            if (syntheticBold_) {
                FT_Pos strength = emboldenPx() * 64;
                FT_Outline_Embolden(&slot->outline, strength);
                slot->advance.x += strength;
            }
        }
        if (slot->format != FT_GLYPH_FORMAT_BITMAP && FT_Render_Glyph(slot, FT_RENDER_MODE_NORMAL)) return false;
        FT_Bitmap& bitmap = slot->bitmap;

        glyph.width = bitmap.width;
        glyph.height = bitmap.rows;
        glyph.bearingX = slot->bitmap_left;
        glyph.bearingY = slot->bitmap_top;
        // The unhinted advance (16.16), with synthetic bold's extra width
        glyph.advance = slot->linearHoriAdvance / 65536.0f + (synthetic && syntheticBold_ ? emboldenPx() : 0);

        if (glyph.width > 0 && glyph.height > 0 && bitmap.buffer) {
            // White RGBA with the glyph's coverage as alpha: tinted when drawn
            std::vector<uint8_t> rgbaData(static_cast<size_t>(glyph.width) * glyph.height * 4, 255);
            for (int row = 0; row < glyph.height; row++) {
                for (int col = 0; col < glyph.width; col++) {
                    rgbaData[(static_cast<size_t>(row) * glyph.width + col) * 4 + 3] = bitmap.buffer[row * bitmap.pitch + col];
                }
            }
            glGenTextures(1, &glyph.textureId);
            glBindTexture(GL_TEXTURE_2D, glyph.textureId);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, glyph.width, glyph.height, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                         rgbaData.data());
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glBindTexture(GL_TEXTURE_2D, 0);
        }
        return true;
    }
    
    FT_Library ft_;
    FT_Face face_;
    int size_;
    std::string path_;
    std::unordered_map<uint32_t, Glyph> glyphs_;
    std::unordered_map<uint64_t, Glyph> strokeGlyphs_;  // (codepoint, width in 1/4 px)

    /// The stroked outline of one glyph as a coverage texture
    const Glyph* strokeGlyphFor(uint32_t c, float strokeWidth) {
        const uint32_t quarterPx = static_cast<uint32_t>(std::lround(std::min(strokeWidth, 64.0f) * 4));
        const uint64_t key = (static_cast<uint64_t>(c) << 16) | quarterPx;
        auto it = strokeGlyphs_.find(key);
        if (it != strokeGlyphs_.end()) return &it->second;
        Glyph& glyph = strokeGlyphs_[key];
        FT_Face face = faceWith(c);
        if (!face || FT_Load_Char(face, c, FT_LOAD_DEFAULT | FT_LOAD_NO_BITMAP)) return &glyph;
        if (face->glyph->format != FT_GLYPH_FORMAT_OUTLINE) return &glyph;
        FT_Glyph ftGlyph = nullptr;
        if (FT_Get_Glyph(face->glyph, &ftGlyph)) return &glyph;
        FT_Stroker stroker = nullptr;
        if (FT_Stroker_New(ft_, &stroker) == 0) {
            FT_Stroker_Set(stroker, static_cast<FT_Fixed>(quarterPx * 8),  // radius: half the width, 26.6
                           FT_STROKER_LINECAP_ROUND, FT_STROKER_LINEJOIN_ROUND, 0);
            if (FT_Glyph_Stroke(&ftGlyph, stroker, 1) == 0 &&
                FT_Glyph_To_Bitmap(&ftGlyph, FT_RENDER_MODE_NORMAL, nullptr, 1) == 0) {
                auto* bitmapGlyph = reinterpret_cast<FT_BitmapGlyph>(ftGlyph);
                const FT_Bitmap& bitmap = bitmapGlyph->bitmap;
                glyph.width = bitmap.width;
                glyph.height = bitmap.rows;
                glyph.bearingX = bitmapGlyph->left;
                glyph.bearingY = bitmapGlyph->top;
                if (glyph.width > 0 && glyph.height > 0 && bitmap.buffer) {
                    std::vector<uint8_t> rgba(static_cast<size_t>(glyph.width) * glyph.height * 4, 255);
                    for (int row = 0; row < glyph.height; row++)
                        for (int col = 0; col < glyph.width; col++)
                            rgba[(static_cast<size_t>(row) * glyph.width + col) * 4 + 3] = bitmap.buffer[row * bitmap.pitch + col];
                    glGenTextures(1, &glyph.textureId);
                    glBindTexture(GL_TEXTURE_2D, glyph.textureId);
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, glyph.width, glyph.height, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                                 rgba.data());
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    glBindTexture(GL_TEXTURE_2D, 0);
                }
            }
            FT_Stroker_Done(stroker);
        }
        FT_Done_Glyph(ftGlyph);
        return &glyph;
    }
    std::unordered_map<std::string, TextMeasure> measured_;
    std::vector<FT_Face> fallbacks_;
    std::unordered_set<std::string> fallbackPaths_;  // "path#index" already open
    std::unordered_set<uint32_t> fontconfigTried_;   // characters fontconfig was asked for
    std::unordered_map<uint64_t, Glyph> shapedGlyphs_;  // (face slot, glyph index)
    std::unordered_map<FT_Face, hb_font_t*> hbFonts_;
    hb_buffer_t* hbBuffer_ = nullptr;
    bool fallbacksLoaded_ = false;
    FT_Face emojiFace_ = nullptr;
    bool emojiLoaded_ = false;
    std::unordered_map<uint16_t, std::vector<Ligature>> ligatures_;
    bool ligaturesLoaded_ = false;
    bool syntheticBold_ = false;
    bool syntheticItalic_ = false;
    float spaceAdvance_ = 0;
    std::shared_ptr<const std::vector<uint8_t>> memory_;  // a memory face's bytes
};

// FontManager - manages multiple fonts
class FontManager {
public:
    static FontManager& instance() {
        static FontManager inst;
        return inst;
    }
    
    bool loadFont(const std::string& name, const std::string& path, int size = 16) {
        auto font = std::make_unique<Font>();
        if (!font->load(path, size)) {
            return false;
        }
        Font* loaded = fonts_.put(name, std::move(font));
        if (!defaultFont_) defaultFont_ = loaded;
        return true;
    }
    
    Font* getFont(const std::string& name) {
        auto* cached = fonts_.find(name);
        return cached ? cached->get() : nullptr;
    }
    
    Font* defaultFont() { return defaultFont_; }
    
    // Try common system fonts with specific key and size
    bool loadSystemFont(const std::string& key, int size) {
        const char* paths[] = {
#ifdef _WIN32
            "C:\\Windows\\Fonts\\segoeui.ttf",
            "C:\\Windows\\Fonts\\arial.ttf",
            "C:\\Windows\\Fonts\\tahoma.ttf",
            "C:\\Windows\\Fonts\\verdana.ttf",
            "C:\\Windows\\Fonts\\calibri.ttf",
#elif defined(__APPLE__)
            "/System/Library/Fonts/Helvetica.ttc",
            "/System/Library/Fonts/Supplemental/Arial.ttf",
            "/Library/Fonts/Arial.ttf",
            "/System/Library/Fonts/Geneva.ttf",
#else
            "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
            "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
            "/usr/share/fonts/truetype/ubuntu/Ubuntu-R.ttf",
            "/usr/share/fonts/TTF/DejaVuSans.ttf",
            "/usr/share/fonts/noto/NotoSans-Regular.ttf",
            "/usr/share/fonts/truetype/freefont/FreeSans.ttf",
#endif
            nullptr
        };
        
        for (int i = 0; paths[i]; i++) {
            if (loadFont(key, paths[i], size)) {
                return true;
            }
        }
        // Be quiet on failure as we might try multiple paths
        return false;
    }

    // Legacy compatibility (loads to "default")
    bool loadSystemFont(int size = 14) {
        bool ok = loadSystemFont("default", size);
        if (!ok) std::cerr << "[NxFont] No system font found!\n";
        return ok;
    }
    
    /// The font for CSS text: `families` is the font-family list, matched
    /// against the installed fonts; a weight of 600 or more is bold. A family
    /// with no bold or italic face is drawn emboldened or slanted. Text whose
    /// families aren't installed uses the system font (in the wanted style).
    /// `axes` (may be null): font-stretch and the axes of a variable font.
    Font* getFontFor(const std::string& families, int weight, bool italic, int size,
                     const Zepra::Fonts::FontAxes* axes = nullptr) {
        // The page's @font-face fonts changed: what a family maps to may have too
        uint64_t generation = Zepra::Fonts::FontManager::instance().webFontGeneration();
        if (generation != webFontGeneration_) {
            styled_.clear();
            faces_.clear();
            webFontGeneration_ = generation;
        }
        std::string key = families + '\x1f' + std::to_string(weight) + (italic ? "i" : "n") + std::to_string(size);
        if (axes) key += '\x1f' + axes->key;
        // The page of a frame has web fonts of its own
        if (const uint64_t set = Zepra::Fonts::FontManager::instance().webFontSet()) key += '\x1e' + std::to_string(set);
        if (auto* cached = styled_.find(key)) return *cached ? cached->get() : getSystemFont(size);

        bool bold = weight >= 600;
        auto& registry = Zepra::Fonts::FontManager::instance();
        const float stretch = axes ? axes->stretch : 100;
        const auto* reg = registry.match(families, weight, italic, stretch);
        // No family of the list is installed: the font of the initial
        // font-family (sans-serif, html's in the UA style sheet)
        if (!reg) reg = registry.match("sans-serif", weight, italic);
        std::shared_ptr<Font> font;
        if (reg) {
            const NXRender::FontVariations variations =
                Zepra::Fonts::fontVariationsFor(*reg, weight, italic, axes, static_cast<float>(size));
            auto embolden = [&](const NXRender::FontAxisInfo& face) { return Zepra::Fonts::needsSyntheticBold(*reg, weight, face); };
            const bool slant = italic && !reg->italic;
            // All that load() below is given. (Whether it emboldens depends on
            // the axes of the file too, which are the same for the same file.)
            std::string face = reg->data ? "data:" + std::to_string(reinterpret_cast<uintptr_t>(reg->data.get())) : reg->path;
            face += '\x1f' + std::to_string(size) + (reg->isWebFont() ? "w" : "f") + (embolden({}) ? "b" : "n") + (slant ? "i" : "n");
            for (const NXRender::FontVariation& v : variations) face += '\x1f' + std::to_string(v.tag) + '=' + std::to_string(v.value);
            font = sharedFace(face, [&](Font& f) {
                return reg->data ? f.loadMemory(reg->data, reg->displayName, size, variations, slant, embolden)
                                 : f.load(reg->path, size, variations, slant, embolden);
            });
        }
        if (!font && (bold || italic)) {
            // The system font, emboldened or slanted
            Font* system = getSystemFont(size);
            if (system && !system->path().empty()) {
                font = sharedFace(system->path() + '\x1f' + std::to_string(size) + "s" + (bold ? "b" : "n") + (italic ? "i" : "n"),
                                  [&](Font& f) { return f.load(system->path(), size, bold, italic); });
            }
        }
        Font* result = styled_.put(key, std::move(font));  // null: use the system font
        return result ? result : getSystemFont(size);
    }

    // Get or load system font of specific size
    Font* getSystemFont(int size) {
        std::string key = "sys_" + std::to_string(size);
        if (auto* cached = fonts_.find(key)) return cached->get();

        if (loadSystemFont(key, size)) return fonts_.find(key)->get();

        // Fallback to default if size load fails
        return defaultFont_;
    }

    /// Closed pages leave their fonts behind, each with a texture per glyph.
    /// dropUnusedFonts() frees those no text has asked for since the last
    /// markFonts(); an open page that needs one again loads it again. Needs the
    /// GL context, and no draw pending.
    void markFonts() { fonts_.mark(); styled_.mark(); }
    size_t dropUnusedFonts() {
        fonts_.find("default");  // defaultFont_ points at it
        const size_t dropped = fonts_.dropUnused() + styled_.dropUnused();
        std::erase_if(faces_, [](const auto& face) { return face.second.expired(); });
        return dropped;
    }

    /// How many fonts getFontFor() has loaded and still keeps
    size_t styledFaces() const {
        return static_cast<size_t>(std::count_if(faces_.begin(), faces_.end(), [](const auto& face) { return !face.second.expired(); }));
    }
    
private:
    FontManager() = default;

    /// The font of one face in one size and look: the one some other
    /// font-family list already uses, else a new one from `load`. Null when
    /// it cannot be loaded.
    template <typename Load>
    std::shared_ptr<Font> sharedFace(const std::string& key, Load load) {
        if (auto it = faces_.find(key); it != faces_.end())
            if (auto font = it->second.lock()) return font;
        auto font = std::make_shared<Font>();
        if (!load(*font)) return nullptr;
        faces_[key] = font;
        return font;
    }

    ZepraBrowser::StampedCache<Font> fonts_;
    Font* defaultFont_ = nullptr;
    ZepraBrowser::StampedCache<Font> styled_;  // getFontFor(): by what the CSS asks for
    // The same fonts by the face that was found. styled_ owns them; a web
    // font's bytes stay as long as its font, so their address names them
    std::unordered_map<std::string, std::weak_ptr<Font>> faces_;
    uint64_t webFontGeneration_ = 0;
};

/// Makes every installed font usable without opening a file again: for a page
/// process, before its sandbox and before anything else asks for a font
inline void preloadFontFiles() {
    std::vector<std::string> paths;
#ifdef NXFONT_FONTCONFIG
    // What fontconfigFaceWith() may be given; more than the registry scans
    if (FcInit() == FcTrue) {
        for (FcSetName name : {FcSetSystem, FcSetApplication}) {
            const FcFontSet* set = FcConfigGetFonts(nullptr, name);
            for (int i = 0; set && i < set->nfont; i++) {
                FcChar8* file = nullptr;
                if (FcPatternGetString(set->fonts[i], FC_FILE, 0, &file) == FcResultMatch)
                    paths.emplace_back(reinterpret_cast<const char*>(file));
            }
        }
    }
#endif
    NXRender::mapFontFiles(paths);
    Zepra::Fonts::FontManager::instance().initialize();   // maps what it scans
}

} // namespace nxfont
