/**
 * @file gc_cell_tests.cpp
 * @brief Cell registration, tracing and the dry run (beta plan step 1.4a)
 *
 * Nothing is freed yet: the dry run marks from the roots a test gives it and
 * reports which cells a collection would free.
 */

#include <gtest/gtest.h>
#include "runtime/execution/context.hpp"
#include "runtime/execution/global_object.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/gc_cell.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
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

    auto* copy = new Object(*onHeap);  // a copy is a new cell of its own
    EXPECT_TRUE(copy->isGCRegistered());
    Object byValueCopy(*onHeap);
    EXPECT_FALSE(byValueCopy.isGCRegistered());

    // A cell made while another's `new` is pending registers on its own
    auto* withString = new Object();
    withString->set("s", Value::string(new String("nested")));
    EXPECT_TRUE(withString->get("s").asString()->isGCRegistered());

    EXPECT_EQ(heap.cellCount(), before + 4);
    delete copy;
    delete onHeap;
    EXPECT_EQ(heap.cellCount(), before + 2);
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
