// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

/**
 * @file real_library_tests.cpp
 * @brief Engine faults found by running production builds of widely used
 *        libraries (core-js, lodash, Vue, immer, uuid, lit-html, dayjs, ...),
 *        each reduced to a few lines of plain JavaScript: calling a class
 *        without `new`, ToString in template literals, assignment to a const,
 *        frozen template objects, escape/unescape, arguments.callee, and the
 *        WebAssembly error constructors
 */

#include <gtest/gtest.h>

#include "runtime/execution/context.hpp"
#include "runtime/execution/global_object.hpp"
#include "runtime/execution/vm.hpp"

#include <string>

using namespace Zepra::Runtime;

namespace {

class RealLibraries : public ::testing::Test {
protected:
    RealLibraries() : context_(&vm_) {
        global_ = new GlobalObject(&context_);
        global_->initialize();
        global_->installInto(vm_);
    }

    // The value of `r` after running `source`, as a string
    std::string run(const std::string& source) {
        void* chunk = vm_.compile("var r;\n" + source, "real_library_test");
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

// A function body long enough to be compiled on its first call, not with the script
const char* const kPadding =
    "var pad0 = 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa';"
    "var pad1 = 'bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb';";

} // namespace

// ECMA-262 10.2.1 step 2: [[Call]] of a class constructor is a TypeError.
// Babel's _classCallCheck exists because of this; native classes rely on it.
TEST_F(RealLibraries, ClassConstructorCalledWithoutNewThrows) {
    EXPECT_EQ(run("class A {} try { A(); r = 'no' } catch (e) { r = e instanceof TypeError }"), "true");
    EXPECT_EQ(run("class B { constructor() { this.x = 1 } } try { B.call({}); r = 'no' } catch (e) { r = e.name }"),
              "TypeError");
    EXPECT_EQ(run("class C {} class D extends C {} try { D(); r = 'no' } catch (e) { r = e.name }"), "TypeError");
    EXPECT_EQ(run("var E = class {}; try { E.apply(null, []); r = 'no' } catch (e) { r = e.name }"), "TypeError");
    EXPECT_EQ(run("class F {} try { [1].map(F); r = 'no' } catch (e) { r = e.name }"), "TypeError");
}

// new, super(), a default derived constructor, Reflect.construct and a bound
// class all still construct
TEST_F(RealLibraries, ClassConstructorStillConstructs) {
    EXPECT_EQ(run("class A { constructor(v) { this.v = v } } class B extends A { constructor() { super(4) } }"
                  " class C extends A {}"
                  " r = [new B().v, new C(7).v, Reflect.construct(A, [5]).v, new (A.bind(null, 6))().v,"
                  " Reflect.construct(A, [8], C) instanceof C].join();"),
              "4,7,5,6,true");
    EXPECT_EQ(run("class G { x = 1; static s = 2; static make() { return new this } }"
                  " r = [new G().x, G.s, G.make() instanceof G].join();"),
              "1,2,true");
    EXPECT_EQ(run("class L extends Array { last() { return this[this.length - 1] } }"
                  " var l = L.from([1, 2, 3]); r = [l.last(), l.filter(function (x) { return x > 1 }) instanceof L].join();"),
              "3,true");
}

// ECMA-262 13.2.8.6: a substitution is converted with ToString, so toString
// comes before valueOf (dayjs, moment, luxon and Decimal objects have both)
TEST_F(RealLibraries, TemplateLiteralUsesToString) {
    EXPECT_EQ(run(R"JS(var o = { valueOf() { return 1 }, toString() { return 's' } };
                       r = `${o}|a${o}b|` + ('' + o);)JS"), "s|asb|1");
    EXPECT_EQ(run(R"JS(var p = { [Symbol.toPrimitive](hint) { return hint } }; r = `${p}` + ',' + (p + '');)JS"),
              "string,default");
    EXPECT_EQ(run(R"JS(r = `a${1 + 1}b${[1, 2]}${null}${undefined}${{}}${true}${1.5}${10n}`;)JS"),
              "a2b1,2nullundefined[object Object]true1.510");
    EXPECT_EQ(run(R"JS(var d = new Date(0); r = `${d}` === String(d);)JS"), "true");
    EXPECT_EQ(run(R"JS(var n = 0; var q = { toString() { n++; return 'x' } }; r = `${q}${q}` + n;)JS"), "xx2");
}

TEST_F(RealLibraries, TemplateLiteralOfSymbolThrows) {
    EXPECT_EQ(run(R"JS(try { `${Symbol('x')}`; r = 'no' } catch (e) { r = e.name })JS"), "TypeError");
    EXPECT_EQ(run(R"JS(try { `a${{ toString() { return Symbol() } }}`; r = 'no' } catch (e) { r = e.name })JS"),
              "TypeError");
}

// ECMA-262 9.1.1.1.5: assigning to a const is a TypeError when it runs. It is
// no early error: a bundle with one in code that never runs must still load.
TEST_F(RealLibraries, AssignmentToConstThrowsWhenItRuns) {
    EXPECT_EQ(run("r = (function () { const c = 1; try { c = 2; return 'no' } catch (e) { return e.name + c } })();"),
              "TypeError1");
    EXPECT_EQ(run("r = (function () { const c = 1; if (false) { c = 2 } return c })();"), "1");
    EXPECT_EQ(run("r = (function () { const c = 1; try { c++; return 'no' } catch (e) { return e.name + c } })();"),
              "TypeError1");
    EXPECT_EQ(run("r = (function () { const c = 1; try { c += 5; return 'no' } catch (e) { return e.name + c } })();"),
              "TypeError1");
    EXPECT_EQ(run("r = (function () { try { for (const i = 0; i < 2; i++) {} return 'no' } catch (e) { return e.name } })();"),
              "TypeError");
    EXPECT_EQ(run("r = (function () { const c = 1; try { [c] = [2]; return 'no' } catch (e) { return e.name + c } })();"),
              "TypeError1");
}

// A const of an enclosing function, assigned in a closure
TEST_F(RealLibraries, AssignmentToCapturedConstThrows) {
    EXPECT_EQ(run("r = (function () { const d = 1; var g = function () { try { d = 2; return 'no' } catch (e) { return e.name } };"
                  " return g() + d })();"),
              "TypeError1");
    EXPECT_EQ(run("r = (function () { const d = 1; var h = () => { try { d++; return 'no' } catch (e) { return e.name } };"
                  " return h() + d })();"),
              "TypeError1");
    // Through two functions, the inner one compiled on its first call
    EXPECT_EQ(run(std::string("r = (function () { const d = 1; var g = function () { return (function () { ") + kPadding +
                  " try { d = 2; return 'no' } catch (e) { return e.name } })() }; return g() + d })();"),
              "TypeError1");
    // A let in the same place is assigned
    EXPECT_EQ(run("r = (function () { let d = 1; var g = function () { d = 2 }; g(); return d })();"), "2");
}

// Before its declaration the ReferenceError of the uninitialized binding comes first
TEST_F(RealLibraries, AssignmentToConstBeforeDeclarationIsReferenceError) {
    EXPECT_EQ(run("try { (function () { c = 1; const c = 2 })(); r = 'no' } catch (e) { r = e.name }"), "ReferenceError");
}

// The own name of a named function expression is immutable: sloppy code's
// assignment to it does nothing, strict code's is a TypeError. Minified
// bundles contain the sloppy form.
TEST_F(RealLibraries, AssignmentToFunctionExpressionName) {
    EXPECT_EQ(run("var g = function f() { f = 1; return typeof f }; r = g();"), "function");
    EXPECT_EQ(run("var g2 = function f() { return (function () { f = 1; return typeof f })() }; r = g2();"), "function");
    EXPECT_EQ(run("var g3 = function f() { 'use strict'; try { f = 1; return 'no' } catch (e) { return e.name } }; r = g3();"),
              "TypeError");
    EXPECT_EQ(run("var g4 = function f() { var v = (f = 5); return v + typeof f }; r = g4();"), "5function");
}

// ECMA-262 13.2.8.4 GetTemplateObject: one frozen strings array per site,
// with a frozen `raw` (lit-html and styled-components key their caches on it)
TEST_F(RealLibraries, TemplateObjectIsFrozenAndCachedPerSite) {
    EXPECT_EQ(run(R"JS(function tag(s) { return s } function f() { return tag`a${1}b` }
                       var a = f();
                       r = [a === f(), Object.isFrozen(a), Object.isFrozen(a.raw), a.raw.join('|'), a.length,
                            Array.isArray(a), Array.isArray(a.raw), tag`x` === tag`x`].join();)JS"),
              "true,true,true,a|b,2,true,true,false");
    EXPECT_EQ(run(R"JS(function tag2(s, ...v) { return s.raw.join('|') + v.join() } r = tag2`x\n${1}y${2}`;)JS"),
              "x\\n|y|1,2");
}

// ECMA-262 B.2.1: uuid, md5 and base64 helpers use unescape(encodeURIComponent(s))
TEST_F(RealLibraries, EscapeAndUnescape) {
    EXPECT_EQ(run("r = typeof escape + escape.length + unescape.name + unescape.length;"), "function1unescape1");
    EXPECT_EQ(run("r = escape('a b+c/\\u00e4\\u20ac\\ud83d\\ude00@*_-.');"), "a%20b+c/%E4%u20AC%uD83D%uDE00@*_-.");
    EXPECT_EQ(run("r = Array.from(unescape('%E4%u20AC%20%zz%u12%'), function (c) { return c.charCodeAt(0) }).join();"),
              "228,8364,32,37,122,122,37,117,49,50,37");
    EXPECT_EQ(run("var b = unescape(encodeURIComponent('\\u00e9\\u20ac'));"
                  " r = [b.length, b.charCodeAt(0), b.charCodeAt(4), decodeURIComponent(escape(b)) === '\\u00e9\\u20ac'].join();"),
              "5,195,172,true");
    EXPECT_EQ(run("var s = ''; for (var i = 1; i < 300; i += 7) s += String.fromCharCode(i);"
                  " r = unescape(escape(s)) === s;"),
              "true");
    EXPECT_EQ(run("r = escape() + '|' + unescape('%u0041%41%4');"), "undefined|AA%4");
}

// ECMA-262 10.4.4.7: sloppy code's arguments object has a non-enumerable callee
TEST_F(RealLibraries, ArgumentsCallee) {
    EXPECT_EQ(run("r = (function (n) { return n <= 1 ? 1 : n * arguments.callee(n - 1) })(5);"), "120");
    EXPECT_EQ(run("r = (function () { return Object.keys(arguments).join() + '|' + arguments.length + '|' +"
                  " (arguments.callee === arguments.callee) + '|' + typeof arguments.callee })(1, 2);"),
              "0,1|2|true|function");
    EXPECT_EQ(run("function who() { return arguments.callee === who } r = who();"), "true");
}

// The WebAssembly error constructors are subclasses of Error with a
// prototype of their own (core-js wraps each: reading .prototype threw)
TEST_F(RealLibraries, WebAssemblyErrorConstructors) {
    EXPECT_EQ(run("var e = new WebAssembly.CompileError('m');"
                  " r = [e instanceof Error, e instanceof WebAssembly.CompileError, e.name, e.message, String(e),"
                  " typeof WebAssembly.LinkError.prototype, Object.getPrototypeOf(WebAssembly.RuntimeError) === Error,"
                  " new WebAssembly.RuntimeError('x') instanceof WebAssembly.CompileError].join();"),
              "true,true,CompileError,m,CompileError: m,object,true,false");
}
