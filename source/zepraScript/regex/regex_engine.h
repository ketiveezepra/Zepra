// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file regex_engine.h
 * @brief Backtracking matcher for compiled regular expressions
 */

#pragma once

#include "regex_bytecode.h"

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace Zepra::Regex {

/** Thrown when a pattern backtracks past the step or memory budget (a catastrophic pattern). */
class RegexBudgetExceeded : public std::runtime_error {
public:
    RegexBudgetExceeded() : std::runtime_error("Regular expression is too complex: backtracking limit exceeded") {}
};

/**
 * The text to match, as UTF-16 code units: `units`, or `bytes` when every
 * code unit is ASCII (one byte each). The text must outlive the match.
 */
struct RegexSubject {
    const char* bytes = nullptr;
    const char16_t* units = nullptr;
    size_t length = 0;

    char16_t at(size_t i) const {
        return bytes ? static_cast<char16_t>(static_cast<unsigned char>(bytes[i])) : units[i];
    }
};

class RegexEngine {
public:
    explicit RegexEngine(const RegexProgram& program);

    /**
     * The first match that starts at code unit `start` or later (only at
     * `start` when `sticky`). On success `slots` holds two code unit offsets
     * per group, start and end, -1 for a group that took no part.
     */
    bool exec(const RegexSubject& subject, size_t start, bool sticky, std::vector<int32_t>& slots);

private:
    // What a failure undoes or resumes, newest last
    struct Entry {
        uint32_t tag;
        uint32_t a;
        uint32_t b;
        uint32_t c;
    };

    bool run(uint32_t pc, size_t base);
    bool backtrack(size_t base, uint32_t& pc);
    void push(uint32_t tag, uint32_t a, uint32_t b, uint32_t c = 0);
    bool next(char32_t& c);
    bool previous(char32_t& c);
    bool matchesOne(const RegexInstr& instr, char32_t c) const;
    bool isWordAt(size_t index, bool extended) const;
    bool backReference(const RegexInstr& instr);
    char32_t codePointAt(size_t index, size_t end, size_t& width) const;

    const RegexProgram& program_;
    RegexSubject text_;
    size_t pos_ = 0;
    std::vector<int32_t> slots_;
    std::vector<uint32_t> counters_;   // by loop: iterations done
    std::vector<uint32_t> marks_;      // by loop: where the iteration began
    std::vector<Entry> stack_;
    uint64_t steps_ = 0;               // instructions run by the current exec()
    uint32_t lookDepth_ = 0;
};

} // namespace Zepra::Regex
