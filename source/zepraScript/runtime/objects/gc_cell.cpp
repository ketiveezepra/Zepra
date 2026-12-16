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

RootSource::RootSource(bool holdsOnlyPinnedCells) : rootPinnedOnly_(holdsOnlyPinnedCells) {
    CellHeap::current().linkRoot(this);
}

RootSource::~RootSource() { unregisterRoot(); }

void RootSource::unregisterRoot() {
    if (rootHeap_) rootHeap_->unlinkRoot(this);
}

void CellHeap::linkRoot(RootSource* root) {
    std::lock_guard<std::mutex> lock(mutex_);
    RootSource*& first = root->rootPinnedOnly_ ? firstPinnedRoot_ : firstRoot_;
    root->rootHeap_ = this;
    root->rootPrev_ = nullptr;
    root->rootNext_ = first;
    if (first) first->rootPrev_ = root;
    first = root;
}

void CellHeap::unlinkRoot(RootSource* root) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (root->rootPrev_) root->rootPrev_->rootNext_ = root->rootNext_;
    else (root->rootPinnedOnly_ ? firstPinnedRoot_ : firstRoot_) = root->rootNext_;
    if (root->rootNext_) root->rootNext_->rootPrev_ = root->rootPrev_;
    root->rootPrev_ = root->rootNext_ = nullptr;
    root->rootHeap_ = nullptr;
}

void CellHeap::traceRegisteredRoots(Tracer& tracer) const {
    for (const RootSource* first : {firstRoot_, firstPinnedRoot_}) {
        for (const RootSource* r = first; r; r = r->rootNext_) {
            tracer.rootTracing_ = r;
            r->traceRoots(tracer);
        }
    }
    tracer.rootTracing_ = nullptr;
}

void CellHeap::traceRootsHoldingCollectable(Tracer& tracer) const {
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
        const char* minor = std::getenv("ZEPRA_GC_MINOR");
        h->minor_ = !(minor && std::strcmp(minor, "0") == 0);
        const char* safepoints = std::getenv("ZEPRA_GC_SAFEPOINTS");
        h->safepoints_on_ = !(safepoints && std::strcmp(safepoints, "0") == 0);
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

template<typename F>
void CellHeap::forEachCell(F&& f) {
    for (GCCell* head : heads_) {
        for (GCCell* c = head; c;) {
            GCCell* next = c->gcNext_;  // f may move c to another list
            f(c);
            c = next;
        }
    }
}

void CellHeap::link(GCCell* cell, size_t size) {
    std::lock_guard<std::mutex> lock(mutex_);
    cell->heap_ = this;
    cell->gcSize_ = static_cast<uint32_t>(std::min<size_t>(size, UINT32_MAX));
    pushOn(cell, Young);
    ++count_;
    bytes_ += size;
    allocatedSince_ += size;
    allocatedTotal_ += size;
    allocatedSinceMajor_ += size;
    if (bytes_ > peakBytes_) peakBytes_ = bytes_;
}

void CellHeap::unlink(GCCell* cell) {
    std::lock_guard<std::mutex> lock(mutex_);
    takeOff(cell);
    forget(cell);
    if (cell->gcWeakHolder_) {
        weakHolders_.erase(cell);
        cell->gcWeakHolder_ = false;
    }
    cell->heap_ = nullptr;
    --count_;
    bytes_ -= cell->gcSize_;
}

void CellHeap::remember(const GCCell* cell) {
    if (cell->gcRemembered_) return;
    cell->gcRemembered_ = true;
    remembered_.insert(cell);
}

void CellHeap::forget(const GCCell* cell) {
    if (cell->gcRemembered_) {
        cell->gcRemembered_ = false;
        remembered_.erase(cell);
    }
    holdsCollectable(cell, false);
}

void CellHeap::holdsCollectable(const GCCell* cell, bool holds) {
    if (cell->gcPinnedHolder_ == holds) return;
    cell->gcPinnedHolder_ = holds;
    if (holds) pinnedHolders_.insert(cell);
    else pinnedHolders_.erase(cell);
}

void CellHeap::afterTrace(const GCCell* cell, bool holds) {
    // A pinned cell that holds a collectable one is traced by every major
    // collection (the remembered set is emptied after each collection)
    if (cell->heap_ && !cell->gcCollectable_) holdsCollectable(cell, holds);
}

void CellHeap::unstick() {
    forEachCell([](GCCell* c) { c->gcMarked_ = false; });
    needFull_ = true;
}

// =============================================================================
// The write barrier
// =============================================================================

namespace {
// Only a young or collectable target has to be found through its holder:
// an old pinned cell is never freed
inline bool needsRemembering(const GCCell* target, bool targetMarked, bool targetCollectable) {
    return target && (!targetMarked || targetCollectable);
}
} // namespace

void GCCell::gcWriteSlow(const GCCell* target) const {
    if (!target || !target->heap_) return;  // a cell no heap knows is never freed
    if (!needsRemembering(target, target->gcMarked_, target->gcCollectable_)) return;
    if (!heap_) {
        // A cell by value (or swept): whoever holds it is unknown, so the next
        // collection traces everything
        if (gcSwept_) return;
        CellHeap& heap = *target->heap_;
        std::lock_guard<std::mutex> lock(heap.mutex_);
        ++heap.byValueWrites_;
        heap.needFull_ = true;
        return;
    }
    if (!target->gcMarked_) {
        // A young target: found through this holder until the next collection
        if (gcRemembered_) return;
        std::lock_guard<std::mutex> lock(heap_->mutex_);
        heap_->remember(this);
    } else if (!gcCollectable_ && !gcPinnedHolder_) {
        // An old collectable target in a pinned holder: majors trace the holder
        std::lock_guard<std::mutex> lock(heap_->mutex_);
        heap_->holdsCollectable(this, true);
    }
}

void GCCell::gcWriteSlow(const Value& target) const {
    gcWriteSlow(cellOf(target));
}

const char* CellHeap::kindLabel(Kind kind) {
    switch (kind) {
    case Kind::Minor: return "minor";
    case Kind::Major: return "major";
    case Kind::Full: return "full";
    case Kind::Realm: return "realm";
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

// =============================================================================
// Marking
// =============================================================================

bool Tracer::reached(const GCCell* c) const {
    return checkSeen_ ? checkSeen_->count(c) != 0 : c->gcMarked_;
}

void Tracer::scan(const GCCell* c) {
    c->gcMarked_ = true;
    worklist_.push_back(c);
}

void Tracer::checkCell(const GCCell* c) {
    if (!checkSeen_->insert(c).second) return;
    // Old cells are marked in every collection, so an unmarked collectable
    // cell the full mark reaches is one the collection would free
    if (c->heap_ && !c->gcSwept_ && !c->gcMarked_ && c->gcCollectable_) {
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
    if (c->gcCollectable_) holdsCollectable_ = true;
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
    if (key && key->gcCollectable_) holdsCollectable_ = true;
    if (const GCCell* held = cellOf(v); held && held->gcCollectable_) holdsCollectable_ = true;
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
            holdsCollectable_ = false;
            c->trace(*this);
            tracing_ = nullptr;
            if (heap_ && !checkSeen_) {
                heap_->afterTrace(c, holdsCollectable_);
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


CellHeap::DryRun CellHeap::dryRun(const std::function<void(Tracer&)>& roots,
                                   const std::function<void(const GCCell&, bool live)>& each) {
    auto started = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(mutex_);
    unstick();  // old cells stay marked; the dry run needs a clean slate

    Tracer tracer;
    if (roots) roots(tracer);
    tracer.drain();

    DryRun run;
    forEachCell([&](GCCell* c) {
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
    });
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

void CellHeap::taskBoundary() { boundary(false); }

// At a safepoint the task goes on, and its next safepoints run the dead
// cells' destructors in slices; between tasks they run at once, since a
// task may be followed only by jobs, which have no safepoints
void CellHeap::boundary(bool atSafepoint) {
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
        collect(major || !minor_ ? Kind::Major : Kind::Minor, atSafepoint);
        return;
    }
    if (allocatedSinceMajor_ >= trigger_) collect(Kind::Major, atSafepoint);
    else if (minor_ && allocatedSince_ >= kNurseryBytes) collect(Kind::Minor, atSafepoint);
}

void CellHeap::safepoint() {
    if (stressInterval() != 0 && ++safepoints_ % kStressSafepoints != 0) {
        if (freeing_ && !verifyMode()) finalizeSome();
        return;
    }
    boundary(true);
}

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
        else ::operator delete(d.start);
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

void CellHeap::check(Kind kind) {
    // A full mark of its own: every collectable cell it reaches must have
    // been marked by the collection, or the collection would free it
    std::unordered_set<const GCCell*> seen;
    Tracer tracer;
    tracer.checkSeen_ = &seen;
    traceRegisteredRoots(tracer);
    for (List list : {Young, Pinned}) {
        if (kind == Kind::Realm) break;  // unreached pinned cells go too
        for (GCCell* c = heads_[list]; c; c = c->gcNext_) {
            if (!c->gcCollectable_) tracer.cell(c);
        }
    }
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
        if (kind != Kind::Realm && (needFull_ || !minor_)) kind = Kind::Full;
        const bool everything = kind == Kind::Full || kind == Kind::Realm;
        result.kind = kind;

        Tracer tracer;
        tracer.heap_ = this;
        if (everything) {
            // Everything is traced again, and the remembered set rebuilt
            forEachCell([](GCCell* c) { c->gcMarked_ = false; });
            for (const GCCell* c : pinnedHolders_) c->gcPinnedHolder_ = false;
            pinnedHolders_.clear();
        } else if (kind == Kind::Major) {
            for (GCCell* c = heads_[Old]; c; c = c->gcNext_) c->gcMarked_ = false;
        }

        // Roots: the registered sources, the remembered cells, and the pinned
        // cells no collection has seen (Full: every pinned cell; Realm: the
        // registered sources only)
        if (everything) traceRegisteredRoots(tracer);
        else traceRootsHoldingCollectable(tracer);
        if (kind == Kind::Full) {
            for (GCCell* c = heads_[Pinned]; c; c = c->gcNext_) tracer.cell(c);
        } else if (kind != Kind::Realm) {
            // Minor: the cells written since the last collection. Major: the
            // pinned holders, and the pinned cells written since (it reaches
            // old collectable cells by marking)
            std::vector<const GCCell*> scan;
            if (kind == Kind::Major) {
                scan.assign(pinnedHolders_.begin(), pinnedHolders_.end());
                for (const GCCell* c : remembered_) {
                    if (!c->gcCollectable_ && !c->gcPinnedHolder_) scan.push_back(c);
                }
            } else {
                scan.assign(remembered_.begin(), remembered_.end());
            }
            result.remembered = scan.size();
            for (const GCCell* c : scan) tracer.scan(c);
        }
        for (GCCell* c = kind == Kind::Realm ? nullptr : heads_[Young]; c; c = c->gcNext_) {
            if (!c->gcCollectable_) tracer.cell(c);
        }
        tracer.drain();
        if (check_) check(kind);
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
            if (c->gcMarked_ || (!c->gcCollectable_ && kind != Kind::Realm)) {
                c->gcMarked_ = true;  // a pinned cell goes only with its realm
                if (c->gcList_ == Young) {
                    takeOff(c);
                    pushOn(c, c->gcCollectable_ ? Old : Pinned);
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
        if (kind == Kind::Realm) {
            for (GCCell* c = heads_[Pinned]; c;) {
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
        if (kind != Kind::Minor) {
            allocatedSinceMajor_ = 0;
            trigger_ = std::max(kMinTriggerBytes, bytes_ / 2);
        }
        if (everything) needFull_ = false;
        if (kind == Kind::Realm) realmClosed_ = false;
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
        collect(Kind::Realm, /*deferFinalize=*/true);
        realmFinalizing_ = true;
        return false;
    }
    if (!realmFinalizing_) return true;
    if (!finalizeSome(budgetMs)) return false;
    realmFinalizing_ = false;
    if (freed) *freed = true;
    return true;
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
    unstick();

    Tracer tracer;
    traceRegisteredRoots(tracer);
    tracer.drain();

    // Weak step: live cells drop what they hold weakly that is now dead,
    // so nothing reaches a swept cell through a WeakMap or a WeakRef
    WeakSweep weak;
    weak.frees_ = false;
    forEachCell([&](GCCell* live) {
        if (live->gcMarked_) live->sweepWeak(weak);
    });
    for (const GCCell* m : tracer.markedByValue_) const_cast<GCCell*>(m)->sweepWeak(weak);

    Collection result;
    forEachCell([&](GCCell* c) {
        ++result.cells;
        if (c->gcMarked_) {
            c->gcMarked_ = false;
        } else {
            // Unlink, remember its kind, and poison everything past the cell header
            takeOff(c);
            forget(c);
            if (c->gcWeakHolder_) {
                weakHolders_.erase(c);
                c->gcWeakHolder_ = false;
            }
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
    });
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
