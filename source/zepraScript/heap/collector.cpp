// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file collector.cpp
 * @brief A collection: mark, weak step, sweep; and freeing closed realms
 */

#include "heap/heap_internal.hpp"

namespace Zepra::Runtime {

namespace {
using Clock = std::chrono::steady_clock;
double msSince(Clock::time_point t) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}
} // namespace

void CellHeap::check(bool major) {
    // A full mark of its own: every cell it reaches must have been marked by
    // the collection, or the collection would free it
    std::unordered_set<const GCCell*> seen;
    Tracer tracer;
    tracer.checkSeen_ = &seen;
    tracer.major_ = major;
    tracer.epoch_ = epoch_;
    traceRegisteredRoots(tracer);
    tracer.drain();
}

// Unlinks a dead cell: from here no heap knows it
void CellHeap::doom(GCCell* c, Collection& result) {
    takeOff(c);
    forget(c);
    if (c->gcWeakHolder_) {
        weakHolders_.erase(c);
        c->gcWeakHolder_ = false;
    }
    c->heap_ = nullptr;
    --count_;
    bytes_ -= c->gcSize_;
    result.sweptBytes += c->gcSize_;
    sweptBytes_ += c->gcSize_;
    doomed_.push_back({c, dynamic_cast<void*>(c), c->gcAlignLog2_});
}

void CellHeap::minorLocked(Collection& result) {
    Tracer tracer;
    tracer.heap_ = this;
    traceRegisteredRoots(tracer);
    // No old holder of these is seen
    for (const GCCell* c : keptUntilOld_) tracer.cell(c);
    keptUntilOld_.clear();
    // The old cells written since the last collection
    result.remembered = remembered_.size();
    for (const GCCell* c : remembered_) tracer.scan(c);
    tracer.drain();
    if (check_) check(false);
    // Weak step: live cells drop entries whose cell is about to be freed.
    // A minor frees only young cells, and an old holder given a young one
    // (weakly too) since the last collection is remembered: the young
    // holders and those are enough.
    WeakSweep weak;
    for (GCCell* c : tracer.youngWeak_) c->sweepWeak(weak);
    for (const GCCell* c : remembered_) {
        if (c->gcWeakHolder_ && c->gcMarked_) const_cast<GCCell*>(c)->sweepWeak(weak);
    }
    for (const GCCell* m : tracer.markedByValue_) const_cast<GCCell*>(m)->sweepWeak(weak);

    // Every young cell is about to be old: nothing old holds a young one
    for (const GCCell* c : remembered_) c->gcRemembered_ = false;
    remembered_.clear();

    // Sweep: unlink the dead; the young that survive become old. A major
    // that is marking in steps has not seen them: they are marked and queued.
    for (GCCell* c = heads_[Young]; c;) {
        GCCell* next = c->gcNext_;
        ++result.cells;
        if (c->gcMarked_) {
            takeOff(c);
            pushOn(c, Old);
            c->gcEpoch_ = epoch_;
            if (marking_) {
                c->gcQueued_ = true;
                major_.worklist_.push_back(c);
            }
        } else {
            doom(c, result);
        }
        c = next;
    }
    for (const GCCell* m : tracer.markedByValue_) m->gcMarked_ = false;
    // The young weak holders are old now
    for (GCCell* c : tracer.youngWeak_) {
        if (!c->gcWeakHolder_) {
            c->gcWeakHolder_ = true;
            weakHolders_.insert(c);
        }
    }
    allocatedSince_ = 0;
}

// The final step of a major: what its steps have not reached is marked in
// this pause (everything, when it had none), then the weak step and the sweep
void CellHeap::majorFinalLocked(Collection& result) {
    const auto t0 = Clock::now();
    Tracer& tracer = major_;
    tracer.oldOnly_ = false;
    traceRegisteredRoots(tracer);
    result.remembered = remembered_.size();
    if (majorSteps_ != 0) {
        // Their old holders may have been traced by a step, which leaves
        // young cells alone. In one pause the marking finds the holders.
        for (const GCCell* c : keptUntilOld_) tracer.cell(c);
        // Old cells a step traced may hold young cells since (they are
        // remembered), and a step left the WeakMap entries: traced again
        for (const GCCell* c : remembered_) {
            if (c->gcEpoch_ == epoch_) tracer.worklist_.push_back(c);
        }
        for (GCCell* c : weakHolders_) {
            if (c->gcEpoch_ == epoch_) tracer.worklist_.push_back(c);
        }
    }
    keptUntilOld_.clear();
    const auto t1 = Clock::now();
    const size_t queued = tracer.worklist_.size();
    tracer.drain();
    const auto t2 = Clock::now();
    if (check_) check(true);
    const auto t3 = Clock::now();

    // Weak step: live cells drop entries whose cell is about to be freed
    WeakSweep weak;
    weak.major_ = true;
    weak.epoch_ = epoch_;
    for (GCCell* c : tracer.youngWeak_) c->sweepWeak(weak);
    for (GCCell* c : weakHolders_) {
        if (c->gcEpoch_ == epoch_) c->sweepWeak(weak);
    }
    for (const GCCell* m : tracer.markedByValue_) const_cast<GCCell*>(m)->sweepWeak(weak);

    for (const GCCell* c : remembered_) c->gcRemembered_ = false;
    remembered_.clear();
    const auto t4 = Clock::now();

    // Sweep: the young that were reached become old; old cells this major
    // did not reach are dead
    GCCell* old = heads_[Old];
    for (GCCell* c = heads_[Young]; c;) {
        GCCell* next = c->gcNext_;
        ++result.cells;
        if (c->gcMarked_) {
            takeOff(c);
            pushOn(c, Old);
            c->gcEpoch_ = epoch_;
        } else {
            doom(c, result);
        }
        c = next;
    }
    for (GCCell* c = old; c;) {
        GCCell* next = c->gcNext_;
        ++result.cells;
        if (c->gcEpoch_ != epoch_) doom(c, result);
        c = next;
    }
    for (const GCCell* m : tracer.markedByValue_) m->gcMarked_ = false;
    for (GCCell* c : tracer.youngWeak_) {
        if (!c->gcWeakHolder_) {
            c->gcWeakHolder_ = true;
            weakHolders_.insert(c);
        }
    }
    tracer.markedByValue_.clear();
    tracer.youngWeak_.clear();
    std::vector<const GCCell*>().swap(tracer.worklist_);

    result.steps = majorSteps_;
    result.stepMilliseconds = majorStepMs_;
    marking_ = false;
    epochsInUse_ = 1;  // every old cell carries this major's epoch
    deadQueued_.clear();
    allocatedSince_ = 0;
    allocatedSinceMajor_ = 0;
    trigger_ = std::max(kMinTriggerBytes, bytes_ / 2);
    needMajor_ = false;
    if (realmClosed_) {
        // Any marking from before the realm closed was dropped then
        realmClosed_ = false;
        realmFinalizing_ = true;
    }
    if (envNumber("ZEPRA_GC_LOG", 0) > 1) {
        using M = std::chrono::duration<double, std::milli>;
        std::fprintf(stderr, "[GC phases] major: %zu steps %.2f ms before; roots %.2f (%zu queued), "
                     "mark %.2f, weak %.2f, sweep %.2f ms; %zu old, %zu weak holders\n",
                     majorSteps_, majorStepMs_, M(t1 - t0).count(), queued, M(t2 - t1).count(),
                     M(t4 - t3).count(), msSince(t4), listCount_[Old], weakHolders_.size());
    }
}

CellHeap::Collection CellHeap::collect(Kind kind, bool deferFinalize) {
    return run(kind, deferFinalize, /*finishMarking=*/false);
}

CellHeap::Collection CellHeap::finishMajor(bool deferFinalize) {
    return run(Kind::Major, deferFinalize, /*finishMarking=*/true);
}

CellHeap::Collection CellHeap::run(Kind kind, bool deferFinalize, bool finishMarking) {
    auto started = Clock::now();
    // What an earlier collection left is finished first: dead memory waits
    // one collection at most
    finalizeAll();
    double leftoverMs = msSince(started);
    started = Clock::now();
    Collection result;
    const size_t doomedBefore = doomed_.size();  // 0: finalizeAll ran
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (needMajor_ || !minor_) kind = Kind::Major;
        result.kind = kind;
        if (kind == Kind::Major) {
            // Marking done in steps is kept only by finishMajor, and only
            // while no store went into a cell whose holder is unknown
            if (marking_ && (!finishMarking || needMajor_ || major_.sawByValueWeak_)) {
                abandonMajorLocked();
            }
            if (!marking_) beginMajorLocked();
            majorFinalLocked(result);
        } else {
            minorLocked(result);
        }
        result.swept = doomed_.size() - doomedBefore;
        ++collections_;
    }
    if (result.kind == Kind::Major && afterMajor_) afterMajor_();
    auto marked = Clock::now();

    // Finalize all, then free all: a destructor may read another dead cell.
    // Deferred, finalizeSome does both in slices at the next safepoints.
    result.deferred = deferFinalize && result.swept != 0;
    if (!deferFinalize) finalizeAll();

    auto done = Clock::now();
    using Ms = std::chrono::duration<double, std::milli>;
    result.markMilliseconds = Ms(marked - started).count();
    result.finalizeMilliseconds = leftoverMs + Ms(done - marked).count();
    result.milliseconds = leftoverMs + Ms(done - started).count();
    if (envNumber("ZEPRA_GC_LOG", 0)) {
        char steps[64] = "";
        if (result.steps != 0) {
            std::snprintf(steps, sizeof steps, ", %zu steps %.2f ms before", result.steps,
                          result.stepMilliseconds);
        }
        std::fprintf(stderr, "[GC] freed %zu of %zu cells (%zu KB) in %.2f ms "
                     "(%s, mark %.2f, finalize %.2f%s, %zu remembered%s), %zu KB live, "
                     "next at +%zu KB\n",
                     result.swept, result.cells, result.sweptBytes / 1024, result.milliseconds,
                     kindLabel(result.kind), result.markMilliseconds, result.finalizeMilliseconds,
                     result.deferred ? " then deferred" : "",
                     result.remembered, steps, bytes_ / 1024, trigger_ / 1024);
    }
    return result;
}

bool CellHeap::collectClosedRealms(double budgetMs, bool* freed, double markMs) {
    if (freed) *freed = false;
    if (!freeing_) return true;
    if (held()) return false;   // once it is let go
    if (realmClosed_) {
        if (verifyMode()) {  // it never frees
            collectForVerify();
            realmClosed_ = false;
            return true;
        }
        // The final step clears realmClosed_ and sets realmFinalizing_
        if (!canMarkInSteps()) {
            collect(Kind::Major, /*deferFinalize=*/true);
            return false;
        }
        // No later major may come for this realm, so its marking must keep
        // nothing extra: first a minor, so no young cell is kept for its
        // unknown holders (keepUntilOld), then every destructor left, since
        // they may drop roots
        if (!marking_ && !realmNurseryDone_) {
            realmNurseryDone_ = true;
            collect(Kind::Minor, /*deferFinalize=*/true);
        }
        if (!finalizeSome(budgetMs)) return false;
        if (startMajor() && markSome(std::max(budgetMs, markMs))) finishMajor(/*deferFinalize=*/true);
        return false;
    }
    if (!realmFinalizing_) return true;
    if (!finalizeSome(budgetMs)) return false;
    realmFinalizing_ = false;
    if (freed) *freed = true;
    return true;
}
} // namespace Zepra::Runtime
