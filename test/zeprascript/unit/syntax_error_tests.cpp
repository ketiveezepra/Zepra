/**
 * @file syntax_error_tests.cpp
 * @brief Scripts the grammar refuses, each beside the nearest ones it allows:
 *        a rule that is too strict stops a whole page, so both sides count.
 */

#include <gtest/gtest.h>
#include "frontend/parser.hpp"
#include "runtime/execution/context.hpp"
#include "runtime/execution/global_object.hpp"
#include "runtime/execution/vm.hpp"

using namespace Zepra::Frontend;

namespace {

using Goal = Parser::Goal;

std::string firstError(const std::string& code, Goal goal = Goal::Script) {
    auto source = SourceCode::fromString(code, "<test>");
    Parser parser(source.get(), goal);
    parser.parseProgram();
    return parser.hasErrors() ? parser.errors().front() : std::string();
}

void allow(std::initializer_list<const char*> scripts, Goal goal = Goal::Script) {
    for (const char* script : scripts) EXPECT_EQ(firstError(script, goal), "") << script;
}

void refuse(std::initializer_list<const char*> scripts, Goal goal = Goal::Script) {
    for (const char* script : scripts) EXPECT_NE(firstError(script, goal), "") << script;
}

} // namespace

TEST(SyntaxErrors, StatementsNeedASemicolonOrANewLine) {
    refuse({"1 2", "{ 1 2 } 3", "var a = 1 var b", "if (a) b else c", "a => {} b", "x = () => {} || 1",
            "function f() { return 1 2 }", "'use strict' x", "l: { break l x }", "debugger x", "'a' 'b'"});
    allow({"1\n2", "{ 1 }", "{ 1; 2 } 3", "do ; while (0) x", "i\n++\nj", "a\n/re/g\nb", "if (a) b; else c",
           "x = () => {}\n/re/g", "function f() {} (1)", "a /* \n */ b", "a /* \xE2\x80\xA8 */ b",
           "var a = `\n`\nvar b", "function f() { return\n1 }", "throw x"});
}

TEST(SyntaxErrors, AwaitAndYieldAreNamesOutsideTheirFunctions) {
    allow({"var await = 1; await", "var yield = 1; yield", "function await(yield) {}", "await => yield",
           "async function f() { function g() { var await } }", "function* g() { (function yield() {}) }",
           "function* g() { () => yield }", "async function f() { () => { var await } }", "({await, yield} = x)",
           "class A { static { (function await(await) {}); () => { await: ; } } }", "yield: 1", "async function await() {}",
           "async\nfunction f() {}", "async(a, b)", "async => 1", "for (async of => {}; false;);"});
    refuse({"async function f() { var await }", "function* g() { var yield }", "(async function await() {})",
            "(function* yield() {})", "function* g(a = yield) {}", "async function f(a = await 1) {}",
            "function* g() { (a = yield) => 1 }", "async function f() { (a = await 1) => 1 }",
            "async (await) => 1", "'use strict'; yield => 1", "async function f() { aw\\u0061it: 1 }",
            "class A { static { await } }", "class A { static { (a = await) => 1 } }", "await 1",
            "function* g() { 1 + yield 2 }", "function* g() { yield\n* 2 }", "\\u0061sync function f() {}",
            "for await (x of y);", "for (async of x);"});
    // What an attempt at an arrow function found does not count when it is none
    allow({"async function f() { (a = await 1, a) }", "function* g() { (a = yield, a) }",
           "async function f() { async(a = await 1) }"});
}

TEST(SyntaxErrors, GoalsDecideImportExportAndTopLevelAwait) {
    const char* modules[] = {"import a, {b as c} from 'm'; export {a}; await c; import.meta",
                             "export default function () {} (1)", "export default class {} x", "for await (const a of b);",
                             "x --> 0", "a <!-- b",
                             // A function body in a template is not the module's top level
                             "x = `${a.map(function (a) { var f; function f() {} return f })}`",
                             "x = `${(e => { function e() {} function e() {} return e })()}`"};
    for (const char* script : modules) {
        EXPECT_EQ(firstError(script, Goal::Module), "") << script;
    }
    // Eval code knows the function it stands in; here there is none
    refuse({"new.target", "await 1", "import.meta"}, Goal::Eval);
    refuse({"f()`` = 1", "a.b`` = 1", "(f()``) = 1"});
    refuse({"import a from 'm'", "export var a", "import.meta", "await 1", "{ import a from 'm' }"});
    refuse({"{ import a from 'm' }", "var await", "var public", "import {a} from 'm'; let a",
            "function a() {} function a() {}", "() => await 1", "<!-- b", "x\n--> b"}, Goal::Module);
    allow({"await 1", "for await (a of b);", "x = await y"}, Goal::Console);
    refuse({"x = `${function () { import a from 'm' }}`"}, Goal::Module);
    allow({"import('m').then(x)", "a <!-- b", "a\n--> b"});
}

TEST(SyntaxErrors, DeepNestingIsAnErrorNotACrash) {
    const auto repeated = [](const char* piece, int times) {
        std::string text;
        for (int i = 0; i < times; i++) text += piece;
        return text;
    };
    for (const char* piece : {"class A{static{", "class A{a(){", "x=class extends ", "function a(){", "class A{a=class{b=",
                              "(()=>{", "x=`${function(){", "async function a(){"}) {
        EXPECT_NE(firstError(repeated(piece, 20000).c_str()), "") << piece;
    }
    EXPECT_EQ(firstError((repeated("function a(){", 500) + repeated("}", 500)).c_str()), "");
    EXPECT_EQ(firstError((repeated("class A{a(){", 300) + repeated("}}", 300)).c_str()), "");
}

TEST(SyntaxErrors, ClassElements) {
    refuse({"class A { constructor() {} constructor() {} }", "class A { constructor() {} 'constructor'() {} }",
            "class A { get constructor() {} }", "class A { *constructor() {} }", "class A { async constructor() {} }",
            "class A { constructor = 1 }", "class A { static 'prototype' = 1 }", "class A { static prototype() {} }",
            "class A { x y }", "class A { st\\u0061tic m() {} }", "class A { #a; #a }", "class A { get #a() {} static set #a(v) {} }",
            "class A { #constructor }", "class A { x = arguments }", "class A { x = () => arguments }",
            "class A { x = class { [arguments] = 1 } }", "class A { static { arguments } }", "class A { static { return } }"});
    allow({"class A { constructor() {} static constructor() {} ['constructor']() {} }", "class A { x; y\nz }",
           "class A { get\nx() {} static\ny() {} async\nz() {} }", "class A { get #a() {} set #a(v) {} }",
           "class A { static; get; set; async; static static = 1; static async = 2 }", "class A { prototype = 1 }",
           "class A { x = function () { arguments } }", "function f() { class A { [arguments[0]] = 1 } }",
           "class A { static { function f() { return arguments } } }", "class A { x = new.target }"});
}

TEST(SyntaxErrors, SuperAndPrivateNames) {
    refuse({"class A { constructor() { super() } }", "class A extends B { m() { super() } }",
            "class A extends B { x = super() }", "({ m() { super() } })", "function f(a = super.x) {}",
            "class A { #a; m() { delete this.#a } }", "class A { #a; m() { delete ((this?.#a)) } }",
            "class A { #a; m() { super.#a } }", "class A { #a; m(o) { 1 + #a in o } }", "class A { m() { this.#a } }"});
    allow({"class A extends B { constructor() { (() => super())() } }", "({ m() { super.x } })",
           "class A { #a; m() { delete this.#a.b } }", "class A { #a; m(o) { return #a in o && 1 + (#a in o) } }",
           "class A { #a = 1; m() { return `${this.#a}` } }", "class A { #a; m(o) { (b = o.#a, o) } }"});
}

TEST(SyntaxErrors, DestructuringTargets) {
    refuse({"({a: 1} = x)", "({a: f()} = x)", "[...a, b] = x", "[...a,] = x", "({...a,} = x)", "({...{a}} = x)",
            "[...a = 1] = x", "({a}) = x", "[([a])] = x", "[(a = 1)] = x", "({a() {}} = x)", "[a] += 1", "({a = 1})",
            "f({a = 1})", "({a: {b = 1}})", "({a = 1}).x", "a?.b = 1", "[a?.b] = x", "for (a?.b of c);", "a?.b++",
            "'use strict'; ({eval} = x)", "'use strict'; [arguments] = x", "'use strict'; ({eval = 0} = x)",
            "({__proto__: 1, __proto__: 2})", "new.target = 1"});
    allow({"({a = 1} = x)", "({a: {b = 1}} = x)", "[{a = 1}, {b = 2} = x] = y", "for ({a = 1} of x);", "({a = 1}) => 1",
           "({a: b.c, d: e[0], ...f.g} = x)", "[...[a]] = x", "[(a), (b.c)] = x", "(a) = 1", "({eval} = x)",
           "(a?.b).c = 1", "({__proto__: a, __proto__: b} = x)", "({__proto__: 1, ['__proto__']: 2, __proto__() {}})"});
}

TEST(SyntaxErrors, Operators) {
    refuse({"-1 ** 2", "typeof a ** 2", "async () => await a ** 2", "a ?? b || c", "a && b ?? c", "a ?? b && c",
            "a?.b`c`", "new a?.b()", "new.target", "new import('m')"});
    allow({"(-1) ** 2", "2 ** -1", "a++ ** 2", "(a ?? b) || c", "a ?? (b && c)", "a ?? b ?? c", "(a?.b)`c`",
           "function f() { return () => new.target }", "new new A().b()", "a ? b => c : d", "a ? (b) : c => d"});
}

TEST(SyntaxErrors, Redeclarations) {
    refuse({"function f(a) { let a }", "(a) => { const a = 1 }", "{ function f() {} async function f() {} }",
            "{ function* f() {} function f() {} }", "'use strict'; { function f() {} function f() {} }",
            "switch (1) { case 1: function f() {} default: let f }", "switch (1) { default: default: }"});
    allow({"function f(a) { var a; function a() {} { let a } }", "{ function f() {} function f() {} }",
           "function f() {} var f; function f() {}", "switch (1) { case 1: function f() {} default: function f() {} }",
           "try {} catch (e) { var e }", "if (0) function f() {} else function f() {}"});
}

TEST(SyntaxErrors, DeclarationsAsTheBodyOfAStatement) {
    refuse({"while (0) function f() {}", "for (;;) function f() {}", "if (0) async function f() {}",
            "if (0) function* f() {}", "l: function* f() {}", "if (0) l: function f() {}", "while (0) l: function f() {}",
            "while (0) let\n[a] = 1", "'use strict'; if (0) function f() {}", "'use strict'; l: function f() {}"});
    allow({"if (0) function f() {}", "l: function f() {}", "l: m: function f() {}", "while (0) let\na = 1"});
}

TEST(SyntaxErrors, ForHeads) {
    refuse({"for (const a;;);", "for (let [a];;);", "for (var a = 1 of b);", "for (let a = 1 in b);",
            "'use strict'; for (var a = 1 in b);", "for (let.a of b);", "for (var a = 1 in b;;);", "try {}"});
    allow({"for (var a = 1 in b);", "for (let in b);", "for (let;;);", "for (let of of b);", "for (var a = (1 in b);;);",
           "for (a[b in c];;);", "for (var i = a ? b in c : d;;);", "for (const a of b);"});
}

TEST(SyntaxErrors, FunctionParameters) {
    refuse({"function f(...a = 1) {}", "(...a = 1) => 1", "(...a,) => 1", "function eval() { 'use strict' }",
            "(function arguments() { 'use strict' })", "()\n=> 1", "const a", "let [a]", "enum = 1", "var enum",
            "({def\\u0061ult}) => 1", "var i\\u0066"});
    allow({"function f(a, b,) {}", "function eval() {}", "x.enum", "({def\\u0061ult: a}) => 1", "x.def\\u0061ult"});
}

TEST(SyntaxErrors, Literals) {
    refuse({"0_1", "01_7", "08_0", "010n", "08n", "1__0", "1_", "1._5", "0x_1", "00b0", "07.5", "'\\x'", "'\\u{110000}'",
            "'\\u12'", "`\\x`", "`\\1`", "`\\08`", "'a\rb'", "/* a", "`${a b}`", "`${}`"});
    allow({"1_0.0_1e1_0", "0x1_F", "08.5", "010", "'\\u{0000000041}'", "`\\0`", "f`\\x${1}\\1`", "'\xE2\x80\xA8'",
           "`8` / 2 / 1", "`${8}` / 2 / 1", "1\xE2\x80\xA8+\xC2\xA0" "2\xC2\xA0", "x = 1\xE2\x80\xA9y",
           "`\\x01${1}\\x02`"});
}

TEST(SyntaxErrors, IdentifierCharacters) {
    refuse({"var\\u00A0x", "a\xE2\xB8\xAF" "b", "\xE1\xA0\x8E", "\xE2\x80\x8C" "a", "class A { #\\u0000 }", "a \xE2\x89\xA0 b"});
    allow({"a\xE2\x80\x8C" "b", "\xF0\xA0\xAE\xB7 = 1", "var \xC2\xAA, a\xC2\xB7" "b, \xD0\x9F, \xE4\xB8\xAD"});
}

// What the parser now lets through or reads another way has to run right too
TEST(SyntaxErrors, NewlyAcceptedFormsRun) {
    using namespace Zepra::Runtime;
    VM vm{nullptr};
    Context context{&vm};
    auto* global = new GlobalObject(&context);
    global->initialize();
    global->installInto(vm);
    const auto run = [&vm](const std::string& source) {
        void* chunk = vm.compile("var r;\n" + source, "syntax_error_tests");
        if (!chunk) return std::string("<syntax error>");
        ExecutionResult result = vm.execute(static_cast<const Zepra::Bytecode::BytecodeChunk*>(chunk));
        return result.status == ExecutionResult::Status::Success ? vm.getGlobal("r").toString() : result.error;
    };
    EXPECT_EQ(run("var a, b, c; ({a = 5} = {}); [{b = 6}] = [{}]; for ({c = 7} of [{}]); r = [a, b, c].join()"), "5,6,7");
    EXPECT_EQ(run("var n = 0, await = 1; for (var k = (n++, 'none') in {x: 1}) n += await; r = k + n"), "x2");
    EXPECT_EQ(run("for (var k2 = 'kept' in {}); r = k2"), "kept");
    EXPECT_EQ(run("var from = from => from + 1; r = from(1) + `${8}` / 2 / `2`"), "4");
    EXPECT_EQ(run("var await = 8, yield = 4, g = 2; r = [await/2, yield/2/g, await / 4 / g].join()"), "4,1,1");
    EXPECT_EQ(run("function* re() { yield /a/g; yield/b/.source } r = [...re()].join()"), "/a/g,b");
    EXPECT_EQ(run("var x = `\\x01a${1}b\\x02`; r = x.length + ':' + x.charCodeAt(0) + ':' + x.charCodeAt(4)"), "5:1:2");
    EXPECT_EQ(run("var f = new (async function () {}).constructor('a', 'await a; return 1'); r = f(2) instanceof Promise"), "true");
    // Bodies that would also parse as plain functions, with a name `await`
    EXPECT_EQ(run("var AF = (async () => 1).constructor; r = ['await (0)', 'return await [1]', 'await -1', 'return 1']"
                  ".map(b => AF(b)() instanceof Promise).join()"), "true,true,true,true");
    EXPECT_EQ(run("var GF = (function* () {}).constructor; var g = GF('a', 'yield a; yield 2'); r = [...g(1)].join()"), "1,2");
    EXPECT_EQ(run("var F = [() => 1, async () => 1, function* () {}, async function* () {}];"
                  "r = F.map(f => f.constructor.name + (f instanceof Function) + typeof f.call + typeof f.prototype).join()"),
              "Functiontruefunctionundefined,AsyncFunctiontruefunctionundefined,"
              "GeneratorFunctiontruefunctionobject,AsyncGeneratorFunctiontruefunctionobject");
    EXPECT_EQ(run("var fixed = f => { const d = Object.getOwnPropertyDescriptor(f.constructor, 'prototype');"
                  "return [d.writable, d.enumerable, d.configurable].join() };"
                  "r = F.slice(1).map(fixed).join(' ')"),
              "false,false,false false,false,false false,false,false");
    // In a plain function it is a name: the variable made above
    EXPECT_EQ(run("r = Function('return typeof await')()"), "number");
    EXPECT_EQ(run("try { new Function('return 1 2') } catch (e) { r = e.name }"), "SyntaxError");
}
