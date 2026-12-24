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

    /// Whether this marking has reached `cell` so far. For roots with edges
    /// no write barrier sees (DOM trees); isGCOld() does not say it, since an
    /// old cell keeps its mark bit during a major.
    bool hasReached(const GCCell* cell) const { return cell && reached(cell); }

private:
    friend class CellHeap;
    Tracer() = default;
    void drain();
    /// Marks for about `budgetMs`; true once nothing is left to trace
    bool drainFor(double budgetMs);
    void traceOne(const GCCell* c);
    void traceByValue();
    bool reached(const GCCell* c) const;
    bool survives(const GCCell* c) const;
    void checkCell(const GCCell* c);
    void majorCell(const GCCell* c);
    void scan(const GCCell* c);  // traces an old cell again (remembered)

    CellHeap* heap_ = nullptr;   // a collection's: keeps the remembered set

    // A major collection's marking (heap.hpp, "Marking in steps"): old
    // cells are marked with the collection's epoch. In a step before the
    // final one (`oldOnly_`) young cells are left alone and cells by value
    // are traced before the step ends, so the worklist that lasts between
    // steps holds old cells only.
    bool major_ = false;
    bool oldOnly_ = false;
    uint8_t epoch_ = 0;
    bool sawByValueWeak_ = false;  // a step reached a weak holder that no heap knows
    std::vector<const GCCell*> byValueWork_;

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
