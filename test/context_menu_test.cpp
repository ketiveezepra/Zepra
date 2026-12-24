// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// The browser's pop-up menu (placement inside the window, keyboard, rows
// that run) and what the context menus hold for each thing under the pointer.

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

#include "browser/mouse_handler.h"
#include "context_menu_builder.hpp"

using ZepraBrowser::ContextMenu;
using ZepraBrowser::ContextMenuItem;
using ZepraBrowser::MenuSegment;
namespace CM = ZepraBrowser::ContextMenus;
using K = NXRender::KeyCode;

namespace {

// 7px per byte: wide enough to tell short and long labels apart
float measure(const std::string& s) { return 7.0f * (float)s.size(); }

std::vector<std::string> labels(const ContextMenu& m) {
    std::vector<std::string> out;
    for (const ContextMenuItem& i : m.items) out.push_back(i.separator ? "-" : i.label);
    return out;
}

bool has(const ContextMenu& m, const std::string& label) {
    auto l = labels(m);
    return std::find(l.begin(), l.end(), label) != l.end();
}

const ContextMenuItem* item(const ContextMenu& m, const std::string& label) {
    for (const ContextMenuItem& i : m.items) {
        if (i.label == label) return &i;
    }
    return nullptr;
}

ContextMenu simpleMenu(int rows) {
    ContextMenu m;
    for (int i = 0; i < rows; i++) m.add("Row " + std::to_string(i), [] {});
    return m;
}

struct Recorder {
    std::vector<std::string> calls;
    CM::PageActions page() {
        CM::PageActions a;
        a.openInThisTab = [this](const std::string& u) { calls.push_back("open " + u); };
        a.openInBackgroundTab = [this](const std::string& u) { calls.push_back("bg " + u); };
        a.download = [this](const std::string& u) { calls.push_back("download " + u); };
        a.copyText = [this](const std::string& t) { calls.push_back("copy " + t); };
        a.bookmark = [this](const std::string& u, const std::string& t) { calls.push_back("bookmark " + u + " " + t); };
        a.search = [this](const std::string& q) { calls.push_back("search " + q); };
        a.back = [this] { calls.push_back("back"); };
        a.forward = [this] { calls.push_back("forward"); };
        a.reload = [this] { calls.push_back("reload"); };
        a.cut = [this] { calls.push_back("cut"); };
        a.copy = [this] { calls.push_back("copy"); };
        a.paste = [this] { calls.push_back("paste"); };
        a.selectAll = [this] { calls.push_back("selectAll"); };
        a.inspect = [this] { calls.push_back("inspect"); };
        a.measure = measure;
        a.searchEngineName = "Google";
        return a;
    }
};

void run(ContextMenu& m, const std::string& label) {
    for (size_t i = 0; i < m.items.size(); i++) {
        if (m.items[i].label == label) {
            m.activate((int)i);
            return;
        }
    }
    ADD_FAILURE() << "no row " << label;
}

}  // namespace

// -- Placement --------------------------------------------------------------------

TEST(ContextMenuPlace, OpensRightAndBelowThePointer) {
    ContextMenu m = simpleMenu(3);
    m.open(100, 120, 1280, 800, measure);
    EXPECT_TRUE(m.visible);
    EXPECT_FLOAT_EQ(m.x, 100);
    EXPECT_FLOAT_EQ(m.y, 120);
    EXPECT_FLOAT_EQ(m.height, 2 * ContextMenu::kPadding + 3 * ContextMenu::kRowHeight);
}

TEST(ContextMenuPlace, WidthClampedBetweenMinAndMax) {
    ContextMenu narrow = simpleMenu(1);
    narrow.layout(measure);
    EXPECT_FLOAT_EQ(narrow.width, ContextMenu::kMinWidth);

    ContextMenu wide;
    wide.add(std::string(200, 'x'), [] {});
    wide.layout(measure);
    EXPECT_FLOAT_EQ(wide.width, ContextMenu::kMaxWidth);

    // The shortcut column widens it
    ContextMenu shortcut;
    shortcut.add(std::string(24, 'x'), [] {}, true, "Ctrl+Shift+T");
    shortcut.layout(measure);
    EXPECT_FLOAT_EQ(shortcut.width, 24 * 7 + ContextMenu::kShortcutGap + 12 * 7 + 2 * ContextMenu::kTextInset);
}

TEST(ContextMenuPlace, FlipsAtTheRightAndBottomEdges) {
    ContextMenu m = simpleMenu(4);
    m.open(1270, 790, 1280, 800, measure);
    EXPECT_FLOAT_EQ(m.x, 1270 - m.width);
    EXPECT_FLOAT_EQ(m.y, 790 - m.height);
}

TEST(ContextMenuPlace, StaysInsideAtAllFourEdges) {
    const float vw = 1024, vh = 700;
    const float points[][2] = {{0, 0}, {vw - 1, 0}, {0, vh - 1}, {vw - 1, vh - 1}, {vw / 2, vh - 3}, {vw - 3, vh / 2}};
    for (const auto& p : points) {
        ContextMenu m = simpleMenu(8);
        m.open(p[0], p[1], vw, vh, measure);
        EXPECT_GE(m.x, ContextMenu::kEdgeMargin) << p[0] << "," << p[1];
        EXPECT_GE(m.y, ContextMenu::kEdgeMargin) << p[0] << "," << p[1];
        EXPECT_LE(m.x + m.width, vw - ContextMenu::kEdgeMargin) << p[0] << "," << p[1];
        EXPECT_LE(m.y + m.height, vh - ContextMenu::kEdgeMargin) << p[0] << "," << p[1];
    }
}

TEST(ContextMenuPlace, TallerThanTheWindowStartsAtTheTopMargin) {
    ContextMenu m = simpleMenu(40);   // 40 rows do not fit 300px
    m.open(50, 150, 800, 300, measure);
    EXPECT_FLOAT_EQ(m.y, ContextMenu::kEdgeMargin);
}

TEST(ContextMenuPlace, OpenBelowAlignsTheRightEdge) {
    ContextMenu m = simpleMenu(2);
    m.openBelow(900, 40, 1000, 800, measure);
    EXPECT_FLOAT_EQ(m.x + m.width, 900);
    EXPECT_FLOAT_EQ(m.y, 40);
}

// -- Rows, mouse and keyboard ----------------------------------------------------------

TEST(ContextMenuRows, SeparatorsNeverLeadDoubleOrTrail) {
    ContextMenu m;
    m.addSeparator();
    m.add("A", [] {});
    m.addSeparator();
    m.addSeparator();
    m.add("B", [] {});
    m.addSeparator();
    m.layout(measure);
    EXPECT_EQ(labels(m), (std::vector<std::string>{"A", "-", "B"}));
}

TEST(ContextMenuRows, ClickRunsTheRowAndCloses) {
    int ran = 0;
    ContextMenu m;
    m.add("Go", [&] { ran++; });
    m.add("Off", [&] { ran += 10; }, false);
    m.open(10, 10, 800, 600, measure);
    float rowY = m.rowTop(0) + 5;
    m.hover(m.x + 20, rowY);
    EXPECT_EQ(m.hoveredIndex, 0);
    EXPECT_TRUE(m.activateAt(m.x + 20, rowY));
    EXPECT_EQ(ran, 1);
    EXPECT_FALSE(m.visible);

    // A disabled row does nothing, and the menu stays
    m.open(10, 10, 800, 600, measure);
    float offY = m.rowTop(1) + 5;
    m.hover(m.x + 20, offY);
    EXPECT_EQ(m.hoveredIndex, -1);
    EXPECT_TRUE(m.activateAt(m.x + 20, offY));
    EXPECT_EQ(ran, 1);
    EXPECT_TRUE(m.visible);
    // Outside: not the menu's
    EXPECT_FALSE(m.activateAt(m.x - 5, offY));
}

TEST(ContextMenuRows, RunCanReopenTheMenu) {
    ContextMenu m;
    m.add("Again", [&] {
        m.clear();
        m.add("Second", [] {});
        m.open(5, 5, 800, 600, measure);
    });
    m.open(10, 10, 800, 600, measure);
    m.activate(0);
    EXPECT_TRUE(m.visible);
    EXPECT_EQ(labels(m), (std::vector<std::string>{"Second"}));
}

TEST(ContextMenuKeys, ArrowsSkipSeparatorsAndDisabledRows) {
    std::vector<std::string> ran;
    ContextMenu m;
    m.add("Alpha", [&] { ran.push_back("Alpha"); });
    m.addSeparator();
    m.add("Beta", [&] { ran.push_back("Beta"); }, false);
    m.add("Gamma", [&] { ran.push_back("Gamma"); });
    m.open(0, 0, 800, 600, measure);

    EXPECT_EQ(m.handleKey(K::Down, ""), ContextMenu::KeyResult::Handled);
    EXPECT_EQ(m.hoveredIndex, 0);
    m.handleKey(K::Down, "");
    EXPECT_EQ(m.hoveredIndex, 3);   // past the separator and the disabled Beta
    m.handleKey(K::Down, "");
    EXPECT_EQ(m.hoveredIndex, 0);   // wraps
    m.handleKey(K::Up, "");
    EXPECT_EQ(m.hoveredIndex, 3);
    m.handleKey(K::Home, "");
    EXPECT_EQ(m.hoveredIndex, 0);
    m.handleKey(K::End, "");
    EXPECT_EQ(m.hoveredIndex, 3);
    EXPECT_EQ(m.handleKey(K::Enter, ""), ContextMenu::KeyResult::Handled);
    EXPECT_EQ(ran, (std::vector<std::string>{"Gamma"}));
    EXPECT_FALSE(m.visible);
}

TEST(ContextMenuKeys, LettersJumpAndEscapeCloses) {
    ContextMenu m;
    m.add("Copy", [] {});
    m.add("Cut", [] {});
    m.add("Paste", [] {});
    m.open(0, 0, 800, 600, measure);
    m.handleKey(K::P, "p");
    EXPECT_EQ(m.hoveredIndex, 2);
    m.handleKey(K::C, "c");
    EXPECT_EQ(m.hoveredIndex, 0);
    m.handleKey(K::C, "C");
    EXPECT_EQ(m.hoveredIndex, 1);
    // A modifier alone keeps it; an unrelated key is left to the browser
    EXPECT_EQ(m.handleKey(K::Shift, ""), ContextMenu::KeyResult::Handled);
    EXPECT_EQ(m.handleKey(K::F5, ""), ContextMenu::KeyResult::Ignored);
    EXPECT_EQ(m.handleKey(K::Escape, ""), ContextMenu::KeyResult::Closed);
    EXPECT_FALSE(m.visible);

    m.open(0, 0, 800, 600, measure);
    EXPECT_EQ(m.handleKey(K::Tab, ""), ContextMenu::KeyResult::Closed);
}

TEST(ContextMenuSegments, ButtonsRunAndKeepTheMenuOpen) {
    int zoom = 100;
    ContextMenu m;
    m.add("New Tab", [] {});
    m.addSegments("Zoom", {{"-", [&] { zoom -= 10; }, true},
                           {"100%", [&] { zoom = 100; }, true},
                           {"+", [&] { zoom += 10; }, true}});
    m.open(0, 0, 800, 600, measure);
    ASSERT_EQ(m.items[1].segmentWidths.size(), 3u);
    float rowY = m.rowTop(1) + 5;
    float plusX = m.segmentLeft(1, 2) + 4;
    EXPECT_EQ(m.segmentAt(1, plusX), 2);
    m.activateAt(plusX, rowY);
    EXPECT_EQ(zoom, 110);
    EXPECT_TRUE(m.visible);
    // The label is not a button
    m.activateAt(m.x + 20, rowY);
    EXPECT_EQ(zoom, 110);
    // Keyboard: Down reaches the row on its first button, Right moves, Enter runs
    m.hoveredIndex = 0;
    m.handleKey(K::Down, "");
    EXPECT_EQ(m.hoveredIndex, 1);
    EXPECT_EQ(m.hoveredSegment, 0);
    m.handleKey(K::Enter, "");
    EXPECT_EQ(zoom, 100);
    m.handleKey(K::Right, "");
    m.handleKey(K::Right, "");
    m.handleKey(K::Space, "");
    EXPECT_EQ(zoom, 110);
    // Segments sit inside the menu, right of the label
    EXPECT_GT(m.segmentLeft(1, 0), m.x + ContextMenu::kTextInset + measure("Zoom"));
    EXPECT_LE(m.segmentLeft(1, 2) + m.items[1].segmentWidths[2], m.x + m.width);
}

// -- What the page menu holds ---------------------------------------------------------------

TEST(PageMenu, BarePageHasBackForwardReloadFromHistory) {
    Recorder r;
    CM::ContextInfo info;
    info.canBack = true;
    info.canFwd = false;
    ContextMenu m;
    CM::buildPageMenu(m, info, r.page());
    EXPECT_EQ(labels(m), (std::vector<std::string>{"Back", "Forward", "Reload", "-", "Inspect Element"}));
    EXPECT_TRUE(item(m, "Back")->selectable());
    EXPECT_FALSE(item(m, "Forward")->selectable());
    run(m, "Back");
    EXPECT_EQ(r.calls, (std::vector<std::string>{"back"}));
}

TEST(PageMenu, LinkMenu) {
    Recorder r;
    CM::ContextInfo info;
    info.linkUrl = "https://example.com/a";
    info.linkText = "  Example\n  link ";
    info.canBack = true;
    ContextMenu m;
    CM::buildPageMenu(m, info, r.page());
    EXPECT_EQ(labels(m), (std::vector<std::string>{"Open Link", "Open Link in New Tab", "Download Linked File", "-",
                                                   "Copy Link Address", "Copy Link Text", "Bookmark Link", "-",
                                                   "Inspect Element"}));
    EXPECT_FALSE(has(m, "Back"));   // the page's rows are left out on a link
    run(m, "Open Link in New Tab");
    run(m, "Copy Link Text");
    run(m, "Bookmark Link");
    run(m, "Download Linked File");
    EXPECT_EQ(r.calls, (std::vector<std::string>{"bg https://example.com/a", "copy Example link",
                                                 "bookmark https://example.com/a Example link",
                                                 "download https://example.com/a"}));
}

TEST(PageMenu, ImageInsideALinkHasBoth) {
    Recorder r;
    CM::ContextInfo info;
    info.linkUrl = "https://example.com/page";
    info.imageUrl = "https://example.com/pic.png";
    ContextMenu m;
    CM::buildPageMenu(m, info, r.page());
    EXPECT_TRUE(has(m, "Open Link"));
    EXPECT_TRUE(has(m, "Open Image in New Tab"));
    EXPECT_TRUE(has(m, "Save Image"));
    EXPECT_TRUE(has(m, "Copy Image Address"));
    EXPECT_FALSE(has(m, "Copy Image"));   // only its address can be copied
    run(m, "Save Image");
    EXPECT_EQ(r.calls, (std::vector<std::string>{"download https://example.com/pic.png"}));
}

TEST(PageMenu, NoLinkTextRowForAnImageOnlyLink) {
    Recorder r;
    CM::ContextInfo info;
    info.linkUrl = "https://example.com/";
    info.linkText = " \n ";
    ContextMenu m;
    CM::buildPageMenu(m, info, r.page());
    EXPECT_FALSE(has(m, "Copy Link Text"));
}

TEST(PageMenu, VideoRowsAndTheMediaHook) {
    Recorder r;
    CM::ContextInfo info;
    info.mediaSrc = "https://example.com/v.webm";
    info.mediaIsVideo = true;
    CM::PageActions a = r.page();
    ContextMenu m;
    CM::buildPageMenu(m, info, a);
    EXPECT_TRUE(has(m, "Open Video in New Tab"));
    EXPECT_TRUE(has(m, "Save Video"));
    EXPECT_TRUE(has(m, "Copy Video Address"));
    EXPECT_FALSE(has(m, "Back"));

    a.mediaItems = [](ContextMenu& menu, const CM::ContextInfo&) { menu.add("Loop", [] {}); };
    CM::buildPageMenu(m, info, a);
    EXPECT_TRUE(has(m, "Loop"));

    // A stream without an address: no open/save/copy rows
    info.mediaSrc = "blob:https://example.com/1234";
    CM::buildPageMenu(m, info, r.page());
    EXPECT_FALSE(has(m, "Open Video in New Tab"));
    EXPECT_FALSE(has(m, "Save Video"));
}

TEST(PageMenu, SelectionCopiesAndSearches) {
    Recorder r;
    CM::ContextInfo info;
    info.hasSelection = true;
    info.selection = "zepra\n   browser";
    ContextMenu m;
    CM::buildPageMenu(m, info, r.page());
    EXPECT_EQ(labels(m), (std::vector<std::string>{"Copy", "Search Google for \"zepra browser\"", "-",
                                                   "Inspect Element"}));
    run(m, "Search Google for \"zepra browser\"");
    EXPECT_EQ(r.calls, (std::vector<std::string>{"search zepra browser"}));
}

TEST(PageMenu, FieldRowsFollowItsSelectionAndTheClipboard) {
    Recorder r;
    CM::ContextInfo info;
    info.editable = true;
    ContextMenu m;
    CM::buildPageMenu(m, info, r.page());
    EXPECT_EQ(labels(m), (std::vector<std::string>{"Cut", "Copy", "Paste", "Select All", "-", "Inspect Element"}));
    EXPECT_FALSE(item(m, "Cut")->selectable());
    EXPECT_FALSE(item(m, "Copy")->selectable());
    EXPECT_FALSE(item(m, "Paste")->selectable());
    EXPECT_TRUE(item(m, "Select All")->selectable());

    info.editableHasSelection = true;
    info.selection = "typed";
    info.clipboardHasText = true;
    CM::buildPageMenu(m, info, r.page());
    EXPECT_TRUE(item(m, "Cut")->selectable());
    EXPECT_TRUE(item(m, "Copy")->selectable());
    EXPECT_TRUE(item(m, "Paste")->selectable());
    EXPECT_TRUE(has(m, "Search Google for \"typed\""));
    run(m, "Paste");
    EXPECT_EQ(r.calls, (std::vector<std::string>{"paste"}));
}

TEST(PageMenu, ShortcutsComeFromTheTable) {
    Recorder r;
    CM::PageActions a = r.page();
    a.shortcut = [](const std::string& id) { return id == "edit.copy" ? std::string("Ctrl+C") : std::string(); };
    CM::ContextInfo info;
    info.editable = true;
    ContextMenu m;
    CM::buildPageMenu(m, info, a);
    EXPECT_EQ(item(m, "Copy")->shortcut, "Ctrl+C");
    EXPECT_EQ(item(m, "Cut")->shortcut, "");
}

TEST(PageMenu, UnsetActionsLeaveRowsDisabled) {
    CM::PageActions none;
    CM::ContextInfo info;
    info.linkUrl = "https://example.com/";
    ContextMenu m;
    CM::buildPageMenu(m, info, none);
    for (const ContextMenuItem& i : m.items) EXPECT_FALSE(i.selectable()) << i.label;
    EXPECT_FALSE(has(m, "Bookmark Link"));
    EXPECT_FALSE(has(m, "Inspect Element"));
}

TEST(SearchLabel, CutAtUtf8BoundaryToFit) {
    // "日本語" is three 3-byte characters
    std::string sel;
    for (int i = 0; i < 40; i++) sel += "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E";
    std::string label = CM::searchLabel("Google", sel, 300, measure);
    EXPECT_LE(measure(label), 300);
    EXPECT_EQ(label.rfind("Search Google for \"", 0), 0u);
    EXPECT_EQ(label.substr(label.size() - 4), "...\"");
    // Every multi-byte character is whole: no lead byte without its continuation bytes
    for (size_t i = 0; i < label.size();) {
        unsigned char c = (unsigned char)label[i];
        size_t n = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
        ASSERT_LE(i + n, label.size());
        for (size_t k = 1; k < n; k++) EXPECT_EQ((unsigned char)label[i + k] & 0xC0, 0x80);
        i += n;
    }
    EXPECT_EQ(CM::searchLabel("Bing", "short", 300, measure), "Search Bing for \"short\"");
}

TEST(SearchLabel, CollapseKeepsWholeCharacters) {
    EXPECT_EQ(CM::collapseForLabel("  a \t\n b  ", 100), "a b");
    // 2 bytes left for a 3-byte character: it is left out, not split
    EXPECT_EQ(CM::collapseForLabel("ab\xE6\x97\xA5", 4), "ab");
    // A sequence cut off at the end of the input is dropped
    EXPECT_EQ(CM::collapseForLabel("ab\xE6\x97", 10), "ab");
}

// -- Tab, address bar and bookmark menus ------------------------------------------------------

TEST(TabMenu, RowsAndWhenTheyApply) {
    std::vector<std::string> calls;
    CM::TabActions a;
    a.newTab = [&] { calls.push_back("new"); };
    a.reload = [&](int id) { calls.push_back("reload " + std::to_string(id)); };
    a.duplicate = [&](int id) { calls.push_back("dup " + std::to_string(id)); };
    a.close = [&](int id) { calls.push_back("close " + std::to_string(id)); };
    a.closeOthers = [&](int id) { calls.push_back("others " + std::to_string(id)); };
    a.closeToRight = [&](int id) { calls.push_back("right " + std::to_string(id)); };
    a.reopenClosed = [&] { calls.push_back("reopen"); };
    a.setMuted = [&](int id, bool muted) { calls.push_back("mute " + std::to_string(id) + (muted ? " on" : " off")); };

    CM::TabInfo tab;
    tab.id = 7;
    tab.index = 2;
    tab.count = 3;   // the last tab
    tab.canReopenClosed = false;
    ContextMenu m;
    CM::buildTabMenu(m, tab, a);
    EXPECT_EQ(labels(m), (std::vector<std::string>{"New Tab", "-", "Reload Tab", "Duplicate Tab", "-", "Close Tab",
                                                   "Close Other Tabs", "Close Tabs to the Right", "-",
                                                   "Reopen Closed Tab"}));
    EXPECT_FALSE(has(m, "Mute Tab"));   // the media controls have not said they can
    EXPECT_FALSE(item(m, "Close Tabs to the Right")->selectable());
    EXPECT_TRUE(item(m, "Close Other Tabs")->selectable());
    EXPECT_FALSE(item(m, "Reopen Closed Tab")->selectable());
    run(m, "Close Other Tabs");
    run(m, "Duplicate Tab");

    tab.index = 0;
    tab.count = 1;
    tab.canReopenClosed = true;
    tab.canMute = true;
    tab.muted = true;
    CM::buildTabMenu(m, tab, a);
    EXPECT_FALSE(item(m, "Close Other Tabs")->selectable());
    EXPECT_TRUE(item(m, "Reopen Closed Tab")->selectable());
    run(m, "Unmute Tab");
    run(m, "Reopen Closed Tab");
    EXPECT_EQ(calls, (std::vector<std::string>{"others 7", "dup 7", "mute 7 off", "reopen"}));

    // Pinning, when the strip can
    calls.clear();
    EXPECT_FALSE(has(m, "Pin Tab"));
    a.setPinned = [&](int id, bool pinned) { calls.push_back("pin " + std::to_string(id) + (pinned ? " on" : " off")); };
    CM::buildTabMenu(m, tab, a);
    run(m, "Pin Tab");
    tab.pinned = true;
    CM::buildTabMenu(m, tab, a);
    run(m, "Unpin Tab");
    EXPECT_EQ(calls, (std::vector<std::string>{"pin 7 on", "pin 7 off"}));
}

TEST(AddressMenu, PasteAndGoNeedsClipboardText) {
    int pasteAndGo = 0;
    CM::AddressActions a;
    a.cut = [] {};
    a.copy = [] {};
    a.paste = [] {};
    a.pasteAndGo = [&] { pasteAndGo++; };
    a.selectAll = [] {};
    CM::AddressInfo info;
    info.hasText = true;
    info.hasSelection = true;
    ContextMenu m;
    CM::buildAddressMenu(m, info, a);
    EXPECT_EQ(labels(m), (std::vector<std::string>{"Cut", "Copy", "Paste", "Paste and Go", "-", "Select All"}));
    EXPECT_FALSE(item(m, "Paste and Go")->selectable());
    EXPECT_TRUE(item(m, "Cut")->selectable());

    info.clipboardHasText = true;
    info.hasSelection = false;
    CM::buildAddressMenu(m, info, a);
    EXPECT_FALSE(item(m, "Cut")->selectable());
    EXPECT_TRUE(item(m, "Paste")->selectable());
    run(m, "Paste and Go");
    EXPECT_EQ(pasteAndGo, 1);
}

TEST(BookmarkMenu, OpenOpenInNewTabDelete) {
    std::vector<std::string> calls;
    CM::BookmarkActions a;
    a.open = [&](const std::string& u) { calls.push_back("open " + u); };
    a.openInBackgroundTab = [&](const std::string& u) { calls.push_back("bg " + u); };
    a.remove = [&](const std::string& u) { calls.push_back("rm " + u); };
    ContextMenu m;
    CM::buildBookmarkMenu(m, "https://k.example/", a);
    EXPECT_EQ(labels(m), (std::vector<std::string>{"Open", "Open in New Tab", "-", "Delete"}));
    run(m, "Open in New Tab");
    run(m, "Delete");
    EXPECT_EQ(calls, (std::vector<std::string>{"bg https://k.example/", "rm https://k.example/"}));
}
