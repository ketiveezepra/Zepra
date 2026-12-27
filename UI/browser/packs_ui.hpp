#pragma once

// Zepra packs in the browser: reading their folders, the rules and themes of
// the ones that are on, and the Extensions page (zepra://extensions, an HTML
// page in resources/extensions). The format and its checks are packs.hpp.
//
// A pack stays in the folder it was loaded from: "Reload" reads it again, and
// "Remove" only takes it off the list. Included once into zepra_browser.cpp,
// after customize_panel.hpp.

namespace PK = ZepraBrowser::Packs;

struct LoadedPack {
    std::string folder;   // as the list has it: absolute
    bool on = true;
    PK::Pack pack;
    std::string error;    // why it could not be read; its pack is then empty
};
static std::vector<LoadedPack> g_packs;
static std::string g_packNotice;          // shown once on the Extensions page
static bool g_packNoticeIsError = false;

static std::string packListPath() { return UD::profileDir() + "/packs.tsv"; }

/// A file of a pack's folder, or an empty path when it is not there or is a
/// link that leads out of the folder
static std::filesystem::path fileInPack(const std::string& folder, const std::string& name) {
    if (!PK::validPath(name)) return {};
    std::error_code ec;
    const std::filesystem::path root = std::filesystem::canonical(folder, ec);
    if (ec) return {};
    const std::filesystem::path file = std::filesystem::canonical(root / name, ec);
    if (ec || !std::filesystem::is_regular_file(file, ec)) return {};
    auto inner = file.begin();
    for (auto outer = root.begin(); outer != root.end(); ++outer, ++inner) {
        if (inner == file.end() || *inner != *outer) return {};
    }
    return file;
}

static void readPack(LoadedPack& p) {
    p.pack = {};
    p.error.clear();
    std::string manifest;
    const std::filesystem::path file = fileInPack(p.folder, PK::kManifestName);
    if (file.empty() || !readSmallFile(file, PK::kMaxFileBytes, manifest)) {
        p.error = std::string("There is no ") + PK::kManifestName + " file in this folder.";
        return;
    }
    PK::Parsed parsed = PK::parse(manifest, [&p](const std::string& name, std::string& out) {
        const std::filesystem::path path = fileInPack(p.folder, name);
        return !path.empty() && readSmallFile(path, PK::kMaxFileBytes, out);
    });
    if (parsed.ok() && !parsed.pack.theme.wallpaper.empty() && fileInPack(p.folder, parsed.pack.theme.wallpaper).empty())
        parsed.error = "The wallpaper " + parsed.pack.theme.wallpaper + " is missing.";
    p.error = parsed.error;
    if (parsed.ok()) p.pack = std::move(parsed.pack);
}

/// Gives the network threads and new pages the rules of the packs that are on
static void publishPackRules() {
    auto rules = std::make_shared<PK::RuleSet>();
    for (const LoadedPack& p : g_packs) {
        if (p.on && p.error.empty()) rules->add(p.pack);
    }
    std::lock_guard<std::mutex> lock(g_packRulesMutex);
    g_packRules = std::move(rules);
}

/// At start: every pack of the list (none in NeolyxOS Rescue)
static void loadPacks() {
    g_packs.clear();
    if (!ZepraBrowser::Recovery::extensionsAllowed()) return;
    std::string list;
    if (!readSmallFile(packListPath(), PK::kMaxFileBytes, list)) return;
    for (const PK::Installed& entry : PK::parseList(list)) {
        LoadedPack p;
        p.folder = entry.folder;
        p.on = entry.on;
        readPack(p);
        if (!p.error.empty()) std::cerr << "[Packs] " << p.folder << ": " << p.error << std::endl;
        g_packs.push_back(std::move(p));
    }
    publishPackRules();
    if (!g_packs.empty()) std::cout << "[Packs] " << g_packs.size() << " installed" << std::endl;
}

static void packsChanged() {
    std::vector<PK::Installed> list;
    for (const LoadedPack& p : g_packs) list.push_back({p.folder, p.on});
    if (!UD::writeFileAtomic(packListPath(), PK::serializeList(list))) {
        g_packNotice = "The list of packs could not be saved.";
        g_packNoticeIsError = true;
    }
    publishPackRules();
    applyAppearance();   // the theme in use may have changed or gone
}

// -- Themes (customize_panel.hpp) ------------------------------------------------------

static const LoadedPack* packWithTheme(const std::string& id) {
    for (const LoadedPack& p : g_packs) {
        if (p.on && p.error.empty() && p.pack.id == id && !p.pack.theme.empty()) return &p;
    }
    return nullptr;
}

static const PK::Theme* packTheme(const std::string& id, std::string* name) {
    const LoadedPack* p = packWithTheme(id);
    if (p && name) *name = p->pack.name;
    return p ? &p->pack.theme : nullptr;
}

static std::string packWallpaperPath(const std::string& id) {
    const LoadedPack* p = packWithTheme(id);
    if (!p || p->pack.theme.wallpaper.empty()) return {};
    return fileInPack(p->folder, p->pack.theme.wallpaper).generic_string();
}

static std::vector<PackThemeInfo> packThemes() {
    std::vector<PackThemeInfo> out;
    for (const LoadedPack& p : g_packs) {
        if (p.on && p.error.empty() && !p.pack.theme.empty()) out.push_back({p.pack.id, p.pack.name});
    }
    return out;
}

/// Everything the theme names becomes the setting; each can still be changed
/// by itself in Customize
static void usePackTheme(const LoadedPack& p) {
    const PK::Theme& theme = p.pack.theme;
    if (theme.accent || !theme.backdrop.empty()) g_settings.colors = kPackPrefix + p.pack.id;
    if (!theme.wallpaper.empty()) g_settings.wallpaper = kPackPrefix + p.pack.id;
    if (!theme.clock.empty()) g_settings.startClock = theme.clock;
    if (!theme.font.empty()) g_settings.startFont = theme.font;
    if (!theme.layout.empty()) chooseLayout(AP::layoutById(theme.layout));
    saveSettings();
}

// -- The page --------------------------------------------------------------------------

/// A file of the Extensions page: only those beside it in resources/extensions
static std::string extensionsPageFile(const std::string& href) {
    const std::string name = href.substr(0, href.find_first_of("?#"));
    if (!PK::validPath(name)) return {};
    std::error_code ec;
    return std::filesystem::absolute(std::filesystem::path(RESOURCE_PATH) / "extensions" / name, ec).generic_string();
}

static std::string buildExtensionsPage() {
    std::string html;
    if (!readSmallFile(extensionsPageFile("index.html"), PK::kMaxFileBytes, html)) {
        html = "<!DOCTYPE html><html><head><title>Extensions</title></head><body><h1>Extensions</h1>"
               "<!--zepra:notice--><p><a href=\"zepra://extensions/choose\">Load unpacked</a></p><!--zepra:packs--></body></html>";
    }
    std::vector<PK::Card> cards;
    for (size_t i = 0; i < g_packs.size(); i++) {
        const LoadedPack& p = g_packs[i];
        PK::Card card;
        card.pack = p.pack;
        card.key = std::to_string(i + 1);   // its place in the list: a pack that cannot be read has no id
        card.folder = p.folder;
        card.on = p.on;
        card.error = p.error;
        const std::string setting = kPackPrefix + p.pack.id;
        card.themeInUse = p.error.empty() && (g_settings.colors == setting || g_settings.wallpaper == setting);
        cards.push_back(std::move(card));
    }
    const std::string notice = std::exchange(g_packNotice, {});
    return PK::fillPage(std::move(html), cards, notice, std::exchange(g_packNoticeIsError, false));
}

static void showExtensionsPage() { onNavigate(PK::kPageUrl); }

static void packNotice(const std::string& message, bool isError = false) {
    g_packNotice = message;
    g_packNoticeIsError = isError;
}

/// "Load unpacked": adds the folder's pack, or reads it again when it is there already
static void installPack(std::string folder) {
    if (folder.size() > 1 && folder.front() == '~' && folder[1] == '/')
        folder = Zepra::Platform::getHomeDirectory() + folder.substr(1);
    std::error_code ec;
    // The manifest itself is as good as its folder
    std::filesystem::path path(folder);
    if (path.filename() == PK::kManifestName) path = path.parent_path();
    if (folder.empty() || !path.is_absolute()) return packNotice("Type the full path of the pack's folder.", true);
    const std::filesystem::path real = std::filesystem::canonical(path, ec);
    if (ec || !std::filesystem::is_directory(real, ec)) return packNotice("There is no folder at " + path.string(), true);

    LoadedPack p;
    p.folder = real.string();
    readPack(p);
    if (!p.error.empty()) return packNotice("The pack was not loaded. " + p.error, true);
    for (LoadedPack& known : g_packs) {
        if (known.folder == p.folder) {
            p.on = known.on;
            known = std::move(p);
            packNotice(known.pack.name + " was loaded again.");
            packsChanged();
            return;
        }
    }
    for (const LoadedPack& known : g_packs) {
        if (known.error.empty() && known.pack.id == p.pack.id)
            return packNotice("Another pack already has the id " + p.pack.id + ". Remove it first.", true);
    }
    if (g_packs.size() >= PK::kMaxPacks) return packNotice("Too many packs. Remove one first.", true);
    packNotice(p.pack.name + " is on. Reload open pages to see its rules.");
    g_packs.push_back(std::move(p));
    packsChanged();
}

static void runPackAction(const PK::Action& action) {
    if (action.verb == "choose") {
        FileChooser::open(FileChooser::Kind::PackFolder, [](const FileChooser::Answer& answer) {
            if (answer.missing) packNotice("This system has no folder window. Type the folder's path instead.", true);
            else if (!answer.path.empty()) installPack(answer.path);
            else return;
            // (the user may have gone to another page meanwhile)
            if (g_currentUrl == PK::kPageUrl) showExtensionsPage();
            else showNotice(std::exchange(g_packNotice, {}));
        });
        return;
    }
    if (action.verb == "load") installPack(action.folder);
    if (action.verb == "sample") {
        std::error_code ec;
        installPack(std::filesystem::absolute(std::filesystem::path(RESOURCE_PATH) / "extensions" / "sample", ec).string());
    }
    if (!action.id.empty()) {
        // The pack's place in the list
        size_t at = 0;
        for (char c : action.id) at = c >= '0' && c <= '9' && at < 1000 ? at * 10 + (size_t)(c - '0') : 1000;
        if (at < 1 || at > g_packs.size()) return showExtensionsPage();
        LoadedPack& p = g_packs[at - 1];
        const std::string name = p.pack.name.empty() ? std::string("The pack") : p.pack.name;
        if (action.verb == "theme") {
            if (p.on && p.error.empty() && !p.pack.theme.empty()) {
                usePackTheme(p);
                packNotice("Zepra now uses the look of " + name + ". Customize changes it back.");
            }
        } else if (action.verb == "on" || action.verb == "off") {
            p.on = action.verb == "on";
            packNotice(name + (p.on ? " is on." : " is off.") + " Reload open pages to see the change.");
            packsChanged();
        } else if (action.verb == "reload") {
            readPack(p);
            if (p.error.empty()) packNotice(p.pack.name + " was loaded again.");
            else packNotice("The pack could not be read. " + p.error, true);
            packsChanged();
        } else if (action.verb == "remove") {
            g_packs.erase(g_packs.begin() + (std::ptrdiff_t)(at - 1));
            packNotice(name + " was removed. Its folder is still on your computer.");
            packsChanged();
        }
    }
    showExtensionsPage();
}

/// A button of the Extensions page. False when `url` is not one, or when it
/// was not pressed there: any other page, and the address bar, cannot act.
static bool handlePackAction(const std::string& url, const std::string& fromUrl) {
    PK::Action action;
    if (!PK::parseAction(url, action)) return false;
    if (fromUrl != PK::kPageUrl || !ZepraBrowser::Recovery::extensionsAllowed()) {
        std::cout << "[Packs] Ignored " << url << std::endl;
        return false;
    }
    runPackAction(action);
    return true;
}
