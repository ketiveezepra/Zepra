#pragma once

/**
 * @file lexer.hpp
 * @brief JavaScript tokenizer
 */

#include "token.hpp"
#include "source_code.hpp"
#include <memory>
#include <vector>
#include <string>

namespace Zepra::Frontend {

/**
 * @brief JavaScript lexer/tokenizer
 * 
 * Converts JavaScript source code into a stream of tokens.
 */
class Lexer {
public:
    /**
     * @brief Create a lexer for the given source
     */
    explicit Lexer(const SourceCode* source, bool htmlComments = true);
    
    /**
     * @brief Get the next token
     */
    Token nextToken();
    
    /**
     * @brief Peek at the next token without consuming it
     */
    const Token& peek();
    
    /**
     * @brief Check if at end of file
     */
    bool isEof() const { return offset_ >= srcLen_; }
    
    /**
     * @brief Get current position
     */
    const SourceLocation& currentLocation() const { return location_; }
    
    /**
     * @brief Get current offset (for debug progress tracking)
     */
    size_t offset() const { return offset_; }
    
    /**
     * @brief Get all errors encountered
     */
    const std::vector<std::string>& errors() const { return errors_; }
    
    /**
     * @brief Check if any errors occurred
     */
    bool hasErrors() const { return !errors_.empty(); }
    
    /**
     * @brief Get current lexer state for backtracking
     */
    struct LexerState {
        size_t offset;
        SourceLocation location;
        Token peekedToken;
        bool hasPeeked;
        bool canFollowDivision;
        bool afterDot = false;
        uint32_t lastTokenLine = 0;
    };
    
    /// Starts again at `at` (a token's start or end, with its line and
    /// column): a lazy compile reads one function of a script it parsed
    /// before, and jumps over the functions inside it that it knows.
    /// `afterOperand`: the token before `at` ends an operand (a `/` divides)
    void resetTo(const SourceLocation& at, bool afterOperand = false) {
        offset_ = at.offset < srcLen_ ? at.offset : srcLen_;
        location_ = at;
        location_.offset = static_cast<uint32_t>(offset_);
        tokenStart_ = location_;
        hasPeeked_ = false;
        canFollowDivision_ = afterOperand;
        afterDot_ = false;
        lastTokenLine_ = afterOperand ? at.line : 0;
        legacyOctalEscape_ = false;
    }

    LexerState checkpoint() const {
        return {offset_, location_, peekedToken_, hasPeeked_, canFollowDivision_, afterDot_, lastTokenLine_};
    }
    
    /**
     * @brief Restore lexer to a previous state
     */
    /**
     * @brief Re-reads a `/` or `/=` token as a regex literal: the parser found
     * it where an operand starts, which the previous token alone cannot tell
     * (`if (x) /re/.test(s)`, `}/re/.test(s)` after a block)
     */
    Token rescanAsRegExp(const Token& slash) {
        offset_ = slash.start.offset + 1;
        location_ = slash.start;
        location_.offset = static_cast<uint32_t>(offset_);
        location_.column += 1;
        hasPeeked_ = false;
        tokenStart_ = slash.start;
        Token token = scanRegExp();
        canFollowDivision_ = true;
        afterDot_ = false;
        return token;
    }

    void restore(const LexerState& state) {
        offset_ = state.offset;
        location_ = state.location;
        peekedToken_ = state.peekedToken;
        hasPeeked_ = state.hasPeeked;
        canFollowDivision_ = state.canFollowDivision;
        afterDot_ = state.afterDot;
        lastTokenLine_ = state.lastTokenLine;
    }
    
private:
    // Character reading
    char current() const;
    char peek(size_t ahead) const;
    char advance();
    bool match(char expected);
    void skipWhitespace();
    void skipLineComment();
    bool skipBlockComment();     // false when nothing ends it
    size_t unicodeSpaceLength(size_t at) const;
    size_t lineTerminatorLength(size_t at) const;
    bool atLineStart() const;
    
    // Token scanning
    Token scanNumber();
    template <typename DigitFn> void scanDigits(DigitFn isDigitFn);
    Token scanString(char quote);
    // Set by scanEscape when it reads an escape only sloppy code may hold;
    // read and cleared by the scanner of the literal holding it
    bool legacyOctalEscape_ = false;
    Token scanIdentifierOrKeyword();
    Token scanRegExp();
    Token scanTemplate();
    Token scanOperator();
    // After a backslash: consumes one escape sequence and appends its value;
    // false when it is not one (`\\xg`, `\\u{110000}`)
    bool scanEscape(std::string& out);
    // After `${`: moves to the `}` that ends the substitution (skipping
    // strings, nested templates and comments); false at end of input
    bool skipTemplateSubstitution();
    void skipNestedTemplate();
    
    // Utilities
    Token makeToken(TokenType type);
    Token makeToken(TokenType type, std::string value);
    Token errorToken(const std::string& message);
    void addError(const std::string& message);
    
    bool isDigit(char c) const;
    bool isHexDigit(char c) const;
    bool isAlpha(char c) const;
    bool isAlphaNumeric(char c) const;
    bool isIdentifierStart(char c) const;
    bool isIdentifierPart(char c) const;
    bool nameFollows() const;
    void updateDivisionContext(TokenType type);
    
    const SourceCode* source_;
    const char* src_;          // Cached raw pointer into source content
    size_t srcLen_;            // Cached source length
    size_t offset_ = 0;
    SourceLocation location_;
    SourceLocation tokenStart_;
    
    Token peekedToken_;
    bool hasPeeked_ = false;
    
    std::vector<std::string> errors_;
    
    // Context for regex vs division disambiguation
    bool canFollowDivision_ = false;
    bool htmlComments_;       // Annex B's `<!--` and `-->`, which a module has not
    bool afterDot_ = false;   // the last token was `.` or `?.`: a word now is a property's name
    uint32_t lastTokenLine_ = 0;  // line the previous token ended on (0: none yet)
};

} // namespace Zepra::Frontend
