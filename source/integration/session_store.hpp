// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

// Tabs that outlive their window: the stack of closed tabs (Ctrl+Shift+T), and
// the data the start page shows (Favorites, Frequently Visited, the offer to
// reopen the last session). No window, DOM or network code here: the browser
// glue in zepra_browser.cpp fills these from its tabs and stores, and the
// session file itself is UserData::Session (user_data.hpp).

#include <cstddef>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "user_data.hpp"

namespace ZepraBrowser::SessionStore {

using Page = UserData::SessionPage;

// ---------------------------------------------------------------------------
// Closed tabs
// ---------------------------------------------------------------------------

/// What a closed tab gets back when it is reopened
struct ClosedTab {
    Page page;                    // the page it showed, with its scroll position
    std::vector<Page> back;
    std::vector<Page> forward;
    size_t index = 0;             // where it was in the tab strip
    std::string storageKey;       // whose sessionStorage of the tab this is: the page's
    std::string sessionStorage;   // StorageBroker::saveSession()
};

/// The last closed tabs, newest last; the oldest go past kMax
class ClosedTabs {
public:
    static constexpr size_t kMax = 25;

    /// Keeps the tab unless it showed nothing worth reopening (a blank or start page)
    bool push(ClosedTab tab);
    /// The most recently closed tab, taken off the stack
    std::optional<ClosedTab> pop();
    /// The closed tab at `at`, 0 the most recent, taken off the stack
    std::optional<ClosedTab> take(size_t at);
    /// The closed tab at `at`, 0 the most recent (at < size())
    const ClosedTab& recent(size_t at) const { return tabs_[tabs_.size() - 1 - at]; }

    bool empty() const { return tabs_.empty(); }
    size_t size() const { return tabs_.size(); }
    const ClosedTab* newest() const { return tabs_.empty() ? nullptr : &tabs_.back(); }
    void clear() { tabs_.clear(); }
    /// The user clears the data of a site: a tab that comes back has none of it
    void forgetSessionStorage(const std::string& storageKey) {
        for (ClosedTab& tab : tabs_) if (tab.storageKey == storageKey) tab.sessionStorage.clear();
    }

    /// Whether a page is one a reopened tab would show (not zepra://, about:blank or empty)
    static bool worthKeeping(const std::string& url);

private:
    std::deque<ClosedTab> tabs_;
};

/// The last `max` pages of a Back or Forward stack (the nearest ones)
std::vector<Page> trimStack(const std::vector<Page>& pages, size_t max = UserData::Session::kMaxStack);

// ---------------------------------------------------------------------------
// The start page
// ---------------------------------------------------------------------------

struct Tile {
    std::string url;
    std::string title;
    std::string host;   // the favicon key: lower case, no "www."
};

/// The site part of a web URL as the favicon service keys it ("" for others)
std::string tileHost(const std::string& url);

/// Bookmarked web pages, in bookmark order
std::vector<Tile> favoriteTiles(const std::vector<UserData::Bookmark>& bookmarks, size_t limit = 12);

/// The sites visited most (visits summed per host), most first; each tile opens
/// the host's most visited page. Sites already among `skip` are left out.
std::vector<Tile> frequentTiles(const std::vector<UserData::HistoryEntry>& history, size_t limit = 8,
                                const std::vector<Tile>& skip = {});

struct StartPageData {
    std::vector<Tile> favorites;
    std::vector<Tile> frequent;
    size_t restoreTabs = 0;       // tabs the "Reopen last session" link brings back (0: no link)
    bool afterCrash = false;      // the last run did not quit normally
    std::string restoreUrl;       // what the link opens
};

/// A JSON string literal (with its quotes). Safe inside <script>: <, >, &,
/// U+2028 and U+2029 are escaped, and bytes that are not UTF-8 become U+FFFD.
std::string jsonString(const std::string& text);
/// Text and attribute values for HTML (&, <, >, " and '); invalid UTF-8 becomes U+FFFD
std::string htmlEscape(const std::string& text);

/// <script>window.__zepra={favorites:[...],frequent:[...],canRestore:...}</script>
std::string startPageScript(const StartPageData& data);

/// The tile sections and the restore link as HTML. `hasIcon(host)` says whether
/// a site's icon can be shown (zepra://favicon/<host>); without one the tile
/// shows the site's first letter.
std::string startPageSections(const StartPageData& data, const std::function<bool(const std::string&)>& hasIcon);

/// The start page with the data: the script goes before </head> (else at the
/// top of <body>), the sections replace <!--zepra:sections--> (else they go
/// before </body>). A page without <body> is returned unchanged.
std::string injectStartPage(std::string html, const StartPageData& data,
                            const std::function<bool(const std::string&)>& hasIcon);

/// zepra://favicon/<host>: the host, or "" when the URL is not one
std::string faviconUrlHost(const std::string& url);

}  // namespace ZepraBrowser::SessionStore
