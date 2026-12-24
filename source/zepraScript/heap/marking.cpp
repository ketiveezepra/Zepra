// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file marking.cpp
 * @brief Marking: the worklist, check mode's full mark, WeakMap entries
 */

#include "heap/heap_internal.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"

#include <typeinfo>

namespace Zepra::Runtime {

bool Tracer::reached(const GCCell* c) const {
    if (checkSeen_) return checkSeen_->count(c) != 0;
    if (major_ && c->heap_ && c->gcList_ == CellHeap::Old) return c->gcEpoch_ == epoch_;
    return c->gcMarked_;
}

// Whether the collection being checked keeps `c`: a major marks old cells
// with its epoch, since their mark bit stays set while they are old
bool Tracer::survives(const GCCell* c) const {
    if (major_ && c->gcList_ == CellHeap::Old) return c->gcEpoch_ == epoch_;
    return c->gcMarked_;
}

void Tracer::scan(const GCCell* c) {
    c->gcMarked_ = true;
    worklist_.push_back(c);
}

void Tracer::checkCell(const GCCell* c) {
    if (!checkSeen_->insert(c).second) return;
    // An unmarked cell the full mark reaches is one the collection would free
    if (c->heap_ && !c->gcSwept_ && !survives(c)) {
        std::string from = tracing_ ? "a " + kindName(*tracing_) : std::string("a root");
        std::fprintf(stderr, "[GC check] a %s held by %s was not marked: %s\n",
                     kindName(*c).c_str(), from.c_str(),
                     tracing_ && tracing_->heap_ ? "a write barrier is missing"
                                                 : "the collection missed it");
        std::abort();
    }
    worklist_.push_back(c);
}

void Tracer::majorCell(const GCCell* c) {
    if (c->heap_ && c->gcList_ == CellHeap::Old) {
        if (c->gcEpoch_ == epoch_) return;
        c->gcEpoch_ = epoch_;
        c->gcMarked_ = true;  // cleared by a dry run or a verify collection
        c->gcQueued_ = true;
        worklist_.push_back(c);
        return;
    }
    if (oldOnly_) {
        // A young cell waits for the final step. One by value may be
        // destroyed before the next step: it is traced within this one.
        if (c->heap_ || c->gcMarked_) return;
        c->gcMarked_ = true;
        markedByValue_.push_back(c);
        byValueWork_.push_back(c);
        return;
    }
    if (c->gcMarked_) return;
    c->gcMarked_ = true;
    if (!c->heap_) markedByValue_.push_back(c);
    worklist_.push_back(c);
}

void Tracer::cell(const GCCell* c) {
    if (!c) return;
    if (checkSeen_) { checkCell(c); return; }
    if (major_) { majorCell(c); return; }
    if (c->gcMarked_) return;
    if (c->gcSwept_) {
        const char* kind = CellHeap::current().sweptKindAt(c);
        std::string from = tracing_ ? "a " + kindName(*tracing_)
                         : rootTracing_ ? std::string("root ") + typeid(*rootTracing_).name()
                         : std::string("a root");
        std::fprintf(stderr, "[GC verify] a swept %s was reached again from %s: a root is missing\n",
                     kind ? kind : "cell", from.c_str());
        std::abort();
    }
    c->gcMarked_ = true;
    if (!c->heap_) markedByValue_.push_back(c);
    worklist_.push_back(c);
}

void Tracer::value(const Value& v) {
    if (v.isObject()) cell(v.asObject());
    else if (v.isString()) cell(v.asString());
}

void Tracer::ephemeron(const GCCell* key, const Value& v) {
    // Before the final step of a major the entry waits: its holder is traced
    // again there, when no script can change the map under `&v`
    if (oldOnly_) return;
    // A cell that is never swept (by value) keeps its entries
    if (!key || reached(key) || !key->heap_) value(v);
    else ephemerons_.emplace_back(key, &v);
}

void Tracer::traceOne(const GCCell* c) {
    tracing_ = c;
    c->trace(*this);
    tracing_ = nullptr;
    if (heap_ && !checkSeen_ && !oldOnly_) {
        // Found while the cell is at hand: the weak step need not
        // visit every young cell
        if (c->heap_ && CellHeap::isYoung(c) && c->gcHoldsWeak()) {
            youngWeak_.push_back(const_cast<GCCell*>(c));
        }
    }
}

void Tracer::traceByValue() {
    while (!byValueWork_.empty()) {
        const GCCell* c = byValueWork_.back();
        byValueWork_.pop_back();
        // Its weak entries would have to be swept in the final step, and it
        // may be gone by then: that collection marks in one pause instead
        if (c->gcHoldsWeak()) sawByValueWeak_ = true;
        traceOne(c);
    }
}

void Tracer::drain() {
    for (;;) {
        while (!worklist_.empty() || !byValueWork_.empty()) {
            if (!byValueWork_.empty()) { traceByValue(); continue; }
            const GCCell* c = worklist_.back();
            worklist_.pop_back();
            if (major_ && !checkSeen_) {
                if (heap_->takeDeadQueued(c)) continue;
                c->gcQueued_ = false;
            }
            traceOne(c);
        }
        // Entries whose key was reached since they were seen
        size_t kept = 0;
        for (auto& entry : ephemerons_) {
            if (reached(entry.first)) value(*entry.second);
            else ephemerons_[kept++] = entry;
        }
        ephemerons_.resize(kept);
        if (worklist_.empty()) break;
    }
    ephemerons_.clear();
}

bool Tracer::drainFor(double budgetMs) {
    using Clock = std::chrono::steady_clock;
    const auto started = Clock::now();
    unsigned n = 0;
    for (;;) {
        traceByValue();
        if (worklist_.empty()) return true;
        const GCCell* c = worklist_.back();
        worklist_.pop_back();
        if (heap_->takeDeadQueued(c)) continue;
        c->gcQueued_ = false;
        traceOne(c);
        if ((++n & 31) == 0 &&
            std::chrono::duration<double, std::milli>(Clock::now() - started).count() >= budgetMs) {
            traceByValue();
            return worklist_.empty();
        }
    }
}
} // namespace Zepra::Runtime
