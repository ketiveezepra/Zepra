// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file regex_bytecode.h
 * @brief The program a regular expression compiles to
 *
 * The compiler turns a pattern into a list of instructions; the engine runs
 * them as a backtracking machine over UTF-16 code units (code points when the
 * pattern has the u or v flag).
 */

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace Zepra::Regex {

enum class RegexOp : uint8_t {
    // One character. With kBackward they read the character before the
    // position and move left (inside a lookbehind).
    Char,            // a: the code unit or code point
    CharNoCase,      // a: its canonical form (ECMA-262 Canonicalize)
    Any,             // any character but a line terminator
    AnyAll,          // any character (the s flag)
    Class,           // a: index into RegexProgram::classes

    // Assertions
    LineStart,       // ^ (kMultiline: also after a line terminator)
    LineEnd,         // $ (kMultiline: also before a line terminator)
    WordBoundary,    // \b (kNoCase: word characters of a u/v pattern with i)
    NotWordBoundary, // \B

    // Captures
    Save,            // a: slot (2 * group for its start, + 1 for its end)
    ResetGroups,     // a..b: groups made undefined at the start of a loop iteration
    BackRef,         // a: index into RegexProgram::references

    // Control
    Split,           // try a first; on failure continue at b
    Jump,            // a: target
    LoopInit,        // a: index into RegexProgram::loops; its counter becomes 0
    LoopHead,        // a: loop; decides between another iteration and the exit
    MarkPosition,    // a: loop; remembers where this iteration starts
    LoopNext,        // a: loop; ends an iteration (an empty optional one fails)
    GreedyRun,       // a: loop; the single-character instruction that follows,
                     //    as often as possible, giving back one at a time
    Look,            // a: the instruction after the matching LookEnd
                     //    (kNegative: (?! or (?<!)
    LookEnd,
    Match,
    Fail,
};

enum RegexInstrFlag : uint8_t {
    kBackward = 1,
    kNoCase = 2,
    kNegative = 4,
    kMultiline = 8,
};

struct RegexInstr {
    RegexOp op = RegexOp::Fail;
    uint8_t flags = 0;
    uint32_t a = 0;
    uint32_t b = 0;
};

struct CharRange {
    char32_t lo;
    char32_t hi; // inclusive

    bool contains(char32_t c) const { return c >= lo && c <= hi; }
};

/** A set of characters: sorted ranges that do not touch, for a binary search. */
struct CharClass {
    std::vector<CharRange> ranges;
    bool negated = false;
    // Membership of the code units below 128, for the usual case
    uint64_t ascii[2] = {0, 0};

    /** Fills the ASCII bitmap; `ranges` must be sorted and merged already. */
    void finish() {
        ascii[0] = ascii[1] = 0;
        for (const CharRange& range : ranges) {
            if (range.lo >= 128) break;
            for (char32_t c = range.lo; c <= range.hi && c < 128; ++c) ascii[c >> 6] |= uint64_t(1) << (c & 63);
        }
    }

    bool contains(char32_t c) const {
        bool found;
        if (c < 128) {
            found = (ascii[c >> 6] >> (c & 63)) & 1;
        } else {
            size_t lo = 0, hi = ranges.size();
            while (lo < hi) {
                const size_t mid = (lo + hi) / 2;
                if (ranges[mid].hi < c) lo = mid + 1; else hi = mid;
            }
            found = lo < ranges.size() && ranges[lo].lo <= c;
        }
        return found != negated;
    }
};

constexpr uint32_t kRegexUnbounded = 0xFFFFFFFFu;

/** A quantifier that needs a counter: {n,m}, or a body that may match nothing. */
struct RegexLoop {
    uint32_t min = 0;
    uint32_t max = kRegexUnbounded;
    bool greedy = true;
    bool checksEmpty = false;   // its body can match the empty string
    uint32_t head = 0;          // the LoopHead instruction
    uint32_t exit = 0;          // the instruction after the loop
};

/** \N or \k<name>: the groups it may stand for (several with duplicate names). */
struct RegexReference {
    std::vector<uint32_t> groups;
};

struct RegexProgram {
    std::vector<RegexInstr> code;
    std::vector<CharClass> classes;
    std::vector<RegexLoop> loops;
    std::vector<RegexReference> references;
    uint32_t numGroups = 1;                // group 0 is the whole match
    std::vector<std::string> groupNames;   // by group index, empty when unnamed
    bool unicode = false;                  // u or v: characters are code points
    // When every match begins with this code unit (a case-sensitive literal)
    int32_t firstUnit = -1;
    // Only at the start of the text can a match begin (the pattern starts with a non-multiline ^)
    bool anchoredAtStart = false;

    size_t size() const { return code.size(); }
};

struct RegexFlags {
    bool global = false;        // g
    bool ignoreCase = false;    // i
    bool multiline = false;     // m
    bool dotAll = false;        // s
    bool unicode = false;       // u
    bool unicodeSets = false;   // v
    bool sticky = false;        // y
    bool hasIndices = false;    // d
};

} // namespace Zepra::Regex
