/**
 * @file gc_cell_tests.cpp
 * @brief Cell registration, tracing and the dry run (beta plan step 1.4a)
 *
 * The dry run marks from the roots a test gives it and reports which cells a
 * collection would free; the later parts test the collector itself.
 */

#include <gtest/gtest.h>
#include <algorithm>
#include "runtime/execution/context.hpp"
#include "runtime/execution/global_object.hpp"
#include "runtime/execution/vm.hpp"
#include "builtins/set.hpp"
#include "builtins/typed_array.hpp"
#include "builtins/weakmap.hpp"
#include "runtime/objects/function.hpp"
#include "heap/heap.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

using namespace Zepra::Runtime;

namespace gctest {

// A kind of its own, so the dry run's per-kind counts are this test's only
class Probe : public Object {};

// Holds an Object by value inside a heap block that is not a cell
struct Holder {
    Object inner;
};

// The cells a dry run reached, among all registered cells
struct Reached {
    std::unordered_set<const GCCell*> live;
    std::unordered_set<const GCCell*> dead;
    CellHeap::DryRun run;

    explicit Reached(const std::function<void(Tracer&)>& roots) {
        run = CellHeap::current().dryRun(roots, [this](const GCCell& c, bool isLive) {
            (isLive ? live : dead).insert(&c);
        });
    }
    bool isLive(const GCCell* c) const { return live.count(c) > 0; }
    bool isDead(const GCCell* c) const { return dead.count(c) > 0; }
};

} // namespace gctest

using gctest::Probe;
using gctest::Reached;

// =============================================================================
// Registration
// =============================================================================

TEST(GCCell, NewRegistersAndByValueDoesNot) {
    CellHeap& heap = CellHeap::current();
    delete new String("warm-up");  // the first String also makes the shared String prototype
    size_t before = heap.cellCount();

    auto* onHeap = new Object();
    EXPECT_TRUE(onHeap->isGCRegistered());
    EXPECT_TRUE(heap.contains(onHeap));
    EXPECT_EQ(heap.cellCount(), before + 1);

    Object byValue;  // on the stack: never registered, never swept
    EXPECT_FALSE(byValue.isGCRegistered());

    auto holder = std::make_unique<gctest::Holder>();  // a member of a non-cell
    EXPECT_FALSE(holder->inner.isGCRegistered());

    struct Plain : GCCell {};  // (objects cannot be copied)
    GCRoot<Plain> original(new Plain());
    auto* copy = new Plain(*original.get());  // a copy is a new cell of its own
    EXPECT_TRUE(copy->isGCRegistered());
    Plain byValueCopy(*original.get());
    EXPECT_FALSE(byValueCopy.isGCRegistered());

    // A cell made while another's `new` is pending registers on its own
    auto* withString = new Object();
    withString->set("s", Value::string(new String("nested")));
    EXPECT_TRUE(withString->get("s").asString()->isGCRegistered());

    EXPECT_EQ(heap.cellCount(), before + 5);
    delete copy;
    delete onHeap;
    EXPECT_EQ(heap.cellCount(), before + 3);
}

// =============================================================================
// Marking
// =============================================================================

TEST(GCCell, DryRunCountsReachableAndUnreachable) {
    // root -> a -(property)-> b, a -(element)-> c -(string)-> s, a -(accessor)-> getter
    auto* root = new Probe();
    auto* a = new Probe();
    auto* b = new Probe();
    auto* c = new Probe();
    auto* getter = new Probe();
    auto* s = new String("reachable");
    root->set("a", Value::object(a));
    a->set("b", Value::object(b));
    a->set(0u, Value::object(c));
    c->set("text", Value::string(s));
    PropertyDescriptor accessor;
    accessor.getter = Value::object(getter);
    a->defineProperty("viaGetter", accessor);

    // Unreachable: a chain d -> e and a cycle f <-> g
    auto* d = new Probe();
    auto* e = new Probe();
    auto* f = new Probe();
    auto* g = new Probe();
    d->set("e", Value::object(e));
    f->set("g", Value::object(g));
    g->set("f", Value::object(f));

    // A by-value object is traced through when reached, but never counted
    Object local;
    auto* h = new Probe();
    local.set("h", Value::object(h));
    root->set("local", Value::object(&local));

    size_t cellsBefore = CellHeap::current().cellCount();
    Reached reached([&](Tracer& t) { t.cell(root); });

    for (const GCCell* live : std::initializer_list<const GCCell*>{root, a, b, c, getter, s, h})
        EXPECT_TRUE(reached.isLive(live));
    for (const GCCell* dead : std::initializer_list<const GCCell*>{d, e, f, g})
        EXPECT_TRUE(reached.isDead(dead));
    EXPECT_FALSE(reached.isLive(&local));
    EXPECT_FALSE(reached.isDead(&local));

    const auto& probes = reached.run.kinds.at("gctest::Probe");
    EXPECT_EQ(probes.cells, 10u);
    EXPECT_EQ(probes.deadCells, 4u);
    EXPECT_GE(probes.deadBytes, 4 * sizeof(Probe));

    // Nothing was freed, and no mark was left behind
    EXPECT_EQ(CellHeap::current().cellCount(), cellsBefore);
    Reached again([&](Tracer& t) { t.cell(root); });
    EXPECT_EQ(again.run.kinds.at("gctest::Probe").deadCells, 4u);
    Reached noRoots(nullptr);
    EXPECT_EQ(noRoots.run.kinds.at("gctest::Probe").deadCells, 10u);  // h too: only reached through root
    EXPECT_NE(noRoots.run.summary().find("would free"), std::string::npos);

    root->set("local", Value::undefined());
}

TEST(GCCell, LongChainsMarkWithoutRecursion) {
    // Recursive marking would overflow the stack on a chain this long
    auto* head = new Probe();
    Object* tail = head;
    for (int i = 0; i < 300000; ++i) {
        auto* next = new Probe();
        tail->set("next", Value::object(next));
        tail = next;
    }
    Reached reached([&](Tracer& t) { t.cell(head); });
    EXPECT_TRUE(reached.isLive(tail));
}

// =============================================================================
// Every cell kind traces what it holds
// =============================================================================

class GCCellScript : public ::testing::Test {
protected:
    GCCellScript() : context_(&vm_) {
        global_ = new GlobalObject(&context_);
        global_->initialize();
        global_->installInto(vm_);
    }

    void run(const std::string& source) {
        void* chunk = vm_.compile(source, "gc_cell_test");
        ASSERT_NE(chunk, nullptr) << source;
        ExecutionResult result = vm_.execute(static_cast<const Zepra::Bytecode::BytecodeChunk*>(chunk));
        ASSERT_EQ(result.status, ExecutionResult::Status::Success) << result.error;
    }

    // The cell a global holds (an object or a string)
    const GCCell* cellOf(const std::string& name) {
        Value v = vm_.getGlobal(name);
        if (v.isObject()) return v.asObject();
        if (v.isString()) return v.asString();
        ADD_FAILURE() << name << " holds no cell";
        return nullptr;
    }

    // Roots: only these globals' values
    Reached reachFrom(const std::vector<std::string>& names) {
        std::vector<Value> roots;
        for (const auto& n : names) roots.push_back(vm_.getGlobal(n));
        return Reached([roots](Tracer& t) { t.values(roots); });
    }

    VM vm_{nullptr};
    Context context_;
    GlobalObject* global_;
};

TEST_F(GCCellScript, ClosuresKeepTheirUpvalues) {
    run("function make() { var hidden = {secret: 42}; var s = 'abc' + Math.random();"
        "  return function () { return [hidden, s]; }; }"
        "var keep = make();"
        "var hidden = keep()[0]; var text = keep()[1];");
    const GCCell* hidden = cellOf("hidden");
    const GCCell* text = cellOf("text");
    Reached withClosure = reachFrom({"keep"});
    EXPECT_TRUE(withClosure.isLive(hidden));
    EXPECT_TRUE(withClosure.isLive(text));
    Reached without = reachFrom({});
    EXPECT_TRUE(without.isDead(hidden));
}

TEST_F(GCCellScript, CollectionsPromisesProxiesAndBoundFunctions) {
    run("var mapKey = {k: 1}, mapValue = {v: 1}; var map = new Map([[mapKey, mapValue]]);"
        "var member = {m: 1}; var set = new Set([member]);"
        "var onFulfilled = function () {}; var promise = new Promise(function () {});"
        "promise.then(onFulfilled);"
        "var target = {t: 1}, handler = {h: 1}; var proxy = new Proxy(target, handler);"
        "var boundThis = {b: 1}, boundArg = {a: 1}, inner = function () {};"
        "var bound = inner.bind(boundThis, boundArg);"
        "var error = new Error('e', {cause: {c: 1}}); var cause = error.cause;");
    const char* held[] = {"mapKey", "mapValue", "member", "onFulfilled", "target", "handler",
                          "boundThis", "boundArg", "inner", "cause"};
    std::vector<const GCCell*> cells;
    for (const char* n : held) cells.push_back(cellOf(n));

    Reached reached = reachFrom({"map", "set", "promise", "proxy", "bound", "error"});
    for (size_t i = 0; i < cells.size(); ++i) EXPECT_TRUE(reached.isLive(cells[i])) << held[i];

    Reached none = reachFrom({});
    for (size_t i = 0; i < cells.size(); ++i) EXPECT_TRUE(none.isDead(cells[i])) << held[i];
}

TEST_F(GCCellScript, WeakMapEntriesLiveOnlyWithTheirKey) {
    run("var weak = new WeakMap(); var liveKey = {}; var deadKey = {};"
        "var liveValue = {l: 1}, deadValue = {d: 1};"
        "weak.set(liveKey, liveValue); weak.set(deadKey, deadValue);"
        "var weakRef = new WeakRef(deadKey);");
    const GCCell* liveValue = cellOf("liveValue");
    const GCCell* deadKey = cellOf("deadKey");
    const GCCell* deadValue = cellOf("deadValue");

    Reached reached = reachFrom({"weak", "liveKey", "weakRef"});
    EXPECT_TRUE(reached.isLive(liveValue));
    EXPECT_TRUE(reached.isDead(deadKey));   // a WeakRef does not keep its target
    EXPECT_TRUE(reached.isDead(deadValue)); // nor a WeakMap its entry's value

    // The key reached through the value of another entry (a chain of ephemerons)
    run("var chainStart = {}; var chainEnd = {end: 1}; weak.set(chainStart, deadKey);"
        "weak.set(deadKey, chainEnd);");
    Reached chained = reachFrom({"weak", "chainStart"});
    EXPECT_TRUE(chained.isLive(deadKey));
    EXPECT_TRUE(chained.isLive(cellOf("chainEnd")));
}

TEST_F(GCCellScript, SuspendedGeneratorsKeepTheirFrame) {
    run("function* gen(arg) { var local = {inFrame: 1}; yield local; return arg; }"
        "var argument = {arg: 1}; var it = gen(argument); var local = it.next().value;");
    const GCCell* argument = cellOf("argument");
    const GCCell* local = cellOf("local");
    Reached reached = reachFrom({"it"});
    EXPECT_TRUE(reached.isLive(argument));
    EXPECT_TRUE(reached.isLive(local));
}

// =============================================================================
// Roots (step 1.4b)
// =============================================================================

namespace {

// Marks from every registered root only, as a collection does
Reached reachFromRegisteredRoots() {
    return Reached([](Tracer& t) { CellHeap::current().traceRegisteredRoots(t); });
}

} // namespace

TEST(GCRoots, HandlesKeepTheirCellsAlive) {
    auto* held = new Probe();
    auto* heldByValue = new Probe();
    auto* dropped = new Probe();
    {
        GCRoot<Probe> root(held);
        ValueRoot valueRoot(Value::object(heldByValue));
        Reached reached = reachFromRegisteredRoots();
        EXPECT_TRUE(reached.isLive(held));
        EXPECT_TRUE(reached.isLive(heldByValue));
        EXPECT_TRUE(reached.isDead(dropped));
    }
    Reached after = reachFromRegisteredRoots();  // the handles are gone
    EXPECT_TRUE(after.isDead(held));
    EXPECT_TRUE(after.isDead(heldByValue));
}

TEST_F(GCCellScript, TheVMRootsItsGlobalsAndIntrinsics) {
    run("var kept = {k: 1}; let lexical = {l: 1}; var dropped = {d: 1};"
        "var closure = (function () { var hidden = {h: 1}; return function () { return hidden; }; })();"
        "var hidden = closure();");
    const GCCell* dropped = cellOf("dropped");
    run("dropped = null;");
    Reached reached = reachFromRegisteredRoots();
    EXPECT_TRUE(reached.isLive(cellOf("kept")));
    EXPECT_TRUE(reached.isLive(cellOf("hidden")));
    EXPECT_TRUE(reached.isLive(global_));
    EXPECT_TRUE(reached.isDead(dropped));
}

// Collections sweep (poison) every unreached cell of this process, so each
// test that collects runs in a child process of its own
using GCVerifyDeathTest = GCCellScript;

TEST_F(GCVerifyDeathTest, ReachingASweptCellAgainAborts) {
    EXPECT_DEATH({
        auto* onlyCxx = new Probe();  // a C++ holder that is not a root
        CellHeap::current().collectForVerify();
        GCRoot<Probe> late(onlyCxx);  // now something roots it: too late
        CellHeap::current().collectForVerify();
    }, "swept gctest::Probe was reached again");
}

TEST_F(GCVerifyDeathTest, SuspendedAsyncFunctionsAndPromiseJobsSurvive) {
    EXPECT_EXIT({
        run("var log = []; var resume;"
            "async function waits() { var local = {v: 'local'}; await new Promise(function (r) { resume = r; });"
            "  log.push(local.v); var again = await Promise.all([Promise.resolve({n: 1}), 2]); log.push(again[0].n); }"
            "async function only() { var mine = {v: 'only'}; await null; await null; log.push(mine.v); }"
            "waits(); only();");
        CellHeap::current().collectForVerify();
        run("resume(); [3, 4].map(function (x) { return x; }).forEach(function (x) { log.push(x); });");
        CellHeap::current().collectForVerify();
        run("var r = log.join(',');");
        bool ok = vm_.getGlobal("r").toString() == "only,3,4,local,1";
        if (!ok) std::fprintf(stderr, "log: %s\n", vm_.getGlobal("r").toString().c_str());
        std::exit(ok ? 0 : 1);
    }, ::testing::ExitedWithCode(0), "");
}

// =============================================================================
// Weak references (step 1.4d): a collection's weak step drops dead WeakMap
// and WeakSet entries and clears dead WeakRef targets, so nothing reaches a
// swept cell through them
// =============================================================================

TEST_F(GCVerifyDeathTest, WeakEntriesAndRefsDropDeadCells) {
    EXPECT_EXIT({
        run("var wm = new WeakMap(); var ws = new WeakSet(); var ref;"
            "(function () { var k = {}; wm.set(k, {v: 1}); ws.add(k); ref = new WeakRef(k); })();"
            "var live = {}; wm.set(live, {v: 2}); ws.add(live); var liveRef = new WeakRef(live);");
        CellHeap::current().collectForVerify();   // the key dies here
        CellHeap::current().collectForVerify();   // its entry must not be followed again
        run("var r = String(ref.deref()) + ',' + wm.get(live).v + ',' + ws.has(live) + ','"
            " + (liveRef.deref() === live);");
        bool ok = vm_.getGlobal("r").toString() == "undefined,2,true,true";
        if (!ok) std::fprintf(stderr, "r: %s\n", vm_.getGlobal("r").toString().c_str());
        std::exit(ok ? 0 : 1);
    }, ::testing::ExitedWithCode(0), "");
}

// =============================================================================
// Freeing (steps 1.4e and 1.4j): cells nothing reaches are freed at task
// boundaries. All destructors run before any free.
// =============================================================================

namespace gctest {

// Records its destruction, and what it could still read of its peer then
struct Finalized : public Object {
    static std::vector<const void*>& destroyed() { static std::vector<const void*> d; return d; }
    // freedCells() as each destructor ran: unchanged while finalizers run
    static std::vector<size_t>& freedSeen() { static std::vector<size_t> f; return f; }
    static std::vector<int>& peerMarks() { static std::vector<int> m; return m; }

    Finalized* peer = nullptr;
    int mark = 0x5EED;
    char pad[256] = {};

    ~Finalized() override {
        destroyed().push_back(this);
        freedSeen().push_back(CellHeap::current().freedCells());
        if (peer) peerMarks().push_back(peer->mark);  // ASan: must not be freed yet
        mark = 0;
    }
    void trace(Tracer& t) const override { Object::trace(t); t.cell(peer); }

    static bool wasDestroyed(const void* p) {
        for (const void* d : destroyed()) if (d == p) return true;
        return false;
    }
    static void reset() { destroyed().clear(); freedSeen().clear(); peerMarks().clear(); }
};

} // namespace gctest

using gctest::Finalized;

TEST(GCFreeing, FreesWhatNoRootReaches) {
    Finalized::reset();
    auto* unrooted = new Finalized();  // held by this C++ local alone
    auto* heldByRooted = new Finalized();
    auto* rooted = collectable(new Finalized());
    rooted->peer = heldByRooted;
    GCRoot<Finalized> root(rooted);
    auto* garbage = collectable(new Finalized());
    auto* garbageCycle = collectable(new Finalized());
    garbage->peer = garbageCycle;
    garbageCycle->peer = garbage;

    CellHeap::Collection run = CellHeap::current().collect();
    EXPECT_GE(run.swept, 2u);
    EXPECT_TRUE(Finalized::wasDestroyed(garbage));
    EXPECT_TRUE(Finalized::wasDestroyed(garbageCycle));
    EXPECT_TRUE(Finalized::wasDestroyed(unrooted)) << "no cell is pinned (1.4j)";
    EXPECT_FALSE(Finalized::wasDestroyed(heldByRooted));
    EXPECT_FALSE(Finalized::wasDestroyed(rooted));
    EXPECT_EQ(heldByRooted->mark, 0x5EED);
    EXPECT_EQ(rooted->mark, 0x5EED);
    EXPECT_TRUE(CellHeap::current().contains(heldByRooted));
}

TEST(GCFreeing, EveryFinalizerRunsBeforeAnyCellIsFreed) {
    Finalized::reset();
    CellHeap& heap = CellHeap::current();
    heap.collect();  // nothing else dies in the next collection
    Finalized::reset();
    // Dead cells whose destructors read each other
    std::vector<Finalized*> ring;
    for (int i = 0; i < 64; ++i) ring.push_back(collectable(new Finalized()));
    for (size_t i = 0; i < ring.size(); ++i) ring[i]->peer = ring[(i + 1) % ring.size()];

    size_t freedBefore = heap.freedCells();
    heap.collect();
    ASSERT_EQ(Finalized::destroyed().size(), ring.size());
    for (size_t seen : Finalized::freedSeen()) EXPECT_EQ(seen, freedBefore);
    for (int m : Finalized::peerMarks()) EXPECT_TRUE(m == 0x5EED || m == 0);
    EXPECT_EQ(heap.freedCells(), freedBefore + Finalized::destroyed().size());
}

TEST(GCFreeing, TheTriggerAndTheOffSwitch) {
    Finalized::reset();
    CellHeap& heap = CellHeap::current();
    heap.collect();
    EXPECT_GE(heap.triggerBytes(), CellHeap::kMinTriggerBytes);

    // Below the trigger a boundary frees nothing
    auto* early = collectable(new Finalized());
    if (CellHeap::stressInterval() == 0) {
        heap.taskBoundary();
        EXPECT_FALSE(Finalized::wasDestroyed(early));
    }

    // Switched off: past the trigger, still nothing
    heap.setFreeingEnabled(false);
    while (heap.allocatedSinceCollection() < heap.triggerBytes()) collectable(new Finalized());
    heap.taskBoundary();
    EXPECT_TRUE(Finalized::destroyed().empty());

    // Back on: the next boundary collects
    heap.setFreeingEnabled(true);
    heap.taskBoundary();
    EXPECT_TRUE(Finalized::wasDestroyed(early));
    EXPECT_EQ(heap.allocatedSinceCollection(), 0u);
}

// The plan's probe, smaller: short-lived literals, closures and strings in
// 30 tasks; what survives across tasks keeps its contents
TEST_F(GCCellScript, ShortLivedCellsAreFreedBetweenTasks) {
    if (CellHeap::verifyMode() || !CellHeap::current().freeingEnabled()) GTEST_SKIP();
    CellHeap& heap = CellHeap::current();
    heap.collect();
    heap.resetPeakBytes();
    size_t start = heap.bytes();
    size_t freedBefore = heap.freedCells();

    run("var kept = []; var total = 0;"
        "function batch(n) {"
        "  for (var i = 0; i < 10000; i++) {"
        "    let o = {id: i, tag: 'b' + n + '-' + i, pair: [i, n]};"
        "    let get = function () { return o.id + n; };"
        "    total += get() - n + o.pair.length;"
        "    if (i % 5000 === 0) kept.push({o: o, get: get, s: `${o.tag}!`});"
        "  }"
        "}"
        "for (var b = 0; b < 30; b++) {"
        "  (function (n) { Promise.resolve().then(function () { batch(n); }); })(b);"
        "}");
    run("var check = kept.length + ':' + kept.map(function (k) {"
        "  return k.o.id + '/' + k.get() + '/' + k.s; }).slice(0, 3).join(',') + ':' + total;");

    EXPECT_EQ(vm_.getGlobal("check").toString(),
              "60:0/0/b0-0!,5000/5000/b0-5000!,0/1/b1-0!:1500450000");
    EXPECT_GT(heap.freedCells() - freedBefore, 1000000u);
    // A batch leaves about 25 MB of cells: without freeing the heap grows by
    // all 30 (750 MB); with it, by the trigger (8 MB, or half the live heap
    // other tests left) plus about one batch: collections run only between
    // tasks until 1.4e2
    EXPECT_LT(heap.peakBytes() - start, heap.triggerBytes() + (32u << 20))
        << "peak " << (heap.peakBytes() >> 20) << " MB from " << (start >> 20) << " MB";
}

// What a cell owns outside itself counts from when it is made until it is
// freed: a string's text, also when a rope builds it later, its cached UTF-16
// form, and an array buffer's data
TEST(GCFreeing, OwnedTextAndDataCountAsAllocated) {
    if (CellHeap::verifyMode() || !CellHeap::current().freeingEnabled()) GTEST_SKIP();
    CellHeap& heap = CellHeap::current();
    delete new String("warm-up");
    heap.collect();
    const size_t start = heap.bytes();
    constexpr size_t kText = 1000000;
    constexpr size_t kSlack = 4096;  // cells, terminators
    auto expectAdded = [&, last = start](size_t bytes, const char* what) mutable {
        EXPECT_GE(heap.bytes(), last + bytes) << what;
        EXPECT_LE(heap.bytes(), last + bytes + kSlack) << what;
        EXPECT_EQ(heap.bytes() - start, heap.allocatedSinceCollection()) << what;
        EXPECT_EQ(heap.bytes() - start, heap.allocatedSinceMajor()) << what;
        last = heap.bytes();
    };

    new String("short");  // inside the cell
    expectAdded(0, "a short string");
    auto* ascii = new String(std::string(kText, 'a'));
    expectAdded(kText, "a flat string");
    std::string text(kText / 2, 'b');
    text.replace(text.size() - 2, 2, "\xC3\xA9");  // in place: it stays as large
    auto* accented = new String(std::move(text));
    expectAdded(kText / 2, "a non-ASCII string");

    String* rope = String::concatenate(ascii, accented);
    expectAdded(0, "a rope");
    rope->value();
    expectAdded(kText + kText / 2, "its text");
    rope->utf16();
    expectAdded(2 * (kText + kText / 2), "its UTF-16 form");
    rope->value();
    rope->utf16();
    expectAdded(0, "reading them again");

    String byValue(std::string(kText, 'c'));  // no heap knows it
    expectAdded(0, "a string by value");
    new Zepra::Builtins::ArrayBufferObject(kText);
    expectAdded(kText, "an array buffer");

    // A cell its owner destroys takes them away too
    size_t before = heap.bytes();
    delete new String(std::string(kText, 'd'));
    EXPECT_EQ(heap.bytes(), before);

    const size_t counted = heap.bytes() - start;
    EXPECT_EQ(heap.collect(CellHeap::Kind::Minor).sweptBytes, counted);
    EXPECT_EQ(heap.bytes(), start);
}

// A task that makes and drops large strings collects at its safepoints: 720 MB
// of text in about 4,000 cells
TEST_F(GCCellScript, LargeDroppedStringsBringCollections) {
    if (CellHeap::verifyMode() || !CellHeap::current().freeingEnabled()) GTEST_SKIP();
    CellHeap& heap = CellHeap::current();
    if (!heap.safepointsEnabled()) GTEST_SKIP();
    heap.collect();
    heap.resetPeakBytes();
    const size_t start = heap.bytes();
    run("var piece = 'abcdefghij'.repeat(18000), total = 0;"
        "for (var i = 0; i < 4000; i++) { var s = piece + i; total += s.charCodeAt(180000); }");
    EXPECT_GT(vm_.getGlobal("total").asNumber(), 0);
    EXPECT_LT(heap.peakBytes() - start, heap.triggerBytes() + (64u << 20))
        << "peak " << (heap.peakBytes() >> 20) << " MB from " << (start >> 20) << " MB";

    // Strings that live through a few collections die old. A nursery full at
    // every safepoint must not keep the major that frees them from its steps.
    heap.collect();
    heap.resetPeakBytes();
    run("var ring = [];"
        "for (var i = 0; i < 12000; i++) { var s = piece + i; total += s.charCodeAt(5); ring[i % 100] = s; }");
    EXPECT_LT(heap.peakBytes() - start, 400u << 20) << "of 2 GB made, 18 MB live";
}

// =============================================================================
// Minor collections and the write barrier (step 1.4e1)
// =============================================================================

namespace gctest {

// Turns on check mode (every collection is checked against a full mark) for
// one test, and makes sure collections are on and minors allowed
struct CheckedHeap {
    CellHeap& heap = CellHeap::current();
    bool check = heap.checkEnabled();
    bool minor = heap.minorEnabled();
    CheckedHeap() {
        heap.setCheckEnabled(true);
        heap.setMinorEnabled(true);
        heap.collect(CellHeap::Kind::Major);  // everything there now is old
    }
    ~CheckedHeap() {
        heap.setCheckEnabled(check);
        heap.setMinorEnabled(minor);
    }
};

} // namespace gctest

using gctest::CheckedHeap;

TEST(GCMinor, FreesOnlyYoungCells) {
    if (CellHeap::verifyMode()) GTEST_SKIP();
    CheckedHeap checked;
    CellHeap& heap = checked.heap;
    Finalized::reset();
    auto* oldGarbage = collectable(new Finalized());
    GCRoot<Finalized> root(oldGarbage);
    heap.collect(CellHeap::Kind::Minor);  // survives: now old
    EXPECT_TRUE(oldGarbage->isGCOld());
    root = nullptr;
    auto* youngGarbage = collectable(new Finalized());

    CellHeap::Collection minor = heap.collect(CellHeap::Kind::Minor);
    EXPECT_EQ(minor.kind, CellHeap::Kind::Minor);
    EXPECT_TRUE(Finalized::wasDestroyed(youngGarbage));
    EXPECT_FALSE(Finalized::wasDestroyed(oldGarbage));  // old: only a major frees it

    heap.collect(CellHeap::Kind::Major);
    EXPECT_TRUE(Finalized::wasDestroyed(oldGarbage));
}

// A young cell reachable only through a store into an old cell survives a
// minor collection: the barrier put the holder in the remembered set
TEST_F(GCCellScript, TheBarrierKeepsWhatOldCellsWereGiven) {
    if (CellHeap::verifyMode()) GTEST_SKIP();
    CheckedHeap checked;
    CellHeap& heap = checked.heap;
    run("var o = {}; var a = []; var m = new Map(); var s = new Set();"
        "var wm = new WeakMap(); var key = {};"
        "var f = (function () { var c = null; return function (x) { if (x) c = x; return c; }; })();"
        "class P { #x = null; set(v) { this.#x = v; } get() { return this.#x; } }; var p = new P();"
        "var proto = {}; var child = Object.create(proto);");
    heap.collect(CellHeap::Kind::Major);  // all of them old now
    // A native holder too
    Array* held = new Array();
    GCRoot<Array> heldRoot(held);
    heap.collect(CellHeap::Kind::Minor);
    ASSERT_TRUE(held->isGCOld());

    run("o.k = {v: 1}; a.push({v: 2}); m.set('k', {v: 3}); s.add({v: 4});"
        "wm.set(key, {v: 5}); f({v: 6}); p.set({v: 7}); Object.setPrototypeOf(child, {v: 8});"
        "var young = {v: 9};");
    held->push(vm_.getGlobal("young"));
    run("young = null;");
    bool stressed = CellHeap::stressInterval() != 0;  // collections ran in between
    if (!stressed) EXPECT_GT(heap.rememberedCount(), 0u);

    // Check mode aborts here if any of those stores missed its barrier
    CellHeap::Collection minor = heap.collect(CellHeap::Kind::Minor);
    EXPECT_EQ(minor.kind, CellHeap::Kind::Minor);
    if (!stressed) EXPECT_GT(minor.remembered, 0u);
    run("var sum = o.k.v + a[0].v + m.get('k').v + s.values().next().value.v + wm.get(key).v"
        " + f().v + p.get().v + Object.getPrototypeOf(child).v;");
    EXPECT_EQ(vm_.getGlobal("sum").asNumber(), 36);
    Value kept = held->get(0u);
    ASSERT_TRUE(kept.isObject());
    EXPECT_EQ(kept.asObject()->get("v").asNumber(), 9);
    heap.collect(CellHeap::Kind::Major);
    EXPECT_EQ(kept.asObject()->get("v").asNumber(), 9);
}

// What a minor collection walks is the young cells and the remembered set,
// however many old cells there are: pauses do not grow with the heap
TEST(GCMinor, OldCellsAreNotWalked) {
    if (CellHeap::verifyMode()) GTEST_SKIP();
    CheckedHeap checked;
    CellHeap& heap = checked.heap;
    heap.setCheckEnabled(false);  // the check is a full mark: not what is measured
    GCRoot<Object> head;
    for (int i = 0; i < 100000; ++i) {
        auto* o = new Object();
        if (head) o->set("next", Value::object(head));
        head = o;
    }
    heap.collect(CellHeap::Kind::Minor);  // seen once: old
    for (int i = 0; i < 100; ++i) new Object();

    CellHeap::Collection minor = heap.collect(CellHeap::Kind::Minor);
    EXPECT_LT(minor.cells, 1000u) << "the sweep walked " << minor.cells << " cells";
    EXPECT_LT(minor.remembered, 1000u);
    EXPECT_GE(minor.swept, 100u);
    head = nullptr;
    EXPECT_GE(heap.collect(CellHeap::Kind::Major).swept, 100000u);
}

// An old cell given a young one is remembered for one collection; after it,
// both are old and a major finds one through the other
TEST(GCMinor, OldHoldersAreRememberedUntilTheNextCollection) {
    if (CellHeap::verifyMode()) GTEST_SKIP();
    CheckedHeap checked;
    CellHeap& heap = checked.heap;
    Finalized::reset();
    GCRoot<Object> holder(new Object());
    heap.collect(CellHeap::Kind::Minor);
    auto* held = new Finalized();
    holder->set("held", Value::object(held));
    EXPECT_EQ(heap.rememberedCount(), 1u);
    heap.collect(CellHeap::Kind::Minor);
    EXPECT_EQ(heap.rememberedCount(), 0u);
    heap.collect(CellHeap::Kind::Major);
    heap.collect(CellHeap::Kind::Minor);
    EXPECT_FALSE(Finalized::wasDestroyed(held));
    holder->set("held", Value::undefined());
    heap.collect(CellHeap::Kind::Minor);
    EXPECT_FALSE(Finalized::wasDestroyed(held));  // old: only a major frees it
    heap.collect(CellHeap::Kind::Major);
    EXPECT_TRUE(Finalized::wasDestroyed(held));
}

TEST(GCMinor, TheOffSwitchAndByValueWritesMakeCollectionsMajor) {
    if (CellHeap::verifyMode()) GTEST_SKIP();
    CheckedHeap checked;
    CellHeap& heap = checked.heap;
    heap.setMinorEnabled(false);
    EXPECT_EQ(heap.collect(CellHeap::Kind::Minor).kind, CellHeap::Kind::Major);
    heap.setMinorEnabled(true);
    EXPECT_EQ(heap.collect(CellHeap::Kind::Minor).kind, CellHeap::Kind::Minor);

    // A cell by value has no known holder: the next collection traces everything
    auto holder = std::make_unique<gctest::Holder>();
    size_t hits = heap.barrierHitsOnUnregistered();
    holder->inner.set("x", Value::object(collectable(new Object())));
    EXPECT_EQ(heap.barrierHitsOnUnregistered(), hits + 1);
    EXPECT_EQ(heap.collect(CellHeap::Kind::Minor).kind, CellHeap::Kind::Major);
    EXPECT_EQ(heap.collect(CellHeap::Kind::Minor).kind, CellHeap::Kind::Minor);

    // So does a dry run, which clears the marks old cells keep
    heap.dryRun(nullptr);
    EXPECT_EQ(heap.collect(CellHeap::Kind::Minor).kind, CellHeap::Kind::Major);
}

// The mutation check: a store that skips the barrier is caught by check mode
using GCMinorDeathTest = ::testing::Test;
TEST_F(GCMinorDeathTest, AStoreWithoutTheBarrierIsCaught) {
    if (CellHeap::verifyMode()) GTEST_SKIP();
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH({
        CheckedHeap checked;
        GCRoot<Finalized> holder(new Finalized());
        checked.heap.collect(CellHeap::Kind::Minor);
        holder->peer = collectable(new Finalized());  // no gcWrite()
        checked.heap.collect(CellHeap::Kind::Minor);
    }, "held by a gctest::Finalized was not marked: a write barrier is missing");
}

// =============================================================================
// Safepoints in long tasks and destructors in slices (step 1.4e2)
// =============================================================================

// Dead cells of a collection at a safepoint are finalized in slices, all
// before any is freed; the next collection finishes what is left. Between
// tasks they are finalized at once.
TEST(GCFreeing, DestructorsRunInSlicesAfterSafepointCollections) {
    if (CellHeap::verifyMode() || CellHeap::stressInterval() != 0) GTEST_SKIP();
    CellHeap& heap = CellHeap::current();
    heap.collect();
    Finalized::reset();
    Finalized* previous = nullptr;
    size_t made = 0;
    while (heap.allocatedSinceCollection() < CellHeap::kNurseryBytes) {
        auto* f = collectable(new Finalized());
        f->peer = previous;  // each reads one finalized in an earlier slice
        previous = f;
        ++made;
    }
    previous = nullptr;
    size_t freedBefore = heap.freedCells();
    heap.safepoint();
    EXPECT_EQ(heap.pendingFinalization(), made);
    EXPECT_TRUE(Finalized::destroyed().empty());

    size_t slices = 0;
    while (!heap.finalizeSome(0.0)) ++slices;
    EXPECT_GT(slices, 10u);
    ASSERT_EQ(Finalized::destroyed().size(), made);
    for (size_t seen : Finalized::freedSeen()) EXPECT_EQ(seen, freedBefore);
    EXPECT_EQ(heap.freedCells() - freedBefore, made);

    // Left over, the rest is finished by the next collection
    for (size_t i = 0; i < 1000; ++i) collectable(new Finalized());
    heap.collect(CellHeap::Kind::Major, true);
    EXPECT_EQ(heap.pendingFinalization(), 1000u);
    heap.collect();
    EXPECT_EQ(heap.pendingFinalization(), 0u);
    EXPECT_EQ(Finalized::destroyed().size(), made + 1000);

    // Between tasks: at once
    while (heap.allocatedSinceCollection() < CellHeap::kNurseryBytes) collectable(new Finalized());
    heap.taskBoundary();
    EXPECT_EQ(heap.pendingFinalization(), 0u);
}

// One long script (no task boundary inside) frees as it runs: the heap
// grows by about the trigger, not by everything the loop made
TEST_F(GCCellScript, ALongScriptCollectsAtSafepoints) {
    if (CellHeap::verifyMode() || !CellHeap::current().freeingEnabled()) GTEST_SKIP();
    CellHeap& heap = CellHeap::current();
    heap.collect();
    heap.resetPeakBytes();
    size_t start = heap.bytes();
    size_t collectionsBefore = heap.collections();

    run("var kept = []; var total = 0;"
        "for (var i = 0; i < 600000; i++) {"
        "  let o = {id: i, tag: 'b' + i, pair: [i, 1]};"
        "  let get = function () { return o.id; };"
        "  total += get() - i + o.pair.length;"
        "  if (i % 100000 === 0) kept.push(o);"
        "}"
        "var check = kept.length + ':' + kept[3].tag + ':' + kept[5].pair[0] + ':' + total;");

    EXPECT_EQ(vm_.getGlobal("check").toString(), "6:b300000:500000:1200000");
    EXPECT_GE(heap.collections() - collectionsBefore, 3u);
    EXPECT_LT(heap.peakBytes() - start, heap.triggerBytes() + (32u << 20))
        << "peak " << (heap.peakBytes() >> 20) << " MB from " << (start >> 20) << " MB";
}

// No safepoint below a builtin (a map callback) or in a job: their native
// frames hold values the collector cannot see
TEST_F(GCCellScript, NoSafepointsInCallbacksOrJobs) {
    if (CellHeap::verifyMode() || !CellHeap::current().freeingEnabled()) GTEST_SKIP();
    vm_.setGlobal("gcCount", Value::object(new Function("gcCount", [](const FunctionCallInfo&) {
        return Value::number(static_cast<double>(CellHeap::current().collections()));
    }, 0)));
    CellHeap::current().collect();

    run("var seen = [];"
        "function churn(tag) { var before = gcCount(); var junk = [];"
        "  for (var i = 0; i < 150000; i++) junk.push({i: i, s: tag + i});"
        "  return gcCount() - before; }"
        "var out = [0, 1].map(function (k) { seen.push(churn('m')); return {k: k}; });"
        "Promise.resolve().then(function () { seen.push(churn('j')); });"
        "seen.push(churn('t'));");
    run("var r = seen.slice(0, 2).join(',') + ',' + (seen[2] > 0) + ',' + seen[3] + ','"
        "  + out.map(function (o) { return o.k; }).join('');");
    EXPECT_EQ(vm_.getGlobal("r").toString(), "0,0,true,0,01");
}

// A running function may be held by nothing but its call frame (here an
// IIFE and a callee it was handed): the frames are roots, so a collection
// at a safepoint inside it keeps it and its upvalues
TEST_F(GCCellScript, RunningFunctionsAreHeldByTheirFrames) {
    if (CellHeap::verifyMode() || !CellHeap::current().freeingEnabled()) GTEST_SKIP();
    vm_.setGlobal("framesHold", Value::object(new Function("framesHold", [](const FunctionCallInfo& info) {
        const GCCell* wanted = info.argument(0).isObject() ? info.argument(0).asObject() : nullptr;
        bool held = false;
        CellHeap& heap = CellHeap::current();
        heap.dryRun([&heap](Tracer& t) { heap.traceRegisteredRoots(t); },
                                   [&](const GCCell& c, bool live) { if (&c == wanted) held = live; });
        return Value::boolean(held);
    }, 0)));
    CellHeap& heap = CellHeap::current();
    heap.collect();
    size_t collectionsBefore = heap.collections();

    run("var r = (function self() {"
        "  var o = {v: 7}; var read = function () { return o.v; };"
        "  var held = framesHold(self);"
        "  (function (f) { for (var i = 0; i < 300000; i++) ({i: i, s: 'x' + i}); held = held && f() === 7; })(read);"
        "  return held + ':' + read() + ':' + framesHold(self);"
        "})();");
    EXPECT_EQ(vm_.getGlobal("r").toString(), "true:7:true");
    EXPECT_GE(heap.collections() - collectionsBefore, 1u);  // some ran inside the calls
}

// A host task (a timer callback) run with callTask collects at its
// safepoints; the same function through call (an event listener, a
// builtin's callback) does not
TEST_F(GCCellScript, HostTasksCollectAtSafepoints) {
    if (CellHeap::verifyMode() || !CellHeap::current().freeingEnabled()) GTEST_SKIP();
    vm_.setGlobal("gcCount", Value::object(new Function("gcCount", [](const FunctionCallInfo&) {
        return Value::number(static_cast<double>(CellHeap::current().collections()));
    }, 0)));
    run("var seen = []; var kept = {v: 5};"
        "function tick() { var before = gcCount(); var read = function () { return kept.v; };"
        "  for (var i = 0; i < 300000; i++) ({i: i, s: 't' + i});"
        "  seen.push((gcCount() - before) + '/' + read()); }"
        "async function later() { var before = gcCount();"
        "  for (var i = 0; i < 300000; i++) ({i: i, s: 'a' + i});"
        "  seen.push((gcCount() - before) + '/a'); }");
    auto* tick = static_cast<Function*>(vm_.getGlobal("tick").asObject());
    auto* later = static_cast<Function*>(vm_.getGlobal("later").asObject());
    CellHeap::current().collect();
    vm_.callTask(tick, Value::undefined(), {});
    vm_.call(tick, Value::undefined(), {});
    vm_.callTask(later, Value::undefined(), {});
    run("var r = seen.join(',');");
    std::string r = vm_.getGlobal("r").toString();
    // The first ran collections (a count over 0); the others none
    EXPECT_NE(r.rfind("0/5", 0), 0u) << r;
    EXPECT_NE(r.find(",0/5,0/a"), std::string::npos) << r;
}

// What callTask is given may be held by its C++ caller alone: the boundary
// it starts with must not free it
TEST_F(GCCellScript, HostTasksKeepWhatTheyAreCalledWith) {
    if (CellHeap::verifyMode() || !CellHeap::current().freeingEnabled()) GTEST_SKIP();
    CellHeap& heap = CellHeap::current();
    run("var make = function () { return function (a) { return this.n + a.n; }; }; 0;");
    auto* fn = static_cast<Function*>(vm_.call(static_cast<Function*>(vm_.getGlobal("make").asObject()),
                                               Value::undefined(), {}).asObject());
    auto* self = new Object();
    self->set("n", Value::number(40));
    auto* arg = new Object();
    arg->set("n", Value::number(2));
    const size_t collections = heap.collections();
    while (heap.allocatedSinceCollection() < CellHeap::kNurseryBytes) new Object();  // one is due
    EXPECT_EQ(vm_.callTask(fn, Value::object(self), {Value::object(arg)}).toNumber(), 42);
    EXPECT_GT(heap.collections(), collections);
}

// A minor collection's weak step visits only young holders and the old
// ones given a young cell since the last collection: those drop their dead
// young entries, and keep the live ones
TEST(GCMinor, OldWeakHoldersDropDeadYoungEntries) {
    if (CellHeap::verifyMode()) GTEST_SKIP();
    CheckedHeap checked;
    CellHeap& heap = checked.heap;
    GCRoot<Zepra::Builtins::WeakMapObject> map(new Zepra::Builtins::WeakMapObject());
    GCRoot<Zepra::Builtins::WeakSetObject> set(new Zepra::Builtins::WeakSetObject());
    heap.collect(CellHeap::Kind::Minor);  // now old
    ASSERT_TRUE(map->isGCOld());

    auto* dead = collectable(new Finalized());
    GCRoot<Finalized> live(collectable(new Finalized()));
    map->set(dead, Value::number(1));
    map->set(live, Value::number(2));
    set->add(dead);
    set->add(live);
    EXPECT_GE(heap.rememberedCount(), 2u);

    heap.collect(CellHeap::Kind::Minor);
    EXPECT_TRUE(Finalized::wasDestroyed(dead));
    EXPECT_FALSE(map->has(reinterpret_cast<Object*>(dead)));  // compares the address only
    EXPECT_FALSE(set->has(reinterpret_cast<Object*>(dead)));
    EXPECT_TRUE(map->has(live.get()));
    EXPECT_TRUE(set->has(live.get()));
}

// =============================================================================
// Builtin results are collectable (step 1.4f)
// =============================================================================

// One probe per family: 2000 rounds of results the script drops at once. After
// a full collection the heap holds about what it held before (the probe's own
// function and one result); while each result was in use it was intact.
TEST_F(GCCellScript, BuiltinResultsAreFreed) {
    if (CellHeap::verifyMode() || !CellHeap::current().freeingEnabled()) GTEST_SKIP();
    CellHeap& heap = CellHeap::current();
    struct Family { const char* name; const char* body; const char* expect; };
    const Family families[] = {
        {"Array", "return [1, 2, 3].map(function (x) { return x * 2; }).filter(function (x) { return x > 2; })"
                  ".slice(0).concat([9]).reverse().join('-');", "9-6-4"},
        {"String", "var s = 'a,b,c'.split(',').join('') + 'xyz'.toUpperCase() + 'hello'.slice(1, 3)"
                   " + 'abc'[1] + 'abc'.charAt(2) + ' pad '.trim() + 'q'.repeat(3) + String(i);"
                   " return s.substring(0, 14);", "abcXYZelbcpadq"},
        {"JSON", "return JSON.stringify(JSON.parse('{\"a\":[1,{\"b\":\"c\"}],\"n\":' + i + '}')).length > 20;", "true"},
        {"RegExp", "var re = /b(c)/g; return re.exec('abcd')[1] + 'a1b2'.match(/\\d/g).join('')"
                   " + 'aXbX'.replace(/X/g, '_');", "c12a_b_"},
        {"Map and Set", "var m = new Map([[1, 'x'], [2, 'y']]); var s = new Set([1, 2, 2]);"
                        " var n = 0; for (var e of m) n += e[0]; return m.get(2) + s.size + n;", "y23"},
        {"Object", "var o = Object.assign({}, {p: 1, q: i});"
                   " return Object.entries(o).length + Object.keys(o)[0] + Object.values(o).length"
                   " + Object.getOwnPropertyNames(Object.create(null)).length;", "2p20"},
        {"Date", "return new Date(86400000).getUTCDate() + new Date(i).toISOString().slice(0, 4);", "21970"},
        {"BigInt", "return String((10n ** 20n + BigInt(i)) % 7n).length;", "1"},
        {"Intl", "return new Intl.NumberFormat('en-US').format(1234.5) +"
                 " new Intl.NumberFormat('en-US').resolvedOptions().locale.length;", "1,234.55"},
        {"Iterators", "var n = ''; for (var c of 'hi') n += c; for (var x of [1, 2]) n += x;"
                      " for (var k in {a: 1, b: 2}) n += k; return n;", "hi12ab"},
        {"Constructors", "function F() { this.y = 2; } class A { constructor() { this.x = 1; } }"
                         " class C extends A {} class L extends Array {}"
                         " return new F().y + new A().x + new C().x + new L().length + Array(3).length"
                         " + String(new String('s')) + new Map().size + F.prototype.constructor.name;", "7s0F"},
    };
    for (const Family& f : families) {
        SCOPED_TRACE(f.name);
        run(std::string("function probe(i) { ") + f.body + " }");
        heap.collect(CellHeap::Kind::Major);
        size_t before = heap.cellCount();
        size_t freedBefore = heap.freedCells();
        run("var last; for (var i = 0; i < 2000; i++) last = probe(i);");
        EXPECT_EQ(vm_.getGlobal("last").toString(), f.expect);
        heap.collect(CellHeap::Kind::Major);
        EXPECT_LT(heap.cellCount(), before + 50) << "kept " << heap.cellCount() - before << " cells";
        EXPECT_GT(heap.freedCells() - freedBefore, 2000u);
    }
}

// A host constructor that keeps `this` in C++ needs a root for it, like any
// other holder; without one the object goes when scripts let go of it
TEST_F(GCCellScript, HostConstructorsRootTheObjectTheyKeep) {
    if (CellHeap::verifyMode() || !CellHeap::current().freeingEnabled()) GTEST_SKIP();
    CellHeap& heap = CellHeap::current();
    static std::vector<const GCCell*> made;
    made.clear();
    GCRoot<Object> kept;
    vm_.setGlobal("Rooted", Value::object(new Function("Rooted", [&kept](const FunctionCallInfo& info) {
        made.push_back(kept = info.thisValue().asObject());
        return Value::undefined();
    }, 0)));
    vm_.setGlobal("Unrooted", Value::object(new Function("Unrooted", [](const FunctionCallInfo& info) {
        made.push_back(info.thisValue().asObject());
        return Value::undefined();
    }, 0)));
    run("class Sub extends Rooted {} new Sub(); new Unrooted(); 0;");
    ASSERT_EQ(made.size(), 2u);
    heap.collect(CellHeap::Kind::Major);
    EXPECT_TRUE(heap.contains(made[0]));
    EXPECT_FALSE(heap.contains(made[1]));
    kept = nullptr;
    heap.collect(CellHeap::Kind::Major);
    EXPECT_FALSE(heap.contains(made[0]));
}

// WeakMap, WeakSet, WeakRef and FinalizationRegistry hold their targets
// weakly (step 1.4j): entries go with their keys, and the callback gets the
// held value of each target that died, once
TEST_F(GCCellScript, WeakCollectionsLetTheirTargetsGo) {
    if (CellHeap::verifyMode() || !CellHeap::current().freeingEnabled()) GTEST_SKIP();
    CellHeap& heap = CellHeap::current();
    run("var wm = new WeakMap(), ws = new WeakSet(), refs = [], cleaned = [];"
        "var fr = new FinalizationRegistry(function (held) { cleaned.push(held); if (held === 1) throw new Error('x'); });"
        "var key = {name: 'kept'}; wm.set(key, {back: key}); ws.add(key); var keyRef = new WeakRef(key);"
        "fr.register(key, 'key');");
    heap.collect(CellHeap::Kind::Major);
    const size_t before = heap.cellCount();
    run("(function () { for (var i = 0; i < 5000; i++) { var k = {i: i}; wm.set(k, {k: k, pad: [i, i]}); ws.add(k); }"
        " for (var j = 0; j < 3; j++) { var t = {j: j}; refs.push(new WeakRef(t)); fr.register(t, j, t); }"
        " var u = {}; fr.register(u, 'unregistered', u); fr.unregister(u); })(); 0;");
    heap.collect(CellHeap::Kind::Major);
    heap.collect(CellHeap::Kind::Major);
    EXPECT_LT(heap.cellCount(), before + 60) << "entries outlived their keys";
    for (int i = 0; i < 3; ++i) vm_.runMicrotasks();
    run("var alive = refs.filter(function (r) { return r.deref() !== undefined; }).length;"
        "var r = alive + '|' + cleaned.sort().join() + '|' + (wm.get(key).back === key) + '|' + ws.has(key)"
        " + '|' + (keyRef.deref() === key);");
    EXPECT_EQ(vm_.getGlobal("r").toString(), "0|0,1,2|true|true|true");
    run("key = null;");
    heap.collect(CellHeap::Kind::Major);
    for (int i = 0; i < 2; ++i) vm_.runMicrotasks();
    run("var r2 = String(keyRef.deref()) + '|' + cleaned.length + '|' + cleaned.includes('key');");
    EXPECT_EQ(vm_.getGlobal("r2").toString(), "undefined|4|true");
}

// An old registry and an old WeakRef holder learn of a young target's death
// from a minor collection: the barrier brings them to its weak step
TEST_F(GCCellScript, MinorCollectionsReachAnOldRegistry) {
    if (CellHeap::verifyMode() || !CellHeap::current().freeingEnabled() || !CellHeap::current().minorEnabled()) {
        GTEST_SKIP();
    }
    CellHeap& heap = CellHeap::current();
    run("var cleaned = []; var fr = new FinalizationRegistry(function (held) { cleaned.push(held); });");
    heap.collect(CellHeap::Kind::Major);
    run("(function () { fr.register({}, 'young'); })(); 0;");
    EXPECT_EQ(heap.collect(CellHeap::Kind::Minor).kind, CellHeap::Kind::Minor);
    vm_.runMicrotasks();
    run("var r = cleaned.join();");
    EXPECT_EQ(vm_.getGlobal("r").toString(), "young");
}

// A page and a worker each collect their own cells, so they share none
TEST(GCThreads, EachThreadHasItsOwnStringPrototype) {
    const Object* here = (new String("a"))->prototype();
    const Object* there = nullptr;
    std::thread([&] { there = (new String("b"))->prototype(); }).join();
    ASSERT_NE(here, nullptr);
    ASSERT_NE(there, nullptr);
    EXPECT_NE(here, there);
    EXPECT_EQ((new String("c"))->prototype(), here);
}

// A WeakRef's target, once made or handed out, outlives the collections of
// its own job (ClearKeptObjects), and goes afterwards
TEST_F(GCCellScript, WeakRefTargetsLastTheirJob) {
    if (CellHeap::verifyMode() || !CellHeap::current().freeingEnabled()) GTEST_SKIP();
    CellHeap& heap = CellHeap::current();
    run("function churn() { var a; for (var i = 0; i < 300000; i++) a = {i: i, s: [i]}; return a.i; }");
    const size_t before = heap.collections();
    run("var ref = new WeakRef({a: 7}); churn(); var r = ref.deref() === undefined ? 'gone' : ref.deref().a;"
        "churn(); r += '|' + (ref.deref() !== undefined);");
    EXPECT_GT(heap.collections(), before + 1) << "the script should have met collections";
    EXPECT_EQ(vm_.getGlobal("r").toString(), "7|true");
    heap.collect(CellHeap::Kind::Major);
    run("r = String(ref.deref());");
    EXPECT_EQ(vm_.getGlobal("r").toString(), "undefined");
}

TEST_F(GCCellScript, WeakRefAndRegistryCheckTheirArguments) {
    run("function kind(f) { try { f(); return 'ok'; } catch (e) { return e instanceof TypeError ? 'T' : String(e); } }"
        "var fr = new FinalizationRegistry(function () {}), o = {};"
        "var r = [() => WeakRef(o), () => new WeakRef(1), () => new WeakRef(), () => WeakRef.prototype.deref.call(o),"
        " () => FinalizationRegistry(function () {}), () => new FinalizationRegistry(o), () => fr.register(1, 2),"
        " () => fr.register(o, o), () => fr.register(o, 1, 1), () => fr.unregister(), () => fr.register(o, 1, o),"
        " () => new WeakRef(Symbol('s'))].map(kind).join();"
        "class R extends WeakRef { own() { return this.deref() === o; } }"
        "r += '|' + new R(o).own() + '|' + fr.unregister(o) + fr.unregister(o) + '|' + Object.keys(WeakRef.prototype).length"
        " + '|' + Object.prototype.toString.call(new WeakRef(o)) + Object.prototype.toString.call(fr)"
        " + '|' + fr.register.length + fr.unregister.length + '|' + ('cleanupSome' in fr);");
    EXPECT_EQ(vm_.getGlobal("r").toString(),
              "T,T,T,T,T,T,T,T,T,T,ok,ok|true|truefalse|0|[object WeakRef][object FinalizationRegistry]|21|false");
}

// typeof gives one string per type name: a hot loop makes no cells
TEST_F(GCCellScript, TypeofMakesNoCells) {
    if (CellHeap::verifyMode() || !CellHeap::current().freeingEnabled()) GTEST_SKIP();
    CellHeap& heap = CellHeap::current();
    run("var names = [undefined, null, true, 1, 's', Symbol(), 1n, function () {}, {}].map(function (v) {"
        "  return typeof v; }).join();");
    EXPECT_EQ(vm_.getGlobal("names").toString(), "undefined,object,boolean,number,string,symbol,bigint,function,object");
    run("function kinds(v) { var n = 0; for (var i = 0; i < 20000; i++) if (typeof v === 'number') n++; return n; }");
    run("kinds(1);");
    size_t made = heap.allocatedTotal();
    run("var counted = kinds(2);");
    EXPECT_EQ(vm_.getGlobal("counted").toNumber(), 20000);
    EXPECT_LT(heap.allocatedTotal() - made, 4096u) << "typeof made cells";
}

// The whole text a replacer callback gets, and exec()'s and match()'s `input`, are
// the string itself: nothing is collected while replace() runs, so a copy per match
// held matches x text (BBC News: 1.5 GB for one ad response)
TEST_F(GCCellScript, ReplaceAndExecShareTheirInput) {
    std::unordered_set<const Object*> seen;
    size_t calls = 0;
    vm_.setGlobal("see", Value::object(new Function("see", [&](const FunctionCallInfo& info) {
        ++calls;
        seen.insert(info.argument(0).asObject());
        return Value::undefined();
    }, 1)));
    run("var text = 'a-b,'.repeat(500);");
    const Value text = vm_.getGlobal("text");
    ASSERT_TRUE(text.isString());
    const std::pair<const char*, size_t> scripts[] = {
        {"r = text.replace(/a/g, function (m, i, s) { see(s); return 'x'; });", 500},
        {"r = text.replace(/(b)(,)/g, function (m, p, q, i, s) { see(s); return q; });", 500},
        {"r = text.replace(/a/, function (m, i, s) { see(s); return 'x'; });", 1},
        {"r = text.replace('b', function (m, i, s) { see(s); return 'x'; });", 1},
        {"r = text.replaceAll('b', function (m, i, s) { see(s); return 'x'; });", 500},
        {"for (var re = /b/g, m; m = re.exec(text);) see(m.input);", 500},
        {"see(text.match(/b/).input); for (var m of text.matchAll(/b/g)) see(m.input);", 501},
    };
    run("var r;");
    for (const auto& [script, expected] : scripts) {
        seen.clear();
        calls = 0;
        run(script);
        EXPECT_EQ(calls, expected) << script;
        EXPECT_EQ(seen.size(), 1u) << script;
        EXPECT_TRUE(seen.count(text.asObject())) << script;
    }
    // A String object and other `this` values still arrive as primitive strings
    run("var kinds = [];"
        "r = new String('aa').replace(/a/g, function (m, i, s) { kinds.push(typeof s + s + i); return i; })"
        " + '|' + String.prototype.replace.call(101, /1/g, function (m, i, s) { kinds.push(typeof s + s + i); return 'x'; })"
        " + '|' + /b/.exec({ toString: function () { return 'abc'; } }).input + '|' + kinds.join();");
    EXPECT_EQ(vm_.getGlobal("r").toString(), "01|x0x|abc|stringaa0,stringaa1,string1010,string1012");
}

// =============================================================================
// Promises, async functions and generators are collectable (step 1.4g)
// =============================================================================

// 2000 rounds of promise work the script drops: settled, chained, combined,
// awaited, never settled, and generators run to the end or left suspended.
// Each result arrives intact; after a full collection the heap holds about
// what it held before.
TEST_F(GCCellScript, PromisesAndGeneratorsAreFreed) {
    if (CellHeap::verifyMode() || !CellHeap::current().freeingEnabled()) GTEST_SKIP();
    CellHeap& heap = CellHeap::current();
    struct Family { const char* name; const char* body; const char* expect; };
    const Family families[] = {
        {"Chains", "new Promise(function (r) { r(i); }).then(function (v) { return v + 1; })"
                   ".then(function (v) { throw v; }).catch(function (v) { return v * 2; })"
                   ".finally(function () {}).then(function (v) { last = v; });", "4000"},
        {"Statics", "Promise.resolve(i).then(function (v) { return Promise.reject(v); })"
                    ".then(null, function (v) { last = 'r' + v; });", "r1999"},
        {"Combinators", "Promise.all([i, Promise.resolve(1)]).then(function (a) {"
                        " return Promise.allSettled([Promise.reject(a[0]), a[1]]); }).then(function (s) {"
                        " return Promise.any([Promise.reject(0), s[0].reason]); }).then(function (v) {"
                        " return Promise.race([v, new Promise(function () {})]); }).then(function (v) { last = v; });",
         "1999"},
        {"Resolvers", "var w = Promise.withResolvers(); w.promise.then(function (v) { last = v; }); w.resolve(i);",
         "1999"},
        {"Async", "async function f(x) { var a = await x; var b = await Promise.resolve(a + 1);"
                  " try { await Promise.reject(b); } catch (e) { return e + 1; } }"
                  " f(i).then(function (v) { last = v; });", "2001"},
        {"Never settled", "new Promise(function () {}).then(function () {});"
                          " async function g() { await new Promise(function () {}); } g(); last = i;", "1999"},
        {"Generators", "function* g(n) { var t = yield n; yield (t || 0) + 1; } var it = g(i); it.next();"
                       " var s = it.next(5).value; var left = g(0); left.next();"
                       " var n = 0; for (var v of g(1)) n += v; last = s + n;", "8"},
    };
    // Every promise job is a task boundary, so stress mode (a collection at
    // each, and each one scales with the heap earlier tests left) runs fewer rounds
    const bool stress = CellHeap::stressInterval() != 0;
    const int rounds = stress ? 50 : 2000;
    for (const Family& f : families) {
        SCOPED_TRACE(f.name);
        run(std::string("var last; function probe(i) { ") + f.body + " }");
        heap.collect(CellHeap::Kind::Major);
        size_t before = heap.cellCount();
        size_t freedBefore = heap.freedCells();
        run("for (var i = 0; i < " + std::to_string(rounds) + "; i++) probe(i);");
        if (!stress) EXPECT_EQ(vm_.getGlobal("last").toString(), f.expect);
        heap.collect(CellHeap::Kind::Major);
        EXPECT_LT(heap.cellCount(), before + 50) << "kept " << heap.cellCount() - before << " cells";
        EXPECT_GT(heap.freedCells() - freedBefore, size_t(rounds));
    }
}

// A collection while a generator or async body runs (as at a safepoint) keeps
// the generator object or async state that frame belongs to, even when only
// C++ locals hold it: here the async state before its first await, and an
// outer generator while an inner one runs
TEST_F(GCCellScript, RunningGeneratorsAreRoots) {
    if (!CellHeap::current().freeingEnabled()) GTEST_SKIP();
    CellHeap& heap = CellHeap::current();
    vm_.setGlobal("collect", Value::object(new Function("collect", [&heap](const FunctionCallInfo&) {
        heap.collect(CellHeap::Kind::Major);
        return Value::undefined();
    }, 0)));
    run("var got; async function f(a) { var x = {v: a}; collect(); var y = await x.v; collect(); return y + x.v; }"
        " f(21).then(function (v) { got = v; });");
    EXPECT_EQ(vm_.getGlobal("got").toNumber(), 42);
    run("function* inner() { collect(); yield 1; }"
        " function* outer() { var o = {k: 2}; var it = inner(); var r = it.next().value; collect(); yield r + o.k; }"
        " var seen = outer().next().value;");
    EXPECT_EQ(vm_.getGlobal("seen").toNumber(), 3);
}

// =============================================================================
// Collecting when the host is idle (step 1.4o)
// =============================================================================

// A page that drops a large live set and goes quiet allocates nothing, so no
// trigger frees it: collectWhenIdle does, once enough was allocated since the
// last major that the collection can be worth it
TEST_F(GCCellScript, AnIdleHostFreesALiveSetThePageDropped) {
    CellHeap& heap = CellHeap::current();
    if (CellHeap::verifyMode() || CellHeap::stressInterval() != 0 || !heap.freeingEnabled()) GTEST_SKIP();
    run("var big = []; for (var i = 0; i < 200000; i++) big.push({id: i, tag: 'item ' + i});");
    heap.collect(CellHeap::Kind::Major);
    const size_t withSet = heap.bytes();

    // Dropped, and nothing allocated since the major: not worth one
    run("big = null;");
    EXPECT_FALSE(heap.collectWhenIdle());

    // A little more allocated, still under the major trigger: worth one now
    const size_t needed = std::max(CellHeap::kMinTriggerBytes, heap.triggerBytes() / 4);
    ASSERT_LT(needed, heap.triggerBytes());
    run("var tail = []; for (var j = 0; j < 400; j++) tail.push('x'.repeat(64) + j);");
    while (heap.allocatedSinceMajor() < needed) run("tail.push({at: tail.length});");
    ASSERT_LT(heap.allocatedSinceMajor(), heap.triggerBytes());
    const size_t sweptBefore = heap.sweptBytes();
    EXPECT_TRUE(heap.collectWhenIdle());
    EXPECT_GT(heap.pendingFinalization(), 0u);   // destructors left to the host's slices
    while (!heap.finalizeSome(1000)) {}
    EXPECT_LT(heap.bytes(), withSet / 4) << (heap.bytes() >> 20) << " MB left of " << (withSet >> 20);
    // What the host's trim counts: the bytes the collection found dead
    EXPECT_GE(heap.sweptBytes() - sweptBefore, withSet / 2);
    EXPECT_EQ(vm_.getGlobal("tail").isObject(), true);

    // Right after it, nothing new to free
    EXPECT_FALSE(heap.collectWhenIdle());
}

// =============================================================================
// Majors that mark in steps (heap.hpp, "Marking in steps")
// =============================================================================

namespace gctest {

// Check mode on, and a major that only the test steps: boundaries leave it alone
struct SteppedHeap : CheckedHeap {
    bool incremental = heap.incrementalEnabled();
    SteppedHeap() {
        heap.setIncrementalEnabled(true);
        heap.setMajorStepsAtBoundaries(false);
    }
    ~SteppedHeap() {
        heap.collect(CellHeap::Kind::Major);  // drops a major the test left in progress
        heap.setMajorStepsAtBoundaries(true);
        heap.setIncrementalEnabled(incremental);
    }
    // Marks everything the roots reach now, short of the final step
    void markAll() {
        ASSERT_TRUE(heap.startMajor());
        while (!heap.markSome(1000)) {}
        ASSERT_TRUE(heap.majorInProgress());
    }
};

inline bool steppedMajorsRun() {
    return !CellHeap::verifyMode() && CellHeap::stressInterval() == 0 &&
           CellHeap::current().freeingEnabled();
}

} // namespace gctest

using gctest::SteppedHeap;

// An old cell the major has not reached, stored into a cell it has traced,
// survives: the barrier marks it. Check mode aborts in finishMajor if a
// store path misses the barrier.
TEST_F(GCCellScript, StoresDuringAMajorInStepsKeepTheirTargets) {
    if (!gctest::steppedMajorsRun()) GTEST_SKIP();
    SteppedHeap stepped;
    CellHeap& heap = stepped.heap;
    run("var o = {}; var a = []; var m = new Map(); var wm = new WeakMap(); var key = {};"
        "var f = (function () { var c = null; return function (x) { if (x) c = x; return c; }; })();"
        "var settle; var p = new Promise(function (resolve) { settle = resolve; });"
        "var waiting = new Promise(function () {}); var got = null;"
        "var t = [{v: 1}, {v: 2}, {v: 3}, {v: 4}, {v: 5}, function (x) { got = x; }, {v: 7}];");
    heap.collect(CellHeap::Kind::Major);  // all of them old
    // Only C++ holds the targets while the major marks: it does not reach them
    std::vector<Value> targets;
    Object* list = vm_.getGlobal("t").asObject();
    for (uint32_t i = 0; i < 7; ++i) targets.push_back(list->get(i));
    run("t = null;");
    stepped.markAll();

    for (uint32_t i = 0; i < 7; ++i) vm_.setGlobal("t" + std::to_string(i), targets[i]);
    run("o.k = t0; a.push(t1); m.set('k', t2); f(t3); settle(t4); waiting.then(t5); wm.set(key, t6);"
        "t0 = t1 = t2 = t3 = t4 = t5 = t6 = null;");
    EXPECT_TRUE(heap.majorInProgress());

    CellHeap::Collection major = heap.finishMajor();
    EXPECT_EQ(major.kind, CellHeap::Kind::Major);
    EXPECT_GT(major.steps, 0u);
    run("var settled = 0; p.then(function (x) { settled = x.v; });");
    run("var sum = o.k.v + a[0].v + m.get('k').v + f().v + settled + wm.get(key).v"
        " + (typeof waiting);");
    EXPECT_EQ(vm_.getGlobal("sum").toString(), "22object");
    // The same again after a major in one pause: nothing was left half marked
    heap.collect(CellHeap::Kind::Major);
    run("sum = o.k.v + a[0].v + m.get('k').v + f().v + wm.get(key).v;");
    EXPECT_EQ(vm_.getGlobal("sum").asNumber(), 17);
}

// A WeakMap traced by a step: its entries are settled in the final step
TEST_F(GCCellScript, WeakMapEntriesSurviveAMajorInSteps) {
    if (!gctest::steppedMajorsRun()) GTEST_SKIP();
    SteppedHeap stepped;
    CellHeap& heap = stepped.heap;
    run("var wm = new WeakMap(); var kept = {}; var dropped = {};"
        "wm.set(kept, {v: 41}); wm.set(dropped, {v: 1});");
    heap.collect(CellHeap::Kind::Major);
    run("dropped = null;");
    stepped.markAll();
    heap.finishMajor();
    run("var v = wm.get(kept).v + 1;");
    EXPECT_EQ(vm_.getGlobal("v").asNumber(), 42);
}

TEST(GCMajorInSteps, TheBarrierMarksAnOldTarget) {
    if (!gctest::steppedMajorsRun()) GTEST_SKIP();
    SteppedHeap stepped;
    CellHeap& heap = stepped.heap;
    Finalized::reset();
    GCRoot<Finalized> holder(new Finalized());
    auto* target = new Finalized();
    auto* garbage = new Finalized();
    {
        GCRoot<Finalized> a(target), b(garbage);
        heap.collect(CellHeap::Kind::Minor);  // all three old
    }
    stepped.markAll();  // the holder is traced; nothing reaches the other two

    holder->peer = target;
    holder->gcWrite(target);
    CellHeap::Collection major = heap.finishMajor();
    EXPECT_GT(major.steps, 0u);
    EXPECT_FALSE(heap.majorInProgress());
    EXPECT_FALSE(Finalized::wasDestroyed(target));
    EXPECT_TRUE(Finalized::wasDestroyed(garbage));

    // Dropped again, the next major frees it
    holder->peer = nullptr;
    stepped.markAll();
    heap.finishMajor();
    EXPECT_TRUE(Finalized::wasDestroyed(target));
}

// The mutation check: the same store without the barrier is caught by check
// mode in the final step
using GCMajorInStepsDeathTest = ::testing::Test;
TEST_F(GCMajorInStepsDeathTest, AStoreWithoutTheBarrierIsCaught) {
    if (!gctest::steppedMajorsRun()) GTEST_SKIP();
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH({
        SteppedHeap stepped;
        GCRoot<Finalized> holder(new Finalized());
        auto* target = new Finalized();
        {
            GCRoot<Finalized> a(target);
            stepped.heap.collect(CellHeap::Kind::Minor);
        }
        stepped.markAll();
        holder->peer = target;  // no gcWrite()
        stepped.heap.finishMajor();
    }, "a gctest::Finalized held by a gctest::Finalized was not marked: a write barrier is missing");
}

// Minor collections go on while a major marks in steps: they free young
// garbage, and what they make old the major still traces
TEST(GCMajorInSteps, AMinorCollectionInTheMiddle) {
    if (!gctest::steppedMajorsRun()) GTEST_SKIP();
    SteppedHeap stepped;
    CellHeap& heap = stepped.heap;
    Finalized::reset();
    GCRoot<Finalized> holder(new Finalized());
    auto* oldGarbage = new Finalized();
    auto* hidden = new Finalized();  // old; soon held by a young cell only
    {
        GCRoot<Finalized> a(oldGarbage), b(hidden);
        heap.collect(CellHeap::Kind::Minor);
    }
    stepped.markAll();

    auto* young = new Finalized();
    young->peer = hidden;  // a store into a young cell needs no barrier
    holder->peer = young;
    holder->gcWrite(young);
    auto* youngGarbage = new Finalized();

    CellHeap::Collection minor = heap.collect(CellHeap::Kind::Minor);
    EXPECT_EQ(minor.kind, CellHeap::Kind::Minor);
    EXPECT_TRUE(heap.majorInProgress());
    EXPECT_TRUE(Finalized::wasDestroyed(youngGarbage));
    EXPECT_FALSE(Finalized::wasDestroyed(young));
    EXPECT_TRUE(young->isGCOld());
    EXPECT_FALSE(Finalized::wasDestroyed(oldGarbage));  // old: the major's to free

    Finalized::reset();  // a new cell may take a freed one's address
    // A young cell made after the minor, held by the cell it made old
    auto* younger = new Finalized();
    young->peer = younger;
    young->gcWrite(younger);
    younger->peer = hidden;

    while (!heap.markSome(1000)) {}
    CellHeap::Collection major = heap.finishMajor();
    EXPECT_EQ(major.kind, CellHeap::Kind::Major);
    EXPECT_TRUE(Finalized::wasDestroyed(oldGarbage));
    EXPECT_FALSE(Finalized::wasDestroyed(young));
    EXPECT_FALSE(Finalized::wasDestroyed(younger));
    EXPECT_FALSE(Finalized::wasDestroyed(hidden));
    EXPECT_EQ(hidden->mark, 0x5EED);
}

// A realm that closes drops the marking done so far (its cells may be marked
// or queued), and the closed-realm collection, in steps too, frees its cells
TEST(GCMajorInSteps, ARealmClosedInTheMiddle) {
    if (!gctest::steppedMajorsRun()) GTEST_SKIP();
    SteppedHeap stepped;
    CellHeap& heap = stepped.heap;
    Finalized::reset();
    GCRoot<Finalized> kept(new Finalized());
    Finalized* ofRealm = nullptr;
    const size_t dropped = heap.abandonedMajors();
    {
        VM realm(nullptr);
        ofRealm = new Finalized();
        for (int i = 0; i < 2000; ++i) {
            auto* next = new Finalized();
            next->peer = ofRealm;
            ofRealm = next;
        }
        realm.setGlobal("chain", Value::object(ofRealm));
        heap.collect(CellHeap::Kind::Major);
        ASSERT_TRUE(heap.startMajor());
        heap.markSome(0);  // the realm's roots are traced, its chain is queued
        ASSERT_TRUE(heap.majorInProgress());
    }
    EXPECT_FALSE(heap.majorInProgress());
    EXPECT_EQ(heap.abandonedMajors(), dropped + 1);
    EXPECT_TRUE(heap.hasClosedRealm());

    size_t calls = 0;
    while (!heap.collectClosedRealms(0.01)) ++calls;
    EXPECT_GT(calls, 1u);
    EXPECT_FALSE(heap.hasClosedRealm());
    EXPECT_FALSE(heap.majorInProgress());
    EXPECT_TRUE(Finalized::wasDestroyed(ofRealm));
    EXPECT_FALSE(Finalized::wasDestroyed(kept.get()));
}

// A queued cell its owner destroys is skipped when the worklist gets to it
TEST(GCMajorInSteps, AQueuedCellItsOwnerDestroys) {
    if (!gctest::steppedMajorsRun()) GTEST_SKIP();
    SteppedHeap stepped;
    CellHeap& heap = stepped.heap;
    GCRoot<Finalized> holder(new Finalized());
    auto* owned = new Finalized();
    {
        GCRoot<Finalized> a(owned);
        heap.collect(CellHeap::Kind::Minor);
    }
    ASSERT_TRUE(heap.startMajor());
    holder->peer = owned;
    holder->gcWrite(owned);  // queued by the barrier
    holder->peer = nullptr;
    delete owned;
    auto* reused = new Finalized();  // may take the same address
    holder->peer = reused;
    holder->gcWrite(reused);
    while (!heap.markSome(1000)) {}
    heap.finishMajor();
    EXPECT_EQ(holder->peer->mark, 0x5EED);
}

// Boundaries start a major once the trigger is reached, mark a slice at the
// boundaries that follow, and finish it; ZEPRA_GC_INCREMENTAL=0 marks in one pause
TEST_F(GCCellScript, BoundariesRunAMajorInSteps) {
    if (!gctest::steppedMajorsRun()) GTEST_SKIP();
    CheckedHeap checked;
    CellHeap& heap = checked.heap;
    const bool incremental = heap.incrementalEnabled();
    heap.setCheckEnabled(false);  // a full mark of 400k cells after every minor
    run("var live = []; for (var i = 0; i < 400000; i++) live.push({id: i});");
    heap.collect(CellHeap::Kind::Major);
    const size_t liveBytes = heap.bytes();

    auto churn = [&](size_t majors) {
        const size_t before = heap.collections();
        size_t seen = 0;
        // Small tasks of garbage until `majors` majors have finished
        for (int task = 0; task < 200000 && seen < majors; ++task) {
            const size_t sinceMajor = heap.allocatedSinceMajor();
            run("var junk = []; for (var j = 0; j < 2000; j++) junk.push({j: j}); junk = null;");
            if (heap.allocatedSinceMajor() < sinceMajor && !heap.majorInProgress()) ++seen;
        }
        EXPECT_EQ(seen, majors);
        return heap.collections() - before;
    };

    heap.setIncrementalEnabled(true);
    const size_t steps = heap.markSteps();
    churn(2);
    EXPECT_GT(heap.markSteps(), steps + 2) << "the majors marked in one pause";
    EXPECT_LT(heap.bytes(), liveBytes * 3);

    heap.setIncrementalEnabled(false);
    const size_t stepsOff = heap.markSteps();
    churn(2);
    EXPECT_EQ(heap.markSteps(), stepsOff);
    EXPECT_FALSE(heap.majorInProgress());

    heap.setIncrementalEnabled(incremental);
    run("var total = 0; for (var i = 0; i < live.length; i += 1000) total += live[i].id;");
    EXPECT_EQ(vm_.getGlobal("total").asNumber(), 79800000);
}

