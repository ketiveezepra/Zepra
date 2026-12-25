// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file debug_table.cpp
 * @brief Writing and reading a chunk's debug information
 */

#include "bytecode/debug_table.hpp"

#include <algorithm>
#include <unordered_set>

namespace Zepra::Bytecode {

namespace {
bool hasName(DebugTable::Kind kind) { return kind == DebugTable::Kind::Local || kind == DebugTable::Kind::Upvalue; }
bool hasLine(DebugTable::Kind kind) { return kind == DebugTable::Kind::Statement || kind == DebugTable::Kind::Point; }
}  // namespace

void DebugTable::varint(uint32_t value) {
    while (value >= 0x80) {
        bytes_.push_back(static_cast<uint8_t>(value | 0x80));
        value >>= 7;
    }
    bytes_.push_back(static_cast<uint8_t>(value));
}

void DebugTable::add(Kind kind, size_t offset) {
    // Code offsets past 2^29 (a 512 MB function) would not fit: their events
    // pile up at the end, where a debugger finds nothing to stop at
    const uint32_t delta = std::min(static_cast<uint32_t>(offset) - lastOffset_, 0x1FFFFFFFu);
    lastOffset_ += delta;
    varint(delta << 3 | static_cast<uint32_t>(kind));
}

void DebugTable::addName(Kind kind, size_t offset, std::string_view name) {
    add(kind, offset);
    varint(static_cast<uint32_t>(name.size()));
    bytes_.insert(bytes_.end(), name.begin(), name.end());
}

void DebugTable::addLine(Kind kind, size_t offset, uint32_t line) {
    add(kind, offset);
    const auto delta = static_cast<int32_t>(line - lastLine_);
    varint(static_cast<uint32_t>(delta) << 1 ^ static_cast<uint32_t>(delta >> 31));
    lastLine_ = line;
}

uint32_t DebugTable::Reader::varint() {
    uint32_t value = 0;
    for (int shift = 0; at_ < end_ && shift < 35; shift += 7) {
        const uint8_t byte = *at_++;
        value |= static_cast<uint32_t>(byte & 0x7F) << shift;
        if (byte < 0x80) break;
    }
    return value;
}

bool DebugTable::Reader::next(Event& event) {
    if (at_ >= end_) return false;
    const uint32_t head = varint();
    offset_ += head >> 3;
    event = {static_cast<Kind>(head & 7), offset_, 0, {}};
    if (hasName(event.kind)) {
        const size_t length = std::min<size_t>(varint(), static_cast<size_t>(end_ - at_));
        event.name = std::string_view(reinterpret_cast<const char*>(at_), length);
        at_ += length;
    } else if (hasLine(event.kind)) {
        const uint32_t zigzag = varint();
        line_ += zigzag >> 1 ^ (0u - (zigzag & 1));
        event.line = line_;
    }
    return true;
}

std::vector<DebugTable::Stop> DebugTable::stops() const {
    struct Found {
        Stop stop;
        bool copy;   // the first in a copy: first on its line whatever came before
    };
    std::vector<Found> found;
    std::unordered_set<uint32_t> statementLines;
    bool copy = false;
    Event event;
    for (Reader reader = read(); reader.next(event);) {
        if (event.kind == Kind::Copy) copy = true;
        if (!hasLine(event.kind)) continue;
        // One that made no code gives way to what follows it
        if (!found.empty() && found.back().stop.offset == event.offset) {
            copy = copy || found.back().copy;
            found.pop_back();
        }
        found.push_back({{event.offset, event.line, event.kind == Kind::Statement}, copy});
        copy = false;
    }
    for (const Found& at : found) {
        if (at.stop.breakable) statementLines.insert(at.stop.line);
    }
    std::vector<Stop> stops;
    stops.reserve(found.size());
    uint32_t previous = 0;
    for (const Found& at : found) {
        Stop stop = at.stop;
        const bool first = at.copy || stop.line != previous;
        previous = stop.line;
        stop.breakable = first && (stop.breakable || statementLines.count(stop.line) == 0);
        stops.push_back(stop);
    }
    return stops;
}

std::vector<std::string> DebugTable::localsAt(size_t offset) const {
    std::vector<std::string> names;
    Event event;
    for (Reader reader = read(); reader.next(event) && event.offset <= offset;) {
        if (event.kind == Kind::Local) names.emplace_back(event.name);
        else if (event.kind == Kind::Hidden) names.emplace_back();
        else if (event.kind == Kind::Pop && !names.empty()) names.pop_back();
    }
    return names;
}

std::vector<std::string> DebugTable::upvalueNames() const {
    std::vector<std::string> names;
    Event event;
    for (Reader reader = read(); reader.next(event);) {
        if (event.kind == Kind::Upvalue) names.emplace_back(event.name);
    }
    return names;
}

} // namespace Zepra::Bytecode
