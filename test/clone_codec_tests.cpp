// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * clone_codec_tests.cpp - Structured-serialized values as bytes
 * (scripting/clone_codec.cpp): every kind there and back, what the reader
 * refuses, and hostile input that is then built in a realm.
 *
 * ZEPRA_CLONE_FUZZ=<n> runs the fuzzers n times as long (1 is a few seconds).
 */

#include <gtest/gtest.h>

#include "browser/dom.hpp"
#include "html/html_parser.hpp"
#include "runtime/async/promise.hpp"
#include "runtime/execution/vm.hpp"
#include "scripting/clone_codec.hpp"
#include "scripting/platform_apis_realm.hpp"
#include "scripting/script_context.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <random>
#include <string>
#include <vector>

// Viewport size the layout engine reads (zepra_browser.cpp defines these)
int g_width = 1280;
int g_height = 800;

// Every allocation is counted: what a message makes the reader allocate is
// bounded. Not under AddressSanitizer, whose operators have to come in pairs:
// memory from its nothrow operator new must not go to this delete.
#if defined(__SANITIZE_ADDRESS__)
#define COUNTS_ALLOCATIONS 0
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define COUNTS_ALLOCATIONS 0
#endif
#endif
#ifndef COUNTS_ALLOCATIONS
#define COUNTS_ALLOCATIONS 1
#endif

static std::atomic<uint64_t> g_allocated{0};
#if COUNTS_ALLOCATIONS
void* operator new(std::size_t size) {
    g_allocated += size;
    if (void* memory = std::malloc(size ? size : 1)) return memory;
    throw std::bad_alloc();
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
#endif

using namespace Zepra::WebCore;
using Zepra::Runtime::Value;
using Kind = SNode::Kind;

namespace {

constexpr CloneLimits kLimits{size_t(8) << 20, size_t(1) << 18, 2};
const double kNaN = std::numeric_limits<double>::quiet_NaN();

// ---------------------------------------------------------------------------
// A writer of its own, straight from the format's description, which checks
// nothing: it can write what encodeClone() refuses
// ---------------------------------------------------------------------------

std::string le(uint64_t value, int size) {
    std::string out;
    for (int i = 0; i < size; ++i) out += static_cast<char>(static_cast<unsigned char>(value >> (8 * i)));
    return out;
}
std::string le64(double value) {
    uint64_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return le(bits, 8);
}
std::string sized(const std::string& text) { return le(text.size(), 4) + text; }

std::string rawNode(const SNode& n) {
    std::string items = le(n.items.size(), 4), props = le(n.props.size(), 4);
    for (uint32_t item : n.items) items += le(item, 4);
    for (const auto& prop : n.props) props += sized(prop.first) + le(prop.second, 4);
    const std::string view = le(n.items.empty() ? 0 : n.items[0], 4) + le(n.offset, 8) + le(n.length, 8);
    const std::string kind = le(static_cast<uint8_t>(n.kind), 1);
    switch (n.kind) {
    case Kind::Undefined: case Kind::Null: return kind;
    case Kind::Boolean: case Kind::BooleanBox: return kind + le(n.boolean, 1);
    case Kind::Number: case Kind::NumberBox: case Kind::Date: return kind + le64(n.number);
    case Kind::String: case Kind::StringBox: case Kind::BigInt: return kind + sized(n.text);
    case Kind::Object: return kind + props;
    case Kind::Array: return kind + le(n.length, 4) + items + props;
    case Kind::RegExp: return kind + sized(n.text) + sized(n.text2);
    case Kind::Map: case Kind::Set: return kind + items;
    case Kind::ArrayBuffer: return kind + sized(n.bytes ? std::string(n.bytes->begin(), n.bytes->end()) : std::string());
    case Kind::TypedArray: return kind + le(n.subtype, 1) + view;
    case Kind::DataView: return kind + view;
    case Kind::Error: return kind + le(n.subtype, 1) + sized(n.text) + sized(n.text2) + sized(n.text3);
    case Kind::Blob:
        return kind + le(n.isFile, 1) + sized(n.text) + sized(n.text2) + (n.isFile ? sized(n.text3) + le(n.offset, 8) : "");
    case Kind::Transferred: return kind + le(n.length, 4);
    }
    return kind;
}
std::string raw(const std::vector<SNode>& nodes) {
    std::string out = "ZCLN" + le(1, 1) + le(nodes.size(), 4);
    for (const SNode& n : nodes) out += rawNode(n);
    return out;
}

SNode of(Kind kind) { SNode n; n.kind = kind; return n; }
SNode text(Kind kind, std::string value, std::string second = "") {
    SNode n = of(kind);
    n.text = std::move(value);
    n.text2 = std::move(second);
    return n;
}
SNode number(double value, Kind kind = Kind::Number) { SNode n = of(kind); n.number = value; return n; }
SNode object(std::vector<std::pair<std::string, uint32_t>> props) { SNode n = of(Kind::Object); n.props = std::move(props); return n; }
SNode list(Kind kind, std::vector<uint32_t> items) { SNode n = of(kind); n.items = std::move(items); return n; }
SNode sparse(uint64_t length, std::vector<std::pair<std::string, uint32_t>> props) {
    SNode n = of(Kind::Array);
    n.length = length;
    n.props = std::move(props);
    return n;
}
SNode buffer(size_t size) { SNode n = of(Kind::ArrayBuffer); n.bytes = std::make_shared<std::vector<uint8_t>>(size, uint8_t(0xFF)); return n; }
SNode view(uint8_t type, uint32_t at, uint64_t offset, uint64_t length, Kind kind = Kind::TypedArray) {
    SNode n = list(kind, {at});
    n.subtype = type;
    n.offset = offset;
    n.length = length;
    return n;
}
SNode file(uint64_t time) { SNode n = text(Kind::Blob, "b", "t"); n.isFile = true; n.text3 = "n"; n.offset = time; return n; }
SNode transferred(uint64_t position) { SNode n = of(Kind::Transferred); n.length = position; return n; }

bool reads(const std::string& bytes, const CloneLimits& limits = kLimits) {
    Serialized out;
    return decodeClone(bytes, out, limits);
}
bool accepts(const std::vector<SNode>& nodes) { return reads(raw(nodes)); }

void expectSame(const Serialized& a, const Serialized& b) {
    ASSERT_EQ(a.nodes.size(), b.nodes.size());
    for (size_t i = 0; i < a.nodes.size(); ++i) {
        SCOPED_TRACE("node " + std::to_string(i));
        const SNode &x = a.nodes[i], &y = b.nodes[i];
        EXPECT_EQ(x.kind, y.kind);
        if (std::isnan(x.number)) EXPECT_TRUE(std::isnan(y.number));
        else EXPECT_EQ(le64(x.number), le64(y.number));
        EXPECT_EQ(x.boolean, y.boolean);
        EXPECT_EQ(x.text, y.text);
        EXPECT_EQ(x.text2, y.text2);
        EXPECT_EQ(x.text3, y.text3);
        EXPECT_EQ(x.props, y.props);
        EXPECT_EQ(x.items, y.items);
        EXPECT_EQ(x.bytes ? *x.bytes : std::vector<uint8_t>(), y.bytes ? *y.bytes : std::vector<uint8_t>());
        EXPECT_EQ(x.subtype, y.subtype);
        EXPECT_EQ(x.offset, y.offset);
        EXPECT_EQ(x.length, y.length);
        EXPECT_EQ(x.isFile, y.isFile);
    }
}

// ---------------------------------------------------------------------------
// Realms
// ---------------------------------------------------------------------------

struct Realm {
    std::unique_ptr<DOMDocument> doc;
    std::unique_ptr<ScriptContext> script;

    Realm() {
        HTMLParser parser;
        doc = parser.parse("<html><head></head><body></body></html>");
        script = std::make_unique<ScriptContext>();
        script->initialize(doc.get());
        script->setPageUrl("https://example.test/");
    }
    std::string eval(const std::string& code) {
        ScriptResult r = script->evaluate(code, "test.js");
        EXPECT_TRUE(r.success) << r.error << "\n  in: " << code;
        return r.success ? r.value : "<error: " + r.error + ">";
    }
    /// The record of the global `name`, or null
    ClonedRecord recordOf(const char* name, const CloneLimits* limits = nullptr) {
        Value thrown;
        ClonedRecord made;
        Zepra::Runtime::catchAsValue(script->vm(), [&] {
            made = serializeForRealms(script->vm(), script->vm()->getGlobal(name), "", {}, limits);
        }, thrown);
        return made;
    }
    ClonedRecord record(const std::string& expression) {
        eval("var __v = (" + expression + "); 0");
        const ClonedRecord made = recordOf("__v");
        EXPECT_TRUE(made) << "not cloned: " << expression;
        return made ? made : std::make_shared<const Serialized>();
    }
    /// Builds the value as the global `v`; false when that throws
    bool build(const Serialized& data) {
        Value thrown;
        return Zepra::Runtime::catchAsValue(script->vm(), [&] {
            script->vm()->setGlobal("v", deserializeInRealm(script->vm(), std::make_shared<const Serialized>(data)));
        }, thrown);
    }
};

/// Sends the value of `expression` from one realm to another as bytes, into its global `v`
void send(Realm& from, Realm& to, const std::string& expression) {
    const ClonedRecord record = from.record(expression);
    const EncodedClone made = encodeClone(*record, kChannelMessageLimits);
    ASSERT_EQ(made.outcome, EncodedClone::Outcome::Ok) << expression;
    Serialized back;
    ASSERT_TRUE(decodeClone(made.bytes, back, kChannelMessageLimits)) << expression;
    const EncodedClone again = encodeClone(back, kChannelMessageLimits);
    EXPECT_EQ(again.bytes, made.bytes) << expression;
    ASSERT_TRUE(to.build(back)) << expression;
}

// Values of every kind, as script makes them
const char* const kValues[] = {
    "undefined", "null", "true", "false", "0", "-0", "1.5", "NaN", "-Infinity", "5e-324", "''", "'text'", "'a\\0b'",
    "'\\uD83D'", "'\\uDE00\\uD83D'", "'\\u{1F600}\\u00e9'", "0n", "-123456789012345678901234567890n",
    "({})", "({ a: 1, b: { c: [1, 'x', null] }, 7: 'seven', '': 0, 'length': 3 })", "[]", "[1,,3,,]", "[undefined, , undefined]",
    "(function () { var a = [1]; a[4000000000] = { k: 2 }; a.name = 'n'; return a; })()",
    "(function () { var a = []; a[20000000] = 1; delete a[20000000]; return a; })()",
    "(function () { var a = [1, 2]; a.extra = 'e'; return a; })()",
    "(function () { var o = { name: 'o' }; o.self = o; o.list = [o, o]; return o; })()",
    "new Date(8.64e15)", "new Date(-1.5)", "new Date(NaN)", "/a(?<n>b)+[^c]/giu", "/(?:)/", "new RegExp('\\n/', 'v')",
    "new Map([[1, 'a'], ['1', 'b'], [NaN, 'c'], [{}, new Map()], [0, 0], [1n, 2]])", "new Set([1, '1', NaN, null, undefined, true, 5n])",
    "new Uint8Array([1, 2, 255]).buffer", "new ArrayBuffer(0)",
    "(function () { var b = new ArrayBuffer(16); return [new Uint16Array(b, 2, 3), new DataView(b, 1, 5), b, new Float64Array(b)]; })()",
    "[new Int8Array(1), new Uint8Array(1), new Uint8ClampedArray(1), new Int16Array(1), new Uint16Array(1), new Int32Array(1),"
    " new Uint32Array(1), new Float32Array(1), new Float64Array(1), new BigInt64Array(1), new BigUint64Array(1), new Float16Array(1)]",
    "[Object(1), Object(-0), Object(true), Object(false), Object('s\\uD800')]",
    "new RangeError('far')", "(function () { var e = new Error('m'); e.name = 'Own'; return e; })()",
    "new DOMException('gone', 'AbortError')",
    "new Blob([new Uint8Array([0, 200, 255])], { type: 'a/b' })", "new File(['data'], 'n\\u00e9.txt', { type: 'text/plain', lastModified: 1234 })",
};

// Reads everything of a value, however it is made; the number of things read
const char* const kWalk = R"JS(
var walk = function (root) {
  var seen = new Set(), todo = [root], n = 0;
  while (todo.length && n < 3000) {
    var v = todo.pop(); n++;
    String(typeof v === 'object' ? typeof v : v);
    if (v === null || typeof v !== 'object' || seen.has(v)) continue;
    seen.add(v);
    var tag = Object.prototype.toString.call(v);
    if (ArrayBuffer.isView(v)) {
      todo.push(v.buffer);
      if (v instanceof DataView) { for (var i = 0; i < v.byteLength && i < 64; i++) v.getUint8(i); }
      else { for (var k = 0; k < v.length && k < 64; k++) { String(v[k]); typeof v[k]; } if (v.length) v[v.length - 1] = v[0]; }
      continue;
    }
    if (v instanceof ArrayBuffer) { new Uint8Array(v).slice().length; continue; }
    if (v instanceof Map) { v.forEach(function (b, a) { todo.push(a, b); }); v.set('more', 1); continue; }
    if (v instanceof Set) { v.forEach(function (a) { todo.push(a); }); v.add('more'); continue; }
    if (v instanceof Date) { String(v); v.getTimezoneOffset(); try { v.toISOString(); } catch (e) {} }
    if (v instanceof RegExp) { String(v); v.flags; v.test('ab'); }
    if (v instanceof Error) { String(v); v.stack; }
    if (v instanceof Blob) { v.size; v.type; v.slice(0, 2); v.name; v.lastModified; }
    if (Array.isArray(v)) {
      for (var j = 0; j < v.length && j < 50; j++) if (j in v) todo.push(v[j]);
      if (v.length < 4294967295) { v.push(v.length); if (v.pop() === undefined) throw new Error('push'); }
    }
    Object.keys(v).slice(0, 200).forEach(function (key) { todo.push(v[key]); });
    JSON.stringify(tag);
  }
  return n;
};
0)JS";

int fuzzFactor() {
    const char* asked = std::getenv("ZEPRA_CLONE_FUZZ");
    return asked ? std::max(1, std::atoi(asked)) : 1;
}

} // namespace

// ---------------------------------------------------------------------------
// There and back
// ---------------------------------------------------------------------------

TEST(CloneCodec, EveryKindFieldByField) {
    Realm realm;
    std::vector<bool> kinds(static_cast<size_t>(Kind::Transferred) + 1);
    for (const char* value : kValues) {
        SCOPED_TRACE(value);
        const ClonedRecord record = realm.record(value);
        const EncodedClone made = encodeClone(*record, kLimits);
        ASSERT_EQ(made.outcome, EncodedClone::Outcome::Ok);
        EXPECT_EQ(made.bytes, raw(record->nodes));   // the format as it is described
        Serialized back;
        ASSERT_TRUE(decodeClone(made.bytes, back, kLimits));
        expectSame(*record, back);
        for (const SNode& n : back.nodes) kinds[static_cast<size_t>(n.kind)] = true;
    }
    for (size_t i = 0; i + 1 < kinds.size(); ++i) EXPECT_TRUE(kinds[i]) << "no value of kind " << i;
    // The one kind only a transfer list makes
    const std::vector<SNode> sent = {list(Kind::Array, {1, 2, 1}), transferred(1), transferred(0)};
    Serialized back;
    ASSERT_TRUE(decodeClone(raw(sent), back, kLimits));
    expectSame({sent}, back);
    EXPECT_EQ(encodeClone(back, kLimits).bytes, raw(sent));
}

TEST(CloneCodec, FromOneRealmToAnother) {
    Realm from, to;
    const std::pair<const char*, const char*> cases[] = {
        {"undefined", "v === undefined"},
        {"-0", "Object.is(v, -0)"},
        {"NaN", "v !== v"},
        {"[1, -0, 'a\\0b', '\\uD83D', '\\uDE00', '\\u{1F600}', true, null, undefined, 12n]",
         "v.length === 10 && Object.is(v[1], -0) && v[2].length === 3 && v[3].charCodeAt(0) === 0xD83D && v[4].charCodeAt(0) === 0xDE00"
         " && v[3] + v[4] === v[5] && v[8] === undefined && v[9] === 12n && v instanceof Array"},
        {"[1,,undefined]", "!(1 in v) && 2 in v && v.length === 3"},
        {"(function () { var a = [1]; a[4000000000] = { k: 2 }; a.name = 'n'; return a; })()",
         "v.length === 4000000001 && v[4000000000].k === 2 && v[0] === 1 && v.name === 'n' && Object.keys(v).join() === '0,4000000000,name'"},
        {"(function () { var a = []; a[70000] = 'far'; a[3] = 'near'; return a; })()",
         "v.length === 70001 && v[70000] === 'far' && v[3] === 'near' && !(4 in v) && v.indexOf('far') === 70000 && v.push(1) === 70002"
         " && v[70001] === 1 && v.pop() === 1 && v.filter(function () { return true; }).join() === 'near,far'"},
        {"(function () { var a = []; a[20000000] = 1; delete a[20000000]; return a; })()", "v.length === 20000001 && Object.keys(v).length === 0"},
        {"(function () { var o = { list: [] }; o.self = o; o.list.push(o, o.list); return o; })()",
         "v.self === v && v.list[0] === v && v.list[1] === v.list"},
        {"new Map([['k', new Set([1, 2])], [NaN, 'n']])", "v instanceof Map && v.get('k').has(2) && v.get(NaN) === 'n' && v.size === 2"},
        {"(function () { var b = new Uint8Array([1, 2, 3, 4]).buffer; return { a: new Uint16Array(b, 2, 1), d: new DataView(b, 1), b: b }; })()",
         "v.a.buffer === v.b && v.d.buffer === v.b && v.a[0] === 0x403 && v.d.getUint8(0) === 2 && v.b instanceof ArrayBuffer"},
        {"[/a(b)/gi, new Date(5), new Date(NaN)]", "v[0].exec('xAB')[1] === 'B' && v[0].flags === 'gi' && v[1].getTime() === 5 && isNaN(v[2])"},
        {"(function () { var e = new TypeError('bad'); e.stack = 'at'; return e; })()",
         "v instanceof TypeError && v.message === 'bad' && v.stack === 'at'"},
        {"new DOMException('gone', 'AbortError')", "v instanceof DOMException && v.name === 'AbortError' && v.code === 20"},
        {"[Object(5), Object('s'), Object(false)]", "typeof v[0] === 'object' && v[0] + 1 === 6 && v[1].length === 1 && v[2].valueOf() === false"},
        {"new File([new Uint8Array([0, 200])], 'n.txt', { type: 'a/b', lastModified: 77 })",
         "v instanceof File && v.size === 2 && v.type === 'a/b' && v.name === 'n.txt' && v.lastModified === 77"},
        {"new File([], 'n', { lastModified: Infinity })", "v.lastModified === 0"},
        {"new File([], 'n', { lastModified: 1e300 })", "v.lastModified === 9223372036854774784"},
        {"(function () { var a = [1, 2]; a['007'] = 'n'; a['4294967295'] = 'm'; return a; })()",
         "v.length === 2 && Object.keys(v).join() === '0,1,007,4294967295' && v['007'] === 'n' && v['4294967295'] === 'm'"},
        {"(function () { var a = [1, 2, 3]; Object.defineProperty(a, 1, { get: function () { return 7; }, enumerable: true }); return a; })()",
         "v.join() === '1,7,3' && Object.keys(v).join() === '0,1,2' && v.push(4) === 4"},
        {"new File([], 'n', { lastModified: NaN })", "v.lastModified === 0"},
        {"JSON.parse('{\"__proto__\": {\"x\": 1}, \"constructor\": 2}')", "Object.keys(v).join() === '__proto__,constructor' && v.x === undefined"},
        {"new Uint8Array(3000000).fill(7)", "v.length === 3000000 && v[2999999] === 7"},
        {"'\\u00e9'.repeat(100000)", "v.length === 100000 && v[99999] === '\\u00e9'"},
    };
    for (const auto& [value, check] : cases) {
        SCOPED_TRACE(value);
        send(from, to, value);
        EXPECT_EQ(to.eval(check), "true") << check;
    }
}

// Script can have text that is no UTF-8 (a response's, read with text()); it
// sees each stray byte as one code unit, and so does the receiver
TEST(CloneCodec, TextThatIsNoUtf8KeepsWhatScriptSees) {
    Realm from, to;
    from.script->vm()->setGlobal("strange", Value::string(new Zepra::Runtime::String("a\xE9z\xC0\x80\xED\xA0\xBD\xED\xB8\x80")));
    const std::string units = "v.split('').map(function (c) { return c.charCodeAt(0).toString(16); }).join()";
    const std::string there = from.eval("var v = strange; " + units);
    send(from, to, "strange");
    EXPECT_EQ(to.eval(units), there);
    EXPECT_EQ(there, "61,e9,7a,0,d83d,de00");
    // Two keys script cannot tell apart are no two keys
    Serialized twins{{object({{"\xE9", 1}, {"\xC3\xA9", 2}}), of(Kind::Null), of(Kind::Null)}};
    EXPECT_EQ(encodeClone(twins, kLimits).outcome, EncodedClone::Outcome::NotARecord);
}

TEST(CloneCodec, ViewsOutsideTheirBufferAreNotCloned) {
    Realm realm;
    realm.eval("var clone = function (v) { try { structuredClone(v); return 'ok'; } catch (e) { return e.name; } };"
               "var b = new ArrayBuffer(8, { maxByteLength: 16 }), a = new Uint8Array(b, 4, 4), d = new DataView(b, 4, 4);");
    EXPECT_EQ(realm.eval("[clone(a), clone(d), clone(new Set([a, new Uint8Array(b, 5, 3)]))].join()"), "ok,ok,ok");
    // Every one by itself, and two of them in a Set: the answer is the same
    EXPECT_EQ(realm.eval("b.resize(2); [clone(a), clone(d), clone(new Set([a, new Uint8Array(b)]))].join()"),
              "DataCloneError,DataCloneError,DataCloneError");
    // Resized while it is copied: the view has more than the bytes that were copied
    EXPECT_EQ(realm.eval("(function () { var b = new ArrayBuffer(4, { maxByteLength: 64 }), a = new Uint8Array(b);"
                         " return clone({ b: b, get x() { b.resize(64); return 1; }, a: a }); })()"), "DataCloneError");
}

// A value over the limits is refused while it is copied, not after
TEST(CloneCodec, TheSerializerStopsAtTheLimits) {
    Realm realm;
    const CloneLimits small{1000, 100};
    const auto takes = [&](const std::string& value) {
        realm.eval("var __v = (" + value + "); 0");
        return realm.recordOf("__v", &small) != nullptr;
    };
    // It counts what encodeClone() does, or less
    const std::string exact = "'x'.repeat(1000 - 14)";
    EXPECT_TRUE(takes(exact));
    EXPECT_EQ(encodeClone(*realm.recordOf("__v", &small), small).bytes.size(), 1000u);
    EXPECT_FALSE(takes("'x'.repeat(1001)"));
    for (const char* fits : {"new Array(98).fill(1)", "new Array(200)", "new ArrayBuffer(900)", "new Blob(['x'.repeat(900)])", "10n ** 900n"}) {
        EXPECT_TRUE(takes(fits)) << fits;
    }
    for (const char* large : {"new Array(100).fill(1)", "new Array(300)", "new ArrayBuffer(1001)", "new Blob(['x'.repeat(1001)])", "10n ** 1100n",
                              "Object('x'.repeat(1001))", "new Error('x'.repeat(1001))", "({ ['x'.repeat(1001)]: 1 })",
                              "new Array(10).fill('x'.repeat(100))", "new Map([['x'.repeat(500), 'x'.repeat(500)]])",
                              "new Set(new Array(101).fill(0).map(function (x, i) { return i; }))"}) {
        EXPECT_FALSE(takes(large)) << large;
    }
    // Properties by their number too, as they may all name one object
    const CloneLimits few{10000, 100};
    for (const char* count : {"100", "101"}) {
        realm.eval(std::string("var __v = {}, k = {}; for (var i = 0; i < ") + count + "; i++) __v[i] = k; 0");
        EXPECT_EQ(realm.recordOf("__v", &few) != nullptr, std::string(count) == "100");
    }
    // One large text named many times is copied no more often than the limit allows
    realm.eval("var __v = new Array(1000).fill('x'.repeat(1048576)); 0");
#if COUNTS_ALLOCATIONS
    const uint64_t before = g_allocated;
    EXPECT_EQ(realm.recordOf("__v", &kHistoryStateLimits), nullptr);
    EXPECT_LT(g_allocated - before, uint64_t(40) << 20);
#endif
    // The digits of a BigInt are not even computed (that takes the square of their number)
    realm.eval("var __v = 1n << 20000000n; 0");
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(realm.recordOf("__v", &kHistoryStateLimits), nullptr);
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(2));
}

TEST(CloneCodec, AGetterThatShortensTheArray) {
    Realm from, to;
    send(from, to, "(function () { var a = [0, , , , , ,]; Object.defineProperty(a, 'x', { value: 1 });"
                   " a[0] = { get y() { a.pop(); a.pop(); a.pop(); return 1; } }; return a; })()");
    EXPECT_EQ(to.eval("[v.length, v[0].y, 1 in v, 5 in v].join()"), "6,1,false,false");
}

// ---------------------------------------------------------------------------
// What the reader refuses. Each case has a twin that differs in the one
// thing, and is read
// ---------------------------------------------------------------------------

TEST(CloneCodecRefuses, ABrokenFrame) {
    const std::string good = raw({number(1)});
    ASSERT_TRUE(reads(good));
    for (size_t i = 0; i < good.size(); ++i) {
        EXPECT_FALSE(reads(good.substr(0, i))) << i;
        Serialized out;   // with the rest right behind it
        EXPECT_FALSE(decodeClone(std::string_view(good).substr(0, i), out, kLimits)) << i;
    }
    Serialized none;
    EXPECT_FALSE(decodeClone(std::string_view(), none, kLimits));   // no memory at all to look at
    EXPECT_FALSE(reads(good + '\0'));
    for (size_t i = 0; i < 5; ++i) {   // the magic and the version
        std::string bad = good;
        bad[i] ^= 1;
        EXPECT_FALSE(reads(bad)) << i;
    }
    EXPECT_FALSE(reads("ZCLN" + le(1, 1) + le(0, 4)));   // no root
    EXPECT_FALSE(reads("ZCLN" + le(1, 1) + le(1, 4) + le(21, 1)));   // no such kind
}

TEST(CloneCodecRefuses, OtherSpellings) {
    const std::string head = "ZCLN" + le(1, 1) + le(1, 4);
    EXPECT_TRUE(reads(head + le(2, 1) + le(1, 1)));
    EXPECT_FALSE(reads(head + le(2, 1) + le(2, 1)));     // Boolean
    EXPECT_FALSE(reads(head + le(18, 1) + le(2, 1)));    // BooleanBox
    EXPECT_FALSE(reads(head + le(16, 1) + le(2, 1) + sized("") + sized("") + sized("") + le(0, 8)));   // Blob or File
    // The engine keeps pointers in the payloads of NaNs
    for (int kind : {3, 17, 8}) {   // Number, NumberBox, Date
        EXPECT_TRUE(reads(head + le(kind, 1) + le(0x7FF8000000000000, 8)));
        for (uint64_t bits : std::initializer_list<uint64_t>{0xFFF8000000000000, 0x7FF8000000000001, 0x7FFC000000001000, 0x7FFF000000000000, 0xFFFC000000001000,
                              0x7FF0000000000001}) {
            EXPECT_FALSE(reads(head + le(kind, 1) + le(bits, 8))) << std::hex << bits;
        }
    }
}

TEST(CloneCodecRefuses, TextTheEngineHasNoFormFor) {
    for (const char* good : {"", "a", "\xC2\x80", "\xE0\xA0\x80", "\xED\xA0\x80", "\xED\xB0\x80", "\xED\xB0\x80\xED\xA0\x80",
                             "\xED\xA0\x80 \xED\xB0\x80", "\xEF\xBF\xBF", "\xF0\x90\x80\x80", "\xF4\x8F\xBF\xBF"}) {
        EXPECT_TRUE(accepts({text(Kind::String, good)})) << good;
    }
    EXPECT_TRUE(accepts({text(Kind::String, std::string("a\0b", 3))}));
    const char* const bad[] = {"\x80", "\xC0\x80", "\xC1\xBF", "\xC2", "\xC2z", "\xE0\x9F\xBF", "\xE1\x80", "\xE1\x80z", "\xF0\x8F\xBF\xBF",
                               "\xF4\x90\x80\x80", "\xF5\x80\x80\x80", "\xFF", "\xED\xA0\x80\xED\xB0\x80"};
    for (const char* text8 : bad) {
        EXPECT_FALSE(accepts({text(Kind::String, text8)})) << text8;
    }
    // Wherever there is text
    const std::string no = "\xFF";
    EXPECT_FALSE(accepts({text(Kind::StringBox, no)}));
    EXPECT_FALSE(accepts({object({{no, 1}}), of(Kind::Null)}));
    EXPECT_FALSE(accepts({text(Kind::RegExp, no)}));
    EXPECT_FALSE(accepts({text(Kind::Error, no)}));
    EXPECT_FALSE(accepts({text(Kind::Error, "Error", no)}));
    EXPECT_FALSE(accepts({text(Kind::Blob, "", no)}));
    EXPECT_TRUE(accepts({text(Kind::Blob, no)}));   // bytes, not text
    SNode n = file(1);
    n.text3 = no;
    EXPECT_FALSE(accepts({n}));
    n = text(Kind::Error, "Error");
    n.text3 = no;
    EXPECT_FALSE(accepts({n}));
}

TEST(CloneCodecRefuses, NumbersThatNameNoNode) {
    const SNode leaf = number(1), empty = object({});
    EXPECT_TRUE(accepts({list(Kind::Array, {1, 2}), leaf, leaf}));
    EXPECT_FALSE(accepts({list(Kind::Array, {1, 2}), leaf}));             // past the end
    EXPECT_FALSE(accepts({list(Kind::Array, {2, 1}), leaf, leaf}));       // not in the order they are met
    EXPECT_FALSE(accepts({list(Kind::Array, {1}), leaf, leaf}));          // one that nothing names
    EXPECT_TRUE(accepts({list(Kind::Array, {1, 1}), empty}));             // an object, twice
    EXPECT_FALSE(accepts({list(Kind::Array, {1, 1}), leaf}));             // the serializer writes a primitive each time
    EXPECT_TRUE(accepts({list(Kind::Array, {0, kHoleItem})}));
    EXPECT_FALSE(accepts({list(Kind::Set, {kHoleItem})}));                // holes are an array's
    EXPECT_FALSE(accepts({object({{"a", kHoleItem}})}));
    SNode mixed = list(Kind::Array, {kHoleItem});
    mixed.props = {{"a", kHoleItem}};
    EXPECT_FALSE(accepts({mixed}));
    EXPECT_FALSE(accepts({list(Kind::Map, {1, kHoleItem}), leaf}));
    EXPECT_FALSE(accepts({view(1, kHoleItem, 0, 0)}));
    EXPECT_FALSE(accepts({list(Kind::Array, {2, 1, 2}), empty, empty}));  // named before it is met
    // Depth first: the first child's child comes before the second child
    EXPECT_TRUE(accepts({list(Kind::Array, {1, 3}), list(Kind::Array, {2}), leaf, empty}));
    EXPECT_FALSE(accepts({list(Kind::Array, {1, 2}), list(Kind::Array, {3}), empty, leaf}));
}

TEST(CloneCodecRefuses, ViewsThatDoNotFit) {
    const uint8_t u32 = 6, f64 = 8;
    const auto typed = [&](const SNode& v, const SNode& b) { return accepts({v, b}); };
    EXPECT_TRUE(typed(view(u32, 1, 4, 3), buffer(16)));
    EXPECT_TRUE(typed(view(u32, 1, 16, 0), buffer(16)));
    EXPECT_FALSE(typed(view(u32, 1, 4, 4), buffer(16)));
    EXPECT_FALSE(typed(view(u32, 1, 20, 0), buffer(16)));
    EXPECT_FALSE(typed(view(u32, 1, 2, 1), buffer(16)));                         // not aligned
    EXPECT_FALSE(typed(view(12, 1, 0, 0), buffer(16)));                          // no such element type
    EXPECT_FALSE(typed(view(f64, 1, 0, uint64_t(1) << 61), buffer(16)));         // 2^61 * 8 is 0
    EXPECT_FALSE(typed(view(f64, 1, 8, (uint64_t(1) << 61) - 1), buffer(16)));   // the sum is 0
    EXPECT_FALSE(typed(view(f64, 1, UINT64_MAX - 7, 1), buffer(16)));
    EXPECT_TRUE(typed(view(0, 1, 3, 13, Kind::DataView), buffer(16)));
    EXPECT_FALSE(typed(view(0, 1, 3, 14, Kind::DataView), buffer(16)));
    EXPECT_FALSE(typed(view(0, 1, UINT64_MAX, 1, Kind::DataView), buffer(16)));
    EXPECT_FALSE(typed(view(u32, 1, 0, 0), object({})));                         // of something else
    EXPECT_FALSE(accepts({view(u32, 0, 0, 0)}));                                 // of itself
    // A transferred buffer's size is not known here; a sum that cannot be is
    EXPECT_TRUE(typed(view(u32, 1, 4, 1000), transferred(0)));
    EXPECT_TRUE(typed(view(0, 1, 0, uint64_t(1) << 53), transferred(0)));
    EXPECT_FALSE(typed(view(0, 1, 0, (uint64_t(1) << 53) + 1), transferred(0)));
    EXPECT_FALSE(typed(view(f64, 1, 8, (uint64_t(1) << 61) - 1), transferred(0)));
    // The second view of a buffer is checked as the first
    EXPECT_TRUE(accepts({list(Kind::Array, {1, 3}), view(0, 2, 0, 4), buffer(4), view(0, 2, 0, 4)}));
    EXPECT_FALSE(accepts({list(Kind::Array, {1, 3}), view(0, 2, 0, 4), buffer(4), view(0, 2, 0, 5)}));
}

TEST(CloneCodecRefuses, ArraysThatAreNone) {
    const SNode leaf = number(1);
    EXPECT_TRUE(accepts({sparse(4294967295, {{"4294967294", 1}}), leaf}));
    EXPECT_TRUE(accepts({sparse(5, {{"007", 1}, {"4294967295", 2}}), leaf, leaf}));   // names, not indices
    EXPECT_FALSE(accepts({sparse(5, {{"5", 1}}), leaf}));             // an element past the length
    EXPECT_FALSE(accepts({sparse(5, {{"length", 1}}), leaf}));
    EXPECT_TRUE(accepts({sparse(0, {{"x", 1}}), leaf}));
    EXPECT_FALSE(accepts({sparse(0, {{"0", 1}}), leaf}));             // a dense one has its elements in the items
    EXPECT_FALSE(accepts({sparse(0, {{"4000000000", 1}}), leaf}));
    EXPECT_TRUE(accepts({sparse(0, {{"007", 1}, {"4294967295", 2}}), leaf, leaf}));
    EXPECT_FALSE(accepts({sparse(0, {{"length", 1}}), leaf}));
    SNode both = list(Kind::Array, {1});
    EXPECT_TRUE(accepts({both, leaf}));
    both.length = 5;
    EXPECT_FALSE(accepts({both, leaf}));
    // (a longer length has no bytes)
    EXPECT_EQ(encodeClone({{sparse(uint64_t(1) << 32, {})}}, kLimits).outcome, EncodedClone::Outcome::NotARecord);
}

TEST(CloneCodecRefuses, KeysTheSerializerNeverWrites) {
    const SNode leaf = number(1);
    EXPECT_TRUE(accepts({object({{"a", 1}, {"b", 2}}), leaf, leaf}));
    EXPECT_FALSE(accepts({object({{"a", 1}, {"a", 2}}), leaf, leaf}));
    EXPECT_FALSE(accepts({sparse(0, {{"a", 1}, {"a", 2}}), leaf, leaf}));
    // Indices come first, ascending
    EXPECT_TRUE(accepts({object({{"3", 1}, {"10", 2}, {"b", 3}, {"a", 4}}), leaf, leaf, leaf, leaf}));
    EXPECT_FALSE(accepts({object({{"10", 1}, {"3", 2}}), leaf, leaf}));
    EXPECT_FALSE(accepts({object({{"3", 1}, {"3", 2}}), leaf, leaf}));
    EXPECT_FALSE(accepts({object({{"0", 1}, {"0", 2}}), leaf, leaf}));
    EXPECT_FALSE(accepts({object({{"a", 1}, {"3", 2}}), leaf, leaf}));
    EXPECT_FALSE(accepts({sparse(20, {{"10", 1}, {"3", 2}}), leaf, leaf}));
    EXPECT_TRUE(accepts({object({{"@@other:1", 1}, {"length", 2}}), leaf, leaf}));
    EXPECT_FALSE(accepts({object({{"@@symbol:1", 1}}), leaf}));       // how the engine names symbols...
    EXPECT_FALSE(accepts({object({{"@@private:x", 1}}), leaf}));      // ...and private fields
    EXPECT_FALSE(accepts({sparse(0, {{"@@symbol:1", 1}}), leaf}));
}

TEST(CloneCodecRefuses, CollectionsWithAMemberTwice) {
    const auto set = [](const SNode& a, const SNode& b) { return accepts({list(Kind::Set, {1, 2}), a, b}); };
    EXPECT_TRUE(set(number(1), number(2)));
    EXPECT_FALSE(set(number(1), number(1)));
    EXPECT_FALSE(set(number(kNaN), number(kNaN)));
    EXPECT_TRUE(set(number(0), number(1)));
    EXPECT_FALSE(set(number(-0.0), number(1)));   // the collections store +0
    EXPECT_TRUE(set(text(Kind::String, "1"), text(Kind::BigInt, "1")));
    EXPECT_FALSE(set(text(Kind::String, "1"), text(Kind::String, "1")));
    EXPECT_FALSE(set(text(Kind::BigInt, "1"), text(Kind::BigInt, "1")));
    EXPECT_TRUE(set(object({}), object({})));
    EXPECT_FALSE(accepts({list(Kind::Set, {1, 1}), object({})}));
    EXPECT_FALSE(set(of(Kind::Null), of(Kind::Null)));
    SNode yes = of(Kind::Boolean);
    yes.boolean = true;
    EXPECT_TRUE(set(of(Kind::Boolean), yes));
    EXPECT_FALSE(set(yes, yes));
    const auto map = [](std::vector<uint32_t> items, std::vector<SNode> rest) {
        rest.insert(rest.begin(), list(Kind::Map, std::move(items)));
        return accepts(rest);
    };
    EXPECT_TRUE(map({1, 2, 3, 4}, {number(1), number(5), number(2), number(5)}));
    EXPECT_FALSE(map({1, 2, 3, 4}, {number(1), number(5), number(1), number(6)}));
    EXPECT_FALSE(map({1}, {number(1)}));   // a key alone
}

TEST(CloneCodecRefuses, ValuesTheEngineDoesNotMake) {
    for (const char* good : {"0", "7", "-7", "123456789012345678901234567890"}) EXPECT_TRUE(accepts({text(Kind::BigInt, good)})) << good;
    for (const char* bad : {"", "-", "-0", "007", "+1", "0x1f", " 1", "1n", "1 ", "1e3"}) EXPECT_FALSE(accepts({text(Kind::BigInt, bad)})) << bad;
    for (double good : {0.0, 8.64e15, -8.64e15, kNaN}) EXPECT_TRUE(accepts({number(good, Kind::Date)})) << good;
    for (double bad : {-0.0, 0.5, 8.64e15 + 1, -8.64e15 - 1, HUGE_VAL}) EXPECT_FALSE(accepts({number(bad, Kind::Date)})) << bad;
    EXPECT_TRUE(accepts({text(Kind::RegExp, "a", "dgimsuy")}));
    EXPECT_TRUE(accepts({text(Kind::RegExp, "a", "v")}));
    for (const char* bad : {"gg", "x", "uv", "g "}) EXPECT_FALSE(accepts({text(Kind::RegExp, "a", bad)})) << bad;
    EXPECT_FALSE(accepts({text(Kind::RegExp, "")}));
    EXPECT_TRUE(accepts({file(kMaxLastModified)}));
    EXPECT_FALSE(accepts({file(uint64_t(1) << 63)}));
    EXPECT_TRUE(accepts({file(uint64_t(1) << 53)}));
    EXPECT_FALSE(accepts({file((uint64_t(1) << 53) + 1)}));   // no double is that
    EXPECT_FALSE(accepts({file(INT64_MAX)}));
    SNode error = text(Kind::Error, "E", "m");
    error.subtype = 1;
    EXPECT_TRUE(accepts({error}));
    error.subtype = 2;
    EXPECT_FALSE(accepts({error}));
}

TEST(CloneCodecRefuses, TransferredObjectsThatWereNotSent) {
    EXPECT_TRUE(accepts({list(Kind::Array, {1, 2}), transferred(1), transferred(0)}));
    EXPECT_FALSE(accepts({transferred(2)}));
    EXPECT_FALSE(accepts({list(Kind::Array, {1, 2}), transferred(1), transferred(1)}));
    EXPECT_FALSE(reads(raw({transferred(0)}), kHistoryStateLimits));
    EXPECT_FALSE(reads(raw({transferred(0)}), kChannelMessageLimits));
}

TEST(CloneCodecRefuses, WhatIsOverTheLimits) {
    const std::vector<SNode> nodes = {list(Kind::Array, {1, 2}), number(1), number(2)};
    const std::string bytes = raw(nodes);
    EXPECT_TRUE(reads(bytes, {bytes.size(), 3}));
    EXPECT_FALSE(reads(bytes, {bytes.size() - 1, 3}));
    EXPECT_FALSE(reads(bytes, {bytes.size(), 2}));
    EXPECT_EQ(encodeClone({nodes}, {bytes.size(), 3}).bytes, bytes);
    EXPECT_EQ(encodeClone({nodes}, {bytes.size() - 1, 3}).outcome, EncodedClone::Outcome::TooLarge);
    EXPECT_EQ(encodeClone({nodes}, {bytes.size(), 2}).outcome, EncodedClone::Outcome::TooLarge);
    // Named properties are counted like nodes, by themselves
    const std::vector<SNode> named = {object({{"a", 1}, {"b", 1}, {"c", 1}}), object({{"d", 0}})};
    EXPECT_TRUE(reads(raw(named), {1000, 4}));
    EXPECT_FALSE(reads(raw(named), {1000, 3}));
    EXPECT_EQ(encodeClone({named}, {1000, 4}).outcome, EncodedClone::Outcome::Ok);
    EXPECT_EQ(encodeClone({named}, {1000, 3}).outcome, EncodedClone::Outcome::TooLarge);
    // RegExp sources, one or all together
    EXPECT_TRUE(accepts({text(Kind::RegExp, std::string(kMaxRegExpSource, 'a'))}));
    EXPECT_FALSE(accepts({text(Kind::RegExp, std::string(kMaxRegExpSource + 1, 'a'))}));
    const std::string half(kMaxRegExpSource / 2, 'a');
    EXPECT_TRUE(accepts({list(Kind::Array, {1, 2}), text(Kind::RegExp, half), text(Kind::RegExp, half)}));
    const std::vector<SNode> patterns = {list(Kind::Array, {1, 2}), text(Kind::RegExp, half), text(Kind::RegExp, half + "a")};
    EXPECT_FALSE(accepts(patterns));
    EXPECT_EQ(encodeClone({patterns}, kLimits).outcome, EncodedClone::Outcome::TooLarge);
    // Text whose bytes are rewritten grows
    const Serialized strange{{text(Kind::String, std::string(100, '\xE9'))}};
    EXPECT_EQ(encodeClone(strange, {214, 1}).outcome, EncodedClone::Outcome::Ok);
    EXPECT_EQ(encodeClone(strange, {213, 1}).outcome, EncodedClone::Outcome::TooLarge);
    // BigInts cost the square of their digits, one large one or many
    const size_t most = 63245;
    EXPECT_TRUE(accepts({text(Kind::BigInt, std::string(most, '7'))}));
    const Serialized large{{text(Kind::BigInt, std::string(most + 1, '7'))}};
    EXPECT_FALSE(accepts(large.nodes));
    EXPECT_EQ(encodeClone(large, kLimits).outcome, EncodedClone::Outcome::TooLarge);
    std::vector<SNode> many = {list(Kind::Array, {1, 2, 3}), text(Kind::BigInt, std::string(40000, '7')),
                               text(Kind::BigInt, std::string(40000, '7')), text(Kind::BigInt, std::string(40000, '7'))};
    EXPECT_FALSE(accepts(many));
    many.pop_back();
    many[0].items.pop_back();
    EXPECT_TRUE(accepts(many));
}

TEST(CloneCodecRefuses, RecordsWithFieldsOfAnotherKind) {
    SNode wrong = number(1);
    wrong.items = {0};
    EXPECT_EQ(encodeClone({{wrong}}, kLimits).outcome, EncodedClone::Outcome::NotARecord);
    wrong = list(Kind::Set, {});
    wrong.props = {{"a", 0}};
    EXPECT_EQ(encodeClone({{wrong}}, kLimits).outcome, EncodedClone::Outcome::NotARecord);
    EXPECT_EQ(encodeClone({{of(Kind::DataView)}}, kLimits).outcome, EncodedClone::Outcome::NotARecord);
    // Items the walk could follow
    SNode date = number(1, Kind::Date);
    date.items = {0};
    EXPECT_EQ(encodeClone({{list(Kind::Array, {1}), date}}, kLimits).outcome, EncodedClone::Outcome::NotARecord);
    SNode two = view(0, 1, 0, 1);
    two.items = {1, 1};
    EXPECT_EQ(encodeClone({{two, buffer(1)}}, kLimits).outcome, EncodedClone::Outcome::NotARecord);
    EXPECT_EQ(encodeClone({}, kLimits).outcome, EncodedClone::Outcome::NotARecord);
}

// A record may hold any NaN, the bytes one
TEST(CloneCodec, EveryNaNIsWrittenTheSame) {
    const double other = std::copysign(kNaN, -1.0);
    ASSERT_NE(le64(other), le64(kNaN));
    EXPECT_EQ(encodeClone({{number(other)}}, kLimits).bytes, raw({number(kNaN)}));
    EXPECT_EQ(encodeClone({{list(Kind::Set, {1, 2}), number(kNaN), number(other)}}, kLimits).outcome,
              EncodedClone::Outcome::NotARecord);
}

TEST(CloneCodecRefuses, LeavesTheResultAlone) {
    Serialized out{{number(7)}};
    EXPECT_FALSE(decodeClone("ZCLN", out, kLimits));
    EXPECT_FALSE(decodeClone(raw({list(Kind::Array, {1}), number(1), number(1)}), out, kLimits));
    ASSERT_EQ(out.nodes.size(), 1u);
    EXPECT_EQ(out.nodes[0].number, 7);
}

// ---------------------------------------------------------------------------
// Depth
// ---------------------------------------------------------------------------

namespace {
/// Arrays inside each other: `levels` of them below the root
std::vector<SNode> nested(size_t levels) {
    std::vector<SNode> nodes;
    for (uint32_t i = 0; i < levels; ++i) nodes.push_back(list(Kind::Array, {i + 1}));
    nodes.push_back(list(Kind::Array, {}));
    return nodes;
}
}

TEST(CloneCodecDepth, AsDeepAsTheSerializerGoes) {
    Realm realm;
    EXPECT_TRUE(accepts(nested(kMaxCloneDepth)));
    EXPECT_FALSE(accepts(nested(kMaxCloneDepth + 1)));
    EXPECT_FALSE(accepts(nested(100000)));
    const std::string deep = "(function (n) { var a = []; for (var i = 0; i < n; i++) a = [a]; return a; })";
    const ClonedRecord most = realm.record(deep + "(512)");
    EXPECT_EQ(encodeClone(*most, kLimits).bytes, raw(nested(512)));
    EXPECT_TRUE(realm.build(*most));
    EXPECT_EQ(realm.eval("var name = ''; try { structuredClone(" + deep + "(513)); } catch (e) { name = e.name; } name"), "RangeError");
    // The deserializer holds to it by itself
    EXPECT_FALSE(realm.build({nested(kMaxCloneDepth + 1)}));
    EXPECT_FALSE(realm.build({nested(200000)}));
}

TEST(CloneCodecDepth, SharedNodesAreWalkedOnce) {
    // Each object names the next twice: 2^500 paths
    std::vector<SNode> nodes;
    for (uint32_t i = 0; i < 500; ++i) nodes.push_back(object({{"a", i + 1}, {"b", i + 1}}));
    nodes.push_back(object({}));
    EXPECT_TRUE(accepts(nodes));
    Realm realm;
    ASSERT_TRUE(realm.build({nodes}));
    EXPECT_EQ(realm.eval("v.a.b.a === v.b.a.b"), "true");

    // The last one is met first at the end of a long chain, then right at the root
    nodes = nested(kMaxCloneDepth);
    nodes[0].items = {1, static_cast<uint32_t>(kMaxCloneDepth)};
    EXPECT_TRUE(accepts(nodes));
    EXPECT_TRUE(realm.build({nodes}));
    // Met first right at the root, a chain does not count again further down
    std::vector<SNode> twice = {list(Kind::Array, {1, 302})};
    for (uint32_t i = 1; i <= 300; ++i) twice.push_back(list(Kind::Array, {i + 1}));
    twice.push_back(list(Kind::Array, {}));                                   // 301
    for (uint32_t i = 302; i < 601; ++i) twice.push_back(list(Kind::Array, {i + 1}));
    twice.push_back(list(Kind::Array, {1}));                                  // 601, on to the first chain
    EXPECT_TRUE(accepts(twice));
    EXPECT_TRUE(realm.build({twice}));
}

// ---------------------------------------------------------------------------
// Memory
// ---------------------------------------------------------------------------

namespace {
uint64_t allocatedBy(const std::function<void()>& work) {
    const uint64_t before = g_allocated;
    work();
    return g_allocated - before;
}
}

TEST(CloneCodecMemory, AnnouncedSizesAllocateNothing) {
    if (!COUNTS_ALLOCATIONS) GTEST_SKIP() << "allocations are not counted under AddressSanitizer";
    const std::string head = "ZCLN" + le(1, 1);
    const std::string cases[] = {
        head + le(0xFFFFFFFF, 4) + le(0, 1),
        head + le(200000, 4) + le(0, 1),
        head + le(1, 4) + le(4, 1) + le(0xFFFFFFFF, 4) + "x",                       // String
        head + le(1, 4) + le(12, 1) + le(0x7FFFFFFF, 4) + "x",                      // ArrayBuffer
        head + le(1, 4) + le(11, 1) + le(0xFFFFFFFE, 4) + le(1, 4),                 // Set
        head + le(1, 4) + le(6, 1) + le(0x10000000, 4) + le(1, 4),                  // Object
        head + le(1, 4) + le(7, 1) + le(0, 4) + le(0xFFFFFFFF, 4) + le(0, 4),       // Array
    };
    for (const std::string& bytes : cases) {
        EXPECT_LT(allocatedBy([&] { EXPECT_FALSE(reads(bytes)); }), 4096u) << ::testing::PrintToString(bytes);
    }
    // The most there is for the least: 5 bytes a node
    std::vector<uint32_t> items(100000);
    for (uint32_t i = 0; i < items.size(); ++i) items[i] = i + 1;
    std::vector<SNode> nodes(items.size() + 1, of(Kind::Undefined));
    nodes[0] = list(Kind::Array, items);
    const std::string bytes = raw(nodes);
    EXPECT_LT(allocatedBy([&] { EXPECT_TRUE(reads(bytes)); }), bytes.size() * 60);
}

TEST(CloneCodecMemory, ASparseArrayStoresOnlyItsElements) {
    if (!COUNTS_ALLOCATIONS) GTEST_SKIP() << "allocations are not counted under AddressSanitizer";
    Realm realm;
    // (with its few objects; as dense storage each would take 256 MB and more)
    for (uint64_t length : {uint64_t(1) << 25, uint64_t(1) << 26, uint64_t(4294967295)}) {
        EXPECT_LT(allocatedBy([&] { EXPECT_TRUE(realm.build({{sparse(length, {})}})); }), 100000u);
        EXPECT_EQ(realm.eval("v.length"), std::to_string(length));
    }
    // Steps small enough that storage would follow them
    std::vector<SNode> nodes = {sparse(4294967295, {})};
    for (uint32_t i = 0; i < 2000; ++i) {
        nodes[0].props.emplace_back(std::to_string(uint64_t(i) * 65536), i + 1);
        nodes.push_back(number(i));
    }
    ASSERT_TRUE(accepts(nodes));
    EXPECT_LT(allocatedBy([&] { EXPECT_TRUE(realm.build({nodes})); }), uint64_t(20) << 20);
    EXPECT_EQ(realm.eval("[v.length, v[65536 * 1999], v[1], Object.keys(v).length].join()"), "4294967295,1999,,2000");
}

// ---------------------------------------------------------------------------
// The deserializer by itself, given records decodeClone() would refuse
// ---------------------------------------------------------------------------

TEST(CloneDeserializer, WrongRecordsAreHarmless) {
    Realm realm;
    const auto gives = [&](std::vector<SNode> nodes) { return realm.build({std::move(nodes)}) ? realm.eval("String(v)") : "throws"; };
    EXPECT_EQ(gives({view(8, 1, 8, (uint64_t(1) << 61) - 1), buffer(16)}), "undefined");
    EXPECT_EQ(gives({view(8, 1, 0, uint64_t(1) << 61), buffer(16)}), "undefined");
    EXPECT_EQ(gives({view(6, 1, 2, 1), buffer(16)}), "undefined");
    EXPECT_EQ(gives({view(200, 1, 0, 1), buffer(16)}), "undefined");
    EXPECT_EQ(gives({view(0, 1, UINT64_MAX, 1, Kind::DataView), buffer(16)}), "undefined");
    EXPECT_EQ(gives({view(0, 1, 0, 1), number(4096)}), "undefined");   // a number is no object
    EXPECT_EQ(gives({view(0, 1, 0, 1), text(Kind::String, "x")}), "undefined");
    EXPECT_EQ(gives({of(Kind::TypedArray)}), "undefined");
    EXPECT_EQ(gives({view(0, 0, 0, 1)}), "throws");                    // a view of itself
    EXPECT_EQ(gives({list(Kind::Array, {9})}), "throws");
    EXPECT_EQ(gives({text(Kind::BigInt, "x")}), "throws");
    EXPECT_EQ(gives({text(Kind::RegExp, "(")}), "throws");
    EXPECT_EQ(gives({text(Kind::RegExp, "a", "uv")}), "throws");
    EXPECT_EQ(gives({transferred(0)}), "undefined");
    uint64_t bits = 0x7FFC000000001000;   // an object at 0x1000, were it taken as it is
    double forged;
    std::memcpy(&forged, &bits, sizeof(forged));
    ASSERT_TRUE(realm.build({{list(Kind::Array, {1, 2}), number(forged), number(forged, Kind::NumberBox)}}));
    EXPECT_EQ(realm.eval("[typeof v[0], v[0], typeof v[1].valueOf(), String(v[1])].join()"), "number,NaN,number,NaN");
}

// The bytes of a buffer are the sender's to choose, and Float64Array reads numbers from them
TEST(CloneDeserializer, NaNsInABufferAreNumbers) {
    Realm realm;
    SNode bytes = buffer(16);
    for (uint64_t bits : std::initializer_list<uint64_t>{0x7FFC000000001000, 0xFFFC000000001000, 0x7FFD000000001000, 0x7FFE000000000001, 0x7FFF000000000000}) {
        std::memcpy(bytes.bytes->data(), &bits, 8);
        std::memcpy(bytes.bytes->data() + 8, "\x01\x00\xE0\x7F\x01\x00\xE0\xFF", 8);   // the same as floats
        ASSERT_TRUE(realm.build({{list(Kind::Array, {1, 3}), view(8, 2, 0, 1), bytes, view(7, 2, 8, 2)}}));
        EXPECT_EQ(realm.eval("[v[0][0], v[1][0], v[1][1], new DataView(v[0].buffer).getFloat64(0, true)].map(function (x) {"
                             " return typeof x + x; }).join()"), "numberNaN,numberNaN,numberNaN,numberNaN");
    }
}

// ---------------------------------------------------------------------------
// Hostile input
// ---------------------------------------------------------------------------

namespace {

struct Fuzzer {
    std::mt19937_64 random{20261231};
    Realm realm;
    size_t accepted = 0, built = 0, tried = 0;

    Fuzzer() { realm.eval(kWalk); }
    uint64_t upTo(uint64_t n) { return n ? random() % n : 0; }

    // What is accepted is written again the same, and is a value script can use
    void take(const std::string& bytes) {
        ++tried;
        Serialized out;
        if (!decodeClone(bytes, out, kLimits)) return;
        ++accepted;
        const EncodedClone again = encodeClone(out, kLimits);
        ASSERT_EQ(again.outcome, EncodedClone::Outcome::Ok);
        ASSERT_EQ(again.bytes, bytes);
        const auto start = std::chrono::steady_clock::now();
        // (a pattern the engine does not take is the one thing left to throw)
        if (realm.build(out)) {
            ++built;
            ScriptResult walked = realm.script->evaluate("walk(v)", "walk.js");
            ASSERT_TRUE(walked.success) << walked.error << "\n  " << ::testing::PrintToString(bytes);
        }
        ASSERT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(20)) << ::testing::PrintToString(bytes);
    }

    uint64_t edge() {
        static constexpr uint64_t edges[] = {0, 1, 2, 3, 7, 8, 16, 127, 128, 255, 256, 511, 512, 513, 65535, 65536, 0x7FFFFFFF, 0x80000000,
                                             0xFFFFFFFE, 0xFFFFFFFF, 0x100000000, uint64_t(1) << 53, uint64_t(1) << 61, 0x7FF8000000000000,
                                             0x7FFC000000001000, 0x7FFFFFFFFFFFFFFF, 0x8000000000000000, UINT64_MAX};
        return edges[upTo(std::size(edges))];
    }
};

} // namespace

TEST(CloneCodecFuzz, DamagedMessages) {
    Fuzzer f;
    std::vector<std::string> corpus;
    for (const char* value : kValues) corpus.push_back(encodeClone(*f.realm.record(value), kLimits).bytes);
    corpus.push_back(raw(nested(40)));
    corpus.push_back(raw({list(Kind::Array, {1, 2}), transferred(1), transferred(0)}));
    for (int i = 0; i < 600000 * fuzzFactor(); ++i) {
        std::string bytes = corpus[f.upTo(corpus.size())];
        for (uint64_t changes = 1 + f.upTo(3); changes > 0; --changes) {
            const size_t at = f.upTo(bytes.size() + 1);
            switch (f.upTo(6)) {
            case 0: bytes.resize(at); break;
            case 1: if (at < bytes.size()) bytes[at] ^= static_cast<char>(1u << f.upTo(8)); break;
            case 2: if (at < bytes.size()) bytes[at] = static_cast<char>(f.random()); break;
            case 3: {   // an integer
                const int size = f.upTo(2) ? 4 : 8;
                if (at + size <= bytes.size()) bytes.replace(at, size, le(f.edge(), size));
                break;
            }
            case 4: {   // a piece of another message
                const std::string& other = corpus[f.upTo(corpus.size())];
                const size_t from = f.upTo(other.size());
                bytes.insert(at, other, from, f.upTo(other.size() - from) + 1);
                break;
            }
            case 5: if (at < bytes.size()) bytes.erase(at, 1 + f.upTo(8)); break;
            }
        }
        f.take(bytes);
        if (HasFatalFailure()) return;
    }
    RecordProperty("accepted", static_cast<int>(f.accepted));
    EXPECT_GT(f.accepted, f.tried / 100);
    EXPECT_GT(f.built, f.accepted / 2);
}

TEST(CloneCodecFuzz, RandomRecords) {
    Fuzzer f;
    const std::vector<std::string> texts = {"", "a", "length", "0", "1", "4294967294", "-1", "12", "@@symbol:1", "__proto__", "__blobBytes", "Error",
                                            "TypeError", "gi", "u", "(a+)+$", "[", "\xED\xA0\x80", "\xFF", "__end", "constructor", "valueOf"};
    const auto pick = [&] { return texts[f.upTo(texts.size())]; };
    for (int i = 0; i < 60000 * fuzzFactor(); ++i) {
        // Mostly numbered in order, so that many get past the first check
        const size_t count = 1 + f.upTo(8);
        std::vector<SNode> nodes(count);
        uint32_t next = 1;
        const bool wild = f.upTo(4) == 0;
        const auto name = [&](uint32_t self) -> uint32_t {
            if (wild && f.upTo(6) == 0) return f.upTo(2) ? kHoleItem : static_cast<uint32_t>(f.edge());
            if (next < count && f.upTo(5) != 0) return next++;
            return static_cast<uint32_t>(f.upTo(self + 1));
        };
        for (uint32_t k = 0; k < count; ++k) {
            SNode& n = nodes[k];
            // Containers while there are nodes left to name
            static constexpr Kind containers[] = {Kind::Object, Kind::Array, Kind::Map, Kind::Set, Kind::TypedArray, Kind::DataView};
            n.kind = next < count && f.upTo(4) != 0 ? containers[f.upTo(6)] : static_cast<Kind>(f.upTo(21));
            n.boolean = f.upTo(2);
            const uint64_t bits = f.upTo(3) ? f.edge() : f.random();
            if (f.upTo(3)) n.number = static_cast<double>(static_cast<int64_t>(f.upTo(2000)) - 1000);
            else std::memcpy(&n.number, &bits, sizeof(bits));
            n.text = pick();
            if (n.kind == Kind::BigInt && f.upTo(2)) n.text = std::to_string(f.random());
            n.text2 = pick();
            n.text3 = pick();
            n.subtype = static_cast<uint8_t>(n.kind == Kind::Error ? f.upTo(3) : f.upTo(13));
            n.offset = f.upTo(3) ? 8 * f.upTo(3) : f.edge();
            n.length = f.upTo(3) ? f.upTo(3) : f.edge();
            n.isFile = f.upTo(2);
            n.bytes = std::make_shared<std::vector<uint8_t>>(f.upTo(33));
            for (uint8_t& byte : *n.bytes) byte = static_cast<uint8_t>(f.random());
            if (n.kind == Kind::Array && f.upTo(2)) n.length = 0;
            const size_t children = n.kind == Kind::Map ? 2 * f.upTo(3) : f.upTo(4);
            if (n.kind == Kind::Object || n.kind == Kind::Array) {
                if (n.kind == Kind::Object || f.upTo(2)) {
                    for (size_t c = 0; c < children; ++c) n.props.emplace_back(pick(), name(k));
                }
            }
            if (n.kind == Kind::TypedArray || n.kind == Kind::DataView) n.items = {name(k)};
            else if (n.kind == Kind::Map || n.kind == Kind::Set || (n.kind == Kind::Array && (n.length == 0 || wild))) {
                for (size_t c = 0; c < children; ++c) n.items.push_back(name(k));
            }
        }
        // As the deserializer may never get it, and as bytes
        if (f.realm.build({nodes})) {
            ScriptResult walked = f.realm.script->evaluate("walk(v)", "walk.js");
            ASSERT_TRUE(walked.success) << walked.error;
        }
        f.take(raw(nodes));
        if (HasFatalFailure()) return;
    }
    RecordProperty("accepted", static_cast<int>(f.accepted));
    EXPECT_GT(f.accepted, f.tried / 100);
}
