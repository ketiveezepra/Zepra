// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file collector.cpp
 * @brief A collection: mark, weak step, sweep; and freeing closed realms
 */

#include "heap/heap_internal.hpp"

namespace Zepra::Runtime {

void CellHeap::check() {
    // A full mark of its own: every cell it reaches must have been marked by
    // the collection, or the collection would free it
    std::unordered_set<const GCCell*> seen;
    Tracer tracer;
    tracer.checkSeen_ = &seen;
    traceRegisteredRoots(tracer);
    tracer.drain();
}

CellHeap::Collection CellHeap::collect(Kind kind, bool deferFinalize) {
    using Clock = std::chrono::steady_clock;
    auto started = Clock::now();
    // What an earlier collection left is finished first: dead memory waits
    // one collection at most
    finalizeAll();
    double leftoverMs = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
    started = Clock::now();
    Collection result;
    const size_t doomedBefore = doomed_.size();  // 0: finalizeAll ran
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (needMajor_ || !minor_) kind = Kind::Major;
        result.kind = kind;

        Tracer tracer;
        tracer.heap_ = this;
        if (kind == Kind::Major) {
            for (GCCell* c = heads_[Old]; c; c = c->gcNext_) c->gcMarked_ = false;
        }
        traceRegisteredRoots(tracer);
        // A major marks whatever still holds them; a minor sees no old holder
        if (kind == Kind::Minor) {
            for (const GCCell* c : keptUntilOld_) tracer.cell(c);
        }
        keptUntilOld_.clear();
        if (kind == Kind::Minor) {
            // The old cells written since the last collection
            result.remembered = remembered_.size();
            for (const GCCell* c : remembered_) tracer.scan(c);
        }
        tracer.drain();
        if (check_) check();
        // Weak step: live cells drop entries whose cell is about to be freed.
        // A minor frees only young cells, and an old holder given a young one
        // (weakly too) since the last collection is remembered: the young
        // holders and those are enough.
        WeakSweep weak;
        for (GCCell* c : tracer.youngWeak_) c->sweepWeak(weak);
        if (kind == Kind::Minor) {
            for (const GCCell* c : remembered_) {
                if (c->gcWeakHolder_ && c->gcMarked_) const_cast<GCCell*>(c)->sweepWeak(weak);
            }
        } else {
            for (GCCell* c : weakHolders_) {
                if (c->gcMarked_) c->sweepWeak(weak);
            }
        }
        for (const GCCell* m : tracer.markedByValue_) const_cast<GCCell*>(m)->sweepWeak(weak);

        // Every young cell is about to be old: nothing old holds a young one
        for (const GCCell* c : remembered_) c->gcRemembered_ = false;
        remembered_.clear();

        // Sweep: unlink the dead (from here no heap knows them); the young
        // that survive become old
        auto sweep = [&](GCCell* c) {
            ++result.cells;
            if (c->gcMarked_) {
                if (c->gcList_ == Young) {
                    takeOff(c);
                    pushOn(c, Old);
                }
                return;
            }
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
        };
        for (GCCell* c = heads_[Young]; c;) {
            GCCell* next = c->gcNext_;
            sweep(c);
            c = next;
        }
        if (kind != Kind::Minor) {
            for (GCCell* c = heads_[Old]; c;) {
                GCCell* next = c->gcNext_;
                sweep(c);
                c = next;
            }
        }
        for (const GCCell* m : tracer.markedByValue_) m->gcMarked_ = false;
        // The young weak holders are old now
        for (GCCell* c : tracer.youngWeak_) {
            if (!c->gcWeakHolder_) {
                c->gcWeakHolder_ = true;
                weakHolders_.insert(c);
            }
        }

        result.swept = doomed_.size() - doomedBefore;
        allocatedSince_ = 0;
        if (kind == Kind::Major) {
            allocatedSinceMajor_ = 0;
            trigger_ = std::max(kMinTriggerBytes, bytes_ / 2);
            needMajor_ = false;
        }
        ++collections_;
    }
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
        std::fprintf(stderr, "[GC] freed %zu of %zu cells (%zu KB) in %.2f ms "
                     "(%s, mark %.2f, finalize %.2f%s, %zu remembered), %zu KB live, "
                     "next at +%zu KB\n",
                     result.swept, result.cells, result.sweptBytes / 1024, result.milliseconds,
                     kindLabel(result.kind), result.markMilliseconds, result.finalizeMilliseconds,
                     result.deferred ? " then deferred" : "",
                     result.remembered, bytes_ / 1024, trigger_ / 1024);
    }
    return result;
}

bool CellHeap::collectClosedRealms(double budgetMs, bool* freed) {
    if (freed) *freed = false;
    if (!freeing_) return true;
    if (realmClosed_) {
        if (verifyMode()) {  // it never frees
            collectForVerify();
            realmClosed_ = false;
            return true;
        }
        collect(Kind::Major, /*deferFinalize=*/true);
        realmClosed_ = false;
        realmFinalizing_ = true;
        return false;
    }
    if (!realmFinalizing_) return true;
    if (!finalizeSome(budgetMs)) return false;
    realmFinalizing_ = false;
    if (freed) *freed = true;
    return true;
}
} // namespace Zepra::Runtime
