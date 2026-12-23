// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// The address bar's editing model (select all on focus, Escape, undo, the
// inline completion, macOS keys) and its drop-down rows.
#include <gtest/gtest.h>

#include "address_field.hpp"
#include "address_suggest.hpp"

using ZepraBrowser::AddressField;
using NXRender::KeyCode;
namespace AS = ZepraBrowser::AddressSuggest;
using Action = AddressField::Action;

namespace {

Action type(AddressField& f, const std::string& s) {
    Action last = Action::Ignored;
    // one key per code point, as the window sends them
    size_t i = 0;
    while (i < s.size()) {
        size_t n = 1;
        while (i + n < s.size() && ((unsigned char)s[i + n] & 0xC0) == 0x80) ++n;
        last = f.onKey(KeyCode::Unknown, s.substr(i, n), false, false, false);
        i += n;
    }
    return last;
}

Action key(AddressField& f, KeyCode k, bool primary = false, bool shift = false, bool alt = false, bool mac = false,
           bool ctrl = false) {
    return f.onKey(k, "", primary, shift, alt, mac, ctrl);
}

}  // namespace

TEST(AddressField, FocusSelectsAllAndTypingReplacesIt) {
    AddressField f;
    f.focus("https://example.com/page");
    EXPECT_TRUE(f.focused());
    EXPECT_TRUE(f.allSelected());
    EXPECT_EQ(type(f, "w"), Action::Edited);
    EXPECT_EQ(f.text(), "w");
    EXPECT_EQ(f.caret(), 1u);
    EXPECT_FALSE(f.hasSelection());
}

TEST(AddressField, ModifiedKeysDoNotType) {
    AddressField f;
    f.focus("");
    EXPECT_EQ(f.onKey(KeyCode::Equals, "=", true, false, false), Action::Ignored);   // Ctrl+= is zoom
    EXPECT_EQ(f.onKey(KeyCode::D, "d", false, false, true), Action::Ignored);       // Alt+D is the browser's
    EXPECT_EQ(f.onKey(KeyCode::T, "t", true, false, false), Action::Ignored);
    EXPECT_EQ(f.text(), "");
    // Shift alone types
    EXPECT_EQ(f.onKey(KeyCode::A, "A", false, true, false), Action::Edited);
    EXPECT_EQ(f.text(), "A");
}

TEST(AddressField, WordMovesAndShiftSelection) {
    AddressField f;
    f.focus("");
    type(f, "foo bar baz");
    key(f, KeyCode::Left, true);   // Ctrl+Left: before "baz"
    EXPECT_EQ(f.caret(), 8u);
    key(f, KeyCode::Left, true, true);   // Ctrl+Shift+Left: select "bar "
    EXPECT_EQ(f.selectedText(), "bar ");
    key(f, KeyCode::Home);
    EXPECT_EQ(f.caret(), 0u);
    EXPECT_FALSE(f.hasSelection());
    key(f, KeyCode::End, false, true);
    EXPECT_TRUE(f.allSelected());
    key(f, KeyCode::Right);
    EXPECT_EQ(f.caret(), f.text().size());
    // Ctrl+Backspace erases the word before the caret
    EXPECT_EQ(key(f, KeyCode::Backspace, true), Action::Edited);
    EXPECT_EQ(f.text(), "foo bar ");
    key(f, KeyCode::Home);
    EXPECT_EQ(key(f, KeyCode::Delete), Action::Edited);
    EXPECT_EQ(f.text(), "oo bar ");
}

TEST(AddressField, Utf8Backspace) {
    AddressField f;
    f.focus("");
    type(f, "caf\xC3\xA9 \xF0\x9F\x98\x80");   // "café 😀"
    EXPECT_EQ(key(f, KeyCode::Backspace), Action::Edited);
    EXPECT_EQ(f.text(), "caf\xC3\xA9 ");
    key(f, KeyCode::Backspace);
    key(f, KeyCode::Backspace);
    EXPECT_EQ(f.text(), "caf");
    key(f, KeyCode::Left);
    EXPECT_EQ(f.caret(), 2u);
}

TEST(AddressField, EscapeRevertsThenBlurs) {
    AddressField f;
    f.focus("https://example.com/");
    type(f, "news");
    EXPECT_EQ(key(f, KeyCode::Escape), Action::Reverted);
    EXPECT_EQ(f.text(), "https://example.com/");
    EXPECT_TRUE(f.allSelected());
    EXPECT_EQ(key(f, KeyCode::Escape), Action::Blur);
    // Undo brings the typed text back after a revert
    EXPECT_TRUE(f.undo());
    EXPECT_EQ(f.text(), "news");
}

TEST(AddressField, UndoMergesTypingInARow) {
    AddressField f;
    f.focus("old");
    type(f, "abc");
    EXPECT_EQ(f.text(), "abc");
    key(f, KeyCode::Backspace);
    EXPECT_EQ(f.text(), "ab");
    EXPECT_EQ(key(f, KeyCode::Z, true), Action::Edited);
    EXPECT_EQ(f.text(), "abc");
    EXPECT_EQ(key(f, KeyCode::Z, true), Action::Edited);
    EXPECT_EQ(f.text(), "old");
    EXPECT_TRUE(f.allSelected());
    EXPECT_EQ(key(f, KeyCode::Z, true), Action::Moved);   // nothing more
    EXPECT_EQ(key(f, KeyCode::Z, true, true), Action::Edited);   // Ctrl+Shift+Z: redo
    EXPECT_EQ(f.text(), "abc");
    EXPECT_EQ(key(f, KeyCode::Y, true), Action::Edited);         // Ctrl+Y: redo
    EXPECT_EQ(f.text(), "ab");
}

TEST(AddressField, ClipboardActions) {
    AddressField f;
    f.focus("https://example.com");
    EXPECT_EQ(key(f, KeyCode::C, true), Action::Copy);
    EXPECT_EQ(f.selectedText(), "https://example.com");
    EXPECT_EQ(key(f, KeyCode::X, true), Action::Cut);
    EXPECT_EQ(f.lastCut(), "https://example.com");
    EXPECT_EQ(f.text(), "");
    EXPECT_EQ(key(f, KeyCode::V, true), Action::Paste);
    f.paste("  https://a.test/x\n");
    EXPECT_EQ(f.text(), "https://a.test/x");
    f.selectAll();
    f.paste("line one\r\nline two");
    EXPECT_EQ(f.text(), "line one line two");
    EXPECT_EQ(key(f, KeyCode::A, true), Action::Moved);
    EXPECT_TRUE(f.allSelected());
}

TEST(AddressField, InlineCompletion) {
    AddressField f;
    f.focus("");
    type(f, "git");
    EXPECT_TRUE(f.lastEditInserted());
    EXPECT_TRUE(f.complete("github.com"));
    EXPECT_EQ(f.text(), "github.com");
    EXPECT_EQ(f.typed(), "git");
    EXPECT_EQ(f.selectedText(), "hub.com");
    // Typing replaces the completion
    type(f, "l");
    EXPECT_EQ(f.text(), "gitl");
    EXPECT_FALSE(f.hasCompletion());
    // Backspace takes only the completion away
    key(f, KeyCode::Backspace);
    EXPECT_TRUE(f.complete("github.com"));
    EXPECT_EQ(key(f, KeyCode::Backspace), Action::Edited);
    EXPECT_FALSE(f.lastEditInserted());
    EXPECT_EQ(f.text(), "git");
    // Enter accepts it
    EXPECT_TRUE(f.complete("GitHub.com"));
    EXPECT_EQ(f.text(), "gitHub.com");
    EXPECT_EQ(key(f, KeyCode::Enter), Action::Commit);
    EXPECT_EQ(f.text(), "gitHub.com");
    EXPECT_FALSE(f.hasCompletion());
    // Never when the caret is not at the end or it does not match
    f.focus("");
    type(f, "abc");
    key(f, KeyCode::Left);
    EXPECT_FALSE(f.complete("abcdef"));
    key(f, KeyCode::End);
    EXPECT_FALSE(f.complete("xbcdef"));
    EXPECT_FALSE(f.complete("abc"));
}

TEST(AddressField, EscapeDropsTheCompletionWithTheEdit) {
    AddressField f;
    f.focus("https://zepra.test/");
    type(f, "gi");
    f.complete("github.com");
    EXPECT_EQ(key(f, KeyCode::Escape), Action::Reverted);
    EXPECT_EQ(f.text(), "https://zepra.test/");
    EXPECT_FALSE(f.hasCompletion());
}

TEST(AddressField, AdoptTakesOverExternalText) {
    AddressField f;
    f.focus("a");
    f.adopt("https://loaded.test/");
    EXPECT_EQ(f.text(), "https://loaded.test/");
    EXPECT_EQ(f.caret(), f.text().size());
    EXPECT_FALSE(f.hasSelection());
}

TEST(AddressField, MacKeys) {
    AddressField f;
    f.focus("");
    type(f, "one two three");
    // Option+Left: a word; Cmd+Left: the start; Cmd+Right: the end
    f.onKey(KeyCode::Left, "", false, false, true, true);
    EXPECT_EQ(f.caret(), 8u);
    f.onKey(KeyCode::Left, "", true, false, false, true);
    EXPECT_EQ(f.caret(), 0u);
    f.onKey(KeyCode::Right, "", true, false, false, true);
    EXPECT_EQ(f.caret(), f.text().size());
    // Control+A / Control+E: line start and end
    f.onKey(KeyCode::A, "", false, false, false, true, true);
    EXPECT_EQ(f.caret(), 0u);
    f.onKey(KeyCode::E, "", false, false, false, true, true);
    EXPECT_EQ(f.caret(), f.text().size());
    // Cmd+Backspace: everything before the caret
    EXPECT_EQ(f.onKey(KeyCode::Backspace, "", true, false, false, true), Action::Edited);
    EXPECT_EQ(f.text(), "");
    // Option types its characters on macOS
    EXPECT_EQ(f.onKey(KeyCode::E, "\xC2\xB4", false, false, true, true), Action::Edited);
    EXPECT_EQ(f.text(), "\xC2\xB4");
}

TEST(AddressSuggest, RowsFromHistoryBookmarksAndSearch) {
    std::vector<AS::Page> history = {
        {"https://news.example.com/today", "Today's news", 2},
        {"https://www.github.com/ketiveeai", "KetiveeAI on GitHub", 9},
        {"https://docs.github.com/", "GitHub Docs", 3},
        {"https://example.org/gitlab-notes", "Notes", 20},
    };
    std::vector<AS::Page> bookmarks = {
        {"https://github.com/ketiveeai/", "Zepra repo", 0},   // same page as history (trailing slash)
        {"https://gitea.example/", "Gitea", 0},
    };
    auto rows = AS::build("git", history, bookmarks);
    ASSERT_GE(rows.size(), 4u);
    // Prefix matches first (most visits first), then pages that only contain it
    EXPECT_EQ(rows[0].url, "https://www.github.com/ketiveeai");
    EXPECT_EQ(rows[1].url, "https://example.org/gitlab-notes");
    // docs.github.com does not start with "git" but contains it: listed after the prefix ones
    bool sawGitea = false;
    for (const auto& r : rows) {
        EXPECT_NE(r.url, "https://github.com/ketiveeai/");   // listed once
        if (r.url == "https://gitea.example/") {
            sawGitea = true;
            EXPECT_EQ(r.kind, AS::Row::Kind::Bookmark);
        }
    }
    EXPECT_TRUE(sawGitea);
    EXPECT_EQ(rows.back().kind, AS::Row::Kind::Search);
    EXPECT_EQ(rows.back().title, "git");

    EXPECT_TRUE(AS::build("   ", history, bookmarks).empty());
    auto none = AS::build("zzz", history, bookmarks);
    ASSERT_EQ(none.size(), 1u);
    EXPECT_EQ(none[0].kind, AS::Row::Kind::Search);
}

TEST(AddressSuggest, RowsAreCapped) {
    std::vector<AS::Page> history;
    for (int i = 0; i < 50; i++) history.push_back({"https://site" + std::to_string(i) + ".test/", "", i});
    auto rows = AS::build("site", history, {}, 6);
    EXPECT_EQ(rows.size(), 7u);   // six pages and the search
    EXPECT_EQ(rows[0].url, "https://site49.test/");
}

TEST(AddressSuggest, InlineCompletionOfHosts) {
    std::vector<AS::Page> history = {
        {"https://www.github.com/ketiveeai/zepra", "", 5},
        {"https://gitlab.com/", "", 1},
        {"http://localhost:8080/app", "", 2},
    };
    EXPECT_EQ(AS::inlineCompletion("git", history, {}), "github.com");
    EXPECT_EQ(AS::inlineCompletion("GitL", history, {}), "GitLab.com");
    EXPECT_EQ(AS::inlineCompletion("www.gi", history, {}), "www.github.com");
    EXPECT_EQ(AS::inlineCompletion("https://git", history, {}), "https://github.com");
    EXPECT_EQ(AS::inlineCompletion("github.com/k", history, {}), "github.com/ketiveeai/zepra");
    EXPECT_EQ(AS::inlineCompletion("local", history, {}), "localhost:8080");
    EXPECT_EQ(AS::inlineCompletion("github.com", history, {}), "");   // nothing to add
    EXPECT_EQ(AS::inlineCompletion("git hub", history, {}), "");      // a search
    EXPECT_EQ(AS::inlineCompletion("nothing", history, {}), "");
    EXPECT_EQ(AS::stripForDisplay("HTTPS://www.Example.com/a"), "Example.com/a");
}
