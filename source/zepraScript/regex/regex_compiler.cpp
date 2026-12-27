// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file regex_compiler.cpp
 * @brief Regular expression pattern to program compiler
 *
 * Two passes: a recursive descent parser builds a tree of the pattern
 * (ECMA-262 22.2.1, with Annex B's extensions unless the u or v flag is
 * given), then the tree is written out as instructions. The body of a
 * lookbehind is written right to left, as the standard's backward matching
 * direction asks.
 */

#include "regex/regex_compiler.h"
#include "regex/regex_unicode.h"
#include "runtime/objects/string_utf16.hpp"
#include "utils/native_stack.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

namespace Zepra::Regex {

namespace {

constexpr int kMaxDepth = 400;
constexpr uint32_t kMaxGroups = 32000;

struct CompileError {
    const char* message;
};

// What a class or a set escape matches: characters, and with the v flag
// strings of other than one character
struct ClassSet {
    std::vector<CharRange> ranges;
    std::vector<std::u32string> strings;
};

struct Node {
    enum Kind : uint8_t {
        Empty, Char, Any, Set, Sequence, Alternatives, Group, Quantifier, BackReference,
        LineStart, LineEnd, WordBoundary, NotWordBoundary, Look
    };
    explicit Node(Kind k) : kind(k) {}

    Kind kind;
    bool ignoreCase = false;
    bool multiline = false;
    bool dotAll = false;
    bool greedy = true;
    bool negative = false;
    bool behind = false;
    char32_t ch = 0;
    uint32_t index = 0;        // Group: its number; Set: class; BackReference: reference
    uint32_t min = 0;
    uint32_t max = 0;
    uint32_t firstGroup = 0;   // Quantifier: the groups inside its atom, 0 when none
    uint32_t lastGroup = 0;
    std::vector<std::unique_ptr<Node>> kids;
};

using NodePtr = std::unique_ptr<Node>;

bool isDigit(char32_t c) { return c >= '0' && c <= '9'; }
bool isOctal(char32_t c) { return c >= '0' && c <= '7'; }
bool isAsciiLetter(char32_t c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool isLead(char32_t c) { return c >= 0xD800 && c <= 0xDBFF; }
bool isTrail(char32_t c) { return c >= 0xDC00 && c <= 0xDFFF; }
int hexValue(char32_t c) {
    if (c >= '0' && c <= '9') return static_cast<int>(c - '0');
    if (c >= 'a' && c <= 'f') return static_cast<int>(c - 'a') + 10;
    if (c >= 'A' && c <= 'F') return static_cast<int>(c - 'A') + 10;
    return -1;
}

void addSpaces(std::vector<CharRange>& out) {
    static constexpr CharRange kSpaces[] = {{'\t', '\r'}, {' ', ' '}, {0xA0, 0xA0}, {0x1680, 0x1680},
                                            {0x2000, 0x200A}, {0x2028, 0x2029}, {0x202F, 0x202F},
                                            {0x205F, 0x205F}, {0x3000, 0x3000}, {0xFEFF, 0xFEFF}};
    out.insert(out.end(), std::begin(kSpaces), std::end(kSpaces));
}

// ---- parser -------------------------------------------------------------------

class Parser {
public:
    Parser(const std::string& pattern, const RegexFlags& flags, RegexProgram& program)
        : program_(program), unicode_(flags.unicode || flags.unicodeSets), sets_(flags.unicodeSets),
          ignoreCase_(flags.ignoreCase), multiline_(flags.multiline), dotAll_(flags.dotAll) {
        // Characters of the pattern: code points with u or v, otherwise UTF-16 code units
        for (size_t i = 0; i < pattern.size();) {
            size_t length;
            const uint32_t code = Runtime::Utf16::decodeAt(pattern.data(), pattern.size(), i, length);
            i += length;
            if (code > 0xFFFF && !unicode_) {
                source_.push_back(0xD800 + ((code - 0x10000) >> 10));
                source_.push_back(0xDC00 + ((code - 0x10000) & 0x3FF));
            } else {
                source_.push_back(code);
            }
        }
        countGroups();
    }

    NodePtr parse() {
        names_.assign(groupCount_ + 1, std::string());
        NodePtr tree = parseDisjunction();
        if (!atEnd()) throw CompileError{"Unmatched ')'"};
        // \k<name> stands for every group of that name
        for (const auto& [reference, name] : namedReferences_) {
            for (uint32_t group = 1; group <= groupCount_; ++group) {
                if (names_[group] == name) program_.references[reference].groups.push_back(group);
            }
        }
        program_.numGroups = groupCount_ + 1;
        program_.groupNames = names_;
        return tree;
    }

private:
    bool atEnd() const { return at_ >= source_.size(); }
    char32_t peek(size_t ahead = 0) const { return at_ + ahead < source_.size() ? source_[at_ + ahead] : 0; }
    bool has(size_t ahead) const { return at_ + ahead < source_.size(); }
    char32_t advance() { return source_[at_++]; }
    bool eat(char32_t c) {
        if (atEnd() || source_[at_] != c) return false;
        ++at_;
        return true;
    }
    void expect(char32_t c, const char* message) {
        if (!eat(c)) throw CompileError{message};
    }

    // The number of capturing groups, and whether one has a name: both decide
    // how escapes read before the group itself is reached
    void countGroups() {
        const size_t n = source_.size();
        for (size_t i = 0; i < n; ++i) {
            const char32_t c = source_[i];
            if (c == '\\') {
                ++i;
            } else if (c == '[') {
                int depth = 1;
                while (++i < n && depth > 0) {
                    if (source_[i] == '\\') ++i;
                    else if (source_[i] == '[' && sets_) ++depth;
                    else if (source_[i] == ']') --depth;
                }
                --i;
            } else if (c == '(') {
                if (i + 1 < n && source_[i + 1] == '?') {
                    if (i + 3 < n && source_[i + 2] == '<' && source_[i + 3] != '=' && source_[i + 3] != '!') {
                        ++groupCount_;
                        hasNamedGroups_ = true;
                    }
                } else {
                    ++groupCount_;
                }
            }
        }
        if (groupCount_ > kMaxGroups) throw CompileError{"Too many capturing groups"};
    }

    NodePtr make(Node::Kind kind) {
        auto node = std::make_unique<Node>(kind);
        node->ignoreCase = ignoreCase_;
        node->multiline = multiline_;
        node->dotAll = dotAll_;
        return node;
    }

    NodePtr makeChar(char32_t c) {
        NodePtr node = make(Node::Char);
        node->ch = c;
        return node;
    }

    // ---- disjunction, alternative, term ----

    NodePtr parseDisjunction() {
        if (++depth_ > kMaxDepth || Utils::nativeStackLow()) throw CompileError{"Regular expression too deeply nested"};
        NodePtr first = parseAlternative();
        if (peek() != '|' || atEnd()) {
            --depth_;
            return first;
        }
        NodePtr node = make(Node::Alternatives);
        node->kids.push_back(std::move(first));
        while (eat('|')) node->kids.push_back(parseAlternative());
        --depth_;
        return node;
    }

    NodePtr parseAlternative() {
        NodePtr node = make(Node::Sequence);
        while (!atEnd() && peek() != '|' && peek() != ')') node->kids.push_back(parseTerm());
        if (node->kids.empty()) return make(Node::Empty);
        if (node->kids.size() == 1) return std::move(node->kids[0]);
        return node;
    }

    NodePtr parseTerm() {
        const uint32_t groupsBefore = nextGroup_;
        NodePtr atom;
        const char32_t c = advance();
        switch (c) {
            case '^': return make(Node::LineStart);
            case '$': return make(Node::LineEnd);
            case '(': atom = parseGroup(); break;
            case '.': atom = make(Node::Any); break;
            case '[': atom = sets_ ? fromClassSet(parseSetClass()) : parseClass(); break;
            case '\\': atom = parseAtomEscape(); break;
            case '*':
            case '+':
            case '?':
                throw CompileError{"Nothing to repeat"};
            default: atom = makeChar(c); break;
        }
        return parseQuantifier(std::move(atom), groupsBefore);
    }

    // digits as a count: saturates, since no text is that long
    uint32_t parseCount() {
        uint64_t value = 0;
        while (isDigit(peek()) && !atEnd()) {
            value = value * 10 + (advance() - '0');
            if (value > kRegexUnbounded) value = kRegexUnbounded;
        }
        return static_cast<uint32_t>(value);
    }

    // At a `{`: whether {n}, {n,} or {n,m} follows
    bool braceQuantifierAhead() const {
        size_t i = at_ + 1;
        const size_t n = source_.size();
        size_t digits = 0;
        while (i < n && isDigit(source_[i])) { ++i; ++digits; }
        if (!digits) return false;
        if (i < n && source_[i] == ',') {
            ++i;
            while (i < n && isDigit(source_[i])) ++i;
        }
        return i < n && source_[i] == '}';
    }

    NodePtr parseQuantifier(NodePtr atom, uint32_t groupsBefore) {
        if (atEnd()) return atom;
        uint32_t min, max;
        const char32_t c = peek();
        if (c == '*') { ++at_; min = 0; max = kRegexUnbounded; }
        else if (c == '+') { ++at_; min = 1; max = kRegexUnbounded; }
        else if (c == '?') { ++at_; min = 0; max = 1; }
        else if (c == '{' && braceQuantifierAhead()) {
            ++at_;
            min = parseCount();
            max = min;
            if (eat(',')) max = peek() == '}' ? kRegexUnbounded : parseCount();
            ++at_;  // }
            if (min == kRegexUnbounded) min = kRegexUnbounded - 1;
            if (max < min) throw CompileError{"numbers out of order in {} quantifier"};
        } else {
            return atom;
        }
        NodePtr node = make(Node::Quantifier);
        node->min = min;
        node->max = max;
        node->greedy = !eat('?');
        if (nextGroup_ > groupsBefore) {
            node->firstGroup = groupsBefore;
            node->lastGroup = nextGroup_ - 1;
        }
        node->kids.push_back(std::move(atom));
        return node;
    }

    // ---- groups ----

    NodePtr parseGroup() {
        if (!eat('?')) {
            const uint32_t group = nextGroup_++;
            return finishGroup(group);
        }
        if (eat(':')) {
            NodePtr body = parseDisjunction();
            expect(')', "Unterminated group");
            return body;
        }
        if (peek() == '=' || peek() == '!') return parseLook(false);
        if (peek() == '<' && (peek(1) == '=' || peek(1) == '!')) {
            ++at_;
            return parseLook(true);
        }
        if (eat('<')) {
            const uint32_t group = nextGroup_++;
            if (group < names_.size()) names_[group] = parseGroupName();
            return finishGroup(group);
        }
        // (?ims-ims: ... ): flags for the group's body only
        const bool savedIgnoreCase = ignoreCase_, savedMultiline = multiline_, savedDotAll = dotAll_;
        bool value = true;
        for (;; ++at_) {
            const char32_t c = peek();
            if (c == 'i') ignoreCase_ = value;
            else if (c == 'm') multiline_ = value;
            else if (c == 's') dotAll_ = value;
            else if (c == '-' && value) value = false;
            else break;
        }
        expect(':', "Invalid group");
        NodePtr body = parseDisjunction();
        expect(')', "Unterminated group");
        ignoreCase_ = savedIgnoreCase;
        multiline_ = savedMultiline;
        dotAll_ = savedDotAll;
        return body;
    }

    NodePtr finishGroup(uint32_t group) {
        NodePtr node = make(Node::Group);
        node->index = group;
        node->kids.push_back(parseDisjunction());
        expect(')', "Unterminated group");
        return node;
    }

    NodePtr parseLook(bool behind) {
        NodePtr node = make(Node::Look);
        node->negative = advance() == '!';
        node->behind = behind;
        node->kids.push_back(parseDisjunction());
        expect(')', "Unterminated group");
        return node;
    }

    // After `<`: the name and its `>`, as UTF-8
    std::string parseGroupName() {
        std::string name;
        while (!atEnd() && peek() != '>') {
            char32_t c = advance();
            if (c == '\\') {
                // Escapes in a name have the u flag's meaning in every pattern
                if (!eat('u') || !unicodeEscape(true, c)) throw CompileError{"Invalid capture group name"};
            } else if (isLead(c) && isTrail(peek())) {
                c = 0x10000 + ((c - 0xD800) << 10) + (advance() - 0xDC00);
            }
            Runtime::Utf16::appendWtf8(name, c);
        }
        expect('>', "Invalid capture group name");
        return name;
    }

    // ---- escapes ----

    // After `\u`. False, with nothing read, when no escape follows.
    bool unicodeEscape(bool unicode, char32_t& out) {
        const size_t start = at_;
        if (unicode && peek() == '{') {
            ++at_;
            uint32_t value = 0;
            size_t digits = 0;
            while (hexValue(peek()) >= 0 && !atEnd()) {
                value = value * 16 + static_cast<uint32_t>(hexValue(advance()));
                ++digits;
                if (value > 0x10FFFF) break;
            }
            if (digits && value <= 0x10FFFF && eat('}')) {
                out = value;
                return true;
            }
            at_ = start;
            return false;
        }
        uint32_t value;
        if (!hex(4, value)) return false;
        if (unicode && isLead(value) && peek() == '\\' && peek(1) == 'u') {
            const size_t afterLead = at_;
            at_ += 2;
            uint32_t trail;
            if (hex(4, trail) && isTrail(trail)) {
                out = 0x10000 + ((value - 0xD800) << 10) + (trail - 0xDC00);
                return true;
            }
            at_ = afterLead;
        }
        out = value;
        return true;
    }

    // Exactly `count` hex digits; nothing is read when they are not there
    bool hex(int count, uint32_t& value) {
        value = 0;
        for (int i = 0; i < count; ++i) {
            if (!has(static_cast<size_t>(i)) || hexValue(peek(static_cast<size_t>(i))) < 0) return false;
            value = value * 16 + static_cast<uint32_t>(hexValue(peek(static_cast<size_t>(i))));
        }
        at_ += static_cast<size_t>(count);
        return true;
    }

    // After the `\` of a CharacterEscape: the character it stands for
    char32_t parseCharacterEscape(bool inClass) {
        if (atEnd()) return '\\';
        const char32_t c = advance();
        switch (c) {
            case 't': return '\t';
            case 'n': return '\n';
            case 'v': return '\v';
            case 'f': return '\f';
            case 'r': return '\r';
            case 'c': {
                const char32_t letter = peek();
                if (!atEnd() && (isAsciiLetter(letter) || (inClass && !unicode_ && (isDigit(letter) || letter == '_')))) {
                    ++at_;
                    return letter % 32;
                }
                // Annex B: the backslash is literal and the `c` comes next
                --at_;
                return '\\';
            }
            case 'x': {
                uint32_t value;
                return hex(2, value) ? value : c;
            }
            case 'u': {
                char32_t value;
                return unicodeEscape(unicode_, value) ? value : c;
            }
            default: break;
        }
        if (isDigit(c)) {
            if (unicode_) return c == '0' ? 0 : c;
            if (c >= '8') return c;
            // Annex B's LegacyOctalEscapeSequence: up to \377
            uint32_t value = c - '0';
            if (!atEnd() && isOctal(peek())) {
                value = value * 8 + (advance() - '0');
                if (c <= '3' && !atEnd() && isOctal(peek())) value = value * 8 + (advance() - '0');
            }
            return value;
        }
        return c;
    }

    // After a `\` outside a class
    NodePtr parseAtomEscape() {
        if (atEnd()) return makeChar('\\');
        const char32_t c = peek();
        switch (c) {
            case 'b': ++at_; return make(Node::WordBoundary);
            case 'B': ++at_; return make(Node::NotWordBoundary);
            case 'd': case 'D': case 's': case 'S': case 'w': case 'W':
                ++at_;
                return fromClassSet(setEscape(c));
            case 'p': case 'P':
                if (unicode_) {
                    ++at_;
                    return fromClassSet(propertyEscape(c == 'P'));
                }
                break;
            case 'k':
                if (unicode_ || hasNamedGroups_) {
                    ++at_;
                    expect('<', "Invalid named reference");
                    NodePtr node = make(Node::BackReference);
                    node->index = static_cast<uint32_t>(program_.references.size());
                    program_.references.emplace_back();
                    namedReferences_.emplace_back(node->index, parseGroupName());
                    return node;
                }
                break;
            default: break;
        }
        if (c >= '1' && c <= '9') {
            const size_t start = at_;
            uint64_t number = 0;
            while (!atEnd() && isDigit(peek()) && number <= kMaxGroups) number = number * 10 + (advance() - '0');
            if (!(isDigit(peek()) && !atEnd()) && number <= groupCount_) {
                NodePtr node = make(Node::BackReference);
                node->index = static_cast<uint32_t>(program_.references.size());
                program_.references.push_back({{static_cast<uint32_t>(number)}});
                return node;
            }
            if (unicode_) throw CompileError{"Invalid escape"};
            at_ = start;  // Annex B: an octal escape or the digit itself
        }
        return makeChar(parseCharacterEscape(false));
    }

    // \d \D \s \S \w \W
    ClassSet setEscape(char32_t c) {
        ClassSet set;
        switch (c | 0x20) {
            case 'd': set.ranges.push_back({'0', '9'}); break;
            case 's': addSpaces(set.ranges); break;
            default:
                set.ranges = {{'0', '9'}, {'A', 'Z'}, {'_', '_'}, {'a', 'z'}};
                // The characters whose canonical form is a word character
                if (unicode_ && ignoreCase_) {
                    set.ranges.push_back({0x17F, 0x17F});
                    set.ranges.push_back({0x212A, 0x212A});
                }
                break;
        }
        finishOperand(set);
        if (c < 'a') set.ranges = Unicode::complement(set.ranges);
        return set;
    }

    // After \p or \P: {Name} or {Name=Value}
    ClassSet propertyEscape(bool negated) {
        expect('{', "Invalid property name");
        std::string name, value;
        bool inValue = false;
        while (!atEnd() && peek() != '}') {
            const char32_t c = advance();
            if (c == '=' && !inValue) inValue = true;
            else if (c < 0x80) (inValue ? value : name) += static_cast<char>(c);
            else throw CompileError{"Invalid property name"};
        }
        expect('}', "Invalid property name");
        ClassSet set;
        if (!Unicode::propertySet(name, value, set.ranges)) {
            std::vector<std::u32string> strings;
            if (!sets_ || negated || inValue || !Unicode::stringPropertySet(name, strings)) {
                throw CompileError{"Invalid property name"};
            }
            for (std::u32string& text : strings) {
                if (text.size() == 1) set.ranges.push_back({text[0], text[0]});
                else set.strings.push_back(std::move(text));
            }
        }
        finishOperand(set);
        if (negated) set.ranges = Unicode::complement(set.ranges);
        return set;
    }

    // An operand ready for the set operations: sorted, and with v and i
    // closed over case (the standard folds every operand; a set closed over
    // case holds exactly the characters whose folded form it would hold)
    void finishOperand(ClassSet& set) {
        Unicode::normalize(set.ranges);
        if (!sets_ || !ignoreCase_) return;
        Unicode::closeOverCase(set.ranges, true);
        for (std::u32string& text : set.strings) {
            for (char32_t& c : text) c = Unicode::simpleFold(c);
        }
    }

    // ---- classes without the v flag ----

    struct ClassAtom {
        bool isSet = false;
        char32_t ch = 0;
        ClassSet set;
    };

    ClassAtom parseClassAtom() {
        ClassAtom atom;
        const char32_t c = advance();
        if (c != '\\') {
            atom.ch = c;
            return atom;
        }
        const char32_t e = peek();
        if (atEnd()) {
            atom.ch = '\\';
        } else if (e == 'd' || e == 'D' || e == 's' || e == 'S' || e == 'w' || e == 'W') {
            ++at_;
            atom.isSet = true;
            atom.set = setEscape(e);
        } else if ((e == 'p' || e == 'P') && unicode_) {
            ++at_;
            atom.isSet = true;
            atom.set = propertyEscape(e == 'P');
        } else if (e == 'b') {
            ++at_;
            atom.ch = '\b';
        } else if (e == '-' && unicode_) {
            ++at_;
            atom.ch = '-';
        } else {
            atom.ch = parseCharacterEscape(true);
        }
        return atom;
    }

    // After the `[` of a class
    NodePtr parseClass() {
        const bool negated = eat('^');
        std::vector<CharRange> ranges;
        const auto add = [&ranges](const ClassAtom& atom) {
            if (atom.isSet) ranges.insert(ranges.end(), atom.set.ranges.begin(), atom.set.ranges.end());
            else ranges.push_back({atom.ch, atom.ch});
        };
        while (!atEnd() && peek() != ']') {
            const ClassAtom low = parseClassAtom();
            if (peek() == '-' && has(1) && peek(1) != ']') {
                ++at_;
                const ClassAtom high = parseClassAtom();
                if (low.isSet || high.isSet) {
                    // Annex B: next to a set the `-` is a character
                    add(low);
                    ranges.push_back({'-', '-'});
                    add(high);
                } else if (low.ch > high.ch) {
                    throw CompileError{"Range out of order in character class"};
                } else {
                    ranges.push_back({low.ch, high.ch});
                }
            } else {
                add(low);
            }
        }
        expect(']', "Unterminated character class");
        return makeSet(std::move(ranges), negated);
    }

    // The node that matches one character of `ranges` (or one not in it)
    NodePtr makeSet(std::vector<CharRange> ranges, bool negated) {
        CharClass cc;
        cc.ranges = std::move(ranges);
        if (ignoreCase_) Unicode::closeOverCase(cc.ranges, unicode_);
        else Unicode::normalize(cc.ranges);
        cc.negated = negated;
        cc.finish();
        NodePtr node = make(Node::Set);
        node->index = static_cast<uint32_t>(program_.classes.size());
        program_.classes.push_back(std::move(cc));
        return node;
    }

    // ---- classes with the v flag ----

    // One character of a set class, or false at something else
    bool parseSetCharacter(char32_t& out) {
        if (atEnd()) throw CompileError{"Unterminated character class"};
        const char32_t c = advance();
        if (c != '\\') {
            out = c;
            return true;
        }
        const char32_t e = peek();
        if (e == 'b') {
            ++at_;
            out = '\b';
        } else if (e == '-') {
            ++at_;
            out = '-';
        } else {
            out = parseCharacterEscape(true);
        }
        return true;
    }

    // After `\q{`: strings separated by `|`
    ClassSet parseClassStrings() {
        ClassSet set;
        std::u32string text;
        const auto close = [&]() {
            if (text.size() == 1) set.ranges.push_back({text[0], text[0]});
            else set.strings.push_back(text);
            text.clear();
        };
        while (!atEnd() && peek() != '}') {
            if (eat('|')) {
                close();
                continue;
            }
            char32_t c;
            parseSetCharacter(c);
            text.push_back(c);
        }
        expect('}', "Unterminated class string disjunction");
        close();
        finishOperand(set);
        return set;
    }

    // ClassSetOperand, or a range of two characters
    ClassSet parseSetOperand() {
        if (eat('[')) return parseSetClass();
        if (peek() == '\\') {
            const char32_t e = peek(1);
            if (e == 'q' && peek(2) == '{') {
                at_ += 3;
                return parseClassStrings();
            }
            if (e == 'd' || e == 'D' || e == 's' || e == 'S' || e == 'w' || e == 'W') {
                at_ += 2;
                return setEscape(e);
            }
            if (e == 'p' || e == 'P') {
                at_ += 2;
                return propertyEscape(e == 'P');
            }
        }
        char32_t low;
        parseSetCharacter(low);
        char32_t high = low;
        if (peek() == '-' && peek(1) != '-' && has(1)) {
            ++at_;
            parseSetCharacter(high);
            if (high < low) throw CompileError{"Range out of order in character class"};
        }
        ClassSet set;
        set.ranges.push_back({low, high});
        finishOperand(set);
        return set;
    }

    // After the `[` of a class with the v flag, through its `]`
    ClassSet parseSetClass() {
        if (++depth_ > kMaxDepth || Utils::nativeStackLow()) throw CompileError{"Regular expression too deeply nested"};
        const bool negated = eat('^');
        ClassSet result;
        if (!atEnd() && peek() != ']') {
            result = parseSetOperand();
            if (peek() == '-' && peek(1) == '-') {
                while (peek() == '-' && peek(1) == '-') {
                    at_ += 2;
                    const ClassSet other = parseSetOperand();
                    result.ranges = Unicode::subtract(result.ranges, other.ranges);
                    std::erase_if(result.strings, [&other](const std::u32string& text) {
                        return std::find(other.strings.begin(), other.strings.end(), text) != other.strings.end();
                    });
                }
            } else if (peek() == '&' && peek(1) == '&') {
                while (peek() == '&' && peek(1) == '&') {
                    at_ += 2;
                    const ClassSet other = parseSetOperand();
                    result.ranges = Unicode::intersect(result.ranges, other.ranges);
                    std::erase_if(result.strings, [&other](const std::u32string& text) {
                        return std::find(other.strings.begin(), other.strings.end(), text) == other.strings.end();
                    });
                }
            } else {
                while (!atEnd() && peek() != ']') {
                    ClassSet other = parseSetOperand();
                    result.ranges.insert(result.ranges.end(), other.ranges.begin(), other.ranges.end());
                    for (std::u32string& text : other.strings) result.strings.push_back(std::move(text));
                }
                Unicode::normalize(result.ranges);
            }
        }
        expect(']', "Unterminated character class");
        if (negated) {
            if (!result.strings.empty()) throw CompileError{"Negated character class may contain strings"};
            result.ranges = Unicode::complement(result.ranges);
        }
        --depth_;
        return result;
    }

    // The node for a set: its strings, longest first, then its characters
    NodePtr fromClassSet(ClassSet set) {
        NodePtr characters = makeSet(std::move(set.ranges), false);
        if (set.strings.empty()) return characters;
        std::sort(set.strings.begin(), set.strings.end());
        set.strings.erase(std::unique(set.strings.begin(), set.strings.end()), set.strings.end());
        std::stable_sort(set.strings.begin(), set.strings.end(), [](const std::u32string& a, const std::u32string& b) {
            return a.size() > b.size();
        });
        NodePtr node = make(Node::Alternatives);
        bool empty = false;
        for (const std::u32string& text : set.strings) {
            if (text.empty()) {
                empty = true;
                continue;
            }
            NodePtr sequence = make(Node::Sequence);
            for (char32_t c : text) sequence->kids.push_back(makeChar(c));
            node->kids.push_back(std::move(sequence));
        }
        node->kids.push_back(std::move(characters));
        if (empty) node->kids.push_back(make(Node::Empty));
        return node;
    }

    RegexProgram& program_;
    std::vector<char32_t> source_;
    size_t at_ = 0;
    const bool unicode_;   // u or v
    const bool sets_;      // v
    bool ignoreCase_;
    bool multiline_;
    bool dotAll_;
    int depth_ = 0;
    uint32_t groupCount_ = 0;
    uint32_t nextGroup_ = 1;
    bool hasNamedGroups_ = false;
    std::vector<std::string> names_;
    std::vector<std::pair<uint32_t, std::string>> namedReferences_;
};

// ---- code generation ------------------------------------------------------------

class Emitter {
public:
    Emitter(RegexProgram& program, bool unicode) : program_(program), unicode_(unicode) {}

    void emitProgram(const Node& tree) {
        emit(RegexOp::Save, 0, 0);
        emitNode(tree, false);
        emit(RegexOp::Save, 0, 1);
        emit(RegexOp::Match, 0);

        const RegexInstr& first = program_.code[1];
        if (first.op == RegexOp::Char && !(first.flags & kBackward) && first.a < 0x10000 &&
            !(unicode_ && first.a >= 0xD800 && first.a <= 0xDFFF)) {
            program_.firstUnit = static_cast<int32_t>(first.a);
        }
        program_.anchoredAtStart = first.op == RegexOp::LineStart && !(first.flags & kMultiline);
    }

private:
    uint32_t pc() const { return static_cast<uint32_t>(program_.code.size()); }

    uint32_t emit(RegexOp op, uint8_t flags, uint32_t a = 0, uint32_t b = 0) {
        program_.code.push_back({op, flags, a, b});
        return pc() - 1;
    }

    static bool canBeEmpty(const Node& node) {
        switch (node.kind) {
            case Node::Char:
            case Node::Any:
            case Node::Set:
                return false;
            case Node::Sequence:
                for (const NodePtr& kid : node.kids) {
                    if (!canBeEmpty(*kid)) return false;
                }
                return true;
            case Node::Alternatives:
                for (const NodePtr& kid : node.kids) {
                    if (canBeEmpty(*kid)) return true;
                }
                return false;
            case Node::Group:
                return canBeEmpty(*node.kids[0]);
            case Node::Quantifier:
                return node.min == 0 || canBeEmpty(*node.kids[0]);
            default:
                return true;
        }
    }

    void emitNode(const Node& node, bool backward) {
        const uint8_t direction = backward ? kBackward : 0;
        switch (node.kind) {
            case Node::Empty:
                break;
            case Node::Char: {
                if (node.ignoreCase) {
                    variants_.clear();
                    Unicode::caseVariants(node.ch, unicode_, variants_);
                    std::sort(variants_.begin(), variants_.end());
                    const bool cased = std::unique(variants_.begin(), variants_.end()) - variants_.begin() > 1;
                    if (cased) {
                        emit(RegexOp::CharNoCase, direction, Unicode::canonicalize(node.ch, unicode_));
                        break;
                    }
                }
                emit(RegexOp::Char, direction, node.ch);
                break;
            }
            case Node::Any:
                emit(node.dotAll ? RegexOp::AnyAll : RegexOp::Any, direction);
                break;
            case Node::Set:
                emit(RegexOp::Class, direction, node.index);
                break;
            case Node::Sequence:
                if (backward) {
                    for (size_t i = node.kids.size(); i-- > 0;) emitNode(*node.kids[i], true);
                } else {
                    for (const NodePtr& kid : node.kids) emitNode(*kid, false);
                }
                break;
            case Node::Alternatives: {
                std::vector<uint32_t> jumps;
                for (size_t i = 0; i < node.kids.size(); ++i) {
                    if (i + 1 == node.kids.size()) {
                        emitNode(*node.kids[i], backward);
                        break;
                    }
                    const uint32_t split = emit(RegexOp::Split, 0);
                    program_.code[split].a = pc();
                    emitNode(*node.kids[i], backward);
                    jumps.push_back(emit(RegexOp::Jump, 0));
                    program_.code[split].b = pc();
                }
                for (uint32_t jump : jumps) program_.code[jump].a = pc();
                break;
            }
            case Node::Group:
                emit(RegexOp::Save, 0, node.index * 2 + (backward ? 1 : 0));
                emitNode(*node.kids[0], backward);
                emit(RegexOp::Save, 0, node.index * 2 + (backward ? 0 : 1));
                break;
            case Node::Quantifier:
                emitQuantifier(node, backward);
                break;
            case Node::BackReference:
                emit(RegexOp::BackRef, direction | (node.ignoreCase ? kNoCase : 0), node.index);
                break;
            case Node::LineStart:
                emit(RegexOp::LineStart, node.multiline ? kMultiline : 0);
                break;
            case Node::LineEnd:
                emit(RegexOp::LineEnd, node.multiline ? kMultiline : 0);
                break;
            case Node::WordBoundary:
            case Node::NotWordBoundary:
                emit(node.kind == Node::WordBoundary ? RegexOp::WordBoundary : RegexOp::NotWordBoundary,
                     unicode_ && node.ignoreCase ? kNoCase : 0);
                break;
            case Node::Look: {
                const uint32_t look = emit(RegexOp::Look, node.negative ? kNegative : 0);
                emitNode(*node.kids[0], node.behind);
                emit(RegexOp::LookEnd, 0);
                program_.code[look].a = pc();
                break;
            }
        }
    }

    void emitBody(const Node& node, bool backward) {
        if (node.firstGroup) emit(RegexOp::ResetGroups, 0, node.firstGroup, node.lastGroup);
        emitNode(*node.kids[0], backward);
    }

    // A split that prefers `first` when greedy, the other way round when lazy
    uint32_t emitChoice(bool greedy) { return emit(RegexOp::Split, greedy ? 0 : kNegative); }
    void patchChoice(uint32_t split, uint32_t body, uint32_t exit) {
        const bool greedy = !(program_.code[split].flags & kNegative);
        program_.code[split].flags = 0;
        program_.code[split].a = greedy ? body : exit;
        program_.code[split].b = greedy ? exit : body;
    }

    void emitQuantifier(const Node& node, bool backward) {
        const Node& atom = *node.kids[0];
        if (node.max == 0) return;
        if (node.min == 1 && node.max == 1) {
            emitNode(atom, backward);
            return;
        }
        const bool single = atom.kind == Node::Char || atom.kind == Node::Any || atom.kind == Node::Set;
        if (single && node.greedy && !backward) {
            RegexLoop loop;
            loop.min = node.min;
            loop.max = node.max;
            program_.loops.push_back(loop);
            emit(RegexOp::GreedyRun, 0, static_cast<uint32_t>(program_.loops.size() - 1));
            emitNode(atom, false);
            return;
        }
        const bool empty = canBeEmpty(atom);
        if (!empty && node.max == kRegexUnbounded && node.min == 0) {
            const uint32_t split = emitChoice(node.greedy);
            emitBody(node, backward);
            emit(RegexOp::Jump, 0, split);
            patchChoice(split, split + 1, pc());
            return;
        }
        if (!empty && node.max == kRegexUnbounded && node.min == 1) {
            const uint32_t start = pc();
            emitBody(node, backward);
            const uint32_t split = emitChoice(node.greedy);
            patchChoice(split, start, pc());
            return;
        }
        if (!empty && node.min == 0 && node.max == 1) {
            const uint32_t split = emitChoice(node.greedy);
            emitBody(node, backward);
            patchChoice(split, split + 1, pc());
            return;
        }
        const uint32_t index = static_cast<uint32_t>(program_.loops.size());
        RegexLoop loop;
        loop.min = node.min;
        loop.max = node.max;
        loop.greedy = node.greedy;
        loop.checksEmpty = empty;
        program_.loops.push_back(loop);
        emit(RegexOp::LoopInit, 0, index);
        const uint32_t head = emit(RegexOp::LoopHead, 0, index);
        if (node.firstGroup) emit(RegexOp::ResetGroups, 0, node.firstGroup, node.lastGroup);
        if (empty) emit(RegexOp::MarkPosition, 0, index);
        emitNode(atom, backward);
        emit(RegexOp::LoopNext, 0, index);
        program_.loops[index].head = head;
        program_.loops[index].exit = pc();
    }

    RegexProgram& program_;
    const bool unicode_;
    std::vector<char32_t> variants_;
};

} // namespace

RegexCompiler::RegexCompiler(const RegexFlags& flags) : flags_(flags) {}

bool RegexCompiler::compile(const std::string& pattern) {
    error_.clear();
    program_ = RegexProgram{};
    program_.unicode = flags_.unicode || flags_.unicodeSets;
    try {
        Parser parser(pattern, flags_, program_);
        const NodePtr tree = parser.parse();
        Emitter(program_, program_.unicode).emitProgram(*tree);
    } catch (const CompileError& failure) {
        error_ = failure.message;
        program_ = RegexProgram{};
        return false;
    }
    return true;
}

} // namespace Zepra::Regex
