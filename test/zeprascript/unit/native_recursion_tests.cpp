// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

/**
 * @file native_recursion_tests.cpp
 * @brief Scripts and data that made native code recurse until the C++ stack
 *        overflowed, which ends the whole browser: each must be an error the
 *        page can catch. Also generators resumed while they run, and
 *        Generator.prototype.throw reaching the body's own try/catch
 */

#include <gtest/gtest.h>

#include "runtime/execution/context.hpp"
#include "runtime/execution/global_object.hpp"
#include "runtime/execution/vm.hpp"

#include <string>

using namespace Zepra::Runtime;

namespace {

#if defined(__SANITIZE_ADDRESS__)
constexpr bool kSanitized = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
constexpr bool kSanitized = true;
#else
constexpr bool kSanitized = false;
#endif
#else
constexpr bool kSanitized = false;
#endif

class NativeRecursion : public ::testing::Test {
protected:
    NativeRecursion() : context_(&vm_) {
        global_ = new GlobalObject(&context_);
        global_->initialize();
        global_->installInto(vm_);
    }

    // The value of `r` after running `source`, as a string
    std::string run(const std::string& source) {
        void* chunk = vm_.compile("var r;\n" + source, "native_recursion_test");
        EXPECT_NE(chunk, nullptr) << source;
        if (!chunk) return "<syntax error>";
        ExecutionResult result = vm_.execute(static_cast<const Zepra::Bytecode::BytecodeChunk*>(chunk));
        EXPECT_EQ(result.status, ExecutionResult::Status::Success) << result.error << "\n" << source;
        return vm_.getGlobal("r").toString();
    }

    // The name of what `source` throws, "none" when it throws nothing
    std::string thrown(const std::string& source) {
        return run("try { " + source + "; r = 'none'; } catch (e) { r = e.name; }");
    }

    VM vm_{nullptr};
    Context context_;
    GlobalObject* global_ = nullptr;
};

} // namespace

TEST_F(NativeRecursion, DeepDataIsARangeError) {
    EXPECT_EQ(thrown("JSON.parse('['.repeat(300000))"), "RangeError");
    EXPECT_EQ(thrown("JSON.parse('{\"a\":'.repeat(300000))"), "RangeError");
    EXPECT_EQ(thrown("var a = []; for (var i = 0; i < 300000; i++) a = [a]; String(a)"), "RangeError");
    EXPECT_EQ(thrown("var a = []; a[0] = a; a.flat(Infinity)"), "RangeError");
}

TEST_F(NativeRecursion, OrdinaryDepthsStillWork) {
    EXPECT_EQ(run("r = JSON.parse('['.repeat(2000) + ']'.repeat(2000)).length"), "1");
    EXPECT_EQ(run("var a = [7]; for (var i = 0; i < 500; i++) a = [a]; r = a.flat(Infinity)[0] + String(a)"), "77");
    // The sanitizers' stack frames are several times larger, so the stack
    // guard (rightly) stops a chain there that a normal build compiles
    const std::string n = kSanitized ? "1000" : "5000";
    EXPECT_EQ(run("r = eval('1' + '+1'.repeat(" + n + ")) - " + n), "1");
    EXPECT_EQ(run("var o = {}; o.o = o; o.v = 3; r = eval('o' + '.o'.repeat(" + n + ") + '.v')"), "3");
}

TEST_F(NativeRecursion, LongChainsAreASyntaxError) {
    for (const char* link : {"+1", "&&1", ",1", "*1", ".a", "()", "[0]", "|1", "<1"}) {
        EXPECT_EQ(thrown(std::string("eval('a' + '") + link + "'.repeat(300000))"), "SyntaxError") << link;
    }
    // Parentheses around the start of a chain do not start the count again
    EXPECT_EQ(thrown("var s = '1'; for (var i = 0; i < 100; i++) s = '(' + s + '+1'.repeat(5000) + ')'; eval(s)"),
              "SyntaxError");
}

TEST_F(NativeRecursion, NestedRegexGroupsMatchNothing) {
    // A pattern the engine cannot compile matches nothing (it should be a
    // SyntaxError, as for every invalid pattern; not done yet)
    EXPECT_EQ(run("r = new RegExp('('.repeat(300000) + ')'.repeat(300000)).test('')"), "false");
    EXPECT_EQ(run("r = new RegExp('('.repeat(50) + 'a' + ')'.repeat(50)).test('a')"), "true");
}

TEST_F(NativeRecursion, TypedArrayGettersOnTheirPrototypeThrow) {
    for (const char* name : {"length", "byteLength", "byteOffset", "buffer"}) {
        EXPECT_EQ(thrown(std::string("Int8Array.prototype.") + name), "TypeError") << name;
    }
    EXPECT_EQ(thrown("new Int8Array({ length: Math.pow(2, 53) })"), "RangeError");
    EXPECT_EQ(run("r = new Int8Array({ length: 2, 0: 5, 1: 6 }).join()"), "5,6");
}

TEST_F(NativeRecursion, ARunningGeneratorCannotBeResumed) {
    for (const char* method : {"next", "throw", "return"}) {
        EXPECT_EQ(thrown(std::string("var it; function* g() { it.") + method + "(); } it = g(); it.next()"),
                  "TypeError") << method;
    }
    // The error left the body, so the generator is finished, not stuck
    EXPECT_EQ(run("var it; function* g() { it.next(); } it = g(); try { it.next(); } catch (e) {}"
                  "r = it.next().done"), "true");
    // One that caught it goes on
    EXPECT_EQ(run("var it; function* g() { try { it.next(); } catch (e) { yield e.name; } } it = g();"
                  "r = it.next().value"), "TypeError");
}

TEST_F(NativeRecursion, GeneratorThrowReachesTheBody) {
    EXPECT_EQ(run("function* g() { try { yield 1; } catch (e) { yield 'caught ' + e.message; } return 'end'; }"
                  "var it = g(); it.next(); var a = it.throw(new Error('x')); var b = it.next();"
                  "r = a.value + a.done + b.value + b.done"), "caught xfalseendtrue");
    // Uncaught, the caller gets the same value and the generator is done
    EXPECT_EQ(run("var e1 = { my: 1 }; function* g() { yield 1; } var it = g(); it.next();"
                  "try { it.throw(e1); } catch (e) { r = (e === e1) + '' + it.next().done; }"), "truetrue");
    EXPECT_EQ(run("var e1 = { my: 1 }; function* g() { yield 1; } var it = g();"
                  "try { it.throw(e1); } catch (e) { r = (e === e1) + '' + it.next().done; }"), "truetrue");
    // finally runs on the way out
    EXPECT_EQ(run("r = ''; function* g() { try { yield 1; } finally { r += 'f'; } } var it = g(); it.next();"
                  "try { it.throw(new Error('x')); } catch (e) { r += e.message; }"), "fx");
}
