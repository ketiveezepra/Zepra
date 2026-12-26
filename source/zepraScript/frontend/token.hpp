#pragma once

/**
 * @file token.hpp
 * @brief Token definitions for the ZepraScript lexer
 */

#include "../config.hpp"
#include <memory>
#include <string>
#include <vector>
#include <string_view>

namespace Zepra::Frontend {

/**
 * @brief Token types in JavaScript
 */
enum class TokenType : uint8 {
    // Literals
    Number,
    String,
    Identifier,
    RegExp,
    Template,
    TemplateHead,
    TemplateMiddle,
    TemplateTail,
    PrivateName,    // #name (value includes the '#')
    
    // Keywords
    Var,
    Let,
    Const,
    Function,
    Return,
    If,
    Else,
    For,
    While,
    Do,
    Break,
    Continue,
    Switch,
    Case,
    Default,
    Try,
    Catch,
    Finally,
    Throw,
    New,
    Delete,
    Typeof,
    Instanceof,
    In,
    This,
    Class,
    Extends,
    Super,
    Static,
    Import,
    Export,
    From,
    As,
    Async,
    Await,
    Yield,
    Null,
    Undefined,
    True,
    False,
    Void,
    With,
    Debugger,
    Of,
    Get,
    Set,
    
    // Operators
    Plus,           // +
    Minus,          // -
    Star,           // *
    Slash,          // /
    Percent,        // %
    StarStar,       // **
    PlusPlus,       // ++
    MinusMinus,     // --
    
    // Comparison
    Equal,          // ==
    StrictEqual,    // ===
    NotEqual,       // !=
    StrictNotEqual, // !==
    Less,           // <
    LessEqual,      // <=
    Greater,        // >
    GreaterEqual,   // >=
    
    // Logical
    And,            // &&
    Or,             // ||
    Not,            // !
    Question,       // ?
    QuestionQuestion, // ??
    QuestionDot,    // ?.
    
    // Bitwise
    Ampersand,      // &
    Pipe,           // |
    Caret,          // ^
    Tilde,          // ~
    LeftShift,      // <<
    RightShift,     // >>
    UnsignedRightShift, // >>>
    
    // Assignment
    Assign,         // =
    PlusAssign,     // +=
    MinusAssign,    // -=
    StarAssign,     // *=
    SlashAssign,    // /=
    PercentAssign,  // %=
    StarStarAssign, // **=
    AmpersandAssign,// &=
    PipeAssign,     // |=
    CaretAssign,    // ^=
    LeftShiftAssign,// <<=
    RightShiftAssign,// >>=
    UnsignedRightShiftAssign, // >>>=
    AndAssign,      // &&=
    OrAssign,       // ||=
    QuestionQuestionAssign, // ??=
    
    // Punctuation
    LeftParen,      // (
    RightParen,     // )
    LeftBrace,      // {
    RightBrace,     // }
    LeftBracket,    // [
    RightBracket,   // ]
    Comma,          // ,
    Semicolon,      // ;
    Colon,          // :
    Dot,            // .
    DotDotDot,      // ...
    Arrow,          // =>
    
    // Special
    LineTerminator, // \n
    EndOfFile,
    Error,
    
    // Count
    TokenCount
};

/**
 * @brief Source location information
 */
struct SourceLocation {
    uint32_t line = 1;
    uint32_t column = 1;
    uint32_t offset = 0;
    
    std::string toString() const;
};

/**
 * @brief A token in the source code
 */
struct Token {
    TokenType type = TokenType::Error;
    std::string value;
    SourceLocation start;
    SourceLocation end;
    
    // For numeric literals
    double numericValue = 0.0;
    bool isBigInt = false;   ///< a Number token with the n suffix: `value` is its digits ("0x1f", "12")
    
    // For string literals
    bool hasEscapes = false;

    // A legacy octal literal (`010`), a non-octal decimal one (`08`), or a
    // string holding an octal or \8 / \9 escape: Annex B allows all three,
    // strict code allows none, so the parser has to be told
    bool legacyOctal = false;

    // Of a template literal. Apart from the token, which every other kind of
    // token would carry it through each step of the parser for
    struct Template {
        // The cooked text of each string part and, between two of them, the
        // source of the substitution there
        std::vector<std::string> parts;
        // The raw text of the string parts alone (String.raw, tagged templates)
        std::vector<std::string> raw;
        // A string part holds an escape only a tagged template may (`\xg`, `\1`)
        bool invalidEscape = false;
    };
    std::shared_ptr<const Template> templateText;
    
    bool isKeyword() const;
    bool isOperator() const;
    bool isPunctuation() const;
    bool isLiteral() const;
    bool isAssignment() const;
    
    std::string toString() const;
    static const char* typeName(TokenType type);
};

/**
 * @brief Check if a string is a JavaScript keyword
 */
bool isKeyword(std::string_view str);

/**
 * @brief Get the TokenType for a keyword string
 */
TokenType keywordType(std::string_view str);

} // namespace Zepra::Frontend
