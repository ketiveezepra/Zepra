// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Zepra packs: the browser's own extensions. A pack is a folder with a
// pack.zepra file that says what it changes: a theme (colours, wallpaper,
// clock, layout) and rules for web pages (addresses to block, parts of a page
// to hide, styles for a site). A pack never runs code and its styles may not
// load anything, so it cannot read pages or send anything anywhere.
// resources/extensions/README.md documents the format.
//
// Nothing here reads the disk or draws: the caller hands in the text and a
// reader for the pack's other files (UI/browser/packs_ui.hpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace ZepraBrowser::Packs {

inline constexpr const char* kManifestName = "pack.zepra";
inline constexpr const char* kPageUrl = "zepra://extensions";
inline constexpr int kFormat = 1;
inline constexpr size_t kMaxFileBytes = 2 * 1024 * 1024;   // a manifest or a style file
inline constexpr size_t kMaxRules = 50000;                 // block and allow rules of a pack
inline constexpr size_t kMaxWildcards = 1000;              // of those, the ones with a * or a path
inline constexpr size_t kMaxPacks = 64;

// ---------------------------------------------------------------------------
// A pack
// ---------------------------------------------------------------------------

struct Theme {
    std::optional<uint32_t> accent;    // 0xRRGGBB
    std::vector<uint32_t> backdrop;    // none, or three
    std::string wallpaper;             // a picture in the pack's folder
    bool lightText = false;            // white text on the wallpaper
    std::string clock, font, layout;   // ids of appearance.hpp
    bool empty() const {
        return !accent && backdrop.empty() && wallpaper.empty() && clock.empty() && font.empty() && layout.empty();
    }
};

struct AddressRule {
    std::string pattern;   // lower case
    bool wildcard = false; // else a host, which covers its subdomains
    std::string site;      // only on this site's pages ("": on every one)
    bool allow = false;    // an exception to the block rules
};

struct SiteStyle {
    std::string site;      // "": every site
    std::string css;
    size_t hides = 0;      // hidden selectors in it
};

struct Pack {
    std::string id, name, version, author, description;
    Theme theme;
    std::vector<AddressRule> rules;
    std::vector<SiteStyle> styles;

    size_t blockCount() const;
    size_t hideCount() const;
    size_t styleCount() const;
};

/// Reads a file of the pack's folder by its relative path; false when there is
/// none or it is too big. The path has passed validPath().
using ReadFile = std::function<bool(const std::string& path, std::string& out)>;

struct Parsed {
    Pack pack;
    std::string error;   // "" when the pack is good; else what is wrong, with its line
    bool ok() const { return error.empty(); }
};
Parsed parse(const std::string& manifest, const ReadFile& read);

/// Whether a path stays in the pack's folder: relative, forward slashes, no "..", no hidden files
bool validPath(const std::string& path);
bool validId(const std::string& id);

/// Why a pack may not use this CSS ("" when it may): it would load something
std::string styleProblem(const std::string& css);

// ---------------------------------------------------------------------------
// The rules of every pack that is on
// ---------------------------------------------------------------------------

/// The host of a web address, lower case, without user info or port
std::string hostOf(const std::string& url);
/// Whether `host` is `site` or a subdomain of it
bool hostMatches(const std::string& host, const std::string& site);
/// `*` stands for any run of characters
bool wildcardMatches(const std::string& pattern, const std::string& text);

/// Built once when the packs change, then only read: network threads ask it
class RuleSet {
public:
    void add(const Pack& pack);
    /// The name of the pack that blocks `url` for a page, or null. Pages
    /// themselves are never blocked: the caller asks only for what they load.
    const std::string* blocks(const std::string& pageUrl, const std::string& url) const;
    /// The styles for a web page ("" for none)
    std::string styleFor(const std::string& pageUrl) const;
    bool empty() const { return rules_.empty() && styles_.empty(); }

private:
    struct Rule {
        std::string pattern, site;
        size_t pack = 0;
        bool allow = false;
    };
    std::vector<std::string> names_;
    std::vector<Rule> rules_;
    std::unordered_map<std::string, std::vector<size_t>> byHost_;
    std::vector<size_t> wildcards_;
    std::vector<SiteStyle> styles_;
};

// ---------------------------------------------------------------------------
// The list of installed packs (packs.tsv in the profile) and its page
// ---------------------------------------------------------------------------

struct Installed {
    std::string folder;
    bool on = true;
};
std::string serializeList(const std::vector<Installed>& list);
std::vector<Installed> parseList(const std::string& text);

/// zepra://extensions/<action>/<id>?folder=<path>
struct Action {
    std::string verb;     // choose, load, sample, on, off, theme, reload, remove
    std::string id;
    std::string folder;
};
/// False when the address is not one the page's buttons use
bool parseAction(const std::string& url, Action& out);
std::string percentDecode(const std::string& text, bool plusIsSpace);

/// What the Extensions page shows of a pack
struct Card {
    Pack pack;
    std::string key;      // names it in the page's links
    std::string folder;
    bool on = true;
    bool themeInUse = false;
    std::string error;    // it could not be read
};
/// The page: `html` with <!--zepra:packs--> and <!--zepra:notice--> filled in
std::string fillPage(std::string html, const std::vector<Card>& cards, const std::string& notice, bool noticeIsError);

}  // namespace ZepraBrowser::Packs
