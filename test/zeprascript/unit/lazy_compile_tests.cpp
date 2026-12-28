// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

/**
 * @file lazy_compile_tests.cpp
 * @brief Lazy compilation (plan step 1.4q): a function's body is compiled on
 *        its first call, from its source, with the captures its script's
 *        compile settled; the functions inside it that were deferred too are
 *        jumped over and stay deferred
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

class LazyCompile : public ::testing::Test {
protected:
    LazyCompile() : context_(&vm_) {
        global_ = new GlobalObject(&context_);
        global_->initialize();
        global_->installInto(vm_);
    }

    void SetUp() override {
        if (!Zepra::Bytecode::lazyCompilationEnabled()) GTEST_SKIP() << "ZEPRA_LAZY=0";
    }

    // The value of `r` after running `source`, as a string
    std::string run(const std::string& source) {
        void* chunk = vm_.compile("var r;\n" + source, "lazy_compile_test");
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

    VM vm_{nullptr};
    Context context_;
    GlobalObject* global_ = nullptr;
};

// Pads a body past the size from which a function is deferred (a smaller one
// compiles with its script); pad.length is 568
const std::string kPadding = "var pad = 'padding padding padding padding padding padding padding padding padding';"
                             " pad = pad + pad + pad + pad + pad + pad + pad + pad;";

} // namespace

TEST_F(LazyCompile, AFunctionIsCompiledOnItsFirstCall) {
    run("function add(a, b) { " + kPadding + " return a + b; } function unused() { " + kPadding + " return 1; }"
        "function small() { return 2; }");
    Function* small = global("small");
    ASSERT_NE(small, nullptr);
    EXPECT_EQ(small->lazySource(), nullptr);   // compiled with its script
    EXPECT_NE(small->bytecodeChunk(), nullptr);
    Function* add = global("add");
    Function* unused = global("unused");
    ASSERT_NE(add, nullptr);
    ASSERT_NE(unused, nullptr);
    EXPECT_NE(add->lazySource(), nullptr);
    EXPECT_EQ(add->bytecodeChunk(), nullptr);
    EXPECT_TRUE(add->isCompiled());
    EXPECT_EQ(run("r = add(2, 3);"), "5");
    EXPECT_EQ(add->lazySource(), nullptr);
    EXPECT_NE(add->bytecodeChunk(), nullptr);
    EXPECT_NE(unused->lazySource(), nullptr);   // never called: never compiled
}

// Each kind of binding a body can reach from outside resolves as an eager
// compile resolves it
TEST_F(LazyCompile, CapturesThisArgumentsAndSuperAsBefore) {
    EXPECT_EQ(run("function outer(a) {"
                  "  let b = a * 2;"
                  "  const inner = (c) => a + b + c;"
                  "  function count() { return arguments.length + b; }"
                  "  var o = { m(x) { return x + b; }, get v() { return b; } };"
                  "  return [inner(1), count(1, 2, 3), o.m(5), o.v].join();"
                  "}"
                  "r = outer(3);"),
              "10,9,11,6");
    EXPECT_EQ(run("var base = { hi() { return 'base'; } };"
                  "var derived = { __proto__: base, hi() { return 'derived>' + super.hi(); },"
                  "                arrow() { return (() => super.hi())(); } };"
                  "r = derived.hi() + ' ' + derived.arrow();"),
              "derived>base base");
    EXPECT_EQ(run("var self = (function fact(n) { return n <= 1 ? 1 : n * fact(n - 1); });"
                  "var counter = (function () { let n = 0; return { inc: () => ++n, get: function () { return n; } }; })();"
                  "counter.inc(); counter.inc();"
                  "r = self(5) + ' ' + counter.get();"),
              "120 2");
}

TEST_F(LazyCompile, StrictModeComesFromTheCodeAround) {
    EXPECT_EQ(run("var sloppy = function () { return typeof this; };"
                  "var strict = (function () { 'use strict'; return function () { return typeof this; }; })();"
                  "r = sloppy() + ' ' + strict();"),
              "object undefined");
}

TEST_F(LazyCompile, GeneratorsAndToStringWork) {
    EXPECT_EQ(run("function* gen(n) { for (let i = 0; i < n; i++) yield i * 2; }"
                  "r = [...gen(4)].join();"),
              "0,2,4,6");
    EXPECT_EQ(run("function named(x) { return x; } r = String(named);"), "function named(x) { return x; }");
}

// Closures made before the first call share the body it compiles
TEST_F(LazyCompile, ClosuresMadeBeforeTheFirstCallShareItsBody) {
    run("function make(k) { return function (x) { " + kPadding + " return x + k; }; }"
        "var one = make(1), two = make(2);");
    Function* one = global("one");
    Function* two = global("two");
    ASSERT_NE(one, nullptr);
    ASSERT_NE(two, nullptr);
    EXPECT_NE(two->lazySource(), nullptr);
    EXPECT_EQ(run("r = one(10) + ',' + two(10);"), "11,12");
    EXPECT_NE(one->bytecodeChunk(), nullptr);
    EXPECT_EQ(one->bytecodeChunk(), two->bytecodeChunk());
}

// A large function inside a deferred one is jumped over when the outer one
// compiles, and stays deferred until it is called itself
TEST_F(LazyCompile, ALargeInnerFunctionStaysDeferred) {
    EXPECT_EQ(run("var outerValue = 7, inner, arrow;"
                  "function outer() {"
                  "  var captured = 5;"
                  "  function innerFn(x) { " + kPadding + " return x + captured + outerValue + pad.length; }"
                  "  var arrowFn = (y) => { " + kPadding + " return y * captured + pad.length; };"
                  "  inner = innerFn; arrow = arrowFn;"
                  "  return 'made';"
                  "}"
                  "r = outer();"),
              "made");
    Function* inner = global("inner");
    Function* arrow = global("arrow");
    ASSERT_NE(inner, nullptr);
    ASSERT_NE(arrow, nullptr);
    EXPECT_NE(inner->lazySource(), nullptr);
    EXPECT_NE(arrow->lazySource(), nullptr);
    EXPECT_EQ(run("r = inner(1) + ',' + arrow(2);"), "581,578");
    EXPECT_EQ(inner->lazySource(), nullptr);
}

// An arrow that is jumped over still makes the method around it keep its
// `super`
TEST_F(LazyCompile, AJumpedOverArrowKeepsTheMethodsSuper) {
    EXPECT_EQ(run("var base = { name() { return 'base'; } };"
                  "var obj = { __proto__: base, wrap() {"
                  "  var later = () => { " + kPadding + " return super.name() + pad.length; };"
                  "  return later;"
                  "} };"
                  "var outerFn = function () { " + kPadding + " return obj.wrap()(); };"
                  "r = outerFn();"),
              "base568");
}

// Early errors are still the script's: it fails to load, as before
TEST_F(LazyCompile, EarlyErrorsAreReportedWhenTheScriptLoads) {
    EXPECT_EQ(vm_.compile("function f() { let a = 1; let a = 2; }", "lazy_compile_test"), nullptr);
    // Assigning to a const is not one: it throws when it runs (ECMA-262 9.1.1.1.5)
    EXPECT_EQ(run("function g() { const c = 1; c = 2; } try { g(); r = 'no error'; } catch (e) { r = e.name; }"),
              "TypeError");
}

// A body compiled on the first call of a closure the collector made old
// holds new constants: a minor collection keeps them
TEST_F(LazyCompile, AnOldClosuresNewBodyOutlivesAMinorCollection) {
    run("function words() { " + kPadding + " return ['lazily', 'compiled', 'constants'].join(' '); }");
    ASSERT_NE(global("words"), nullptr);
    EXPECT_NE(global("words")->lazySource(), nullptr);
    Function* words = global("words");
    ASSERT_NE(words, nullptr);
    CellHeap& heap = CellHeap::current();
    heap.collect(CellHeap::Kind::Major);   // the function is old now
    EXPECT_EQ(run("r = words();"), "lazily compiled constants");
    ASSERT_NE(words->bytecodeChunk(), nullptr);
    heap.collect(CellHeap::Kind::Minor);
    size_t strings = 0;
    for (const Value& constant : words->bytecodeChunk()->constants()) {
        if (!constant.isString()) continue;
        ++strings;
        EXPECT_TRUE(heap.contains(cellOf(constant)));
    }
    EXPECT_GE(strings, 3u);
    EXPECT_EQ(run("r = words();"), "lazily compiled constants");
}
