// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

/**
 * @file bytecode_flush_tests.cpp
 * @brief Bytecode flushing (plan step 1.4q, left over): a body compiled on
 *        its first call that no call used for a few major collections goes
 *        back to its record, and its next call compiles it again; a body a
 *        frame holds (a running call, a suspended generator or async
 *        function) is kept
 */

#include <gtest/gtest.h>

#include "bytecode/bytecode_generator.hpp"
#include "heap/heap.hpp"
#include "runtime/execution/context.hpp"
#include "runtime/execution/global_object.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"

#include <string>

using namespace Zepra::Runtime;

namespace {

constexpr unsigned kAge = 3;

class BytecodeFlush : public ::testing::Test {
protected:
    BytecodeFlush() : context_(&vm_) {
        wasEnabled_ = Zepra::Bytecode::bytecodeFlushEnabled();
        wasAge_ = Zepra::Bytecode::bytecodeFlushAge();
        Zepra::Bytecode::setBytecodeFlushing(true, kAge);
        global_ = new GlobalObject(&context_);
        global_->initialize();
        global_->installInto(vm_);
        // A major collection from inside a running script
        vm_.setGlobal("collect", Value::object(new Function("collect", [](const FunctionCallInfo&) {
            CellHeap::current().collect(CellHeap::Kind::Major);
            return Value::undefined();
        }, 0)));
    }
    ~BytecodeFlush() override { Zepra::Bytecode::setBytecodeFlushing(wasEnabled_, wasAge_); }

    void SetUp() override {
        if (!Zepra::Bytecode::lazyCompilationEnabled()) GTEST_SKIP() << "ZEPRA_LAZY=0";
        if (CellHeap::verifyMode()) GTEST_SKIP() << "ZEPRA_GC_VERIFY=1 never frees, so nothing is flushed";
    }

    // The value of `r` after running `source`, as a string
    std::string run(const std::string& source) {
        void* chunk = vm_.compile("var r;\n" + source, "bytecode_flush_test");
        EXPECT_NE(chunk, nullptr) << source;
        if (!chunk) return "<syntax error>";
        ExecutionResult result = vm_.execute(static_cast<const Zepra::Bytecode::BytecodeChunk*>(chunk));
        EXPECT_EQ(result.status, ExecutionResult::Status::Success) << result.error << "\n" << source;
        return vm_.getGlobal("r").toString();
    }

    Function* global(const std::string& name) {
        Value value = vm_.getGlobal(name);
        return value.isObject() ? dynamic_cast<Function*>(value.asObject()) : nullptr;
    }

    // `count` major collections with no script running
    static void majors(unsigned count = kAge) {
        for (unsigned i = 0; i < count; i++) CellHeap::current().collect(CellHeap::Kind::Major);
    }

    static bool flushed(const Function* fn) { return fn && !fn->bytecodeChunk() && fn->lazySource(); }
    static bool compiled(const Function* fn) { return fn && fn->bytecodeChunk() && fn->isFlushable(); }

    VM vm_{nullptr};
    Context context_;
    GlobalObject* global_ = nullptr;
    bool wasEnabled_ = true;
    unsigned wasAge_ = 0;
};

// Past the size from which a function is deferred; pad.length is 568
const std::string kPadding = "var pad = 'padding padding padding padding padding padding padding padding padding';"
                             " pad = pad + pad + pad + pad + pad + pad + pad + pad;";

} // namespace

// A body no call used for kAge major collections is dropped; the next call
// compiles it again and gives the same result
TEST_F(BytecodeFlush, AnIdleBodyIsFlushedAndCompiledAgain) {
    run("function add(a, b) { " + kPadding + " return a + b + pad.length; }");
    Function* add = global("add");
    ASSERT_NE(add, nullptr);
    EXPECT_EQ(run("r = add(2, 3);"), "573");
    ASSERT_TRUE(compiled(add));
    const size_t before = Zepra::Bytecode::flushedBodies();

    majors(kAge - 1);
    EXPECT_TRUE(compiled(add)) << "flushed before its age";
    majors(1);
    EXPECT_TRUE(flushed(add));
    EXPECT_TRUE(add->isCompiled());   // still callable
    EXPECT_GE(Zepra::Bytecode::flushedBodies(), before + 1);   // and other fixtures' bodies
    EXPECT_EQ(add->arity(), 2u);
    EXPECT_EQ(run("r = add.length + ':' + add.name + ':' + String(add).length;").substr(0, 6), "2:add:");

    EXPECT_EQ(run("r = add(2, 3);"), "573");
    EXPECT_TRUE(compiled(add));
}

// A call makes the body young again
TEST_F(BytecodeFlush, ACallResetsTheAge) {
    run("function used() { " + kPadding + " return 1; } used();");
    Function* used = global("used");
    ASSERT_TRUE(compiled(used));
    for (int round = 0; round < 4; round++) {
        majors(kAge - 1);
        EXPECT_EQ(run("r = used();"), "1");
        EXPECT_TRUE(compiled(used));
    }
    majors(kAge);
    EXPECT_TRUE(flushed(used));
}

// The recompiled body reads and writes the same captured variables, and
// every closure of the function shares the new body
TEST_F(BytecodeFlush, ARecompiledBodyKeepsItsCaptures) {
    run("function counter(start) {"
        "  let n = start;"
        "  return { inc: function (by) { " + kPadding + " n += by; return n; },"
        "           get: () => n };"
        "}"
        "var a = counter(10), b = counter(100);"
        "var incA = a.inc, incB = b.inc;"
        "incA(1); incB(1);");
    Function* incA = global("incA");
    Function* incB = global("incB");
    ASSERT_TRUE(compiled(incA));
    majors();
    EXPECT_TRUE(flushed(incA));
    EXPECT_TRUE(flushed(incB));
    EXPECT_EQ(run("r = incA(5) + ',' + a.get() + ',' + incB(7) + ',' + b.get();"), "16,16,108,108");
    ASSERT_TRUE(compiled(incA));
    EXPECT_EQ(incA->bytecodeChunk(), incB->bytecodeChunk());
}

// `this`, `arguments`, a default parameter, a rest parameter and a method's
// `super` after a flush
TEST_F(BytecodeFlush, ARecompiledBodyKeepsThisArgumentsAndSuper) {
    const std::string script =
        "var base = { name() { return 'base'; } };"
        "var obj = { __proto__: base, k: 3,"
        "  method(a, b = 2, ...rest) { " + kPadding + " return super.name() + this.k + a + b + rest.length + arguments.length; } };"
        "function plain() { " + kPadding + " return arguments.length + ':' + typeof this; }"
        "var method = obj.method;";
    run(script);
    const std::string call = "r = obj.method(1) + ' ' + obj.method(1, 5, 6, 7) + ' ' + plain(1, 2);";
    const std::string first = run(call);
    EXPECT_EQ(first, "base31201 base31524 2:object");
    majors();
    EXPECT_TRUE(flushed(global("method")));
    EXPECT_TRUE(flushed(global("plain")));
    EXPECT_EQ(run(call), first);
}

// Flush and compile again, many times over
TEST_F(BytecodeFlush, FlushAndRecompileRepeat) {
    run("var total = 0;"
        "function step(x) { " + kPadding + " total += x; return [total, 'step'].join(' '); }");
    Function* step = global("step");
    ASSERT_NE(step, nullptr);
    const size_t before = Zepra::Bytecode::flushedBodies();
    int total = 0;
    for (int round = 1; round <= 8; round++) {
        total += round;
        EXPECT_EQ(run("r = step(" + std::to_string(round) + ");"), std::to_string(total) + " step");
        EXPECT_TRUE(compiled(step));
        majors();
        EXPECT_TRUE(flushed(step)) << "round " << round;
    }
    EXPECT_GE(Zepra::Bytecode::flushedBodies(), before + 8);
}

// A suspended generator's body is kept: it resumes inside it
TEST_F(BytecodeFlush, ASuspendedGeneratorKeepsItsBody) {
    run("function* gen(n) { " + kPadding + " try { for (let i = 0; i < n; i++) yield i * 2; } finally { r = 'closed'; } }"
        "var g = gen(3); var first = g.next().value;");
    Function* gen = global("gen");
    ASSERT_TRUE(compiled(gen));
    const auto* body = gen->bytecodeChunk();
    majors(kAge * 3);
    EXPECT_TRUE(compiled(gen));
    EXPECT_EQ(gen->bytecodeChunk(), body);
    EXPECT_EQ(run("r = first + ',' + g.next().value + ',' + g.next().value + ',' + g.next().done;"), "0,2,4,true");

    // Finished: nothing resumes in it, and it goes
    majors();
    EXPECT_TRUE(flushed(gen));
    EXPECT_EQ(run("r = [...gen(3)].join();"), "0,2,4");
}

// A generator made but not started holds its body too
TEST_F(BytecodeFlush, AGeneratorNotYetStartedKeepsItsBody) {
    run("function* later() { " + kPadding + " yield 'a'; yield 'b'; } var it = later();");
    Function* later = global("later");
    ASSERT_NE(later, nullptr);
    majors(kAge * 2);
    EXPECT_FALSE(flushed(later));
    EXPECT_EQ(run("r = it.next().value + it.next().value;"), "ab");
}

// An async function waiting at an await is kept, and finishes in the same body
TEST_F(BytecodeFlush, ASuspendedAsyncFunctionKeepsItsBody) {
    run("var release, out = 'pending';"
        "var gate = new Promise(function (resolve) { release = resolve; });"
        "async function waits(tag) { " + kPadding + " try { var v = await gate; return tag + v + pad.length; } finally { out = 'left'; } }"
        "waits('got ').then(function (v) { out = out + ':' + v; });");
    Function* waits = global("waits");
    ASSERT_TRUE(compiled(waits));
    const auto* body = waits->bytecodeChunk();
    majors(kAge * 3);
    EXPECT_TRUE(compiled(waits));
    EXPECT_EQ(waits->bytecodeChunk(), body);
    run("release(42);");
    vm_.runMicrotasks();
    EXPECT_EQ(run("r = out;"), "left:got 42568");

    majors();
    EXPECT_TRUE(flushed(waits));
    run("out = 'again'; waits('once more ').then(function (v) { out = v; });");
    vm_.runMicrotasks();
    EXPECT_EQ(run("r = out;"), "once more 42568");
}

// A function is not flushed while a call of it is on the stack, however
// many collections that call sees
TEST_F(BytecodeFlush, ARunningFunctionKeepsItsBody) {
    EXPECT_EQ(run("function inner(x) { " + kPadding + " for (var i = 0; i < 8; i++) collect(); return x + pad.length; }"
                  "function outer(x) { " + kPadding + " var before = inner(x); for (var i = 0; i < 8; i++) collect(); return before + inner(x) + pad.length; }"
                  "r = outer(1);"),
              "1706");
    EXPECT_TRUE(compiled(global("outer")));
    // Collections inside a call of another function age it as any other
    run("function idle() { " + kPadding + " return 1; } idle();"
        "function busy() { " + kPadding + " for (var i = 0; i < 8; i++) collect(); return 2; } busy();");
    EXPECT_TRUE(flushed(global("idle")));
    EXPECT_TRUE(compiled(global("busy")));
    EXPECT_EQ(run("r = idle() + busy();"), "3");
}

// A deferred function inside a flushed one: closures made before the flush
// keep working, and the recompiled outer one makes new ones as before
TEST_F(BytecodeFlush, InnerFunctionsOfAFlushedFunction) {
    run("function outer(k) {"
        "  function big(x) { " + kPadding + " return x + k + pad.length; }"
        "  var small = (x) => x * k;"
        "  return [big, small];"
        "}"
        "var made = outer(2), oldBig = made[0], oldSmall = made[1];"
        "oldBig(1);");
    Function* outer = global("outer");
    ASSERT_NE(outer, nullptr);
    // outer itself is small enough to compile with its script unless padded: only check what holds
    majors();
    EXPECT_TRUE(flushed(global("oldBig")));
    EXPECT_EQ(run("var again = outer(3); r = oldBig(1) + ',' + oldSmall(5) + ',' + again[0](1) + ',' + again[1](5);"),
              "571,10,572,15");
    majors();
    EXPECT_EQ(run("r = oldBig(1) + ',' + oldSmall(5) + ',' + again[0](1) + ',' + again[1](5);"), "571,10,572,15");
}

// A function in parentheses, as bundles wrap theirs, compiles with its script
// but is flushed as any other, and compiles again with the same captures
TEST_F(BytecodeFlush, AFunctionCompiledWithItsScriptIsFlushedToo) {
    run("var n = 1;"
        "function make(k) { return (function (x) { " + kPadding + " k += x; return k + n + pad.length; }); }"
        "var wrapped = make(10), arrow = (() => { " + kPadding + " return this === undefined ? 0 : pad.length + n; });");
    Function* wrapped = global("wrapped");
    Function* arrow = global("arrow");
    ASSERT_TRUE(compiled(wrapped)) << "it compiles with its script";
    ASSERT_TRUE(compiled(arrow));
    const std::string first = run("r = wrapped(1) + ',' + arrow();");
    EXPECT_EQ(first, "580,569");
    for (int round = 0; round < 3; round++) {
        majors();
        EXPECT_TRUE(flushed(wrapped));
        EXPECT_TRUE(flushed(arrow));
        EXPECT_EQ(run("r = wrapped(0) + ',' + arrow();"), first);
    }
}

// Closures a wrapper made outlive its flushed body
TEST_F(BytecodeFlush, AWrappersFunctionsOutliveItsBody) {
    run("var api = (function (seed) { " + kPadding +
        "  var hidden = seed; function bump() { " + kPadding + " hidden += 1; return hidden; }"
        "  return { bump: bump, peek: () => hidden }; })(5);"
        "var bump = api.bump; bump();");
    majors(kAge * 2);
    EXPECT_TRUE(flushed(global("bump")));
    EXPECT_EQ(run("r = bump() + ',' + api.peek();"), "7,7");
}

// Major collections that mark in steps: a suspended generator is traced in
// one of the steps, with script running between them, and keeps its body; an
// idle function ages by one a finished collection
TEST_F(BytecodeFlush, MajorsThatMarkInSteps) {
    CellHeap& heap = CellHeap::current();
    if (!heap.minorEnabled() || !heap.freeingEnabled()) GTEST_SKIP() << "majors do not mark in steps";
    run("function* gen() { " + kPadding + " yield 1; yield 2; yield pad.length; } var g = gen(); g.next();"
        "function idle() { " + kPadding + " return ['made', 'again', pad.length].join(' '); } idle();"
        "function other(i) { return { i: i, s: 'x' + i }; }");
    Function* gen = global("gen");
    Function* idle = global("idle");
    heap.collect(CellHeap::Kind::Major);   // all of it is old now
    const bool wasOn = heap.incrementalEnabled();
    heap.setIncrementalEnabled(true);
    for (unsigned i = 0; i < kAge * 2; i++) {
        ASSERT_TRUE(heap.startMajor());
        for (int step = 0; step < 1000 && !heap.markSome(0.01); step++) {
            run("var kept = []; for (var i = 0; i < 20; i++) kept.push(other(i));");
        }
        heap.finishMajor();
        EXPECT_TRUE(compiled(gen));
    }
    EXPECT_TRUE(flushed(idle));

    // Compiled again while a major marks, after its holders were traced:
    // the new constants outlive that collection
    ASSERT_TRUE(heap.startMajor());
    for (int step = 0; step < 100000 && !heap.markSome(1.0); step++) {}
    EXPECT_EQ(run("r = idle();"), "made again 568");
    heap.finishMajor();
    ASSERT_TRUE(compiled(idle));
    for (const Value& constant : idle->bytecodeChunk()->constants()) {
        if (constant.isString()) EXPECT_TRUE(heap.contains(cellOf(constant)));
    }
    EXPECT_EQ(run("r = idle() + ' ' + g.next().value + g.next().value;"), "made again 568 2568");
    heap.setIncrementalEnabled(wasOn);
}

// A flushed body's memory is given back: the body is the only holder
TEST_F(BytecodeFlush, AFlushedBodysConstantsAreFreed) {
    run("function words() { " + kPadding + " return ['flushed', 'constant', 'strings'].join(' '); } words();");
    Function* words = global("words");
    ASSERT_TRUE(compiled(words));
    const GCCell* constant = nullptr;
    for (const Value& value : words->bytecodeChunk()->constants()) {
        if (value.isString() && value.toString() == "flushed") constant = cellOf(value);
    }
    ASSERT_NE(constant, nullptr);
    CellHeap& heap = CellHeap::current();
    majors();
    ASSERT_TRUE(flushed(words));
    majors(1);   // the collection after the flush frees what only the body held
    EXPECT_FALSE(heap.contains(constant));
    EXPECT_EQ(run("r = words();"), "flushed constant strings");
}

// ZEPRA_BYTECODE_FLUSH=0: a compiled body stays, and its record goes as before
TEST_F(BytecodeFlush, SwitchedOffNothingIsFlushed) {
    Zepra::Bytecode::setBytecodeFlushing(false, kAge);
    run("function kept() { " + kPadding + " return 'kept'; } kept();");
    Function* kept = global("kept");
    ASSERT_NE(kept, nullptr);
    EXPECT_FALSE(kept->isFlushable());
    majors(kAge * 3);
    EXPECT_NE(kept->bytecodeChunk(), nullptr);
    EXPECT_EQ(run("r = kept();"), "kept");

    // Switched on again, bodies compiled from now on are flushable
    Zepra::Bytecode::setBytecodeFlushing(true, kAge);
    run("function later() { " + kPadding + " return 'later'; } later();");
    majors();
    EXPECT_TRUE(flushed(global("later")));
    EXPECT_NE(kept->bytecodeChunk(), nullptr);
}
