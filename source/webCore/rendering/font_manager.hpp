// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file font_manager.hpp
 * @brief Font registry, fallback chain, and LRU glyph metrics cache
 *
 * The FontManager is the central point for:
 *  - Registering system and web fonts
 *  - Resolving CSS font queries (family, weight, style, size)
 *  - Managing a font fallback chain for Unicode coverage
 *  - Caching FontFace instances and glyph metrics
 *
 * Usage:
 *   FontManager& fm = FontManager::instance();
 *   fm.registerSystemFonts();
 *   auto face = fm.resolveFont("Arial", 16, FontWeight::Bold, FontStyle::Normal);
 *   auto bm = face->renderGlyph(U'A');
 */

#pragma once

#include "rendering/font_face.hpp"
#include "rendering/font_axes.hpp"
#include "nxgfx/font_variations.h"
#include <string>
#include <vector>
#include <memory>
#include <unordered_map>
#include <list>
#include <deque>
#include <functional>
#include <optional>
#include <mutex>
#include <atomic>

namespace Zepra::Fonts {

// ============================================================================
// Font Query / Descriptor
// ============================================================================

enum class FontWeight : int {
    Thin        = 100,
    ExtraLight  = 200,
    Light       = 300,
    Normal      = 400,
    Medium      = 500,
    SemiBold    = 600,
    Bold        = 700,
    ExtraBold   = 800,
    Black       = 900
};

struct FontDescriptor {
    std::string  family;
    int          pixelSize = 16;
    FontWeight   weight    = FontWeight::Normal;
    bool         italic    = false;

    bool operator==(const FontDescriptor& o) const {
        return family == o.family && pixelSize == o.pixelSize &&
               weight == o.weight && italic == o.italic;
    }
};

struct FontDescriptorHash {
    size_t operator()(const FontDescriptor& d) const noexcept {
        size_t h = std::hash<std::string>{}(d.family);
        h ^= std::hash<int>{}(d.pixelSize) + 0x9e3779b9 + (h << 6) + (h >> 2);
        h ^= std::hash<int>{}(static_cast<int>(d.weight)) + 0x9e3779b9 + (h << 6) + (h >> 2);
        h ^= std::hash<bool>{}(d.italic) + 0x9e3779b9 + (h << 6) + (h >> 2);
        return h;
    }
};

// ============================================================================
// Registered Font Entry
// ============================================================================

struct RegisteredFont {
    std::string   path;           ///< File path (empty for memory-loaded)
    std::string   family;         ///< Canonical family name (lowercase)
    std::string   displayName;    ///< Display name as-is from font metadata
    FontWeight    weight    = FontWeight::Normal;
    bool          italic    = false;
    bool          isSystem  = true;
    /// The bytes of a memory-loaded font, shared with the faces made from
    /// it; null for a file
    std::shared_ptr<const std::vector<uint8_t>> data;
    int           weightMin = 0;  ///< @font-face weight range (web fonts only)
    int           weightMax = 0;
    float         stretchMin = 100, stretchMax = 100;  ///< its width range, percent
    uint64_t      page = 0;       ///< whose @font-face rule it came from (setWebFontPage)
    bool isWebFont() const { return weightMin > 0; }
};

/// The axis values that give `font` the wanted look if it is variable (CSS
/// Fonts 4 §5.2 and §7): weight and width within the ranges its @font-face
/// rule states, the optical size, the slope of an italic face, then
/// font-variation-settings. `size` is in px; `axes` may be null.
NXRender::FontVariations fontVariationsFor(const RegisteredFont& font, int weight, bool italic, const FontAxes* axes, float size);
/// Whether text of `weight` in that font is emboldened: the family has no
/// face, and the face no axis, that is bold
bool needsSyntheticBold(const RegisteredFont& font, int weight, const NXRender::FontAxisInfo& face);

/// What an @font-face rule says about its face, for registerWebFont()
struct WebFontFaceInfo {
    std::string family;   ///< the name in the rule, matched case-insensitively
    int weightMin = 400;
    int weightMax = 400;
    bool italic = false;  ///< italic or oblique
    float stretchMin = 100, stretchMax = 100;  ///< percent
};

// ============================================================================
// LRU Cache for FontFace instances
// ============================================================================

template<typename Key, typename Value, typename Hash = std::hash<Key>>
class LRUCache {
public:
    explicit LRUCache(size_t capacity) : capacity_(capacity) {}

    /**
     * @brief Get a cached value if present
     * @return pointer to value or nullptr
     */
    Value* get(const Key& key) {
        auto it = map_.find(key);
        if (it == map_.end()) return nullptr;
        // Move to front (most recently used)
        order_.splice(order_.begin(), order_, it->second.listIt);
        return &it->second.value;
    }

    /**
     * @brief Insert or update a value
     */
    void put(const Key& key, Value value) {
        auto it = map_.find(key);
        if (it != map_.end()) {
            it->second.value = std::move(value);
            order_.splice(order_.begin(), order_, it->second.listIt);
            return;
        }
        if (map_.size() >= capacity_) {
            // Evict least recently used
            auto last = order_.back();
            order_.pop_back();
            map_.erase(last);
        }
        order_.push_front(key);
        map_[key] = { std::move(value), order_.begin() };
    }

    void clear() {
        map_.clear();
        order_.clear();
    }

    size_t size() const { return map_.size(); }

private:
    struct Entry {
        Value value;
        typename std::list<Key>::iterator listIt;
    };
    size_t capacity_;
    std::list<Key> order_;
    std::unordered_map<Key, Entry, Hash> map_;
};

// ============================================================================
// FontManager
// ============================================================================

class FontManager {
public:
    /**
     * @brief Singleton accessor
     */
    static FontManager& instance();

    /**
     * @brief Initialize the font system
     * Must be called before any font is resolved.
     * Initializes FreeType and registers system fonts.
     */
    bool initialize();

    /**
     * @brief Scan the OS font directories and register all found fonts
     * Platform-specific paths:
     *   Windows:  C:\Windows\Fonts
     *   Linux:    /usr/share/fonts, ~/.fonts
     *   macOS:    /System/Library/Fonts, ~/Library/Fonts
     */
    void registerSystemFonts();

    /**
     * @brief Register a font from a file path
     */
    bool registerFontFile(const std::string& path, bool isSystem = false);

    /**
     * @brief Register a font from memory (e.g., downloaded web font)
     * @param data    Raw font bytes (TTF / OTF / WOFF)
     * @param family  Fallback family name (if font metadata unavailable)
     */
    bool registerFontMemory(std::vector<uint8_t> data, const std::string& family = "");

    /**
     * @brief Register a page's @font-face font (an sfnt: decode WOFF first).
     *        Its family, weight range and style come from the rule, not from
     *        the font file. For their family, web fonts win over installed
     *        fonts, and a later one wins over an earlier one that fits as well.
     *        Pass a file path in `path` (for local()) or the bytes in `data`.
     * @return false when FreeType can't load the font
     */
    bool registerWebFont(const WebFontFaceInfo& info, std::vector<uint8_t> data, const std::string& path = "");

    /// Forget the current page's web fonts (on navigation). Bumps webFontGeneration().
    void clearWebFonts() { clearWebFonts(webFontPage_.load()); }
    void clearWebFonts(uint64_t page);

    /// The page whose web fonts are registered, cleared and matched from now
    /// on: 0 for the page of the tab, a frame's id for the page in a frame.
    /// Returns the one before. A page never sees another one's web fonts.
    uint64_t setWebFontPage(uint64_t page) { return webFontPage_.exchange(page); }
    /// The current page, or 0 when no page has web fonts and for a tab's
    /// page: what else than its family list, weight, style and size tells
    /// one matched font from another
    uint64_t webFontSet() const;

    /// Changes whenever the set of web fonts does; renderers that cache
    /// fonts by family drop their caches when it moves
    uint64_t webFontGeneration() const { return webFontGeneration_.load(); }

    /// An installed font whose family is `name`, for @font-face local()
    const RegisteredFont* findInstalled(const std::string& name, int weight, bool italic);

    /**
     * @brief Resolve a font for a given CSS query
     *
     * Resolves the best matching font face, creating and caching it as needed.
     * Falls back through the registered fallback chain if exact match unavailable.
     *
     * @param families   CSS font-family list (comma-separated families)
     * @param pixelSize  Size in pixels
     * @param weight     Font weight (400 = normal, 700 = bold)
     * @param italic     Whether italic style is desired
     * @return Shared pointer to the resolved FontFace (never null — falls back to default)
     */
    std::shared_ptr<FontFace> resolveFont(
        const std::string& families,
        int pixelSize,
        FontWeight weight = FontWeight::Normal,
        bool italic = false
    );

    /**
     * @brief The registered font for a CSS font-family list: the first family
     *        (generic families included) that has a font, the closest weight
     *        and style within it. Null when no family in the list is installed.
     *        Initializes the manager on first use.
     */
    const RegisteredFont* match(const std::string& families, int weight, bool italic, float stretch = 100);

    /**
     * @brief Set the default fallback font (used when nothing else matches)
     */
    void setDefaultFont(const std::string& path);

    /**
     * @brief Set the system generic fallback list for CSS generic families:
     *   serif, sans-serif, monospace, cursive, fantasy, system-ui
     */
    void setGenericFamily(const std::string& generic, const std::string& family);

    /**
     * @brief Get all registered font families (for CSS @font-face enumeration)
     */
    std::vector<std::string> registeredFamilies() const;

    /**
     * @brief Get the default font face (fallback for all rendering)
     */
    std::shared_ptr<FontFace> defaultFont(int pixelSize = 16);

    /**
     * @brief Measure text width using the resolved font
     */
    int measureText(const std::string& text, const FontDescriptor& desc);

    /**
     * @brief Shutdown the font manager and release all faces
     */
    void shutdown();

    /**
     * @brief Clear the face cache (e.g., after DPI change)
     */
    void clearCache();

private:
    FontManager() = default;
    ~FontManager() { shutdown(); }
    FontManager(const FontManager&) = delete;
    FontManager& operator=(const FontManager&) = delete;

    /**
     * @brief Try to load a face matching the given descriptor
     */
    std::shared_ptr<FontFace> tryLoadFace(const FontDescriptor& desc);

    /**
     * @brief Find the best registered font for the given family+weight+italic
     */
    const RegisteredFont* findBestMatch(
        const std::string& family,
        FontWeight weight,
        bool italic
    ) const;

    /**
     * @brief Parse a comma-separated CSS family list into individual families
     */
    static std::vector<std::string> parseFamilyList(const std::string& families);

    /**
     * @brief Normalize family name for comparison
     */
    static std::string normalizeFamily(const std::string& name);

    /**
     * @brief The installed family a family name stands for, or "" (Linux)
     *
     * Asks fontconfig, and keeps its answer only where Chrome would: the
     * family itself, a metric-compatible replacement (Arial -> Liberation
     * Sans), or any font for the generic names sans, serif and monospace.
     * Otherwise the next family in the CSS list is tried. Call with mutex_
     * held; the family is normalized.
     */
    std::string substituteFamily(const std::string& family);

    bool initialized_ = false;

    // All registered fonts
    std::deque<RegisteredFont> registry_;  // a deque: match() hands out stable pointers

    // @font-face fonts of the open pages, in registration order
    std::deque<RegisteredFont> webFonts_;
    std::atomic<uint64_t> webFontGeneration_{0};
    std::atomic<uint64_t> webFontPage_{0};

    // Generic family map (e.g., "sans-serif" -> "DejaVu Sans")
    std::unordered_map<std::string, std::string> genericFamilies_;

    // substituteFamily()'s answers, by normalized family ("" for none)
    std::unordered_map<std::string, std::string> substitutes_;

    // Default fallback font path
    std::string defaultFontPath_;

    // LRU cache of loaded font faces (max 128 faces)
    LRUCache<FontDescriptor, std::shared_ptr<FontFace>, FontDescriptorHash> faceCache_{128};

    // Default face cache
    std::shared_ptr<FontFace> defaultFace_;

    mutable std::mutex mutex_;
};

} // namespace Zepra::Fonts
