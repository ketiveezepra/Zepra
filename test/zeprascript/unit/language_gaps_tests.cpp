// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

/**
 * @file language_gaps_tests.cpp
 * @brief test262-style checks for language/runtime features real bundles use:
 *        class private names and static blocks, numeric separators, ASI
 *        restricted productions, UTF-16 string semantics, RegExp accessors
 *        and matching, Date parsing, Intl, new Function / eval, and
 *        closures over later let/const bindings
 */

#include <gtest/gtest.h>

#include "runtime/execution/context.hpp"
#include "runtime/execution/global_object.hpp"
#include "runtime/execution/vm.hpp"

#include <string>

using namespace Zepra::Runtime;

namespace {

class LanguageGaps : public ::testing::Test {
protected:
    LanguageGaps() : context_(&vm_) {
        global_ = new GlobalObject(&context_);
        global_->initialize();
        global_->installInto(vm_);
    }

    // The value of `r` after running `source`, as a string
    std::string run(const std::string& source) {
        void* chunk = vm_.compile("var r;\n" + source, "language_gaps_test");
        EXPECT_NE(chunk, nullptr) << source;
        if (!chunk) return "<syntax error>";
        ExecutionResult result = vm_.execute(static_cast<const Zepra::Bytecode::BytecodeChunk*>(chunk));
        EXPECT_EQ(result.status, ExecutionResult::Status::Success) << result.error << "\n" << source;
        return vm_.getGlobal("r").toString();
    }

    bool parses(const std::string& source) { return vm_.compile(source, "language_gaps_parse") != nullptr; }

    VM vm_{nullptr};
    Context context_;
    GlobalObject* global_ = nullptr;
};

} // namespace

TEST_F(LanguageGaps, PrivateFieldsMethodsAccessors) {
    EXPECT_EQ(run("class A{#x=1; static #s=5; #m(){return this.#x+1} get #g(){return 10}"
                  " run(){return [this.#x,this.#m(),this.#g,A.#s].join()}} r=new A().run();"), "1,2,10,5");
}

TEST_F(LanguageGaps, PrivateNamesAreHidden) {
    EXPECT_EQ(run("class A{#x=1; y=2} var a=new A; r=JSON.stringify(a)+Object.keys(a).length;"), "{\"y\":2}1");
}

// A function declared in a block can call one declared after it in the same
// block (Bing's inline script: "st is not defined")
TEST_F(LanguageGaps, BlockFunctionsSeeLaterBlockFunctions) {
    EXPECT_EQ(run("{ function a() { return b(); } function b() { return 2; } r = String(a()); }"), "2");
    EXPECT_EQ(run("r = String((function () { 'use strict'; { function a() { return b() + 1; }"
                  " function b() { return 3; } var keep = a; } return keep(); })());"), "4");
    EXPECT_EQ(run("var out = []; for (var i = 0; i < 2; i++) { function f() { return g(); } function g() { return i; }"
                  " out.push(f()); } r = out.join();"), "0,1");
}

TEST_F(LanguageGaps, PrivateIn) {
    EXPECT_EQ(run("class A{#x; static has(o){return #x in o}} r=A.has(new A)+','+A.has({});"), "true,false");
}

TEST_F(LanguageGaps, PrivateBrandCheckThrows) {
    EXPECT_EQ(run("class A{#x=1; static of(o){return o.#x}} try{A.of({})}catch(e){r=e instanceof TypeError}"), "true");
}

TEST_F(LanguageGaps, PrivateNamesFromNestedClass) {
    EXPECT_EQ(run("class O{#a=1; m(){class I{#b=2; f(o){return o.#a+this.#b}} return new I().f(this)}} r=new O().m();"), "3");
}

TEST_F(LanguageGaps, UndeclaredPrivateNameIsSyntaxError) {
    EXPECT_FALSE(parses("class A{ m(){ return this.#nope } }"));
    EXPECT_FALSE(parses("this.#x"));
}

TEST_F(LanguageGaps, StaticBlocks) {
    EXPECT_EQ(run("class A{static q; static{A.q=9; var z=1; this.r=z+1}} r=A.q+','+A.r;"), "9,2");
}

TEST_F(LanguageGaps, NumericSeparators) {
    EXPECT_EQ(run("r=1_000_000+0x1_0+0b1_1+0o1_7;"), "1000034");
    EXPECT_EQ(run("r=1_0.5_0e1_0;"), "105000000000");
    EXPECT_FALSE(parses("1__0"));
    EXPECT_FALSE(parses("1_"));
    EXPECT_TRUE(parses("10n"));    // a BigInt literal
    EXPECT_EQ(run("r=String(1_000n + 0x1_0n);"), "1016");
    EXPECT_FALSE(parses("1.5n"));  // BigInts have no fraction or exponent
    EXPECT_FALSE(parses("1e3n"));
}

TEST_F(LanguageGaps, LegacyOctalAndHex) {
    EXPECT_EQ(run("r=[010, 08, 0xFFFFFFFFFFFF, .5, 5.].join();"), "8,8,281474976710655,0.5,5");
}

TEST_F(LanguageGaps, AsiRestrictedProductions) {
    EXPECT_EQ(run("r=(function(){ return\n1 })();"), "undefined");
    EXPECT_EQ(run("var a=1,b=2; a\n++b; r=[a,b].join();"), "1,3");
    EXPECT_EQ(run("x: for(var i=0;i<3;i++){ for(;;){ continue x } } r=i;"), "3");
    EXPECT_FALSE(parses("throw\nnew Error()"));
}

TEST_F(LanguageGaps, StringsAreUtf16) {
    EXPECT_EQ(run("r=['é'.length, '\\u{1F600}'.length, '😀'.charCodeAt(0), '😀'.charCodeAt(1),"
                  " 'a😀b'.slice(1,3)==='😀', 'a😀b'.indexOf('b'), 'héllo'.substring(1,3), 'héllo'.charAt(1),"
                  " '😀'.codePointAt(0), [...'a😀'].length, 'é😀'.split('').length].join();"),
              "1,2,55357,56832,true,3,él,é,128512,2,3");
}

TEST_F(LanguageGaps, LoneSurrogatesRoundTrip) {
    EXPECT_EQ(run("var s=String.fromCharCode(0xD83D)+String.fromCharCode(0xDE00); r=(s==='😀')+','+s.length+','+"
                  "'\\uD83D'.length+','+'😀'[0].charCodeAt(0);"),
              "true,2,1,55357");
}

TEST_F(LanguageGaps, RegExpAccessors) {
    EXPECT_EQ(run("var x=/a/gi; r=[x.source,x.flags,x.global,x.ignoreCase,x.sticky,/./su.flags,/a/d.hasIndices,"
                  "new RegExp('a/b').source,String(/x/gi),x.lastIndex].join();"),
              "a,gi,true,true,false,su,true,a\\/b,/x/gi,0");
}

TEST_F(LanguageGaps, RegExpMatching) {
    EXPECT_EQ(run("r=JSON.stringify([/a|b/.exec('b')[0], /\\d{4}/.exec('x 2024')[0], /(?<y>\\d+)-/.exec('12-').groups.y,"
                  " /(?<=a)b/.test('ab'), /(?<!a)b/.test('ab'), /x(?!y)/.exec('xyxz').index, /[a-z]/i.test('A'),"
                  " /[\\u0000-\\u001f]/.test('\\x01'), /é./.exec('aébc')[0], /\\p{L}/u.test('é')]);"),
              "[\"b\",\"2024\",\"12\",true,false,2,true,true,\"éb\",true]");
}

TEST_F(LanguageGaps, RegExpIndicesAreUtf16) {
    EXPECT_EQ(run("var re=/a/g, s='ñaña', out=[]; var m; while((m=re.exec(s))) out.push(m.index+':'+re.lastIndex); r=out.join();"),
              "1:2,3:4");
}

TEST_F(LanguageGaps, DateParsing) {
    EXPECT_EQ(run("r=[new Date('2020-01-01T00:00:00Z').getTime(), Date.parse('2020-01-01'),"
                  " Date.parse('Tue, 01 Jan 2020 10:00:00 GMT'), Date.parse('2020-01-01T00:00:00.5+01:00'),"
                  " new Date(Date.UTC(2020,0,31)).toISOString(), isNaN(Date.parse('nope'))].join();"),
              "1577836800000,1577836800000,1577872800000,1577833200500,2020-01-31T00:00:00.000Z,true");
}

TEST_F(LanguageGaps, DateArithmeticBefore1970) {
    EXPECT_EQ(run("r=new Date(-1).toISOString()+','+new Date(Date.UTC(1900,1,28)).getUTCDay();"),
              "1969-12-31T23:59:59.999Z,3");
}

TEST_F(LanguageGaps, IntlIsInstalled) {
    EXPECT_EQ(run("r=[typeof Intl, new Intl.NumberFormat('en-US').format(1234567.891),"
                  " new Intl.NumberFormat('en-US',{style:'currency',currency:'USD'}).format(-5),"
                  " new Intl.NumberFormat('en',{notation:'compact'}).format(1234),"
                  " new Intl.DateTimeFormat('en-US',{month:'short',day:'numeric',year:'numeric',timeZone:'UTC'}).format(new Date(Date.UTC(2020,0,5))),"
                  " typeof Intl.DateTimeFormat().resolvedOptions().timeZone].join('|');"),
              "object|1,234,567.891|-$5.00|1.2K|Jan 5, 2020|string");
}

TEST_F(LanguageGaps, FunctionConstructorAndEval) {
    EXPECT_EQ(run("r=[new Function('a','b','return a+b')(2,3), Function('return 7')(), eval('1+2'),"
                  " (function(){ try { new Function('return )') } catch(e) { return e.name } })()].join();"),
              "5,7,3,SyntaxError");
}

TEST_F(LanguageGaps, ClosureOverLaterLexicalBinding) {
    EXPECT_EQ(run("r=(()=>{ let f=()=>S.size; let S=new Map([[1,2]]); return f(); })();"), "1");
    EXPECT_EQ(run("r=(()=>{ function f(){ return S.size } let R=1, S=new Map; return f(); })();"), "0");
    EXPECT_EQ(run("r=(()=>{ let g; { function f(){ return S } g=f; } const S=4; return g(); })();"), "4");
}

TEST_F(LanguageGaps, UnicodeIdentifiers) {
    EXPECT_EQ(run("var d={id:{\\u0275prov:5}}; var ɵx=1; r=d.id.ɵprov+d.id.\\u0275prov+ɵx;"), "11");
}

TEST_F(LanguageGaps, HtmlCommentsAndHashbang) {
    EXPECT_EQ(run("var x=1 <!-- comment\n--> also a comment\nr=x;"), "1");
}

// ---- jsparse2: jump/constant limits, finally, holes, sloppy this, Proxy, ... ----

TEST_F(LanguageGaps, LargeFunctionsJumpAndConstants) {
    // More than 64 KB of bytecode inside one branch and more than 65536 constants
    std::string body = "var a=[]; if (a.length === 0) {";
    for (int i = 0; i < 70000; ++i) body += "a.push('s" + std::to_string(i) + "');";
    body += "} r = a.length + ':' + a[69999];";
    EXPECT_EQ(run(body), "70000:s69999");
}

TEST_F(LanguageGaps, FinallyRunsOnReturnBreakContinue) {
    EXPECT_EQ(run("var log=[]; function f(){ try { return 1 } finally { log.push('f') } }"
                  " function g(){ for(var i=0;i<3;i++){ try { if(i==1) continue; if(i==2) break } finally { log.push('g'+i) } } }"
                  " function k(){ try { try { throw 1 } catch(e) { throw 2 } finally { log.push('k') } } catch(e) { return e } }"
                  " function m(){ try { return 1 } finally { return 5 } }"
                  " r=[f(),g(),k(),m()].join()+'|'+log.join();"),
              "1,,2,5|f,g0,g1,g2,k");
}

// Each clause can be entered without the ones before it: a pattern in one
// leaves nothing on the stack that the others, or the code after, count on
TEST_F(LanguageGaps, PatternsInSwitchClauses) {
    const std::string f =
        "function f(k, o) { let keep = 'k'; switch (k) {"
        " case 0: let { a, ...rest } = o; keep += a + rest.z; break;"
        " case 1: const [b, , c = 7, ...d] = [1, 2]; keep += b + c + d.length; break;"
        " case 2: let {} = o; const [] = []; break;"
        " case 3: let { p: { q }, s: [t] } = { p: { q: 3 }, s: [4] }; keep += q * t;"
        " case 4: let { g } = { g: 5 }; keep += (() => g)(); break;"
        " default: let last = 9; keep += last; }"
        " let after = '!'; return keep + after }";
    EXPECT_EQ(run(f + " r = [0, 1, 2, 3, 4, 5].map(k => f(k, { a: 1, z: 2 })).join()"), "k3!,k8!,k!,k125!,k5!,k9!");
    EXPECT_EQ(run("function* g(k) { let keep = 'k'; switch (k) { case 0: const [a, b = 2] = [1]; yield a + b; break;"
                  " case 1: let [c] = [5]; yield c } yield keep } r = [...g(0), ...g(1), ...g(2)].join()"), "3,k,5,k,k");
}

TEST_F(LanguageGaps, ArrayHoles) {
    EXPECT_EQ(run("var n=0; var a=Array(3).concat('x').map(function(v){ n++; return v+'!' }); r=n+':'+a.length+':'+a[3]+':'+[undefined].map(function(){return 1})[0];"),
              "1:4:x!:1");
}

TEST_F(LanguageGaps, SloppyThisIsGlobal) {
    EXPECT_EQ(run("r=[typeof (function(){return this})(), typeof (function(){'use strict'; return this})(),"
                  " typeof Function('return this')(), typeof (class { static m(){ return (function(){ return this })() } }).m()].join();"),
              "object,undefined,object,undefined");
}

TEST_F(LanguageGaps, ProxyTraps) {
    EXPECT_EQ(run("var t={}; var p=new Proxy(t,{get:function(o,k){return 'got '+String(k)}, set:function(o,k,v){o[k]=v*2; return true}, has:function(){return true}});"
                  " p.x=2; var f=new Proxy(function(a){return a},{apply:function(t,th,args){return args[0]*10}});"
                  " r=[p.foo, 'zz' in p, t.x, f(2), new Proxy({a:1},{}).a].join();"),
              "got foo,true,4,20,1");
}

TEST_F(LanguageGaps, ProtoAndDescriptorsAndNewTarget) {
    EXPECT_EQ(run("var p={a:1}; var o={__proto__:p}; var q={}; q.__proto__=p;"
                  " var d=Object.getOwnPropertyDescriptors({x:1});"
                  " function F(){ return new.target === F }"
                  " r=[o.a, Object.getPrototypeOf(q)===p, d.x.value, F(), Object.keys(o).length].join();"),
              "1,true,1,false,0");
    EXPECT_EQ(run("function G(){ this.t = new.target === G } r = new G().t;"), "true");
}

TEST_F(LanguageGaps, RegexLiteralBraces) {
    EXPECT_EQ(run("r=JSON.stringify([/u{[\\dA-F]+}/.exec('xu{1F}')[0], /a{2}/.test('aa'), /x{,2}/.test('x{,2}')]);"),
              "[\"u{1F}\",true,true]");
}

TEST_F(LanguageGaps, ReflectConstructNewTarget) {
    EXPECT_EQ(run("function A(){ this.a=1 } function B(){} B.prototype.hi=function(){return 2};"
                  " var o=Reflect.construct(A,[],B); r=[o.a, o.hi(), o instanceof B].join();"), "1,2,true");
}

TEST_F(LanguageGaps, DataView) {
    EXPECT_EQ(run("var b=new ArrayBuffer(8); var d=new DataView(b); d.setUint16(0,0x1234); d.setFloat32(4,1.5,true);"
                  " var u=new Uint8Array(b); r=[u[0],u[1],d.getUint16(0,true),d.getFloat32(4,true),d.byteLength].join();"),
              "18,52,13330,1.5,8");
}

// Bundler interop: Turbopack copies a module's exports onto its default
// function with Object.assign, through the exports' getters
TEST_F(LanguageGaps, ObjectAssignRunsSourceGetters) {
    EXPECT_EQ(run("var n={}; Object.defineProperty(n,'default',{enumerable:true,get:function(){return R}});"
                  " function R(){} Object.assign(R,n); var t={}; var log=[];"
                  " Object.defineProperty(t,'s',{set:function(v){log.push(v)}}); Object.assign(t,{s:7});"
                  " r=[R.default===R, log.join(), typeof Object.getOwnPropertyDescriptor(t,'s').set].join();"), "true,7,function");
}

TEST_F(LanguageGaps, JsonAndFromEntriesObjectsAreOrdinary) {
    EXPECT_EQ(run("var a=JSON.parse('{\"x\":{\"y\":1}}'), b=Object.fromEntries([['k',1]]);"
                  " r=[Object.getPrototypeOf(a)===Object.prototype, a.x.hasOwnProperty('y'),"
                  "    Object.getPrototypeOf(b)===Object.prototype, typeof b.toString].join();"),
              "true,true,true,function");
}

TEST_F(LanguageGaps, OptionalChainShortCircuitsWholeChain) {
    EXPECT_EQ(run("var a=null, b={c:{d:[function(){return 7}]}}; var calls=0; function f(){calls++; return 1}"
                  " r=[a?.b.c.d, b?.c.d[0](), a?.b(), a?.[f()], b.c?.x?.y, calls].join('|');"),
              "|7||||0");
}

TEST_F(LanguageGaps, BitwiseOperatorsWrapModulo2To32) {
    EXPECT_EQ(run("r=[0xffffffff & 1, 4294967295|0, 4294967296|0, -1>>>0, 1<<31, 2147483648>>0].join();"),
              "1,-1,0,4294967295,-2147483648,-2147483648");
}

TEST_F(LanguageGaps, ContextualKeywordsNameFunctionExpressions) {
    EXPECT_EQ(run("var e={to:function to(x){return x}, from:function from(x){return x+1}, of:function of(){return 3}};"
                  " r=[e.from(1), e.of(), e.from.name].join();"), "2,3,from");
}

// gsap.min.js: a function expression in a for-statement head uses `in`
TEST_F(LanguageGaps, InIsAnOperatorAgainInsideNestedConstructsOfAForHead) {
    EXPECT_EQ(run("var o={a:1}, out=[];"
                  " for (var f=function(){ var c=0; for (var k in o) if (k in o) c++; return c }(), i=0; i<1; i++) out.push(f);"
                  " for (var g=[('a' in o), {v: 'a' in o}.v, `${'a' in o}`], j=0; j<1; j++) out.push(g.join('/'));"
                  " r=out.join();"), "1,true/true/true");
}

// Integer keys are found through the prototype chain (Polymer's mixin dedupe
// sets are Object.create chains keyed by integers) and by string ("0")
TEST_F(LanguageGaps, IndexedPropertiesOnThePrototypeChain) {
    EXPECT_EQ(run("var a = Object.create(null); a[0] = 'x'; var b = Object.create(a); b[1] = 'y';"
                  "var c = Object.create(b); r = [c[0], c[1], c[2], 0 in c, 1 in c, 2 in c].join();"),
              "x,y,,true,true,false");
    EXPECT_EQ(run("r = Object.create([7, 8])[1];"), "8");
}

TEST_F(LanguageGaps, IndexKeysThroughStringKeyedPaths) {
    EXPECT_EQ(run("var o = {a: 1}; o[0] = 'z'; o[3] = 't';"
                  "r = JSON.stringify([Object.values(o), Object.entries(o), Object.assign({}, o), o, {...o}]);"),
              "[[\"z\",\"t\",1],[[\"0\",\"z\"],[\"3\",\"t\"],[\"a\",1]],{\"0\":\"z\",\"3\":\"t\",\"a\":1},"
              "{\"0\":\"z\",\"3\":\"t\",\"a\":1},{\"0\":\"z\",\"3\":\"t\",\"a\":1}]");
    // Getters run in Object.values / entries / assign
    EXPECT_EQ(run("var g = {}; Object.defineProperty(g, 'v', {get: function () { return 'G'; }, enumerable: true});"
                  "r = Object.values(g)[0] + Object.entries(g)[0][1] + Object.assign({}, g).v;"),
              "GGG");
}

// After an assignment, getOwnPropertyDescriptor reports the new value
// (YouTube re-captures patched DOM methods this way)
TEST_F(LanguageGaps, DescriptorValueFollowsAssignment) {
    EXPECT_EQ(run("var o = {}; Object.defineProperty(o, 'm', {value: 1, writable: true, configurable: true});"
                  "o.m = 2; var d = Object.getOwnPropertyDescriptor(o, 'm');"
                  "r = [d.value, d.writable, d.enumerable].join();"),
              "2,true,false");
}

// Unbounded recursion through getters / builtin callbacks is a RangeError,
// not a native stack overflow
TEST_F(LanguageGaps, NestedRunRecursionIsARangeError) {
    EXPECT_EQ(run("var o = {}; Object.defineProperty(o, 'x', {get: function () { return this.x; }});"
                  "try { o.x; r = 'no'; } catch (e) { r = e.name; }"),
              "RangeError");
    EXPECT_EQ(run("function f() { return [0].map(f); } try { f(); r = 'no'; } catch (e) { r = e.name; }"),
              "RangeError");
    EXPECT_EQ(run("r = [1, 2, 3].map(function (x) { return [x].map(function (y) { return y * 2; })[0]; }).join();"),
              "2,4,6");
}

// for-in enumerates inherited enumerable properties too, own ones first,
// with shadowed names listed once (Polymer keeps prototype defaults as the
// prototype of its pending-changes object and walks it with for-in)
TEST_F(LanguageGaps, ForInWalksThePrototypeChain) {
    EXPECT_EQ(run("var p = {guideIcon: 'menu'}; var o = Object.create(p); o.a = 1;"
                  "var k = []; for (var x in o) k.push(x); r = k.join();"),
              "a,guideIcon");
    EXPECT_EQ(run("var s = Object.create({a: 1, b: 2}); s.a = 5; var k = []; for (var x in s) k.push(x);"
                  "var h = Object.create({z: 1}); Object.defineProperty(h, 'z', {value: 2, enumerable: false});"
                  "for (var y in h) k.push(y); r = k.join();"),
              "a,b");
    EXPECT_EQ(run("function C() { this.i = 1; } C.prototype.m = function () {};"
                  "var k = []; for (var x in new C()) k.push(x); for (var y in 'ab') k.push(y); r = k.join();"),
              "i,m,0,1");
}

// Members of the built-ins, a function's prototype and prototype.constructor
// are not enumerable, so for-in over plain objects and arrays lists only data
TEST_F(LanguageGaps, BuiltinMembersAreNotEnumerable) {
    EXPECT_EQ(run("var k = []; for (var x in {a: 1}) k.push(x); for (var y in [7]) k.push(y);"
                  "function F() {} class K { m() {} }"
                  "k.push(Object.keys(Object.prototype).length, Object.keys(Array.prototype).length,"
                  "      Object.keys(F.prototype).length, Object.keys(K.prototype).length, Object.keys(F).length);"
                  "r = k.join();"),
              "a,0,0,0,0,0,0");
}

// Function.prototype.toString is the function's source text (ECMA-262
// §20.2.3.5). MediaWiki stores each module as "mw.loader.impl(" +
// declarator.toString() + ")" in localStorage and evaluates it on the next
// visit; with "[native code]" for every function, each stored module was a
// SyntaxError and the loader re-requested its whole batch once per module.
TEST_F(LanguageGaps, FunctionToStringIsTheSourceText) {
    EXPECT_EQ(run("function decl(a, b) { return a + b; } r = decl.toString();"),
              "function decl(a, b) { return a + b; }");
    EXPECT_EQ(run("var f = function named(x) { return [x, '}']; }; r = f.toString();"),
              "function named(x) { return [x, '}']; }");
    EXPECT_EQ(run("var a = (x, y) => x * y; var b = async z => { await z; }; r = a + '|' + b;"),
              "(x, y) => x * y|async z => { await z; }");
    EXPECT_EQ(run("async function* g() { yield 1; } r = g.toString();"), "async function* g() { yield 1; }");
    EXPECT_EQ(run("var o = { m(x) { return x; }, get g() { return 1; } };"
                  "r = o.m + '|' + Object.getOwnPropertyDescriptor(o, 'g').get;"),
              "m(x) { return x; }|get g() { return 1; }");
    EXPECT_EQ(run("class A { constructor() { this.x = 1; } static s() { return 2; } } r = A + '|' + A.s;"),
              "class A { constructor() { this.x = 1; } static s() { return 2; } }|s() { return 2; }");
}

TEST_F(LanguageGaps, BuiltinAndBoundFunctionsReadAsNativeCode) {
    EXPECT_EQ(run("r = Math.max.toString();"), "function max() { [native code] }");
    EXPECT_EQ(run("function f() { return 1; } r = f.bind(null).toString().indexOf('[native code]') > 0;"), "true");
    // A name that is no property name is left out, as NativeFunction asks
    EXPECT_EQ(run("r = Object.getOwnPropertyDescriptor(RegExp, '$&').get.toString();"), "function () { [native code] }");
}

TEST_F(LanguageGaps, StoredDeclaratorEvaluatesAgain) {
    EXPECT_EQ(run("var got; var mw = { loader: { impl: function (d) { got = d()[0] + d()[2].css[0]; } } };"
                  "var declarator = function () { return ['mod', function ($) { 'use strict'; }, {css: ['.a{}']}]; };"
                  "(0, eval)('mw.loader.impl(' + declarator.toString() + ');'); r = got;"),
              "mod.a{}");
}

// An object whose prototype is an array inherits the array's length and,
// past it, Array.prototype (selector-set keeps its index list as
// Object.create(SelectorSet.prototype.indexes); GitHub's "e.slice is not a
// function")
TEST_F(LanguageGaps, ObjectCreateOfArrayInheritsArrayMembers) {
    EXPECT_EQ(run("var base = [1, 2]; base.default = 3; var o = Object.create(base);"
                  "r = [typeof o.slice, o.length, o.slice(0).concat(o.default).join('-'),"
                  "     'slice' in o, 'length' in o, 'slice' in [], 'call' in function () {}, 'nope' in []].join();"),
              "function,2,1-2-3,true,true,true,true,false");
    EXPECT_EQ(run("var g = Object.create(function f() {}); r = typeof g.call + ('call' in g);"), "functiontrue");
}

// super() binds this to the object a parent constructor returns (ECMA-262
// §13.3.7.1). The custom elements ES5 adapter replaces HTMLElement with a
// function returning Reflect.construct(HTMLElement, [], this.constructor)
TEST_F(LanguageGaps, SuperUsesTheObjectTheParentReturns) {
    EXPECT_EQ(run("function P() { return {k: 1}; }"
                  "class Q extends P { constructor() { super(); this.z = 2; } }"
                  "class R extends Q { f = 3; constructor() { super(); var self = () => this; this.same = self() === this; } }"
                  "var q = new Q(), x = new R();"
                  "r = [q.k, q.z, Object.getPrototypeOf(q) === Object.prototype, x.k, x.z, x.f, x.same].join();"),
              "1,2,true,1,2,3,true");
    EXPECT_EQ(run("class A { constructor() { this.a = 1; } } class B extends A { constructor() { super(); this.b = 2; } }"
                  "var b = new B(); r = [b.a, b.b, b instanceof B].join();"),
              "1,2,true");
}

// NamedEvaluation (ECMA-262 §8.4.5): an anonymous function or class takes
// the name of the binding, assignment target or property it is given to
TEST_F(LanguageGaps, AnonymousFunctionsTakeTheirBindingName) {
    EXPECT_EQ(run("var v = function () {}; let a = () => 1; const C = class {}; var w; w = function () {};"
                  "var o = { HTMLElement: function () {}, k: () => 1, m() {}, 'q x': class {} };"
                  "var named = function inner() {};"
                  "r = [v.name, a.name, C.name, w.name, o.HTMLElement.name, o.k.name, o.m.name, o['q x'].name, named.name].join();"),
              "v,a,C,w,HTMLElement,k,m,q x,inner");
    // Only a function's own name is bound inside it
    EXPECT_EQ(run("var f = function () { return typeof g; }; var g = 1; var h = function () { return typeof h; };"
                  "r = f() + h();"),
              "numberfunction");
}

// An accessor's name says how it is reached: `get x`, `set x`. A method keeps
// the plain key.
TEST_F(LanguageGaps, AccessorsAreNamedGetAndSet) {
    EXPECT_EQ(run("class C { get g() { return 1 } set g(v) {} static get s() { return 2 } }"
                  "var o = { get p() { return 1 }, set p(v) {}, m() {} };"
                  "var c = Object.getOwnPropertyDescriptor(C.prototype, 'g');"
                  "var e = Object.getOwnPropertyDescriptor(o, 'p');"
                  "r = [c.get.name, c.set.name, e.get.name, e.set.name, o.m.name,"
                  "     Object.getOwnPropertyDescriptor(C, 's').get.name].join(',');"),
              "get g,set g,get p,set p,m,get s");
}

TEST_F(LanguageGaps, ACatchParameterCanBeAPattern) {
    EXPECT_EQ(run("try { throw {message:'m',code:7} } catch ({message,code}) { r=message+':'+code }"),
              "m:7");
    EXPECT_EQ(run("try { throw [1,2,3] } catch ([a,,c]) { r=a+','+c }"), "1,3");
    EXPECT_EQ(run("try { throw {} } catch ({x = 'dflt'}) { r=x }"), "dflt");
    EXPECT_EQ(run("try { throw {a:{b:5}} } catch ({a:{b}}) { r=b }"), "5");
    EXPECT_EQ(run("try { throw [1,2,3] } catch ([h,...rest]) { r=h+'/'+rest.join('') }"), "1/23");
    // The binding stays inside the catch block
    EXPECT_EQ(run("var message='outer'; try { throw {message:'inner'} } catch ({message}) {}"
                  " r=message;"), "outer");
    // A pattern still runs the finally block, and an identifier still works
    EXPECT_EQ(run("try { try { throw {q:1} } catch ({q}) { r='q'+q } finally { r+=',fin' } }"
                  " catch (e) { r='outer' }"), "q1,fin");
    EXPECT_EQ(run("try { throw new Error('plain') } catch (e) { r=e.message }"), "plain");
}

TEST_F(LanguageGaps, ADefaultValueTakesItsBindingsName) {
    EXPECT_EQ(run("var [fn = function(){}] = []; r=fn.name;"), "fn");
    EXPECT_EQ(run("var [arrow = () => {}] = []; r=arrow.name;"), "arrow");
    EXPECT_EQ(run("var {cls = class {}} = {}; r=cls.name;"), "cls");
    EXPECT_EQ(run("var [gen = function*(){}] = []; r=gen.name;"), "gen");
    // The cover grammar: an assignment, not a declaration
    EXPECT_EQ(run("var cover; [cover = function(){}] = []; r=cover.name;"), "cover");
    EXPECT_EQ(run("var {nested: {deep = () => {}} = {}} = {}; r=deep.name;"), "deep");
    EXPECT_EQ(run("function f(cb = () => {}) { return cb.name } r=f();"), "cb");
    // A function that names itself keeps its own name
    EXPECT_EQ(run("var [kept = function keep(){}] = []; r=kept.name;"), "keep");
    // Only a plain default takes the name: this one is an expression's value
    EXPECT_EQ(run("var [paren = (0, function(){})] = []; r='['+paren.name+']';"), "[]");
    // A default that is not reached leaves the value alone
    EXPECT_EQ(run("var [given = function(){}] = [function named(){}]; r=given.name;"), "named");
}

// An array's elements and length are own properties (ChatGPT copies arrays by
// their descriptors)
TEST_F(LanguageGaps, ArraysDescribeTheirElementsAndLength) {
    EXPECT_EQ(run("r=JSON.stringify(Object.getOwnPropertyDescriptor([5],'0'));"),
              "{\"value\":5,\"writable\":true,\"enumerable\":true,\"configurable\":true}");
    EXPECT_EQ(run("r=JSON.stringify(Reflect.getOwnPropertyDescriptor([5],'length'));"),
              "{\"value\":1,\"writable\":true,\"enumerable\":false,\"configurable\":false}");
    EXPECT_EQ(run("var a=[1,2]; a.x=3; r=Reflect.ownKeys(a).join()+'|'+Object.getOwnPropertyNames(a).join()+'|'+Object.keys(a).join();"),
              "0,1,length,x|0,1,length,x|0,1,x");
    EXPECT_EQ(run("var c=Object.create(Array.prototype,Object.getOwnPropertyDescriptors([5,6])); r=c[1]+','+c.length;"), "6,2");
    EXPECT_EQ(run("var a=[1,2,3]; Object.defineProperty(a,'1',{value:9}); r=a.join()+a.length;"), "1,9,33");
    EXPECT_EQ(run("var a=[1,2,3]; Object.defineProperty(a,'length',{value:1}); r=a.join();"), "1");
    EXPECT_EQ(run("r=typeof Reflect.getOwnPropertyDescriptor({get x(){return 1}},'x').get;"), "function");
}

// Fluent UI marks its slots with symbols and copies them with spread: every
// Microsoft sign-in page lost the mark
TEST_F(LanguageGaps, CopiesKeepSymbolKeys) {
    const std::string o = "var s=Symbol('s'), t=Symbol('t'), u=Symbol('u'); var o={a:1,[s]:2,[t]:3};"
                          "Object.defineProperty(o,u,{value:4});";
    EXPECT_EQ(run(o + "var c={...o}; r=[c.a,c[s],c[t],c[u]].join();"), "1,2,3,");
    EXPECT_EQ(run(o + "var c=Object.assign({},o); r=[c.a,c[s],c[t],c[u]].join();"), "1,2,3,");
    EXPECT_EQ(run(o + "var {a,[s]:x,...c}=o; r=[x,c.a,c[s],c[t]].join();"), "2,,,3");
    EXPECT_EQ(run(o + "var c=Object.defineProperties({},{[s]:{value:9}}); r=c[s];"), "9");
    EXPECT_EQ(run(o + "var c=Object.create(null,Object.getOwnPropertyDescriptors(o)); r=[c[s],c[u]].join();"), "2,4");
    EXPECT_EQ(run(o + "Object.freeze(o); o[s]=7; r=o[s];"), "2");
}

// Babel asks Reflect.construct(Boolean, [], f) whether it works before it
// uses it for every derived class
TEST_F(LanguageGaps, BuiltinsConstructForAnotherNewTarget) {
    EXPECT_EQ(run("r=!Boolean.prototype.valueOf.call(Reflect.construct(Boolean,[],function(){}));"), "true");
    EXPECT_EQ(run("function N(){} r=Number.prototype.valueOf.call(Reflect.construct(Number,[5],N));"), "5");
    EXPECT_EQ(run("function N(){} r=Map.prototype.get.call(Reflect.construct(Map,[[[1,2]]],N),1);"), "2");
    EXPECT_EQ(run("function N(){} r=[Boolean,Number,String,Array,Date,Map,Set,Error,RegExp,Object,Int8Array].map(function(C){"
                  "return Reflect.construct(C,[],N) instanceof N ? '' : C.name}).join('');"), "");
    EXPECT_EQ(run("class B extends Boolean{}; class M extends Map{ x=1 }; class E extends Error{}; class A extends Array{};"
                  "class S extends String{}; var m=new M([[1,2]]), a=new A(); a.push(4);"
                  "r=[new B(true).valueOf(),new B() instanceof B,m.get(1),m.x,m instanceof M,new E('q').message,"
                  "new E('q') instanceof E,a.length,a instanceof A,new S('zz').length].join();"),
              "true,true,2,1,true,q,true,1,true,2");
}

TEST_F(LanguageGaps, StringObjectsOwnTheirLengthAndCharacters) {
    EXPECT_EQ(run("var s=new String('ab'); s.length=9; r=[s.length,s[1],Object.keys(s).join(''),typeof s,s+'!'].join();"),
              "2,b,01,object,ab!");
    EXPECT_EQ(run("r=[][Symbol.iterator].name.length>0 && !/@@/.test(String(Set.prototype[Symbol.iterator]));"), "true");
}

// Babel ends every class with Object.defineProperty(C, "prototype",
// {writable: false}), often before anything read the prototype
TEST_F(LanguageGaps, LockingAFunctionKeepsItsPrototype) {
    EXPECT_EQ(run("function A(){} Object.defineProperty(A,'prototype',{writable:false});"
                  "r=[typeof A.prototype, new A instanceof A, A.prototype.constructor===A].join();"),
              "object,true,true");
    EXPECT_EQ(run("function F(){} Object.freeze(F); r=[typeof F.prototype, new F instanceof F].join();"), "object,true");
    EXPECT_EQ(run("function H(){} var f=()=>1; r=[H.hasOwnProperty('prototype'),"
                  "Object.getOwnPropertyNames(function(){}).includes('prototype'),"
                  "'prototype' in function(){}, 'prototype' in f, f.hasOwnProperty('prototype')].join();"),
              "true,true,true,false,false");
}

TEST_F(LanguageGaps, MethodsAreNotConstructors) {
    EXPECT_EQ(run("class C { m(){} static s(){} get g(){return 1} *gen(){} } var o={k(){}};"
                  "function t(f){ try { new f; return 'made'; } catch (e) { return e.name; } }"
                  "o.k(); new C().m();"
                  "r=[t(new C().m),t(C.s),t(o.k),t(new C().gen),t(async function(){}),t(function(){}),t(C),"
                  "'prototype' in o.k,'prototype' in C.prototype.gen].join();"),
              "TypeError,TypeError,TypeError,TypeError,TypeError,made,made,false,true");
}

TEST_F(LanguageGaps, ProxyOnThePrototypeChain) {
    EXPECT_EQ(run("var V={a:1,m(){return this.a}}, o=Object.create(new Proxy(V,{get:(t,k)=>t[k],"
                  "set(t,k,v){t[k]=v;return true},has:(t,k)=>k in t}));"
                  "o.b=5; o[3]=7; r=[o.a,o.m(),'a' in o,V.b,V[3],Object.keys(o).length].join();"),
              "1,1,true,5,7,0");
    EXPECT_EQ(run("class A{static s(){return 'S'}} class B extends (new Proxy(A,{})){}"
                  "r=B.s()+(new B instanceof A);"), "Strue");
    EXPECT_EQ(run("var l; var o={set x(v){l=v+','+(this===q)}}, q={}; Reflect.set(o,'x',5,q); r=l;"), "5,true");
}

TEST_F(LanguageGaps, ArrayMethodsChangeProxiedArrays) {
    EXPECT_EQ(run("var a=[3,1,2], p=new Proxy(a,{}); p.push(9); p.sort(); p.shift(); p.unshift(0); p.splice(1,1);"
                  "p.reverse(); r=a.join()+JSON.stringify(p)+p.pop()+a.length;"), "9,3,0[9,3,0]02");
    EXPECT_EQ(run("var o={length:0}; Array.prototype.push.call(o,'a','b'); r=JSON.stringify(o);"),
              "{\"0\":\"a\",\"1\":\"b\",\"length\":2}");
}

TEST_F(LanguageGaps, EachTurnOfALetLoopHasItsOwnVariable) {
    EXPECT_EQ(run("var f=[]; for(let i=0;i<4;i++){ if(i==1) continue; f.push(()=>i); } r=f.map(g=>g()).join();"), "0,2,3");
    EXPECT_EQ(run("var f=[]; for(let i=0;i<6;i++){ f.push(()=>i); i++; } r=f.map(g=>g()).join();"), "1,3,5");
    EXPECT_EQ(run("var f=[]; a:for(let i=0;i<2;i++) for(let j=0;j<3;j++){ f.push(()=>i*10+j); if(j) continue a; }"
                  "r=f.map(g=>g()).join();"), "0,1,10,11");
}

TEST_F(LanguageGaps, YieldStarDelegates) {
    EXPECT_EQ(run("function* i(){ var x=yield 1; return x*2 } function* o(){ var v=yield* i(); yield* [v,5]; }"
                  "var g=o(); r=[g.next().value,g.next(4).value,g.next().value,g.next().done].join();"), "1,8,5,true");
    EXPECT_EQ(run("function* i(){ try{yield 1}catch(e){yield 'in '+e} } function* o(){ yield* i() }"
                  "var g=o(); g.next(); r=g.throw('X').value;"), "in X");
}

TEST_F(LanguageGaps, ReturnRunsFinallyAndLoopsCloseIterators) {
    EXPECT_EQ(run("var l=[]; function* g(){ try{ l.push(1+(yield 1)) }finally{ l.push('f') } }"
                  "var i=g(); i.next(); r=JSON.stringify(i.return(9))+l.join();"), "{\"value\":9,\"done\":true}f");
    EXPECT_EQ(run("var l=[]; var it={[Symbol.iterator]:()=>({next:()=>({value:1,done:false}),return(){l.push('c');return {}}})};"
                  "for(var x of it) break; try{ for(x of it) throw 'e' }catch(e){ l.push(e) }"
                  "(function(){ for(var y of it) return 5 })(); r=l.join();"), "c,c,e,c");
}

// An endless iterable that logs next() as n and return() as r
static const char* const kEndless =
    "var l=[]; function src(v){ return {[Symbol.iterator]:()=>({next(){ if(l.length>50) throw 'drained'; l.push('n');"
    " return {value:v,done:false}}, return(){ l.push('r'); return {}}})} }"
    "function thrown(f){ try{ f(); return 'none' }catch(e){ return e.name||String(e) } }";

TEST_F(LanguageGaps, ArrayPatternsTakeOnlyTheirValues) {
    const std::string endless = kEndless;
    EXPECT_EQ(run(endless + "{ const [a,,b]=src(1); r=l.join('')+a+b; }"), "nnnr11");
    EXPECT_EQ(run(endless + "var a,o={}; [a,o.x,o['y']]=src(2); r=l.join('')+a+o.x+o.y;"), "nnnr222");
    EXPECT_EQ(run(endless + "const []=src(1); r=l.join('');"), "r");
    EXPECT_EQ(run(endless + "class C{ *g([x]){ yield x+l.join('') } m([x]){ return x+l.join('') } static s([x]=src(3)){ return x } }"
                  "r=new C().g(src(1)).next().value; l=[]; r+=new C().m(src(2))+C.s();"), "1nr2nr3");
    EXPECT_EQ(run(endless + "for(const [x] of [src(4)]) r=x+l.join('');"), "4nr");
    // A source that ends is not closed, and is not asked again after its end
    EXPECT_EQ(run("var n=0,c=0; var s={[Symbol.iterator]:()=>({next(){ n++; return {done:n>1,value:7}}, return(){ c++; return {}}})};"
                  "var [a,b=8,d]=s; r=[a,b,d,n,c].join();"), "7,8,,2,0");
    EXPECT_EQ(run("var n=0,c=0; var s={[Symbol.iterator]:()=>({next(){ n++; return {done:n>4,value:n}}, return(){ c++; return {}}})};"
                  "var [a,...b]=s; r=JSON.stringify([a,b,n,c]);"), "[1,[2,3,4],5,0]");
}

TEST_F(LanguageGaps, ArrayPatternsCloseTheIteratorOnThrowAndReturn) {
    const std::string endless = kEndless;
    EXPECT_EQ(run(endless + "r=thrown(()=>{ const [a=(()=>{throw 'E'})()]=src(undefined) })+l.join('');"), "Enr");
    EXPECT_EQ(run(endless + "r=thrown(()=>{ var o={set x(v){throw 'S'}}; [o.x]=src(1) })+l.join('');"), "Snr");
    // The target is evaluated before a value is taken
    EXPECT_EQ(run(endless + "r=thrown(()=>{ [(()=>{throw 'T'})().x]=src(1) })+l.join('');"), "Tr");
    // return() out of a generator waiting inside the pattern
    EXPECT_EQ(run(endless + "function* g(){ const [a=yield 0]=src(undefined) } var i=g(); i.next();"
                  "r=i.return(5).value+l.join('');"), "5nr");
    EXPECT_EQ(run(endless + "function* g(){ var a; try{ [a=yield 0]=src(undefined) }finally{ l.push('f') } } var i=g(); i.next();"
                  "r=i.return(6).value+l.join('');"), "6nrf");
    // An error of next() does not close; one of return() is thrown
    EXPECT_EQ(run("var c=0; var s={[Symbol.iterator]:()=>({next(){throw 'N'}, return(){ c++ }})};"
                  "try{ var [a]=s }catch(e){ r=e+c }"), "N0");
    EXPECT_EQ(run("var s={[Symbol.iterator]:()=>({next:()=>({done:false}), return:()=>1})};"
                  "try{ var [a]=s }catch(e){ r=e.name }"), "TypeError");
}

TEST_F(LanguageGaps, DestructuringAssignmentIsItsSource) {
    EXPECT_EQ(run("var a,b,s=[1,2]; r=String(([a,b]=s)===s)+a+b;"), "true12");
    EXPECT_EQ(run("var a=1,b=2; [a,b]=[b,a]; r=''+a+b;"), "21");
}

TEST_F(LanguageGaps, CollectionConstructorsCloseTheIterator) {
    const std::string endless = kEndless;
    EXPECT_EQ(run(endless + "r=thrown(()=>new Map(src(1)))+l.join('');"), "TypeErrornr");
    EXPECT_EQ(run(endless + "r=thrown(()=>new WeakMap(src([1,2])))+l.join('');"), "TypeErrornr");
    EXPECT_EQ(run(endless + "r=thrown(()=>new WeakSet(src(1)))+l.join('');"), "TypeErrornr");
    EXPECT_EQ(run(endless + "var e=[1,2]; Object.defineProperty(e,1,{get(){throw 'G'}}); r=thrown(()=>new Map(src(e)))+l.join('');"), "Gnr");
    EXPECT_EQ(run(endless + "r=thrown(()=>Array.from(src(1),()=>{throw 'F'}))+l.join('');"), "Fnr");
    EXPECT_EQ(run(endless + "r=thrown(()=>Map.groupBy(src(1),()=>{throw 'K'}))+l.join('');"), "Knr");
    // The first error is the one thrown, not one of return()
    EXPECT_EQ(run("var s={[Symbol.iterator]:()=>({next:()=>({value:1,done:false}), return(){throw 'R'}})};"
                  "try{ new Map(s) }catch(e){ r=e.name }"), "TypeError");
}

TEST_F(LanguageGaps, CollectionConstructorsCallAReplacedAdder) {
    const std::string endless = kEndless;
    EXPECT_EQ(run(endless + "var add=Set.prototype.add; Set.prototype.add=()=>{throw 'A'};"
                  "r=thrown(()=>new Set(src(1)))+l.join(''); Set.prototype.add=add;"), "Anr");
    EXPECT_EQ(run(endless + "var set=Map.prototype.set; Map.prototype.set=function(k,v){ return set.call(this,k,v*2) };"
                  "r=new Map([[1,2]]).get(1); Map.prototype.set=1; r+=thrown(()=>new Map([]))+new Map().size; Map.prototype.set=set;"),
              "4TypeError0");
}

// run() drains the promise jobs, so r may be set from one
TEST_F(LanguageGaps, AsyncGeneratorsAnswerWithPromises) {
    EXPECT_EQ(run("async function* g(){} r=''+(g().next() instanceof Promise)+g();"), "true[object AsyncGenerator]");
    // Requests made at once are answered in order, and a yielded promise is awaited
    EXPECT_EQ(run("async function* g(){ var x=yield 1; yield Promise.resolve(x) }"
                  "var i=g(); Promise.all([i.next(),i.next(5),i.next(),i.next()])"
                  ".then(a=>r=a.map(o=>o.value+':'+o.done).join());"),
              "1:false,5:false,undefined:true,undefined:true");
    EXPECT_EQ(run("async function* g(){} g().next.call({}).catch(e=>r=e.name);"), "TypeError");
}

TEST_F(LanguageGaps, AsyncGeneratorReturnAndThrow) {
    EXPECT_EQ(run("var l=[]; async function* g(){ try{ yield 1 }finally{ await null; l.push('f') } }"
                  "(async()=>{ var i=g(); await i.next(); var o=await i.return(Promise.resolve(9));"
                  "r=l+':'+o.value+o.done })();"), "f:9true");
    EXPECT_EQ(run("async function* g(){ try{ yield 1 }catch(e){ yield 'c'+e } }"
                  "(async()=>{ var i=g(); await i.next(); r=(await i.throw(3)).value })();"), "c3");
    EXPECT_EQ(run("async function* g(){ yield 1 } var i=g(); i.throw(4).catch(e=>i.next().then(o=>r=e+':'+o.done));"), "4:true");
}

TEST_F(LanguageGaps, AsyncYieldStarPassesRequestsOn) {
    EXPECT_EQ(run("async function* a(){ try{ yield 1; yield 2 }finally{ yield 'f' } }"
                  "async function* g(){ yield* a() }"
                  "(async()=>{ var i=g(); await i.next(); var o=await i.return(8), p=await i.next();"
                  "r=[o.value,o.done,p.value,p.done].join() })();"), "f,false,,true");
    EXPECT_EQ(run("async function* g(){ return yield* [Promise.resolve(1),2] } var l=[];"
                  "(async()=>{ for await(const v of g()) l.push(v); r=l.join() })();"), "1,2");
}

TEST_F(LanguageGaps, ForAwaitAwaitsAndCloses) {
    const std::string source =
        "var n=0, it={[Symbol.asyncIterator]:()=>({next:()=>Promise.resolve({value:1,done:false}),"
        "return(){ return Promise.resolve().then(()=>{ n++; return {} }) }})};";
    EXPECT_EQ(run("var l=[]; (async()=>{ for await(const v of [Promise.resolve(5),6]) l.push(v); r=l.join() })();"), "5,6");
    EXPECT_EQ(run(source + "(async()=>{ for await(const v of it) break; r=n })();"), "1");
    EXPECT_EQ(run(source + "(async()=>{ for await(const v of it) return 7 })().then(v=>r=v+':'+n);"), "7:1");
    EXPECT_EQ(run(source + "(async()=>{ for await(const v of it) throw 7 })().catch(v=>r=v+':'+n);"), "7:1");
    EXPECT_EQ(run(source + "(async()=>{ o: for(;;){ for await(const v of it) break o } r=n })();"), "1");
    EXPECT_EQ(run("(async()=>{ for await(const v of [Promise.reject(4)]); })().catch(e=>r=e);"), "4");
}

TEST_F(LanguageGaps, GeneratorParametersRunAtTheCall) {
    EXPECT_EQ(run("try{ (function*(a=(()=>{throw 5})()){})(); r='no' }catch(e){ r=e }"), "5");
    EXPECT_EQ(run("try{ (async function*([a]){})(null); r='no' }catch(e){ r=e.name }"), "TypeError");
    EXPECT_EQ(run("var l=[]; function* g(a=l.push('p'),{b}={b:2}){ l.push('b'); yield a+b }"
                  "var i=g(); l.push('c'); r=i.next().value+l.join('');"), "3pcb");
    EXPECT_EQ(run("var i=(function*(a=1){ yield a })(); var o=i.return(3); r=o.value+''+o.done+i.next().done;"), "3truetrue");
}

TEST_F(LanguageGaps, ReturnClosesInnerLoopsBeforeOuterFinally) {
    const std::string source = "var l=[]; var it={[Symbol.iterator]:()=>({next:()=>({done:false}), return(){ l.push('c'); return {} }})};";
    EXPECT_EQ(run(source + "(function(){ try{ for(const v of it) return 1 }finally{ l.push('f') } })(); r=l.join('');"), "cf");
    EXPECT_EQ(run("var it={[Symbol.iterator]:()=>({next:()=>({done:false}), return(){ throw 6 }})};"
                  "r=(function(){ try{ for(const v of it) return 1 }catch(e){ return e } })();"), "6");
}

TEST_F(LanguageGaps, SlashAfterAContextualNameDivides) {
    // Minifiers name variables `of`: YouTube's script has concat(of/b.k), f(of/c.k)
    EXPECT_EQ(run("var of=8,k=2; r=[of/k, of/k/2].concat(of/k).join();"), "4,2,4");
    EXPECT_EQ(run("var let=8,k=2; r=[let/k,let/k].join();"), "4,4");
    EXPECT_EQ(run("r=''; for(var x of /a,b/.source.split(',')) r+=x;"), "ab");
    EXPECT_EQ(run("r=''; for(var x of/a,b/.source.split(',')) r+=x;"), "ab");
    // A keyword after a dot is a property's name
    EXPECT_EQ(run("var o={default:8,in:8,case:8,delete:8,return:8,typeof:8,of:8},k=2;"
                  "r=[o.default/k,o.in/k,o.case/k,o.delete/k,o.return/k,o.typeof/k,o.of/k,o?.new/k].join();"), "4,4,4,4,4,4,4,NaN");
    EXPECT_EQ(run("class A{ #n=8; half(k){ return [this.#n/k,this.#n/k].join() } } r=new A().half(2);"), "4,4");
}

// ECMA-262 6.2.5.6 PutValue: what sloppy code ignores is an error in strict code
TEST_F(LanguageGaps, StrictCodeReportsRefusedWrites) {
    EXPECT_EQ(run("r=(function(){'use strict'; try{ undeclaredName1=1; return 'no' }catch(e){ return e.name } })();"),
              "ReferenceError");
    EXPECT_EQ(run("var o=Object.freeze({a:1}); r=(function(){'use strict'; try{ o.a=2; return 'no' }catch(e){ return e.name } })();"),
              "TypeError");
    EXPECT_EQ(run("var g={get a(){return 1}}; r=(function(){'use strict'; try{ g.a=2; return 'no' }catch(e){ return e.name } })();"),
              "TypeError");
    EXPECT_EQ(run("var o=Object.freeze({a:1}); o.a=2; o.b=3; r=o.a+','+('b' in o);"),
              "1,false");
    EXPECT_EQ(run("r=(function(){'use strict'; try{ delete Object.freeze({a:1}).a; return 'no' }catch(e){ return e.name } })();"),
              "TypeError");
    EXPECT_EQ(run("r=(function(){'use strict'; try{ 'abc'.x=1; return 'no' }catch(e){ return e.name } })();"),
              "TypeError");
    EXPECT_EQ(run("r=(function(){'use strict'; var p=Object.create(Object.freeze({a:1})); try{ p.a=2; return 'no' }catch(e){ return e.name } })();"),
              "TypeError");
}

// CopyDataProperties defines: setters on the prototype do not run
TEST_F(LanguageGaps, SpreadAndRestDefineProperties) {
    EXPECT_EQ(run("var hit=0; Object.defineProperty(Object.prototype,'spreadProbe',{set(){hit++},configurable:true}); var o={...{spreadProbe:1}}; delete Object.prototype.spreadProbe; r=hit+','+o.spreadProbe;"),
              "0,1");
    EXPECT_EQ(run("var {length, ...rest}='ab'; r=length+JSON.stringify(rest);"),
              "2{\"0\":\"a\",\"1\":\"b\"}");
}

TEST_F(LanguageGaps, TheCallerOfAFunction) {
    EXPECT_EQ(run("function inner(){ return arguments.callee.caller } function outer(){ return inner() }"
                  " function strict(){ 'use strict'; return inner() }"
                  " r=[outer()===outer, inner.caller, strict(), outer.arguments].join();"),
              "true,,,");
    EXPECT_EQ(run("try{ (function(){ 'use strict' }).caller; r='no' }catch(e){ r=e.name }"), "TypeError");
}

TEST_F(LanguageGaps, SubclassesOfErrorsAreErrors) {
    EXPECT_EQ(run("r=[Error, TypeError, AggregateError, SuppressedError].map(function(P){"
                  " var o=new (class extends P{})([]); return Error.isError(o) && o instanceof P }).join();"),
              "true,true,true,true");
}

TEST_F(LanguageGaps, DeleteOfAName) {
    EXPECT_EQ(run("let dn3=1; r=[delete dn3, dn3].join();"),
              "false,1");
    EXPECT_EQ(run("globalThis.dn1=1; r=[delete dn1, typeof dn1, delete neverMade1].join();"),
              "true,undefined,true");
    EXPECT_EQ(run("var dn2=1; r=[delete dn2, dn2, (function(a){ return delete a })(1)].join();"),
              "false,1,false");
}

// eval(...) by that name runs in the scope of the call (19.2.1.1)
TEST_F(LanguageGaps, DirectEvalSeesTheCallersVariables) {
    EXPECT_EQ(run("r=(function(a){ let b=2; const c=3; return eval('a+b+c') })(1);"),
              "6");
    EXPECT_EQ(run("r=(function(a){ eval('a=5'); return a })(1);"),
              "5");
    EXPECT_EQ(run("r=(function(){ let n=0; eval('n++; n++'); return (function(){ return eval('n') })() })();"),
              "2");
    EXPECT_EQ(run("r=(function(){ return eval('this.k') }).call({k:7});"),
              "7");
    EXPECT_EQ(run("r=(function(){ return (()=>eval('arguments.length'))() })(1,2,3);"),
              "3");
    EXPECT_EQ(run("r=(function(){ try{ eval('late'); return 'no' }catch(e){ return e.name } let late=1 })();"),
              "ReferenceError");
    EXPECT_EQ(run("r=(function(){ const c=1; try{ eval('c=2'); return 'no' }catch(e){ return e.name+c } })();"),
              "TypeError1");
    EXPECT_EQ(run("r=(function(){ var fs=[]; for(let i=0;i<3;i++) fs.push(eval('()=>i')); return fs.map(f=>f()).join('') })();"),
              "012");
    EXPECT_EQ(run("r=(function(x){ return eval('eval(\"x+1\")') })(4);"),
              "5");
    EXPECT_EQ(run("r=(function(x){ with({y:2}) return eval('x+y') })(4);"),
              "6");
}

// 19.2.1.3 EvalDeclarationInstantiation: a sloppy eval's vars are the function's
TEST_F(LanguageGaps, DirectEvalDeclaresInTheCaller) {
    EXPECT_EQ(run("r=(function(){ eval('var q1=1; function h1(){ return q1+1 }'); return q1+','+h1() })()+typeof q1;"),
              "1,2undefined");
    EXPECT_EQ(run("r=(function(){ eval('var q2=1'); var g=function(){ return q2 }; eval('q2=9'); return g()+','+delete q2+','+typeof q2 })();"),
              "9,true,undefined");
    EXPECT_EQ(run("r=(function(){ var v=1; eval('var v=2'); return v })();"),
              "2");
    EXPECT_EQ(run("r=(function(){ 'use strict'; eval('var q3=1'); return typeof q3 })();"),
              "undefined");
    EXPECT_EQ(run("{ r=(function(){ eval('let q4=1; const q5=2; class Q6{}'); return typeof q4+typeof q5+typeof Q6 })(); }"),
              "undefinedundefinedundefined");
    EXPECT_EQ(run("r=(function(){ let v=1; { try{ eval('var v=2'); return 'no' }catch(e){ return e.name } } })();"),
              "SyntaxError");
    EXPECT_EQ(run("r=(function(){ eval('function rv(){ return this===undefined||this===globalThis }'); return rv() })();"),
              "true");
    EXPECT_EQ(run("r=(function(f=eval('var z=3; ()=>z')){ return f() })();"),
              "3");
}

// Any other way to call it is an indirect eval, and another function is itself
TEST_F(LanguageGaps, IndirectEvalIsGlobal) {
    EXPECT_EQ(run("var ie='global'; r=(function(){ var ie='local'; var e=eval; return [e('ie'),(0,eval)('ie'),eval?.('ie'),eval('ie')].join() })();"),
              "global,global,global,local");
    EXPECT_EQ(run("r=(function(eval){ return eval('1+1') })(s=>'own '+s);"),
              "own 1+1");
    EXPECT_EQ(run("r=(function(){ return eval(...['2+3'])+eval()+eval(6) })();"),
              "NaN");
}

TEST_F(LanguageGaps, StrictEvalSeesASloppyFunctionsThis) {
    EXPECT_EQ(run("r=(function(){ return eval('\"use strict\"; this')===globalThis })();"),
              "true");
    EXPECT_EQ(run("r=(function(){ return (()=>typeof eval('\"use strict\"; this'))() }).call(5);"),
              "object");
}

TEST_F(LanguageGaps, DirectEvalInClasses) {
    EXPECT_EQ(run("{ class B{ m(){ return 'b'+this.n } } class D extends B{ #p=4; n=1; m(){ return eval('super.m()+this.#p') } } r=new D().m(); }"),
              "b14");
    EXPECT_EQ(run("{ class B{ constructor(){ this.b=1 } } class D extends B{ constructor(){ eval('super()'); this.d=2 } } var o=new D; r=o.b+','+o.d; }"),
              "1,2");
    EXPECT_EQ(run("function F(){ return {t:eval('new.target===F')} } r=new F().t;"),
              "true");
    EXPECT_EQ(run("{ class C{ x=eval('typeof new.target') } r=new C().x; }"),
              "undefined");
}

TEST_F(LanguageGaps, NewTargetInArrows) {
    EXPECT_EQ(run("function F(){ this.t=(()=>(()=>new.target===F)())() } r=new F().t;"),
              "true");
    EXPECT_EQ(run("function G(){ var inner=function(){ return new.target }; this.t=(()=>new.target===G)()+','+inner() } r=new G().t;"),
              "true,undefined");
}

TEST_F(LanguageGaps, SuperInStaticInitializers) {
    EXPECT_EQ(run("{ class A{ static t=typeof super.call; static m(){ return typeof super.bind } } r=A.t+A.m(); }"),
              "functionfunction");
    EXPECT_EQ(run("{ class A{ static v=3; static f(){ return this.v } } class B extends A{ static v=5; static w=super.f(); static x=super.v; static { this.y=super.f()+1 } } r=[B.w,B.x,B.y].join(); }"),
              "5,3,6");
}

// super[key] keeps `this` for getters, and its parts are evaluated once
TEST_F(LanguageGaps, SuperPropertyReferences) {
    EXPECT_EQ(run("{ class A{ get g(){ return this.k } } class B extends A{ k=8; t(n){ return super[n] } } r=new B().t('g'); }"),
              "8");
    EXPECT_EQ(run("{ class A{} A.prototype.c=1; class B extends A{ up(){ var o=super.c++; return o+','+this.c+','+(++super.c) } } r=new B().up(); }"),
              "1,2,2");
    EXPECT_EQ(run("{ class A{} A.prototype.c=0; class B extends A{ t(){ super.c||=4; super.d?\?=5; return this.c+','+this.d } } r=new B().t(); }"),
              "4,5");
    EXPECT_EQ(run("{ var n=0; class A{} A.prototype.k=1; class B extends A{ t(){ super[(n++,'k')]+=2; return this.k } } r=new B().t()+','+n; }"),
              "3,1");
    EXPECT_EQ(run("{ class A{} class B extends A{ t(){ try{ delete super.x; return 'no' }catch(e){ return e.name } } } r=new B().t(); }"),
              "ReferenceError");
    EXPECT_EQ(run("{ class A{} class B extends A{ t(){ [super.x, super.y]=[1,2]; ({a:super.z}={a:3}); return [this.x,this.y,this.z].join() } } r=new B().t(); }"),
              "1,2,3");
}

// obj[key] op= value: one ToPropertyKey, after the check that obj has properties
TEST_F(LanguageGaps, PropertyKeysAreMadeOnce) {
    EXPECT_EQ(run("var n=0, k={toString(){ n++; return 'p' }}, o={p:1}; o[k]+=1; o[k]++; --o[k]; o[k]&&=7; r=o.p+','+n;"),
              "7,4");
    EXPECT_EQ(run("var n=0, k={toString(){ n++; return 'p' }}; try{ null[k]+=(n+=10); }catch(e){ r=e.name+n }"),
              "TypeError0");
    EXPECT_EQ(run("var s=''; var o={[{toString(){ s+='k'; return 'a' }}]:(s+='v',1)}; r=s+o.a;"),
              "kv1");
}

// 15.7.14: a computed name is evaluated with the class, in the order written
TEST_F(LanguageGaps, ComputedClassFieldNames) {
    EXPECT_EQ(run("{ var n=0; class A{ [(n++,'x')]=1 } new A; new A; r=n+','+new A().x; }"),
              "1,1");
    EXPECT_EQ(run("{ var s=''; class A{ [(s+='a','a')]=1; [(s+='b','b')](){} static [(s+='c','c')]=2 } r=s+A.c; }"),
              "abc2");
    EXPECT_EQ(run("var n=0; var A=class{ [(n++,'x')]=n }; r=[new A().x,new A().x,n].join();"),
              "1,1,1");
    EXPECT_EQ(run("try{ class A{ static ['prototype'](){} } r='no' }catch(e){ r=e.name }"),
              "TypeError");
}

// The class expression around a yield or await pauses with the function it is in
TEST_F(LanguageGaps, ClassExpressionsWithYieldAndAwait) {
    EXPECT_EQ(run("function* g(){ var C=class{ [yield 9]=1 }; return Object.keys(new C).join() } var i=g(); r=i.next().value; r+=i.next('k').value;"),
              "9k");
    EXPECT_EQ(run("function* g(){ var C=class X extends (yield 1){ [yield 2](){ return X===C } }; return C } var i=g(); r=''; r+=i.next().value; r+=i.next(Array).value; var K=i.next('m').value; r+=(new K) instanceof Array; r+=new K().m();"),
              "12truetrue");
    EXPECT_EQ(run("function* g(){ try{ var C=class X{ [yield 1](){} } }finally{ yield 'f' } } var i=g(); i.next(); r=i.return(5).value; var e=i.next(); r+=e.value+','+e.done;"),
              "f5,true");
    run("async function f(){ var C=class X extends (await new Promise(ok=>ok(Array))){}; return new C().length } var got='none'; f().then(v=>{ got=v });");
    EXPECT_EQ(run("r=got;"), "0");
}

// 15.7.14: the name inside the class is a binding of its own
TEST_F(LanguageGaps, AssigningTheClassNameLeavesTheClassItsOwn) {
    EXPECT_EQ(run("{ class C{ m(){ return C } } let D=C; C=null; r=new D().m()===D; }"),
              "true");
    EXPECT_EQ(run("class GlobalC{ m(){ return GlobalC } } var D=GlobalC; GlobalC=null; r=(new D().m()===D)+','+GlobalC;"),
              "true,null");
    EXPECT_EQ(run("{ class C{ static x=C.name; static{ this.y=C===this } } r=C.x+C.y; }"),
              "Ctrue");
}

TEST_F(LanguageGaps, ClassBindingInsideIsConstant) {
    EXPECT_EQ(run("{ class A{ static set(){ A=1 } } try{ A.set(); r='no' }catch(e){ r=e.name } A=2; r+=A; }"),
              "TypeError2");
    EXPECT_EQ(run("{ class A{} var before=A.prototype; A.prototype={}; r=A.prototype===before; }"),
              "true");
}

TEST_F(LanguageGaps, NamesFromComputedKeys) {
    EXPECT_EQ(run("var q=Symbol('q'); var o={[q]:function(){},['z'+1]:()=>1}; r=o[q].name+o.z1.name;"),
              "[q]z1");
    EXPECT_EQ(run("{ var k='m'; class A{ static [k+1]=function(){}; static #p=()=>1; static n(){ return A.#p.name } } r=A.m1.name+A.n(); }"),
              "m1#p");
    EXPECT_EQ(run("{ class A{ static name(){} } var o={['x'+1]:class{ static name(){ return 1 } }}; r=typeof o.x1.name; }"),
              "function");   // SetFunctionName comes before the class's own elements (15.7.14)
}

// Function.prototype.caller and .arguments: null for sloppy functions, as in browsers
TEST_F(LanguageGaps, RestrictedFunctionProperties) {
    EXPECT_EQ(run("function f(){} r=[f.caller,f.arguments,Object.hasOwn(f,'caller')].join();"),
              ",,false");
    EXPECT_EQ(run("function f(){ 'use strict' } r=''; for(var g of [f,()=>1,class{},f.bind()]) try{ g.caller; r+='no' }catch(e){ r+=e.name[0] }"),
              "TTTT");
}

TEST_F(LanguageGaps, LooseEqualityAndArithmeticConversions) {
    EXPECT_EQ(run("var h; var o={[Symbol.toPrimitive](x){ h=x; return 1 }}; r=(o==1)+h;"),
              "truedefault");
    EXPECT_EQ(run("r=[Object(0n)==0n, 0n==Object(0n), 1n==Object(0n)].join();"),
              "true,true,false");
    EXPECT_EQ(run("try{ r=''+Symbol() }catch(e){ r=e.name }"),
              "TypeError");
    EXPECT_EQ(run("var s=''; try{ ({valueOf(){ s+='l'; return Symbol() }})*({valueOf(){ s+='r'; return 1 }}) }catch(e){ s+=e.name } r=s;"),
              "lTypeError");
    EXPECT_EQ(run("r=['\\u{10000}'<'\\uFFFF','\\uE000'>'\\u{10FFFF}','\\u00e9'<'\\u0100'].join();"),
              "true,true,true");
}

// Annex B: f() = x parses in sloppy code; the call runs, then a ReferenceError
TEST_F(LanguageGaps, CallAsAnAssignmentTargetFailsWhenRun) {
    EXPECT_EQ(run("var n=0; function f(){ n++; return {} } r=''; for(var s of ['f()=n=9','f()+=1','f()++','for(f() in {a:1});']) try{ (0,eval)(s) }catch(e){ r+=e.name[0] } r+=n;"),
              "RRRR4");
}

TEST_F(LanguageGaps, ClassHeritageNeedsAPrototype) {
    EXPECT_EQ(run("try{ class A extends (function(){}).bind(){}; r='no' }catch(e){ r=e.name }"),
              "TypeError");
}
