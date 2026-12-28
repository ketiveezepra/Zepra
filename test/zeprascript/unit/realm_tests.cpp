// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

/**
 * @file realm_tests.cpp
 * @brief Two realms on one thread (the documents of a page's frames): a
 *        function runs in the realm it was made in, whoever calls it
 *        (ECMA-262 9.3, 10.2.1), errors and promises pass between them, the
 *        caller's limits hold for what it calls, and functions of a realm
 *        that is gone throw
 */

#include <gtest/gtest.h>

#include "runtime/execution/Sandbox.h"
#include "runtime/execution/context.hpp"
#include "runtime/execution/global_object.hpp"
#include "runtime/execution/vm.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

using namespace Zepra::Runtime;

namespace {

/// A VM with the built-ins of its own
class Realm {
public:
    explicit Realm(const std::string& name) : context_(&vm) {
        VM::HostScope scope(vm);
        auto* global = new GlobalObject(&context_);
        vm.setGlobal("__keep", Value::object(global));
        global->initialize();
        global->installInto(vm);
        vm.setErrorReporter([this](const std::string& message, const Value&) { reported.push_back(message); });
        run("var who = '" + name + "';");
    }

    ExecutionResult execute(const std::string& source, ResourceMonitor* monitor = nullptr) {
        void* chunk = vm.compile(source, "realm_test");
        EXPECT_NE(chunk, nullptr) << source;
        if (!chunk) return {};
        vm.setSandbox(monitor);
        ExecutionResult result = vm.execute(static_cast<const Zepra::Bytecode::BytecodeChunk*>(chunk));
        vm.setSandbox(nullptr);
        return result;
    }

    // The value of the global `r` after running `source` and its jobs, as a string
    std::string run(const std::string& source) {
        ExecutionResult result = execute("var r;\n" + source);
        EXPECT_EQ(result.status, ExecutionResult::Status::Success) << result.error << "\n" << source;
        vm.runMicrotasks();
        return vm.getGlobal("r").toString();
    }

    std::string read(const std::string& global) { return vm.getGlobal(global).toString(); }

    VM vm{nullptr};
    std::vector<std::string> reported;

private:
    Context context_;
};

class Realms : public ::testing::Test {
protected:
    Realms() : home(std::make_unique<Realm>("home")), away(std::make_unique<Realm>("away")) {}

    /// Runs `source` in the realm away, and gives home its global `name`
    void give(const std::string& source, const std::vector<std::string>& names) {
        away->run(source);
        for (const std::string& name : names) home->vm.setGlobal(name, away->vm.getGlobal(name));
    }

    std::unique_ptr<Realm> home, away;
};

}  // namespace

TEST_F(Realms, EachHasANumberOfItsOwn) {
    EXPECT_NE(home->vm.realm(), 0u);
    EXPECT_NE(home->vm.realm(), away->vm.realm());
    EXPECT_EQ(VM::ofRealm(away->vm.realm()), &away->vm);
    EXPECT_EQ(VM::ofRealm(0), nullptr);
    const uint32_t gone = away->vm.realm();
    away.reset();
    EXPECT_EQ(VM::ofRealm(gone), nullptr);
    Realm later("later");
    EXPECT_NE(later.vm.realm(), gone);
}

// --- Globals -----------------------------------------------------------------

TEST_F(Realms, AFunctionSeesTheGlobalsOfItsOwnRealm) {
    give("function whose() { return who; } function rename(to) { who = to; fresh = to; } var other = {whose: whose};",
         {"whose", "rename", "other"});
    EXPECT_EQ(home->run("r = [who, whose(), other.whose(), whose.call(null), whose.apply(null, [])].join();"),
              "home,away,away,away,away");
    EXPECT_EQ(home->run("rename('renamed'); r = who + ' ' + typeof fresh;"), "home undefined");
    EXPECT_EQ(away->read("who"), "renamed");
    EXPECT_EQ(away->read("fresh"), "renamed");
}

TEST_F(Realms, ACallbackRunsInItsRealmAndTheCallerGoesOnInItsOwn) {
    give("function each(list, f) { var out = []; for (var i = 0; i < list.length; i++) out.push(who + f(list[i]) + who);"
         " return out.join(); }", {"each"});
    EXPECT_EQ(home->run("r = each([1, 2], function (n) { return who + n; }) + ' ' + who;"),
              "awayhome1away,awayhome2away home");
    // Through a built-in of either realm
    give("function mark(n) { return who + n; } var map = Array.prototype.map;", {"mark", "map"});
    EXPECT_EQ(home->run("r = [1, 2].map(mark).join() + ' ' + map.call([3], function (n) { return who + n; }).join();"),
              "away1,away2 home3");
}

TEST_F(Realms, ClosuresKeepTheirVariables) {
    give("function counter() { var n = 0; return function () { return who + ++n; }; }", {"counter"});
    EXPECT_EQ(home->run("var c = counter(), d = counter(); r = [c(), c(), d()].join();"), "away1,away2,away1");
}

TEST_F(Realms, ObjectsAndFunctionsHaveTheirRealmsPrototypes) {
    give("function make() { return {}; } function fn() {} var theirObject = Object, theirFunction = Function;",
         {"make", "fn", "theirObject", "theirFunction"});
    EXPECT_EQ(home->run("r = [make() instanceof Object, make() instanceof theirObject, fn instanceof Function,"
                        " fn instanceof theirFunction, Object.getPrototypeOf(fn) === theirFunction.prototype].join();"),
              "false,true,false,true,true");
}

TEST_F(Realms, ArraysHaveTheirRealmsPrototype) {
    give("function make() { return [1]; } var theirArray = Array; Array.prototype.mine = 'away';", {"make", "theirArray"});
    EXPECT_EQ(home->run("var a = make(); r = [Array.isArray(a), a instanceof Array, a instanceof theirArray, a.mine].join();"),
              "true,false,true,away");
}

TEST_F(Realms, BuiltInsMakeArraysOfTheirRealm) {
    give("var makers = {rest: function (...all) { return all; }, spread: function () { return [...'ab']; },"
         " split: function () { return 'a,b'.split(','); }, keys: function () { return Object.keys({a: 1}); },"
         " entry: function () { return Object.entries({a: 1})[0]; }, json: function () { return JSON.parse('[1]'); },"
         " match: function () { return /a/.exec('a'); }, all: function () { return 'aa'.match(/a/g); },"
         " from: function () { return Array.from('ab'); }, of: function () { return Array.of(1); },"
         " sized: function () { return Array(2); }, made: function () { return new Array(1, 2); },"
         " map: function () { return [1].map(function (v) { return v; }); }, slice: function () { return [1].slice(); }};"
         " function args() { return arguments; } var theirArray = Array, theirObject = Object;",
         {"makers", "args", "theirArray", "theirObject"});
    EXPECT_EQ(home->run("r = Object.keys(makers).filter(function (name) { var a = makers[name]();"
                        " return !Array.isArray(a) || Object.getPrototypeOf(a) !== theirArray.prototype || a instanceof Array; }).join();"),
              "");
    EXPECT_EQ(home->run("var a = args(1); r = [Object.getPrototypeOf(a) === theirObject.prototype,"
                        " a[Symbol.iterator] === theirArray.prototype.values, [...a].length].join();"), "true,true,1");
    // Ours stay ours when they travel
    home->run("var ours = [1];");
    away->vm.setGlobal("ours", home->vm.getGlobal("ours"));
    EXPECT_EQ(away->run("r = [ours instanceof Array, Array.isArray(ours), ours.map === Array.prototype.map].join();"),
              "false,true,false");
}

// ECMA-262 23.1.3.1.1 step 5: another realm's %Array% as the constructor counts as none
TEST_F(Realms, ArraySpeciesOfAnotherRealm) {
    give("var theirs = [1, 2], theirArray = Array, theirMap = Array.prototype.map; function same(v) { return v; }",
         {"theirs", "theirArray", "theirMap", "same"});
    EXPECT_EQ(home->run("r = [theirs.map(same) instanceof theirArray, Array.prototype.map.call(theirs, same) instanceof Array,"
                        " theirMap.call([1], same) instanceof theirArray, [0].concat(theirs) instanceof Array].join();"),
              "true,true,true,true");
    // A constructor that is called for makes an array of its own realm
    EXPECT_EQ(home->run("r = [Array.from.call(theirArray, [1]) instanceof theirArray, Array.of.call(theirArray, 1) instanceof theirArray,"
                        " new theirArray(3) instanceof theirArray].join();"), "true,true,true");
    EXPECT_EQ(home->run("class Mine extends theirArray {} var m = Mine.from([1, 2]).map(same);"
                        " r = [m instanceof Mine, m instanceof theirArray, m instanceof Array, m.length].join();"), "true,true,false,2");
    // Its species is not even read
    away->run("Object.defineProperty(Array, Symbol.species, {get: function () { throw new Error('read'); }});");
    EXPECT_EQ(home->run("r = Array.prototype.slice.call(theirs, 1) instanceof Array;"), "true");
    EXPECT_EQ(home->run("try { theirs.slice(1); r = 'none'; } catch (e) { r = e.message; }"), "read");
}

TEST_F(Realms, ArraysOfAnotherRealmInheritFromTheirsOnly) {
    give("var theirs = [1, 2];", {"theirs"});
    home->run("Array.prototype.late = 'home'; Array.prototype[3] = 'ours';");
    EXPECT_EQ(home->run("r = [theirs.late, theirs[3], 3 in theirs, [].late, [][3]].join();"), ",,false,home,ours");
    away->run("Array.prototype.late = 'away'; Array.prototype[4] = 'their';"
              " Object.defineProperty(Array.prototype, 'kept', {set: function (v) { got = who + v; }}); var got;");
    EXPECT_EQ(home->run("theirs.kept = 1; r = [theirs.late, theirs[4], 4 in theirs, [].late, [][4]].join();"),
              "away,their,true,home,");
    EXPECT_EQ(away->read("got"), "away1");
}

TEST_F(Realms, IteratingArraysOfAnotherRealm) {
    give("var theirs = [1, 2];", {"theirs"});
    const std::string iterate = "var out = [...theirs]; for (var v of theirs) out.push(v); var [first] = theirs; out.push(first);"
                                " out.push(Array.from(theirs).length, new Uint8Array(theirs).length, new Set(theirs).size); r = out.join();";
    EXPECT_EQ(home->run(iterate), "1,2,1,2,1,2,2,2");
    // Their own iterator counts, not that of the realm that reads them
    home->run("Array.prototype[Symbol.iterator] = function* () { yield 'home'; };");
    EXPECT_EQ(home->run(iterate), "1,2,1,2,1,2,2,2");
    away->run("Array.prototype[Symbol.iterator] = function* () { yield 7; };");
    EXPECT_EQ(home->run(iterate), "7,7,7,1,1,1");
}

TEST_F(Realms, ArraysOfARealmThatIsGone) {
    give("var theirs = [3, 1, 2];", {"theirs"});
    away.reset();
    EXPECT_EQ(home->run("r = [theirs instanceof Array, theirs.length, theirs.map(function (v) { return v * 2; }).join('-'),"
                        " [...theirs].length].join();"), "true,3,6-2-4,3");
}

TEST_F(Realms, EvalAndFunctionOfAnotherRealm) {
    give("var theirEval = eval, theirFunction = Function;", {"theirEval", "theirFunction"});
    // Another realm's eval is an indirect one, whatever name it is called by
    EXPECT_EQ(home->run("r = (function () { var local = 1, eval = theirEval; return eval('who + typeof local'); })();"),
              "awayundefined");
    EXPECT_EQ(home->run("r = new theirFunction('return who')() + theirFunction('a', 'return a + who')(1);"), "away1away");
}

// --- Exceptions --------------------------------------------------------------

TEST_F(Realms, ThrownValuesKeepTheirIdentity) {
    give("var thing = {name: 'thing'}; function fail() { throw thing; } function primitive() { throw 7; }",
         {"thing", "fail", "primitive"});
    EXPECT_EQ(home->run("try { fail(); } catch (e) { r = e === thing; }"), "true");
    EXPECT_EQ(home->run("try { primitive(); } catch (e) { r = typeof e + e; }"), "number7");
}

TEST_F(Realms, AnErrorTheEngineFindsIsOfTheFunctionsRealm) {
    give("function bad() { return undefined.x; } function missing() { return nowhere; }"
         " var theirTypeError = TypeError, theirReferenceError = ReferenceError;",
         {"bad", "missing", "theirTypeError", "theirReferenceError"});
    EXPECT_EQ(home->run("try { bad(); } catch (e) { r = [e instanceof theirTypeError, e instanceof TypeError, e.name].join(); }"),
              "true,false,TypeError");
    EXPECT_EQ(home->run("try { missing(); } catch (e) { r = [e instanceof theirReferenceError, e instanceof ReferenceError].join(); }"),
              "true,false");
}

TEST_F(Realms, ExceptionsPassThroughFinallyAndCatchOfBoth) {
    give("var trace = []; function guard(f) { try { return f(); } finally { trace.push(who); } }"
         " function swallow(f) { try { return f(); } catch (e) { return who + ' caught ' + e.message; } }",
         {"guard", "swallow", "trace"});
    EXPECT_EQ(home->run("try { guard(function () { throw new Error('up'); }); } catch (e) {"
                        " r = [e.message, e instanceof Error, trace.join(), who].join(); }"), "up,true,away,home");
    EXPECT_EQ(home->run("r = swallow(function () { return guard(function () { throw new Error('deep'); }); });"),
              "away caught deep");
    // Both go on as before
    EXPECT_EQ(home->run("r = swallow(function () { return who; });"), "home");
}

// --- Property access and conversions -----------------------------------------

TEST_F(Realms, GettersAndSettersRunInTheirRealm) {
    give("var stored; var box = {get whose() { return who; }, set whose(v) { stored = who + v; }, get bad() { throw who; }};",
         {"box"});
    EXPECT_EQ(home->run("box.whose = 1; var got; try { box.bad; } catch (e) { got = e; } r = box.whose + got;"), "awayaway");
    EXPECT_EQ(away->read("stored"), "away1");
    // One of ours on an object of theirs, and theirs inherited by one of ours
    EXPECT_EQ(home->run("Object.defineProperty(box, 'ours', {get: function () { return who; }});"
                        " r = box.ours + Object.create(box).whose;"), "homeaway");
    EXPECT_EQ(away->run("r = box.ours;"), "home");
}

TEST_F(Realms, ConversionsAndProxiesRunInTheirRealm) {
    give("var text = {toString: function () { return who; }}; var number = {valueOf: function () { return who.length; }};"
         " var primitive = {}; primitive[Symbol.toPrimitive] = function (hint) { return who + hint; };"
         " var proxy = new Proxy({}, {get: function (t, k) { return who + k; }, has: function () { return who === 'away'; }});",
         {"text", "number", "primitive", "proxy"});
    // (well-known symbols are the same ones in every realm)
    EXPECT_EQ(home->run("r = [String(text), number * 2, `${primitive}`, proxy.key, 'x' in proxy].join();"),
              "away,8,awaystring,awaykey,true");
}

// --- Bound functions and constructors ----------------------------------------

TEST_F(Realms, BoundFunctions) {
    give("function show(a, b) { return [who, this.tag, a, b].join(':'); } var bound = show.bind({tag: 't'}, 1);",
         {"show", "bound"});
    EXPECT_EQ(home->run("r = bound(2);"), "away:t:1:2");
    EXPECT_EQ(home->run("r = show.bind({tag: 'u'}, 3)(4);"), "away:u:3:4");
    EXPECT_EQ(home->run("r = Function.prototype.bind.call(show, {tag: 'v'}, 5).call(null, 6);"), "away:v:5:6");
}

TEST_F(Realms, ConstructorsAndSubclasses) {
    give("class Base { constructor(n) { this.n = n; this.where = who; this.target = new.target; } whose() { return who; } }"
         " function Old(n) { this.n = n; this.where = who; } var theirMap = Map;", {"Base", "Old", "theirMap"});
    EXPECT_EQ(home->run("var o = new Old(1), b = new Base(2); r = [o.n, o.where, o instanceof Old, b.n, b.where,"
                        " b.target === Base].join();"), "1,away,true,2,away,true");
    EXPECT_EQ(home->run("class Sub extends Base { constructor() { super(3); this.mine = who; } whose() { return who + super.whose(); } }"
                        " var s = new Sub(); r = [s.n, s.where, s.mine, s.target === Sub, s.whose(), s instanceof Sub,"
                        " s instanceof Base].join();"), "3,away,home,true,homeaway,true,true");
    EXPECT_EQ(home->run("class M extends theirMap { twice(k) { return this.get(k) * 2; } } var m = new M([['a', 4]]);"
                        " r = [m.twice('a'), m instanceof theirMap, m instanceof Map].join();"), "8,true,false");
    EXPECT_EQ(home->run("r = [new (Old.bind(null, 9))().n, Reflect.construct(Base, [8], Old) instanceof Old].join();"), "9,true");
}

// --- Generators --------------------------------------------------------------

TEST_F(Realms, GeneratorsRunInTheirRealm) {
    give("function* numbers() { try { var got = yield who + 1; yield who + got; } catch (e) { yield who + ' caught ' + e; }"
         " finally { who += '!'; } }", {"numbers"});
    EXPECT_EQ(home->run("var g = numbers(); r = [g.next().value, g.next('x').value].join();"), "away1,awayx");
    EXPECT_EQ(home->run("var g2 = numbers(); g2.next(); r = g2.throw('e').value;"), "away caught e");
    EXPECT_EQ(home->run("var g3 = numbers(); g3.next(); var end = g3.return(5); r = [end.value, end.done, who].join();"),
              "5,true,home");
    EXPECT_EQ(away->read("who"), "away!");
}

TEST_F(Realms, IterationAndDelegationAcrossRealms) {
    give("function* theirs() { yield who; yield who; } function drain(it) { var out = []; for (var v of it) out.push(who + v);"
         " return out.join(); }", {"theirs", "drain"});
    EXPECT_EQ(home->run("var out = []; for (var v of theirs()) out.push(v + who); r = out.concat([...theirs()]).join();"),
              "awayhome,awayhome,away,away");
    EXPECT_EQ(home->run("function* both() { yield who; yield* theirs(); yield who; } r = drain(both());"),
              "awayhome,awayaway,awayaway,awayhome");
}

// --- Promises ----------------------------------------------------------------

TEST_F(Realms, OneMicrotaskOrderForAllRealms) {
    give("function later(log, text) { Promise.resolve().then(function () { log.push(who + text); }); }", {"later"});
    EXPECT_EQ(home->run("var log = []; Promise.resolve().then(function () { log.push(who + 1); later(log, 4); });"
                        " later(log, 2); queueMicrotask(function () { log.push(who + 3); }); log.push('sync');"), "undefined");
    EXPECT_EQ(home->run("r = log.join();"), "sync,home1,away2,home3,away4");
    EXPECT_FALSE(away->vm.hasPendingJobs());
}

TEST_F(Realms, NoJobRunsBeforeTheScriptOutsideIsDone) {
    give("var seen = []; function start() { Promise.resolve().then(function () { seen.push('job'); }); seen.push('start'); }",
         {"start", "seen"});
    EXPECT_EQ(home->run("start(); seen.push('home'); r = seen.join();"), "start,home");
    EXPECT_EQ(home->run("r = seen.join();"), "start,home,job");
}

TEST_F(Realms, AsyncFunctionsAwaitEachOther) {
    give("async function answer(p) { var v = await p; return who + v; } async function fail() { await null; throw new Error(who); }"
         " async function* stream() { yield who + 1; await null; yield who + 2; }", {"answer", "fail", "stream"});
    home->run("var log = []; (async function () {"
              " log.push(who + await answer(Promise.resolve(1)));"
              " try { await fail(); } catch (e) { log.push(who + ' caught ' + e.message); }"
              " for await (var v of stream()) log.push(who + v);"
              " })();");
    EXPECT_EQ(home->run("r = log.join();"), "homeaway1,home caught away,homeaway1,homeaway2");
    EXPECT_TRUE(home->reported.empty());
    EXPECT_TRUE(away->reported.empty());
}

TEST_F(Realms, ARejectionNobodyHandlesIsReportedByItsRealm) {
    give("function reject() { Promise.reject(new Error('lost')); }", {"reject"});
    home->run("reject();");
    EXPECT_TRUE(home->reported.empty());
    ASSERT_EQ(away->reported.size(), 1u);
    EXPECT_NE(away->reported[0].find("lost"), std::string::npos);
    // One the other realm handles is none
    give("function handled() { return Promise.reject(1); }", {"handled"});
    home->run("handled().catch(function () { who = 'saw it'; });");
    EXPECT_EQ(home->read("who"), "saw it");
    EXPECT_EQ(away->reported.size(), 1u);
}

TEST_F(Realms, HeldJobsWaitAndClosedOnesAreDropped) {
    give("var ran = []; function queue(n) { Promise.resolve().then(function () { ran.push(n); }); }", {"queue", "ran"});
    away->vm.holdJobs(true);
    home->run("var own = 0; queue(1); Promise.resolve().then(function () { own++; });");
    EXPECT_EQ(home->run("r = own + ' ' + ran.length;"), "1 0");
    away->vm.holdJobs(false);
    home->vm.runMicrotasks();
    EXPECT_EQ(home->run("r = ran.join();"), "1");
    away->vm.closeJobs();
    home->run("queue(2);");
    EXPECT_EQ(home->run("r = ran.join();"), "1");
}

// --- Limits ------------------------------------------------------------------

TEST_F(Realms, RecursionThroughBothIsARangeError) {
    give("function pong(f, n) { return f(n + 1); } function endless() { return endless(); }", {"pong", "endless"});
    EXPECT_EQ(home->run("var depth = 0; function ping(n) { depth = n; return pong(ping, n); }"
                        " try { ping(0); r = 'none'; } catch (e) { r = e.name + (depth > 50); }"), "RangeErrortrue");
    EXPECT_EQ(home->run("try { endless(); r = 'none'; } catch (e) { r = e.name; }"), "RangeError");
    // Neither realm is the worse for it, and an ordinary depth works
    EXPECT_EQ(home->run("function down(n) { return n ? pong(function () { return down(n - 1); }, 0) : who; } r = down(50);"), "home");
    EXPECT_EQ(away->run("r = who;"), "away");
}

TEST_F(Realms, RecursionThroughGettersOfBoth) {
    give("var pair = {get a() { return this.b; }};", {"pair"});
    EXPECT_EQ(home->run("Object.defineProperty(pair, 'b', {get: function () { return this.a; }});"
                        " try { pair.a; r = 'none'; } catch (e) { r = e.name; }"), "RangeError");
}

TEST_F(Realms, TheCallersLimitStopsWhatItCalls) {
    give("var ended = 0; function spin() { try { for (;;) {} } finally { ended++; } } function whose() { return who; }",
         {"spin", "whose"});
    ExecutionLimits limits;
    limits.maxInstructions = 200000;
    limits.maxExecutionTime = std::chrono::milliseconds(0);
    limits.maxMemoryGrowthBytes = 0;
    ResourceMonitor monitor(limits);
    ExecutionResult result = home->execute("var after = 0; try { spin(); } catch (e) {} after = 1;", &monitor);
    EXPECT_EQ(result.status, ExecutionResult::Status::Error);
    EXPECT_EQ(result.error, "Execution limit exceeded");
    EXPECT_EQ(home->read("after"), "0") << "the script that called ends too, its catch sees nothing";
    // The next scripts of both run
    EXPECT_EQ(home->run("r = whose();"), "away");
    EXPECT_EQ(away->run("r = who;"), "away");
}

// --- A realm that is gone ----------------------------------------------------

TEST_F(Realms, AFunctionWhoseRealmIsGoneThrows) {
    give("function whose() { return who; } class Base {} var bound = whose.bind(null); var iterator = (function* () { yield 1; yield 2; })();"
         " iterator.next(); var box = {plain: 5, list: [1, 2], get got() { return who; }, set got(v) {}, inner: {deep: 'kept'}};",
         {"whose", "Base", "bound", "iterator", "box"});
    away.reset();
    home->run("function outcome(f) { try { f(); return 'none'; } catch (e) { return e.name + (e instanceof TypeError); } }");
    EXPECT_EQ(home->run("r = outcome(whose);"), "TypeErrortrue");
    EXPECT_EQ(home->run("r = outcome(bound);"), "TypeErrortrue");
    EXPECT_EQ(home->run("r = outcome(function () { new Base(); });"), "TypeErrortrue");
    EXPECT_EQ(home->run("r = outcome(function () { class S extends Base {} new S(); });"), "TypeErrortrue");
    EXPECT_EQ(home->run("r = outcome(function () { return box.got; });"), "TypeErrortrue");
    EXPECT_EQ(home->run("r = outcome(function () { box.got = 1; });"), "TypeErrortrue");
    EXPECT_EQ(home->run("r = outcome(function () { [1].map(whose); });"), "TypeErrortrue");
    EXPECT_EQ(home->run("r = outcome(function () { iterator.next(); });"), "TypeErrortrue");
    // Its data stays
    EXPECT_EQ(home->run("r = [typeof whose, whose.name, box.plain, box.list[1], box.inner.deep].join();"),
              "function,whose,5,2,kept");
}

TEST_F(Realms, PromisesOfARealmThatIsGone) {
    give("var done = Promise.resolve(3);"
         " async function waits(p) { await p; who = 'ran'; }", {"done", "waits"});
    home->run("var open, gate = new Promise(function (resolve) { open = resolve; }); waits(gate); var log = [];");
    away.reset();
    // A continuation of the realm that is gone does not run, and harms nothing
    home->run("open(1); gate.then(function (v) { log.push('gate' + v); });");
    home->run("(async function () { try { log.push(await done); } catch (e) { log.push(e.name); } })();");
    // (`done` settles one way or the other: its then() is a function of the realm that is gone)
    EXPECT_EQ(home->run("r = log[0] + log.length;"), "gate12");
    EXPECT_TRUE(home->reported.empty()) << home->reported.front();
}

TEST_F(Realms, ACallerThatIsGoneLeavesTheOthersFunctionsAlone) {
    give("function whose() { return who; } var kept = [whose];", {"whose"});
    EXPECT_EQ(home->run("r = whose();"), "away");
    home.reset();
    EXPECT_EQ(away->run("r = kept[0]() + (function () { try { null.x; } catch (e) { return e instanceof TypeError; } })();"),
              "awaytrue");
}
