// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

/**
 * @file iterator_helpers_tests.cpp
 * @brief The Iterator global and Iterator.prototype (beta plan step 2.7g):
 *        one %IteratorPrototype% for every built-in iterator, lazy helpers,
 *        when the underlying iterator is closed, helpers kept across
 *        collections; also Map/WeakMap getOrInsert, Math.sumPrecise and
 *        Uint8Array base64 and hex
 */

#include <gtest/gtest.h>

#include "builtins/exact_sum.hpp"
#include "heap/heap.hpp"
#include "runtime/execution/Sandbox.h"
#include "runtime/execution/context.hpp"
#include "runtime/execution/global_object.hpp"
#include "runtime/execution/vm.hpp"

#include <chrono>
#include <cmath>
#include <limits>
#include <string>

using namespace Zepra::Runtime;

namespace {

class IteratorHelpers : public ::testing::Test {
protected:
    IteratorHelpers() : context_(&vm_) {
        global_ = new GlobalObject(&context_);
        global_->initialize();
        global_->installInto(vm_);
        // An endless iterator that logs what is asked of it
        run(R"(
            var log = [];
            function counting(limit = Infinity) {
                let n = 0;
                return {
                    __proto__: Iterator.prototype,
                    next() { log.push('next'); return n < limit ? { value: n++, done: false } : { value: undefined, done: true }; },
                    return() { log.push('return'); return {}; }
                };
            }
            function failure(f) { try { f(); return 'no error'; } catch (e) { return e.name; } }
        )");
    }

    // The value of `r` after running `source`, as a string
    std::string run(const std::string& source) {
        void* chunk = vm_.compile("var r;\n" + source, "iterator_helpers_test");
        EXPECT_NE(chunk, nullptr) << source;
        if (!chunk) return "<syntax error>";
        ExecutionResult result = vm_.execute(static_cast<const Zepra::Bytecode::BytecodeChunk*>(chunk));
        EXPECT_EQ(result.status, ExecutionResult::Status::Success) << result.error << "\n" << source;
        return vm_.getGlobal("r").toString();
    }

    VM vm_{nullptr};
    Context context_;
    GlobalObject* global_ = nullptr;
};

} // namespace

TEST_F(IteratorHelpers, EveryBuiltInIteratorInheritsFromIteratorPrototype) {
    EXPECT_EQ(run(R"(
        const all = [[].values(), [].entries(), new Map().keys(), new Set().values(), ''[Symbol.iterator](),
                     'a'.matchAll(/a/g), (function*(){})(), new Uint8Array(1).values(), counting().map(x => x)];
        r = all.every(it => it instanceof Iterator) + ',' + all.map(it => Object.prototype.toString.call(it)).join();
    )"),
              "true,[object Array Iterator],[object Array Iterator],[object Map Iterator],[object Set Iterator],"
              "[object String Iterator],[object RegExp String Iterator],[object Generator],[object Array Iterator],"
              "[object Iterator Helper]");
}

TEST_F(IteratorHelpers, ConstructorIsAbstract) {
    EXPECT_EQ(run("r = failure(() => new Iterator()) + failure(() => Iterator());"), "TypeErrorTypeError");
    EXPECT_EQ(run(R"(
        class Mine extends Iterator { next() { return { value: 1, done: false }; } }
        const it = new Mine();
        r = [it instanceof Mine, it.constructor === Mine, it.take(2).toArray()].join();
    )"),
              "true,true,1,1");
}

// Assigning `constructor` or the tag on an object that inherits from Iterator.prototype defines it there
TEST_F(IteratorHelpers, AccessorsDoNotBlockAssignment) {
    EXPECT_EQ(run(R"(
        const o = Object.create(Iterator.prototype);
        o.constructor = 1; o[Symbol.toStringTag] = 'x';
        r = [Object.keys(o).length, String(o), Iterator.prototype.constructor === Iterator].join();
    )"),
              "1,[object x],true");
}

TEST_F(IteratorHelpers, HelpersAreLazy) {
    EXPECT_EQ(run(R"(
        log = [];
        const it = counting().filter(x => x % 2).map(x => x * 10).drop(1).take(2);
        const before = log.length;
        r = before + ':' + it.toArray() + ':' + log.join();
    )"),
              "0:30,50:next,next,next,next,next,next,return");
}

TEST_F(IteratorHelpers, FlatMapTakesIterablesButNoStrings) {
    EXPECT_EQ(run("r = [1, 2].values().flatMap(x => [x, [x]]).toArray().length;"), "4");
    EXPECT_EQ(run("log = []; r = failure(() => counting().flatMap(() => 'ab').next()) + log;"), "TypeErrornext,return");
}

TEST_F(IteratorHelpers, TerminalMethods) {
    EXPECT_EQ(run("r = [counting(4).reduce((a, b) => a + b), counting(4).reduce((a, b) => a + b, 10)].join();"), "6,16");
    EXPECT_EQ(run("log = []; r = [counting().some(x => x == 1), log].join();"), "true,next,next,return");
    EXPECT_EQ(run("log = []; r = [counting(2).every(x => x < 9), log].join();"), "true,next,next,next");
    EXPECT_EQ(run("log = []; r = [counting().find(x => x == 1), log].join();"), "1,next,next,return");
    EXPECT_EQ(run("r = [counting().includes(3), counting(4).includes(1, 2), counting(3).join('-')].join();"),
              "true,false,0-1-2");
    EXPECT_EQ(run("r = failure(() => counting(0).reduce(() => 1));"), "TypeError");
}

// A bad argument closes the iterator before its next was even read
TEST_F(IteratorHelpers, RefusedArgumentsCloseTheIterator) {
    EXPECT_EQ(run("log = []; r = [failure(() => counting().take(-1)), failure(() => counting().drop(NaN)),"
                  "failure(() => counting().map()), failure(() => counting().chunks(1.5)), log].join();"),
              "RangeError,RangeError,TypeError,TypeError,return,return,return,return");
}

TEST_F(IteratorHelpers, AnErrorOfNextDoesNotClose) {
    EXPECT_EQ(run(R"(
        log = [];
        const it = counting(); it.next = () => { throw new RangeError('x'); };
        const helper = it.map(x => x);
        r = [failure(() => helper.next()), helper.next().done, failure(() => helper.return()), log.length].join();
    )"),
              "RangeError,true,no error,0");
}

TEST_F(IteratorHelpers, ReturnClosesOnce) {
    EXPECT_EQ(run(R"(
        log = [];
        const a = counting().map(x => x); a.return(); a.return();
        const b = counting().map(x => x); b.next(); b.return(); b.return();
        r = log.join();
    )"),
              "return,next,return");
}

TEST_F(IteratorHelpers, ARunningHelperRefusesReentry) {
    EXPECT_EQ(run(R"(
        let helper, seen = [];
        helper = counting().map(() => { seen.push(failure(() => helper.next()), failure(() => helper.return())); return 5; });
        r = helper.next().value + ',' + seen;
    )"),
              "5,TypeError,TypeError");
}

TEST_F(IteratorHelpers, FromWrapsOnlyForeignIterators) {
    EXPECT_EQ(run(R"(
        const own = [1].values();
        const foreign = { next() { return { value: 7, done: false }; } };
        const wrapped = Iterator.from(foreign);
        r = [Iterator.from(own) === own, wrapped === foreign, wrapped instanceof Iterator, wrapped.take(2).toArray(),
             Iterator.from('ab').toArray().length, failure(() => Iterator.from(5))].join();
    )"),
              "true,false,true,7,7,2,TypeError");
}

TEST_F(IteratorHelpers, ConcatOpensEachIterableWhenItsTurnComes) {
    EXPECT_EQ(run(R"(
        log = [];
        const source = { [Symbol.iterator]() { log.push('open'); return counting(1); } };
        const it = Iterator.concat([8], source);
        it.next();
        const early = log.length;
        r = [early, it.next().value, it.next().done, log].join();
    )"),
              "0,0,true,open,next,next");
}

TEST_F(IteratorHelpers, Zip) {
    EXPECT_EQ(run("r = JSON.stringify([...Iterator.zip([[1, 2, 3], [4, 5]])]);"), "[[1,4],[2,5]]");
    EXPECT_EQ(run("r = JSON.stringify([...Iterator.zip([[1, 2], [4]], { mode: 'longest', padding: [0, 9] })]);"),
              "[[1,4],[2,9]]");
    EXPECT_EQ(run("r = failure(() => [...Iterator.zip([[1, 2], [4]], { mode: 'strict' })]);"), "TypeError");
    EXPECT_EQ(run("log = []; [...Iterator.zip([counting(1), counting(), counting()])]; r = log.join();"),
              "next,next,next,next,return,return");
    EXPECT_EQ(run("r = JSON.stringify([...Iterator.zipKeyed({ a: [1], b: [2] })]);"), "[{\"a\":1,\"b\":2}]");
}

TEST_F(IteratorHelpers, ChunksAndWindows) {
    EXPECT_EQ(run("r = JSON.stringify([...counting(5).chunks(2)]);"), "[[0,1],[2,3],[4]]");
    EXPECT_EQ(run("r = JSON.stringify([...counting(4).windows(3)]);"), "[[0,1,2],[1,2,3]]");
    EXPECT_EQ(run("r = [...counting(2).windows(3)].length + ',' + "
                  "JSON.stringify([...counting(2).windows(3, 'allow-partial')]);"),
              "0,[[0,1]]");
}

// What only a suspended helper holds survives collections between its steps
TEST_F(IteratorHelpers, StateIsTraced) {
    run(R"(
        const make = tag => [{ v: tag + 1 }, { v: tag + 2 }, { v: tag + 3 }];
        var kept = [
            make('a').values().map((s => x => ({ v: x.v + s.v }))({ v: '!' })),
            [1, 2].values().flatMap(n => make('b' + n)),
            Iterator.concat(make('c'), make('d')),
            Iterator.zip([make('e'), []], { mode: 'longest', padding: [0, { v: 'pad' }] }).map(p => ({ v: p[0].v + p[1].v })),
            make('f').values().windows(2).map(w => ({ v: w[0].v + w[1].v })),
            Iterator.from({ i: make('g').values(), next() { return this.i.next(); } }),
        ];
        var text = '';
    )");
    for (int i = 0; i < 2; ++i) {
        CellHeap::current().collect(i ? CellHeap::Kind::Major : CellHeap::Kind::Minor);
        run("for (const it of kept) text += it.next().value.v + ' ';");
    }
    EXPECT_EQ(run("r = text;"), "a1! b11 c1 e1pad f1f2 g1 a2! b12 c2 e2pad f2f3 g2 ");
}

TEST_F(IteratorHelpers, GetOrInsert) {
    EXPECT_EQ(run(R"(
        const m = new Map([[1, 'a']]), key = {}, w = new WeakMap(), s = Symbol();
        r = [m.getOrInsert(1, 'b'), m.getOrInsert(2, 'c'), m.getOrInsertComputed(3, k => k * 2), m.size,
             w.getOrInsert(key, 1), w.getOrInsertComputed(key, () => 2), w.getOrInsert(s, 3), w.get(s),
             failure(() => w.getOrInsert(1, 1)), failure(() => w.set(Symbol.for('x'), 1))].join();
    )"),
              "a,c,6,3,1,1,3,3,TypeError,TypeError");
}

// "" is a key of the symbol registry like any other
TEST_F(IteratorHelpers, EmptyRegistryKey) {
    EXPECT_EQ(run(R"(
        const empty = Symbol.for('');
        r = [Symbol.keyFor(empty) === '', Symbol.keyFor(Symbol('')), Symbol.keyFor(Symbol.for('a')),
             failure(() => new WeakMap().set(empty, 1)), failure(() => new WeakMap([[empty, 1]])),
             new WeakMap().has(empty)].join();
    )"),
              "true,,a,TypeError,TypeError,false");
}

// Native loops over an iterator that never ends: its next() is a builtin, or
// too short for the interpreter's own check
TEST_F(IteratorHelpers, EndlessNativeLoopsStopAtTheLimit) {
    run(R"(
        var caught = false, closed = false;
        const endless = next => ({ __proto__: Iterator.prototype, next, return() { closed = true; return {}; } });
        var short = endless(() => ({ value: 1, done: false }));
        var native = endless(Object);
        var iterable = { [Symbol.iterator]: () => native };
    )");
    for (const char* loop : {
             "native.toArray()", "native.forEach(Object)", "native.reduce(Object)", "native.some(isNaN.bind(null, 1))",
             "native.includes(1)", "native.join()", "native.drop(Infinity).next()", "native.filter(Boolean.bind(null, 0)).next()",
             "native.chunks(4294967295).next()", "native.map(Object).toArray()", "Iterator.zip([native, native]).toArray()",
             "[...iterable]", "Math.max(...iterable)", "[, ...r] = iterable", "new Set(iterable)", "Array.from(iterable)",
             "short.forEach(() => {})", "[...{ [Symbol.iterator]: () => short }]", "[...{ length: Infinity }]"}) {
        for (const bool byTime : {true, false}) {
            ExecutionLimits limits;
            limits.maxInstructions = byTime ? 0 : 20000;
            if (byTime) limits.maxExecutionTime = std::chrono::milliseconds(10);
            ResourceMonitor monitor(limits);
            void* chunk = vm_.compile(std::string("var r; try { ") + loop + "; } catch (e) { caught = true; }", "endless");
            ASSERT_NE(chunk, nullptr) << loop;
            vm_.setSandbox(&monitor);
            const ExecutionResult result = vm_.execute(static_cast<const Zepra::Bytecode::BytecodeChunk*>(chunk));
            vm_.setSandbox(nullptr);
            EXPECT_EQ(result.status, ExecutionResult::Status::Error) << loop;
            EXPECT_EQ(result.error, "Execution limit exceeded") << loop;
        }
    }
    // The page neither catches the stop nor runs code because of it, and goes on afterwards
    EXPECT_EQ(run("r = [caught, closed, [...[1, 2].values().map(x => x + 1)]].join();"), "false,false,2,3");
}

TEST_F(IteratorHelpers, SumPrecise) {
    EXPECT_EQ(run("r = [Math.sumPrecise([1e30, 0.1, -1e30]), 1 / Math.sumPrecise([]), Math.sumPrecise([Infinity, 1]),"
                  "Math.sumPrecise([Infinity, -Infinity]), failure(() => Math.sumPrecise(['1']))].join();"),
              "0.1,-Infinity,Infinity,NaN,TypeError");
}

TEST_F(IteratorHelpers, Uint8ArrayText) {
    EXPECT_EQ(run("const u = new Uint8Array([0, 251, 255, 16]); r = [u.toBase64(), u.toHex(),"
                  "u.toBase64({ alphabet: 'base64url', omitPadding: true }), Uint8Array.fromBase64(' AP v/ EA '), "
                  "Uint8Array.fromHex('fF00')].join();"),
              "APv/EA==,00fbff10,APv_EA,0,251,255,16,255,0");
    // What comes before the error is written
    EXPECT_EQ(run("const t = new Uint8Array(4); r = failure(() => t.setFromBase64('AQID#')) + t;"), "SyntaxError1,2,3,0");
    EXPECT_EQ(run("const s = new Uint8Array(4); const o = s.setFromBase64('AQIDBAUG'); r = [o.read, o.written].join();"),
              "4,3");
}

TEST(ExactSum, RoundsOnce) {
    using Zepra::Builtins::ExactSum;
    const double largest = std::numeric_limits<double>::max();
    const double smallest = std::numeric_limits<double>::denorm_min();
    auto sum = [](std::initializer_list<double> values) {
        ExactSum total;
        for (double v : values) total.add(v);
        return total.round();
    };
    EXPECT_EQ(sum({smallest, smallest}), 2 * smallest);
    EXPECT_EQ(sum({largest, largest, -largest}), largest);
    EXPECT_EQ(sum({largest, largest}), std::numeric_limits<double>::infinity());
    EXPECT_EQ(sum({-largest, -smallest}), -largest);
    EXPECT_EQ(sum({9007199254740992.0, 1}), 9007199254740992.0);             // a tie goes to even
    EXPECT_EQ(sum({9007199254740992.0, 1, smallest}), 9007199254740994.0);   // just above the tie
    EXPECT_EQ(sum({1, -1}), 0);
}
