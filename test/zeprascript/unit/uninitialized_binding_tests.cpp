// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

/**
 * @file uninitialized_binding_tests.cpp
 * @brief A let, const or class in a function or block throws a
 *        ReferenceError until its declaration has run (ECMA-262 9.1.1.1.6),
 *        and code that provably runs after it is compiled without a check
 */

#include <gtest/gtest.h>

#include "bytecode/bytecode_generator.hpp"
#include "frontend/parser.hpp"
#include "frontend/source_code.hpp"
#include "runtime/execution/context.hpp"
#include "runtime/execution/global_object.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"

#include <string>

using namespace Zepra::Runtime;
using Zepra::Bytecode::BytecodeChunk;
using Zepra::Bytecode::Opcode;

namespace {

const std::string kEarly = "ReferenceError: Cannot access 'x' before initialization";
// Past the size from which a function is deferred to its first call
const std::string kPad = " /* " + std::string(200, '.') + " */ ";

class UninitializedBinding : public ::testing::Test {
protected:
    UninitializedBinding() : context_(&vm_) {
        auto* global = new GlobalObject(&context_);
        global->initialize();
        global->installInto(vm_);
    }

    const BytecodeChunk* compile(const std::string& source) {
        void* chunk = vm_.compile(source, "uninitialized_binding_test");
        EXPECT_NE(chunk, nullptr) << source;
        return static_cast<const BytecodeChunk*>(chunk);
    }

    // What a function with this body returns, or the error it throws. Run
    // small (compiled with the script) and padded (compiled on its call)
    std::string body(const std::string& code) {
        const std::string small = call(code), padded = call(kPad + code);
        EXPECT_EQ(small, padded) << code;
        return small;
    }

    std::string call(const std::string& code) {
        const BytecodeChunk* chunk = compile("var r; try { r = String((function () { return function f() {" + code +
                                             "\n} })()()); } catch (e) { r = String(e); }");
        if (!chunk) return "<syntax error>";
        ExecutionResult result = vm_.execute(chunk);
        EXPECT_EQ(result.status, ExecutionResult::Status::Success) << result.error << "\n" << code;
        return vm_.getGlobal("r").toString();
    }

    // Checked reads and writes in the code of `source` and its functions
    static size_t checks(const BytecodeChunk& chunk) {
        size_t count = 0;
        const auto& code = chunk.code();
        for (size_t at = 0; at < code.size();) {
            const auto op = static_cast<Opcode>(code[at]);
            if (op == Opcode::OP_GET_LOCAL_CHECKED || op == Opcode::OP_SET_LOCAL_CHECKED ||
                op == Opcode::OP_GET_UPVALUE_CHECKED || op == Opcode::OP_SET_UPVALUE_CHECKED) count++;
            size_t length = 1 + static_cast<size_t>(opcodeOperandCount(op));
            if (op == Opcode::OP_CLOSURE) length += 3 * (static_cast<size_t>(code[at + 3]) << 8 | code[at + 4]);
            at += length;
        }
        for (const Value& constant : chunk.constants()) {
            auto* fn = constant.isObject() ? dynamic_cast<Function*>(constant.asObject()) : nullptr;
            if (fn && fn->bytecodeChunk()) count += checks(*fn->bytecodeChunk());
        }
        return count;
    }
    size_t checksIn(const std::string& source) {
        const BytecodeChunk* chunk = compile(source);
        return chunk ? checks(*chunk) : SIZE_MAX;
    }

    VM vm_{nullptr};
    Context context_;
};

} // namespace

TEST_F(UninitializedBinding, ReadsAndWritesBeforeTheDeclarationThrow) {
    EXPECT_EQ(body("try { return x } catch (e) { return e.name } const x = 1;"), "ReferenceError");
    EXPECT_EQ(body("return x; let x;"), kEarly);
    EXPECT_EQ(body("return new x; class x {}"), kEarly);
    EXPECT_EQ(body("return typeof x; let x;"), kEarly);
    EXPECT_EQ(body("x = 1; let x;"), kEarly);
    EXPECT_EQ(body("x = 1; const x = 2;"), kEarly);
    EXPECT_EQ(body("x += 1; let x = 1;"), kEarly);
    EXPECT_EQ(body("x++; let x = 1;"), kEarly);
    EXPECT_EQ(body("x ??= 1; let x = 1;"), kEarly);
    EXPECT_EQ(body("[x] = [1]; let x;"), kEarly);
    EXPECT_EQ(body("for (x of [1]); let x;"), kEarly);
    EXPECT_EQ(body("{ x; let x; }"), kEarly);
}

TEST_F(UninitializedBinding, ItsOwnInitializerCannotReadIt) {
    EXPECT_EQ(body("let x = x;"), kEarly);
    EXPECT_EQ(body("var y = 1; { let x = 1; { const x = x + y; } }"), kEarly);
    EXPECT_EQ(body("let { a = x, x } = {};"), kEarly);
    EXPECT_EQ(body("let { a, b = a, c = b } = { a: 3 }; return c;"), "3");
    EXPECT_EQ(body("class x extends x {}"), kEarly);
    EXPECT_EQ(body("return class x extends x {};"), kEarly);
    EXPECT_EQ(body("class x { [x.name]() {} }"), kEarly);
    EXPECT_EQ(body("class x extends (() => x)() {}"), kEarly);
}

TEST_F(UninitializedBinding, AfterTheDeclarationItIsAnOrdinaryVariable) {
    EXPECT_EQ(body("let x; return x;"), "undefined");
    EXPECT_EQ(body("let x = NaN; return x;"), "NaN");
    EXPECT_EQ(body("class x { static me = x; who() { return x === x.me } } return new x().who();"), "true");
    EXPECT_EQ(body("return new (class x { static me = x; who() { return x === x.me } })().who();"), "true");
    // Hoisted functions of a block are ready from its start
    EXPECT_EQ(body("{ const v = g(); function g() { return h() } function h() { return 4 } return v }"), "4");
}

TEST_F(UninitializedBinding, ClosuresCheckWhenTheyRun) {
    EXPECT_EQ(body("function g() { return x } g(); let x = 1;"), kEarly);
    EXPECT_EQ(body("function g() { return x } let x = 1; return g();"), "1");
    EXPECT_EQ(body("const g = () => () => x; g()(); let x = 1;"), kEarly);
    EXPECT_EQ(body("const g = () => () => x; let x = 1; return g()();"), "1");
    EXPECT_EQ(body("function g() { x = 2 } g(); let x = 1;"), kEarly);
    EXPECT_EQ(body("function g() { x = 2 } let x = 1; g(); return x;"), "2");
    EXPECT_EQ(body("function g() { return x++ } let x = 1; g(); g(); return x;"), "3");
    EXPECT_EQ(body("function g() {" + kPad + "return () => {" + kPad + "return x } } g()(); let x = 1;"), kEarly);
    EXPECT_EQ(body("function g() {" + kPad + "return () => {" + kPad + "return x } } let x = 1; return g()();"), "1");
    // The variable's block was left without running its declaration
    EXPECT_EQ(body("var g; for (;;) { g = () => x; break; let x = 1; } return g();"), kEarly);
}

TEST_F(UninitializedBinding, EachTurnOfALoopStartsOver) {
    EXPECT_EQ(body("var s = ''; for (var i = 0; i < 3; i++) { try { x } catch (e) { s += e.name[0] } let x = i; s += x }"
                   " return s;"), "R0R1R2");
    EXPECT_EQ(body("var g = [], s = ''; for (let i = 0; i < 2; i++) { g.push(() => x); if (i) try { g[1]() } catch (e) "
                   "{ s += e.name[0] + g[0]() } let x = 'v' + i; } return s + g[1]();"), "Rv0v1");
}

TEST_F(UninitializedBinding, LoopHeads) {
    EXPECT_EQ(body("for (let x = x; ;) return x;"), kEarly);
    EXPECT_EQ(body("let x = [1]; for (let x of x) return x;"), kEarly);
    EXPECT_EQ(body("let x = {a: 1}; for (const x in x) return x;"), kEarly);
    EXPECT_EQ(body("let x = [1], g; for (let x of (g = () => x, [5])); return g();"), kEarly);
    EXPECT_EQ(body("for (let [a = x, x] of [[]]) return a;"), kEarly);
    EXPECT_EQ(body("for (let f = () => i, i = 3; ;) return f();"), "3");
    EXPECT_EQ(body("let s = 0; for (const x of [1, 2].map(v => v * 2)) s += x; return s;"), "6");
    EXPECT_EQ(body("let g = []; for (let f = () => i, i = 0; i < 2; i++) g.push(() => i); return g[0]() + '' + g[1]();"), "01");
}

TEST_F(UninitializedBinding, Patterns) {
    EXPECT_EQ(body("return (function ({ a = x, x }) { return a })({});"), kEarly);
    EXPECT_EQ(body("return (function ({ a = () => x, x }) { return a() })({ x: 7 });"), "7");
    EXPECT_EQ(body("return (({ f = () => 1, g = v => v }) => f() + g(2))({});"), "3");
    EXPECT_EQ(body("try { throw {} } catch ({ a = x, x }) { return a }"), kEarly);
}

TEST_F(UninitializedBinding, SwitchClausesShareOneScope) {
    const std::string clauses = "switch (n) { case 0: let x = 1; case 1: return x; case 2: return (() => x)(); }";
    EXPECT_EQ(body("const n = 0; " + clauses), "1");
    EXPECT_EQ(body("const n = 1; " + clauses), kEarly);
    EXPECT_EQ(body("const n = 2; " + clauses), kEarly);
    // The discriminant is outside it
    EXPECT_EQ(body("let x = 1; switch (x) { case 1: { let y = 5; return y } default: let x; }"), "5");
    EXPECT_EQ(body("let x = 1, r = 0; for (const v of [1, 2]) switch (x) { case 1: r += v; break; case 2: let x; } return r;"), "3");
}

TEST_F(UninitializedBinding, FinallyGeneratorsAndAsync) {
    EXPECT_EQ(body("try { return 1 } finally { x } let x;"), kEarly);
    EXPECT_EQ(body("function* g() { yield 1; try { x } catch (e) { yield e.name } let x = 2; yield x }"
                   " return [...g()].join();"), "1,ReferenceError,2");
    EXPECT_EQ(body("var s; (async () => { x; let x })().catch(e => { s = e.name }); return s;"), "undefined");
}

TEST_F(UninitializedBinding, OnlyWhatMayRunEarlyIsChecked) {
    // Straight code, loops, and closures made after the declaration
    EXPECT_EQ(checksIn("function f(a) { let s = 0; const n = a.length; for (let i = 0; i < n; i++) { const v = a[i]; s += v }"
                       " class K { m() { return K } } const g = () => s + n; return g() + new K().m() }"), 0u);
    EXPECT_EQ(checksIn("function f(o) { for (const k in o) { let v = o[k]; use(() => k + v) } }"), 0u);
    EXPECT_EQ(checksIn("function f(k) { switch (k) { case 0: let v = 1; return v } }"), 0u);
    // A hoisted function may be called first: its read is checked, and the
    // write of x++ is not checked again
    EXPECT_EQ(checksIn("function f() { let x = 0; function g() { return x++ } return g }"), 1u);
    EXPECT_EQ(checksIn("function f() { function g() { x = 1 } let x = 0; x = 2 }"), 1u);
}

TEST_F(UninitializedBinding, ModuleExportsReadEarly) {
    auto code = Zepra::Frontend::SourceCode::fromString(
        "attempt('late'); attempt('default'); export let late = 1; export default 2; attempt('late'); attempt('default');");
    Zepra::Frontend::Parser parser(code.get(), Zepra::Frontend::Parser::Goal::Module);
    auto program = parser.parseProgram();
    ASSERT_FALSE(parser.hasErrors());
    Zepra::Bytecode::BytecodeGenerator generator;
    auto chunk = generator.compileModule(program.get());
    ASSERT_NE(chunk, nullptr);
    ExecutionResult module = vm_.execute(chunk.get());
    vm_.setGlobal("module", module.value);
    ExecutionResult result = vm_.execute(compile(
        "var seen = [], getters = {}; function attempt(name) { try { seen.push(getters[name]()) } catch (e) { seen.push(e.message) } }"
        "module(null, (name, getter) => { getters[name] = getter }, {}); var r = seen.join('|');"));
    EXPECT_EQ(result.status, ExecutionResult::Status::Success) << result.error;
    EXPECT_EQ(vm_.getGlobal("r").toString(),
              "Cannot access 'late' before initialization|Cannot access 'default' before initialization|1|2");
}
