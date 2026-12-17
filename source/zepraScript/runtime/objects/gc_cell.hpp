#pragma once

/**
 * @file gc_cell.hpp
 * @brief GC cells: the registry of heap-allocated JS cells, and tracing
 *
 * Every JS object and upvalue cell derives from GCCell. A cell made with
 * `new` registers in its thread's CellHeap; one that lives by value (on the
 * stack, as a member, in a static) never registers and is never swept.
 *
 * Cells start pinned: never freed. A cell marked collectable() is freed by a
 * collection once nothing reaches it (step 1.4e of the beta plan: the cells
 * bytecode makes; other kinds migrate later). ZEPRA_GC=0 turns freeing off.
 *
 * Young and old (step 1.4e1): a cell that survives a collection, and every
 * pinned cell once a collection has seen it, is old and stays marked. A
 * minor collection marks only young cells and frees only young ones; a
 * major one marks every collectable cell. Neither walks the pinned cells:
 * the remembered set holds the old cells written since the last collection
 * (they may reach a young cell), and the pinned holders the pinned cells
 * that hold a collectable one (only a major collection needs them). Every store of a cell into
 * a cell goes through gcWrite() (the write barrier), which keeps that set.
 * ZEPRA_GC_MINOR=0 makes every collection full (as in 1.4e: every pinned
 * cell traced); ZEPRA_GC_CHECK=1 checks each collection against a full mark.
 */

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <new>
#include <string>
#include <unordered_set>
#include <vector>

namespace Zepra::Runtime {

class Value;
class GCCell;
class CellHeap;
class RootSource;
class WeakSweep;

/**
 * @brief Marks the cells reachable from what it is given
 *
 * trace() overrides hand it every cell and value they hold. Marking uses a
 * worklist, so a long chain of objects never recurses deeply.
 */
class Tracer {
public:
    void cell(const GCCell* cell);
    void value(const Value& value);

    template<typename Values>
    void values(const Values& values) {
        for (const auto& v : values) value(v);
    }
    template<typename Map>
    void mapValues(const Map& map) {
        for (const auto& entry : map) value(entry.second);
    }
    template<typename Cells>
    void cells(const Cells& cells) {
        for (const auto* c : cells) cell(c);
    }

    /// A WeakMap entry: `value` is reached only once `key` is reached
    void ephemeron(const GCCell* key, const Value& value);

private:
    friend class CellHeap;
    Tracer() = default;
    void drain();
    bool reached(const GCCell* c) const;
    void checkCell(const GCCell* c);
    void scan(const GCCell* c);  // traces an old cell again (remembered)

    CellHeap* heap_ = nullptr;   // a collection's: keeps the remembered set

    // While a cell's trace() runs: it holds a collectable or young cell
    bool holdsCollectable_ = false;
    // Check mode (ZEPRA_GC_CHECK=1): a full mark into its own set that
    // aborts on a cell the collection's own mark missed
    std::unordered_set<const GCCell*>* checkSeen_ = nullptr;

    std::vector<const GCCell*> worklist_;
    std::vector<const GCCell*> markedByValue_;  // unregistered cells, unmarked afterwards
    std::vector<GCCell*> youngWeak_;  // young cells it traced that hold weak entries
    std::vector<std::pair<const GCCell*, const Value*>> ephemerons_;  // keys not reached yet
    const GCCell* tracing_ = nullptr;      // whose trace() is running (verify reports)
    const RootSource* rootTracing_ = nullptr;
};

/**
 * @brief Base of every garbage-collected cell
 */
class GCCell {
public:
    // Only allocations through these register; placement new does not
    static void* operator new(std::size_t size);
    static void* operator new(std::size_t size, std::align_val_t align);
    static void* operator new(std::size_t, void* where) noexcept { return where; }
    static void operator delete(void* p) noexcept;
    static void operator delete(void* p, std::align_val_t align) noexcept;
    static void operator delete(void*, void*) noexcept {}

    virtual ~GCCell();

    /// Hands the tracer every cell and value this cell holds
    virtual void trace(Tracer&) const {}

    /// After marking, before sweeping: a live cell drops what it holds
    /// weakly that is dead (WeakMap/WeakSet entries, WeakRef targets,
    /// FinalizationRegistry targets). Must not allocate cells.
    virtual void sweepWeak(const WeakSweep&) {}

    /// True for a cell made with `new` and so known to its heap
    bool isGCRegistered() const { return heap_ != nullptr; }

    /// A registered young cell becomes collectable: a collection frees it
    /// once nothing reaches it. Unmarked cells are pinned (never freed).
    void setGCCollectable() { if (heap_ && !gcMarked_) gcCollectable_ = true; }
    bool isGCCollectable() const { return gcCollectable_; }

    /// The write barrier: call it whenever this cell starts holding `target`
    /// (a property, element, slot, captured value, entry, reaction...).
    /// Cheap for a young cell; an old one joins the remembered set.
    void gcWrite(const GCCell* target) const { if (gcMarked_ || !heap_) gcWriteSlow(target); }
    void gcWrite(const Value& target) const { if (gcMarked_ || !heap_) gcWriteSlow(target); }

    /// Survived a collection (or is pinned and was seen by one)
    bool isGCOld() const { return heap_ && gcMarked_; }

    /// Cells with a sweepWeak() override say so, so a collection visits
    /// only them in its weak step
    virtual bool gcHoldsWeak() const { return false; }

protected:
    GCCell() noexcept;
    // A copy is a new cell: it never takes over the original's registration
    GCCell(const GCCell&) noexcept : GCCell() {}
    GCCell& operator=(const GCCell&) noexcept { return *this; }

public:
    /// Verify mode: a collection swept (poisoned) this cell. Only the header
    /// may be read then, so weak lists check this before touching a cell.
    bool gcSwept() const { return gcSwept_; }

private:
    friend class CellHeap;
    friend class Tracer;
    friend class WeakSweep;

    void gcWriteSlow(const GCCell* target) const;
    void gcWriteSlow(const Value& target) const;

    GCCell* gcPrev_ = nullptr;
    GCCell* gcNext_ = nullptr;
    CellHeap* heap_ = nullptr;
    uint32_t gcSize_ = 0;               // from this cell to the end of its block
    uint8_t gcAlignLog2_ = 0;           // over-aligned `new`: log2 of the alignment
    uint8_t gcList_ = 0;                // CellHeap::List
    mutable bool gcMarked_ : 1 = false;       // reached; stays set on old cells
    bool gcSwept_ : 1 = false;                // verify mode: swept, poisoned, never freed
    bool gcCollectable_ : 1 = false;          // freed once unreachable; otherwise pinned
    mutable bool gcRemembered_ : 1 = false;   // in the heap's remembered set
    mutable bool gcPinnedHolder_ : 1 = false; // pinned, holds a collectable cell
    bool gcWeakHolder_ : 1 = false;           // in the heap's list of old weak holders
};

/// Marks a cell just made with `new` collectable (see GCCell). Only for a
/// cell nothing in C++ keeps without a root.
template<typename T>
T* collectable(T* cell) {
    if (cell) cell->setGCCollectable();
    return cell;
}

/// The cell a value holds (an object or a string), or null
const GCCell* cellOf(const Value& value);

/// What a collection's weak step asks: does this cell survive it?
class WeakSweep {
public:
    /// Null, reached by the marking, or a cell no heap knows (by value)
    bool isLive(const GCCell* cell) const {
        return !cell || (!cell->gcSwept_ && (cell->gcMarked_ || !cell->heap_));
    }
    bool isLive(const Value& value) const { return isLive(cellOf(value)); }
    /// False in a verify collection, which poisons dead cells but never
    /// frees them
    bool frees() const { return frees_; }

private:
    friend class CellHeap;
    bool frees_ = true;
};

/**
 * @brief A C++ holder of JS values that lives between tasks: a root
 *
 * Registers with its thread's heap for its lifetime; the collector calls
 * traceRoots() on every registered source.
 */
class RootSource {
public:
    virtual void traceRoots(Tracer& tracer) const = 0;

    /// True for a source that only ever holds pinned cells (a bytecode
    /// chunk's constants, which only the compiler writes). Minor and major
    /// collections skip it: a young pinned cell is traced from the young
    /// list, an old one keeps its mark, and its collectable cells are
    /// reached through the barrier. Kept on a list of their own, so those
    /// collections do not even walk them.
    bool holdsOnlyPinnedCells() const { return rootPinnedOnly_; }

protected:
    RootSource() : RootSource(false) {}
    explicit RootSource(bool holdsOnlyPinnedCells);
    RootSource(const RootSource& other) : RootSource(other.rootPinnedOnly_) {}
    RootSource& operator=(const RootSource&) { return *this; }
    virtual ~RootSource();
    /// No root from now on: cells trace what it holds
    void unregisterRoot();

private:
    friend class CellHeap;
    RootSource* rootPrev_ = nullptr;
    RootSource* rootNext_ = nullptr;
    CellHeap* rootHeap_ = nullptr;
    bool rootPinnedOnly_ = false;
};

/// Roots traced by a function: for holders with many fields (a VM)
class RootTracer final : public RootSource {
public:
    explicit RootTracer(std::function<void(Tracer&)> trace) : trace_(std::move(trace)) {}
    RootTracer(const RootTracer&) = delete;
    RootTracer& operator=(const RootTracer&) = delete;
    void traceRoots(Tracer& tracer) const override { if (trace_) trace_(tracer); }

private:
    std::function<void(Tracer&)> trace_;
};

/// Cells kept alive for as long as their holder lives (a realm's prototypes
/// and singletons that native code captured)
class KeptCells final : public RootSource {
public:
    KeptCells() = default;
    KeptCells(const KeptCells&) = delete;
    KeptCells& operator=(const KeptCells&) = delete;
    template<typename T>
    T* keep(T* cell) {
        if (cell) cells_.push_back(cell);
        return cell;
    }
    void traceRoots(Tracer& tracer) const override { tracer.cells(cells_); }

private:
    std::vector<const GCCell*> cells_;
};

/// One cell kept alive by C++ (a cached prototype, a holder's field)
template<typename T>
class GCRoot final : public RootSource {
public:
    GCRoot(T* cell = nullptr) : cell_(cell) {}
    GCRoot& operator=(T* cell) { cell_ = cell; return *this; }
    T* get() const { return cell_; }
    operator T*() const { return cell_; }
    T* operator->() const { return cell_; }
    void traceRoots(Tracer& tracer) const override { tracer.cell(cell_); }

private:
    T* cell_;
};

/**
 * @brief The cells allocated on one thread
 *
 * All tabs on the main thread share one heap; a worker thread has its own.
 * Heaps are never destroyed, so a cell freed late (at exit, or after its
 * thread ended) can still unregister.
 */
class CellHeap {
public:
    static CellHeap& current();

    size_t cellCount() const;
    size_t bytes() const;
    /// Whether `cell` is a live cell of this heap. It compares addresses
    /// only, never reading `cell`, so it may be given one already freed;
    /// it walks every cell (for tests and checks).
    bool contains(const GCCell* cell) const;

    struct KindCount {
        size_t cells = 0;
        size_t bytes = 0;
        size_t deadCells = 0;
        size_t deadBytes = 0;
    };

    struct DryRun {
        size_t cells = 0;
        size_t bytes = 0;
        size_t deadCells = 0;
        size_t deadBytes = 0;
        double milliseconds = 0;
        std::map<std::string, KindCount> kinds;  // by C++ class name

        /// "would free N of M cells (X of Y KB)", then the kinds that free the most
        std::string summary(size_t topKinds = 8) const;
    };

    /**
     * @brief Marks from `roots` and counts what a collection would free
     *
     * Nothing is freed and no mark is left behind. `each`, if given, sees
     * every registered cell and whether it was reached.
     */
    DryRun dryRun(const std::function<void(Tracer&)>& roots,
                  const std::function<void(const GCCell&, bool live)>& each = nullptr);

    /// Hands the tracer every registered root (VMs, GCRoots, holders)
    void traceRegisteredRoots(Tracer& tracer) const;
    /// Without the sources that hold only pinned cells (minor and major)
    void traceRootsHoldingCollectable(Tracer& tracer) const;

    enum class Kind : uint8_t {
        Minor,  // young cells only
        Major,  // every collectable cell; pinned cells through the remembered set
        Full,   // every cell traced, as in 1.4e; rebuilds the remembered set
        Realm,  // from the registered roots only: frees pinned cells too
    };
    static const char* kindLabel(Kind kind);

    struct Collection {
        Kind kind = Kind::Major;
        size_t cells = 0;       // cells the sweep looked at
        size_t swept = 0;        // freed (or, in verify mode, poisoned)
        size_t sweptBytes = 0;
        double milliseconds = 0; // the whole pause
        double markMilliseconds = 0;
        double finalizeMilliseconds = 0;
        size_t remembered = 0;   // remembered cells traced as roots
        bool deferred = false;   // the dead cells' destructors run later, in slices
    };

    /**
     * @brief Frees the collectable cells nothing reaches
     *
     * Marks from the registered roots, the remembered set and the young
     * pinned cells (Full: every pinned cell), lets live cells drop dead weak
     * entries, then runs the destructors of all dead cells before freeing
     * any of them, so no destructor sees freed memory. Minor frees only
     * young cells. Only at a task boundary or a safepoint: no C++ frame holds
     * a JS value.
     *
     * With `deferFinalize` the dead cells are only unlinked: their
     * destructors run, and their memory is freed, in slices at the next
     * boundaries and safepoints (finalizeSome). A collection first finishes
     * what an earlier one left, so dead memory waits one collection at most.
     */
    Collection collect(Kind kind = Kind::Major, bool deferFinalize = false);

    /**
     * @brief Verify mode (ZEPRA_GC_VERIFY=1): marks from the registered roots
     * and sweeps every cell not reached by poisoning it, never freeing it
     *
     * Every registered cell counts as collectable here, so a missing root
     * shows up: reaching a swept cell again aborts and names its kind, and in
     * an ASan build any use of one is reported as use-after-poison.
     */
    Collection collectForVerify();

    /// A task boundary: no script runs on this thread. A minor collection
    /// once kNurseryBytes were allocated since the last collection, a major
    /// one once the trigger's bytes were allocated since the last major; with
    /// ZEPRA_GC_STRESS=N one at every Nth boundary (every fourth a major).
    /// With ZEPRA_GC_VERIFY=1 it collects for verify instead.
    void taskBoundary();

    /// A safepoint inside a long task: the interpreter is between two
    /// instructions of a script or callback the host started at a task
    /// boundary (VM::execute, VM::callTask), with no builtin or other native
    /// frame above that run, so every JS value is on the VM's stack or in a
    /// root. Collects as taskBoundary
    /// does, but leaves the dead cells' destructors to the next safepoints
    /// (finalizeSome); with ZEPRA_GC_STRESS, only every kStressSafepoints-th
    /// one counts as a boundary (one comes every few thousand instructions).
    void safepoint();
    static constexpr unsigned kStressSafepoints = 64;
    /// Safepoints are on unless ZEPRA_GC_SAFEPOINTS=0 (then only task
    /// boundaries collect, as in 1.4e1)
    bool safepointsEnabled() const { return safepoints_on_; }
    void setSafepointsEnabled(bool on) { safepoints_on_ = on; }

    /// Runs destructors of cells a deferred collection left, then frees
    /// them once all have run, for at most `budgetMs`. True when none is left.
    bool finalizeSome(double budgetMs = kFinalizeSliceMs);
    void finalizeAll() { finalizeSome(1e18); }
    size_t pendingFinalization() const { return doomed_.size() - doomedFreed_; }
    static constexpr double kFinalizeSliceMs = 1.0;

    /// Minor collections are on unless ZEPRA_GC_MINOR=0, which makes every
    /// collection Full; tests may switch it
    bool minorEnabled() const { return minor_; }
    void setMinorEnabled(bool on) { minor_ = on; }
    static constexpr size_t kNurseryBytes = 8u << 20;

    /// Check mode (ZEPRA_GC_CHECK=1): after its own mark, every collection
    /// runs a full mark and aborts on a collectable cell it would have freed
    /// that the full mark reaches, naming the holder (a missing barrier)
    bool checkEnabled() const { return check_; }
    void setCheckEnabled(bool on) { check_ = on; }

    /**
     * @brief A realm (a page's or worker's VM) on this thread is gone
     *
     * Its pinned cells (interfaces, prototypes, compiled code) are now
     * garbage, which no other collection frees: collectClosedRealms() does.
     */
    void realmClosed() { realmClosed_ = true; }
    bool hasClosedRealm() const { return realmClosed_; }

    /**
     * @brief Frees what closed realms left behind; the host calls it from
     * its event loop, when no script runs
     *
     * A Realm collection marks from the registered roots alone, as verify
     * mode does, and frees every cell not reached, pinned or not. The
     * destructors run in slices of `budgetMs`: call it again until it
     * returns true (nothing left to do). `freed`, if given, is set when this
     * call finished the work, so the host can hand free pages back.
     */
    bool collectClosedRealms(double budgetMs = 4.0, bool* freed = nullptr);

    /// What the barrier and the remembered set look like now
    size_t rememberedCount() const { return remembered_.size(); }
    size_t pinnedHolderCount() const { return pinnedHolders_.size(); }
    size_t youngCount() const { return listCount_[Young]; }
    size_t barrierHitsOnUnregistered() const { return byValueWrites_; }

    static bool verifyMode();
    static unsigned stressInterval();

    /// Freeing is on unless ZEPRA_GC=0; tests may switch it
    bool freeingEnabled() const { return freeing_; }
    void setFreeingEnabled(bool on) { freeing_ = on; }

    /// The major trigger: a major collection is due once this many bytes
    /// were allocated since the last one. 8 MB, then half the live size
    /// after each (the heap may grow to 1.5x what survived).
    size_t triggerBytes() const { return trigger_; }
    size_t allocatedSinceCollection() const { return allocatedSince_; }
    static constexpr size_t kMinTriggerBytes = 8u << 20;

    /// Totals since the thread started
    size_t collections() const { return collections_; }
    size_t allocatedTotal() const { return allocatedTotal_; }  // bytes
    size_t freedCells() const { return freedCells_; }
    size_t peakBytes() const { return peakBytes_; }
    void resetPeakBytes() { std::lock_guard<std::mutex> lock(mutex_); peakBytes_ = bytes_; }

    /// The kind of a cell swept in verify mode that holds `address`, or null
    const char* sweptKindAt(const void* address) const;

private:
    CellHeap() = default;
    friend class GCCell;
    friend class RootSource;

    friend class Tracer;

    enum List : uint8_t { Young = 0, Old = 1, Pinned = 2, kLists = 3 };

    void link(GCCell* cell, size_t size);
    void unlink(GCCell* cell);
    void pushOn(GCCell* cell, List list);
    void takeOff(GCCell* cell);
    void linkRoot(RootSource* root);
    void unlinkRoot(RootSource* root);
    template<typename F> void forEachCell(F&& f);
    void remember(const GCCell* cell);
    void holdsCollectable(const GCCell* cell, bool holds);
    void forget(const GCCell* cell);
    void afterTrace(const GCCell* cell, bool holdsCollectable);
    void unstick();  // clears every mark: the next collection must be Full
    void boundary(bool atSafepoint);
    static bool isYoung(const GCCell* c) { return c->gcList_ == Young; }
    void check(Kind kind);

    RootSource* firstRoot_ = nullptr;
    RootSource* firstPinnedRoot_ = nullptr;  // sources holding only pinned cells
    unsigned boundaries_ = 0;
    unsigned safepoints_ = 0;
    bool freeing_ = true;
    bool minor_ = true;
    bool safepoints_on_ = true;
    bool check_ = false;
    bool realmClosed_ = false;      // a Realm collection is due
    bool realmFinalizing_ = false;  // it ran; its destructors are not done
    bool needFull_ = false;  // marks were cleared, or a by-value cell was written
    size_t trigger_ = kMinTriggerBytes;
    size_t allocatedSince_ = 0;
    size_t allocatedTotal_ = 0;
    size_t allocatedSinceMajor_ = 0;
    size_t byValueWrites_ = 0;
    std::unordered_set<const GCCell*> remembered_;      // written since the last collection
    std::unordered_set<const GCCell*> pinnedHolders_;   // pinned cells holding collectable ones
    std::unordered_set<GCCell*> weakHolders_;  // old cells that hold weak entries
    size_t collections_ = 0;
    size_t freedCells_ = 0;
    size_t peakBytes_ = 0;
    std::map<const char*, std::pair<size_t, std::string>> swept_;  // start -> (size, kind)

    // Dead cells of a deferred collection: destructors run up to
    // doomedFinalized_, then (once all have run) memory is freed up to doomedFreed_
    struct Doomed { GCCell* cell; void* start; uint8_t alignLog2; };
    static constexpr size_t kDoomedKept = 512u << 10;  // entries, 12 MB
    std::vector<Doomed> doomed_;
    size_t doomedFinalized_ = 0;
    size_t doomedFreed_ = 0;
    bool finalizing_ = false;

    mutable std::mutex mutex_;
    GCCell* heads_[kLists] = {nullptr, nullptr, nullptr};
    size_t listCount_[kLists] = {0, 0, 0};
    size_t count_ = 0;
    size_t bytes_ = 0;
};

} // namespace Zepra::Runtime
