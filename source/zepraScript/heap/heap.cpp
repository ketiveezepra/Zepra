// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file heap.cpp
 * @brief CellHeap: the cell lists, counters, and when a collection is due
 */

#include "heap/heap_internal.hpp"

#include <algorithm>

namespace Zepra::Runtime {

CellHeap& CellHeap::current() {
    // Never destroyed: cells may unregister during exit or after the thread ends
    thread_local CellHeap* heap = [] {
        auto* h = new CellHeap();
        const char* gc = std::getenv("ZEPRA_GC");
        h->freeing_ = !(gc && std::strcmp(gc, "0") == 0);
        const char* minor = std::getenv("ZEPRA_GC_MINOR");
        h->minor_ = !(minor && std::strcmp(minor, "0") == 0);
        const char* safepoints = std::getenv("ZEPRA_GC_SAFEPOINTS");
        h->safepoints_on_ = !(safepoints && std::strcmp(safepoints, "0") == 0);
        const char* incremental = std::getenv("ZEPRA_GC_INCREMENTAL");
        h->incremental_ = !(incremental && std::strcmp(incremental, "0") == 0);
        const char* check = std::getenv("ZEPRA_GC_CHECK");
        h->check_ = check && *check && std::strcmp(check, "0") != 0;
        return h;
    }();
    return *heap;
}

void CellHeap::pushOn(GCCell* cell, List list) {
    cell->gcList_ = list;
    cell->gcPrev_ = nullptr;
    cell->gcNext_ = heads_[list];
    if (heads_[list]) heads_[list]->gcPrev_ = cell;
    heads_[list] = cell;
    ++listCount_[list];
}

void CellHeap::takeOff(GCCell* cell) {
    if (cell->gcPrev_) cell->gcPrev_->gcNext_ = cell->gcNext_;
    else heads_[cell->gcList_] = cell->gcNext_;
    if (cell->gcNext_) cell->gcNext_->gcPrev_ = cell->gcPrev_;
    cell->gcPrev_ = cell->gcNext_ = nullptr;
    --listCount_[cell->gcList_];
}

void CellHeap::link(GCCell* cell, size_t size) {
    std::lock_guard<std::mutex> lock(mutex_);
    cell->heap_ = this;
    cell->gcSize_ = static_cast<uint32_t>(std::min<size_t>(size, UINT32_MAX));
    pushOn(cell, Young);
    ++count_;
    countAllocated(cell->gcSize_);
}

void CellHeap::countAllocated(size_t bytes) {
    bytes_ += bytes;
    allocatedSince_ += bytes;
    allocatedTotal_ += bytes;
    allocatedSinceMajor_ += bytes;
    if (bytes_ > peakBytes_) peakBytes_ = bytes_;
}

// Kept in the cell's size, so a sweep takes both away without asking the cell
void CellHeap::addOwned(const GCCell* cell, size_t bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto counted = static_cast<uint32_t>(std::min<size_t>(bytes, UINT32_MAX - cell->gcSize_));
    cell->gcSize_ += counted;
    countAllocated(counted);
}

void GCCell::gcAddOwnedSlow(size_t bytes) const { heap_->addOwned(this, bytes); }

void CellHeap::unlink(GCCell* cell) {
    std::lock_guard<std::mutex> lock(mutex_);
    takeOff(cell);
    forget(cell);
    if (cell->gcWeakHolder_) {
        weakHolders_.erase(cell);
        cell->gcWeakHolder_ = false;
    }
    if (cell->gcQueued_) {
        // Its owner destroys it while a major's worklist holds it
        ++deadQueued_[cell];
        cell->gcQueued_ = false;
    }
    cell->heap_ = nullptr;
    --count_;
    bytes_ -= cell->gcSize_;
}

void CellHeap::unstick() {
    if (marking_) abandonMajorLocked();
    forEachCell([](GCCell* c) { c->gcMarked_ = false; });
    needMajor_ = true;
}

const char* CellHeap::kindLabel(Kind kind) {
    switch (kind) {
    case Kind::Minor: return "minor";
    case Kind::Major: return "major";
    }
    return "?";
}

size_t CellHeap::cellCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return count_;
}

size_t CellHeap::bytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return bytes_;
}

bool CellHeap::contains(const GCCell* cell) const {
    if (!cell) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    for (const GCCell* head : heads_) {
        for (const GCCell* c = head; c; c = c->gcNext_) {
            if (c == cell) return true;
        }
    }
    return false;
}

bool CellHeap::verifyMode() {
    static const bool on = envNumber("ZEPRA_GC_VERIFY", 0) != 0;
    return on;
}

unsigned CellHeap::stressInterval() {
    static const unsigned n = envNumber("ZEPRA_GC_STRESS", 0);
    return n;
}

void CellHeap::taskBoundary() { boundary(false); }

// At a safepoint the task goes on, and its next safepoints run the dead
// cells' destructors in slices; between tasks they run at once, since a
// task may be followed only by jobs, which have no safepoints
void CellHeap::boundary(bool atSafepoint) {
    if (held()) return;
    unsigned every = stressInterval();
    if (verifyMode()) {
        if (every != 0 && ++boundaries_ % every == 0) collectForVerify();
        return;
    }
    if (!freeing_) return;
    finalizeSome();
    if (every != 0) {
        if (++boundaries_ % every != 0) return;
        bool major = (boundaries_ / every) % 4 == 0;
        if (marking_) {
            // A minor in the middle of the major, then a short step of it;
            // the final step after a few, so every stressed major ends
            collect(Kind::Minor, atSafepoint);
            if (!marking_ || !stepsAtBoundaries_) return;
            if (markSome(++stressSteps_ >= kStressMarkSteps ? 1e18 : 0.2)) finishMajor(atSafepoint);
        } else if (major && stepsAtBoundaries_ && startMajor()) {
            collect(Kind::Minor, atSafepoint);
        } else {
            collect(major || !minor_ ? Kind::Major : Kind::Minor, atSafepoint);
        }
        return;
    }
    if (marking_) {
        // Minor collections go on while a major marks in steps. The two are
        // not one pause, unless the last boundary was a minor too: large
        // strings fill the nursery at every one, and the major must go on.
        const bool minor = allocatedSince_ >= kNurseryBytes && !needMajor_;
        if (minor) collect(Kind::Minor, atSafepoint);
        const bool step = !minor || stepSkipped_;
        stepSkipped_ = !step;
        if (marking_ && stepsAtBoundaries_ && step) advanceMajor(atSafepoint, kMarkSliceMs);
        return;
    }
    if (allocatedSinceMajor_ >= trigger_) {
        if (stepsAtBoundaries_ && startMajor()) {
            // A full nursery is collected now, as ever; the marking starts
            // at the next boundary, so the two are not one pause
            if (allocatedSince_ >= kNurseryBytes) collect(Kind::Minor, atSafepoint);
            else advanceMajor(atSafepoint, kMarkSliceMs);
        } else {
            collect(Kind::Major, atSafepoint);
        }
    } else if (minor_ && allocatedSince_ >= kNurseryBytes) {
        collect(Kind::Minor, atSafepoint);
    }
}

bool CellHeap::collectWhenIdle(double budgetMs) {
    if (held() || !freeing_ || verifyMode() || stressInterval() != 0) return false;
    if (marking_ && budgetMs > 0) {
        advanceMajor(true, budgetMs);
        return true;
    }
    if (allocatedSinceMajor_ < std::max(kMinTriggerBytes, trigger_ / 4)) return false;
    if (budgetMs > 0 && startMajor()) advanceMajor(true, budgetMs);
    else collect(Kind::Major, true);
    return true;
}

void CellHeap::safepoint() {
    if (stressInterval() != 0 && ++safepoints_ % kStressSafepoints != 0) {
        if (freeing_ && !verifyMode()) finalizeSome();
        return;
    }
    boundary(true);
}
} // namespace Zepra::Runtime
