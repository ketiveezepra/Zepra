// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file dom_bindings.hpp
 * @brief The DOM as page scripts see it: one live JS object per node, whose
 *        properties read and change the C++ DOM, and DOM events with
 *        capture, target and bubble phases.
 *
 * A node's wrapper is made the first time a script reaches the node and is
 * the same object afterwards (el === document.getElementById(id)). Changes
 * go straight to the C++ tree, which bumps domMutationVersion(), so the
 * browser relayouts and DevTools follow without an observer.
 *
 * Nodes a script takes out of the tree are never destroyed while the
 * browser may still point at them (layout boxes, hover state): a node a
 * wrapper refers to is kept by that wrapper, and the rest wait for
 * releaseDetachedNodes(), which the browser calls after a relayout.
 */

#pragma once

#include "browser/dom.hpp"
#include "browser/svg_geometry.hpp"
#include "scripting/page_geometry.hpp"
#include "dom/form_controls.hpp"
#include "heap/heap.hpp"
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Zepra::Runtime { class Object; class Value; class VM; class FunctionCallInfo; }

namespace Zepra::WebCore {

class CanvasRegistry;
class CustomElements;
class MutationObservers;
class CSSComputedStyle;
class CSSAnimationController;
struct ImagePixels;
struct StorageChange;
class NodeWrapper;
class WrapperTable;
class EventObject;

/// The members of a KeyboardEvent the browser fills in for a key the user pressed
struct KeyEventInit {
    std::string key;       // "a", "A", "Enter", "ArrowLeft", " "
    std::string code;      // physical key: "KeyA", "Enter", "Space"
    int keyCode = 0;       // legacy keyCode / which (65 for A, 13 for Enter)
    int location = 0;      // DOM_KEY_LOCATION_*
    bool repeat = false;
    bool altKey = false;
    bool ctrlKey = false;
    bool shiftKey = false;
    bool metaKey = false;
};

/// The members of a MouseEvent beyond its position
struct MouseEventInit {
    int button = 0;                     // which button changed: 0 primary
    int buttons = 0;                    // buttons held down: 1 primary
    int detail = 0;                     // click count for mousedown/mouseup/click
    DOMElement* relatedTarget = nullptr; // mouseover/out/enter/leave: the other element
    bool bubbles = true;
    bool cancelable = true;
    bool anywhere = false;              // also at an element that is in no document
    Zepra::Runtime::Object* dataTransfer = nullptr; // drag events: the event is a DragEvent carrying it
};

class DOMBindings {
public:
    /// Loads an <img>'s source for scripts (complete, naturalWidth, load and
    /// error events): `request` names this load; the answer comes back
    /// through imageLoaded(), on the main thread, as a task
    using ImageLoader = std::function<void(Zepra::Runtime::Object* wrapper, uint64_t request, const std::string& url)>;
    void setImageLoader(ImageLoader loader) { imageLoader_ = std::move(loader); }
    /// The page's CSS animations and transitions, for getAnimations(), and
    /// the clock (ms) they are updated with. `animations` must outlive this
    void setCssAnimations(CSSAnimationController* animations, std::function<double()> clock) {
        cssAnimations_ = animations;
        cssAnimationsClock_ = std::move(clock);
    }
    /// Waits (not for long) until a load just started has been answered;
    /// false when it was not
    /// `painted`: the page shows the picture, only its pixels are missing here
    using ImageWaiter = std::function<bool(Zepra::Runtime::Object* wrapper, bool painted)>;
    void setImageWaiter(ImageWaiter waiter) { imageWaiter_ = std::move(waiter); }
    /// The natural size of a picture the page shows already, by URL
    using PaintedImageSize = std::function<bool(const std::string& url, int& width, int& height)>;
    void setPaintedImageSize(PaintedImageSize source) { paintedImageSize_ = std::move(source); }
    /// The page's HTML is all there: its images are the ones window's load
    /// event stands for
    void pageParsed();
    /// Remembers the prototypes of DOMMatrix and DOMPoint (geometry_interfaces.cpp
    /// has just made them): a page may replace the globals
    void keepGeometryInterfaces();
    /// The image of load `request` arrived (ok, with its natural size) or
    /// failed; an older load of the same element is ignored
    /// `file` is the image file, kept for imagePixels()
    void imageLoaded(Zepra::Runtime::Object* wrapper, uint64_t request, bool ok, int width, int height,
                     const std::string& file = {});
    /// The image a script loaded into an <img>, decoded when it is first asked for: null when
    /// there is none (yet). False when `wrapper` is no <img>
    bool imagePixels(Zepra::Runtime::Object* wrapper, std::shared_ptr<const ImagePixels>& out);
    using ErrorReporter = std::function<void(const std::string& message)>;
    /// Compiles `source` (a function expression) to a function value
    using FunctionCompiler = std::function<bool(const std::string& source, Zepra::Runtime::Value& out)>;
    /// An element's computed style, current with the DOM; null when it has none
    using ComputedStyleSource = std::function<const CSSComputedStyle*(DOMElement* element)>;
    /// The computed style of an element's pseudo-element ("before", "after",
    /// ...), current with the DOM; null when it has none
    using PseudoElementStyleSource =
        std::function<const CSSComputedStyle*(DOMElement* element, const std::string& pseudo)>;

    /// Makes the window object and the DOM interfaces (Node, Element,
    /// Event, ...), and puts the interfaces on the global object and window
    DOMBindings(Zepra::Runtime::VM* vm, ErrorReporter reportError);
    ~DOMBindings();
    DOMBindings(const DOMBindings&) = delete;
    DOMBindings& operator=(const DOMBindings&) = delete;

    /// The page's window object (filled in by ScriptContext)
    Zepra::Runtime::Object* window() const;
    /// What scripts get as the window: the window itself, or the WindowProxy
    /// of the frame it is shown in (frame_bindings.cpp)
    Zepra::Runtime::Object* windowProxy() const { return windowProxy_ ? windowProxy_ : global_; }
    void setWindowProxy(Zepra::Runtime::Object* proxy) { windowProxy_ = proxy; }

    /// Puts `document` on the global object and window
    void installDocument(DOMDocument* document);
    void setCanvases(CanvasRegistry* canvases);
    /// Keeps a cell alive as long as the wrapper of a node lives (a canvas's context)
    static void keepWithNode(Zepra::Runtime::Object* wrapper, const Zepra::Runtime::GCCell* cell);
    void setFunctionCompiler(FunctionCompiler compiler) { compileFunction_ = std::move(compiler); }
    /// Where getBoundingClientRect, offset*, client*, scroll* and the
    /// window's size and scroll position come from (the browser's layout).
    /// Without one, elements have no boxes and the page does not scroll.
    void setPageGeometry(PageGeometry* geometry) { geometry_ = geometry; }
    /// document.readyState: "loading", "interactive" or "complete"
    void setReadyState(const std::string& state) { readyState_ = state; }
    const std::string& readyState() const { return readyState_; }
    /// document.hidden / visibilityState (ScriptContext::setVisible)
    void setPageHidden(bool hidden) { pageHidden_ = hidden; }
    bool pageHidden() const { return pageHidden_; }
    /// document.hasFocus(), and whether the focus is in this window itself
    /// rather than in one of a frame in it (ScriptContext::setWindowFocus)
    void setWindowFocused(bool inDocument, bool ownWindow) { documentFocused_ = inDocument; windowFocused_ = ownWindow; }
    bool documentFocused() const { return documentFocused_; }
    bool windowFocused() const { return windowFocused_; }
    /// focus or blur at the window; `withElement`: and at the element with
    /// focus, which keeps it (the browser's window went to the back or came forward)
    void fireWindowFocus(bool gained, bool withElement);
    /// document.write()/writeln() (the text, writeln's newline included),
    /// document.open() and document.close(): the page's parser
    /// (ScriptContext). Without hooks they do nothing.
    struct DocumentStreamHooks {
        std::function<void(const std::string& text)> write;
        std::function<void()> open;
        std::function<void()> close;
    };
    void setDocumentStreamHooks(DocumentStreamHooks hooks) { streamHooks_ = std::move(hooks); }
    /// Removes every child of `parent` as a script would (removed nodes
    /// stay alive while a script can reach them): document.open()
    void removeChildrenOf(DOMNode* parent) { removeAllChildren(parent); }
    /// Where getComputedStyle() reads styles (the browser's CSS engine).
    /// Without one every computed value is "".
    void setComputedStyleSource(ComputedStyleSource source) { computedStyleSource_ = std::move(source); }
    /// Where getComputedStyle(element, '::before') reads styles. Without one
    /// pseudo-elements read as an empty declaration.
    void setPseudoElementStyleSource(PseudoElementStyleSource source) { pseudoStyleSource_ = std::move(source); }

    /// The values getComputedStyle(element[, pseudo]) reads, by CSS property
    /// name; empty for an element outside the document or without a style.
    /// `pseudo` is a pseudo-element name without colons ("before"), empty
    /// for the element itself. Without `used` the page is not laid out for
    /// it: a transform's percentages are not resolved.
    std::vector<std::pair<std::string, std::string>> computedValues(DOMElement* element,
                                                                    const std::string& pseudo = "",
                                                                    bool everything = false,
                                                                    bool used = true) const;
    /// The used value of top, right, bottom or left (`values`: the other
    /// computed values); false where the computed one stands
    bool usedInset(DOMElement* element, const std::string& side,
                   const std::vector<std::pair<std::string, std::string>>& values, std::string& out) const;
    /// Replaces width and height in computedValues() with the element's
    /// used size when it has a rendered box (getComputedStyle's resolved values)
    void resolveUsedSizes(DOMElement* element, std::vector<std::pair<std::string, std::string>>& values) const;
    /// Makes the url()s of computed values absolute, against the document's URL
    void resolveUrls(std::vector<std::pair<std::string, std::string>>& values) const;

    /// Called for each <script> element that may need preparing (HTML
    /// "prepare the script element"): one a script connected to the
    /// document (appendChild, insertBefore, append, ...), and a connected
    /// one whose text or src a script set. Runs after the insertion is
    /// complete; the hook decides whether the script runs (already started,
    /// type, ...). Scripts made by innerHTML and friends never get here.
    using ScriptElementHook = std::function<void(DOMElement* script)>;
    void setScriptElementHook(ScriptElementHook hook) { scriptHook_ = std::move(hook); }
    /// document.currentScript (null outside a classic <script>'s run)
    DOMElement* currentScript() const { return currentScript_; }
    void setCurrentScript(DOMElement* script) { currentScript_ = script; }
    /// The document's URL, which script.src resolves against
    void setDocumentUrlSource(std::function<std::string()> source) { documentUrlSource_ = std::move(source); }
    /// document.cookie: what it reads, and takes what a script sets it to.
    /// The browser answers; it knows whose page this is and never gives HttpOnly
    /// cookies. Without them the document has no cookies.
    void setCookieAccess(std::function<std::string()> read, std::function<void(const std::string& cookie)> write) {
        readCookies_ = std::move(read);
        writeCookie_ = std::move(write);
    }
    /// Asked first: false when the document has no cookies; it may throw a SecurityError
    void setCookieCheck(std::function<bool()> check) { cookieCheck_ = std::move(check); }
    /// document.referrer
    void setReferrer(const std::string& referrer) { referrer_ = referrer; }
    /// Where event.timeStamp counts from: the page's time origin, in steady-clock milliseconds
    void setTimeOrigin(double ms) { timeOriginMs_ = ms; }

    /// What the page's frames give its scripts (frame_bindings.cpp)
    struct FrameHooks {
        /// iframe.contentWindow and contentDocument (null where there is none)
        std::function<Zepra::Runtime::Value(DOMElement* element)> window;
        std::function<Zepra::Runtime::Value(DOMElement* element)> document;
        /// window[index] and window[name]; false for no such frame
        std::function<bool(uint32_t index, Zepra::Runtime::Value& out)> at;
        std::function<bool(const std::string& name, Zepra::Runtime::Value& out)> named;
        /// A script put an <iframe> or <frame> into the page's document
        std::function<void(DOMElement* element)> inserted;
        /// A script set the src of one that is in the document
        std::function<void(DOMElement* element)> sourceSet;
        /// Whether the browser has this page in place: its layout, and its
        /// interactionState(). A script of another frame may call when not
        std::function<bool()> placed;
        /// Runs `work` with it in place; not at all when the page may not run
        std::function<void(const std::function<void()>& work)> place;
        /// A script gave an element of the page focus (it has it by now)
        std::function<void(DOMElement* element)> focused;
    };
    /// Without hooks frames have no window or document here
    void setFrameHooks(FrameHooks hooks);

    /// The bindings that wrap the nodes of `node`'s document: those of the
    /// page or frame it belongs to; null for a document of no page
    static DOMBindings* bindingsOf(const DOMNode* node);
    /// The page's document as scripts see it (null before installDocument)
    Zepra::Runtime::Value documentObject();
    /// Throws a DOMException of this realm
    [[noreturn]] void raise(const std::string& name, const std::string& message) { throwDOMException(name, message); }

    /// The JS object of a node: made on first use, the same one afterwards
    Zepra::Runtime::Value wrap(DOMNode* node);
    /// The node behind a wrapper object; null for any other object (or a destroyed node)
    static DOMNode* nodeOf(const Zepra::Runtime::Object* object);
    /// "NodeList" or "HTMLCollection" for a live list, else null
    static const char* liveListName(const Zepra::Runtime::Object* object);
    /// collection.name of a live list: the element with that id or name
    bool liveListItem(const Zepra::Runtime::Object* list, const std::string& name, Zepra::Runtime::Value& out);

    /// Fires a plain event at a node, or at the window when `target` is
    /// null; false when a listener canceled it
    bool fireEvent(DOMNode* target, const std::string& type, bool bubbles, bool cancelable);
    /// The same, with extra fields on the event (hashchange's oldURL/newURL)
    bool fireEvent(DOMNode* target, const std::string& type, bool bubbles, bool cancelable,
                   const std::vector<std::pair<std::string, Zepra::Runtime::Value>>& fields);
    /// Fires the `message` event of window.postMessage at the window (HTML 9.3.3)
    void fireMessageEvent(const Zepra::Runtime::Value& data, const Zepra::Runtime::Value& origin,
                          const Zepra::Runtime::Value& source, const Zepra::Runtime::Value& ports);
    /// What localStorage and sessionStorage are to the page's scripts, for storageArea
    void setStorageObjects(Zepra::Runtime::Object* local, Zepra::Runtime::Object* session);
    /// StorageEvent is defined now, and the page's scripts have not changed it yet
    void rememberStorageEvent();
    /// Fires `storage` at the window: another document changed an area (HTML 12.2.1)
    void fireStorageEvent(const StorageChange& change);
    /// The browser makes this event, not the page: isTrusted is true. Nothing for another object
    static void markTrusted(Zepra::Runtime::Object* event);
    /// "Report an exception" (HTML 8.1.4.6): when the page listens for it,
    /// fires `error` (an ErrorEvent with message, filename, lineno, colno and
    /// error) at the window. True when the page handled it (preventDefault,
    /// or window.onerror returned true): the console is then left alone.
    /// An exception thrown while one is being reported is not reported here.
    bool fireErrorEvent(const std::string& message, const Zepra::Runtime::Value& error, const std::string& file,
                        uint32_t line);
    /// Unhandled promise rejections (HTML 8.1.4.7): fires `unhandledrejection`
    /// (a PromiseRejectionEvent with promise and reason) at the window when
    /// the page listens for it; true when a listener canceled it
    bool fireUnhandledRejection(const Zepra::Runtime::Value& promise, const Zepra::Runtime::Value& reason);
    /// Asked about an exception a listener or callback threw, before it is
    /// reported: true when the page handled it (the script context finds
    /// where it was thrown and calls fireErrorEvent)
    /// `muted`: VM::wasThrownMuted
    using UncaughtHandler = std::function<bool(const std::string& message, const Zepra::Runtime::Value& thrown, bool muted)>;
    void setUncaughtHandler(UncaughtHandler handler) { uncaughtHandler_ = std::move(handler); }
    /// Re-matches every MediaQueryList made by window.matchMedia() and fires
    /// `change` at each whose result changed since it was last reported, in
    /// creation order. Call from a script task (listeners run here).
    void evaluateMediaQueries();
    /// Fires a mouse event (clientX/clientY) at a connected element
    bool fireMouseEvent(DOMElement* target, const std::string& type, double clientX, double clientY);
    bool fireMouseEvent(DOMElement* target, const std::string& type, double clientX, double clientY,
                        const MouseEventInit& init);
    /// Fires a `wheel` event (WheelEvent, deltaMode DOM_DELTA_PIXEL) at a
    /// connected element; false when a listener canceled it, which means
    /// the browser must not scroll for this turn of the wheel
    bool fireWheelEvent(DOMElement* target, double clientX, double clientY, double deltaX, double deltaY);
    /// True when the element is in this page's document
    bool isConnected(const DOMElement* element) const;
    /// The element the primary button went down on (mousedown), until it
    /// comes up; and the element the pointer is over (mouseover/out)
    DOMElement* pressedElement() const { return pressed_; }
    void setPressedElement(DOMElement* element) { pressed_ = element; }
    DOMElement* pointerElement() const { return pointer_; }
    void setPointerElement(DOMElement* element) { pointer_ = element; }
    /// A click as the user makes it (and el.click()): a checkbox or radio
    /// toggles before listeners run and back when one cancels; otherwise it
    /// gets input and change, a submit button submits its form, a reset
    /// button resets it, a <label> clicks its control. False when canceled.
    struct ClickRun {
        bool anywhere = false;   ///< in: also an element that is in no document (element.click())
        bool fired = false;      ///< out: a click event went out (none does at a disabled control)
    };
    bool click(DOMElement* target, double clientX, double clientY, ClickRun* run = nullptr);
    /// A link to follow, as its attributes say
    struct ClickedLink {
        bool found = false;
        std::string href, target;
        std::optional<std::string> download;   ///< the file name its download attribute gives, when it has one
    };
    /// The <a> or <area> a click on `target` activates; null: none, or something in it takes the click
    DOMElement* linkElementOf(DOMElement* target, bool bubbles = true) const;
    /// Where it goes now; not `found` when it may not (of a document that is not shown)
    ClickedLink linkOf(DOMElement* link) const;
    /// Follows it (a script clicked: what the user clicks, the browser follows itself)
    void followLink(DOMElement* link);
    /// element.click()
    void scriptClick(DOMElement* element);
    using LinkHandler = std::function<void(const std::string& href, const std::string& target,
                                           const std::optional<std::string>& download)>;
    void setLinkHandler(LinkHandler handler) {
        linkHandler_ = std::move(handler);
    }
    /// Fires keydown, keypress or keyup at a connected element; false when canceled
    bool fireKeyboardEvent(DOMElement* target, const std::string& type, const KeyEventInit& key);
    /// Fires beforeinput (cancelable) or input at a connected element, with
    /// its inputType ("insertText", "deleteContentBackward", ...) and data
    /// (null when `data` is empty); false when canceled
    bool fireInputEvent(DOMElement* target, const std::string& type, const std::string& inputType,
                        const std::string& data);

    // Focus and forms
    /// The element with keyboard focus (also what :focus matches); null when
    /// the page itself has it (document.activeElement is then the body)
    DOMElement* focusedElement() const;
    /// Moves focus to `element` (null: the page). The element losing focus
    /// gets change first when the user changed its value, then blur and
    /// focusout; the new one gets focus and focusin. An element that cannot
    /// take focus, or is not in the page, is ignored.
    void setFocus(DOMElement* element);
    /// Whether the user last used the mouse or the keyboard on the page:
    /// what gets focus from the mouse does not match :focus-visible
    void setFocusByMouse(bool mouse) { focusByMouse_ = mouse; }
    /// The focused control's value counts as committed (Enter in a text
    /// field fires change without a blur)
    void commitFocusedValue();
    /// The user picks option `index` of a <select> (from its drop-down or
    /// with a key): input and change follow when the selection changed.
    /// False when nothing changed.
    bool pickOption(DOMElement* select, long index);
    /// What a form submission does once it is not canceled (the browser
    /// navigates); without a handler a submission does nothing
    using SubmitHandler = std::function<void(const FormSubmission& submission)>;
    void setSubmitHandler(SubmitHandler handler) { submitHandler_ = std::move(handler); }
    /// requestSubmit(): a submit event (with its submitter) and, unless a
    /// listener canceled it, the submission; false when canceled
    bool requestSubmit(DOMElement* form, DOMElement* submitter);
    /// reset(): a reset event and, unless canceled, every control back to its attributes
    bool resetForm(DOMElement* form);

    /// Frees the nodes scripts removed that no script can reach any more.
    /// Call once nothing outside the DOM points at them (after a relayout).
    void releaseDetachedNodes();
    size_t detachedNodeCount() const { return graveyard_.size(); }
    /// Keeps a subtree something other than a script took out of the tree
    /// (the DevTools Inspector) as if a script had removed it: in its root's
    /// wrapper while a script can reach a node of it, otherwise until
    /// releaseDetachedNodes()
    void adoptDetachedNode(std::unique_ptr<DOMNode> root) { park(std::move(root)); }

    /// Keeps `cell` alive as long as these bindings: for a realm's
    /// prototypes and singletons that native functions captured
    template<typename T>
    T* keep(T* cell) { return kept_.keep(cell); }

    /// The bindings (or what they own) point at `cell` but do not keep it:
    /// the next collection's weak step visits them if it is dead
    void holdsWeakly(const Zepra::Runtime::GCCell* cell);

private:
    friend class CustomElements;
    friend class NodeWrapper;
    friend class WrapperTable;
    friend class WindowObject;
    using Args = std::vector<Zepra::Runtime::Value>;
    using Info = Zepra::Runtime::FunctionCallInfo;

    // GC roots: first, so they are registered before anything is made and
    // gone only after everything else
    Zepra::Runtime::KeptCells kept_;
    Zepra::Runtime::RootTracer gcRoots_{[this](Zepra::Runtime::Tracer& t) { traceRoots(t); }};
    /// The window, the interfaces, and every wrapper whose node is alive and
    /// not kept only by a wrapper (a wrapper lives while JS holds it or its
    /// node is alive, so expandos survive)
    void traceRoots(Zepra::Runtime::Tracer& tracer) const;

    Zepra::Runtime::VM* vm_;
    ErrorReporter reportError_;
    std::unique_ptr<MutationObservers> mutationObservers_;
    std::unique_ptr<CustomElements> customElements_;
    DOMElement* pressed_ = nullptr;
    DOMElement* pointer_ = nullptr;
    FunctionCompiler compileFunction_;
    DOMDocument* document_ = nullptr;
    /// Named access on the Window object (HTML 7.2.2.3): the page's elements
    /// by id, and embed, form, img and object elements by name too
    bool namedGlobal(const std::string& name, Zepra::Runtime::Value& out);
    /// The index behind it, as of a DOM version (never dereferenced later)
    std::unordered_map<std::string, std::vector<DOMElement*>> namedElements_;
    const DOMDocument* namedElementsOf_ = nullptr;
    uint64_t namedElementsVersion_ = 0;
    /// Popovers with a queued toggle event, and the oldState it reports
    /// (HTML "popover toggle task tracker": later changes coalesce into it)
    std::unordered_map<DOMElement*, std::string> pendingPopoverToggles_;
    /// The one string for an adopted sheet's text, shared by the shadow roots
    /// that adopt it (a page may give the same sheet to every component)
    std::shared_ptr<const std::string> sharedSheetText(const std::string& css);
    /// Those strings by hash, while a root keeps them
    std::unordered_map<size_t, std::weak_ptr<const std::string>> sheetTexts_;
    size_t sheetTextsLimit_ = 64;   ///< entries before the dead ones are cleared out
    CanvasRegistry* canvases_ = nullptr;
    ComputedStyleSource computedStyleSource_;
    PseudoElementStyleSource pseudoStyleSource_;
    PageGeometry* geometry_ = nullptr;
    std::string readyState_ = "loading";
    bool pageHidden_ = false;
    bool documentFocused_ = true, windowFocused_ = true;
    bool focusByMouse_ = false;
    SubmitHandler submitHandler_;
    LinkHandler linkHandler_;
    ScriptElementHook scriptHook_;
    DocumentStreamHooks streamHooks_;
    DOMElement* currentScript_ = nullptr;
    std::function<std::string()> documentUrlSource_;
    std::function<std::string()> readCookies_;
    std::function<void(const std::string&)> writeCookie_;
    std::function<bool()> cookieCheck_;
    double timeOriginMs_ = 0;
    std::string referrer_;
    FrameHooks frameHooks_;
    /// The focused control's value when it got focus (or last committed);
    /// a different value when it loses focus fires change
    std::string valueAtFocus_;

    Zepra::Runtime::Object* global_ = nullptr;   // window
    Zepra::Runtime::Object* windowProxy_ = nullptr;   // null: global_ itself
    /// An event target as scripts get it
    Zepra::Runtime::Value shown(Zepra::Runtime::Object* target) const;
    Zepra::Runtime::Object* eventTargetProto_ = nullptr;
    Zepra::Runtime::Object* nodeProto_ = nullptr;
    Zepra::Runtime::Object* elementProto_ = nullptr;
    Zepra::Runtime::Object* htmlElementProto_ = nullptr;
    Zepra::Runtime::Object* characterDataProto_ = nullptr;
    Zepra::Runtime::Object* textProto_ = nullptr;
    Zepra::Runtime::Object* commentProto_ = nullptr;
    Zepra::Runtime::Object* documentProto_ = nullptr;
    Zepra::Runtime::Object* htmlDocumentProto_ = nullptr;
    Zepra::Runtime::Object* fragmentProto_ = nullptr;
    Zepra::Runtime::Object* shadowRootProto_ = nullptr;
    Zepra::Runtime::Object* svgElementProto_ = nullptr;
    /// SVG element interfaces (SVGSVGElement, SVGPathElement, ...) by tag
    std::unordered_map<std::string, std::pair<std::string, Zepra::Runtime::Object*>> svgInterfaces_;
    Zepra::Runtime::Object* tokenListProto_ = nullptr;
    Zepra::Runtime::Object* nodeListProto_ = nullptr;
    Zepra::Runtime::Object* collectionProto_ = nullptr;
    Zepra::Runtime::Object* formControlsProto_ = nullptr;
    Zepra::Runtime::Object* optionsProto_ = nullptr;
    Zepra::Runtime::Object* eventProto_ = nullptr;
    Zepra::Runtime::Object* mouseEventProto_ = nullptr;
    Zepra::Runtime::Object* dragEventProto_ = nullptr;
    Zepra::Runtime::Object* pointerEventProto_ = nullptr;
    Zepra::Runtime::Object* wheelEventProto_ = nullptr;
    Zepra::Runtime::Object* touchEventProto_ = nullptr;
    bool mouseMoved_ = false;                    // for movementX/movementY
    double lastMouseX_ = 0, lastMouseY_ = 0;     // where the last mousemove was
    /// A canceled pointerdown keeps the mouse events of that press from
    /// being fired, until the button comes up (Pointer Events 3 §11.3)
    bool compatMouseSuppressed_ = false;
    Zepra::Runtime::Object* styleDeclarationProto_ = nullptr;   // CSSStyleDeclaration
    Zepra::Runtime::Object* domRectProto_ = nullptr;
    Zepra::Runtime::Object* matrixProto_ = nullptr;   // keepGeometryInterfaces()
    Zepra::Runtime::Object* pointProto_ = nullptr;
    Zepra::Runtime::Object* keyboardEventProto_ = nullptr;
    Zepra::Runtime::Object* inputEventProto_ = nullptr;
    Zepra::Runtime::Object* focusEventProto_ = nullptr;
    Zepra::Runtime::Object* submitEventProto_ = nullptr;
    Zepra::Runtime::Object* messageEventProto_ = nullptr;
    Zepra::Runtime::Object* storageEventProto_ = nullptr;
    Zepra::Runtime::Object* localStorage_ = nullptr;
    Zepra::Runtime::Object* sessionStorage_ = nullptr;
    Zepra::Runtime::Object* customEventProto_ = nullptr;
    Zepra::Runtime::Object* errorEventProto_ = nullptr;
    Zepra::Runtime::Object* promiseRejectionEventProto_ = nullptr;
    bool reportingError_ = false;   ///< an error or unhandledrejection event is being dispatched
    UncaughtHandler uncaughtHandler_;
    /// Whether the window has a listener or an on<type> handler for `type`
    bool windowListensFor(const std::string& type) const;
    Zepra::Runtime::Object* listItemFn_ = nullptr;  // item(i) on the arrays standing in for NodeLists
    Zepra::Runtime::Object* listNamedItemFn_ = nullptr;  // namedItem(name) on element lists (HTMLCollection)
    Zepra::Runtime::Object* attrNamedItemFn_ = nullptr;  // getNamedItem(name) on element.attributes
    Zepra::Runtime::Object* allCollection_ = nullptr;    // document.all (one falsy HTMLAllCollection)
    /// Per-tag interfaces (HTMLDivElement, HTMLCanvasElement, ...) by lowercase tag
    std::unordered_map<std::string, std::pair<std::string, Zepra::Runtime::Object*>> tagInterfaces_;

    /// Every wrapper alive (weak: never traced from here). The collection
    /// that finds one dead takes it off and unbinds its node (WrapperTable)
    std::unordered_set<NodeWrapper*> wrappers_;
    WrapperTable* wrapperTable_ = nullptr;
    std::vector<std::unique_ptr<DOMNode>> graveyard_;    // removed subtrees no wrapper refers to

    // Setup
    Zepra::Runtime::Object* makeInterface(const std::string& name, Zepra::Runtime::Object* parentProto,
                                          Zepra::Runtime::Object* existingProto = nullptr);
    void installEventTarget();
    void installNode();
    void installElement();
    void installCharacterData();
    void installDocumentInterface();
    void installEvents();
    void installComputedStyle();
    void installGeometry();
    void installMediaQueries();
    void installShadowDOM();
    void installTraversal();
    /// Documents made by document.implementation.createHTMLDocument()
    std::vector<std::unique_ptr<DOMDocument>> extraDocuments_;
    void installSVG();
    /// The SVG interface of an element in the SVG namespace (or under <svg>), else null
    const std::pair<std::string, Zepra::Runtime::Object*>* svgInterfaceOf(const DOMElement* element) const;

    // window.matchMedia(): the lists made, in creation order. Held weakly,
    // except those with a change listener
    std::vector<Zepra::Runtime::Object*> mediaQueryLists_;
    Zepra::Runtime::Object* mediaQueryListEventProto_ = nullptr;

public:
    /// How many lists and observers the page still has (tests)
    size_t mediaQueryListCount() const { return mediaQueryLists_.size(); }
    size_t mutationObserverCount() const;

private:

    // Layout geometry
    static constexpr double kDefaultViewportWidth = 1280, kDefaultViewportHeight = 720;
    ElementGeometry geometryOf(const DOMElement* element, bool withScrollSize = false);
    /// The content box of an outermost <svg> in its own px (what its viewBox
    /// maps to) and, in `toClient`, from there to the window
    SvgGeometry::Box svgContentBox(const DOMElement* svg, ZepraBrowser::Affine* toClient) const;
    SvgGeometry::StyleLookup svgStyles() const;
    /// A shape's outline in its user units; empty for other elements
    std::vector<SvgGeometry::Segment> svgOutline(const DOMElement& element) const;
    /// A DOMMatrix, a DOMPoint (geometry_interfaces.cpp makes the classes)
    Zepra::Runtime::Value matrixObject(const ZepraBrowser::Affine& matrix);
    Zepra::Runtime::Value pointObject(double x, double y);
    bool isScrollingElement(const DOMElement* element) const;
    Zepra::Runtime::Value rectObject(const GeometryRect& rect);
    DOMElement* offsetParentOf(DOMElement* element);
    void scrollPage(double x, double y);
    void installForms();

    // Wrappers and node ownership
    Zepra::Runtime::Object* prototypeFor(const DOMNode* node) const;
    std::string interfaceName(const DOMNode* node) const;
    NodeWrapper* wrapperOf(DOMNode* node);
    DOMNode* nodeArg(const Info& info, size_t index, const char* method, bool nullable);
    std::unique_ptr<DOMNode> take(DOMNode* node);
    /// DOM "adopt": the tree at `node`, of another frame's document, becomes
    /// this one's. The wrappers stay the same objects, looked after here from
    /// now on, with this realm's prototypes
    void adopt(DOMNode* node);
    /// The wrapper of a new node no tree holds; the wrapper keeps it
    Zepra::Runtime::Value own(std::unique_ptr<DOMNode> node);
    void park(std::unique_ptr<DOMNode> root);
    void removeAllChildren(DOMNode* parent);
    void insert(DOMNode* parent, DOMNode* child, DOMNode* before, const char* method);
    void insertNodes(DOMNode* parent, const Info& info, DOMNode* before, const char* method);
    /// Script steps after `nodes` went into `parent` (see setScriptElementHook)
    void nodesInserted(DOMNode* parent, const std::vector<DOMNode*>& nodes);
    void scriptChildrenChanged(DOMNode* node);
    void scriptAttributeChanged(DOMElement* element, const std::string& name);
    void frameSourceSet(DOMElement* element);
    std::unordered_set<DOMElement*> clicking_;   // whose click() runs
    Zepra::Runtime::Object* uiEventProto_ = nullptr;
    void imageSourceChanged(DOMElement* element);
    /// Loads an <img>'s source for scripts; `quiet`: without its events
    void loadImage(DOMElement* element, bool quiet);
    NodeWrapper* withImage(DOMElement* element);
    void installHitTesting(Zepra::Runtime::Object* proto);
    /// The selector a query was given; a SyntaxError is thrown when it is none
    std::string readSelector(const Zepra::Runtime::FunctionCallInfo& info, const char* method, const DOMNode& on);
    EventObject* currentEvent_ = nullptr;   // window.event; rooted by dispatch()
    ImageLoader imageLoader_;
    CSSAnimationController* cssAnimations_ = nullptr;
    std::function<double()> cssAnimationsClock_;
    ImageWaiter imageWaiter_;
    PaintedImageSize paintedImageSize_;
    std::string documentUrl() const;
    /// Runs `work` with this page's interactionState() in place. False when
    /// the page may not run: `work` did not either
    template <typename Work>
    bool inPage(const Work& work) const {
        if (!frameHooks_.placed || frameHooks_.placed()) {
            work();
            return true;
        }
        bool ran = false;
        frameHooks_.place([&] {
            ran = true;
            work();
        });
        return ran;
    }
    /// Runs `work`, which matches `selector`, so that :hover, :active and
    /// :focus are those of this page
    template <typename Work>
    void matching(const std::string& selector, const Work& work) const {
        if (!selectorAsksInteraction(selector) || !inPage(work)) work();
    }
    static bool selectorAsksInteraction(const std::string& selector);
    /// element.focus()
    void focusByScript(DOMElement* element);
    void moveFocus(DOMElement* element);
    /// A click on a <summary>: its <details> opens or closes
    void toggleDetails(DOMElement* summary);
    std::vector<std::unique_ptr<DOMNode>> parseFragment(const std::string& html, DOMNode* context);
    void setText(DOMNode* node, const std::string& text);
    Zepra::Runtime::Value nodeList(const std::vector<DOMNode*>& nodes);
    Zepra::Runtime::Value elementList(const std::vector<DOMElement*>& elements);
    /// The controls of `form` with this id or name: one of them, a list of
    /// several (radio buttons), false for none
    bool namedControl(DOMElement* form, const std::string& name, Zepra::Runtime::Value& out);
    /// What a name shared by `found` (not empty) stands for: the control
    /// itself, or the list of several with the checked button's `value`
    Zepra::Runtime::Value controlsValue(const std::vector<DOMElement*>& found);
    /// The elements `find` gives for `owner` now, each time the list is
    /// asked (a live HTMLCollection)
    Zepra::Runtime::Value liveCollection(DOMNode* owner, std::function<std::vector<DOMElement*>(DOMNode&)> find,
                                         Zepra::Runtime::Object* proto = nullptr);
    void installLiveLists();
    [[noreturn]] void throwDOMException(const std::string& name, const std::string& message);

    // Events
    EventObject* newEvent(Zepra::Runtime::Object* proto, const std::string& type, const Zepra::Runtime::Value& init);
    bool dispatch(Zepra::Runtime::Object* target, EventObject* event);
    bool fireFocusEvent(DOMElement* target, const std::string& type, DOMElement* related);
    /// The submission itself (form.submit() and an uncanceled submit event)
    void submit(DOMElement* form, DOMElement* submitter);
    void invokeListeners(Zepra::Runtime::Object* target, EventObject* event, bool capturePhase);
    void callHandler(Zepra::Runtime::Object* target, EventObject* event, bool capturePhase);
    void reportException(const std::exception& e);
};

} // namespace Zepra::WebCore
