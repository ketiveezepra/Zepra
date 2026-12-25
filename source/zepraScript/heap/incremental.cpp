// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file incremental.cpp
 * @brief A major collection that marks in steps: start, step, when one is due
 *
 * The invariant is in heap.hpp ("Marking in steps"); the final step is
 * majorFinalLocked in collector.cpp.
 */

#include "heap/heap_internal.hpp"

namespace Zepra::Runtime {

namespace {
double nowMs() {
    return std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
} // namespace

bool CellHeap::canMarkInSteps() const {
    return incremental_ && minor_ && freeing_ && !needMajor_ && !verifyMode();
}

void CellHeap::beginMajorLocked() {
    // An old cell is marked when its epoch is the heap's, so the new epoch
    // must be one no cell carries. A finished major leaves one epoch in use,
    // a dropped one adds its own.
    if (epochsInUse_ >= 255) {
        forEachCell([this](GCCell* c) { c->gcEpoch_ = epoch_; });
        epochsInUse_ = 1;
    }
    ++epoch_;
    ++epochsInUse_;
    major_.heap_ = this;
    major_.major_ = true;
    major_.epoch_ = epoch_;
    major_.oldOnly_ = true;
    major_.sawByValueWeak_ = false;
    marking_ = true;
    rootsTraced_ = false;
    majorSteps_ = 0;
    majorStepMs_ = 0;
    stressSteps_ = 0;
    stepSkipped_ = false;
    majorStartBytes_ = bytes_;
    allocatedAtStep_ = allocatedTotal_;
    lastStepEndMs_ = 0;
}

void CellHeap::abandonMajorLocked() {
    for (const GCCell* c : major_.worklist_) {
        if (!takeDeadQueued(c)) c->gcQueued_ = false;
    }
    std::vector<const GCCell*>().swap(major_.worklist_);
    deadQueued_.clear();
    marking_ = false;
    ++abandonedMajors_;
    if (envNumber("ZEPRA_GC_LOG", 0) > 1) {
        std::fprintf(stderr, "[GC phases] major dropped after %zu steps, %.2f ms\n", majorSteps_,
                     majorStepMs_);
    }
}

bool CellHeap::takeDeadQueued(const GCCell* cell) {
    if (deadQueued_.empty()) return false;
    auto it = deadQueued_.find(cell);
    if (it == deadQueued_.end()) return false;
    if (--it->second == 0) deadQueued_.erase(it);
    return true;
}

void CellHeap::markFromBarrier(const GCCell* target) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!marking_ || target->gcEpoch_ == epoch_) return;
    target->gcEpoch_ = epoch_;
    target->gcQueued_ = true;
    major_.worklist_.push_back(target);
}

bool CellHeap::startMajor() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (marking_) return true;
    if (!canMarkInSteps()) return false;
    beginMajorLocked();
    return true;
}

bool CellHeap::markSomeLocked(double budgetMs) {
    const double started = nowMs();
    if (!rootsTraced_) {
        traceRegisteredRoots(major_);
        rootsTraced_ = true;
    }
    const bool done = major_.drainFor(budgetMs);
    // Cells by value were traced to the end: none is kept between steps
    for (const GCCell* m : major_.markedByValue_) m->gcMarked_ = false;
    major_.markedByValue_.clear();
    const double ms = nowMs() - started;
    ++majorSteps_;
    ++markSteps_;
    majorStepMs_ += ms;
    lastStepEndMs_ = started + ms;
    allocatedAtStep_ = allocatedTotal_;
    if (envNumber("ZEPRA_GC_LOG", 0)) {
        // The same shape as a collection's line: the sweep report reads the pause
        std::fprintf(stderr, "[GC] freed 0 of 0 cells (0 KB) in %.2f ms (major-mark, step %zu, "
                     "%zu queued), %zu KB live\n", ms, majorSteps_, major_.worklist_.size(),
                     bytes_ / 1024);
    }
    return done;
}

bool CellHeap::markSome(double budgetMs) {
    if (!marking_) return true;
    std::lock_guard<std::mutex> lock(mutex_);
    return markSomeLocked(budgetMs);
}

// A boundary or safepoint (or the idle host) with a major in progress: marks
// for a slice when one is due, and runs the final step once nothing is left
void CellHeap::advanceMajor(bool atSafepoint, double budgetMs) {
    // A store into a cell whose holder is unknown: in one pause, from nothing
    if (needMajor_ || major_.sawByValueWeak_) {
        collect(Kind::Major, atSafepoint);
        return;
    }
    // The heap grew by as much again as brought this major: finish now. (Not
    // by what was allocated: minors free large strings as fast as they come.)
    const bool overrun = bytes_ >= majorStartBytes_ + trigger_;
    if (!overrun && nowMs() - lastStepEndMs_ < budgetMs &&
        allocatedTotal_ - allocatedAtStep_ < kMarkStepBytes) {
        return;
    }
    bool done;
    double ms;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (rootsTraced_ && major_.worklist_.empty()) {
            done = true;
            ms = 0;
        } else {
            const double started = nowMs();
            done = markSomeLocked(overrun ? 1e18 : budgetMs);
            ms = nowMs() - started;
        }
    }
    // The final step right after a short slice, or at the next boundary; not
    // while destructors are left, which it would run in its pause
    if (done && (overrun || (ms < budgetMs / 2 && finalizeSome()))) finishMajor(atSafepoint);
}

void CellHeap::realmClosed() {
    std::lock_guard<std::mutex> lock(mutex_);
    realmClosed_ = true;
    realmNurseryDone_ = false;
    // What was marked for the closed realm must not keep its cells for
    // another cycle, and queued cells of it are not traced after it is gone
    if (marking_) abandonMajorLocked();
}
} // namespace Zepra::Runtime
