// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file gc_cell.cpp
 * @brief Cell registry, marking and the dry run
 */

#include "runtime/objects/gc_cell.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <typeinfo>
#include <unordered_map>

#if defined(__GNUG__)
#include <cxxabi.h>
#endif

namespace Zepra::Runtime {

// =============================================================================
// Registration
// =============================================================================
//
// operator new notes the block it returns; GCCell's constructor registers the
// cell if it lies in a noted block. So only `new` registers: a cell by value
// or made by placement new is never in a noted block. Arguments of the outer
// `new` may themselves allocate cells, so a few blocks can be pending at once.

namespace {

struct PendingBlock {
    const char* start;
    size_t size;
};

constexpr int kMaxPending = 32;
thread_local PendingBlock t_pending[kMaxPending];
thread_local int t_pendingCount = 0;

void notePending(void* p, size_t size) {
    // Past the limit the cell simply stays unregistered (never swept)
    if (t_pendingCount < kMaxPending) {
        t_pending[t_pendingCount++] = {static_cast<const char*>(p), size};
    }
}

// Removes and returns the pending block holding `p`, if any
bool takePending(const void* p, size_t& size) {
    const char* c = static_cast<const char*>(p);
    for (int i = t_pendingCount - 1; i >= 0; --i) {
        if (c >= t_pending[i].start && c < t_pending[i].start + t_pending[i].size) {
            size = t_pending[i].size;
            t_pending[i] = t_pending[--t_pendingCount];
            return true;
        }
    }
    return false;
}

void dropPending(const void* p) {
    for (int i = t_pendingCount - 1; i >= 0; --i) {
        if (t_pending[i].start == p) {
            t_pending[i] = t_pending[--t_pendingCount];
            return;
        }
    }
}

} // namespace

void* GCCell::operator new(std::size_t size) {
    void* p = ::operator new(size);
    notePending(p, size);
    return p;
}

void* GCCell::operator new(std::size_t size, std::align_val_t align) {
    void* p = ::operator new(size, align);
    notePending(p, size);
    return p;
}

void GCCell::operator delete(void* p) noexcept {
    dropPending(p);  // a constructor threw before the cell registered
    ::operator delete(p);
}

void GCCell::operator delete(void* p, std::align_val_t align) noexcept {
    dropPending(p);
    ::operator delete(p, align);
}

GCCell::GCCell() noexcept {
    size_t size = 0;
    if (t_pendingCount > 0 && takePending(this, size)) {
        CellHeap::current().link(this, size);
    }
}

GCCell::~GCCell() {
    if (heap_) heap_->unlink(this);
}

// =============================================================================
// CellHeap
// =============================================================================

CellHeap& CellHeap::current() {
    // Never destroyed: cells may unregister during exit or after the thread ends
    thread_local CellHeap* heap = new CellHeap();
    return *heap;
}

void CellHeap::link(GCCell* cell, size_t size) {
    std::lock_guard<std::mutex> lock(mutex_);
    cell->heap_ = this;
    cell->gcSize_ = static_cast<uint32_t>(std::min<size_t>(size, UINT32_MAX));
    cell->gcPrev_ = nullptr;
    cell->gcNext_ = first_;
    if (first_) first_->gcPrev_ = cell;
    first_ = cell;
    ++count_;
    bytes_ += size;
}

void CellHeap::unlink(GCCell* cell) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (cell->gcPrev_) cell->gcPrev_->gcNext_ = cell->gcNext_;
    else first_ = cell->gcNext_;
    if (cell->gcNext_) cell->gcNext_->gcPrev_ = cell->gcPrev_;
    cell->gcPrev_ = cell->gcNext_ = nullptr;
    cell->heap_ = nullptr;
    --count_;
    bytes_ -= cell->gcSize_;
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
    return cell && cell->heap_ == this;
}

// =============================================================================
// Marking
// =============================================================================

void Tracer::cell(const GCCell* c) {
    if (!c || c->gcMarked_) return;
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
    if (!key || key->gcMarked_ || !key->heap_) value(v);
    else ephemerons_.emplace_back(key, &v);
}

void Tracer::drain() {
    for (;;) {
        while (!worklist_.empty()) {
            const GCCell* c = worklist_.back();
            worklist_.pop_back();
            c->trace(*this);
        }
        // Entries whose key was reached since they were seen
        size_t kept = 0;
        for (auto& entry : ephemerons_) {
            if (entry.first->gcMarked_) value(*entry.second);
            else ephemerons_[kept++] = entry;
        }
        ephemerons_.resize(kept);
        if (worklist_.empty()) break;
    }
    ephemerons_.clear();
}

namespace {

std::string kindName(const GCCell& cell) {
    const std::type_info& type = typeid(cell);
    static thread_local std::unordered_map<const std::type_info*, std::string> names;
    auto it = names.find(&type);
    if (it != names.end()) return it->second;
    std::string name = type.name();
#if defined(__GNUG__)
    int status = 0;
    if (char* demangled = abi::__cxa_demangle(type.name(), nullptr, nullptr, &status)) {
        if (status == 0) name = demangled;
        std::free(demangled);
    }
#endif
    for (const char* prefix : {"Zepra::Runtime::", "Zepra::Browser::", "Zepra::WebCore::", "Zepra::"}) {
        if (name.rfind(prefix, 0) == 0) { name.erase(0, std::char_traits<char>::length(prefix)); break; }
    }
    names.emplace(&type, name);
    return name;
}

} // namespace

CellHeap::DryRun CellHeap::dryRun(const std::function<void(Tracer&)>& roots,
                                   const std::function<void(const GCCell&, bool live)>& each) {
    auto started = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(mutex_);

    Tracer tracer;
    if (roots) roots(tracer);
    tracer.drain();

    DryRun run;
    for (GCCell* c = first_; c; c = c->gcNext_) {
        KindCount& kind = run.kinds[kindName(*c)];
        ++run.cells;
        ++kind.cells;
        run.bytes += c->gcSize_;
        kind.bytes += c->gcSize_;
        if (each) each(*c, c->gcMarked_);
        if (!c->gcMarked_) {
            ++run.deadCells;
            ++kind.deadCells;
            run.deadBytes += c->gcSize_;
            kind.deadBytes += c->gcSize_;
        }
        c->gcMarked_ = false;
    }
    for (const GCCell* c : tracer.markedByValue_) c->gcMarked_ = false;

    run.milliseconds = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - started).count();
    return run;
}

std::string CellHeap::DryRun::summary(size_t topKinds) const {
    char line[256];
    std::snprintf(line, sizeof line, "would free %zu of %zu cells (%zu of %zu KB) in %.1f ms",
                  deadCells, cells, deadBytes / 1024, bytes / 1024, milliseconds);
    std::string out = line;

    std::vector<std::pair<std::string, KindCount>> sorted(kinds.begin(), kinds.end());
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
        return a.second.deadBytes != b.second.deadBytes ? a.second.deadBytes > b.second.deadBytes
                                                        : a.first < b.first;
    });
    for (size_t i = 0; i < sorted.size() && i < topKinds; ++i) {
        const KindCount& k = sorted[i].second;
        std::snprintf(line, sizeof line, "\n  %-28s %zu of %zu (%zu KB)", sorted[i].first.c_str(),
                      k.deadCells, k.cells, k.deadBytes / 1024);
        out += line;
    }
    return out;
}

} // namespace Zepra::Runtime
