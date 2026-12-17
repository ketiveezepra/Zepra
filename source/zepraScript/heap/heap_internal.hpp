#pragma once

// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file heap_internal.hpp
 * @brief Shared by the heap's own .cpp files only; never include it elsewhere
 */

#include "heap/heap.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace Zepra::Runtime {

/// A cell's C++ class name without the namespace ("Object", "NodeWrapper")
std::string kindName(const GCCell& cell);

/// An environment variable as a number, or `fallback` when unset or empty
inline unsigned envNumber(const char* name, unsigned fallback) {
    const char* v = std::getenv(name);
    if (!v || !*v) return fallback;
    return static_cast<unsigned>(std::strtoul(v, nullptr, 10));
}

template<typename F>
inline void CellHeap::forEachCell(F&& f) {
    for (GCCell* head : heads_) {
        for (GCCell* c = head; c;) {
            GCCell* next = c->gcNext_;  // f may move c to another list
            f(c);
            c = next;
        }
    }
}
} // namespace Zepra::Runtime
