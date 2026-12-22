// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file auth_ui_tests.cpp
 * @brief The text field of the sign-in dialogs: typing, Backspace and the
 *        arrow keys act at the cursor and on whole UTF-8 characters.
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

    void SetUp() override {
        input.setOnTextChange([this](const std::string&) { ++changes; });
        NXRender::Event click;
        click.type = EventType::MouseDown;
        click.mouse.x = 10;
        click.mouse.y = 10;
        ASSERT_TRUE(input.handleEvent(click));
    }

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
