// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

/**
 * @file debugger_tests.cpp
 * @brief Debug::Debugger: breakpoints, `debugger`, stepping, the paused
 *        stack and its variables, with lazily compiled and flushed bodies,
 *        generators and async functions, and collections while paused
 */

#include <gtest/gtest.h>

#include "bytecode/bytecode_generator.hpp"
#include "debugger/debugger.hpp"
#include "frontend/parser.hpp"
#include "frontend/source_code.hpp"
#include "heap/heap.hpp"
#include "runtime/execution/Sandbox.h"
#include "runtime/execution/context.hpp"
#include "runtime/execution/global_object.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"

#include <chrono>
#include <deque>
#include <string>
#include <thread>

using namespace Zepra::Runtime;
using Zepra::Debug::Debugger;
using Zepra::Debug::StepMode;

namespace {

constexpr StepMode kInto = StepMode::StepInto, kOver = StepMode::StepOver, kOut = StepMode::StepOut,
                   kGo = StepMode::Continue;
const char* const kFile = "page.js";
// Past the size from which a function is deferred to its first call
const std::string kPad = " /* " + std::string(200, '.') + " */ ";

class DebuggerTest : public ::testing::Test {
protected:
    DebuggerTest() : context_(&vm_), debugger_(vm_) {
        auto* global = new GlobalObject(&context_);
        global->initialize();
        global->installInto(vm_);
        vm_.setGlobal("log", Value::object(new Function("log", [this](const FunctionCallInfo& info) {
            log_ += (log_.empty() ? "" : " ") + info.argument(0).toString();
            return Value::undefined();
        }, 1)));
        debugger_.setPauseHandler([this](Debugger::Reason reason) {
            const auto frames = debugger_.frames();
            if (stops_.size() >= 200) return debugger_.terminate();
            stops_.push_back(frames.front().function + ":" + std::to_string(frames.front().line));
            reasons_.push_back(reason);
            if (onPause_) onPause_();
            if (steps_.empty()) return;
            debugger_.resume(steps_.front());
            steps_.pop_front();
        });
    }

    ExecutionResult run(const std::string& source, const char* name = kFile) {
        auto code = Zepra::Frontend::SourceCode::fromString(source, name);
        Zepra::Frontend::Parser parser(code.get());
        auto program = parser.parseProgram();
        EXPECT_FALSE(parser.hasErrors()) << source;
        Zepra::Bytecode::BytecodeGenerator generator;
        generator.setSource(name);
        auto chunk = generator.compile(program.get());
        EXPECT_FALSE(generator.hasErrors()) << source;
        if (!chunk) return {};
        ExecutionResult result = vm_.execute(chunk.get());
        vm_.retainChunk(std::move(chunk));
        return result;
    }

    std::string stops() const {
        std::string all;
        for (const auto& stop : stops_) all += (all.empty() ? "" : " ") + stop;
        return all;
    }

    // "a=1 b=2" for a scope of a paused frame
    std::string scope(Debugger::Scope::Kind kind, size_t frame = 0) const {
        std::string all;
        for (const auto& scope : debugger_.scopes(frame)) {
            if (scope.kind != kind) continue;
            for (const auto& v : scope.variables) {
                all += (all.empty() ? "" : " ") + v.name + "=" + (v.initialized ? v.value.toString() : "?");
            }
        }
        return all;
    }

    VM vm_{nullptr};
    Context context_;
    Debugger debugger_;
    std::string log_;
    std::vector<std::string> stops_;
    std::vector<Debugger::Reason> reasons_;
    std::deque<StepMode> steps_;
    std::function<void()> onPause_;
};

using Kind = Debugger::Scope::Kind;

} // namespace

TEST_F(DebuggerTest, TheDebuggerStatementPauses) {
    std::string logged;
    onPause_ = [&] { logged = log_; };
    run("log(1);\nfunction f() {\n  debugger;\n  log(2);\n}\nf();");
    EXPECT_EQ(stops(), "f:3");
    EXPECT_EQ(reasons_.front(), Debugger::Reason::DebuggerStatement);
    EXPECT_EQ(logged, "1");
    EXPECT_EQ(log_, "1 2");
}

TEST_F(DebuggerTest, WithoutAHandlerNothingPauses) {
    debugger_.setPauseHandler(nullptr);
    debugger_.setBreakpoint(kFile, 1);
    run("log(1);\ndebugger;\nlog(2);");
    EXPECT_EQ(log_, "1 2");
    EXPECT_TRUE(debugger_.frames().empty());
}

TEST_F(DebuggerTest, ABreakpointStopsBeforeItsLineRuns) {
    debugger_.setBreakpoint(kFile, 2);
    std::string logged;
    onPause_ = [&] { logged = log_; };
    run("log(1);\nlog(2);\nlog(3);");
    EXPECT_EQ(stops(), ":2");
    EXPECT_EQ(reasons_.front(), Debugger::Reason::Breakpoint);
    EXPECT_EQ(logged, "1");
    run("log(4);\nlog(5);", "other.js");
    EXPECT_EQ(stops(), ":2");
    debugger_.removeBreakpoint(kFile, 2);
    run("log(1);\nlog(2);");
    EXPECT_EQ(stops(), ":2");
}

TEST_F(DebuggerTest, LinesCountFromTheScriptsFirstLine) {
    EXPECT_EQ(Debugger::breakableLines("log(1);\n\nlog(2);", 10), (std::vector<uint32_t>{10, 12}));
}

TEST_F(DebuggerTest, BreakableLines) {
    const std::string source =
        "var unset;\n"                      // 1: makes no code
        "// a comment\n"                    // 2
        "function f(a) {\n" + kPad +        // 3
        "  return a +\n"                    // 4
        "    1;\n"                          // 5
        "}\n"                               // 6
        "try {\n"                           // 7
        "  f(1);\n"                         // 8
        "} finally {\n"                     // 9
        "  f(2);\n"                         // 10
        "}\n"                               // 11
        "for (let i = 0; i < 2; i++) {\n"   // 12
        "  f(i);\n"                         // 13
        "}\n";                              // 14
    EXPECT_EQ(Debugger::breakableLines(source), (std::vector<uint32_t>{4, 8, 10, 12, 13}));
    EXPECT_TRUE(Debugger::breakableLines("not ( a script").empty());
    EXPECT_EQ(Debugger::breakableLines("import a from 'a';\nexport default a + 1;\nexport const b = 2;", 1, true),
              (std::vector<uint32_t>{2, 3}));
}

TEST_F(DebuggerTest, LoopsStopOncePerTurnOnTheirBody) {
    debugger_.setBreakpoint(kFile, 1);
    debugger_.setBreakpoint(kFile, 2);
    run("for (let i = 0; i < 3; i++) {\n  log(i);\n}");
    EXPECT_EQ(stops(), ":1 :2 :2 :2");
}

TEST_F(DebuggerTest, AWhileLoopStopsAtItsTest) {
    debugger_.setBreakpoint(kFile, 2);
    run("function f() { var n = 0;\nwhile (n < 2) {\n  n++;\n} }\nf();");
    EXPECT_EQ(stops(), "f:2 f:2 f:2");
}

TEST_F(DebuggerTest, AFinallyBlockStopsOnEveryWayThroughIt) {
    debugger_.setBreakpoint(kFile, 6);
    run("function f(how) {\n  try {\n    if (how == 1) return 1;\n    if (how == 2) throw 2;\n  } finally {\n"
        "    log(how);\n  }\n}\nf(0); f(1); try { f(2); } catch {}");
    EXPECT_EQ(stops(), "f:6 f:6 f:6");
    EXPECT_EQ(log_, "0 1 2");
}

TEST_F(DebuggerTest, StepOverInto_Out) {
    const std::string source = "function g(x) {\n  var y = x * 2;\n  return y;\n}\n"   // 1-4
                               "debugger;\nvar a = g(1);\nvar b = g(2);\nlog(a + b);";
    steps_ = {kOver, kOver, kOver, kGo};
    run(source);
    EXPECT_EQ(stops(), ":5 :6 :7 :8");
    stops_.clear();
    steps_ = {kOver, kInto, kOver, kOver, kOver, kGo};   // out through the return, then on
    run(source);
    EXPECT_EQ(stops(), ":5 :6 g:2 g:3 :6 :7");
    stops_.clear();
    steps_ = {kOver, kInto, kOut, kInto, kInto, kGo};
    run(source);
    EXPECT_EQ(stops(), ":5 :6 g:2 :6 :7 g:2");
    EXPECT_EQ(log_, "6 6 6");
}

TEST_F(DebuggerTest, SteppingOntoADebuggerStatementPausesOnce) {
    steps_ = {kOver, kOver, kOver, kGo};
    run("debugger;\ndebugger;\nlog(1);\nlog(2);");
    EXPECT_EQ(stops(), ":1 :2 :3 :4");
    stops_.clear();
    run("for (var i = 0; i < 2; i++)\n  debugger;");
    EXPECT_EQ(stops(), ":2 :2");
}

TEST_F(DebuggerTest, StepsThroughCallbacksOfBuiltins) {
    steps_ = {kInto, kInto, kOver, kOut, kGo};
    run("debugger;\n[1, 2].forEach(function (x) {\n  log(x);\n});\nlog('end');");
    EXPECT_EQ(stops(), ":1 :2 <anonymous>:3 <anonymous>:3 :2");
    stops_.clear();
    // Over a line does not stop for that line's breakpoint in its own arrow
    debugger_.setBreakpoint(kFile, 1);
    steps_ = {kOver, kGo};
    run("[1, 2].map(x => x + 1);\nlog(0);");
    EXPECT_EQ(stops(), ":1 :2");
}

TEST_F(DebuggerTest, SteppingFollowsAnExceptionToItsCatch) {
    steps_ = {kOver, kOver, kGo};
    run("function f() {\n  debugger;\n  throw 1;\n}\ntry {\n  f();\n} catch (e) {\n  log(e);\n}");
    EXPECT_EQ(stops(), "f:2 f:3 :8");
    stops_.clear();
    steps_ = {kOver, kOut};
    EXPECT_EQ(run("function f() {\n  debugger;\n  throw 1;\n}\nf();").status, ExecutionResult::Status::Exception);
    run("log(5);");   // the step ended with its script
    EXPECT_EQ(stops(), "f:2 f:3");
}

TEST_F(DebuggerTest, TheStackAndItsVariables) {
    std::string local, outer, closure, script, stack;
    onPause_ = [&] {
        for (const auto& frame : debugger_.frames()) stack += frame.function + "@" + std::to_string(frame.line) + " ";
        local = scope(Kind::Local, 0);
        closure = scope(Kind::Closure, 0);
        outer = scope(Kind::Local, 1);
        script = scope(Kind::Script, 0);
    };
    run("let top = 'T';\n"
        "function outer(p) {\n"
        "  let kept = 'K', unused = 'U';\n"
        "  function inner(a, b) {\n"
        "    let x = a + b;\n"
        "    {\n"
        "      let x = 'shadow', z = 1;\n"
        "      debugger;\n"
        "    }\n"
        "    return kept + x;\n"
        "  }\n"
        "  return inner(p, 2);\n"
        "}\n"
        "outer(1);\n"
        "const late = 1;");
    EXPECT_EQ(stack, "inner@8 outer@12 @14 ");
    EXPECT_EQ(local, "this=undefined a=1 b=2 x=shadow z=1");
    EXPECT_EQ(closure, "kept=K");
    EXPECT_NE(outer.find("p=1"), std::string::npos) << outer;
    EXPECT_NE(outer.find("kept=K unused=U"), std::string::npos) << outer;
    EXPECT_EQ(script, "late=? top=T");
}

TEST_F(DebuggerTest, FramesPastABuiltinAndDeepRecursion) {
    size_t frames = 0;
    std::string deepest;
    onPause_ = [&] {
        frames = debugger_.frames(100000).size();
        deepest = scope(Kind::Local, frames - 3);   // f(0), below the arrow's own caller
    };
    run("function f(n) {\n  if (n == 1800) debugger;\n  else f(n + 1);\n}\n[0].forEach(n => f(n));");
    EXPECT_EQ(frames, 1803u);
    EXPECT_NE(deepest.find("n=0"), std::string::npos) << deepest;
}

TEST_F(DebuggerTest, LazyFunctionsAndFlushedBodies) {
    using namespace Zepra::Bytecode;
    if (!lazyCompilationEnabled() || CellHeap::verifyMode()) GTEST_SKIP();
    const bool was = bytecodeFlushEnabled();
    const unsigned age = bytecodeFlushAge();
    setBytecodeFlushing(true, 2);
    debugger_.setBreakpoint(kFile, 4);
    std::string closure;
    onPause_ = [&] { closure = scope(Kind::Closure); };
    run("function make() {\n  let hidden = 7;\n  return function lazy(a) {" + kPad + "\n"
        "    return a + hidden;\n  };\n}\nvar lazy = make();");
    EXPECT_EQ(stops(), "");
    run("log(lazy(1));", "a.js");
    EXPECT_EQ(stops(), "lazy:4");
    EXPECT_EQ(closure, "hidden=7");
    auto* fn = static_cast<Function*>(vm_.getGlobal("lazy").asObject());
    for (int i = 0; i < 3; i++) CellHeap::current().collect(CellHeap::Kind::Major);
    EXPECT_EQ(fn->bytecodeChunk(), nullptr);
    // Its new chunk stops there too, and a body paused in is not flushed
    onPause_ = [&] {
        for (int i = 0; i < 4; i++) CellHeap::current().collect(CellHeap::Kind::Major);
        EXPECT_NE(fn->bytecodeChunk(), nullptr);
    };
    run("log(lazy(2));", "a.js");
    EXPECT_EQ(stops(), "lazy:4 lazy:4");
    EXPECT_EQ(log_, "8 9");
    setBytecodeFlushing(was, age);
}

TEST_F(DebuggerTest, Generators) {
    steps_ = {kOver, kOver, kOver, kGo};
    std::string local;
    onPause_ = [&] { if (stops_.size() == 2) local = scope(Kind::Local); };
    run("function* g(n) {\n  debugger;\n  let v = yield n;\n  log(v);\n}\nvar it = g(5);\nit.next();\nit.next('v');");
    EXPECT_EQ(stops(), "g:2 g:3 :7 :8");   // the yield returns to next()'s caller
    EXPECT_NE(local.find("n=5"), std::string::npos) << local;
    EXPECT_EQ(log_, "v");
}

TEST_F(DebuggerTest, SteppingOverAnAwait) {
    steps_ = {kOver, kOver, kOver, kOver, kGo};
    std::string local;
    onPause_ = [&] {
        CellHeap::current().taskBoundary();
        if (stops_.size() == 3) local = scope(Kind::Local);
    };
    run("async function f(p) {\n  debugger;\n  let v = await p;\n  log(v);\n  log('done');\n}\n"
        "async function other() {\n  await 0;\n  log('other');\n}\n"
        "other(); f(Promise.resolve(3));\nlog('sync');");
    EXPECT_EQ(stops(), "f:2 f:3 f:4 f:5");
    EXPECT_NE(local.find("v=3"), std::string::npos) << local;
    EXPECT_EQ(log_, "sync other 3 done");
}

TEST_F(DebuggerTest, SteppingThroughForAwait) {
    steps_ = {kOver, kOver, kOver, kOver, kOver, kOver, kGo};
    std::string local;
    onPause_ = [&] {
        CellHeap::current().taskBoundary();
        if (stops_.size() == 4) local = scope(Kind::Local);
    };
    run("async function f(list) {\n  debugger;\n  for await (const x of list)\n    log(x);\n  log('done');\n}\n"
        "f([Promise.resolve(1), 2]);");
    EXPECT_EQ(stops(), "f:2 f:3 f:3 f:4 f:3 f:4 f:3");   // the statement, then the loop's head each round
    EXPECT_NE(local.find("x=1"), std::string::npos) << local;
    EXPECT_EQ(log_, "1 2 done");
}

TEST_F(DebuggerTest, AsyncGenerators) {
    steps_ = {kOver, kOver, kOver, kOver, kGo};
    std::string local;
    onPause_ = [&] {
        CellHeap::current().taskBoundary();
        if (stops_.size() == 3) local = scope(Kind::Local);
    };
    run("async function* g(n) {\n  debugger;\n  const a = await n;\n  yield a;\n  log('end');\n}\n"
        "async function f() {\n  for await (const x of g(5)) log(x);\n}\nf();");
    EXPECT_EQ(stops(), "g:2 g:3 g:4 g:5 f:8");   // over its yield: on with the next request; at its end: the loop
    EXPECT_NE(local.find("a=5"), std::string::npos) << local;
    EXPECT_EQ(log_, "5 end");
}

TEST_F(DebuggerTest, ABreakpointAfterAnAwait) {
    debugger_.setBreakpoint(kFile, 4);
    run("async function f() {\n  let a = 1;\n  await null;\n  log(a);\n}\nf();");
    EXPECT_EQ(stops(), "f:4");
    EXPECT_EQ(log_, "1");
}

// While paused where a builtin may hold values, the event loop's boundaries
// collect nothing; at a safepoint they may. Either way the script goes on
TEST_F(DebuggerTest, CollectionsWhilePaused) {
    std::vector<bool> held;
    onPause_ = [&] {
        held.push_back(CellHeap::current().held());
        CellHeap::current().taskBoundary();
        if (!held.back()) CellHeap::current().collect(CellHeap::Kind::Major);
    };
    run("function make() {\n  let o = { text: 'a' + 1 };\n  debugger;\n  return o.text;\n}\n"
        "log(make());\nlog(['b'].map(x => { let o = { x }; debugger; return o.x + 2; })[0]);");
    ASSERT_EQ(held.size(), 2u);
    EXPECT_EQ(held[0], !CellHeap::current().safepointsEnabled());
    EXPECT_TRUE(held[1]);
    EXPECT_FALSE(CellHeap::current().held());
    EXPECT_EQ(log_, "a1 b2");
}

TEST_F(DebuggerTest, TerminateEndsTheScript) {
    onPause_ = [&] { debugger_.terminate(); };
    ExecutionResult result = run("try {\n  [1].forEach(() => { debugger; });\n} catch (e) { log('caught'); }\n"
                                 "finally { log('finally'); }\nlog('after');");
    EXPECT_EQ(result.status, ExecutionResult::Status::Error);
    EXPECT_EQ(log_, "");
    EXPECT_EQ(stops_.size(), 1u);
    // The next script is not affected
    onPause_ = nullptr;
    run("debugger;\nlog('next');");
    EXPECT_EQ(stops_.size(), 2u);
    EXPECT_EQ(log_, "next");
}

TEST_F(DebuggerTest, AScriptRunWhilePausedLeavesTheStackAlone) {
    ExecutionResult nested;
    onPause_ = [&] {
        Debugger::Mute mute(&debugger_);
        nested = run("debugger; var fromConsole = a + 1; fromConsole", "<console>");
        run("throw new Error('x')", "<console>");
    };
    run("var a = 1;\nfunction f(n) {\n  let t = n;\n  debugger;\n  return t + fromConsole;\n}\nlog(f(10));");
    EXPECT_EQ(nested.value.toString(), "2");
    EXPECT_EQ(stops(), "f:4");
    EXPECT_EQ(log_, "12");
}

TEST_F(DebuggerTest, PausedTimeIsNotTheScripts) {
    ExecutionLimits limits;
    limits.maxExecutionTime = std::chrono::milliseconds(150);
    ResourceMonitor monitor(limits);
    vm_.setSandbox(&monitor);
    onPause_ = [] { std::this_thread::sleep_for(std::chrono::milliseconds(250)); };
    // Long enough to reach a limit check, short enough for slow sanitizer builds
    run("debugger;\nvar n = 0; for (var i = 0; i < 2000; i++) n += i;\nlog('ok');");
    vm_.setSandbox(nullptr);
    EXPECT_EQ(log_, "ok");
}

TEST_F(DebuggerTest, ALocalBeforeItsDeclarationIsNotInitialized) {
    std::vector<std::string> locals, closures;
    onPause_ = [&] {
        locals.push_back(scope(Kind::Local));
        closures.push_back(scope(Kind::Closure));
    };
    run("function f(a) {\n"
        "  const g = () => { debugger; return later; };\n"
        "  debugger;\n"
        "  try { g(); } catch (e) { log(e.message); }\n"
        "  let later = 5, u;\n"
        "  class K {}\n"
        "  debugger;\n"
        "  return g();\n"
        "}\nf(1);");
    ASSERT_EQ(locals.size(), 4u);
    EXPECT_NE(locals[0].find("later=? u=? K=?"), std::string::npos) << locals[0];
    EXPECT_EQ(closures[1], "later=?");
    EXPECT_NE(locals[2].find("later=5 u=undefined K=[object Function]"), std::string::npos) << locals[2];
    EXPECT_EQ(closures[3], "later=5");
    EXPECT_EQ(log_, "Cannot access 'later' before initialization");
}
