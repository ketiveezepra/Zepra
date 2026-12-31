// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * webcore_frames_tests.cpp - The frames of a page as its scripts see them
 * (scripting/frame_bindings.cpp), with a frame tree of the test's own:
 * windows of the same origin, WindowProxy and Location across origins
 * (HTML 7.2.1.3, 7.2.3), window.postMessage (HTML 9.3), MessagePorts between
 * frames, navigation of other frames, sandbox flags, storage, the load events
 * and documents that are gone.
 */

#include <gtest/gtest.h>

#include "page_services_for_tests.hpp"

#include "browser/dom.hpp"
#include "bytecode/bytecode_generator.hpp"
#include "css/css_engine.hpp"
#include "heap/heap.hpp"
#include "html/html_parser.hpp"
#include "networking/cookie_manager.hpp"
#include "scripting/dom_bindings.hpp"
#include "scripting/eventsource_bindings.hpp"
#include "scripting/frame_host.hpp"
#include "scripting/script_context.hpp"

#include <algorithm>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// Viewport size the layout engine reads (zepra_browser.cpp defines these)
int g_width = 1280;
int g_height = 800;

using namespace Zepra::WebCore;
using ZepraBrowser::Broker::FrameRecord;
using ZepraBrowser::Broker::FrameToken;
using ZepraBrowser::Broker::TestBrowser;

namespace {

/// The browser's part: a tree of frames whose documents the test gives
class Tree : public FrameHost {
public:
    struct Frame {
        FrameId id = 0, parent = 0;
        DOMElement* element = nullptr;
        bool alive = true;
        std::string name, origin, url;
        std::string originUrl;           // told to the scripts of an about: document, when set
        InteractionState interaction;    // while another page is in place
        FrameSandbox sandbox;
        std::unique_ptr<DOMDocument> document;
        FrameToken token;                // of that document
        std::unique_ptr<ScriptContext> script;
        std::vector<std::string> console;
        std::vector<std::string> dialogs;
    };

    ~Tree() override {
        // Pages that shared objects go together: every script before any document
        for (auto& page : retired_) page.first.reset();
        for (auto& [id, frame] : frames_) frame.script.reset();
    }

    FrameId top(const std::string& url, const std::string& body) {
        return make(0, nullptr, url, originOfUrl(url), {}, body);
    }

    /// Shows a document in the frame of the parent's element `elementId`
    FrameId frame(FrameId parent, const std::string& elementId, const std::string& url, const std::string& body = "",
                  const FrameSandbox& sandbox = {}) {
        DOMElement* element = frames_.at(parent).document->getElementById(elementId);
        EXPECT_NE(element, nullptr) << elementId;
        const bool inherits = url.compare(0, 6, "about:") == 0;
        const std::string origin = sandbox.opaqueOrigin ? "null" : inherits ? frames_.at(parent).origin : originOfUrl(url);
        return make(parent, element, url, origin, sandbox, body);
    }

    /// An about: document in the parent's element that a page of another
    /// origin than the parent's made
    FrameId madeBy(FrameId creator, FrameId parent, const std::string& elementId, bool told) {
        DOMElement* element = frames_.at(parent).document->getElementById(elementId);
        const FrameId id = nextId_;
        if (told) frames_[id].originUrl = frames_.at(creator).url;
        return make(parent, element, "about:blank", frames_.at(creator).origin, {}, "");
    }

    /// The frame shows another document
    void load(FrameId id, const std::string& url) {
        Frame& f = frames_.at(id);
        retire(f);
        f.url = url;
        f.origin = originOfUrl(url);
        start(f, "");
    }

    /// The frame's element is gone
    void remove(FrameId id) {
        Frame& f = frames_.at(id);
        f.alive = false;
        retire(f);
    }

    Frame& at(FrameId id) { return frames_.at(id); }
    ScriptContext& script(FrameId id) { return *frames_.at(id).script; }

    std::string eval(FrameId id, const std::string& code) {
        ScriptResult result;
        place(id, [&] { result = script(id).evaluate(code, "frame" + std::to_string(id) + ".js"); });
        EXPECT_TRUE(result.success) << result.error << "\n  in: " << code;
        return result.success ? result.value : "<error: " + result.error + ">";
    }

    /// Runs the event loops of all frames for a little
    void pump(int ms = 20) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        const auto latest = end + std::chrono::seconds(20);
        bool waiting = false;
        do {
            std::vector<FrameId> ids;
            for (const auto& [id, f] : frames_) ids.push_back(id);
            // Messages left when a turn's time was up (checked collections are slow) come at the next one
            for (FrameId id : ids) if (Frame& f = frames_.at(id); f.alive && f.script) place(id, [&] { f.script->processTimers(); });
            waiting = false;   // (looked at last: a frame may have posted to one before it)
            for (const auto& [id, f] : frames_) waiting = waiting || (f.alive && f.script && f.script->wantsFrame());
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (std::chrono::steady_clock::now() < end || (waiting && std::chrono::steady_clock::now() < latest));
    }

    TestBrowser browser;
    std::vector<std::string> log;     // what scripts asked of the browser
    NavigationAnswer answer = NavigationAnswer::Started;
    bool foreignPagesAround = false;   // SameSite cookies are not the frames' own
    bool firesInitialLoads = false;    // the shell leaves them to the scripting layer
    int woken = 0;

    // FrameHost
    FrameId frameOf(DOMElement* element) override {
        if (!element) return 0;
        for (const auto& [id, f] : frames_) if (f.element == element && f.alive) return id;
        // One a script inserted: blank, of the parent's origin
        for (auto& [id, f] : frames_) {
            if (!f.alive || !f.document || !inside(element, f.document.get())) continue;
            const FrameId made = nextId_++;
            Frame& child = frames_[made];
            child.id = made;
            child.parent = id;
            child.element = element;
            child.name = element->getAttribute("name");
            child.url = "about:blank";
            child.origin = f.origin;
            return made;
        }
        return 0;
    }
    FrameId parentOf(FrameId id) override { return alive(id) ? frames_.at(id).parent : 0; }
    FrameId topOf(FrameId id) override {
        if (!alive(id)) return 0;
        while (frames_.at(id).parent) id = frames_.at(id).parent;
        return id;
    }
    std::vector<FrameId> childrenOf(FrameId id) override {
        std::vector<FrameId> out;
        for (const auto& [child, f] : frames_) if (f.parent == id && f.alive) out.push_back(child);
        return out;
    }
    DOMElement* elementOf(FrameId id) override { return alive(id) ? frames_.at(id).element : nullptr; }
    bool alive(FrameId id) override { return frames_.count(id) && frames_.at(id).alive; }
    std::string nameOf(FrameId id) override { return alive(id) ? frames_.at(id).name : ""; }
    void setName(FrameId id, const std::string& name) override { frames_.at(id).name = name; }
    ScriptContext* contextOf(FrameId id) override {
        if (!alive(id)) return nullptr;
        Frame& f = frames_.at(id);
        if (!f.script) start(f, "");
        return f.script.get();
    }
    std::string originOf(FrameId id) override { return alive(id) ? frames_.at(id).origin : "null"; }
    bool sameOrigin(FrameId from, FrameId to) override {
        if (from == to) return true;
        return alive(from) && alive(to) && frames_.at(from).origin != "null" && frames_.at(from).origin == frames_.at(to).origin;
    }
    NavigationAnswer navigate(FrameId source, FrameId target, const std::string& url, bool replace) override {
        log.push_back(std::to_string(source) + ">" + std::to_string(target) + " " + url + (replace ? " replace" : ""));
        return answer;
    }
    void focus(FrameId id) override { log.push_back("focus " + std::to_string(id)); }
    void runIn(FrameId id, const std::function<void()>& work) override { if (alive(id)) place(id, work); }
    void wake(FrameId) override { ++woken; }
    std::string originUrlOf(FrameId id) override { return alive(id) ? frames_.at(id).originUrl : ""; }
    bool initialLoadFired(FrameId id) override { return firesInitialLoads && alive(id); }

private:
    /// The page of `id` is the one whose interactionState() counts
    void place(FrameId id, const std::function<void()>& work) {
        if (id == placed_) {
            work();
            return;
        }
        const FrameId before = std::exchange(placed_, id);
        std::swap(frames_.at(id).interaction, interactionState());
        work();
        std::swap(frames_.at(id).interaction, interactionState());
        placed_ = before;
    }
    static std::string originOfUrl(const std::string& url) {
        const size_t host = url.find("://");
        return host == std::string::npos ? "null" : url.substr(0, url.find('/', host + 3));
    }
    static bool inside(const DOMNode* node, const DOMDocument* document) {
        while (node && node->nodeType() != NodeType::Document) node = node->parentNode();
        return node == document;
    }
    FrameId make(FrameId parent, DOMElement* element, const std::string& url, const std::string& origin,
                 const FrameSandbox& sandbox, const std::string& body) {
        const FrameId id = nextId_++;
        Frame& f = frames_[id];
        f.id = id;
        f.parent = parent;
        f.element = element;
        f.name = element ? element->getAttribute("name") : "";
        f.url = url;
        f.origin = origin;
        f.sandbox = sandbox;
        start(f, body);
        return id;
    }
    void start(Frame& f, const std::string& body) {
        HTMLParser parser;
        f.document = parser.parse("<html><head></head><body>" + body + "</body></html>");
        f.script = std::make_unique<ScriptContext>();
        Frame* frame = &f;   // (a map's elements stay where they are)
        f.script->setConsoleHandler([frame](const std::string& level, const std::string& message) {
            frame->console.push_back(level + ": " + message);
        });
        f.script->setAlertHandler([frame](const std::string& message) { frame->dialogs.push_back(message); });
        f.script->setConfirmHandler([frame](const std::string& message) { frame->dialogs.push_back(message); return true; });
        f.script->setWindowOpenHandler([this](const WindowOpenRequest& request) {
            log.push_back("open " + request.url);
            return 1;
        });
        f.script->setNavigationHandler([this, id = f.id](const NavigationRequest& request) {
            log.push_back("self " + std::to_string(id) + " " + request.url);
        });
        // (an about: document is who made it)
        const bool inherits = f.url.compare(0, 6, "about:") == 0 && f.origin != "null";
        const std::string url = inherits ? f.origin + "/" : f.url;
        f.token = browser.frames.commit(FrameRecord::forDocument(static_cast<int>(f.id), kTab, url, f.sandbox.opaqueOrigin, url));
        f.script->setPageServices(browser.servicesOf(f.token));
        f.script->setFrame(this, f.id, f.sandbox);
        f.script->initialize(f.document.get());
        f.script->setPageUrl(f.url);
        // The browser's part of document.cookie, by the document's record
        const auto contextOf = [this](const std::string& url) {
            Zepra::Networking::CookieContext context;
            context.initiator = foreignPagesAround ? "about:srcdoc" : url;
            context.script = true;
            return context;
        };
        ScriptContext* script = f.script.get();
        script->domBindings()->setCookieAccess(
            [script, contextOf] {
                const std::string& url = script->originUrl();
                return Zepra::Networking::getCookieManager().getCookiesForUrl(url, contextOf(url));
            },
            [script, contextOf](const std::string& cookie) {
                const std::string& url = script->originUrl();
                Zepra::Networking::getCookieManager().setCookie(cookie, url, contextOf(url));
            });
        if (!f.script->scriptingDisabled()) {
            // The name of what `f` throws; "!" for one that is no DOMException of this realm
            f.script->evaluate("function nameOf(f) { try { f(); return 'none'; } catch (e) {"
                               " return e.name + (e instanceof DOMException ? '' : '!'); } }", "helpers.js");
        }
    }
    void retire(Frame& f) {
        if (!f.script) return;
        browser.frames.revoke(f.token);
        f.script->frameDiscarded();
        retired_.emplace_back(std::move(f.script), std::move(f.document));
    }

    static constexpr int kTab = 1;

    std::map<FrameId, Frame> frames_;
    std::vector<std::pair<std::unique_ptr<ScriptContext>, std::unique_ptr<DOMDocument>>> retired_;
    FrameId nextId_ = 1;
    FrameId placed_ = 0;
};

/// A page of https://a.test/dir/page with a frame of its origin and one of another
class Frames : public ::testing::Test {
protected:
    Frames() {
        page = tree.top("https://a.test/dir/page", "<iframe id=same name=kid></iframe><iframe id=cross name=ad></iframe>");
        same = tree.frame(page, "same", "https://a.test/inner/same", "<p id=text>hello</p>");
        cross = tree.frame(page, "cross", "https://b.test/ad", "<iframe id=in name=deep></iframe><iframe id=out name=hidden></iframe>");
        deep = tree.frame(cross, "in", "https://b.test/deep");
        hidden = tree.frame(cross, "out", "https://c.test/hidden");
        tree.eval(page, "var w = document.getElementById('cross').contentWindow;");
    }
    std::string eval(const std::string& code) { return tree.eval(page, code); }
    std::string thrown(const std::string& code) { return eval("nameOf(function () { " + code + " })"); }

    Tree tree;
    FrameId page = 0, same = 0, cross = 0, deep = 0, hidden = 0;
};

const char* const kListen = "var heard = []; addEventListener('message', function (e) { heard.push(e); });";

FrameSandbox sandbox(const std::string& attribute) { return parseFrameSandbox(attribute, {}); }

}  // namespace

// ---------------------------------------------------------------------------
// The sandbox attribute
// ---------------------------------------------------------------------------

TEST(FrameSandboxAttribute, EmptyForbidsEverything) {
    const FrameSandbox flags = sandbox("");
    EXPECT_TRUE(flags.active);
    EXPECT_TRUE(flags.opaqueOrigin);
    EXPECT_TRUE(flags.scripts);
    EXPECT_TRUE(flags.forms);
    EXPECT_TRUE(flags.popups);
    EXPECT_TRUE(flags.modals);
    EXPECT_TRUE(flags.topNavigation);
    EXPECT_TRUE(flags.topNavigationByUser);
    const FrameSandbox none;
    EXPECT_FALSE(none.active || none.opaqueOrigin || none.scripts || none.forms || none.popups || none.modals ||
                 none.topNavigation || none.topNavigationByUser);
}

TEST(FrameSandboxAttribute, EachTokenLiftsItsOwnFlag) {
    const std::vector<std::pair<std::string, bool FrameSandbox::*>> tokens = {
        {"allow-same-origin", &FrameSandbox::opaqueOrigin}, {"allow-scripts", &FrameSandbox::scripts},
        {"allow-forms", &FrameSandbox::forms},              {"allow-popups", &FrameSandbox::popups},
        {"allow-modals", &FrameSandbox::modals}};
    for (const auto& [token, lifted] : tokens) {
        const FrameSandbox flags = sandbox(token);
        EXPECT_TRUE(flags.active) << token;
        for (const auto& [name, flag] : tokens) EXPECT_EQ(flags.*flag, flag != lifted) << token << " and " << name;
        EXPECT_TRUE(flags.topNavigation) << token;
    }
}

TEST(FrameSandboxAttribute, TopNavigation) {
    const FrameSandbox always = sandbox("allow-top-navigation");
    EXPECT_FALSE(always.topNavigation);
    EXPECT_FALSE(always.topNavigationByUser);
    const FrameSandbox byUser = sandbox("allow-top-navigation-by-user-activation");
    EXPECT_TRUE(byUser.topNavigation);
    EXPECT_FALSE(byUser.topNavigationByUser);
}

TEST(FrameSandboxAttribute, TokensAreSplitAtWhitespaceAndCaseInsensitive) {
    const FrameSandbox flags = sandbox("\n ALLOW-Scripts\tallow-forms\f allow-forms\r");
    EXPECT_FALSE(flags.scripts);
    EXPECT_FALSE(flags.forms);
    EXPECT_TRUE(flags.modals);
    // No token, and no part of one
    for (const char* wrong : {"allow-scripts,allow-forms", "scripts", "allow-scriptsx", "allow scripts"})
        EXPECT_TRUE(sandbox(wrong).scripts) << wrong;
}

TEST(FrameSandboxAttribute, AFrameInsideASandboxGetsNoMoreThanThat) {
    const FrameSandbox around = sandbox("allow-scripts allow-popups");
    const FrameSandbox inner = parseFrameSandbox(
        "allow-scripts allow-same-origin allow-forms allow-modals allow-top-navigation", around);
    EXPECT_FALSE(inner.scripts);
    EXPECT_TRUE(inner.popups);          // its own attribute does not allow them
    EXPECT_TRUE(inner.opaqueOrigin);    // the one around does not
    EXPECT_TRUE(inner.forms);
    EXPECT_TRUE(inner.modals);
    EXPECT_TRUE(inner.topNavigation);
    EXPECT_TRUE(inner.topNavigationByUser);
}

// ---------------------------------------------------------------------------
// history of a frame, used by the page around it
// ---------------------------------------------------------------------------

TEST_F(Frames, TheHistoryOfAFrameIsAskedForItsOwnSteps) {
    std::vector<std::string> told;
    const std::map<FrameId, std::string> names = {{page, "page"}, {same, "kid"}};
    for (const auto& entry : names) {
        const std::string name = entry.second;
        HistoryHost host;
        host.commit = [&told, name](const HistoryRecord& record, bool push) {
            told.push_back(name + (push ? " push " : " replace ") + record.url);
        };
        host.length = [] { return 3; };
        host.traverse = [&told, name](int delta) { told.push_back(name + " " + std::to_string(delta)); };
        host.scrollRestoration = [](bool) {};
        tree.script(entry.first).setHistoryHost(host);
    }
    tree.script(same).fireLoadEvent();
    EXPECT_EQ(eval("kid.history.pushState({ n: 1 }, '', 'next'); history.back(); kid.history.go(-2); kid.location.hash = 'x';"
                   " [kid.history.length, kid.location.pathname].join()"), "3,/inner/next");
    EXPECT_EQ(told, (std::vector<std::string>{"kid push https://a.test/inner/next", "page -1", "kid -2",
                                              "kid push https://a.test/inner/next#x"}));
    // A document that is gone tells nobody
    told.clear();
    eval("var old = kid.history;");
    tree.remove(same);
    eval("try { old.pushState(null, '', 'late'); old.back(); } catch (e) {}");
    EXPECT_TRUE(told.empty());
}

TEST_F(Frames, AReloadIsTheFramesOwn) {
    eval("kid.location.reload()");
    EXPECT_EQ(tree.log, (std::vector<std::string>{"self " + std::to_string(same) + " https://a.test/inner/same"}));
}

// ---------------------------------------------------------------------------
// Windows of one origin
// ---------------------------------------------------------------------------

TEST_F(Frames, TheTreeAsTheTopPageSeesIt) {
    EXPECT_EQ(eval("[parent === window, top === window, self === window, frames === window, frameElement, length].join()"),
              "true,true,true,true,,2");
    EXPECT_EQ(eval("var f = document.getElementById('same'); [f.contentWindow === frames[0], frames[0] === kid, window.kid === kid,"
                   " frames[1] === w, ad === w, frames[2], f.contentDocument === kid.document, kid.name].join()"),
              "true,true,true,true,true,,true,kid");
    EXPECT_EQ(eval("[0 in window, 1 in window, 2 in window, 'kid' in window].join()"), "true,true,false,true");
}

TEST_F(Frames, TheTreeAsAFrameSeesIt) {
    EXPECT_EQ(tree.eval(same, "[parent === window, parent === top, parent.frames[0] === window, length, name,"
                              " frameElement.id, frameElement === parent.document.getElementById('same'),"
                              " frameElement.contentWindow === window].join()"),
              "false,true,true,0,kid,same,true,true");
    EXPECT_EQ(tree.eval(cross, "[parent === top, parent === window, length, frameElement === null, name].join()"),
              "true,false,2,true,ad");
    EXPECT_EQ(tree.eval(deep, "[parent !== top, parent.parent === top, frameElement.id].join()"), "true,true,in");
}

TEST_F(Frames, ScriptsOfOneOriginShareTheirObjects) {
    tree.eval(same, "var secret = {n: 1}; function add() { return ++secret.n; } var whose = location.pathname;"
                    " function where() { return whose + document.getElementById('text').textContent; }");
    EXPECT_EQ(eval("[kid.secret === kid.secret, kid.add(), kid.secret.n, kid.where()].join()"), "true,2,2,/inner/samehello");
    EXPECT_EQ(eval("kid.fromParent = function () { return location.pathname; }; kid.given = 5;"
                   " kid.eval('fromParent() + given + location.pathname')"), "/dir/page5/inner/same");
    EXPECT_EQ(eval("[kid.Object === Object, new kid.Object() instanceof Object, kid.document instanceof Document,"
                   " kid.document instanceof kid.Document, kid.document.defaultView === kid].join()"), "false,false,false,true,true");
    EXPECT_TRUE(tree.script(page).sharedWithOtherFrames());
    EXPECT_TRUE(tree.script(same).sharedWithOtherFrames());
}

TEST_F(Frames, NodesMoveBetweenDocumentsOfOneOrigin) {
    EXPECT_EQ(eval("var d = kid.document, p = d.getElementById('text'); p.tag = 'kept';"
                   " var made = document.createElement('b'); made.id = 'made'; d.body.appendChild(made);"
                   " document.body.appendChild(p);"
                   " [made.ownerDocument === d, d.getElementById('made') === made, p.ownerDocument === document,"
                   "  document.getElementById('text') === p, p.tag, d.getElementById('text')].join()"),
              "true,true,true,true,kept,");
    EXPECT_EQ(thrown("document.body.appendChild(kid.document)"), "HierarchyRequestError");
    EXPECT_EQ(thrown("document.adoptNode(kid.document)"), "NotSupportedError");
}

// dataset and style have no functions of the frame's: the page's script is
// the one that runs while the record is made
TEST_F(Frames, MutationRecordsAreOfTheObserversRealm) {
    tree.eval(same, "var seen = []; new MutationObserver(function (records) { records.forEach(function (r) {"
                    "  seen.push([r.attributeName, r instanceof MutationRecord, r.addedNodes instanceof Object, r.removedNodes instanceof Object]); });"
                    "}).observe(document.body, { attributes: true });");
    eval("kid.document.body.dataset.x = '1'; kid.document.body.style.color = 'red'; kid.document.body.setAttribute('title', 't');");
    tree.pump();
    EXPECT_EQ(tree.eval(same, "seen.join('|')"), "data-x,true,true,true|style,true,true,true|title,true,true,true");
}

TEST_F(Frames, AFrameKeepsItsNameAndTheParentCanReplaceProperties) {
    tree.eval(same, "name = 'renamed';");
    EXPECT_EQ(tree.at(same).name, "renamed");
    EXPECT_EQ(eval("[renamed === frames[0], typeof kid].join()"), "true,undefined");
    // [Replaceable], and variables of the page before frame names
    EXPECT_EQ(tree.eval(same, "parent = 1; length = 'x'; [window.parent, window.length].join()"), "1,x");
    EXPECT_EQ(eval("var renamed = 'mine'; renamed"), "mine");
}

TEST_F(Frames, AFrameAScriptInsertsIsThereAtOnce) {
    EXPECT_EQ(eval("var n = document.createElement('iframe'); n.name = 'fresh'; var before = n.contentWindow + ',' + n.contentDocument;"
                   " document.body.appendChild(n);"
                   " [before, n.contentWindow === frames[2], fresh === frames[2], n.contentDocument.body.childNodes.length,"
                   "  n.contentWindow.location.href, n.contentWindow.origin, n.contentWindow.parent === window].join()"),
              "null,null,true,true,0,about:blank,https://a.test,true");
    // Addresses in it resolve against the page around
    EXPECT_EQ(eval("var a = n.contentDocument.createElement('a'); a.href = 'x'; [n.contentDocument.URL, n.contentDocument.baseURI, a.href].join()"),
              "about:blank,https://a.test/dir/page,https://a.test/dir/x");
}

TEST_F(Frames, WritingAFramesDocument) {
    EXPECT_EQ(eval("var n = document.createElement('iframe'); document.body.appendChild(n); var d = n.contentDocument;"
                   " d.open(); d.write('<p id=a>one</p><script>parent.wrote = document.getElementById(\"a\").textContent"
                   " + (window !== parent)<\\/script>'); d.write('<p id=b>two</p>'); d.close();"
                   " [wrote, n.contentDocument === d, d.getElementById('b').textContent, d.readyState].join()"),
              "onetrue,true,two,complete");
}

TEST_F(Frames, StorageIsTheOrigins) {
    EXPECT_EQ(eval("sessionStorage.setItem('k', 's'); localStorage.setItem('k', 'l');"
                   " kid.sessionStorage.getItem('k') + kid.localStorage.getItem('k')"), "sl");
    EXPECT_EQ(tree.eval(cross, "String(sessionStorage.getItem('k')) + localStorage.getItem('k')"), "nullnull");
}

TEST_F(Frames, AFrameHearsWhatThePageStores) {
    const std::string listen = "var heard = []; addEventListener('storage', function (e) {"
                               " heard.push([e.key, e.newValue, e.url, e.storageArea === sessionStorage].join()); });";
    for (const FrameId id : {page, same, cross}) tree.eval(id, listen);
    eval("sessionStorage.k = 1; localStorage.k = 2;");
    tree.pump();
    EXPECT_EQ(tree.eval(same, "heard.join(' ')"), "k,1,https://a.test/dir/page,true k,2,https://a.test/dir/page,false");
    EXPECT_EQ(eval("heard.length"), "0");
    EXPECT_EQ(tree.eval(cross, "heard.length"), "0");
    // By the document that has the storage, whoever calls
    eval("kid.localStorage.k = 3");
    tree.pump();
    EXPECT_EQ(eval("heard.join(' ')"), "k,3,https://a.test/inner/same,false");
    EXPECT_EQ(tree.eval(same, "heard.length"), "2");
}

// What a script kept of a removed frame gives nothing any more, and stores nothing
TEST_F(Frames, TheStorageOfARemovedFrameIsRefused) {
    eval("localStorage.k = 1; var kept = [kid.localStorage, kid.sessionStorage];");
    tree.remove(same);
    EXPECT_EQ(thrown("kept[0].getItem('k')"), "SecurityError!");
    EXPECT_EQ(thrown("kept[0].setItem('k', 2)"), "SecurityError!");
    EXPECT_EQ(thrown("kept[1].length"), "SecurityError!");
    EXPECT_EQ(eval("localStorage.k"), "1");
}

// A page may navigate a frame deeper in another origin's page to about:blank:
// the document then has the navigator's origin, not that of the page around it
TEST(FrameOrigins, ABlankDocumentHasTheStorageOfThePageThatMadeIt) {
    for (const bool told : {true, false}) {
        Tree tree;
        const FrameId top = tree.top("https://evil.test/dir/page", "<iframe id=v></iframe>");
        const FrameId victim = tree.frame(top, "v", "https://victim.test/home", "<iframe id=c></iframe>");
        tree.eval(victim, "document.cookie = 'secret=1'; localStorage.setItem('k', 'victim'); sessionStorage.setItem('k', 'victim')");
        ASSERT_EQ(tree.eval(victim, "document.cookie"), "secret=1");
        tree.eval(top, "localStorage.setItem('k', 'evil'); sessionStorage.setItem('k', 'evil')");
        const FrameId blank = tree.madeBy(top, victim, "c", told);
        EXPECT_EQ(tree.eval(top, "var b = frames[0].frames[0]; [b.document.cookie, b.localStorage.getItem('k'),"
                                 " b.sessionStorage.getItem('k'), b.origin].join()"), ",evil,evil,https://evil.test") << told;
        EXPECT_EQ(tree.script(blank).initiatorUrl(), told ? "https://evil.test/dir/page" : "https://evil.test/");
        EXPECT_EQ(tree.script(blank).baseUrl(), tree.script(blank).initiatorUrl());
        tree.eval(victim, "document.cookie = 'secret=; max-age=0'");
    }
}

// ---------------------------------------------------------------------------
// Focus
// ---------------------------------------------------------------------------

TEST_F(Frames, FocusInAnotherFrameIsThatFrames) {
    eval("var own = document.body.appendChild(document.createElement('input')); own.id = 'own'; own.focus();"
         " var field = kid.document.body.appendChild(kid.document.createElement('input')); field.id = 'f';");
    tree.log.clear();
    EXPECT_EQ(eval("var d = kid.document; field.focus(); [d.activeElement.id, d.querySelector(':focus') === field,"
                   " field.matches(':focus'), field.closest(':focus-within') === field, document.activeElement.id].join()"),
              "f,true,true,true,own");
    EXPECT_EQ(tree.eval(same, "document.activeElement.id"), "f");
    EXPECT_EQ(tree.log, std::vector<std::string>{"focus " + std::to_string(same)});
    EXPECT_EQ(eval("field.blur(); [d.activeElement === d.body, d.querySelector(':focus'), document.activeElement.id].join()"),
              "true,,own");
}

TEST_F(Frames, AScriptsFocusTellsTheBrowserWhichPageGetsTheKeyboard) {
    tree.eval(cross, "var i = document.body.appendChild(document.createElement('input')); i.focus(); i.focus();"
                     " document.body.focus();");   // (that one takes no focus)
    const std::string asked = "focus " + std::to_string(cross);
    EXPECT_EQ(tree.log, (std::vector<std::string>{asked, asked}));
    tree.log.clear();
    eval("document.getElementById('cross').focus()");
    EXPECT_EQ(tree.log, std::vector<std::string>{asked}) << "the page in the frame gets it";
}

// ---------------------------------------------------------------------------
// document.referrer
// ---------------------------------------------------------------------------

TEST_F(Frames, TheReferrerTheBrowserGives) {
    EXPECT_EQ(tree.eval(cross, "document.referrer + '|' + document.implementation.createHTMLDocument('').referrer"), "|");
    tree.script(cross).setReferrer("https://a.test/");
    EXPECT_EQ(tree.eval(cross, "document.referrer = 'x'; document.referrer"), "https://a.test/");
    EXPECT_EQ(eval("document.referrer"), "");
}

// ---------------------------------------------------------------------------
// WindowProxy across origins (HTML 7.2.1.3)
// ---------------------------------------------------------------------------

TEST_F(Frames, WhatAnotherOriginsWindowAnswers) {
    EXPECT_EQ(eval("[w === w.window, w.self === w, w.frames === w, w.parent === window, w.top === window, w.length, w.closed,"
                   " w.opener === null, typeof w.location, w.location === w.location].join()"),
              "true,true,true,true,true,2,false,true,object,true");
    EXPECT_EQ(eval("['postMessage', 'focus', 'blur', 'close'].map(function (k) { return typeof w[k] + (w[k] === w[k]); }).join()"),
              "functiontrue,functiontrue,functiontrue,functiontrue");
    EXPECT_EQ(eval("w === document.getElementById('cross').contentWindow"), "true");
    EXPECT_EQ(eval("w.focus(); w.blur(); w.close(); w.closed"), "false");
    EXPECT_EQ(tree.log, std::vector<std::string>{"focus " + std::to_string(cross)});
    // From inside: the page around, and its other frames
    EXPECT_EQ(tree.eval(cross, "[parent.length, parent[1] === window, parent[0] !== window, parent.window === parent, top === parent].join()"),
              "2,true,true,true,true");
}

TEST_F(Frames, TheRestIsASecurityError) {
    for (const char* code : {"w.document", "w.name", "w.foo", "w.localStorage", "w.innerWidth", "w.history", "w.origin",
                             "w.frameElement", "w.setTimeout", "w.eval", "w.constructor", "w.__proto__", "w[2]", "w[Symbol.iterator]",
                             "w.foo = 1", "w.document = 1", "w.name = 'x'", "w.length = 1", "w.closed = 1", "w.postMessage = 1",
                             "w[0] = 1", "delete w.foo", "delete w.length", "'foo' in w", "'document' in w", "'' + w", "w.hasOwnProperty('x')",
                             "Object.defineProperty(w, 'foo', {value: 1})", "Object.getOwnPropertyDescriptor(w, 'document')",
                             "w.addEventListener('message', function () {})", "w.onmessage = null"}) {
        EXPECT_EQ(thrown(code), "SecurityError") << code;
    }
    EXPECT_EQ(eval("try { w.document } catch (e) { [e.code, e instanceof DOMException, e.constructor === DOMException].join() }"),
              "18,true,true");
    EXPECT_EQ(tree.eval(cross, "[nameOf(function () { parent.document }), nameOf(function () { top.w }),"
                               " nameOf(function () { parent[0].secret })].join()"), "SecurityError,SecurityError,SecurityError");
    EXPECT_EQ(eval("document.getElementById('cross').contentDocument === null"), "true");
    EXPECT_EQ(eval("document.getElementById('cross').getSVGDocument() === null"), "true");
}

TEST_F(Frames, KeysThatReadAsUndefinedInstead) {
    // So that a WindowProxy may be a promise's value, an operand of instanceof or concat()
    EXPECT_EQ(eval("[w.then, w[Symbol.toStringTag], w[Symbol.hasInstance], w[Symbol.isConcatSpreadable]].map(String).join()"),
              "undefined,undefined,undefined,undefined");
    EXPECT_EQ(eval("Object.prototype.toString.call(w) + [].concat(w).length + (w instanceof Object)"), "[object Object]1false");
    eval("var got; Promise.resolve(w).then(function (v) { got = v === w; });");
    EXPECT_EQ(eval("got"), "true");
}

TEST_F(Frames, TheProxysShape) {
    EXPECT_EQ(eval("Object.getPrototypeOf(w) === null && Object.isExtensible(w) && typeof w"), "object");
    EXPECT_EQ(eval("Object.keys(w).join()"), "0,1");
    EXPECT_EQ(eval("Object.getOwnPropertyNames(w).filter(function (k) { return isNaN(k); }).sort().join()"),
              "blur,close,closed,focus,frames,length,location,opener,parent,postMessage,self,then,top,window");
    EXPECT_EQ(eval("Object.getOwnPropertySymbols(w).length"), "3");
    EXPECT_EQ(eval("var d = Object.getOwnPropertyDescriptor(w, 'length'), m = Object.getOwnPropertyDescriptor(w, 'postMessage'),"
                   " l = Object.getOwnPropertyDescriptor(w, 'location'), i = Object.getOwnPropertyDescriptor(w, 0);"
                   " [d.enumerable, d.configurable, typeof d.get, typeof d.set, m.enumerable, m.writable, typeof m.value,"
                   "  typeof l.set, i.enumerable, i.configurable, i.writable, i.value === w[0]].join()"),
              "false,true,function,undefined,false,false,function,function,true,true,false,true");
    EXPECT_EQ(eval("[Reflect.setPrototypeOf(w, null), Reflect.setPrototypeOf(w, {}), Reflect.preventExtensions(w)].join()"),
              "true,false,false");
    EXPECT_EQ(thrown("Object.preventExtensions(w)"), "TypeError!");
}

TEST_F(Frames, TheLocationOfAnotherOrigin) {
    for (const char* code : {"w.location.href", "w.location.assign('/x')", "w.location.reload()", "w.location.origin", "w.location.hash = 'x'",
                             "w.location.toString()", "'' + w.location", "w.location.pathname", "w.location.replace = 1",
                             "delete w.location.href", "'hash' in w.location"}) {
        EXPECT_EQ(thrown(code), "SecurityError") << code;
    }
    EXPECT_TRUE(tree.log.empty());
    EXPECT_EQ(eval("[Object.getPrototypeOf(w.location) === null, typeof w.location.replace, w.location.then,"
                   " Object.getOwnPropertyNames(w.location).sort().join('+')].join()"), "true,function,,href+replace+then");
    EXPECT_EQ(eval("var h = Object.getOwnPropertyDescriptor(w.location, 'href'); typeof h.get + typeof h.set"), "undefinedfunction");
}

TEST_F(Frames, ChildFramesByNameAcrossOrigins) {
    // `deep` is of the frame's own origin, `hidden` is not: its name is no one's business
    EXPECT_EQ(eval("[w.deep === w[0], w[1] !== w[0], w.deep.parent === w, w.deep.top === window].join()"), "true,true,true,true");
    EXPECT_EQ(thrown("w.hidden"), "SecurityError");
    EXPECT_EQ(eval("Object.getOwnPropertyDescriptor(w, 'deep').enumerable"), "false");
    // The name another origin's document gives itself is not told, the element's is
    tree.eval(cross, "name = 'spy';");
    EXPECT_EQ(eval("typeof spy"), "undefined");
}

TEST_F(Frames, NoObjectOfOneOriginReachesTheOther) {
    tree.eval(cross, "var mine = {};");
    // What the proxy gives is made in the asking realm, prototypes and all
    EXPECT_EQ(eval("var get = Object.getOwnPropertyDescriptor(w, 'window').get, set = Object.getOwnPropertyDescriptor(w, 'location').set;"
                   " [w.postMessage, w.focus, w.location.replace, get, set].every(function (f) { return f instanceof Function"
                   " && f.constructor === Function && Object.getPrototypeOf(f) === Function.prototype; })"), "true");
    EXPECT_EQ(eval("w.postMessage.constructor('return location.host')()"), "a.test");
    EXPECT_EQ(tree.eval(cross, "parent.postMessage.constructor('return location.host + typeof mine')()"), "b.testobject");
    // Three pages of three origins that only did this and sent messages hold nothing of each other
    eval("w.postMessage({a: 1}, '*'); w[0].postMessage('x', '*');");
    tree.eval(cross, "parent.postMessage([1], '*'); top.location.replace;");
    tree.pump();
    EXPECT_FALSE(tree.script(page).sharedWithOtherFrames());
    EXPECT_FALSE(tree.script(cross).sharedWithOtherFrames());
}

TEST_F(Frames, AWindowProxyFollowsItsFrame) {
    // Another origin's page there: the same proxy, the new page's frames
    tree.load(cross, "https://c.test/next");
    tree.remove(deep);
    tree.remove(hidden);
    EXPECT_EQ(eval("[w === frames[1], w.length, w.closed].join()"), "true,0,false");
    EXPECT_EQ(thrown("w.document"), "SecurityError");
    // And one of this origin: it is no longer out of reach (HTML 7.2.3)
    tree.load(cross, "https://a.test/third");
    EXPECT_EQ(eval("nameOf(function () { w.document }) + (w === frames[1])"), "nonetrue");
}

TEST_F(Frames, AWindowKeptFromBeforeTheLoadIsTheMessagesSource) {
    eval(std::string(kListen) + "var n = document.createElement('iframe'); n.id = 'n'; document.body.appendChild(n);"
                                " var early = n.contentWindow; early.mark = 1;");
    const FrameId inner = tree.frameOf(tree.at(page).document->getElementById("n"));
    EXPECT_EQ(eval("early.mark"), "1");
    tree.load(inner, "https://b.test/widget");
    tree.eval(inner, "parent.postMessage('ready', '*');");
    tree.pump();
    EXPECT_EQ(eval("[heard.length, heard[0].source === early, early === n.contentWindow, early === frames[2]].join()"),
              "1,true,true,true");
    EXPECT_EQ(thrown("early.mark"), "SecurityError");
    // The frame comes back to this origin: the window it shows now, not the first one
    tree.load(inner, "https://a.test/back");
    EXPECT_EQ(eval("[typeof early.mark, early.location.pathname, early.document === n.contentDocument].join()"),
              "undefined,/back,true");
    EXPECT_EQ(eval("new Map([[early, 'found']]).get(n.contentWindow)"), "found");
}

TEST_F(Frames, AFramesOwnWindowIsTheOneOthersHave) {
    EXPECT_EQ(tree.eval(same, "[this === window, globalThis === window, self === window, frames === window, window.window === window,"
                              " (function () { return this === window; })(), window === parent.frames[0], document.defaultView === window,"
                              " window instanceof Window, typeof window].join()"),
              "true,true,true,true,true,true,true,true,true,object");
    // Variables are its properties, and the other way round
    EXPECT_EQ(tree.eval(same, "var v = 1; window.v++; window.fresh = 2; [v, fresh, 'v' in window, Object.keys(window).includes('fresh'),"
                              " delete window.fresh, typeof fresh].join()"), "2,2,true,true,true,undefined");
    EXPECT_EQ(eval("[kid.v, kid.self === kid, kid.eval('this') === kid].join()"), "2,true,true");
}

TEST_F(Frames, EventsAtAFramesWindow) {
    tree.eval(same, "var seen = []; function note(e) { seen.push([e.target === window, e.currentTarget === window, this === window,"
                    " e.composedPath()[0] === window].join()); }"
                    " window.addEventListener('zip', note); addEventListener('zip', note); onmessage = note;"
                    " window.dispatchEvent(new Event('zip')); dispatchEvent(new Event('zip'));"
                    " EventTarget.prototype.dispatchEvent.call(window, new Event('zip'));");
    EXPECT_EQ(tree.eval(same, "seen.length + seen.join()"), "3true,true,true,true,true,true,true,true,true,true,true,true");
    eval("var at = []; kid.addEventListener('zip', function (e) { at.push(e.target === kid, this === kid); });"
         " kid.dispatchEvent(new kid.Event('zip')); var ticked = 0; kid.setTimeout(function () { ticked++; }, 0); kid.postMessage(1, '*');");
    EXPECT_EQ(eval("at.join()"), "true,true");
    tree.pump();
    EXPECT_EQ(eval("ticked"), "1");
    EXPECT_EQ(tree.eval(same, "seen.length + seen[4]"), "5true,true,true,true");
}

TEST_F(Frames, AFrameThatIsGone) {
    eval("var k = kid;");
    tree.eval(same, "var data = {kept: 'yes'}; var ticks = 0; function read() { return data.kept; }"
                    " setInterval(function () { ticks++; }, 1);");
    tree.pump();
    eval("var ad = document.getElementById('cross'); ad.remove(); document.getElementById('same').remove();");
    for (FrameId gone : {deep, hidden, cross, same}) tree.remove(gone);
    EXPECT_EQ(eval("[w.closed, w.length, w.parent === null, w.top === null, length, typeof kid,"
                   " ad.contentDocument].join()"), "true,0,true,true,0,undefined,");
    EXPECT_EQ(thrown("w.postMessage('x', '*'); w.location = '/y'; w.focus();"), "none");
    EXPECT_TRUE(tree.log.empty());
    // Objects this page holds stay as they were, and time stands still there
    EXPECT_EQ(eval("[k.closed, k.data.kept, k.read(), k.parent === null, k.frameElement === null].join()"), "true,yes,yes,true,true");
    const std::string ticks = eval("k.ticks");
    tree.pump();
    EXPECT_EQ(eval("k.ticks"), ticks);
}

// ---------------------------------------------------------------------------
// Navigation of other frames
// ---------------------------------------------------------------------------

TEST_F(Frames, AddressesResolveAgainstTheCallersPage) {
    const std::string to = std::to_string(page) + ">" + std::to_string(cross) + " https://a.test/";
    eval("w.location = 'sub'; w.location.href = '/root'; w.location.replace('?q');");
    EXPECT_EQ(tree.log, (std::vector<std::string>{to + "dir/sub", to + "root", to + "dir/page?q replace"}));
    tree.log.clear();
    // Of the same origin too: the entry's page counts, not the frame's
    const std::string own = std::to_string(page) + ">" + std::to_string(same) + " https://a.test/dir/";
    eval("kid.location = 'one'; kid.location.assign('two'); kid.location.replace('three');");
    EXPECT_EQ(tree.log, (std::vector<std::string>{own + "one", own + "two", own + "three replace"}));
    tree.log.clear();
    tree.eval(cross, "top.location = 'https://b.test/all';");
    EXPECT_EQ(tree.log, std::vector<std::string>{std::to_string(cross) + ">" + std::to_string(page) + " https://b.test/all"});
}

TEST_F(Frames, WindowOpenWithAFramesName) {
    EXPECT_EQ(eval("[open('x', 'ad') === w, open('y', 'kid') === kid].join()"), "true,true");
    EXPECT_EQ(tree.log, (std::vector<std::string>{std::to_string(page) + ">" + std::to_string(cross) + " https://a.test/dir/x",
                                                  std::to_string(page) + ">" + std::to_string(same) + " https://a.test/dir/y"}));
    tree.log.clear();
    EXPECT_EQ(tree.eval(same, "[open('z', '_top') === top, open('z', '_PARENT') === parent].join()"), "true,true");
    EXPECT_EQ(tree.log.size(), 2u);
    EXPECT_EQ(tree.log[0], std::to_string(same) + ">" + std::to_string(page) + " https://a.test/inner/z");
    ScriptContext& scripts = tree.script(same);
    EXPECT_EQ(scripts.frameNamed(""), same);
    EXPECT_EQ(scripts.frameNamed("_self"), same);
    EXPECT_EQ(scripts.frameNamed("_blank"), 0u);
    EXPECT_EQ(scripts.frameNamed("_Top"), page);
    EXPECT_EQ(scripts.frameNamed("nobody"), 0u);
    EXPECT_EQ(tree.script(page).frameNamed("_parent"), page);
    EXPECT_EQ(tree.script(page).frameNamed("deep"), deep);
}

TEST_F(Frames, BadAndRefusedNavigations) {
    EXPECT_EQ(thrown("w.location = 'https://['"), "SyntaxError");
    EXPECT_EQ(thrown("w.location.replace('https://[')"), "SyntaxError");
    // Script in an address does not run in another origin's page
    EXPECT_EQ(thrown("w.location = 'javascript:parent.hacked = 1'"), "none");
    EXPECT_TRUE(tree.log.empty());
    // HTML 7.4.2.2 (navigate), step "not allowed by sandboxing": location throws
    tree.answer = NavigationAnswer::Sandboxed;
    EXPECT_EQ(tree.eval(cross, "nameOf(function () { top.location = 'https://b.test/'; })"), "SecurityError");
    EXPECT_EQ(tree.eval(cross, "nameOf(function () { top.location.replace('https://b.test/'); })"), "SecurityError");
    // What the browser refuses for reasons of its own is not told
    tree.answer = NavigationAnswer::Refused;
    EXPECT_EQ(tree.eval(cross, "nameOf(function () { top.location = 'https://b.test/'; })"), "none");
}

// ---------------------------------------------------------------------------
// window.postMessage (HTML 9.3)
// ---------------------------------------------------------------------------

TEST_F(Frames, AMessageAndItsAnswer) {
    tree.eval(cross, std::string(kListen) + "addEventListener('message', function (e) { e.source.postMessage({got: e.data.n + 1}, e.origin); });");
    eval(std::string(kListen) + "w.postMessage({n: 1}, 'https://b.test'); var early = heard.length;");
    EXPECT_EQ(tree.eval(cross, "heard.length"), "0") << "a message is a task of its own";
    EXPECT_GT(tree.woken, 0);
    tree.pump();
    EXPECT_EQ(tree.eval(cross, "var e = heard[0]; [heard.length, e.origin, e.source === parent, e.type, e instanceof MessageEvent,"
                               " e.lastEventId === '', e.ports.length, e.bubbles, e.cancelable, e.target === window].join()"),
              "1,https://a.test,true,message,true,true,0,false,false,true");
    EXPECT_EQ(eval("[early, heard.length, heard[0].data.got, heard[0].origin, heard[0].source === w].join()"),
              "0,1,2,https://b.test,true");
}

TEST_F(Frames, MessageEventsAreTrusted) {
    tree.eval(cross, kListen);
    eval("w.postMessage(1, '*');");
    tree.pump();
    EXPECT_EQ(tree.eval(cross, "[heard[0].isTrusted, new MessageEvent('message').isTrusted].join()"), "true,false");
    eval("var c = new MessageChannel(), sure; c.port1.onmessage = function (e) { sure = e.isTrusted; }; c.port2.postMessage(1);");
    tree.pump();
    EXPECT_EQ(eval("sure"), "true");
}

TEST_F(Frames, OnlyTheTargetOriginGetsIt) {
    tree.eval(cross, kListen);
    eval("w.postMessage('wrong host', 'https://a.test'); w.postMessage('wrong scheme', 'http://b.test');"
         " w.postMessage('wrong port', 'https://b.test:8443'); w.postMessage('own', '/'); w.postMessage('none given');"
         " w.postMessage('exact', 'https://b.test'); w.postMessage('path', 'https://b.test:443/some/path?x#y'); w.postMessage('any', '*');"
         " w.postMessage('options', {targetOrigin: 'https://b.test'}); w.postMessage('wrong options', {targetOrigin: 'https://a.test'});"
         " w.postMessage('empty options', {});");
    tree.pump();
    EXPECT_EQ(tree.eval(cross, "heard.map(function (e) { return e.data; }).join()"), "exact,path,any,options");
    tree.eval(same, kListen);
    eval("kid.postMessage('own', '/'); kid.postMessage('none given'); kid.postMessage('other', 'https://b.test');");
    tree.pump();
    EXPECT_EQ(tree.eval(same, "heard.map(function (e) { return e.data + e.origin + (e.source === parent); }).join()"),
              "ownhttps://a.testtrue,none givenhttps://a.testtrue");
}

TEST_F(Frames, TheOriginIsCheckedWhenTheMessageArrives) {
    tree.eval(cross, kListen);
    eval("w.postMessage('for b', 'https://b.test'); w.postMessage('for all', '*');");
    tree.load(cross, "https://c.test/");   // before the task runs
    tree.eval(cross, kListen);
    eval("w.postMessage('for b again', 'https://b.test'); w.postMessage('for c', 'https://c.test');");
    tree.pump();
    const std::string heard = tree.eval(cross, "heard.map(function (e) { return e.data; }).join()");
    EXPECT_EQ(heard.find("for b"), std::string::npos) << heard;
    EXPECT_NE(heard.find("for c"), std::string::npos) << heard;
}

TEST_F(Frames, BadArguments) {
    EXPECT_EQ(thrown("w.postMessage('x', 'nonsense')"), "SyntaxError");
    EXPECT_EQ(thrown("w.postMessage('x', '')"), "SyntaxError");
    EXPECT_EQ(thrown("w.postMessage('x', 'null')"), "SyntaxError");
    EXPECT_EQ(thrown("w.postMessage()"), "TypeError!");
    EXPECT_EQ(thrown("w.postMessage(function () {}, '*')"), "DataCloneError");
    EXPECT_EQ(thrown("w.postMessage({el: document.body}, '*')"), "DataCloneError");
    EXPECT_EQ(thrown("w.postMessage('x', '*', [{}])"), "DataCloneError");   // not a transferable object
}

TEST_F(Frames, WindowsAreNotCloned) {
    EXPECT_EQ(thrown("w.postMessage(window, '*')"), "DataCloneError");
    EXPECT_EQ(thrown("w.postMessage({w: w}, '*')"), "DataCloneError");
    EXPECT_EQ(thrown("w.postMessage(kid, '*')"), "DataCloneError");
    EXPECT_EQ(thrown("w.postMessage(location, '*')"), "DataCloneError");
    EXPECT_EQ(thrown("w.postMessage([w.location], '*')"), "DataCloneError");
    EXPECT_EQ(thrown("structuredClone(new EventTarget())"), "DataCloneError");
}

TEST_F(Frames, TheDataIsACopyOfTheReceiversRealm) {
    tree.eval(cross, kListen);
    tree.eval(same, kListen);
    const std::string data = "var data = {list: [1, {two: 2}], when: new Date(5), map: new Map([['k', new Set([1])]]), big: 10n,"
                             " bytes: new Uint8Array([1, 2]), re: /x/gi, none: undefined, err: new RangeError('far')}; data.self = data;";
    eval(data + "w.postMessage(data, '*'); kid.postMessage(data, '*'); data.list[0] = 'changed later';");
    tree.pump();
    const std::string look = "var d = heard[0].data; [d instanceof Object, d.self === d, d.list instanceof Array, d.list[0], d.list[1].two,"
                             " d.when instanceof Date, d.when.getTime(), d.map instanceof Map, d.map.get('k').has(1), typeof d.big,"
                             " d.bytes instanceof Uint8Array, d.bytes[1], String(d.re), 'none' in d, d.err instanceof RangeError, d.err.message].join()";
    const std::string want = "true,true,true,1,2,true,5,true,true,bigint,true,2,/x/gi,true,true,far";
    EXPECT_EQ(tree.eval(cross, look), want);
    EXPECT_EQ(tree.eval(same, look), want);
    EXPECT_EQ(eval("kid.heard[0].data === data"), "false");
}

TEST_F(Frames, TheSenderIsWhoseScriptCalls) {
    tree.eval(same, kListen);
    tree.eval(same, "function send() { postMessage('by itself', '*'); }");
    eval("kid.postMessage('by the parent', '*'); kid.send(); kid.postMessage.call(null, 'borrowed', '*');");
    tree.pump();
    EXPECT_EQ(tree.eval(same, "heard.map(function (e) { return e.data + (e.source === parent) + (e.source === window); }).join()"),
              "by the parenttruefalse,by itselffalsetrue,borrowedtruefalse");
}

TEST_F(Frames, MessagesArriveInOrder) {
    tree.eval(cross, kListen);
    eval("for (var i = 0; i < 5; i++) w.postMessage(i, '*');");
    tree.pump();
    EXPECT_EQ(tree.eval(cross, "heard.map(function (e) { return e.data; }).join()"), "0,1,2,3,4");
}

TEST_F(Frames, OpaqueOriginsAreNamedNullAndCannotBeMeant) {
    const FrameId boxed = [&] {
        eval("var i = document.createElement('iframe'); i.id = 'boxed'; document.body.appendChild(i);");
        tree.remove(tree.frameOf(tree.at(page).document->getElementById("boxed")));
        return tree.frame(page, "boxed", "https://a.test/boxed", "", sandbox("allow-scripts"));
    }();
    eval(kListen);
    tree.eval(boxed, std::string(kListen) + "parent.postMessage('from the box', 'https://a.test');");
    EXPECT_EQ(tree.eval(boxed, "origin"), "null");
    eval("var b = document.getElementById('boxed').contentWindow; b.postMessage('named', 'https://a.test'); b.postMessage('own', '/');"
         " b.postMessage('any', '*');");
    tree.pump();
    EXPECT_EQ(eval("[heard.length, heard[0].origin, heard[0].source === b].join()"), "1,null,true");
    EXPECT_EQ(tree.eval(boxed, "heard.map(function (e) { return e.data; }).join()"), "any");
    EXPECT_EQ(thrown("b.document"), "SecurityError");
}

TEST_F(Frames, PortsAndBuffersMoveToTheOtherFrame) {
    tree.eval(cross, "var log = []; addEventListener('message', function (e) { var p = e.ports[0]; log.push(e.data.buf.byteLength,"
                     " p instanceof MessagePort, Object.isFrozen(e.ports)); p.onmessage = function (m) { p.postMessage(m.data * 2); }; });");
    eval("var c = new MessageChannel(), back = [], buf = new ArrayBuffer(8); c.port1.onmessage = function (e) { back.push(e.data); };"
         " c.port1.postMessage(1);"   // before the port moves: it goes along
         " w.postMessage({buf: buf}, '*', [c.port2, buf]); c.port1.postMessage(2);");
    EXPECT_EQ(eval("buf.byteLength"), "0");
    EXPECT_EQ(thrown("w.postMessage('again', '*', [c.port2])"), "DataCloneError");
    tree.pump(40);
    EXPECT_EQ(tree.eval(cross, "log.join()"), "8,true,true");
    EXPECT_EQ(eval("back.join()"), "2,4");
    // One in the data that is not in the transfer list cannot go
    EXPECT_EQ(thrown("w.postMessage({p: new MessageChannel().port1}, '*')"), "DataCloneError");
    // The options form
    eval("var c2 = new MessageChannel(), got; c2.port1.onmessage = function (e) { got = e.data; };"
         " w.postMessage({buf: new ArrayBuffer(1)}, {targetOrigin: '*', transfer: [c2.port2]}); c2.port1.postMessage(21);");
    tree.pump(40);
    EXPECT_EQ(eval("got"), "42");
}

TEST_F(Frames, APortOfAFrameGoesOnToAWorkerOfItsParent) {
    // Runs the frames until the page has the answers it waits for
    auto until = [&](const std::string& condition) {
        for (int i = 0; i < 200 && eval(condition) != "true"; ++i) tree.pump(5);
        return eval(condition) == "true";
    };
    tree.eval(cross, "var got = [], c = new MessageChannel(); c.port1.onmessage = function (e) { got.push(e.data); parent.postMessage('got', '*'); };"
                     " c.port1.postMessage(1); parent.postMessage('port', '*', [c.port2]);");
    eval("var answers = 0, worker = new Worker('data:text/javascript,' + encodeURIComponent('onmessage = function (e) { var p = e.ports[0];"
         " p.onmessage = function (m) { p.postMessage(m.data * 2); }; };'));"
         " addEventListener('message', function (e) { if (e.data === 'port') worker.postMessage(0, [e.ports[0]]); else answers++; });");
    ASSERT_TRUE(until("answers === 1"));
    tree.eval(cross, "c.port1.postMessage(2); c.port1.postMessage(3);");
    ASSERT_TRUE(until("answers === 3"));
    EXPECT_EQ(tree.eval(cross, "got.join()"), "2,4,6");
    // The worker's port talks to nobody once the frame has gone
    tree.eval(cross, "c.port1.postMessage(4);");
    tree.remove(cross);
    tree.pump(40);
    EXPECT_EQ(eval("answers"), "3");
}

TEST_F(Frames, PortsOfADocumentThatIsGoneAreDead) {
    eval("var got = [], c = new MessageChannel(), kidWindow = document.getElementById('same').contentWindow;"
         " c.port1.onmessage = function (e) { got.push(e.data); };"
         " var other = new kidWindow.MessageChannel();");   // the kid's, sent by this page
    tree.eval(same, "window.onmessage = function (e) { var p = e.ports[0]; p.onmessage = function (m) { p.postMessage('kid ' + m.data); }; };");
    eval("kidWindow.postMessage(0, '*', [c.port2]); c.port1.postMessage(1);");
    tree.pump(40);
    EXPECT_EQ(eval("got.join()"), "kid 1");
    EXPECT_EQ(eval("other.port2.postMessage('through'); got.push(other.port1 instanceof MessagePort);"
                   " var mine = structuredClone(other.port1, {transfer: [other.port1]});"
                   " mine.onmessage = function (e) { got.push(e.data); }; mine instanceof MessagePort"), "true");
    tree.pump(40);
    EXPECT_EQ(eval("got.join()"), "kid 1,false,through");
    eval("c.port1.postMessage(2);");
    tree.load(same, "https://a.test/inner/next");
    eval("c.port1.postMessage(3); other.port2.postMessage('dead'); c.port1.postMessage(4, [new MessageChannel().port1]);");
    tree.pump(40);
    EXPECT_EQ(eval("got.join()"), "kid 1,false,through");
}

// ---------------------------------------------------------------------------
// Sandboxed pages
// ---------------------------------------------------------------------------

TEST(SandboxedFrame, WithoutScriptsNothingRuns) {
    Tree tree;
    const FrameId page = tree.top("https://a.test/", "<iframe id=box></iframe>");
    const FrameId box = tree.frame(page, "box", "https://a.test/box", "", sandbox("allow-same-origin"));
    EXPECT_TRUE(tree.script(box).scriptingDisabled());
    EXPECT_FALSE(tree.script(box).evaluate("1", "x.js").success);
    // Its document can still be read and changed by the page around, whose listeners run
    EXPECT_EQ(tree.eval(page, "var d = document.getElementById('box').contentDocument, n = 0; d.body.innerHTML = '<b onclick=\"parent.n = 9\">x</b>';"
                              " d.body.firstChild.addEventListener('click', function () { n++; });"
                              " d.body.firstChild.dispatchEvent(new Event('click')); [d.body.textContent, n].join()"), "x,1");
}

TEST(SandboxedFrame, WithScriptsAlone) {
    Tree tree;
    const FrameId page = tree.top("https://a.test/", "<iframe id=box></iframe>");
    const FrameId box = tree.frame(page, "box", "https://a.test/box", "", sandbox("allow-scripts"));
    EXPECT_EQ(tree.eval(box, "origin + (1 + 1)"), "null2");
    EXPECT_EQ(tree.script(box).originText(), "null");
    for (const char* code : {"localStorage", "sessionStorage", "document.cookie", "document.cookie = 'a=1'", "indexedDB.open('x')",
                             "parent.document", "top.name"}) {
        EXPECT_EQ(tree.eval(box, "nameOf(function () { " + std::string(code) + " })"), "SecurityError") << code;
    }
    EXPECT_EQ(tree.eval(box, "[alert('x'), confirm('y'), prompt('z'), open('/pop'), frameElement].join()"), ",false,,,");
    EXPECT_TRUE(tree.at(box).dialogs.empty());
    EXPECT_TRUE(tree.log.empty());
}

TEST(SandboxedFrame, ItsRequestsHaveNoOriginButKeepThePagesRules) {
    Tree tree;
    const FrameId page = tree.top("https://a.test/", "<iframe id=box></iframe>");
    const FrameId box = tree.frame(page, "box", "https://a.test/box", "", sandbox("allow-scripts"));
    std::vector<FetchRequest> sent;
    for (FrameId id : {page, box}) {
        tree.script(id).setFetchHandler([&sent](const FetchRequest& request, FetchDone) { sent.push_back(request); });
        tree.eval(id, "fetch('http://a.test/data'); var x = new XMLHttpRequest(); x.open('GET', '/x'); x.send(); 1");
    }
    ASSERT_EQ(sent.size(), 4u);
    for (size_t i : {0, 1}) {
        EXPECT_EQ(sent[i].initiator, "https://a.test/");
        EXPECT_EQ(sent[i].pageUrl, "https://a.test/");
        EXPECT_EQ(sent[i + 2].initiator, "about:srcdoc");
        EXPECT_EQ(sent[i + 2].pageUrl, "https://a.test/box");
    }
}

TEST(SandboxedFrame, WhatTheTokensAllow) {
    Tree tree;
    const FrameId page = tree.top("https://a.test/", "<iframe id=box></iframe>");
    const FrameId box = tree.frame(page, "box", "https://a.test/box", "",
                                   sandbox("allow-scripts allow-same-origin allow-modals allow-popups"));
    EXPECT_EQ(tree.eval(box, "alert('x'); [confirm('y'), origin, typeof localStorage, parent.document === top.document, open('/pop') !== null].join()"),
              "true,https://a.test,object,true,true");
    EXPECT_EQ(tree.at(box).dialogs, (std::vector<std::string>{"x", "y"}));
    EXPECT_EQ(tree.log, std::vector<std::string>{"open https://a.test/pop"});
}

TEST(SandboxedFrame, AFragmentOfThePageAroundIsANavigationToo) {
    Tree tree;
    const FrameId page = tree.top("https://a.test/", "<iframe id=box></iframe><iframe id=free></iframe>");
    const FrameId box = tree.frame(page, "box", "https://a.test/box", "", sandbox("allow-scripts allow-same-origin"));
    const FrameId free = tree.frame(page, "free", "https://a.test/free");
    tree.answer = NavigationAnswer::Sandboxed;
    EXPECT_EQ(tree.eval(box, "nameOf(function () { top.location.hash = 'x'; })"), "SecurityError");
    EXPECT_EQ(tree.eval(page, "location.hash"), "");
    EXPECT_EQ(tree.eval(free, "nameOf(function () { top.location.hash = 'y'; })"), "none");
    EXPECT_EQ(tree.eval(page, "location.hash"), "#y");
}

// ---------------------------------------------------------------------------
// Load events
// ---------------------------------------------------------------------------

TEST_F(Frames, TheWindowsLoadEventWaitsForTheFrames) {
    int loading = 2, listeners = 0;
    tree.script(page).setChildFramesLoading([&loading] { return loading > 0; });
    tree.script(page).addEventListener("load", [&listeners] { ++listeners; });
    eval("var log = []; addEventListener('load', function () { log.push('window ' + document.readyState); });"
         " ['same', 'cross'].forEach(function (id) { document.getElementById(id).addEventListener('load', function (e) {"
         " log.push(id + e.bubbles + (e.target === this)); }); });");
    tree.script(page).fireLoadEvent();
    EXPECT_EQ(eval("log.join()"), "");
    DOMDocument& document = *tree.at(page).document;
    loading = 1;
    tree.script(page).fireFrameElementLoad(document.getElementById("same"));
    EXPECT_EQ(eval("log.join()"), "samefalsetrue");
    EXPECT_EQ(listeners, 0);
    loading = 0;
    tree.script(page).fireFrameElementLoad(document.getElementById("cross"));
    EXPECT_EQ(eval("log.join()"), "samefalsetrue,crossfalsetrue,window complete");
    EXPECT_EQ(listeners, 1);
    // A later document of a frame fires at its element alone
    tree.script(page).fireFrameElementLoad(document.getElementById("same"));
    EXPECT_EQ(eval("log.length"), "4");
    EXPECT_EQ(listeners, 1);
}

TEST_F(Frames, AFrameThatGoesAwayUnblocksTheLoadEvent) {
    bool loading = true;
    tree.script(page).setChildFramesLoading([&loading] { return loading; });
    eval("var loads = 0; onload = function () { loads++; };");
    tree.script(page).fireLoadEvent();
    tree.pump();
    EXPECT_EQ(eval("loads"), "0");
    loading = false;
    tree.pump();
    EXPECT_EQ(eval("loads"), "1");
}

TEST(SandboxedFrame, TheBrowserHearsOfTheLoadWithoutScripts) {
    Tree tree;
    const FrameId page = tree.top("https://a.test/", "<iframe id=box></iframe>");
    const FrameId box = tree.frame(page, "box", "https://a.test/box", "", sandbox(""));
    int loads = 0;
    tree.script(box).addEventListener("load", [&loads] { ++loads; });
    tree.script(box).fireLoadEvent();
    EXPECT_EQ(loads, 1);
}

TEST_F(Frames, ABlankFrameLoadsWhileItIsInserted) {
    const std::string insert = "var seq = [], n = document.createElement('iframe'); SRC n.onload = function () {"
                               " seq.push('load' + (n.contentWindow === frames[length - 1])); };"
                               " document.body.appendChild(n); seq.push('inserted'); seq.join()";
    const auto with = [&](const std::string& src) { return std::string(insert).replace(insert.find("SRC"), 3, src); };
    EXPECT_EQ(eval(with("")), "inserted") << "left to the browser";
    tree.firesInitialLoads = true;
    EXPECT_EQ(eval(with("")), "loadtrue,inserted");
    EXPECT_EQ(eval(with("n.src = 'about:blank#x';")), "loadtrue,inserted");
    EXPECT_EQ(eval(with("n.src = '/page';")), "inserted");
    EXPECT_EQ(eval(with("n.srcdoc = '';")), "inserted");
}

// ---------------------------------------------------------------------------
// Cookies
// ---------------------------------------------------------------------------

TEST(FrameCookies, APageAroundOfAnotherSiteTakesTheSameSiteOnes) {
    Tree tree;
    const FrameId page = tree.top("https://samesite.test/", "");
    tree.eval(page, "document.cookie = 'strict=1; SameSite=Strict'; document.cookie = 'any=1; SameSite=None; Secure';");
    EXPECT_NE(tree.eval(page, "document.cookie").find("strict=1"), std::string::npos);
    tree.foreignPagesAround = true;
    EXPECT_EQ(tree.eval(page, "document.cookie"), "any=1");
    tree.eval(page, "document.cookie = 'lax=1; SameSite=Lax';");
    tree.foreignPagesAround = false;
    EXPECT_EQ(tree.eval(page, "document.cookie").find("lax=1"), std::string::npos);
    tree.eval(page, "document.cookie = 'strict=; max-age=0'; document.cookie = 'any=; max-age=0; SameSite=None; Secure';");
}

TEST_F(Frames, AnEventStreamSaysWhoseItIs) {
    std::vector<FetchRequest> sent;
    // (with a stream host the page does not say it: the browser knows)
    tree.script(cross).setFetchHandler([&sent](const FetchRequest& request, FetchDone) { sent.push_back(request); });
    tree.eval(cross, "var stream = new EventSource('/events');");
    tree.pump();
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent[0].initiator, "https://b.test/ad");
    EXPECT_EQ(sent[0].pageUrl, "https://b.test/ad");
    tree.eval(cross, "stream.close();");
}

// ---------------------------------------------------------------------------
// <noscript>, and what a javascript: URL gives
// ---------------------------------------------------------------------------

TEST(ScriptingDisabled, NoscriptHoldsElements) {
    const std::string html = "<body><noscript><p id=p>a &amp; b</p></noscript></body>";
    for (const bool scripting : {true, false}) {
        HTMLDocumentParser parser(html, scripting);
        EXPECT_EQ(parser.pump(), HTMLDocumentParser::Stop::Done);
        auto document = parser.releaseDocument();
        ASSERT_NE(document, nullptr);
        EXPECT_EQ(document->scriptingDisabled(), !scripting);
        EXPECT_EQ(document->getElementById("p") == nullptr, scripting);
        EXPECT_EQ(document->body()->innerHTML(), scripting ? "<noscript><p id=p>a &amp; b</p></noscript>"
                                                           : "<noscript><p id=\"p\">a &amp; b</p></noscript>");
        document->body()->setInnerHTML("<noscript><i id=i></i></noscript>");
        EXPECT_EQ(document->getElementById("i") == nullptr, scripting);
    }
}

TEST_F(Frames, AStringAScriptGivesIsToldFromOtherValues) {
    EXPECT_TRUE(tree.script(page).evaluate("'<p>' + 1", "javascript:").returnedString);
    EXPECT_FALSE(tree.script(page).evaluate("void '<p>'", "javascript:").returnedString);
    EXPECT_FALSE(tree.script(page).evaluate("5", "javascript:").returnedString);
}

// ---------------------------------------------------------------------------
// A document that is gone
// ---------------------------------------------------------------------------

TEST_F(Frames, NothingOfADiscardedPageRuns) {
    tree.eval(same, std::string(kListen) + "var ran = []; setTimeout(function () { ran.push('timer'); }, 0);"
                    " requestAnimationFrame(function () { ran.push('frame'); });"
                    " addEventListener('load', function () { ran.push('load'); });");
    eval("var old = kid; kid.postMessage('late', '*'); kid.Promise.resolve().then(kid.eval('(function () { ran.push(\"job\"); })'));"
         " var kept = kid.ran, heardThere = kid.heard;");
    ScriptContext* gone = &tree.script(same);
    tree.load(same, "https://a.test/other");
    EXPECT_TRUE(gone->discarded());
    EXPECT_FALSE(gone->evaluate("ran.push('evaluated')", "late.js").success);
    gone->runAnimationFrames();
    gone->fireLoadEvent();
    tree.pump();
    EXPECT_EQ(eval("kept.join()"), "job") << "only the microtask, which ran before the page went";
    EXPECT_EQ(eval("[kid.location.pathname, heardThere.length, typeof kid.ran, old === kid].join()"), "/other,0,undefined,true");
}

TEST_F(Frames, ADiscardedDocumentActsForNobody) {
    tree.eval(same, "var t = top, ad = parent.frames[1], mine = window;"
                    " function act() { t.location = '/x'; ad.location = '/y'; mine.location = '/z'; location.href = '/own';"
                    "  ad.postMessage('late', '*'); t.postMessage('late', '*'); ad.focus(); focus(); document.cookie = 'late=1';"
                    "  return [open('/pop'), open('/w', 'ad'), open('/v', '_self'), top, parent, length, name, document.cookie].join('|'); }");
    eval(std::string(kListen) + "var act = kid.act, peek = kid.eval('(function () { return nameOf(function () { mine.document; }); })');");
    tree.eval(cross, kListen);
    for (const char* next : {"https://a.test/next", "https://b.test/next"}) {
        tree.load(same, next);
        tree.log.clear();
        EXPECT_EQ(eval("act()"), "|||||0||") << next;
        tree.pump();
        EXPECT_TRUE(tree.log.empty()) << next << ": " << tree.log.front();
        EXPECT_EQ(eval("heard.length"), "0") << next;
        EXPECT_EQ(tree.eval(cross, "heard.length"), "0") << next;
        EXPECT_EQ(eval("peek()"), std::string(next).find("a.test") != std::string::npos ? "none" : "SecurityError");
    }
}

TEST(FramesWithoutAHost, AWindowIsItsOwnParent) {
    HTMLParser parser;
    auto document = parser.parse("<html><body></body></html>");
    ScriptContext script;
    script.initialize(document.get());
    script.setPageUrl("https://a.test/");
    EXPECT_EQ(script.frameId(), 0u);
    EXPECT_EQ(script.evaluate("[parent === window, top === window, length].join()", "x.js").value, "true,true,0");
    script.evaluate("var got; onmessage = function (e) { got = e.data.n + e.origin + (e.source === window); }; postMessage({n: 1}, '*');", "x.js");
    script.processTimers();
    EXPECT_EQ(script.evaluate("got", "x.js").value, "1https://a.testtrue");
    EXPECT_FALSE(script.sharedWithOtherFrames());
}

// Zepra's own scripts are compiled for the first page of a thread only. What
// they make in each page is that page's own all the same.
TEST(OwnScripts, PagesShareTheCodeAndNothingElse) {
    using Zepra::Runtime::CellHeap;
    struct Page {
        std::unique_ptr<DOMDocument> document = HTMLParser().parse("<html><body><p id=p></p></body></html>");
        ScriptContext script;
        Page() {
            script.initialize(document.get());
            script.setPageUrl("https://a.test/");
        }
        std::string eval(const std::string& code) {
            const ScriptResult result = script.evaluate(code, "x.js");
            return result.success ? result.value : result.error;
        }
    };
    // Interfaces written in script, each from another of the scripts
    const std::string made = "[typeof structuredClone, new Headers({a: 1}).get('a'), new URLSearchParams('a=1&b=2').get('b'),"
                             " new DOMRect(1, 2, 3, 4).right, typeof EventSource, typeof WebSocket, typeof indexedDB.open,"
                             " localStorage.getItem('none')].join()";
    const bool flushed = Zepra::Bytecode::bytecodeFlushEnabled();
    const unsigned age = Zepra::Bytecode::bytecodeFlushAge();
    Zepra::Bytecode::setBytecodeFlushing(true, 2);

    auto first = std::make_unique<Page>();
    const std::string expected = first->eval(made);
    EXPECT_EQ(expected, "function,1,2,4,function,function,function,");
    const size_t compiled = ScriptContext::ownScriptsCompiled();
    EXPECT_GT(compiled, 0u);

    Page second;
    EXPECT_EQ(ScriptContext::ownScriptsCompiled(), compiled);
    EXPECT_EQ(second.eval(made), expected);

    // What one page changes is not seen in the other
    first->eval("Headers.prototype.get = () => 'changed'; Headers.mine = 1; DOMRect.prototype.extra = 1;"
                "Object.prototype.leak = 1; TypeError.prototype.name = 'Changed';");
    EXPECT_EQ(second.eval("[new Headers({a: 1}).get('a'), Headers.mine, new DOMRect().extra, ({}).leak].join()"), "1,,,");
    // Errors its functions throw are of its own realm
    EXPECT_EQ(second.eval("try { new URLSearchParams([['a']]); 'none' } catch (e) { [e instanceof TypeError, e.name].join() }"), "true,TypeError");

    // The page that compiled them goes, and the code no one called lately
    first.reset();
    CellHeap& heap = CellHeap::current();
    while (!heap.collectClosedRealms(1000)) {}
    for (int i = 0; i < 6; ++i) heap.collect(CellHeap::Kind::Major);
    heap.finalizeAll();
    EXPECT_EQ(second.eval(made), expected);
    Page third;
    EXPECT_EQ(ScriptContext::ownScriptsCompiled(), compiled);
    EXPECT_EQ(third.eval(made), expected);
    Zepra::Bytecode::setBytecodeFlushing(flushed, age);
}
