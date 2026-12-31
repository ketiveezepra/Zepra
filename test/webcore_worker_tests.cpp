// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * webcore_worker_tests.cpp - Dedicated workers (scripting/worker_bindings.cpp):
 * message round trips, structured clone, errors, terminate() and close(),
 * blob: and data: workers, importScripts, module workers, the worker scope;
 * MessagePorts in pages and workers (scripting/message_ports.cpp).
 */

#include <gtest/gtest.h>

#include "bytecode/bytecode_generator.hpp"
#include "browser/dom.hpp"
#include "html/html_parser.hpp"
#include "heap/heap.hpp"
#include "scripting/script_context.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Viewport size the layout engine reads (zepra_browser.cpp defines these)
int g_width = 1280;
int g_height = 800;

using namespace Zepra::WebCore;

namespace {

struct Page {
    std::unique_ptr<DOMDocument> doc;
    std::unique_ptr<ScriptContext> script;
    std::vector<std::string> console;
    std::map<std::string, std::string> files;   // path -> script body (missing: 404)
    std::vector<std::string> fetched;

    Page() {
        HTMLParser parser;
        doc = parser.parse("<html><head></head><body></body></html>");
        script = std::make_unique<ScriptContext>();
        script->setConsoleHandler([this](const std::string& level, const std::string& message) {
            console.push_back(level + ": " + message);
        });
        script->initialize(doc.get());
        script->setPageUrl("https://example.test/app/index.html");
        // Answers at once, on the calling thread
        script->setScriptFetcher([this](const std::string& url, ScriptFetchDone done) {
            fetched.push_back(url);
            const std::string prefix = "https://example.test";
            ScriptFetchResult result;
            auto file = url.compare(0, prefix.size(), prefix) == 0 ? files.find(url.substr(prefix.size())) : files.end();
            result.ok = file != files.end();
            if (result.ok) result.body = file->second;
            else result.error = "HTTP 404";
            done(std::move(result));
        });
    }

    std::string eval(const std::string& code) {
        ScriptResult r = script->evaluate(code, "test.js");
        EXPECT_TRUE(r.success) << r.error << "\n  in: " << code;
        return r.success ? r.value : "<error: " + r.error + ">";
    }

    /// Runs the event loop until `condition` (a script expression) is true
    bool pumpUntil(const std::string& condition, int timeoutMs = 3000) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < end) {
            script->processTimers();
            ScriptResult r = script->evaluate(condition, "cond.js");
            if (r.success && r.value == "true") return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return false;
    }

    /// Runs the event loop for `ms` milliseconds
    void pumpFor(int ms) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < end) {
            script->processTimers();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    bool consoleHas(const std::string& text) const {
        for (const auto& line : console) {
            if (line.find(text) != std::string::npos) return true;
        }
        return false;
    }
};

const char* kEcho = "onmessage = function (e) { postMessage(e.data); };";

}  // namespace

TEST(Workers, PostMessageRoundTripIsAsynchronous) {
    Page page;
    page.files["/app/echo.js"] =
        "self.onmessage = function (e) {"
        "  postMessage({ got: e.data, name: self.name, href: location.href, self: self === globalThis });"
        "};";
    EXPECT_EQ(page.eval(R"JS(
        var log = [];
        var w = new Worker('echo.js', { name: 'echo' });
        w.onmessage = function (e) { log.push(JSON.stringify(e.data) + ' ' + (e instanceof Event) + ' ' + (e.target === w)); };
        w.postMessage([1, 'two', { three: true }]);
        log.length)JS"), "0");
    ASSERT_TRUE(page.pumpUntil("log.length === 1")) << page.eval("log.join('|')");
    EXPECT_EQ(page.eval("log[0]"),
              "{\"got\":[1,\"two\",{\"three\":true}],\"name\":\"echo\","
              "\"href\":\"https://example.test/app/echo.js\",\"self\":true} true true");
    EXPECT_EQ(page.fetched.size(), 1u);
}

TEST(Workers, MessagesKeepTheirOrderAndListenersWork) {
    Page page;
    page.files["/app/echo.js"] =
        "var n = 0; addEventListener('message', function (e) { postMessage(++n + ':' + e.data); });";
    page.eval(R"JS(
        var log = [];
        var w = new Worker('/app/echo.js');
        w.addEventListener('message', function (e) { log.push(e.data); });
        for (var i = 0; i < 5; i++) w.postMessage('m' + i);
        0)JS");
    ASSERT_TRUE(page.pumpUntil("log.length === 5"));
    EXPECT_EQ(page.eval("log.join()"), "1:m0,2:m1,3:m2,4:m3,5:m4");
}

TEST(Workers, StructuredCloneKeepsTypesSharingAndCycles) {
    Page page;
    page.files["/app/echo.js"] = kEcho;
    page.eval(R"JS(
        var reply = null;
        var w = new Worker('echo.js');
        w.onmessage = function (e) { reply = e.data; };
        var buffer = new ArrayBuffer(8);
        var bytes = new Uint8Array(buffer); bytes[0] = 7; bytes[7] = 9;
        var floats = new Float32Array([1.5, -2]);
        var shared = { tag: 'shared' };
        var o = {
          n: -0.5, s: 'text', b: false, u: undefined, nul: null,
          date: new Date(86400000), re: /a+b/gi,
          map: new Map([['k', 1], [2, shared]]), set: new Set([1, 'x', shared]),
          bytes: bytes, view: new DataView(buffer, 4, 4), floats: floats, buffer: buffer,
          arr: [1, , 3], shared1: shared, shared2: shared,
          err: new TypeError('bad thing'), boxed: new Number(5),
          blob: new Blob(['hello'], { type: 'text/plain' })
        };
        o.self = o;
        w.postMessage(o);
        0)JS");
    ASSERT_TRUE(page.pumpUntil("reply !== null"));
    EXPECT_EQ(page.eval("[reply.n, reply.s, reply.b, 'u' in reply, reply.u, reply.nul].join()"), "-0.5,text,false,true,,");
    EXPECT_EQ(page.eval("reply.self === reply && reply !== o"), "true");
    EXPECT_EQ(page.eval("reply.date instanceof Date && reply.date.getTime()"), "86400000");
    EXPECT_EQ(page.eval("reply.re instanceof RegExp && reply.re.source + '/' + reply.re.flags"), "a+b/gi");
    EXPECT_EQ(page.eval("reply.map instanceof Map && reply.map.get('k') + ' ' + (reply.map.get(2) === reply.shared1)"), "1 true");
    EXPECT_EQ(page.eval("reply.set instanceof Set && reply.set.size + ' ' + reply.set.has('x')"), "3 true");
    EXPECT_EQ(page.eval("reply.shared1 === reply.shared2 && reply.shared1.tag"), "shared");
    EXPECT_EQ(page.eval("reply.bytes instanceof Uint8Array && reply.bytes.length + ':' + reply.bytes[0] + ':' + reply.bytes[7]"), "8:7:9");
    // Views of one buffer still share it after the trip
    EXPECT_EQ(page.eval("reply.bytes.buffer === reply.buffer && reply.view.buffer === reply.buffer"), "true");
    EXPECT_EQ(page.eval("reply.view instanceof DataView && reply.view.byteOffset + ':' + reply.view.getUint8(3)"), "4:9");
    EXPECT_EQ(page.eval("reply.floats instanceof Float32Array && Array.from(reply.floats).join()"), "1.5,-2");
    EXPECT_EQ(page.eval("reply.arr.length + ':' + reply.arr[2]"), "3:3");
    EXPECT_EQ(page.eval("reply.err instanceof TypeError && reply.err.message"), "bad thing");
    EXPECT_EQ(page.eval("reply.boxed instanceof Number && reply.boxed + 1"), "6");
    EXPECT_EQ(page.eval("reply.blob instanceof Blob && reply.blob.type + ':' + reply.blob.size"), "text/plain:5");
    page.eval("var text = null; reply.blob.text().then(function (t) { text = t; }); 0");
    ASSERT_TRUE(page.pumpUntil("text !== null"));
    EXPECT_EQ(page.eval("text"), "hello");
}

TEST(Workers, FunctionsAndSymbolsThrowDataCloneError) {
    Page page;
    page.files["/app/w.js"] =
        "onmessage = function () {"
        "  try { postMessage({ f: function () {} }); } catch (e) { postMessage(e.name + '|' + (e instanceof DOMException)); }"
        "};";
    EXPECT_EQ(page.eval(R"JS(
        var w = new Worker('w.js'), out = [], reply = null;
        w.onmessage = function (e) { reply = e.data; };
        try { w.postMessage(function named() {}); } catch (e) { out.push(e.name + ':' + /could not be cloned/.test(e.message)); }
        try { w.postMessage({ s: Symbol('x') }); } catch (e) { out.push(e.name); }
        w.postMessage('go');
        out.join())JS"), "DataCloneError:true,DataCloneError");
    ASSERT_TRUE(page.pumpUntil("reply !== null"));
    EXPECT_EQ(page.eval("reply"), "DataCloneError|true");
}

TEST(Workers, UncaughtErrorsReachWorkerOnerror) {
    Page page;
    page.files["/app/bad.js"] = "postMessage('before');\nthrow new Error('boom');";
    page.eval(R"JS(
        var events = [], messages = [];
        var w = new Worker('bad.js');
        w.onmessage = function (e) { messages.push(e.data); };
        w.onerror = function (e) {
          events.push(e.type + '|' + e.message + '|' + /bad\.js$/.test(e.filename) + '|' + (e instanceof ErrorEvent));
          e.preventDefault();
        };
        0)JS");
    ASSERT_TRUE(page.pumpUntil("events.length === 1"));
    EXPECT_EQ(page.eval("messages.join()"), "before");
    EXPECT_EQ(page.eval("events[0]"), "error|Uncaught Error: boom|true|true");
    // preventDefault() kept it out of the console
    EXPECT_FALSE(page.consoleHas("Uncaught Error: boom"));
}

TEST(Workers, UnhandledErrorsGoToTheConsoleAndSelfOnerrorCanHandleThem) {
    Page page;
    page.files["/app/bad.js"] = "setTimeout(function () { null.x; }, 0);";
    page.files["/app/handled.js"] =
        "self.onerror = function (message) { postMessage('handled: ' + message); return true; };"
        "throw new RangeError('quiet');";
    page.eval(R"JS(
        var got = [];
        var a = new Worker('bad.js');
        var b = new Worker('handled.js');
        b.onmessage = function (e) { got.push(e.data); };
        b.onerror = function () { got.push('page saw it'); };
        0)JS");
    ASSERT_TRUE(page.pumpUntil("got.length > 0"));
    page.pumpFor(30);
    EXPECT_EQ(page.eval("got.join()"), "handled: Uncaught RangeError: quiet");
    EXPECT_TRUE(page.consoleHas("Uncaught TypeError")) << (page.console.empty() ? "" : page.console.back());
}

TEST(Workers, TerminateStopsTheWorker) {
    Page page;
    page.files["/app/ticker.js"] = "var n = 0; setInterval(function () { postMessage(++n); }, 1);";
    page.eval(R"JS(
        var ticks = [];
        var w = new Worker('ticker.js');
        w.onmessage = function (e) { ticks.push(e.data); if (ticks.length === 2) w.terminate(); };
        0)JS");
    ASSERT_TRUE(page.pumpUntil("ticks.length >= 2"));
    page.pumpFor(50);
    EXPECT_EQ(page.eval("ticks.join()"), "1,2");
    // Posting to a terminated worker is a no-op
    EXPECT_EQ(page.eval("w.postMessage('x'); w.terminate(); 'ok'"), "ok");
}

TEST(Workers, TimersPassTheirExtraArguments) {
    Page page;
    page.files["/app/timers.js"] =
        "setTimeout(function (a, b) { postMessage(a + b.k + arguments.length); }, 0, 'x', { k: 'y' });"
        "var id = setInterval(function (o, step) { o.n += step; if (o.n > 20) { clearInterval(id); postMessage(o.n); } }, 1, { n: 1 }, 10);";
    page.eval("var got = []; var w = new Worker('timers.js'); w.onmessage = function (e) { got.push(e.data); }; 0");
    ASSERT_TRUE(page.pumpUntil("got.length === 2"));
    EXPECT_EQ(page.eval("got.sort().join()"), "21,xy2");
}

// Many timers due at once share the pump's time limit: the page gets turns
// between them
TEST(Workers, TimersDueTogetherDoNotHoldThePage) {
    Page page;
    page.files["/app/busy.js"] =
        "for (var i = 0; i < 20; i++) setTimeout(function (n) {"
        "  var end = performance.now() + 4; while (performance.now() < end); postMessage(n);"
        "}, 0, i);";
    page.eval("var got = [], w = new Worker('busy.js'); w.onmessage = function (e) { got.push(e.data); }; 0");
    int most = 0, before = 0;
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (before < 20 && std::chrono::steady_clock::now() < end) {
        page.script->processTimers();
        const int now = std::stoi(page.eval("got.length"));
        most = std::max(most, now - before);
        before = now;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    EXPECT_EQ(page.eval("got.join()"), "0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19");
    EXPECT_LT(most, 10);
}

TEST(Workers, CloseDropsLaterWork) {
    Page page;
    page.files["/app/once.js"] =
        "onmessage = function (e) { postMessage('got ' + e.data); close(); setTimeout(function () { postMessage('late'); }, 0); };";
    page.eval(R"JS(
        var got = [];
        var w = new Worker('once.js');
        w.onmessage = function (e) { got.push(e.data); };
        w.postMessage(1);
        0)JS");
    ASSERT_TRUE(page.pumpUntil("got.length === 1"));
    page.eval("w.postMessage(2); 0");
    page.pumpFor(40);
    EXPECT_EQ(page.eval("got.join()"), "got 1");
}

TEST(Workers, BlobAndDataUrlWorkers) {
    Page page;
    page.eval(R"JS(
        var got = [];
        var url = URL.createObjectURL(new Blob(['onmessage = function (e) { postMessage(e.data * 2 + " " + location.protocol); };'],
                                               { type: 'text/javascript' }));
        var a = new Worker(url);
        a.onmessage = function (e) { got.push(e.data); };
        a.postMessage(21);
        var b = new Worker('data:text/javascript,postMessage(%22from%20data%22)');
        b.onmessage = function (e) { got.push(e.data); };
        0)JS");
    ASSERT_TRUE(page.pumpUntil("got.length === 2"));
    EXPECT_EQ(page.eval("got.sort().join('|')"), "42 blob:|from data");
    EXPECT_TRUE(page.fetched.empty());
}

TEST(Workers, ImportScriptsRunsScriptsInOrderAndReportsFailures) {
    Page page;
    page.files["/app/lib/a.js"] = "var order = ['a']; function twice(x) { return 2 * x; }";
    page.files["/app/lib/b.js"] = "order.push('b');";
    page.files["/app/main.js"] =
        "importScripts('lib/a.js', '/app/lib/b.js');"
        "var r = [order.join(''), twice(4), typeof importScripts];"
        "try { importScripts('missing.js'); } catch (e) { r.push(e.name); }"
        "postMessage(r.join());";
    // A blob worker resolves relative URLs against the page
    page.eval(R"JS(
        var got = [];
        var w = new Worker('main.js');
        w.onmessage = function (e) { got.push(e.data); };
        var blob = new Worker(URL.createObjectURL(new Blob(["importScripts('lib/a.js'); postMessage('blob ' + twice(5));"])));
        blob.onmessage = function (e) { got.push(e.data); };
        0)JS");
    ASSERT_TRUE(page.pumpUntil("got.length === 2"));
    EXPECT_EQ(page.eval("got.sort().join('|')"), "ab,8,function,NetworkError|blob 10");
}

// What a worker imports is asked for as a module's imports are, what
// importScripts() loads as a classic script is
TEST(Workers, ImportsHaveAFetcherOfTheirOwn) {
    Page page;
    page.files["/app/classic.js"] = "importScripts('lib.js'); postMessage('classic');";
    page.files["/app/lib.js"] = "";
    page.files["/app/module.js"] = "import { v } from './dependency.js'; postMessage(v);";
    std::mutex mutex;
    std::vector<std::string> imported;
    page.script->setModuleFetchers([&](const std::string& url, ScriptFetchDone done) {
        { std::lock_guard<std::mutex> lock(mutex); imported.push_back(url); }
        ScriptFetchResult result;
        result.ok = true;
        result.body = "export const v = 'module';";
        done(std::move(result));
    }, nullptr);
    page.eval(R"JS(
        var got = [], workers = [new Worker('classic.js'), new Worker('module.js', { type: 'module' })];
        workers.forEach(function (w) { w.onmessage = function (e) { got.push(e.data); }; });
        0)JS");
    ASSERT_TRUE(page.pumpUntil("got.length === 2"));
    EXPECT_EQ(page.eval("got.sort().join()"), "classic,module");
    std::lock_guard<std::mutex> lock(mutex);
    EXPECT_EQ(imported, std::vector<std::string>{"https://example.test/app/dependency.js"});
    EXPECT_EQ(std::count(page.fetched.begin(), page.fetched.end(), "https://example.test/app/lib.js"), 1);
}

TEST(Workers, ModuleWorkersImport) {
    Page page;
    page.files["/app/dep.js"] = "export const answer = 42; export default function hi(n) { return 'hi ' + n; }";
    page.files["/app/mod.js"] =
        "import hi, { answer } from './dep.js';"
        "let blocked = 'no';"
        "try { importScripts('dep.js'); } catch (e) { blocked = e.name; }"
        "self.onmessage = (e) => postMessage(hi(e.data) + ' ' + answer + ' ' + blocked + ' ' + import.meta.url);";
    page.eval(R"JS(
        var got = [];
        var w = new Worker('mod.js', { type: 'module' });
        w.onmessage = function (e) { got.push(e.data); };
        w.postMessage('there');
        0)JS");
    ASSERT_TRUE(page.pumpUntil("got.length === 1"));
    EXPECT_EQ(page.eval("got[0]"), "hi there 42 TypeError https://example.test/app/mod.js");
}

TEST(Workers, BrowserInternalsAreOutOfAWorkersReach) {
    Page page;
    page.files["/app/reach.js"] = R"JS(
        var names = ['__zepraDefineGlobal', '__zepraReportThrown', '__zepraWorker', '__zepraPlatform', '__zepraWebSocketOpen',
                     '__zepraBlobRegistry', ' import()', ' webSockets'];
        var seen = names.filter(function (k) { return k in self; })
          .concat(Object.getOwnPropertyNames(self).filter(function (k) { return /zepra| /i.test(k); }));
        self.__zepraWorker = 'mine';
        setTimeout(function (extra) {
          postMessage([typeof __zepraDefineGlobal, __zepraWorker, extra, seen.length, seen].join('|'));
        }, 0, 'timer');
    )JS";
    page.eval("var got = ''; var w = new Worker('/app/reach.js'); w.onmessage = function (e) { got = e.data; };");
    EXPECT_TRUE(page.pumpUntil("got !== ''"));
    EXPECT_EQ(page.eval("got"), "undefined|mine|timer|0|");
}

TEST(Workers, WorkerScopeHasTheWorkerApisAndNoDocument) {
    Page page;
    page.files["/app/scope.js"] = R"JS(
        var checks = {
          scope: self instanceof WorkerGlobalScope && self instanceof DedicatedWorkerGlobalScope,
          noDom: typeof document === 'undefined' && typeof window === 'undefined',
          text: new TextDecoder().decode(new TextEncoder().encode('héllo')),
          url: new URL('../x?y=1', location.href).href,
          usp: new URLSearchParams('a=1&b=2').get('b'),
          blob: typeof Blob === 'function' && new Blob(['ab']).size,
          apis: [typeof fetch, typeof XMLHttpRequest, typeof setTimeout, typeof clearInterval, typeof queueMicrotask,
                 typeof structuredClone, typeof AbortController, typeof MessageChannel, typeof crypto.getRandomValues,
                 typeof performance.now, typeof atob, typeof Promise].join(),
          nav: typeof navigator.userAgent === 'string' && navigator.hardwareConcurrency > 0,
          loc: location.pathname + ' ' + location.origin + ' ' + location
        };
        queueMicrotask(function () {
          var mc = new MessageChannel();
          mc.port2.onmessage = function (e) { checks.channel = e.data; postMessage(JSON.stringify(checks)); };
          mc.port1.postMessage('via channel');
        });
    )JS";
    page.eval(R"JS(
        var got = null;
        var w = new Worker('scope.js');
        w.onmessage = function (e) { got = JSON.parse(e.data); };
        0)JS");
    ASSERT_TRUE(page.pumpUntil("got !== null"));
    EXPECT_EQ(page.eval("got.scope + ' ' + got.noDom"), "true true");
    EXPECT_EQ(page.eval("got.text"), "héllo");
    EXPECT_EQ(page.eval("got.url"), "https://example.test/x?y=1");
    EXPECT_EQ(page.eval("got.usp + ' ' + got.blob"), "2 2");
    EXPECT_EQ(page.eval("got.apis"),
              "function,function,function,function,function,function,function,function,function,function,function,function");
    EXPECT_EQ(page.eval("got.nav"), "true");
    EXPECT_EQ(page.eval("got.loc"), "/app/scope.js https://example.test https://example.test/app/scope.js");
    EXPECT_EQ(page.eval("got.channel"), "via channel");
}

TEST(Workers, FetchAndXhrInWorkers) {
    Page page;
    std::vector<std::string> requests;
    page.script->setFetchHandler([&requests](const FetchRequest& request, FetchDone done) {
        requests.push_back(request.method + " " + request.url + " " + request.body);
        FetchResponse response;
        response.status = 200;
        response.statusText = "OK";
        response.url = request.url;
        response.headers = {{"Content-Type", "application/json"}};
        response.body = "{\"ok\":true,\"n\":3}";
        done(std::move(response));
    });
    page.files["/app/net.js"] = R"JS(
        var out = [];
        fetch('data.json', { method: 'POST', body: 'payload' })
          .then(function (r) { out.push(r.status + ' ' + r.headers.get('content-type')); return r.json(); })
          .then(function (j) {
            out.push(j.n);
            return fetch('more.json').then(function (r) { return r.arrayBuffer(); });
          })
          .then(function (buf) {
            out.push(buf instanceof ArrayBuffer && buf.byteLength);
            var xhr = new XMLHttpRequest();
            xhr.open('GET', 'sync.json', false);
            xhr.send();
            out.push('sync ' + xhr.status + ' ' + JSON.parse(xhr.responseText).ok);
            var async = new XMLHttpRequest();
            async.responseType = 'json';
            async.onload = function () { out.push('async ' + async.response.n); postMessage(out.join('|')); };
            async.open('GET', '/x/async.json');
            async.send();
          })
          .catch(function (e) { postMessage('failed ' + e); });
    )JS";
    page.eval(R"JS(
        var got = null;
        var w = new Worker('net.js');
        w.onmessage = function (e) { got = e.data; };
        0)JS");
    ASSERT_TRUE(page.pumpUntil("got !== null"));
    EXPECT_EQ(page.eval("got"), "200 application/json|3|17|sync 200 true|async 3");
    ASSERT_EQ(requests.size(), 4u);
    EXPECT_EQ(requests[0], "POST https://example.test/app/data.json payload");
    EXPECT_EQ(requests[3], "GET https://example.test/x/async.json ");
}

TEST(Workers, LoadFailuresAndBadUrls) {
    Page page;
    EXPECT_EQ(page.eval(R"JS(
        var events = [];
        var w = new Worker('missing.js');
        w.onerror = function (e) { events.push(e.type + ' ' + (e instanceof ErrorEvent)); e.preventDefault(); };
        var errors = [];
        try { new Worker('https://other.test/w.js'); } catch (e) { errors.push(e.name); }
        try { Worker('x.js'); } catch (e) { errors.push(e.name); }
        try { new Worker('x.js', { type: 'wasm' }); } catch (e) { errors.push(e.name); }
        try { new Worker(URL.createObjectURL(new Blob(['1'])) + 'nope').onerror = function (e) { events.push('blob ' + e.type); }; } catch (e) { errors.push(e.name); }
        errors.join())JS"), "SecurityError,TypeError,TypeError");
    ASSERT_TRUE(page.pumpUntil("events.length === 2"));
    EXPECT_EQ(page.eval("events.sort().join('|')"), "blob error|error false");
}

TEST(Workers, NestedPageAndWorkerTimersInterleave) {
    Page page;
    page.files["/app/ping.js"] =
        "onmessage = function (e) { if (e.data < 5) postMessage(e.data + 1); else postMessage('done'); };";
    page.eval(R"JS(
        var trail = [];
        var w = new Worker('ping.js');
        w.onmessage = function (e) { trail.push(e.data); if (e.data !== 'done') w.postMessage(e.data + 1); };
        w.postMessage(0);
        0)JS");
    ASSERT_TRUE(page.pumpUntil("trail[trail.length - 1] === 'done'"));
    EXPECT_EQ(page.eval("trail.join()"), "1,3,5,done");
}

// =============================================================================
// Closing a page (beta plan step 1.4i): its VM's objects are freed, whatever
// was pending when it went
// =============================================================================

namespace {

using Zepra::Runtime::CellHeap;

// What the browser's event loop does after a page or worker is gone
void freeClosedRealms() {
    while (!CellHeap::current().collectClosedRealms()) {}
}

// The cells once closed pages are freed, and with them what the pages compiled
// of Zepra's own scripts: they share that code, and it goes when no call has
// used it for a few major collections
size_t cellsAtRest() {
    freeClosedRealms();
    for (unsigned i = 0; i < Zepra::Bytecode::bytecodeFlushAge() + 2; ++i) CellHeap::current().collect(CellHeap::Kind::Major);
    CellHeap::current().finalizeAll();
    return CellHeap::current().cellCount();
}

// The cells of a process with no page in it
size_t cellsWithNoPage() {
    { Page warmUp; }   // anything made once per process exists now
    return cellsAtRest();
}

bool canFree() { return CellHeap::current().freeingEnabled() && !CellHeap::verifyMode(); }

// Leaves something waiting of every kind that holds script values
const char* kBusyPage = R"JS(
  var log = [], big = [];
  for (var i = 0; i < 2000; i++) big.push({ n: i, f: function () { return big; } });
  setTimeout(function () { log.push('late timer'); }, 100000);
  setInterval(function () { log.push(big.length); }, 100000);
  requestAnimationFrame(function () { log.push('frame'); });
  fetch('/never.json').then(function (r) { log.push(r); });
  var xhr = new XMLHttpRequest(); xhr.open('GET', '/never.txt');
  xhr.onload = function () { log.push(xhr); }; xhr.send();
  var s = document.createElement('script'); s.src = '/never.js';
  s.onload = function () { log.push(s); }; document.head.appendChild(s);
  var pending = new Promise(function () {}); pending.then(function () { log.push(big); });
  (async function () { await pending; log.push('never'); })();
  var gen = (function* () { yield big; yield log; })(); gen.next();
  new MutationObserver(function (r) { log.push(r); }).observe(document.body, { childList: true, subtree: true });
  new IntersectionObserver(function (r) { log.push(r); }).observe(document.body);
  new ResizeObserver(function (r) { log.push(r); }).observe(document.body);
  var detached = document.createElement('div'); detached.innerHTML = '<p><b>x</b></p>'; detached.self = detached;
  document.body.addEventListener('click', function () { log.push(detached); });
  document.body.expando = { back: document.body, big: big };
  document.body.appendChild(document.createElement('p'));
  var weak = new WeakMap(); weak.set(document.body, big); var ref = new WeakRef(big);
  var registry = new FinalizationRegistry(function () { log.push('gone'); }); registry.register({}, 1);
)JS";

struct BusyPage : Page {
    std::vector<FetchDone> fetches;
    std::vector<ScriptFetchDone> scripts;

    BusyPage() {
        files["/app/worker.js"] =
            "var kept = []; setInterval(function () { kept.push({}); postMessage(kept.length); }, 1);"
            "onmessage = function (e) { kept.push(e.data); };";
        auto answering = [this](const std::string& url, ScriptFetchDone done) {
            auto file = files.find(url.substr(std::string("https://example.test").size()));
            if (file == files.end()) { scripts.push_back(std::move(done)); return; }  // stays pending
            ScriptFetchResult result;
            result.ok = true;
            result.body = file->second;
            done(std::move(result));
        };
        script->setScriptFetcher(answering);
        script->setFetchHandler([this](const FetchRequest&, FetchDone done) { fetches.push_back(std::move(done)); });
        eval(kBusyPage);
        eval("var fromWorker = 0; var w = new Worker('worker.js');"
             "w.onmessage = function (e) { fromWorker = e.data; }; w.postMessage({ big: big.slice(0, 3).length });");
        EXPECT_TRUE(pumpUntil("fromWorker > 1"));
        EXPECT_FALSE(fetches.empty());
        EXPECT_FALSE(scripts.empty());
    }
};

}  // namespace

TEST(ClosedPage, FreesEveryObjectOfAnEmptyPage) {
    if (!canFree()) GTEST_SKIP();
    // While the code that pages share stays, closing one frees all else at once
    const bool flushed = Zepra::Bytecode::bytecodeFlushEnabled();
    const unsigned age = Zepra::Bytecode::bytecodeFlushAge();
    Zepra::Bytecode::setBytecodeFlushing(false, age);
    const size_t none = cellsWithNoPage();
    auto page = std::make_unique<Page>();
    EXPECT_GT(CellHeap::current().cellCount(), none + 1000);
    page.reset();
    EXPECT_TRUE(CellHeap::current().hasClosedRealm());
    freeClosedRealms();
    EXPECT_FALSE(CellHeap::current().hasClosedRealm());
    EXPECT_EQ(CellHeap::current().cellCount(), none);
    Zepra::Bytecode::setBytecodeFlushing(flushed, age);
}

TEST(ClosedPage, FreesEverythingWithTimersFetchesWorkersAndObserversPending) {
    if (!canFree()) GTEST_SKIP();
    const size_t none = cellsWithNoPage();
    std::vector<FetchDone> fetches;
    std::vector<ScriptFetchDone> scripts;
    {
        BusyPage page;
        fetches = page.fetches;
        scripts = page.scripts;
    }
    EXPECT_EQ(cellsAtRest(), none);
    // The network answers after the page has gone
    for (auto& done : fetches) done({});
    for (auto& done : scripts) done({});
    EXPECT_EQ(cellsAtRest(), none);
}

// =============================================================================
// MessagePorts (scripting/message_ports.cpp)
// =============================================================================

namespace {

// Answers every number that comes through the port it is given with its double
const char* kDoubler =
    "onmessage = function (e) { var p = e.ports[0]; p.onmessage = function (m) { p.postMessage(m.data * 2); }; };";

// The errors of a transfer list, the same in a page and in a worker: `send` posts to somebody
const char* kPortErrors = R"JS(
  function portErrors(send) {
    var name = function (f) { try { f(); return 'none'; } catch (e) { return e instanceof DOMException ? e.name : e.constructor.name; } };
    var a = new MessageChannel(), b = new MessageChannel(), c = new MessageChannel(), d = new MessageChannel(), gone = new MessageChannel();
    gone.port1.postMessage(0, [c.port1]);
    d.port1.close();
    var bc = new BroadcastChannel('ports'), buffer = new ArrayBuffer(4), out = [
      name(function () { send({ p: a.port1 }); }),
      name(function () { send(0, [a.port1, a.port1]); }),
      name(function () { send(0, [c.port1]); }),
      name(function () { send(0, [d.port1]); }),
      name(function () { send(0, [{}]); }),
      name(function () { send(0, 5); }),
      name(function () { a.port1.postMessage(0, [a.port1]); }),
      name(function () { a.port1.postMessage({ p: b.port1 }, [b.port2]); }),
      name(function () { bc.postMessage(a.port1); }),
      name(function () { structuredClone(a.port1); }),
      name(function () { structuredClone(0, { transfer: [a.port1, a.port1] }); }),
      name(function () { send(function () {}, [a.port1, buffer]); }),
      name(function () { send({ get x() { b.port2.postMessage(0, [a.port2]); } }, [a.port2]); }),
      name(function () { new MessagePort(); }),
      buffer.byteLength,
      // What failed took nothing along
      name(function () { send(0, [a.port1]); }), name(function () { send(0, { transfer: [b.port2] }); }), name(function () { send(0, {}); })
    ];
    bc.close();
    return out.join();
  }
)JS";
const char* kPortErrorNames =
    "DataCloneError,DataCloneError,DataCloneError,DataCloneError,DataCloneError,TypeError,DataCloneError,DataCloneError,"
    "DataCloneError,DataCloneError,DataCloneError,DataCloneError,DataCloneError,TypeError,4,none,none,none";

}  // namespace

TEST(WorkerPorts, APortAndABufferMoveToAWorker) {
    Page page;
    page.files["/app/port.js"] = R"JS(
        onmessage = function (e) {
          var p = e.ports[0];
          postMessage([e.data.p === p, p instanceof MessagePort, p instanceof EventTarget, Object.isFrozen(e.ports), e.ports.length,
                       e.data.buf.byteLength].join());
          p.onmessage = function (m) { p.postMessage([m.data * 2, m.target === p, m.isTrusted, m.ports.length].join(':')); };
        };)JS";
    page.eval(R"JS(
        var c = new MessageChannel(), back = [], info, buf = new ArrayBuffer(8);
        c.port1.onmessage = function (e) { back.push(e.data); };
        var w = new Worker('port.js'); w.onmessage = function (e) { info = e.data; };
        c.port1.postMessage(1);
        w.postMessage({ p: c.port2, buf: buf }, [c.port2, buf]);
        c.port1.postMessage(2); 0)JS");
    EXPECT_EQ(page.eval("buf.byteLength"), "0");
    ASSERT_TRUE(page.pumpUntil("back.length === 2"));
    EXPECT_EQ(page.eval("info"), "true,true,true,true,1,8");
    EXPECT_EQ(page.eval("back.join()"), "2:true:true:0,4:true:true:0");
}

TEST(WorkerPorts, AWorkerSendsPortsOfItsOwn) {
    Page page;
    page.files["/app/own.js"] =
        "var c = new MessageChannel(), buf = new ArrayBuffer(3);"
        "c.port1.onmessage = function (e) { c.port1.postMessage('heard ' + e.data); };"
        "postMessage({ p: c.port2, buf: buf }, { transfer: [c.port2, buf] }); postMessage(buf.byteLength);";
    page.eval(R"JS(
        var log = [], w = new Worker('own.js');
        w.onmessage = function (e) {
          if (typeof e.data === 'number') { log.push(e.data, e.ports.length); return; }
          var p = e.ports[0];
          log.push(e.data.p === p, p instanceof MessagePort, Object.isFrozen(e.ports), e.data.buf.byteLength);
          p.onmessage = function (m) { log.push(m.data); };
          p.postMessage('you');
        }; 0)JS");
    ASSERT_TRUE(page.pumpUntil("log.length === 7"));
    EXPECT_EQ(page.eval("log.join()"), "true,true,true,3,0,0,heard you");
}

TEST(WorkerPorts, TwoWorkersTalkThroughAChannelOfThePage) {
    Page page;
    // The first sends a port of its own through the one that came
    page.files["/app/first.js"] =
        "onmessage = function (e) { var c = new MessageChannel(); c.port1.onmessage = function (m) { postMessage(m.data); };"
        " e.ports[0].postMessage('take this', [c.port2]); };";
    page.files["/app/second.js"] =
        "onmessage = function (e) { e.ports[0].onmessage = function (m) { m.ports[0].postMessage(m.data + ', straight back'); }; };";
    page.eval("var c = new MessageChannel(), got, a = new Worker('first.js'), b = new Worker('second.js');"
              "a.onmessage = function (e) { got = e.data; };"
              "a.postMessage(0, [c.port1]); b.postMessage(0, [c.port2]);");
    ASSERT_TRUE(page.pumpUntil("got !== undefined"));
    EXPECT_EQ(page.eval("got"), "take this, straight back");
}

TEST(WorkerPorts, AListenerAloneDoesNotStartAPort) {
    Page page;
    page.files["/app/lazy.js"] =
        "var p, got = []; onmessage = function (e) {"
        "  if (e.ports.length) { p = e.ports[0]; p.addEventListener('message', function (m) { got.push(m.data); }); return; }"
        "  if (e.data === 'start') p.start(); postMessage(got.join()); };";
    page.eval("var c = new MessageChannel(), log = [], here = [], w = new Worker('lazy.js');"
              "w.onmessage = function (e) { log.push(e.data); };"
              "w.postMessage(0, [c.port2]); c.port1.postMessage('a'); c.port1.postMessage('b'); w.postMessage('look');"
              "c.port1.addEventListener('message', function (e) { here.push(e.data); });");
    ASSERT_TRUE(page.pumpUntil("log.length === 1"));
    page.pumpFor(10);
    page.eval("w.postMessage('start');");
    ASSERT_TRUE(page.pumpUntil("log.length === 2"));
    page.pumpFor(10);
    page.eval("w.postMessage('look');");
    ASSERT_TRUE(page.pumpUntil("log.length === 3"));
    EXPECT_EQ(page.eval("log.join('|')"), "||a,b") << "start() delivers in tasks of their own";
    // The page's own ports are the same
    page.eval("var d = new MessageChannel(); d.port1.addEventListener('message', function (e) { here.push(e.data); }, { once: true });"
              "d.port2.postMessage(1); d.port2.postMessage(2);");
    page.pumpFor(10);
    EXPECT_EQ(page.eval("here.length"), "0");
    page.eval("d.port1.start();");
    page.pumpFor(10);
    EXPECT_EQ(page.eval("here.join()"), "1");
}

TEST(WorkerPorts, MessagesKeepTheirOrderWhileThePortMoves) {
    Page page;
    // It gives the port back, once it has read a message
    page.files["/app/relay.js"] =
        "onmessage = function (e) { var p = e.ports[0]; p.onmessage = function (m) { p.onmessage = null; postMessage(m.data, [p]); }; };";
    page.eval(R"JS(
        var c = new MessageChannel(), got = [], n = 0, w = new Worker('relay.js'), rounds = 0;
        c.port2.start();
        var send = function (count) { while (count--) c.port1.postMessage(++n); };
        send(3);
        w.postMessage(0, [c.port2]);
        send(3);
        w.onmessage = function (e) {
          got.push(e.data);
          send(2);
          if (++rounds < 3) { w.postMessage(0, [e.ports[0]]); send(2); return; }
          e.ports[0].onmessage = function (m) { got.push(m.data); };
        }; 0)JS");
    ASSERT_TRUE(page.pumpUntil("n === 16 && got.length === 16"));
    EXPECT_EQ(page.eval("got.join()"), "1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16");
}

TEST(WorkerPorts, RefusedTransfersInAPageAndInAWorker) {
    Page page;
    page.files["/app/errors.js"] = std::string(kPortErrors) +
        "postMessage('result ' + portErrors(function (d, t) { postMessage(d, t); }));";
    page.files["/app/quiet.js"] = "onmessage = function () {};";
    page.eval(std::string(kPortErrors) + "var w = new Worker('quiet.js'), here = portErrors(function (d, t) { w.postMessage(d, t); });");
    EXPECT_EQ(page.eval("here"), kPortErrorNames);
    page.eval("var there, v = new Worker('errors.js'); v.onmessage = function (e) { if (/^result/.test(e.data)) there = e.data.slice(7); };");
    ASSERT_TRUE(page.pumpUntil("there !== undefined"));
    EXPECT_EQ(page.eval("there"), kPortErrorNames);
}

TEST(WorkerPorts, StructuredCloneMovesAPort) {
    const std::string code = R"JS(
        var c = new MessageChannel(), got = [];
        c.port1.postMessage('before');
        var made = structuredClone({ p: c.port2, again: c.port2 }, { transfer: [c.port2] });
        got.push(made.p !== c.port2, made.p === made.again, made.p instanceof MessagePort);
        made.p.onmessage = function (e) { got.push(e.data); if (e.data === 'after') report(got.join()); };
        c.port2.postMessage('nobody hears a port that moved');
        c.port1.onmessage = function (e) { got.push('wrong ' + e.data); };
        c.port1.postMessage('after');)JS";
    Page page;
    page.eval("var here; var report = function (text) { here = text; };" + code);
    ASSERT_TRUE(page.pumpUntil("here !== undefined"));
    EXPECT_EQ(page.eval("here"), "true,true,true,before,after");
    page.files["/app/clone.js"] = "var report = postMessage;" + code;
    page.eval("var there, w = new Worker('clone.js'); w.onmessage = function (e) { there = e.data; };");
    ASSERT_TRUE(page.pumpUntil("there !== undefined"));
    EXPECT_EQ(page.eval("there"), "true,true,true,before,after");
}

TEST(WorkerPorts, ThePortsOfAnEndedWorkerAreDead) {
    Page page;
    page.files["/app/doubler.js"] = kDoubler;
    page.files["/app/closes.js"] =
        "onmessage = function (e) { e.ports[0].postMessage('last words'); close(); e.ports[0].postMessage('and more'); };";
    page.eval("var c = new MessageChannel(), got = []; c.port1.onmessage = function (e) { got.push(e.data); };"
              "var w = new Worker('doubler.js'); w.postMessage(0, [c.port2]); c.port1.postMessage(1);");
    ASSERT_TRUE(page.pumpUntil("got.length === 1"));
    // Terminated with messages on their way both to it and in it
    page.eval("var d = new MessageChannel(); d.port1.onmessage = function (e) { got.push(e.data); };"
              "c.port1.postMessage(5); w.postMessage(0, [d.port2]); d.port1.postMessage(6); w.terminate();"
              "c.port1.postMessage(7); d.port1.postMessage(8); c.port1.postMessage(9, [new MessageChannel().port1]);");
    page.pumpFor(20);
    page.eval("c.port1.postMessage(10); d.port1.close();");
    EXPECT_EQ(page.eval("got.join()"), "2");
    // What a worker sent before close() took effect still arrives
    page.eval("var f = new MessageChannel(); f.port1.onmessage = function (e) { got.push(e.data); };"
              "var v = new Worker('closes.js'); v.postMessage(0, [f.port2]);");
    ASSERT_TRUE(page.pumpUntil("got.length === 3"));
    page.eval("f.port1.postMessage('hello?');");
    page.pumpFor(10);
    EXPECT_EQ(page.eval("got.join()"), "2,last words,and more");
}

TEST(WorkerPorts, ClosedPortsAndPortsSentToThemselves) {
    Page page;
    page.eval(R"JS(
        var got = [], c = new MessageChannel();
        c.port2.onmessage = function (e) { got.push(e.data); };
        c.port1.postMessage('sent before close');
        c.port1.close(); c.port1.close();
        c.port1.postMessage('sent after');
        c.port2.postMessage('to nobody');
        // The port the message is for goes in it: both are lost, without an error
        var d = new MessageChannel();
        d.port1.postMessage(0, [d.port2]);
        d.port1.postMessage(1);
        // A closed port gets nothing more
        var f = new MessageChannel();
        f.port2.onmessage = function (e) { got.push('wrong ' + e.data); };
        f.port1.postMessage(1); f.port2.close(); f.port1.postMessage(2); 0)JS");
    page.pumpFor(20);
    EXPECT_EQ(page.eval("got.join()"), "sent before close");
}

TEST(WorkerPorts, AListenerThatThrowsDoesNotStopTheOthers) {
    Page page;
    page.eval("var got = [], errors = []; window.onerror = function (m) { errors.push(m); return true; }; var c = new MessageChannel();"
              "c.port1.onmessage = function (e) { got.push('handler'); throw new Error('one'); };"
              "c.port1.addEventListener('message', function () { got.push('listener'); });"
              "c.port1.addEventListener('message', { handleEvent: function (e) { got.push('object'); e.stopImmediatePropagation(); } });"
              "c.port1.addEventListener('message', function () { got.push('never'); });"
              "c.port2.postMessage(0);");
    ASSERT_TRUE(page.pumpUntil("got.length === 3 && errors.length === 1"));
    page.pumpFor(10);
    EXPECT_EQ(page.eval("got.join()"), "handler,listener,object");
}

TEST(WorkerPorts, PortsLiveThroughCollections) {
    if (!canFree()) GTEST_SKIP();
    Page page;
    page.files["/app/doubler.js"] = kDoubler;   // (nothing but the pipe keeps its port)
    page.eval("var got = [], sent = 0; var w = new Worker('doubler.js');"
              "var ask = (function () { var c = new MessageChannel(); w.postMessage(0, [c.port2]);"
              "  c.port1.onmessage = function (e) { got.push(e.data); }; return function (n) { c.port1.postMessage(n); }; })();"
              // Here nothing but the message that waits does
              "(function () { var d = new MessageChannel(); d.port1.onmessage = function (e) { got.push(e.data); }; d.port2.postMessage('kept'); })();");
    CellHeap::current().collect(CellHeap::Kind::Major);
    for (int i = 1; i <= 6; ++i) {
        page.eval("ask(" + std::to_string(i) + ");");
        CellHeap::current().collect(i % 2 ? CellHeap::Kind::Minor : CellHeap::Kind::Major);
        ASSERT_TRUE(page.pumpUntil("got.indexOf(" + std::to_string(2 * i) + ") >= 0")) << i;
        CellHeap::current().collect(i % 2 ? CellHeap::Kind::Major : CellHeap::Kind::Minor);
    }
    EXPECT_EQ(page.eval("got.join()"), "kept,2,4,6,8,10,12");
}

TEST(WorkerPorts, ChannelsNobodyReachesAreFreed) {
    if (!canFree()) GTEST_SKIP();
    Page page;
    const std::string make =
        "(function () { for (var i = 0; i < 500; i++) { var c = new MessageChannel(); c.port1.onmessage = function () {};"
        " c.port2.postMessage(0, [new MessageChannel().port1]); } })();";
    size_t cells[3] = {};
    for (size_t& count : cells) {
        page.eval(make);
        page.pumpFor(100);
        while (page.script->wantsFrame()) page.pumpFor(5);
        CellHeap::current().collect(CellHeap::Kind::Major);
        CellHeap::current().collect(CellHeap::Kind::Major);
        count = CellHeap::current().cellCount();
    }
    EXPECT_LT(cells[2], cells[1] + 500) << "500 channels have thousands of cells";
}

// A channel for each question: the worker answers and drops its port, which
// it never started
TEST(WorkerPorts, AnsweredChannelsToAWorkerAreFreed) {
    if (!canFree()) GTEST_SKIP();
    Page page;
    page.files["/app/answers.js"] = "onmessage = function (e) { e.ports[0].postMessage(e.data); };";
    page.eval("var answers = 0, w = new Worker('answers.js');");
    size_t cells[3] = {};
    for (int round = 0; round < 3; ++round) {
        page.eval("(function () { for (var i = 0; i < 200; i++) { var c = new MessageChannel();"
                  " c.port1.onmessage = function () { answers++; }; w.postMessage(i, [c.port2]); } })();");
        ASSERT_TRUE(page.pumpUntil("answers === " + std::to_string(200 * (round + 1)), 20000)) << round;
        while (page.script->wantsFrame()) page.pumpFor(5);
        // One frees the worker's ends, the next the page's
        for (int i = 0; i < 4; ++i) CellHeap::current().collect(CellHeap::Kind::Major);
        cells[round] = CellHeap::current().cellCount();
    }
    EXPECT_LT(cells[2], cells[1] + 200) << "200 channels have many hundreds of cells";
}

TEST(ClosedPage, FreesPortsSharedWithAWorkerAndMessagesOnTheirWay) {
    if (!canFree()) GTEST_SKIP();
    const size_t none = cellsWithNoPage();
    {
        Page page;
        page.files["/app/doubler.js"] = kDoubler;
        page.eval("var got, c = new MessageChannel(), w = new Worker('doubler.js'); c.port1.onmessage = function (e) { got = e.data; };"
                  "w.postMessage(0, [c.port2]); c.port1.postMessage(4);");
        ASSERT_TRUE(page.pumpUntil("got === 8"));
        page.eval("var d = new MessageChannel(), f = new MessageChannel(); d.port1.postMessage(0, [f.port1]);"
                  "w.postMessage(0, [d.port2]); c.port1.postMessage(5); f.port2.postMessage(6);");
    }
    EXPECT_EQ(cellsAtRest(), none);
}

// The browser makes the new page's context before it drops the old one
TEST(ClosedPage, NavigatingAwayFreesTheOldPageAndKeepsTheNewOne) {
    if (!canFree()) GTEST_SKIP();
    const size_t none = cellsWithNoPage();
    auto old = std::make_unique<BusyPage>();
    auto next = std::make_unique<BusyPage>();
    const size_t both = CellHeap::current().cellCount();
    old.reset();
    freeClosedRealms();
    const size_t one = CellHeap::current().cellCount();
    EXPECT_LT(one, none + (both - none) * 2 / 3);
    // The page that stays works on, through every collection that follows
    EXPECT_EQ(next->eval("big.length + ' ' + big[7].f()[8].n + ' ' + (gen.next().value === log) + ' ' +"
                         " (document.body.expando.back === document.body) + ' ' + weak.get(document.body).length +"
                         " ' ' + ref.deref().length + ' ' + detached.firstChild.firstChild.textContent"),
              "2000 8 true true 2000 2000 x");
    EXPECT_TRUE(next->pumpUntil("fromWorker > 5"));
    for (auto& done : next->fetches) done({});
    EXPECT_TRUE(next->pumpUntil("log.length > 0"));
    CellHeap::current().collect(CellHeap::Kind::Minor);
    CellHeap::current().collect(CellHeap::Kind::Major);
    EXPECT_EQ(next->eval("eval('(function () { return new Map([[1, big.length]]).get(1); })')()"), "2000");
    next.reset();
    EXPECT_EQ(cellsAtRest(), none);
}

// A terminated worker's VM goes while its page stays
TEST(ClosedPage, ATerminatedWorkersObjectsAreFreed) {
    if (!canFree()) GTEST_SKIP();
    cellsWithNoPage();
    Page page;
    page.files["/app/w.js"] = "postMessage(1);";
    const std::string start = "var got = 0; var w = new Worker('w.js'); w.onmessage = function (e) { got = e.data; };";
    const std::string stop = "w.terminate(); w = null;";
    size_t after[3] = {};
    for (size_t& cells : after) {
        page.eval(start);
        ASSERT_TRUE(page.pumpUntil("got === 1"));
        page.eval(stop);
        page.pumpFor(20);
        CellHeap::current().realmClosed();   // the page's own garbage too
        freeClosedRealms();
        cells = CellHeap::current().cellCount();
    }
    EXPECT_LT(after[2], after[1] + 200) << "a worker's VM has thousands";
}
