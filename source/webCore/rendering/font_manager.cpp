// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file font_manager.cpp
 * @brief Font manager implementation — registry, resolution, caching
 */

#include "rendering/font_manager.hpp"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <cassert>

#if defined(ZEPRA_HAS_FONTCONFIG)
#   include <fontconfig/fontconfig.h>
#endif

#ifdef _WIN32
#   include <windows.h>
#   include <shlobj.h>  // for SHGetFolderPath
#endif

namespace Zepra::Fonts {

// ============================================================================
// Singleton
// ============================================================================

FontManager& FontManager::instance() {
    static FontManager inst;
    return inst;
}

// ============================================================================
// Initialize
// ============================================================================

bool FontManager::initialize() {
    if (initialized_) return true;

    // Initialize FreeType
    if (!FontLibrary::instance().initialize()) {
        return false;
    }

    // Set up CSS generic family defaults
    // These are overridden by registerSystemFonts() with actual found fonts
    genericFamilies_["serif"]      = "Times New Roman";
    genericFamilies_["sans-serif"] = "Arial";
    genericFamilies_["monospace"]  = "Courier New";
    genericFamilies_["cursive"]    = "Comic Sans MS";
    genericFamilies_["fantasy"]    = "Impact";
    genericFamilies_["system-ui"]  = "Segoe UI";

    initialized_ = true;
    registerSystemFonts();
    return true;
}

// ============================================================================
// System Font Discovery
// ============================================================================

static std::vector<std::string> getSystemFontPaths() {
    std::vector<std::string> paths;

#ifdef _WIN32
    // Windows font directory
    char winDir[MAX_PATH];
    if (GetWindowsDirectoryA(winDir, MAX_PATH)) {
        paths.push_back(std::string(winDir) + "\\Fonts");
    }
    // Also check user fonts (Windows 10+)
    char appData[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathA(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, appData))) {
        paths.push_back(std::string(appData) + "\\Microsoft\\Windows\\Fonts");
    }

#elif defined(__APPLE__)
    paths.push_back("/System/Library/Fonts");
    paths.push_back("/Library/Fonts");
    // User fonts
    const char* home = getenv("HOME");
    if (home) {
        paths.push_back(std::string(home) + "/Library/Fonts");
    }

#else
    // Linux / XDG
    paths.push_back("/usr/share/fonts");
    paths.push_back("/usr/local/share/fonts");
    paths.push_back("/usr/share/truetype");

    // User fonts
    const char* home = getenv("HOME");
    if (home) {
        paths.push_back(std::string(home) + "/.fonts");
        paths.push_back(std::string(home) + "/.local/share/fonts");
    }

    // XDG data dirs
    const char* xdgDirs = getenv("XDG_DATA_DIRS");
    if (xdgDirs) {
        std::istringstream ss(xdgDirs);
        std::string dir;
        while (std::getline(ss, dir, ':')) {
            paths.push_back(dir + "/fonts");
        }
    }
#endif

    return paths;
}

void FontManager::registerSystemFonts() {
    std::vector<std::string> fontPaths = getSystemFontPaths();

    int registered = 0;
    for (const auto& dir : fontPaths) {
        if (!std::filesystem::exists(dir)) continue;
        try {
            for (auto& entry : std::filesystem::recursive_directory_iterator(
                    dir,
                    std::filesystem::directory_options::skip_permission_denied)) {
                if (!entry.is_regular_file()) continue;
                auto ext = entry.path().extension().string();
                // Convert to lowercase for comparison
                std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
                if (ext == ".ttf" || ext == ".otf" || ext == ".ttc" ||
                    ext == ".woff" || ext == ".woff2") {
                    if (registerFontFile(entry.path().string(), /*isSystem=*/true))
                        ++registered;
                }
            }
        } catch (...) {
            // Skip inaccessible directories
        }
    }

    // Update generic families with actual found fonts
    auto updateGeneric = [&](const std::string& generic,
                              const std::initializer_list<std::string>& candidates) {
        for (const auto& candidate : candidates) {
            std::string normalized = normalizeFamily(candidate);
            for (const auto& reg : registry_) {
                if (reg.family == normalized) {
                    genericFamilies_[generic] = candidate;
                    return;
                }
            }
        }
    };

    // Platform-specific priority lists for CSS generic families
#ifdef _WIN32
    updateGeneric("serif",      {"Georgia", "Times New Roman", "Palatino Linotype"});
    updateGeneric("sans-serif", {"Segoe UI", "Arial", "Calibri", "Tahoma"});
    updateGeneric("monospace",  {"Consolas", "Courier New", "Lucida Console"});
    updateGeneric("system-ui",  {"Segoe UI", "Tahoma", "Arial"});
#elif defined(__APPLE__)
    updateGeneric("serif",      {"Georgia", "Times New Roman"});
    updateGeneric("sans-serif", {"Helvetica Neue", "Helvetica", "Arial"});
    updateGeneric("monospace",  {"Menlo", "Monaco", "Courier New"});
    updateGeneric("system-ui",  {"San Francisco", "Helvetica Neue"});
#else
    // Chrome's defaults on Linux: serif "Times New Roman", sans-serif
    // "Arial", monospace "Monospace", cursive "Comic Sans MS", fantasy
    // "Impact", each found through fontconfig, so on most systems Arial is
    // Liberation Sans; without them, fontconfig's own sans, serif and
    // monospace. The lists below are for a system without fontconfig.
    updateGeneric("serif",      {"DejaVu Serif", "Liberation Serif", "FreeSerif"});
    updateGeneric("sans-serif", {"DejaVu Sans", "Liberation Sans", "Ubuntu", "Noto Sans"});
    updateGeneric("monospace",  {"DejaVu Sans Mono", "Liberation Mono", "Ubuntu Mono"});
    updateGeneric("system-ui",  {"Ubuntu", "Cantarell", "Noto Sans"});
#  if defined(ZEPRA_HAS_FONTCONFIG)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto chromeDefault = [&](const std::string& generic, std::initializer_list<const char*> names) {
            for (const char* name : names) {
                std::string found = substituteFamily(normalizeFamily(name));
                if (!found.empty()) {
                    genericFamilies_[generic] = found;
                    return;
                }
            }
        };
        chromeDefault("serif",      {"Times New Roman", "serif"});
        chromeDefault("sans-serif", {"Arial", "sans"});
        chromeDefault("monospace",  {"monospace"});
        chromeDefault("cursive",    {"Comic Sans MS", "sans"});
        chromeDefault("fantasy",    {"Impact", "sans"});
        chromeDefault("system-ui",  {"system-ui", "sans"});
    }
#  endif
#endif

    // Set default fallback font
    if (!registry_.empty() && defaultFontPath_.empty()) {
        // Pick the first sans-serif we found
        auto it = genericFamilies_.find("sans-serif");
        std::string preferred = (it != genericFamilies_.end()) ? it->second : "";

        for (const auto& reg : registry_) {
            if (!preferred.empty() && reg.family == normalizeFamily(preferred)) {
                defaultFontPath_ = reg.path;
                break;
            }
        }
        if (defaultFontPath_.empty()) {
            defaultFontPath_ = registry_.front().path;
        }
    }
}

// ============================================================================
// Font Registration
// ============================================================================

bool FontManager::registerFontFile(const std::string& path, bool isSystem) {
    // Quick probe: try to load the face to extract metadata
    // Use a temporary face so we don't pollute the cache
    FontFace probe;
    if (!probe.load(path)) return false;

    RegisteredFont reg;
    reg.path        = path;
    reg.displayName = probe.familyName();
    reg.family      = normalizeFamily(probe.familyName());
    reg.weight      = probe.isBold() ? FontWeight::Bold : FontWeight::Normal;
    reg.italic      = probe.isItalic();
    reg.isSystem    = isSystem;

    std::lock_guard<std::mutex> lock(mutex_);
    registry_.push_back(std::move(reg));
    return true;
}

bool FontManager::registerFontMemory(std::vector<uint8_t> data, const std::string& family) {
    FontFace probe;
    if (!probe.loadFromMemory(data)) return false;

    RegisteredFont reg;
    reg.displayName = !probe.familyName().empty() ? probe.familyName() : family;
    reg.family      = normalizeFamily(reg.displayName);
    reg.weight      = probe.isBold() ? FontWeight::Bold : FontWeight::Normal;
    reg.italic      = probe.isItalic();
    reg.isSystem    = false;
    reg.data        = data.empty() ? nullptr : std::make_shared<const std::vector<uint8_t>>(std::move(data));

    std::lock_guard<std::mutex> lock(mutex_);
    registry_.push_back(std::move(reg));
    return true;
}

// ============================================================================
// Font Resolution
// ============================================================================

std::string FontManager::normalizeFamily(const std::string& name) {
    std::string result = name;
    // Trim leading/trailing whitespace and quotes
    while (!result.empty() && (result.front() == '"' || result.front() == '\'' ||
                                result.front() == ' '))
        result.erase(result.begin());
    while (!result.empty() && (result.back() == '"' || result.back() == '\'' ||
                                result.back() == ' '))
        result.pop_back();
    // Lowercase
    std::transform(result.begin(), result.end(), result.begin(), ::tolower);
    return result;
}

std::vector<std::string> FontManager::parseFamilyList(const std::string& families) {
    std::vector<std::string> result;
    std::string current;
    bool inQuote = false;
    char quoteChar = 0;

    for (char c : families) {
        if (!inQuote && (c == '"' || c == '\'')) {
            inQuote = true;
            quoteChar = c;
        } else if (inQuote && c == quoteChar) {
            inQuote = false;
        } else if (!inQuote && c == ',') {
            std::string trimmed = current;
            // Trim whitespace
            while (!trimmed.empty() && trimmed.front() == ' ') trimmed.erase(trimmed.begin());
            while (!trimmed.empty() && trimmed.back()  == ' ') trimmed.pop_back();
            if (!trimmed.empty()) result.push_back(trimmed);
            current.clear();
        } else {
            current += c;
        }
    }
    if (!current.empty()) {
        while (!current.empty() && current.front() == ' ') current.erase(current.begin());
        while (!current.empty() && current.back()  == ' ') current.pop_back();
        if (!current.empty()) result.push_back(current);
    }
    return result;
}

#if defined(ZEPRA_HAS_FONTCONFIG)
namespace {

// Families with the same metrics, which may stand in for each other
// (the list Chrome keeps for fontconfig on Linux, Latin and Indic)
int metricClass(const std::string& family) {
    static const std::unordered_map<std::string, int> classes = {
        {"arial", 1}, {"arimo", 1}, {"liberation sans", 1},
        {"times new roman", 2}, {"tinos", 2}, {"liberation serif", 2},
        {"courier new", 3}, {"cousine", 3}, {"liberation mono", 3},
        {"georgia", 4}, {"gelasio", 4},
        {"arial narrow", 5}, {"liberation sans narrow", 5},
        {"symbol", 6}, {"symbol neu", 6},
        {"calibri", 7}, {"carlito", 7},
        {"cambria", 8}, {"caladea", 8},
        {"mangal", 9}, {"lohit hindi", 9},
    };
    auto it = classes.find(family);
    return it == classes.end() ? 0 : it->second;
}

std::string lowered(const char* text) {
    std::string out = text ? text : "";
    std::transform(out.begin(), out.end(), out.begin(), ::tolower);
    return out;
}

} // namespace

std::string FontManager::substituteFamily(const std::string& family) {
    auto known = substitutes_.find(family);
    if (known != substitutes_.end()) return known->second;
    std::string& answer = substitutes_[family];

    static const bool ready = FcInit() == FcTrue;
    if (!ready || family.empty()) return answer;
    FcPattern* pattern = FcPatternCreate();
    FcPatternAddString(pattern, FC_FAMILY, reinterpret_cast<const FcChar8*>(family.c_str()));
    FcPatternAddBool(pattern, FC_SCALABLE, FcTrue);
    FcConfigSubstitute(nullptr, pattern, FcMatchPattern);
    FcDefaultSubstitute(pattern);
    // The family after the config's own edits (a rule may replace it)
    FcChar8* configured = nullptr;
    std::string afterConfig = FcPatternGetString(pattern, FC_FAMILY, 0, &configured) == FcResultMatch
        ? lowered(reinterpret_cast<const char*>(configured)) : family;
    FcResult result = FcResultNoMatch;
    FcPattern* match = FcFontMatch(nullptr, pattern, &result);
    FcPatternDestroy(pattern);
    if (!match) return answer;

    FcChar8* matched = nullptr;
    FcChar8* file = nullptr;
    if (FcPatternGetString(match, FC_FAMILY, 0, &matched) == FcResultMatch &&
        FcPatternGetString(match, FC_FILE, 0, &file) == FcResultMatch) {
        std::string got = lowered(reinterpret_cast<const char*>(matched));
        bool generic = family == "sans" || family == "serif" || family == "monospace" ||
                       family == "sans-serif" || family == "system-ui";
        bool same = got == family || got == afterConfig ||
                    (metricClass(family) && metricClass(family) == metricClass(got));
        if (generic || same) {
            // The registry knows the face by the name FreeType reads from it
            bool registered = std::any_of(registry_.begin(), registry_.end(),
                                          [&](const RegisteredFont& r) { return r.family == got; });
            if (!registered) {
                std::string path = reinterpret_cast<const char*>(file);
                for (const auto& r : registry_) {
                    if (r.path == path) { got = r.family; registered = true; break; }
                }
            }
            if (registered) answer = got;
        }
    }
    FcPatternDestroy(match);
    return answer;
}
#else
std::string FontManager::substituteFamily(const std::string&) { return {}; }
#endif

const RegisteredFont* FontManager::findBestMatch(
        const std::string& family,
        FontWeight weight,
        bool italic) const {

    const RegisteredFont* bestExact   = nullptr;
    const RegisteredFont* bestWeight  = nullptr;
    const RegisteredFont* bestFamily  = nullptr;

    for (const auto& reg : registry_) {
        if (reg.family != family) continue;

        if (!bestFamily) bestFamily = &reg;

        // Try exact match
        if (reg.weight == weight && reg.italic == italic) {
            bestExact = &reg;
            break;
        }

        // Try weight match (ignore italic)
        if (reg.weight == weight && !bestWeight) {
            bestWeight = &reg;
        }
    }

    if (bestExact)  return bestExact;
    if (bestWeight) return bestWeight;
    return bestFamily;
}

bool FontManager::registerWebFont(const WebFontFaceInfo& info, std::vector<uint8_t> data, const std::string& path) {
    if (!initialized_) initialize();
    FontFace probe;
    if (path.empty() ? !probe.loadFromMemory(data) : !probe.load(path)) return false;

    RegisteredFont reg;
    reg.path        = path;
    reg.displayName = info.family;
    reg.family      = normalizeFamily(info.family);
    reg.weightMin   = std::min(info.weightMin, info.weightMax);
    reg.weightMax   = std::max(info.weightMin, info.weightMax);
    reg.stretchMin  = std::min(info.stretchMin, info.stretchMax);
    reg.stretchMax  = std::max(info.stretchMin, info.stretchMax);
    reg.weight      = static_cast<FontWeight>(reg.weightMin);
    reg.page        = webFontPage_.load();
    reg.italic      = info.italic;
    reg.isSystem    = false;
    reg.data        = data.empty() ? nullptr : std::make_shared<const std::vector<uint8_t>>(std::move(data));
    {
        std::lock_guard<std::mutex> lock(mutex_);
        webFonts_.push_back(std::move(reg));
    }
    webFontGeneration_++;
    return true;
}

void FontManager::clearWebFonts(uint64_t page) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (std::erase_if(webFonts_, [page](const RegisteredFont& f) { return f.page == page; }) == 0) return;
    }
    webFontGeneration_++;
}

uint64_t FontManager::webFontSet() const {
    const uint64_t page = webFontPage_.load();
    if (page == 0) return 0;
    std::lock_guard<std::mutex> lock(mutex_);
    return webFonts_.empty() ? 0 : page;
}

const RegisteredFont* FontManager::findInstalled(const std::string& name, int weight, bool italic) {
    if (!initialized_) initialize();
    std::string family = normalizeFamily(name);
    std::lock_guard<std::mutex> lock(mutex_);
    return findBestMatch(family, weight >= 600 ? FontWeight::Bold : FontWeight::Normal, italic);
}

namespace {

// How far a web face is from the wanted width, style and weight, in that
// order of importance (CSS Fonts 4 §5.2). Each has a side that is searched
// first: narrower widths up to normal, lighter weights below 400, and from
// 400 to 500 the weights up to 500, then the lighter ones.
int webFaceDistance(const RegisteredFont& f, int weight, bool italic, float stretch) {
    int d = 0;
    // (a page may ask for any percentage; the sums below are to fit an int)
    stretch = std::clamp(stretch, 0.0f, 1000.0f);
    const float narrowest = std::clamp(f.stretchMin, 0.0f, 1000.0f), widest = std::clamp(f.stretchMax, 0.0f, 1000.0f);
    if (weight < f.weightMin) d = f.weightMin - weight + (weight < 400 || (weight <= 500 && f.weightMin > 500) ? 2000 : 0);
    else if (weight > f.weightMax) d = weight - f.weightMax + (weight > 500 ? 2000 : weight >= 400 ? 1000 : 0);
    if (f.italic != italic) d += 10000;
    if (stretch < narrowest) d += 20000 + static_cast<int>(narrowest - stretch) * 20000 + (stretch <= 100 ? 40000000 : 0);
    else if (stretch > widest) d += 20000 + static_cast<int>(stretch - widest) * 20000 + (stretch > 100 ? 40000000 : 0);
    return d;
}

} // namespace

NXRender::FontVariations fontVariationsFor(const RegisteredFont& font, int weight, bool italic, const FontAxes* axes, float size) {
    using NXRender::fontAxisTag;
    NXRender::FontVariations out;
    const bool web = font.isWebFont();
    const float stretch = axes ? axes->stretch : 100;
    out.push_back({fontAxisTag("wght"), static_cast<float>(web ? std::clamp(weight, font.weightMin, font.weightMax) : weight)});
    if (web) out.push_back({fontAxisTag("wdth"), std::clamp(stretch, font.stretchMin, font.stretchMax)});
    else if (stretch != 100) out.push_back({fontAxisTag("wdth"), stretch});
    if (!axes || axes->opticalSizing) out.push_back({fontAxisTag("opsz"), size});
    if (italic && font.italic) {
        // (oblique without an angle is 14 degrees; the axis counts the other way)
        out.push_back({fontAxisTag("ital"), 1});
        out.push_back({fontAxisTag("slnt"), -14});
    }
    if (axes)
        for (const auto& [tag, value] : axes->settings)
            if (tag.size() == 4) out.push_back({fontAxisTag(tag.c_str()), value});
    return out;
}

bool needsSyntheticBold(const RegisteredFont& font, int weight, const NXRender::FontAxisInfo& face) {
    if (weight < 600) return false;
    if (font.isWebFont()) return font.weightMax < 600;
    return font.weight < FontWeight::SemiBold && !(face.weight && face.weightMax >= 600);
}

const RegisteredFont* FontManager::match(const std::string& families, int weight, bool italic, float stretch) {
    if (!initialized_) initialize();
    FontWeight wanted = weight >= 600 ? FontWeight::Bold : FontWeight::Normal;
    for (const auto& rawFamily : parseFamilyList(families)) {
        std::string family = normalizeFamily(rawFamily);
        // A family the page defined with @font-face uses only its own faces
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const RegisteredFont* bestWeb = nullptr;
            int bestDistance = 0;
            const uint64_t page = webFontPage_.load();
            for (const auto& f : webFonts_) {
                if (f.page != page || f.family != family) continue;
                int d = webFaceDistance(f, weight, italic, stretch);
                if (!bestWeb || d <= bestDistance) {  // "<=": the later rule wins a tie
                    bestWeb = &f;
                    bestDistance = d;
                }
            }
            if (bestWeb) return bestWeb;
        }
        auto genericIt = genericFamilies_.find(family);
        if (genericIt != genericFamilies_.end()) family = normalizeFamily(genericIt->second);
        const RegisteredFont* best = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            best = findBestMatch(family, wanted, italic);
            if (!best) {
                // Not installed under that name: a substitute fontconfig names
                std::string substitute = substituteFamily(family);
                if (!substitute.empty()) {
                    family = substitute;
                    best = findBestMatch(family, wanted, italic);
                }
            }
            // findBestMatch prefers the weight; a face with the wanted style
            // but the other weight is closer than one with neither
            if (best && (best->weight != wanted || best->italic != italic)) {
                for (const auto& reg : registry_) {
                    if (reg.family != family) continue;
                    int score = (reg.weight == wanted ? 2 : 0) + (reg.italic == italic ? 1 : 0);
                    int bestScore = (best->weight == wanted ? 2 : 0) + (best->italic == italic ? 1 : 0);
                    if (score > bestScore) best = &reg;
                }
            }
        }
        if (best) return best;
    }
    return nullptr;
}

std::shared_ptr<FontFace> FontManager::resolveFont(
        const std::string& families,
        int pixelSize,
        FontWeight weight,
        bool italic) {

    if (!initialized_) initialize();

    auto familyList = parseFamilyList(families);

    // Try each family in order
    for (const auto& rawFamily : familyList) {
        std::string family = normalizeFamily(rawFamily);

        // Resolve CSS generic families
        auto genericIt = genericFamilies_.find(family);
        if (genericIt != genericFamilies_.end()) {
            family = normalizeFamily(genericIt->second);
        }

        FontDescriptor desc;
        desc.family    = family;
        desc.pixelSize = pixelSize;
        desc.weight    = weight;
        desc.italic    = italic;

        // Check cache first
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (auto* cached = faceCache_.get(desc)) {
                return *cached;
            }
        }

        // Try to load
        auto face = tryLoadFace(desc);
        if (face) {
            std::lock_guard<std::mutex> lock(mutex_);
            faceCache_.put(desc, face);
            return face;
        }
    }

    // Nothing matched — return default font
    return defaultFont(pixelSize);
}

std::shared_ptr<FontFace> FontManager::tryLoadFace(const FontDescriptor& desc) {
    std::lock_guard<std::mutex> lock(mutex_);
    const RegisteredFont* reg = findBestMatch(desc.family, desc.weight, desc.italic);
    if (!reg) {
        std::string substitute = substituteFamily(desc.family);
        if (!substitute.empty()) reg = findBestMatch(substitute, desc.weight, desc.italic);
    }
    if (!reg) return nullptr;

    auto face = std::make_shared<FontFace>();
    bool ok = false;

    if (reg->data) {
        ok = face->loadFromMemory(*reg->data);
    } else if (!reg->path.empty()) {
        ok = face->load(reg->path);
    }

    if (!ok) return nullptr;
    face->setPixelSize(desc.pixelSize);
    return face;
}

// ============================================================================
// Default Font
// ============================================================================

std::shared_ptr<FontFace> FontManager::defaultFont(int pixelSize) {
    if (!initialized_) initialize();

    // Check if we already have a cached default face at this size
    FontDescriptor desc;
    desc.family    = "__default__";
    desc.pixelSize = pixelSize;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto* cached = faceCache_.get(desc)) {
            return *cached;
        }
    }

    auto face = std::make_shared<FontFace>();
    bool ok = false;

    if (!defaultFontPath_.empty()) {
        ok = face->load(defaultFontPath_);
    }

    if (!ok) {
        // Last resort: try well-known paths
        static const std::vector<std::string> lastResort = {
#ifdef _WIN32
            "C:\\Windows\\Fonts\\arial.ttf",
            "C:\\Windows\\Fonts\\segoeui.ttf",
            "C:\\Windows\\Fonts\\tahoma.ttf",
#elif defined(__APPLE__)
            "/System/Library/Fonts/Helvetica.ttc",
            "/System/Library/Fonts/Arial.ttf",
#else
            "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
            "/usr/share/fonts/TTF/DejaVuSans.ttf",
            "/usr/share/fonts/truetype/freefont/FreeSans.ttf",
            "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
#endif
        };
        for (const auto& path : lastResort) {
            if (face->load(path)) { ok = true; break; }
        }
    }

    if (ok) {
        face->setPixelSize(pixelSize);
    }
    // Even if loading failed, the stub implementation still works

    std::lock_guard<std::mutex> lock(mutex_);
    faceCache_.put(desc, face);
    return face;
}

// ============================================================================
// Misc
// ============================================================================

void FontManager::setDefaultFont(const std::string& path) {
    defaultFontPath_ = path;
    std::lock_guard<std::mutex> lock(mutex_);
    defaultFace_.reset(); // Force reload
}

void FontManager::setGenericFamily(const std::string& generic, const std::string& family) {
    std::lock_guard<std::mutex> lock(mutex_);
    genericFamilies_[generic] = family;
}

std::vector<std::string> FontManager::registeredFamilies() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> result;
    for (const auto& reg : registry_) {
        if (std::find(result.begin(), result.end(), reg.displayName) == result.end())
            result.push_back(reg.displayName);
    }
    return result;
}

int FontManager::measureText(const std::string& text, const FontDescriptor& desc) {
    auto face = resolveFont(desc.family, desc.pixelSize, desc.weight, desc.italic);
    if (!face) return 0;
    return face->measureText(text);
}

void FontManager::clearCache() {
    std::lock_guard<std::mutex> lock(mutex_);
    faceCache_.clear();
    defaultFace_.reset();
}

void FontManager::shutdown() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        faceCache_.clear();
        defaultFace_.reset();
        registry_.clear();
    }
    initialized_ = false;
}

} // namespace Zepra::Fonts
