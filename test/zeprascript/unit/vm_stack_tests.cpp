// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

/**
 * @file vm_stack_tests.cpp
 * @brief The VM's stacks take memory as scripts use it (beta plan step 1.4n):
 *        deep recursion up to the limit and the RangeError past it, values
 *        that live across the stack's growth (closures, generators, async
 *        bodies, try/finally), a collection in the middle of a deep call
 *        chain, and the pages going back once the chain is over
 */

#include <gtest/gtest.h>

#include "heap/cell.hpp"
#include "runtime/execution/context.hpp"
#include "runtime/execution/global_object.hpp"
#include "runtime/execution/reserved_stack.hpp"
#include "runtime/execution/vm.hpp"

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>

#if defined(__linux__)
#include <fcntl.h>
#include <unistd.h>
#endif

using namespace Zepra::Runtime;

namespace {

class VMStack : public ::testing::Test {
protected:
    VMStack() : context_(&vm_) {
        global_ = new GlobalObject(&context_);
        global_->initialize();
        global_->installInto(vm_);
    }

    // The value of `r` after running `source`, as a string
    std::string run(const std::string& source) {
        void* chunk = vm_.compile("var r;\n" + source, "vm_stack_test");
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

// What stays resident between tasks: the initial part and a page of slack
constexpr size_t kIdleBytes = ValueStack::kInitialSoftLimit * sizeof(Value) + 4096;

#if defined(__linux__)
// For a failure on a machine out of reach: the mappings of the value stack's
// size, which of their pages /proc/self/pagemap has, and how the kernel sees them
std::string stackMappings() {
    std::ostringstream out;
    for (const char* path : {"/proc/version", "/sys/kernel/mm/transparent_hugepage/enabled"}) {
        std::string line;
        std::getline(std::ifstream(path) >> std::ws, line);
        out << line << "\n";
    }
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    std::ifstream maps("/proc/self/smaps");
    const int pagemap = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);   // read in whole entries only
    std::string line;
    bool shown = false;
    while (std::getline(maps, line)) {
        unsigned long from = 0, to = 0;
        if (std::sscanf(line.c_str(), "%lx-%lx ", &from, &to) == 2 && line.find(':') > line.find(' ')) {
            shown = to - from >= (4u << 20) && to - from <= (16u << 20) && line.find("rw-p") != std::string::npos &&
                    line.find('/') == std::string::npos;
            if (!shown) continue;
            out << line << "\n  present, from+pages:";
            size_t run = 0;
            for (unsigned long at = from; at <= to; at += page) {
                uint64_t entry = 0;
                if (at < to && pread(pagemap, &entry, sizeof entry, static_cast<off_t>(at / page * sizeof entry)) != sizeof entry) entry = 0;
                if (entry >> 62) { ++run; continue; }   // present or swapped
                if (run) out << " " << (at - from) / page - run << "+" << run;
                run = 0;
            }
            out << "\n";
        } else if (shown && (line.rfind("Rss", 0) == 0 || line.rfind("AnonHuge", 0) == 0 || line.rfind("VmFlags", 0) == 0)) {
            out << "  " << line << "\n";
        }
    }
    if (pagemap >= 0) close(pagemap);
    return out.str();
}
#endif

} // namespace

// --- The stack type itself ---------------------------------------------------

TEST(ValueStackMemory, PagesComeWithUseAndGoBack) {
    ValueStack stack(1 << 19);   // 4 MB of address space
    EXPECT_EQ(stack.capacity(), size_t(1) << 19);
    EXPECT_EQ(stack.softLimit(), ValueStack::kInitialSoftLimit);
#if defined(__linux__)
    EXPECT_EQ(stack.residentBytes(), 0u) << "reserving must not touch the pages";
#endif

    const Value* base = stack.data();
    for (size_t i = 0; i < 200000; ++i) {
        if (stack.size() >= stack.softLimit()) ASSERT_TRUE(stack.ensure(stack.size() + 1));
        stack.push_back(Value::number(static_cast<double>(i)));
    }
    EXPECT_EQ(stack.data(), base) << "growing must not move the values";
    EXPECT_EQ(stack.softLimit(), 262144u);   // 8192 doubled five times
    EXPECT_EQ(stack[0].asNumber(), 0.0);
    EXPECT_EQ(stack[199999].asNumber(), 199999.0);
#if defined(__linux__)
    EXPECT_GE(stack.residentBytes(), 200000 * sizeof(Value));
#endif

    // Still deep: nothing in use may go
    stack.erase(stack.begin() + 100000, stack.end());
    stack.shrink();
    EXPECT_EQ(stack.softLimit(), 131072u);
    EXPECT_EQ(stack[99999].asNumber(), 99999.0);

    stack.erase(stack.begin() + 10, stack.end());
    stack.shrink();
    EXPECT_EQ(stack.softLimit(), ValueStack::kInitialSoftLimit);
    EXPECT_EQ(stack[9].asNumber(), 9.0);
#if defined(__linux__)
    EXPECT_LE(stack.residentBytes(), kIdleBytes);
#endif

    // And it grows again after a release
    stack.resize(50000);
    EXPECT_TRUE(stack[49999].isUndefined());
    EXPECT_EQ(stack[9].asNumber(), 9.0);
    EXPECT_FALSE(stack.ensure(stack.capacity() + 1));
    EXPECT_TRUE(stack.ensure(stack.capacity()));
    EXPECT_THROW(stack.resize(stack.capacity() + 1), std::runtime_error);
    EXPECT_EQ(stack.size(), 50000u);
}

// --- Memory of a VM ------------------------------------------------------------

TEST_F(VMStack, AnIdleVMHoldsNoStackPagesItDidNotUse) {
#if !defined(__linux__)
    GTEST_SKIP() << "resident pages are measured on Linux only";
#endif
    EXPECT_EQ(run("r = 1 + 1"), "2");
    EXPECT_LE(vm_.stackResidentBytes(), kIdleBytes);
}

TEST_F(VMStack, PagesGoBackAfterADeepCallChain) {
#if !defined(__linux__)
    GTEST_SKIP() << "resident pages are measured on Linux only";
#endif
    // About 60,000 frames: far past the initial 64 KB of values
    EXPECT_EQ(run("function f(n) { return n === 0 ? 0 : 1 + f(n - 1); } r = f(60000)"), "60000");
    EXPECT_LE(vm_.stackResidentBytes(), kIdleBytes);
    // The same after the stack ran out
    EXPECT_EQ(run("function g() { return g() + 1; } try { g(); r = 'none'; } catch (e) { r = e.name; }"),
              "RangeError");
    EXPECT_LE(vm_.stackResidentBytes(), kIdleBytes);
    EXPECT_EQ(run("r = f(60000)"), "60000");
}

// --- The limit -------------------------------------------------------------------

TEST_F(VMStack, RecursionWorksUpToTheLimitAndThrowsARangeErrorPastIt) {
    // The depth a one-argument function reaches before the RangeError
    const std::string depth = run(
        "var d = 0; function h(n) { d++; h(n + 1); }"
        "try { h(0); r = 'none'; } catch (e) { r = e instanceof RangeError ? d : String(e); }");
    const long limit = std::stol(depth);
    // Fixed by the operand stack's size (ZEPRA_MAX_CALL_STACK_DEPTH * 256
    // values), as before the stack took its memory on use
    EXPECT_EQ(limit, 174761);   // three slots a frame

    // One frame short of it works, in a new chain; so does a second overflow
    EXPECT_EQ(run("d = 0; function k(n) { d++; if (n > 1) k(n - 1); } k(" + std::to_string(limit - 1) + "); r = d"),
              std::to_string(limit - 1));
    EXPECT_EQ(run("d = 0; try { h(0); r = 'none'; } catch (e) { r = e.name + ':' + d; }"),
              "RangeError:" + depth);
    // The error is an ordinary one: catchable half way up, with a message
    EXPECT_EQ(run("function m(n) { if (n === 5) { try { return m(n + 1); } catch (e) { return e.message; } }"
                  "  return m(n + 1); } r = m(0)"),
              "Stack overflow");
    EXPECT_EQ(run("r = [1, 2, 3].map(function (x) { return x * 2; }).join()"), "2,4,6");
}

// --- Values that live across the growth ------------------------------------------

// Each level's closure holds an open upvalue: a pointer to a stack slot. The
// stack grows several times below it and the slot must still be the variable.
TEST_F(VMStack, ClosuresOverStackSlotsSurviveTheGrowth) {
    EXPECT_EQ(run(
        "var bad = 0;"
        "function level(n) {"
        "  var mine = n;"
        "  var bump = function () { mine += 1; return mine; };"
        "  var below = n > 0 ? level(n - 1) : 0;"
        "  if (bump() !== n + 1) bad++;"      // the closure wrote the slot
        "  if (mine !== n + 1) bad++;"        // and the frame reads it back
        "  mine = -n;"
        "  if (bump() !== 1 - n) bad++;"
        "  return below + 1;"
        "}"
        "r = level(40000) + ':' + bad"), "40001:0");

    // Closures that outlive their frames keep the closed values
    EXPECT_EQ(run(
        "var made = [];"
        "function keep(n) { var v = 'v' + n; if (n % 5000 === 0) made.push(function () { return v; });"
        "  if (n > 0) keep(n - 1); v += '!'; }"
        "keep(40000);"
        "r = made.map(function (f) { return f(); }).join()"),
        "v40000!,v35000!,v30000!,v25000!,v20000!,v15000!,v10000!,v5000!,v0!");
}

TEST_F(VMStack, GeneratorsSuspendedAndResumedAtDifferentDepths) {
    EXPECT_EQ(run(
        "function* counter(tag) {"
        "  var total = 0; var add = function (x) { total += x; return total; };"
        "  try {"
        "    while (true) { var got = yield tag + ':' + total; add(got); add(deep(30000)); }"
        "  } finally { log.push('closed ' + tag + ' at ' + total); }"
        "}"
        "var log = [];"
        "function deep(n) { return n === 0 ? 0 : 1 + deep(n - 1); }"
        // Starts a generator far down, steps it there, and hands it up
        "function startBelow(n, tag) { if (n > 0) return startBelow(n - 1, tag);"
        "  var g = counter(tag); log.push(g.next().value); log.push(g.next(1).value); return g; }"
        "function stepBelow(n, g, x) { if (n > 0) return stepBelow(n - 1, g, x); return g.next(x).value; }"
        "var a = startBelow(35000, 'a');"
        "var b = startBelow(10, 'b');"
        "log.push(a.next(2).value);"               // resumed shallow, where it was suspended deep
        "log.push(stepBelow(45000, b, 5));"         // resumed deep, where it was suspended shallow
        "log.push(stepBelow(20000, a, 7));"
        "a.return(); b.return();"
        "r = log.join(' | ')"),
        "a:0 | a:30001 | b:0 | b:30001 | a:60003 | b:60006 | a:90010 | "
        "closed a at 90010 | closed b at 60006");
}

TEST_F(VMStack, AsyncBodiesRunDeepAfterAnAwait) {
    EXPECT_EQ(run(
        "function deep(n) { return n === 0 ? 0 : 1 + deep(n - 1); }"
        "var out = [];"
        "async function work(tag, n) {"
        "  var before = deep(n); var seen = function () { return tag + before; };"
        "  await null;"
        "  try { out.push(seen() + '/' + deep(n + 1)); await Promise.reject(new Error('x' + tag)); }"
        "  catch (e) { out.push(e.message); }"
        "  finally { out.push('done ' + tag + deep(n)); }"
        "  return tag;"
        "}"
        "function startBelow(n, tag) { if (n > 0) return startBelow(n - 1, tag); return work(tag, 30000); }"
        "startBelow(30000, 'p').then(function (t) { out.push('then ' + t); });"
        "work('q', 50000).then(function (t) { out.push('then ' + t); r = out.join(' | '); });"),
        "p30000/30001 | q50000/50001 | xp | done p30000 | xq | done q50000 | then p | then q");
#if defined(__linux__)
    EXPECT_LE(vm_.stackResidentBytes(), kIdleBytes) << "jobs that went deep give their pages back too\n" << stackMappings();
#endif
}

TEST_F(VMStack, TryFinallyAcrossTheGrowth) {
    // Every level's finally runs when an error crosses 40,000 frames
    EXPECT_EQ(run(
        "var ran = 0;"
        "function f(n) { var mark = n; try { if (n === 0) throw new Error('bottom'); return f(n - 1); }"
        "  finally { if (mark === n) ran++; } }"
        "try { f(40000); r = 'none'; } catch (e) { r = e.message + ':' + ran; }"), "bottom:40001");

    // Caught half way: the frames above the catch go on normally
    EXPECT_EQ(run(
        "var log = [];"
        "function g(n) { var here = 'g' + n;"
        "  if (n === 20000) { try { return g(n - 1); } catch (e) { log.push(here + ' caught ' + e.message); return -1; }"
        "    finally { log.push(here + ' finally'); } }"
        "  if (n === 0) throw new Error('low');"
        "  try { return g(n - 1) + 1; } finally { if (n === 40000 || n === 1) log.push(here); } }"
        "r = g(40000) + ' ' + log.join(', ')"),
        "19999 g1, g20000 caught low, g20000 finally, g40000");

    // The overflow itself passes through finally blocks and is still a RangeError
    EXPECT_EQ(run(
        "var c = 0; function o() { try { return o(); } finally { c++; } }"
        "try { o(); r = 'none'; } catch (e) { r = e.name + ':' + (c > 1000); }"), "RangeError:true");
    EXPECT_EQ(run("r = g(40000)"), "19999");
}

// --- The collector ---------------------------------------------------------------

// A collection at the bottom of a deep chain: every frame's local object is
// reachable only from its stack slot, far past the stack's initial part
TEST_F(VMStack, ACollectionDuringDeepRecursionKeepsEveryFramesValues) {
    CellHeap& heap = CellHeap::current();
    const size_t collectionsBefore = heap.collections();
    EXPECT_EQ(run(
        "var bad = 0;"
        "function churn() { var last; for (var i = 0; i < 600000; i++) last = {i: i, s: 'g' + i, a: [i]}; return last.i; }"
        "function level(n) {"
        "  var own = {n: n, text: 'level' + n, list: [n, n + 1]};"
        "  var read = function () { return own.list[1]; };"
        "  var below = n === 0 ? churn() : level(n - 1);"
        "  if (own.n !== n || own.text !== 'level' + n || read() !== n + 1) bad++;"
        "  if (n % 10000 === 0) churn();"   // and again on the way up
        "  return below;"
        "}"
        "r = level(40000) + ':' + bad"), "599999:0");
    if (!CellHeap::verifyMode() && heap.freeingEnabled() && heap.safepointsEnabled()) {
        EXPECT_GE(heap.collections() - collectionsBefore, 3u) << "the test must collect while the chain is deep";
    }
}
