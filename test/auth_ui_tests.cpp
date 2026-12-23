// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file auth_ui_tests.cpp
 * @brief The text field of the sign-in dialogs: editing keys act at the
 *        cursor and on whole UTF-8 characters; selection, copy and paste.
 */

#include <gtest/gtest.h>

#include "settings/auth_ui.h"

#include <string>

using NXRender::EventType;
using NXRender::KeyCode;

namespace {

class SignInTextInput : public ::testing::Test {
protected:
    ZepraUI::TextInput input{0, 0, 200, 40};
    int changes = 0;
    std::string clip;
    ZepraUI::TextInput::ClipboardAccess systemClipboard;

    void SetUp() override {
        systemClipboard = ZepraUI::TextInput::clipboard();
        ZepraUI::TextInput::clipboard() = {[this] { return clip; },
                                           [this](const std::string& text) { clip = text; }};
        input.setOnTextChange([this](const std::string&) { ++changes; });
        NXRender::Event click;
        click.type = EventType::MouseDown;
        click.mouse.x = 10;
        click.mouse.y = 10;
        ASSERT_TRUE(input.handleEvent(click));
    }

    void TearDown() override { ZepraUI::TextInput::clipboard() = systemClipboard; }

    void type(const std::string& text) {
        NXRender::Event e;
        e.type = EventType::TextInput;
        e.textInput = text;
        EXPECT_TRUE(input.handleEvent(e));
    }

    void press(KeyCode code, int times = 1) {
        NXRender::Event e;
        e.type = EventType::KeyDown;
        e.key = NXRender::KeyEventData{};
        e.key.key = code;
        for (int i = 0; i < times; ++i) EXPECT_TRUE(input.handleEvent(e));
    }

    void ctrl(KeyCode code) { chord(code, true, false); }
    void shift(KeyCode code) { chord(code, false, true); }

    void chord(KeyCode code, bool ctrlHeld, bool shiftHeld) {
        NXRender::Event e;
        e.type = EventType::KeyDown;
        e.key = NXRender::KeyEventData{};
        e.key.key = code;
        e.key.modifiers.ctrl = ctrlHeld;
        e.key.modifiers.shift = shiftHeld;
        EXPECT_TRUE(input.handleEvent(e));
    }
};

} // namespace

TEST_F(SignInTextInput, BackspaceRemovesOneWholeCharacter) {
    type("a\u00E9\u20B9\U0001F600");   // one, two, three and four bytes
    press(KeyCode::Backspace);
    EXPECT_EQ(input.getText(), "a\u00E9\u20B9");
    press(KeyCode::Backspace);
    EXPECT_EQ(input.getText(), "a\u00E9");
    press(KeyCode::Backspace);
    EXPECT_EQ(input.getText(), "a");
    press(KeyCode::Backspace);
    EXPECT_EQ(input.getText(), "");
}

TEST_F(SignInTextInput, ArrowsMoveByWholeCharacters) {
    type("a\u00E9\U0001F600");
    press(KeyCode::Left);
    type("1");
    EXPECT_EQ(input.getText(), "a\u00E91\U0001F600");
    press(KeyCode::Left, 2);
    type("2");
    EXPECT_EQ(input.getText(), "a2\u00E91\U0001F600");
    press(KeyCode::Right);
    type("3");
    EXPECT_EQ(input.getText(), "a2\u00E931\U0001F600");
}

TEST_F(SignInTextInput, BackspaceDeletesBeforeTheCursor) {
    type("a\u00E9b");
    press(KeyCode::Left);
    press(KeyCode::Backspace);
    EXPECT_EQ(input.getText(), "ab");
    type("c");
    EXPECT_EQ(input.getText(), "acb");
}

TEST_F(SignInTextInput, CursorStopsAtBothEnds) {
    type("\u00E9b");
    press(KeyCode::Left, 5);
    changes = 0;
    press(KeyCode::Backspace);
    EXPECT_EQ(input.getText(), "\u00E9b");
    EXPECT_EQ(changes, 0);
    type("x");
    press(KeyCode::Right, 9);
    type("y");
    EXPECT_EQ(input.getText(), "x\u00E9by");
}

TEST_F(SignInTextInput, SetTextPutsTheCursorAtTheEnd) {
    type("long text");
    input.setText("\u00E9");
    type("z");
    EXPECT_EQ(input.getText(), "\u00E9z");
}

TEST_F(SignInTextInput, TypedTextThatComesWithTheKeyPress) {
    // How X11 delivers typing, and Windows and macOS for ASCII
    NXRender::Event e;
    e.type = EventType::KeyDown;
    e.key = NXRender::KeyEventData{};
    e.key.key = KeyCode::A;
    e.textInput = "a";
    EXPECT_TRUE(input.handleEvent(e));
    // AltGr+Q on a German keyboard, sent as Ctrl+Alt
    e.key.key = KeyCode::Q;
    e.key.modifiers.ctrl = e.key.modifiers.alt = true;
    e.textInput = "@";
    EXPECT_TRUE(input.handleEvent(e));
    EXPECT_EQ(input.getText(), "a@");
    EXPECT_EQ(changes, 2);
}

TEST_F(SignInTextInput, DeleteHomeAndEnd) {
    type("a\u00E9b");
    press(KeyCode::Delete);              // nothing after the cursor
    EXPECT_EQ(input.getText(), "a\u00E9b");
    press(KeyCode::Home);
    press(KeyCode::Right);
    press(KeyCode::Delete);
    EXPECT_EQ(input.getText(), "ab");
    press(KeyCode::End);
    type("z");
    press(KeyCode::Home);
    type("x");
    EXPECT_EQ(input.getText(), "xabz");
}

TEST_F(SignInTextInput, CopyCutAndPasteTheSelection) {
    type("one two");
    chord(KeyCode::Left, true, true);    // selects "two"
    ctrl(KeyCode::C);
    EXPECT_EQ(clip, "two");
    EXPECT_EQ(input.getText(), "one two");
    ctrl(KeyCode::X);
    EXPECT_EQ(input.getText(), "one ");
    ctrl(KeyCode::V);
    ctrl(KeyCode::V);
    EXPECT_EQ(input.getText(), "one twotwo");
    ctrl(KeyCode::A);
    ctrl(KeyCode::V);
    EXPECT_EQ(input.getText(), "two");
}

TEST_F(SignInTextInput, CopyWithNothingSelectedKeepsTheClipboard) {
    clip = "kept";
    type("abc");
    changes = 0;
    ctrl(KeyCode::C);
    ctrl(KeyCode::X);
    EXPECT_EQ(clip, "kept");
    EXPECT_EQ(input.getText(), "abc");
    EXPECT_EQ(changes, 0);
}

TEST_F(SignInTextInput, PasteDropsLineBreaks) {
    clip = "secret\r\n";
    ctrl(KeyCode::V);
    EXPECT_EQ(input.getText(), "secret");
    changes = 0;
    clip = "\n";
    ctrl(KeyCode::V);
    EXPECT_EQ(input.getText(), "secret");
    EXPECT_EQ(changes, 0);
}

TEST_F(SignInTextInput, PasswordCanBePastedButNotCopiedOrCut) {
    input.setPasswordMode(true);
    clip = "my secret";
    ctrl(KeyCode::V);
    EXPECT_EQ(input.getText(), "my secret");
    clip = "other";
    ctrl(KeyCode::A);
    ctrl(KeyCode::C);
    ctrl(KeyCode::X);
    shift(KeyCode::Delete);
    EXPECT_EQ(clip, "other");
    EXPECT_EQ(input.getText(), "my secret");
    press(KeyCode::Backspace);           // the selection is still there
    EXPECT_EQ(input.getText(), "");
}

TEST_F(SignInTextInput, PasswordDoesNotRevealItsWords) {
    input.setPasswordMode(true);
    type("my secret");
    ctrl(KeyCode::Left);
    type("1");
    EXPECT_EQ(input.getText(), "1my secret");
    ctrl(KeyCode::Right);
    ctrl(KeyCode::Backspace);
    EXPECT_EQ(input.getText(), "");
}

TEST_F(SignInTextInput, TabAndEscapeAreLeftToTheDialog) {
    NXRender::Event e;
    e.type = EventType::KeyDown;
    e.key = NXRender::KeyEventData{};
    e.key.key = KeyCode::Tab;
    EXPECT_FALSE(input.handleEvent(e));
    e.key.key = KeyCode::Escape;
    EXPECT_FALSE(input.handleEvent(e));
}
