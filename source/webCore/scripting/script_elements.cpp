// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file script_elements.cpp
 * @brief <script> elements: when they run (HTML "prepare the script
 *        element" and "execute the script element")
 *
 * Every script an element carries runs through executeScriptElement(), from
 * one of three places:
 *  - prepareScript(), right away: inline classic scripts
 *  - the parser's driver: the parser's blocking external scripts, once
 *    fetched, before the next parser script; then, when the parser is done,
 *    defer scripts and parser-inserted modules, in document order. The
 *    browser drives it with advanceParsing() from its event loop, which
 *    returns instead of waiting for a source (the page paints and takes
 *    input meanwhile); runParserScripts()/runDeferredScripts() block instead
 *  - runReadyScripts(), from the timer pump: async scripts and the ones other
 *    scripts insert, each as a task of its own once its source arrived
 *    (those that set async = false in insertion order, the rest as they come)
 *
 * The fetch goes through the ScriptFetcher the browser installed, which may
 * answer at once or later from another thread: the answer only lands in an
 * inbox, so an external script a script inserts never runs inside the
 * appendChild that inserted it, but after that script is over.
 *
 * Module scripts keep the module timing (deferred, or async) and run as ES
 * modules with their imports (script_modules.cpp); document.currentScript
 * is null while they run.
 */

#include "scripting/script_context.hpp"
#include "scripting/frame_bindings.hpp"
#include "scripting/main_thread_wake.hpp"
#include "scripting/dom_bindings.hpp"
#include "scripting/page_url.hpp"
#include "html/html_parser.hpp"

#include "runtime/execution/vm.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>

namespace Zepra::WebCore {

using namespace Zepra::Runtime;

/// Fetch results that arrived, waiting for the main thread
struct ScriptInbox {
    std::mutex mutex;
    std::condition_variable arrived;
    std::vector<std::pair<int, ScriptFetchResult>> done;
};

/// A prepared script on its way to running
struct PendingScript {
    int id = 0;
    DOMElement* element = nullptr;   // valid while its wrapper is in pendingScriptStore_
    bool external = false;
    bool module = false;
    bool ready = false;              // the source is here (or the fetch failed)
    bool failed = false;             // fire error instead of running
    bool parserInserted = false;     // the parser stopped for it (not defer/async)
    std::string url;                 // the script's URL (the page's, inline)
    std::string source;
    std::string error;
    bool mutedErrors = false;        // ScriptFetchResult::mutedErrors
    uint32_t firstLine = 1;
    std::chrono::steady_clock::time_point prepared = std::chrono::steady_clock::now();
};

namespace {

enum class ScriptKind { Classic, Module, None };

std::string trimmedLower(std::string s) {
    auto space = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; };
    while (!s.empty() && space((unsigned char)s.back())) s.pop_back();
    size_t start = 0;
    while (start < s.size() && space((unsigned char)s[start])) start++;
    s = s.substr(start);
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
    return s;
}

// The script's type: classic for the JavaScript MIME types (and no type),
// module for "module", none for anything else (JSON, templates, text/babel)
ScriptKind scriptKind(const DOMElement* script) {
    std::string type;
    if (script->hasAttribute("type")) {
        type = script->getAttribute("type");
        if (type.empty()) return ScriptKind::Classic;
    } else if (script->hasAttribute("language")) {
        std::string language = script->getAttribute("language");
        if (language.empty()) return ScriptKind::Classic;
        type = "text/" + language;
    } else {
        return ScriptKind::Classic;
    }
    type = trimmedLower(type);
    static const char* const kJavaScriptTypes[] = {
        "application/ecmascript", "application/javascript", "application/x-ecmascript",
        "application/x-javascript", "text/ecmascript", "text/javascript", "text/javascript1.0",
        "text/javascript1.1", "text/javascript1.2", "text/javascript1.3", "text/javascript1.4",
        "text/javascript1.5", "text/jscript", "text/livescript", "text/x-ecmascript", "text/x-javascript",
    };
    for (const char* js : kJavaScriptTypes) {
        if (type == js) return ScriptKind::Classic;
    }
    if (type == "module") return ScriptKind::Module;
    return ScriptKind::None;
}

// A script's text: its Text children, not its descendants'
std::string childText(const DOMElement* script) {
    std::string text;
    for (const auto& c : script->childNodes()) {
        if (c->nodeType() == NodeType::Text) text += c->nodeValue();
    }
    return text;
}

std::string storeKey(int id) { return "s" + std::to_string(id); }

constexpr int kScriptWaitMs = 60000;

} // namespace

void ScriptContext::setupScriptElements() {
    if (!vm_ || !domBindings_) return;
    scriptInbox_ = std::make_shared<ScriptInbox>();
    pendingScriptStore_ = new Object();
    vm_->setGlobal("__zepraPendingScripts__", Value::object(pendingScriptStore_));
    domBindings_->setScriptElementHook([this](DOMElement* script) { prepareScript(script, false); });
    domBindings_->setDocumentUrlSource([this] { return baseUrl(); });
    DOMBindings::DocumentStreamHooks hooks;
    // (a script of another frame may write, with its own page in place)
    hooks.write = [this](const std::string& text) { inPlace([&] { documentWrite(text); }); };
    hooks.open = [this] { inPlace([this] { documentOpen(); }); };
    hooks.close = [this] { inPlace([this] { documentClose(); }); };
    domBindings_->setDocumentStreamHooks(std::move(hooks));
}

void ScriptContext::prepareScript(DOMElement* element, bool parserInserted, uint32_t firstLine) {
    if (!element || !vm_ || !domBindings_ || element->scriptAlreadyStarted()) return;
    if (discarded_ || scriptingDisabled()) return;
    Entry entry(*this);
    const bool hasSrc = element->hasAttribute("src");
    std::string text = childText(element);
    // An empty script waits for its text or src (it is prepared again then)
    if (!hasSrc && text.empty()) return;
    if (!domBindings_->isConnected(element)) return;
    // An import map: its specifier mappings apply to the modules after it
    if (element->hasAttribute("type") && trimmedLower(element->getAttribute("type")) == "importmap") {
        element->setScriptAlreadyStarted(true);
        if (!hasSrc) registerImportMap(text);
        return;
    }
    const ScriptKind kind = scriptKind(element);
    if (kind == ScriptKind::None) return;
    if (parserInserted) element->setScriptForceAsync(false);
    element->setScriptAlreadyStarted(true);
    // nomodule: the fallback for browsers that cannot run the type="module" ones
    if (kind == ScriptKind::Classic && element->hasAttribute("nomodule")) return;

    auto script = std::make_shared<PendingScript>();
    script->id = nextScriptId_++;
    script->element = element;
    script->module = kind == ScriptKind::Module;
    script->firstLine = firstLine;
    pendingScriptStore_->set(storeKey(script->id), domBindings_->wrap(element));

    const bool async = element->hasAttribute("async");
    const bool defer = element->hasAttribute("defer");
    if (hasSrc) {
        script->external = true;
        std::string src = element->getAttribute("src");
        PageUrl url = src.find_first_not_of(" \t\n\r\f") == std::string::npos
            ? PageUrl() : PageUrl::resolve(baseUrl(), src);
        if (!url.valid) {
            // An empty or unusable src: an error event, as a task
            script->failed = script->ready = true;
            script->error = "invalid src '" + src + "'";
            asyncScripts_.push_back(script);
            return;
        }
        script->url = url.href();
        startScriptFetch(script);
    } else {
        script->url = pageUrl_;
        script->source = std::move(text);
        script->ready = true;
    }

    if (script->module) {
        if (parserInserted && !async) deferredScripts_.push_back(script);
        else if (script->external && !async && !element->scriptForceAsync()) orderedScripts_.push_back(script);
        else asyncScripts_.push_back(script);
        return;
    }
    script->parserInserted = parserInserted && !async && !(defer && script->external);
    if (!script->external) {
        executeScriptElement(*script);
        return;
    }
    if (parserInserted && !async && defer) {
        deferredScripts_.push_back(script);
    } else if (parserInserted && !async) {
        // Parser-blocking: the parser is not interleaved with scripts yet, so
        // "blocking" means it runs before the next script the walk reaches
        parserBlockingScript_ = script;
    } else if (!async && !element->scriptForceAsync()) {
        orderedScripts_.push_back(script);
    } else {
        asyncScripts_.push_back(script);
    }
}

void ScriptContext::collectParserScripts(std::function<uint32_t(DOMElement*)> firstLineOf) {
    parserScriptCount_ = parserScriptNext_ = 0;
    parserBlockingScript_.reset();
    parserFirstLine_ = std::move(firstLineOf);
    parsePhase_ = ParsePhase::Idle;
    if (!document_ || !vm_ || !domBindings_ || !pendingScriptStore_) return;
    // The scripts the parser made, in document order. Taken before any of
    // them runs: a script that removes itself (Cloudflare's email-decode,
    // analytics snippets) or inserts nodes must not make the walk skip or
    // repeat one. Their wrappers keep them alive meanwhile.
    std::vector<DOMElement*> scripts;
    std::function<void(DOMNode*)> collect = [&](DOMNode* node) {
        for (const auto& c : node->childNodes()) {
            if (c->nodeType() != NodeType::Element) continue;
            auto* e = static_cast<DOMElement*>(c.get());
            std::string tag = e->tagName();
            std::transform(tag.begin(), tag.end(), tag.begin(), [](unsigned char ch) { return std::tolower(ch); });
            if (tag == "script") scripts.push_back(e);
            else collect(e);
        }
    };
    collect(document_);
    for (size_t i = 0; i < scripts.size(); i++) {
        pendingScriptStore_->set("p" + std::to_string(i), domBindings_->wrap(scripts[i]));
    }
    parserScriptCount_ = scripts.size();
    parsePhase_ = ParsePhase::ParserScripts;
}

bool ScriptContext::scriptSourceReady(PendingScript& script, bool wait) {
    collectArrivedScripts();
    if (script.ready) return true;
    if (wait) {
        waitForScript(script, kScriptWaitMs);
        return true;
    }
    if (std::chrono::steady_clock::now() - script.prepared < std::chrono::milliseconds(kScriptWaitMs)) return false;
    // Given up on, as the blocking wait would: it gets its error event
    fetchingScripts_.erase(script.id);
    script.ready = script.failed = true;
    script.error = "timed out";
    return true;
}

bool ScriptContext::advanceParserScripts(bool wait, std::chrono::steady_clock::time_point deadline) {
    if (!pendingScriptStore_) return true;
    auto pastDeadline = [&] { return !wait && std::chrono::steady_clock::now() >= deadline; };
    for (;;) {
        if (std::shared_ptr<PendingScript> blocking = parserBlockingScript_) {
            if (!scriptSourceReady(*blocking, wait)) return false;
            parserBlockingScript_.reset();
            runTask([&] { executeScriptElement(*blocking); }, "script");
            if (pastDeadline()) return parser_ ? parser_->done() : parserScriptNext_ >= parserScriptCount_;
            continue;
        }
        if (parser_) {
            if (parser_->scriptCreated()) return true;
            // The script the parser stopped at before parsing began here
            // (the browser runs it up to its first script), else the next one
            DOMElement* element = parser_->takePausedScript();
            if (!element) {
                if (parser_->done() || parser_->pump() != HTMLDocumentParser::Stop::Script) {
                    // Done (the network parser's input is complete)
                    pendingScriptStore_->deleteProperty("parserRefs");
                    return true;
                }
                element = parser_->takePausedScript();
            }
            if (element) prepareParserScript(element);
            if (!parserBlockingScript_ && pastDeadline()) return parser_->done();
            continue;
        }
        if (parserScriptNext_ >= parserScriptCount_) return true;
        const std::string key = "p" + std::to_string(parserScriptNext_++);
        Value wrapper = pendingScriptStore_->get(key);
        auto* element = wrapper.isObject() ? static_cast<DOMElement*>(DOMBindings::nodeOf(wrapper.asObject())) : nullptr;
        // One an earlier script removed does not run (prepareScript checks).
        // The store keeps the element until prepareScript is done with it,
        // since running the script is a task boundary
        if (element) prepareScript(element, true, parserFirstLine_ ? parserFirstLine_(element) : 1);
        pendingScriptStore_->deleteProperty(key);
        if (!element) continue;
        if (!parserBlockingScript_ && pastDeadline()) return parserScriptNext_ >= parserScriptCount_;
    }
}

bool ScriptContext::advanceDeferredScripts(bool wait, std::chrono::steady_clock::time_point deadline) {
    // In order; a defer script cannot add another one (only the parser can)
    while (!deferredScripts_.empty()) {
        std::shared_ptr<PendingScript> script = deferredScripts_.front();
        if (script->external && !scriptSourceReady(*script, wait)) return false;
        deferredScripts_.erase(deferredScripts_.begin());
        runTask([&] { executeScriptElement(*script); }, "script");
        if (!wait && std::chrono::steady_clock::now() >= deadline) return deferredScripts_.empty();
    }
    return true;
}

void ScriptContext::runParserScripts(const std::function<uint32_t(DOMElement*)>& firstLineOf) {
    Entry entry(*this);
    collectParserScripts(firstLineOf);
    advanceParserScripts(true, {});
    parsePhase_ = ParsePhase::Idle;
}

void ScriptContext::beginParsing(std::function<uint32_t(DOMElement*)> firstLineOf) {
    parser_.reset();
    collectParserScripts(std::move(firstLineOf));
}

void ScriptContext::beginParsing(std::unique_ptr<HTMLDocumentParser> parser,
                                 std::function<uint32_t(DOMElement*)> firstLineOf) {
    parserScriptCount_ = parserScriptNext_ = 0;
    parserBlockingScript_.reset();
    parserFirstLine_ = std::move(firstLineOf);
    parser_ = std::move(parser);
    parsePhase_ = parser_ && vm_ && domBindings_ && pendingScriptStore_ ? ParsePhase::ParserScripts : ParsePhase::Idle;
    if (parsePhase_ == ParsePhase::Idle) parser_.reset();
}

HTMLDocumentParser* ScriptContext::activeParser() const {
    return parser_ && !parser_->done() ? parser_.get() : nullptr;
}

void ScriptContext::pinParserElements() {
    if (!parser_ || !pendingScriptStore_ || !domBindings_) return;
    // A script may take an open element out of the tree; the parser keeps
    // inserting into it (as browsers do), so its wrapper must own it
    Object* refs = new Object();
    size_t i = 0;
    for (DOMElement* element : parser_->referencedElements()) {
        refs->set(std::to_string(i++), domBindings_->wrap(element));
    }
    pendingScriptStore_->set("parserRefs", Value::object(refs));
}

void ScriptContext::prepareParserScript(DOMElement* script) {
    pinParserElements();
    prepareScript(script, true, parserFirstLine_ ? parserFirstLine_(script) : 1);
    // A script-created parser has no one waiting to resume it later: its
    // external scripts keep their order but run as they arrive
    if (parserBlockingScript_ && parser_ && parser_->scriptCreated()) {
        orderedScripts_.push_back(parserBlockingScript_);
        parserBlockingScript_.reset();
    }
}

void ScriptContext::parseWrittenInput() {
    while (parser_ && !parser_->done() && !parserBlockingScript_) {
        HTMLDocumentParser::Stop stop = parser_->pumpToInsertionPoint();
        if (stop != HTMLDocumentParser::Stop::Script) break;
        if (DOMElement* element = parser_->takePausedScript()) prepareParserScript(element);
    }
}

void ScriptContext::documentWrite(const std::string& text) {
    if (!document_ || !domBindings_ || discarded_) return;
    Entry entry(*this);
    if (!parser_ || !parser_->hasInsertionPoint()) {
        if (ignoreDestructiveWrites_ > 0 || activeParser()) {
            // An async or deferred external script, a timer during the load:
            // browsers ignore these writes rather than wipe the page
            log("[document.write] ignored: no insertion point (the call came from an "
                "asynchronously loaded script or a task during the load)");
            return;
        }
        documentOpen();
        if (!parser_ || !parser_->hasInsertionPoint()) return;
    }
    parser_->insertAtInsertionPoint(text);
    // A parser-blocking script is pending: the text waits in the input
    // stream until the parser resumes after it
    if (parserBlockingScript_) return;
    parseWrittenInput();
}

void ScriptContext::documentOpen() {
    if (!document_ || !domBindings_ || !vm_ || discarded_) return;
    Entry entry(*this);
    // The page's parser is still at work: open() does nothing; an open
    // stream stays open
    if (activeParser()) return;
    domBindings_->removeChildrenOf(document_);
    parser_ = std::make_unique<HTMLDocumentParser>(document_);
    setDocumentReadiness("loading");
    std::cout << "[JS] document.open(): the document was cleared for writing" << std::endl;
}

void ScriptContext::documentClose() {
    if (discarded_ || !parser_ || !parser_->scriptCreated() || parser_->done()) return;
    Entry entry(*this);
    parser_->closeInput();
    parseWrittenInput();
    if (parser_ && parser_->done()) {
        pendingScriptStore_->deleteProperty("parserRefs");
        setDocumentReadiness("interactive");
        // What a script wrote into a frame loads like a page: `load` at its
        // window and at the frame's element
        if (frames_ && frames_->nested()) fireLoadEvent();
        else setDocumentReadiness("complete");
    }
}

void ScriptContext::setDocumentReadiness(const std::string& state) {
    if (!domBindings_ || domBindings_->readyState() == state) return;
    domBindings_->setReadyState(state);
    const double now = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (state == "interactive" && timing_.domInteractive == 0) timing_.domInteractive = now;
    else if (state == "complete" && timing_.domComplete == 0) timing_.domComplete = now;
    if (vm_ && document_) {
        runTask([this] { domBindings_->fireEvent(document_, "readystatechange", false, false); },
                "readystatechange listener");
    }
}

bool ScriptContext::advanceParsing(std::chrono::steady_clock::time_point deadline) {
    if (scriptsHeld()) return false;
    Entry entry(*this);
    if (parsePhase_ == ParsePhase::ParserScripts) {
        if (!advanceParserScripts(false, deadline)) return false;
        parsePhase_ = ParsePhase::DeferredScripts;
        // The parser stopped: the document is interactive before the defer
        // scripts run (HTML "the end", step 3)
        setDocumentReadiness("interactive");
        if (std::chrono::steady_clock::now() >= deadline) return false;
    }
    if (parsePhase_ == ParsePhase::DeferredScripts) {
        if (!advanceDeferredScripts(false, deadline)) return false;
        // Parsing is over: DOMContentLoaded; then the async and
        // script-inserted scripts that already arrived. The window's load
        // event waits for the rest (runReadyScripts runs them as they come).
        parsePhase_ = ParsePhase::Done;
        if (domBindings_) domBindings_->pageParsed();
        fireDOMContentLoaded();
        runReadyScripts(deadline);   // (the others at the next processTimers())
        fireLoadEvent();
    }
    return true;
}

void ScriptContext::startScriptFetch(const std::shared_ptr<PendingScript>& script) {
    std::weak_ptr<ScriptInbox> inbox = scriptInbox_;
    int id = script->id;
    fetchingScripts_[id] = script;
    ScriptFetchDone done = [inbox, id](ScriptFetchResult result) {
        std::shared_ptr<ScriptInbox> box = inbox.lock();
        if (!box) return;   // the page is gone
        std::lock_guard<std::mutex> lock(box->mutex);
        box->done.emplace_back(id, std::move(result));
        box->arrived.notify_all();
        wakeMainThread();
    };
    std::cout << "[JS] Fetching " << (script->element->scriptForceAsync() ? "script-inserted " : "")
              << "script: " << script->url << std::endl;
    if (!scriptFetcher_) {
        ScriptFetchResult result;
        result.error = "no network for scripts";
        done(std::move(result));
        return;
    }
    const bool withCredentials = script->element->getAttribute("crossorigin") == "use-credentials";
    if (!script->module) {
        // crossorigin: asked for with CORS, as a module always is. Its site
        // has to agree, and the page may then read its errors
        const ScriptFetcher& cors = withCredentials ? credentialedModuleFetcher_ : moduleFetcher_;
        const ScriptFetcher& fetcher = cors && script->element->hasAttribute("crossorigin") ? cors : scriptFetcher_;
        return fetcher(script->url, std::move(done));
    }
    if (withCredentials) credentialedModules_.insert(script->url);
    moduleFetcherFor(script->url)(script->url, std::move(done));
}

void ScriptContext::collectArrivedScripts() {
    if (!scriptInbox_) return;
    std::vector<std::pair<int, ScriptFetchResult>> arrived;
    {
        std::lock_guard<std::mutex> lock(scriptInbox_->mutex);
        if (scriptInbox_->done.empty()) return;
        arrived.swap(scriptInbox_->done);
    }
    for (auto& [id, result] : arrived) {
        auto it = fetchingScripts_.find(id);
        if (it == fetchingScripts_.end()) continue;
        std::shared_ptr<PendingScript> script = it->second.lock();
        fetchingScripts_.erase(it);
        if (!script) continue;
        script->ready = true;
        script->failed = !result.ok;
        script->source = std::move(result.body);
        script->error = std::move(result.error);
        script->mutedErrors = result.mutedErrors;
    }
}

bool ScriptContext::waitForScript(PendingScript& script, int timeoutMs) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        collectArrivedScripts();
        if (script.ready) return true;
        std::unique_lock<std::mutex> lock(scriptInbox_->mutex);
        if (scriptInbox_->done.empty() &&
            !scriptInbox_->arrived.wait_until(lock, deadline, [&] { return !scriptInbox_->done.empty(); })) {
            fetchingScripts_.erase(script.id);
            script.ready = script.failed = true;
            script.error = "timed out";
            return false;
        }
    }
}

void ScriptContext::executeScriptElement(PendingScript& script) {
    // The element, unless it was destroyed meanwhile (its wrapper kept it
    // alive while it waited, so that only happens to a page being torn down)
    DOMElement* element = nullptr;
    const std::string key = storeKey(script.id);
    if (pendingScriptStore_ && pendingScriptStore_->has(key)) {
        Value wrapper = pendingScriptStore_->get(key);
        if (wrapper.isObject()) element = static_cast<DOMElement*>(DOMBindings::nodeOf(wrapper.asObject()));
    }
    // The store keeps the wrapper (and with it an element the page removed)
    // until the element's load or error event has fired: running the script
    // is a task boundary, where a wrapper held only here could be collected
    struct Release {
        Zepra::Runtime::Object* store;
        const std::string& key;
        ~Release() { if (store) store->deleteProperty(key); }
    } release{element ? pendingScriptStore_ : nullptr, key};
    if (!element || !domBindings_) {
        if (pendingScriptStore_) pendingScriptStore_->deleteProperty(key);
        return;
    }

    if (script.failed) {
        std::cerr << "[JS] Failed to load: " << (script.url.empty() ? "<script>" : script.url)
                  << (script.error.empty() ? "" : " (" + script.error + ")") << std::endl;
        domBindings_->fireEvent(element, "error", false, false);
        return;
    }
    if (script.external) {
        std::cout << "[JS] Executing external script (" << script.source.size() << " bytes): " << script.url << std::endl;
        registerSource(script.url, script.source);
    } else {
        std::cout << "[JS] Executing inline script (" << script.source.size() << " bytes)" << std::endl;
    }
    DOMElement* previous = domBindings_->currentScript();
    domBindings_->setCurrentScript(script.module ? nullptr : element);
    // A parser script runs with the insertion point just after its end tag
    // (document.write goes there); the old one comes back after it, moved
    // past what this script wrote
    HTMLDocumentParser* parser = script.parserInserted && parser_ && !parser_->scriptCreated() &&
                                 !parser_->done() ? parser_.get() : nullptr;
    bool hadInsertionPoint = false;
    size_t oldInsertionPoint = 0, inputBefore = 0;
    if (parser) {
        hadInsertionPoint = parser->hasInsertionPoint();
        oldInsertionPoint = parser->insertionPointOffset();
        inputBefore = parser->inputSize();
        parser->defineInsertionPoint();
    }
    if (script.external) ignoreDestructiveWrites_++;
    ScriptResult result = script.module
        ? evaluateModuleScript(script.source, script.external ? script.url : std::string(),
                               script.external ? 1 : script.firstLine)
        : evaluate(script.source, script.url, script.external ? 1 : script.firstLine, script.mutedErrors);
    if (script.external) ignoreDestructiveWrites_--;
    if (parser && parser == parser_.get() && !parser->done()) {
        if (hadInsertionPoint) parser->restoreInsertionPoint(oldInsertionPoint + (parser->inputSize() - inputBefore));
        else parser->undefineInsertionPoint();
    }
    domBindings_->setCurrentScript(previous);
    if (!result.success) {
        std::cerr << "[JS] Uncaught error in " << (script.external ? script.url : std::string("inline script"))
                  << ": " << result.error << std::endl;
    }
    script.source.clear();
    script.source.shrink_to_fit();
    if (script.external) domBindings_->fireEvent(element, "load", false, false);
}

void ScriptContext::runDeferredScripts() {
    Entry entry(*this);
    advanceDeferredScripts(true, {});
}

bool ScriptContext::runReadyScripts(TaskTurn& turn) {
    if (scriptsHeld()) return true;
    if (runningReadyScripts_ || !vm_) return true;
    Entry entry(*this);
    runningReadyScripts_ = true;
    bool all = true;
    for (;;) {
        collectArrivedScripts();
        std::shared_ptr<PendingScript> next;
        // The async set, in the order the sources arrived (ready ones are
        // taken first-prepared-first; any order is allowed)
        auto it = std::find_if(asyncScripts_.begin(), asyncScripts_.end(),
                               [](const std::shared_ptr<PendingScript>& s) { return s->ready; });
        if (it != asyncScripts_.end()) {
            if (turn.over()) { all = false; break; }
            next = *it;
            asyncScripts_.erase(it);
        } else if (!orderedScripts_.empty() && orderedScripts_.front()->ready) {
            if (turn.over()) { all = false; break; }
            // async = false scripts: the first, once it is here
            next = orderedScripts_.front();
            orderedScripts_.erase(orderedScripts_.begin());
        }
        if (!next) break;
        turn.ran = true;
        runTask([&] { executeScriptElement(*next); }, "script");
    }
    runningReadyScripts_ = false;
    fireDelayedLoadEvent();
    return all;
}

void ScriptContext::fireElementEvent(DOMElement* element, const std::string& type) {
    if (!element || !vm_ || !domBindings_) return;
    runTask([&] { domBindings_->fireEvent(element, type, false, false); }, "event listener");
}

void ScriptContext::fireAnimationEvent(DOMElement* element, const std::string& type, const std::string& name,
                                       double elapsedSeconds) {
    if (!element || !vm_ || !domBindings_ || !domBindings_->isConnected(element)) return;
    using Zepra::Runtime::Value;
    const bool transition = type.rfind("transition", 0) == 0;
    std::vector<std::pair<std::string, Value>> fields = {
        {transition ? "propertyName" : "animationName", Value::string(new Zepra::Runtime::String(name))},
        {"elapsedTime", Value::number(elapsedSeconds)},
        {"pseudoElement", Value::string(new Zepra::Runtime::String(""))},
    };
    runTask([&] { domBindings_->fireEvent(element, type, true, false, fields); }, "animation event listener");
}

void ScriptContext::fireViewportScroll() {
    if (!vm_ || !domBindings_ || !document_) return;
    viewportScrollEndPending_ = true;
    runTask([&] { domBindings_->fireEvent(document_, "scroll", true, false); }, "scroll listener");
}

void ScriptContext::viewportScrollSettled() {
    if (!viewportScrollEndPending_ || scriptsHeld()) return;
    viewportScrollEndPending_ = false;
    if (!vm_ || !domBindings_ || !document_) return;
    runTask([&] { domBindings_->fireEvent(document_, "scrollend", true, false); }, "scrollend listener");
}

size_t ScriptContext::pendingScriptCount() const {
    return deferredScripts_.size() + orderedScripts_.size() + asyncScripts_.size();
}

} // namespace Zepra::WebCore
