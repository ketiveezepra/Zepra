// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file gc_cell.cpp
 * @brief Cell registry, marking, the dry run and the collector
 */

#include "runtime/objects/gc_cell.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <typeinfo>
#include <unordered_map>

#if defined(__GNUG__)
#include <cxxabi.h>
#endif

#if defined(__SANITIZE_ADDRESS__)
#define ZEPRA_GC_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define ZEPRA_GC_ASAN 1
#endif
#endif
#if defined(ZEPRA_GC_ASAN)
#include <sanitizer/asan_interface.h>
#endif

namespace Zepra::Runtime {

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
    uint8_t alignLog2;  // 0: plain `new`
};

constexpr int kMaxPending = 32;
thread_local PendingBlock t_pending[kMaxPending];
thread_local int t_pendingCount = 0;

void notePending(void* p, size_t size, uint8_t alignLog2 = 0) {
    // Past the limit the cell simply stays unregistered (never swept)
    if (t_pendingCount < kMaxPending) {
        t_pending[t_pendingCount++] = {static_cast<const char*>(p), size, alignLog2};
    }
}

// Removes the pending block holding `p`, if any, and gives the bytes from
// `p` to the block's end (a cell may sit past another base class)
bool takePending(const void* p, size_t& size, uint8_t& alignLog2) {
    const char* c = static_cast<const char*>(p);
    for (int i = t_pendingCount - 1; i >= 0; --i) {
        if (c >= t_pending[i].start && c < t_pending[i].start + t_pending[i].size) {
            size = t_pending[i].size - static_cast<size_t>(c - t_pending[i].start);
            alignLog2 = t_pending[i].alignLog2;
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
    uint8_t log2 = 0;
    while ((size_t{1} << log2) < static_cast<size_t>(align)) ++log2;
    notePending(p, size, log2);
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
    uint8_t alignLog2 = 0;
    if (t_pendingCount > 0 && takePending(this, size, alignLog2)) {
        gcAlignLog2_ = alignLog2;
        CellHeap::current().link(this, size);
    }
}

GCCell::~GCCell() {
    if (gcSwept_) {
        const char* kind = CellHeap::current().sweptKindAt(this);
        std::fprintf(stderr, "[GC verify] a swept %s was destroyed: something still owned it\n",
                     kind ? kind : "cell");
        std::abort();
    }
    if (heap_) heap_->unlink(this);
}

const GCCell* cellOf(const Value& value) {
    if (value.isObject()) return value.asObject();
    if (value.isString()) return value.asString();
    return nullptr;
}

// =============================================================================
// Roots
// =============================================================================

RootSource::RootSource() {
    CellHeap::current().linkRoot(this);
}

RootSource::~RootSource() {
    if (rootHeap_) rootHeap_->unlinkRoot(this);
}

void CellHeap::linkRoot(RootSource* root) {
    std::lock_guard<std::mutex> lock(mutex_);
    root->rootHeap_ = this;
    root->rootPrev_ = nullptr;
    root->rootNext_ = firstRoot_;
    if (firstRoot_) firstRoot_->rootPrev_ = root;
    firstRoot_ = root;
}

void CellHeap::unlinkRoot(RootSource* root) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (root->rootPrev_) root->rootPrev_->rootNext_ = root->rootNext_;
    else firstRoot_ = root->rootNext_;
    if (root->rootNext_) root->rootNext_->rootPrev_ = root->rootPrev_;
    root->rootPrev_ = root->rootNext_ = nullptr;
    root->rootHeap_ = nullptr;
}

void CellHeap::traceRegisteredRoots(Tracer& tracer) const {
    for (const RootSource* r = firstRoot_; r; r = r->rootNext_) {
        tracer.rootTracing_ = r;
        r->traceRoots(tracer);
    }
    tracer.rootTracing_ = nullptr;
}

// =============================================================================
// CellHeap
// =============================================================================

CellHeap& CellHeap::current() {
    // Never destroyed: cells may unregister during exit or after the thread ends
    thread_local CellHeap* heap = [] {
        auto* h = new CellHeap();
        const char* gc = std::getenv("ZEPRA_GC");
        h->freeing_ = !(gc && std::strcmp(gc, "0") == 0);
        return h;
    }();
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
    allocatedSince_ += size;
    if (bytes_ > peakBytes_) peakBytes_ = bytes_;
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
    if (!key || key->gcMarked_ || !key->heap_) value(v);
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

// =============================================================================
// Verify mode
// =============================================================================

namespace {

unsigned envNumber(const char* name, unsigned fallback) {
    const char* v = std::getenv(name);
    if (!v || !*v) return fallback;
    return static_cast<unsigned>(std::strtoul(v, nullptr, 10));
}

#if defined(ZEPRA_GC_ASAN)
// Names the swept cell an ASan report is about
void reportSweptCell() {
    const void* address = __asan_get_report_address();
    if (!address) return;
    if (const char* kind = CellHeap::current().sweptKindAt(address)) {
        std::fprintf(stderr, "[GC verify] the address is in a swept %s: a root is missing\n", kind);
    }
}
#endif

} // namespace

bool CellHeap::verifyMode() {
    static const bool on = envNumber("ZEPRA_GC_VERIFY", 0) != 0;
    return on;
}

unsigned CellHeap::stressInterval() {
    static const unsigned n = envNumber("ZEPRA_GC_STRESS", 0);
    return n;
}

void CellHeap::taskBoundary() {
    unsigned every = stressInterval();
    if (verifyMode()) {
        if (every != 0 && ++boundaries_ % every == 0) collectForVerify();
        return;
    }
    if (!freeing_) return;
    bool due = every != 0 ? ++boundaries_ % every == 0 : allocatedSince_ >= trigger_;
    if (due) collect();
}

CellHeap::Collection CellHeap::collect() {
    using Clock = std::chrono::steady_clock;
    auto started = Clock::now();
    Collection result;
    std::vector<GCCell*> dead;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        // Roots: the registered sources, and every pinned cell
        Tracer tracer;
        traceRegisteredRoots(tracer);
        for (GCCell* c = first_; c; c = c->gcNext_) {
            if (!c->gcCollectable_) tracer.cell(c);
        }
        tracer.drain();

        // Weak step: live cells drop entries whose cell is about to be freed
        WeakSweep weak;
        for (GCCell* live = first_; live; live = live->gcNext_) {
            if (live->gcMarked_) live->sweepWeak(weak);
        }
        for (const GCCell* m : tracer.markedByValue_) const_cast<GCCell*>(m)->sweepWeak(weak);

        // Unlink the dead: from here no heap knows them
        GCCell* c = first_;
        while (c) {
            GCCell* next = c->gcNext_;
            ++result.cells;
            if (c->gcMarked_) {
                c->gcMarked_ = false;
            } else {
                if (c->gcPrev_) c->gcPrev_->gcNext_ = c->gcNext_;
                else first_ = c->gcNext_;
                if (c->gcNext_) c->gcNext_->gcPrev_ = c->gcPrev_;
                c->gcPrev_ = c->gcNext_ = nullptr;
                c->heap_ = nullptr;
                --count_;
                bytes_ -= c->gcSize_;
                result.sweptBytes += c->gcSize_;
                dead.push_back(c);
            }
            c = next;
        }
        for (const GCCell* m : tracer.markedByValue_) m->gcMarked_ = false;

        result.swept = dead.size();
        allocatedSince_ = 0;
        trigger_ = std::max(kMinTriggerBytes, bytes_ / 2);
        ++collections_;
    }
    auto marked = Clock::now();

    // Finalize all, then free all: a destructor may read another dead cell
    struct Block { void* start; uint8_t alignLog2; };
    std::vector<Block> blocks;
    blocks.reserve(dead.size());
    for (GCCell* c : dead) {
        blocks.push_back({dynamic_cast<void*>(c), c->gcAlignLog2_});
    }
    for (GCCell* c : dead) c->~GCCell();
    auto finalized = Clock::now();
    for (const Block& b : blocks) {
        if (b.alignLog2) ::operator delete(b.start, std::align_val_t{size_t{1} << b.alignLog2});
        else ::operator delete(b.start);
        ++freedCells_;
    }

    auto done = Clock::now();
    using Ms = std::chrono::duration<double, std::milli>;
    result.markMilliseconds = Ms(marked - started).count();
    result.finalizeMilliseconds = Ms(finalized - marked).count();
    result.milliseconds = Ms(done - started).count();
    if (envNumber("ZEPRA_GC_LOG", 0)) {
        std::fprintf(stderr, "[GC] freed %zu of %zu cells (%zu KB) in %.2f ms "
                     "(mark %.2f, finalize %.2f), %zu KB live, next at +%zu KB\n",
                     result.swept, result.cells, result.sweptBytes / 1024, result.milliseconds,
                     result.markMilliseconds, result.finalizeMilliseconds, bytes_ / 1024,
                     trigger_ / 1024);
    }
    return result;
}

const char* CellHeap::sweptKindAt(const void* address) const {
    const char* a = static_cast<const char*>(address);
    auto it = swept_.upper_bound(a);
    if (it == swept_.begin()) return nullptr;
    --it;
    return a < it->first + it->second.first ? it->second.second.c_str() : nullptr;
}

CellHeap::Collection CellHeap::collectForVerify() {
#if defined(ZEPRA_GC_ASAN)
    static bool callbackSet = [] { __asan_set_death_callback(reportSweptCell); return true; }();
    (void)callbackSet;
#endif
    auto started = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(mutex_);

    Tracer tracer;
    traceRegisteredRoots(tracer);
    tracer.drain();

    // Weak step: live cells drop what they hold weakly that is now dead,
    // so nothing reaches a swept cell through a WeakMap or a WeakRef
    WeakSweep weak;
    for (GCCell* live = first_; live; live = live->gcNext_) {
        if (live->gcMarked_) live->sweepWeak(weak);
    }
    for (const GCCell* m : tracer.markedByValue_) const_cast<GCCell*>(m)->sweepWeak(weak);

    Collection result;
    GCCell* c = first_;
    while (c) {
        GCCell* next = c->gcNext_;
        ++result.cells;
        if (c->gcMarked_) {
            c->gcMarked_ = false;
        } else {
            // Unlink, remember its kind, and poison everything past the cell header
            if (c->gcPrev_) c->gcPrev_->gcNext_ = c->gcNext_;
            else first_ = c->gcNext_;
            if (c->gcNext_) c->gcNext_->gcPrev_ = c->gcPrev_;
            c->gcPrev_ = c->gcNext_ = nullptr;
            c->heap_ = nullptr;
            c->gcSwept_ = true;
            --count_;
            bytes_ -= c->gcSize_;
            ++result.swept;
            result.sweptBytes += c->gcSize_;
            swept_[reinterpret_cast<const char*>(c)] = {c->gcSize_, kindName(*c)};
#if defined(ZEPRA_GC_ASAN)
            if (c->gcSize_ > sizeof(GCCell)) {
                ASAN_POISON_MEMORY_REGION(reinterpret_cast<char*>(c) + sizeof(GCCell),
                                          c->gcSize_ - sizeof(GCCell));
            }
#endif
        }
        c = next;
    }
    for (const GCCell* m : tracer.markedByValue_) m->gcMarked_ = false;

    result.milliseconds = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - started).count();
    if (envNumber("ZEPRA_GC_LOG", 0)) {
        std::fprintf(stderr, "[GC verify] swept %zu of %zu cells (%zu KB) in %.1f ms\n",
                     result.swept, result.cells, result.sweptBytes / 1024, result.milliseconds);
    }
    return result;
}

} // namespace Zepra::Runtime
