// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

/**
 * @file typed_array_tests.cpp
 * @brief ArrayBuffer and TypedArray: the C++ view API and the JS constructors
 */

#include <gtest/gtest.h>

#include "builtins/typed_array.hpp"
#include "runtime/execution/context.hpp"
#include "runtime/execution/global_object.hpp"
#include "runtime/execution/vm.hpp"

#include <cmath>
#include <cstring>
#include <string>

using namespace Zepra::Builtins;
using namespace Zepra::Runtime;

namespace {

// Runs `source` in a fresh VM and returns the global `r`
class TypedArrayScript : public ::testing::Test {
protected:
    TypedArrayScript() : context_(&vm_) {
        global_ = new GlobalObject(&context_);
        global_->initialize();
        global_->installInto(vm_);
    }

    Value run(const std::string& source) {
        void* chunk = vm_.compile("var r;\n" + source, "typed_array_test");
        EXPECT_NE(chunk, nullptr) << source;
        if (!chunk) return Value::undefined();
        ExecutionResult result = vm_.execute(static_cast<const Zepra::Bytecode::BytecodeChunk*>(chunk));
        EXPECT_EQ(result.status, ExecutionResult::Status::Success) << result.error;
        return vm_.getGlobal("r");
    }

    TypedArrayObject* typedArray(const Value& value) {
        return value.isObject() ? dynamic_cast<TypedArrayObject*>(value.asObject()) : nullptr;
    }

    VM vm_{nullptr};
    Context context_;
    GlobalObject* global_ = nullptr;
};

} // namespace

// =============================================================================
// C++ view API
// =============================================================================

TEST(TypedArrayView, IndexedAccessGoesThroughTheBuffer) {
    auto* buffer = new ArrayBufferObject(8);
    TypedArrayObject f32(buffer, TypedArrayType::Float32, 0, 2);
    Object& asObject = f32;

    EXPECT_TRUE(asObject.set(1u, Value::number(1.5)));
    float stored;
    std::memcpy(&stored, buffer->data() + 4, 4);
    EXPECT_EQ(stored, 1.5f);
    EXPECT_EQ(asObject.get(1u).asNumber(), 1.5);
    EXPECT_EQ(asObject.length(), 2u);
    EXPECT_TRUE(asObject.has(1u));
    EXPECT_FALSE(asObject.has(2u));

    // String keys that are indices land in the buffer too
    asObject.set(std::string("0"), Value::number(-2));
    EXPECT_EQ(asObject.get(std::string("0")).asNumber(), -2);
    EXPECT_EQ(asObject.get(std::string("length")).asNumber(), 2);

    // Out-of-range writes are ignored, reads are undefined
    asObject.set(5u, Value::number(9));
    EXPECT_TRUE(asObject.get(5u).isUndefined());
    EXPECT_EQ(buffer->byteLength(), 8u);
}

TEST(TypedArrayView, ConversionsFollowTheSpec) {
    auto* buffer = new ArrayBufferObject(16);
    TypedArrayObject i8(buffer, TypedArrayType::Int8, 0, 4);
    TypedArrayObject u8c(buffer, TypedArrayType::Uint8Clamped, 4, 4);
    TypedArrayObject u32(buffer, TypedArrayType::Uint32, 8, 2);

    i8.set(0u, Value::number(128));
    i8.set(1u, Value::number(-129));
    i8.set(2u, Value::number(NAN));
    i8.set(3u, Value::number(-1.9));
    EXPECT_EQ(i8.get(0u).asNumber(), -128);
    EXPECT_EQ(i8.get(1u).asNumber(), 127);
    EXPECT_EQ(i8.get(2u).asNumber(), 0);
    EXPECT_EQ(i8.get(3u).asNumber(), -1);

    u8c.set(0u, Value::number(300));
    u8c.set(1u, Value::number(-3));
    u8c.set(2u, Value::number(2.5));   // ties round to even
    u8c.set(3u, Value::number(3.5));
    EXPECT_EQ(u8c.get(0u).asNumber(), 255);
    EXPECT_EQ(u8c.get(1u).asNumber(), 0);
    EXPECT_EQ(u8c.get(2u).asNumber(), 2);
    EXPECT_EQ(u8c.get(3u).asNumber(), 4);

    u32.set(0u, Value::number(-1));
    u32.set(1u, Value::number(4294967296.0 + 7));
    EXPECT_EQ(u32.get(0u).asNumber(), 4294967295.0);
    EXPECT_EQ(u32.get(1u).asNumber(), 7);
}

TEST(TypedArrayView, SubarraySharesTheBuffer) {
    auto* buffer = new ArrayBufferObject(16);
    TypedArrayObject i32(buffer, TypedArrayType::Int32, 0, 4);
    TypedArrayObject* tail = i32.subarray(2, 4);
    ASSERT_NE(tail, nullptr);
    EXPECT_EQ(tail->length(), 2u);
    EXPECT_EQ(tail->byteOffset(), 8u);
    tail->set(0u, Value::number(42));
    EXPECT_EQ(i32.get(2u).asNumber(), 42);
}

TEST(TypedArrayView, ElementSizesAndNames) {
    EXPECT_EQ(bytesPerElement(TypedArrayType::Uint8Clamped), 1u);
    EXPECT_EQ(bytesPerElement(TypedArrayType::Int16), 2u);
    EXPECT_EQ(bytesPerElement(TypedArrayType::Float32), 4u);
    EXPECT_EQ(bytesPerElement(TypedArrayType::Float64), 8u);
    EXPECT_STREQ(typedArrayName(TypedArrayType::Uint8Clamped), "Uint8ClampedArray");
}

// A detached buffer still answers for the bytes that were counted for it: the
// heap takes them off its total when the cell is freed, not before
TEST(TypedArrayView, DetachedBufferKeepsItsCountedBytes) {
    auto* buffer = new ArrayBufferObject(std::vector<uint8_t>(64), 256);
    const size_t counted = buffer->gcOwnedBytes();
    EXPECT_GE(counted, 64u);
    ASSERT_TRUE(buffer->resize(200));
    const size_t grown = buffer->gcOwnedBytes();
    EXPECT_GE(grown, 200u);
    ASSERT_TRUE(buffer->resize(8));
    EXPECT_EQ(buffer->gcOwnedBytes(), grown);
    buffer->detach();
    EXPECT_TRUE(buffer->isDetached());
    EXPECT_EQ(buffer->byteLength(), 0u);
    EXPECT_EQ(buffer->gcOwnedBytes(), grown);
}

// =============================================================================
// JS constructors
// =============================================================================

TEST_F(TypedArrayScript, ConstructFromArray) {
    TypedArrayObject* ta = typedArray(run("r = new Float32Array([1, 2.5, -3]);"));
    ASSERT_NE(ta, nullptr);
    EXPECT_EQ(ta->type(), TypedArrayType::Float32);
    ASSERT_EQ(ta->length(), 3u);
    float values[3];
    std::memcpy(values, ta->data(), sizeof values);
    EXPECT_EQ(values[0], 1.0f);
    EXPECT_EQ(values[1], 2.5f);
    EXPECT_EQ(values[2], -3.0f);
}

TEST_F(TypedArrayScript, IndexAndLengthFromScript) {
    Value r = run("var a = new Uint16Array(3); a[0] = 7; a[2] = 70000; a[3] = 1;"
                  "r = a.length * 1000000 + a[0] * 1000 + (a[2] === 4464 ? 1 : 0) + (a[3] === undefined ? 10 : 0);");
    EXPECT_EQ(r.toNumber(), 3007011.0);
}

TEST_F(TypedArrayScript, ConstructFromIterableAndTypedArray) {
    Value r = run("var a = new Int32Array(new Set([4, 5, 6]));"
                  "var b = new Float64Array(a);"
                  "r = b.length === 3 && b[2] === 6 && b instanceof Float64Array && b.buffer !== a.buffer;");
    EXPECT_TRUE(r.isBoolean() && r.asBoolean());
}

// Empty copies: slice() past the end, a reversed range, an empty array, and
// a typed array made from an empty one. They copied 0 bytes from or to a
// null pointer (undefined behaviour; UBSan reported it on the beta sweep)
TEST_F(TypedArrayScript, EmptySliceAndCopy) {
    Value r = run("var a = new Uint8Array([1, 2, 3]);"
                  "var e = new Uint8Array(0);"
                  "r = a.slice(3).length === 0 && a.slice(2, 1).length === 0 && e.slice().length === 0 &&"
                  "    new Uint8Array(e).length === 0 && new Uint8Array(a.slice(5)).length === 0 &&"
                  "    a.slice(1).join() === '2,3';");
    EXPECT_TRUE(r.isBoolean() && r.asBoolean());
}

TEST_F(TypedArrayScript, ViewOfArrayBuffer) {
    TypedArrayObject* ta = typedArray(run("var buf = new ArrayBuffer(12); r = new Uint8ClampedArray(buf, 4);"
                                          "r[0] = 999;"));
    ASSERT_NE(ta, nullptr);
    EXPECT_EQ(ta->type(), TypedArrayType::Uint8Clamped);
    EXPECT_EQ(ta->length(), 8u);
    EXPECT_EQ(ta->byteOffset(), 4u);
    EXPECT_EQ(ta->buffer()->data()[4], 255);
}

TEST_F(TypedArrayScript, MisalignedViewThrowsRangeError) {
    Value r = run("try { new Float32Array(new ArrayBuffer(8), 2); r = 'no'; } catch (e) { r = e instanceof RangeError; }");
    EXPECT_TRUE(r.isBoolean() && r.asBoolean());
}

TEST_F(TypedArrayScript, ArrayMethodsOnTypedArrays) {
    Value r = run("var a = Uint8Array.of(3, 1, 2);"
                  "r = a.sort().join('-') + '|' + Array.from(a.map(function(x){ return x * 100; })).join();");
    EXPECT_EQ(r.toString(), "1-2-3|100,200,44");
}

// =============================================================================
// %TypedArray% (ECMA-262 23.2)
// =============================================================================

TEST_F(TypedArrayScript, ConstructorsShareOneIntrinsic) {
    Value r = run("var TA = Object.getPrototypeOf(Int8Array);"
                  "var names = ['Int8Array', 'Uint8Array', 'Uint8ClampedArray', 'Int16Array', 'Uint16Array', 'Int32Array',"
                  "             'Uint32Array', 'Float16Array', 'Float32Array', 'Float64Array', 'BigInt64Array', 'BigUint64Array'];"
                  "var ok = typeof TA === 'function' && TA.name === 'TypedArray' && TA.length === 0;"
                  "for (var i = 0; i < names.length; i++) {"
                  "  var C = globalThis[names[i]];"
                  "  ok = ok && typeof C === 'function' && Object.getPrototypeOf(C) === TA && C.length === 3 &&"
                  "       C.name === names[i] && Object.getPrototypeOf(C.prototype) === TA.prototype &&"
                  "       !Object.prototype.hasOwnProperty.call(C.prototype, 'length');"
                  "}"
                  "var threw = false; try { new TA(); } catch (e) { threw = e instanceof TypeError; }"
                  "r = ok && threw && typeof globalThis.TypedArray === 'undefined';");
    EXPECT_TRUE(r.isBoolean() && r.asBoolean());
}

TEST_F(TypedArrayScript, AccessorsLiveOnTheSharedPrototype) {
    Value r = run("var P = Object.getPrototypeOf(Int8Array.prototype);"
                  "var d = Object.getOwnPropertyDescriptor(P, 'length');"
                  "var tag = Object.getOwnPropertyDescriptor(P, Symbol.toStringTag);"
                  "var a = new Int16Array(new ArrayBuffer(8), 2, 3);"
                  "r = [typeof d.get, d.set, d.enumerable, d.configurable, d.get.name, a.length, a.byteLength, a.byteOffset,"
                  "     tag.get.call(a), tag.get.call({}), Object.prototype.toString.call(a),"
                  "     P.toString === Array.prototype.toString, P[Symbol.iterator] === P.values].join();");
    EXPECT_EQ(r.toString(), "function,,false,true,get length,3,6,2,Int16Array,,[object Int16Array],true,true");
}

TEST_F(TypedArrayScript, PropertyAttributesAndFunctionLengths) {
    Value r = run("var P = Object.getPrototypeOf(Int8Array.prototype);"
                  "var b = Object.getOwnPropertyDescriptor(Float64Array, 'BYTES_PER_ELEMENT');"
                  "var p = Object.getOwnPropertyDescriptor(Float64Array, 'prototype');"
                  "var m = Object.getOwnPropertyDescriptor(P, 'map');"
                  "r = [b.value, b.writable, b.enumerable, b.configurable, p.writable, p.configurable,"
                  "     m.writable, m.enumerable, m.configurable, P.set.length, P.subarray.length, P.copyWithin.length,"
                  "     P.fill.length, P.with.length, P.at.length, P.toSorted.length,"
                  "     Object.getPrototypeOf(Int8Array).from.length, Object.getPrototypeOf(Int8Array).of.length].join();");
    EXPECT_EQ(r.toString(), "8,false,false,false,false,false,true,false,true,1,2,2,1,2,1,1,1,0");
}

TEST_F(TypedArrayScript, NumericKeysAreElementsOrNothing) {
    Value r = run("var a = new Uint8Array([7, 8]);"
                  "a['1.5'] = 1; a['-0'] = 1; a[5] = 1; a.x = 9;"
                  "r = ['1.5' in a, '-0' in a, 5 in a, 1 in a, a['-0'], delete a[0], delete a[5], a.x,"
                  "     Reflect.ownKeys(a).join('/'), Reflect.defineProperty(a, '0', { value: 300 }), a[0],"
                  "     Reflect.defineProperty(a, '2', { value: 1 }), Reflect.defineProperty(a, '0', { get: function () {} })].join();");
    EXPECT_EQ(r.toString(), "false,false,false,true,,false,true,9,0/1/x,true,44,false,false");
}

TEST_F(TypedArrayScript, ConstructorConversions) {
    Value r = run("function kind(f) { try { f(); return 'ok'; } catch (e) { return e.constructor.name; } }"
                  "r = [kind(function () { new Uint8Array(-1); }), kind(function () { new Uint8Array(Symbol()); }),"
                  "     kind(function () { Uint8Array(1); }), new Uint8Array('3').length, new Uint8Array(2.9).length,"
                  "     new Uint8Array({ length: 2, 0: 5, 1: 6 }).join('/'), new Uint8ClampedArray([1.5, 2.5, -4, 999]).join('/'),"
                  "     new Float16Array([1.5, 65520])[1], new Float32Array(new Float64Array([0.1]))[0] === Math.fround(0.1),"
                  "     kind(function () { new BigInt64Array([1]); }), kind(function () { new Uint8Array(new BigInt64Array(1)); }),"
                  "     new BigUint64Array([-1n])[0] === 18446744073709551615n, new BigInt64Array(new BigUint64Array([2n ** 63n]))[0],"
                  "     kind(function () { new Int16Array(new ArrayBuffer(3)); }),"
                  "     kind(function () { new Int16Array(new ArrayBuffer(4), 0, 3); })].join();");
    EXPECT_EQ(r.toString(),
              "RangeError,TypeError,TypeError,3,2,5/6,2/2/0/255,Infinity,true,TypeError,TypeError,true,-9223372036854775808,"
              "RangeError,RangeError");
}

// An array is read through %ArrayIteratorPrototype%.next, also one a script replaced
TEST_F(TypedArrayScript, ConstructorUsesAReplacedArrayIteratorNext) {
    Value r = run("var proto = Object.getPrototypeOf([][Symbol.iterator]()); var original = proto.next;"
                  "var left = [3, 2, 1];"
                  "proto.next = function () { var done = left.length === 0; return { value: left.pop(), done: done }; };"
                  "var a, b;"
                  "try { a = new Uint8Array([9]); left = [6, 5]; b = Int16Array.from([9, 9, 9]); } finally { proto.next = original; }"
                  "r = a.join('/') + '|' + b.join('/') + '|' + new Uint8Array([7, 8]).join('/');");
    EXPECT_EQ(r.toString(), "1/2/3|5/6|7/8");
}

// Reflect.construct with another newTarget: the array is of the constructor's
// kind and inherits from newTarget.prototype, for every element type
TEST_F(TypedArrayScript, ConstructWithAnotherNewTarget) {
    Value r = run("var names = ['Int8Array', 'Uint8Array', 'Uint8ClampedArray', 'Int16Array', 'Uint16Array', 'Int32Array',"
                  "             'Uint32Array', 'Float16Array', 'Float32Array', 'Float64Array', 'BigInt64Array', 'BigUint64Array'];"
                  "var tag = Object.getOwnPropertyDescriptor(Object.getPrototypeOf(Int8Array.prototype), Symbol.toStringTag).get;"
                  "var bad = [];"
                  "for (var i = 0; i < names.length; i++) {"
                  "  var x; try { x = Reflect.construct(globalThis[names[i]], [2], Object); } catch (e) { bad.push(names[i] + ' threw'); continue; }"
                  "  if (Object.getPrototypeOf(x) !== Object.prototype || tag.call(x) !== names[i]) bad.push(names[i]);"
                  "}"
                  "r = bad.join();");
    EXPECT_EQ(r.toString(), "");
}

// copyWithin whose argument shrinks the array copies what still fits
// (test262 TypedArray/prototype/copyWithin/coerced-target-start-end-shrink)
TEST_F(TypedArrayScript, CopyWithinAfterTheArrayShrank) {
    Value r = run("function make() { var b = new ArrayBuffer(4, { maxByteLength: 8 }); var t = new Uint8Array(b); t.set([0, 1, 2, 3]); return t; }"
                  "function shrink(t) { return { valueOf: function () { t.buffer.resize(3); return 2; } }; }"
                  "var f = make(); f.copyWithin(shrink(f), 0);"
                  "var k = make(); k.copyWithin(0, shrink(k));"
                  "var o = make(); o.copyWithin(shrink(o), 1);"
                  "r = [f.join('/'), k.join('/'), o.join('/')].join();");
    EXPECT_EQ(r.toString(), "0/1/0,2/1/2,0/1/1");
}

TEST_F(TypedArrayScript, FromAndOf) {
    Value r = run("var a = Int8Array.from([1, 2, 3], function (x, i) { return x * 10 + i + this.k; }, { k: 100 });"
                  "var b = Uint8Array.from({ length: 2, 0: 4, 1: 5 });"
                  "var c = Float64Array.of(1, 'x', 3);"
                  "var threw = false; try { Object.getPrototypeOf(Int8Array).from.call({}, []); } catch (e) { threw = e instanceof TypeError; }"
                  "r = [a.join('/'), a instanceof Int8Array, b.join('/'), c.join('/'), threw, Uint16Array.from('12').join('/')].join();");
    EXPECT_EQ(r.toString(), "110/121/-124,true,4/5,1/NaN/3,true,1/2");
}

TEST_F(TypedArrayScript, PrototypeMethods) {
    Value r = run("var a = new Int16Array([5, 1, 4, 1, 3]);"
                  "r = [a.at(-1), a.at(9), a.indexOf(1), a.lastIndexOf(1), a.includes(4), a.includes(4, 3),"
                  "     a.find(function (x) { return x > 3; }), a.findIndex(function (x) { return x > 9; }),"
                  "     a.findLast(function (x) { return x < 4; }), a.findLastIndex(function (x) { return x === 1; }),"
                  "     a.every(function (x) { return x > 0; }), a.some(function (x) { return x > 4; }),"
                  "     a.reduce(function (s, x) { return s + x; }), a.reduceRight(function (s, x) { return s + '' + x; }),"
                  "     a.filter(function (x) { return x !== 1; }).join(''), a.slice(1, -1).join(''), a.toReversed().join(''),"
                  "     a.toSorted().join(''), a.with(0, 9).join(''), a.join(''),"
                  "     new Int16Array(a).copyWithin(0, 3).join(''), new Int16Array(a).fill(7, 1, 3).join(''),"
                  "     new Int16Array(a).reverse().join(''), new Int16Array(a).sort(function (x, y) { return y - x; }).join(''),"
                  "     Array.from(a.keys()).join(''), Array.from(a.entries())[1].join(':'), [...a].join('')].join();");
    EXPECT_EQ(r.toString(),
              "3,,1,3,true,false,5,-1,3,3,true,true,14,31415,543,141,31415,11345,91413,51413,13413,57713,31415,54311,"
              "01234,1:1,51413");
}

TEST_F(TypedArrayScript, SortOrdersNegativeZeroAndNaN) {
    Value r = run("var a = new Float64Array([NaN, 0, -0, -Infinity, 3]).sort();"
                  "var b = new BigInt64Array([3n, -1n, 2n]).sort();"
                  "var threw = false; try { a.sort(1); } catch (e) { threw = e instanceof TypeError; }"
                  "r = [a[0], Object.is(a[1], -0), Object.is(a[2], 0), a[3], a[4], b.join('/'), threw].join();");
    EXPECT_EQ(r.toString(), "-Infinity,true,true,3,NaN,-1/2/3,true");
}

TEST_F(TypedArrayScript, SetCopiesFromArraysAndTypedArrays) {
    Value r = run("function kind(f) { try { f(); return 'ok'; } catch (e) { return e.constructor.name; } }"
                  "var a = new Uint8Array(6); a.set([1, 2, 3], 1); a.set(new Int16Array([257, -1]), 4);"
                  "var o = new Uint8Array([1, 2, 3, 4]); o.set(o.subarray(0, 3), 1);"
                  "var w = new Uint16Array(new ArrayBuffer(4)); var bytes = new Uint8Array(w.buffer); bytes.set([1, 2, 3, 4]);"
                  "w.set(bytes.subarray(0, 2));"
                  "r = [a.join('/'), o.join('/'), w.join('/'), kind(function () { a.set([1], 6); }), kind(function () { a.set([1], -1); }),"
                  "     kind(function () { a.set(new BigInt64Array(1)); }), kind(function () { a.set(null); })].join();");
    EXPECT_EQ(r.toString(), "0/1/2/3/1/255,1/1/2/3,1/2,RangeError,RangeError,TypeError,TypeError");
}

TEST_F(TypedArrayScript, SpeciesDecidesTheResult) {
    Value r = run("class Mine extends Uint8Array {}"
                  "var m = new Mine([1, 2, 3, 4]);"
                  "var s = m.slice(1), f = m.filter(function () { return true; }), p = m.map(function (x) { return x; }), u = m.subarray(2);"
                  "var plain = new Uint8Array([1, 2, 3]);"
                  "plain.constructor = { [Symbol.species]: Int16Array };"
                  "var other = plain.map(function (x) { return x * 100; });"
                  "var big = new Uint8Array(1); big.constructor = { [Symbol.species]: BigInt64Array };"
                  "var threw = false; try { big.slice(); } catch (e) { threw = e instanceof TypeError; }"
                  "r = [s instanceof Mine, f instanceof Mine, p instanceof Mine, u instanceof Mine, u.buffer === m.buffer, u.byteOffset,"
                  "     other instanceof Int16Array, other.join('/'), threw, m.toSorted() instanceof Mine,"
                  "     Object.getPrototypeOf(m.toSorted()) === Uint8Array.prototype].join();");
    EXPECT_EQ(r.toString(), "true,true,true,true,true,2,true,100/200/300,true,false,true");
}

// =============================================================================
// ArrayBuffer (ECMA-262 25.1)
// =============================================================================

TEST_F(TypedArrayScript, ResizableBufferAndLengthTrackingViews) {
    Value r = run("var buf = new ArrayBuffer(4, { maxByteLength: 8 });"
                  "var tracking = new Uint8Array(buf, 1), fixed = new Uint8Array(buf, 0, 4), view = new DataView(buf);"
                  "var out = [buf.resizable, buf.maxByteLength, tracking.length, fixed.length, view.byteLength];"
                  "buf.resize(8); out.push(buf.byteLength, tracking.length, fixed.length, view.byteLength);"
                  "buf.resize(2); out.push(tracking.length, fixed.length, fixed.byteLength, fixed.byteOffset, fixed[0], 0 in fixed);"
                  "var threw = ''; try { fixed.fill(1); } catch (e) { threw = e.constructor.name; }"
                  "try { buf.resize(9); } catch (e) { threw += '/' + e.constructor.name; }"
                  "try { new ArrayBuffer(4).resize(2); } catch (e) { threw += '/' + e.constructor.name; }"
                  "try { new ArrayBuffer(9, { maxByteLength: 8 }); } catch (e) { threw += '/' + e.constructor.name; }"
                  "out.push(threw, new ArrayBuffer(3).resizable, new ArrayBuffer(3).maxByteLength);"
                  "r = out.join();");
    EXPECT_EQ(r.toString(), "true,8,3,4,4,8,7,4,8,1,0,0,0,,false,TypeError/RangeError/TypeError/RangeError,false,3");
}

TEST_F(TypedArrayScript, TransferDetachesTheBuffer) {
    Value r = run("var buf = new ArrayBuffer(4, { maxByteLength: 8 }); var a = new Uint8Array(buf); a[0] = 9;"
                  "var moved = buf.transfer(6), fixed = moved.transferToFixedLength();"
                  "var threw = ''; try { a.at(0); } catch (e) { threw = e.constructor.name; }"
                  "try { buf.slice(); } catch (e) { threw += '/' + e.constructor.name; }"
                  "try { new Uint8Array(buf); } catch (e) { threw += '/' + e.constructor.name; }"
                  "r = [buf.detached, buf.byteLength, a.length, a.byteLength, a.byteOffset, a[0], moved.detached, moved.resizable,"
                  "     fixed.byteLength, fixed.resizable, new Uint8Array(fixed)[0], threw, ArrayBuffer.isView(a),"
                  "     ArrayBuffer.isView(new DataView(fixed)), ArrayBuffer.isView(fixed)].join();");
    EXPECT_EQ(r.toString(), "true,0,0,0,0,,true,true,6,false,9,TypeError/TypeError/TypeError,true,true,false");
}

// The base64 and hex methods of Uint8Array throw for an array whose buffer is
// gone, also when reading their options is what detached it
TEST_F(TypedArrayScript, Uint8ArrayTextOnADetachedBuffer) {
    Value r = run("function kind(f) { try { f(); return 'ok'; } catch (e) { return e.constructor.name; } }"
                  "var u = new Uint8Array([1, 2]); u.buffer.transfer();"
                  "var v = new Uint8Array(4), w = new Uint8Array(4);"
                  "var options = function (a) { return { get alphabet() { a.buffer.transfer(); return 'base64'; } }; };"
                  "r = [kind(function () { u.toHex(); }), kind(function () { u.toBase64(); }),"
                  "     kind(function () { u.setFromHex('00'); }), kind(function () { u.setFromBase64('AA=='); }),"
                  "     kind(function () { v.setFromBase64('AAAA', options(v)); }), kind(function () { w.toBase64(options(w)); }),"
                  "     new Uint8Array([255, 1]).toHex(), kind(function () { new Uint8Array(2).setFromHex('0a0b'); })].join();");
    EXPECT_EQ(r.toString(), "TypeError,TypeError,TypeError,TypeError,TypeError,TypeError,ff01,ok");
}

TEST_F(TypedArrayScript, ArrayBufferSliceUsesSpecies) {
    Value r = run("var buf = new Uint8Array([1, 2, 3, 4]).buffer;"
                  "class Mine extends ArrayBuffer {}"
                  "var mine = new Mine(4); new Uint8Array(mine).set([5, 6, 7, 8]);"
                  "var cut = mine.slice(1, -1);"
                  "var bad = new ArrayBuffer(4); bad.constructor = { [Symbol.species]: function () { return {}; } };"
                  "var threw = false; try { bad.slice(); } catch (e) { threw = e instanceof TypeError; }"
                  "r = [new Uint8Array(buf.slice(-3, 3)).join('/'), cut instanceof Mine, new Uint8Array(cut).join('/'), threw,"
                  "     Object.getOwnPropertyDescriptor(ArrayBuffer, Symbol.species).get.call(7)].join();");
    EXPECT_EQ(r.toString(), "2/3,true,6/7,true,7");
}

// =============================================================================
// DataView (ECMA-262 25.3) and Atomics (25.4)
// =============================================================================

TEST_F(TypedArrayScript, DataViewReadsAndWritesEveryType) {
    Value r = run("var v = new DataView(new ArrayBuffer(16), 4, 8);"
                  "v.setUint16(0, 0x1234); var be = v.getUint8(0) + ':' + v.getUint8(1) + ':' + v.getUint16(0, true);"
                  "v.setInt32(0, -2, true); var le = v.getInt32(0, true) + ':' + v.getUint32(0, true);"
                  "v.setFloat64(0, 0.1); var f64 = v.getFloat64(0) === 0.1;"
                  "v.setFloat32(0, 1.5); var f32 = v.getFloat32(0);"
                  "v.setFloat16(0, 1.337); var f16 = v.getFloat16(0);"
                  "v.setBigInt64(0, -5n); var big = v.getBigInt64(0) + ':' + (v.getBigUint64(0) === 2n ** 64n - 5n);"
                  "v.setInt8(7, 200); var i8 = v.getInt8(7);"
                  "function kind(f) { try { f(); return 'ok'; } catch (e) { return e.constructor.name; } }"
                  "r = [be, le, f64, f32, f16, big, i8, v.byteOffset, v.byteLength, kind(function () { v.getUint16(7); }),"
                  "     kind(function () { v.getInt8(-1); }), kind(function () { v.setBigInt64(0, 1); }),"
                  "     kind(function () { v.setInt8(0, 1n); }), kind(function () { DataView(new ArrayBuffer(1)); }),"
                  "     kind(function () { new DataView({}); }), kind(function () { new DataView(new ArrayBuffer(2), 3); }),"
                  "     v.getInt8.length, v.setInt8.length, Object.prototype.toString.call(v)].join();");
    EXPECT_EQ(r.toString(),
              "18:52:13330,-2:4294967294,true,1.5,1.3369140625,-5:true,-56,4,8,RangeError,RangeError,TypeError,TypeError,"
              "TypeError,TypeError,RangeError,1,2,[object DataView]");
}

// The length is checked against the buffer as it was before the conversion,
// then the buffer is looked at again (25.3.2.1 steps 8 to 13)
TEST_F(TypedArrayScript, DataViewLengthConversionDetachesTheBuffer) {
    Value r = run("function kind(n) {"
                  "  var b = new ArrayBuffer(8);"
                  "  try { new DataView(b, 0, { valueOf: function () { b.transfer(); return n; } }); return 'ok'; }"
                  "  catch (e) { return e.constructor.name; }"
                  "}"
                  "r = kind(9) + ',' + kind(4);");
    EXPECT_EQ(r.toString(), "RangeError,TypeError");
}

TEST_F(TypedArrayScript, DataViewOnAResizableBuffer) {
    Value r = run("var buf = new ArrayBuffer(8, { maxByteLength: 16 });"
                  "var tracking = new DataView(buf, 2), fixed = new DataView(buf, 2, 6);"
                  "var out = [tracking.byteLength, fixed.byteLength];"
                  "buf.resize(12); out.push(tracking.byteLength, fixed.byteLength);"
                  "buf.resize(4); out.push(tracking.byteLength);"
                  "function kind(f) { try { f(); return 'ok'; } catch (e) { return e.constructor.name; } }"
                  "out.push(kind(function () { fixed.byteLength; }), kind(function () { fixed.byteOffset; }),"
                  "         kind(function () { fixed.getInt8(0); }), kind(function () { tracking.getInt8(1); }),"
                  "         kind(function () { tracking.getInt8(2); }));"
                  "r = out.join();");
    EXPECT_EQ(r.toString(), "6,6,10,6,2,TypeError,TypeError,TypeError,ok,RangeError");
}

TEST_F(TypedArrayScript, AtomicsOnUnsharedBuffers) {
    Value r = run("var a = new Int32Array([5, 0]);"
                  "function kind(f) { try { f(); return 'ok'; } catch (e) { return e.constructor.name; } }"
                  "var out = [Atomics.add(a, 0, 3), Atomics.sub(a, 0, 1), Atomics.and(a, 0, 6), Atomics.or(a, 0, 8), Atomics.xor(a, 0, 1),"
                  "           Atomics.exchange(a, 0, 20), Atomics.compareExchange(a, 0, 20, 30), Atomics.compareExchange(a, 0, 20, 40),"
                  "           Atomics.load(a, 0), Atomics.store(a, 1, 2.9), a[1], Atomics.notify(a, 0), Atomics.isLockFree(4),"
                  "           Atomics.isLockFree(3)];"
                  "var u = new Uint8Array([250]); out.push(Atomics.add(u, 0, 10), u[0]);"
                  "var b = new BigInt64Array(1); out.push(Atomics.add(b, 0, 2n), b[0]);"
                  "out.push(kind(function () { Atomics.add(new Float64Array(1), 0, 1); }), kind(function () { Atomics.load(a, 2); }),"
                  "         kind(function () { Atomics.wait(a, 0, 0, 0); }), kind(function () { Atomics.add(b, 0, 1); }),"
                  "         Object.prototype.toString.call(Atomics), kind(function () { Atomics.pause(); }),"
                  "         kind(function () { Atomics.pause(3); }), kind(function () { Atomics.pause(Infinity); }),"
                  "         kind(function () { Atomics.pause(1.5); }), kind(function () { Atomics.pause('1'); }));"
                  "r = out.join();");
    EXPECT_EQ(r.toString(),
              "5,8,7,6,14,15,20,30,30,2,2,0,true,false,250,4,0,2,TypeError,RangeError,TypeError,TypeError,[object Atomics],"
              "ok,ok,TypeError,TypeError,TypeError");
}
