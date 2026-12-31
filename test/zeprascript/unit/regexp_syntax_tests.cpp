/**
 * @file regexp_syntax_tests.cpp
 * @brief Which regular expression patterns and flags are SyntaxErrors, and
 *        that literals, new RegExp and compile() report them.
 *
 * A valid pattern that is refused breaks a whole script, so the accepted
 * lists matter at least as much as the rejected ones.
 */

#include <gtest/gtest.h>
#include "frontend/parser.hpp"
#include "frontend/regexp_syntax.hpp"

#include "runtime/execution/context.hpp"
#include "runtime/execution/global_object.hpp"
#include "runtime/execution/vm.hpp"

#include <chrono>
#include <string>

using Zepra::Frontend::regExpSyntaxError;

namespace {

struct Case {
    const char* pattern;
    const char* flags;
};

template <size_t N>
void expectValid(const Case (&cases)[N]) {
    for (const Case& c : cases) EXPECT_EQ(regExpSyntaxError(c.pattern, c.flags), "");
}

template <size_t N>
void expectInvalid(const Case (&cases)[N]) {
    for (const Case& c : cases) {
        EXPECT_NE(regExpSyntaxError(c.pattern, c.flags), "") << "/" << c.pattern << "/" << c.flags;
    }
}

} // namespace

TEST(RegExpSyntax, Flags) {
    expectValid({{"a", ""}, {"a", "dgimsuy"}, {"a", "dgimsvy"}, {"a", "yg"}});
    expectInvalid({{"a", "gg"}, {"a", "uv"}, {"a", "x"}, {"a", "G"}, {"a", "g\\u0069"}, {"a", "\xC3\xA4"}});
}

// Names are looked up, not compared with all others: these took minutes
TEST(RegExpSyntax, ManyNamedGroups) {
    std::string flat, references, nested(20000, '('), across;
    for (int i = 0; i < 200000; ++i) {
        flat += "(?<a" + std::to_string(i) + ">)";
        references += "\\k<a" + std::to_string(i) + ">";
    }
    for (int i = 0; i < 20000; ++i) nested += "(?<a" + std::to_string(i) + ">)";
    for (int i = 0; i < 20000; ++i) nested += "|)";
    for (int i = 0; i < 100000; ++i) across += "(?<a>)|";
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(regExpSyntaxError(flat + references, ""), "");
    EXPECT_NE(regExpSyntaxError(flat + "(?<a0>)", ""), "");
    EXPECT_EQ(regExpSyntaxError(nested, ""), "");
    EXPECT_NE(regExpSyntaxError(nested + "(?<a7>)", ""), "");
    EXPECT_EQ(regExpSyntaxError(across, ""), "");
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(10));
}

TEST(RegExpSyntax, GroupsOfOneName) {
    for (const char* good : {"(?<a>)|(?<a>)", "(?:(?<a>)|(?<a>))|(?<a>)", "(?:(?<a>)|b)|(?:c|(?<a>))", "(?:(?<a>)|(?<b>))(?<c>)|(?<a>)(?<b>)",
                             "(?<a>x|(?<b>))|(?<b>(?<a>))", "((?<a>)|(?<b>)|(?<a>))"}) {
        EXPECT_EQ(regExpSyntaxError(good, ""), "") << good;
    }
    for (const char* bad : {"(?<a>)(?<a>)", "(?<a>(?<a>))", "(?<a>|(?<a>))", "(?:(?<a>)|b)(?<a>)", "(?:(?<a>)|(?<a>))(?<a>)",
                            "x|(?<a>)(?:y|(?<a>))", "(?:(?<a>)|(?:b|(?<c>)))(?:d|(?<c>))", "(?<a>)(?:x|(y|(?<a>)))", "(?<a>)|(?<a>)(?<a>)"}) {
        EXPECT_NE(regExpSyntaxError(bad, ""), "") << bad;
    }
}

TEST(RegExpSyntax, Quantifiers) {
    expectValid({{"a*b+?c{2}d{2,}e{2,3}?", "u"}, {"a{0002,2}", ""},
                 {"a{99999999999999999998,99999999999999999999}", ""}, {"\xF0\x9F\x98\x80+", ""}});
    expectInvalid({{"*", ""}, {"a**", ""}, {"a|+", ""}, {"(?:?)", ""}, {"^*", ""}, {"\\b+", ""},
                   {"{1}", ""}, {"a{2}{3}", ""}, {"a{3,2}", ""},
                   {"a{99999999999999999999,99999999999999999998}", ""}});
    // Braces that make no quantifier are ordinary characters, but not with u
    expectValid({{"a{", ""}, {"a{,5}", ""}, {"{a}", ""}, {"a{1", ""}, {"}]", ""}, {"{{1}", ""}});
    expectInvalid({{"a{", "u"}, {"a{,5}", "u"}, {"}", "u"}, {"]", "u"}});
}

TEST(RegExpSyntax, Groups) {
    expectValid({{"(a)(?:b)(?=c)(?!d)(?<=e)(?<!f)(?<g>h)", "u"}, {"()|", ""}, {"(?=a)*(?!b){2}", ""}});
    expectInvalid({{"(", ""}, {"(a", ""}, {"a)", ""}, {"(?", ""}, {"(?a)", ""}, {"(?<=a)*", ""},
                   {"(?<!a)?", ""}, {"(?=a)*", "u"}});
}

TEST(RegExpSyntax, Modifiers) {
    expectValid({{"(?i:a)(?ims:b)(?-i:c)(?i-ms:d)(?i-:e)", ""}});
    expectInvalid({{"(?-:a)", ""}, {"(?ii:a)", ""}, {"(?i-i:a)", ""}, {"(?i-m-s:a)", ""}, {"(?g:a)", ""},
                   {"(?I:a)", ""}, {"(?i)", ""}, {"(?i", ""}});
}

TEST(RegExpSyntax, GroupNames) {
    expectValid({{"(?<$a_1>.)\\k<$a_1>", ""}, {"(?<\xCF\x80>.)", ""}, {"(?<\\u{03c0}>.)", ""},
                 {"(?<\\ud835\\udc9c>.)", ""}, {"(?<a\xE2\x80\x8D>.)", ""},
                 // The same name in alternatives that cannot both match
                 {"(?<a>x)|(?<a>y)", ""}, {"(?:(?<a>x)|(?<a>y))\\k<a>", "u"}, {"\\k<a>|(?<a>x)", ""}});
    expectInvalid({{"(?<>.)", ""}, {"(?<1a>.)", ""}, {"(?<a", ""}, {"(?<a b>.)", ""}, {"(?<\xF0\x9F\x98\x80>.)", ""},
                   {"(?<a>x)(?<a>y)", ""}, {"(?:(?<a>x)|b)(?<a>y)", ""}, {"(?<a>(?<a>x)|y)", ""}});
    // \k is an identity escape as long as no group has a name
    expectValid({{"\\k", ""}, {"\\k<a>", ""}, {"[\\k]", ""}});
    expectInvalid({{"\\k<a>", "u"}, {"(?<a>.)\\k<b>", ""}, {"\\k(?<a>.)", ""}, {"[\\k](?<a>.)", ""}});
}

TEST(RegExpSyntax, Escapes) {
    expectValid({{"\\a\\-\\8\\1\\377\\x1\\u1\\u{\\c\\c1\\p{x}", ""}, {"\\^\\$\\\\\\.\\*\\/\\cA\\0\\x41", "u"},
                 {"\\u{0010ffff}\\ud83d\\ude00\\ud83d", "u"}, {"\\1(a)", "u"}});
    expectInvalid({{"\\", ""}, {"\\a", "u"}, {"\\-", "u"}, {"\\c1", "u"}, {"\\x1", "u"}, {"\\u1", "u"},
                   {"\\00", "u"}, {"\\2(a)", "u"}, {"\\u{110000}", "u"}, {"\\u{}", "u"}, {"\\\xC3\xA4", "u"},
                   {"\\u{2,1}", ""}});
}

TEST(RegExpSyntax, Classes) {
    expectValid({{"[]", ""}, {"[^]", ""}, {"[]-a]", ""}, {"[a-]", ""}, {"[--a]", "u"}, {"[\\-\\b\\0]", "u"},
                 {"[\\d-a]", ""}, {"[\\c]", ""}, {"[\\1-\\7]", ""}, {"[\xF0\x9F\x98\x80-\xF0\x9F\x98\x8E]", "u"}});
    expectInvalid({{"[", ""}, {"[a", ""}, {"[z-a]", ""}, {"[\\d-a]", "u"}, {"[\\c]", "u"}, {"[\\1]", "u"},
                   // Without u the range is between the two characters' halves
                   {"[\xF0\x9F\x98\x80-\xF0\x9F\x98\x8E]", ""}});
}

TEST(RegExpSyntax, Properties) {
    expectValid({{"\\p{L}\\P{Lu}\\p{Letter}\\p{gc=Nd}\\p{ASCII}\\p{Any}[\\p{Emoji}]", "u"},
                 {"\\p{Script=Greek}\\p{sc=Grek}\\p{scx=Zzzz}\\p{Script_Extensions=Han}\\p{sc=Kawi}\\p{sc=Gara}", "u"},
                 {"\\p{RGI_Emoji}", "v"}});
    expectInvalid({{"\\p", "u"}, {"\\p{", "u"}, {"\\p{}", "u"}, {"\\p{l}", "u"}, {"\\p{Greek}", "u"},
                   {"\\p{Script}", "u"}, {"\\p{ASCII=Y}", "u"}, {"\\p{Script=}", "u"}, {"\\p{ L}", "u"},
                   {"\\p{Block=Basic_Latin}", "u"}, {"\\p{RGI_Emoji}", "u"}, {"\\P{RGI_Emoji}", "v"},
                   {"[^\\p{RGI_Emoji}]", "v"}});
}

TEST(RegExpSyntax, SetClasses) {
    expectValid({{"[\\w--[a-z]--b]", "v"}, {"[\\w&&\\d&&[^1]]", "v"}, {"[a-z\\q{abc|d|}[x]&]", "v"}, {"[\\&\\-]", "v"},
                 {"[^\\q{a|b}]", "v"}, {"[^\\p{RGI_Emoji}&&a]", "v"}, {"[^a--\\p{RGI_Emoji}]", "v"}, {"[]", "v"}});
    expectInvalid({{"[a--b&&c]", "v"}, {"[ab--c]", "v"}, {"[a-z--b]", "v"}, {"[a&&&b]", "v"}, {"[a&&]", "v"},
                   {"[a-]", "v"}, {"[(]", "v"}, {"[|]", "v"}, {"[a!!]", "v"}, {"[z-a]", "v"}, {"[\\d-a]", "v"},
                   {"[[a]", "v"}, {"[^\\q{ab}]", "v"}, {"[^[\\q{}]]", "v"}, {"\\q{a}", "v"}, {"[\\q{\\d}]", "v"}});
}

TEST(RegExpSyntax, DeeplyNestedPatternsReturn) {
    const std::string open(200000, '['), close(200000, ']');
    regExpSyntaxError(open + close, "v");
    EXPECT_EQ(regExpSyntaxError(std::string(200000, '(') + std::string(200000, ')'), ""), "");
}

TEST(RegExpSyntax, LiteralsAreCheckedWhenParsed) {
    const auto errors = [](const std::string& code) {
        auto source = Zepra::Frontend::SourceCode::fromString(code, "<test>");
        Zepra::Frontend::Parser parser(source.get());
        parser.parseProgram();
        return parser.errors().size();
    };
    EXPECT_EQ(errors("var a = /[/]\\/(?<n>x)/giu;"), 0u);
    EXPECT_EQ(errors("var a = /x/g\xC2\xA0;"), 0u);  // a no-break space ends the flags
    EXPECT_NE(errors("function f() { return /a**/; }"), 0u);
    EXPECT_NE(errors("/a/gg;"), 0u);
    EXPECT_NE(errors("/a/g1;"), 0u);
    EXPECT_NE(errors("/a/\\u0067;"), 0u);
    for (const char* end : {"\n", "\r", "\xE2\x80\xA8", "\xE2\x80\xA9"}) {
        EXPECT_NE(errors(std::string("/a") + end + "b/;"), 0u);
        EXPECT_NE(errors(std::string("/a\\") + end + "b/;"), 0u);
    }
}

namespace {

class RegExpSyntaxRuntime : public ::testing::Test {
protected:
    RegExpSyntaxRuntime() : context_(&vm_) {
        global_ = new Zepra::Runtime::GlobalObject(&context_);
        global_->initialize();
        global_->installInto(vm_);
    }

    // The value of `r` after running `source`, or the name of what it throws
    std::string run(const std::string& source) {
        void* chunk = vm_.compile("var r; try { " + source + " } catch (e) { r = e.name; }", "regexp_syntax_test");
        EXPECT_NE(chunk, nullptr) << source;
        if (!chunk) return "<syntax error>";
        vm_.execute(static_cast<const Zepra::Bytecode::BytecodeChunk*>(chunk));
        return vm_.getGlobal("r").toString();
    }

    Zepra::Runtime::VM vm_{nullptr};
    Zepra::Runtime::Context context_;
    Zepra::Runtime::GlobalObject* global_ = nullptr;
};

} // namespace

TEST_F(RegExpSyntaxRuntime, ConstructorThrows) {
    EXPECT_EQ(run("new RegExp('a**')"), "SyntaxError");
    EXPECT_EQ(run("RegExp('\\\\')"), "SyntaxError");
    EXPECT_EQ(run("new RegExp('a', 'uv')"), "SyntaxError");
    EXPECT_EQ(run("new RegExp(/\\-/, 'u')"), "SyntaxError");
    EXPECT_EQ(run("r = 'x'.match('(')"), "SyntaxError");
    EXPECT_EQ(run("eval('/(/')"), "SyntaxError");
    EXPECT_EQ(run("r = new RegExp('a+', 'i').exec('xAA')[0]"), "AA");
    EXPECT_EQ(run("r = String(new RegExp(''))"), "/(?:)/");
}

TEST_F(RegExpSyntaxRuntime, Compile) {
    EXPECT_EQ(run("var a = /x/g; a.lastIndex = 5; r = [a.compile('y+', 'i') === a, String(a), a.lastIndex, a.test('Y')].join()"),
              "true,/y+/i,0,true");
    EXPECT_EQ(run("var a = /x/g; r = String(a.compile(/z/m)) + String(a.compile())"), "/z/m/(?:)/");
    EXPECT_EQ(run("/x/.compile(/z/, 'g')"), "TypeError");
    EXPECT_EQ(run("RegExp.prototype.compile.call({})"), "TypeError");
    EXPECT_EQ(run("class R extends RegExp {} new R('x').compile('y')"), "TypeError");
    // A refused pattern leaves the object as it was
    EXPECT_EQ(run("var a = /x/g; try { a.compile('?') } catch (e) { r = e.name + String(a) + a.test('x') }"),
              "SyntaxError/x/gtrue");
}
