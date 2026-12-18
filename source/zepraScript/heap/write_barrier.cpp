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
        if (cell && cell->heap_ == this && !cell->gcMarked_) keptUntilOld_.push_back(cell);
    }
}

void CellHeap::forget(const GCCell* cell) {
    if (cell->gcRemembered_) {
        cell->gcRemembered_ = false;
        remembered_.erase(cell);
    }
}

void GCCell::gcWriteSlow(const GCCell* target) const {
    // Only a young target has to be found through its holder; a cell no heap
    // knows is never freed
    if (!target || !target->heap_ || target->gcMarked_) return;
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
