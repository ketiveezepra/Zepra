/**
 * @file early_error_tests.cpp
 * @brief The grammar's early errors: what the parser must refuse before
 *        anything runs, in strict and in sloppy code.
 *
 * Each case is code the specification calls a SyntaxError (or, in the
 * accepted cases, code it allows and a previous version of the parser or the
 * bytecode generator refused).
 */

#include <gtest/gtest.h>
#include "frontend/parser.hpp"

using namespace Zepra::Frontend;

namespace {

// The parse errors of `code`, if any.
std::vector<std::string> parseErrors(const std::string& code) {
    auto source = SourceCode::fromString(code, "<test>");
    Parser parser(source.get());
    parser.parseProgram();
    return parser.errors();
}

// `expected`, when given, has to appear in one of the errors: that the parser
// refused is half of it, refusing for the right reason is the other half.
::testing::AssertionResult Rejects(const std::string& code, const std::string& expected = {}) {
    auto errors = parseErrors(code);
    if (errors.empty()) {
        return ::testing::AssertionFailure() << "parsed without error: " << code;
    }
    if (expected.empty()) return ::testing::AssertionSuccess();
    for (const auto& error : errors) {
        if (error.find(expected) != std::string::npos) return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure()
           << code << " -> " << errors.front() << " (expected to mention \"" << expected << "\")";
}

::testing::AssertionResult Accepts(const std::string& code) {
    auto errors = parseErrors(code);
    if (errors.empty()) return ::testing::AssertionSuccess();
    return ::testing::AssertionFailure() << code << " -> " << errors.front();
}

} // namespace

// =========================================================================
// Strict mode: how it is turned on
// =========================================================================

TEST(EarlyErrors, UseStrictDirectiveTurnsStrictModeOn) {
    EXPECT_TRUE(Rejects("\"use strict\"; var eval = 1;"));
    EXPECT_TRUE(Rejects("'use strict'; var eval = 1;"));
    // Later statements are parsed in strict mode, not just the first
    EXPECT_TRUE(Rejects("\"use strict\"; var a = 1; function f() { arguments = 2; }"));
}

TEST(EarlyErrors, OnlyABareStringIsADirective) {
    // These are expressions whose value happens to start with a string
    EXPECT_TRUE(Accepts("\"use strict\" + \"\"; var eval = 1;"));
    EXPECT_TRUE(Accepts("(\"use strict\"); var eval = 1;"));
    EXPECT_TRUE(Accepts("\"use strict\".length; var arguments = 1;"));
    // A directive after a statement is no longer part of the prologue
    EXPECT_TRUE(Accepts("var x = 1; \"use strict\"; var eval = 2;"));
}

TEST(EarlyErrors, StrictModeDoesNotLeakOutOfAFunction) {
    EXPECT_TRUE(Accepts("function f() { \"use strict\"; } var eval = 1;"));
    // but it does reach into one
    EXPECT_TRUE(Rejects("\"use strict\"; function f() { var eval = 1; }"));
}

TEST(EarlyErrors, ClassBodiesAreStrict) {
    EXPECT_TRUE(Rejects("class C { m() { var eval = 1; } }"));
    EXPECT_TRUE(Rejects("class C { m() { with ({}) {} } }"));
    EXPECT_TRUE(Accepts("class C { m() { return 1; } } var eval = 1;"));
}

// =========================================================================
// Names strict code may not bind, assign or delete
// =========================================================================

TEST(EarlyErrors, StrictCodeCannotBindEvalOrArguments) {
    EXPECT_TRUE(Rejects("\"use strict\"; var eval;"));
    EXPECT_TRUE(Rejects("\"use strict\"; let arguments = 1;"));
    EXPECT_TRUE(Rejects("\"use strict\"; function eval() {}"));
    EXPECT_TRUE(Rejects("\"use strict\"; function f(eval) {}"));
    EXPECT_TRUE(Rejects("\"use strict\"; var { eval } = {};"));
    EXPECT_TRUE(Rejects("\"use strict\"; var [arguments] = [];"));
    EXPECT_TRUE(Accepts("var eval = 1; var arguments = 2;"));
}

TEST(EarlyErrors, StrictCodeCannotAssignToEvalOrArguments) {
    EXPECT_TRUE(Rejects("\"use strict\"; eval = 1;"));
    EXPECT_TRUE(Rejects("\"use strict\"; arguments += 1;"));
    EXPECT_TRUE(Rejects("\"use strict\"; eval++;"));
    EXPECT_TRUE(Rejects("\"use strict\"; --arguments;"));
    // Reading them is fine, and so is a property of that name
    EXPECT_TRUE(Accepts("\"use strict\"; (function () { return arguments; });"));
    EXPECT_TRUE(Accepts("\"use strict\"; var o = { eval: 1 }; o.eval = 2;"));
}

TEST(EarlyErrors, StrictCodeCannotDeleteAVariable) {
    EXPECT_TRUE(Rejects("\"use strict\"; var x; delete x;"));
    EXPECT_TRUE(Accepts("var x; delete x;"));
    EXPECT_TRUE(Accepts("\"use strict\"; var o = {}; delete o.x;"));
}

TEST(EarlyErrors, StrictCodeReservesMoreWords) {
    for (const char* word : {"implements", "interface", "package", "private", "protected",
                             "public", "let", "static", "yield"}) {
        EXPECT_TRUE(Rejects(std::string("\"use strict\"; var ") + word + " = 1;")) << word;
    }
    // Sloppy code may use them as names, and any code as property names
    EXPECT_TRUE(Accepts("var implements = 1, private = 2, public = 3;"));
    EXPECT_TRUE(Accepts("\"use strict\"; var o = { public: 1, private: 2 }; o.public = 3;"));
}

// =========================================================================
// Parameters
// =========================================================================

TEST(EarlyErrors, DuplicateParameterNames) {
    // A sloppy function with plain parameters may repeat a name
    EXPECT_TRUE(Accepts("function f(a, a) { return a; }"));
    EXPECT_TRUE(Rejects("\"use strict\"; function f(a, a) {}"));
    // A non-simple parameter list never may, in either mode
    EXPECT_TRUE(Rejects("function f(a, a = 1) {}"));
    EXPECT_TRUE(Rejects("function f(a, [a]) {}"));
    EXPECT_TRUE(Rejects("function f(a, ...a) {}"));
    EXPECT_TRUE(Rejects("function f({ a, b: a }) {}"));
    // Nor may an arrow or a method
    EXPECT_TRUE(Rejects("var f = (a, a) => a;"));
    EXPECT_TRUE(Rejects("var o = { m(a, a) {} };"));
    EXPECT_TRUE(Accepts("function f(a, b) { return a + b; }"));
}

TEST(EarlyErrors, UseStrictNeedsSimpleParameters) {
    EXPECT_TRUE(Rejects("function f(a = 1) { \"use strict\"; }"));
    EXPECT_TRUE(Rejects("function f([a]) { \"use strict\"; }"));
    EXPECT_TRUE(Rejects("function f(...a) { \"use strict\"; }"));
    EXPECT_TRUE(Accepts("function f(a, b) { \"use strict\"; }"));
    // Strict code may still have such parameters; it is the directive in the
    // body that cannot be combined with them
    EXPECT_TRUE(Accepts("\"use strict\"; function f(a = 1, [b], ...c) {}"));
}

TEST(EarlyErrors, StrictParametersFollowTheBodysDirective) {
    EXPECT_TRUE(Rejects("function f(eval) { \"use strict\"; }"));
    EXPECT_TRUE(Accepts("function f(eval) {}"));
}

// =========================================================================
// Assignment targets
// =========================================================================

TEST(EarlyErrors, InvalidAssignmentTargets) {
    EXPECT_TRUE(Rejects("1 = 2;"));
    // Sloppy code throws a ReferenceError when it runs (Annex B); strict code is rejected
    EXPECT_TRUE(Rejects("'use strict'; f() = 1;"));
    EXPECT_TRUE(Accepts("f() = 1;"));
    EXPECT_TRUE(Rejects("f() &&= 1;"));
    EXPECT_TRUE(Rejects("[f()] = [1];"));
    EXPECT_TRUE(Rejects("(a + b) = 1;"));
    EXPECT_TRUE(Rejects("this = 1;"));
    EXPECT_TRUE(Rejects("++1;"));
    EXPECT_TRUE(Rejects("'use strict'; f()++;"));
    EXPECT_TRUE(Rejects("\"a\"--;"));
}

TEST(EarlyErrors, ValidAssignmentTargets) {
    EXPECT_TRUE(Accepts("var a; a = 1; a += 2; a++; --a;"));
    EXPECT_TRUE(Accepts("var o = {}; o.x = 1; o[\"y\"]++;"));
    EXPECT_TRUE(Accepts("var a; (a) = 1;"));
    EXPECT_TRUE(Accepts("var a, b; [a, b] = [1, 2];"));
    EXPECT_TRUE(Accepts("var a; ({ a } = { a: 1 });"));
}

// =========================================================================
// return, break and continue
// =========================================================================

TEST(EarlyErrors, ReturnNeedsAFunction) {
    EXPECT_TRUE(Rejects("return 1;"));
    EXPECT_TRUE(Rejects("if (true) { return; }"));
    EXPECT_TRUE(Accepts("function f() { return 1; }"));
    // An arrow's block body is a function too
    EXPECT_TRUE(Accepts("var f = () => { return 1; };"));
    EXPECT_TRUE(Accepts("var o = { m() { return 1; } };"));
}

TEST(EarlyErrors, BreakAndContinueNeedSomethingToLeave) {
    EXPECT_TRUE(Rejects("break;"));
    EXPECT_TRUE(Rejects("continue;"));
    EXPECT_TRUE(Rejects("switch (1) { case 1: continue; }"));
    // A function does not inherit the loop around it
    EXPECT_TRUE(Rejects("while (true) { (function () { break; }); }"));
    EXPECT_TRUE(Rejects("while (true) { (() => { continue; }); }"));
    EXPECT_TRUE(Accepts("while (true) { break; }"));
    EXPECT_TRUE(Accepts("for (;;) { continue; }"));
    EXPECT_TRUE(Accepts("switch (1) { case 1: break; }"));
}

TEST(EarlyErrors, LabelsMustExist) {
    EXPECT_TRUE(Rejects("a: while (true) { break b; }"));
    EXPECT_TRUE(Rejects("a: { continue a; }"));  // only a loop can be continued
    EXPECT_TRUE(Rejects("a: a: while (true) {}"));
    EXPECT_TRUE(Rejects("a: function f() { break a; }"));
    EXPECT_TRUE(Accepts("a: while (true) { break a; }"));
    EXPECT_TRUE(Accepts("a: for (;;) { continue a; }"));
    EXPECT_TRUE(Accepts("a: { break a; }"));
    EXPECT_TRUE(Accepts("a: b: for (;;) { continue a; }"));
    EXPECT_TRUE(Accepts("a: while (true) { b: while (true) { break a; } }"));
    // The same label may be used again once the first one has ended
    EXPECT_TRUE(Accepts("a: while (true) {} a: while (true) {}"));
}

TEST(EarlyErrors, StrictCodeForbidsLegacyOctal) {
    // Annex B's three forms: an octal literal, a decimal with a leading zero,
    // and an octal or \8 / \9 escape in a string
    EXPECT_TRUE(Rejects("\"use strict\"; var x = 010;", "Octal literals"));
    EXPECT_TRUE(Rejects("\"use strict\"; var x = 08;", "leading zeros"));
    EXPECT_TRUE(Rejects("\"use strict\"; var s = \"\\101\";", "Octal escape"));
    EXPECT_TRUE(Rejects("\"use strict\"; var s = \"\\8\";", "Octal escape"));
    EXPECT_TRUE(Rejects("\"use strict\"; var o = { 010: 1 };", "Octal literals"));
    EXPECT_TRUE(Rejects("class C { m() { return 010; } }", "Octal literals"));

    // A directive before the one that turns strict mode on is strict code too
    EXPECT_TRUE(Rejects("function f() { \"\\01\"; \"use strict\"; }", "Octal escape"));

    // What strict code may still say
    EXPECT_TRUE(Accepts("\"use strict\"; var x = 0o10 + 0x10 + 0b10 + 10 + 0;"));
    EXPECT_TRUE(Accepts("\"use strict\"; var s = \"\\0\" + \"\\u0041\" + \"\\x41\";"));

    // Sloppy code keeps Annex B
    EXPECT_TRUE(Accepts("var x = 010; var y = 08; var s = \"\\101\" + \"\\8\";"));
    EXPECT_TRUE(Accepts("function f() { var x = 010; } \"use strict\";"));
}

TEST(EarlyErrors, AccessorsTakeTheRightParameters) {
    EXPECT_TRUE(Rejects("class C { get g(a) {} }", "getter takes no parameters"));
    EXPECT_TRUE(Rejects("class C { set s() {} }", "exactly one parameter"));
    EXPECT_TRUE(Rejects("class C { set s(a, b) {} }", "exactly one parameter"));
    EXPECT_TRUE(Rejects("class C { set s(...a) {} }", "rest parameter"));
    EXPECT_TRUE(Rejects("var o = { get g(a) {} };", "getter takes no parameters"));
    EXPECT_TRUE(Rejects("var o = { set s() {} };", "exactly one parameter"));
    EXPECT_TRUE(Rejects("var o = { static get g(a) {} };"));

    // A setter's one parameter may have a default or be a pattern, and
    // `get` and `set` are still ordinary property names
    EXPECT_TRUE(Accepts("class C { get g() { return 1 } set g(v) {} }"));
    EXPECT_TRUE(Accepts("var o = { set s(v = 1) {}, set t({ a }) {}, m(a, b) {} };"));
    EXPECT_TRUE(Accepts("var o = { get: 1, set: 2, get get() { return 1 } };"));
}

TEST(EarlyErrors, ACatchParameterBindsEachNameOnce) {
    // The duplicate is an error in sloppy code too, unlike a duplicate
    // function parameter
    EXPECT_TRUE(Rejects("try {} catch ([a, a]) {}", "Duplicate binding 'a'"));
    EXPECT_TRUE(Rejects("try {} catch ({ a, b: a }) {}", "Duplicate binding 'a'"));
    EXPECT_TRUE(Rejects("try {} catch ([a, { a }]) {}", "Duplicate binding 'a'"));
    EXPECT_TRUE(Rejects("\"use strict\"; try {} catch (eval) {}", "Cannot bind 'eval'"));
    EXPECT_TRUE(Rejects("\"use strict\"; try {} catch ({ eval }) {}", "Cannot bind 'eval'"));
    // Different names, and the same name at different depths of one pattern
    EXPECT_TRUE(Accepts("try {} catch ([a, b]) {}"));
    EXPECT_TRUE(Accepts("try {} catch ({ a, b: c }) {}"));
    EXPECT_TRUE(Accepts("try {} catch ({ a: { b }, c: [d] }) {}"));
    EXPECT_TRUE(Accepts("try {} catch ([a = 1, ...rest]) {}"));
    EXPECT_TRUE(Accepts("try {} catch (e) {}"));
    EXPECT_TRUE(Accepts("try {} catch {}"));
}

// =========================================================================
// Redeclaration: the names a scope declares must not collide
// =========================================================================

TEST(EarlyErrors, ALexicalNameIsDeclaredOnce) {
    EXPECT_TRUE(Rejects("let a; let a;", "already been declared"));
    EXPECT_TRUE(Rejects("let a; var a;", "already been declared"));
    EXPECT_TRUE(Rejects("var a; let a;", "already been declared"));
    EXPECT_TRUE(Rejects("let a; const a = 1;", "already been declared"));
    EXPECT_TRUE(Rejects("class A {} class A {}", "already been declared"));
    EXPECT_TRUE(Rejects("var A; class A {}", "already been declared"));
    EXPECT_TRUE(Rejects("let f; function f() {}", "already been declared"));
    EXPECT_TRUE(Rejects("{ async function f() {} const f = 0 }", "already been declared"));
    // A var declared twice, and a function at a function's top, are fine
    EXPECT_TRUE(Accepts("var x; var x;"));
    EXPECT_TRUE(Accepts("function f() {} function f() {}"));
    EXPECT_TRUE(Accepts("function g() { var x; var x; }"));
    // Sibling scopes declare their own names
    EXPECT_TRUE(Accepts("{ let x; } { let x; }"));
    EXPECT_TRUE(Accepts("if (1) { let x; } else { let x; }"));
    EXPECT_TRUE(Accepts("let b = 1; { let b = 2; }"));
    EXPECT_TRUE(Accepts("function g() { let x; } let x;"));
}

TEST(EarlyErrors, ABlockFunctionIsLexical) {
    // Annex B lets sloppy code declare the same function twice in one block
    EXPECT_TRUE(Accepts("{ function f() {} function f() {} }"));
    EXPECT_TRUE(Rejects("\"use strict\"; { function f() {} function f() {} }",
                        "already been declared"));
    EXPECT_TRUE(Rejects("{ let f; function f() {} }", "already been declared"));
    EXPECT_TRUE(Rejects("{ function f() {} var f; }", "already been declared"));
    // The block's function does not collide with a var outside the block
    EXPECT_TRUE(Accepts("function g() { { function f() {} } var f; }"));
}

TEST(EarlyErrors, ASwitchsCasesShareOneScope) {
    EXPECT_TRUE(Rejects("switch (0) { case 1: var f; default: let f }",
                        "already been declared"));
    EXPECT_TRUE(Rejects("switch (0) { case 1: let f; default: let f }",
                        "already been declared"));
    EXPECT_TRUE(Accepts("switch (0) { case 1: { let f } default: { let f } }"));
}

TEST(EarlyErrors, AForHeadIsAScopeTheBodyIsInside) {
    EXPECT_TRUE(Rejects("for (let x;;) var x;", "already been declared"));
    EXPECT_TRUE(Rejects("for (let x, x;;) ;", "already been declared"));
    EXPECT_TRUE(Rejects("for (const k in {}) { var k; }", "already been declared"));
    EXPECT_TRUE(Accepts("for (let x = 0, y = 1; x < y; x++) ;"));
    EXPECT_TRUE(Accepts("for (let x;;) { let x; }"));
    EXPECT_TRUE(Accepts("for (let i of []) { let i; }"));
    EXPECT_TRUE(Accepts("for (var x;;) { let x; }"));
    EXPECT_TRUE(Accepts("for (var i = 0;;) { var i; }"));
}

TEST(EarlyErrors, ACatchParameterSharesItsBlocksScope) {
    EXPECT_TRUE(Rejects("try {} catch (e) { let e; }", "already been declared"));
    EXPECT_TRUE(Rejects("try {} catch (e) { class e {} }", "already been declared"));
    // Annex B: a var of a simple parameter's name is allowed, a pattern's is not
    EXPECT_TRUE(Accepts("try {} catch (e) { var e; }"));
    EXPECT_TRUE(Rejects("try {} catch ({ e }) { var e; }", "already been declared"));
    EXPECT_TRUE(Accepts("try {} catch (e) { let other; }"));
    EXPECT_TRUE(Accepts("try {} catch (e) { { let e; } }"));
}

// =========================================================================
// Reserved words, however they are spelled, and what may be a statement
// =========================================================================

TEST(EarlyErrors, AnEscapedKeywordIsStillAKeyword) {
    EXPECT_TRUE(Rejects("var \\u0062\\u0072\\u0065\\u0061\\u006b = 123;",
                        "must not contain escaped characters"));
    EXPECT_TRUE(Rejects("var \\u{62}\\u{72}\\u{65}\\u{61}\\u{6b} = 123;",
                        "must not contain escaped characters"));
    EXPECT_TRUE(Rejects("v\\u0061r x = 1;", "must not contain escaped characters"));
    EXPECT_TRUE(Rejects("x = \\u0074his;", "must not contain escaped characters"));
    // After a dot and as a property key any IdentifierName will do
    EXPECT_TRUE(Accepts("x = o.\\u0069f;"));
    EXPECT_TRUE(Accepts("x = { \\u0069f: 1 };"));
    // The words that are only reserved in some contexts are names in sloppy code
    EXPECT_TRUE(Accepts("var l\\u0065t = 1;"));
    EXPECT_TRUE(Accepts("var \\u0061sync = 1;"));
}

TEST(EarlyErrors, LetIsANameWhereNoDeclarationMayBegin) {
    EXPECT_TRUE(Accepts("var let = 5; let;"));
    EXPECT_TRUE(Accepts("function let() {} let();"));
    // ASI: the `let` is the loop body, `x = 1` the statement after it
    EXPECT_TRUE(Accepts("for (var x in null) let\nx = 1;"));
    EXPECT_TRUE(Rejects("\"use strict\"; var let = 5;", "reserved word in strict mode"));
    EXPECT_TRUE(Rejects("\"use strict\"; x = let;", "reserved word in strict mode"));
    EXPECT_TRUE(Rejects("\"use strict\"; x = static;", "reserved word in strict mode"));
    // A declaration still wins where one may begin
    EXPECT_TRUE(Accepts("let x = 1;"));
    EXPECT_TRUE(Accepts("let [a] = [1];"));
    // ...but `let` is not a name a let or const declaration may bind
    EXPECT_TRUE(Rejects("let let = 1;", "'let' cannot be declared"));
    EXPECT_TRUE(Rejects("const let = 1;", "'let' cannot be declared"));
    EXPECT_TRUE(Rejects("let [let] = [1];", "'let' cannot be declared"));
    EXPECT_TRUE(Rejects("for (let let of []) ;", "'let' cannot be declared"));
    EXPECT_TRUE(Accepts("var let = 1;"));
    EXPECT_TRUE(Accepts("try {} catch (let) {}"));
    // A shorthand property reads the name, so strict code refuses it there
    EXPECT_TRUE(Rejects("\"use strict\"; var o = { let };", "reserved word in strict mode"));
    EXPECT_TRUE(Accepts("var o = { let };"));
    EXPECT_TRUE(Accepts("var o = { let: 1 };"));
}

TEST(EarlyErrors, ADeclarationIsNotAStatementBody) {
    EXPECT_TRUE(Rejects("if (true) let x = 1;"));
    EXPECT_TRUE(Rejects("if (true) const x = 1;", "cannot be the body of a statement"));
    EXPECT_TRUE(Rejects("if (true) class A {}", "cannot be the body of a statement"));
    EXPECT_TRUE(Rejects("while (0) let x = 1;"));
    EXPECT_TRUE(Rejects("for (;;) const x = 1;", "cannot be the body of a statement"));
    EXPECT_TRUE(Rejects("\"use strict\"; if (true) function f() {}",
                        "cannot be the body of a statement"));
    // `var`, and Annex B's function declaration in sloppy code, are allowed
    EXPECT_TRUE(Accepts("if (true) var x = 1;"));
    EXPECT_TRUE(Accepts("if (true) function f() {}"));
    // Annex B's function is a block of its own, so it is no redeclaration
    EXPECT_TRUE(Accepts("{ let f = 123; if (true) function f() {} }"));
}
