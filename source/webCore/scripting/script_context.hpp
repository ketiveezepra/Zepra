/**
 * @file script_context.hpp
 * @brief High-level JavaScript execution context for browser integration
 */

#pragma once

#include "browser/dom.hpp"
#include "browser/event.hpp"
#include "scripting/console_format.hpp"
#include "scripting/dialog_history.hpp"
#include "scripting/frame_host.hpp"
#include "scripting/page_services.hpp"
#include "heap/heap.hpp"
#include <string>
#include <functional>
#include <vector>
#include <deque>
#include <unordered_map>
#include <future>
#include <atomic>
#include <memory>
#include <chrono>
#include <optional>

namespace nxmedia { struct FetchResult; }

// Forward declarations for ZepraScript internals
namespace Zepra::Bytecode { class BytecodeChunk; }
namespace Zepra::Runtime { 
    class VM; 
    class Context; // Internal context
    class Object;
    class Value;
}

namespace Zepra::Debug { class Debugger; }

namespace Zepra::WebCore {

class HTMLDocumentParser;
class FrameRealm;
class MessagingRealm;
struct WindowMessage;

using ConsoleHandler = std::function<void(const std::string& level, const std::string& message)>;
/// Receives every console entry with its structured values (see ConsoleMessage).
/// When set, it replaces the plain ConsoleHandler.
using ConsoleMessageHandler = std::function<void(const ConsoleMessage& message)>;

struct ScriptResult {
    bool success = false;
    std::string value;
    /// The completion value is a string: what a javascript: URL gives then
    /// is the HTML of the document that replaces the page (HTML 7.4.2.3.2)
    bool returnedString = false;
    std::string error;
    int line = 0;
    int column = 0;
};

struct TimerCallback {
    int id;
    std::function<void()> callback;
    int delay;
    bool repeating;
    double scheduledTime;
};

/**
 * @brief Alert dialog handler callback
 */
class CanvasRegistry;
class MediaRegistry;
class CSSComputedStyle;
class CSSAnimationController;
class DOMBindings;
class PageGeometry;
class StorageArea;
struct KeyEventInit;
struct FormSubmission;

/// What a key press did on the page (ScriptContext::keyDown)
struct KeyResult {
    bool canceled = false;   ///< a listener called preventDefault(): no default action
    bool consumed = false;   ///< the focused control used the key (typing, Backspace, Enter, arrows)
    bool openPicker = false; ///< the key opens the focused <select>'s drop-down (Space, Alt+Down, F4)
    bool onLink = false;     ///< Enter on a focused link no listener canceled: follow it
    std::string linkHref, linkTarget;
    std::optional<std::string> linkDownload;   ///< save it, under this name (empty: any)
};
/// What releasing the primary button did on the page (ScriptContext::mouseUp)
struct MouseUpResult {
    bool clicked = false;      ///< a click fired (press and release on the same element or inside one)
    bool canceled = false;     ///< a click listener called preventDefault(): links stay put
    bool onLink = false;       ///< the click was in a link (which may have no text or box to hit)
    std::string linkHref, linkTarget;
    std::optional<std::string> linkDownload;   ///< save it, under this name (empty: any)
};
/// Receives a form submission no listener canceled (the browser navigates)
using SubmitHandler = std::function<void(const FormSubmission& submission)>;

/// What a script asked of the page's URL through `location` or `history`
enum class NavigationKind {
    Assign,        ///< location.href = url, location.assign(url): load url, a new history entry
    Replace,       ///< location.replace(url): load url in place of the current entry
    Reload,        ///< location.reload(): load the current URL again
    SameDocument,  ///< a fragment change or history.pushState/replaceState: the URL changed, nothing loads
};
struct NavigationRequest {
    std::string url;   ///< absolute
    NavigationKind kind = NavigationKind::Assign;
};
/// Receives what a script asked for; the browser loads the URL once the script
/// task is over (a script keeps running after it sets location.href)
using NavigationHandler = std::function<void(const NavigationRequest& request)>;

/// An entry of the session history, as the browser keeps it
struct HistoryRecord {
    std::string url;
    /// history.state as bytes (clone_codec.hpp): it may be read again in
    /// another realm, once this one is gone. Null: the state is null.
    std::shared_ptr<const std::string> state;
    bool manualScroll = false;   ///< history.scrollRestoration is "manual"
};
/**
 * @brief The browser's session history, which has the entries of a tab's page
 * and of its frames in one list (HTML 7.4). Set all of it or nothing.
 */
struct HistoryHost {
    /// The document got a new entry (history.pushState, a fragment), or
    /// (`push` false) another one in place of its current entry
    std::function<void(const HistoryRecord& record, bool push)> commit;
    /// history.length
    std::function<int()> length;
    /// history.back(), forward() and go(): the steps are made after the script task
    std::function<void(int delta)> traverse;
    /// history.scrollRestoration of the current entry was set
    std::function<void(bool manual)> scrollRestoration;

    explicit operator bool() const { return commit != nullptr; }
};

/**
 * @brief A request made by fetch() or XMLHttpRequest
 */
struct FetchRequest {
    std::string method = "GET";
    std::string url;                 ///< as the script gave it (the handler resolves it)
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    bool xhr = false;                ///< XMLHttpRequest rather than fetch()
    /// Whose request this is: the page's URL, or one without an origin when
    /// the page's is opaque. Origin, Referer and SameSite go by it.
    std::string initiator;
    bool synchronous = false;        ///< a synchronous XHR: the main thread waits for it
    std::string mode = "cors";       ///< fetch() RequestMode: cors, no-cors, same-origin, navigate
    std::string credentials = "same-origin";   ///< omit, same-origin, include (XHR: withCredentials)
    /// An <audio>/<video> resource: the player gets the bytes, the page's
    /// script never sees them, so no CORS check applies (as for an image)
    bool media = false;
    /// An <img>'s file. In mode "no-cors" one of another origin that does not
    /// allow the page to read it comes back `opaque`
    bool image = false;
    /// Set when the page gives the request up (XMLHttpRequest.abort): a
    /// request that has not started yet is not sent
    std::shared_ptr<std::atomic<bool>> aborted;
    /// navigator.sendBeacon: the request is still sent when its page is gone
    bool keepalive = false;
    /// The page's URL also when its origin is opaque: what the page may load
    /// (mixed content, blocked schemes) goes by it. Empty: `initiator`.
    std::string pageUrl;
};

/**
 * @brief What came back. A non-empty `error` means no response arrived
 * (DNS, connection, TLS); an HTTP error status is a response like any other.
 */
struct FetchResponse {
    int status = 0;
    std::string statusText;
    std::string url;                 ///< final URL after redirects
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    std::string error;
    /// The page may show it and learn its size, not read its content
    bool opaque = false;
    /// Why the browser refused it, for the console: it may name what the
    /// page is not to learn from `error`, such as where a redirect went
    std::string refusal;
};

using FetchDone = std::function<void(FetchResponse response)>;
/**
 * @brief Performs a FetchRequest and calls `done` once, from any thread.
 * The browser installs one that runs the request on a worker thread; the
 * script context settles the promise on the main thread in processTimers().
 */
using FetchHandler = std::function<void(const FetchRequest& request, FetchDone done)>;
struct FetchInbox;
struct XhrState;

/// An external script's source as the network gave it (ScriptFetcher)
struct ScriptFetchResult {
    bool ok = false;          ///< a successful response (2xx, or a file that could be read)
    std::string body;
    std::string error;        ///< why not, when !ok
    /// Another origin's, read without its permission (CORS): the page learns
    /// only that it failed (HTML "muted errors", VM::wasThrownMuted)
    bool mutedErrors = false;
};
using ScriptFetchDone = std::function<void(ScriptFetchResult result)>;
/**
 * @brief Fetches the external script at `url` (absolute) and calls `done`
 * once, from any thread. The script context runs the script later, from its
 * own queue (runReadyScripts), never inside the fetcher's call.
 */
using ScriptFetcher = std::function<void(const std::string& url, ScriptFetchDone done)>;
struct ScriptInbox;     // script_elements.cpp
struct PendingScript;
struct DragState;   // drag_drop.cpp

using AlertHandler = std::function<void(const std::string& message)>;
using ConfirmHandler = std::function<bool(const std::string& message)>;
/// The text the user entered, or nullopt when the prompt was cancelled (null in script)
using PromptHandler =
    std::function<std::optional<std::string>(const std::string& message, const std::string& defaultValue)>;

/// window.open(url, target, features), url already resolved against the page ("" for about:blank)
struct WindowOpenRequest {
    std::string url;
    std::string target;     ///< "_blank" when the script gave none
    std::string features;
    bool noOpener = false;  ///< noopener / noreferrer: nothing is shared with the new one
};
/// Opens (or queues) the window and returns its handle (> 0), or 0 when the
/// browser refused (no user gesture: the pop-up blocker); the script gets null then
using WindowOpenHandler = std::function<int(const WindowOpenRequest& request)>;
/// What a WindowProxy asks about the window with `handle`
enum class WindowControl { IsClosed, Close, Focus, Navigate };
/// IsClosed answers in the result; the rest return true when done. `url` is
/// Navigate's (absolute).
using WindowControlHandler = std::function<bool(int handle, WindowControl control, const std::string& url)>;
/// Whether the page has transient activation (sticky=false) or has ever been
/// activated (sticky=true): navigator.userActivation
using ActivationQuery = std::function<bool(bool sticky)>;

using TaskDeadline = std::chrono::steady_clock::time_point;

/// The time a page's tasks may take together before the window paints again
struct TaskTurn {
    TaskDeadline deadline = TaskDeadline::max();
    bool ran = false;   // a task ran: there is always time for the first
    bool over() const { return ran && std::chrono::steady_clock::now() >= deadline; }
};

/// When the steps of a page's load happened (Navigation Timing), in
/// milliseconds of the steady clock; 0: it did not, or nobody measured it.
/// performance.now(), performance.timing and event.timeStamp count from
/// `navigationStart`.
struct NavigationTiming {
    double navigationStart = 0, fetchStart = 0, domainLookupStart = 0, domainLookupEnd = 0, connectStart = 0,
           connectEnd = 0, secureConnectionStart = 0, requestStart = 0, responseStart = 0, responseEnd = 0;
    double domLoading = 0, domInteractive = 0, domContentLoadedEventStart = 0, domContentLoadedEventEnd = 0,
           domComplete = 0, loadEventStart = 0, loadEventEnd = 0;
    bool reload = false;
    int status = 0;
    size_t transferSize = 0, bodySize = 0;

    /// The same load, `ms` later: a page fetched for a background tab starts
    /// when its tab is shown, not when it was fetched
    void shift(double ms) {
        for (double* at : {&navigationStart, &fetchStart, &domainLookupStart, &domainLookupEnd, &connectStart, &connectEnd,
                           &secureConnectionStart, &requestStart, &responseStart, &responseEnd}) {
            if (*at > 0) *at += ms;
        }
    }
};

/// Time the script running on this thread waited for another process: it is not
/// charged to the script's time limit, within the bound for layout it asks for
void excludeWaitFromScriptTime(std::chrono::steady_clock::duration waited);

class ScriptContext {
public:
    ScriptContext();
    ~ScriptContext();
    
    /// The load that brought this page, before initialize(). Without it the
    /// page's time starts when the context is made.
    void setNavigationTiming(const NavigationTiming& timing);

    // Initialize with DOM
    void initialize(DOMDocument* document);
    
    // Script execution. `filename` names the script in stack traces and console
    // source links; `firstLine` is where the code starts in it (an inline
    // script's line in its document); `mutedErrors`: see ScriptFetchResult.
    ScriptResult evaluate(const std::string& code, const std::string& filename = "<script>", uint32_t firstLine = 1,
                          bool mutedErrors = false);
    /// Runs a module script (<script type="module">): `url` is an external
    /// module's URL, empty for an inline one (which resolves against the page)
    ScriptResult evaluateModuleScript(const std::string& code, const std::string& url, uint32_t firstLine = 1);

    /**
     * @brief Keeps the text of a script or document, for the DevTools source
     * view behind a console message's link. The same name replaces the old
     * text; the oldest texts go once all of them pass kSourceBudget bytes.
     */
    void registerSource(const std::string& name, const std::string& text);
    /// The text registered under `name`, or null
    std::shared_ptr<const std::string> sourceText(const std::string& name) const;
    /// The registered names, in the order they were registered
    std::vector<std::string> sourceNames() const;
    static constexpr size_t kSourceBudget = 4 * 1024 * 1024;

    /**
     * @brief Property names for console autocomplete: the globals when `path`
     * is empty, else the properties (own and inherited) of the value that
     * `path[0].path[1]...` names. Only data properties and native getters are
     * read on the way, so no page script runs. Empty when the path does not
     * resolve to an object or primitive.
     */
    std::vector<std::string> completionNames(const std::vector<std::string>& path);
    
    // Console
    void setConsoleHandler(ConsoleHandler handler) { consoleHandler_ = handler; }
    void setConsoleMessageHandler(ConsoleMessageHandler handler) { consoleMessageHandler_ = handler; }
    void log(const std::string& message);

    /**
     * @brief Runs a line typed into the DevTools console, with its helpers
     * ($0 = `inspected`, $, $$, $_, clear(), copy()) in place.
     * @return a "result" message holding the value (strings quoted), or an
     * "error" message: the thrown value, or "SyntaxError: ..." with its source position
     */
    ConsoleMessage evaluateConsole(const std::string& code, DOMNode* inspected = nullptr);
    /// Sets the console's $0 (the element selected in the Inspector)
    void setInspectedNode(DOMNode* node);
    
    // ====== <script> elements (script_elements.cpp) ======

    /// Where external scripts come from. Without one they fail (error event).
    void setScriptFetcher(ScriptFetcher fetcher) { scriptFetcher_ = std::move(fetcher); }
    /// Where the script a worker is made from comes from: it has to be of the
    /// page's own origin, also after redirects. Without one: the script fetcher.
    void setWorkerScriptFetcher(ScriptFetcher fetcher) { workerScriptFetcher_ = std::move(fetcher); }
    /// Where module scripts and what they import come from, asked for with CORS:
    /// `ordinary`, and `withCredentials` for crossorigin="use-credentials" ones.
    /// Without them: the script fetcher.
    void setModuleFetchers(ScriptFetcher ordinary, ScriptFetcher withCredentials) {
        moduleFetcher_ = std::move(ordinary);
        credentialedModuleFetcher_ = std::move(withCredentials);
    }
    /**
     * @brief HTML "prepare the script element": decides whether `script`
     * runs (connected, not already started, a JavaScript or module type, not
     * nomodule) and when. The parser calls it for each <script> it reaches
     * (`parserInserted`; `firstLine` is an inline script's line in the
     * page); the DOM calls it for scripts other scripts insert.
     *  - inline classic scripts run now (a script-inserted one inside the
     *    appendChild that connected it, as browsers do)
     *  - parser-inserted external classic scripts without async/defer block
     *    the parser: the parser's driver (advanceParsing, runParserScripts)
     *    runs them, once fetched, before it prepares the next script
     *  - defer scripts and parser-inserted modules wait for runDeferredScripts()
     *  - async scripts, and scripts other scripts insert (async unless they
     *    set async = false, which keeps those in insertion order), run from
     *    runReadyScripts() once their source arrived, each as its own task
     * External scripts get `load` after they ran, `error` when the fetch failed.
     */
    void prepareScript(DOMElement* script, bool parserInserted, uint32_t firstLine = 1);
    /// Prepares the parser's scripts (those in the document now), in
    /// document order, as the parser would on reaching each one.
    /// `firstLineOf` gives an inline script's first line in the page.
    /// It waits (blocks) for each parser-blocking script's source.
    void runParserScripts(const std::function<uint32_t(DOMElement*)>& firstLineOf);
    /// The parser is done: runs the defer scripts in document order (waiting
    /// for any still loading). Call before fireDOMContentLoaded().
    void runDeferredScripts();

    /// The same load without blocking, driven from the event loop: takes the
    /// parser's scripts (those in the document now, in document order), then
    /// each advanceParsing() call moves on as far as it can: parser scripts
    /// in order (a parser-blocking one stops it until its source arrived),
    /// then the defer scripts, then DOMContentLoaded, the async scripts
    /// already here and the window load event (which waits for pending
    /// scripts). It returns between two scripts once `deadline` passed.
    /// Returns true once DOMContentLoaded fired (at once on later calls).
    void beginParsing(std::function<uint32_t(DOMElement*)> firstLineOf);
    /// The same, with the document's own incremental parser (HTML §13.2):
    /// advanceParsing() runs `parser` up to each </script>, prepares that
    /// script with the tree built so far (inline ones run at once, a
    /// parser-blocking one stops the parser until it arrived and ran) and
    /// goes on; document.write() inserts at the parser's insertion point.
    /// `parser` builds the document this context was initialized with.
    void beginParsing(std::unique_ptr<HTMLDocumentParser> parser,
                      std::function<uint32_t(DOMElement*)> firstLineOf);
    bool advanceParsing(std::chrono::steady_clock::time_point deadline);
    /// The parser beginParsing() was given, while it has input to parse
    HTMLDocumentParser* activeParser() const;

    /// document.write(text): into the parser's input at its insertion
    /// point, tokenized (and its scripts run) before it returns. With no
    /// insertion point it is ignored while an external script runs or the
    /// page's parser is still active, else it implies document.open().
    void documentWrite(const std::string& text);
    /// document.open(): unless the page's parser is active, the document
    /// loses its children and a script-created parser takes the writes
    void documentOpen();
    /// document.close(): the script-created parser parses to its end
    void documentClose();
    /// Whether a load begun with beginParsing() is past DOMContentLoaded
    bool parsingDone() const { return parsePhase_ == ParsePhase::Idle || parsePhase_ == ParsePhase::Done; }
    /// Runs the async and script-inserted scripts whose source arrived, each
    /// as a task (processTimers() calls this). Fires the window's load event
    /// once the last script it was waiting for ran.
    void runReadyScripts(TaskDeadline deadline = TaskDeadline::max()) {
        TaskTurn turn{deadline, true};
        if (!runReadyScripts(turn)) tasksWait_ = true;
    }
    /// Scripts prepared but not run yet (defer, async, script-inserted)
    size_t pendingScriptCount() const;
    /// Fires a simple event (no bubbling, not cancelable) at an element, as
    /// a task: `load`/`error` of a resource the browser loaded for it
    void fireElementEvent(DOMElement* element, const std::string& type);
    /// Fires `scroll` at the document (it bubbles to the window), as a task:
    /// the viewport scrolled since the last frame (HTML "run the scroll
    /// steps", once per frame before the animation frame callbacks)
    void fireViewportScroll();
    /// A frame went by in which the viewport did not scroll: fires
    /// `scrollend` at the document (it bubbles to the window) when `scroll`
    /// was fired since the last one (CSSOM View 1 §14.2 "scrollend")
    void viewportScrollSettled();
    /// Fires a CSS animation or transition event (animationstart, ...,
    /// transitionend) at a connected element: it bubbles, with
    /// animationName or propertyName, elapsedTime and pseudoElement ""
    void fireAnimationEvent(DOMElement* element, const std::string& type, const std::string& name,
                            double elapsedSeconds);

    // Timers
    int setTimeout(std::function<void()> callback, int delay);
    int setInterval(std::function<void()> callback, int interval);
    void clearTimeout(int id);
    void clearInterval(int id);
    /// Runs the tasks that wait (HTML 8.1.7 "event loops"): network results,
    /// scripts that arrived, due timers, posted messages, media events. At
    /// `deadline` it stops between two tasks, after one at least, so that the
    /// window can paint and take input; wantsFrame() is then true and the
    /// next call goes on. Each kind of task keeps its order, and the kinds
    /// take turns.
    void processTimers(TaskDeadline deadline = TaskDeadline::max());
    /// A background tab's turn (its page is put in front for the call):
    /// network results, posted tasks and media events, and the timers too
    /// when `runTimers` (the browser lets them run once a second)
    void backgroundTick(bool runTimers, TaskDeadline deadline = TaskDeadline::max());
    /// The tab is shown (true) or hidden: document.hidden and
    /// visibilityState follow, and `visibilitychange` fires when it changed
    void setVisible(bool visible);
    bool visible() const;
    /// What setWindowFocus() tells the page of a change
    enum class WindowFocusEvents {
        Silent,             ///< nothing: how it is when the page starts
        Window,             ///< focus or blur at the window: the focus went to or came from another frame
        WindowAndElement,   ///< and at the element with focus: the browser's window or the tab did
    };
    /// document.hasFocus() (`inDocument`: the focus is in the page or a frame
    /// in it), and whether it is in this page itself: focus and blur fire at
    /// the window when that changes
    void setWindowFocus(bool inDocument, bool ownWindow, WindowFocusEvents events);
    bool documentFocused() const;
    bool windowFocused() const;
    /// The steady-clock time (ms, as std::chrono::steady_clock counts it) at
    /// which the earliest timer comes due; +infinity when there is none
    double nextTimerDeadlineMs() const;
    /// Work queued for the next frame: requestAnimationFrame callbacks or
    /// tasks that did not fit in the last one
    bool wantsFrame() const { return !animationFrameQueue_.empty() || !messageTasks_.empty() || tasksWait_; }
    /// The last processTimers() or backgroundTick() stopped at its deadline
    bool tasksWait() const { return tasksWait_; }

    // ====== fetch / XMLHttpRequest ======

    /// Where fetch() and XMLHttpRequest requests go. Without one they fail.
    void setFetchHandler(FetchHandler handler) { fetchHandler_ = std::move(handler); }
    /// Settles the fetch()/XHR requests whose responses have arrived
    /// (processTimers() calls this; tests call it directly)
    void processNetworkResponses() { TaskTurn turn; processNetworkResponses(turn); }
    /// The natural size of a picture the page shows already, by URL (false:
    /// not here yet): scripts that ask for it need not wait for the file
    void setPaintedImageSize(std::function<bool(const std::string& url, int& width, int& height)> source) {
        paintedImageSize_ = std::move(source);
    }
    /// Requests handed to the handler whose response has not been settled yet
    int pendingFetchCount() const;
    /// EventSource and navigator.sendBeacon (eventsource_bindings.hpp)
    class EventSourceHost* eventSourceHost() const { return eventSourceHost_.get(); }
    /// WebSocket (websocket_bindings.hpp)
    class WebSocketRealm* webSocketRealm() const { return webSocketRealm_.get(); }

    /// Runs the requestAnimationFrame callbacks registered before this frame,
    /// passing the performance.now() timestamp
    void runAnimationFrames();
    /// Fires `change` at window.matchMedia() lists whose result changed
    /// (after the browser updated the media environment), as one task
    void evaluateMediaQueries();
    
    // Global variables
    void setGlobal(const std::string& name, const std::string& value);
    /// The page's URL: sets __zepraPageUrl and the origin the page has
    void setPageUrl(const std::string& url);
    
    // Access internals
    Zepra::Runtime::VM* vm() { return vm_; }

    // ====== Debugging (DevTools) ======

    /// Lets breakpoints and `debugger` stop the page's scripts: its pause
    /// handler, breakpoints and the paused stack are the debugger's
    Zepra::Debug::Debugger& attachDebugger();
    /// Not while a script is paused
    void detachDebugger();
    Zepra::Debug::Debugger* debugger() const { return debugger_.get(); }
    /**
     * @brief The page runs no script now: one is paused by the debugger, or
     * holdScripts(). Tasks that come meanwhile do not run: timers, responses,
     * messages and animation frames wait for a later call; events (the
     * user's input) are lost, as the page's listeners cannot answer them.
     * Only the console still evaluates (evaluateConsole).
     */
    bool scriptsHeld() const;
    /// Keeps the page from running scripts, from inside a paused one too: it
    /// is ending with Debugger::terminate(), so nothing of it runs on after
    /// that, and what the console says about its end is dropped
    void holdScripts(bool hold);

    // ====== Frames (frame_bindings.hpp) ======

    /// The page is `frame` of the browser's frame tree. Right after
    /// construction, before page scripts run; every page of the browser gets
    /// one, top frames too. Without it window.parent and top are the window,
    /// and an <iframe>'s window is an emulation.
    void setFrame(FrameHost* host, FrameId frame, const FrameSandbox& sandbox);
    FrameId frameId() const;   ///< 0 without setFrame()
    /// The window's load event waits while `loading` returns true
    void setChildFramesLoading(std::function<bool()> loading);
    /// Fires `load` at an <iframe> or <frame> of this page's document, whose
    /// frame finished loading, then the window's load event if it waited for that
    void fireFrameElementLoad(DOMElement* frameElement);
    /// The frame is gone or shows another document now: timers, workers,
    /// connections, observers and posted messages stop and no script of the
    /// page runs any more. Objects of it that other frames hold stay valid.
    /// Every handler set here is dropped, the browser's objects may go.
    void frameDiscarded();
    bool discarded() const { return discarded_; }
    /// How many of its own scripts Zepra compiled on this thread; the pages
    /// after the first use what it compiled
    static size_t ownScriptsCompiled();
    /// Another frame may hold objects of this page, or this page some of
    /// another's: the context must live as long as the whole tab's page
    bool sharedWithOtherFrames() const { return shared_; }
    /// The sandbox forbids the page's scripts (no allow-scripts)
    bool scriptingDisabled() const;
    /// The URL the page has its origin from: its own, or for about:blank and
    /// about:srcdoc in a frame that of the page that made the document.
    /// Cookies and what the page may load go by it.
    const std::string& originUrl() const;
    /// What addresses in the page resolve against: its URL, or for
    /// about:blank and about:srcdoc in a frame the base URL of that page
    const std::string& baseUrl() const;
    /// The page's origin is like no other (sandboxed, data:): it has no
    /// storage and no cookies
    bool opaqueOrigin() const { return opaqueOrigin_; }
    /// The frame that `target` (of a link, form or <base>) names for this
    /// page: _self, _parent, _top or a name; 0: none, a new tab
    FrameId frameNamed(const std::string& target) const;
    /// The page's origin as messages give it; "null" for an opaque one
    std::string originText() const;
    /// The URL a request names as whose it is (FetchRequest::initiator): one
    /// without an origin for a page whose origin is opaque
    std::string initiatorUrl() const;
    /// document.referrer: the Referer the document's request was sent with,
    /// empty for none. For about:srcdoc and about:blank in a frame, the URL of
    /// the page that made it, as its referrer policy leaves it. Any time
    /// before page scripts run.
    void setReferrer(const std::string& referrer);

    /// The page's <canvas> bitmaps (for painting them)
    CanvasRegistry* canvases() { return canvasRegistry_.get(); }
    /// <video>/<audio> playback (media_bindings.hpp)
    MediaRegistry* media() { return mediaRegistry_.get(); }
    /// What the page keeps and shares, as the browser gives it: before
    /// initialize(), or before the page's first script. Later ones take the
    /// place of the earlier. Without them the page keeps what it stores to itself.
    void setPageServices(PageServices services);
    const PageServices& services() const { return services_; }
    
    // ====== NEW: Lifecycle Events ======
    
    /**
     * @brief Fire DOMContentLoaded event to all registered listeners
     * Call after DOM parsing completes but before resources load
     */
    void fireDOMContentLoaded();
    
    /**
     * @brief Fire load event to all registered listeners
     * Call after all resources (images, scripts) have loaded
     */
    void fireLoadEvent();
    
    /**
     * @brief Add event listener for window/document events
     */
    void addEventListener(const std::string& eventType, std::function<void()> callback);

    /**
     * @brief Fire a mouse event (click, mousedown, ...) at a page element:
     * its listeners run, then the microtasks they queued
     * @return false when a listener canceled it (preventDefault)
     */
    bool dispatchMouseEvent(DOMElement* target, const std::string& type, double clientX, double clientY);

    // ====== User input (user_input.cpp) ======

    /**
     * @brief A press of the primary button on a page element: focus moves to
     * it or its nearest focusable ancestor (elsewhere the page takes focus),
     * then the click and its default action (a checkbox toggles, a submit
     * button submits its form, ...)
     * @return false when a click listener canceled it (links stay put)
     */
    bool pressElement(DOMElement* target, double clientX, double clientY);
    /**
     * @brief The primary button going down on a page element: mousedown,
     * then, unless a listener canceled it, focus moves to the element or its
     * nearest focusable ancestor (elsewhere the page takes focus)
     * @return false when a mousedown listener canceled it
     */
    bool mouseDown(DOMElement* target, double clientX, double clientY);
    /**
     * @brief The primary button coming up over `target` (null off the page):
     * mouseup there, then the click and its default action at the nearest
     * element holding both the pressed and the released element
     */
    MouseUpResult mouseUp(DOMElement* target, double clientX, double clientY);
    /**
     * @brief The secondary button going down on a page element: mousedown
     * (button 2), then, unless canceled, focus moves to a text control
     * under it, then the cancelable contextmenu event
     * @return false when a listener canceled contextmenu (the page shows
     * its own menu)
     */
    bool secondaryPress(DOMElement* target, double clientX, double clientY);
    /// The secondary or middle button coming up: mouseup with that button
    /// (`button` 1 middle, 2 secondary), then auxclick
    void auxRelease(DOMElement* target, double clientX, double clientY, int button);
    /**
     * @brief The pointer moving over `target` (null off the page): when the
     * element under it changed, mouseout/mouseleave on the old one and
     * mouseover/mouseenter on the new one; then mousemove
     */
    void mouseMove(DOMElement* target, double clientX, double clientY, bool buttonDown);
    /**
     * @brief The wheel turned over `target`: a cancelable `wheel` event
     * (WheelEvent, deltas in CSS pixels, deltaMode 0) that bubbles to the
     * window. False when a listener canceled it: the page scrolls itself
     * (a smooth scrolling library), so the browser must not.
     */
    bool wheel(DOMElement* target, double clientX, double clientY, double deltaX, double deltaY);
    /**
     * @brief True while a drag and drop started on the page is under way
     * (from a dragstart nobody canceled until the release): mouseMove and
     * mouseUp fire drag events instead of mouse events (drag_drop.cpp)
     */
    bool dragging() const;
    /**
     * @brief A key going down: keydown at the focused element (else the body),
     * keypress for keys that make a character, then, unless canceled, the
     * key's action in the focused control: `text` is typed (beforeinput,
     * input), Backspace deletes, Enter submits a single-line field's form or
     * starts a line in a textarea, Enter or Space click a focused button or
     * summary, Enter a link, and arrows move through a radio group. Tab is
     * the browser's (see nextFocusStop)
     */
    KeyResult keyDown(const KeyEventInit& key, const std::string& text);
    /// A key going up: keyup at the focused element (else the body)
    void keyUp(const KeyEventInit& key);
    /**
     * @brief Text that comes without a key (pasted, IME): typed into the
     * focused text control with beforeinput and input
     * @return false when there is no such control or a listener canceled it
     */
    bool insertText(const std::string& text, const std::string& inputType = "insertText");
    /**
     * @brief The user picked option `index` of a <select> from its
     * drop-down: the selection changes, then input and change fire
     * @return false when nothing changed (same option, disabled, gone)
     */
    bool chooseOption(DOMElement* select, long index);
    /// The element with keyboard focus; null when the page itself has it
    DOMElement* focusedElement() const;
    /// Moves focus as focus() does (blur/focusout, focus/focusin; change when
    /// the user changed the value); null gives it to the page
    void focusElement(DOMElement* element);
    /// The same from the keyboard: the element matches :focus-visible
    void focusFromKeyboard(DOMElement* element);
    /// Where submissions go once no listener canceled them (form.submit(),
    /// requestSubmit(), Enter, submit buttons)
    void setSubmitHandler(SubmitHandler handler);
    /// A script clicked a link and no listener canceled that: the browser follows it
    /// (`download`: the file is to be saved, under the name it gives)
    using LinkHandler = std::function<void(const std::string& href, const std::string& target,
                                           const std::optional<std::string>& download)>;
    void setLinkHandler(LinkHandler handler);
    /// Navigations scripts ask for through `location` and `history` (location_bindings.cpp)
    void setNavigationHandler(NavigationHandler handler) { navigationHandler_ = std::move(handler); }
    /// Who keeps the session history. Without one this context keeps the
    /// entries of its own document (canTraverseHistory).
    void setHistoryHost(HistoryHost host) { historyHost_ = std::move(host); }
    /// The document was loaded for this entry, which may have a state: call
    /// before its scripts run
    void startFromHistoryRecord(const HistoryRecord& record);
    /// The browser went to another entry of this document: the URL and
    /// history.state change, and popstate fires (hashchange too, when the
    /// fragment changed)
    void showHistoryRecord(const HistoryRecord& record);
    /// The window's `load` listeners ran (HTML "completely loaded")
    bool completelyLoaded() const { return completelyLoaded_; }
    /// Goes to a #fragment of this document: a link does. Nothing loads.
    void navigateToFragment(const std::string& url, bool replace);
    /// The URL `location` reports: the last setPageUrl, or a later fragment or
    /// pushState change ("about:blank" before any)
    const std::string& pageUrl() const { return pageUrl_; }
    /// Whether `delta` steps through the session history stay inside this
    /// document (an entry made by history.pushState or a fragment change).
    /// Always false with a HistoryHost, who knows.
    bool canTraverseHistory(int delta) const;
    /// history.go(delta) within this document, for the browser's Back and
    /// Forward too: queues the task that changes the URL and history.state
    /// and fires popstate (and hashchange when the fragment changed). False,
    /// and nothing happens, when the step leaves the document.
    bool traverseHistory(int delta);

    /**
     * @brief Free the DOM nodes scripts removed and can no longer reach.
     * Call after the layout tree was rebuilt, when nothing points at them.
     */
    void releaseDetachedNodes();

    /// The live DOM wrappers of this page
    DOMBindings* domBindings() { return domBindings_.get(); }

    /**
     * @brief Where getComputedStyle() reads an element's style. The browser
     * passes its CSS engine, restyling first when the DOM changed since the
     * styles were computed. Without one every computed value is "".
     */
    void setComputedStyleSource(std::function<const CSSComputedStyle*(DOMElement*)> source);
    /// Where getComputedStyle(element, '::before') reads a pseudo-element's
    /// style ("before", "after", ...). Without one pseudo-elements read empty.
    void setPseudoElementStyleSource(std::function<const CSSComputedStyle*(DOMElement*, const std::string&)> source);
    /// The page's layout, for element geometry, the viewport size and
    /// scrolling (see page_geometry.hpp); null: no boxes, no scrolling
    void setPageGeometry(PageGeometry* geometry);
    /// The CSS animations and transitions getAnimations() lists, and the
    /// clock (ms) the browser updates them with (DOMBindings::setCssAnimations)
    void setCssAnimations(CSSAnimationController* animations, std::function<double()> clock);
    
    // ====== NEW: Dialog Handlers ======
    
    /**
     * @brief Set handler for alert() calls (default: console output)
     */
    void setAlertHandler(AlertHandler handler) { alertHandler_ = handler; }
    
    /**
     * @brief Set handler for confirm() calls (default: returns true)
     */
    void setConfirmHandler(ConfirmHandler handler) { confirmHandler_ = handler; }
    
    /**
     * @brief Set handler for prompt() calls (default: returns defaultValue)
     */
    void setPromptHandler(PromptHandler handler) { promptHandler_ = handler; }
    
    // Dialog functions (called by JS alert/confirm/prompt). The time a
    // dialog waits for the user does not count against the script's run limit.
    void alert(const std::string& message);
    bool confirm(const std::string& message);
    std::optional<std::string> prompt(const std::string& message, const std::string& defaultValue = "");
    /// This page's dialogs so far (the browser's dialog code keeps it)
    DialogHistory& dialogHistory() { return dialogHistory_; }

    /// window.open: without a handler it always returns null
    void setWindowOpenHandler(WindowOpenHandler handler) { windowOpenHandler_ = std::move(handler); }
    /// A returned WindowProxy's closed, close(), focus() and location
    void setWindowControlHandler(WindowControlHandler handler) { windowControlHandler_ = std::move(handler); }
    /// navigator.userActivation (without one the page is never active)
    void setActivationQuery(ActivationQuery query) { activationQuery_ = std::move(query); }

    /**
     * @brief Fires `beforeunload` at the window (a task under the run limits).
     * @return true when the page asks the user to confirm leaving: a listener
     * called preventDefault(), set a non-empty returnValue, or an
     * onbeforeunload handler returned a value
     */
    bool beforeUnloadWantsConfirm();
    
private:
    friend class FrameRealm;

    // Frames and messages between windows (frame_bindings.cpp)
    std::unique_ptr<FrameRealm> frames_;
    std::function<bool()> childFramesLoading_;
    std::string fallbackBase_;    // baseUrl() when it is not the page's URL
    std::string originUrl_;       // originUrl() when it is not the page's URL
    bool opaqueOrigin_ = false;
    std::string referrer_;
    bool discarded_ = false;
    bool shared_ = false;
    bool settingUp_ = false;      // the browser's own scripts run, sandboxed or not
    int entries_ = 0;             // Entry objects on the stack
    void noteShared() { shared_ = true; }
    /// window.window, self and globalThis: the window as scripts get it
    void setWindowReference(const char* name);
    void updateOrigin();
    bool loadEventBlocked() const;
    void fireDelayedLoadEvent();
    /// A document that is gone lets go of its connections, workers and media
    void releaseServices();

    /// The host works for this page: what is made meanwhile belongs to its
    /// realm. With `here`, the browser has the page in place already.
    class Entry {
    public:
        explicit Entry(ScriptContext& page, bool here = false);
        ~Entry();
        Entry(const Entry&) = delete;
        Entry& operator=(const Entry&) = delete;
    private:
        struct Realm;
        ScriptContext& page_;
        ScriptContext* const previous_;
        std::unique_ptr<Realm> realm_;
    };
    /// The page whose layout and styles the browser has in place, for the
    /// script or task that runs; null outside
    static thread_local ScriptContext* placed_;
    bool isInPlace() const { return !frames_ || discarded_ || placed_ == this; }
    /// Runs `work` with this page in place (FrameHost::runIn)
    void inPlace(const std::function<void()>& work);

    /// `location` was used by a script of another frame, whose navigation
    /// goes to the browser; true when that settled it
    bool navigateForCaller(const std::string& url, NavigationKind kind);

    std::shared_ptr<MessagingRealm> messaging_;
    void installMessaging(Zepra::Runtime::Object* windowObj);
    void leavePipes();
    /// Queues `task` with the page's posted messages
    void postNativeTask(std::function<void()> task);
    /// postMessage() of a window, called by a script of this page
    void postMessageTo(const std::function<ScriptContext*()>& target, const std::vector<Zepra::Runtime::Value>& args);
    void acceptWindowMessage(WindowMessage message);

    /// The viewport size the last `resize` event step saw (-1: none yet)
    double resizeWidth_ = -1, resizeHeight_ = -1;
    void setupGlobals();
    void setupWindowGlobals();
    void setupDocumentGlobals();
    /// Compiles and runs `code`; `value` (optional) receives its completion
    /// value, `thrown` (optional) the exception that ended it
    ScriptResult run(const std::string& code, const std::string& filename, Zepra::Runtime::Value* value,
                     Zepra::Runtime::Value* thrown = nullptr, uint32_t firstLine = 1, bool mutedErrors = false);
    std::shared_ptr<const Zepra::Bytecode::BytecodeChunk> compileScript(const std::string& code, const std::string& name,
                                                                        uint32_t firstLine, bool mutedErrors, bool own,
                                                                        ScriptResult& result);
    /// Reports a script's error to the console, at the position the engine gives
    void reportError(const std::string& text, const std::string& file, uint32_t line, uint32_t column = 0);
    /// Reports an uncaught value: an Error links to the first frame of its stack
    /// `muted` (VM::wasThrownMuted): the console gets all of it, the page "Script error."
    void reportThrown(const std::string& text, const Zepra::Runtime::Value& thrown, bool muted);
    /// Lets the page handle an uncaught exception first (window.onerror,
    /// 'error' listeners); true when it did and nothing more is reported
    bool pageHandlesError(const Zepra::Runtime::Value& thrown, bool muted);
    /// The script position the running native function was called from
    void setCallerSource(ConsoleMessage& message) const;
    /// Hands a console entry to the message handler, else the text handler, else the terminal
    void emitConsole(ConsoleMessage message);
    void emitConsole(const std::string& level, const std::string& text);
    void setupConsole(Zepra::Runtime::Object* consoleObj);
    void installConsoleHelpers();
    Zepra::Runtime::Value callDocumentMethod(const char* method, const std::vector<Zepra::Runtime::Value>& args);
    /// Runs host-initiated script work (a callback, an event) as a task: under
    /// the run limits, followed by the microtasks it queued
    void runTask(const std::function<void()>& task, const char* what);
    
    DOMDocument* document_ = nullptr;
    ConsoleHandler consoleHandler_;
    ConsoleMessageHandler consoleMessageHandler_;
    std::string lastError_;
    bool quietErrors_ = false;          // evaluateConsole reports its own errors
    bool consoleHelpersInstalled_ = false;
    int consoleGroupDepth_ = 0;
    std::unordered_map<std::string, int> consoleCounts_;
    std::unordered_map<std::string, double> consoleTimers_;
    /// registerSource texts, oldest first
    std::vector<std::pair<std::string, std::shared_ptr<const std::string>>> sources_;
    size_t sourceBytes_ = 0;
    
    // ZepraScript Engine (Per-instance VM — each tab gets its own)
    Zepra::Runtime::VM* vm_ = nullptr;
    std::unique_ptr<Zepra::Runtime::VM> ownedVm_;
    std::unique_ptr<Zepra::Runtime::Context> ownedContext_;
    bool vmReady_ = false;
    std::unique_ptr<Zepra::Debug::Debugger> debugger_;   // goes before its VM
    bool held_ = false;
    
    // Timers
    std::vector<TimerCallback> timers_;
    int nextTimerId_ = 1;
    int scheduleTimer(int id, std::function<void()> callback, int delay, bool repeating);

    // JS functions passed to setTimeout/setInterval/requestAnimationFrame are
    // kept in a hidden global object so the garbage collector keeps them alive
    // GC roots: the stores and objects below, and the realm's singletons
    // that native functions captured (keep())
    Zepra::Runtime::KeptCells kept_;
    Zepra::Runtime::RootTracer gcRoots_{[this](Zepra::Runtime::Tracer& t) { traceRoots(t); }};
    void traceRoots(Zepra::Runtime::Tracer& tracer) const;
    template<typename T>
    T* keep(T* cell) { return kept_.keep(cell); }
    Zepra::Runtime::Object* callbackStore_ = nullptr;
    Zepra::Runtime::Object* globalObject_ = nullptr;  // the engine's built-ins (Object, Array, JSON, ...)
    std::vector<int> animationFrameQueue_;
    // MessageChannel / postMessage tasks (ids of "m<id>" callbacks) and the
    // observer hooks (installWebTaskApis in script_context.cpp)
    std::deque<int> messageTasks_;
    int nextMessageTaskId_ = 1;
    void installWebTaskApis(Zepra::Runtime::Object* windowObj);

    // ES modules (script_modules.cpp): one record per module URL
    struct ModuleRecord;
    std::unordered_map<std::string, std::shared_ptr<ModuleRecord>> modules_;
    /// Module namespaces and errors, in a hidden global so the collector keeps them
    Zepra::Runtime::Object* moduleStore_ = nullptr;
    /// Module fetches started ahead of the imports that need them
    std::unordered_map<std::string, std::shared_future<ScriptFetchResult>> modulePrefetch_;
    void installModuleLoader();
    void settleWithModule(Zepra::Runtime::Object* promise, const std::string& url, const Zepra::Runtime::Value& ns);
    /// Import maps (<script type="importmap">): specifier -> URL, the
    /// top-level ones and those of each scope (a URL prefix of the referrer)
    using ModuleSpecifierMap = std::vector<std::pair<std::string, std::string>>;   // longest key first
    ModuleSpecifierMap importMapImports_;
    std::vector<std::pair<std::string, ModuleSpecifierMap>> importMapScopes_;      // longest scope first
    void registerImportMap(const std::string& json);
    /// import() calls waiting for their module's source (settled by processTimers)
    struct PendingDynamicImport { int id; std::string url; Zepra::Runtime::Object* promise; };
    std::vector<PendingDynamicImport> pendingDynamicImports_;
    int nextDynamicImport_ = 1;
    bool settleDynamicImports(TaskTurn& turn);
    std::string resolveModuleSpecifier(const std::string& specifier, const std::string& referrer);
    /// The modules asked for with credentials; what they import is too
    std::unordered_set<std::string> credentialedModules_;
    const ScriptFetcher& moduleFetcherFor(const std::string& url) const;
    /// Starts to fetch a module that `referrer` (a module's or the page's URL) imports
    void prefetchModule(const std::string& url, const std::string& referrer);
    ScriptFetchResult fetchModuleSource(const std::string& url, const std::string& referrer);
    /// The namespace of the module `specifier` names, evaluated (throws its error)
    Zepra::Runtime::Value importModule(const std::string& specifier, const std::string& referrer);
    /// Compiles and evaluates a module's source under `key` (its URL, or an
    /// inline module's own name); its specifiers resolve against baseUrl
    Zepra::Runtime::Value loadModule(const std::string& key, const std::string& baseUrl, const std::string& source,
                                     uint32_t firstLine);
    int nextInlineModule_ = 1;
    void runMessageTasks();
    void deliverObservations();
    /// Kinds of tasks, in the order a turn takes them
    enum TaskSource { NetworkTasks, StreamTasks, ImportTasks, ScriptTasks, TimerTasks, MessageTasks, TaskSourceCount };
    void runTasks(bool timers, TaskDeadline deadline);
    /// These return false when they stopped at the deadline with tasks left
    bool runTaskSource(int source, TaskTurn& turn);
    bool processNetworkResponses(TaskTurn& turn);
    bool runReadyScripts(TaskTurn& turn);
    bool runDueTimers(TaskTurn& turn);
    int nextTaskSource_ = 0;   // where the next turn starts: after the kind that ran out of time
    bool tasksWait_ = false;
    double timeOriginMs_ = 0;   // performance.now() origin
    NavigationTiming timing_;
    std::string loadedUrl_;     // the address the page was loaded from
    void callStoredCallback(const std::string& key, bool passTimestamp, double timestampMs);
    void removeStoredCallback(const std::string& key);
    
    // Event listeners for lifecycle events
    std::vector<std::function<void()>> domContentLoadedListeners_;
    std::vector<std::function<void()>> loadListeners_;
    
    // fetch / XMLHttpRequest (fetch_bindings.cpp)
    FetchHandler fetchHandler_;
    std::shared_ptr<FetchInbox> fetchInbox_;
    int nextFetchId_ = 1;
    void setupFetchGlobals(Zepra::Runtime::Object* windowObj);
    void startFetch(int id, bool xhr, const FetchRequest& request);
    /// `page`: a fetch of the page's own (fetchForPage), whose ids are counted apart from the scripts'
    bool waitForFetch(int id, bool page, FetchResponse& response, int timeoutMs);
    void reportRefusal(const FetchResponse& response);
    void settleFetch(int id, const FetchResponse& response);
    void settleXhr(int id, const FetchResponse& response);
    void settleXhrNow(Zepra::Runtime::Object* xhr, const std::shared_ptr<XhrState>& state,
                      const FetchResponse& response);
    std::unordered_map<int, std::shared_ptr<XhrState>> xhrInFlight_;   // by request id, while sent
    Zepra::Runtime::Object* makeFetchResponse(const std::shared_ptr<const FetchResponse>& response);
    Zepra::Runtime::Value makeScriptError(const std::string& type, const std::string& message);

    std::function<const CSSComputedStyle*(DOMElement*)> computedStyleSource_;
    std::function<const CSSComputedStyle*(DOMElement*, const std::string&)> pseudoStyleSource_;
    SubmitHandler submitHandler_;
    LinkHandler linkHandler_;

    // window.location and window.history (location_bindings.cpp)
    NavigationHandler navigationHandler_;
    std::string pageUrl_ = "about:blank";
    Zepra::Runtime::Object* historyObject_ = nullptr;
    int historyLength_ = 1;
    /// This document's session history entries: the one it was loaded as,
    /// then one per pushState or fragment navigation. Each one's state is a
    /// property of historyObject_'s hidden store, named by its id.
    struct HistoryEntry {
        std::string url;
        int id = 0;
    };
    std::vector<HistoryEntry> historyEntries_;
    size_t historyIndex_ = 0;
    int nextHistoryEntryId_ = 0;
    int pendingHistorySteps_ = 0;  ///< traversals queued and not yet applied
    Zepra::Runtime::Object* historyStates_ = nullptr;
    /// Makes the entry the document was loaded as, on first use
    void ensureHistoryEntry();
    /// A new entry after the current one (those ahead of it go), or the
    /// current one replaced
    void commitHistoryEntry(const std::string& url, const Zepra::Runtime::Value& state,
                            const std::shared_ptr<const std::string>& serialized, bool push);
    HistoryHost historyHost_;
    bool manualScroll_ = false;       ///< history.scrollRestoration
    bool completelyLoaded_ = false;
    /// Another entry of this document is the current one
    void showHistoryEntry(const std::string& newUrl, const Zepra::Runtime::Value& state);
    Zepra::Runtime::Value stateOf(const HistoryRecord& record);
    void moveToFragment(const std::string& oldUrl, const std::string& newUrl, bool replace);
    /// A script that navigates while the page still loads, with no click or
    /// key press of the user's, adds no entry (HTML 7.2.4, "Location-object navigate")
    bool navigationReplaces() const;
    void setupLocationAndHistory(Zepra::Runtime::Object* windowObj);
    /// Hands `url` (absolute) to the navigation handler; a URL that differs
    /// from the page's only in its fragment changes the URL in place and
    /// queues hashchange instead
    void navigateFromScript(const std::string& url, NavigationKind kind);

    // <script> elements (script_elements.cpp)
    ScriptFetcher scriptFetcher_, workerScriptFetcher_, moduleFetcher_, credentialedModuleFetcher_;
    std::shared_ptr<ScriptInbox> scriptInbox_;
    /// The HTML spec's lists: defer scripts (parser order), scripts that run
    /// in insertion order (async = false), and the async set
    std::vector<std::shared_ptr<PendingScript>> deferredScripts_;
    std::vector<std::shared_ptr<PendingScript>> orderedScripts_;
    std::vector<std::shared_ptr<PendingScript>> asyncScripts_;
    int nextScriptId_ = 1;
    /// Scripts whose fetch is under way, by id
    std::unordered_map<int, std::weak_ptr<PendingScript>> fetchingScripts_;
    /// Wrappers of the elements of pending scripts, so a script removed from
    /// the document before it loads stays alive until it ran
    Zepra::Runtime::Object* pendingScriptStore_ = nullptr;
    bool loadEventDelayed_ = false;   // fireLoadEvent() came while scripts were pending
    bool viewportScrollEndPending_ = false;   // `scroll` fired, its `scrollend` not yet
    bool runningReadyScripts_ = false;
    /// The parser's walk: its scripts wait in pendingScriptStore_ as p<i>
    enum class ParsePhase { Idle, ParserScripts, DeferredScripts, Done };
    ParsePhase parsePhase_ = ParsePhase::Idle;
    size_t parserScriptCount_ = 0;
    size_t parserScriptNext_ = 0;
    std::function<uint32_t(DOMElement*)> parserFirstLine_;
    /// The parser-blocking script the walk waits for
    std::shared_ptr<PendingScript> parserBlockingScript_;
    /// The document's incremental parser (beginParsing with a parser, or
    /// document.open()); null for a document parsed before scripts run
    std::unique_ptr<HTMLDocumentParser> parser_;
    /// External scripts running (document.write without an insertion
    /// point is ignored meanwhile: HTML's ignore-destructive-writes counter)
    int ignoreDestructiveWrites_ = 0;
    /// Keeps the elements the parser still refers to alive (in
    /// pendingScriptStore_) while scripts may remove them
    void pinParserElements();
    /// Prepares the script the parser stopped for
    void prepareParserScript(DOMElement* script);
    /// Parses up to the insertion point (document.write), running the
    /// scripts met on the way; stops at a parser-blocking script
    void parseWrittenInput();
    /// document.readyState changes, with readystatechange at the document
    void setDocumentReadiness(const std::string& state);
    void collectParserScripts(std::function<uint32_t(DOMElement*)> firstLineOf);
    /// Without `wait`, false when it stopped: a script's source is not here
    /// yet, or `deadline` passed. With `wait`, it blocks for sources.
    bool advanceParserScripts(bool wait, std::chrono::steady_clock::time_point deadline);
    bool advanceDeferredScripts(bool wait, std::chrono::steady_clock::time_point deadline);
    /// A script's source is here (or the wait gave up after kScriptWaitMs);
    /// without `wait` it only looks
    bool scriptSourceReady(PendingScript& script, bool wait);
    void setupScriptElements();
    void startScriptFetch(const std::shared_ptr<PendingScript>& script);
    /// Takes the fetch results that arrived and marks their scripts ready
    void collectArrivedScripts();
    bool waitForScript(PendingScript& script, int timeoutMs);
    /// HTML "execute the script element": runs it with document.currentScript
    /// set, then fires load (or error for a failed fetch). The one place
    /// scripts from <script> elements run.
    void executeScriptElement(PendingScript& script);
    void fireLoadEventNow();

    // Dialog handlers
    AlertHandler alertHandler_;
    ConfirmHandler confirmHandler_;
    PromptHandler promptHandler_;
    DialogHistory dialogHistory_;
    /// Runs a dialog handler with its waiting time left out of the run limit
    template <typename Fn> auto waitingForUser(Fn&& fn) -> decltype(fn());

    // window.open, navigator.userActivation, Notification, permissions,
    // geolocation (window_open.cpp)
    WindowOpenHandler windowOpenHandler_;
    WindowControlHandler windowControlHandler_;
    ActivationQuery activationQuery_;
    void setupWindowOpenAndPermissions(Zepra::Runtime::Object* windowObj, Zepra::Runtime::Object* navObj);

    // The browser's PageGeometry behind a wrapper that keeps the time of its
    // layout queries off the running script's time limit (setPageGeometry);
    // declared before domBindings_, which points at it
    std::shared_ptr<PageGeometry> timedGeometry_;
    // Go before the VM whose objects point into them
    std::unique_ptr<DOMBindings> domBindings_;
    PageServices services_;
    std::unique_ptr<WebStorageHost> ownStorage_;   // of a page that shares its storage with no other
    std::deque<StorageChange> storageChanges_;     // `storage` events that are due
    /// Where localStorage and sessionStorage are now; throws a SecurityError when the document is gone
    WebStorageHost& webStorage();
    /// Fires the `storage` events of what other documents changed, each as a
    /// task. False when some are left as the turn's time is up.
    bool fireStorageEvents(TaskTurn& turn);
    std::unique_ptr<CanvasRegistry> canvasRegistry_;
    std::unique_ptr<MediaRegistry> mediaRegistry_;
    /// A media resource through fetchHandler_ (defined in media_bindings.cpp)
    void fetchMedia(const std::string& url, std::function<void(nxmedia::FetchResult)> done);
    /// A request whose answer goes to C++, on the main thread from
    /// processNetworkResponses() (image_loading.cpp). With `answer`, that is
    /// the response, delivered the same way without going to the network
    void fetchForPage(const FetchRequest& request, std::function<void(const FetchResponse&)> done,
                      const FetchResponse* answer = nullptr);
    std::unordered_map<int, std::function<void(const FetchResponse&)>> pageFetches_;
    int nextPageFetch_ = 1;
    /// Loads an <img> a script set src on, for DOMBindings::imageLoaded
    void startImageLoad(Zepra::Runtime::Object* wrapper, uint64_t request, const std::string& url);
    /// DOMBindings::ImageWaiter: `wrapper`'s load, answered now when it comes soon
    /// (`painted`: the page shows it, and its pixels are asked for)
    bool awaitImage(Zepra::Runtime::Object* wrapper, bool painted);
    std::function<bool(const std::string&, int&, int&)> paintedImageSize_;
    /// The latest load of each <img>, by fetch
    std::unordered_map<Zepra::Runtime::Object*, int> imageLoads_;
    bool answeringImage_ = false;   // awaitImage() runs a load's end inside the script that asked
    int imageWaitMs_ = 100;         // what awaitImage() may still wait on this page: enough for the cache, not for a network
    int paintedImageWaitMs_ = 2000; // the same for the pixels of pictures the page shows

    // Drag and drop (drag_drop.cpp): the press that may start a drag, then the drag
    std::shared_ptr<DragState> drag_;
    Zepra::Runtime::Object* dataTransferProto_ = nullptr;
    void setupDragAndDrop(Zepra::Runtime::Object* windowObj);
    void noteDragPress(DOMElement* target, double clientX, double clientY);
    /// A move with the button down: may start the drag; true when the drag
    /// took the move (no mouse events)
    bool dragMove(DOMElement* target, double clientX, double clientY, bool buttonDown);
    /// The release: drop or not, then dragend; true when a drag ended (no mouseup or click)
    bool dragRelease(DOMElement* target, double clientX, double clientY);
    void endDrag();
    /// The connected element behind a wrapper kept during the drag, else null
    DOMElement* dragElement(const Zepra::Runtime::Value& wrapper) const;

    // new Worker() (worker_bindings.cpp); last, so it goes before everything it uses
    std::shared_ptr<class WorkerHost> workerHost_;
    // EventSource and sendBeacon (eventsource_bindings.cpp); also goes before what it uses
    std::shared_ptr<class EventSourceHost> eventSourceHost_;
    // BroadcastChannel, Web Locks, clipboard, ... (platform_apis_realm.cpp); goes before the VM too
    std::shared_ptr<class PlatformRealm> platformRealm_;
    // indexedDB (indexeddb_bindings.cpp); goes before the VM too
    std::shared_ptr<class IndexedDbHost> indexedDbHost_;
    // WebSocket (websocket_bindings.cpp); goes before the VM too, and gives its connections up
    std::shared_ptr<class WebSocketRealm> webSocketRealm_;
};

// ... DevTools classes ...
class DevToolsConsole {
public:
    DevToolsConsole();
    struct LogEntry {
        std::string level;
        std::string message;
        std::string source;
        int line = 0;
        double timestamp = 0;
    };
    void log(const std::string& message, const std::string& source = "", int line = 0);
    // ... other methods omitted for brevity, same as before ...
    void warn(const std::string&, const std::string&, int) {} 
    void error(const std::string&, const std::string&, int) {}
    void info(const std::string&, const std::string&, int) {}
    void debug(const std::string&, const std::string&, int) {}
    void clear();
    const std::vector<LogEntry>& entries() const { return entries_; }
    void setOnLog(std::function<void(const LogEntry&)> handler) { onLog_ = handler; }
private:
    void addEntry(const std::string& level, const std::string& message, const std::string& source, int line);
    std::vector<LogEntry> entries_;
    std::function<void(const LogEntry&)> onLog_;
    size_t maxEntries_ = 1000;
};

class DevToolsPanel {
public:
    DevToolsPanel();
    enum class Tab { Console, Elements, Network, Sources, Performance };
    void setActiveTab(Tab tab) { activeTab_ = tab; }
    Tab activeTab() const { return activeTab_; }
    DevToolsConsole& console() { return console_; }
    void show() { visible_ = true; }
    void hide() { visible_ = false; }
    void toggle() { visible_ = !visible_; }
    bool isVisible() const { return visible_; }
    void setHeight(float height) { height_ = height; }
    float height() const { return height_; }
private:
    Tab activeTab_ = Tab::Console;
    DevToolsConsole console_;
    bool visible_ = false;
    float height_ = 200;
};

} // namespace Zepra::WebCore
