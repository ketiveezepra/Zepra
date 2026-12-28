// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

/**
 * @file regexp_tests.cpp
 * @brief RegExp against ECMA-262 (beta plan step 2.7f): the matcher
 *        (captures in loops, lookbehind, case folding, property escapes, the
 *        v flag, modifiers, counted loops, the backtracking budget), the
 *        RegExp constructor and prototype, and the Symbol.match/matchAll/
 *        replace/search/split protocol behind String.prototype's methods
 */

#include <gtest/gtest.h>

#include "regex/regex_compiler.h"
#include "regex/regex_engine.h"
#include "runtime/execution/Sandbox.h"
#include "runtime/execution/context.hpp"
#include "runtime/execution/global_object.hpp"
#include "runtime/execution/vm.hpp"

#include <string>
#include <vector>

using namespace Zepra::Runtime;

namespace {

// "start-end" of the whole match of `pattern` in ASCII `text`, "none" without one
std::string span(const std::string& pattern, const std::string& text, bool ignoreCase = false) {
    Zepra::Regex::RegexFlags flags;
    flags.ignoreCase = ignoreCase;
    Zepra::Regex::RegexCompiler compiler(flags);
    if (!compiler.compile(pattern)) return "error: " + compiler.error();
    const Zepra::Regex::RegexProgram program = compiler.takeProgram();
    Zepra::Regex::RegexSubject subject;
    subject.bytes = text.data();
    subject.length = text.size();
    std::vector<int32_t> slots;
    Zepra::Regex::RegexEngine engine(program);
    if (!engine.exec(subject, 0, false, slots)) return "none";
    return std::to_string(slots[0]) + "-" + std::to_string(slots[1]);
}

class RegExpTest : public ::testing::Test {
protected:
    RegExpTest() : context_(&vm_) {
        global_ = new GlobalObject(&context_);
        global_->initialize();
        global_->installInto(vm_);
        run("function failure(f) { try { f(); return 'no error'; } catch (e) { return e.name; } }");
    }

    // The value of `r` after running `source`, as a string
    std::string run(const std::string& source) {
        void* chunk = vm_.compile("var r;\n" + source, "regexp_test");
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

// ---- the engine ---------------------------------------------------------------

TEST(RegexEngine, GreedyRunGivesBackOneCharacterAtATime) {
    EXPECT_EQ(span("a*ab", "aaab"), "0-4");
    EXPECT_EQ(span("a+?", "aaa"), "0-1");
    EXPECT_EQ(span("x[0-9]{2,3}", "ax1234"), "1-5");
    EXPECT_EQ(span("x[0-9]{2,3}?", "ax1234"), "1-4");
    EXPECT_EQ(span("b+", "aaa"), "none");
}

TEST(RegexEngine, AlternativesAreTriedInOrder) {
    EXPECT_EQ(span("a|ab", "abc"), "0-1");
    EXPECT_EQ(span("(?:a|ab)c", "abc"), "0-3");
    EXPECT_EQ(span("^(?:b|c)", "abc"), "none");
}

TEST(RegexEngine, IgnoreCaseComparesCanonicalForms) {
    EXPECT_EQ(span("HeLLo", "say hello", true), "4-9");
    EXPECT_EQ(span("[a-c]+", "xABCx", true), "1-4");
    EXPECT_EQ(span("(ab)\\1", "abAB", true), "0-4");
    EXPECT_EQ(span("(ab)\\1", "abAB"), "none");
}

TEST(RegexEngine, LookaroundDoesNotConsume) {
    EXPECT_EQ(span("a(?=b)", "acab"), "2-3");
    EXPECT_EQ(span("a(?!b)", "abac"), "2-3");
    EXPECT_EQ(span("(?<=a)b", "cbab"), "3-4");
    EXPECT_EQ(span("(?<!a)b", "abcb"), "3-4");
}

TEST(RegexEngine, CountsBeyondAnyTextNeedNoUnrolling) {
    EXPECT_EQ(span("a{0,4294967296}", "aaa"), "0-3");
    EXPECT_EQ(span("a{2147483648,}", "aaa"), "none");
    EXPECT_EQ(span("(?:ab){2,}", "ababab"), "0-6");
    EXPECT_EQ(span("(?:a|b){99999}", "ab"), "none");
}

TEST(RegexEngine, AHostilePatternEndsWithAnError) {
    Zepra::Regex::RegexCompiler compiler;
    ASSERT_TRUE(compiler.compile("(a*)*b"));
    const Zepra::Regex::RegexProgram program = compiler.takeProgram();
    const std::string text(64, 'a');
    Zepra::Regex::RegexSubject subject;
    subject.bytes = text.data();
    subject.length = text.size();
    std::vector<int32_t> slots;
    Zepra::Regex::RegexEngine engine(program);
    EXPECT_THROW(engine.exec(subject, 0, false, slots), Zepra::Regex::RegexBudgetExceeded);
}

TEST(RegexEngine, DeepNestingIsRefusedNotOverflowed) {
    Zepra::Regex::RegexCompiler compiler;
    std::string pattern;
    for (int i = 0; i < 100000; ++i) pattern += "(?:";
    pattern.append(100000, ')');
    EXPECT_FALSE(compiler.compile(pattern));
    EXPECT_FALSE(compiler.error().empty());
}

// ---- matching -------------------------------------------------------------------

TEST_F(RegExpTest, CapturesOfALoopAreResetOnEachIteration) {
    EXPECT_EQ(run(R"(r = /(z)((a+)?(b+)?(c))*/.exec("zaacbbbcac").join("|");)"), "zaacbbbcac|z|ac|a||c");
    EXPECT_EQ(run(R"(r = String(/(a*)*/.exec("b")[1]);)"), "undefined");
    EXPECT_EQ(run(R"(r = String(/(a*)?/.exec("b")[1]);)"), "undefined");
    EXPECT_EQ(run(R"(r = /(?:(a)|b)+/.exec("ab").join("|");)"), "ab|");
}

TEST_F(RegExpTest, LookbehindMatchesRightToLeft) {
    EXPECT_EQ(run(R"(r = "$10 and 20".match(/(?<=\$)\d+/)[0];)"), "10");
    EXPECT_EQ(run(R"(r = /(?<=(\d+)(\d+))$/.exec("1053").join("|");)"), "|1|053");
    EXPECT_EQ(run(R"(r = /(?<=\1(a))b/.exec("aab").join("|");)"), "b|a");
    EXPECT_EQ(run(R"(r = /(?<!\$)\b\d+/.exec("$10 20")[0];)"), "20");
}

TEST_F(RegExpTest, BackreferencesAndAnnexBEscapes) {
    EXPECT_EQ(run(R"(r = [/(a)\1/.test("aa"), /\k<x>(?<x>a)/.test("a"), /(?<x>a)\k<x>/i.test("aA")].join();)"),
              "true,true,true");
    // Without that many groups \1 is an octal escape; \k is a letter without named groups
    EXPECT_EQ(run(R"(r = [/\1/.test("\x01"), /\k/.test("k"), /[\b]/.test("\b"), /\cJ/.test("\n"),
                          /a{,2}/.test("a{,2}"), /\c/.test("\\c"), /]/.test("]")].join();)"),
              "true,true,true,true,true,true,true");
}

TEST_F(RegExpTest, CaseFoldingDependsOnTheUnicodeFlag) {
    // U+212A KELVIN SIGN and U+017F LONG S fold to k and s with u, and to themselves without
    EXPECT_EQ(run(R"(r = [/\u212a/i.test("k"), /\u212a/iu.test("k"), /\u017f/i.test("s"), /\u017f/iu.test("s")].join();)"),
              "false,true,false,true");
    EXPECT_EQ(run(R"(r = [/[^x]/i.test("X"), /\w/iu.test("\u017f"), /\W/iu.test("\u017f"), /\w/i.test("\u017f")].join();)"),
              "false,true,false,false");
    EXPECT_EQ(run(R"(r = /straSSe/i.test("STRASSE") + "," + /\u00e9/i.test("\u00c9");)"), "true,true");
}

TEST_F(RegExpTest, UnicodeModeMatchesCodePoints) {
    EXPECT_EQ(run(R"(r = [/^.$/.test("\u{1F600}"), /^.$/u.test("\u{1F600}"), /^[\u{1F600}]$/u.test("\u{1F600}"),
                          /\udf06/u.test("\ud834\udf06"), /\udf06/.test("\ud834\udf06")].join();)"),
              "false,true,true,false,true");
    EXPECT_EQ(run(R"(r = "\u{1F600}".match(/(?:)/gu).length + "," + "\u{1F600}".match(/(?:)/g).length;)"), "2,3");
}

TEST_F(RegExpTest, PropertyEscapes) {
    EXPECT_EQ(run(R"(r = [/^\p{Script=Greek}+$/u.test("\u03b1\u03b2\u03b3"), /\p{Lu}/u.test("a"), /\P{Lu}/u.test("a"),
                          /\p{Lu}/iu.test("a"), /^\p{L}+$/u.test("stra\u00dfe"), /\p{Nd}/u.test("\u0663"),
                          /^\p{scx=Deva}$/u.test("\u0915"), /\p{ASCII_Hex_Digit}/u.test("g"),
                          /^\p{General_Category=Uppercase_Letter}$/u.test("Z")].join();)"),
              "true,false,true,true,true,true,true,false,true");
}

TEST_F(RegExpTest, SetNotationOfTheVFlag) {
    EXPECT_EQ(run(R"(r = [/[\p{L}--[a-z]]/v.test("a"), /[\p{L}--[a-z]]/v.test("A"),
                          /[[a-z]&&[aeiou]]+/v.exec("xyzaei")[0], /[\q{abc|d}x]/v.exec("zabc")[0],
                          /^[\q{abc|d}x]$/v.test("d"), /[^[a-c]]/v.exec("abcd")[0],
                          /^\p{RGI_Emoji_Flag_Sequence}$/v.test("\u{1F1EE}\u{1F1F3}"),
                          /[\P{Lu}]/vi.test("A"), /\P{Lu}/ui.test("A")].join();)"),
              "false,true,aei,abc,true,d,true,false,true");
}

TEST_F(RegExpTest, ModifiersChangeFlagsInsideAGroup) {
    EXPECT_EQ(run(R"(r = [/(?i:a)b/.test("Ab"), /(?i:a)b/.test("AB"), /(?-i:a)b/i.test("aB"), /(?-i:a)b/i.test("AB"),
                          /(?s:.)./.test("\n\n"), /(?s:.)./.test("\na"), /(?m:^a)/.test("b\na"), /(?m-i:^a)/i.test("b\nA")]
                          .join();)"),
              "true,false,true,false,false,true,true,false");
}

TEST_F(RegExpTest, NamedGroupsAndMatchIndices) {
    EXPECT_EQ(run(R"(var m = /(?<y>\d{4})-(?<m>\d\d)/.exec("on 2026-12-27");
                     r = [m.index, m.groups.y, m.groups.m, Object.keys(m.groups).join("+"),
                          Object.getPrototypeOf(m.groups) === null].join();)"),
              "3,2026,12,y+m,true");
    EXPECT_EQ(run(R"(var m = /(?<y>\d{4})-\d\d|\d\d-(?<y>\d{4})/.exec("12-2026"); r = m.groups.y + "," + m[1] + "," + m[2];)"),
              "2026,undefined,2026");
    EXPECT_EQ(run(R"(var m = /a(?<x>b)?(?<z>c)/d.exec("zac");
                     r = [m.indices[0].join("-"), String(m.indices[1]), m.indices[2].join("-"),
                          String(m.indices.groups.x), m.indices.groups.z.join("-")].join();)"),
              "1-3,undefined,2-3,undefined,2-3");
    EXPECT_EQ(run(R"(r = String(/a/.exec("a").groups) + "," + String(/a/.exec("a").indices);)"), "undefined,undefined");
}

// ---- RegExp objects ---------------------------------------------------------------

TEST_F(RegExpTest, LastIndexIsAnOwnDataPropertyReadWithToLength) {
    EXPECT_EQ(run(R"(var d = Object.getOwnPropertyDescriptor(/a/, "lastIndex");
                     r = [d.value, d.writable, d.enumerable, d.configurable].join();)"),
              "0,true,false,false");
    EXPECT_EQ(run(R"(var re = /a/g; re.lastIndex = "1"; re.exec("aaa"); r = re.lastIndex;)"), "2");
    EXPECT_EQ(run(R"(var re = /a/g; re.lastIndex = 5; r = String(re.exec("aaa")) + re.lastIndex;)"), "null0");
    EXPECT_EQ(run(R"(var re = /a/; re.lastIndex = 2; r = re.exec("aaa").index + "," + re.lastIndex;)"), "0,2");
    EXPECT_EQ(run(R"(var re = /b/y; var first = re.test("ab"); re.lastIndex = 1; r = first + "," + re.test("ab") + re.lastIndex;)"),
              "false,true2");
    EXPECT_EQ(run(R"(var re = /a/g; Object.defineProperty(re, "lastIndex", { writable: false });
                     r = failure(function() { re.exec("a"); });)"),
              "TypeError");
}

TEST_F(RegExpTest, FlagAndSourceAccessorsCheckTheirReceiver) {
    EXPECT_EQ(run(R"(r = /a/gimsuyd.flags + "," + /a/v.unicodeSets + "," + /a/.sticky;)"), "dgimsuy,true,false");
    EXPECT_EQ(run(R"(r = [new RegExp("/").source, new RegExp("\n").source, new RegExp("").source, RegExp.prototype.source,
                          String(RegExp.prototype.global), RegExp.prototype.flags === ""].join();)"),
              "\\/,\\n,(?:),(?:),undefined,true");
    EXPECT_EQ(run(R"(var get = Object.getOwnPropertyDescriptor(RegExp.prototype, "global").get;
                     r = failure(function() { get.call({}); }) + "," + failure(function() { get.call(1); }) + "," + get.name;)"),
              "TypeError,TypeError,get global");
    // flags reads the properties, so a subclass or a look-alike decides
    EXPECT_EQ(run(R"(var get = Object.getOwnPropertyDescriptor(RegExp.prototype, "flags").get;
                     r = get.call({ global: 1, sticky: true, hasIndices: 0 });)"),
              "gy");
    EXPECT_EQ(run(R"(r = RegExp.prototype.toString.call({ source: "a", flags: "g" }) + "," + String(/a\/b/g);)"),
              "/a/g,/a\\/b/g");
}

TEST_F(RegExpTest, ConstructorFollowsIsRegExp) {
    EXPECT_EQ(run(R"(var a = /x/g; r = [RegExp(a) === a, new RegExp(a) === a, new RegExp(a).flags, new RegExp(a, "i").flags,
                                       RegExp(a, "i") === a].join();)"),
              "true,false,g,i,false");
    EXPECT_EQ(run(R"(var like = { source: "q", flags: "y" }; like[Symbol.match] = true;
                     var made = new RegExp(like); r = made.source + made.flags + (made instanceof RegExp);)"),
              "qytrue");
    // Not a pattern object once Symbol.match is false
    EXPECT_EQ(run(R"(var a = /x/; a[Symbol.match] = false; r = RegExp(a) === a;)"), "false");
    EXPECT_EQ(run(R"(r = [RegExp[Symbol.species] === RegExp, RegExp.length, RegExp.prototype.constructor === RegExp,
                          Object.getOwnPropertyDescriptor(RegExp, "prototype").writable].join();)"),
              "true,2,true,false");
    EXPECT_EQ(run(R"(r = failure(function() { new RegExp("("); }) + "," + failure(function() { new RegExp("a", "gg"); });)"),
              "SyntaxError,SyntaxError");
}

TEST_F(RegExpTest, CompileReplacesPatternAndResetsLastIndex) {
    EXPECT_EQ(run(R"(var re = /a/g; re.lastIndex = 3; var same = re.compile("b", "i") === re;
                     r = same + re.source + re.flags + re.lastIndex + re.test("B");)"),
              "truebi0true");
}

TEST_F(RegExpTest, Escape) {
    EXPECT_EQ(run(R"(r = RegExp.escape("1+1=2");)"), "\\x31\\+1\\x3d2");
    EXPECT_EQ(run(R"(r = RegExp.escape("a.b c\n_/") + "," + RegExp.escape("\u2028") + "," + RegExp.escape("\ud800");)"),
              "\\x61\\.b\\x20c\\n_\\/,\\u2028,\\ud800");
    EXPECT_EQ(run(R"(r = failure(function() { RegExp.escape(1); }) + new RegExp(RegExp.escape("(a|b)*")).test("(a|b)*");)"),
              "TypeErrortrue");
}

// ---- the Symbol protocol ------------------------------------------------------------

TEST_F(RegExpTest, MethodsCallAUserExec) {
    EXPECT_EQ(run(R"(var re = /a/; var calls = 0; re.exec = function() { calls++; return null; };
                     r = String("a".match(re)) + calls + re.test("a") + calls + "a".replace(re, "b") + calls +
                         "a".search(re) + calls;)"),
              "null1false2a3-14");
    EXPECT_EQ(run(R"(var re = /a/; re.exec = function() { return 1; }; r = failure(function() { re.test("a"); });)"),
              "TypeError");
    // An exec that is not callable falls back to the built-in one
    EXPECT_EQ(run(R"(var re = /a/; re.exec = 1; r = re.test("a");)"), "true");
}

TEST_F(RegExpTest, StringMethodsDelegateToTheSymbolMethods) {
    EXPECT_EQ(run(R"(var seen = []; var o = { flags: "g" };
                     o[Symbol.match] = function(s) { seen.push("match:" + s); return 1; };
                     o[Symbol.matchAll] = function(s) { seen.push("matchAll:" + s); return 2; };
                     o[Symbol.replace] = function(s, v) { seen.push("replace:" + s + v); return 3; };
                     o[Symbol.search] = function(s) { seen.push("search:" + s); return 4; };
                     o[Symbol.split] = function(s, n) { seen.push("split:" + s + n); return 5; };
                     r = ["a".match(o), "b".matchAll(o), "c".replace(o, "x"), "d".replaceAll(o, "y"), "e".search(o),
                          "f".split(o, 7)].join("") + seen.join();)"),
              "123345match:a,matchAll:b,replace:cx,replace:dy,search:e,split:f7");
    // A primitive argument's Symbol.match is not looked up
    EXPECT_EQ(run(R"(Object.defineProperty(Number.prototype, Symbol.match, { get: function() { throw new Error("read"); }, configurable: true });
                     var m = "a1b".match(1); delete Number.prototype[Symbol.match]; r = m.index + m[0];)"),
              "11");
    EXPECT_EQ(run(R"(r = ["a.c".match(".")[0], "abc".search("c"), "abc".search(), String("abc".match("d"))].join();)"),
              "a,2,0,null");
    EXPECT_EQ(run(R"(r = failure(function() { "".match.call(null, /a/); });)"), "TypeError");
    // Without a Symbol method the argument is a pattern as a string, also when it is a RegExp
    EXPECT_EQ(run(R"(var re = /b/g; re[Symbol.match] = undefined; r = "a/b/gc".match(re)[0];)"), "/b/g");
    // ToString of an argument whose primitive form is a Symbol throws
    EXPECT_EQ(run(R"(var o = {}; o[Symbol.toPrimitive] = function() { return Symbol(); };
                     r = failure(function() { "a".replace("a", o); }) + "," + failure(function() { "a".split(o); });)"),
              "TypeError,TypeError");
}

TEST_F(RegExpTest, MatchCollectsEveryMatchOfAGlobalRegExp) {
    EXPECT_EQ(run(R"(var re = /\d/g; re.lastIndex = 3; r = "a1b2".match(re).join() + re.lastIndex;)"), "1,20");
    EXPECT_EQ(run(R"(r = String("abc".match(/\d/g)) + "," + "abc".match(/b/).index;)"), "null,1");
}

TEST_F(RegExpTest, MatchAllIsLazyAndNeedsTheGlobalFlag) {
    EXPECT_EQ(run(R"(r = Array.from("a1b22".matchAll(/\d+/g), function(m) { return m[0] + "@" + m.index; }).join();)"),
              "1@1,22@3");
    EXPECT_EQ(run(R"(var re = /a/g; var calls = 0; var exec = re.exec;
                     RegExp.prototype.exec = function(s) { calls++; return exec.call(this, s); };
                     var it = "aaa".matchAll(re); var before = calls; it.next(); it.next();
                     RegExp.prototype.exec = exec; r = before + "," + calls + "," + re.lastIndex;)"),
              "0,2,0");
    EXPECT_EQ(run(R"(r = failure(function() { "a".matchAll(/a/); }) + "," + Object.prototype.toString.call("a".matchAll("a")) +
                         "," + Array.from("a.a".matchAll(".")).length;)"),
              "TypeError,[object RegExp String Iterator],3");
    EXPECT_EQ(run(R"(var it = /a/[Symbol.matchAll]("aa"); r = it.next().value[0] + it.next().done;)"), "atrue");
}

TEST_F(RegExpTest, ReplaceExpandsTheTemplate) {
    EXPECT_EQ(run(R"(r = "abc".replace(/b/, "[$`|$&|$'|$$|$1|$<x>]");)"), "a[a|b|c|$|$1|$<x>]c");
    EXPECT_EQ(run(R"(r = "2026-12-27".replace(/(?<y>\d+)-(?<m>\d+)-(?<d>\d+)/, "$<d>/$<m>/$<y>|$3$2$1|$<none>|$<y");)"),
              "27/12/2026|27122026||$<y");
    EXPECT_EQ(run(R"(r = "abcdefghijk".replace(/(a)(b)(c)(d)(e)(f)(g)(h)(i)(j)(k)/, "$11-$10-$1-$01-$00-$12");)"),
              "k-j-a-a-$00-a2");
    EXPECT_EQ(run(R"(r = "aaa".replace(/(?:)/g, "-") + "," + "abc".replace(/^/, "X") + "," + "abc".replace(/x/, "y");)"),
              "-a-a-a-,Xabc,abc");
    EXPECT_EQ(run(R"(r = "abc".replace("b", "[$`|$&|$'|$1]") + "," + "a.b".replace(".", "$$");)"), "a[a|b|c|$1]c,a$b");
}

TEST_F(RegExpTest, ReplaceCallsAFunctionWithCapturesPositionTextAndGroups) {
    EXPECT_EQ(run(R"(r = "xab".replace(/(?<first>a)(z)?/, function(m, p1, p2, offset, text, groups) {
                         return [m, p1, String(p2), offset, text, groups.first, arguments.length].join("-"); });)"),
              "xa-a-undefined-1-xab-a-6b");
    EXPECT_EQ(run(R"(r = "a1b2".replace(/\d/g, function(d) { return d * 2; }) + "," +
                         "abc".replace("b", function(m, offset, text) { return m + offset + text; });)"),
              "a2b4,ab1abcc");
}

TEST_F(RegExpTest, ReplaceAll) {
    EXPECT_EQ(run(R"(r = ["a.b.c".replaceAll(".", "-"), "aaa".replaceAll(/a/g, "b"), "abc".replaceAll("", "-"),
                          "aaaa".replaceAll("aa", "b"), "abc".replaceAll("x", "y")].join();)"),
              "a-b-c,bbb,-a-b-c-,bb,abc");
    EXPECT_EQ(run(R"(r = failure(function() { "a".replaceAll(/a/, "b"); });)"), "TypeError");
}

TEST_F(RegExpTest, SearchRestoresLastIndex) {
    EXPECT_EQ(run(R"(var re = /b/g; re.lastIndex = 2; r = "abc".search(re) + "," + re.lastIndex + "," + "abc".search(/z/);)"),
              "1,2,-1");
}

TEST_F(RegExpTest, SplitUsesTheSpeciesConstructorAndAStickyCopy) {
    EXPECT_EQ(run(R"(r = ["a1b2c".split(/\d/).join("|"), "a,b".split(/(,)/).join("|"), "a,b,c".split(/,/, 2).join("|"),
                          "abc".split(/(?:)/).join("|"), "".split(/a/).length, "".split(/(?:)/).length,
                          "\u{1F600}".split(/(?:)/u).length, "\u{1F600}".split(/(?:)/).length,
                          "ab".split(/a*?/).join("|"), "A<B>bold</B>and<CODE>coded</CODE>".split(/<(\/)?([^<>]+)>/).length]
                          .join();)"),
              "a|b|c,a|,|b,a|b,a|b|c,1,0,1,2,a|b,13");
    EXPECT_EQ(run(R"(var re = /,/g; var flags; re.constructor = {};
                     re.constructor[Symbol.species] = function(pattern, f) { flags = f; return new RegExp(pattern, f); };
                     r = "a,b".split(re).join("|") + flags + re.lastIndex;)"),
              "a|bgy0");
    EXPECT_EQ(run(R"(var re = /a/; re.constructor = 1; r = failure(function() { "a".split(re); });)"), "TypeError");
    // A species constructor may hand back any regular expression, here a shared one that is not sticky:
    // every attempt then goes through its exec and its lastIndex, as the standard's loop does
    EXPECT_EQ(run(R"(var shared = /b/; var re = /x/; re.constructor = {};
                     re.constructor[Symbol.species] = function() { return shared; };
                     r = "abab".split(re).join("|") + shared.lastIndex;)"),
              "a|b|a|b3");
    EXPECT_EQ(run(R"(r = "a,b".split(",").join("|") + "abc".split("").join("|") + "ab".split().length + "ab".split("b", 0).length;)"),
              "a|ba|b|c10");
}

TEST_F(RegExpTest, LegacyStaticsDescribeTheLastMatch) {
    EXPECT_EQ(run(R"(r = [RegExp.$1 === "", RegExp.lastMatch === "", RegExp.input === ""].join();)"), "true,true,true");
    EXPECT_EQ(run(R"(/(b)(c)?(x)?/.test("abcd");
                     r = [RegExp.$1, RegExp.$2, RegExp.$3 === "", RegExp.lastMatch, RegExp["$&"], RegExp.leftContext,
                          RegExp["$'"], RegExp.input, RegExp["$+"] === ""].join();)"),
              "b,c,true,bc,bc,a,d,abcd,true");
    // A match that fails leaves them; String.prototype.match and a replace callback set them
    EXPECT_EQ(run(R"(/(z)/.exec("abc"); r = RegExp.$1; "M10".match(/^([a-zA-Z])/); r += RegExp.$1;
                     "k=v".replace(/(\w)=(\w)/, function() { r += RegExp.$2; });)"),
              "bMv");
    EXPECT_EQ(run(R"(RegExp.$1 = "no"; RegExp.input = "in"; r = RegExp.$1 + RegExp.$_ + Object.keys(RegExp).length;)"), "kin0");
}
