// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

/**
 * @file array_tests.cpp
 * @brief Array and Array.prototype as ECMA-262 23.1 describes them: any
 *        receiver, holes, getters, proxies, species and changes by callbacks
 */

#include <gtest/gtest.h>

#include "builtins/array.hpp"
#include "runtime/execution/context.hpp"
#include "runtime/execution/global_object.hpp"
#include "runtime/execution/vm.hpp"

#include <string>

using namespace Zepra::Runtime;

namespace {

class ArrayScript : public ::testing::Test {
protected:
    ArrayScript() : context_(&vm_) {
        global_ = new GlobalObject(&context_);
        global_->initialize();
        global_->installInto(vm_);
    }

    /// Runs `source` and returns the global `r` as text
    std::string run(const std::string& source) {
        void* chunk = vm_.compile("var r;\n"
                                  "function thrown(f) { try { f(); } catch (e) { return e.name; } return 'none'; }\n" +
                                      source, "array_test");
        EXPECT_NE(chunk, nullptr) << source;
        if (!chunk) return "";
        ExecutionResult result = vm_.execute(static_cast<const Zepra::Bytecode::BytecodeChunk*>(chunk));
        EXPECT_EQ(result.status, ExecutionResult::Status::Success) << result.error;
        return vm_.getGlobal("r").toString();
    }

    VM vm_{nullptr};
    Context context_;
    GlobalObject* global_ = nullptr;
};

} // namespace

TEST_F(ArrayScript, MethodsTakeAnyArrayLike) {
    EXPECT_EQ(run("var o = { length: 3, 0: 'a', 2: 'c' };"
                  "r = Array.prototype.map.call(o, x => x + x).length + Array.prototype.join.call(o, '-') +"
                  "    Array.prototype.indexOf.call('hello', 'l');"), "3a--c2");
    EXPECT_EQ(run("var o = {}; Array.prototype.push.call(o, 'x', 'y'); r = o.length + o[1];"), "2y");
    EXPECT_EQ(run("var o = { length: 2, 0: 1, 1: 2 }; r = Array.prototype.shift.call(o) + '|' + o[0] + (1 in o) + o.length;"),
              "1|2false1");
    EXPECT_EQ(run("r = thrown(() => Array.prototype.map.call(null, x => x));"), "TypeError");
}

TEST_F(ArrayScript, LengthsReachTwoToThe53) {
    EXPECT_EQ(run("var o = { length: 2 ** 53 - 1 };"
                  "r = thrown(() => Array.prototype.push.call(o, 1)) + o.length;"), "TypeError9007199254740991");
    EXPECT_EQ(run("var o = { length: 2 ** 53 + 2, 9007199254740989: 'z' };"
                  "r = Array.prototype.lastIndexOf.call(o, 'z');"), "9007199254740989");
}

TEST_F(ArrayScript, HolesAreNotVisitedAndStayHoles) {
    EXPECT_EQ(run("var a = [1, 2, 3]; delete a[1]; var seen = 0; a.forEach(() => seen++);"
                  "var m = a.map(x => x * 2); r = [seen, 1 in m, m.length, 1 in a.slice(), 1 in a.concat([])].join();"),
              "2,false,3,false,false");
    EXPECT_EQ(run("var a = new Array(3); r = [0 in a, a.fill(undefined).indexOf(undefined), 0 in a].join();"),
              "false,0,true");
    EXPECT_EQ(run("var a = [1, 2, 3]; delete a[0]; r = [a.includes(undefined), a.indexOf(undefined), a.findIndex(x => !x)].join();"),
              "true,-1,0");
    EXPECT_EQ(run("var a = [1, , 3]; delete a[1]; a.reverse(); r = Object.keys(a).join() + a;"), "0,23,,1");
}

TEST_F(ArrayScript, InheritedElementsAndGettersAreRead) {
    EXPECT_EQ(run("var a = new Array(2); Array.prototype[1] = 'p'; var s = a[1] + a.join('/') + a.slice().hasOwnProperty(1);"
                  "delete Array.prototype[1]; r = s;"), "p/ptrue");
    EXPECT_EQ(run("var a = [1, 2, 3]; Object.defineProperty(a, '1', { get() { return 'g'; } });"
                  "r = a[1] + a.map(x => x).join('') + a.length;"), "g1g33");
}

TEST_F(ArrayScript, CallbacksMayChangeTheArray) {
    EXPECT_EQ(run("var a = [1, 2, 3, 4], seen = []; a.forEach(x => { seen.push(x); if (x === 1) a.length = 2; }); r = seen.join();"),
              "1,2");
    EXPECT_EQ(run("var a = [1, 2], n = 0; a.forEach(() => { n++; a.push(0); }); r = n + '' + a.length;"), "24");
    EXPECT_EQ(run("var a = [1, 2, 3]; r = a.slice({ valueOf() { a.length = 1; return 0; } }).length + ('' + a);"), "31");
    EXPECT_EQ(run("var a = [3, 2, 1]; a.sort((x, y) => { a.length = 0; return x - y; }); r = a.join();"), "1,2,3");
}

TEST_F(ArrayScript, SpeciesDecidesTheResult) {
    EXPECT_EQ(run("class A extends Array {} var a = A.from([1, 2, 3]);"
                  "r = [a instanceof A, a.map(x => x) instanceof A, a.filter(x => x > 1).length, a.concat([4]) instanceof A,"
                  "     A.of(7) instanceof A, new A(3).length].join();"), "true,true,2,true,true,3");
    EXPECT_EQ(run("class B extends Array { static get [Symbol.species]() { return Array; } }"
                  "r = new B(1, 2).slice() instanceof A;"), "false");
    EXPECT_EQ(run("var a = [1]; a.constructor = 1; r = thrown(() => a.map(x => x));"), "TypeError");
}

TEST_F(ArrayScript, ConcatSpreads) {
    EXPECT_EQ(run("var o = { length: 1, 0: 'o', [Symbol.isConcatSpreadable]: true }; var n = [1]; n[Symbol.isConcatSpreadable] = false;"
                  "var c = [].concat(o, n, 'ab', [2, [3]]); r = c.length + c[0] + (c[1] === n) + c[2] + c[4].length;"), "5otrueab1");
    EXPECT_EQ(run("r = [].concat(new Proxy([1, 2], {})).length;"), "2");
}

TEST_F(ArrayScript, SortIsStableWithUndefinedLast) {
    EXPECT_EQ(run("var a = []; for (var i = 0; i < 200; i++) a.push({ k: i % 3, i: i });"
                  "a.sort((x, y) => x.k - y.k); var ok = true;"
                  "for (var i = 1; i < 200; i++) if (a[i - 1].k > a[i].k || (a[i - 1].k === a[i].k && a[i - 1].i > a[i].i)) ok = false;"
                  "r = ok;"), "true");
    EXPECT_EQ(run("var a = [3, undefined, 1]; a[4] = 2; a.sort(); r = a.join() + (3 in a) + (4 in a) + a.length;"),
              "1,2,3,,truefalse5");
    EXPECT_EQ(run("r = [10, 9, 1].sort().join() + thrown(() => [1, 2].sort(null)) + thrown(() => [2, 1].sort(() => { throw new RangeError(); }));"),
              "1,10,9TypeErrorRangeError");
    // A comparator that contradicts itself orders somehow, and safely
    EXPECT_EQ(run("var a = []; for (var i = 0; i < 500; i++) a.push(i); a.sort(() => -1); r = a.length;"), "500");
}

TEST_F(ArrayScript, FromReadsIteratorsAndArrayLikes) {
    EXPECT_EQ(run("r = Array.from(new Set([1, 2]), function (x, i) { return x + i + this.n; }, { n: 10 }).join();"), "11,13");
    EXPECT_EQ(run("r = Array.from({ length: 2, 0: 'a' }).length + Array.from('h\\u{1F600}').length;"), "4");
    EXPECT_EQ(run("var closed = 0; var it = { [Symbol.iterator]() { return { next() { return { value: 1, done: false }; }, return() { closed++; return {}; } }; } };"
                  "r = thrown(() => Array.from(it, () => { throw new RangeError(); })) + closed;"), "RangeError1");
    EXPECT_EQ(run("function C(n) { this.n = arguments.length; } var c = Array.from.call(C, [5]); r = c.n + ',' + c[0] + ',' + c.length;"),
              "0,5,1");
}

TEST_F(ArrayScript, FromAsyncAwaitsEachElement) {
    run("var out = ''; Array.fromAsync([Promise.resolve(1), 2], async x => x * 2).then(a => { out = a.join(); });");
    EXPECT_EQ(run("r = out;"), "2,4");
    run("var out = ''; Array.fromAsync((async function* () { yield 1; yield 2; })()).then(a => { out = a.join('+'); });");
    EXPECT_EQ(run("r = out;"), "1+2");
    run("var out = ''; Array.fromAsync([Promise.reject(new RangeError())]).catch(e => { out = e.name; });");
    EXPECT_EQ(run("r = out;"), "RangeError");
}

TEST_F(ArrayScript, ProxiesSeeTheStandardTraps) {
    EXPECT_EQ(run("var log = []; var p = new Proxy([1, 2], { get(t, k) { log.push('get ' + String(k)); return t[k]; },"
                  "                                          has(t, k) { log.push('has ' + String(k)); return k in t; } });"
                  "Array.prototype.forEach.call(p, () => 0); r = log.join();"), "get length,has 0,get 0,has 1,get 1");
}

TEST_F(ArrayScript, IteratorsAndPropertyAttributes) {
    EXPECT_EQ(run("var it = [1, 2][Symbol.iterator](); it.next(); it.next(); it.next();"
                  "r = it.next().done + Object.prototype.toString.call(it) +"
                  "    (Array.prototype[Symbol.iterator] === Array.prototype.values) + [...[7, 8].entries()].join(';');"),
              "true[object Array Iterator]true0,7;1,8");
    EXPECT_EQ(run("var u = Array.prototype[Symbol.unscopables];"
                  "r = Object.getPrototypeOf(u) + '' + u.flat + u.map + Array.isArray(Array.prototype) + Object.keys(Array.prototype).length;"),
              "nulltrueundefinedtrue0");
}

TEST_F(ArrayScript, LengthAssignment) {
    EXPECT_EQ(run("var a = [1, 2, 3]; a.length = 1; a.length = 3; r = a.join() + (1 in a);"), "1,,false");
    EXPECT_EQ(run("r = thrown(() => { [].length = -1; }) + thrown(() => new Array(1.5));"), "RangeErrorRangeError");
}

TEST_F(ArrayScript, ArraysWithoutPrototype) {
    EXPECT_EQ(run("var P = Array.prototype, bare = a => Object.setPrototypeOf(a, null);"
                  "var a = bare([3, , 2]), b = bare([3, , 1, 2]), c = Object.freeze(bare([1])), d = bare([1]);"
                  "Object.defineProperty(d, 'length', { writable: false });"
                  "r = [P.unshift.call(a, 8), P.join.call(a), 2 in a, P.splice.call(b, 0, 0, 1).length, P.join.call(b),"
                  "     thrown(() => P.push.call(c, 2)), thrown(() => P.push.call(d, 2)), thrown(() => P.fill.call(c, 2)),"
                  "     P.map.call(a, x => x).length, P.slice.call(a, 1, 3).length].join('|');"),
              "4|8,3,,2|false|0|1,3,,1,2|TypeError|TypeError|TypeError|4|2");
}

TEST_F(ArrayScript, HolesMoveWithTheElements) {
    const std::string show = "function show(a) { var s = ''; for (var i = 0; i < a.length; i++) s += i in a ? a[i] : '_'; return s; }";
    EXPECT_EQ(run(show + "var a = [1, , 3, undefined, , 6]; var out = [a.shift(), show(a)];"
                         "a.unshift(7, undefined); out.push(show(a)); out.push(show(a.splice(2, 3, 8)), show(a));"
                         "a.reverse(); out.push(show(a)); out.push(show(a.slice(1, 3)), show(a.concat([, 1])));"
                         "r = out.join();"),
              "1,_3undefined_6,7undefined_3undefined_6,_3undefined,7undefined8_6,6_8undefined7,_8,6_8undefined7_1");
    // Against a plain model, across the 64 slots that share a word of marks
    EXPECT_EQ(run("var seed = 1; function random(n) { return (seed = seed * 48271 % 2147483647) % n; }"
                  "var ok = true, a = [], model = [];"   // model: 0 for a hole
                  "for (var step = 0; step < 1500 && ok; step++) {"
                  "  var at = random(model.length + 1), n = random(5) ? random(4) : random(150), items = [], v = step + 1;"
                  "  switch (random(8)) {"
                  "    case 0: a.length += n; while (n--) model.push(0); break;"
                  "    case 1: if (n > 3) n = 3; while (n--) { a.shift(); model.splice(0, 1); } break;"
                  "    case 2: while (n--) items.push(v); a.unshift(...items); model = items.concat(model); break;"
                  "    case 3: a.reverse(); model.reverse(); break;"
                  "    case 4: if (at < model.length) { delete a[at]; model[at] = 0; } break;"
                  "    case 5: a.length = at; model.length = at; break;"
                  "    default: while (n--) items.push(v); n = random(5) ? random(4) : random(150);"
                  "      a.splice(at, n, ...items); model = model.slice(0, at).concat(items, model.slice(at + n));"
                  "  }"
                  "  var copy = a.slice(at), seen = [];"
                  "  a.forEach((x, i) => { seen.push(i); });"
                  "  ok = a.length === model.length && copy.length === Math.max(0, a.length - at) &&"
                  "       seen.join() === model.map((x, i) => x ? i : -1).filter(i => i >= 0).join();"
                  "  for (var i = 0; i < a.length && ok; i++) {"
                  "    ok = i in a === model[i] > 0 && (a[i] || 0) === model[i] && (i < at || i - at in copy === i in a);"
                  "  }"
                  "}"
                  "r = ok + '' + step;"), "true1500");
}

TEST_F(ArrayScript, SparseIterationSkipsHoles) {
    // One pass over the slots, however many elements there are
    EXPECT_EQ(run("var a = new Array(3000000), n = 0; for (var i = 0; i < a.length; i += 3000) a[i] = 1;"
                  "a.forEach(() => { n++; }); r = n + ',' + a.reduceRight((x, y) => x + y) + ',' + a.filter(x => x).length + ',' +"
                  "    a.lastIndexOf(1) + ',' + Object.keys(a.map(x => x)).length;"), "1000,1000,1000,2997000,1000");
    EXPECT_EQ(run("var o = { length: 60000, 4000000000: 1 }; for (var i = 0; i < 60000; i += 6000) o[i] = i;"
                  "var s = []; Array.prototype.forEach.call(o, (x, i) => { s.push(i / 6000); }); r = s.join('');"
                  "s = []; Array.prototype.reduceRight.call(o, (x, y, i) => { s.push(i / 6000); }, 0); r += s.join('');"),
              "01234567899876543210");
    // Elements that a prototype has, and an accessor among the holes
    EXPECT_EQ(run("var p = Object.create(Array.prototype); p[5000] = 'p'; var a = new Array(9000); a[8000] = 'a';"
                  "Object.setPrototypeOf(a, p); Object.defineProperty(a, 3000, { get() { return 'g'; }, enumerable: true });"
                  "var s = ''; a.forEach((x, i) => { s += x + i; }); a.reduceRight((q, x, i) => { s += x + i; }, 0); r = s;"),
              "g3000p5000a8000a8000p5000g3000");
}

TEST_F(ArrayScript, JoinStopsAtCycles) {
    EXPECT_EQ(run("var a = [1]; a.push(a, null, [2, [3]]); r = a.join() + '|' + a;"), "1,,,2,3|1,,,2,3");
}

TEST_F(ArrayScript, CopyingMethods) {
    EXPECT_EQ(run("var a = [3, 1, 2]; r = [a.toSorted().join(''), a.toReversed().join(''), a.toSpliced(1, 1, 'x', 'y').join(''),"
                  "     a.with(-1, 9).join(''), thrown(() => a.with(5, 0)), a.join('')].join();"),
              "123,213,3xy2,319,RangeError,312");
    EXPECT_EQ(run("r = [1, [2, [3, [4]]]].flat(Infinity).join() + [1, 2].flatMap(x => [x, [x]]).length + [1, 2, 3, 4, 5].copyWithin(0, 3).join('');"),
              "1,2,3,4445345");
}
