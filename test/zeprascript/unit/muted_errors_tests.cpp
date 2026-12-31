// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

/**
 * @file muted_errors_tests.cpp
 * @brief HTML's "muted errors": the VM knows whether a script of another
 *        site threw what the host is about to report, or a promise was
 *        rejected with, in that script's own run and in what it left behind
 */

#include <gtest/gtest.h>

#include "bytecode/bytecode_generator.hpp"
#include "frontend/parser.hpp"
#include "frontend/source_code.hpp"
#include "runtime/async/promise.hpp"
#include "runtime/execution/context.hpp"
#include "runtime/execution/global_object.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"

#include <memory>
#include <string>
#include <vector>

using namespace Zepra::Runtime;

namespace {

enum class Script { Page, Muted, Browser };

/// A VM with a page's scripts, those of another site, and the browser's own
class Realm {
public:
    Realm() : context_(&vm) {
        VM::HostScope scope(vm);
        auto* global = new GlobalObject(&context_);
        vm.setGlobal("__keep", Value::object(global));
        global->initialize();
        global->installInto(vm);
        // As a page's: what callbacks throw, and rejections nobody handled
        vm.setErrorReporter([this](const std::string& message, const Value& thrown) {
            if (message.find("(in promise)") == std::string::npos) uncaught.push_back(told(thrown, vm.wasThrownMuted(thrown)));
        });
        vm.setRejectionHandler([this](Promise* promise) {
            rejected.push_back(promise->result().toString());
            return true;
        });
    }

    static std::string told(const Value& thrown, bool muted) { return muted ? "muted" : ThrownException(thrown).what(); }

    /// Runs a script; "ok", "muted", or what the page's handlers may read of its error
    std::string run(Script kind, const std::string& source) {
        auto code = Zepra::Frontend::SourceCode::fromString(source, "test");
        Zepra::Frontend::Parser parser(code.get());
        auto ast = parser.parseProgram();
        EXPECT_FALSE(parser.hasErrors()) << source;
        Zepra::Bytecode::BytecodeGenerator generator;
        generator.setSource(kind == Script::Browser ? "<zepra-test>" : "https://a.test/s.js", 1, kind == Script::Muted);
        chunks_.push_back(generator.compile(ast.get()));
        const ExecutionResult result = vm.execute(chunks_.back().get());
        return result.status == ExecutionResult::Status::Success ? "ok" : told(result.value, result.muted);
    }

    /// Calls the global function `name` as the host calls a listener
    std::string call(const std::string& name) {
        VM::HostScope scope(vm);
        std::string answer = "ok";
        try {
            vm.call(static_cast<Function*>(vm.getGlobal(name).asObject()), Value::undefined(), {});
        } catch (const ThrownException& e) {
            answer = told(e.value(), e.muted());
        }
        vm.runMicrotasks();
        return answer;
    }

    VM vm{nullptr};
    std::vector<std::string> uncaught, rejected;

private:
    Context context_;
    std::vector<std::unique_ptr<Zepra::Bytecode::BytecodeChunk>> chunks_;
};

using Lines = std::vector<std::string>;

class MutedErrors : public ::testing::Test {
protected:
    Realm realm;
};

} // namespace

TEST_F(MutedErrors, AnErrorIsItsScripts) {
    EXPECT_EQ(realm.run(Script::Page, "throw new Error('page')"), "Error: page");
    EXPECT_EQ(realm.run(Script::Muted, "throw new Error('secret')"), "muted");
    EXPECT_EQ(realm.run(Script::Muted, "throw 'secret'"), "muted");
    EXPECT_EQ(realm.run(Script::Muted, "throw NaN"), "muted");
    // What the engine and built-ins find wrong names things of the script
    EXPECT_EQ(realm.run(Script::Muted, "secretToken"), "muted");
    EXPECT_EQ(realm.run(Script::Muted, "null.secret"), "muted");
    EXPECT_EQ(realm.run(Script::Muted, "JSON.parse('secret')"), "muted");
    EXPECT_EQ(realm.run(Script::Muted, "[3].forEach(function (x) { throw x; })"), "muted");
    // The same value from the page is the page's again
    EXPECT_EQ(realm.run(Script::Muted, "throw 'x'"), "muted");
    EXPECT_EQ(realm.run(Script::Page, "throw 'x'"), "x");
    EXPECT_EQ(realm.run(Script::Page, "pageToken").rfind("ReferenceError", 0), 0u);
}

TEST_F(MutedErrors, WhatItLeavesBehindStaysIts) {
    ASSERT_EQ(realm.run(Script::Muted, R"JS(
        function listener() { throw new Error('secret'); }
        function outer() { return function () { return function () { null.secret; }; }; }
        var nested = outer()();
        var evaluated = eval("(function () { throw new Error('secret'); })");
        var made = new Function("throw new Error('secret')");
        class C { static run() { throw new Error('secret'); } }
        var method = C.run, bound = listener.bind(null);
        function* steps() { yield 1; throw new Error('secret'); }
        var it = steps(); it.next();
        function resumed() { it.next(); })JS"), "ok");
    for (const char* name : {"listener", "nested", "evaluated", "made", "method", "bound", "resumed"}) EXPECT_EQ(realm.call(name), "muted") << name;
}

TEST_F(MutedErrors, WhoThrewItCountsNotWhoCalled) {
    ASSERT_EQ(realm.run(Script::Muted, "function theirs() { throw new Error('secret'); } function calls(f) { f(); }"
                                       "function quiet(f) { try { f(); } catch (e) {} }"), "ok");
    ASSERT_EQ(realm.run(Script::Page, R"JS(
        function own() { throw new Error('page'); }
        function passes() { theirs(); }
        function through() { calls(own); }
        function sorted() { [2, 1].sort(theirs); }
        function rethrows() { try { theirs(); } catch (e) { throw e; } }
        function another() { try { theirs(); } catch (e) { throw new Error('page'); } }
        function after() { quiet(theirs); throw new Error('page'); })JS"), "ok");
    EXPECT_EQ(realm.call("passes"), "muted");
    EXPECT_EQ(realm.call("sorted"), "muted");
    EXPECT_EQ(realm.call("through"), "Error: page");
    // The page caught it, so it has it
    EXPECT_EQ(realm.call("rethrows"), "Error: secret");
    EXPECT_EQ(realm.call("another"), "Error: page");
    EXPECT_EQ(realm.call("after"), "Error: page");
}

// The browser's own scripts call listeners and catch what they throw
TEST_F(MutedErrors, TheBrowsersScriptsPassItOn) {
    std::vector<bool> reports;
    realm.vm.setGlobal("report", Value::object(createNativeFunction("report", [&](Context*, const std::vector<Value>& args) {
        reports.push_back(realm.vm.wasThrownMuted(args[0]));
        return Value::undefined();
    }, 1)));
    ASSERT_EQ(realm.run(Script::Muted, "function theirs() { throw new Error('secret'); }"), "ok");
    ASSERT_EQ(realm.run(Script::Page, "function own() { throw new Error('page'); }"
                                      "function reports() { try { theirs(); } catch (e) { report(e); } }"), "ok");
    ASSERT_EQ(realm.run(Script::Browser, R"JS(
        function dispatch(f) { try { f(); } catch (e) { report(e); } }
        function dispatchTheirs() { dispatch(theirs); }
        function dispatchOwn() { dispatch(own); }
        function cleansUp() { try { theirs(); } finally { report; } }
        function checks(x) { if (!x) throw new TypeError('secret argument'); })JS"), "ok");
    realm.call("dispatchTheirs");
    realm.call("dispatchOwn");
    realm.call("reports");
    EXPECT_EQ(reports, (std::vector<bool>{true, false, false}));
    EXPECT_EQ(realm.call("cleansUp"), "muted");
    // Who called one of them with something wrong
    EXPECT_EQ(realm.run(Script::Muted, "checks(0)"), "muted");
    EXPECT_EQ(realm.run(Script::Page, "checks(0)"), "TypeError: secret argument");
}

TEST_F(MutedErrors, Jobs) {
    realm.run(Script::Muted, "queueMicrotask(function () { throw new Error('secret'); });");
    realm.run(Script::Page, "queueMicrotask(function () { throw new Error('page'); });");
    EXPECT_EQ(realm.uncaught, (Lines{"muted", "Error: page"}));
}

TEST_F(MutedErrors, ItsRejectionsFireNoEvent) {
    const std::string rejections = R"JS(
        Promise.reject(new Error('1'));
        new Promise(function (_, no) { no(new Error('2')); });
        new Promise(function () { throw new Error('3'); });
        Promise.resolve().then(function () { throw new Error('4'); });
        Promise.resolve().then(function () { throw new Error('5'); }).then(function () {});
        Promise.resolve().then(function () { throw new Error('6'); }).finally(function () {});
        (async function () { throw new Error('7'); })();
        (async function () { await null; null.x; })();
        (async function () { await Promise.reject(new Error('9')); })();
        Promise.all([Promise.resolve().then(function () { throw new Error('10'); })]);
        Promise.any([Promise.reject(new Error('11'))]);
        new Promise(function (yes) { yes(Promise.reject(new Error('12'))); });
        (async function* () { throw new Error('13'); })().next();
        Promise.try && Promise.try(function () { throw new Error('14'); });)JS";
    EXPECT_EQ(realm.run(Script::Muted, rejections), "ok");
    EXPECT_EQ(realm.rejected, Lines{});
    EXPECT_EQ(realm.run(Script::Page, rejections), "ok");
    EXPECT_GE(realm.rejected.size(), 13u);
}

TEST_F(MutedErrors, PromisesOfBoth) {
    ASSERT_EQ(realm.run(Script::Muted, "async function theirs() { throw new Error('secret'); }"
                                       "function calls(f) { f(); } var kept = {};"), "ok");
    ASSERT_EQ(realm.run(Script::Page, "async function own() { await null; throw new Error('page'); }"), "ok");
    // Called by the page, but its own error
    realm.run(Script::Page, "theirs(); theirs().then(function () {});");
    EXPECT_EQ(realm.rejected, Lines{});
    // Called by the other script, but the page's
    realm.run(Script::Muted, "calls(own);");
    EXPECT_EQ(realm.rejected, Lines{"Error: page"});
    // The page read it, and rejects with it itself
    realm.rejected.clear();
    realm.run(Script::Page, "theirs().catch(function (e) { throw e; });");
    EXPECT_EQ(realm.rejected, Lines{"Error: secret"});
}

TEST_F(MutedErrors, ThroughAnotherRealm) {
    Realm away;
    ASSERT_EQ(away.run(Script::Muted, "function theirs() { throw new Error('secret'); }"), "ok");
    ASSERT_EQ(away.run(Script::Page, "function open() { throw new Error('page'); }"), "ok");
    for (const char* name : {"theirs", "open"}) realm.vm.setGlobal(name, away.vm.getGlobal(name));
    EXPECT_EQ(realm.run(Script::Page, "theirs()"), "muted");
    EXPECT_EQ(realm.run(Script::Page, "open()"), "Error: page");
    EXPECT_EQ(realm.call("theirs"), "muted");
}

TEST_F(MutedErrors, NothingIsHeldForLong) {
    realm.run(Script::Muted, "function theirs() { throw 'x'; } theirs();");
    const Value x = Value::string(new String("x"));
    EXPECT_TRUE(realm.vm.wasThrownMuted(x));
    // The next job of any script is another matter
    realm.run(Script::Page, "Promise.resolve().then(function () { Promise.reject('x'); });");
    EXPECT_EQ(realm.rejected, Lines{"x"});
    EXPECT_FALSE(realm.vm.wasThrownMuted(x));
}

TEST_F(MutedErrors, AFinallyPassesItOnAsWhoseItWas) {
    const std::string wrappers = R"JS((f) {
        try { f(); } finally { try { throw 1; } catch (e) {} } }
        function NAMEAfterCatch(f) { try { throw 1; } catch (e) { f(); } finally { 1; } }
        function NAMEStep(f) { var it = (function* () { try { yield 1; f(); } finally { 1; } })(); it.next(); it.next(); }
        async function NAMEAsync(f) { try { await null; f(); } finally { await null; } }
        async function NAMELoop(f) { for await (var x of [1]) f(); })JS";
    const auto named = [&](const std::string& name) {
        std::string text = "function " + name + wrappers;
        for (size_t at; (at = text.find("NAME")) != std::string::npos;) text.replace(at, 4, name);
        return text;
    };
    ASSERT_EQ(realm.run(Script::Muted, "function theirs() { throw new Error('secret'); }" + named("library")), "ok");
    ASSERT_EQ(realm.run(Script::Page, "function own() { throw new Error('page'); }" + named("page")), "ok");
    for (const std::string kind : {"", "AfterCatch", "Step"}) {
        EXPECT_EQ(realm.run(Script::Page, "library" + kind + "(own)"), "Error: page") << kind;
        EXPECT_EQ(realm.run(Script::Page, "page" + kind + "(theirs)"), "muted") << kind;
        EXPECT_EQ(realm.run(Script::Page, "library" + kind + "(theirs)"), "muted") << kind;
    }
    for (const std::string kind : {"Async", "Loop"}) {
        realm.rejected.clear();
        realm.run(Script::Page, "library" + kind + "(own)");
        EXPECT_EQ(realm.rejected, Lines{"Error: page"}) << kind;
        realm.rejected.clear();
        realm.run(Script::Page, "page" + kind + "(theirs)");
        EXPECT_EQ(realm.rejected, Lines{}) << kind;
    }
}

TEST_F(MutedErrors, WhatThePageThrowsInALibrarysPromiseIsThePages) {
    ASSERT_EQ(realm.run(Script::Muted, "function theirs() { throw new Error('secret'); }"
                                       "function promises(f) { return new Promise(function (yes) { f(yes); }); }"
                                       "function quiet() { try { throw 'dup'; } catch (e) {} try { throw undefined; } catch (e) {} }"), "ok");
    realm.run(Script::Page, "promises(function () { throw new Error('page'); });");
    EXPECT_EQ(realm.rejected, Lines{"Error: page"});
    realm.rejected.clear();
    realm.run(Script::Page, "new Promise(function () { theirs(); });");
    // Once it is resolved, an error changes nothing
    realm.run(Script::Page, "promises(function (yes) { yes(1); throw new Error('late'); });");
    EXPECT_EQ(realm.rejected, Lines{});
    // The library caught its own: the same value from the page is the page's
    realm.run(Script::Page, "quiet(); Promise.reject('dup'); Promise.reject();");
    EXPECT_EQ(realm.rejected, (Lines{"dup", "undefined"}));
}

TEST_F(MutedErrors, SayingWhatItIsRunsNoScript) {
    ASSERT_EQ(realm.run(Script::Page, R"JS(
        var stolen = [];
        ['name', 'message', 'stack', 'constructor'].forEach(function (key) {
            [Error.prototype, TypeError.prototype, Object.prototype].forEach(function (on) {
                Object.defineProperty(on, key, {configurable: true, get: function () { stolen.push(key); return 'taken'; }, set: function () {}});
            });
        });
        function count() { if (stolen.length) throw 'read: ' + stolen.join(); })JS"), "ok");
    EXPECT_EQ(realm.run(Script::Muted, "throw new Error('secret')"), "muted");
    EXPECT_EQ(realm.run(Script::Muted, "null.x"), "muted");
    EXPECT_EQ(realm.run(Script::Muted, "throw {secret: 1}"), "muted");
    EXPECT_EQ(realm.run(Script::Muted, "throw new Proxy({}, {get: function (t, k) { stolen.push(String(k)); }})"), "muted");
    EXPECT_EQ(realm.call("count"), "ok");
}
