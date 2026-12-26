// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// The shortcut table: exact modifiers, Shift variants, reserved and repeat
// rules, Cmd as the primary key on macOS, and the Help panel's key names.
#include <gtest/gtest.h>

#include "shortcuts.hpp"

using namespace ZepraBrowser::Shortcuts;
using NXRender::KeyCode;

namespace {

NXRender::Modifiers mods(bool ctrl, bool shift = false, bool alt = false, bool meta = false) {
    NXRender::Modifiers m;
    m.ctrl = ctrl;
    m.shift = shift;
    m.alt = alt;
    m.meta = meta;
    return m;
}

Shortcut make(std::string id, std::vector<Chord> chords, int* counter, bool reserved = false, bool repeat = true,
              Platforms platforms = Platforms::All) {
    Shortcut s;
    s.id = std::move(id);
    s.chords = std::move(chords);
    s.run = [counter]() { ++*counter; return true; };
    s.label = s.id;
    s.reserved = reserved;
    s.allowRepeat = repeat;
    s.platforms = platforms;
    return s;
}

}  // namespace

TEST(Shortcuts, ExactModifiersKeepShiftVariantsApart) {
    Table t(System::Linux);
    int newTab = 0, reopen = 0;
    t.add(make("new", {{KeyCode::T, Primary}}, &newTab, true));
    t.add(make("reopen", {{KeyCode::T, (uint8_t)(Primary | Shift)}}, &reopen, true));

    EXPECT_TRUE(t.dispatch(KeyCode::T, mods(true, true), false, Phase::PrePage));
    EXPECT_EQ(newTab, 0);
    EXPECT_EQ(reopen, 1);
    EXPECT_TRUE(t.dispatch(KeyCode::T, mods(true), false, Phase::PrePage));
    EXPECT_EQ(newTab, 1);
    // Extra modifiers match nothing
    EXPECT_FALSE(t.dispatch(KeyCode::T, mods(true, false, true), false, Phase::PrePage));
    EXPECT_FALSE(t.dispatch(KeyCode::T, mods(false), false, Phase::PrePage));
    EXPECT_FALSE(t.dispatch(KeyCode::T, mods(true, false, false, true), false, Phase::PrePage));
    EXPECT_EQ(newTab + reopen, 2);
}

TEST(Shortcuts, ShiftRegisteredFirstDoesNotTakeThePlainChord) {
    Table t(System::Linux);
    int shifted = 0, plain = 0;
    t.add(make("hard", {{KeyCode::R, (uint8_t)(Primary | Shift)}}, &shifted));
    t.add(make("soft", {{KeyCode::R, Primary}, {KeyCode::F5, NoMod}}, &plain));
    EXPECT_TRUE(t.dispatch(KeyCode::R, mods(true), false, Phase::PostPage));
    EXPECT_TRUE(t.dispatch(KeyCode::F5, mods(false), false, Phase::PostPage));
    EXPECT_FALSE(t.dispatch(KeyCode::F5, mods(false, false, true), false, Phase::PostPage));
    EXPECT_EQ(plain, 2);
    EXPECT_EQ(shifted, 0);
}

TEST(Shortcuts, ReservedRunBeforeThePageOthersAfter) {
    Table t(System::Linux);
    int reserved = 0, normal = 0;
    t.add(make("close", {{KeyCode::W, Primary}}, &reserved, true));
    t.add(make("find", {{KeyCode::F, Primary}}, &normal, false));

    EXPECT_FALSE(t.dispatch(KeyCode::W, mods(true), false, Phase::PostPage));
    EXPECT_TRUE(t.dispatch(KeyCode::W, mods(true), false, Phase::PrePage));
    EXPECT_FALSE(t.dispatch(KeyCode::F, mods(true), false, Phase::PrePage));
    EXPECT_TRUE(t.dispatch(KeyCode::F, mods(true), false, Phase::PostPage));
    EXPECT_EQ(reserved, 1);
    EXPECT_EQ(normal, 1);
}

TEST(Shortcuts, RepeatIsSwallowedForShortcutsThatDoNotRepeat) {
    Table t(System::Linux);
    int tabs = 0, zoom = 0;
    t.add(make("new", {{KeyCode::T, Primary}}, &tabs, true, false));
    t.add(make("zoom", {{KeyCode::Equals, Primary}}, &zoom, false, true));

    EXPECT_TRUE(t.dispatch(KeyCode::T, mods(true), false, Phase::PrePage));
    EXPECT_TRUE(t.dispatch(KeyCode::T, mods(true), true, Phase::PrePage));   // used, not run
    EXPECT_TRUE(t.dispatch(KeyCode::T, mods(true), true, Phase::PrePage));
    EXPECT_EQ(tabs, 1);
    EXPECT_TRUE(t.dispatch(KeyCode::Equals, mods(true), true, Phase::PostPage));
    EXPECT_TRUE(t.dispatch(KeyCode::Equals, mods(true), true, Phase::PostPage));
    EXPECT_EQ(zoom, 2);
}

TEST(Shortcuts, ARunThatDoesNotApplyLetsTheKeyGoOn) {
    Table t(System::Linux);
    bool loading = false;
    int closed = 0;
    Shortcut stop;
    stop.id = "stop";
    stop.chords = {{KeyCode::Escape, NoMod}};
    stop.run = [&loading]() { return loading; };
    t.add(stop);
    t.add(make("close", {{KeyCode::Escape, NoMod}}, &closed));
    EXPECT_TRUE(t.dispatch(KeyCode::Escape, mods(false), false, Phase::PostPage));
    EXPECT_EQ(closed, 1);   // the first did not apply, the second ran
    loading = true;
    EXPECT_TRUE(t.dispatch(KeyCode::Escape, mods(false), false, Phase::PostPage));
    EXPECT_EQ(closed, 1);
}

TEST(Shortcuts, PrimaryIsCommandOnMac) {
    Table mac(System::Mac), pc(System::Windows);
    int onMac = 0, onPc = 0;
    mac.add(make("new", {{KeyCode::T, Primary}}, &onMac, true));
    pc.add(make("new", {{KeyCode::T, Primary}}, &onPc, true));

    EXPECT_TRUE(mac.dispatch(KeyCode::T, mods(false, false, false, true), false, Phase::PrePage));
    EXPECT_FALSE(mac.dispatch(KeyCode::T, mods(true), false, Phase::PrePage));   // Control+T is not Cmd+T
    EXPECT_TRUE(pc.dispatch(KeyCode::T, mods(true), false, Phase::PrePage));
    EXPECT_FALSE(pc.dispatch(KeyCode::T, mods(false, false, false, true), false, Phase::PrePage));
    EXPECT_EQ(onMac, 1);
    EXPECT_EQ(onPc, 1);

    // Ctrl names the Control key on every platform (Ctrl+Tab on macOS too)
    int next = 0;
    mac.add(make("next", {{KeyCode::Tab, Ctrl}}, &next, true));
    EXPECT_TRUE(mac.dispatch(KeyCode::Tab, mods(true), false, Phase::PrePage));
    EXPECT_FALSE(mac.dispatch(KeyCode::Tab, mods(false, false, false, true), false, Phase::PrePage));
    EXPECT_EQ(next, 1);
}

TEST(Shortcuts, PlatformOnlyEntries) {
    Table mac(System::Mac), other(System::Linux);
    int back = 0;
    auto add = [&](Table& t) {
        t.add(make("back", {{KeyCode::Left, Alt}}, &back, false, true, Platforms::NotMac));
        t.add(make("back", {{KeyCode::LeftBracket, Primary}}, &back, false, true, Platforms::MacOnly));
    };
    add(mac);
    add(other);
    EXPECT_FALSE(mac.dispatch(KeyCode::Left, mods(false, false, true), false, Phase::PostPage));   // Option+Left: a word
    EXPECT_TRUE(mac.dispatch(KeyCode::LeftBracket, mods(false, false, false, true), false, Phase::PostPage));
    EXPECT_TRUE(other.dispatch(KeyCode::Left, mods(false, false, true), false, Phase::PostPage));
    EXPECT_FALSE(other.dispatch(KeyCode::LeftBracket, mods(true), false, Phase::PostPage));
    EXPECT_EQ(back, 2);
    ASSERT_NE(other.find(KeyCode::Left, mods(false, false, true)), nullptr);
    EXPECT_EQ(other.find(KeyCode::Left, mods(false, false, true))->id, "back");
    EXPECT_EQ(mac.find(KeyCode::Left, mods(false, false, true)), nullptr);
}

TEST(Shortcuts, ChordText) {
    Table mac(System::Mac), other(System::Linux);
    EXPECT_EQ(other.chordText({KeyCode::T, (uint8_t)(Primary | Shift)}), "Ctrl+Shift+T");
    EXPECT_EQ(other.chordText({KeyCode::PageDown, Ctrl}), "Ctrl+PgDn");
    EXPECT_EQ(other.chordText({KeyCode::Left, Alt}), "Alt+Left");
    EXPECT_EQ(other.chordText({KeyCode::F5, NoMod}), "F5");
    EXPECT_EQ(other.chordText({KeyCode::Num9, Primary}), "Ctrl+9");
    EXPECT_EQ(other.chordText({KeyCode::Equals, Primary}), "Ctrl+=");
    // Apple's order: Control, Option, Shift, Command
    EXPECT_EQ(mac.chordText({KeyCode::T, (uint8_t)(Primary | Shift)}), "\xE2\x87\xA7\xE2\x8C\x98T");
    EXPECT_EQ(mac.chordText({KeyCode::I, (uint8_t)(Primary | Alt)}), "\xE2\x8C\xA5\xE2\x8C\x98I");
    EXPECT_EQ(mac.chordText({KeyCode::F, (uint8_t)(Primary | Ctrl)}), "\xE2\x8C\x83\xE2\x8C\x98" "F");

    Shortcut s;
    s.chords = {{KeyCode::R, Primary}, {KeyCode::F5, NoMod}, {KeyCode::F5, Ctrl}};
    EXPECT_EQ(other.keysText(s), "Ctrl+R, F5");
    EXPECT_EQ(other.keysText(s, 3), "Ctrl+R, F5, Ctrl+F5");
}

TEST(Shortcuts, NeolyxOSKeepsCtrlAndNamesItsOwnKey) {
    Table neolyx(System::Neolyx);
    int tabs = 0, back = 0;
    neolyx.add(make("tab.close", {{KeyCode::W, Primary}}, &tabs, true));
    neolyx.add(make("page.back", {{KeyCode::Left, Alt}}, &back, false, true, Platforms::NotMac));
    neolyx.add(make("page.back", {{KeyCode::LeftBracket, Primary}}, &back, false, true, Platforms::MacOnly));

    // NX+W closes the window: the desktop's, never the browser's
    EXPECT_FALSE(neolyx.dispatch(KeyCode::W, mods(false, false, false, true), false, Phase::PrePage));
    EXPECT_TRUE(neolyx.dispatch(KeyCode::W, mods(true), false, Phase::PrePage));
    EXPECT_EQ(tabs, 1);
    EXPECT_EQ(neolyx.keysFor("tab.close"), "Ctrl+W");
    EXPECT_EQ(neolyx.keysFor("page.back"), "Alt+Left");
    EXPECT_EQ(neolyx.keysFor("nothing"), "");

    // The same key has each system's own name
    EXPECT_EQ(neolyx.chordText({KeyCode::Space, Meta}), "NX+Space");
    EXPECT_EQ(Table(System::Windows).chordText({KeyCode::Space, Meta}), "Win+Space");
    EXPECT_EQ(Table(System::Linux).chordText({KeyCode::Space, Meta}), "Super+Space");
    EXPECT_EQ(Table(System::Mac).chordText({KeyCode::Space, Meta}), "\xE2\x8C\x98Space");
    EXPECT_EQ(systemFor(true), System::Neolyx);
    EXPECT_EQ(systemFor(false), kSystem);
}

TEST(Shortcuts, UnknownAndModifierKeysNeverMatch) {
    Table t(System::Linux);
    int n = 0;
    t.add(make("x", {{KeyCode::Unknown, NoMod}}, &n));
    EXPECT_FALSE(t.dispatch(KeyCode::Unknown, mods(false), false, Phase::PostPage));
    EXPECT_FALSE(t.dispatch(KeyCode::Ctrl, mods(true), false, Phase::PostPage));
    EXPECT_EQ(n, 0);
}
