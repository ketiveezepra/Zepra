// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * js_dialog_test.cpp - alert/confirm/prompt answered by a test driver in
 * place of the browser's nested event loop, background-tab and suppressed
 * dialogs, the dialog's keys, clicks, text wrapping and layout, the pop-up
 * bookkeeping, and the page APIs: window.open and its WindowProxy,
 * navigator.userActivation, the "denied" permission APIs and beforeunload.
 * No window.
 */

#include <gtest/gtest.h>

#include "browser/dom.hpp"
#include "html/html_parser.hpp"
#include "scripting/script_context.hpp"

#include "js_dialogs.hpp"
#include "user_activation.hpp"

#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

// Viewport size the layout engine reads (zepra_browser.cpp defines these)
int g_width = 1280;
int g_height = 800;

using namespace ZepraBrowser;
using namespace Zepra::WebCore;
namespace JD = ZepraBrowser::JsDialogs;
using NXRender::KeyCode;

namespace {

// Every character is 7px wide (bytes, so multi-byte characters are wider: fine for cuts)
float measure7(const std::string& s) {
    size_t points = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0) != 0x80) ++points;
    }
    return 7.0f * points;
}

struct FakeClock {
    double now = 1000000;
    FakeClock() {
        UA::clearAll();
        UA::setClock([this] { return now; });
    }
    ~FakeClock() {
        UA::setClock(nullptr);
        UA::clearAll();
    }
};

// The browser's wiring, with a driver in place of the user
struct Driver {
    JD::Controller controller;
    int activeTab = 1;
    std::vector<JD::Request> shown;
    std::function<void(JD::Dialog&)> answer = [](JD::Dialog& d) { d.done = true; };

    Driver() {
        controller.setRunner([this](JD::Dialog& dialog) {
            shown.push_back(dialog.request);
            answer(dialog);
        });
    }
    JD::Answer ask(JD::Kind kind, int tab, JD::PageHistory* history, const std::string& message = "m",
                   const std::string& defaultValue = "") {
        JD::Request r;
        r.kind = kind;
        r.tabId = tab;
        r.origin = "example.com";
        r.message = message;
        r.defaultValue = defaultValue;
        return controller.run(r, activeTab, history);
    }
};

struct Page {
    std::unique_ptr<DOMDocument> doc;
    std::unique_ptr<ScriptContext> script;
    std::vector<NavigationRequest> navigations;

    explicit Page(const std::string& html = "<html><body></body></html>") {
        HTMLParser parser;
        doc = parser.parse(html);
        script = std::make_unique<ScriptContext>();
        script->setConsoleHandler([](const std::string&, const std::string&) {});
        script->initialize(doc.get());
        script->setPageUrl("https://example.com/app/");
        script->setNavigationHandler([this](const NavigationRequest& r) { navigations.push_back(r); });
    }
    std::string eval(const std::string& code) {
        ScriptResult r = script->evaluate(code, "test.js");
        EXPECT_TRUE(r.success) << r.error << "\n  in: " << code;
        return r.success ? r.value : "<error: " + r.error + ">";
    }
    // The page's dialogs go through a controller, as installPageDialogs wires them
    void wire(Driver& driver, int tabId) {
        ScriptContext* page = script.get();
        script->setAlertHandler([&driver, page, tabId](const std::string& m) {
            driver.ask(JD::Kind::Alert, tabId, &page->dialogHistory(), m);
        });
        script->setConfirmHandler([&driver, page, tabId](const std::string& m) {
            return driver.ask(JD::Kind::Confirm, tabId, &page->dialogHistory(), m).accepted;
        });
        script->setPromptHandler([&driver, page, tabId](const std::string& m, const std::string& d) -> std::optional<std::string> {
            JD::Answer a = driver.ask(JD::Kind::Prompt, tabId, &page->dialogHistory(), m, d);
            if (!a.accepted) return std::nullopt;
            return a.text;
        });
    }
};

}  // namespace

// ---------------------------------------------------------------------------
// The controller
// ---------------------------------------------------------------------------

TEST(JsDialogs, ConfirmReturnsWhatTheUserChose) {
    FakeClock clock;
    Driver driver;
    JD::PageHistory history;
    driver.answer = [&](JD::Dialog&) { driver.controller.finish(true); };
    EXPECT_TRUE(driver.ask(JD::Kind::Confirm, 1, &history).accepted);
    driver.answer = [&](JD::Dialog&) { driver.controller.finish(false); };
    EXPECT_FALSE(driver.ask(JD::Kind::Confirm, 1, &history).accepted);
    ASSERT_EQ(driver.shown.size(), 2u);
    EXPECT_EQ(driver.shown[0].kind, JD::Kind::Confirm);
    EXPECT_FALSE(driver.controller.open());
}

TEST(JsDialogs, PromptGivesTheFieldsText) {
    FakeClock clock;
    Driver driver;
    driver.answer = [&](JD::Dialog& d) {
        EXPECT_EQ(d.field.text(), "default");
        EXPECT_EQ(d.focus, JD::Focus::Field);
        d.field.selectAll();
        d.field.insert("typed");
        driver.controller.finish(true);
    };
    JD::Answer a = driver.ask(JD::Kind::Prompt, 1, nullptr, "Name?", "default");
    EXPECT_TRUE(a.accepted);
    EXPECT_EQ(a.text, "typed");
    driver.answer = [&](JD::Dialog&) { driver.controller.cancel(); };
    a = driver.ask(JD::Kind::Prompt, 1, nullptr, "Name?", "default");
    EXPECT_FALSE(a.accepted);
    EXPECT_EQ(a.text, "");
}

TEST(JsDialogs, BackgroundTabGetsCancelAtOnce) {
    FakeClock clock;
    Driver driver;
    driver.activeTab = 1;
    driver.answer = [&](JD::Dialog&) { driver.controller.finish(true); };
    EXPECT_FALSE(driver.ask(JD::Kind::Confirm, 2, nullptr).accepted);
    EXPECT_FALSE(driver.ask(JD::Kind::Prompt, 2, nullptr).accepted);
    EXPECT_TRUE(driver.shown.empty());   // nothing was shown
}

TEST(JsDialogs, NoRunnerOrUnfinishedIsCancel) {
    JD::Controller bare;
    JD::Request r;
    r.kind = JD::Kind::Confirm;
    r.tabId = 1;
    EXPECT_FALSE(bare.run(r, 1, nullptr).accepted);
    Driver driver;
    driver.answer = [](JD::Dialog&) {};   // the loop ended (window closed) without an answer
    EXPECT_FALSE(driver.ask(JD::Kind::Confirm, 1, nullptr).accepted);
}

TEST(JsDialogs, NoDialogInsideADialog) {
    FakeClock clock;
    Driver driver;
    bool innerAccepted = true;
    driver.answer = [&](JD::Dialog&) {
        innerAccepted = driver.ask(JD::Kind::Confirm, 1, nullptr).accepted;
        driver.controller.finish(true);
    };
    EXPECT_TRUE(driver.ask(JD::Kind::Confirm, 1, nullptr).accepted);
    EXPECT_FALSE(innerAccepted);
    EXPECT_EQ(driver.shown.size(), 1u);
}

TEST(JsDialogs, ThirdDialogIn10sOffersToStopThem) {
    FakeClock clock;
    Driver driver;
    JD::PageHistory history;
    std::vector<bool> offered;
    driver.answer = [&](JD::Dialog& d) {
        offered.push_back(d.offerSuppress);
        driver.controller.finish(true);
    };
    driver.ask(JD::Kind::Alert, 1, &history);
    clock.now += 1000;
    driver.ask(JD::Kind::Alert, 1, &history);
    clock.now += 1000;
    driver.ask(JD::Kind::Alert, 1, &history);
    ASSERT_EQ(offered.size(), 3u);
    EXPECT_FALSE(offered[0]);
    EXPECT_FALSE(offered[1]);
    EXPECT_TRUE(offered[2]);
    // After a quiet 10 s it starts again
    clock.now += JD::kSuppressWindowMs + 1;
    driver.ask(JD::Kind::Alert, 1, &history);
    EXPECT_FALSE(offered.back());
}

TEST(JsDialogs, TickedSuppressStopsThePagesDialogs) {
    FakeClock clock;
    Driver driver;
    JD::PageHistory history;
    driver.answer = [&](JD::Dialog& d) {
        if (d.offerSuppress) driver.controller.toggleSuppress();
        driver.controller.finish(true);
    };
    for (int i = 0; i < 3; ++i) driver.ask(JD::Kind::Confirm, 1, &history);
    EXPECT_TRUE(history.suppressed);
    size_t shown = driver.shown.size();
    EXPECT_FALSE(driver.ask(JD::Kind::Confirm, 1, &history).accepted);
    EXPECT_EQ(driver.shown.size(), shown);
    // Another page is not affected, and the leave question still asks
    JD::PageHistory other;
    EXPECT_TRUE(driver.ask(JD::Kind::Confirm, 1, &other).accepted);
    EXPECT_TRUE(driver.ask(JD::Kind::LeavePage, 1, &history).accepted);
}

TEST(JsDialogs, SuppressNotTickedKeepsAsking) {
    FakeClock clock;
    Driver driver;
    JD::PageHistory history;
    driver.answer = [&](JD::Dialog&) { driver.controller.finish(true); };
    for (int i = 0; i < 5; ++i) driver.ask(JD::Kind::Alert, 1, &history);
    EXPECT_FALSE(history.suppressed);
    EXPECT_EQ(driver.shown.size(), 5u);
}

TEST(JsDialogs, Keys) {
    FakeClock clock;
    Driver driver;
    // Enter is OK, Escape Cancel
    driver.answer = [&](JD::Dialog&) { driver.controller.key(KeyCode::Enter, "", false, false); };
    EXPECT_TRUE(driver.ask(JD::Kind::Confirm, 1, nullptr).accepted);
    driver.answer = [&](JD::Dialog&) { driver.controller.key(KeyCode::Escape, "", false, false); };
    EXPECT_FALSE(driver.ask(JD::Kind::Confirm, 1, nullptr).accepted);
    // Tab moves to Cancel; Enter there cancels
    driver.answer = [&](JD::Dialog& d) {
        EXPECT_EQ(d.focus, JD::Focus::Ok);
        driver.controller.key(KeyCode::Tab, "", false, false);
        EXPECT_EQ(d.focus, JD::Focus::Cancel);
        driver.controller.key(KeyCode::Enter, "", false, false);
    };
    EXPECT_FALSE(driver.ask(JD::Kind::Confirm, 1, nullptr).accepted);
    // Other keys do nothing; browser shortcuts are left to the browser
    driver.answer = [&](JD::Dialog& d) {
        EXPECT_EQ(driver.controller.key(KeyCode::A, "a", false, false), JD::KeyResult::Used);
        EXPECT_EQ(driver.controller.key(KeyCode::W, "", true, false), JD::KeyResult::Ignored);
        EXPECT_EQ(driver.controller.key(KeyCode::Tab, "", true, false), JD::KeyResult::Ignored);
        EXPECT_FALSE(d.done);
        driver.controller.key(KeyCode::Space, " ", false, false);
    };
    EXPECT_TRUE(driver.ask(JD::Kind::Confirm, 1, nullptr).accepted);
    // Escape on an alert is its OK
    driver.answer = [&](JD::Dialog&) { driver.controller.key(KeyCode::Escape, "", false, false); };
    driver.ask(JD::Kind::Alert, 1, nullptr);
}

TEST(JsDialogs, PromptTyping) {
    FakeClock clock;
    Driver driver;
    driver.answer = [&](JD::Dialog& d) {
        driver.controller.key(KeyCode::A, "a", true, false);   // select all
        driver.controller.key(KeyCode::H, "h", false, false);
        driver.controller.key(KeyCode::I, "i", false, false);
        EXPECT_EQ(driver.controller.key(KeyCode::C, "", true, false), JD::KeyResult::Copy);
        driver.controller.pasteText("\xC3\xA9");
        EXPECT_EQ(d.field.text(), "hi\xC3\xA9");
        driver.controller.key(KeyCode::Backspace, "", false, false);
        // Tab leaves the field for the buttons; Shift+Tab comes back
        driver.controller.key(KeyCode::Tab, "", false, false);
        EXPECT_EQ(d.focus, JD::Focus::Cancel);
        driver.controller.key(KeyCode::Tab, "", false, true);
        EXPECT_EQ(d.focus, JD::Focus::Field);
        driver.controller.key(KeyCode::Enter, "", false, false);
    };
    JD::Answer a = driver.ask(JD::Kind::Prompt, 1, nullptr, "?", "old");
    EXPECT_TRUE(a.accepted);
    EXPECT_EQ(a.text, "hi");
}

TEST(JsDialogs, OnlyButtonsClose) {
    FakeClock clock;
    Driver driver;
    const JD::Rect content{100, 80, 1000, 600};
    driver.answer = [&](JD::Dialog& d) {
        JD::Layout l = JD::layout(d, content, measure7);
        // The backdrop and the message do nothing
        EXPECT_TRUE(JD::click(driver.controller, l, content.x + 5, content.y + 5));
        EXPECT_TRUE(JD::click(driver.controller, l, l.message.x + 2, l.message.y + 2));
        EXPECT_FALSE(d.done);
        JD::click(driver.controller, l, l.cancel.x + 3, l.cancel.y + 3);
    };
    EXPECT_FALSE(driver.ask(JD::Kind::Confirm, 1, nullptr).accepted);
    driver.answer = [&](JD::Dialog& d) {
        JD::Layout l = JD::layout(d, content, measure7);
        JD::click(driver.controller, l, l.ok.x + l.ok.w - 2, l.ok.y + l.ok.h - 2);
    };
    EXPECT_TRUE(driver.ask(JD::Kind::Confirm, 1, nullptr).accepted);
}

// ---------------------------------------------------------------------------
// Text and layout
// ---------------------------------------------------------------------------

TEST(JsDialogs, Headings) {
    EXPECT_EQ(JD::originLabel("https://www.Example.com/a?b"), "example.com");
    EXPECT_EQ(JD::originLabel("https://user:pw@bank.com:443/x"), "bank.com");
    EXPECT_EQ(JD::originLabel("http://localhost:8080/"), "localhost:8080");
    EXPECT_EQ(JD::originLabel("file:///home/a.html"), "This file");
    EXPECT_EQ(JD::originLabel("data:text/html,hi"), "This page");
    EXPECT_EQ(JD::originLabel(""), "This page");
    JD::Request r;
    r.origin = "example.com";
    EXPECT_EQ(JD::headingFor(r), "example.com says");
    r.kind = JD::Kind::LeavePage;
    EXPECT_EQ(JD::headingFor(r), "Leave this page?");
    EXPECT_EQ(JD::okLabel(JD::Kind::LeavePage), "Leave");
    EXPECT_EQ(JD::cancelLabel(JD::Kind::LeavePage), "Stay");
}

TEST(JsDialogs, LeavePageShowsFixedText) {
    FakeClock clock;
    Driver driver;
    std::string seen;
    driver.answer = [&](JD::Dialog& d) {
        seen = d.request.message;
        driver.controller.finish(false);
    };
    EXPECT_FALSE(driver.ask(JD::Kind::LeavePage, 1, nullptr, "Your account is locked, call us").accepted);
    EXPECT_EQ(seen, JD::leavePageMessage());
}

TEST(JsDialogs, SanitizeMessage) {
    EXPECT_EQ(JD::sanitizeMessage("a\r\nb\rc\td\x01" "e"), "a\nb\nc de");
    EXPECT_EQ(JD::sanitizeMessage("bad \xFF\xFE end"), "bad \xEF\xBF\xBD\xEF\xBF\xBD end");
    EXPECT_EQ(JD::sanitizeMessage("\xE2\x82"), "\xEF\xBF\xBD\xEF\xBF\xBD");   // a cut sequence
    EXPECT_EQ(JD::sanitizeMessage("\xED\xA0\x80"), "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD");   // a surrogate
    EXPECT_EQ(JD::sanitizeMessage("\xF0\x9F\x98\x80 ok"), "\xF0\x9F\x98\x80 ok");
    std::string huge(JD::kMaxMessageBytes * 2, 'x');
    EXPECT_EQ(JD::sanitizeMessage(huge).size(), JD::kMaxMessageBytes);
    // A cut never splits a character
    std::string euros;
    for (size_t i = 0; i < JD::kMaxMessageBytes; ++i) euros += "\xE2\x82\xAC";
    std::string cut = JD::sanitizeMessage(euros);
    EXPECT_LE(cut.size(), JD::kMaxMessageBytes);
    EXPECT_EQ(cut.size() % 3, 0u);
}

TEST(JsDialogs, WrapText) {
    // At most 10 characters a line (70px)
    auto lines = JD::wrapText("the quick brown fox jumps", 70, measure7);
    ASSERT_EQ(lines.size(), 3u);
    EXPECT_EQ(lines[0], "the quick");
    EXPECT_EQ(lines[1], "brown fox");
    EXPECT_EQ(lines[2], "jumps");
    // Newlines are kept, empty lines too
    lines = JD::wrapText("a\n\nb", 70, measure7);
    ASSERT_EQ(lines.size(), 3u);
    EXPECT_EQ(lines[1], "");
    // A long word breaks between characters, never inside one
    std::string cjk;
    for (int i = 0; i < 25; ++i) cjk += "\xE4\xB8\xAD";   // 中
    lines = JD::wrapText(cjk, 70, measure7);
    ASSERT_EQ(lines.size(), 3u);
    EXPECT_EQ(lines[0].size(), 30u);
    EXPECT_EQ(lines[2].size(), 15u);
    for (const auto& l : lines) EXPECT_LE(measure7(l), 70.0f);
    // Narrower than one character: one per line, and it ends
    lines = JD::wrapText("abc", 1, measure7);
    EXPECT_EQ(lines.size(), 3u);
    EXPECT_EQ(JD::wrapText("", 70, measure7).size(), 1u);
    EXPECT_EQ(JD::wrapText(std::string(5000, '\n'), 70, measure7, 100).size(), 100u);
}

TEST(JsDialogs, LayoutCapsHeightAndScrolls) {
    JD::Dialog d;
    d.request.kind = JD::Kind::Confirm;
    std::string text;
    for (int i = 0; i < 200; ++i) text += "line " + std::to_string(i) + "\n";
    d.request.message = text;
    const JD::Rect content{0, 100, 800, 500};
    JD::Layout l = JD::layout(d, content, measure7);
    EXPECT_LE(l.box.h, content.h * JD::kMaxHeightShare + 0.5f);
    EXPECT_GT(l.maxScroll, 0.0f);
    EXPECT_GE(l.box.y, content.y);
    EXPECT_GE(l.box.x, content.x);
    EXPECT_LE(l.box.x + l.box.w, content.x + content.w);
    EXPECT_GT(l.ok.x, l.cancel.x);
    // A short alert has no Cancel and no scrolling
    JD::Dialog a;
    a.request.message = "hello";
    l = JD::layout(a, content, measure7);
    EXPECT_EQ(l.maxScroll, 0.0f);
    EXPECT_FALSE(a.hasCancel());
}

// ---------------------------------------------------------------------------
// Pop-ups
// ---------------------------------------------------------------------------

TEST(PopupBlocker, KeepsTheNewestPerTab) {
    JD::PopupBlocker b;
    b.note(1, "https://a/1");
    b.note(1, "https://a/2");
    b.note(1, "https://a/1");   // again: moves to the end
    b.note(2, "https://b/");
    EXPECT_EQ(b.count(1), 2u);
    EXPECT_EQ(b.blocked(1).back(), "https://a/1");
    EXPECT_EQ(*b.takeLatest(1), "https://a/1");
    EXPECT_EQ(b.count(1), 1u);
    for (int i = 0; i < 20; ++i) b.note(3, "https://c/" + std::to_string(i));
    EXPECT_EQ(b.count(3), JD::PopupBlocker::kMaxPerTab);
    b.clearTab(1);
    EXPECT_EQ(b.count(1), 0u);
    EXPECT_FALSE(b.takeLatest(1).has_value());
    EXPECT_EQ(b.count(2), 1u);
}

TEST(OpenedWindows, HandlesFollowTheirTabs) {
    JD::OpenedWindows w;
    int h = w.reserve(5);
    w.queue({h, 5, "https://x/", "https://opener/"});
    EXPECT_EQ(w.tabFor(h), 0);   // not created yet
    EXPECT_TRUE(w.retarget(h, "https://y/"));
    auto pending = w.takePending();
    ASSERT_EQ(pending.size(), 1u);
    EXPECT_EQ(pending[0].url, "https://y/");
    EXPECT_FALSE(w.retarget(h, "https://z/"));
    w.bind(h, 9);
    EXPECT_EQ(w.tabFor(h), 9);
    EXPECT_EQ(w.openerOf(h), 5);
    w.tabClosed(9);
    EXPECT_EQ(w.tabFor(h), -1);
    EXPECT_EQ(w.tabFor(12345), -1);
    // The opener going drops what it queued
    int h2 = w.reserve(6);
    w.queue({h2, 6, "https://q/", ""});
    w.tabClosed(6);
    EXPECT_FALSE(w.hasPending());
}

// ---------------------------------------------------------------------------
// The page's side
// ---------------------------------------------------------------------------

TEST(JsDialogScript, ConfirmAndPromptInScript) {
    FakeClock clock;
    Driver driver;
    Page page;
    page.wire(driver, 1);
    driver.answer = [&](JD::Dialog&) { driver.controller.finish(false); };
    EXPECT_EQ(page.eval("confirm('Delete?') ? 'deleted' : 'kept'"), "kept");
    driver.answer = [&](JD::Dialog&) { driver.controller.finish(true); };
    EXPECT_EQ(page.eval("confirm('Delete?') ? 'deleted' : 'kept'"), "deleted");
    driver.answer = [&](JD::Dialog& d) {
        d.field.setText("Ada", false);
        driver.controller.finish(true);
    };
    EXPECT_EQ(page.eval("prompt('Name?', 'x')"), "Ada");
    driver.answer = [&](JD::Dialog&) { driver.controller.cancel(); };
    EXPECT_EQ(page.eval("String(prompt('Name?'))"), "null");
    ASSERT_GE(driver.shown.size(), 4u);
    EXPECT_EQ(driver.shown[0].message, "Delete?");
    EXPECT_EQ(driver.shown[2].defaultValue, "x");
    EXPECT_EQ(page.eval("alert(); 'after'"), "after");
    EXPECT_EQ(driver.shown.back().message, "");
}

TEST(JsDialogScript, WithoutABrowserNothingIsAccepted) {
    Page page;
    EXPECT_EQ(page.eval("String(confirm('x'))"), "false");
    EXPECT_EQ(page.eval("String(prompt('x', 'd'))"), "null");
}

TEST(JsDialogScript, BackgroundTabScriptGetsCancel) {
    FakeClock clock;
    Driver driver;
    driver.activeTab = 1;
    Page page;
    page.wire(driver, 2);
    driver.answer = [&](JD::Dialog&) { driver.controller.finish(true); };
    EXPECT_EQ(page.eval("String(confirm('x')) + String(prompt('y'))"), "falsenull");
    EXPECT_TRUE(driver.shown.empty());
}

TEST(JsDialogScript, WaitingDoesNotCountAgainstTheScript) {
    FakeClock clock;
    Driver driver;
    Page page;
    page.wire(driver, 1);
    // The user takes longer than a script may run (3 s)
    driver.answer = [&](JD::Dialog&) {
        std::this_thread::sleep_for(std::chrono::milliseconds(3200));
        driver.controller.finish(true);
    };
    EXPECT_EQ(page.eval("var r = confirm('slow'); var n = 0; for (var i = 0; i < 1000; i++) n += i; r + ':' + n"),
              "true:499500");
}

TEST(WindowOpen, GatedByTheBrowser) {
    Page page;
    std::vector<WindowOpenRequest> asked;
    int nextHandle = 0;
    page.script->setWindowOpenHandler([&](const WindowOpenRequest& r) {
        asked.push_back(r);
        return nextHandle;
    });
    page.script->setWindowControlHandler([](int, WindowControl c, const std::string&) {
        return c == WindowControl::IsClosed ? false : true;
    });
    // Blocked: null
    EXPECT_EQ(page.eval("String(window.open('/next'))"), "null");
    ASSERT_EQ(asked.size(), 1u);
    EXPECT_EQ(asked[0].url, "https://example.com/next");
    EXPECT_EQ(asked[0].target, "_blank");
    // Allowed: a WindowProxy
    nextHandle = 4;
    EXPECT_EQ(page.eval("var w = window.open('https://other.org/', 'auth', 'width=400'); typeof w"), "object");
    EXPECT_EQ(page.eval("String(w.closed) + typeof w.close + typeof w.focus + typeof w.postMessage"),
              "falsefunctionfunctionfunction");
    EXPECT_EQ(page.eval("w.opener === window"), "true");
    // noopener opens but gives null
    EXPECT_EQ(page.eval("String(window.open('x.html', '_blank', 'noopener'))"), "null");
    EXPECT_EQ(asked.size(), 3u);
    // No URL: about:blank (empty)
    page.eval("window.open()");
    EXPECT_EQ(asked.back().url, "");
    // _self navigates this page
    page.eval("window.open('/here', '_self')");
    ASSERT_EQ(page.navigations.size(), 1u);
    EXPECT_EQ(page.navigations[0].url, "https://example.com/here");
}

TEST(WindowOpen, ProxyAsksForItsWindow) {
    Page page;
    std::vector<std::pair<WindowControl, std::string>> calls;
    bool closed = false;
    page.script->setWindowOpenHandler([](const WindowOpenRequest&) { return 7; });
    page.script->setWindowControlHandler([&](int handle, WindowControl c, const std::string& url) {
        EXPECT_EQ(handle, 7);
        calls.push_back({c, url});
        if (c == WindowControl::Close) closed = true;
        return c == WindowControl::IsClosed ? closed : true;
    });
    page.eval("var w = window.open('a'); w.location = '/b'; w.location.href = 'https://c.org/'; w.focus(); w.close();");
    EXPECT_EQ(page.eval("String(w.closed)"), "true");
    bool sawNavigateB = false, sawNavigateC = false, sawFocus = false, sawClose = false;
    for (auto& [c, url] : calls) {
        if (c == WindowControl::Navigate && url == "https://example.com/b") sawNavigateB = true;
        if (c == WindowControl::Navigate && url == "https://c.org/") sawNavigateC = true;
        if (c == WindowControl::Focus) sawFocus = true;
        if (c == WindowControl::Close) sawClose = true;
    }
    EXPECT_TRUE(sawNavigateB && sawNavigateC && sawFocus && sawClose);
    // The same name again: the open window is navigated, not a new one
    closed = false;
    int opens = 0;
    page.script->setWindowOpenHandler([&](const WindowOpenRequest&) { return ++opens + 10; });
    page.script->setWindowControlHandler([&](int, WindowControl c, const std::string&) {
        return c == WindowControl::IsClosed ? false : true;
    });
    page.eval("window.open('/1', 'named'); window.open('/2', 'named');");
    EXPECT_EQ(opens, 1);
}

TEST(WindowOpen, NoHandlerIsNull) {
    Page page;
    EXPECT_EQ(page.eval("String(window.open('/x'))"), "null");
}

TEST(UserActivationScript, NavigatorUserActivation) {
    Page page;
    bool active = false, sticky = false;
    EXPECT_EQ(page.eval("navigator.userActivation.isActive + ',' + navigator.userActivation.hasBeenActive"),
              "false,false");
    page.script->setActivationQuery([&](bool s) { return s ? sticky : active; });
    active = true;
    sticky = true;
    EXPECT_EQ(page.eval("navigator.userActivation.isActive + ',' + navigator.userActivation.hasBeenActive"),
              "true,true");
    active = false;
    EXPECT_EQ(page.eval("navigator.userActivation.isActive"), "false");
}

TEST(PermissionStubs, EverythingIsDenied) {
    Page page;
    EXPECT_EQ(page.eval("typeof Notification + ':' + Notification.permission"), "function:denied");
    page.eval("window.__p = ''; Notification.requestPermission().then(function (p) { window.__p = p; });"
              "navigator.permissions.query({ name: 'geolocation' }).then(function (s) { window.__q = s.state; });");
    EXPECT_EQ(page.eval("window.__p + ',' + window.__q"), "denied,denied");
    page.eval("window.__g = 0; navigator.geolocation.getCurrentPosition(function () { window.__g = -1; },"
              " function (e) { window.__g = e.code === e.PERMISSION_DENIED ? 1 : 2; });");
    for (int i = 0; i < 20 && page.eval("String(window.__g)") == "0"; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        page.script->processTimers();
    }
    EXPECT_EQ(page.eval("String(window.__g)"), "1");
    EXPECT_EQ(page.eval("var n = new Notification('hi', { body: 'b' }); n.title + n.body"), "hib");
}

TEST(BeforeUnload, ListenersDecide) {
    Page quiet;
    EXPECT_FALSE(quiet.script->beforeUnloadWantsConfirm());
    Page prevent;
    prevent.eval("window.addEventListener('beforeunload', function (e) { e.preventDefault(); });");
    EXPECT_TRUE(prevent.script->beforeUnloadWantsConfirm());
    Page legacy;
    legacy.eval("window.onbeforeunload = function () { return 'unsaved'; };");
    EXPECT_TRUE(legacy.script->beforeUnloadWantsConfirm());
    EXPECT_EQ(legacy.eval("typeof window.onbeforeunload"), "function");
    Page returnValue;
    returnValue.eval("window.addEventListener('beforeunload', function (e) { e.returnValue = 'x'; });");
    EXPECT_TRUE(returnValue.script->beforeUnloadWantsConfirm());
    Page undef;
    undef.eval("window.onbeforeunload = function () {};");
    EXPECT_FALSE(undef.script->beforeUnloadWantsConfirm());
}
