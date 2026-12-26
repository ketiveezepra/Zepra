// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// Lexer unit tests
#include <gtest/gtest.h>
#include "frontend/lexer.hpp"
#include "frontend/source_code.hpp"

using namespace Zepra::Frontend;

TEST(LexerTests, EmptySource) {
    auto source = SourceCode::fromString("");
    Lexer lexer(source.get());
    Token tok = lexer.nextToken();
    EXPECT_EQ(tok.type, TokenType::EndOfFile);
}

TEST(LexerTests, Numbers) {
    auto source = SourceCode::fromString("42 3.14 0xFF 0b1010");
    Lexer lexer(source.get());
    
    Token tok = lexer.nextToken();
    EXPECT_EQ(tok.type, TokenType::Number);
    EXPECT_EQ(tok.numericValue, 42.0);
    
    tok = lexer.nextToken();
    EXPECT_EQ(tok.type, TokenType::Number);
    EXPECT_NEAR(tok.numericValue, 3.14, 0.001);
    
    tok = lexer.nextToken();
    EXPECT_EQ(tok.type, TokenType::Number);
    EXPECT_EQ(tok.numericValue, 255.0);
    
    tok = lexer.nextToken();
    EXPECT_EQ(tok.type, TokenType::Number);
    EXPECT_EQ(tok.numericValue, 10.0);
}

TEST(LexerTests, Strings) {
    auto source = SourceCode::fromString("\"hello\" 'world'");
    Lexer lexer(source.get());
    
    Token tok = lexer.nextToken();
    EXPECT_EQ(tok.type, TokenType::String);
    EXPECT_EQ(tok.value, "hello");
    
    tok = lexer.nextToken();
    EXPECT_EQ(tok.type, TokenType::String);
    EXPECT_EQ(tok.value, "world");
}

TEST(LexerTests, Keywords) {
    auto source = SourceCode::fromString("var let const function return if else");
    Lexer lexer(source.get());
    
    EXPECT_EQ(lexer.nextToken().type, TokenType::Var);
    EXPECT_EQ(lexer.nextToken().type, TokenType::Let);
    EXPECT_EQ(lexer.nextToken().type, TokenType::Const);
    EXPECT_EQ(lexer.nextToken().type, TokenType::Function);
    EXPECT_EQ(lexer.nextToken().type, TokenType::Return);
    EXPECT_EQ(lexer.nextToken().type, TokenType::If);
    EXPECT_EQ(lexer.nextToken().type, TokenType::Else);
}

TEST(LexerTests, Operators) {
    // '/' only means division after an operand, so it follows a number here.
    auto source = SourceCode::fromString("+ - * 1 / 2 === !== && ||");
    Lexer lexer(source.get());

    EXPECT_EQ(lexer.nextToken().type, TokenType::Plus);
    EXPECT_EQ(lexer.nextToken().type, TokenType::Minus);
    EXPECT_EQ(lexer.nextToken().type, TokenType::Star);
    EXPECT_EQ(lexer.nextToken().type, TokenType::Number);
    EXPECT_EQ(lexer.nextToken().type, TokenType::Slash);
    EXPECT_EQ(lexer.nextToken().type, TokenType::Number);
    EXPECT_EQ(lexer.nextToken().type, TokenType::StrictEqual);
    EXPECT_EQ(lexer.nextToken().type, TokenType::StrictNotEqual);
    EXPECT_EQ(lexer.nextToken().type, TokenType::And);
    EXPECT_EQ(lexer.nextToken().type, TokenType::Or);
}

TEST(LexerTests, SlashAfterOperatorIsRegExp) {
    auto source = SourceCode::fromString("* /ab+/g");
    Lexer lexer(source.get());

    EXPECT_EQ(lexer.nextToken().type, TokenType::Star);
    EXPECT_EQ(lexer.nextToken().type, TokenType::RegExp);
}

TEST(LexerTests, ByteOrderMarkBeforeTheFirstToken) {
    auto source = SourceCode::fromString("\xEF\xBB\xBFvar x");
    Lexer lexer(source.get());
    Token tok = lexer.nextToken();
    EXPECT_EQ(tok.type, TokenType::Var);
    EXPECT_EQ(tok.start.line, 1u);
}

TEST(LexerTests, TemplateCookedAndRawParts) {
    auto source = SourceCode::fromString("`a\\n${ \"}\" + `x${1}` }b\\x41`");
    Lexer lexer(source.get());
    Token tok = lexer.nextToken();
    ASSERT_EQ(tok.type, TokenType::Template);
    // The substitution's source stands between the two string parts, whole
    ASSERT_EQ(tok.templateText->parts.size(), 3u);
    EXPECT_EQ(tok.templateText->parts[0], "a\n");
    EXPECT_EQ(tok.templateText->parts[1], " \"}\" + `x${1}` ");
    EXPECT_EQ(tok.templateText->parts[2], "bA");
    ASSERT_EQ(tok.templateText->raw.size(), 2u);
    EXPECT_EQ(tok.templateText->raw[0], "a\\n");
    EXPECT_EQ(tok.templateText->raw[1], "b\\x41");
    EXPECT_EQ(lexer.nextToken().type, TokenType::EndOfFile);
}

TEST(LexerTests, LineContinuationInStringsAndTemplates) {
    auto source = SourceCode::fromString("'a\\\nb' `c\\\r\nd`");
    Lexer lexer(source.get());
    Token tok = lexer.nextToken();
    ASSERT_EQ(tok.type, TokenType::String);
    EXPECT_EQ(tok.value, "ab");
    tok = lexer.nextToken();
    ASSERT_EQ(tok.type, TokenType::Template);
    EXPECT_EQ(tok.value, "cd");
}

TEST(LexerTests, AUnicodeEscapeMustSpellAnIdentifierCharacter) {
    // A \uXXXX escape stands for a character of a name, so a punctuator or a
    // space cannot be written as one: {} is not {}
    auto source = SourceCode::fromString("\\u007B\\u007D");
    Lexer lexer(source.get());
    Token tok = lexer.nextToken();
    EXPECT_EQ(tok.type, TokenType::Error);
    EXPECT_NE(tok.value.find("Unicode escape"), std::string::npos);

    auto space = SourceCode::fromString("\\u0020");
    Lexer spaceLexer(space.get());
    EXPECT_EQ(spaceLexer.nextToken().type, TokenType::Error);

    // A digit cannot start a name, but may follow one
    auto leadingDigit = SourceCode::fromString("\\u0030a");
    Lexer digitLexer(leadingDigit.get());
    EXPECT_EQ(digitLexer.nextToken().type, TokenType::Error);
}

TEST(LexerTests, EscapedIdentifiersStillRead) {
    auto source = SourceCode::fromString("\\u0061bc a\\u0030 \\u{61}\\u{62}");
    Lexer lexer(source.get());

    Token tok = lexer.nextToken();
    ASSERT_EQ(tok.type, TokenType::Identifier);
    EXPECT_EQ(tok.value, "abc");

    tok = lexer.nextToken();
    ASSERT_EQ(tok.type, TokenType::Identifier);
    EXPECT_EQ(tok.value, "a0");

    tok = lexer.nextToken();
    ASSERT_EQ(tok.type, TokenType::Identifier);
    EXPECT_EQ(tok.value, "ab");
}

TEST(LexerTests, LegacyOctalEscapes) {
    // Annex B: one to three octal digits, \4 to \7 taking two at most, and
    // \0 alone still NUL
    auto source = SourceCode::fromString("'\\101' '\\0' '\\400' '\\8' '\\012'");
    Lexer lexer(source.get());

    Token tok = lexer.nextToken();
    ASSERT_EQ(tok.type, TokenType::String);
    EXPECT_EQ(tok.value, "A");

    tok = lexer.nextToken();
    ASSERT_EQ(tok.type, TokenType::String);
    EXPECT_EQ(tok.value, std::string(1, '\0'));

    tok = lexer.nextToken();
    ASSERT_EQ(tok.type, TokenType::String);
    EXPECT_EQ(tok.value, " 0");  // \40 is a space, then a plain 0

    tok = lexer.nextToken();
    ASSERT_EQ(tok.type, TokenType::String);
    EXPECT_EQ(tok.value, "8");   // \8 stands for itself

    tok = lexer.nextToken();
    ASSERT_EQ(tok.type, TokenType::String);
    EXPECT_EQ(tok.value, "\n");  // \012
}

TEST(LexerTests, ALineCommentEndsAtEveryLineTerminator) {
    // CR, CRLF and the Unicode separators U+2028 and U+2029 all end a line
    // comment, not only LF
    const char* sources[] = {
        "// comment\ra",
        "// comment\r\na",
        "// comment\xE2\x80\xA8" "a",
        "// comment\xE2\x80\xA9" "a",
        "// comment\na",
    };
    for (const char* text : sources) {
        auto source = SourceCode::fromString(text);
        Lexer lexer(source.get());
        Token tok = lexer.nextToken();
        ASSERT_EQ(tok.type, TokenType::Identifier) << text;
        EXPECT_EQ(tok.value, "a") << text;
    }
}

TEST(LexerTests, LineCountingFollowsEveryTerminator) {
    auto source = SourceCode::fromString("a\rb\r\nc\xE2\x80\xA8" "d\ne");
    Lexer lexer(source.get());
    for (int expectedLine = 1; expectedLine <= 5; expectedLine++) {
        Token tok = lexer.nextToken();
        ASSERT_EQ(tok.type, TokenType::Identifier);
        EXPECT_EQ(tok.start.line, expectedLine) << tok.value;
    }
}
