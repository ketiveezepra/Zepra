#pragma once

// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file tracer.hpp
 * @brief Tracer: what a cell's trace() hands the cells and values it holds to
 */

#include "heap/cell.hpp"

#include <unordered_set>
#include <utility>
#include <vector>

namespace Zepra::Runtime {

class RootSource;

/**
 * @brief Marks the cells reachable from what it is given
 *
 * trace() overrides hand it every cell and value they hold. Marking uses a
 * worklist, so a long chain of objects never recurses deeply.
 */
class Tracer {
public:
    void cell(const GCCell* cell);
    void value(const Value& value);

    template<typename Values>
    void values(const Values& values) {
        for (const auto& v : values) value(v);
    }
    template<typename Map>
    void mapValues(const Map& map) {
        for (const auto& entry : map) value(entry.second);
    }
    template<typename Cells>
    void cells(const Cells& cells) {
        for (const auto* c : cells) cell(c);
    }

    /// A WeakMap entry: `value` is reached only once `key` is reached
    void ephemeron(const GCCell* key, const Value& value);

private:
    friend class CellHeap;
    Tracer() = default;
    void drain();
    bool reached(const GCCell* c) const;
    void checkCell(const GCCell* c);
    void scan(const GCCell* c);  // traces an old cell again (remembered)

    CellHeap* heap_ = nullptr;   // a collection's: keeps the remembered set

    // Check mode (ZEPRA_GC_CHECK=1): a full mark into its own set that
    // aborts on a cell the collection's own mark missed
    std::unordered_set<const GCCell*>* checkSeen_ = nullptr;

    std::vector<const GCCell*> worklist_;
    std::vector<const GCCell*> markedByValue_;  // unregistered cells, unmarked afterwards
    std::vector<GCCell*> youngWeak_;  // young cells it traced that hold weak entries
    std::vector<std::pair<const GCCell*, const Value*>> ephemerons_;  // keys not reached yet
    const GCCell* tracing_ = nullptr;      // whose trace() is running (verify reports)
    const RootSource* rootTracing_ = nullptr;
};
} // namespace Zepra::Runtime
