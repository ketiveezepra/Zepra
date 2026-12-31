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

// Any NaN in the bytes is a number: the engine keeps other values in the
// payloads of NaNs, so one read as it is was a pointer of the script's choice
TEST_F(RealLibraries, NaNsReadFromABufferAreNumbers) {
    EXPECT_EQ(run(R"JS(var b = new ArrayBuffer(8), u = new Uint32Array(b), f = new Float64Array(b), s = new Float32Array(b), out = [];
                       [0x7FFC0000, 0x7FFD0000, 0x7FFE0000, 0x7FFF0000, 0x7FF90000, 0xFFFC0000, 0x7FE00001, 0xFFE00001].forEach(function (h) {
                         u[0] = 16; u[1] = h;
                         [f[0], s[1], new DataView(b).getFloat64(0, true), new DataView(b).getFloat32(4, true)].forEach(function (x) {
                           if (typeof x !== 'number' || x === x && Math.abs(x) < 1e300) out.push(h.toString(16) + typeof x); }); });
                       r = out.join() + '.';)JS"), ".");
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

// ECMA-262 10.4.4.6: an arguments object inherits from Object.prototype, with
// a Symbol.iterator of its own ("is it an array?" by instanceof must be no)
TEST_F(RealLibraries, ArgumentsAreNotAnArray) {
    EXPECT_EQ(run("r = (function () { return [arguments instanceof Array, typeof arguments.map, 'map' in arguments,"
                  " Object.getPrototypeOf(arguments) === Object.prototype, String(arguments)].join() })(1, 2);"),
              "false,undefined,false,true,[object Arguments]");
    EXPECT_EQ(run("r = (function () { var n = 0; for (var x of arguments) n += x;"
                  " return [n, [...arguments].length, Array.from(arguments).length, Symbol.iterator in arguments,"
                  " arguments[Symbol.iterator] === Array.prototype.values, [].slice.call(arguments, 1).join('-'),"
                  " Math.max.apply(null, arguments), typeof arguments.nothing].join() })(1, 2, 3);"),
              "6,3,3,true,true,2-3,3,undefined");
}

// A far index or a large length makes a sparse array, not a RangeError
TEST_F(RealLibraries, SparseArrays) {
    EXPECT_EQ(run("var a = []; a[5000000000 - 1e9 - 1] = 'x'; r = [a.length, a[3999999999], a[5], Object.keys(a).join()].join('|');"),
              "4000000000|x||3999999999");
    EXPECT_EQ(run("var a = new Array(4294967295); r = a.length; a[2] = 'b'; r += '|' + a.length + '|' + a.indexOf('b');"
                  " a.length = 3; r += '|' + a.length + '|' + a.join();"),
              "4294967295|4294967295|2|3|,,b");
    EXPECT_EQ(run("var a = [1, 2]; a.length = 4294967295; a.length = 2; a.push(3); r = a.join() + a.length;"), "1,2,33");
    EXPECT_EQ(run("var n = 0; for (var v of [4294967296, -1, 1.5]) { try { new Array(v) } catch (e) { n += e instanceof RangeError } } r = n;"), "3");
}

// Once the storage has reached the far index, the array can shrink again
TEST_F(RealLibraries, SparseArraysThatFillUp) {
    EXPECT_EQ(run("var a = []; a[66000] = 1; for (var i = 0; i < 66000; i++) a[i] = i; a[66001] = 2;"
                  " r = [a.length, a.pop(), a.pop(), a.length, a[66000], a.at(-1), a.indexOf(1, 5)].join();"),
              "66002,2,1,66000,,65999,-1");
}

// What copies or prints a sparse array does not walk its empty slots
TEST_F(RealLibraries, SparseArrayCopies) {
    EXPECT_EQ(run("var a = [1]; a[4000000000] = 'x'; var b = a.slice(); r = [b.length, b[0], b[4000000000], 5 in b].join();"),
              "4000000001,1,x,false");
    EXPECT_EQ(run("var a = [1]; a[4000000000] = 'x'; a.length = 4000000005; var b = a.concat([7, 8]);"
                  " r = [b.length, b[0], b[4000000000], b[4000000005], b[4000000006]].join();"),
              "4000000007,1,x,7,8");
    EXPECT_EQ(run("var a = [1]; a[4000000000] = {k: 2}; a.name = 'n'; var b = structuredClone(a);"
                  " r = [b.length, b[0], b[4000000000].k, b[4000000000] === a[4000000000], b.name].join();"),
              "4000000001,1,2,false,n");
    EXPECT_EQ(run("var a = []; a[4000000000] = 1; try { JSON.stringify(a); r = 'no' } catch (e) { r = e.name }"), "RangeError");
}

// ECMA-262 10.4.4.6: an own property, though it is not stored for each call
TEST_F(RealLibraries, ArgumentsIteratorIsAnOwnProperty) {
    EXPECT_EQ(run("r = (function () { var k = Symbol.iterator, has = Object.prototype.hasOwnProperty;"
                  " return [has.call(arguments, k), Object.getOwnPropertySymbols(arguments).length, delete arguments[k],"
                  " has.call(arguments, k), typeof arguments[k]].join() })(1);"),
              "true,1,true,false,undefined");
    EXPECT_EQ(run("r = (function () { arguments[Symbol.iterator] = function* () { yield 7 }; return [...arguments].join() })(1);"), "7");
}

// ECMA-262 7.2.12: strings are ordered by their UTF-16 code units
TEST_F(RealLibraries, StringOrderIsByCodeUnits) {
    EXPECT_EQ(run("r = ['\\u{1F600}' < '\\uFB01', '\\u{1F600}' < '\\uDC00', '\\u{1F600}' < '\\uD800', '\\uD83D' < '\\u{1F600}',"
                  " '\\u4e00' < '\\u{1F600}', 'a' < '\\u{1F600}'].join();"),
              "true,true,false,true,true,true");
}

TEST_F(RealLibraries, UnicodeNormalization) {
    EXPECT_EQ(run("r = ['e\\u0301'.normalize() === '\\u00e9', '\\u00e9'.normalize('NFD').length, '\\ufb01'.normalize('NFKC'),"
                  " '\\uac00'.normalize('NFD').length, '\\u1100\\u1161'.normalize('NFC') === '\\uac00',"
                  " '\\u1e9b\\u0323'.normalize('NFKD') === 's\\u0323\\u0307'].join();"),
              "true,2,fi,2,true,true");
    EXPECT_EQ(run("r = '\\u00c5ngstr\\u00f6m'.normalize('NFD').replace(/[\\u0300-\\u036f]/g, '');"), "Angstrom");
    EXPECT_EQ(run("try { 'a'.normalize('nfc'); r = 'no' } catch (e) { r = e.name }"), "RangeError");
}

TEST_F(RealLibraries, UnicodeCaseMapping) {
    EXPECT_EQ(run("r = ['stra\\u00dfe'.toUpperCase(), '\\ufb00'.toUpperCase(), '\\u0130'.toLowerCase().length,"
                  " '\\u039f\\u03a3 \\u03a3'.toLowerCase() === '\\u03bf\\u03c2 \\u03c3',"
                  " '\\ud801\\udc00'.toLowerCase() === '\\ud801\\udc28', 'i'.toLocaleUpperCase('tr') === '\\u0130',"
                  " 'I'.toLocaleLowerCase('tr') === '\\u0131', 'I'.toLocaleLowerCase('en')].join();"),
              "STRASSE,FF,2,true,true,true,true,i");
    // SpecialCasing.txt: the dot of a Turkish I goes, a Lithuanian i keeps its own
    EXPECT_EQ(run("r = ['I\\u0323\\u0307'.toLocaleLowerCase('tr') === 'i\\u0323', 'I\\u0300\\u0307'.toLocaleLowerCase('tr') === '\\u0131\\u0300\\u0307',"
                  " 'I\\u0300'.toLocaleLowerCase('lt') === 'i\\u0307\\u0300', '\\u00cc'.toLocaleLowerCase('lt') === 'i\\u0307\\u0300',"
                  " 'i\\u0307\\u0300'.toLocaleUpperCase('lt') === 'I\\u0300', 'IX'.toLocaleLowerCase('lt')].join();"),
              "true,true,true,true,true,ix");
}

TEST_F(RealLibraries, LocaleCompareOptions) {
    EXPECT_EQ(run("r = ['a10'.localeCompare('a2', undefined, {numeric: true}), 'a10'.localeCompare('a2'),"
                  " 'a'.localeCompare('A', undefined, {sensitivity: 'base'}), 'o\\u0308'.localeCompare('\\u00f6'),"
                  " '_'.localeCompare('1')].join();"),
              "1,-1,0,0,-1");
}

// ECMA-262 B.2.2: the String.prototype HTML methods
TEST_F(RealLibraries, StringHtmlMethods) {
    EXPECT_EQ(run("r = 'x'.anchor('a\"b') + 'x'.bold() + 'x'.link('u') + 'x'.sub() + 'x'.strike();"),
              "<a name=\"a&quot;b\">x</a><b>x</b><a href=\"u\">x</a><sub>x</sub><strike>x</strike>");
}

// Parts of non-ASCII text are counted in UTF-16 code units
TEST_F(RealLibraries, PartsOfNonAsciiText) {
    EXPECT_EQ(run("var s = '\\u00e9' + 'ab\\u20ac\\ud83d\\ude00c'.repeat(60); var u = s.slice(1);"
                  " r = [s.length, u.length, u.charCodeAt(3).toString(16), u.slice(4).charCodeAt(0).toString(16),"
                  " u.substring(0, 4).charCodeAt(3).toString(16), (u.slice(0, 4) + u.slice(4)) === u, s.slice(-1),"
                  " s.slice(0, -1).length].join();"),
              "361,360,d83d,de00,d83d,true,c,360");
    EXPECT_EQ(run("var t = '\\u00fc1;'.repeat(200), n = 0; while (t) { var m = /^[^;]+;/.exec(t)[0]; t = t.substring(m.length); n++ } r = n;"),
              "200");
}

// A queue and an LRU cache delete the oldest key again and again
TEST_F(RealLibraries, MapAndSetAsQueues) {
    EXPECT_EQ(run("var m = new Map(), s = new Set(), sum = 0; for (var i = 0; i < 500; i++) {"
                  " m.set(i, i); s.add(i); if (m.size > 10) { var k = m.keys().next().value; sum += k; m.delete(k);"
                  " s.delete(s.values().next().value) } }"
                  " r = [sum, m.size, s.size, [...m.keys()][0], [...s][0]].join();"),
              "119805,10,10,490,490");
    // A walk in progress goes on over deleted, cleared and new entries
    EXPECT_EQ(run("var m = new Map([[1, 1], [2, 2], [3, 3]]); r = ''; for (var [k] of m) { r += k; if (k === 1) { m.delete(1); m.delete(2) }"
                  " if (k === 3) { m.clear(); m.set(4, 4) } }"),
              "134");
}

TEST_F(RealLibraries, ObjectWithoutPrototypeHasNoText) {
    EXPECT_EQ(run("r = ''; for (var f of [String, Number, function (o) { return o + '' }, function (o) { return `${o}` }]) {"
                  " try { f(Object.create(null)); r += 'no,' } catch (e) { r += e.name + ',' } }"),
              "TypeError,TypeError,TypeError,TypeError,");
}

TEST_F(RealLibraries, JsonRawTextAndSource) {
    EXPECT_EQ(run("r = JSON.stringify({a: JSON.rawJSON('12345678901234567890'), b: [JSON.rawJSON('\"x\"')]});"),
              "{\"a\":12345678901234567890,\"b\":[\"x\"]}");
    EXPECT_EQ(run("var w = JSON.rawJSON('1'); r = [JSON.isRawJSON(w), JSON.isRawJSON({rawJSON: '1'}), Object.isFrozen(w),"
                  " Object.getPrototypeOf(w), w.rawJSON].join();"),
              "true,false,true,,1");
    EXPECT_EQ(run("r = ''; for (var t of ['', ' 1', '{}', '[]', 'x']) { try { JSON.rawJSON(t); r += 'no' } catch (e) { r += e.name[0] } }"), "SSSSS");
    EXPECT_EQ(run("r = []; JSON.parse('{\"n\": 9007199254740993, \"l\": [1.0, \"s\"], \"n\": 2e1}', function (k, v, c) {"
                  " r.push(k + ':' + c.source); return v }); r = r.join('|');"),
              "n:2e1|0:1.0|1:\"s\"|l:undefined|:undefined");
    // A value the reviver replaced has no source
    EXPECT_EQ(run("r = ''; JSON.parse('[1, 2]', function (k, v, c) { if (k === '0') this[1] = 3; r += k + '=' + c.source + ';'; return v });"),
              "0=1;1=undefined;=undefined;");
}

TEST_F(RealLibraries, DateYearsOfTheCentury) {
    EXPECT_EQ(run("var d = new Date(2020, 5, 15); d.setYear(99); r = d.getFullYear() + '/' + d.getMonth(); d.setYear(2001);"
                  " r += '/' + d.getFullYear() + '/' + isNaN(d.setYear('x')) + '/' + (Date.prototype.toGMTString === Date.prototype.toUTCString);"),
              "1999/5/2001/true/true");
}

TEST_F(RealLibraries, SymbolDescriptions) {
    EXPECT_EQ(run("r = [Symbol('').description === '', Symbol().description === undefined, String(Symbol('')), String(Symbol())].join();"),
              "true,true,Symbol(),Symbol()");
    EXPECT_EQ(run("r = ''; for (var f of [Symbol, Symbol.for, escape, unescape]) { try { f(Symbol('a')); r += 'no,' } catch (e) { r += e.name + ',' } }"),
              "TypeError,TypeError,TypeError,TypeError,");
}

// run() drains the promise jobs, so r may be set from one
TEST_F(RealLibraries, KeyedPromiseCombinators) {
    EXPECT_EQ(run("Promise.allKeyed({b: Promise.resolve(1), a: 2}).then(function (v) {"
                  " r = JSON.stringify(v) + Object.getPrototypeOf(v) });"),
              "{\"b\":1,\"a\":2}null");
    EXPECT_EQ(run("Promise.allSettledKeyed({x: Promise.reject(3), y: 4}).then(function (v) { r = JSON.stringify(v) });"),
              "{\"x\":{\"status\":\"rejected\",\"reason\":3},\"y\":{\"status\":\"fulfilled\",\"value\":4}}");
    EXPECT_EQ(run("Promise.allKeyed(1).catch(function (e) { r = e.name });"), "TypeError");
    EXPECT_EQ(run("var p = Promise.resolve(1); r = Promise.try(function () { return p }) === p;"), "true");
}

TEST_F(RealLibraries, DisposableStack) {
    EXPECT_EQ(run("r = ''; var s = new DisposableStack(); s.use({[Symbol.dispose]() { r += 'use,' }});"
                  " s.adopt('v', function (v) { r += v + ',' }); s.defer(function () { r += 'defer,' });"
                  " var t = s.move(); r += s.disposed + ',' + t.disposed + ','; t.dispose(); t.dispose(); r += t.disposed;"),
              "true,false,defer,v,use,true");
    EXPECT_EQ(run("var s = new DisposableStack(); s.defer(function () { throw 1 }); s.defer(function () { throw 2 });"
                  " try { s.dispose() } catch (e) { r = [e instanceof SuppressedError, e.error, e.suppressed].join() }"),
              "true,1,2");
    EXPECT_EQ(run("r = ''; for (var f of [function () { DisposableStack() }, function () { new DisposableStack().use({}) },"
                  " function () { var s = new DisposableStack(); s.dispose(); s.defer(function () {}) }]) {"
                  " try { f(); r += 'no,' } catch (e) { r += e.name + ',' } }"),
              "TypeError,TypeError,ReferenceError,");
}

TEST_F(RealLibraries, AsyncDisposableStack) {
    EXPECT_EQ(run("var log = []; var s = new AsyncDisposableStack();"
                  " s.use({[Symbol.asyncDispose]() { return Promise.resolve().then(function () { log.push('async') }) }});"
                  " s.use({[Symbol.dispose]() { log.push('sync') }}); s.use(null);"
                  " s.defer(function () { log.push('defer'); return Promise.reject('bad') });"
                  " s.disposeAsync().then(function () { r = 'no' }, function (e) { r = log.join() + ',' + e + ',' + s.disposed });"),
              "defer,sync,async,bad,true");
    EXPECT_EQ(run("AsyncDisposableStack.prototype.disposeAsync.call({}).catch(function (e) { r = e.name });"), "TypeError");
}

// The legacy statics answer for %RegExp% alone, and only input has a setter
TEST_F(RealLibraries, RegExpLegacyStaticsReceiver) {
    EXPECT_EQ(run("class Sub extends RegExp {} var g = Object.getOwnPropertyDescriptor(RegExp, '$1'); r = [g.set,"
                  " typeof Object.getOwnPropertyDescriptor(RegExp, 'input').set];"
                  " try { Sub.$1; r.push('no') } catch (e) { r.push(e.name) } r = r.join();"),
              ",function,TypeError");
}
