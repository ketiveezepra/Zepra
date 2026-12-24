// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file write_barrier.cpp
 * @brief The write barrier's slow path and the remembered set
 */

#include "heap/heap_internal.hpp"
#include "runtime/objects/value.hpp"

namespace Zepra::Runtime {

void CellHeap::remember(const GCCell* cell) {
    if (cell->gcRemembered_) return;
    cell->gcRemembered_ = true;
    remembered_.insert(cell);
}

void CellHeap::keepUntilOld(const std::vector<Value>& values) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const Value& value : values) {
        const GCCell* cell = cellOf(value);
        if (!cell || cell->heap_ != this) continue;
        if (!cell->gcMarked_) {
            keptUntilOld_.push_back(cell);
        } else if (marking_ && cell->gcEpoch_ != epoch_) {
            // Old already, and the major in progress may have traced its holders
            cell->gcEpoch_ = epoch_;
            cell->gcQueued_ = true;
            major_.worklist_.push_back(cell);
        }
    }
}

void CellHeap::forget(const GCCell* cell) {
    if (cell->gcRemembered_) {
        cell->gcRemembered_ = false;
        remembered_.erase(cell);
    }
}

void GCCell::gcWriteSlow(const GCCell* target) const {
    // A cell no heap knows is never freed
    if (!target || !target->heap_) return;
    if (target->gcMarked_) {
        // An old target is found by a minor without its holder. A major that
        // marks in steps may have traced the holder already: the target is
        // marked now (heap.hpp, "Marking in steps").
        CellHeap& heap = *target->heap_;
        if (heap.marking_ && target->gcEpoch_ != heap.epoch_) heap.markFromBarrier(target);
        return;
    }
    if (!heap_) {
        // A cell by value (or swept): whoever holds it is unknown, so the next
        // collection traces everything
        if (gcSwept_) return;
        CellHeap& heap = *target->heap_;
        std::lock_guard<std::mutex> lock(heap.mutex_);
        ++heap.byValueWrites_;
        heap.needMajor_ = true;
        return;
    }
    if (gcRemembered_) return;
    std::lock_guard<std::mutex> lock(heap_->mutex_);
    heap_->remember(this);
}

void GCCell::gcWriteSlow(const Value& target) const {
    gcWriteSlow(cellOf(target));
}
} // namespace Zepra::Runtime
