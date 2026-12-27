#pragma once

// The Customize panel: the window's layout, the colours and clearness of the
// glass, and the start screen's wallpaper, clock and font. What can be chosen
// is listed in appearance.hpp; the choices are settings and apply at once.
// Included once into zepra_browser.cpp, after browser_panels.hpp and
// file_chooser.hpp.

namespace AP = ZepraBrowser::Appearance;

// packs_ui.hpp: the theme of a pack that is on (null: none has this id), and
// where its wallpaper is ("" when it has none)
static const ZepraBrowser::Packs::Theme* packTheme(const std::string& id, std::string* name = nullptr);
static std::string packWallpaperPath(const std::string& id);
struct PackThemeInfo {
    std::string id, name;
};
static std::vector<PackThemeInfo> packThemes();

static const std::string kPackPrefix = "pack:";
static const std::string kOwnPrefix = "own:";

/// Reads a whole file of at most `max` bytes
static bool readSmallFile(const std::filesystem::path& path, size_t max, std::string& out) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return false;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size > max) return false;
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return out.size() <= max;
}

/// "pack:<id>" -> the id, "" for anything else
static std::string packIdIn(const std::string& setting) {
    return setting.rfind(kPackPrefix, 0) == 0 ? setting.substr(kPackPrefix.size()) : std::string();
}

/// The colours in use: a pack's theme over the first set, else the chosen set
static AP::ColorSet currentColors() {
    if (const std::string id = packIdIn(g_settings.colors); !id.empty()) {
        if (const auto* theme = packTheme(id)) {
            AP::ColorSet set = AP::colorSets().front();
            if (theme->accent) set.accent = AP::readableAccent(*theme->accent);
            for (size_t i = 0; i < 3 && theme->backdrop.size() == 3; i++) set.backdrop[i] = AP::readableBackdrop(theme->backdrop[i]);
            return set;
        }
    }
    return AP::colorSetById(g_settings.colors);
}

/// Puts the settings' look into the glass and the panels' colours
static void applyAppearance() {
    const AP::ColorSet colors = currentColors();
    const AP::GlassLevel& level = AP::glassLevelById(g_settings.glassLevel);
    Glass::setColors(colors.accent, colors.backdrop, level.tint, level.lift);
    PanelColor::accent = colors.accent;
    PanelColor::accentSoft = AP::mix(colors.accent, 0xFFFFFF, 0.86f);
    NXRender::requestFrame();
}

// ---------------------------------------------------------------------------
// The start screen
// ---------------------------------------------------------------------------

/// The user's own picture is a copy in the profile, named start-wallpaper-<n>.<ext>,
/// or start-wallpaper-<n>-light.<ext> when it is light enough for dark text
static bool ownWallpaperName(const std::string& name) {
    return name.rfind("start-wallpaper-", 0) == 0 && name.size() < 80 &&
           std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isalnum(c) || c == '-' || c == '.'; });
}

/// The file behind zepra://wallpaper/<name>: "own-<file>", "pack-<id>" or a built-in one's id
static std::string wallpaperFile(const std::string& url) {
    static const std::string prefix = "zepra://wallpaper/";
    if (url.rfind(prefix, 0) != 0) return {};
    const std::string name = url.substr(prefix.size());
    if (name.rfind("own-", 0) == 0) {
        const std::string file = name.substr(4);
        return ownWallpaperName(file) ? UD::profileDir() + "/" + file : std::string();
    }
    if (name.rfind("pack-", 0) == 0) return packWallpaperPath(name.substr(5));
    const AP::Wallpaper& w = AP::wallpaperById(name);
    if (!*w.file) return {};
    std::error_code ec;
    return std::filesystem::absolute(std::filesystem::path(RESOURCE_PATH) / "start" / "wallpapers" / w.file, ec).generic_string();
}

static AP::StartLook startLook() {
    AP::StartLook look;
    look.clock = AP::clockById(g_settings.startClock);
    look.clock24h = g_settings.clock24h;
    look.fontCss = AP::startFontById(g_settings.startFont).css;
    const std::string& w = g_settings.wallpaper;
    if (const std::string id = packIdIn(w); !id.empty()) {
        const auto* theme = packTheme(id);
        if (theme && !packWallpaperPath(id).empty()) {
            look.wallpaperUrl = "zepra://wallpaper/pack-" + id;
            look.lightText = theme->lightText;
        }
    } else if (w.rfind(kOwnPrefix, 0) == 0 && ownWallpaperName(w.substr(kOwnPrefix.size()))) {
        look.wallpaperUrl = "zepra://wallpaper/own-" + w.substr(kOwnPrefix.size());
        look.lightText = w.find("-light.") == std::string::npos;
        look.underWallpaper = look.lightText ? 0x6B6078 : 0xE9DFF6;
    } else if (const AP::Wallpaper& built = AP::wallpaperById(w); *built.file) {
        look.wallpaperUrl = std::string("zepra://wallpaper/") + built.id;
        look.lightText = built.lightText;
        look.underWallpaper = built.swatch[1];
    }
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    look.now = {tm.tm_hour, tm.tm_min, tm.tm_wday, tm.tm_mday, tm.tm_mon};
    return look;
}

/// Shows a change on a start screen that is open
static void refreshStartPage() {
    if (g_currentUrl == ZepraBrowser::UI::kStartPageUrl) onNavigate(g_currentUrl);
}

static void saveStartScreen() {
    saveSettings();
    refreshStartPage();
}

/// Copies the user's picture into the profile and makes it the wallpaper
static void useOwnWallpaper(const std::string& path) {
    std::error_code ec;
    const std::filesystem::path from(path);
    std::string ext = from.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    if (ext != ".jpg" && ext != ".jpeg" && ext != ".png") {
        showNotice("Choose a JPG or PNG picture");
        return;
    }
    const auto size = std::filesystem::file_size(from, ec);
    if (ec || size > 40u * 1024 * 1024) {
        showNotice(ec ? "That picture could not be read" : "That picture is over 40 MB");
        return;
    }
    int w = 0, h = 0, channels = 0;
    std::string bytes;
    if (!readSmallFile(from, 40u * 1024 * 1024, bytes) ||
        !stbi_info_from_memory((const stbi_uc*)bytes.data(), (int)bytes.size(), &w, &h, &channels) || w <= 0 || h <= 0 || w > 12000 || h > 12000) {
        showNotice("That file is not a picture Zepra can show");
        return;
    }
    // Its brightness, from a grid of its pixels
    bool light = false;
    if (stbi_uc* pixels = stbi_load_from_memory((const stbi_uc*)bytes.data(), (int)bytes.size(), &w, &h, &channels, 3)) {
        double sum = 0;
        for (int j = 0; j < 40; j++) {
            for (int i = 0; i < 40; i++) {
                const stbi_uc* p = pixels + ((size_t)(j * h / 40) * w + (size_t)(i * w / 40)) * 3;
                sum += AP::luminance((uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2]);
            }
        }
        light = sum / 1600 > 0.4;
        stbi_image_free(pixels);
    }
    // A new name each time: pictures are cached by their address
    const std::string name = "start-wallpaper-" + std::to_string((long long)std::time(nullptr)) + (light ? "-light" : "") + ext;
    const std::filesystem::path dir(UD::profileDir());
    std::filesystem::copy_file(from, dir / name, std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
        showNotice("The picture could not be copied");
        return;
    }
    // The copy it replaces goes
    const std::string old = g_settings.wallpaper;
    g_settings.wallpaper = kOwnPrefix + name;
    if (old != g_settings.wallpaper && old.rfind(kOwnPrefix, 0) == 0 && ownWallpaperName(old.substr(kOwnPrefix.size())))
        std::filesystem::remove(dir / old.substr(kOwnPrefix.size()), ec);
    saveStartScreen();
}

static void chooseOwnWallpaper() {
    FileChooser::open(FileChooser::Kind::Picture, [](const FileChooser::Answer& answer) {
        if (!answer.missing) {
            if (!answer.path.empty()) useOwnWallpaper(answer.path);
            return;
        }
        // No file window on this system: a picture put in the downloads folder under this name
        for (const char* name : {"wallpaper.jpg", "wallpaper.png"}) {
            const std::string path = g_settings.effectiveDownloadDir() + "/" + name;
            std::error_code ec;
            if (std::filesystem::is_regular_file(path, ec)) return useOwnWallpaper(path);
        }
        showNotice("Save your picture as wallpaper.jpg in your downloads folder, then try again");
    });
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

/// A built-in wallpaper's small picture (0 until there is one)
static uint32_t wallpaperThumb(const AP::Wallpaper& w) {
    static std::map<std::string, uint32_t> thumbs;
    if (!*w.file) return 0;
    if (auto it = thumbs.find(w.id); it != thumbs.end()) return it->second;
    uint32_t& texture = thumbs[w.id];
    const std::string path = (std::filesystem::path(RESOURCE_PATH) / "start" / "wallpapers" / "small" / w.file).string();
    std::string bytes;
    if (!readSmallFile(path, 4u * 1024 * 1024, bytes)) return 0;
    int width = 0, height = 0, channels = 0;
    if (unsigned char* pixels = stbi_load_from_memory((const stbi_uc*)bytes.data(), (int)bytes.size(), &width, &height,
                                                          &channels, 4)) {
        texture = g_nxGpu.createTexture(width, height, pixels);
        stbi_image_free(pixels);
    }
    return texture;
}

/// The ring round a chosen tile, and a check in its corner
static void drawChosen(float x, float y, float w, float h, float r, bool chosen, bool over) {
    if (chosen) {
        Glass::outline(x - 2, y - 2, w + 4, h + 4, r + 2, PanelColor::accent, 255, 2);
        gfx::circle(x + w - 10, y + 10, 8, PanelColor::accent);
        svg("ui-check.svg", x + w - 15, y + 5, 10, 0xFFFFFF);
    } else {
        Glass::outline(x, y, w, h, r, over ? PanelColor::accent : PanelColor::border, over ? 200 : 255);
    }
}

/// A small drawing of a layout: the window, its bars and where the tabs are
static void drawLayoutPicture(AP::Layout layout, float x, float y, float w, float h) {
    gfx::rrect(x, y, w, h, 10, AP::mix(PanelColor::accent, 0xFFFFFF, 0.88f));
    const float in = 7;
    const float px = x + in, py = y + in, pw = w - 2 * in, ph = h - 2 * in;
    const uint32_t bar = 0xFFFFFF, tab = PanelColor::accent, soft = AP::mix(PanelColor::accent, 0xFFFFFF, 0.62f);
    auto page = [&](float a, float b, float c, float d) { gfx::rrect(a, b, c, d, 4, 0xFFFFFF); };
    if (layout == AP::Layout::Classic) {
        for (int i = 0; i < 3; i++) gfx::rrect(px + i * 27, py, 24, 6, 3, i == 0 ? tab : soft);
        gfx::rrect(px + pw * 0.2f, py + 10, pw * 0.6f, 6, 3, bar);
        gfx::rrect(px, py + 20, 6, ph - 20, 3, soft);
        page(px + 10, py + 20, pw - 10, ph - 20);
    } else if (layout == AP::Layout::Compact) {
        gfx::rrect(px, py, pw * 0.36f, 7, 3.5f, bar);
        for (int i = 0; i < 3; i++) gfx::rrect(px + pw * 0.36f + 4 + i * 23, py, 20, 7, 3.5f, i == 0 ? tab : soft);
        gfx::rrect(px, py + 11, 6, ph - 11, 3, soft);
        page(px + 10, py + 11, pw - 10, ph - 11);
    } else if (layout == AP::Layout::SideTabs) {
        gfx::rrect(px + pw * 0.2f, py, pw * 0.6f, 7, 3.5f, bar);
        for (int i = 0; i < 4; i++) gfx::rrect(px, py + 11 + i * 9, pw * 0.3f, 6, 3, i == 0 ? tab : soft);
        page(px + pw * 0.3f + 5, py + 11, pw * 0.7f - 5, ph - 11);
    } else {
        gfx::rrect(px + pw * 0.2f, py, pw * 0.6f, 7, 3.5f, bar);
        page(px, py + 11, pw, ph - 11);
    }
}

static void chooseLayout(const AP::LayoutInfo& info) {
    if (g_settings.layout == info.id) return;
    g_settings.layout = info.id;
    // Focus starts without the sidebar, the others with it (its button still shows and hides it)
    g_leftSidebarVisible = info.layout != AP::Layout::Focus;
    saveSettings();
}

/// A row of small choices that wraps; returns its height
static float drawChips(float x, float y, float w, const std::vector<std::pair<std::string, std::string>>& items,
                       const std::string& chosen, const std::function<void(const std::string&)>& choose) {
    const float h = 28;
    float cx = x, y0 = y;
    for (const auto& [id, name] : items) {
        const float cw = textWidth(name, 12.0f) + 24;
        if (cx > x && cx + cw > x + w) {
            cx = x;
            y += h + 6;
        }
        const std::string pick = id;
        const bool on = id == chosen;
        const bool over = chromeButton(cx, y, cw, h, [choose, pick]() { choose(pick); });
        gfx::rrect(cx, y, cw, h, h / 2, on ? PanelColor::accent : over ? PanelColor::hover : 0xFFFFFF);
        if (!on) Glass::outline(cx, y, cw, h, h / 2, PanelColor::border);
        text(name, cx + 12, y + 18.5f, on ? 0xFFFFFF : PanelColor::text, 12.0f);
        cx += cw + 6;
    }
    return y + h - y0;
}

static float drawCustomizePanel(float x, float y, float w) {
    const float y0 = y;

    panelSectionLabel(x, y, "LAYOUT");
    y += 24;
    const float gap = 12, half = (w - gap) / 2;
    for (size_t i = 0; i < AP::layouts().size(); i++) {
        const AP::LayoutInfo& info = AP::layouts()[i];
        const float tx = x + (i % 2) * (half + gap), ty = y + (float)(i / 2) * 124;
        const bool over = chromeButton(tx, ty, half, 116, [&info]() { chooseLayout(info); });
        drawLayoutPicture(info.layout, tx, ty, half, 72);
        drawChosen(tx, ty, half, 72, 10, uiLayout() == info.layout, over);
        text(info.name, tx + 2, ty + 90, PanelColor::text, 12.5f);
        text(fitText(info.about, half, 10.5f), tx + 2, ty + 105, PanelColor::sub, 10.5f);
    }
    y += (float)((AP::layouts().size() + 1) / 2) * 124 + 8;

    panelSectionLabel(x, y, "COLOR");
    y += 24;
    float cx = x;
    for (const AP::ColorSet& set : AP::colorSets()) {
        const std::string id = set.id;
        const bool chosen = AP::colorSetById(g_settings.colors).id == id && packIdIn(g_settings.colors).empty();
        const bool over = chromeButton(cx, y, 40, 40, [id]() {
            g_settings.colors = id;
            saveSettings();
        });
        gfx::circle(cx + 20, y + 20, 18, set.backdrop[1]);
        gfx::circle(cx + 20, y + 20, 10, set.accent);
        g_nxGpu.strokeRoundedRect(NXRender::Rect(cx + 2, y + 2, 36, 36),
                                  NXRender::Color(chosen || over ? set.accent : PanelColor::border), 18, chosen ? 2.0f : 1.0f);
        cx += 50;
    }
    y += 50;
    const std::vector<PackThemeInfo> themes = packThemes();
    if (!themes.empty()) {
        std::vector<std::pair<std::string, std::string>> items;
        for (const PackThemeInfo& t : themes) items.push_back({kPackPrefix + t.id, t.name});
        y += drawChips(x, y, w, items, g_settings.colors, [](const std::string& id) {
            g_settings.colors = id;
            saveSettings();
        }) + 10;
    }

    y += 6;
    panelSectionLabel(x, y, "GLASS");
    y += 22;
    y += drawToggleRow(x, y, w, "Glass effects", g_settings.glassEffects, []() {
        g_settings.glassEffects = !g_settings.glassEffects;
        saveSettings();
    });
    if (g_settings.glassEffects) {
        std::vector<std::pair<std::string, std::string>> items;
        for (const AP::GlassLevel& level : AP::glassLevels()) items.push_back({level.id, level.name});
        y += 4;
        y += drawChips(x, y, w, items, AP::glassLevelById(g_settings.glassLevel).id, [](const std::string& id) {
            g_settings.glassLevel = id;
            saveSettings();
        }) + 6;
        y += drawToggleRow(x, y, w, "Take color from the page", g_settings.tintFromPage, []() {
            g_settings.tintFromPage = !g_settings.tintFromPage;
            saveSettings();
        });
    }
    y += drawToggleRow(x, y, w, "Smooth motion", g_settings.smoothMotion, []() {
        g_settings.smoothMotion = !g_settings.smoothMotion;
        saveSettings();
    });
    y += drawToggleRow(x, y, w, "Bookmarks bar", g_settings.showBookmarksBar, []() { toggleBookmarksBar(); });

    y += 16;
    panelSectionLabel(x, y, "START SCREEN WALLPAPER");
    y += 24;
    const float third = (w - 2 * 10) / 3, th = std::round(third * 0.62f);
    const bool special = g_settings.wallpaper.rfind(kOwnPrefix, 0) == 0 || !packIdIn(g_settings.wallpaper).empty();
    const size_t built = AP::wallpapers().size();
    for (size_t i = 0; i <= built; i++) {
        const float tx = x + (float)(i % 3) * (third + 10), ty = y + (float)(i / 3) * (th + 28);
        if (i == built) {   // the user's own picture
            const bool over = chromeButton(tx, ty, third, th, []() { chooseOwnWallpaper(); });
            gfx::rrect(tx, ty, third, th, 10, over ? PanelColor::hover : 0xFFFFFF);
            svg("ui-plus.svg", tx + third / 2 - 10, ty + th / 2 - 10, 20, PanelColor::accent);
            drawChosen(tx, ty, third, th, 10, g_settings.wallpaper.rfind(kOwnPrefix, 0) == 0, over);
            text("Your picture", tx + 2, ty + th + 16, PanelColor::sub, 11.0f);
            continue;
        }
        const AP::Wallpaper& paper = AP::wallpapers()[i];
        const bool over = chromeButton(tx, ty, third, th, [&paper]() {
            g_settings.wallpaper = paper.id;
            saveStartScreen();
        });
        gfx::rrect(tx, ty, third, th, 10, AP::mix(paper.swatch[0], paper.swatch[1], 0.5f));
        if (uint32_t picture = wallpaperThumb(paper)) {
            const int corners = gfx::saveCorners(tx, ty, third, th, 10);
            g_nxGpu.drawTexture(picture, NXRender::Rect(tx, ty, third, th));
            gfx::restoreCorners(corners);
        }
        drawChosen(tx, ty, third, th, 10, !special && AP::wallpaperById(g_settings.wallpaper).id == std::string(paper.id), over);
        text(paper.name, tx + 2, ty + th + 16, PanelColor::sub, 11.0f);
    }
    y += (float)(built / 3 + 1) * (th + 28);
    {
        std::vector<std::pair<std::string, std::string>> items;
        for (const PackThemeInfo& t : themes) {
            if (!packWallpaperPath(t.id).empty()) items.push_back({kPackPrefix + t.id, t.name});
        }
        if (!items.empty()) {
            y += drawChips(x, y, w, items, g_settings.wallpaper, [](const std::string& id) {
                g_settings.wallpaper = id;
                saveStartScreen();
            }) + 8;
        }
    }

    y += 14;
    panelSectionLabel(x, y, "CLOCK");
    y += 24;
    std::vector<std::pair<std::string, std::string>> clocks, fonts;
    for (const AP::Choice& c : AP::clocks()) clocks.push_back({c.id, c.name});
    y += drawChips(x, y, w, clocks, AP::clockById(g_settings.startClock), [](const std::string& id) {
        g_settings.startClock = id;
        saveStartScreen();
    }) + 6;
    y += drawToggleRow(x, y, w, "24-hour clock", g_settings.clock24h, []() {
        g_settings.clock24h = !g_settings.clock24h;
        saveStartScreen();
    });

    y += 14;
    panelSectionLabel(x, y, "START SCREEN FONT");
    y += 24;
    for (const AP::StartFont& f : AP::startFonts()) fonts.push_back({f.id, f.name});
    y += drawChips(x, y, w, fonts, AP::startFontById(g_settings.startFont).id, [](const std::string& id) {
        g_settings.startFont = id;
        saveStartScreen();
    }) + 14;

    panelSectionLabel(x, y, "START SCREEN SITES");
    y += 22;
    y += drawToggleRow(x, y, w, "Favorites", g_settings.showFavorites, []() {
        g_settings.showFavorites = !g_settings.showFavorites;
        saveStartScreen();
    });
    y += drawToggleRow(x, y, w, "Frequently visited", g_settings.showFrequent, []() {
        g_settings.showFrequent = !g_settings.showFrequent;
        saveStartScreen();
    });

    y += 14;
    if (g_currentUrl != ZepraBrowser::UI::kStartPageUrl) {
        const float bw = panelTextButton(x, y, "Show start screen", []() { onNavigate(ZepraBrowser::UI::kStartPageUrl); });
        x += bw + 8;
    }
    panelTextButton(x, y, "Reset look", []() {
        const UD::Settings fresh;
        g_settings.layout = fresh.layout;
        g_settings.colors = fresh.colors;
        g_settings.glassLevel = fresh.glassLevel;
        g_settings.glassEffects = fresh.glassEffects;
        g_settings.smoothMotion = fresh.smoothMotion;
        g_settings.tintFromPage = fresh.tintFromPage;
        g_settings.wallpaper = fresh.wallpaper;
        g_settings.startClock = fresh.startClock;
        g_settings.startFont = fresh.startFont;
        g_settings.clock24h = fresh.clock24h;
        g_settings.showFavorites = fresh.showFavorites;
        g_settings.showFrequent = fresh.showFrequent;
        g_leftSidebarVisible = true;
        saveStartScreen();
    }, false, true);
    y += 40;
    return y - y0;
}
