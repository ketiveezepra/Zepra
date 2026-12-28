// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * webcore_user_input_tests.cpp - Keys, typing, focus and forms on the live
 * DOM: the live value and checkedness of controls, form data, keydown /
 * keypress / beforeinput / input / keyup, focus / blur / change, click
 * activation (checkboxes, labels, submit and reset buttons), implicit
 * submission, and the DOM key values the browser maps platform keys to.
 * No window.
 */

#include <gtest/gtest.h>

#include "browser/dom.hpp"
#include "css/css_engine.hpp"
#include "dom/focus_navigation.hpp"
#include "dom/form_controls.hpp"
#include "html/html_parser.hpp"
#include "scripting/dom_bindings.hpp"
#include "scripting/script_context.hpp"
#include "page_keys.hpp"
#include "select_popup.hpp"

#include <memory>
#include <string>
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
    std::vector<FormSubmission> submissions;

    explicit Page(const std::string& html) {
        // Focus, hover and press are process-wide: a test's freed elements
        // must not look focused to the next test's document (an allocator
        // can hand the same address to one of its elements)
        interactionState() = {};
        HTMLParser parser;
        doc = parser.parse(html);
        script = std::make_unique<ScriptContext>();
        script->setConsoleHandler([this](const std::string& level, const std::string& message) {
            console.push_back(level + ": " + message);
        });
        script->initialize(doc.get());
        script->setSubmitHandler([this](const FormSubmission& s) { submissions.push_back(s); });
    }

    std::string eval(const std::string& code) {
        ScriptResult r = script->evaluate(code, "test.js");
        EXPECT_TRUE(r.success) << r.error << "\n  in: " << code;
        return r.success ? r.value : "<error: " + r.error + ">";
    }

    DOMElement* byId(const std::string& id) { return doc->getElementById(id); }

    ~Page() { interactionState() = {}; }
};

KeyEventInit key(const std::string& k, const std::string& code, int keyCode) {
    KeyEventInit init;
    init.key = k;
    init.code = code;
    init.keyCode = keyCode;
    return init;
}

KeyResult typeKey(Page& page, char c) {
    std::string s(1, c);
    std::string upper(1, static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    return page.script->keyDown(key(s, "Key" + upper, upper[0]), s);
}

const char* kForm = R"(<!DOCTYPE html><html><body>
<form id="f" action="/search?old=1#top">
  <input id="q" name="q" value="start">
  <input id="lang" name="lang" type="hidden" value="en">
  <input id="cb" name="safe" type="checkbox">
  <input id="r1" name="size" type="radio" value="s" checked>
  <input id="r2" name="size" type="radio" value="l">
  <input id="off" name="off" value="x" disabled>
  <textarea id="t" name="note">a</textarea>
  <select id="sel" name="sort"><option value="new">New</option><option selected>Top</option></select>
  <button id="go" name="go" value="1">Go</button>
  <button id="clear" type="reset">Clear</button>
  <label id="cblabel" for="cb">Safe search</label>
</form>
<input id="outside" name="o" form="f" value="out">
<div id="plain">text</div>
<button id="lone" disabled>Disabled</button>
</body></html>)";

/// Records the events that reach the listed elements (and the form, in the
/// bubble phase) as "type:id" in window.log
const char* kLogger = R"(
var log = [];
function rec(e) {
  var id = e.currentTarget.id || e.currentTarget.nodeName;
  log.push(e.type + ':' + (e.target.id || e.target.nodeName) + (e.currentTarget === e.target ? '' : '@' + id));
}
)";

}  // namespace

// ----------------------------------------------------------------------------
// Control state
// ----------------------------------------------------------------------------

TEST(FormControls, ValueIsLiveAndApartFromTheAttribute) {
    Page page(kForm);
    EXPECT_EQ(page.eval("var q = document.getElementById('q'); q.value + ' ' + q.defaultValue"), "start start");
    uint64_t before = domMutationVersion();
    EXPECT_EQ(page.eval("q.value = 'typed'; [q.value, q.defaultValue, q.getAttribute('value')].join()"),
              "typed,start,start");
    EXPECT_GT(domMutationVersion(), before) << "a script's value must be laid out again";
    EXPECT_EQ(formControlValue(page.byId("q")), "typed");
    // Changing the attribute later does not touch a value that was set
    EXPECT_EQ(page.eval("q.setAttribute('value', 'attr'); q.value + ' ' + q.defaultValue"), "typed attr");
    // A textarea's default is its text
    EXPECT_EQ(page.eval("var t = document.getElementById('t'); t.value = 'b'; t.value + t.defaultValue + t.textContent"), "baa");
    // A select's value is its selected option's
    EXPECT_EQ(page.eval("document.getElementById('sel').value"), "Top");
    // A clone keeps what was typed
    EXPECT_EQ(page.eval("q.cloneNode().value"), "typed");
}

TEST(FormControls, CheckedIsLiveAndRadiosExcludeEachOther) {
    Page page(kForm);
    EXPECT_EQ(page.eval("var cb = document.getElementById('cb'); cb.checked = true;"
                        "[cb.checked, cb.defaultChecked, cb.hasAttribute('checked'), cb.value].join()"),
              "true,false,false,on");
    EXPECT_TRUE(selectorMatches(page.byId("cb"), "input:checked"));
    EXPECT_EQ(page.eval("var r1 = document.getElementById('r1'), r2 = document.getElementById('r2');"
                        "r2.checked = true; [r1.checked, r2.checked].join()"),
              "false,true");
    EXPECT_FALSE(selectorMatches(page.byId("r1"), ":checked"));
    EXPECT_EQ(radioGroup(page.byId("r1")).size(), 2u);
}

TEST(FormControls, FormOwnerElementsAndReset) {
    Page page(kForm);
    page.eval(kLogger);
    EXPECT_EQ(page.eval("var f = document.getElementById('f');"
                        "[document.getElementById('q').form === f, document.getElementById('outside').form === f,"
                        " f.elements.length, f.length, f.elements[0].id, typeof document.getElementById('plain').form].join()"),
              "true,true,11,11,q,undefined");
    page.eval("var q = document.getElementById('q'), cb = document.getElementById('cb'),"
              "    r1 = document.getElementById('r1'), r2 = document.getElementById('r2');"
              "f.addEventListener('reset', rec); q.value = 'x'; cb.checked = true; r2.checked = true; f.reset();");
    EXPECT_EQ(page.eval("log.join()"), "reset:f");
    EXPECT_EQ(page.eval("[q.value, cb.checked, r1.checked, r2.checked].join()"), "start,false,true,false");
    // A canceled reset changes nothing
    page.eval("q.value = 'kept'; f.onreset = function() { return false; }; f.reset();");
    EXPECT_EQ(page.eval("q.value"), "kept");
}

// ----------------------------------------------------------------------------
// What a form submits
// ----------------------------------------------------------------------------

TEST(FormData, SuccessfulControlsInTreeOrder) {
    Page page(kForm);
    DOMElement* form = page.byId("f");
    auto data = formData(form, page.byId("go"));
    std::string joined;
    for (const auto& [n, v] : data) joined += n + "=" + v + ";";
    // The unchecked box, the disabled field and the reset button send nothing
    EXPECT_EQ(joined, "q=start;lang=en;size=s;note=a;sort=Top;go=1;o=out;");
    // Without a submitter no button is sent
    EXPECT_EQ(formData(form, nullptr).size(), 6u);

    setFormControlValue(page.byId("t"), "l1\nl2");
    setFormControlChecked(page.byId("cb"), true);
    EXPECT_EQ(urlEncodeFormData(formData(form, nullptr)),
              "q=start&lang=en&safe=on&size=s&note=l1%0D%0Al2&sort=Top&o=out");
}

TEST(FormData, EncodingAndTheSubmissionUrl) {
    EXPECT_EQ(urlEncodeFormData({{"q", "a b&c=d/\xc3\xa9"}, {"x*y", "-._~"}}), "q=a+b%26c%3Dd%2F%C3%A9&x*y=-._%7E");
    EXPECT_EQ(formSubmissionUrl("https://x.test/search?old=1#top", "q=1"), "https://x.test/search?q=1");
    EXPECT_EQ(formSubmissionUrl("https://x.test/", ""), "https://x.test/?");

    Page page(R"(<form id="f" action="/a" method="POST" target="_blank">
        <input name="n" value="v"><button id="b" formaction="/b" formmethod="get">B</button></form>)");
    FormSubmission own = planFormSubmission(page.byId("f"), nullptr);
    EXPECT_EQ(own.action, "/a");
    EXPECT_EQ(own.method, "post");
    EXPECT_EQ(own.target, "_blank");
    EXPECT_EQ(own.body, "n=v");
    FormSubmission viaButton = planFormSubmission(page.byId("f"), page.byId("b"));
    EXPECT_EQ(viaButton.action, "/b");
    EXPECT_EQ(viaButton.method, "get");
}

TEST(FormData, PostEncodings) {
    Page page(R"(<form id="f" action="/a?keep=1" method="post">
        <input name="who" value="a b">
        <input name="say" value='x"y'>
        <input type="file" name="pic">
        <textarea name="note">l1
l2</textarea>
        <button id="mp" formenctype="multipart/form-data">M</button>
        <button id="tp" formenctype="TEXT/PLAIN">T</button>
        <button id="g" formmethod="get" formenctype="multipart/form-data">G</button></form>)");
    DOMElement* form = page.byId("f");

    FormSubmission plain = planFormSubmission(form, nullptr);
    EXPECT_EQ(plain.enctype, "application/x-www-form-urlencoded");
    EXPECT_EQ(plain.contentType, "application/x-www-form-urlencoded");
    EXPECT_EQ(plain.body, "who=a+b&say=x%22y&pic=&note=l1%0D%0Al2");

    FormSubmission text = planFormSubmission(form, page.byId("tp"));
    EXPECT_EQ(text.enctype, "text/plain");
    EXPECT_EQ(text.contentType, "text/plain");
    EXPECT_EQ(text.body, "who=a b\r\nsay=x\"y\r\npic=\r\nnote=l1\r\nl2\r\n");

    FormSubmission multi = planFormSubmission(form, page.byId("mp"));
    EXPECT_EQ(multi.enctype, "multipart/form-data");
    const std::string prefix = "multipart/form-data; boundary=";
    ASSERT_EQ(multi.contentType.rfind(prefix, 0), 0u) << multi.contentType;
    std::string b = multi.contentType.substr(prefix.size());
    EXPECT_FALSE(b.empty());
    EXPECT_EQ(multi.body,
              "--" + b + "\r\nContent-Disposition: form-data; name=\"who\"\r\n\r\na b\r\n"
              "--" + b + "\r\nContent-Disposition: form-data; name=\"say\"\r\n\r\nx\"y\r\n"
              "--" + b + "\r\nContent-Disposition: form-data; name=\"pic\"; filename=\"\"\r\n"
                         "Content-Type: application/octet-stream\r\n\r\n\r\n"
              "--" + b + "\r\nContent-Disposition: form-data; name=\"note\"\r\n\r\nl1\r\nl2\r\n"
              "--" + b + "--\r\n");

    // GET ignores the enctype
    FormSubmission get = planFormSubmission(form, page.byId("g"));
    EXPECT_EQ(get.method, "get");
    EXPECT_EQ(get.enctype, "application/x-www-form-urlencoded");
    EXPECT_EQ(get.body, plain.body);

    // Names are escaped in part headers; the boundary never occurs in the data
    std::vector<bool> files = {false};
    EXPECT_EQ(multipartFormData({{"a\"b\r\nc", "v"}}, files, "XX"),
              "--XX\r\nContent-Disposition: form-data; name=\"a%22b%0D%0Ac\"\r\n\r\nv\r\n--XX--\r\n");
    page.eval("document.querySelector('[name=who]').value = '" + b + "'");
    FormSubmission again = planFormSubmission(form, page.byId("mp"));
    EXPECT_NE(again.contentType, multi.contentType);
    std::string b2 = again.contentType.substr(prefix.size());
    EXPECT_NE(again.body.find("\r\n\r\n" + b + "\r\n"), std::string::npos);
    EXPECT_EQ(b.find(b2), std::string::npos);
}

// ----------------------------------------------------------------------------
// Focus
// ----------------------------------------------------------------------------

TEST(Focus, FocusBlurFocusinFocusoutAndActiveElement) {
    Page page(kForm);
    page.eval(kLogger);
    page.eval("var q = document.getElementById('q'), t = document.getElementById('t'), f = document.getElementById('f');"
              "for (var el of [q, t]) for (var type of ['focus', 'blur', 'focusin', 'focusout']) el.addEventListener(type, rec);"
              "for (var type of ['focus', 'blur', 'focusin', 'focusout']) f.addEventListener(type, rec);"
              "q.addEventListener('blur', function(e) { log.push('active=' + document.activeElement.nodeName + ' related=' + e.relatedTarget.id); });"
              "t.addEventListener('focus', function() { log.push('active=' + document.activeElement.id); });");
    EXPECT_EQ(page.eval("document.activeElement === document.body"), "true");
    page.eval("q.focus()");
    // focus and blur stay on the element; focusin and focusout bubble
    EXPECT_EQ(page.eval("log.join()"), "focus:q,focusin:q,focusin:q@f");
    EXPECT_EQ(page.eval("document.activeElement === q"), "true");
    EXPECT_EQ(page.script->focusedElement(), page.byId("q"));
    EXPECT_TRUE(selectorMatches(page.byId("q"), ":focus"));
    EXPECT_TRUE(selectorMatches(page.byId("f"), ":focus-within"));

    page.eval("log = []; t.focus()");
    EXPECT_EQ(page.eval("log.join()"),
              "blur:q,active=BODY related=t,focusout:q,focusout:q@f,focus:t,active=t,focusin:t,focusin:t@f");
    page.eval("log = []; q.blur(); t.blur()");
    EXPECT_EQ(page.eval("log.join() + ' ' + (document.activeElement === document.body)"), "blur:t,focusout:t,focusout:t@f true");
    // Elements that cannot take focus ignore focus()
    page.eval("document.getElementById('plain').focus(); document.getElementById('lone').focus()");
    EXPECT_EQ(page.script->focusedElement(), nullptr);
    page.eval("document.getElementById('plain').tabIndex = 0; document.getElementById('plain').focus()");
    EXPECT_EQ(page.script->focusedElement(), page.byId("plain"));
}

TEST(Focus, ChangeFiresOnBlurOnlyForTheUsersEdits) {
    Page page(kForm);
    page.eval(kLogger);
    page.eval("var q = document.getElementById('q'); q.addEventListener('change', rec); q.focus();"
              "q.value = 'by script'; q.blur();");
    EXPECT_EQ(page.eval("log.join()"), "") << "a script's change fires no change event";
    page.script->focusElement(page.byId("q"));
    typeKey(page, 'x');
    page.script->focusElement(nullptr);
    EXPECT_EQ(page.eval("log.join() + ' ' + q.value"), "change:q by scriptx");
}

// ----------------------------------------------------------------------------
// Keys and typing
// ----------------------------------------------------------------------------

TEST(Keys, TypingFiresKeydownKeypressBeforeinputInputKeyup) {
    Page page(kForm);
    page.eval(kLogger);
    page.eval("var q = document.getElementById('q'); q.value = '';"
              "var seen = [];"
              "for (var type of ['keydown', 'keypress', 'keyup', 'beforeinput', 'input']) q.addEventListener(type, rec);"
              "q.addEventListener('keydown', function(e) { seen.push([e instanceof KeyboardEvent, e.isTrusted, e.key, e.code,"
              "  e.keyCode, e.which, e.charCode, e.shiftKey, e.getModifierState('Shift'), e.bubbles, e.cancelable].join()); });"
              "q.addEventListener('keypress', function(e) { seen.push([e.key, e.keyCode, e.which, e.charCode].join()); });"
              "q.addEventListener('input', function(e) { seen.push([e instanceof InputEvent, e.inputType, e.data, q.value].join()); });");
    page.script->focusElement(page.byId("q"));
    uint64_t before = domMutationVersion();
    KeyEventInit shiftA = key("A", "KeyA", 65);
    shiftA.shiftKey = true;
    KeyResult r = page.script->keyDown(shiftA, "A");
    page.script->keyUp(shiftA);
    EXPECT_FALSE(r.canceled);
    EXPECT_TRUE(r.consumed);
    EXPECT_EQ(page.eval("log.join()"), "keydown:q,keypress:q,beforeinput:q,input:q,keyup:q");
    EXPECT_EQ(page.eval("seen.join(' | ')"),
              "true,true,A,KeyA,65,65,0,true,true,true,true | A,65,65,65 | true,insertText,A,A");
    EXPECT_EQ(formControlValue(page.byId("q")), "A");
    EXPECT_EQ(domMutationVersion(), before) << "typing changes no attribute; the browser redraws the field itself";

    typeKey(page, 'b');
    page.script->insertText("\xc3\xa9");   // é, from an input method
    EXPECT_EQ(page.eval("q.value"), "Ab\xc3\xa9");
    page.eval("log = []");
    page.script->keyDown(key("Backspace", "Backspace", 8), "");
    EXPECT_EQ(page.eval("log.join() + ' ' + q.value"), "keydown:q,beforeinput:q,input:q Ab")
        << "Backspace has no keypress and removes a whole character";
    // Control characters never reach a field
    page.script->insertText("x\ty\x01");
    EXPECT_EQ(page.eval("q.value"), "Abxy");
}

TEST(Keys, CanceledKeysTypeNothing) {
    Page page(kForm);
    page.eval("var q = document.getElementById('q'); q.value = '';"
              "q.addEventListener('keydown', function(e) { if (e.key === 'x') e.preventDefault(); });"
              "q.addEventListener('keypress', function(e) { if (e.key === 'y') e.preventDefault(); });"
              "q.addEventListener('beforeinput', function(e) { if (e.data === 'z') e.preventDefault(); });");
    page.script->focusElement(page.byId("q"));
    EXPECT_TRUE(typeKey(page, 'x').canceled);
    EXPECT_TRUE(typeKey(page, 'y').canceled);
    EXPECT_FALSE(typeKey(page, 'z').canceled);
    typeKey(page, 'k');
    EXPECT_EQ(page.eval("q.value"), "k");
}

TEST(Keys, MaxlengthReadonlyAndListenersThatRewriteTheValue) {
    Page page(R"(<input id="a" maxlength="2"><input id="b" readonly value="ro">
                 <input id="c">)");
    page.script->focusElement(page.byId("a"));
    for (char c : std::string("abc")) typeKey(page, c);
    EXPECT_EQ(formControlValue(page.byId("a")), "ab");
    page.script->focusElement(page.byId("b"));
    KeyResult r = typeKey(page, 'z');
    EXPECT_TRUE(r.consumed) << "a read-only field still keeps its keys from scrolling the page";
    EXPECT_EQ(formControlValue(page.byId("b")), "ro");
    page.eval("var c = document.getElementById('c');"
              "c.addEventListener('input', function() { c.value = c.value.toUpperCase(); });");
    page.script->focusElement(page.byId("c"));
    typeKey(page, 'h');
    typeKey(page, 'i');
    EXPECT_EQ(formControlValue(page.byId("c")), "HI");
}

TEST(Keys, WithoutFocusKeysGoToTheBody) {
    Page page(kForm);
    page.eval("var keys = []; document.addEventListener('keydown', function(e) { keys.push(e.target.nodeName + ':' + e.key); });"
              "window.addEventListener('keyup', function(e) { keys.push('up:' + e.key); });");
    KeyResult r = page.script->keyDown(key(" ", "Space", 32), " ");
    page.script->keyUp(key(" ", "Space", 32));
    EXPECT_FALSE(r.consumed) << "Space on the page itself scrolls";
    EXPECT_EQ(page.eval("keys.join()"), "BODY: ,up: ");
    page.eval("document.body.onkeydown = function(e) { e.preventDefault(); }");
    EXPECT_TRUE(page.script->keyDown(key("PageDown", "PageDown", 34), "").canceled);
    // Typing with nothing focused changes nothing
    EXPECT_EQ(formControlValue(page.byId("q")), "start");
}

TEST(Keys, KeyboardEventConstructor) {
    Page page(kForm);
    EXPECT_EQ(page.eval("var e = new KeyboardEvent('keydown', { key: 'x', ctrlKey: true, bubbles: true });"
                        "[e.type, e.key, e.code, e.keyCode, e.ctrlKey, e.altKey, e.getModifierState('Control'),"
                        " e.bubbles, e.isTrusted, KeyboardEvent.DOM_KEY_LOCATION_NUMPAD].join()"),
              "keydown,x,,0,true,false,true,true,false,3");
    EXPECT_EQ(page.eval("var i = new InputEvent('input', { data: 'q', inputType: 'insertText' }); i.data + i.inputType"), "qinsertText");
    EXPECT_EQ(page.eval("new FocusEvent('focus').relatedTarget"), "null");
}

// ----------------------------------------------------------------------------
// The caret and the selection in text fields
// ----------------------------------------------------------------------------

namespace {

KeyResult press(Page& page, const std::string& name, bool shift = false, bool ctrl = false) {
    KeyEventInit init = key(name, name, 0);
    init.shiftKey = shift;
    init.ctrlKey = ctrl;
    return page.script->keyDown(init, "");
}

/// "ab|cd" for a caret after "ab"; "a[bc]d" for a selection, "a]bc[d" when
/// it runs backward
std::string marked(const DOMElement* field) {
    std::string value = formControlValue(field);
    TextSelection s = formControlSelection(field);
    if (s.collapsed()) return value.substr(0, s.start) + "|" + value.substr(s.start);
    return value.substr(0, s.start) + (s.backward ? "]" : "[") + value.substr(s.start, s.end - s.start) +
           (s.backward ? "[" : "]") + value.substr(s.end);
}

}  // namespace

TEST(Caret, TypingGoesWhereTheCaretIs) {
    Page page(R"(<input id="q" value="helo"><textarea id="t">one
two</textarea>)");
    DOMElement* q = page.byId("q");
    page.script->focusElement(q);
    EXPECT_EQ(marked(q), "helo|") << "the caret starts at the end";
    press(page, "ArrowLeft");
    typeKey(page, 'l');
    EXPECT_EQ(marked(q), "hell|o");
    press(page, "Home");
    typeKey(page, 'o');
    press(page, "End");
    typeKey(page, '!');
    EXPECT_EQ(marked(q), "ohello!|");
    press(page, "ArrowLeft");
    press(page, "ArrowLeft");
    press(page, "Backspace");
    EXPECT_EQ(marked(q), "ohel|o!");
    press(page, "Delete");
    EXPECT_EQ(marked(q), "ohel|!");
    // Arrows stop at the ends
    for (int i = 0; i < 9; i++) press(page, "ArrowRight");
    EXPECT_EQ(marked(q), "ohel!|");

    // A textarea moves by lines, keeping the column
    DOMElement* t = page.byId("t");
    page.script->focusElement(t);
    press(page, "ArrowUp");
    EXPECT_EQ(marked(t), "one|\ntwo");
    press(page, "ArrowLeft");
    press(page, "ArrowDown");
    EXPECT_EQ(marked(t), "one\ntw|o");
    press(page, "Home");
    EXPECT_EQ(marked(t), "one\n|two");
    press(page, "End");
    page.script->keyDown(key("Enter", "Enter", 13), "");
    typeKey(page, 'x');
    EXPECT_EQ(marked(t), "one\ntwo\nx|");
}

TEST(Caret, ShiftSelectsAndTypingReplacesTheSelection) {
    Page page(R"(<input id="q" value="hello world">)");
    DOMElement* q = page.byId("q");
    page.script->focusElement(q);
    press(page, "ArrowLeft", true);
    press(page, "ArrowLeft", true);
    EXPECT_EQ(marked(q), "hello wor]ld[");
    // An arrow without Shift collapses to that side
    press(page, "ArrowRight");
    EXPECT_EQ(marked(q), "hello world|");
    press(page, "ArrowLeft", true, true);
    EXPECT_EQ(marked(q), "hello ]world[") << "Ctrl+Shift+Left selects the word";
    typeKey(page, 'Z');
    EXPECT_EQ(marked(q), "hello Z|");
    press(page, "Home", true);
    press(page, "End", true);
    EXPECT_EQ(marked(q), "hello Z|") << "Shift+End from the anchor back where it started";
    press(page, "a", false, true);
    EXPECT_EQ(marked(q), "[hello Z]") << "Ctrl+A selects the field";
    press(page, "Backspace");
    EXPECT_EQ(marked(q), "|");
}

TEST(Caret, WordDeletesAndMultibyteCharacters) {
    Page page(R"(<input id="q">)");
    DOMElement* q = page.byId("q");
    page.script->focusElement(q);
    page.script->insertText("caf\xC3\xA9 au lait");
    press(page, "Backspace", false, true);
    EXPECT_EQ(marked(q), "caf\xC3\xA9 au |");
    press(page, "Home");
    press(page, "ArrowRight", false, true);
    EXPECT_EQ(marked(q), "caf\xC3\xA9| au ");
    press(page, "ArrowLeft");
    EXPECT_EQ(marked(q), "caf|\xC3\xA9 au ") << "a two-byte character is one step";
    press(page, "Delete");
    EXPECT_EQ(marked(q), "caf| au ");
    press(page, "Delete", false, true);
    EXPECT_EQ(marked(q), "caf| ");
    page.eval("var log = []; var q = document.getElementById('q');"
              "q.addEventListener('beforeinput', function (e) { log.push(e.inputType); });");
    press(page, "Backspace");
    press(page, "Backspace", false, true);
    EXPECT_EQ(page.eval("log.join(' ')"), "deleteContentBackward deleteWordBackward");
}

TEST(Caret, ReadOnlyFieldsMoveTheCaretButKeepTheirText) {
    Page page(R"(<input id="ro" readonly value="fixed">)");
    DOMElement* ro = page.byId("ro");
    page.script->focusElement(ro);
    EXPECT_TRUE(press(page, "Home").consumed);
    press(page, "End", true);
    press(page, "Delete");
    typeKey(page, 'x');
    EXPECT_EQ(marked(ro), "[fixed]");
}

TEST(Caret, ScriptsReadAndSetTheSelection) {
    Page page(R"(<input id="q" value="abcdef"><input id="n" type="number" value="12">
                 <input id="cb" type="checkbox"><textarea id="t">xyz</textarea>)");
    page.eval("var q = document.getElementById('q');");
    EXPECT_EQ(page.eval("q.selectionStart + ',' + q.selectionEnd + ',' + q.selectionDirection"), "6,6,forward");
    page.eval("q.setSelectionRange(1, 3)");
    EXPECT_EQ(marked(page.byId("q")), "a[bc]def");
    page.eval("q.setSelectionRange(4, 2, 'backward')");
    EXPECT_EQ(marked(page.byId("q")), "ab|cdef") << "a start past the end becomes the end";
    page.eval("q.setSelectionRange(1, 99, 'backward')");
    EXPECT_EQ(page.eval("q.selectionStart + ',' + q.selectionEnd + ',' + q.selectionDirection"), "1,6,backward");
    page.eval("q.selectionStart = 5");
    EXPECT_EQ(page.eval("q.selectionStart + ',' + q.selectionEnd"), "5,6");
    page.eval("q.selectionEnd = 2");
    EXPECT_EQ(page.eval("q.selectionStart + ',' + q.selectionEnd"), "2,2");
    page.eval("q.select()");
    EXPECT_EQ(marked(page.byId("q")), "[abcdef]");
    // A new value puts the caret at its end; the same value leaves it
    page.eval("q.setSelectionRange(1, 2); q.value = 'abcdef'");
    EXPECT_EQ(marked(page.byId("q")), "a[b]cdef");
    page.eval("q.value = 'xy'");
    EXPECT_EQ(marked(page.byId("q")), "xy|");
    // Types without a selection: null, and setting it throws
    EXPECT_EQ(page.eval("var n = document.getElementById('n'); String(n.selectionStart)"), "null");
    EXPECT_EQ(page.eval("var name = 'no'; try { n.setSelectionRange(0, 1) } catch (e) { name = e.name } name"), "InvalidStateError");
    EXPECT_EQ(page.eval("name = 'no'; try { document.getElementById('cb').selectionStart = 0 } catch (e) { name = e.name } name"),
              "InvalidStateError");
    page.eval("n.select()");
    EXPECT_EQ(marked(page.byId("n")), "[12]") << "select() still selects a number field's text";
    // Typing goes where a script put the caret
    page.eval("var t = document.getElementById('t'); t.focus(); t.setSelectionRange(1, 1)");
    typeKey(page, 'q');
    EXPECT_EQ(page.eval("t.value + ',' + t.selectionStart"), "xqyz,2");
}

TEST(Caret, SetRangeText) {
    Page page(R"(<input id="q" value="hello world">)");
    page.eval("var q = document.getElementById('q');");
    page.eval("q.setSelectionRange(0, 5); q.setRangeText('HELLO')");
    EXPECT_EQ(marked(page.byId("q")), "[HELLO] world") << "preserve keeps a selection around the range";
    page.eval("q.setSelectionRange(8, 9); q.setRangeText('there', 6, 11)");
    EXPECT_EQ(marked(page.byId("q")), "HELLO [there]") << "a selection inside the range grows to its edges";
    page.eval("q.setRangeText('big ', 6, 6, 'select')");
    EXPECT_EQ(marked(page.byId("q")), "HELLO [big ]there");
    page.eval("q.setRangeText('', 0, 6, 'start')");
    EXPECT_EQ(marked(page.byId("q")), "|big there");
    page.eval("q.setRangeText('!', 99, 99, 'end')");
    EXPECT_EQ(marked(page.byId("q")), "big there!|");
    page.eval("q.setSelectionRange(9, 10); q.setRangeText('...', 0, 0)");
    EXPECT_EQ(marked(page.byId("q")), "...big there[!]") << "a selection after the range moves with it";
    EXPECT_EQ(page.eval("var name = 'no'; try { q.setRangeText('x', 3, 1) } catch (e) { name = e.name } name"), "IndexSizeError");
}

TEST(Caret, MaxlengthCountsTheSelectionAsRoom) {
    Page page(R"(<input id="q" maxlength="3" value="abc">)");
    DOMElement* q = page.byId("q");
    page.script->focusElement(q);
    typeKey(page, 'd');
    EXPECT_EQ(marked(q), "abc|");
    press(page, "ArrowLeft", true);
    typeKey(page, 'd');
    EXPECT_EQ(marked(q), "abd|");
    setFormControlSelection(q, 0, 3);
    page.script->insertText("wxyz");
    EXPECT_EQ(marked(q), "wxy|");
}

// ----------------------------------------------------------------------------
// <select>: the live selection, keys and the drop-down's picks
// ----------------------------------------------------------------------------

namespace {

const char* kSelectPage = R"(<form id="f">
<select id="s" name="size">
  <option value="s">Small</option>
  <option value="m" selected>Medium</option>
  <option value="x" disabled>Extra</option>
  <optgroup label="Big"><option value="l">Large</option><option>  Huge
    one </option></optgroup>
</select>
<select id="none" name="none"><option disabled>Pick one</option><option>A</option></select>
<select id="multi" name="multi" multiple><option selected>a</option><option>b</option><option selected>c</option></select>
</form>)";

KeyResult pressKey(Page& page, const std::string& name, const std::string& text = "", bool alt = false) {
    KeyEventInit init = key(name, name, 0);
    init.altKey = alt;
    return page.script->keyDown(init, text);
}

}  // namespace

TEST(Select, LiveSelectionApartFromTheSelectedAttribute) {
    Page page(kSelectPage);
    page.eval("var s = document.getElementById('s');");
    EXPECT_EQ(page.eval("s.selectedIndex + ' ' + s.value + ' ' + s.options.length + ' ' + s.type"), "1 m 5 select-one");
    EXPECT_EQ(page.eval("s.options[4].text + '|' + s.options[4].value + '|' + s.options[4].index"), "Huge one|Huge one|4");
    page.eval("s.selectedIndex = 3");
    EXPECT_EQ(page.eval("s.value + ' ' + s.options[3].selected + ' ' + s.options[1].selected + ' ' + s.options[1].defaultSelected"),
              "l true false true");
    page.eval("s.value = 's'");
    EXPECT_EQ(page.eval("s.selectedIndex"), "0");
    page.eval("s.value = 'nope'");
    EXPECT_EQ(page.eval("s.selectedIndex + '|' + s.value + '|'"), "-1||") << "an unknown value selects nothing";
    page.eval("s.options[4].selected = true");
    EXPECT_EQ(page.eval("s.value"), "Huge one");
    page.eval("s.options[4].selected = false");
    EXPECT_EQ(page.eval("s.selectedIndex"), "0") << "a drop-down never shows nothing after a deselect";
    // Without a selected attribute: the first enabled option
    EXPECT_EQ(page.eval("document.getElementById('none').selectedIndex"), "1");
    EXPECT_EQ(page.eval("var m = document.getElementById('multi'); m.type + ' ' + m.selectedIndex + ' ' + m.selectedOptions.length"),
              "select-multiple 0 2");
    // Form data and reset follow the live selection
    page.eval("s.selectedIndex = 3; m.options[0].selected = false");
    std::vector<std::pair<std::string, std::string>> data = formData(page.byId("f"), nullptr);
    ASSERT_EQ(data.size(), 3u);
    EXPECT_EQ(data[0], std::make_pair(std::string("size"), std::string("l")));
    EXPECT_EQ(data[1], std::make_pair(std::string("none"), std::string("A")));
    EXPECT_EQ(data[2], std::make_pair(std::string("multi"), std::string("c")));
    page.eval("document.getElementById('f').reset()");
    EXPECT_EQ(page.eval("s.value + ' ' + m.selectedOptions.length"), "m 2");
}

TEST(Select, AddRemoveAndTheOptionConstructor) {
    Page page(kSelectPage);
    page.eval("var s = document.getElementById('s');");
    page.eval("s.add(new Option('Tiny', 't'), 0); s.add(new Option('Giant', 'g', true, true))");
    EXPECT_EQ(page.eval("s.length + ' ' + s.options[0].value + ' ' + s.value + ' ' + s.options[6].defaultSelected"), "7 t g true");
    page.eval("s.remove(0)");
    EXPECT_EQ(page.eval("s.options[0].text + ' ' + s.length"), "Small 6");
    EXPECT_EQ(page.eval("s.item(1).value + ' ' + s.item(99)"), "m null");
    page.eval("document.getElementById('none').remove()");
    EXPECT_EQ(page.byId("none"), nullptr) << "remove() without an index removes the select itself";
}

TEST(Select, KeysPickOptionsAndFireInputAndChange) {
    Page page(kSelectPage);
    page.eval("var s = document.getElementById('s'); var log = [];"
              "['input', 'change'].forEach(function (t) { s.addEventListener(t, function () { log.push(t + ':' + s.value); }); });");
    page.script->focusElement(page.byId("s"));
    EXPECT_TRUE(pressKey(page, "ArrowDown").consumed);
    EXPECT_EQ(page.eval("s.value"), "l") << "the disabled option is skipped";
    pressKey(page, "ArrowUp");
    pressKey(page, "ArrowUp");
    EXPECT_EQ(page.eval("s.value"), "s");
    pressKey(page, "ArrowUp");
    EXPECT_EQ(page.eval("log.join(' ')"), "input:l change:l input:m change:m input:s change:s")
        << "nothing fires at the first option";
    pressKey(page, "End");
    EXPECT_EQ(page.eval("s.selectedIndex"), "4");
    pressKey(page, "h", "h");
    EXPECT_EQ(page.eval("s.selectedIndex"), "4") << "type-ahead wraps to the same option";
    pressKey(page, "m", "M");
    EXPECT_EQ(page.eval("s.value"), "m");
    EXPECT_TRUE(pressKey(page, " ", " ").openPicker);
    EXPECT_TRUE(pressKey(page, "ArrowDown", "", true).openPicker);
    // The drop-down's pick
    page.eval("log = []");
    EXPECT_TRUE(page.script->chooseOption(page.byId("s"), 0));
    EXPECT_FALSE(page.script->chooseOption(page.byId("s"), 0)) << "the same option again changes nothing";
    EXPECT_FALSE(page.script->chooseOption(page.byId("s"), 2)) << "a disabled option cannot be picked";
    EXPECT_EQ(page.eval("log.join(' ')"), "input:s change:s");
}

TEST(Select, TheDropDownList) {
    Page page(kSelectPage);
    ZepraBrowser::SelectPopup popup;
    auto width = [](const std::string& text, float size) { return text.size() * size * 0.5f; };
    // A select at (100, 50), 80x24, in a viewport from 0 to 600
    popup.open(page.byId("s"), 100, 50, 80, 24, 0, 600, 14, width);
    ASSERT_TRUE(popup.isOpen());
    ASSERT_EQ(popup.items().size(), 6u) << "five options and the group's label";
    EXPECT_EQ(popup.items()[3].label, "Big");
    EXPECT_EQ(popup.items()[3].option, -1);
    EXPECT_EQ(popup.items()[4].label, "    Large");
    EXPECT_TRUE(popup.items()[2].disabled);
    EXPECT_EQ(popup.highlightedOption(), 1) << "it opens on the selected option";
    EXPECT_FLOAT_EQ(popup.y(), 74) << "under the select";
    EXPECT_GE(popup.width(), 80);
    // Keys skip the disabled option and the label
    EXPECT_EQ(popup.key("ArrowDown"), ZepraBrowser::SelectPopup::KeyAction::Moved);
    EXPECT_EQ(popup.highlightedOption(), 3);
    popup.key("End");
    EXPECT_EQ(popup.highlightedOption(), 4);
    popup.key("Home");
    EXPECT_EQ(popup.highlightedOption(), 0);
    EXPECT_EQ(popup.key("Enter"), ZepraBrowser::SelectPopup::KeyAction::Pick);
    EXPECT_EQ(popup.key("Escape"), ZepraBrowser::SelectPopup::KeyAction::Close);
    // The pointer: rows, the label row and outside
    float row = popup.itemHeight();
    EXPECT_EQ(popup.itemAt(110, 75 + row * 4 + 2), 4);
    EXPECT_EQ(popup.itemAt(110, 75 + row * 3 + 2), -1) << "the group label is not an option";
    EXPECT_EQ(popup.itemAt(10, 80), -1);
    popup.hover(110, 75 + row * 2 + 2);
    EXPECT_EQ(popup.highlightedOption(), 0) << "hovering a disabled option keeps the highlight";
    // No room below: it opens above
    popup.open(page.byId("s"), 100, 560, 80, 24, 0, 600, 14, width);
    EXPECT_LT(popup.y() + popup.height(), 561.0f);
    // Long lists scroll to keep the highlight in view
    page.eval("var s = document.getElementById('s'); for (var i = 0; i < 30; i++) s.add(new Option('n' + i));"
              "s.selectedIndex = 30");
    popup.open(page.byId("s"), 100, 50, 80, 24, 0, 600, 14, width);
    EXPECT_EQ(popup.visibleRows(), 12);
    EXPECT_GT(popup.firstVisible(), 0);
    EXPECT_EQ(popup.highlightedOption(), 30);
    popup.close();
    EXPECT_FALSE(popup.isOpen());
}

// ----------------------------------------------------------------------------
// Enter, clicks and submissions
// ----------------------------------------------------------------------------

TEST(Submit, EnterClicksTheDefaultButtonAndSubmits) {
    Page page(kForm);
    page.eval(kLogger);
    page.eval("var q = document.getElementById('q'), f = document.getElementById('f'), go = document.getElementById('go');"
              "q.addEventListener('change', rec); go.addEventListener('click', rec);"
              "f.addEventListener('submit', function(e) { log.push('submit:' + e.submitter.id + ':' + (e instanceof SubmitEvent) + ':' + e.cancelable); });");
    page.script->focusElement(page.byId("q"));
    typeKey(page, 's');
    page.script->keyDown(key("Enter", "Enter", 13), "");
    EXPECT_EQ(page.eval("log.join()"), "change:q,click:go,submit:go:true:true");
    ASSERT_EQ(page.submissions.size(), 1u);
    EXPECT_EQ(page.submissions[0].action, "/search?old=1#top");
    EXPECT_EQ(page.submissions[0].method, "get");
    EXPECT_EQ(page.submissions[0].body, "q=starts&lang=en&size=s&note=a&sort=Top&go=1&o=out");

    // A canceled submit goes nowhere
    page.eval("f.addEventListener('submit', function(e) { e.preventDefault(); })");
    page.script->keyDown(key("Enter", "Enter", 13), "");
    EXPECT_EQ(page.submissions.size(), 1u);
}

TEST(Submit, ImplicitSubmissionWithoutAButton) {
    Page one(R"(<form id="f"><input id="a" name="a"></form>)");
    one.script->focusElement(one.byId("a"));
    one.script->keyDown(key("Enter", "Enter", 13), "");
    EXPECT_EQ(one.submissions.size(), 1u) << "a form with one field submits on Enter";

    Page two(R"(<form id="f"><input id="a" name="a"><input id="b" name="b"></form>)");
    two.script->focusElement(two.byId("a"));
    two.script->keyDown(key("Enter", "Enter", 13), "");
    EXPECT_EQ(two.submissions.size(), 0u) << "two fields and no button: Enter does not submit";

    Page area(R"(<form id="f"><textarea id="t" name="t"></textarea><button>Go</button></form>)");
    area.script->focusElement(area.byId("t"));
    typeKey(area, 'a');
    area.script->keyDown(key("Enter", "Enter", 13), "");
    typeKey(area, 'b');
    EXPECT_EQ(formControlValue(area.byId("t")), "a\nb");
    EXPECT_EQ(area.submissions.size(), 0u) << "Enter in a textarea starts a line";
}

TEST(Submit, ScriptSubmissions) {
    Page page(kForm);
    page.eval(kLogger);
    page.eval("var f = document.getElementById('f'); f.addEventListener('submit', rec); f.submit();");
    EXPECT_EQ(page.eval("log.join()"), "") << "form.submit() fires no submit event";
    EXPECT_EQ(page.submissions.size(), 1u);
    page.eval("f.requestSubmit(document.getElementById('go'))");
    EXPECT_EQ(page.eval("log.join()"), "submit:f");
    EXPECT_EQ(page.submissions.size(), 2u);
    EXPECT_EQ(page.eval("var err = 'no'; try { f.requestSubmit(document.getElementById('q')); } catch (e) { err = e.name } err"), "TypeError");
}

TEST(Clicks, PressMovesFocusAndActivates) {
    Page page(kForm);
    page.eval(kLogger);
    page.eval("var cb = document.getElementById('cb');"
              "cb.addEventListener('click', function(e) { log.push('click sees ' + cb.checked); });"
              "for (var type of ['input', 'change']) cb.addEventListener(type, rec);");
    // A checkbox toggles before its click listeners run
    EXPECT_TRUE(page.script->pressElement(page.byId("cb"), 5, 5));
    EXPECT_EQ(page.eval("log.join() + ' ' + cb.checked"), "click sees true,input:cb,change:cb true");
    EXPECT_EQ(page.script->focusedElement(), page.byId("cb"));
    // A canceled click puts it back and fires no change
    page.eval("log = []; cb.onclick = function() { return false; }");
    EXPECT_FALSE(page.script->pressElement(page.byId("cb"), 5, 5));
    EXPECT_EQ(page.eval("log.join() + ' ' + cb.checked"), "click sees false true");
    page.eval("cb.onclick = null");
    // A label clicks its control
    page.eval("log = []");
    page.script->pressElement(page.byId("cblabel"), 5, 5);
    EXPECT_EQ(page.eval("cb.checked"), "false");
    EXPECT_EQ(page.eval("log.join()"), "click sees false,input:cb,change:cb");
    // Radios: the pressed one is checked, the group's other one not
    page.script->pressElement(page.byId("r2"), 5, 5);
    EXPECT_EQ(page.eval("[document.getElementById('r1').checked, document.getElementById('r2').checked].join()"), "false,true");

    // Pressing text that cannot take focus gives focus back to the page
    page.script->pressElement(page.byId("q"), 5, 5);
    EXPECT_EQ(page.script->focusedElement(), page.byId("q"));
    page.script->pressElement(page.byId("plain"), 5, 5);
    EXPECT_EQ(page.script->focusedElement(), nullptr);

    // Disabled buttons get no click
    page.eval("document.getElementById('lone').addEventListener('click', rec); log = []");
    page.script->pressElement(page.byId("lone"), 5, 5);
    EXPECT_EQ(page.eval("log.join()"), "");
}

TEST(Clicks, SubmitAndResetButtons) {
    Page page(kForm);
    page.eval("document.getElementById('q').value = 'changed'");
    page.script->pressElement(page.byId("go"), 5, 5);
    ASSERT_EQ(page.submissions.size(), 1u);
    EXPECT_NE(page.submissions[0].body.find("q=changed"), std::string::npos);
    page.script->pressElement(page.byId("clear"), 5, 5);
    EXPECT_EQ(formControlValue(page.byId("q")), "start");
    EXPECT_EQ(page.submissions.size(), 1u);
    // el.click() from a script activates too
    page.eval("document.getElementById('go').click()");
    EXPECT_EQ(page.submissions.size(), 2u);
}

TEST(Clicks, SpaceAndEnterOnFocusedButtons) {
    Page page(kForm);
    page.script->focusElement(page.byId("cb"));
    EXPECT_TRUE(page.script->keyDown(key(" ", "Space", 32), " ").consumed);
    EXPECT_TRUE(formControlChecked(page.byId("cb")));
    page.script->keyDown(key("Enter", "Enter", 13), "");
    EXPECT_TRUE(formControlChecked(page.byId("cb"))) << "Enter does not toggle a checkbox";
    page.script->focusElement(page.byId("go"));
    page.script->keyDown(key("Enter", "Enter", 13), "");
    EXPECT_EQ(page.submissions.size(), 1u);
}

TEST(Clicks, ListenerErrorsDoNotStopTheDefaultAction) {
    Page page(kForm);
    page.eval("document.getElementById('q').addEventListener('keydown', function() { throw new Error('boom'); })");
    page.script->focusElement(page.byId("q"));
    typeKey(page, 'z');
    EXPECT_EQ(formControlValue(page.byId("q")), "startz");
    ASSERT_FALSE(page.console.empty());
    EXPECT_NE(page.console.back().find("boom"), std::string::npos);
}

// ----------------------------------------------------------------------------
// Platform keys to DOM key values (the browser's mapping)
// ----------------------------------------------------------------------------

TEST(PageKeys, KeyCodeAndKeyValues) {
    using NXRender::KeyCode;
    NXRender::Modifiers none;
    NXRender::Modifiers shift;
    shift.shift = true;
    NXRender::Modifiers ctrl;
    ctrl.ctrl = true;

    KeyEventInit a = ZepraBrowser::domKeyFor(KeyCode::A, "a", none);
    EXPECT_EQ(a.key, "a");
    EXPECT_EQ(a.code, "KeyA");
    EXPECT_EQ(a.keyCode, 65);
    EXPECT_EQ(ZepraBrowser::domKeyFor(KeyCode::A, "A", shift).key, "A");
    // Ctrl+A types nothing; the key still says which letter
    KeyEventInit ctrlA = ZepraBrowser::domKeyFor(KeyCode::A, "", ctrl);
    EXPECT_EQ(ctrlA.key, "a");
    EXPECT_TRUE(ctrlA.ctrlKey);
    // Key up comes without text: Shift picks the shifted symbol
    EXPECT_EQ(ZepraBrowser::domKeyFor(KeyCode::Num1, "", shift).key, "!");
    EXPECT_EQ(ZepraBrowser::domKeyFor(KeyCode::Num1, "", none).code, "Digit1");
    EXPECT_EQ(ZepraBrowser::domKeyFor(KeyCode::Num1, "", none).keyCode, 49);
    EXPECT_EQ(ZepraBrowser::domKeyFor(KeyCode::Slash, "?", shift).key, "?");

    KeyEventInit enter = ZepraBrowser::domKeyFor(KeyCode::Enter, "", none);
    EXPECT_EQ(enter.key, "Enter");
    EXPECT_EQ(enter.keyCode, 13);
    KeyEventInit left = ZepraBrowser::domKeyFor(KeyCode::Left, "", none);
    EXPECT_EQ(left.key, "ArrowLeft");
    EXPECT_EQ(left.keyCode, 37);
    KeyEventInit space = ZepraBrowser::domKeyFor(KeyCode::Space, " ", none);
    EXPECT_EQ(space.key, " ");
    EXPECT_EQ(space.code, "Space");
    KeyEventInit f5 = ZepraBrowser::domKeyFor(KeyCode::F5, "", none);
    EXPECT_EQ(f5.key, "F5");
    EXPECT_EQ(f5.keyCode, 116);
    KeyEventInit shiftKey = ZepraBrowser::domKeyFor(KeyCode::Shift, "", shift);
    EXPECT_EQ(shiftKey.key, "Shift");
    EXPECT_EQ(shiftKey.location, 1);
    EXPECT_EQ(ZepraBrowser::domKeyFor(KeyCode::Unknown, "", none).key, "Unidentified");
}

namespace {
const char* kMousePage = R"(<!DOCTYPE html><html><body>
<div id="outer"><div id="a"><span id="a1">one</span></div><div id="b">two</div></div>
<input id="field"><p id="text">text</p>
</body></html>)";

const char* kMouseLogger = R"(
var log = [];
function rec(e) {
    var t = e.currentTarget.id || e.currentTarget.nodeName;
    log.push(e.type + ':' + t + (e.relatedTarget ? '<' + (e.relatedTarget.id || '?') : ''));
}
for (var id of ['outer', 'a', 'a1', 'b'])
    for (var type of ['mousedown', 'mouseup', 'click', 'mouseover', 'mouseout', 'mouseenter', 'mouseleave'])
        document.getElementById(id).addEventListener(type, rec);
)";
}  // namespace

TEST(Mouse, PressAndReleaseOrder) {
    Page page(kMousePage);
    page.eval(kMouseLogger);
    EXPECT_TRUE(page.script->mouseDown(page.byId("a1"), 5, 5));
    EXPECT_EQ(page.eval("log.join(' ')"), "mousedown:a1 mousedown:a mousedown:outer");
    page.eval("log = []");
    MouseUpResult up = page.script->mouseUp(page.byId("a1"), 5, 5);
    EXPECT_TRUE(up.clicked);
    EXPECT_FALSE(up.canceled);
    EXPECT_EQ(page.eval("log.join(' ')"), "mouseup:a1 mouseup:a mouseup:outer click:a1 click:a click:outer");
    // mousedown carries the held button, mouseup none
    page.eval("var buttons = []; document.addEventListener('mousedown', function (e) { buttons.push(e.buttons, e.button, e.detail); });"
              "document.addEventListener('mouseup', function (e) { buttons.push(e.buttons); });");
    page.script->mouseDown(page.byId("b"), 1, 2);
    page.script->mouseUp(page.byId("b"), 1, 2);
    EXPECT_EQ(page.eval("buttons.join()"), "1,0,1,0");
}

TEST(Mouse, ClickGoesWherePressAndReleaseMeet) {
    Page page(kMousePage);
    page.eval(kMouseLogger);
    // Pressed on #a1, released on #b: the click is at their common ancestor
    page.script->mouseDown(page.byId("a1"), 5, 5);
    page.eval("log = []");
    MouseUpResult up = page.script->mouseUp(page.byId("b"), 5, 5);
    EXPECT_TRUE(up.clicked);
    EXPECT_EQ(page.eval("log.join(' ')"), "mouseup:b mouseup:outer click:outer");
    // Released off the page: mouseup nowhere, no click
    page.script->mouseDown(page.byId("a1"), 5, 5);
    up = page.script->mouseUp(nullptr, 5, 5);
    EXPECT_FALSE(up.clicked);
    // A release without a press clicks nothing
    page.eval("log = []");
    up = page.script->mouseUp(page.byId("b"), 5, 5);
    EXPECT_FALSE(up.clicked);
    EXPECT_EQ(page.eval("log.join(' ')"), "mouseup:b mouseup:outer");
    // A canceled click is reported (the browser keeps links from following it)
    page.eval("document.getElementById('b').addEventListener('click', function (e) { e.preventDefault(); })");
    page.script->mouseDown(page.byId("b"), 5, 5);
    EXPECT_TRUE(page.script->mouseUp(page.byId("b"), 5, 5).canceled);
}

TEST(Mouse, CanceledMousedownKeepsFocus) {
    Page page(kMousePage);
    page.script->mouseDown(page.byId("field"), 5, 5);
    page.script->mouseUp(page.byId("field"), 5, 5);
    EXPECT_EQ(page.script->focusedElement(), page.byId("field"));
    page.eval("document.getElementById('text').addEventListener('mousedown', function (e) { e.preventDefault(); })");
    page.script->mouseDown(page.byId("text"), 5, 5);
    EXPECT_EQ(page.script->focusedElement(), page.byId("field"));
    page.script->mouseUp(page.byId("text"), 5, 5);
    // Without the listener, pressing text gives focus back to the page
    page.script->mouseDown(page.byId("outer"), 5, 5);
    EXPECT_EQ(page.script->focusedElement(), nullptr);
}

TEST(Mouse, OverOutEnterLeave) {
    Page page(kMousePage);
    page.eval(kMouseLogger);
    page.eval("var moves = 0; document.getElementById('a1').addEventListener('mousemove', function () { moves++; })");
    page.script->mouseMove(page.byId("a1"), 5, 5, false);
    EXPECT_EQ(page.eval("log.join(' ')"),
              "mouseover:a1 mouseover:a mouseover:outer mouseenter:outer mouseenter:a mouseenter:a1");
    page.eval("log = []");
    page.script->mouseMove(page.byId("a1"), 6, 5, false);
    EXPECT_EQ(page.eval("log.join(' ') + '|' + moves"), "|2");
    // From #a1 to #b: leave #a1 and #a, not #outer, which holds both
    page.script->mouseMove(page.byId("b"), 7, 5, false);
    EXPECT_EQ(page.eval("log.join(' ')"),
              "mouseout:a1<b mouseout:a<b mouseout:outer<b mouseleave:a1<b mouseleave:a<b "
              "mouseover:b<a1 mouseover:outer<a1 mouseenter:b<a1");
    page.eval("log = []");
    // Off the page
    page.script->mouseMove(nullptr, 0, 0, false);
    EXPECT_EQ(page.eval("log.join(' ')"), "mouseout:b mouseout:outer mouseleave:b mouseleave:outer");
}

// ----------------------------------------------------------------------------
// Drag and drop
// ----------------------------------------------------------------------------

namespace {
const char* kDragPage = R"(<!DOCTYPE html><html><body>
<div id="card" draggable="true"><span id="label">Card</span></div>
<div id="lane">lane</div><div id="other">other</div>
<a id="link" href="/docs/page.html">docs</a><a id="nodrag" href="/x" draggable="false">x</a>
<input id="field" value="ab"><input id="ro" readonly>
<p id="plain">plain</p>
</body></html>)";

const char* kDragLogger = R"(
var log = [];
function rec(e) {
    var t = e.currentTarget.id || e.currentTarget.nodeName;
    if (e.currentTarget !== e.target) return;
    log.push(e.type + ':' + t);
}
for (var id of ['card', 'lane', 'other', 'link', 'field'])
    for (var type of ['dragstart', 'drag', 'dragenter', 'dragleave', 'dragover', 'drop', 'dragend',
                      'mousedown', 'mouseup', 'click', 'mousemove', 'mouseover'])
        document.getElementById(id).addEventListener(type, rec);
)";
}  // namespace

TEST(DragAndDrop, FullSequenceAndData) {
    Page page(kDragPage);
    page.eval(kDragLogger);
    page.eval("var seen = [];"
              "document.getElementById('card').addEventListener('dragstart', function (e) {"
              "  e.dataTransfer.setData('text/plain', 'card-1'); e.dataTransfer.setData('application/x-card', '{\"id\":1}');"
              "  e.dataTransfer.effectAllowed = 'move';"
              "  seen.push(e instanceof DragEvent, e instanceof MouseEvent, e.dataTransfer instanceof DataTransfer); });"
              "var lane = document.getElementById('lane');"
              "lane.addEventListener('dragover', function (e) {"
              "  seen.push('over:' + e.dataTransfer.types.join('+') + ':' + JSON.stringify(e.dataTransfer.getData('text/plain')));"
              "  e.preventDefault(); e.dataTransfer.dropEffect = 'move'; });"
              "lane.addEventListener('drop', function (e) {"
              "  e.preventDefault(); seen.push('drop:' + e.dataTransfer.getData('text') + ':' + e.dataTransfer.getData('application/x-card'));"
              "  e.dataTransfer.setData('text/plain', 'changed'); });"
              "document.getElementById('card').addEventListener('dragend', function (e) {"
              "  seen.push('end:' + e.dataTransfer.dropEffect + ':' + e.dataTransfer.getData('text/plain')); });");
    page.script->mouseDown(page.byId("label"), 10, 10);
    // Within the threshold: a plain mouse move
    page.script->mouseMove(page.byId("label"), 12, 11, true);
    EXPECT_FALSE(page.script->dragging());
    page.eval("log = []");
    // Past it: dragstart, then the first drag/dragenter/dragover
    page.script->mouseMove(page.byId("card"), 20, 10, true);
    EXPECT_TRUE(page.script->dragging());
    page.script->mouseMove(page.byId("lane"), 30, 40, true);
    page.script->mouseMove(page.byId("lane"), 31, 41, true);
    MouseUpResult up = page.script->mouseUp(page.byId("lane"), 31, 41);
    EXPECT_FALSE(up.clicked);
    EXPECT_FALSE(page.script->dragging());
    EXPECT_EQ(page.eval("log.join(' ')"),
              "dragstart:card drag:card dragenter:card dragover:card "
              "drag:card dragenter:lane dragleave:card dragover:lane "
              "drag:card dragover:lane drop:lane dragend:card");
    // Data is readable in dragstart's listener and drop only; drop cannot change it
    EXPECT_EQ(page.eval("seen.join(' | ')"),
              "true | true | true | over:text/plain+application/x-card:\"\" | over:text/plain+application/x-card:\"\" | "
              "drop:card-1:{\"id\":1} | end:move:");
}

TEST(DragAndDrop, NoDropWithoutAcceptingTarget) {
    Page page(kDragPage);
    page.eval(kDragLogger);
    page.eval("var effect; document.getElementById('card').addEventListener('dragend', function (e) { effect = e.dataTransfer.dropEffect; });");
    page.script->mouseDown(page.byId("card"), 0, 0);
    page.script->mouseMove(page.byId("other"), 0, 30, true);
    page.eval("log = []");
    page.script->mouseUp(page.byId("other"), 0, 30);
    EXPECT_EQ(page.eval("log.join(' ') + ' ' + effect"), "dragleave:other dragend:card none");
    // Released off the page
    page.script->mouseDown(page.byId("card"), 0, 0);
    page.script->mouseMove(page.byId("lane"), 0, 30, true);
    page.eval("log = []");
    page.script->mouseUp(nullptr, 0, 900);
    EXPECT_EQ(page.eval("log.join(' ')"), "dragleave:lane dragend:card");
    // effectAllowed rules out the dropEffect the target asks for
    page.eval("document.getElementById('card').addEventListener('dragstart', function (e) { e.dataTransfer.effectAllowed = 'copy'; });"
              "document.getElementById('lane').addEventListener('dragover', function (e) { e.preventDefault(); e.dataTransfer.dropEffect = 'move'; });");
    page.script->mouseDown(page.byId("card"), 0, 0);
    page.script->mouseMove(page.byId("lane"), 0, 30, true);
    page.eval("log = []");
    page.script->mouseUp(page.byId("lane"), 0, 30);
    EXPECT_EQ(page.eval("log.join(' ') + ' ' + effect"), "dragleave:lane dragend:card none");
}

TEST(DragAndDrop, WhatStartsADrag) {
    Page page(kDragPage);
    page.eval(kDragLogger);
    // A canceled dragstart: the press goes on as a click
    page.eval("var stop = function (e) { e.preventDefault(); };"
              "document.getElementById('card').addEventListener('dragstart', stop);");
    page.script->mouseDown(page.byId("card"), 0, 0);
    page.script->mouseMove(page.byId("card"), 30, 0, true);
    EXPECT_FALSE(page.script->dragging());
    EXPECT_TRUE(page.script->mouseUp(page.byId("card"), 30, 0).clicked);
    page.eval("document.getElementById('card').removeEventListener('dragstart', stop)");
    // A canceled mousedown starts no drag
    page.eval("document.getElementById('card').addEventListener('mousedown', stop)");
    page.script->mouseDown(page.byId("card"), 0, 0);
    page.script->mouseMove(page.byId("card"), 30, 0, true);
    EXPECT_FALSE(page.script->dragging());
    page.script->mouseUp(page.byId("card"), 30, 0);
    // Plain elements and draggable="false" links do not drag; links do, with their URL
    page.script->mouseDown(page.byId("plain"), 0, 0);
    page.script->mouseMove(page.byId("plain"), 30, 0, true);
    EXPECT_FALSE(page.script->dragging());
    page.script->mouseUp(page.byId("plain"), 30, 0);
    page.script->mouseDown(page.byId("nodrag"), 0, 0);
    page.script->mouseMove(page.byId("nodrag"), 30, 0, true);
    EXPECT_FALSE(page.script->dragging());
    page.script->mouseUp(page.byId("nodrag"), 30, 0);
    page.eval("var url; document.getElementById('lane').addEventListener('dragover', function (e) { e.preventDefault(); });"
              "document.getElementById('lane').addEventListener('drop', function (e) { url = e.dataTransfer.getData('URL') + ' ' + e.dataTransfer.getData('text/uri-list'); });");
    page.script->mouseDown(page.byId("link"), 0, 0);
    page.script->mouseMove(page.byId("lane"), 30, 0, true);
    EXPECT_TRUE(page.script->dragging());
    MouseUpResult up = page.script->mouseUp(page.byId("lane"), 30, 0);
    EXPECT_FALSE(up.clicked);   // the link is not followed
    EXPECT_EQ(page.eval("url"), "/docs/page.html /docs/page.html");
}

TEST(DragAndDrop, TextFieldsTakePlainText) {
    Page page(kDragPage);
    page.eval("var events = []; var f = document.getElementById('field');"
              "f.addEventListener('beforeinput', function (e) { events.push(e.type + ':' + e.inputType + ':' + e.data); });"
              "f.addEventListener('input', function (e) { events.push(e.type + ':' + f.value); });"
              "document.getElementById('card').addEventListener('dragstart', function (e) { e.dataTransfer.setData('text/plain', 'cd'); });");
    page.script->mouseDown(page.byId("card"), 0, 0);
    page.script->mouseMove(page.byId("field"), 0, 30, true);
    page.script->mouseUp(page.byId("field"), 0, 30);
    EXPECT_EQ(page.eval("events.join(' ') + ' ' + (document.activeElement === f)"),
              "beforeinput:insertFromDrop:cd input:abcd true");
    // A read-only field does not
    page.script->mouseDown(page.byId("card"), 0, 0);
    page.script->mouseMove(page.byId("ro"), 0, 30, true);
    page.script->mouseUp(page.byId("ro"), 0, 30);
    EXPECT_EQ(page.eval("document.getElementById('ro').value"), "");
}

TEST(DragAndDrop, ScriptMadeDataTransfer) {
    Page page(kDragPage);
    EXPECT_EQ(page.eval("var dt = new DataTransfer(); dt.setData('Text', 'x'); dt.setData('text/html', '<b>');"
                        "dt.clearData('text/html'); var ev = new DragEvent('drop', { dataTransfer: dt });"
                        "[dt.types.join(), dt.getData('text/plain'), dt.dropEffect, dt.effectAllowed, ev.dataTransfer === dt,"
                        " new DragEvent('dragover').dataTransfer, dt.files.length].join()"),
              "text/plain,x,none,uninitialized,true,,0");
}

// A background tab is not unloaded while this holds (tab_unload.hpp)
TEST(UnsavedInput, OnlyWhatTheUserChanged) {
    Page page("<input id=t value=ab><textarea id=a>x</textarea><input type=checkbox id=c>"
              "<select id=s><option>1<option>2</select><input id=js>");
    EXPECT_FALSE(hasUnsavedInput(page.doc.get()));
    page.eval("document.getElementById('js').value = 'set by a script'");
    EXPECT_FALSE(hasUnsavedInput(page.doc.get()));

    page.eval("document.getElementById('t').focus()");
    ASSERT_TRUE(page.script->insertText("c"));
    EXPECT_TRUE(hasUnsavedInput(page.doc.get()));
    page.eval("document.getElementById('t').value = 'ab'");   // the page took it (sent it) and cleared up
    EXPECT_FALSE(hasUnsavedInput(page.doc.get()));

    page.eval("document.getElementById('a').focus()");
    ASSERT_TRUE(page.script->insertText("y"));
    EXPECT_TRUE(hasUnsavedInput(page.doc.get()));
    page.eval("document.getElementById('a').value = 'x'");
    EXPECT_FALSE(hasUnsavedInput(page.doc.get()));

    page.script->mouseDown(page.byId("c"), 0, 0);
    page.script->mouseUp(page.byId("c"), 0, 0);
    EXPECT_TRUE(hasUnsavedInput(page.doc.get()));
    page.script->mouseDown(page.byId("c"), 0, 0);
    page.script->mouseUp(page.byId("c"), 0, 0);
    EXPECT_FALSE(hasUnsavedInput(page.doc.get()));

    ASSERT_TRUE(page.script->chooseOption(page.byId("s"), 1));
    EXPECT_TRUE(hasUnsavedInput(page.doc.get()));
}

// The Tab key (HTML 6.6.4)

namespace {

/// The ids Tab stops at from `from` on, to the end
std::string stops(Page& page, bool backward = false, const DOMNode* from = nullptr) {
    auto rendered = [](const DOMElement* e) { return !e->hasAttribute("hidden"); };
    std::string out;
    for (int i = 0; i < 50; i++) {
        const DOMElement* next = nextFocusStop(*page.doc, from, backward, rendered);
        if (!next) return out;
        out += (out.empty() ? "" : " ") + next->getAttribute("id");
        from = next;
    }
    return out + " ...";
}

}  // namespace

TEST(FocusOrder, TabindexThenTheTree) {
    Page page(R"(<body><input id=a><a id=none>x</a><a id=b href=/x>x</a><div id=two tabindex=2>x</div>
<div id=zero tabindex=0>x</div><div id=bad tabindex=x>x</div><button id=skip tabindex=-1>x</button><button id=off disabled>x</button>
<input id=hid type=hidden><input id=gone hidden><div inert><input id=inert></div><textarea id=t></textarea><div id=one tabindex=1>x</div>
<div id=twice tabindex=2>x</div><div id=edit contenteditable>x</div><details><summary id=sum>x</summary><summary id=second>x</summary></details>
<iframe id=f></iframe></body>)");
    EXPECT_EQ(stops(page), "one two twice a b zero t edit sum f");
    EXPECT_EQ(stops(page, true), "f sum edit t zero b a twice two one");
}

TEST(FocusOrder, StartsFromWhatIsNoStop) {
    Page page("<body><input id=a><p id=p>text <a id=l href=/x>x</a></p><button id=skip tabindex=-1>x</button><input id=b></body>");
    EXPECT_EQ(stops(page, false, page.byId("p")), "l b");
    EXPECT_EQ(stops(page, true, page.byId("p")), "a");
    EXPECT_EQ(stops(page, false, page.byId("skip")), "b");
    EXPECT_EQ(stops(page, true, page.byId("skip")), "l a");
    EXPECT_EQ(stops(page, false, page.byId("p")->firstChild()), "l b");
}

TEST(FocusOrder, OneStopForARadioGroup) {
    Page page(R"(<body><input id=a><input id=r1 type=radio name=g><input id=r2 type=radio name=g><input id=r3 type=radio name=g>
<input id=x type=radio name=h><input id=y type=radio name=h checked><input id=lone type=radio><input id=b></body>)");
    EXPECT_EQ(stops(page), "a r1 y lone b");
    EXPECT_EQ(stops(page, true), "b lone y r3 a");
    // From inside of a group Tab leaves it
    EXPECT_EQ(stops(page, false, page.byId("r2")), "y lone b");
    EXPECT_EQ(stops(page, true, page.byId("x")), "r3 a");
}

TEST(FocusOrder, ARadioGroupIsOfOneFormAndOneTree) {
    Page page(R"(<body><form id=f><input id=p type=radio name=g><input id=q type=radio name=g></form>
<form><input id=r type=radio name=g checked></form><input id=s type=radio name=g><input id=far type=radio name=g form=f checked>
<div id=host></div><input id=u type=radio name=g></body>)");
    page.eval("document.getElementById('host').attachShadow({mode: 'open'}).innerHTML = '<input id=in type=radio name=g>'");
    EXPECT_EQ(stops(page), "r s far in");
    EXPECT_EQ(stops(page, true), "u in far r");
}

TEST(FocusOrder, ShadowTreesAndSlotsAreScopes) {
    Page page("<body><input id=a><div id=host><input id=light tabindex=3><b>x</b><input id=lost slot=nowhere></div>"
              "<div id=shut tabindex=-1></div><input id=z tabindex=0></body>");
    page.eval("document.getElementById('host').attachShadow({mode: 'open'}).innerHTML ="
              " '<input id=s1><slot></slot><input id=s2 tabindex=1>';"
              "document.getElementById('shut').attachShadow({mode: 'open'}).innerHTML = '<input id=in1><input id=in2>';");
    EXPECT_EQ(stops(page), "a s2 s1 light z");
    EXPECT_EQ(stops(page, true), "z light s1 s2 a");
    const DOMNode* inside = page.byId("shut")->shadowRoot()->firstChild();
    EXPECT_EQ(stops(page, false, inside), "in2 z");
    // What no slot shows is where its host is
    EXPECT_EQ(stops(page, true, page.byId("lost")), "a");
}

TEST(UserInput, EnterFollowsAFocusedLink) {
    Page page("<body><a id=a href=/next target=side>x</a><a id=file href=/f download='n.txt'>x</a></body>");
    page.script->focusElement(page.byId("a"));
    KeyResult r = page.script->keyDown(key("Enter", "Enter", 13), "");
    EXPECT_TRUE(r.onLink);
    EXPECT_TRUE(r.consumed);
    EXPECT_EQ(r.linkHref + "|" + r.linkTarget, "/next|side");
    EXPECT_FALSE(r.linkDownload.has_value());
    EXPECT_FALSE(page.script->keyDown(key(" ", "Space", 32), " ").consumed);   // scrolls
    page.eval("document.getElementById('a').onclick = function (e) { e.preventDefault(); }");
    EXPECT_FALSE(page.script->keyDown(key("Enter", "Enter", 13), "").onLink);
    page.script->focusElement(page.byId("file"));
    EXPECT_EQ(page.script->keyDown(key("Enter", "Enter", 13), "").linkDownload.value_or("none"), "n.txt");
    page.script->mouseDown(page.byId("file"), 1, 1);
    EXPECT_EQ(page.script->mouseUp(page.byId("file"), 1, 1).linkDownload.value_or("none"), "n.txt");
}

TEST(UserInput, ArrowsMoveThroughARadioGroup) {
    Page page("<body><input id=r1 type=radio name=g checked><input id=r2 type=radio name=g disabled><input id=r3 type=radio name=g></body>");
    page.eval("var log = []; document.addEventListener('change', function (e) { log.push(e.target.id); });");
    page.script->focusElement(page.byId("r1"));
    EXPECT_TRUE(page.script->keyDown(key("ArrowDown", "ArrowDown", 40), "").consumed);
    EXPECT_EQ(page.script->focusedElement(), page.byId("r3"));
    EXPECT_TRUE(formControlChecked(page.byId("r3")));
    page.script->keyDown(key("ArrowRight", "ArrowRight", 39), "");   // around
    page.script->keyDown(key("ArrowUp", "ArrowUp", 38), "");
    EXPECT_EQ(page.eval("log.join()"), "r3,r1,r3");
}

TEST(UserInput, ASummaryOpensItsDetails) {
    Page page("<body><details id=d><summary id=s>x <a id=l href=/x>y</a></summary><p>z</p></details></body>");
    page.eval("var d = document.getElementById('d'), log = [];"
              "d.addEventListener('toggle', function (e) { log.push(e.oldState + e.newState + d.open); });");
    page.script->focusElement(page.byId("s"));
    EXPECT_TRUE(page.script->keyDown(key("Enter", "Enter", 13), "").consumed);
    EXPECT_EQ(page.eval("d.open"), "true");
    page.script->pressElement(page.byId("s"), 1, 1);
    EXPECT_EQ(page.eval("log.join()"), "closedopentrue,openclosedfalse");
    page.script->pressElement(page.byId("l"), 1, 1);   // the link takes the click
    EXPECT_EQ(page.eval("d.open"), "false");
}

// The click goes from what a slot shows, and out of shadow trees, to the summary
TEST(UserInput, ALabelNeverClicksItselfOrWhatIsAroundIt) {
    Page page("<body><label id=same for=same>x</label><div id=panel><label id=in for=panel>x</label></div>"
              "<button id=b><label id=inb for=b>x</label></button><label id=l for=c>x</label><input id=c type=checkbox></body>");
    page.eval("var n = {}; ['same', 'panel', 'b', 'c'].forEach(function (id) {"
              " document.getElementById(id).addEventListener('click', function () { n[id] = (n[id] || 0) + 1; }); });"
              "['same', 'in', 'inb', 'l'].forEach(function (id) { document.getElementById(id).click(); });");
    EXPECT_EQ(page.eval("[n.same, n.panel, n.b, n.c, document.getElementById('c').checked].join()"), "1,1,1,1,true");
}

TEST(UserInput, ASummaryAroundASlotOrAShadowTreeTakesTheClick) {
    Page page("<body><div id=host><span id=light slot=summary>More</span></div>"
              "<details id=d><summary id=s><span id=icon></span></summary></details>"
              "<label><button id=b type=button><span id=inner></span></button></label></body>");
    page.eval("var root = document.getElementById('host').attachShadow({mode: 'open'}), clicks = 0;"
              "root.innerHTML = '<details><summary id=sum><slot name=summary></slot></summary><p>x</p></details>';"
              "['icon', 'inner'].forEach(function (id) { document.getElementById(id).attachShadow({mode: 'open'}).innerHTML = '<b>x</b>'; });"
              "document.getElementById('b').onclick = function () { clicks++; };");
    page.script->pressElement(page.byId("light"), 1, 1);
    EXPECT_EQ(page.eval("root.firstChild.open"), "true");
    ASSERT_NE(page.script->focusedElement(), nullptr);
    EXPECT_EQ(page.script->focusedElement()->getAttribute("id"), "sum");
    auto shadowOf = [&](const char* id) { return static_cast<DOMElement*>(page.byId(id)->shadowRoot()->firstChild()); };
    page.script->pressElement(shadowOf("icon"), 1, 1);
    EXPECT_EQ(page.eval("document.getElementById('d').open"), "true");
    EXPECT_EQ(page.script->focusedElement(), page.byId("s"));
    // A click in the control of a label is not one more click of it
    page.script->pressElement(shadowOf("inner"), 1, 1);
    EXPECT_EQ(page.eval("clicks"), "1");
}

TEST(UserInput, AFrameWithTheFocusHasNoRing) {
    Page page("<body><iframe id=f></iframe></body>");
    for (int i = 0; i < 2; i++) {
        if (i) page.script->focusFromKeyboard(page.byId("f"));
        else page.script->focusElement(page.byId("f"));   // (its page was clicked)
        ASSERT_EQ(page.script->focusedElement(), page.byId("f"));
        EXPECT_FALSE(interactionState().focusVisible);
        page.script->focusElement(nullptr);
    }
}

TEST(UserInput, FocusVisibleIsForTheKeyboardAndTextFields) {
    Page page("<body><button id=b>x</button><input id=i><button id=c>x</button></body>");
    const std::string visible = "var v = document.querySelector(':focus-visible'); v ? v.id : 'none'";
    page.script->pressElement(page.byId("b"), 1, 1);
    EXPECT_EQ(page.eval(visible), "none");
    EXPECT_EQ(page.eval("document.querySelector(':focus').id"), "b");
    page.script->pressElement(page.byId("i"), 1, 1);
    EXPECT_EQ(page.eval(visible), "i");
    page.script->focusFromKeyboard(page.byId("c"));
    EXPECT_EQ(page.eval(visible), "c");
}

TEST(UserInput, TheWindowHearsThatTheFocusCameAndWent) {
    using Events = ScriptContext::WindowFocusEvents;
    Page page("<body><input id=i></body>");
    page.eval("var i = document.getElementById('i'), log = []; i.focus();"
              "['focus', 'blur'].forEach(function (t) {"
              "  window.addEventListener(t, function (e) { log.push('w' + t + (e.target === window) + document.hasFocus()); });"
              "  i.addEventListener(t, function () { log.push('i' + t); }); });");
    page.script->setWindowFocus(false, false, Events::WindowAndElement);
    EXPECT_EQ(page.eval("log.join()"), "iblur,wblurtruefalse");
    EXPECT_EQ(page.eval("document.activeElement === i"), "true");
    page.script->setWindowFocus(false, false, Events::WindowAndElement);   // nothing new
    page.script->setWindowFocus(true, true, Events::WindowAndElement);
    EXPECT_EQ(page.eval("log.slice(2).join()"), "wfocustruetrue,ifocus");
    // Into a frame of it: the document still has the focus
    page.script->setWindowFocus(true, false, Events::Window);
    EXPECT_EQ(page.eval("log.slice(4).join() + document.hasFocus()"), "wblurtruetruetrue");
}
