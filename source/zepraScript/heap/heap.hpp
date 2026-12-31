#pragma once

// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file heap.hpp
 * @brief The garbage collector: include this to use it
 *
 * Every JS object and upvalue cell derives from GCCell. A cell made with
 * `new` registers in its thread's CellHeap; one that lives by value (on the
 * stack, as a member, in a static) never registers and is never swept.
 *
 * A cell is freed by a collection once nothing reaches it from a registered
 * root (step 1.4j of the beta plan ended pinning). Collections run only at
 * task boundaries and safepoints, so C++ locals need no root; a cell C++
 * keeps between tasks does. ZEPRA_GC=0 turns freeing off.
 *
 * Young and old: a cell that survives a collection is old and stays marked.
 * A minor collection marks and frees only young cells; a major one marks
 * everything. The remembered set holds the old cells written since the last
 * collection (they may reach a young cell). Every store of a cell into a
 * cell goes through gcWrite() (the write barrier), which keeps that set.
 * ZEPRA_GC_MINOR=0 makes every collection major; ZEPRA_GC_CHECK=1 checks
 * each collection against a full mark of its own.
 *
 * Marking in steps: a major collection that a boundary or safepoint starts
 * marks the old cells a few milliseconds at a time, at the boundaries and
 * safepoints that follow, and ends with a final step: the roots again, the
 * young cells, the weak step and the sweep. ZEPRA_GC_INCREMENTAL=0 makes a
 * major mark in one pause, as collect(Kind::Major) always does.
 *
 * The mark bit of an old cell means "old" and stays set, so a major marks
 * old cells with its epoch instead: an old cell is reached by the major in
 * progress when its epoch is the heap's. Minor collections go on in between
 * and never read the epoch. The invariant while a major marks in steps: an
 * old cell the major has traced holds no old cell it has not reached,
 * except through a young cell.
 *   - gcWrite() of an old target that is not reached yet marks it and queues
 *     it, whatever the holder (the holder may have been traced already).
 *   - A young cell is not marked before the final step, and a store into
 *     one needs no barrier: the final step traces every young cell reachable
 *     from the roots and from the remembered old cells, in the pause.
 *   - A young cell that a minor in between makes old is marked and queued.
 *   - Roots have no barrier: the final step traces them again.
 *   - A cell by value is traced within the step that reached it, and never
 *     kept between steps; a store of a young cell into one (its holder is
 *     unknown), a realm closing, or collect(Kind::Major) abandons the marking
 *     done so far, and the next major starts from nothing.
 *
 * The module, one job per file:
 *   cell.hpp/.cpp        GCCell: registration, the barrier's fast path
 *   cell_blocks.hpp/.cpp memory for small cells: blocks of one size class
 *   tracer.hpp           Tracer, what trace() overrides call
 *   roots.hpp/.cpp       RootSource, RootTracer, KeptCells, GCRoot
 *   write_barrier.cpp    the barrier's slow path, the remembered set
 *   marking.cpp          the mark worklist and WeakMap entries (ephemerons)
 *   heap.cpp             CellHeap: cell lists, counters, when to collect
 *   collector.cpp        a collection: mark, weak step, sweep; closed realms
 *   incremental.cpp      a major that marks in steps: start, step, when one is due
 *   finalizer.cpp        destructors of dead cells, in time slices
 *   verifier.cpp         ZEPRA_GC_VERIFY: poison instead of free
 *   heap_census.cpp      dryRun: what a collection would free, by kind
 */

#include "heap/cell.hpp"
#include "heap/cell_blocks.hpp"
#include "heap/roots.hpp"
#include "heap/tracer.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Zepra::Runtime {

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
    /// Live cells and what they own outside themselves (GCCell::gcOwnedBytes);
    /// so do all the byte counts and triggers below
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

    enum class Kind : uint8_t {
        Minor,  // young cells only
        Major,  // every cell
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
        size_t steps = 0;        // Major: marking steps before this pause
        double stepMilliseconds = 0;  // and the time they took, in all
        bool deferred = false;   // the dead cells' destructors run later, in slices
    };

    /**
     * @brief Frees the cells nothing reaches
     *
     * Marks from the registered roots (Minor: and the remembered set), lets
     * live cells drop dead weak entries, then runs the destructors of all
     * dead cells before freeing any of them, so no destructor sees freed
     * memory. Minor frees only young cells. Only at a task boundary or a
     * safepoint: no C++ frame holds a JS value.
     *
     * A Major here marks in one pause and frees everything unreachable now:
     * marking that a major in steps has done so far is dropped.
     *
     * With `deferFinalize` the dead cells are only unlinked: their
     * destructors run, and their memory is freed, in slices at the next
     * boundaries and safepoints (finalizeSome). A collection first finishes
     * what an earlier one left, so dead memory waits one collection at most.
     */
    Collection collect(Kind kind = Kind::Major, bool deferFinalize = false);

    /**
     * @brief A major collection that marks in steps (see the file comment)
     *
     * Boundaries and safepoints run these themselves; the host's closed-realm
     * and idle paths and tests call them. startMajor() is false when a major
     * cannot mark in steps now (verify mode, freeing or minors off, or a
     * store into a cell by value since the last collection). markSome() marks
     * for about `budgetMs` and is true once nothing is left to mark;
     * finishMajor() is the final step, and marks in one pause what is left.
     */
    bool startMajor();
    bool markSome(double budgetMs = kMarkSliceMs);
    Collection finishMajor(bool deferFinalize = false);
    bool majorInProgress() const { return marking_; }
    static constexpr double kMarkSliceMs = 5.0;
    /// A step is due this long after the last one, or once this much was allocated
    static constexpr size_t kMarkStepBytes = 1u << 20;
    /// Majors mark in steps unless ZEPRA_GC_INCREMENTAL=0; tests may switch it
    bool incrementalEnabled() const { return incremental_; }
    void setIncrementalEnabled(bool on) { incremental_ = on; }
    /// Off: boundaries and safepoints leave a major in progress alone (tests
    /// that step it themselves)
    void setMajorStepsAtBoundaries(bool on) { stepsAtBoundaries_ = on; }
    /// Majors in steps that were dropped before their final step, and the
    /// marking steps run in all
    size_t abandonedMajors() const { return abandonedMajors_; }
    size_t markSteps() const { return markSteps_; }

    /**
     * @brief Verify mode (ZEPRA_GC_VERIFY=1): marks from the registered roots
     * and sweeps every cell not reached by poisoning it, never freeing it
     *
     * A missing root shows up: reaching a swept cell again aborts and names its kind, and in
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
    /// With ZEPRA_GC_STRESS a major marks in short steps over this many
    /// boundaries, a minor collection before each, then runs its final step
    static constexpr unsigned kStressMarkSteps = 6;
    /// Safepoints are on unless ZEPRA_GC_SAFEPOINTS=0 (then only task
    /// boundaries collect, as in 1.4e1)
    bool safepointsEnabled() const { return safepoints_on_; }
    void setSafepointsEnabled(bool on) { safepoints_on_ = on; }

    /**
     * @brief For a host that is idle: no script ran and no input came for a
     * while. A major collection, its destructors left to finalizeSome, if a
     * quarter of the major trigger (an eighth of the live bytes at the last
     * major), and at least kMinTriggerBytes, were allocated since then: an idle
     * page with a slow timer does not pay for a major every few seconds.
     *
     * The triggers count allocation, so a page that drops a large live set
     * and goes quiet keeps it as garbage until it allocates again. Only at a
     * task boundary. True if it collected.
     *
     * With a budget the major marks in steps: this call starts it or marks
     * for about `budgetMs`, and the host calls again while majorInProgress().
     */
    bool collectWhenIdle(double budgetMs = 0);
    size_t allocatedSinceMajor() const { return allocatedSinceMajor_; }

    /// Runs destructors of cells a deferred collection left, then frees
    /// them once all have run, for at most `budgetMs`. True when none is left.
    bool finalizeSome(double budgetMs = kFinalizeSliceMs);
    void finalizeAll() { finalizeSome(1e18); }
    /// Gives back the list of dead cells, kept for the next collection: after
    /// a large one it is 12 MB
    void releaseSpareMemory();
    size_t pendingFinalization() const { return doomed_.size() - doomedFreed_; }
    static constexpr double kFinalizeSliceMs = 1.0;

    /// Minor collections are on unless ZEPRA_GC_MINOR=0, which makes every
    /// collection Major; tests may switch it
    bool minorEnabled() const { return minor_; }
    void setMinorEnabled(bool on) { minor_ = on; }
    static constexpr size_t kNurseryBytes = 8u << 20;

    /// Check mode (ZEPRA_GC_CHECK=1): after its own mark, every collection
    /// runs a full mark and aborts on a cell it would have freed
    /// that the full mark reaches, naming the holder (a missing barrier)
    bool checkEnabled() const { return check_; }
    void setCheckEnabled(bool on) { check_ = on; }

    /**
     * @brief A realm (a page's or worker's VM) on this thread is gone
     *
     * Its cells (interfaces, prototypes, compiled code) are garbage now, but
     * no allocation may bring the next major: collectClosedRealms() does it.
     */
    void realmClosed();
    bool hasClosedRealm() const { return realmClosed_; }

    /**
     * @brief Frees what closed realms left behind; the host calls it from
     * its event loop, when no script runs
     *
     * A major collection with nothing on the stack. It marks for `budgetMs` a
     * call, or for `markMs` if that is longer (in one pause with
     * ZEPRA_GC_INCREMENTAL=0). Another realm that closes meanwhile starts the
     * marking again, so slices too short never finish while tabs close one
     * after another. The dead cells' destructors run in slices of `budgetMs`:
     * call it again until it returns true (nothing left to do). `freed`, if
     * given, is set when this call finished the work, so the host can hand
     * free pages back.
     */
    bool collectClosedRealms(double budgetMs = 4.0, bool* freed = nullptr, double markMs = 0);

    /**
     * @brief Young cells that old cells nobody can list came to reach, kept
     * alive by the next collection (which makes them old)
     *
     * The barrier for a write into data that many cells share: a function
     * compiled on its first call gives its body to every closure of it, and
     * old ones among them hold the body's constants from then on.
     */
    void keepUntilOld(const std::vector<Value>& values);

    /// Called at the end of each major collection that frees (not in verify
    /// mode), after its sweep: the roots and every live cell were traced.
    /// It must not allocate cells. Bytecode flushing ages function bodies here.
    void setAfterMajor(void (*hook)()) { afterMajor_ = hook; }

    /// What the barrier and the remembered set look like now
    size_t rememberedCount() const { return remembered_.size(); }
    size_t youngCount() const { return listCount_[Young]; }
    size_t barrierHitsOnUnregistered() const { return byValueWrites_; }

    /**
     * @brief While one lives, nothing collects: a debugger paused a script
     * where a builtin below it may hold a value the collector cannot see,
     * and the event loop runs on meanwhile
     */
    class Hold {
    public:
        Hold() : heap_(CellHeap::current()) { ++heap_.holds_; }
        ~Hold() { --heap_.holds_; }
        Hold(const Hold&) = delete;
        Hold& operator=(const Hold&) = delete;
    private:
        CellHeap& heap_;
    };
    bool held() const { return holds_ != 0; }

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
    /// Cell bytes collections found dead, in all (freed once their
    /// destructors ran: pendingFinalization() is 0)
    size_t sweptBytes() const { return sweptBytes_; }
    size_t peakBytes() const { return peakBytes_; }
    void resetPeakBytes() { std::lock_guard<std::mutex> lock(mutex_); peakBytes_ = bytes_; }

    /// The kind of a cell swept in verify mode that holds `address`, or null
    const char* sweptKindAt(const void* address) const;

private:
    CellHeap() = default;
    friend class GCCell;
    friend class RootSource;

    friend class Tracer;

    enum List : uint8_t { Young = 0, Old = 1, kLists = 2 };

    void link(GCCell* cell, size_t size);
    void addOwned(const GCCell* cell, size_t bytes);
    void countAllocated(size_t bytes);
    void unlink(GCCell* cell);
    void pushOn(GCCell* cell, List list);
    void takeOff(GCCell* cell);
    void linkRoot(RootSource* root);
    void unlinkRoot(RootSource* root);
    template<typename F> void forEachCell(F&& f);
    void remember(const GCCell* cell);
    void forget(const GCCell* cell);
    void unstick();  // clears every mark: the next collection must be Major
    void boundary(bool atSafepoint);
    static bool isYoung(const GCCell* c) { return c->gcList_ == Young; }
    void check(bool major);
    Collection run(Kind kind, bool deferFinalize, bool finishMarking);
    void minorLocked(Collection& result);
    void majorFinalLocked(Collection& result);
    void doom(GCCell* cell, Collection& result);
    bool canMarkInSteps() const;
    void beginMajorLocked();
    void abandonMajorLocked();
    bool markSomeLocked(double budgetMs);
    void advanceMajor(bool atSafepoint, double budgetMs);
    void markFromBarrier(const GCCell* target);
    bool takeDeadQueued(const GCCell* cell);

    RootSource* firstRoot_ = nullptr;
    unsigned holds_ = 0;
    unsigned boundaries_ = 0;
    unsigned safepoints_ = 0;
    bool freeing_ = true;
    bool minor_ = true;
    bool safepoints_on_ = true;
    bool check_ = false;
    bool realmClosed_ = false;      // a closed realm's cells are to be freed
    bool realmNurseryDone_ = false; // the minor before its major ran
    bool realmFinalizing_ = false;  // it ran; its destructors are not done
    void (*afterMajor_)() = nullptr;
    bool needMajor_ = false;  // marks were cleared, or a by-value cell was written

    // A major that marks in steps (incremental.cpp)
    bool incremental_ = true;
    bool stepsAtBoundaries_ = true;
    bool marking_ = false;       // between beginMajorLocked and the final step
    bool rootsTraced_ = false;   // its first step ran
    uint8_t epoch_ = 0;          // of the major in progress, or of the last one
    unsigned epochsInUse_ = 1;   // epochs old cells may carry
    Tracer major_;               // its worklist lasts between steps
    size_t majorSteps_ = 0;
    double majorStepMs_ = 0;
    bool stepSkipped_ = false;   // the last boundary ran a minor instead of a step
    size_t majorStartBytes_ = 0;
    size_t allocatedAtStep_ = 0;
    double lastStepEndMs_ = 0;
    unsigned stressSteps_ = 0;
    size_t abandonedMajors_ = 0;
    size_t markSteps_ = 0;
    // Queued cells destroyed by their owner: skipped when the worklist gets to them
    std::unordered_map<const GCCell*, unsigned> deadQueued_;
    size_t trigger_ = kMinTriggerBytes;
    size_t allocatedSince_ = 0;
    size_t allocatedTotal_ = 0;
    size_t allocatedSinceMajor_ = 0;
    size_t byValueWrites_ = 0;
    std::unordered_set<const GCCell*> remembered_;      // written since the last collection
    std::vector<const GCCell*> keptUntilOld_;           // keepUntilOld: roots of the next collection
    std::unordered_set<GCCell*> weakHolders_;  // old cells that hold weak entries
    size_t collections_ = 0;
    size_t freedCells_ = 0;
    size_t sweptBytes_ = 0;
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
    GCCell* heads_[kLists] = {nullptr, nullptr};
    size_t listCount_[kLists] = {0, 0};
    size_t count_ = 0;
    size_t bytes_ = 0;
};
} // namespace Zepra::Runtime
