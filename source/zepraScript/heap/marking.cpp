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
    return checkSeen_ ? checkSeen_->count(c) != 0 : c->gcMarked_;
}

void Tracer::scan(const GCCell* c) {
    c->gcMarked_ = true;
    worklist_.push_back(c);
}

void Tracer::checkCell(const GCCell* c) {
    if (!checkSeen_->insert(c).second) return;
    // Old cells stay marked between majors, so an unmarked cell the full mark
    // reaches is one the collection would free
    if (c->heap_ && !c->gcSwept_ && !c->gcMarked_) {
        std::string from = tracing_ ? "a " + kindName(*tracing_) : std::string("a root");
        std::fprintf(stderr, "[GC check] a %s held by %s was not marked: %s\n",
                     kindName(*c).c_str(), from.c_str(),
                     tracing_ && tracing_->heap_ ? "a write barrier is missing"
                                                 : "the collection missed it");
        std::abort();
    }
    worklist_.push_back(c);
}

void Tracer::cell(const GCCell* c) {
    if (!c) return;
    if (checkSeen_) { checkCell(c); return; }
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
    // A cell that is never swept (by value) keeps its entries
    if (!key || reached(key) || !key->heap_) value(v);
    else ephemerons_.emplace_back(key, &v);
}

void Tracer::drain() {
    for (;;) {
        while (!worklist_.empty()) {
            const GCCell* c = worklist_.back();
            worklist_.pop_back();
            tracing_ = c;
            c->trace(*this);
            tracing_ = nullptr;
            if (heap_ && !checkSeen_) {
                // Found while the cell is at hand: the weak step need not
                // visit every young cell
                if (c->heap_ && CellHeap::isYoung(c) && c->gcHoldsWeak()) {
                    youngWeak_.push_back(const_cast<GCCell*>(c));
                }
            }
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
} // namespace Zepra::Runtime
