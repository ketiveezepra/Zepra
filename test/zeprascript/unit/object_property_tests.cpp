// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

/**
 * @file object_property_tests.cpp
 * @brief Property descriptors and integrity levels (ECMA-262 10.1, 10.4, 10.5,
 *        20.1, 28.1): ordinary objects, arrays, functions, strings, proxies
 */

#include <gtest/gtest.h>

#include "runtime/execution/context.hpp"
#include "runtime/execution/global_object.hpp"
#include "runtime/execution/vm.hpp"

#include <string>

using namespace Zepra::Runtime;

namespace {

class ObjectProperties : public ::testing::Test {
protected:
    ObjectProperties() : context_(&vm_) {
        global_ = new GlobalObject(&context_);
        global_->initialize();
        global_->installInto(vm_);
    }

    // The value of `r` after running `source`, as a string. In the source,
    // d(o, k) is the property's attributes ("wec", "-e-", "" when absent) and
    // t(f) the name of the error f throws, or "ok".
    std::string run(const std::string& source) {
        static const std::string helpers =
            "var r;"
            "function d(o, k) { var p = Object.getOwnPropertyDescriptor(o, k); if (!p) return '';"
            " return ('get' in p ? 'a' : p.writable ? 'w' : '-') + (p.enumerable ? 'e' : '-') + (p.configurable ? 'c' : '-'); }"
            "function t(f) { try { f(); return 'ok'; } catch (e) { return e.constructor.name; } }\n";
        void* chunk = vm_.compile(helpers + source, "object_property_test");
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

TEST_F(ObjectProperties, DefineKeepsWhatTheDescriptorLeavesOut) {
    EXPECT_EQ(run("var o = {}; Object.defineProperty(o, 'a', {}); r = d(o, 'a') + o.a;"), "---undefined");
    EXPECT_EQ(run("var o = {a: 1}; Object.defineProperty(o, 'a', {enumerable: false}); r = d(o, 'a') + o.a;"), "w-c1");
    EXPECT_EQ(run("var o = {a: 1}; Object.defineProperty(o, 'a', {get: undefined}); r = d(o, 'a') + o.a;"), "aecundefined");
    EXPECT_EQ(run("var o = {get a() { return 1; }}; Object.defineProperty(o, 'a', {value: 2}); r = d(o, 'a') + o.a;"), "-ec2");
}

TEST_F(ObjectProperties, NonConfigurableRefusesChanges) {
    EXPECT_EQ(run("var o = {}; Object.defineProperty(o, 'a', {value: 1});"
                  "r = [t(() => Object.defineProperty(o, 'a', {value: 1})), t(() => Object.defineProperty(o, 'a', {value: 2})),"
                  " t(() => Object.defineProperty(o, 'a', {get() {}})), t(() => Object.defineProperty(o, 'a', {enumerable: true}))].join();"),
              "ok,TypeError,TypeError,TypeError");
    EXPECT_EQ(run("var o = {}; Object.defineProperty(o, 'n', {value: NaN}); Object.defineProperty(o, 'z', {value: 0});"
                  "r = t(() => Object.defineProperty(o, 'n', {value: NaN})) + t(() => Object.defineProperty(o, 'z', {value: -0}));"),
              "okTypeError");
    // Writable may still be turned off
    EXPECT_EQ(run("var o = {}; Object.defineProperty(o, 'a', {value: 1, writable: true});"
                  "Object.defineProperty(o, 'a', {value: 2, writable: false}); o.a = 3; r = d(o, 'a') + o.a;"), "---2");
}

TEST_F(ObjectProperties, DescriptorsAreReadAsObjects) {
    EXPECT_EQ(run("var log = []; var p = new Proxy({}, {has(t, k) { log.push(k); return false; }});"
                  "Object.defineProperty({}, 'a', p); r = log.join();"), "enumerable,configurable,value,writable,get,set");
    EXPECT_EQ(run("function D() {} D.prototype.value = 7; var o = Object.defineProperty({}, 'a', new D()); r = o.a;"), "7");
    EXPECT_EQ(run("var o = Object.defineProperty({}, 'a', {get value() { return 8; }}); r = o.a;"), "8");
    EXPECT_EQ(run("r = [t(() => Object.defineProperty({}, 'a', 1)), t(() => Object.defineProperty({}, 'a', {get: 1})),"
                  " t(() => Object.defineProperty({}, 'a', {get() {}, value: 1})), t(() => Object.defineProperty(1, 'a', {}))].join();"),
              "TypeError,TypeError,TypeError,TypeError");
    // Nothing is defined when any descriptor is invalid
    EXPECT_EQ(run("var o = {}; r = t(() => Object.defineProperties(o, {a: {value: 1}, b: 2})) + Object.keys(o).length + ('a' in o);"),
              "TypeError0false");
}

TEST_F(ObjectProperties, IndexPropertiesWithAttributes) {
    EXPECT_EQ(run("var a = [1, 2, 3]; Object.defineProperty(a, 1, {writable: false}); a[1] = 9; r = a[1] + d(a, 1) + a.length;"), "2-ec3");
    EXPECT_EQ(run("var a = [1]; Object.defineProperty(a, 3, {get() { return this.length; }, configurable: true});"
                  "r = a[3] + '/' + a.length + (2 in a) + (3 in a);"), "4/4falsetrue");
    EXPECT_EQ(run("var seen; var o = {}; Object.defineProperty(o, 0, {set(v) { seen = v; }, configurable: true});"
                  "o[0] = 5; r = seen + String(o[0]);"), "5undefined");
    EXPECT_EQ(run("var p = {}; Object.defineProperty(p, 2, {get() { return 'p' + this.x; }}); var o = Object.create(p); o.x = 1; r = o[2];"), "p1");
    // Back to ordinary attributes
    EXPECT_EQ(run("var a = [1]; Object.defineProperty(a, 0, {writable: false});"
                  "Object.defineProperty(a, 0, {writable: true}); a[0] = 4; r = a[0] + d(a, 0);"), "4wec");
    EXPECT_EQ(run("var o = {0: undefined}; r = (0 in o) + Object.keys(o).join() + d(o, 0); o[0] = 1; r += o[0]; delete o[0]; r += 0 in o;"),
              "true0wec1false");
}

TEST_F(ObjectProperties, HolesAndUndefinedElements) {
    EXPECT_EQ(run("r = [0 in [, 1], 0 in [undefined], Object.keys([undefined, , 1]).join(), Object.keys(Array(2)).length].join('/');"),
              "false/true/0,2/0");
    EXPECT_EQ(run("var a = Array(2); a[0] = undefined; r = (0 in a) + ',' + (1 in a); delete a[0]; r += ',' + (0 in a);"), "true,false,false");
    EXPECT_EQ(run("var a = []; a[2] = 1; r = (1 in a) + String(a.length);"), "false3");
}

TEST_F(ObjectProperties, ArrayLength) {
    EXPECT_EQ(run("var a = [1, 2, 3]; Object.defineProperty(a, 'length', {writable: false});"
                  "a.length = 1; a[3] = 4; r = a.length + d(a, 'length') + t(() => Object.defineProperty(a, 3, {value: 1}));"), "3---TypeError");
    // Shortening stops at an element that cannot be deleted
    EXPECT_EQ(run("var a = [1, 2, 3, 4]; Object.defineProperty(a, 1, {configurable: false});"
                  "r = t(() => Object.defineProperty(a, 'length', {value: 0})) + a.length; a.length = 0; r += a.length;"), "TypeError22");
    EXPECT_EQ(run("r = [t(() => Object.defineProperty([], 'length', {value: -1})), t(() => Object.defineProperty([], 'length', {value: 1.5})),"
                  " t(() => Object.defineProperty([], 'length', {get() {}})), t(() => Object.defineProperty([], 'length', {enumerable: true}))].join();"),
              "RangeError,RangeError,TypeError,TypeError");
}

TEST_F(ObjectProperties, FreezeAndSeal) {
    EXPECT_EQ(run("var a = Object.freeze([1, 2]); a[0] = 9; a[2] = 3; delete a[1]; a.length = 0;"
                  "r = a.join() + d(a, 0) + Object.isFrozen(a) + d(a, 'length');"), "1,2-e-true---");
    EXPECT_EQ(run("var a = Object.seal([1, 2]); a[0] = 9; delete a[1]; r = a.join() + d(a, 0) + Object.isSealed(a) + Object.isFrozen(a);"),
              "9,2we-truefalse");
    EXPECT_EQ(run("var s = Symbol(); var o = Object.freeze({a: 1, [s]: 2, get b() { return 3; }}); o.a = o[s] = 5;"
                  "r = [o.a, o[s], d(o, 'a'), d(o, s), d(o, 'b')].join();"), "1,2,-e-,-e-,ae-");
    EXPECT_EQ(run("class A { #x = 1; set(v) { this.#x = v; return this.#x; } } r = Object.freeze(new A()).set(5);"), "5");
    EXPECT_EQ(run("r = [Object.isFrozen(Object.preventExtensions({})), Object.isFrozen(Object.preventExtensions([])), Object.isFrozen(1),"
                  " Object.isFrozen({})].join();"), "true,false,true,false");
}

TEST_F(ObjectProperties, FunctionLengthAndName) {
    EXPECT_EQ(run("function f(a, b) {} r = d(f, 'length') + d(f, 'name') + d(f, 'prototype') + Object.getOwnPropertyNames(f).slice(0, 3);"),
              "--c--cw--length,name,prototype");
    EXPECT_EQ(run("function f(a) {} f.name = 'g'; r = f.name; delete f.name; delete f.length; r += '|' + f.name + f.hasOwnProperty('length');"),
              "f|undefinedfalse");
    EXPECT_EQ(run("function f(a) {} Object.defineProperty(f, 'name', {value: 'g'}); r = f.name + f.bind().name;"), "gbound g");
    EXPECT_EQ(run("class A { static name = 'x'; static length() { return 3; } } r = A.name + A.length();"), "x3");
    EXPECT_EQ(run("r = [Object.keys, parseInt, Reflect.get].map(f => t(() => Reflect.construct(Object, [], f)) + 'prototype' in f).join();"),
              "false,false,false");
    EXPECT_EQ(run("r = t(() => new Object.keys({})) + t(() => Reflect.construct(function () {}, [], parseInt));"), "TypeErrorTypeError");
}

TEST_F(ObjectProperties, Prototypes) {
    EXPECT_EQ(run("var a = Object.setPrototypeOf([1], null); r = Object.getPrototypeOf(a) + ',' + a.push + ',' + a[0];"), "null,undefined,1");
    EXPECT_EQ(run("var o = {}; var p = Object.create(o); r = t(() => Object.setPrototypeOf(o, p)) + Reflect.setPrototypeOf(o, p)"
                  " + t(() => Object.setPrototypeOf(Object.preventExtensions({}), {}));"), "TypeErrorfalseTypeError");
    EXPECT_EQ(run("var o = {}; o.__defineGetter__('x', () => 4); r = o.x + typeof o.__lookupGetter__('x') + typeof o.__lookupSetter__('x');"),
              "4functionundefined");
}

TEST_F(ObjectProperties, PrimitivesConvert) {
    EXPECT_EQ(run("r = [Object.keys('ab'), Object.entries('a').join(), 'ab'.hasOwnProperty(1), 'ab'.hasOwnProperty('length'),"
                  " Object.keys(1).length, t(() => Object.keys(null)), typeof Object.assign(1)].join('|');"), "0,1|0,a|true|true|0|TypeError|object");
    EXPECT_EQ(run("r = typeof Object(1n) + (Object(1n) + 1n) + Object.prototype.toString.call(1n);"), "object2[object BigInt]");
}

TEST_F(ObjectProperties, FromEntriesAndGroupBy) {
    EXPECT_EQ(run("r = JSON.stringify(Object.fromEntries(new Map([['a', 1], ['b', 2]])));"), "{\"a\":1,\"b\":2}");
    EXPECT_EQ(run("var g = Object.groupBy('abca', c => c); r = Object.getPrototypeOf(g) + JSON.stringify(g);"),
              "null{\"a\":[\"a\",\"a\"],\"b\":[\"b\"],\"c\":[\"c\"]}");
    // The iterator is closed when an entry is no object
    EXPECT_EQ(run("var closed = 0; var it = {[Symbol.iterator]() { return {next() { return {value: 1, done: false}; }, return() { closed++; return {}; }}; }};"
                  "r = t(() => Object.fromEntries(it)) + closed;"), "TypeError1");
}

TEST_F(ObjectProperties, GettersMayHideLaterKeys) {
    EXPECT_EQ(run("var o = {get a() { delete this.b; return 1; }, b: 2, c: 3}; r = Object.values(o).join();"), "1,3");
}

TEST_F(ObjectProperties, AssignThrowsWhenItCannotWrite) {
    EXPECT_EQ(run("r = [t(() => Object.assign(Object.freeze({a: 1}), {a: 2})), t(() => Object.assign(Object.preventExtensions({}), {a: 2})),"
                  " t(() => Object.assign(Object.freeze([1]), [2])), t(() => Object.assign(null, {}))].join();"),
              "TypeError,TypeError,TypeError,TypeError");
}

TEST_F(ObjectProperties, ProxyTraps) {
    EXPECT_EQ(run("var log = []; var h = new Proxy({}, {get(t, k) { log.push(k); }}); var p = new Proxy({a: 1}, h);"
                  "Object.keys(p); Object.getPrototypeOf(p); Object.isExtensible(p); Object.defineProperty(p, 'b', {value: 1}); 'a' in p; delete p.a;"
                  "r = log.join();"),
              "ownKeys,getOwnPropertyDescriptor,getPrototypeOf,isExtensible,defineProperty,has,deleteProperty");
    EXPECT_EQ(run("var t0 = Object.freeze({a: 1}); r = [t(() => new Proxy(t0, {get: () => 2}).a), t(() => 'a' in new Proxy(t0, {has: () => false})),"
                  " t(() => Object.keys(new Proxy(t0, {ownKeys: () => []}))), t(() => Object.getPrototypeOf(new Proxy(t0, {getPrototypeOf: () => null})))].join();"),
              "TypeError,TypeError,TypeError,TypeError");
    EXPECT_EQ(run("class A {} r = (new Proxy(new A(), {}) instanceof A) + ',' + Object.prototype.toString.call(new Proxy([], {}));"),
              "true,[object Array]");
}

TEST_F(ObjectProperties, ProxyCallAndConstruct) {
    EXPECT_EQ(run("function F(x) { this.x = x; } var P = new Proxy(F, {}); var o = new P(3); r = [o.x, o instanceof F, o instanceof P].join('');"),
              "3truetrue");
    EXPECT_EQ(run("var P = new Proxy(function () {}, {construct(t, a, n) { return {same: n === P, a: a}; }}); var o = new P(1, 2); r = o.same + o.a.join();"),
              "true1,2");
    EXPECT_EQ(run("var p = new Proxy(() => 1, {}); r = p() + t(() => new p()) + t(() => Proxy({}, {}));"), "1TypeErrorTypeError");
    EXPECT_EQ(run("class B { constructor() { this.b = 1; } } class C extends new Proxy(B, {}) { c = 2; } var o = new C(); r = [o.b + o.c, o instanceof C].join('');"),
              "3true");
}

TEST_F(ObjectProperties, ReflectAnswersInsteadOfThrowing) {
    EXPECT_EQ(run("var o = Object.freeze({a: 1}); r = [Reflect.set(o, 'a', 2), Reflect.defineProperty(o, 'b', {}), Reflect.deleteProperty(o, 'a'),"
                  " Reflect.has([], 'push'), Reflect.ownKeys([1]).join()].join('|');"), "false|false|false|true|0,length");
    // The set lands on the receiver
    EXPECT_EQ(run("var rcv = {}; r = Reflect.set({a: 1}, 'a', 5, rcv) + String(rcv.a);"), "true5");
    EXPECT_EQ(run("var target = {n: 1}; var p = new Proxy(target, {set(t, k, v, rc) { return Reflect.set(t, k, v, rc); }}); p.n = 2; p.m = 3;"
                  "r = target.n + target.m;"), "5");
}

// Holes are skipped by the callback methods unless a prototype or an accessor
// gives them a value
TEST_F(ObjectProperties, ArrayMethodsAndHoles) {
    EXPECT_EQ(run("var n = 0; [, 1, , 2].forEach(() => n++); r = n;"), "2");
    EXPECT_EQ(run("Array.prototype[0] = 7; r = [, 1].map(x => x).join(); delete Array.prototype[0];"), "7,1");
    EXPECT_EQ(run("var a = [0, 1, 2]; Object.defineProperty(a, 0, {get() { a.push(4); return 9; }}); r = a.toReversed().join();"), "2,1,9");
    EXPECT_EQ(run("var a = [0, 1, , , 1]; a.copyWithin(0, 1, 4); r = Object.keys(a).join();"), "0,4");
}

TEST_F(ObjectProperties, ArgumentsObject) {
    EXPECT_EQ(run("function f() { return Object.prototype.toString.call(arguments) + Array.isArray(arguments) + arguments.length; } r = f(1, 2);"),
              "[object Arguments]false2");
}

TEST_F(ObjectProperties, BuiltinLayout) {
    EXPECT_EQ(run("r = [d(Map, 'prototype'), d(Map.prototype, Symbol.toStringTag), d(Object, 'keys'), d(globalThis, 'NaN')].join('|');"),
              "---|--c|w-c|---");
    EXPECT_EQ(run("var T = Object.getPrototypeOf(Int8Array); r = T.name + (Object.getPrototypeOf(Int8Array.prototype) === T.prototype) + t(() => new T());"),
              "TypedArraytrueTypeError");
    EXPECT_EQ(run("class A {} r = [Function.prototype[Symbol.hasInstance].call(A, new A()), new A() instanceof A, A[Symbol.hasInstance]({})].join();"),
              "true,true,false");
    EXPECT_EQ(run("var s = Symbol('q'); var o = {[s]() {}, get ['g' + 1]() { return 1; }};"
                  "r = o[s].name + Object.getOwnPropertyDescriptor(o, 'g1').get.name;"), "[q]get g1");
}

// A typed array's elements never come from, or go to, its prototypes
TEST_F(ObjectProperties, TypedArrayElementsAreItsOwn) {
    EXPECT_EQ(run("var P = Object.getPrototypeOf(Int8Array).prototype; var hit = 0;"
                  "Object.defineProperty(P, 5, {get() { hit++; return 1; }, set() { hit++; }, configurable: true});"
                  "Object.defineProperty(P, '1.5', {get() { hit++; return 1; }, configurable: true});"
                  "var u = new Uint8Array(2); u[5] = 1; Reflect.set(u, '5', 1); Reflect.set(u, '1', 3);"
                  "r = [u[5], u['1.5'], u[1], hit].join(); delete P[5]; delete P['1.5'];"), ",,3,0");
}

TEST_F(ObjectProperties, StringObjectsAnswerFromTheirText) {
    EXPECT_EQ(run("var s = Object('a\u00e9c'); r = [s.length, s[1] === '\u00e9', '2' in s, 3 in s, 'length' in s, s.hasOwnProperty(0),"
                  " d(s, 0), d(s, 'length'), Object.keys(s).join(''), Object.getOwnPropertyNames(s).join('')].join();"),
              "3,true,true,false,true,true,-e-,---,012,012length");
    EXPECT_EQ(run("var s = Object('ab'); s[0] = 'x'; s.length = 9; s[3] = 'd'; s.k = 1; delete s[1];"
                  "r = [s[0], s[1], s.length, s[3], Reflect.set(s, 0, 'x'), Reflect.deleteProperty(s, 'length'), Reflect.ownKeys(s).join('')].join();"),
              "a,b,2,d,false,false,013lengthk");
    EXPECT_EQ(run("var s = Object('ab'); r = [t(() => Object.defineProperty(s, 0, {value: 'a'})), t(() => Object.defineProperty(s, 0, {value: 'x'})),"
                  " t(() => Object.defineProperty(s, 'length', {writable: true})), Object.isFrozen(Object.freeze(s)), Object.isFrozen(s)].join();"),
              "ok,TypeError,TypeError,true,true");
    EXPECT_EQ(run("var o = Object.create(Object('ab')); o[1] = 'x'; o[2] = 'y';"
                  "r = [o[0], o[1], o[2], o.length, 1 in o, Object.keys(o).join(), Object.entries({...Object('ab')}).join('|')].join('/');"),
              "a/b/y/2/true/2/0,a|1,b");
}

TEST_F(ObjectProperties, IndicesKeptByName) {
    EXPECT_EQ(run("var o = Object.seal({0: 1}); o[0] = undefined; r = [Object.isSealed(o), delete o[0], 0 in o, d(o, 0)].join();"),
              "true,false,true,we-");
    // Those the dense storage grows past are still found
    EXPECT_EQ(run("var o = {}; for (var i = 0; i < 300; i++) o[i] = i & 1 ? i : undefined; o[70000] = 'far'; o[70002] = 'b';"
                  "for (i = 300; i < 70010; i++) if (i % 70002 && i % 70000) o[i] = i;"
                  "r = [Object.keys(o).length, o[299], o[0], 0 in o, o[70000], o[70002], o[70001], o[70009]].join();"),
              "70010,299,,true,far,b,70001,70009");
    // An own undefined hides what a prototype has
    EXPECT_EQ(run("var p = Object.assign(Object.create(Array.prototype), {1: 77}); var a = Object.setPrototypeOf([3, , 2], p);"
                  "var before = a[1]; a[1] = undefined; r = [before, a[1], a['1'], a.hasOwnProperty(1)].join();"), "77,,,true");
}

TEST_F(ObjectProperties, SpreadSkipsGaps) {
    EXPECT_EQ(run("r = [Object.keys({...[1, , 3]}).join(), Object.keys({...new Array(3)}).length,"
                  " Object.values({...['a', 'b', 'c'], ...[, 'B']}).join(), 1 in {...[0, undefined]}].join('/');"), "0,2/0/a,B,c/true");
}

TEST_F(ObjectProperties, SettersThatArraysAndFunctionsInherit) {
    EXPECT_EQ(run("var m = Object.create(Array.prototype); m.push = () => 'patched'; var a = [1]; a.__proto__ = m;"
                  "r = [Object.getPrototypeOf(a) === m, a.push(2), a.length, Object.keys(a).join()].join();"), "true,patched,1,0");
    EXPECT_EQ(run("var f = function () {}; f.__proto__ = null; r = Object.getPrototypeOf(f) + typeof f.call;"), "nullundefined");
    EXPECT_EQ(run("var a = []; r = Reflect.set(a, '__proto__', null) + String(Object.getPrototypeOf(a));"), "truenull");
    EXPECT_EQ(run("var seen = []; Object.defineProperty(Function.prototype, 'zz', {set(v) { seen.push(v); }, configurable: true});"
                  "Object.defineProperty(Array.prototype, 'zz', {set(v) { seen.push(-v); }, configurable: true});"
                  "var f = () => 1; f.zz = 1; [].zz = 2; class A {} class B extends A {} B.zz = 3; var g = () => 1;"
                  "Object.defineProperty(g, 'zz', {value: 0, writable: true}); g.zz = 4;"
                  "delete Function.prototype.zz; delete Array.prototype.zz; r = seen.join() + '/' + g.zz + f.hasOwnProperty('zz');"),
              "1,-2,3/4false");
    // What is the object's own, stored or not
    EXPECT_EQ(run("var a = []; Object.defineProperty(a, '__proto__', {value: 1, writable: true}); a.__proto__ = 2;"
                  "function F() {} F.prototype = {x: 5}; a.push = 7; r = [a.__proto__, Object.getPrototypeOf(a) === Array.prototype, new F().x, a.push].join();"),
              "2,true,5,7");
}

TEST_F(ObjectProperties, NewTargetIsTheClassBeingBuilt) {
    EXPECT_EQ(run("class A { constructor() { if (new.target === A) throw new TypeError('abstract'); this.n = new.target.name; } }"
                  "class B extends new Proxy(A, {}) {} class C extends B { constructor() { (() => super())(); this.o = new.target.name; } }"
                  "class D extends A {} var c = new C(); r = [new B().n, c.n, c.o, c instanceof C, new D().n, t(() => new A())].join();"),
              "B,C,C,true,D,TypeError");
    EXPECT_EQ(run("var seen = [], shared = {}; var P = new Proxy(class {}, {construct(t, a, nt) { seen.push(nt.name, nt === P); return shared; }});"
                  "class E extends P { constructor() { super(); this.x = 1; } } var c = new E();"
                  "r = [seen.join(), c === shared, Object.getPrototypeOf(shared) === Object.prototype, shared.x].join();"), "E,false,true,true,1");
    EXPECT_EQ(run("function T() { this.n = new.target; } function N() {} var o = Reflect.construct(T, [], N); var F = T.bind(null);"
                  "r = [o.n === N, o instanceof N, new T().n === T, new F().n === T, Reflect.construct(F, []).n === T].join();"),
              "true,true,true,true,true");
}

TEST_F(ObjectProperties, SubclassesHaveTheirOwnName) {
    EXPECT_EQ(run("class A { constructor(a, b) {} } Object.getOwnPropertyNames(A); class B extends A {} class C extends new Proxy(A, {}) {}"
                  "B.name = 'x'; r = [B.name, B.length, C.name, C.prototype === A.prototype, d(B, 'name')].join();"), "B,0,C,false,--c");
}

TEST_F(ObjectProperties, ProxiesThatGoRoundThrow) {
    EXPECT_EQ(run("var o = {}; var p = new Proxy(o, {}); Object.setPrototypeOf(o, p);"
                  "r = [t(() => o.x), t(() => 'x' in o), t(() => { o.x = 1; })].join();"), "RangeError,RangeError,RangeError");
    EXPECT_EQ(run("var h = {}; Object.setPrototypeOf(h, new Proxy({}, h)); r = t(() => h.x);"), "RangeError");
    EXPECT_EQ(run("var p = {}, f = function () {}; for (var i = 0; i < 100000; i++) { p = new Proxy(p, {}); f = new Proxy(f, {}); }"
                  "r = [t(() => p.a), t(() => Object.keys(p)), t(() => new f())].join();"), "RangeError,RangeError,RangeError");
}

TEST_F(ObjectProperties, JsonRunsElementGetters) {
    EXPECT_EQ(run("var a = Object.defineProperty([1, , 3], 0, {get() { return 9; }, enumerable: true}); var plain = JSON.stringify(a);"
                  "r = plain + JSON.stringify([undefined, , 1]) + JSON.stringify(Object.setPrototypeOf([, 1], Object.assign(Object.create(Array.prototype), {0: 5})));"),
              "[9,null,3][null,null,1][5,1]");
}
