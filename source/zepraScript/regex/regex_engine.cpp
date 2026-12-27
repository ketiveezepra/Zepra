// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file regex_engine.cpp
 * @brief Backtracking matcher for compiled regular expressions
 *
 * One position in the text and one program counter. Every choice (a Split, a
 * loop that may stop or go on) pushes where to resume; every write to a
 * capture or a loop counter pushes the old value. A failure pops entries,
 * undoing the writes, until it finds a place to resume. A lookaround runs
 * its body as a match of its own on top of the same stack.
 */

#include "regex/regex_engine.h"
#include "regex/regex_unicode.h"

namespace Zepra::Regex {

namespace {

// A pattern like (a*)*b on a long run of 'a' backtracks without end. Stopping
// after this many instructions in one exec() turns a frozen page into an error.
constexpr uint64_t kStepBudget = 50'000'000;
// Entries of the backtrack stack (16 bytes each)
constexpr size_t kMaxStackEntries = size_t(4) << 20;
constexpr uint32_t kMaxLookDepth = 256;

enum : uint32_t {
    kChoice,    // a: pc, b: position
    kSlot,      // a: slot, b: old value
    kCounter,   // a: loop, b: old count
    kMark,      // a: loop, b: old position
    kRun,       // a: pc of the GreedyRun, b: position reached, c: position it may not go below
};

bool isLead(char32_t c) { return c >= 0xD800 && c <= 0xDBFF; }
bool isTrail(char32_t c) { return c >= 0xDC00 && c <= 0xDFFF; }
bool isLineTerminator(char32_t c) { return c == '\n' || c == '\r' || c == 0x2028 || c == 0x2029; }

} // namespace

RegexEngine::RegexEngine(const RegexProgram& program) : program_(program) {}

bool RegexEngine::exec(const RegexSubject& subject, size_t start, bool sticky, std::vector<int32_t>& slots) {
    text_ = subject;
    const size_t length = text_.length;
    if (start > length || program_.code.empty()) return false;
    // A position between the halves of a pair stands for the pair's code point
    if (program_.unicode && start > 0 && start < length && isTrail(text_.at(start)) && isLead(text_.at(start - 1))) {
        --start;
    }
    slots_.assign(static_cast<size_t>(program_.numGroups) * 2, -1);
    counters_.assign(program_.loops.size(), 0);
    marks_.assign(program_.loops.size(), 0);
    steps_ = 0;
    lookDepth_ = 0;

    for (size_t at = start;;) {
        if (program_.firstUnit >= 0 && !sticky) {
            const char16_t first = static_cast<char16_t>(program_.firstUnit);
            while (at < length && text_.at(at) != first) ++at;
            if (at >= length) return false;
        }
        if (program_.anchoredAtStart && at > 0) return false;
        stack_.clear();
        pos_ = at;
        if (run(0, 0)) {
            slots = slots_;
            return true;
        }
        if (sticky || at >= length) return false;
        at += (program_.unicode && isLead(text_.at(at)) && at + 1 < length && isTrail(text_.at(at + 1))) ? 2 : 1;
    }
}

void RegexEngine::push(uint32_t tag, uint32_t a, uint32_t b, uint32_t c) {
    if (stack_.size() >= kMaxStackEntries) throw RegexBudgetExceeded();
    stack_.push_back({tag, a, b, c});
}

// The character at the position, which moves past it; false at the end
bool RegexEngine::next(char32_t& c) {
    if (pos_ >= text_.length) return false;
    c = text_.at(pos_++);
    if (program_.unicode && isLead(c) && pos_ < text_.length) {
        const char32_t trail = text_.at(pos_);
        if (isTrail(trail)) {
            c = 0x10000 + ((c - 0xD800) << 10) + (trail - 0xDC00);
            ++pos_;
        }
    }
    return true;
}

// The character before the position, which moves before it; false at the start
bool RegexEngine::previous(char32_t& c) {
    if (pos_ == 0) return false;
    c = text_.at(--pos_);
    if (program_.unicode && isTrail(c) && pos_ > 0) {
        const char32_t lead = text_.at(pos_ - 1);
        if (isLead(lead)) {
            c = 0x10000 + ((lead - 0xD800) << 10) + (c - 0xDC00);
            --pos_;
        }
    }
    return true;
}

bool RegexEngine::matchesOne(const RegexInstr& instr, char32_t c) const {
    switch (instr.op) {
        case RegexOp::Char: return c == instr.a;
        case RegexOp::CharNoCase: return Unicode::canonicalize(c, program_.unicode) == instr.a;
        case RegexOp::Any: return !isLineTerminator(c);
        case RegexOp::AnyAll: return true;
        case RegexOp::Class: return program_.classes[instr.a].contains(c);
        default: return false;
    }
}

// \w at `index`; `extended` adds the two characters that fold to a word character
bool RegexEngine::isWordAt(size_t index, bool extended) const {
    if (index >= text_.length) return false;
    const char16_t c = text_.at(index);
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_') return true;
    return extended && (c == 0x17F || c == 0x212A);
}

char32_t RegexEngine::codePointAt(size_t index, size_t end, size_t& width) const {
    char32_t c = text_.at(index);
    width = 1;
    if (program_.unicode && isLead(c) && index + 1 < end && isTrail(text_.at(index + 1))) {
        c = 0x10000 + ((c - 0xD800) << 10) + (text_.at(index + 1) - 0xDC00);
        width = 2;
    }
    return c;
}

// Matches again what a group matched; a group that took no part matches nothing
bool RegexEngine::backReference(const RegexInstr& instr) {
    int32_t from = -1, to = -1;
    for (uint32_t group : program_.references[instr.a].groups) {
        const int32_t start = slots_[group * 2];
        const int32_t end = slots_[group * 2 + 1];
        if (start >= 0 && end >= 0) {
            from = start;
            to = end;
            break;
        }
    }
    if (from < 0) return true;
    const size_t length = static_cast<size_t>(to - from);
    size_t at;
    if (instr.flags & kBackward) {
        if (pos_ < length) return false;
        at = pos_ - length;
    } else {
        if (text_.length - pos_ < length) return false;
        at = pos_;
    }
    if (instr.flags & kNoCase) {
        const size_t captureEnd = static_cast<size_t>(to);
        const size_t textEnd = at + length;
        size_t i = static_cast<size_t>(from), k = at;
        while (i < captureEnd && k < textEnd) {
            size_t wi, wk;
            const char32_t a = codePointAt(i, captureEnd, wi);
            const char32_t b = codePointAt(k, textEnd, wk);
            if (a != b && Unicode::canonicalize(a, program_.unicode) != Unicode::canonicalize(b, program_.unicode)) {
                return false;
            }
            i += wi;
            k += wk;
        }
        if (i != captureEnd || k != textEnd) return false;
    } else {
        for (size_t i = 0; i < length; ++i) {
            if (text_.at(static_cast<size_t>(from) + i) != text_.at(at + i)) return false;
        }
    }
    pos_ = (instr.flags & kBackward) ? at : at + length;
    return true;
}

// Undoes writes down to the newest place to resume; false when `base` is reached
bool RegexEngine::backtrack(size_t base, uint32_t& pc) {
    while (stack_.size() > base) {
        Entry& entry = stack_.back();
        switch (entry.tag) {
            case kSlot:
                slots_[entry.a] = static_cast<int32_t>(entry.b);
                stack_.pop_back();
                break;
            case kCounter:
                counters_[entry.a] = entry.b;
                stack_.pop_back();
                break;
            case kMark:
                marks_[entry.a] = entry.b;
                stack_.pop_back();
                break;
            case kChoice:
                pc = entry.a;
                pos_ = entry.b;
                stack_.pop_back();
                return true;
            default: {  // kRun: give back one character
                size_t at = entry.b;
                const size_t floor = entry.c;
                if (program_.unicode && at >= floor + 2 && isTrail(text_.at(at - 1)) && isLead(text_.at(at - 2))) at -= 2;
                else at -= 1;
                pc = entry.a + 2;
                pos_ = at;
                if (at > floor) entry.b = static_cast<uint32_t>(at);
                else stack_.pop_back();
                return true;
            }
        }
    }
    return false;
}

// Runs from `pc` until Match or LookEnd (true), or until nothing above `base`
// is left to try (false: every write since is undone)
bool RegexEngine::run(uint32_t pc, size_t base) {
    const RegexInstr* code = program_.code.data();
    for (;;) {
        if (++steps_ > kStepBudget) throw RegexBudgetExceeded();
        const RegexInstr& instr = code[pc];
        bool ok = true;
        switch (instr.op) {
            case RegexOp::Char:
            case RegexOp::CharNoCase:
            case RegexOp::Any:
            case RegexOp::AnyAll:
            case RegexOp::Class: {
                char32_t c;
                ok = ((instr.flags & kBackward) ? previous(c) : next(c)) && matchesOne(instr, c);
                ++pc;
                break;
            }
            case RegexOp::LineStart:
                ok = pos_ == 0 || ((instr.flags & kMultiline) && isLineTerminator(text_.at(pos_ - 1)));
                ++pc;
                break;
            case RegexOp::LineEnd:
                ok = pos_ == text_.length || ((instr.flags & kMultiline) && isLineTerminator(text_.at(pos_)));
                ++pc;
                break;
            case RegexOp::WordBoundary:
            case RegexOp::NotWordBoundary: {
                const bool extended = instr.flags & kNoCase;
                const bool before = pos_ > 0 && isWordAt(pos_ - 1, extended);
                const bool after = isWordAt(pos_, extended);
                ok = (before != after) == (instr.op == RegexOp::WordBoundary);
                ++pc;
                break;
            }
            case RegexOp::Save:
                push(kSlot, instr.a, static_cast<uint32_t>(slots_[instr.a]));
                slots_[instr.a] = static_cast<int32_t>(pos_);
                ++pc;
                break;
            case RegexOp::ResetGroups:
                for (uint32_t slot = instr.a * 2; slot <= instr.b * 2 + 1; ++slot) {
                    if (slots_[slot] < 0) continue;
                    push(kSlot, slot, static_cast<uint32_t>(slots_[slot]));
                    slots_[slot] = -1;
                }
                ++pc;
                break;
            case RegexOp::BackRef:
                ok = backReference(instr);
                ++pc;
                break;
            case RegexOp::Split:
                push(kChoice, instr.b, static_cast<uint32_t>(pos_));
                pc = instr.a;
                break;
            case RegexOp::Jump:
                pc = instr.a;
                break;
            case RegexOp::LoopInit:
                push(kCounter, instr.a, counters_[instr.a]);
                counters_[instr.a] = 0;
                ++pc;
                break;
            case RegexOp::LoopHead: {
                const RegexLoop& loop = program_.loops[instr.a];
                const uint32_t count = counters_[instr.a];
                if (count < loop.min) {
                    ++pc;
                } else if (loop.max != kRegexUnbounded && count >= loop.max) {
                    pc = loop.exit;
                } else if (loop.greedy) {
                    push(kChoice, loop.exit, static_cast<uint32_t>(pos_));
                    ++pc;
                } else {
                    push(kChoice, pc + 1, static_cast<uint32_t>(pos_));
                    pc = loop.exit;
                }
                break;
            }
            case RegexOp::MarkPosition:
                push(kMark, instr.a, marks_[instr.a]);
                marks_[instr.a] = static_cast<uint32_t>(pos_);
                ++pc;
                break;
            case RegexOp::LoopNext: {
                const RegexLoop& loop = program_.loops[instr.a];
                const uint32_t count = counters_[instr.a];
                // An iteration beyond the required ones that matched nothing
                if (loop.checksEmpty && count >= loop.min && marks_[instr.a] == pos_) {
                    ok = false;
                    break;
                }
                push(kCounter, instr.a, count);
                if (count != kRegexUnbounded - 1) counters_[instr.a] = count + 1;
                pc = loop.head;
                break;
            }
            case RegexOp::GreedyRun: {
                const RegexLoop& loop = program_.loops[instr.a];
                const RegexInstr& one = code[pc + 1];
                uint32_t count = 0;
                size_t floor = pos_;
                while (loop.max == kRegexUnbounded || count < loop.max) {
                    const size_t before = pos_;
                    char32_t c;
                    if (!next(c) || !matchesOne(one, c)) {
                        pos_ = before;
                        break;
                    }
                    if (++count == loop.min) floor = pos_;
                }
                steps_ += count;
                if (count < loop.min) {
                    ok = false;
                    break;
                }
                if (pos_ > floor) push(kRun, pc, static_cast<uint32_t>(pos_), static_cast<uint32_t>(floor));
                pc += 2;
                break;
            }
            case RegexOp::Look: {
                const size_t mark = stack_.size();
                const size_t saved = pos_;
                if (lookDepth_ >= kMaxLookDepth) throw RegexBudgetExceeded();
                ++lookDepth_;
                const bool found = run(pc + 1, mark);
                --lookDepth_;
                if (instr.flags & kNegative) {
                    if (found) {
                        // Nothing a negative lookaround matched is kept
                        while (stack_.size() > mark) {
                            const Entry& entry = stack_.back();
                            if (entry.tag == kSlot) slots_[entry.a] = static_cast<int32_t>(entry.b);
                            else if (entry.tag == kCounter) counters_[entry.a] = entry.b;
                            else if (entry.tag == kMark) marks_[entry.a] = entry.b;
                            stack_.pop_back();
                        }
                        ok = false;
                    }
                } else if (!found) {
                    ok = false;
                } else {
                    // The body is not entered again; its writes stay undoable
                    size_t kept = mark;
                    for (size_t i = mark; i < stack_.size(); ++i) {
                        if (stack_[i].tag != kChoice && stack_[i].tag != kRun) stack_[kept++] = stack_[i];
                    }
                    stack_.resize(kept);
                }
                pos_ = saved;
                pc = instr.a;
                break;
            }
            case RegexOp::LookEnd:
            case RegexOp::Match:
                return true;
            case RegexOp::Fail:
            default:
                ok = false;
                break;
        }
        if (!ok && !backtrack(base, pc)) return false;
    }
}

} // namespace Zepra::Regex
