// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file finalizer.cpp
 * @brief Running dead cells' destructors and freeing them, in time slices
 */

#include "heap/cell_blocks.hpp"
#include "heap/heap_internal.hpp"

namespace Zepra::Runtime {

bool CellHeap::finalizeSome(double budgetMs) {
    if (doomedFreed_ == doomed_.size()) return true;
    if (finalizing_) return false;  // a destructor got here
    finalizing_ = true;
    using Clock = std::chrono::steady_clock;
    const auto started = Clock::now();
    size_t n = 0;
    auto over = [&] {
        return (++n & 255) == 0 &&
               std::chrono::duration<double, std::milli>(Clock::now() - started).count() >= budgetMs;
    };
    // Every destructor runs before any memory is freed: one may read another dead cell
    while (doomedFinalized_ < doomed_.size()) {
        doomed_[doomedFinalized_++].cell->~GCCell();
        if (over()) {
            finalizing_ = false;
            return false;
        }
    }
    while (doomedFreed_ < doomed_.size()) {
        const Doomed& d = doomed_[doomedFreed_++];
        if (d.alignLog2) ::operator delete(d.start, std::align_val_t{size_t{1} << d.alignLog2});
        else if (!CellBlocks::release(d.start)) ::operator delete(d.start);
        ++freedCells_;
        if (over()) {
            finalizing_ = false;
            return false;
        }
    }
    // Minors reuse the list; one huge collection, or the last page of a
    // closed tab, must not keep its memory (`= {}` would)
    if (doomed_.capacity() > kDoomedKept || realmFinalizing_) std::vector<Doomed>().swap(doomed_);
    else doomed_.clear();
    doomedFinalized_ = doomedFreed_ = 0;
    finalizing_ = false;
    return true;
}

void CellHeap::releaseSpareMemory() {
    if (doomed_.empty() && !finalizing_) std::vector<Doomed>().swap(doomed_);
}

} // namespace Zepra::Runtime
