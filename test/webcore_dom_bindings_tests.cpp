// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * webcore_dom_bindings_tests.cpp - Page scripts change the real DOM: live
 * wrappers (one object per node), every mutation reaching the C++ tree,
 * DOM events, the lifetime of nodes scripts remove, window as the global
 * object, and localStorage/sessionStorage with their events.
 */

#include <gtest/gtest.h>

#include "page_services_for_tests.hpp"

#include "browser/user_agent.hpp"

#include "browser/dom.hpp"
#include "html/html_parser.hpp"
#include "scripting/dom_bindings.hpp"
#include "scripting/page_url.hpp"
#include "scripting/script_context.hpp"
#include "scripting/web_storage.hpp"
#include "runtime/execution/vm.hpp"
#include "heap/heap.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <strings.h>
#include <filesystem>
#include <fstream>

#include <map>
#include <memory>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

// Viewport size the layout engine reads (zepra_browser.cpp defines these)
int g_width = 1280;
int g_height = 800;

using namespace Zepra::WebCore;
using ZepraBrowser::Broker::FrameToken;
using ZepraBrowser::Broker::TestBrowser;

namespace {

struct Page {
    std::unique_ptr<DOMDocument> doc;
    std::unique_ptr<ScriptContext> script;
    std::vector<std::string> console;

    explicit Page(const std::string& html) {
        HTMLParser parser;
        doc = parser.parse(html);
        script = std::make_unique<ScriptContext>();
        script->setConsoleHandler([this](const std::string& level, const std::string& message) {
            console.push_back(level + ": " + message);
        });
        script->initialize(doc.get());
    }

    /// Runs code and returns its completion value as a string
    std::string eval(const std::string& code) {
        ScriptResult r = script->evaluate(code, "test.js");
        EXPECT_TRUE(r.success) << r.error << "\n  in: " << code;
        return r.success ? r.value : "<error: " + r.error + ">";
    }

    DOMElement* byId(const std::string& id) { return doc->getElementById(id); }
};

const char* kPage = R"(<!DOCTYPE html><html><head><title> Live  DOM </title></head><body>
<div id="root" class="box main"><p id="first">one</p><p id="second" class="note">two</p></div>
<ul id="list"><li>a</li><li class="x">b</li></ul>
</body></html>)";

}  // namespace

TEST(DomBindings, OneWrapperPerNode) {
    Page page(kPage);
    EXPECT_EQ(page.eval("document.getElementById('root') === document.getElementById('root')"), "true");
    EXPECT_EQ(page.eval("document.querySelector('#first') === document.getElementById('root').firstElementChild"), "true");
    EXPECT_EQ(page.eval("document.body === document.documentElement.lastElementChild"), "true");
    EXPECT_EQ(page.eval("document.getElementById('first').parentNode === document.getElementById('root')"), "true");
    EXPECT_EQ(page.eval("document.getElementById('root').tagName + ' ' + document.title"), "DIV Live DOM");
}

TEST(DomBindings, InterfacesAndInstanceof) {
    Page page(kPage);
    EXPECT_EQ(page.eval("[document.body instanceof HTMLBodyElement, document.body instanceof HTMLElement,"
                        " document.body instanceof Element, document.body instanceof Node,"
                        " document.body instanceof EventTarget, document instanceof HTMLDocument,"
                        " document.createElement('canvas') instanceof HTMLCanvasElement,"
                        " document.createTextNode('t') instanceof Text, window instanceof EventTarget].join()"),
              "true,true,true,true,true,true,true,true,true");
    EXPECT_EQ(page.eval("String(document.getElementById('root'))"), "[object HTMLDivElement]");
    EXPECT_EQ(page.eval("Node.ELEMENT_NODE + document.body.TEXT_NODE"), "4");
}

TEST(DomBindings, TimersPassTheirExtraArguments) {
    Page page(kPage);
    page.eval("var seen = [];"
              "setTimeout(function () { seen.push(arguments.length); }, 0);"
              "setTimeout(function (a, b, c) { seen.push(a + b.k + c + arguments.length); }, 0, 'x', { k: 'y' }, undefined);"
              "var turns = 0, id = setInterval(function (o, step) {"
              "  o.n += step; if (++turns === 2) { clearInterval(id); seen.push(o.n); }"
              "}, 0, { n: 1 }, 10);"
              "clearTimeout(setTimeout(function (a) { seen.push(a); }, 0, 'cleared'));");
    // The arguments are held by the timer alone while it waits
    Zepra::Runtime::CellHeap::current().collect();
    // Reuses freed cells. Kept short: sanitizer builds are slow and scripts have a time limit
    page.eval("for (var i = 0, junk; i < 5000; i++) junk = { i: i, s: 'junk' + i }; 0");
    for (int i = 0; i < 5; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
        page.script->processTimers();
    }
    EXPECT_EQ(page.eval("seen.join()"), "0,xyundefined3,21");
}

// At its deadline a turn stops between two tasks, after one at least
TEST(DomBindings, TasksStopAtTheDeadlineAndGoOn) {
    Page page(kPage);
    page.eval("var seen = []; for (var i = 0; i < 4; i++) setTimeout(function (n) { seen.push(n); }, 0, i);"
              "setInterval(function () { seen.push('i'); }, 0); 0");
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
    const auto passed = std::chrono::steady_clock::now();
    page.script->processTimers(passed);
    EXPECT_EQ(page.eval("seen.join()"), "0");
    EXPECT_TRUE(page.script->tasksWait());
    EXPECT_TRUE(page.script->wantsFrame());
    // Each later turn goes on where that one stopped, in the timers' order
    for (int i = 0; i < 40 && page.eval("seen.length > 4") != "true"; ++i) page.script->processTimers(passed);
    EXPECT_EQ(page.eval("seen.slice(0, 5).join()"), "0,1,2,3,i");
    // Without one everything that is due runs
    page.eval("for (var i = 0; i < 9; i++) setTimeout(function () { seen.push('x'); }, 0); 0");
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
    page.script->processTimers();
    EXPECT_EQ(page.eval("seen.filter(function (s) { return s === 'x'; }).length"), "9");
    EXPECT_FALSE(page.script->tasksWait());
}

// One Chrome-compatible User-Agent ending in Zepra's name (beta plan Step 2.1)
TEST(DomBindings, NavigatorIdentity) {
    Page page(kPage);
    EXPECT_EQ(page.eval("navigator.userAgent"), Zepra::Networking::kUserAgent);
    EXPECT_EQ(page.eval("/^Mozilla\\/5\\.0 \\(.*\\) AppleWebKit\\/537\\.36 .* Chrome\\/\\d+.* Zepra\\/0\\.1$/.test(navigator.userAgent)"),
              "true");
    EXPECT_EQ(page.eval("'Mozilla/' + navigator.appVersion === navigator.userAgent"), "true");
    EXPECT_EQ(page.eval("navigator.platform"), Zepra::Networking::kNavigatorPlatform);
    EXPECT_EQ(page.eval("[navigator.appName, navigator.appCodeName, navigator.product].join()"), "Netscape,Mozilla,Gecko");
}

TEST(MutationObserver, ChildListRecordsArriveInAMicrotask) {
    Page page(kPage);
    page.eval("var seen = []; var root = document.getElementById('root');"
              "var mo = new MutationObserver(function (records, observer) {"
              "  seen.push(records.length + ':' + (observer === mo) + ':' + (this === mo));"
              "  records.forEach(function (r) {"
              "    seen.push(r.type + ' +' + r.addedNodes.length + ' -' + r.removedNodes.length +"
              "              ' prev=' + (r.previousSibling && r.previousSibling.id) +"
              "              ' next=' + (r.nextSibling && r.nextSibling.id) + ' ' + (r instanceof MutationRecord));"
              "  });"
              "});"
              "mo.observe(root, { childList: true });"
              "var p = document.createElement('p'); p.id = 'third'; root.appendChild(p);"
              "root.removeChild(document.getElementById('first'));"
              "seen.push('sync done');");
    // Both records come in one batch, after the script
    EXPECT_EQ(page.eval("seen.join(' | ')"),
              "sync done | 2:true:true | childList +1 -0 prev=second next=null true | "
              "childList +0 -1 prev=null next=second true");
}

TEST(MutationObserver, SubtreeAttributesAndCharacterData) {
    Page page(kPage);
    page.eval("var seen = []; var mo = new MutationObserver(function (records) {"
              "  records.forEach(function (r) { seen.push(r.type + ':' + (r.target.id || r.target.nodeName) + ':' +"
              "    r.attributeName + ':' + r.oldValue); }); });"
              "mo.observe(document.body, { subtree: true, attributeOldValue: true, characterDataOldValue: true,"
              "                            attributeFilter: ['class', 'title'] });"
              "var second = document.getElementById('second');"
              "second.className = 'changed';"
              "second.setAttribute('data-x', '1');"      // filtered out
              "second.title = 'hello';"
              "second.firstChild.data = 'TWO';");
    EXPECT_EQ(page.eval("seen.join(' ')"),
              "attributes:second:class:note attributes:second:title:null characterData:#text:null:two");
    // Without subtree, a change below the target is not seen
    page.eval("seen = []; mo.disconnect(); mo.observe(document.body, { attributes: true });"
              "second.className = 'again'; document.body.setAttribute('data-y', '2');");
    EXPECT_EQ(page.eval("seen.join(' ')"), "attributes:BODY:data-y:null");
}

TEST(MutationObserver, TakeRecordsDisconnectAndErrors) {
    Page page(kPage);
    page.eval("var calls = 0; var mo = new MutationObserver(function () { calls++; });"
              "mo.observe(document.getElementById('list'), { childList: true });"
              "document.getElementById('list').appendChild(document.createElement('li'));"
              "var taken = mo.takeRecords();");
    // takeRecords() empties the queue, so the callback never runs
    EXPECT_EQ(page.eval("taken.length + ',' + taken[0].type + ',' + calls"), "1,childList,0");
    page.eval("mo.disconnect(); document.getElementById('list').appendChild(document.createElement('li'));");
    EXPECT_EQ(page.eval("calls"), "0");
    EXPECT_EQ(page.eval("(function () { try { mo.observe(document.body, {}); } catch (e) { return e.name; } })()"),
              "TypeError");
    EXPECT_EQ(page.eval("(function () { try { new MutationObserver(1); } catch (e) { return e.name; } })()"),
              "TypeError");
    // An error in a callback goes to the console and does not stop other observers
    page.eval("var ok = 0;"
              "new MutationObserver(function () { throw new Error('boom'); }).observe(document.body, { attributes: true });"
              "new MutationObserver(function () { ok++; }).observe(document.body, { attributes: true });"
              "document.body.setAttribute('x', '1');");
    EXPECT_EQ(page.eval("ok"), "1");
    bool reported = false;
    for (const auto& line : page.console) reported = reported || line.find("boom") != std::string::npos;
    EXPECT_TRUE(reported);
}

TEST(DomBindings, WindowIsTheGlobalObject) {
    Page page(kPage);
    // var and function declarations at script level are window properties
    EXPECT_EQ(page.eval("var answer = 42; function hello() { return 'hi'; }"
                        " [window.answer, window.hello(), 'answer' in window].join()"),
              "42,hi,true");
    // What a bundle puts on window is a bare global in later scripts (UMD, jQuery's $)
    page.eval("(function (root) { root.Lib = { v: 7 }; root.$ = function () { return 'jq'; }; })(this);");
    EXPECT_EQ(page.eval("Lib.v + ',' + $()"), "7,jq");
    EXPECT_EQ(page.eval("this === window && globalThis === window && self === window"), "true");
    // Assigning an undeclared name makes a window property
    EXPECT_EQ(page.eval("implicitGlobal = 5; window.implicitGlobal"), "5");
    // A script's var names exist (undefined) before it runs, even in a branch not taken
    EXPECT_EQ(page.eval("var before = typeof laterVar; if (false) { var laterVar = 1; } before + ',' + laterVar"),
              "undefined,undefined");
    // Reading an undeclared name throws; typeof does not
    EXPECT_EQ(page.eval("(function () { try { notDeclaredAnywhere; return 'no'; }"
                        " catch (e) { return e.name + ': ' + e.message; } })()"),
              "ReferenceError: notDeclaredAnywhere is not defined");
    EXPECT_EQ(page.eval("typeof notDeclaredAnywhere"), "undefined");
    // Built-ins and DOM interfaces are the same either way, and for-in skips them
    EXPECT_EQ(page.eval("[window.Array === Array, window.document === document,"
                        " window.HTMLElement === HTMLElement, window.setTimeout === setTimeout].join()"),
              "true,true,true,true");
    EXPECT_EQ(page.eval("var seen = []; for (var k in window) { if (k === 'Array' || k === 'JSON') seen.push(k); }"
                        " seen.length"),
              "0");
}

TEST(DomBindings, TopLevelLetConstAndClassAreNotWindowProperties) {
    Page page(kPage);
    // Globals every later script sees, but not properties of window
    page.eval("let counter = 1; const LIMIT = 3; class Widget { static make() { return new Widget(); } }");
    EXPECT_EQ(page.eval("[counter, LIMIT, typeof Widget, Widget.make() instanceof Widget].join()"),
              "1,3,function,true");
    EXPECT_EQ(page.eval("[window.counter, window.LIMIT, window.Widget, 'counter' in window,"
                        " Object.keys(window).indexOf('LIMIT')].join()"),
              ",,,false,-1");
    // Functions from an earlier script read and write them
    page.eval("function bump() { counter++; return counter; }");
    EXPECT_EQ(page.eval("bump(); bump() + ',' + counter"), "3,3");
    // A let shadows a window property of the same name without changing it
    page.eval("window.shadowed = 'prop'; let shadowed = 'let';");
    EXPECT_EQ(page.eval("shadowed + ',' + window.shadowed"), "let,prop");
    // const cannot be assigned; the binding keeps its value
    EXPECT_EQ(page.eval("(function () { try { LIMIT = 4; return 'no'; } catch (e) { return e.name; } })() + ',' + LIMIT"),
              "TypeError,3");
    // Before its declaration runs the name is in its temporal dead zone
    EXPECT_EQ(page.eval("function early() { try { return lateLet; } catch (e) { return e.name + ': ' + e.message; } }"
                        " var r = early(); let lateLet = 'ok'; r + ' / ' + early()"),
              "ReferenceError: Cannot access 'lateLet' before initialization / ok");
    // Declaring the same name again in a later script stops that script before it runs
    ScriptResult again = page.script->evaluate("var ranAgain = true; let counter = 9;", "again.js");
    EXPECT_FALSE(again.success);
    EXPECT_NE(again.error.find("SyntaxError"), std::string::npos) << again.error;
    EXPECT_EQ(page.eval("[counter, typeof ranAgain].join()"), "3,undefined");
    // Destructuring declares every name
    page.eval("const { first: firstName, rest = 'r' } = { first: 'f' }; let [one, , three] = [1, 2, 3];");
    EXPECT_EQ(page.eval("[firstName, rest, one, three, 'one' in window].join()"), "f,r,1,3,false");
}

TEST(DomBindings, AppendChildReachesTheDom) {
    Page page(kPage);
    uint64_t before = domMutationVersion();
    page.eval("var d = document.createElement('DIV'); d.id = 'made'; d.textContent = 'hello';"
              "document.body.appendChild(d); d.isConnected");
    DOMElement* made = page.byId("made");
    ASSERT_NE(made, nullptr);
    EXPECT_EQ(made->tagName(), "div");
    EXPECT_EQ(made->textContent(), "hello");
    EXPECT_EQ(made->parentNode(), page.doc->body());
    EXPECT_GT(domMutationVersion(), before);
    EXPECT_EQ(page.eval("document.getElementById('made') === d"), "true");
}

TEST(DomBindings, RemovedNodesStayUsable) {
    Page page(kPage);
    EXPECT_EQ(page.eval("var p = document.getElementById('first'); var r = p.parentNode.removeChild(p);"
                        "[r === p, p.parentNode, p.isConnected, p.textContent].join()"),
              "true,,false,one");
    EXPECT_EQ(page.byId("first"), nullptr);
    page.eval("document.getElementById('list').appendChild(p)");
    DOMElement* moved = page.byId("first");
    ASSERT_NE(moved, nullptr);
    EXPECT_EQ(moved->parentNode(), page.byId("list"));
    // remove() and moving an attached node from one parent to another
    page.eval("document.getElementById('second').remove(); document.getElementById('root').appendChild(p)");
    EXPECT_EQ(page.byId("second"), nullptr);
    EXPECT_EQ(page.byId("first")->parentNode(), page.byId("root"));
    EXPECT_EQ(page.byId("root")->childNodes().size(), 1u);
}

TEST(DomBindings, InsertBeforeReplaceChildAndFragments) {
    Page page(kPage);
    page.eval("var root = document.getElementById('root');"
              "var a = document.createElement('span'); a.id = 'a';"
              "root.insertBefore(a, document.getElementById('second'));"
              "var f = document.createDocumentFragment();"
              "for (var i = 0; i < 3; i++) { var li = document.createElement('li'); li.textContent = 'n' + i; f.appendChild(li); }"
              "document.getElementById('list').appendChild(f);"
              "var b = document.createElement('b'); b.id = 'b';"
              "root.replaceChild(b, document.getElementById('first'));");
    DOMElement* root = page.byId("root");
    ASSERT_EQ(root->childNodes().size(), 3u);
    EXPECT_EQ(static_cast<DOMElement*>(root->childNodes()[0].get())->id(), "b");
    EXPECT_EQ(static_cast<DOMElement*>(root->childNodes()[1].get())->id(), "a");
    EXPECT_EQ(static_cast<DOMElement*>(root->childNodes()[2].get())->id(), "second");
    EXPECT_EQ(page.byId("list")->childNodes().size(), 5u);
    EXPECT_EQ(page.eval("f.childNodes.length"), "0");
    EXPECT_EQ(page.eval("var old = document.querySelector('#first'); old"), "null");
}

TEST(DomBindings, HierarchyErrorsAreCatchable) {
    Page page(kPage);
    EXPECT_EQ(page.eval("var n; try { document.getElementById('first').appendChild(document.body) } catch (e) { n = e.name } n"),
              "HierarchyRequestError");
    EXPECT_EQ(page.eval("var n; try { document.body.removeChild(document.getElementById('first')) } catch (e) { n = e.name } n"),
              "NotFoundError");
    EXPECT_EQ(page.eval("var n; try { document.body.appendChild({}) } catch (e) { n = e.name } n"), "TypeError");
}

TEST(DomBindings, InnerHTMLParsesAndSerializes) {
    Page page(kPage);
    page.eval("document.getElementById('root').innerHTML = '<b class=\"k\">x</b>text<i>y</i>'");
    DOMElement* root = page.byId("root");
    ASSERT_EQ(root->childNodes().size(), 3u);
    EXPECT_EQ(static_cast<DOMElement*>(root->childNodes()[0].get())->tagName(), "b");
    EXPECT_EQ(root->childNodes()[1]->nodeValue(), "text");
    EXPECT_EQ(page.eval("document.getElementById('root').innerHTML"), "<b class=\"k\">x</b>text<i>y</i>");
    EXPECT_EQ(page.eval("document.querySelector('#root .k').textContent"), "x");
    // Rows parse inside a table body
    page.eval("var t = document.createElement('table'); document.body.appendChild(t);"
              "t.innerHTML = '<tr><td>1</td><td>2</td></tr>'");
    EXPECT_EQ(page.eval("t.querySelectorAll('td').length"), "2");
    page.eval("document.getElementById('list').insertAdjacentHTML('beforeend', '<li id=\"z\">z</li>')");
    ASSERT_NE(page.byId("z"), nullptr);
    EXPECT_EQ(page.byId("z")->parentNode(), page.byId("list"));
}

TEST(DomBindings, TextContentReplacesChildren) {
    Page page(kPage);
    EXPECT_EQ(page.eval("var root = document.getElementById('root'); var p = document.getElementById('first');"
                        "root.textContent = 'plain'; [root.childNodes.length, p.parentNode, p.textContent].join()"),
              "1,,one");
    EXPECT_EQ(page.byId("root")->textContent(), "plain");
    EXPECT_EQ(page.byId("first"), nullptr);
    // A single text child changes in place
    page.eval("root.textContent = 'again'");
    EXPECT_EQ(page.byId("root")->textContent(), "again");
    EXPECT_EQ(page.eval("var t = document.createTextNode('x'); t.data = 'yz'; [t.nodeValue, t.length].join()"), "yz,2");
}

TEST(DomBindings, AttributesClassListAndDataset) {
    Page page(kPage);
    page.eval("var r = document.getElementById('root'); r.classList.add('extra'); r.classList.remove('box');"
              "r.classList.toggle('main'); r.setAttribute('data-user-id', '7'); r.dataset.fooBar = 'baz';"
              "r.title = 'tip'; r.hidden = true");
    DOMElement* root = page.byId("root");
    EXPECT_EQ(root->getAttribute("class"), "extra");
    EXPECT_EQ(root->getAttribute("data-foo-bar"), "baz");
    EXPECT_EQ(root->getAttribute("title"), "tip");
    EXPECT_TRUE(root->hasAttribute("hidden"));
    EXPECT_EQ(page.eval("[r.classList.contains('extra'), r.classList.length, r.className, r.dataset.userId,"
                        " r.getAttribute('missing'), r.hasAttribute('data-user-id'), r.classList === r.classList].join()"),
              "true,1,extra,7,,true,true");
    page.eval("r.removeAttribute('hidden'); r.hidden = false");
    EXPECT_FALSE(root->hasAttribute("hidden"));
}

// element.dataset and element.style are host objects tagged like a Proxy
// so property access reaches them; key listing and Array.isArray once took
// them for real Proxy objects and read fields they don't have (BBC News
// crashed in Object.keys(el.dataset) under jemalloc)
TEST(DomBindings, HostObjectsAreNotProxies) {
    Page page(kPage);
    page.eval("var r = document.getElementById('root'); r.setAttribute('data-user-id', '7');"
              "r.setAttribute('data-x', 'y'); r.dataset.fooBar = 'baz'");
    EXPECT_EQ(page.eval("Object.keys(r.dataset).join()"), "userId,x,fooBar");
    EXPECT_EQ(page.eval("Object.keys.call(null, r.dataset).length"), "3");
    EXPECT_EQ(page.eval("var seen = []; for (var k in r.dataset) seen.push(k); seen.join()"), "userId,x,fooBar");
    EXPECT_EQ(page.eval("Object.entries(r.dataset).map(function (e) { return e.join('='); }).join()"),
              "userId=7,x=y,fooBar=baz");
    EXPECT_EQ(page.eval("Object.getOwnPropertyNames(r.dataset).indexOf('userId') >= 0"), "true");
    EXPECT_EQ(page.eval("delete r.dataset.x; Object.keys(r.dataset).join()"), "userId,fooBar");
    EXPECT_EQ(page.eval("[Array.isArray(r.dataset), Array.isArray(r.style), Array.isArray(getComputedStyle(r))].join()"),
              "false,false,false");
    EXPECT_EQ(page.eval("Array.isArray(new Proxy([], {}))"), "true");
    EXPECT_EQ(page.eval("Array.isArray(Object.keys(r.style)) && Array.isArray(Object.keys(getComputedStyle(r)))"), "true");
}

TEST(DomBindings, InlineStyle) {
    Page page(kPage);
    page.eval("var s = document.getElementById('root').style; s.backgroundColor = 'red'; s.setProperty('margin-top', '4px');"
              "s.width = '10px'; s.width = ''");
    std::string style = page.byId("root")->getAttribute("style");
    EXPECT_NE(style.find("background-color: red"), std::string::npos) << style;
    EXPECT_NE(style.find("margin-top: 4px"), std::string::npos) << style;
    EXPECT_EQ(style.find("width"), std::string::npos) << style;
    EXPECT_EQ(page.eval("[s.backgroundColor, s.getPropertyValue('margin-top'), s.color === '', 'opacity' in s].join()"),
              "red,4px,true,true");
    page.eval("s.cssText = 'color: blue'");
    EXPECT_EQ(page.byId("root")->getAttribute("style"), "color: blue;");
}

// A refused write is a TypeError in strict code, so what has a setter in
// browsers needs one here
TEST(DomBindings, StrictCodeMaySetWhatHasASetter) {
    Page page("<body></body>");
    EXPECT_EQ(page.eval("(function(){ 'use strict'; var a = document.createElement('a'); a.href = 'http://a.test/x';"
                        " a.protocol = 'https'; a.hostname = 'b.test'; window.onpointerdown = null;"
                        " document.body = document.body; return a.href; })()"),
              "https://b.test/x");
    // document.location = url goes to window.location
    EXPECT_EQ(page.eval("(function(){ 'use strict'; document.location = '#next'; return location.hash; })()"), "#next");
}

TEST(DomBindings, Selectors) {
    Page page(kPage);
    EXPECT_EQ(page.eval("document.querySelectorAll('p').length"), "2");
    EXPECT_EQ(page.eval("document.querySelectorAll('#root > p.note, li.x').length"), "2");
    EXPECT_EQ(page.eval("document.querySelector('ul li:last-child').textContent"), "b");
    EXPECT_EQ(page.eval("document.getElementsByClassName('box main').length"), "1");
    EXPECT_EQ(page.eval("document.getElementsByTagName('LI').length"), "2");
    EXPECT_EQ(page.eval("var s = document.getElementById('second'); [s.matches('.note'), s.closest('div').id,"
                        " s.closest('ul')].join()"),
              "true,root,");
    // A C++ caller gets the same answers
    EXPECT_EQ(page.doc->querySelectorAll("#root p").size(), 2u);
    ASSERT_NE(page.doc->querySelector("li.x"), nullptr);
}

TEST(DomBindings, EventsCaptureTargetBubble) {
    Page page(kPage);
    page.eval("var log = [];"
              "window.addEventListener('click', function (e) { log.push('window-capture') }, true);"
              "document.addEventListener('click', function (e) { log.push('document') });"
              "document.getElementById('root').addEventListener('click', function (e) { log.push('root:' + e.eventPhase + ':' + (this === e.currentTarget)) });"
              "document.getElementById('first').addEventListener('click', function (e) { log.push('target:' + e.target.id) });"
              "window.addEventListener('click', function (e) { log.push('window') });");
    EXPECT_TRUE(page.script->dispatchMouseEvent(page.byId("first"), "click", 5, 6));
    EXPECT_EQ(page.eval("log.join(' ')"), "window-capture target:first root:3:true document window");

    // stopPropagation, preventDefault, once, removeEventListener, on* properties
    page.eval("log = []; var f = document.getElementById('first');"
              "function stop(e) { e.stopPropagation(); e.preventDefault(); log.push('stop') }"
              "f.addEventListener('click', stop); f.addEventListener('click', function () { log.push('once') }, { once: true });"
              "f.onclick = function (e) { log.push('onclick:' + e.clientX) };");
    EXPECT_FALSE(page.script->dispatchMouseEvent(page.byId("first"), "click", 5, 6));
    EXPECT_EQ(page.eval("log.join(' ')"), "window-capture target:first stop once onclick:5");
    page.eval("log = []; f.removeEventListener('click', stop)");
    EXPECT_TRUE(page.script->dispatchMouseEvent(page.byId("first"), "click", 1, 1));
    EXPECT_EQ(page.eval("log.join(' ')"), "window-capture target:first onclick:1 root:3:true document window");
}

// AbortSignal is an EventTarget (GitHub calls
// EventTarget.prototype.addEventListener on one), and a listener added with
// { signal } goes away when the signal aborts
TEST(DomBindings, AbortSignalIsAnEventTarget) {
    Page page(kPage);
    EXPECT_EQ(page.eval("var c = new AbortController(), s = c.signal, log = [];"
                        "EventTarget.prototype.addEventListener.call(s, 'abort', function (e) { log.push(e.type + ':' + (e.target === s)) });"
                        "s.onabort = function () { log.push('onabort') };"
                        "c.abort(); c.abort();"
                        "[s instanceof EventTarget, s instanceof AbortSignal, s.aborted, s.reason.name, log.join(' ')].join()"),
              "true,true,true,AbortError,abort:true onabort");
    EXPECT_EQ(page.eval("var c2 = new AbortController(), n = 0;"
                        "document.addEventListener('ping', function () { n++ }, { signal: c2.signal });"
                        "document.addEventListener('ping', function () { n += 10 }, { signal: AbortSignal.abort() });"
                        "document.dispatchEvent(new Event('ping')); c2.abort(); document.dispatchEvent(new Event('ping')); n"),
              "1");
}

TEST(DomBindings, SyntheticEventsAndClick) {
    Page page(kPage);
    EXPECT_EQ(page.eval("var got = []; var r = document.getElementById('root');"
                        "r.addEventListener('ping', function (e) { got.push(e.detail + ':' + e.bubbles + ':' + e.isTrusted) });"
                        "document.getElementById('first').dispatchEvent(new CustomEvent('ping', { bubbles: true, detail: 42 }));"
                        "var e = new Event('ping', { cancelable: true }); r.addEventListener('ping', function (ev) { ev.preventDefault() });"
                        "got.push(r.dispatchEvent(e)); got.push(e.defaultPrevented);"
                        "r.onclick = function () { got.push('clicked') }; r.click(); got.join()"),
              "42:true:false,undefined:false:false,false,true,clicked");
}

TEST(DomBindings, InlineHandlerAttributes) {
    Page page(R"(<html><body onload="window.loaded = (window.loaded || 0) + 1">
<button id="b" onclick="window.hits = (window.hits || 0) + 1; return false">go</button></body></html>)");
    EXPECT_FALSE(page.script->dispatchMouseEvent(page.byId("b"), "click", 0, 0));
    EXPECT_TRUE(page.console.empty()) << page.console.front();
    EXPECT_EQ(page.eval("window.hits"), "1");
    page.script->fireLoadEvent();
    EXPECT_EQ(page.eval("window.loaded"), "1");
}

TEST(DomBindings, LifecycleEvents) {
    Page page(kPage);
    page.eval("var seen = [document.readyState];"
              "document.addEventListener('DOMContentLoaded', function () { seen.push('dcl:' + document.readyState) });"
              "window.addEventListener('load', function (e) { seen.push('load:' + document.readyState + ':' + (e.target === window)) });"
              "window.onload = function () { seen.push('onload') };"
              "addEventListener('load', function () { seen.push('bare') });");
    page.script->fireDOMContentLoaded();
    page.script->fireLoadEvent();
    EXPECT_EQ(page.eval("seen.join(' ')"), "loading dcl:interactive load:complete:true bare onload");
}

TEST(DomBindings, ListenerErrorsGoToTheConsole) {
    Page page(kPage);
    page.eval("var after = false; document.body.addEventListener('click', function () { throw new Error('boom') });"
              "document.body.addEventListener('click', function () { after = true });");
    page.script->dispatchMouseEvent(page.doc->body(), "click", 0, 0);
    EXPECT_EQ(page.eval("after"), "true");
    bool reported = false;
    for (const auto& line : page.console) reported = reported || line.find("boom") != std::string::npos;
    EXPECT_TRUE(reported);
}

TEST(DomBindings, DetachedNodesWaitForRelease) {
    Page page(kPage);
    DOMBindings* bindings = page.script->domBindings();
    ASSERT_NE(bindings, nullptr);
    // Unreached children of a cleared element wait for the next relayout
    page.eval("document.getElementById('list').innerHTML = ''");
    EXPECT_EQ(bindings->detachedNodeCount(), 2u);
    page.script->releaseDetachedNodes();
    EXPECT_EQ(bindings->detachedNodeCount(), 0u);
    // A child the script holds stays with its wrapper, usable after release
    page.eval("var keep = document.getElementById('first'); document.getElementById('root').textContent = ''");
    page.script->releaseDetachedNodes();
    EXPECT_EQ(page.eval("keep.textContent + ':' + keep.isConnected"), "one:false");
}

TEST(DomBindings, DocumentDestroyedBeforeScripts) {
    // On navigation the browser replaces the document before the script context
    Page page(kPage);
    page.eval("var held = document.getElementById('first'); var made = document.createElement('div')");
    page.doc.reset();
    EXPECT_EQ(page.eval("String(held.textContent) + ':' + typeof made.textContent"), "undefined:string");
    page.script.reset();
}

TEST(DomBindings, CppQueriesAndFragmentParsing) {
    HTMLParser parser;
    auto nodes = parser.parseFragmentNodes("<li>a</li> <li>b</li>", "ul");
    ASSERT_EQ(nodes.size(), 3u);
    EXPECT_EQ(nodes[0]->nodeName(), "li");
    auto doc = parser.parse("<html><body><div class='a b'><span class='b'></span></div></body></html>");
    EXPECT_EQ(doc->getElementsByClassName("b").size(), 2u);
    EXPECT_EQ(doc->getElementsByClassName("a b").size(), 1u);
    DOMElement* div = doc->querySelector("div");
    ASSERT_NE(div, nullptr);
    div->setInnerHTML("<p>1</p><p>2</p>");
    EXPECT_EQ(div->querySelectorAll("p").size(), 2u);
    EXPECT_EQ(div->childNodes()[0]->ownerDocument(), doc.get());
}

// ---------------------------------------------------------------------------
// fetch() and XMLHttpRequest: requests go to the installed handler, the
// response settles on the main thread from processTimers()
// ---------------------------------------------------------------------------

namespace {
struct FakeNetwork {
    std::vector<FetchRequest> requests;
    std::vector<FetchDone> pending;   // answered later, like a worker thread would
    void install(ScriptContext& script) {
        script.setFetchHandler([this](const FetchRequest& request, FetchDone done) {
            requests.push_back(request);
            pending.push_back(std::move(done));
        });
    }
    void answer(size_t index, int status, const std::string& body,
                const std::string& contentType = "application/json") {
        FetchResponse response;
        response.status = status;
        response.statusText = status == 200 ? "OK" : "Error";
        response.url = requests[index].url;
        response.headers = {{"Content-Type", contentType}, {"X-Test", "1"}};
        response.body = body;
        FetchDone done = std::move(pending[index]);
        done(std::move(response));
    }
    void fail(size_t index, const std::string& error) {
        FetchResponse response;
        response.error = error;
        FetchDone done = std::move(pending[index]);
        done(std::move(response));
    }
};
}  // namespace

// No kind of task keeps the others waiting: answers that keep coming do not
// stop the timers
TEST(FetchBindings, KindsOfTasksTakeTurns) {
    Page page(kPage);
    FakeNetwork net;
    net.install(*page.script);
    page.eval("var log = []; for (var i = 0; i < 6; i++) fetch('/' + i).then(function () { log.push('f'); });"
              "setTimeout(function () { log.push('t'); }, 0); 0");
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
    for (size_t i = 0; i < 6; ++i) net.answer(i, 200, "{}");
    const auto passed = std::chrono::steady_clock::now();
    for (int i = 0; i < 40 && page.eval("log.length < 7") == "true"; ++i) page.script->processTimers(passed);
    EXPECT_EQ(page.eval("log.length + ' ' + (log.indexOf('t') < 6)"), "7 true");
}

TEST(FetchBindings, FetchResolvesWithJsonOnTheTimerPump) {
    Page page(kPage);
    FakeNetwork net;
    net.install(*page.script);
    page.eval("var out = []; fetch('/api/items?x=1', {method: 'POST', headers: {'Content-Type': 'text/plain'}, body: 'ping'})"
              ".then(function(r) { out.push(r.ok, r.status, r.headers.get('x-test'), r.url); return r.json(); })"
              ".then(function(j) { out.push(j.a); console.log('done ' + out.join(',')); })"
              ".catch(function(e) { console.log('fail ' + e); })");
    ASSERT_EQ(net.requests.size(), 1u);
    EXPECT_EQ(net.requests[0].method, "POST");
    EXPECT_EQ(net.requests[0].url, "/api/items?x=1");
    EXPECT_EQ(net.requests[0].body, "ping");
    ASSERT_EQ(net.requests[0].headers.size(), 1u);
    EXPECT_EQ(net.requests[0].headers[0].second, "text/plain");
    EXPECT_EQ(page.script->pendingFetchCount(), 1);
    EXPECT_TRUE(page.console.empty()) << "nothing settles before the response arrives";

    net.answer(0, 200, "{\"a\": 42}");
    EXPECT_TRUE(page.console.empty()) << "the response is applied on the main thread, not in the callback";
    page.script->processTimers();
    ASSERT_EQ(page.console.size(), 1u);
    EXPECT_EQ(page.console[0], "log: done true,200,1,/api/items?x=1,42");
    EXPECT_EQ(page.script->pendingFetchCount(), 0);
}

TEST(FetchBindings, ResponseBodyStreams) {
    Page page(kPage);
    FakeNetwork net;
    net.install(*page.script);
    page.eval("var n = 0, chunks = 0, r;"
              "fetch('/big').then(function(x) { r = x; var same = r.body === r.body, unused = !r.bodyUsed, rd = r.body.getReader();"
              "  return (function go() { return rd.read().then(function(z) {"
              "    if (z.done) return console.log([same, unused, n, chunks > 1, r.bodyUsed, r.body.locked].join());"
              "    n += z.value.length; chunks++; return go(); }); })(); })"
              ".catch(function(e) { console.log('fail ' + e); });"
              "fetch('/text').then(function(x) { return x.body && x.text(); }).then(function(t) { console.log('text ' + t); });");
    ASSERT_EQ(net.requests.size(), 2u);
    net.answer(0, 200, std::string(200000, 'x'));
    net.answer(1, 200, "hello");
    for (int i = 0; i < 5; ++i) page.script->processTimers();
    ASSERT_EQ(page.console.size(), 2u);
    std::sort(page.console.begin(), page.console.end());
    EXPECT_EQ(page.console[0], "log: text hello");
    EXPECT_EQ(page.console[1], "log: true,true,200000,true,true,true");
    page.eval("console.log(new Response().body === null, new Response('a').body instanceof ReadableStream)");
    EXPECT_EQ(page.console.back(), "log: true true");
}

TEST(FetchBindings, FetchTextErrorsAndFailures) {
    Page page(kPage);
    FakeNetwork net;
    net.install(*page.script);
    page.eval("fetch('/missing').then(function(r) { return r.text().then(function(t) { console.log(r.ok + ' ' + r.status + ' ' + t); }); });"
              "fetch('/down').catch(function(e) { console.log('caught ' + (e instanceof TypeError) + ' ' + e.message); });"
              "fetch('/twice').then(function(r) { r.text(); return r.text(); }).catch(function(e) { console.log('used ' + e.message); });");
    ASSERT_EQ(net.requests.size(), 3u);
    net.answer(0, 404, "not here", "text/plain");
    net.fail(1, "DNS resolution failed");
    net.answer(2, 200, "x", "text/plain");
    page.script->processTimers();
    ASSERT_EQ(page.console.size(), 3u);
    EXPECT_EQ(page.console[0], "log: false 404 not here");
    EXPECT_EQ(page.console[1], "log: caught true Failed to fetch: DNS resolution failed");
    EXPECT_EQ(page.console[2], "log: used Failed to execute 'text' on 'Response': body stream already read");
}

TEST(FetchBindings, AbortSignalRejectsAndFlagsTheRequest) {
    Page page(kPage);
    FakeNetwork net;
    net.install(*page.script);
    page.eval("var c = new AbortController();"
              "fetch('/slow', {signal: c.signal}).then(function() { console.log('resolved'); })"
              ".catch(function(e) { console.log('aborted ' + e.name); });"
              "fetch('/early', {signal: AbortSignal.abort()}).catch(function(e) { console.log('early ' + e.name); });");
    ASSERT_EQ(net.requests.size(), 1u) << "an already aborted signal sends nothing";
    ASSERT_TRUE(net.requests[0].aborted);
    EXPECT_FALSE(net.requests[0].aborted->load());
    page.eval("c.abort()");
    EXPECT_TRUE(net.requests[0].aborted->load()) << "the network side sees the abort";
    page.script->processTimers();
    net.answer(0, 200, "late", "text/plain");   // arrives after the abort: ignored
    page.script->processTimers();
    ASSERT_EQ(page.console.size(), 2u);
    EXPECT_EQ(page.console[0], "log: early AbortError");
    EXPECT_EQ(page.console[1], "log: aborted AbortError");
}

TEST(FetchBindings, XmlHttpRequestEventsAndHeaders) {
    Page page(kPage);
    FakeNetwork net;
    net.install(*page.script);
    page.eval("var states = []; var x = new XMLHttpRequest();"
              "x.onreadystatechange = function() { states.push(x.readyState); };"
              "x.addEventListener('load', function(e) { console.log('load ' + x.status + ' ' + x.responseText + ' ' + x.getResponseHeader('X-TEST') + ' ' + (e.target === x)); });"
              "x.onloadend = function() { console.log('end ' + states.join('')); };"
              "x.open('GET', '/data.txt'); x.setRequestHeader('Accept', 'text/plain'); x.send();");
    ASSERT_EQ(net.requests.size(), 1u);
    EXPECT_TRUE(net.requests[0].xhr);
    EXPECT_EQ(net.requests[0].url, "/data.txt");
    ASSERT_EQ(net.requests[0].headers.size(), 1u);
    EXPECT_EQ(net.requests[0].headers[0].first, "Accept");
    EXPECT_EQ(page.eval("x.readyState"), "1");

    net.answer(0, 200, "payload", "text/plain");
    page.script->processTimers();
    ASSERT_EQ(page.console.size(), 2u);
    EXPECT_EQ(page.console[0], "log: load 200 payload 1 true");
    EXPECT_EQ(page.console[1], "log: end 14");

    // responseType json, and a network failure fires error with status 0
    page.console.clear();
    page.eval("var y = new XMLHttpRequest(); y.responseType = 'json';"
              "y.onload = function() { console.log('json ' + y.response.k); };"
              "y.open('GET', '/j'); y.send();"
              "var z = new XMLHttpRequest(); z.onerror = function() { console.log('error ' + z.status + ' ' + z.readyState); };"
              "z.open('GET', '/bad'); z.send();");
    ASSERT_EQ(net.requests.size(), 3u);
    net.answer(1, 200, "{\"k\": \"v\"}");
    net.fail(2, "Connection refused");
    page.script->processTimers();
    ASSERT_EQ(page.console.size(), 2u);
    EXPECT_EQ(page.console[0], "log: json v");
    EXPECT_EQ(page.console[1], "log: error 0 4");
}

TEST(FetchBindings, AbortedXhrAndClosedPageDropResponses) {
    Page page(kPage);
    FakeNetwork net;
    net.install(*page.script);
    page.eval("var a = new XMLHttpRequest(); a.onload = function() { console.log('should not run'); };"
              "a.open('GET', '/slow'); a.send(); a.abort();");
    ASSERT_EQ(net.requests.size(), 1u);
    net.answer(0, 200, "late");
    page.script->processTimers();
    EXPECT_TRUE(page.console.empty());

    page.eval("fetch('/after-close').then(function() { console.log('should not run'); });");
    ASSERT_EQ(net.requests.size(), 2u);
    FetchDone done = std::move(net.pending[1]);
    page.script.reset();   // the tab closed while the request was in flight
    FetchResponse response;
    response.status = 200;
    done(std::move(response));   // must not touch the destroyed context
}

// img.src set from a script loads the image: complete, naturalWidth/Height
// and load/error, also for an image outside the document (Bing shows its
// result favicons once their load event fires)
TEST(FetchBindings, ScriptImagesLoadAndFireEvents) {
    Page page(kPage);
    FakeNetwork net;
    net.install(*page.script);
    page.eval("var a = new Image(); a.onload = function () { console.log('load ' + a.naturalWidth + 'x' + a.naturalHeight"
              " + ' ' + a.width + ' ' + a.complete); }; a.src = '/a.png';"
              "var b = document.createElement('img'); b.addEventListener('error', function () { console.log('error ' + b.complete); });"
              "b.src = '/missing.png'; console.log('loading ' + a.complete);");
    ASSERT_EQ(net.requests.size(), 2u);
    EXPECT_EQ(net.requests[0].url, "/a.png");
    ASSERT_EQ(page.console.size(), 1u);
    EXPECT_EQ(page.console[0], "log: loading false");

    // A PNG's signature and IHDR: 4 x 3
    std::string png("\x89PNG\r\n\x1a\n\0\0\0\x0dIHDR\0\0\0\x04\0\0\0\x03", 24);
    net.answer(0, 200, png, "image/png");
    net.answer(1, 404, "not found", "text/html");
    page.script->processTimers();
    ASSERT_EQ(page.console.size(), 3u);
    EXPECT_EQ(page.console[1], "log: load 4x3 4 true");
    EXPECT_EQ(page.console[2], "log: error true");
}

TEST(FetchBindings, ScriptImageDataUrlsAndReplacedSources) {
    Page page(kPage);
    FakeNetwork net;
    net.install(*page.script);
    // A data: URL needs no network; a src set again drops the older load
    page.eval("var g = new Image(); g.onload = function () { console.log('gif ' + g.naturalWidth + 'x' + g.naturalHeight); };"
              "g.src = '/first.png'; g.src = 'data:image/gif;base64,R0lGODlhAgADAAAAACw=';"
              "var s = new Image(); s.onload = function () { console.log('svg ' + s.naturalWidth + 'x' + s.naturalHeight); };"
              "s.src = 'data:image/svg+xml,' + encodeURIComponent('<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 32 16\"></svg>');"
              "var e = new Image(); e.onerror = function () { console.log('empty error'); }; e.src = '';");
    ASSERT_EQ(net.requests.size(), 1u) << "only /first.png goes to the network";
    EXPECT_TRUE(page.console.empty()) << "events fire as tasks, never during src=";
    net.answer(0, 200, std::string("GIF89a\x09\0\x09\0", 10), "image/gif");
    page.script->processTimers();
    ASSERT_EQ(page.console.size(), 3u);
    EXPECT_EQ(page.console[0], "log: gif 2x3");
    EXPECT_EQ(page.console[1], "log: svg 32x16");
    EXPECT_EQ(page.console[2], "log: empty error");
}

// An image of another origin that gives no permission: its size and its load
// event are the page's to know, its pixels are not
TEST(FetchBindings, OpaqueImagesHaveASizeAndNoPixels) {
    Page page("<html><body><canvas id=c></canvas></body></html>");
    page.script->setFetchHandler([](const FetchRequest&, FetchDone done) {
        FetchResponse response;
        response.status = 200;
        response.opaque = true;
        const unsigned char file[] = {'G', 'I', 'F', '8', '9', 'a', 1, 0, 1, 0, 0x80, 0, 0, 0xFF, 0, 0, 0xFF, 0xFF, 0xFF, 0x2C,
                                      0, 0, 0, 0, 1, 0, 1, 0, 0, 2, 2, 0x44, 1, 0, 0x3B};
        response.body.assign(reinterpret_cast<const char*>(file), sizeof file);
        done(std::move(response));
    });
    page.eval("var i = new Image(), seen = ''; i.onload = function () { seen = 'load ' + i.naturalWidth; }; i.src = 'https://other.test/x.gif';");
    page.script->processTimers();
    EXPECT_EQ(page.eval("seen"), "load 1");
    EXPECT_EQ(page.eval("var x = document.getElementById('c').getContext('2d'); x.drawImage(i, 0, 0);"
                        "x.getImageData(0, 0, 1, 1).data.join()"), "0,0,0,0");
}

TEST(FetchBindings, ImageElementAttributes) {
    Page page(kPage);
    EXPECT_EQ(page.eval("var i = new Image(); JSON.stringify([i.crossOrigin, i.loading, i.srcset, i.currentSrc])"),
              "[null,\"auto\",\"\",\"\"]");
    EXPECT_EQ(page.eval("i.crossOrigin = 'x'; i.loading = 'LAZY'; i.sizes = '1px'; i.srcset = '/a.png 1x';"
                        "i.crossOrigin + i.loading + i.outerHTML"),
              "anonymouslazy<img crossorigin=\"x\" loading=\"LAZY\" sizes=\"1px\" srcset=\"/a.png 1x\">");
}

// The browser's reason may say where another site's redirect went: it is for
// the console, the page's scripts get what the page may know
TEST(FetchBindings, WhyARequestWasRefusedIsForTheConsole) {
    Page page(kPage);
    page.script->setFetchHandler([](const FetchRequest&, FetchDone done) {
        FetchResponse response;
        response.error = "No response";
        response.refusal = "Not allowed: https://b.test/user-alice";
        done(std::move(response));
    });
    page.eval("var told = []; fetch('/f').catch(function (e) { told.push(e.message, e.stack); });"
              "var x = new XMLHttpRequest(); x.open('GET', '/x');"
              "x.onerror = function () { told.push(x.status, x.statusText, x.responseText, x.responseURL, 'xhr'); }; x.send();"
              "var s = new XMLHttpRequest(); s.open('GET', '/s', false); try { s.send(); } catch (e) { told.push(e.message); }"
              "told.push(s.status, s.statusText, s.responseText, s.responseURL, 'sync');");
    page.script->processTimers();
    page.script->processTimers();
    EXPECT_EQ(page.console, std::vector<std::string>(3, "error: Request refused: Not allowed: https://b.test/user-alice"));
    EXPECT_EQ(page.eval("/No response/.test(told) + ' ' + /xhr/.test(told) + ' ' + /sync/.test(told) + ' ' + /alice/.test(told)"),
              "true true true false");
}

TEST(FetchBindings, WithoutAHandlerFetchRejects) {
    Page page(kPage);
    page.eval("fetch('/x').catch(function(e) { console.log('no net: ' + e.message); });");
    page.script->processTimers();
    ASSERT_EQ(page.console.size(), 1u);
    EXPECT_EQ(page.console[0], "log: no net: Failed to fetch: No network available to scripts");
}

// ----------------------------------------------------------------------------
// Web Storage
// ----------------------------------------------------------------------------

TEST(FetchBindings, RequestAndResponseConstructors) {
    Page page(kPage);
    FakeNetwork net;
    net.install(*page.script);
    // A Request carries method, headers and body into fetch(); init overrides it
    EXPECT_EQ(page.eval("var rq = new Request('/youtubei/v1/guide?key=1', {method: 'post', headers: [['X-Goog', 'a']], body: '{\"c\":1}', credentials: 'include'});"
                        "[rq instanceof Request, rq.method, rq.headers.get('x-goog'), rq.credentials, rq.mode, rq.bodyUsed].join()"),
              "true,POST,a,include,cors,false");
    EXPECT_EQ(page.eval("try { new Request('/x', {body: 'b'}); 'no' } catch (e) { e.name }"), "TypeError");
    EXPECT_EQ(page.eval("try { new Request('/x', {method: 'TRACE'}); 'no' } catch (e) { e.name }"), "TypeError");
    EXPECT_EQ(page.eval("new Request('/x', {method: 'patch'}).method + new Request(rq).method"), "patchPOST");
    page.eval("fetch(rq).then(function(r) { console.log('got ' + (r instanceof Response) + ' ' + r.status); });"
              "fetch(new Request('/bytes', {method: 'PUT', body: new Uint8Array([65, 0, 66])}));");
    ASSERT_EQ(net.requests.size(), 2u);
    EXPECT_EQ(net.requests[0].method, "POST");
    EXPECT_EQ(net.requests[0].url, "/youtubei/v1/guide?key=1");
    EXPECT_EQ(net.requests[0].body, "{\"c\":1}");
    ASSERT_EQ(net.requests[0].headers.size(), 2u) << "the given header and the body's Content-Type";
    EXPECT_EQ(net.requests[1].body, std::string("A\0B", 3));
    net.answer(0, 200, "{}");
    page.script->processTimers();
    ASSERT_EQ(page.console.size(), 1u);
    EXPECT_EQ(page.console[0], "log: got true 200");

    // Response made by script: body, status, headers; json() parses it
    page.console.clear();
    page.eval("var rs = new Response('{\"a\":[1,2]}', {status: 201, headers: {'X-A': 'b'}});"
              "console.log([rs instanceof Response, rs.status, rs.ok, rs.headers.get('x-a'), rs.headers.get('content-type'), rs.type].join());"
              "rs.json().then(function(j) { console.log('json ' + j.a[1]); });"
              "new Response(null).text().then(function(t) { console.log('empty [' + t + ']'); });"
              "Response.json({k: 3}).json().then(function(j) { console.log('static ' + j.k); });"
              "try { new Response('', {status: 99}); } catch (e) { console.log(e.name); }"
              "console.log(Response.error().type + ' ' + Response.error().status);");
    page.script->processTimers();
    std::string all;
    for (const auto& line : page.console) all += line + "|";
    EXPECT_EQ(all, "log: true,201,true,b,text/plain;charset=UTF-8,default|log: RangeError|log: error 0|"
                   "log: json 2|log: empty []|log: static 3|");
}

TEST(WebStorage, AreaOrderQuotaAndFileFormat) {
    StorageArea area(20);
    EXPECT_TRUE(area.setItem("b", "1"));
    EXPECT_TRUE(area.setItem("a", "2"));
    EXPECT_TRUE(area.setItem("b", "3"));   // keeps its place
    EXPECT_EQ(*area.key(0), "b");
    EXPECT_EQ(*area.key(1), "a");
    EXPECT_FALSE(area.key(2).has_value());
    EXPECT_EQ(area.usedBytes(), 4u);
    EXPECT_FALSE(area.setItem("big", std::string(17, 'x')));   // 4 + 3 + 17 > 20
    EXPECT_FALSE(area.getItem("big").has_value());
    EXPECT_TRUE(area.setItem("b", std::string(16, 'y')));      // replacing frees the old value
    area.removeItem("b");
    EXPECT_EQ(area.length(), 1u);
    EXPECT_EQ(area.usedBytes(), 2u);

    // So many items and no more, however short; one that is there can change
    StorageArea many;
    for (size_t i = 0; i < StorageArea::kMaxItems; ++i) ASSERT_TRUE(many.setItem(std::to_string(i), ""));
    EXPECT_FALSE(many.setItem("one more", ""));
    EXPECT_TRUE(many.setItem("5", "x"));

    // Any bytes survive a round trip
    StorageArea odd;
    std::string weird = std::string("tab\there\nline 12:34 ") + std::string(1, '\0') + "end";
    odd.setItem(weird, weird + "!");
    odd.setItem("", "");
    odd.setItem("\xc3\xa9t\xc3\xa9", "\xf0\x9f\x98\x80");
    auto back = StorageArea::deserialize(odd.serialize());
    ASSERT_TRUE(back.has_value());
    EXPECT_FALSE(back->dirty);
    EXPECT_EQ(back->length(), 3u);
    EXPECT_EQ(*back->key(0), weird);
    EXPECT_EQ(*back->getItem(weird), weird + "!");
    EXPECT_EQ(*back->getItem(""), "");
    EXPECT_EQ(*back->getItem("\xc3\xa9t\xc3\xa9"), "\xf0\x9f\x98\x80");
    // Damaged files are refused, not half read
    std::string bytes = odd.serialize();
    EXPECT_FALSE(StorageArea::deserialize(bytes.substr(0, bytes.size() - 2)).has_value());
    EXPECT_FALSE(StorageArea::deserialize("k\tv\n").has_value());
}

TEST(WebStorage, Origins) {
    EXPECT_EQ(storageOriginOf("https://Example.COM/a/b?c#d"), "https://example.com");
    EXPECT_EQ(storageOriginOf("https://example.com:443/"), "https://example.com");
    EXPECT_EQ(storageOriginOf("http://example.com:80"), "http://example.com");
    EXPECT_EQ(storageOriginOf("http://example.com:8080/x"), "http://example.com:8080");
    EXPECT_EQ(storageOriginOf("https://user:pw@example.com/"), "https://example.com");
    EXPECT_EQ(storageOriginOf("http://[::1]:8000/"), "http://[::1]:8000");
    EXPECT_EQ(storageOriginOf("http://[::1]/"), "http://[::1]");
    EXPECT_EQ(storageOriginOf("file:///home/a/page.html"), "file:///home/a/page.html");
    EXPECT_EQ(storageOriginOf("file:///home/a/page.html?x#y"), "file:///home/a/page.html");
    EXPECT_NE(storageOriginOf("file:///home/a/other.html"), storageOriginOf("file:///home/a/page.html"));
    EXPECT_EQ(storageOriginOf("zepra://start"), "zepra://start");
    EXPECT_EQ(storageOriginOf("about:blank"), "");
    EXPECT_EQ(storageOriginOf("data:text/html,hi"), "");
    EXPECT_EQ(storageOriginOf(""), "");
}

TEST(WebStorage, EntriesAreProperties) {
    TestBrowser browser;
    Page a("<body></body>"), b("<body></body>");
    browser.show(*a.script, "https://a.test/");
    browser.show(*b.script, "https://a.test/x");
    a.eval("localStorage.first = 1; window.localStorage['a b'] = 'x'; sessionStorage.s = true;");
    EXPECT_EQ(b.eval("[localStorage.first, typeof localStorage.first, localStorage.getItem('a b'), localStorage.length, sessionStorage.s].join()"),
              "1,string,x,2,");
    EXPECT_EQ(b.eval("[Object.keys(localStorage).join('+'), JSON.stringify(localStorage), 'first' in localStorage, 'no' in localStorage,"
                     " localStorage.hasOwnProperty('first'), localStorage.hasOwnProperty('no'), String(localStorage.no)].join()"),
              "first+a b,{\"first\":\"1\",\"a b\":\"x\"},true,false,true,false,undefined");
    EXPECT_EQ(b.eval("delete localStorage.first; localStorage.length + String(localStorage.getItem('first'))"), "1null");
    // A key named like a method is an entry that getItem finds; the method stays
    EXPECT_EQ(a.eval("localStorage.setItem('getItem', 'v'); localStorage.key = 'k';"
                     "[typeof localStorage.getItem, localStorage.getItem('getItem'), localStorage.getItem('key'), typeof localStorage.key].join()"),
              "function,v,k,function");
    EXPECT_EQ(a.eval("[localStorage instanceof Storage, String(localStorage)].join()"), "true,[object Storage]");
}

TEST(WebStorage, TheMethodsAreThePrototypes) {
    TestBrowser browser;
    Page a("<body></body>");
    browser.show(*a.script, "https://a.test/");
    // A page's wrapper around a method is the one that is called
    EXPECT_EQ(a.eval("var calls = [], set = Storage.prototype.setItem;"
                     "Storage.prototype.setItem = function (k, v) { calls.push((this === sessionStorage) + k); return set.call(this, k, v); };"
                     "localStorage.setItem('l', 1); sessionStorage.setItem('s', 2); localStorage.direct = 3;"
                     "[calls.join('+'), localStorage.getItem('l'), localStorage.s, sessionStorage.getItem('s'), sessionStorage.l,"
                     " localStorage.length, localStorage.getItem === Storage.prototype.getItem].join()"),
              "falsel+trues,1,,2,,2,true");
    // On something else it is an error, not localStorage's
    EXPECT_EQ(a.eval("var failed; try { set.call({}, 'x', 1); } catch (e) { failed = e.name; } failed + localStorage.getItem('x')"), "TypeErrornull");
}

TEST(WebStorage, LocalStorageIsPerOriginAndSessionStorageIsPerTab) {
    TestBrowser browser;
    Page a(kPage), b(kPage), other(kPage);
    browser.show(*a.script, "https://site.test/one");
    browser.show(*b.script, "https://site.test:443/two");
    browser.show(*other.script, "https://other.test/");
    a.eval("localStorage.setItem('k', 1); localStorage.setItem('obj', {}); sessionStorage.setItem('s', 'a')");
    EXPECT_EQ(b.eval("localStorage.getItem('k') + '|' + localStorage.getItem('obj') + '|' + localStorage.length"),
              "1|[object Object]|2");
    EXPECT_EQ(b.eval("String(sessionStorage.getItem('s'))"), "null");
    EXPECT_EQ(other.eval("String(localStorage.getItem('k')) + localStorage.length"), "null0");
    EXPECT_EQ(b.eval("localStorage.key(0) + ',' + localStorage.key(1) + ',' + localStorage.key(2)"), "k,obj,null");
    b.eval("localStorage.removeItem('k')");
    EXPECT_EQ(a.eval("localStorage.length + localStorage.key(0)"), "1obj");
    EXPECT_EQ(a.eval("window.localStorage === localStorage"), "true");
    // The next page of the tab has what the one before stored
    Page next(kPage), elsewhere(kPage);
    const FrameToken token = browser.show(*next.script, "https://site.test/next", 7);
    next.eval("sessionStorage.setItem('s', 'tab')");
    browser.frames.revoke(token);
    browser.show(*elsewhere.script, "https://site.test/after", 7);
    EXPECT_EQ(elsewhere.eval("sessionStorage.getItem('s')"), "tab");

    // Spec errors
    EXPECT_EQ(a.eval("var r = 'no'; try { localStorage.setItem('x') } catch (e) { r = e.name } r"), "TypeError");
    EXPECT_EQ(a.eval("r = 'no'; try { localStorage.setItem('big', 'x'.repeat(6 * 1024 * 1024)) }"
                     " catch (e) { r = e.name + ' ' + e.code + ' ' + (e instanceof Error) } r"),
              "QuotaExceededError 22 true");
    EXPECT_EQ(a.eval("String(localStorage.getItem('big'))"), "null");
    a.eval("localStorage.clear()");
    EXPECT_EQ(b.eval("localStorage.length"), "0");

    // A page without an origin still has a working storage, its own
    Page blank(kPage);
    browser.show(*blank.script, "about:blank");
    blank.eval("localStorage.setItem('mine', 'y')");
    EXPECT_EQ(blank.eval("localStorage.getItem('mine')"), "y");
    EXPECT_EQ(other.eval("String(localStorage.getItem('mine'))"), "null");
}

TEST(WebStorage, LocalStorageIsKeptOnDisk) {
    namespace fs = std::filesystem;
    // The process id: ctest runs this binary and its GC-check twin at the
    // same time, and the random seed is 0 for both unless tests are shuffled
    fs::path dir = fs::temp_directory_path() / ("zepra-storage-test-" + std::to_string(::getpid()) + "-" +
                                                std::to_string(::testing::UnitTest::GetInstance()->random_seed()));
    fs::remove_all(dir);
    {
        TestBrowser browser;
        browser.storage.setDirectory(dir.string());
        Page page(kPage);
        browser.show(*page.script, "http://127.0.0.1:8000/app");
        page.eval("localStorage.setItem('theme', 'dark'); localStorage.setItem('multi\\nline', 'a\\tb')");
        browser.storage.flush(true);
    }
    EXPECT_TRUE(fs::exists(dir / "http%3A%2F%2F127.0.0.1%3A8000.localstorage"));
    {   // another run of the browser reads it back
        TestBrowser browser;
        browser.storage.setDirectory(dir.string());
        Page page(kPage);
        browser.show(*page.script, "http://127.0.0.1:8000/other-page");
        EXPECT_EQ(page.eval("localStorage.getItem('theme') + '|' + JSON.stringify(localStorage.getItem('multi\\nline'))"),
                  "dark|\"a\\tb\"");
    }
    fs::remove_all(dir);
}

// A page the browser gave nothing keeps what it stores to itself, whatever its address
TEST(WebStorage, WithoutTheBrowsersServicesStorageIsThePagesOwn) {
    Page a(kPage), b(kPage);
    a.script->setPageUrl("https://site.test/");
    b.script->setPageUrl("https://site.test/");
    a.eval("localStorage.setItem('k', 'l'); sessionStorage.setItem('k', 's')");
    EXPECT_EQ(a.eval("localStorage.getItem('k') + sessionStorage.getItem('k')"), "ls");
    EXPECT_EQ(b.eval("String(localStorage.getItem('k')) + sessionStorage.getItem('k')"), "nullnull");
}

// The address a page's scripts go by is not what its storage goes by
TEST(WebStorage, ThePagesOwnAddressDoesNotNameItsStorage) {
    TestBrowser browser;
    Page site(kPage), other(kPage);
    browser.show(*site.script, "https://site.test/");
    site.eval("localStorage.setItem('k', 'secret')");
    browser.show(*other.script, "https://other.test/");
    other.script->setPageUrl("https://site.test/");
    EXPECT_EQ(other.eval("String(localStorage.getItem('k'))"), "null");
}

TEST(WebStorage, ADocumentThatIsGoneHasNone) {
    TestBrowser browser;
    Page page(kPage), other(kPage);
    const FrameToken token = browser.show(*page.script, "https://site.test/");
    browser.show(*other.script, "https://site.test/");
    page.eval("localStorage.setItem('k', 1); var kept = localStorage;");
    browser.frames.revoke(token);
    EXPECT_EQ(page.eval("[function () { kept.getItem('k'); }, function () { kept.setItem('k', 2); }, function () { kept.clear(); },"
                        " function () { kept.length; }, function () { sessionStorage.setItem('k', 2); }].map(function (f) {"
                        " try { f(); return 'none'; } catch (e) { return e.name + (e instanceof DOMException); } }).join()"),
              "SecurityErrortrue,SecurityErrortrue,SecurityErrortrue,SecurityErrortrue,SecurityErrortrue");
    EXPECT_EQ(other.eval("localStorage.getItem('k')"), "1");
}

// =============================================================================
// The storage event (HTML 12.2.1)
// =============================================================================

namespace {
const char* const kHearStorage =
    "var heard = []; addEventListener('storage', function (e) {"
    " heard.push([e.key, e.oldValue, e.newValue, e.url, e.storageArea === localStorage ? 'local' : e.storageArea === sessionStorage ? 'session' : '?'].map(String).join()); });";
}

TEST(StorageEvents, TellTheOtherDocumentsWhatChanged) {
    TestBrowser browser;
    Page writer(kPage), reader(kPage), other(kPage);
    browser.show(*writer.script, "https://site.test/writer?q#part", 1);
    browser.show(*reader.script, "https://site.test/reader", 2);
    browser.show(*other.script, "https://other.test/", 3);
    for (Page* page : {&writer, &reader, &other}) page->eval(kHearStorage);
    writer.eval("localStorage.setItem('k', 'a'); localStorage.k = 'b'; localStorage.k = 'b'; localStorage.removeItem('k');"
                " localStorage.removeItem('k'); localStorage.x = 1; localStorage.clear(); localStorage.clear(); sessionStorage.s = 1;");
    EXPECT_EQ(reader.eval("heard.length"), "0") << "never inside the call that changed it";
    for (Page* page : {&writer, &reader, &other}) page->script->processTimers();
    const std::string url = ",https://site.test/writer?q,local";
    EXPECT_EQ(reader.eval("heard.join(' ')"), "k,null,a" + url + " k,a,b" + url + " k,b,null" + url + " x,null,1" + url +
                                                  " null,null,null" + url);
    EXPECT_EQ(writer.eval("heard.length"), "0");
    EXPECT_EQ(other.eval("heard.length"), "0");
}

TEST(StorageEvents, SessionStorageTellsTheTabsOwnDocuments) {
    TestBrowser browser;
    Page writer(kPage), sameTab(kPage), otherTab(kPage);
    browser.show(*writer.script, "https://site.test/1", 1);
    browser.show(*sameTab.script, "https://site.test/2", 1);
    browser.show(*otherTab.script, "https://site.test/3", 2);
    sameTab.eval(kHearStorage);
    otherTab.eval(kHearStorage);
    writer.eval("sessionStorage.k = 'v'");
    sameTab.script->processTimers();
    otherTab.script->processTimers();
    EXPECT_EQ(sameTab.eval("heard.join(' ')"), "k,null,v,https://site.test/1,session");
    EXPECT_EQ(otherTab.eval("heard.length"), "0");
}

TEST(StorageEvents, AreTheBrowsersOwn) {
    TestBrowser browser;
    Page writer(kPage), reader("<body onstorage=\"attribute = event.key\"></body>");
    browser.show(*writer.script, "https://site.test/1");
    browser.show(*reader.script, "https://site.test/2");
    // (what the page does to the class does not reach the event)
    reader.eval("var seen = '', attribute = '', RealStorageEvent = StorageEvent; StorageEvent = function () {};"
                "onstorage = null; addEventListener('storage', function (e) {"
                " seen = [e.isTrusted, e instanceof RealStorageEvent, e.type, e.bubbles, e.cancelable, e.target === window].join(); });");
    writer.eval("localStorage.k = 1");
    reader.script->processTimers();
    EXPECT_EQ(reader.eval("seen"), "true,true,storage,false,false,true");

    Page body("<body onstorage=\"attribute = event.key\"></body>"), property(kPage);
    browser.show(*body.script, "https://site.test/3");
    browser.show(*property.script, "https://site.test/4");
    body.eval("var attribute = ''");
    property.eval("var got = ''; onstorage = function (e) { got = e.newValue; }");
    writer.eval("localStorage.k = 2");
    body.script->processTimers();
    property.script->processTimers();
    EXPECT_EQ(body.eval("attribute"), "k");
    EXPECT_EQ(property.eval("got"), "2");
}

TEST(StorageEvents, EachIsATaskOfItsOwn) {
    TestBrowser browser;
    Page writer(kPage), reader(kPage);
    browser.show(*writer.script, "https://site.test/1");
    browser.show(*reader.script, "https://site.test/2");
    reader.eval("var order = []; addEventListener('storage', function (e) { order.push(e.key);"
                " Promise.resolve().then(function () { order.push('then ' + e.key); }); if (e.key === 'a') throw new Error('mine'); });");
    writer.eval("localStorage.a = 1; localStorage.b = 1;");
    reader.script->processTimers();
    EXPECT_EQ(reader.eval("order.join()"), "a,then a,b,then b");
}

TEST(StorageEvents, ADocumentThatIsGoneHearsNothing) {
    TestBrowser browser;
    Page writer(kPage), reader(kPage);
    browser.show(*writer.script, "https://site.test/1");
    const FrameToken token = browser.show(*reader.script, "https://site.test/2");
    reader.eval(kHearStorage);
    writer.eval("localStorage.a = 1");
    browser.frames.revoke(token);
    reader.script->processTimers();
    EXPECT_EQ(reader.eval("heard.length"), "0");
}

// =============================================================================
// window.location and history
// =============================================================================

TEST(PageUrl, SplitsAndResolves) {
    PageUrl u = PageUrl::parse("HTTPS://User:pw@Example.COM:443/a/./b/../c?x=1#top");
    ASSERT_TRUE(u.valid);
    EXPECT_EQ(u.href(), "https://User:pw@example.com/a/c?x=1#top");
    EXPECT_EQ(u.origin(), "https://example.com");
    EXPECT_EQ(u.host(), "example.com");
    EXPECT_EQ(u.search(), "?x=1");
    EXPECT_EQ(u.hash(), "#top");
    EXPECT_EQ(PageUrl::parse("http://h:8080").href(), "http://h:8080/");
    EXPECT_EQ(PageUrl::parse("http://h:080/").port, "");
    EXPECT_EQ(PageUrl::parse("file:///home/me/page.html").href(), "file:///home/me/page.html");
    EXPECT_EQ(PageUrl::parse("file:///home/me/page.html").origin(), "null");
    EXPECT_EQ(PageUrl::parse("about:blank").pathname, "blank");
    EXPECT_FALSE(PageUrl::parse("C:/x").valid);
    EXPECT_FALSE(PageUrl::parse("http://").valid);

    const std::string base = "https://a.com/dir/page.html?q=1#f";
    EXPECT_EQ(PageUrl::resolve(base, "other.html").href(), "https://a.com/dir/other.html");
    EXPECT_EQ(PageUrl::resolve(base, "../up").href(), "https://a.com/up");
    EXPECT_EQ(PageUrl::resolve(base, "/root?z").href(), "https://a.com/root?z");
    EXPECT_EQ(PageUrl::resolve(base, "?n=2").href(), "https://a.com/dir/page.html?n=2");
    EXPECT_EQ(PageUrl::resolve(base, "#g").href(), "https://a.com/dir/page.html?q=1#g");
    EXPECT_EQ(PageUrl::resolve(base, "").href(), "https://a.com/dir/page.html?q=1");
    EXPECT_EQ(PageUrl::resolve(base, "//cdn.net/x.js").href(), "https://cdn.net/x.js");
    EXPECT_EQ(PageUrl::resolve(base, "http://b.org").href(), "http://b.org/");
    EXPECT_EQ(PageUrl::resolve(base, "  sub\\x  ").href(), "https://a.com/dir/sub/x");
    EXPECT_EQ(PageUrl::resolve(base, "https:same.html").href(), "https://a.com/dir/same.html");
    EXPECT_FALSE(PageUrl::resolve(base, "https://").valid);
    EXPECT_EQ(PageUrl::resolve("about:blank", "#x").href(), "about:blank#x");
    EXPECT_FALSE(PageUrl::resolve("about:blank", "page.html").valid);
}

struct LocationPage : Page {
    std::vector<NavigationRequest> navigations;
    explicit LocationPage(const std::string& url) : Page(kPage) {
        script->setPageUrl(url);
        script->setNavigationHandler([this](const NavigationRequest& r) { navigations.push_back(r); });
    }
    std::string last() const {
        if (navigations.empty()) return "<none>";
        const char* kinds[] = {"assign", "replace", "reload", "same-document"};
        return std::string(kinds[static_cast<int>(navigations.back().kind)]) + " " + navigations.back().url;
    }
};

TEST(PageUrl, HostsAreChecked) {
    for (const char* bad : {"https://[", "http://[zz]/", "http://[1:2]/", "http://[1::2::3]/", "http://a%20b/", "http://a%zz/", "http://a b/",
                            "http://a:b:80/", "http://a|b/", "http://a^b/", "http://[::1.2.3]/"}) {
        EXPECT_FALSE(PageUrl::parse(bad).valid) << bad;
    }
    for (const char* good : {"http://[::1]:8080/x", "http://[2001:db8::ff00:42:8329]/", "http://[::ffff:1.2.3.4]/", "http://[1:2:3:4:5:6:7:8]/",
                             "http://a_b.test/", "http://127.0.0.1:3000/", "http://user:p%20w@a.test/", "file:///etc/x"}) {
        EXPECT_TRUE(PageUrl::parse(good).valid) << good;
    }
    EXPECT_EQ(PageUrl::parse("http://%61.test/").hostname, "a.test");
    EXPECT_EQ(PageUrl::parse("file://C|/foo/bar").href(), "file:///C:/foo/bar");
}

TEST(Location, ReadsThePageUrl) {
    LocationPage page("https://shop.example.com:8443/items/list.html?page=2#reviews");
    EXPECT_EQ(page.eval("[location.href, location.protocol, location.host, location.hostname, location.port,"
                        " location.pathname, location.search, location.hash, location.origin].join(' | ')"),
              "https://shop.example.com:8443/items/list.html?page=2#reviews | https: | shop.example.com:8443 | "
              "shop.example.com | 8443 | /items/list.html | ?page=2 | #reviews | https://shop.example.com:8443");
    EXPECT_EQ(page.eval("[String(location), location.toString() === location.href, window.location === location,"
                        " document.location === location].join()"),
              "https://shop.example.com:8443/items/list.html?page=2#reviews,true,true,true");
    // Before the browser gives it one, the page is about:blank
    Page blank(kPage);
    EXPECT_EQ(blank.eval("location.href + ' ' + location.origin"), "about:blank null");
}

TEST(Location, AssigningAsksTheBrowserToNavigate) {
    LocationPage page("https://a.com/dir/page.html");
    page.eval("location.href = 'next.html?x=1'");
    EXPECT_EQ(page.last(), "assign https://a.com/dir/next.html?x=1");
    // The page keeps its URL until the browser loads the new one
    EXPECT_EQ(page.eval("location.pathname"), "/dir/page.html");
    page.eval("location.assign('/root')");
    EXPECT_EQ(page.last(), "assign https://a.com/root");
    page.eval("location.replace('https://b.org/elsewhere')");
    EXPECT_EQ(page.last(), "replace https://b.org/elsewhere");
    page.eval("location.reload()");
    EXPECT_EQ(page.last(), "reload https://a.com/dir/page.html");
    page.eval("window.location = '../up.html'");
    EXPECT_EQ(page.last(), "assign https://a.com/up.html");
    page.eval("location = 'bare.html'");
    EXPECT_EQ(page.last(), "assign https://a.com/dir/bare.html");
    page.eval("location.search = 'q=zepra'");
    EXPECT_EQ(page.last(), "assign https://a.com/dir/page.html?q=zepra");
    page.eval("location.pathname = 'p/../q'");
    EXPECT_EQ(page.last(), "assign https://a.com/q");
    page.eval("location.hostname = 'B.example'");
    EXPECT_EQ(page.last(), "assign https://b.example/dir/page.html");
    page.eval("location.port = '8080'");
    EXPECT_EQ(page.last(), "assign https://a.com:8080/dir/page.html");
    page.eval("location.protocol = 'http'");
    EXPECT_EQ(page.last(), "assign http://a.com/dir/page.html");
    EXPECT_EQ(page.eval("(function () { try { location.href = 'http://'; } catch (e) { return e.name; } })()"),
              "SyntaxError");
}

TEST(Location, FragmentChangesStayOnThePage) {
    LocationPage page("https://a.com/doc.html?v=1");
    page.eval("var seen = []; window.addEventListener('hashchange', function (e) {"
              "  seen.push(e.type + ' ' + e.oldURL + ' -> ' + e.newURL + ' ' + location.hash); });"
              "location.hash = 'part2';");
    EXPECT_EQ(page.last(), "same-document https://a.com/doc.html?v=1#part2");
    EXPECT_EQ(page.eval("location.hash + ' ' + location.href"), "#part2 https://a.com/doc.html?v=1#part2");
    // hashchange comes later, as a task
    EXPECT_EQ(page.eval("seen.length"), "0");
    page.script->processTimers();
    EXPECT_EQ(page.eval("seen.join()"),
              "hashchange https://a.com/doc.html?v=1 -> https://a.com/doc.html?v=1#part2 #part2");
    // A link-style assignment that only changes the fragment does not load either
    page.eval("location.href = '#part3'");
    EXPECT_EQ(page.last(), "same-document https://a.com/doc.html?v=1#part3");
    // The same fragment again changes nothing
    size_t count = page.navigations.size();
    page.eval("location.hash = '#part3'");
    EXPECT_EQ(page.navigations.size(), count);
    // Leaving the fragment for another query loads
    page.eval("location.href = '?v=2#part3'");
    EXPECT_EQ(page.last(), "assign https://a.com/doc.html?v=2#part3");
}

TEST(History, PushAndReplaceStateChangeTheUrl) {
    LocationPage page("https://app.test/");
    page.eval("history.pushState({ view: 'inbox' }, '', '/mail/inbox')");
    EXPECT_EQ(page.last(), "same-document https://app.test/mail/inbox");
    EXPECT_EQ(page.eval("[location.pathname, history.state.view, history.length].join()"), "/mail/inbox,inbox,2");
    page.eval("history.replaceState(null, '', '?unread=1')");
    EXPECT_EQ(page.eval("[location.href, history.state, history.length].join()"),
              "https://app.test/mail/inbox?unread=1,,2");
    // Only the state, no URL
    page.eval("history.replaceState({ n: 1 }, '')");
    EXPECT_EQ(page.eval("history.state.n + ' ' + location.search"), "1 ?unread=1");
    EXPECT_EQ(page.eval("(function () { try { history.pushState(null, '', 'https://evil.test/'); }"
                        " catch (e) { return e.name; } })()"),
              "SecurityError");
    EXPECT_EQ(page.eval("location.host"), "app.test");
}

TEST(History, BackAndForwardMoveBetweenPushedEntriesAndFirePopstate) {
    // What a client-side router depends on: back() to a pushState entry
    // changes the URL and history.state and fires popstate, as a task
    LocationPage page("https://app.test/");
    page.eval("var seen = [];"
              "window.addEventListener('popstate', function (e) {"
              "  seen.push('pop ' + JSON.stringify(e.state) + ' ' + location.pathname + location.hash + ' ' +"
              "            (e.state === history.state)); });"
              "window.addEventListener('hashchange', function (e) { seen.push('hash ' + location.hash); });"
              "history.replaceState({ page: 0 }, '');"
              "history.pushState({ page: 1 }, '', '/one');"
              "history.pushState({ page: 2 }, '', '/two');");
    page.eval("history.back()");
    // Not yet: the traversal is a task
    EXPECT_EQ(page.eval("[location.pathname, history.state.page, seen.length].join()"), "/two,2,0");
    page.script->processTimers();
    EXPECT_EQ(page.eval("[location.pathname, history.state.page, history.length].join()"), "/one,1,3");
    EXPECT_EQ(page.eval("seen.join('; ')"), "pop {\"page\":1} /one true");
    EXPECT_EQ(page.last(), "same-document https://app.test/one");
    // Two steps at once, then forward again
    page.eval("seen = []; history.back(); history.forward(); history.go(-1);");
    page.script->processTimers();
    EXPECT_EQ(page.eval("seen.join('; ') + ' | ' + location.pathname"),
              "pop {\"page\":0} / true; pop {\"page\":1} /one true; pop {\"page\":0} / true | /");
    page.eval("seen = []; history.go(2)");
    page.script->processTimers();
    EXPECT_EQ(page.eval("seen.join('; ')"), "pop {\"page\":2} /two true");
    // Steps that leave the document's entries are not made here
    EXPECT_FALSE(page.script->canTraverseHistory(1));
    EXPECT_FALSE(page.script->traverseHistory(-3));
    EXPECT_TRUE(page.script->canTraverseHistory(-2));
    page.eval("seen = []; history.forward(); history.go(-5)");
    page.script->processTimers();
    EXPECT_EQ(page.eval("seen.length + ' ' + location.pathname"), "0 /two");
    // A push after going back drops the entries ahead
    page.eval("history.back()");
    page.script->processTimers();
    page.eval("seen = []; history.pushState({ page: 3 }, '', '/three'); history.forward();");
    page.script->processTimers();
    EXPECT_EQ(page.eval("[seen.length, location.pathname, history.length, history.state.page].join()"),
              "0,/three,3,3");
}

TEST(History, FragmentEntriesFirePopstateAndHashchange) {
    LocationPage page("https://app.test/doc");
    page.eval("var seen = [];"
              "window.onpopstate = function (e) { seen.push('pop ' + e.state + ' ' + location.hash); };"
              "window.onhashchange = function (e) { seen.push('hash ' + e.oldURL.split('/doc')[1] + '>' + location.hash); };"
              "history.replaceState('first', '');"
              "location.hash = 'a';");
    page.script->processTimers();
    // A fragment navigation: a new entry without a state
    EXPECT_EQ(page.eval("seen.join('; ') + ' | ' + history.state + ' ' + history.length"),
              "pop null #a; hash >#a | null 2");
    page.eval("seen = []; history.back()");
    page.script->processTimers();
    EXPECT_EQ(page.eval("seen.join('; ') + ' | ' + history.state + ' ' + location.href"),
              "pop first ; hash #a> | first https://app.test/doc");
}

/// The browser's side: the entries of one document, and what was asked
struct HostedPage : LocationPage {
    std::vector<HistoryRecord> entries;
    std::vector<int> asked;
    std::vector<std::string> log;

    explicit HostedPage(const std::string& url) : LocationPage(url) {
        entries.push_back({url, nullptr, false});
        HistoryHost host;
        host.commit = [this](const HistoryRecord& record, bool push) {
            log.push_back((push ? "push " : "replace ") + record.url + (record.state ? " state" : "") +
                          (record.manualScroll ? " manual" : ""));
            if (push) entries.push_back(record);
            else entries.back() = record;
        };
        host.length = [] { return 7; };
        host.traverse = [this](int delta) { asked.push_back(delta); };
        host.scrollRestoration = [this](bool manual) { log.push_back(manual ? "scroll manual" : "scroll auto"); };
        script->setHistoryHost(std::move(host));
    }
    std::string told() {
        std::string all;
        for (const std::string& line : std::exchange(log, {})) all += (all.empty() ? "" : "; ") + line;
        return all;
    }
};

TEST(HistoryHosted, TheBrowserIsToldOfEntriesAndGivesTheLength) {
    HostedPage page("https://app.test/");
    page.eval("history.pushState({ n: 1 }, '', '/one'); history.pushState(null, '', '/two');"
              "history.replaceState('text', ''); history.scrollRestoration = 'manual'; history.scrollRestoration = 'other';"
              "history.pushState(null, '');");
    EXPECT_EQ(page.told(), "push https://app.test/one state; push https://app.test/two; replace https://app.test/two state; "
                           "scroll manual; push https://app.test/two manual");
    EXPECT_EQ(page.eval("[history.length, history.state, history.scrollRestoration].join()"), "7,,manual");
    // What cannot be cloned makes no entry
    EXPECT_EQ(page.eval("(function () { try { history.pushState(function () {}, '', '/bad'); } catch (e) { return e.name; } })()"
                        " + ' ' + location.pathname"), "DataCloneError /two");
    EXPECT_EQ(page.told(), "");
}

TEST(HistoryHosted, StepsAreTheBrowsersToMake) {
    HostedPage page("https://app.test/");
    page.eval("var pops = 0; window.onpopstate = function () { pops++; }; history.pushState(1, '', '/one');"
              "history.back(); history.back(); history.forward(); history.go(-3);");
    page.script->processTimers();
    EXPECT_EQ(page.asked, (std::vector<int>{-1, -1, 1, -3}));
    EXPECT_EQ(page.eval("[location.pathname, history.state, pops].join()"), "/one,1,0");
    // go(0) reloads, as without a host
    page.eval("history.go(0)");
    EXPECT_EQ(page.last(), "reload https://app.test/one");
    EXPECT_EQ(page.asked.size(), 4u);
}

TEST(HistoryHosted, ShowingAnEntryChangesUrlAndStateAndFiresTheEvents) {
    HostedPage page("https://app.test/");
    page.eval("var seen = [], kept = { deep: { n: 1 } };"
              "window.onpopstate = function (e) { seen.push('pop ' + JSON.stringify(e.state) + ' ' + location.pathname + location.hash + ' ' +"
              "  (e.state === history.state)); };"
              "window.onhashchange = function (e) { seen.push('hash ' + e.oldURL.split('/one')[1] + '>' + location.hash); };"
              "history.pushState(kept, '', '/one'); history.pushState(null, '', '/one#there');"
              "history.scrollRestoration = 'manual'; kept.deep.n = 2;");
    HistoryRecord one = page.entries.at(1);
    page.script->showHistoryRecord(one);
    EXPECT_EQ(page.eval("seen.join('; ')"), "pop {\"deep\":{\"n\":1}} /one true; hash #there>");
    EXPECT_EQ(page.eval("history.scrollRestoration"), "auto");
    EXPECT_EQ(page.last(), "same-document https://app.test/one");
    page.eval("seen = []");
    page.script->showHistoryRecord(HistoryRecord(page.entries.at(0)));
    EXPECT_EQ(page.eval("seen.join('; ')"), "pop null / true");
}

TEST(HistoryHosted, AStateOutlivesItsDocument) {
    HistoryRecord record;
    {
        HostedPage before("https://app.test/");
        before.eval("history.pushState({ list: [1, 2], when: new Date(5) }, '', '/one'); history.scrollRestoration = 'manual';");
        record = before.entries.at(1);
        record.manualScroll = true;
    }
    HostedPage after("https://app.test/one");
    after.eval("var pops = 0; window.onpopstate = function () { pops++; };");
    after.script->startFromHistoryRecord(record);
    EXPECT_EQ(after.eval("[history.state.list.length, history.state.when.getTime(), history.state.list instanceof Array,"
                         " history.scrollRestoration, pops].join()"), "2,5,true,manual,0");
}

TEST(HistoryHosted, AStateOverTheLimitMakesNoEntry) {
    HostedPage page("https://app.test/");
    page.eval("var tried = function (method, state) {"
              "  try { history[method](state, '', '/big'); return 'ok'; } catch (e) { return e.name + ' ' + (e instanceof DOMException); } };"
              "history.replaceState('kept', '');");
    page.told();
    // 16 MiB with the few bytes around the text
    EXPECT_EQ(page.eval("[tried('pushState', 'x'.repeat(16777216)), tried('replaceState', 'x'.repeat(16777216)),"
                        " tried('pushState', { b: new ArrayBuffer(16777216) }), location.pathname, history.state].join()"),
              "DataCloneError true,DataCloneError true,DataCloneError true,/,kept");
    EXPECT_EQ(page.told(), "");
    EXPECT_EQ(page.eval("tried('pushState', 'x'.repeat(16777216 - 14)) + history.state.length"), "ok16777202");
    EXPECT_EQ(page.entries.back().state->size(), size_t(16) << 20);
    // One whose digits alone would take minutes to write
    EXPECT_EQ(page.eval("tried('pushState', 1n << 20000000n)"), "DataCloneError true");
    // Without a browser around it too
    LocationPage alone("https://app.test/");
    EXPECT_EQ(alone.eval("var name = 'ok'; try { history.pushState('x'.repeat(16777216), ''); } catch (e) { name = e.name; }"
                         " name + history.length"), "DataCloneError1");
}

TEST(HistoryHosted, AStateThatCannotBeReadIsNull) {
    HostedPage page("https://app.test/");
    page.eval("var seen = []; window.onpopstate = function (e) { seen.push(e.state + ' ' + history.state); };"
              "history.pushState({ list: [1, 2] }, '', '/one'); history.replaceState(5, '', '/two');");
    HistoryRecord record = page.entries.at(1);
    const std::string good = *record.state;
    for (const std::string& bytes : {std::string(), std::string("no state"), good.substr(0, good.size() - 1), good + "x"}) {
        record.state = std::make_shared<const std::string>(bytes);
        page.script->showHistoryRecord(record);
        page.script->startFromHistoryRecord(record);
        EXPECT_EQ(page.eval("seen.pop() + ' ' + history.state"), "null null null");
    }
    record.state = std::make_shared<const std::string>(good);
    page.script->showHistoryRecord(record);
    EXPECT_EQ(page.eval("seen.pop()"), "5 5");
}

TEST(HistoryHosted, FragmentsPushOnlyOnceThePageIsLoaded) {
    HostedPage page("https://app.test/doc");
    page.eval("location.hash = 'early'");
    EXPECT_EQ(page.told(), "replace https://app.test/doc#early");
    // The user's click makes the difference, and links are not Location
    bool active = true;
    page.script->setActivationQuery([&active](bool) { return active; });
    page.eval("location.hash = 'clicked'");
    active = false;
    page.script->navigateToFragment("https://app.test/doc#link", false);
    EXPECT_EQ(page.told(), "push https://app.test/doc#clicked; push https://app.test/doc#link");
    EXPECT_FALSE(page.script->completelyLoaded());
    page.eval("window.onload = function () { location.hash = 'loading'; }");
    page.script->fireLoadEvent();
    EXPECT_TRUE(page.script->completelyLoaded());
    page.eval("location.hash = 'late'; location.replace('#instead'); location.hash = 'instead'");
    EXPECT_EQ(page.told(), "replace https://app.test/doc#loading; push https://app.test/doc#late; "
                           "replace https://app.test/doc#instead");
}

// ============================================================================
// <script> elements: prepare / execute (script_elements.cpp)
// ============================================================================

namespace {

/// A ScriptFetcher that answers when the test says so
struct HeldFetches {
    std::vector<std::pair<std::string, ScriptFetchDone>> pending;
    std::map<std::string, std::string> files;   // url suffix -> body (missing: 404)

    ScriptFetcher fetcher() {
        return [this](const std::string& url, ScriptFetchDone done) { pending.emplace_back(url, std::move(done)); };
    }
    /// Answers the request whose URL ends in `suffix`
    void answer(const std::string& suffix) {
        for (auto it = pending.begin(); it != pending.end(); ++it) {
            if (it->first.size() < suffix.size() || it->first.compare(it->first.size() - suffix.size(), suffix.size(), suffix) != 0) continue;
            ScriptFetchResult result;
            auto file = files.find(suffix);
            result.ok = file != files.end();
            if (result.ok) result.body = file->second;
            else result.error = "HTTP 404";
            ScriptFetchDone done = std::move(it->second);
            pending.erase(it);
            done(std::move(result));
            return;
        }
        ADD_FAILURE() << "no request for " << suffix;
    }
};

}  // namespace

TEST(ScriptElements, ScriptInsertedInlineRunsInsideAppendChild) {
    Page page("<html><head></head><body></body></html>");
    page.script->setPageUrl("https://example.test/index.html");
    EXPECT_EQ(page.eval(R"JS(
        var log = [];
        var s = document.createElement('script');
        s.id = 'inl';
        s.textContent = "log.push('run:' + document.currentScript.id)";
        log.push('before'); document.head.appendChild(s); log.push('after');
        log.push('cs:' + document.currentScript);
        log.join())JS"), "before,run:inl,after,cs:null");
    // Already started: moving it does not run it again
    EXPECT_EQ(page.eval("document.body.appendChild(s); log.length"), "4");
}

TEST(ScriptElements, ScriptInsertedExternalRunsAfterTheInsertingScript) {
    Page page("<html><head></head><body></body></html>");
    page.script->setPageUrl("https://example.test/dir/index.html");
    HeldFetches net;
    net.files["/dir/a.js"] = "log.push('a:' + (document.currentScript && document.currentScript.id))";
    page.script->setScriptFetcher(net.fetcher());
    EXPECT_EQ(page.eval(R"JS(
        var log = [];
        var a = document.createElement('script');
        a.id = 'A'; a.src = 'a.js';
        a.onload = function (e) { log.push('onload:' + (e.target === a)); };
        a.addEventListener('load', function () { log.push('listener'); });
        document.head.appendChild(a);
        log.push('appended async=' + a.async + ' src=' + a.src);
        log.join())JS"), "appended async=true src=https://example.test/dir/a.js");
    ASSERT_EQ(net.pending.size(), 1u);
    EXPECT_EQ(net.pending[0].first, "https://example.test/dir/a.js");
    net.answer("/dir/a.js");
    // The answer only lands in the inbox; the script runs as a task of its own
    EXPECT_EQ(page.eval("log.length"), "1");
    page.script->processTimers();
    EXPECT_EQ(page.eval("log.join()"), "appended async=true src=https://example.test/dir/a.js,a:A,listener,onload:true");
    EXPECT_EQ(page.script->pendingScriptCount(), 0u);
}

TEST(ScriptElements, FailedFetchFiresErrorAndAsyncFalseKeepsOrder) {
    Page page("<html><head></head><body></body></html>");
    page.script->setPageUrl("https://example.test/");
    HeldFetches net;
    net.files["/1.js"] = "log.push('1')";
    net.files["/2.js"] = "log.push('2')";
    page.script->setScriptFetcher(net.fetcher());
    page.eval(R"JS(
        var log = [];
        function add(src, ordered) {
            var s = document.createElement('script');
            if (ordered) s.async = false;
            s.src = src;
            s.onload = function () { log.push('load ' + src); };
            s.onerror = function (e) { log.push('error ' + src + ' ' + e.type); };
            document.body.appendChild(s);
        }
        add('1.js', true); add('2.js', true); add('missing.js', false);
        var e = document.createElement('script'); e.setAttribute('src', '');
        e.onerror = function () { log.push('empty src error'); };
        document.body.appendChild(e);
        0)JS");
    // The second arrives first: it still waits for the first
    net.answer("/2.js");
    page.script->processTimers();
    EXPECT_EQ(page.eval("log.join()"), "empty src error");
    net.answer("/missing.js");
    net.answer("/1.js");
    page.script->processTimers();
    EXPECT_EQ(page.eval("log.join()"), "empty src error,error missing.js error,1,load 1.js,2,load 2.js");
}

TEST(ScriptElements, TypesInnerHTMLAndLateText) {
    Page page("<html><head></head><body></body></html>");
    EXPECT_EQ(page.eval(R"JS(
        var log = [];
        function dyn(type, code) {
            var s = document.createElement('script');
            if (type) s.type = type;
            s.text = code;
            document.body.appendChild(s);
            return s;
        }
        dyn('application/json', "log.push('json')");
        dyn('text/plain', "log.push('plain')");
        dyn(' TEXT/JavaScript ', "log.push('js')");
        var nm = document.createElement('script'); nm.setAttribute('nomodule', ''); nm.text = "log.push('nomodule')";
        document.body.appendChild(nm);
        var d = document.createElement('div');
        d.innerHTML = '<script>log.push("innerHTML")<\/script>';
        document.body.appendChild(d);
        var late = document.createElement('script');
        document.body.appendChild(late);
        late.textContent = "log.push('late')";
        late.textContent = "log.push('late again')";
        var detached = document.createElement('div');
        var ds = document.createElement('script'); ds.text = "log.push('connected')";
        detached.appendChild(ds);
        log.push('|');
        document.body.appendChild(detached);
        log.push(document.scripts.length);
        log.join())JS"), "js,late,|,connected,7");
}

TEST(ScriptElements, ParserScriptsDeferAndSelfRemoval) {
    Page page(R"HTML(<html><head>
        <script>var log = []; document.addEventListener('DOMContentLoaded', function () { log.push('DCL'); });</script>
        <script defer src="d.js"></script>
        <script id="self">var me = document.currentScript; me.parentNode.removeChild(me); log.push('self:' + me.id);</script>
        <script id="next">log.push('next:' + document.currentScript.id + ':' + document.currentScript.async);</script>
        </head><body><script src="b.js" onload="log.push('b loaded')"></script><script>log.push('body')</script></body></html>)HTML");
    page.script->setPageUrl("https://example.test/");
    page.script->setScriptFetcher([](const std::string& url, ScriptFetchDone done) {
        ScriptFetchResult result;
        result.ok = true;
        result.body = "log.push('" + url.substr(url.rfind('/') + 1) + "')";
        done(std::move(result));
    });
    page.script->runParserScripts(nullptr);
    page.script->runDeferredScripts();
    page.script->fireDOMContentLoaded();
    EXPECT_EQ(page.eval("log.join()"), "self:self,next:next:false,b.js,b loaded,body,d.js,DCL");
}

TEST(ScriptElements, AdvanceParsingWaitsWithoutBlocking) {
    Page page(R"HTML(<html><head>
        <script>var log = []; document.addEventListener('DOMContentLoaded', function () { log.push('DCL:' + document.readyState); });
        window.addEventListener('load', function () { log.push('load'); });</script>
        <script src="blocking.js"></script>
        <script defer src="d.js"></script>
        <script async src="async.js"></script>
        <script>log.push('after-blocking')</script>
        </head><body><script src="b.js"></script><script>log.push('body')</script></body></html>)HTML");
    page.script->setPageUrl("https://example.test/");
    HeldFetches net;
    net.files["/blocking.js"] = "log.push('blocking')";
    net.files["/d.js"] = "log.push('defer')";
    net.files["/async.js"] = "log.push('async')";
    net.files["/b.js"] = "log.push('b')";
    page.script->setScriptFetcher(net.fetcher());
    auto later = std::chrono::steady_clock::now() + std::chrono::seconds(5);

    page.script->beginParsing(nullptr);
    // Stops at the parser-blocking script, which is not here yet (the
    // browser's preload scan has requested the later ones already)
    EXPECT_FALSE(page.script->advanceParsing(later));
    EXPECT_EQ(page.eval("log.join()"), "");
    EXPECT_FALSE(page.script->parsingDone());
    EXPECT_FALSE(page.script->advanceParsing(later));
    net.answer("/blocking.js");
    EXPECT_FALSE(page.script->advanceParsing(later));   // now waits for b.js
    EXPECT_EQ(page.eval("log.join()"), "blocking,after-blocking");
    // An async script runs while the parser waits (from the timer pump)
    net.answer("/async.js");
    page.script->processTimers();
    EXPECT_EQ(page.eval("log.join()"), "blocking,after-blocking,async");
    // The defer script answered first still waits for the parser
    net.answer("/d.js");
    EXPECT_FALSE(page.script->advanceParsing(later));
    EXPECT_EQ(page.eval("log.join()"), "blocking,after-blocking,async");
    net.answer("/b.js");
    EXPECT_TRUE(page.script->advanceParsing(later));
    EXPECT_TRUE(page.script->parsingDone());
    EXPECT_EQ(page.eval("log.join()"), "blocking,after-blocking,async,b,body,defer,DCL:interactive,load");
    EXPECT_TRUE(page.script->advanceParsing(later));   // done stays done
}

TEST(ScriptElements, AdvanceParsingYieldsAtTheDeadline) {
    Page page(R"HTML(<html><head><script>var log = ['1']</script><script>log.push('2')</script>
        <script>log.push('3')</script></head><body></body></html>)HTML");
    page.script->beginParsing(nullptr);
    // A deadline already past: one script per call
    auto past = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    EXPECT_FALSE(page.script->advanceParsing(past));
    EXPECT_EQ(page.eval("log.join()"), "1");
    EXPECT_FALSE(page.script->advanceParsing(past));
    EXPECT_EQ(page.eval("log.join()"), "1,2");
    int calls = 0;
    while (!page.script->advanceParsing(past) && calls < 10) calls++;
    EXPECT_EQ(page.eval("log.join()"), "1,2,3");
}

TEST(Events, ViewportScrollFiresAtTheDocumentAndBubblesToTheWindow) {
    Page page(kPage);
    page.eval("var seen = [];"
              "document.addEventListener('scroll', function (e) { seen.push('doc:' + (e.target === document) + ':' + e.bubbles) });"
              "window.addEventListener('scroll', function (e) { seen.push('win:' + e.isTrusted) });"
              "document.body.addEventListener('scroll', function () { seen.push('body') });");
    page.script->fireViewportScroll();
    EXPECT_EQ(page.eval("seen.join(' ')"), "doc:true:true win:true");
}

// scrollend follows the last scroll, once the viewport stood still for a frame
TEST(Events, ViewportScrollEndFollowsTheLastScroll) {
    Page page(kPage);
    page.eval("var seen = [];"
              "document.addEventListener('scrollend', function (e) { seen.push('doc:' + (e.target === document) + ':' + e.bubbles) });"
              "window.onscrollend = function (e) { seen.push('win:' + e.type) };"
              "document.addEventListener('scroll', function () { seen.push('scroll') });");
    EXPECT_EQ(page.eval("'onscrollend' in document"), "true");
    page.script->viewportScrollSettled();   // nothing scrolled yet
    EXPECT_EQ(page.eval("seen.join(' ')"), "");
    page.script->fireViewportScroll();
    page.script->fireViewportScroll();
    page.script->viewportScrollSettled();
    page.script->viewportScrollSettled();   // one scrollend per run of scrolls
    EXPECT_EQ(page.eval("seen.join(' ')"), "scroll scroll doc:true:true win:scrollend");
}

// The wheel: a cancelable WheelEvent in pixels that bubbles to the window.
// preventDefault() in a listener tells the browser not to scroll (smooth
// scrolling libraries scroll the page themselves); a passive listener cannot.
TEST(Events, WheelEventIsCancelableAndBubbles) {
    Page page(kPage);
    page.eval("var seen = [], cancel = false;"
              "window.addEventListener('wheel', function (e) {"
              "  seen.push([e.type, e instanceof WheelEvent, e instanceof MouseEvent, e.target.id, e.deltaX, e.deltaY, e.deltaZ,"
              "             e.deltaMode, e.clientX, e.clientY, e.cancelable, e.bubbles, e.isTrusted, e.wheelDeltaY].join());"
              "  if (cancel) e.preventDefault();"
              "}, { passive: false });");
    EXPECT_TRUE(page.script->wheel(page.byId("first"), 12, 34, 0, 40));
    EXPECT_EQ(page.eval("seen.join(' ')"), "wheel,true,true,first,0,40,0,0,12,34,true,true,true,-120");
    page.eval("cancel = true");
    EXPECT_FALSE(page.script->wheel(page.byId("first"), 12, 34, 0, -40));
    // A passive listener's preventDefault() does nothing
    Page passive(kPage);
    passive.eval("var n = 0; document.addEventListener('wheel', function (e) { n++; e.preventDefault(); }, { passive: true });"
                 "document.getElementById('first').onwheel = function () { n += 10; };");
    EXPECT_TRUE(passive.script->wheel(passive.byId("first"), 1, 1, 0, 40));
    EXPECT_EQ(passive.eval("n + '|' + WheelEvent.DOM_DELTA_PIXEL + WheelEvent.DOM_DELTA_LINE + WheelEvent.DOM_DELTA_PAGE"
                           " + '|' + ('onwheel' in document) + '|' + new WheelEvent('wheel', {deltaY: 3, deltaMode: 1}).deltaY"
                           " + new WheelEvent('wheel').deltaMode"),
              "11|012|true|30");
}

// The mouse is pointer 1: each mouse event has its pointer event ahead of
// it (Pointer Events 3 §11). Canceling pointerdown keeps the mousedown,
// mousemove and mouseup of that press away, not the click.
TEST(Events, PointerEventsGoAheadOfTheMouseEvents) {
    Page page(kPage);
    page.eval("var seen = [], cancelDown = false;"
              "['pointerover', 'pointerenter', 'pointermove', 'pointerdown', 'pointerup', 'pointerout', 'pointerleave',"
              " 'mouseover', 'mouseenter', 'mousemove', 'mousedown', 'mouseup', 'mouseout', 'mouseleave', 'click'].forEach(function (t) {"
              "  document.getElementById('first').addEventListener(t, function (e) {"
              "    seen.push(t + (t.indexOf('pointer') === 0 ? ':' + [e instanceof PointerEvent, e.pointerId, e.pointerType,"
              "              e.isPrimary, e.button, e.buttons, e.pressure, e.clientX, e.width].join() : ''));"
              "    if (t === 'pointerdown' && cancelDown) e.preventDefault();"
              "  });"
              "});");
    DOMElement* first = page.byId("first");
    page.script->mouseMove(first, 5, 6, false);
    EXPECT_EQ(page.eval("seen.join(' ')"),
              "pointerover:true,1,mouse,true,-1,0,0,5,1 mouseover pointerenter:true,1,mouse,true,-1,0,0,5,1 mouseenter "
              "pointermove:true,1,mouse,true,-1,0,0,5,1 mousemove");
    page.eval("seen = []");
    page.script->mouseDown(first, 5, 6);
    page.script->mouseUp(first, 5, 6);
    EXPECT_EQ(page.eval("seen.join(' ')"),
              "pointerdown:true,1,mouse,true,0,1,0.5,5,1 mousedown pointerup:true,1,mouse,true,0,0,0,5,1 mouseup click");
    // A canceled pointerdown: no compatibility mouse events until the release
    page.eval("seen = []; cancelDown = true");
    page.script->mouseDown(first, 5, 6);
    page.script->mouseMove(first, 7, 6, true);
    page.script->mouseUp(first, 7, 6);
    page.eval("cancelDown = false");
    page.script->mouseMove(first, 8, 6, false);
    EXPECT_EQ(page.eval("seen.map(function (s) { return s.split(':')[0] }).join(' ')"),
              "pointerdown pointermove pointerup click pointermove mousemove");
    page.eval("seen = []");
    page.script->mouseMove(page.byId("second"), 9, 9, false);
    EXPECT_EQ(page.eval("seen.map(function (s) { return s.split(':')[0] }).join(' ')"),
              "pointerout mouseout pointerleave mouseleave");
    EXPECT_EQ(page.eval("('onpointerdown' in document) + '|' + ('onpointermove' in document.body) + '|' + ('ontouchstart' in document)"),
              "true|true|false");
}

// Every member of a MouseEvent, PointerEvent or WheelEvent made by script
// has a value; x, y, pageX and pageY follow the client position
TEST(Events, MouseEventFamilyDefaults) {
    Page page(kPage);
    EXPECT_EQ(page.eval("var m = new MouseEvent('click');"
                        "[m.clientX, m.clientY, m.pageX, m.x, m.button, m.buttons, m.detail, m.ctrlKey, m.relatedTarget].join()"),
              "0,0,0,0,0,0,0,false,");
    EXPECT_EQ(page.eval("var q = new MouseEvent('click', {clientX: 7, clientY: 9, buttons: 1});"
                        "[q.clientX, q.x, q.y, q.pageX, q.pageY, q.buttons].join()"),
              "7,7,9,7,9,1");
    EXPECT_EQ(page.eval("var p = new PointerEvent('pointerdown', {pointerId: 4, pointerType: 'pen', clientX: 3});"
                        "[p.pointerId, p.pointerType, p.isPrimary, p.width, p.height, p.pressure, p.clientX, p.x,"
                        " p instanceof MouseEvent, typeof p.getCoalescedEvents].join()"),
              "4,pen,false,1,1,0,3,3,true,function");
}

// DOMMatrix, DOMMatrixReadOnly, DOMPoint and the legacy WebKitCSSMatrix
// (Geometry Interfaces 1): what slider and drag libraries read the computed
// transform with
TEST(Geometry, DOMMatrixAndDOMPoint) {
    Page page(kPage);
    auto js = [&](const char* code) { return page.eval(code); };
    EXPECT_EQ(js("new DOMMatrix().toString() + '|' + (WebKitCSSMatrix === DOMMatrix) + '|' + (new DOMMatrix() instanceof DOMMatrixReadOnly)"),
              "matrix(1, 0, 0, 1, 0, 0)|true|true");
    EXPECT_EQ(js("new WebKitCSSMatrix('matrix(1, 0, 0, 1, 30, 40)').m41 + ',' + new DOMMatrix('matrix(2, 0, 0, 3, 30, 40)').f"), "30,40");
    EXPECT_EQ(js("var m = new DOMMatrix('translate(10px, 20px) scale(2)'); [m.a, m.b, m.c, m.d, m.e, m.f, m.is2D, m.isIdentity].join()"),
              "2,0,0,2,10,20,true,false");
    EXPECT_EQ(js("new DOMMatrix('none').isIdentity + '|' + new DOMMatrix('').isIdentity"), "true|true");
    EXPECT_EQ(js("var p = new DOMMatrix().translate(10, 20).scale(2).transformPoint({x: 1, y: 1}); p.x + ',' + p.y + ',' + (p instanceof DOMPoint)"),
              "12,22,true");
    EXPECT_EQ(js("var m = new DOMMatrix().rotate(90); [Math.round(m.a), Math.round(m.b), Math.round(m.c), Math.round(m.d)].join()"),
              "0,1,-1,0");
    EXPECT_EQ(js("var m = new DOMMatrix([2, 0, 0, 4, 10, 20]).inverse(); [m.a, m.d, m.e, m.f].join()"), "0.5,0.25,-5,-5");
    EXPECT_EQ(js("var a = new DOMMatrix([1, 0, 0, 1, 5, 0]), b = a.multiply(new DOMMatrix([2, 0, 0, 2, 0, 0]));"
                 "a.e + '|' + [b.a, b.e].join() + '|' + a.multiplySelf(b).e"),
              "5|2,5|10");
    EXPECT_EQ(js("new DOMMatrix('translate3d(1px, 2px, 3px)').toString()"),
              "matrix3d(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 1, 2, 3, 1)");
    EXPECT_EQ(js("var r = []; [function () { new DOMMatrix('translate(10%)') }, function () { new DOMMatrix([1, 2, 3]) }]"
                 ".forEach(function (f) { try { f(); r.push('ok') } catch (e) { r.push(e.name) } }); r.join()"),
              "SyntaxError,TypeError");
    EXPECT_EQ(js("var m = new DOMMatrix(); m.e = 7; m.m42 = 9; m.m41 + ',' + m.f"), "7,9");
    EXPECT_EQ(js("var ro = new DOMMatrixReadOnly([1, 0, 0, 1, 3, 4]); typeof ro.translateSelf + '|' + ro.translate(1, 1).e"), "undefined|4");
    EXPECT_EQ(js("var m = new DOMMatrix([0, 0, 0, 0, 0, 0]).inverse(); isNaN(m.a) + '|' + m.is2D"), "true|false");
    EXPECT_EQ(js("var m = new DOMMatrix().scale(2, 2, 1, 10, 10); [m.a, m.e, m.f].join()"), "2,-10,-10");
    EXPECT_EQ(js("var m = DOMMatrix.fromMatrix({a: 2, m42: 5}); m.a + ',' + m.f + ',' + new DOMMatrix().flipX().a"), "2,5,-1");
    EXPECT_EQ(js("new DOMMatrix().setMatrixValue('scale(2) translateX(5px)').e"), "10");
    EXPECT_EQ(js("JSON.stringify(new DOMPoint(1, 2).toJSON()) + new DOMPoint(1, 2).matrixTransform(new DOMMatrix().scale(3, 4)).y"),
              "{\"x\":1,\"y\":2,\"z\":0,\"w\":1}8");
}

// Per-element reflected attributes live on their own interfaces: a custom
// element's async/open/value/disabled are plain expandos (no attribute)
TEST(DomBindings, ReflectedAttributesOnTheirInterfaces) {
    Page page(kPage);
    EXPECT_EQ(page.eval("['async' in HTMLElement.prototype, 'async' in HTMLScriptElement.prototype,"
                        " 'value' in HTMLElement.prototype, 'value' in HTMLInputElement.prototype,"
                        " 'open' in HTMLDetailsElement.prototype, 'href' in HTMLAnchorElement.prototype,"
                        " 'title' in HTMLElement.prototype, 'hidden' in HTMLElement.prototype].join()"),
              "false,true,false,true,true,true,true,true");
    EXPECT_EQ(page.eval("var c = document.createElement('my-el'); c.async = function () {}; c.open = 5;"
                        "c.value = 'v'; c.disabled = true;"
                        "[typeof c.async, c.open, c.value, c.hasAttribute('disabled'), c.hasAttribute('open')].join()"),
              "function,5,v,false,false");
    // A class prototype may define methods with those names
    EXPECT_EQ(page.eval("function P() {} P.prototype = Object.create(HTMLElement.prototype);"
                        "P.prototype.async = function () {}; typeof P.prototype.async"),
              "function");
    EXPECT_EQ(page.eval("var i = document.createElement('input'); i.disabled = true; i.value = 'q';"
                        "var s = document.createElement('script'); s.defer = true;"
                        "[i.hasAttribute('disabled'), i.value, s.hasAttribute('defer')].join()"),
              "true,q,true");
}

TEST(DomBindings, AnchorUrlParts) {
    Page page(R"(<!DOCTYPE html><body><a id="a" href="https://example.com:8080/foo/bar?x=1#h">x</a></body>)");
    EXPECT_EQ(page.eval("var a = document.getElementById('a');"
                        "[a.protocol, a.host, a.hostname, a.port, a.pathname, a.search, a.hash, a.origin].join(' ')"),
              "https: example.com:8080 example.com 8080 /foo/bar ?x=1 #h https://example.com:8080");
    EXPECT_EQ(page.eval("a.search = '?y=2'; a.pathname = 'p'; a.getAttribute('href')"),
              "https://example.com:8080/p?y=2#h");
    EXPECT_EQ(page.eval("document.createElement('a').pathname"), "");
}

TEST(DomBindings, AttributesNamedItem) {
    Page page(kPage);
    EXPECT_EQ(page.eval("var at = document.getElementById('root').attributes;"
                        "[at.getNamedItem('class').value, at.getNamedItem('nope'), at.getNamedItemNS(null, 'id').value,"
                        " at.getNamedItem('id').ownerElement === document.getElementById('root')].join()"),
              "box main,,root,true");
}

// document.all is the [[IsHTMLDDA]] HTMLAllCollection
TEST(DomBindings, DocumentAll) {
    Page page(kPage);
    EXPECT_EQ(page.eval("var d = document.all; var u;"
                        "[typeof d, !!d, d == undefined, d == null, d === undefined, d === document.all,"
                        " d.namedItem('first').id, d.item(0).tagName, d.length > 5, !u && u !== document.all].join()"),
              "undefined,false,true,true,false,true,first,HTML,true,true");
}

// style.x = v runs attributeChangedCallback("style") before it returns, so
// an element that reflects "style" into a property does not ping-pong
TEST(DomBindings, StyleAssignmentRunsReactionsSynchronously) {
    Page page(kPage);
    EXPECT_EQ(page.eval("var log = [];"
                        "class S extends HTMLElement { static get observedAttributes() { return ['style']; }"
                        "  attributeChangedCallback(n, o, v) { log.push(v); if (o !== v) this.style = v; } }"
                        "customElements.define('x-style', S);"
                        "var e = document.createElement('x-style'); document.body.appendChild(e);"
                        "e.style.opacity = '0.3'; var during = log.length; e.style.opacity = '';"
                        "[during > 0, log.length < 10].join()"),
              "true,true");
}

// Popover API: showPopover/hidePopover/togglePopover change the showing
// state behind :popover-open (YouTube's tooltip popover stays hidden until
// shown); beforetoggle fires at once, toggle after the script, coalesced
TEST(DomBindings, PopoverShowingState) {
    Page page(kPage);
    page.eval("var p = document.createElement('div'); p.setAttribute('popover', 'manual'); document.body.appendChild(p);"
              "var log = []; p.addEventListener('beforetoggle', function (e) { log.push('b:' + e.newState); });"
              "p.addEventListener('toggle', function (e) { log.push('t:' + e.oldState + '>' + e.newState); });");
    EXPECT_EQ(page.eval("p.matches(':popover-open')"), "false");
    EXPECT_EQ(page.eval("p.showPopover(); [p.matches(':popover-open'), log.join()].join(' ')"), "true b:open");
    EXPECT_EQ(page.eval("log.join()"), "b:open,t:closed>open") << "toggle runs after the script";
    EXPECT_EQ(page.eval("log = []; var r = [p.togglePopover(), p.togglePopover(true)]; r.join()"), "false,true");
    EXPECT_EQ(page.eval("log.join()"), "b:closed,b:open") << "closed then reopened: no net toggle";
    EXPECT_EQ(page.eval("var q = document.createElement('div'); document.body.appendChild(q);"
                        "try { q.showPopover(); 'no' } catch (e) { e.name }"), "NotSupportedError");
    page.eval("p.addEventListener('beforetoggle', function (e) { if (e.newState === 'open') e.preventDefault(); });"
              "p.hidePopover(); p.showPopover();");
    EXPECT_EQ(page.eval("p.matches(':popover-open')"), "false") << "a canceled beforetoggle keeps it closed";
}

// ============================================================================
// The document's incremental parser: scripts run with the tree built up to
// them, document.write inserts at the insertion point, readyState steps
// ============================================================================

namespace {

/// A page whose document is built by its own parser as scripts run
struct StreamPage {
    std::unique_ptr<DOMDocument> doc;
    std::unique_ptr<ScriptContext> script;
    HeldFetches net;

    explicit StreamPage(const std::string& html, bool begin = true) {
        auto parser = std::make_unique<HTMLDocumentParser>(html);
        parser->pump();   // as the browser does: up to the first script
        doc = parser->releaseDocument();
        script = std::make_unique<ScriptContext>();
        script->initialize(doc.get());
        script->setPageUrl("https://example.test/");
        script->setScriptFetcher(net.fetcher());
        if (begin) script->beginParsing(std::move(parser), nullptr);
    }
    /// advanceParsing until DOMContentLoaded (or a script still missing)
    bool advance() {
        auto later = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        for (int i = 0; i < 50; i++) {
            if (script->advanceParsing(later)) return true;
            script->processTimers();
        }
        return false;
    }
    std::string eval(const std::string& code) {
        ScriptResult r = script->evaluate(code, "test.js");
        EXPECT_TRUE(r.success) << r.error << "\n  in: " << code;
        return r.success ? r.value : "<error: " + r.error + ">";
    }
};

}  // namespace

// An <img> of the page's HTML: its first use by a script loads it for them,
// and window's load event waits for that
TEST(FetchBindings, ImagesOfThePagesHtmlAreLoadedForScripts) {
    const std::string gif = "data:image/gif;base64,R0lGODlhAQABAIAAAP8AAP///ywAAAAAAQABAAACAkQBADs=";
    StreamPage page("<html><body><img id=a src='/a.png'><img id=late src='" + gif + "'><canvas id=c></canvas><script>"
                    "var log = [], a = document.getElementById('a');"
                    "a.onload = function () { log.push('a ' + a.naturalWidth + 'x' + a.naturalHeight); };"
                    "log.push(a.complete); window.addEventListener('load', function () { log.push('window'); });"
                    "</script></body></html>");
    FakeNetwork net;
    net.install(*page.script);
    ASSERT_TRUE(page.advance());
    ASSERT_EQ(net.requests.size(), 1u);
    EXPECT_EQ(net.requests[0].url, "https://example.test/a.png");
    EXPECT_TRUE(net.requests[0].image);
    EXPECT_EQ(net.requests[0].mode, "no-cors");
    EXPECT_EQ(page.eval("log.join()"), "false") << "the load event waits";
    net.answer(0, 200, std::string("\x89PNG\r\n\x1a\n\0\0\0\x0dIHDR\0\0\0\x04\0\0\0\x03", 24), "image/png");
    page.script->processTimers();
    EXPECT_EQ(page.eval("log.join()"), "false,a 4x3,window");
    // After the load event the page's images are there at once
    EXPECT_EQ(page.eval("var x = document.getElementById('c').getContext('2d'), l = document.getElementById('late');"
                        "x.drawImage(l, 0, 0); [l.complete, l.naturalWidth, x.getImageData(0, 0, 1, 1).data.join()].join('|')"),
              "true|1|255,0,0,255");
}

// An image that is waited for takes its own answer, not that of a fetch() with
// the same number
TEST(FetchBindings, WaitingForAnImageLeavesFetchesAlone) {
    const std::string gif = "data:image/gif;base64,R0lGODlhAQABAIAAAP8AAP///ywAAAAAAQABAAACAkQBADs=";
    StreamPage page("<html><body><img id=late src='" + gif + "'></body></html>");
    FakeNetwork net;
    net.install(*page.script);
    ASSERT_TRUE(page.advance());
    page.eval("var got = ''; fetch('/d').then(function (r) { return r.text(); }).then(function (t) { got = t; });");
    ASSERT_EQ(net.requests.size(), 1u);
    net.answer(0, 200, "text", "text/plain");
    EXPECT_EQ(page.eval("document.getElementById('late').naturalWidth"), "1");
    for (int i = 0; i < 3; ++i) page.script->processTimers();
    EXPECT_EQ(page.eval("got"), "text");
}

// A picture that does not come soon is one still loading: the script that asks
// goes on, and the load event follows
TEST(FetchBindings, AnImageStillOnItsWayDoesNotHoldTheScript) {
    StreamPage page("<html><body><img id=slow src='/slow.png'></body></html>");
    FakeNetwork net;
    net.install(*page.script);
    ASSERT_TRUE(page.advance());
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(page.eval("var log = [], s = document.getElementById('slow');"
                        "s.addEventListener('load', function () { log.push(s.naturalWidth + 'x' + s.naturalHeight); });"
                        "[s.complete, s.naturalWidth].join()"), "false,0");
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(1500));
    ASSERT_EQ(net.requests.size(), 1u);
    net.answer(0, 200, std::string("\x89PNG\r\n\x1a\n\0\0\0\x0dIHDR\0\0\0\x04\0\0\0\x03", 24), "image/png");
    page.script->processTimers();
    EXPECT_EQ(page.eval("log.join() + ' ' + s.complete"), "4x3 true");
}

// What the page shows already is there for scripts, before its file came again
TEST(FetchBindings, APaintedImageIsThereAtOnce) {
    StreamPage page("<html><body><img id=shown src='/shown.png'></body></html>");
    FakeNetwork net;
    net.install(*page.script);
    page.script->setPaintedImageSize([](const std::string& url, int& width, int& height) {
        width = 40;
        height = 30;
        return url == "https://example.test/shown.png";
    });
    ASSERT_TRUE(page.advance());
    EXPECT_EQ(page.eval("var log = [], s = document.getElementById('shown');"
                        "s.onload = s.onerror = function (e) { log.push(e.type); };"
                        "[s.complete, s.naturalWidth, s.naturalHeight].join()"), "true,40,30");
    ASSERT_EQ(net.requests.size(), 1u);
    net.answer(0, 500, "", "text/plain");
    page.script->processTimers();
    EXPECT_EQ(page.eval("[s.complete, s.naturalWidth, log.length].join()"), "true,40,0");
}

TEST(IncrementalParser, ScriptsSeeOnlyTheNodesBeforeThem) {
    StreamPage page(R"HTML(<!DOCTYPE html><html><head>
        <script>var log = []; log.push('body:' + (document.body === null));</script></head>
        <body><div id="a"></div>
        <script>log.push('a:' + !!document.getElementById('a') + ',b:' + !!document.getElementById('b'));
                log.push('cur:' + document.currentScript.previousElementSibling.id);
                log.push('last:' + (document.body.lastElementChild === document.currentScript));</script>
        <div id="b"></div><script>log.push('b:' + !!document.getElementById('b'))</script></body></html>)HTML");
    ASSERT_TRUE(page.advance());
    EXPECT_EQ(page.eval("log.join(' ')"), "body:true a:true,b:false cur:a last:true b:true");
}

TEST(IncrementalParser, ReadyStateStepsAndDeferOrder) {
    StreamPage page(R"HTML(<html><head><script>var log = ['start:' + document.readyState];
        document.addEventListener('readystatechange', function () { log.push('rsc:' + document.readyState); });
        document.addEventListener('DOMContentLoaded', function () { log.push('DCL'); });
        window.addEventListener('load', function () { log.push('load:' + document.readyState); });</script>
        <script defer src="d.js"></script></head><body><p>x</p>
        <script>log.push('body:' + document.readyState)</script></body></html>)HTML");
    page.net.files["/d.js"] = "log.push('defer:' + document.readyState + ':' + document.querySelectorAll('p').length)";
    EXPECT_FALSE(page.advance());   // waits for d.js
    page.net.answer("/d.js");
    ASSERT_TRUE(page.advance());
    EXPECT_EQ(page.eval("log.join(' ')"),
              "start:loading body:loading rsc:interactive defer:interactive:1 DCL rsc:complete load:complete");
}

TEST(IncrementalParser, DocumentWriteParsesBeforeReturning) {
    StreamPage page(R"HTML(<html><body><div id="before"></div>
        <script>var log = [];
          document.write('<p id="w">wr', 'itten</p>');
          log.push('w:' + (document.getElementById('w') ? document.getElementById('w').textContent : 'none'));
          document.write('<b');
          document.write(' id="z">bold</b>');
          log.push('z:' + !!document.getElementById('z'));
          document.writeln('<i>line</i>');
          log.push('after:' + !!document.getElementById('after'));</script><span id="after"></span>
        </body></html>)HTML");
    ASSERT_TRUE(page.advance());
    EXPECT_EQ(page.eval("log.join(' ')"), "w:written z:true after:false");
    // The written nodes sit where the script was, before the rest of the page
    EXPECT_EQ(page.eval("Array.prototype.map.call(document.body.children, function (e) { return e.tagName + (e.id ? '#' + e.id : ''); }).join(',')"),
              "DIV#before,SCRIPT,P#w,B#z,I,SPAN#after");
}

TEST(IncrementalParser, WrittenScriptsRunInOrder) {
    StreamPage page(R"HTML(<html><body><script>var log = [];
          document.write('<script>log.push("nested:" + document.currentScript.id)</scr' + 'ipt>');
          log.push('outer');
          document.write('<script src="x.js"></scr' + 'ipt>');
          log.push('outer-after-external');</script>
        <script>log.push('next')</script></body></html>)HTML");
    page.net.files["/x.js"] = "log.push('x'); document.write('<em id=fromx></em>')";
    EXPECT_FALSE(page.advance());   // the written external script blocks the parser
    EXPECT_EQ(page.eval("log.join(' ')"), "nested: outer outer-after-external");
    page.net.answer("/x.js");
    ASSERT_TRUE(page.advance());
    EXPECT_EQ(page.eval("log.join(' ')"), "nested: outer outer-after-external x next");
    EXPECT_EQ(page.eval("document.getElementById('fromx').previousElementSibling.getAttribute('src')"), "x.js");
}

TEST(IncrementalParser, ScriptRemovingAnOpenElement) {
    // The parser goes on inserting into the element the script removed
    StreamPage page(R"HTML(<html><body><div id="p"><script>var p = document.getElementById('p'); p.remove();</script>
        <span id="s"></span></div><i id="after"></i></body></html>)HTML");
    ASSERT_TRUE(page.advance());
    EXPECT_EQ(page.eval("[document.getElementById('s') === null, !!p.querySelector('#s'), "
                        "document.getElementById('after').parentNode === document.body].join()"),
              "true,true,true");
}

TEST(IncrementalParser, WritesFromAsyncScriptsAreIgnoredAndAfterLoadReplaceTheDocument) {
    StreamPage page(R"HTML(<html><body><p id="old">old</p><script async src="a.js"></script>
        <script>var log = [];</script></body></html>)HTML");
    page.net.files["/a.js"] = "document.write('<p id=async>no</p>'); log.push('async ran')";
    ASSERT_TRUE(page.advance());
    page.net.answer("/a.js");
    page.script->processTimers();
    EXPECT_EQ(page.eval("log.join() + ':' + !!document.getElementById('async')"), "async ran:false");
    EXPECT_EQ(page.eval("document.readyState"), "complete");
    // After the load a write opens the document again: the page is replaced
    EXPECT_EQ(page.eval("document.write('<html><body><p id=n>new</p><script>window.inner = document.readyState</scr' + 'ipt>');"
                        "[!!document.getElementById('n'), !!document.getElementById('old'), document.readyState, window.inner].join()"),
              "true,false,loading,loading");
    EXPECT_EQ(page.eval("document.close(); document.readyState + ':' + document.body.children.length"), "complete:2");
}

TEST(IncrementalParser, WholeDocumentParseMatchesTheOneShotParser) {
    const std::string html = R"HTML(<!DOCTYPE html><html><head><title>t</title><style>p{}</style></head>
        <body><table><tr><td>a<script>1</script>b</td></tr></table><p>x<b>y<script>2</script>z</b></p>
        <select><option>1<script>3</script></select><template><script>4</script></template></body></html>)HTML";
    HTMLParser oneShot;
    auto expected = oneShot.parse(html);
    HTMLDocumentParser parser(html);
    int scripts = 0;
    while (parser.pump() == HTMLDocumentParser::Stop::Script) {
        if (parser.takePausedScript()) scripts++;
    }
    auto doc = parser.releaseDocument();
    EXPECT_EQ(scripts, 4);
    EXPECT_EQ(serializeChildNodes(doc.get()), serializeChildNodes(expected.get()));
}

TEST(IncrementalParser, ADeadlineAfterABlockingScriptDoesNotEndTheParse) {
    StreamPage page(R"HTML(<html><head><script>var log = []</script><script src="b.js"></script></head>
        <body><p id="late"></p><script>log.push('late:' + !!document.getElementById('late'))</script></body></html>)HTML");
    page.net.files["/b.js"] = "log.push('b')";
    auto past = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    for (int i = 0; i < 5 && page.net.pending.empty(); i++) EXPECT_FALSE(page.script->advanceParsing(past));
    page.net.answer("/b.js");
    // b.js runs and the deadline has passed: parsing is not over
    EXPECT_FALSE(page.script->advanceParsing(past));
    EXPECT_FALSE(page.script->parsingDone());
    int calls = 0;
    while (!page.script->advanceParsing(past) && calls < 20) calls++;
    EXPECT_EQ(page.eval("log.join()"), "b,late:true");
}

// ============================================================================
// ES modules (script_modules.cpp)
// ============================================================================

namespace {

/// A ScriptFetcher that answers at once from `files` (url suffix -> body)
struct ModuleFiles {
    std::map<std::string, std::string> files;
    std::vector<std::string> fetched;
    ScriptFetcher fetcher() {
        return [this](const std::string& url, ScriptFetchDone done) {
            fetched.push_back(url);
            ScriptFetchResult result;
            for (const auto& [suffix, body] : files) {
                if (url.size() >= suffix.size() && url.compare(url.size() - suffix.size(), suffix.size(), suffix) == 0) {
                    result.ok = true;
                    result.body = body;
                }
            }
            if (!result.ok) result.error = "HTTP 404";
            done(std::move(result));
        };
    }
};

}  // namespace

TEST(Modules, ImportsExportsAndLiveBindings) {
    Page page("<html><body></body></html>");
    page.script->setPageUrl("https://example.test/app/index.html");
    ModuleFiles net;
    net.files["/app/lib.js"] = R"JS(
        export let count = 0;
        export function inc() { count++; }
        export default class Greeter { hi() { return "hi"; } }
        const hidden = 1;
        export { hidden as shown };
    )JS";
    net.files["/app/re.js"] = R"JS(
        export { inc as plusOne, default as G } from "./lib.js";
        export * from "./star.js";
        export * as star from "./star.js";
    )JS";
    net.files["/app/star.js"] = "export const s = 's'; export default 'no';";
    page.script->setScriptFetcher(net.fetcher());
    ScriptResult r = page.script->evaluateModuleScript(R"JS(
        import Greeter, { count, inc, shown } from "./lib.js";
        import * as lib from "./lib.js";
        import { plusOne, G, s, star } from "./re.js";
        import * as re from "./re.js";
        const before = count;
        inc();
        plusOne();
        window.result = [new Greeter().hi(), shown, count - before, lib.count === count, G === Greeter,
                         s, star.default, "default" in re, typeof import.meta.url, this === undefined].join();
    )JS", "");
    ASSERT_TRUE(r.success) << r.error;
    EXPECT_EQ(page.eval("result"), "hi,1,2,true,true,s,no,false,string,true");
    // Each module is fetched once, its dependencies as soon as it is compiled
    EXPECT_EQ(net.fetched.size(), 3u);
}

// Modules and what they import are asked for with CORS, classic scripts not;
// a module's imports go with credentials when it did
TEST(Modules, HaveAFetcherOfTheirOwn) {
    Page page("<html><head></head><body></body></html>");
    page.script->setPageUrl("https://example.test/");
    ModuleFiles classic, ordinary, credentialed;
    classic.files["/classic.js"] = "import('./lazy.js');";
    ordinary.files["/a.js"] = "import './b.js';";
    ordinary.files["/b.js"] = ordinary.files["/lazy.js"] = "";
    credentialed.files["/c.js"] = "import './d.js'; import('./e.js');";
    credentialed.files["/d.js"] = credentialed.files["/e.js"] = "";
    page.script->setScriptFetcher(classic.fetcher());
    page.script->setModuleFetchers(ordinary.fetcher(), credentialed.fetcher());
    page.eval(R"JS(
        function add(src, type, crossorigin) {
            var s = document.createElement('script');
            s.type = type; s.src = src;
            if (crossorigin) s.setAttribute('crossorigin', crossorigin);
            document.head.appendChild(s);
        }
        add('classic.js', ''); add('a.js', 'module'); add('c.js', 'module', 'use-credentials');
        0)JS");
    for (int i = 0; i < 5; i++) page.script->processTimers();
    const std::string at = "https://example.test/";
    auto sorted = [](std::vector<std::string> urls) { std::sort(urls.begin(), urls.end()); return urls; };
    EXPECT_EQ(sorted(classic.fetched), (std::vector<std::string>{at + "classic.js"}));
    EXPECT_EQ(sorted(ordinary.fetched), (std::vector<std::string>{at + "a.js", at + "b.js", at + "lazy.js"}));
    EXPECT_EQ(sorted(credentialed.fetched), (std::vector<std::string>{at + "c.js", at + "d.js", at + "e.js"}));
}

TEST(Modules, CyclesSeeHoistedFunctions) {
    Page page("<html><body></body></html>");
    page.script->setPageUrl("https://example.test/");
    ModuleFiles net;
    net.files["/a.js"] = "import { b } from './b.js'; export function a() { return 'a'; } export const ab = b();";
    net.files["/b.js"] = "import { a } from './a.js'; export function b() { return 'b' + a(); }";
    page.script->setScriptFetcher(net.fetcher());
    ScriptResult r = page.script->evaluateModuleScript("import { ab } from '/a.js'; window.ab = ab;", "");
    ASSERT_TRUE(r.success) << r.error;
    EXPECT_EQ(page.eval("ab"), "ba");
}

TEST(Modules, DynamicImportAndErrors) {
    Page page("<html><body></body></html>");
    page.script->setPageUrl("https://example.test/");
    ModuleFiles net;
    net.files["/lazy.js"] = "export const v = 7; export default () => 'dflt';";
    net.files["/throws.js"] = "throw new Error('boom');";
    page.script->setScriptFetcher(net.fetcher());
    page.eval(R"JS(
        window.log = [];
        import('./lazy.js').then(m => log.push('lazy:' + m.v + m.default()));
        import('./missing.js').catch(e => log.push('missing:' + e.name));
        import('./throws.js').catch(e => log.push('throws:' + e.message));
        import('bare-name').catch(e => log.push('bare:' + e.name));
    )JS");
    page.script->processTimers();
    EXPECT_EQ(page.eval("log.sort().join()"), "bare:TypeError,lazy:7dflt,missing:TypeError,throws:boom");
    // A module that threw throws the same error when imported again
    EXPECT_FALSE(page.script->evaluateModuleScript("import './throws.js';", "").success);
}

// Top-level await (Cloudflare's entry module destructures an awaited
// Promise.all): the module body is async, and import() waits for it
TEST(Modules, TopLevelAwait) {
    Page page("<html><body></body></html>");
    page.script->setPageUrl("https://example.test/");
    ModuleFiles net;
    net.files["/tla.js"] = "export let v = 'before'; const [a, b] = await Promise.all([1, Promise.resolve(2)]);"
                           " v = a + b; export const after = await 'done';";
    net.files["/bad.js"] = "await null; throw new Error('late');";
    page.script->setScriptFetcher(net.fetcher());
    ASSERT_TRUE(page.script->evaluateModuleScript(
        "const m = await import('./tla.js'); window.log = [m.v, m.after];"
        "try { await import('./bad.js'); } catch (e) { log.push('bad:' + e.message); }", "").success);
    for (int i = 0; i < 5; i++) page.script->processTimers();
    EXPECT_EQ(page.eval("log.join()"), "3,done,bad:late");
}

TEST(Modules, ImportedBindingsAreReadOnlyAndShadowable) {
    Page page("<html><body></body></html>");
    page.script->setPageUrl("https://example.test/");
    ModuleFiles net;
    net.files["/m.js"] = "export let x = 1;";
    page.script->setScriptFetcher(net.fetcher());
    EXPECT_FALSE(page.script->evaluateModuleScript("import { x } from './m.js'; x = 2;", "").success);
    ScriptResult r = page.script->evaluateModuleScript(
        "import { x } from './m.js'; function f(x) { return x; } window.shadow = [f(5), x].join();", "");
    ASSERT_TRUE(r.success) << r.error;
    EXPECT_EQ(page.eval("shadow"), "5,1");
}

TEST(Modules, DynamicImportDoesNotBlockAndFetchesInParallel) {
    Page page("<html><body></body></html>");
    page.script->setPageUrl("https://example.test/");
    HeldFetches net;
    net.files["/a.js"] = "export const v = 'a';";
    net.files["/b.js"] = "export const v = 'b';";
    page.script->setScriptFetcher(net.fetcher());
    page.eval(R"JS(
        window.log = [];
        import('./a.js').then(m => log.push(m.v));
        import('./b.js').then(m => log.push(m.v));
        log.push('sync');
    )JS");
    // Both fetches are under way; neither import waited for its network
    EXPECT_EQ(page.eval("log.join()"), "sync");
    ASSERT_EQ(net.pending.size(), 2u);
    net.answer("/b.js");
    page.script->processTimers();
    EXPECT_EQ(page.eval("log.join()"), "sync,b");
    net.answer("/a.js");
    page.script->processTimers();
    EXPECT_EQ(page.eval("log.join()"), "sync,b,a");
    // Already loaded: a second import() settles from the cache
    page.eval("import('./a.js').then(m => log.push('again:' + m.v))");
    page.script->processTimers();
    EXPECT_EQ(page.eval("log.join()"), "sync,b,a,again:a");
}

// A sheet that many components adopt is kept once, not once per shadow root
TEST(ConstructableStyleSheets, ShadowRootsShareTheTextOfASheet) {
    Page page("<html><body><div id=a></div><div id=b></div></body></html>");
    page.eval("var s = new CSSStyleSheet(), own = new CSSStyleSheet();"
              "s.replaceSync('p { margin: 0 }'); own.replaceSync('i { margin: 0 }');"
              "var a = document.getElementById('a').attachShadow({ mode: 'open' });"
              "var b = document.getElementById('b').attachShadow({ mode: 'open' });"
              "a.adoptedStyleSheets = [s]; b.adoptedStyleSheets = [own, s];");
    const DOMShadowRoot* a = page.byId("a")->shadowRoot();
    const DOMShadowRoot* b = page.byId("b")->shadowRoot();
    ASSERT_TRUE(a && b);
    ASSERT_EQ(a->adoptedStyles().size(), 1u);
    ASSERT_EQ(b->adoptedStyles().size(), 2u);
    EXPECT_EQ(a->adoptedStyles()[0], b->adoptedStyles()[1]);   // the same string, not an equal one
    EXPECT_EQ(*b->adoptedStyles()[0], "i { margin: 0 }");

    // An edit gives every root the new text and lets the old one go
    const std::weak_ptr<const std::string> old = a->adoptedStyles()[0];
    page.eval("s.replaceSync('p { margin: 1px }')");
    EXPECT_EQ(*a->adoptedStyles()[0], "p { margin: 1px }");
    EXPECT_EQ(a->adoptedStyles()[0], b->adoptedStyles()[1]);
    EXPECT_TRUE(old.expired());
    // A text that was let go can come back
    page.eval("s.replaceSync('p { margin: 0 }')");
    EXPECT_EQ(*b->adoptedStyles()[1], "p { margin: 0 }");
    EXPECT_EQ(a->adoptedStyles()[0], b->adoptedStyles()[1]);
}

TEST(ConstructableStyleSheets, ReplaceInsertAndAdopt) {
    Page page("<html><head></head><body><div id=host></div></body></html>");
    EXPECT_EQ(page.eval(R"JS(
        var s = new CSSStyleSheet();
        s.replaceSync("a { color: red } /* note */ @media (min-width: 1px) { b { color: blue } } @import 'x.css';");
        var out = [s.cssRules.length, s.cssRules[0].selectorText, s.cssRules[1].type];
        s.insertRule("i { color: green }", 1);
        out.push(s.cssRules[1].cssText);
        s.deleteRule(0);
        out.push(s.cssRules.length);
        document.adoptedStyleSheets = [s];
        var mirror = document.head.lastChild;
        out.push(mirror.tagName, mirror.textContent.indexOf('i { color: green }') >= 0);
        s.replaceSync("p { margin: 0 }");
        out.push(mirror.textContent, document.adoptedStyleSheets.length);
        var root = document.getElementById('host').attachShadow({ mode: 'open' });
        root.adoptedStyleSheets = [s];
        out.push(root.childNodes.length + ',' + root.adoptedStyleSheets.length);   // its nodes stay the page's
        document.adoptedStyleSheets = [];
        out.push(document.querySelectorAll('style[data-zepra-adopted]').length);
        out.push('replace' in CSSStyleSheet.prototype, s instanceof CSSStyleSheet);
        out.join('|'))JS"),
              "2|a|4|i { color: green; }|2|STYLE|true|p { margin: 0 }|1|0,1|0|true|true");
    // The style engine reads the text the root keeps, which follows the sheet
    const DOMShadowRoot* root = page.byId("host")->shadowRoot();
    ASSERT_NE(root, nullptr);
    ASSERT_EQ(root->adoptedStyles().size(), 1u);
    EXPECT_EQ(*root->adoptedStyles()[0], "p { margin: 0 }");
    page.eval("root.innerHTML = '<p>x</p>'; s.insertRule('b { color: red }', 1)");
    ASSERT_EQ(root->adoptedStyles().size(), 1u);
    EXPECT_NE(root->adoptedStyles()[0]->find("b { color: red }"), std::string::npos);
    page.eval("root.adoptedStyleSheets = []");
    EXPECT_TRUE(root->adoptedStyles().empty());
    EXPECT_EQ(page.eval(R"JS(
        var errs = [];
        try { new CSSStyleSheet().deleteRule(0); } catch (e) { errs.push(e.name); }
        try { document.adoptedStyleSheets = [{}]; } catch (e) { errs.push(e.name); }
        try { CSSStyleSheet(); } catch (e) { errs.push(e.name); }
        errs.join())JS"), "IndexSizeError,TypeError,TypeError");
}

TEST(Modules, InnerVarShadowsModuleVar) {
    // rspack's runtime: a module-level `f` (a Symbol) and a function whose own
    // `var f` must shadow it
    Page page("<html><body></body></html>");
    page.script->setPageUrl("https://example.test/");
    ScriptResult r = page.script->evaluateModuleScript(R"JS(
        var s, f, m;
        f = Symbol("outer");
        m = s => { var a, f = s.rt, b = 0; for (f && f(1); b < 1; b++); return typeof f; };
        function g() { var f = 5; return typeof f; }
        const h = () => { let f = "x"; return typeof f; };
        window.shadow = [m({}), g(), h(), typeof f].join();
    )JS", "");
    ASSERT_TRUE(r.success) << r.error;
    EXPECT_EQ(page.eval("shadow"), "undefined,number,string,symbol");
}

TEST(Modules, ImportMapsResolveBareSpecifiers) {
    Page page("<html><head></head><body></body></html>");
    page.script->setPageUrl("https://example.test/app/");
    ModuleFiles net;
    net.files["/vendor/react.js"] = "export default 'react';";
    net.files["/vendor/react-dom/client.js"] = "export const createRoot = () => 'root';";
    net.files["/legacy/react.js"] = "export default 'legacy react';";
    net.files["/legacy/widget.js"] = "import r from 'react'; export const w = r;";
    page.script->setScriptFetcher(net.fetcher());
    // As the parser would meet it: a script element in the document
    page.eval(R"JS(
        var map = document.createElement('script');
        map.type = 'importmap';
        map.textContent = JSON.stringify({
            imports: { "react": "/vendor/react.js", "react-dom/": "/vendor/react-dom/", "./old.js": "/legacy/widget.js" },
            scopes: { "/legacy/": { "react": "/legacy/react.js" } }
        });
        document.head.appendChild(map);
    )JS");
    ScriptResult r = page.script->evaluateModuleScript(R"JS(
        import react from "react";
        import { createRoot } from "react-dom/client.js";
        import { w } from "./old.js";
        window.mapped = [react, createRoot(), w].join("|");
    )JS", "");
    ASSERT_TRUE(r.success) << r.error;
    EXPECT_EQ(page.eval("mapped"), "react|root|legacy react");
    // Unmapped bare names still fail, with a TypeError
    ScriptResult bad = page.script->evaluateModuleScript("import x from 'vue';", "");
    EXPECT_FALSE(bad.success);
    EXPECT_NE(bad.error.find("TypeError"), std::string::npos) << bad.error;
}

TEST(PlatformShims, IteratorHelpersAndMissingBuiltins) {
    Page page("<html><body><p class=a>1</p><p class=b>2</p><p class=a>3</p></body></html>");
    EXPECT_EQ(page.eval(R"JS(
        var out = [];
        out.push([1, 2, 3, 4].values().map(x => x * 2).filter(x => x > 2).take(2).toArray().join());
        out.push(document.querySelectorAll('p').values().find(p => p.className === 'b').textContent);
        out.push(new Map([[1, 'a'], [2, 'b']]).keys().reduce((s, k) => s + k, 0));
        out.push([[1, 2], [3]].values().flatMap(x => x).drop(1).toArray().join());
        out.push(typeof Iterator, Iterator.from({ next() { return { done: true }; } }).toArray().length);
        var o = {}; out.push(Object.isExtensible(o)); Object.preventExtensions(o); o.x = 1;
        out.push(Object.isExtensible(o), 'x' in o, Object.isExtensible(1));
        out.push([1, 2].toLocaleString(), ({}).toLocaleString());
        var g = {}; g.__defineGetter__('v', function () { return 7; }); out.push(g.v, typeof g.__lookupGetter__('v'));
        out.push(typeof Symbol.dispose, 'a\uD800b'.toWellFormed() === 'a�b');
        out.join('|'))JS"),
              "4,6|2|3|2,3|function|0|true|false|false|false|1,2|[object Object]|7|function|symbol|true");
}

TEST(Selectors, AttributeSubstringOnScripts) {
    Page page("<html><head><script src=\"https://cdn.cookielaw.org/scripttemplates/otSDKStub.js\" data-domain-script=\"x\"></script></head><body><a href=\"/a/b.pdf\" id=l>x</a></body></html>");
    EXPECT_EQ(page.eval(R"JS(
        [!!document.querySelector("script[src*='otSDKStub']"),
         !!document.querySelector('script[src*="otSDKStub.js"]'),
         !!document.querySelector("script[src*=otSDKStub]"),
         !!document.querySelector("a[href$='.pdf']"),
         !!document.querySelector("a[href^='/a/']"),
         !!document.querySelector("[data-domain-script]")].join())JS"),
              "true,true,true,true,true,true");
}

TEST(Selectors, AttributeOperators) {
    Page page("<html><body><p id=a lang=en-US class=\"x  card-big y\" data-v=Hello title=\"a]b\">1</p></body></html>");
    EXPECT_EQ(page.eval(R"JS(
        var q = s => document.querySelector(s) ? 1 : 0;
        [q('[class~=card-big]'), q('[class~=card]'), q('[lang|=en]'), q('[lang|=e]'), q('[data-v=hello i]'),
         q('[data-v=hello]'), q('[data-v^=""]'), q('[ data-v $= "llo" ]'), q('[title="a]b"]'), q('p[id=a][lang]')].join(''))JS"),
              "1010100111");
}

TEST(DomLists, NodeListGlobalsAndNamedItem) {
    Page page("<html><body><form id=f><input name=email id=e1><input name=pw></form><p>a</p></body></html>");
    EXPECT_EQ(page.eval(R"JS(
        var ps = document.querySelectorAll('p'), form = document.getElementById('f');
        [ps instanceof NodeList, typeof NodeList.prototype.forEach, document.getElementsByTagName('p') instanceof HTMLCollection,
         form.querySelectorAll('input').namedItem('pw').name, form.querySelectorAll('input').namedItem('e1').name,
         form.querySelectorAll('input').namedItem('nope'), [] instanceof NodeList].join())JS"),
              "true,function,true,pw,email,,false");
}

TEST(GenericArrayMethods, ProxiesArrayLikesAndReflect) {
    Page page("<html><body><p>1</p><p>2</p></body></html>");
    EXPECT_EQ(page.eval(R"JS(
        var out = [];
        var p = new Proxy([1, 2], { get(t, k, r) { return Reflect.get(t, k, r); } });
        out.push(Array.isArray(p), [...p].join(), p.map(x => x * 2).join(), p.indexOf(2));
        var texts = []; [].forEach.call(document.querySelectorAll('p'), el => texts.push(el.textContent));
        out.push(texts.join(), (function () { return Array.prototype.slice.call(arguments, 1).join(); })(1, 2, 3));
        out.push(Array.prototype.map.call({ length: 2, 0: 'a', 1: 'b' }, x => x.toUpperCase()).join(''));
        var s = Symbol('k'), o = { [s]: 5 }; out.push(Reflect.get(o, s), Reflect.has(o, s));
        out.join('|'))JS"),
              "true|1,2|2,4|1|1,2|2,3|AB|5|true");
}

TEST(DomObjects, ToStringTags) {
    Page page("<html><body><div id=d></div><svg id=s></svg></body></html>");
    EXPECT_EQ(page.eval(R"JS(
        var t = x => Object.prototype.toString.call(x);
        [t(document.getElementById('d')), t(document), t(document.body.firstChild), t(window), t(document.querySelectorAll('div')),
         t(document.getElementById('s')), t(new Event('x')), t(localStorage)].join('|'))JS"),
              "[object HTMLDivElement]|[object HTMLDocument]|[object HTMLDivElement]|[object Window]|[object NodeList]|[object SVGSVGElement]|[object Event]|[object Storage]");
}

// Concert ads (The Verge), BBC and Microsoft read the tag of interface
// prototypes: the Node.prototype getter threw "Illegal invocation"
TEST(DomObjects, ToStringTagOnPrototypes) {
    Page page("<html><body></body></html>");
    EXPECT_EQ(page.eval(R"JS(
        var t = x => Object.prototype.toString.call(x);
        [t(HTMLElement.prototype), t(Node.prototype), t(Object.create(Element.prototype))].join('|'))JS"),
              "[object HTMLElement]|[object Node]|[object Element]");
}

// Twitch's polyfills patch Path2D.prototype.roundRect and
// CanvasRenderingContext2D.prototype: both need real prototypes
TEST(Canvas, InterfacePrototypes) {
    Page page("<html><body><canvas id=c></canvas></body></html>");
    EXPECT_EQ(page.eval(R"JS(
        var ctx = document.getElementById('c').getContext('2d');
        Path2D.prototype.extra = function () { return 7; };
        CanvasRenderingContext2D.prototype.extra2 = function () { return 8; };
        [typeof Path2D.prototype.roundRect, new Path2D() instanceof Path2D, new Path2D().extra(),
         ctx instanceof CanvasRenderingContext2D, ctx.extra2(), typeof ctx.fillRect].join())JS"),
              "function,true,7,true,8,function");
}

// BBC's consent stub arrives as markup: a "<" inside script text (r<t) is
// not a tag, so the script must keep its whole text
TEST(ScriptElements, LessThanInsideScriptMarkup) {
    Page page("<html><body><div id=d></div></body></html>");
    EXPECT_EQ(page.eval(R"JS(
        var d = document.getElementById('d');
        d.innerHTML = '<script>for(var r=0;r<t;r++){}<\/script><p>x</p>';
        var t1 = d.querySelector('script').textContent;
        var tpl = document.createElement('template'); tpl.innerHTML = '<script>if(a<b&&c</d)x()<\/script>';
        var r = document.createRange().createContextualFragment('<script>1<t2<\/script>');
        var s = document.createElement('script'); s.innerHTML = 'for(;r<t;){}<b>';
        var st = document.createElement('style'); st.innerHTML = 'a>b<c{}';
        [t1, tpl.content.firstChild.textContent, r.firstChild.textContent, d.children.length,
         s.textContent, s.children.length, st.textContent].join('|'))JS"),
              "for(var r=0;r<t;r++){}|if(a<b&&c</d)x()|1<t2|2|for(;r<t;){}<b>|0|a>b<c{}");
}




// APIs the site survey found missing: on<event> handler properties (React's
// 'oninput' in document test, DuckDuckGo), Attr node methods, Audio and
// MediaError, DOMParser/XMLSerializer, ElementInternals, javaEnabled
TEST(PlatformShims, SurveyedDomApis) {
    Page page("<html><body><div id=d a=1></div></body></html>");
    EXPECT_EQ(page.eval(R"JS(
        var d = document.getElementById('d'), r = [];
        var probe = document.createElement('div'); probe.setAttribute('oninput', 'return;');
        r.push('oninput' in document, typeof probe.oninput, 'ontouchstart' in document, 'onpointerdown' in d, d.onclick);
        var hits = 0; d.onclick = function () { hits++; }; d.click(); d.onclick = null; d.click();
        r.push(hits);
        var attr = d.getAttributeNode('a'); r.push(attr.name + '=' + attr.value, d.removeAttributeNode(attr) === attr, d.hasAttribute('a'));
        var au = new Audio('x.mp3'); r.push(au instanceof HTMLAudioElement, au.getAttribute('src'), MediaError.MEDIA_ERR_DECODE);
        var doc = new DOMParser().parseFromString('<p id=q>hi <b>x</b></p>', 'text/html');
        r.push(doc.getElementById('q').textContent, new XMLSerializer().serializeToString(doc.getElementById('q')));
        var full = new DOMParser().parseFromString('<!doctype html><html><head><title>T</title></head><body><i>b</i></body></html>', 'text/html');
        r.push(full.title, full.body.innerHTML);
        class FormThing extends HTMLElement { static formAssociated = true; constructor() { super(); this.i = this.attachInternals(); } }
        customElements.define('form-thing', FormThing);
        var ft = new FormThing(); ft.i.setCustomValidity('bad');
        r.push(ft.i.validity.valid, ft.i.validity.customError, ft.i.validationMessage);
        ft.i.setCustomValidity(''); r.push(ft.i.validity.valid, navigator.javaEnabled());
        r.join('|'))JS"),
              "true|function|false|true||1|a=1|true|false|true|x.mp3|3|hi x|<p id=\"q\">hi <b>x</b></p>|T|<i>b</i>|false|true|bad|true|false");
}

// Streams, DataView BigInt accessors, blob: URLs and FinalizationRegistry
TEST(PlatformShims, SurveyedScriptApis) {
    Page page("<html><body></body></html>");
    page.eval(R"JS(
        var out = [];
        var dv = new DataView(new ArrayBuffer(8));
        dv.setBigUint64(0, 0x0102030405060708n); out.push(dv.getUint8(0), dv.getUint8(7), dv.getBigUint64(0) === 0x0102030405060708n);
        dv.setBigInt64(0, -2n, true); out.push(dv.getBigInt64(0, true) === -2n, dv.getUint8(0));
        var reg = new FinalizationRegistry(function () {}); out.push(typeof reg.register, typeof new WeakRef({}).deref);
        var url = URL.createObjectURL(new Blob(['x'])); out.push(url.slice(0, 5));
        var chunks = [];
        var rs = new ReadableStream({ start: function (c) { c.enqueue('hé'); c.enqueue('llo'); c.close(); } });
        rs.pipeThrough(new TextEncoderStream()).pipeThrough(new TextDecoderStream()).pipeTo(new WritableStream({
          write: function (c) { chunks.push(c); },
          close: function () { out.push(chunks.join('')); }
        }));
        var ts = new TransformStream({ transform: function (c, ctl) { ctl.enqueue(c * 2); } });
        var w = ts.writable.getWriter(); w.write(21); w.close();
        ts.readable.getReader().read().then(function (r) { out.push(r.value); });
    )JS");
    for (int i = 0; i < 20; i++) page.script->processTimers();
    // The two pipelines finish in either order
    EXPECT_EQ(page.eval("out.slice(0, 8).join('|') + '|' + out.slice(8).sort().join('|')"),
              "1|8|true|true|254|function|function|blob:|42|h\u00e9llo");
}


// Media elements (NXMedia answers canPlayType), constraint validation,
// FileList (Spotify, Reddit, Stripe)
TEST(PlatformShims, MediaValidationAndFiles) {
    Page page("<html><body><form id=f><input id=i required><input id=e type=email value=x>"
              "<input id=n type=number min=2 value=1><input id=h type=hidden required><input id=file type=file></form></body></html>");
    EXPECT_EQ(page.eval(R"JS(
        var v = document.createElement('video'), r = [];
        r.push(v.canPlayType('audio/wav'), v.paused, isNaN(v.duration), v.buffered.length, typeof v.load(), v.play() instanceof Promise);
        v.currentTime = 3; v.muted = true; r.push(v.currentTime, v.muted, HTMLMediaElement.HAVE_ENOUGH_DATA);
        var i = document.getElementById('i'), invalids = 0;
        i.addEventListener('invalid', function () { invalids++; });
        r.push(i.validity.valueMissing, i.validity.valid, i.validationMessage, i.checkValidity(), invalids);
        i.value = 'ok'; r.push(i.validity.valid);
        i.setCustomValidity('nope'); r.push(i.validity.customError, i.validationMessage, i.checkValidity());
        i.setCustomValidity(''); r.push(i.checkValidity());
        r.push(document.getElementById('e').validity.typeMismatch, document.getElementById('n').validity.rangeUnderflow,
               document.getElementById('h').willValidate, document.getElementById('f').checkValidity());
        var files = document.getElementById('file').files;
        r.push(files instanceof FileList, files.length, i.files);
        r.join('|'))JS"),
              "probably|true|true|0|undefined|true|3|true|4|true|false|Please fill out this field.|false|1|true|true|nope|false|true|true|true|false|false|true|0|");
}


// Headers' methods are on its prototype: Reddit wraps
// Headers.prototype.set in a Proxy
TEST(Fetch, HeadersPrototypeMethods) {
    Page page("<html><body></body></html>");
    EXPECT_EQ(page.eval(R"JS(
        var calls = 0;
        Headers.prototype.set = new Proxy(Headers.prototype.set, { apply: function (t, self, args) { calls++; return Reflect.apply(t, self, args); } });
        var h = new Headers({ 'Content-Type': 'text/html', Get: 'x' });
        h.set('X-A', ' 1 '); h.append('x-a', '2'); h.delete('nope');
        [h.get('content-type'), h.get('GET'), h.get('x-a'), h.has('X-A'), h.get('missing'), calls,
         [...h].map(e => e.join('=')).join(';'), [...h.keys()].join(), typeof h.forEach, h instanceof Headers,
         Object.prototype.toString.call(h), new Response('x', { headers: { A: 'b' } }).headers.get('a')].join('|'))JS"),
              "text/html|x|1, 2|true||1|content-type=text/html;get=x;x-a=1, 2|content-type,get,x-a|function|true|[object Headers]|b");
}



// element.attributes is live and the same object (React empties <html>
// with `for (var a = el.attributes; a.length;) el.removeAttributeNode(a[0])`;
// on a snapshot that never ended: nextjs.org froze)
TEST(DomBindings, AttributesIsLiveNamedNodeMap) {
    Page page("<html style='color: red' lang=en><body><div id=d a=1 b=2></div></body></html>");
    EXPECT_EQ(page.eval(R"JS(
        var d = document.getElementById('d'), attrs = d.attributes, r = [];
        r.push(attrs === d.attributes, attrs.length, attrs[0] === attrs[0], attrs.getNamedItem('a') === attrs[1], attrs.a && attrs.a.value);
        d.setAttribute('c', '3'); r.push(attrs.length, attrs.getNamedItem('c').value, [...attrs].map(x => x.name).join(''));
        var h = document.documentElement, n = 0;
        for (var a = h.attributes; a.length && n < 10; n++) h.removeAttributeNode(a[0]);
        r.push(n, h.attributes.length, 0 in attrs, Object.keys(attrs).length, attrs.item(99));
        r.join('|'))JS"),
              "true|3|true|true|1|4|3|idabc|2|0|true|4|");
}

// Attributes keep the order of the source and of setAttribute(): a changed
// value stays in place, a removed and re-added one goes last
TEST(DomBindings, AttributesKeepSourceOrder) {
    Page page("<body><p title=t id=p class='b a' data-z=1 data-a=2>x</p></body>");
    EXPECT_EQ(page.eval("var p = document.getElementById('p'); p.outerHTML"),
              "<p title=\"t\" id=\"p\" class=\"b a\" data-z=\"1\" data-a=\"2\">x</p>");
    EXPECT_EQ(page.eval("p.cloneNode(true).outerHTML === p.outerHTML"), "true");
    EXPECT_EQ(page.eval("p.getAttributeNames().join()"), "title,id,class,data-z,data-a");
    EXPECT_EQ(page.eval("[...p.attributes].map(a => a.name).join()"), "title,id,class,data-z,data-a");
    EXPECT_EQ(page.eval("Object.keys(p.dataset).join()"), "z,a");
    EXPECT_EQ(page.eval("p.setAttribute('id', 'q'); p.removeAttribute('title'); p.setAttribute('title', 'u');"
                        "p.getAttributeNames().join()"),
              "id,class,data-z,data-a,title");
}

// Long lists keep an index by name; it follows removals and copies
TEST(DomBindings, ManyAttributesOnOneElement) {
    Page page("<body><p id=p>x</p></body>");
    EXPECT_EQ(page.eval(R"JS(
        var p = document.getElementById('p'), n = 1000;
        for (var i = 0; i < n; i++) p.setAttribute('a' + i, i);
        p.removeAttribute('a0'); p.removeAttribute('a500'); p.setAttribute('a7', 'seven');
        var c = p.cloneNode(false); c.removeAttribute('a1');
        var names = p.getAttributeNames();
        [names.length, names[0], names[1], names[499], names[500], p.getAttribute("a999"), p.getAttribute('a7'),
         p.hasAttribute('a500'), c.hasAttribute('a1'), p.getAttribute('a1'), c.getAttribute('a501')].join())JS"),
              "999,id,a1,a499,a501,999,seven,false,false,1,501");
    for (int left = 40; left > 28; left--) {   // across the size where the index goes away
        page.eval("var q = document.createElement('q'); for (var i = 0; i < 40; i++) q.setAttribute('b' + i, i);"
                  "for (var i = 0; i < " + std::to_string(40 - left) + "; i++) q.removeAttribute('b' + i);");
        EXPECT_EQ(page.eval("[q.attributes.length, q.getAttribute('b39'), q.getAttribute('b0')].join()"),
                  std::to_string(left) + ",39," + (left == 40 ? "0" : ""));
    }
}

// A <template> in <head> (Nuxt's prefetch list): after </template> the
// parser returns to "in head", so </head><body> still makes the body
TEST(HtmlParser, TemplateInHeadKeepsBody) {
    Page page("<!DOCTYPE html><html><head><template data-p><link rel=prefetch href=x></template>"
              "<style></style></head><body><div id=a></div></body></html>");
    EXPECT_EQ(page.eval("[document.head.children.length, !!document.body, document.body.firstElementChild.id,"
                        " document.head.querySelector('template').content.childNodes.length].join()"),
              "2,true,a,1");
}

// "Report an exception" (HTML 8.1.4.6): an uncaught exception fires `error`
// (an ErrorEvent) at the window, for listeners and for window.onerror with
// its five arguments, and reaches the console unless the page handled it
namespace {
size_t consoleCount(const Page& page, const std::string& text) {
    size_t n = 0;
    for (const std::string& line : page.console) n += line.find(text) != std::string::npos;
    return n;
}
}  // namespace

TEST(ErrorEvents, AnExceptionInAListenerFiresErrorAtTheWindow) {
    Page page(kPage);
    EXPECT_EQ(page.eval(R"JS(
        var seen = [];
        window.addEventListener('error', function (e) {
            seen.push([e.type, e.message, e.error instanceof TypeError, e instanceof ErrorEvent, e.cancelable,
                       e.target === window, typeof e.filename, typeof e.lineno].join(':'));
        });
        window.onerror = function (message, source, line, column, error) {
            seen.push(['onerror', arguments.length, message, error.message].join(':'));
        };
        document.body.addEventListener('ping', function () { throw new TypeError('boom'); });
        document.body.addEventListener('ping', function () { seen.push('second listener'); });
        document.body.dispatchEvent(new Event('ping'));
        seen.join('|');
    )JS"),
              "error:Uncaught TypeError: boom:true:true:true:true:string:number|"
              "onerror:5:Uncaught TypeError: boom:boom|second listener");
    // Nobody handled it: the console has it too
    EXPECT_EQ(consoleCount(page, "Uncaught TypeError: boom"), 1u);
}

TEST(ErrorEvents, AHandledErrorStaysOutOfTheConsole) {
    Page page(kPage);
    page.eval("var seen = []; window.onerror = function (m) { seen.push(m); return true; };"
              "document.body.addEventListener('ping', function () { throw new Error('quiet'); });"
              "document.body.dispatchEvent(new Event('ping'));");
    EXPECT_EQ(page.eval("seen.join()"), "Uncaught Error: quiet");
    EXPECT_EQ(consoleCount(page, "quiet"), 0u);
    // preventDefault() in a listener does the same
    page.eval("window.onerror = null; window.addEventListener('error', function (e) { seen.push('l'); e.preventDefault(); });"
              "document.body.dispatchEvent(new Event('ping'));");
    EXPECT_EQ(page.eval("seen.join()"), "Uncaught Error: quiet,l");
    EXPECT_EQ(consoleCount(page, "quiet"), 0u);
}

TEST(ErrorEvents, TimersAndScriptsReportTheirExceptionsToo) {
    Page page(kPage);
    page.eval("var seen = []; window.addEventListener('error', function (e) { seen.push(e.message + '/' + e.error.name); });"
              "setTimeout(function () { throw new RangeError('late'); }, 0);");
    page.script->processTimers();
    EXPECT_EQ(page.eval("seen.join()"), "Uncaught RangeError: late/RangeError");
    // A script that throws at its top level
    ScriptResult r = page.script->evaluate("throw new SyntaxError('top');", "test.js");
    EXPECT_FALSE(r.success);
    EXPECT_EQ(page.eval("seen.join()"), "Uncaught RangeError: late/RangeError,Uncaught SyntaxError: top/SyntaxError");
    // and a promise job
    page.eval("queueMicrotask(function () { throw new Error('job'); });");
    EXPECT_EQ(page.eval("seen[2]"), "Uncaught Error: job/Error");
}

TEST(ErrorEvents, AnErrorHandlerThatThrowsIsNotReportedToItself) {
    Page page(kPage);
    page.eval("var calls = 0; window.onerror = function () { calls++; throw new Error('handler failed'); };"
              "document.body.addEventListener('ping', function () { throw new Error('first'); });"
              "document.body.dispatchEvent(new Event('ping'));");
    EXPECT_EQ(page.eval("calls"), "1");
    EXPECT_EQ(consoleCount(page, "handler failed"), 1u);
    EXPECT_EQ(consoleCount(page, "Uncaught Error: first"), 1u);
}

// Unhandled promise rejections (HTML 8.1.4.7): unhandledrejection at the
// window with the promise and its reason; canceling it keeps the console quiet
TEST(ErrorEvents, UnhandledRejectionsFireAtTheWindow) {
    Page page(kPage);
    page.eval(R"JS(
        var seen = [];
        window.addEventListener('unhandledrejection', function (e) {
            seen.push([e.type, e.reason.message, e.promise instanceof Promise, e instanceof PromiseRejectionEvent,
                       e.cancelable].join(':'));
            Promise.resolve().then(function () { seen.push('job of the listener'); });
            if (e.reason.message === 'quiet') e.preventDefault();
        });
        Promise.reject(new Error('quiet'));
        Promise.reject(new Error('caught')).catch(function () {});
        new Promise(function (resolve, reject) { reject(new Error('loud')); });
    )JS");
    EXPECT_EQ(page.eval("seen.join('|')"),
              "unhandledrejection:quiet:true:true:true|unhandledrejection:loud:true:true:true|"
              "job of the listener|job of the listener");
    EXPECT_EQ(consoleCount(page, "quiet"), 0u);
    EXPECT_EQ(consoleCount(page, "Error: caught"), 0u);
    EXPECT_EQ(consoleCount(page, "Uncaught (in promise) Error: loud"), 1u);
    // onunhandledrejection is called with the event
    page.eval("window.onunhandledrejection = function (e) { seen.push('on:' + e.reason); e.preventDefault(); };"
              "Promise.reject('plain');");
    EXPECT_EQ(page.eval("seen.indexOf('on:plain') >= 0"), "true");
    EXPECT_EQ(consoleCount(page, "plain"), 0u);
}

TEST(Observers, IntersectionObserverRootMarginReadsBackAsFourValues) {
    Page page(kPage);
    EXPECT_EQ(page.eval("var f = function () {};"
                        "[new IntersectionObserver(f).rootMargin, new IntersectionObserver(f, { rootMargin: '4000px 0px' }).rootMargin,"
                        " new IntersectionObserver(f, { rootMargin: '10% 5px 2px' }).rootMargin].join('|')"),
              "0px 0px 0px 0px|4000px 0px 4000px 0px|10% 5px 2px 5px");
}

// template.innerHTML is parsed "in template" (HTML 13.2.6.4.18): table rows,
// cells and options stand on their own, as template libraries (lit) write them
TEST(HtmlParser, TemplateInnerHtmlKeepsRowsCellsAndOptions) {
    Page page(kPage);
    EXPECT_EQ(page.eval(R"JS(
        var r = [], t = document.createElement('template');
        t.innerHTML = '<tr><td>x</td></tr><!--c-->';
        r.push(t.content.firstChild.nodeName, t.content.childNodes.length, t.innerHTML, t.childNodes.length);
        t.innerHTML = '<td>cell</td><td>two</td>';
        r.push(t.content.children.length, t.content.firstChild.nodeName);
        t.innerHTML = '<option>a</option><div>plain</div>text';
        r.push(t.content.childNodes.length, t.content.firstChild.nodeName, t.content.lastChild.nodeValue);
        // a cloned row goes into a table as it is
        t.innerHTML = '<tr><td>1</td><td>2</td></tr>';
        var table = document.createElement('table'), body = table.appendChild(document.createElement('tbody'));
        body.appendChild(t.content.cloneNode(true));
        r.push(table.querySelectorAll('tbody > tr').length, table.querySelectorAll('tr > td').length);
        r.join('|');
    )JS"),
              "TR|2|<tr><td>x</td></tr><!--c-->|0|2|TD|3|OPTION|text|1|2");
}


// CSSOM: document.styleSheets / shadowRoot.styleSheets and style.sheet,
// with insertRule writing to the <style> (Nuxt UI walks styleSheets;
// CSS-in-JS injects rules with insertRule)
TEST(Cssom, StyleSheetsAndInsertRule) {
    Page page("<html><head><style>.a { color: red } @media (min-width: 1px) { .b { color: blue } }</style>"
              "<link rel=stylesheet href='x.css'></head><body><div id=h></div></body></html>");
    EXPECT_EQ(page.eval(R"JS(
        var r = [], sheets = document.styleSheets, s = sheets[0];
        r.push(sheets.length, s.ownerNode.localName, s.cssRules.length, s.cssRules[0].selectorText, s.cssRules[1].type,
               sheets[1].href.slice(-5), sheets[1].cssRules.length, s === document.querySelector('style').sheet);
        s.insertRule('.c { margin: 0 }', 2); r.push(s.cssRules.length, document.querySelector('style').textContent.indexOf('.c') >= 0);
        s.deleteRule(0); r.push(s.cssRules[0].type);
        var root = document.getElementById('h').attachShadow({ mode: 'open' }); root.innerHTML = '<style>.z{}</style>';
        r.push(root.styleSheets.length, root.styleSheets[0].cssRules[0].selectorText, typeof sheets.item);
        r.join('|'))JS"),
              "2|style|2|.a|4|x.css|0|true|3|true|4|1|.z|function");
}

// The elements that carry registerProperty() are not the page's sheets
TEST(Cssom, RegisteredPropertiesAreNoSheet) {
    Page page("<html><head><style>.a { color: red }</style></head><body></body></html>");
    EXPECT_EQ(page.eval(R"JS(
        CSS.registerProperty({ name: '--tone', syntax: '<color>', inherits: false, initialValue: 'red' });
        document.styleSheets.length)JS"),
              "1");
}

// A document without a doctype is in quirks mode: a number alone is in px
TEST(Cssom, StyleWritesInQuirksMode) {
    const char* const script = R"JS(
        var s = document.getElementById('a').style;
        s.height = '20'; s.setProperty('foo', '1');
        s.cssText)JS";
    Page quirks("<html><body><div id=a style='width:100'></div></body></html>");
    EXPECT_EQ(quirks.eval(script), "width: 100px; height: 20px;");
    Page standard("<!doctype html><html><body><div id=a style='width:100'></div></body></html>");
    EXPECT_EQ(standard.eval(script), "");
}

// =============================================================================
// Wrappers and the GC (beta plan step 1.4c): a wrapper lives while JS holds
// it or its node is alive, so expandos survive; a removed subtree lives with
// any of its wrappers
// =============================================================================

namespace {

using Zepra::Runtime::CellHeap;
using Zepra::Runtime::GCCell;

const GCCell* globalCell(Page& page, const char* name) {
    Zepra::Runtime::Value v = page.script->vm()->getGlobal(name);
    return v.isObject() ? v.asObject() : nullptr;
}

/// Which of `cells` a collection now would keep (a dry run: nothing is swept)
std::vector<bool> liveness(const std::vector<const GCCell*>& cells) {
    std::map<const GCCell*, bool> live;
    CellHeap::current().dryRun(
        [](Zepra::Runtime::Tracer& t) { CellHeap::current().traceRegisteredRoots(t); },
        [&](const GCCell& cell, bool isLive) { live[&cell] = isLive; });
    std::vector<bool> out;
    for (const GCCell* c : cells) out.push_back(live.count(c) && live[c]);
    return out;
}

}  // namespace

TEST(DomWrapperGC, AWrapperLivesWithItsNodeSoExpandosSurvive) {
    Page page(kPage);
    page.eval("var held = document.getElementById('first'); held.expando = 42;"
              "held.style.color = 'red'; held.dataset.k = 'v'; held.classList.add('c');");
    const GCCell* wrapper = globalCell(page, "held");
    page.eval("held = null;");   // no script holds it now; its node is in the document
    EXPECT_EQ(liveness({wrapper}), std::vector<bool>{true});

    // A real (verify) collection, in a child process: collections sweep the
    // whole process
    EXPECT_EXIT({
        CellHeap::current().collectForVerify();
        bool ok = page.eval("var again = document.getElementById('first');"
                            "again.expando + again.style.color + again.dataset.k + again.className")
                  == "42redvc";
        std::exit(ok ? 0 : 1);
    }, ::testing::ExitedWithCode(0), "");
}

TEST(DomWrapperGC, ARemovedSubtreeLivesWithAnyOfItsWrappers) {
    Page page(kPage);
    page.eval("var d = document.createElement('div'); d.innerHTML = '<span><b>x</b></span>'; d.tag = 'root';"
              "var s = d.firstChild; s.tag = 'span'; var b = s.firstChild;");
    const GCCell* root = globalCell(page, "d");
    const GCCell* span = globalCell(page, "s");
    const GCCell* bold = globalCell(page, "b");
    page.eval("d = null; b = null;");
    // The span's wrapper keeps the wrapper that owns the subtree, and that
    // one every wrapper in it (their nodes live while it does)
    EXPECT_EQ(liveness({root, span, bold}), (std::vector<bool>{true, true, true}));
    page.eval("s = null;");
    EXPECT_EQ(liveness({root, span, bold}), (std::vector<bool>{false, false, false}));

    // The page's script objects go after a collection swept the subtree's
    // wrappers: nothing touches them (under ASan, any use is reported). With
    // freeing (1.4e) the order is: mark, finalize all, then free.
    // Wrappers are collectable (1.4h): under ZEPRA_GC_STRESS the boundary of
    // the last eval already freed them, so there is nothing left to sweep
    if (CellHeap::stressInterval() != 0) return;
    EXPECT_EXIT({
        page.eval("var keep = document.createElement('p'); keep.tag = 'kept';");
        CellHeap::current().collectForVerify();
        bool ok = root->gcSwept() && span->gcSwept() && bold->gcSwept()
                  && page.eval("keep.tag") == "kept";
        page.script.reset();
        std::exit(ok ? 0 : 1);
    }, ::testing::ExitedWithCode(0), "");
}

// Collectable wrappers (beta plan step 1.4h): real collections free the
// wrappers nothing reaches; a removed tree they kept waits for
// releaseDetachedNodes(), like any removed tree no box may point into
// =============================================================================

namespace {

/// collect(): a full collection, from inside a script
void installCollect(Page& page) {
    page.script->vm()->setGlobal("collect", Zepra::Runtime::Value::object(new Zepra::Runtime::Function(
        "collect", [](const Zepra::Runtime::FunctionCallInfo&) {
            CellHeap::current().collect(CellHeap::Kind::Major);
            return Zepra::Runtime::Value::undefined();
        }, 0)));
}

}  // namespace

TEST(DomWrapperGC, UnreachableWrappersAndTheirTreesAreFreed) {
    if (!CellHeap::current().freeingEnabled()) GTEST_SKIP();
    Page page(kPage);
    // (so no automatic collection comes before the one counted below)
    CellHeap::current().collect(CellHeap::Kind::Major);
    // Made and dropped, removed from the document and dropped, and one kept
    page.eval("for (var i = 0; i < 500; i++) {"
              "  var d = document.createElement('div'); d.innerHTML = '<span>' + i + '</span>'; d.x = i;"
              "  var p = document.createElement('p'); document.body.appendChild(p); p.remove(); p.y = i;"
              "}"
              "var made = document.createElement('div'); var removed = document.createElement('p');"
              "document.body.appendChild(removed); removed.remove();"
              "var kept = document.createElement('section'); kept.innerHTML = '<i><b>deep</b></i>'; kept.tag = 'kept';"
              "var deep = kept.firstChild.firstChild; kept = null; d = null; p = null;");
    const GCCell* madeCell = globalCell(page, "made");
    const GCCell* removedCell = globalCell(page, "removed");
    page.eval("made = null; removed = null;");
    CellHeap::Collection c = CellHeap::current().collect(CellHeap::Kind::Major);
    // (under ZEPRA_GC_STRESS the evals' boundaries already freed most)
    if (CellHeap::stressInterval() == 0) EXPECT_GE(c.swept, 2000u);
    EXPECT_FALSE(CellHeap::current().contains(madeCell));
    EXPECT_FALSE(CellHeap::current().contains(removedCell));
    // The trees they kept go once no layout box can point into them (under
    // ASan, a node or wrapper used after it is freed is reported)
    page.script->releaseDetachedNodes();
    // A wrapper anywhere in a removed tree keeps the whole tree and its
    // wrappers; one in the document keeps its expandos
    EXPECT_EQ(page.eval("deep.textContent + ' ' + deep.parentNode.parentNode.tag + ' ' + deep.parentNode.parentNode.localName"),
              "deep kept section");
    page.eval("document.getElementById('first').expando = 7;");
    CellHeap::current().collect(CellHeap::Kind::Major);
    page.script->releaseDetachedNodes();
    EXPECT_EQ(page.eval("document.getElementById('first').expando + ' ' + document.querySelectorAll('p').length"), "7 2");
}

TEST(DomWrapperGC, StyleClassListAndDatasetKeepTheirElement) {
    if (!CellHeap::current().freeingEnabled()) GTEST_SKIP();
    Page page(kPage);
    // Only the style object is held: it keeps its wrapper, and so the
    // removed element and its expandos
    page.eval("var el = document.createElement('div'); el.tag = 't'; var st = el.style; var cl = el.classList;"
              "var ds = el.dataset; var cs = getComputedStyle(el); el = null;");
    CellHeap::current().collect(CellHeap::Kind::Major);
    page.script->releaseDetachedNodes();
    EXPECT_EQ(page.eval("st.color = 'red'; cl.add('k'); ds.v = 'w'; cs.length >= 0"), "true");
}

// ops #405: the element of a script that runs as a task of its own is held
// only by C++ while its script runs and its load event fires. A page that
// removed it (YouTube's loader does) must still see that event.
TEST(DomWrapperGC, ARemovedScriptElementSurvivesUntilItsLoadEvent) {
    if (!CellHeap::current().freeingEnabled()) GTEST_SKIP();
    Page page("<html><head></head><body></body></html>");
    page.script->setPageUrl("https://example.test/");
    installCollect(page);
    HeldFetches net;
    net.files["/a.js"] = "collect(); log.push('ran')";
    page.script->setScriptFetcher(net.fetcher());
    page.eval(R"JS(
        var log = [];
        (function () {
            var s = document.createElement('script');
            s.src = 'a.js';
            s.tag = 'mine';
            s.onload = function (e) { log.push('onload:' + e.target.tag); };
            document.head.appendChild(s);
            s.remove();
        })();)JS");
    ASSERT_EQ(net.pending.size(), 1u);
    net.answer("/a.js");
    page.script->processTimers();
    EXPECT_EQ(page.eval("log.join()"), "ran,onload:mine");
    page.script->releaseDetachedNodes();
}

// A wrapper is bound to its tree by the DOM, not by a JS write, so no write
// barrier sees these edges: a minor collection must still follow them
TEST(DomWrapperGC, MinorCollectionsKeepTheWrappersOfAHeldTree) {
    if (!CellHeap::current().freeingEnabled()) GTEST_SKIP();
    Page page(kPage);
    page.eval("var top1 = document.createElement('div'); top1.innerHTML = '<i><b>x</b></i>';"
              "var leaf; (function () { var t = document.createElement('div'); t.tag = 'owner';"
              "  t.innerHTML = '<u><s>y</s></u>'; leaf = t.firstChild.firstChild; })();");
    CellHeap::current().collect(CellHeap::Kind::Major);   // all of them are old now
    // An old owner, and a wrapper of its tree made since that only the tree keeps
    page.eval("(function () { top1.firstChild.firstChild.tag = 'young'; })();");
    // An old leaf whose tree gets a new owner
    page.eval("(function () { var n = document.createElement('section'); n.tag = 'new owner';"
              "  n.appendChild(leaf.parentNode); })();");
    CellHeap::current().collect(CellHeap::Kind::Minor);
    page.script->releaseDetachedNodes();
    EXPECT_EQ(page.eval("top1.firstChild.firstChild.tag"), "young");
    EXPECT_EQ(page.eval("leaf.parentNode.parentNode ? leaf.parentNode.parentNode.tag : 'owner lost'"), "new owner");
}

// An old wrapper keeps its mark bit during a major: that alone must not make
// a dropped tree a root (it would never be freed)
TEST(DomWrapperGC, AMajorFreesOldTreesNothingHolds) {
    if (!CellHeap::current().freeingEnabled() || CellHeap::verifyMode()) GTEST_SKIP();
    Page page(kPage);
    page.eval("var tree = document.createElement('div'); tree.innerHTML = '<i><b>x</b></i>';"
              "var inner = tree.firstChild.firstChild;");
    CellHeap::current().collect(CellHeap::Kind::Major);   // old now
    const GCCell* treeCell = globalCell(page, "tree");
    const GCCell* innerCell = globalCell(page, "inner");
    page.eval("tree = null; inner = null;");
    CellHeap::current().collect(CellHeap::Kind::Major);
    EXPECT_FALSE(CellHeap::current().contains(treeCell));
    EXPECT_FALSE(CellHeap::current().contains(innerCell));
    page.script->releaseDetachedNodes();
}

// The DOM moves nodes between trees while a major marks in steps, with no
// write barrier: the final step follows the trees again
TEST(DomWrapperGC, TreesThatChangeDuringAMajorInSteps) {
    CellHeap& heap = CellHeap::current();
    if (!heap.freeingEnabled() || CellHeap::verifyMode() || CellHeap::stressInterval() != 0) GTEST_SKIP();
    Page page(kPage);
    const bool check = heap.checkEnabled();
    const bool incremental = heap.incrementalEnabled();
    heap.setCheckEnabled(true);
    heap.setIncrementalEnabled(true);
    heap.setMajorStepsAtBoundaries(false);
    page.eval("var owner = document.createElement('section'); owner.tag = 'owner';"
              "var from = document.createElement('div'); from.innerHTML = '<u><s>y</s></u>';"
              "from.firstChild.tag = 'moved'; from.firstChild.firstChild.tag = 'leaf';"
              "var leaf = from.firstChild.firstChild;"
              "var other = document.createElement('p'); other.tag = 'new owner';");
    heap.collect(CellHeap::Kind::Major);   // all old
    ASSERT_TRUE(heap.startMajor());
    while (!heap.markSome(1000)) {}
    // Only trees keep these now: `moved` through owner, `new owner` through leaf
    page.eval("owner.appendChild(from.firstChild); from = null; leaf = null;"
              "(function () { var t = document.createElement('div'); t.innerHTML = '<em></em>';"
              "  other.appendChild(t.firstChild); })(); var em = other.firstChild; other = null;");
    CellHeap::Collection major = heap.finishMajor();
    EXPECT_GT(major.steps, 0u);
    page.script->releaseDetachedNodes();
    EXPECT_EQ(page.eval("owner.firstChild.tag + ' ' + owner.firstChild.firstChild.tag + ' ' + em.parentNode.tag"),
              "moved leaf new owner");
    heap.setMajorStepsAtBoundaries(true);
    heap.setIncrementalEnabled(incremental);
    heap.setCheckEnabled(check);
}

// Destructors may run in slices after the collection (deferFinalize): a node
// must not hand out its dying wrapper meanwhile
TEST(DomWrapperGC, ADyingWrapperIsNeverHandedOutAgain) {
    // (Verify mode leaves dead wrappers bound, to report who reaches them)
    if (!CellHeap::current().freeingEnabled() || CellHeap::verifyMode()) GTEST_SKIP();
    Page page(kPage);
    page.eval("var gone = document.createElement('div'); gone.tag = 'old';");
    auto* node = DOMBindings::nodeOf(static_cast<const Zepra::Runtime::Object*>(globalCell(page, "gone")));
    ASSERT_NE(node, nullptr);
    page.eval("gone = null;");
    CellHeap::current().collect(CellHeap::Kind::Major, /*deferFinalize=*/true);
    EXPECT_EQ(node->binding(), nullptr);
    CellHeap::current().collect(CellHeap::Kind::Major);
    page.script->releaseDetachedNodes();
}

// matchMedia() lists and mutation observers go once no script holds them
// and they have nothing to do (step 1.4j); one with a listener, or observing,
// lives on without a reference and still works
TEST(DomWrapperGC, IdleMediaQueryListsAndObserversAreFreed) {
    if (CellHeap::verifyMode() || !CellHeap::current().freeingEnabled()) GTEST_SKIP();
    Page page("<!DOCTYPE html><html><body><p id='p'></p></body></html>");
    auto* bindings = page.script->domBindings();
    const size_t lists = bindings->mediaQueryListCount(), observers = bindings->mutationObserverCount();
    page.eval("var seen = 0; var heldList = matchMedia('(min-width: 1px)'); var heldObserver = new MutationObserver(function () {});"
              "for (var i = 0; i < 500; i++) { matchMedia('(min-width: ' + i + 'px)').matches; new MutationObserver(function () {}); }"
              "matchMedia('(min-width: 5px)').addEventListener('change', function () {});"
              "new MutationObserver(function (r) { seen += r.length; })"
              "  .observe(document.getElementById('p'), {attributes: true}); 0");
    CellHeap::current().collect(CellHeap::Kind::Major);
    EXPECT_EQ(bindings->mediaQueryListCount(), lists + 2);
    EXPECT_EQ(bindings->mutationObserverCount(), observers + 2);
    page.eval("document.getElementById('p').setAttribute('a', '1');");
    EXPECT_EQ(page.eval("seen + ' ' + heldList.matches"), "1 true");
    // Disconnected, a held observer keeps its callback and can observe again
    page.eval("var again = 0; heldObserver = new MutationObserver(function () { again++; });"
              "heldObserver.observe(document.body, {attributes: true}); heldObserver.disconnect();");
    CellHeap::current().collect(CellHeap::Kind::Minor);
    CellHeap::current().collect(CellHeap::Kind::Major);
    page.eval("heldObserver.observe(document.body, {attributes: true}); document.body.setAttribute('b', '1');");
    EXPECT_EQ(page.eval("again"), "1");
}

// ---------------------------------------------------------------------------
// What sign-in and shop pages failed on in the 25-site sweep
// ---------------------------------------------------------------------------

TEST(TokenLists, RelListAndSandboxAreLiveViewsOfTheirAttribute) {
    Page page(kPage);
    EXPECT_EQ(page.eval("var f = document.createElement('iframe'); f.sandbox.add('allow-scripts'); f.sandbox.add('allow-forms');"
                        "f.getAttribute('sandbox') + '|' + f.sandbox.length + '|' + (f.sandbox === f.sandbox)"),
              "allow-scripts allow-forms|2|true");
    EXPECT_EQ(page.eval("f.sandbox.supports('allow-same-origin') + ',' + f.sandbox.supports('allow-nothing')"), "true,false");
    EXPECT_EQ(page.eval("f.sandbox = 'allow-popups'; f.sandbox.contains('allow-popups') + ' ' + f.className"), "true ");
    EXPECT_EQ(page.eval("var l = document.createElement('link'); l.rel = 'preload x';"
                        "l.relList.contains('x') + ',' + l.relList.supports('modulepreload')"), "true,true");
    EXPECT_EQ(page.eval("try { document.body.classList.supports('a'); 'no' } catch (e) { e.name }"), "TypeError");
}

TEST(Blobs, KeepTheirBytes) {
    Page page(kPage);
    page.eval("var b = new Blob([new Uint8Array([0, 255, 128, 65]), 'é', new Blob(['z'])], { type: 'Image/PNG' });"
              "b.arrayBuffer().then(function (a) { console.log(b.size + ' ' + b.type + ' ' + Array.from(new Uint8Array(a)).join()); });"
              "b.slice(3, -1).text().then(function (t) { console.log('slice ' + t); });"
              "new Blob(['héllo ', 5, ' €']).text().then(function (t) { console.log(t); });");
    page.script->processTimers();
    ASSERT_EQ(page.console.size(), 3u);
    EXPECT_EQ(page.console[0], "log: 7 image/png 0,255,128,65,195,169,122");
    EXPECT_EQ(page.console[1], "log: slice Aé");
    EXPECT_EQ(page.console[2], "log: héllo 5 €");
}

TEST(FetchBindings, FormDataIsSentAsMultipart) {
    Page page(kPage);
    FakeNetwork net;
    net.install(*page.script);
    page.eval("var fd = new FormData(); fd.append('a\"b', 'one\\ntwo');"
              "fd.append('pic', new Blob([new Uint8Array([1, 0, 200])], { type: 'image/x' }), 'p.bin');"
              "fetch('/up', { method: 'POST', body: fd });"
              "var x = new XMLHttpRequest(); x.open('POST', '/xhr'); x.send(fd);"
              "var y = new XMLHttpRequest(); y.open('POST', '/own'); y.setRequestHeader('Content-Type', 'text/x'); y.send('hi');"
              "fetch('/blob', { method: 'POST', body: new Blob(['{}'], { type: 'application/json' }) });");
    ASSERT_EQ(net.requests.size(), 4u);
    auto typeOf = [](const FetchRequest& r) {
        std::string found;
        for (const auto& [name, value] : r.headers) {
            if (strcasecmp(name.c_str(), "content-type") == 0) found += value;
        }
        return found;
    };
    for (size_t i : {0u, 1u}) {
        const std::string type = typeOf(net.requests[i]);
        const std::string prefix = "multipart/form-data; boundary=";
        ASSERT_EQ(type.compare(0, prefix.size(), prefix), 0) << type;
        const std::string b = type.substr(prefix.size());
        EXPECT_EQ(net.requests[i].body,
                  "--" + b + "\r\nContent-Disposition: form-data; name=\"a%22b\"\r\n\r\none\r\ntwo\r\n"
                  "--" + b + "\r\nContent-Disposition: form-data; name=\"pic\"; filename=\"p.bin\"\r\n"
                  "Content-Type: image/x\r\n\r\n" + std::string("\x01\x00\xC8", 3) + "\r\n--" + b + "--\r\n");
    }
    EXPECT_EQ(typeOf(net.requests[2]), "text/x");
    EXPECT_EQ(typeOf(net.requests[3]), "application/json");
    EXPECT_EQ(net.requests[3].body, "{}");
}

TEST(FetchBindings, BinaryResponses) {
    Page page(kPage);
    FakeNetwork net;
    net.install(*page.script);
    page.eval("fetch('/a').then(function (r) { return r.arrayBuffer(); }).then(function (b) {"
              "  console.log((b instanceof ArrayBuffer) + ' ' + Array.from(new Uint8Array(b)).join()); });"
              "fetch('/b').then(function (r) { return r.blob(); }).then(function (b) {"
              "  console.log((b instanceof Blob) + ' ' + b.type + ' ' + b.size); });"
              "var x = new XMLHttpRequest(); x.open('GET', '/c'); x.responseType = 'arraybuffer';"
              "x.onload = function () { console.log('xhr ' + new Uint8Array(x.response)[1]); }; x.send();");
    ASSERT_EQ(net.requests.size(), 3u);
    for (size_t i = 0; i < 3; ++i) net.answer(i, 200, std::string("\x00\xFF\x80", 3), "image/x");
    for (int i = 0; i < 3; ++i) page.script->processTimers();
    ASSERT_EQ(page.console.size(), 3u);
    std::sort(page.console.begin(), page.console.end());
    EXPECT_EQ(page.console[0], "log: true 0,255,128");
    EXPECT_EQ(page.console[1], "log: true image/x 3");
    EXPECT_EQ(page.console[2], "log: xhr 255");
}

TEST(FileReader, ReadsBlobsAndFiresEachEventOnce) {
    Page page(kPage);
    page.eval("var log = [], r = new FileReader();"
              "['loadstart', 'load', 'loadend'].forEach(function (t) {"
              "  r['on' + t] = function (e) { log.push('on' + t + (e.target === r)); };"
              "  r.addEventListener(t, function () { log.push(t + r.readyState); }); });"
              "r.readAsDataURL(new Blob([new Uint8Array([0, 255, 16])], { type: 'image/x' }));"
              "try { r.readAsText(new Blob([])); } catch (e) { log.push(e.name); }"
              "var t = new FileReader(); t.onload = function () { console.log('text ' + t.result); }; t.readAsText(new Blob(['né']));");
    for (int i = 0; i < 3; ++i) page.script->processTimers();
    EXPECT_EQ(page.eval("r.result"), "data:image/x;base64,AP8Q");
    EXPECT_EQ(page.eval("log.slice().sort().join()"),
              "InvalidStateError,load2,loadend2,loadstart1,onloadendtrue,onloadstarttrue,onloadtrue");
    ASSERT_EQ(page.console.size(), 1u);
    EXPECT_EQ(page.console[0], "log: text né");
}

// login.live.com: comments around the doctype, a <noscript> in the head and
// scripts that stop the parser; its loader appends to document.body
TEST(DomBindings, BodyExistsWhileABodyScriptRuns) {
    const std::string html =
        "<!-- c --><!DOCTYPE html><!-- d --><html><head><base href=\"https://x.test\"/><script>1</script>"
        "<noscript><meta http-equiv=\"Refresh\" content=\"0\"/>text<br /></noscript><title>t</title><style>a{}</style>"
        "<noscript><style>b{}</style></noscript><script>2</script></head><body><div id=\"root\"></div>"
        "<script>3</script><p>end</p></body></html>";
    HTMLDocumentParser parser(html);
    int scripts = 0;
    while (parser.pump() == HTMLDocumentParser::Stop::Script) {
        parser.takePausedScript();
        if (++scripts == 3) {
            EXPECT_NE(parser.document()->body(), nullptr);
            EXPECT_NE(parser.document()->getElementById("root"), nullptr);
        }
    }
    EXPECT_EQ(scripts, 3);
}

TEST(DomBindings, NoscriptIsTextWhereScriptsRunAndElementsWhereTheyDoNot) {
    const std::string html = "<html><head><noscript><link rel=x><b>hi</b></noscript><title>t</title></head><body>b</body></html>";
    HTMLParser parser;
    auto page = parser.parse(html, true);
    ASSERT_NE(page->body(), nullptr);
    EXPECT_EQ(page->title(), "t");
    EXPECT_TRUE(page->getElementsByTagName("link").empty());
    EXPECT_EQ(page->getElementsByTagName("noscript").at(0)->innerHTML(), "<link rel=x><b>hi</b>");
    // Without scripts the <b> ends the noscript and the head
    auto inert = parser.parse(html);
    ASSERT_NE(inert->body(), nullptr);
    EXPECT_EQ(inert->getElementsByTagName("link").size(), 1u);
    EXPECT_EQ(inert->body()->getElementsByTagName("b").size(), 1u);

    Page live(kPage);
    EXPECT_EQ(live.eval("var d = document.createElement('div'); d.innerHTML = '<noscript><img src=a></noscript>';"
                        "d.querySelectorAll('img').length + d.innerHTML"), "0<noscript><img src=a></noscript>");
}

// Icon markup as libraries write it (lucide, heroicons): "/>" closes an SVG
// element, and SVG's names keep their case in the DOM, in selectors and in
// what is serialized
TEST(DomBindings, SvgContentIsSvgElementsWithSvgNames) {
    Page page("<html><body><svg id=s viewBox='0 0 24 24'><path id=a d='M0 0'/><circle id=b r=1 />"
              "<linearGradient id=lg gradientUnits=userSpaceOnUse><stop offset=0 /></linearGradient>"
              "<foreignObject id=fo><div id=h>x</div></foreignObject></svg><p id=after>t</p></body></html>");
    page.eval("var $ = function (id) { return document.getElementById(id); }; var s = $('s'), lg = $('lg');");
    EXPECT_EQ(page.eval("[s.children.length, $('a').parentNode === s, $('b').parentNode === s, $('a').childNodes.length,"
                        " $('after').parentNode === document.body].join('|')"),
              "4|true|true|0|true");
    EXPECT_EQ(page.eval("[s.getAttribute('viewBox'), s.getAttribute('viewbox'), s.hasAttribute('viewBox'), s.tagName, s.nodeName,"
                        " lg.tagName, lg.localName, lg.nodeName, lg.getAttribute('gradientUnits'), lg.namespaceURI,"
                        " $('h').tagName, $('h').namespaceURI].map(String).join('|')"),
              "0 0 24 24|null|true|svg|svg|linearGradient|linearGradient|linearGradient|userSpaceOnUse|"
              "http://www.w3.org/2000/svg|DIV|http://www.w3.org/1999/xhtml");
    EXPECT_EQ(page.eval("[document.querySelector('svg[viewBox]') === s, document.querySelector('linearGradient') === lg,"
                        " document.querySelectorAll('svg > *').length, s.getElementsByTagName('linearGradient').length,"
                        " s.innerHTML.indexOf('<path id=\"a\" d=\"M0 0\"></path><circle '), s.outerHTML.indexOf('<svg id=\"s\" viewBox=\"0 0 24 24\">')]"
                        ".join('|')"),
              "true|true|4|1|0|0");
}

// innerHTML of an SVG element is SVG content (lit and React set it on icons);
// createElementNS and setAttribute keep the case they are given
TEST(DomBindings, SvgInnerHtmlAndCreatedElements) {
    Page page("<html><body><svg id=s></svg><div id=d></div></body></html>");
    EXPECT_EQ(page.eval("var s = document.getElementById('s');"
                        "s.innerHTML = '<path d=\"M0 0\"/><circle r=\"2\"/><clipPath id=\"c\"><rect/></clipPath>';"
                        "[s.children.length, s.firstChild.childNodes.length, s.lastChild.tagName, s.lastChild.namespaceURI,"
                        " s.lastChild.children.length].join('|')"),
              "3|0|clipPath|http://www.w3.org/2000/svg|1");
    EXPECT_EQ(page.eval("var d = document.getElementById('d');"
                        "d.innerHTML = '<svg viewBox=\"0 0 1 1\"><path/><path/></svg><b>x</b>';"
                        "[d.children.length, d.firstChild.children.length, d.firstChild.getAttribute('viewBox'), d.lastChild.tagName].join('|')"),
              "2|2|0 0 1 1|B");
    EXPECT_EQ(page.eval("var ns = 'http://www.w3.org/2000/svg', e = document.createElementNS(ns, 'svg');"
                        "e.setAttribute('viewBox', '0 0 2 2'); var g = document.createElementNS(ns, 'linearGradient'); e.appendChild(g);"
                        "[e.outerHTML, e.getAttribute('viewBox'), e.hasAttribute('viewbox'), g.tagName,"
                        " e.cloneNode(true).firstChild.localName].join('|')"),
              "<svg viewBox=\"0 0 2 2\"><linearGradient></linearGradient></svg>|0 0 2 2|false|linearGradient|linearGradient");
    // An HTML element's names are still lowercased
    EXPECT_EQ(page.eval("d.setAttribute('DATA-Kind', 'x'); [d.getAttribute('data-kind'), d.hasAttribute('DATA-KIND'), d.tagName].join('|')"),
              "x|true|DIV");
}

// DOMParser with image/svg+xml gives an SVG document: its root is the <svg>
// (icon loaders import doc.documentElement into the page)
TEST(DomBindings, DomParserMakesAnSvgDocument) {
    Page page("<html><body><div id=d></div></body></html>");
    EXPECT_EQ(page.eval("var doc = new DOMParser().parseFromString('<?xml version=\"1.0\"?>"
                        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"24\" height=\"24\" viewBox=\"0 0 24 24\">"
                        "<path d=\"M1 1\"/><circle r=\"3\"/></svg>', 'image/svg+xml');"
                        "var root = doc.documentElement, copy = document.importNode(root, true);"
                        "document.getElementById('d').appendChild(copy);"
                        "[root.tagName, root.namespaceURI, root.children.length, root.getAttribute('viewBox'),"
                        " doc.querySelector('circle').parentNode === root, copy.parentNode.id, copy.children.length,"
                        " copy.getAttribute('width'), copy.ownerDocument === document].join('|')"),
              "svg|http://www.w3.org/2000/svg|2|0 0 24 24|true|d|2|24|true");
    EXPECT_EQ(page.eval("[new DOMParser().parseFromString('<p>x</p>', 'text/html').documentElement.tagName,"
                        " new DOMParser().parseFromString('', 'image/svg+xml').documentElement.tagName.toLowerCase()].join('|')"),
              "HTML|parsererror");
}

// classList is an indexed list: iterating it gives its tokens (smooth
// scrolling libraries walk Array.from(root.classList))
TEST(DomBindings, ClassListIterates) {
    Page page("<html><body><div id=box class='a b  c'></div></body></html>");
    EXPECT_EQ(page.eval("var l = document.getElementById('box').classList;"
                        "[Array.from(l).join('+'), [...l].length, l[1], 1 in l, 3 in l, typeof l[3]].join('|')"),
              "a+b+c|3|b|true|false|undefined");
    EXPECT_EQ(page.eval("Array.prototype.map.call(l, function (t) { return t + t; }).join()"), "aa,bb,cc");
}

// Named access on the Window object (HTML §7.2.2.3)
TEST(DomBindings, ElementsAreNamedOnTheWindow) {
    Page page("<html><body><div id=boxOne></div><form name=formOne></form><p name=notNamed></p>"
              "<div id=shadowed></div></body></html>");
    EXPECT_EQ(page.eval("[boxOne.tagName, window.boxOne === boxOne, 'boxOne' in window, formOne.tagName,"
                        " typeof notNamed, typeof window.missingName].join('|')"),
              "DIV|true|true|FORM|undefined|undefined");
    // A page's own variable is above the element of that name
    EXPECT_EQ(page.eval("var shadowed = 5; [shadowed, window.shadowed].join('|')"), "5|5");
    EXPECT_EQ(page.eval("boxOne.remove(); typeof window.boxOne"), "undefined");
}

TEST(Geometry, DOMRectAndDOMQuad) {
    Page page(kPage);
    EXPECT_EQ(page.eval("var r = new DOMRect(10, 20, -4, 6);"
                        "[r.left, r.right, r.top, r.bottom, r instanceof DOMRectReadOnly, DOMRect.fromRect({x: 3}).x,"
                        " document.body.getBoundingClientRect() instanceof DOMRect].join('|')"),
              "6|10|20|26|true|3|true");
    EXPECT_EQ(page.eval("r.width = 5; r.right + '|' + JSON.stringify(r.toJSON())"),
              "15|{\"x\":10,\"y\":20,\"width\":5,\"height\":6,\"top\":20,\"right\":15,\"bottom\":26,\"left\":10}");
    EXPECT_EQ(page.eval("var b = DOMQuad.fromRect({x: 1, y: 2, width: 3, height: 4}).getBounds(); [b.x, b.y, b.right, b.bottom].join()"),
              "1,2,4,6");
    EXPECT_EQ(page.eval("new DOMMatrix('rotate(90deg)').toString()"), "matrix(0, 1, -1, 0, 0, 0)");
}

// The SVG DOM motion libraries measure and move shapes with
TEST(Svg, BoxesLengthsAndMatrices) {
    Page page("<html><body><svg id=s width=200 height=100 viewBox='0 0 100 50'><g id=g transform='translate(5 5)'>"
              "<circle id=c cx=20 cy=20 r=10 /></g><path id=p d='M0 0 L30 40 h10'/></svg></body></html>");
    EXPECT_EQ(page.eval("var I = function (i) { return document.getElementById(i) };"
                        "var B = function (i) { var b = I(i).getBBox(); return [b.x, b.y, b.width, b.height].join() };"
                        "[B('c'), B('g'), B('p')].join('|')"),
              "10,10,20,20|10,10,20,20|0,0,40,40");
    EXPECT_EQ(page.eval("var q = I('p').getPointAtLength(25);"
                        "[I('p').getTotalLength(), Math.round(q.x), Math.round(q.y), I('p').getPointAtLength(999).x].join('|')"),
              "60|15|20|40");
    EXPECT_EQ(page.eval("var m = I('c').getCTM(); [m.a, m.d, m.e, m.f, m instanceof DOMMatrix, m.inverse().a,"
                        " I('c').ownerSVGElement === I('s'), I('s').ownerSVGElement].join('|')"),
              "2|2|10|10|true|0.5|true|");
}

TEST(Svg, AnimatedValuesReadAndWriteTheAttributes) {
    Page page("<html><body><svg id=s width=200 viewBox='0 0 100 50'><g id=g transform='translate(5,6)'></g>"
              "<circle id=c cx=20 r=2em /><polygon id=pg points='1,2 3,4'/></svg></body></html>");
    EXPECT_EQ(page.eval("var I = function (i) { return document.getElementById(i) }, t = I('g').transform.baseVal, i = t.getItem(0);"
                        "var before = [t.numberOfItems, i.type, i.matrix.e, i.matrix.f].join();"
                        "i.setTranslate(7, 8); before + '|' + I('g').getAttribute('transform')"),
              "1,2,5,6|translate(7 8)");
    EXPECT_EQ(page.eval("t.appendItem(I('s').createSVGTransformFromMatrix(I('s').createSVGMatrix().scale(2)));"
                        "var m = t.consolidate().matrix; [m.a, m.d, m.e, m.f, t.numberOfItems].join()"),
              "2,2,7,8,1");
    EXPECT_EQ(page.eval("I('g').setAttribute('transform', 'rotate(30 1 2)'); [t.getItem(0).type, t.getItem(0).angle].join()"), "4,30");
    EXPECT_EQ(page.eval("t.clear(); var e; try { t.getItem(0) } catch (x) { e = x.name } [t.length, t.consolidate(), e].join('|')"),
              "0||IndexSizeError");
    EXPECT_EQ(page.eval("I('c').cx.baseVal.value = 33; [I('c').getAttribute('cx'), I('c').r.baseVal.unitType,"
                        " I('c').r.baseVal.valueInSpecifiedUnits, I('s').viewBox.baseVal.width, I('s').width.baseVal.value,"
                        " I('pg').points.numberOfItems, I('pg').points.getItem(1).y].join('|')"),
              "33|3|2|100|200|2|4");
}

// The lists are indexed, and a point of a list writes its attribute
TEST(Svg, ListsAreIndexed) {
    Page page("<html><body><svg><g id=g transform='translate(5,6) rotate(30)'></g><polygon id=pg points='1,2 3,4'/></svg></body></html>");
    EXPECT_EQ(page.eval("var t = document.getElementById('g').transform.baseVal, p = document.getElementById('pg').points;"
                        "[t[0].type, t[1].angle, typeof t[2], p[0].x, p[1].y].join('|')"),
              "2|30|undefined|1|4");
    EXPECT_EQ(page.eval("p[1].x = 50; document.getElementById('pg').getAttribute('points')"), "1,2 50,4");
}

// Matrices from the engine are the platform's, whatever the page puts in
// the global's place; radii past the range of numbers make no endless arc
TEST(Svg, MeasurementsDoNotDependOnPageGlobals) {
    Page page("<html><body><svg><path id=p d='M0 0 A1e200 1e200 0 0 1 3 4'/></svg></body></html>");
    EXPECT_EQ(page.eval("var P = document.getElementById('p'); window.DOMMatrix = undefined; window.DOMPoint = 7;"
                        "[P.getCTM().a, P.getCTM().inverse().d, P.getPointAtLength(0).x, P.getTotalLength()].join('|')"),
              "1|1|0|5");
}

// ============================================================================
// What app frameworks lean on: events across shadow trees, one record per
// replaced content, forms by name, node constructors, XPath, scheduling
// ============================================================================

TEST(Events, ComposedPathIsWholeAndTheHostIsATarget) {
    Page page("<html><body><section><div id=host></div></section></body></html>");
    page.eval("var log = [], names; var host = document.getElementById('host');"
              "var root = host.attachShadow({ mode: 'open' }); root.innerHTML = '<p><b></b></p>';"
              "host.addEventListener('ping', function (e) {"
              "  log.push(e.eventPhase + ':' + (e.target === host));"
              "  names = e.composedPath().map(function (n) { return n === window ? 'window' : n.nodeName; }).join(); });"
              "document.addEventListener('ping', function (e) { log.push('doc' + e.eventPhase); });"
              "var b = root.querySelector('b');"
              "b.dispatchEvent(new CustomEvent('ping', { bubbles: true, composed: true }));");
    EXPECT_EQ(page.eval("log.join()"), "2:true,doc3");
    EXPECT_EQ(page.eval("names"), "B,P,#document-fragment,DIV,SECTION,BODY,HTML,#document,window");
    // Without bubbles the host still hears it, what is above does not
    page.eval("log = []; b.dispatchEvent(new CustomEvent('ping', { composed: true }));");
    EXPECT_EQ(page.eval("log.join()"), "2:true");
}

// What is in a closed shadow tree is in the path of its own listeners only
TEST(Events, ComposedPathHidesClosedShadowTrees) {
    Page page("<html><body><div id=host></div></body></html>");
    page.eval("var out, inner, host = document.getElementById('host'), root = host.attachShadow({ mode: 'closed' });"
              "var names = function (e) { return e.composedPath().map(function (n) { return n === window ? 'window' : n.nodeName; }).join(); };"
              "root.innerHTML = '<p><b></b></p>';"
              "root.firstChild.addEventListener('ping', function (e) { inner = names(e); });"
              "host.addEventListener('ping', function (e) { out = names(e); });"
              "var ev = new Event('ping', { bubbles: true, composed: true }); root.querySelector('b').dispatchEvent(ev);");
    EXPECT_EQ(page.eval("inner"), "B,P,#document-fragment,DIV,BODY,HTML,#document,window");
    EXPECT_EQ(page.eval("out"), "DIV,BODY,HTML,#document,window");
    EXPECT_EQ(page.eval("ev.composedPath().length"), "0");
}

TEST(MutationObserver, ReplacedContentIsOneRecord) {
    Page page("<html><body><div id=a><i>1</i><b>2</b><u>3</u></div></body></html>");
    page.eval("var seen = [], a = document.getElementById('a');"
              "var tags = function (l) { return Array.prototype.map.call(l, function (n) { return n.nodeName; }).join('+'); };"
              "new MutationObserver(function (rs) { rs.forEach(function (r) {"
              "  seen.push(tags(r.addedNodes) + '/' + tags(r.removedNodes) + '/' + r.previousSibling + '/' + r.nextSibling); }); })"
              ".observe(a, { childList: true });"
              "a.innerHTML = '<p></p><s></s>';");
    EXPECT_EQ(page.eval("seen.join(' ')"), "P+S/I+B+U/null/null");
    page.eval("seen = []; a.replaceChildren('x', document.createElement('em'));");
    EXPECT_EQ(page.eval("seen.join(' ')"), "#text+EM/P+S/null/null");
    page.eval("seen = []; a.textContent = 'y'; a.appendChild(document.createElement('q'));");
    EXPECT_EQ(page.eval("seen.join(' ')"), "#text/#text+EM/null/null Q//[object Text]/null");
}

TEST(Forms, ControlsByIndexAndName) {
    Page page("<html><body><form id=f name=login><input name=email value=e><input type=radio name=r value=1>"
              "<input type=radio name=r value=2 checked><select id=s><option>x<option>y</select></form></body></html>");
    EXPECT_EQ(page.eval("var f = document.getElementById('f');"
                        "[f.email.value, f[0] === f.email, f.r.length, f.r.value, f.s[1].text, typeof f.nothing, typeof f[9],"
                        " f.elements.email === f.email, f.elements['s'].id, f.elements.r.value, f.name,"
                        " document.forms.login === f, Object.keys(f.elements).length].join('|')"),
              "e|true|2|2|y|undefined|undefined|true|s|2|login|true|4");
}

// childNodes, children and getElementsBy...() follow the page: Bing moves the
// nodes of a reply with `while (nodes.length) to.appendChild(nodes[0])`,
// which never ended on a list that kept its nodes
TEST(LiveLists, FollowThePage) {
    Page page("<html><body><div id=to></div></body></html>");
    EXPECT_EQ(page.eval("var box = document.createElement('div'), to = document.getElementById('to');"
                        "box.innerHTML = '<i class=k></i>text<b class=k></b>';"
                        "var nodes = box.childNodes, kids = box.children, k = document.getElementsByClassName('k'), turns = 0;"
                        "while (nodes.length && turns++ < 10) to.appendChild(nodes[0]);"
                        "[turns, nodes.length, kids.length, nodes[0], k.length, to.childNodes.length].join()"),
              "3,0,0,,2,3");
    EXPECT_EQ(page.eval("var b = document.getElementsByTagName('B'), n = document.getElementsByName('x'), seen = [b.length, n.length];"
                        "to.insertAdjacentHTML('beforeend', '<b name=x></b>'); seen.push(b.length, n.length);"
                        "to.lastChild.removeAttribute('name'); b[0].className = ''; seen.push(n.length, k.length);"
                        "to.textContent = ''; seen.push(b.length, to.children.length); seen.join()"),
              "1,0,2,1,0,1,0,0");
}

TEST(LiveLists, AreNodeListsAndCollections) {
    Page page("<html><body><p id=p>a<i id=x></i><b name=y></b></p></body></html>");
    EXPECT_EQ(page.eval("var p = document.getElementById('p'), n = p.childNodes, c = p.children;"
                        "[n === p.childNodes, c === p.children, n instanceof NodeList, n instanceof HTMLCollection,"
                        " c instanceof HTMLCollection, c instanceof NodeList, Array.isArray(n), String(n), String(c)].join()"),
              "true,true,true,false,true,false,false,[object NodeList],[object HTMLCollection]");
    EXPECT_EQ(page.eval("var out = []; n.forEach(function (x, i) { out.push(i + x.nodeName); });"
                        "for (var e of c) out.push(e.tagName); for (var i in c) if (c.hasOwnProperty(i)) out.push(i);"
                        "[out.join(), [...n].length, Array.from(c).length, Array.prototype.slice.call(n, 1).length,"
                        " Array.prototype.map.call(c, function (e) { return e.tagName; }).join('+'), Object.keys(n).join(''),"
                        " 2 in n, 3 in n, c.hasOwnProperty(2), typeof c.forEach].join('|')"),
              "0#text,1I,2B,I,B,0,1|3|2|2|I+B|012|true|false|false|undefined");
    EXPECT_EQ(page.eval("[c.x.tagName, c.y.tagName, c.namedItem('y').tagName, c.item(0).id, c.item(9), typeof c.z, n.x].join()"),
              "I,B,B,x,,undefined,");
    EXPECT_EQ(page.eval("var q = document.querySelectorAll('i'); p.innerHTML = ''; [q.length, q instanceof NodeList, c.length].join()"),
              "1,true,0");
    EXPECT_EQ(page.eval("[document.createElement('form').elements instanceof HTMLFormControlsCollection,"
                        " document.createElement('form').elements instanceof HTMLCollection, [] instanceof NodeList].join()"),
              "true,true,false");
}

// The names a collection answers to are its own properties, not enumerable
TEST(LiveLists, NamesAreOwnProperties) {
    Page page("<html><body><form id=f><input name=email><input name=email><input name=length id=q></form></body></html>");
    EXPECT_EQ(page.eval("var e = document.getElementById('f').elements, d = Object.getOwnPropertyDescriptor(e, 'q'), k = [];"
                        "for (var i in e) if (e.hasOwnProperty(i)) k.push(i);"
                        "['email' in e, 'phone' in e, e.hasOwnProperty('email'), e.hasOwnProperty('phone'), e.hasOwnProperty('length'),"
                        " d.value.tagName, d.enumerable, d.configurable, Object.getOwnPropertyNames(e).join('+'), k.join('+'), e.length].join()"),
              "true,false,true,false,false,INPUT,false,true,0+1+2+email+q,0+1+2,3");
    EXPECT_EQ(page.eval("var n = document.getElementById('f').childNodes; ['q' in n, Object.getOwnPropertyNames(n).join('+')].join()"),
              "false,0+1+2");
}

// select.options changes its select
TEST(LiveLists, OptionsOfASelect) {
    Page page("<html><body><select id=s><option>a<option>b<option>c</select></body></html>");
    EXPECT_EQ(page.eval("var s = document.getElementById('s'), o = s.options, r = [];"
                        "var show = function () { r.push(Array.from(o, function (x) { return x.text; }).join('') + s.length); };"
                        "o[o.length] = new Option('d'); show(); o[0] = new Option('A'); show(); o[1] = null; show();"
                        "o.add(new Option('e')); o.remove(0); show(); o.selectedIndex = 1; r.push(s.selectedIndex);"
                        "o.length = 0; show(); r.join()"),
              "abcd4,Abcd4,Acd3,cde3,1,0");
}

// A control's name hides nothing every object has
TEST(Forms, ElementsKeepTheirObjectMembers) {
    Page page("<html><body><form id=f><input name=constructor><input name=length><input name=filter id=filter></form></body></html>");
    EXPECT_EQ(page.eval("var e = document.getElementById('f').elements;"
                        "[typeof e.constructor, e.length, e.filter.tagName].join('|')"),
              "function|3|INPUT");
}

TEST(Forms, LabelsNumbersAndUrls) {
    Page page("<html><body><form id=f><label for=n id=l>N</label><input id=n type=number min=1 max=10 step=3 value=1>"
              "<label id=w>W<input id=d type=date value=2024-02-29 maxlength=4></label></form></body></html>");
    page.script->setPageUrl("https://a.test/dir/page.html");
    EXPECT_EQ(page.eval("var I = function (i) { return document.getElementById(i); };"
                        "I('f').setAttribute('action', 'go?x=1');"
                        "[I('l').control.id, I('w').control.id, I('n').labels[0].id, I('d').labels.length, I('f').action].join('|')"),
              "n|d|l|1|https://a.test/dir/go?x=1");
    EXPECT_EQ(page.eval("var n = I('n'), r = []; n.stepUp(); r.push(n.value); n.stepUp(5); r.push(n.value); n.valueAsNumber = 5;"
                        "n.stepDown(); r.push(n.value); r.push(I('d').valueAsNumber, I('d').maxLength, n.maxLength);"
                        "I('d').stepUp(); r.push(I('d').value); r.join('|')"),
              "4|10|4|1709164800000|4|-1|2024-03-01");
}

TEST(DomBindings, NodeConstructorsAndDoctype) {
    Page page("<!doctype html><html><body></body></html>");
    EXPECT_EQ(page.eval("var t = new Text('a'), c = new Comment('b'), f = new DocumentFragment();"
                        "f.append(t, c); document.body.appendChild(f);"
                        "[document.body.innerHTML, t instanceof Text, c.constructor === Comment, new Text().data === '',"
                        " document.doctype.name, document.doctype.nodeType].join('|')"),
              "a<!--b-->|true|true|true|html|10");
    // Attribute values are serialized with < and > escaped too
    EXPECT_EQ(page.eval("var d = document.createElement('p'); d.title = 'a>b<\"&'; d.outerHTML"),
              "<p title=\"a&gt;b&lt;&quot;&amp;\"></p>");
}

// Offsets and counts are Web IDL unsigned longs
TEST(DomBindings, CharacterDataOffsetsAreUnsignedLongs) {
    Page page("<html><body></body></html>");
    EXPECT_EQ(page.eval("var t = document.createTextNode('abcd'), r = [t.substringData(NaN, 2), t.substringData(1, -1), t.substringData(1, NaN)];"
                        "[1e300, -1, 5].forEach(function (at) { try { r.push(t.substringData(at, 1)); } catch (e) { r.push(e.name); } });"
                        "t.insertData(undefined, 'x'); r.push(t.data); r.join('|')"),
              "ab|bcd||a|IndexSizeError|IndexSizeError|xabcd");
}

TEST(XPath, SelectsNodesAndComputesValues) {
    Page page("<html><body><ul id=u><li class=a>one</li><li>two <b hx-on:click=x>B</b></li><li>three</li></ul></body></html>");
    page.eval("var ids = function (e, from) { var r = document.evaluate(e, from || document, null, 7, null), o = [];"
              "  for (var i = 0; i < r.snapshotLength; i++) o.push(r.snapshotItem(i).nodeName); return o.join(); };"
              "var val = function (e) { var r = document.evaluate(e, document, null, 0, null);"
              "  return r.resultType === 1 ? r.numberValue : r.resultType === 2 ? r.stringValue : r.booleanValue; };");
    EXPECT_EQ(page.eval("[ids('//li'), ids('/html/body/ul/li[last()]/text()'), ids('//b/ancestor::*'), ids('//li[1]/following-sibling::li[2]'),"
                        " ids('.//b/..', document.getElementById('u')), ids('//b | //ul/@id')].join('|')"),
              "LI,LI,LI|#text|HTML,BODY,UL,LI|LI|LI|id,B");
    EXPECT_EQ(page.eval("[val('count(//li)'), val('1 + 2 * 3 - 4 div 2'), val('string(//li[@class=\"a\"])'), val('//li = \"three\"'),"
                        " val('substring(\"12345\", 2, 3)'), val('not(//zz)'), val('concat(\"a\", 7 mod 4)')].join('|')"),
              "3|5|one|true|234|true|a3");
    EXPECT_EQ(page.eval("var r = new XPathEvaluator().createExpression('.//*[@*[ starts-with(name(), \"hx-on:\") ]]').evaluate(document);"
                        "[r.iterateNext().nodeName, r.iterateNext()].join('|') + (function () {"
                        "  try { document.evaluate('//li[', document); } catch (e) { return '|' + e.name; } })()"),
              "B||SyntaxError");
}

// More nodes than are sorted one against another
TEST(XPath, LongResultsAreInDocumentOrder) {
    Page page("<html><body><div id=r></div></body></html>");
    page.eval("var h = ''; for (var i = 0; i < 100; i++) h += '<p id=p' + i + '><i></i><b></b></p>';"
              "document.getElementById('r').innerHTML = h;"
              "var get = function (e) { var r = document.evaluate(e, document, null, 7, null), o = [];"
              "  for (var i = 0; i < r.snapshotLength; i++) o.push(r.snapshotItem(i)); return o; };");
    EXPECT_EQ(page.eval("var both = get('//b | //i'), ids = get('//p/@id');"
                        "[both.length, both.every(function (n, i) { return n.nodeName === (i % 2 ? 'B' : 'I') && n.parentNode.id === 'p' + (i >> 1); }),"
                        " ids.length, ids.every(function (a, i) { return a.value === 'p' + i; })].join('|')"),
              "200|true|100|true");
}

TEST(WindowInterfaces, ObjectsHaveTheirInterfacesAndHandlersExist) {
    Page page("<html><body></body></html>");
    EXPECT_EQ(page.eval("[history instanceof History, location instanceof Location, navigator instanceof Navigator,"
                        " performance instanceof Performance, 'onpopstate' in window, window.onerror === null, typeof window.focus,"
                        " navigator.languages[0], new StorageEvent('storage', { key: 'k' }).key, CSSRule.MEDIA_RULE, visualViewport.scale].join('|')"),
              "true|true|true|true|true|true|function|en-US|k|4|1");
    // Routers and analytics wrap pushState, on the object or the interface
    EXPECT_EQ(page.eval("var n = 0, push = History.prototype.pushState;"
                        "History.prototype.pushState = function () { n++; return push.apply(this, arguments); };"
                        "history.pushState(1, ''); var own = history.pushState;"
                        "history.pushState = function () { n += 10; return own.apply(this, arguments); };"
                        "history.pushState(2, ''); n + ' ' + history.state"),
              "12 2");
}

TEST(WindowInterfaces, SchedulerRunsByPriority) {
    Page page("<html><body></body></html>");
    page.eval("var order = [];"
              "scheduler.postTask(function () { order.push('background'); }, { priority: 'background' });"
              "scheduler.postTask(function () { order.push('visible'); return 7; }).then(function (v) { order.push(v); });"
              "scheduler.postTask(function () { order.push('blocking'); }, { priority: 'user-blocking' });"
              "var ac = new AbortController();"
              "scheduler.postTask(function () { order.push('never'); }, { signal: ac.signal }).catch(function (e) { order.push(e.name); });"
              "ac.abort();");
    for (int i = 0; i < 3; ++i) page.script->processTimers();
    EXPECT_EQ(page.eval("order.join()"), "AbortError,blocking,visible,7,background");
}

TEST(WindowInterfaces, ReportErrorIsSynchronous) {
    Page page("<html><body></body></html>");
    EXPECT_EQ(page.eval("var seen = []; window.onerror = function (m, f, l, c, e) { seen.push(e.message); return true; };"
                        "reportError(new Error('told')); seen.push('after'); seen.join()"),
              "told,after");
}

TEST(History, StateIsACloneAndScrollRestorationIsKept) {
    LocationPage page("https://app.test/a?x=1#one");
    EXPECT_EQ(page.eval("var s = { n: 1 }; history.pushState(s, ''); s.n = 2; var first = history.scrollRestoration;"
                        "history.scrollRestoration = 'manual'; history.scrollRestoration = 'bogus'; var threw = '';"
                        "try { history.pushState(function () {}, ''); } catch (e) { threw = e.name; }"
                        "[history.state.n, first, history.scrollRestoration, threw, history.length].join('|')"),
              "1|auto|manual|DataCloneError|2");
    // hashchange only when nothing but the fragment differs
    page.eval("var hashes = 0; window.addEventListener('hashchange', function () { hashes++; });"
              "history.pushState(null, '', '/a?x=2#two'); history.back();");
    page.script->processTimers();
    EXPECT_EQ(page.eval("location.href + ' ' + hashes"), "https://app.test/a?x=1#one 0");
}

TEST(Url, FileUrlsKeepTheirPath) {
    Page page("<html><body></body></html>");
    EXPECT_EQ(page.eval("[new URL('file:///tmp/a/b.html').href, new URL('file:///tmp/a').host, new URL('../c', 'file:///tmp/a/b').href,"
                        " new URL('file://localhost/x').href, new URL('https:////h.test/p').href].join('|')"),
              "file:///tmp/a/b.html||file:///tmp/c|file:///x|https://h.test/p");
}

TEST(Modules, ImportsFromBlobAndDataUrls) {
    Page page("<html><body></body></html>");
    page.eval("var got = [];"
              "var u = URL.createObjectURL(new Blob(['export const v = 5'], { type: 'text/javascript' }));"
              "import(u).then(function (m) { got.push(m.v); }, function (e) { got.push(e.name); });"
              "import('data:text/javascript,export default 6').then(function (m) { got.push(m.default); }, function (e) { got.push(e.name); });");
    for (int i = 0; i < 3; ++i) page.script->processTimers();
    EXPECT_EQ(page.eval("got.sort().join()"), "5,6");
}

// ---------------------------------------------------------------------------
// Selectors that are none, ranges, node iterators, window members
// (expected values from Chrome)
// ---------------------------------------------------------------------------

TEST(DomBindings, InvalidSelectorsThrowSyntaxError) {
    Page page(kPage);
    EXPECT_EQ(page.eval("function err(f) { try { f(); return 'ok'; } catch (e) { return e.name; } }"
                        "[function () { document.querySelector('p:first'); }, function () { document.querySelectorAll('p:eq(0)'); },"
                        " function () { document.body.matches(':jq'); }, function () { document.body.closest('p['); },"
                        " function () { document.body.closest('p[x'); },"
                        " function () { document.createDocumentFragment().querySelector(''); },"
                        " function () { document.querySelector('#1a'); }, function () { document.querySelector('#\\\\31 a'); }].map(err).join()"),
              "SyntaxError,SyntaxError,SyntaxError,SyntaxError,ok,SyntaxError,SyntaxError,ok");
    EXPECT_EQ(page.eval("[CSS.supports('selector(:is(*,:nope))'), CSS.supports('selector(:is(*,p))'),"
                        " document.querySelectorAll(':is(p,:nope)').length].join()"), "false,true,2");
}

TEST(DomBindings, RangesReadAndChangeTheTree) {
    Page page(kPage);
    EXPECT_EQ(page.eval("var f = document.getElementById('first').firstChild, s = document.getElementById('second').firstChild;"
                        "var r = document.createRange(); r.setStart(f, 1); r.setEnd(s, 2);"
                        "[r.toString(), r.commonAncestorContainer.id, r.comparePoint(f, 0), r.isPointInRange(s, 1),"
                        " r.intersectsNode(document.getElementById('list'))].join('|')"),
              "netw|root|-1|true|false");
    EXPECT_EQ(page.eval("var d = document.createElement('div'); d.appendChild(r.cloneContents()); d.innerHTML"),
              "<p id=\"first\">ne</p><p id=\"second\" class=\"note\">tw</p>");
    EXPECT_EQ(page.eval("r.deleteContents(); [document.getElementById('root').innerHTML, r.startContainer.id, r.startOffset, r.collapsed].join('|')"),
              "<p id=\"first\">o</p><p id=\"second\" class=\"note\">o</p>|root|1|true");
    EXPECT_EQ(page.eval("var list = document.getElementById('list'), l = list.firstChild.firstChild; r = new Range();"
                        "r.selectNode(l); r.surroundContents(document.createElement('b')); list.innerHTML"),
              "<li><b>a</b></li><li class=\"x\">b</li>");
    EXPECT_EQ(page.eval("var sel = getSelection(); sel.setBaseAndExtent(list, 2, list, 0);"
                        "[sel.anchorOffset, sel.focusOffset, sel.type].join()"), "2,0,Range");
    EXPECT_EQ(page.eval("try { sel.getRangeAt(-1); } catch (e) { e.name }"), "IndexSizeError");
    // An end that left the tree does not make the range throw
    EXPECT_EQ(page.eval("var n = document.createElement('p'); n.textContent = 'gone'; list.appendChild(n); var g = new Range();"
                        "g.setStart(list, 0); g.setEnd(n.firstChild, 2); n.remove(); g.cloneContents(); [typeof g.toString(), g.intersectsNode(document.body)].join()"),
              "string,true");
    EXPECT_EQ(page.eval("function err(f) { try { f(); return 'ok'; } catch (e) { return e.name; } }"
                        "[err(function () { r.setStart(l, 9); }), err(function () { new Range().setStartBefore(document); }),"
                        " new StaticRange({startContainer: l, startOffset: 0, endContainer: l, endOffset: 1}).collapsed,"
                        " r instanceof AbstractRange].join()"),
              "IndexSizeError,InvalidNodeTypeError,false,true");
}

TEST(DomBindings, NodeIteratorGoesOnWhenItsNodeIsRemoved) {
    Page page("<html><body><ul id='list'><li><b>a</b></li><li class='x'>b</li></ul></body></html>");
    EXPECT_EQ(page.eval("var it = document.createNodeIterator(document.getElementById('list'), NodeFilter.SHOW_ELEMENT);"
                        "var l = [it.pointerBeforeReferenceNode], n;"
                        "while ((n = it.nextNode())) { l.push(n.localName); if (n.localName === 'b') n.remove(); }"
                        "l.push(it.referenceNode.className, it.previousNode().localName, it instanceof NodeIterator); l.join()"),
              "true,ul,li,b,li,x,li,true");
}

TEST(DomBindings, WindowMembersScriptsReadAndWrite) {
    Page page(kPage);
    EXPECT_EQ(page.eval("(function () { 'use strict'; status = 5; var r = [status, String(external), clientInformation === navigator,"
                        " menubar.visible, locationbar instanceof BarProp]; toolbar = 1; r.push(toolbar); return r.join(); })()"),
              "5,[object External],true,true,true,1");
    // window.event: the event whose listener runs, the outer one again after a nested dispatch
    EXPECT_EQ(page.eval("var l = [], b = document.body;"
                        "b.addEventListener('in', function () { l.push(window.event.type); });"
                        "b.addEventListener('out', function (e) { l.push(window.event === e); b.dispatchEvent(new Event('in')); l.push(window.event === e); });"
                        "b.dispatchEvent(new Event('out')); l.push(typeof window.event); l.join()"),
              "true,in,true,undefined");
    EXPECT_EQ(page.eval("new ClipboardEvent('copy').clipboardData"), "null");
}

// What the browser's own scripts and native code hand each other is not the page's to call
TEST(WindowInterfaces, BrowserInternalsAreOutOfAPagesReach) {
    Page page(kPage);
    page.script->setPageUrl("https://example.com/");
    const std::string internals =
        "['__zepraDefineGlobal', '__zepraReportThrown', '__zepraPostTask', '__zepraSendBeacon', '__zepraWorkerCreate',"
        " '__zepraWebSocketOpen', '__zepraPlatform', '__zepraIdbBackend', '__zepraMedia', '__zepraPageUrl', '__zepraDocument',"
        " '__zepraBlobRegistry', '__zepraPendingCallbacks__', '__zepraDeliverObservations', 'Generator']";
    EXPECT_EQ(page.eval("Object.getOwnPropertyNames(window).filter(function (k) { return /zepra|__|^ /i.test(k); }).join()"), "");
    EXPECT_EQ(page.eval(internals + ".filter(function (k) { return k in window || eval('typeof ' + k) !== 'undefined' ||"
                        " Function('return typeof ' + k)() !== 'undefined'; }).join()"), "");
    EXPECT_EQ(page.eval("[' modules', ' import()', ' workers', ' webSockets', ' eventSources'].filter(function (k) { return k in window; }).join()"), "");
    EXPECT_EQ(page.eval("[document.implementation.__zepraParseHTML, ShadowRoot.prototype.__zepraSetAdoptedStyles].join()"), ",");
    // A page's variables of those names are its own, and change nothing of the browser's
    EXPECT_EQ(page.eval("var __zepraPageUrl = 'https://evil.test/', __zepraBlobRegistry = {}, said = '';"
                        "window.__zepraResponseBody = window.__zepraReportThrown = function () { said = 'mine'; };"
                        "var body = new Response('hi').body;"
                        "[__zepraPageUrl, document.URL, body instanceof ReadableStream, said,"
                        " URL.createObjectURL(new Blob(['x'])).slice(0, 5)].join()"),
              "https://evil.test/,https://example.com/,true,,blob:");
    // What used them still works
    EXPECT_EQ(page.eval("var made = new DOMParser().parseFromString('<p id=q>hey</p>', 'text/html');"
                        "var host = document.createElement('div'), root = host.attachShadow({ mode: 'open' }), sheet = new CSSStyleSheet();"
                        "sheet.replaceSync('p { color: red }'); root.adoptedStyleSheets = [sheet]; root.adoptedStyleSheets.push(new CSSStyleSheet());"
                        "[made.getElementById('q').textContent, root.adoptedStyleSheets.length, root.childNodes.length].join()"),
              "hey,2,0");
}

// core-js, lodash and Zone.js ask whether a function is the browser's by its text
TEST(WindowInterfaces, BuiltInFunctionsWrittenInScriptReadAsNativeCode) {
    Page page(kPage);
    EXPECT_EQ(page.eval("[performance.mark, URL, fetch, navigator.sendBeacon, Element.prototype.animate, PerformanceObserver,"
                        " Object.getOwnPropertyDescriptor(Navigator.prototype, 'userAgent').get].filter(function (f) {"
                        "  return !/\\{\\s*\\[native code\\]\\s*\\}\\s*$/.test(Function.prototype.toString.call(f)); }).length"), "0");
    EXPECT_EQ(page.eval("String(function own(a) { return a; })"), "function own(a) { return a; }");
}

// Navigation Timing: times count from the navigation, not from when the page's scripts were made
TEST(DomBindings, PageTimesCountFromTheNavigation) {
    const auto steady = [] {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    HTMLParser parser;
    auto doc = parser.parse(kPage);
    ScriptContext script;
    NavigationTiming timing;
    timing.navigationStart = steady() - 1000;
    timing.fetchStart = timing.domainLookupStart = timing.domainLookupEnd = timing.connectStart = timing.navigationStart + 10;
    timing.connectEnd = timing.requestStart = timing.navigationStart + 40;
    timing.responseStart = timing.navigationStart + 300;
    timing.responseEnd = timing.navigationStart + 400;
    timing.reload = true;
    timing.status = 200;
    timing.bodySize = 1234;
    script.setNavigationTiming(timing);
    script.initialize(doc.get());
    script.setPageUrl("https://example.com/a?utm=x#top");
    const auto eval = [&](const std::string& code) {
        ScriptResult r = script.evaluate(code, "test.js");
        return r.success ? r.value : r.error;
    };
    // The entry keeps the address that was loaded; observers get it once the load is over
    EXPECT_EQ(eval("history.replaceState(null, '', '/a'); var seen = [];"
                   "new PerformanceObserver(function (l) { l.getEntries().forEach(function (e) { seen.push('typed:' + (e.duration > 0)); }); })"
                   ".observe({ type: 'navigation', buffered: true });"
                   "new PerformanceObserver(function (l) { l.getEntries().forEach(function (e) { seen.push('types:' + (e.duration > 0)); }); })"
                   ".observe({ entryTypes: ['navigation'] });"
                   "document.URL + ' ' + performance.getEntriesByType('navigation')[0].name"),
              "https://example.com/a https://example.com/a?utm=x");
    // A step that has not happened is no time to measure from
    EXPECT_EQ(eval("try { performance.measure('m', 'navigationStart', 'loadEventEnd'); 'measured' } catch (e) { e.name }"), "InvalidAccessError");
    EXPECT_EQ(eval("Math.round(performance.measure('m', 'navigationStart', 'responseEnd').duration / 10)"), "40");
    for (int i = 0; i < 5; ++i) script.processTimers();
    EXPECT_EQ(eval("seen.join()"), "");
    EXPECT_EQ(eval("var t = performance.timing, n = performance.getEntriesByType('navigation')[0], now = performance.now();"
                   "[now >= 1000 && now < 60000, Math.abs(performance.timeOrigin + now - Date.now()) < 50,"
                   " t.navigationStart === Math.floor(performance.timeOrigin), Math.round(n.responseStart), Math.round(n.responseEnd),"
                   " Math.abs(t.responseStart - t.navigationStart - 300) <= 1, t.domInteractive, t.loadEventEnd, t.secureConnectionStart,"
                   " n.type, performance.navigation.type, n.responseStatus, n.decodedBodySize, n.duration].join()"),
              "true,true,true,300,400,true,0,0,0,reload,1,200,1234,0");
    script.fireDOMContentLoaded();
    script.fireLoadEvent();
    EXPECT_EQ(eval("[n.domLoading === undefined, n.domInteractive >= 1000, n.domContentLoadedEventStart >= n.domInteractive,"
                   " n.domComplete >= n.domContentLoadedEventEnd, n.loadEventEnd >= n.loadEventStart, n.duration === n.loadEventEnd,"
                   " t.loadEventEnd >= t.domComplete, n instanceof PerformanceNavigationTiming, String(t), 'loadTimes' in performance,"
                   " typeof JSON.parse(JSON.stringify(performance)).timing.navigationStart].join()"),
              "true,true,true,true,true,true,true,true,[object PerformanceTiming],false,number");
    for (int i = 0; i < 50 && eval("seen.length") != "2"; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        script.processTimers();
    }
    EXPECT_EQ(eval("seen.join()"), "typed:true,types:true");
    // Writing the document anew is no new load
    EXPECT_EQ(eval("var was = [t.domInteractive, t.domComplete, t.loadEventEnd].join(); document.open(); document.write('<p>x'); document.close(); was"
                   " === [t.domInteractive, t.domComplete, t.loadEventEnd].join()"), "true");
    // An event's time is on the same clock
    EXPECT_EQ(eval("var before = performance.now(), at = new Event('x').timeStamp; at >= before && at <= performance.now()"), "true");
    // Marks may be set at a time of the load
    EXPECT_EQ(eval("performance.mark('r', { startTime: t.responseStart - t.navigationStart }).startTime >= 299"), "true");
}

// A tab opened in the background and shown later has not been loading all that time
TEST(DomBindings, APageShownLaterKeepsItsLoadsLength) {
    NavigationTiming timing;
    timing.navigationStart = 1000;
    timing.requestStart = 1100;
    timing.responseEnd = 1300;
    timing.shift(600000);
    EXPECT_EQ(timing.navigationStart, 601000);
    EXPECT_EQ(timing.requestStart, 601100);
    EXPECT_EQ(timing.responseEnd, 601300);
    EXPECT_EQ(timing.secureConnectionStart, 0);   // did not happen, and still has not
}

// WebIDL: members are the interface's; the object itself has none
TEST(WindowInterfaces, NavigatorPerformanceAndCryptoMembersAreOnThePrototype) {
    Page page(kPage);
    page.script->setPageUrl("https://example.com/");
    EXPECT_EQ(page.eval("[Object.getOwnPropertyNames(navigator).join(), Object.getOwnPropertyNames(performance).join(),"
                        " Object.getOwnPropertyNames(crypto).join()].join('|')"), "||");
    EXPECT_EQ(page.eval("var d = Object.getOwnPropertyDescriptor(Navigator.prototype, 'userAgent'), e;"
                        "try { Navigator.prototype.userAgent; } catch (x) { e = x.name; }"
                        "[typeof d.get, d.set, d.enumerable, e, d.get.call(navigator) === navigator.userAgent, d.get.name,"
                        " Object.prototype.toString.call(navigator), String(crypto), String(screen), String(new XMLHttpRequest)].join('|')"),
              "function||true|TypeError|true|get userAgent|[object Navigator]|[object Crypto]|[object Screen]|[object XMLHttpRequest]");
    EXPECT_EQ(page.eval("[navigator.hardwareConcurrency >= 1, navigator.languages.join('+'), typeof navigator.sendBeacon, typeof navigator.locks,"
                        " navigator.onLine, crypto.getRandomValues(new Uint8Array(4)).length, crypto.randomUUID().length, typeof crypto.subtle,"
                        " performance.now() > 0].join()"),
              "true,en-US+en,function,object,true,4,36,object,true");
}

TEST(DomBindings, UserTimingKeepsMarksAndMeasures) {
    Page page(kPage);
    EXPECT_EQ(page.eval("performance.mark('a', {startTime: 5, detail: 1}); performance.mark('b', {startTime: 9});"
                        "var m = performance.measure('m', 'a', 'b'), m3 = performance.measure('m3', {end: 'b', duration: 3});"
                        "[m.startTime, m.duration, m3.startTime, m instanceof PerformanceMeasure, m instanceof PerformanceEntry,"
                        " performance.getEntriesByType('mark').map(function (e) { return e.name; }).join('+'),"
                        " performance.getEntriesByName('m').length].join()"),
              "5,4,6,true,true,a+b,1");
    EXPECT_EQ(page.eval("var e1; try { performance.measure('z', 'nope'); } catch (e) { e1 = e.name; }"
                        "performance.clearMarks('a'); e1 + performance.getEntriesByType('mark').length"), "SyntaxError1");
}

// Empty options count as none; an end mark is refused only beside a member
TEST(DomBindings, MeasureTakesEmptyOptions) {
    Page page(kPage);
    page.eval("performance.mark('b', {startTime: 9});"
              "function m() { try { var e = performance.measure.apply(performance, ['a'].concat([].slice.call(arguments)));"
              " return e.startTime + '+' + (e.duration === 9 ? 9 : 'now'); } catch (e) { return e.name; } }");
    EXPECT_EQ(page.eval("[m({}, 'b'), m({x: 1}, 'b'), m({start: undefined}, 'b'), m(function () {}, 'b'), m(null, 'b'), m(undefined, 'b')].join()"),
              "0+9,0+9,0+9,0+9,0+9,0+9");
    EXPECT_EQ(page.eval("[m({x: 1}), m({}), m({end: 'b'})].join()"), "0+now,0+now,0+9");
    EXPECT_EQ(page.eval("[m({start: 0}, 'b'), m({detail: 1}), m({duration: 1}), m({start: 0, end: 'b', duration: 1})].join()"),
              "TypeError,TypeError,TypeError,TypeError");
}

TEST(DomBindings, NavigatorPluginsAndMimeTypesAreEmptyLists) {
    Page page(kPage);
    EXPECT_EQ(page.eval("var p = navigator.plugins, t = navigator.mimeTypes;"
                        "[String(p), String(t), p.length, t.length, p.item(0), t.namedItem('x'), p.refresh(), [...p].length,"
                        " p === navigator.plugins, t instanceof MimeTypeArray, 'plugins' in Navigator.prototype].join('|')"),
              "[object PluginArray]|[object MimeTypeArray]|0|0||||0|true|true|true");
    EXPECT_EQ(page.eval("[function () { p.item(); }, function () { new PluginArray(); }, function () { new Plugin(); }, function () { new MimeType(); }]"
                        ".map(function (f) { try { f(); return 'ok'; } catch (e) { return e.name; } }).join()"),
              "TypeError,TypeError,TypeError,TypeError");
}

// The body's style comes from the parser alone: a later <body> tag adds its
// attributes, and one inside an attribute is only text
TEST(DomBindings, ALateBodyTagKeepsItsStyle) {
    Page late("<p>text</p><body style='color: red'>");
    EXPECT_EQ(late.eval("document.body.getAttribute('style')"), "color: red");
    Page text("<iframe srcdoc=\"<body style='color: red'>\"></iframe>");
    EXPECT_EQ(text.eval("document.body.hasAttribute('style')"), "false");
}

// document.documentElement.innerHTML always leaves a head and a body
TEST(DomBindings, TheContentOfHtmlHasAHeadAndABody) {
    Page page(kPage);
    page.eval("var x = document.implementation.createHTMLDocument(''); function put(h) { x.documentElement.innerHTML = h; return x.documentElement.outerHTML; }");
    EXPECT_EQ(page.eval("put('')"), "<html><head></head><body></body></html>");
    EXPECT_EQ(page.eval("put('<body class=a><p>1</p></body>')"), "<html><head></head><body class=\"a\"><p>1</p></body></html>");
    EXPECT_EQ(page.eval("put('<i>1</i>')"), "<html><head></head><body><i>1</i></body></html>");
    EXPECT_EQ(page.eval("put('<head><title>t</title></head>x')"), "<html><head><title>t</title></head><body>x</body></html>");
}

TEST(DomBindings, BlankFramesHaveADocument) {
    Page page("<html><body><iframe id='a'></iframe><iframe id='b' srcdoc='<p>hi</p>'></iframe>"
              "<iframe id='s' sandbox srcdoc='<p>hi</p>'></iframe><iframe id='t' sandbox='allow-same-origin' srcdoc='<p>hi</p>'></iframe></body></html>");
    EXPECT_EQ(page.eval("var a = document.getElementById('a'), d = a.contentDocument;"
                        "[a.contentWindow.document === d, a.contentWindow.parent === window, d.defaultView === a.contentWindow,"
                        " d.body.innerHTML === '', document.createElement('iframe').contentWindow].join()"),
              "true,true,true,true,");
    EXPECT_EQ(page.eval("d.open(); d.write('<b id=q>x'); d.write('</b>y'); d.close(); d.getElementById('q').textContent + d.body.innerHTML"),
              "x<b id=\"q\">x</b>y");
    EXPECT_EQ(page.eval("document.getElementById('b').contentDocument.body.innerHTML"), "<p>hi</p>");
    // javascript:false is a blank frame; a sandboxed one is of another origin
    EXPECT_EQ(page.eval("var c = document.createElement('iframe'); c.src = 'javascript:false'; document.body.appendChild(c); c.contentDocument.body.innerHTML"), "");
    EXPECT_EQ(page.eval("var b = document.getElementById('s'), none = b.contentDocument === null;"
                        "try { b.contentWindow.document; } catch (e) { none + e.name }"), "trueSecurityError");
    EXPECT_EQ(page.eval("document.getElementById('t').contentDocument.body.innerHTML"), "<p>hi</p>");
}

// Script catches what the page's own DOMException class is, with its code
TEST(DomBindings, DomErrorsAreDomExceptions) {
    Page page("<body><p id=p></p></body>");
    const std::string caught = "var how = function (f) { try { f(); return 'nothing'; } catch (e) {"
                               " return [e instanceof DOMException, e.name, e.code].join(); } }; ";
    EXPECT_EQ(page.eval(caught + "how(function () { p.appendChild(document.documentElement); })"), "true,HierarchyRequestError,3");
    EXPECT_EQ(page.eval(caught + "how(function () { document.querySelector('p['); })"), "true,SyntaxError,12");
    EXPECT_EQ(page.eval(caught + "how(function () { atob('%'); })"), "true,InvalidCharacterError,5");
    EXPECT_EQ(page.eval(caught + "how(function () { location.assign('https://['); })"), "true,SyntaxError,12");
    // The language's own errors stay what they are
    EXPECT_EQ(page.eval("try { JSON.parse('{'); } catch (e) { [e instanceof SyntaxError, e instanceof DOMException].join() }"), "true,false");
}

TEST(DomBindings, AClickOfAScriptFollowsALink) {
    Page page("<body><a id=a href='/next?q' target=side><b id=b>x</b></a><a id=none>y</a>"
              "<a id=file href=/f download>z</a><a id=around href=/no><input id=box type=checkbox></a></body>");
    std::vector<std::string> followed;
    page.script->setLinkHandler([&](const std::string& href, const std::string& target, const std::optional<std::string>& download) {
        followed.push_back(href + "|" + target + (download ? "|download" + *download : ""));
    });
    page.eval("a.click(); b.click(); none.click(); file.click(); file.download = 'my file.txt'; file.click(); box.click();");
    EXPECT_EQ(followed, (std::vector<std::string>{"/next?q|side", "/next?q|side", "/f||download", "/f||downloadmy file.txt"}));
    followed.clear();
    page.eval("b.dispatchEvent(new MouseEvent('click', {bubbles: true, cancelable: true})); b.dispatchEvent(new Event('click'));");
    EXPECT_EQ(followed, (std::vector<std::string>{"/next?q|side"}));
    followed.clear();
    page.eval("a.addEventListener('click', function (e) { e.preventDefault(); }); b.click();");
    EXPECT_TRUE(followed.empty());
    followed.clear();
    // Nothing goes out at a disabled control; a click that does not bubble stays where it is
    page.eval("var d = document.createElement('div'); document.body.appendChild(d);"
              "d.innerHTML = '<a href=/off><button type=button id=off disabled>x</button></a><a href=/stay><i id=i>x</i></a>"
              "<a href=/lone><button id=lone>x</button></a><div id=card><a id=inner href=/card>x</a></div>';"
              "off.click(); i.dispatchEvent(new MouseEvent('click'));");
    EXPECT_TRUE(followed.empty());
    // A button without a form does nothing itself; a card that clicks its own link asks once
    page.eval("lone.click(); card.onclick = function () { inner.click(); }; inner.click();");
    EXPECT_EQ(followed, (std::vector<std::string>{"/lone|", "/card|"}));
    followed.clear();
    // Outside of the document an <a> works, and hears its click; one of a document that is not shown does not
    page.eval("var out = document.createElement('a'), heard = 0; out.href = '/out'; out.onclick = function (e) { heard++; }; out.click();"
              "var no = document.createElement('a'); no.href = '/no'; no.addEventListener('click', function (e) { e.preventDefault(); }); no.click();"
              "var other = document.implementation.createHTMLDocument(''); other.body.innerHTML = '<a href=/other>x</a>'; other.querySelector('a').click();"
              "var t = document.createElement('template'); t.innerHTML = '<a href=/inert>x</a>'; t.content.firstChild.click();");
    EXPECT_EQ(followed, (std::vector<std::string>{"/out|"}));
    EXPECT_EQ(page.eval("heard"), "1");
    followed.clear();
    // Through shadow trees and slots
    page.eval("var h = document.createElement('div'); a2 = document.createElement('a'); a2.href = '/host'; a2.appendChild(h); document.body.appendChild(a2);"
              "h.attachShadow({mode: 'open'}).innerHTML = '<b>x</b>'; h.shadowRoot.firstChild.click();"
              "var s = document.createElement('div'); s.innerHTML = '<i>x</i>'; document.body.appendChild(s);"
              "s.attachShadow({mode: 'open'}).innerHTML = '<a href=/slot><slot></slot></a>'; s.firstChild.click();");
    EXPECT_EQ(followed, (std::vector<std::string>{"/host|", "/slot|"}));
}

TEST(DomBindings, DomExceptionsAreTheRealmsOwn) {
    Page page("<body></body>");
    EXPECT_EQ(page.eval("try { document.body.classList.add(''); } catch (e) { [e instanceof DOMException, e.code].join() }"), "true,12");
    EXPECT_EQ(page.eval("try { document.body.removeChild(document.head); } catch (e) { var c = structuredClone(e);"
                        " [c instanceof DOMException, c instanceof Error, c.name, c.code].join() }"), "true,true,NotFoundError,8");
    EXPECT_EQ(page.eval("try { getComputedStyle(document.body).cssText = 'color:red'; } catch (e) { e.code }"), "7");
    EXPECT_EQ(page.eval("[DOMException.INUSE_ATTRIBUTE_ERR, DOMException.URL_MISMATCH_ERR, DOMException.NOT_FOUND_ERR].join()"), "10,21,8");
    EXPECT_EQ(page.eval("window.DOMException = function () {}; try { document.body.removeChild(document.head); } catch (e) { e.name }"),
              "NotFoundError");
}

TEST(DomBindings, UiEventsHaveAView) {
    Page page("<body><input id=f></body>");
    EXPECT_EQ(page.eval("[new UIEvent('x').view, new KeyboardEvent('x').view, new FocusEvent('x').view].every(function (v) { return v === null; })"),
              "true");
    EXPECT_EQ(page.eval("var v; f.onfocus = function (e) { v = e.view; }; f.focus(); v === window"), "true");
}

TEST(DomBindings, DocumentsThatAreNotShownHaveScriptingOff) {
    Page page("<body></body>");
    EXPECT_EQ(page.eval("var d = document.implementation.createHTMLDocument(''); d.body.innerHTML = '<noscript><p id=x>hi</p></noscript>';"
                        " d.getElementById('x').textContent"), "hi");
}

TEST(DomBindings, PortsOfOnePageCloneWhatTheySend) {
    Page page("<body></body>");
    page.eval("var a = new MessageChannel(), b = new MessageChannel(), got = [], buf = new ArrayBuffer(8);"
              "a.port2.onmessage = function (e) { got.push(e.data.n, e.data.p === e.ports[0], e.data.buf ? e.data.buf.byteLength : 0); };"
              "var m = {p: b.port2, n: 1}; a.port1.postMessage(m, [b.port2]); m.n = 2;"
              "var c = new MessageChannel(); a.port1.postMessage({p: c.port2, n: 3, buf: buf}, [c.port2, buf]);"
              "var refused; try { a.port1.postMessage({p: new MessageChannel().port1}); } catch (e) { refused = e.name; }");
    for (int i = 0; i < 5; ++i) page.script->processTimers();
    EXPECT_EQ(page.eval("got.join() + refused + buf.byteLength"), "1,true,0,3,true,8DataCloneError0");
    // A port that was sent is gone for the sender, and works for the receiver
    page.eval("var d = new MessageChannel(), had, answer; a.port2.onmessage = function (e) { had = e.ports[0]; had.postMessage('yes'); };"
              "d.port1.onmessage = function (e) { answer = e.data; }; a.port1.postMessage(0, [d.port2]);"
              "var twice; try { a.port1.postMessage(0, [d.port2]); } catch (e) { twice = e.name; } d.port2.postMessage('no');");
    for (int i = 0; i < 5; ++i) page.script->processTimers();
    EXPECT_EQ(page.eval("[had !== d.port2, answer, twice, String(had)].join()"), "true,yes,DataCloneError,[object MessagePort]");
}
