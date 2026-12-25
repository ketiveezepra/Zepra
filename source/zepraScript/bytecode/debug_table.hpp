#pragma once

// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file debug_table.hpp
 * @brief What a debugger needs to know about a chunk: where its statements
 *        start and which locals hold which names, by code offset
 */

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Zepra::Bytecode {

/**
 * @brief A chunk's debug information, as a compact byte stream
 *
 * The compiler appends events in code order; nothing reads them until a
 * debugger decodes them, so scripts pay for the bytes only (about one per
 * local that goes out of scope, three per statement).
 *
 * Each event is a varint, (code offset since the last event) * 8 + kind,
 * then its data.
 */
class DebugTable {
public:
    enum class Kind : uint8_t {
        Local,      ///< the next slot holds this name: length, bytes
        Hidden,     ///< the next slot is a compiler temporary
        Pop,        ///< the last slot is gone
        Statement,  ///< a statement starts here: line since the last one, zigzag
        Point,      ///< so does a part of one that runs again (a loop's test): line
        Upvalue,    ///< the next captured variable's name: length, bytes
        Copy,       ///< a finally block's code, once for each way into it, starts
    };
    struct Event {
        Kind kind;
        uint32_t offset;
        uint32_t line;          ///< Statement and Point
        std::string_view name;  ///< Local and Upvalue
    };

    void add(Kind kind, size_t offset);
    void addName(Kind kind, size_t offset, std::string_view name);
    void addLine(Kind kind, size_t offset, uint32_t line);
    void finish() { bytes_.shrink_to_fit(); }
    size_t memoryBytes() const { return bytes_.capacity(); }

    /// Reads the events in order: `for (Reader r = table.read(); r.next(event);)`
    class Reader {
    public:
        explicit Reader(const std::vector<uint8_t>& bytes) : at_(bytes.data()), end_(bytes.data() + bytes.size()) {}
        bool next(Event& event);
    private:
        uint32_t varint();
        const uint8_t* at_;
        const uint8_t* end_;
        uint32_t offset_ = 0, line_ = 0;
    };
    Reader read() const { return Reader(bytes_); }

    /// Where execution can stop
    struct Stop {
        uint32_t offset;
        uint32_t line;
        bool breakable;   ///< a breakpoint on `line` stops here (else only a step does)
    };
    /// In code order. A line's breakpoint stops at the first statement on
    /// it, or at a loop's test or update when no statement starts there.
    std::vector<Stop> stops() const;

    /// The name in each slot when the instruction at `offset` runs ("" for a temporary)
    std::vector<std::string> localsAt(size_t offset) const;
    /// The captured variables' names, in the closure's order
    std::vector<std::string> upvalueNames() const;

private:
    void varint(uint32_t value);
    std::vector<uint8_t> bytes_;
    uint32_t lastOffset_ = 0, lastLine_ = 0;
};

} // namespace Zepra::Bytecode
