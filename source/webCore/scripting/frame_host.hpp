// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file frame_host.hpp
 * @brief What page scripts need from the browser about the frames of a page
 *
 * A page is a tree of frames: the top one is the tab's, the others are the
 * content of <iframe> and <frame> elements. Each frame has a ScriptContext
 * (a VM and a window) of its own; all of them run on the UI thread and share
 * its garbage-collected heap.
 *
 * The browser keeps the tree and loads the documents. The scripting layer
 * asks it, through this interface, which frame is where, and builds what
 * scripts see: window.parent, window.top, window.frames, contentWindow,
 * contentDocument, postMessage.
 *
 * Each frame has one WindowProxy, the same object for every script and across
 * the frame's navigations. What it answers depends on who asks: to a script
 * of the document's origin it is the window the frame shows; to any other only
 * the members HTML 7.2.1.3.1 allows across origins, with a SecurityError for
 * the rest. No object of one origin is ever handed to another (messages are
 * serialized).
 */

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace Zepra::WebCore {

class DOMElement;
class ScriptContext;

/// Names a frame for as long as the browser runs. Never reused, so an id kept
/// by a script of a frame that is gone finds nothing. 0 is no frame.
using FrameId = uint64_t;

/// What the browser did with a navigation a script asked for
enum class NavigationAnswer {
    Started,     ///< it loads after the script task (or runs, for a javascript: URL)
    Sandboxed,   ///< not "allowed by sandboxing to navigate" (HTML 7.4.2.4): a SecurityError
    Refused      ///< for another reason (no click, a blocked address): the script is not told
};

/**
 * @brief The browser's frame tree, as a ScriptContext sees it.
 *
 * Every call is made on the UI thread. None may destroy a ScriptContext or
 * a document before it returns: the script that asked is still running.
 */
class FrameHost {
public:
    virtual ~FrameHost() = default;

    /// The frame an <iframe>/<frame> element of a page holds; made now (with its
    /// initial about:blank document) when the element was just inserted.
    /// 0 for an element that is not in a page's document, or that may
    /// hold no frame (nested too deeply, a page inside itself).
    virtual FrameId frameOf(DOMElement* element) = 0;

    virtual FrameId parentOf(FrameId frame) = 0;            ///< 0 for a top frame
    virtual FrameId topOf(FrameId frame) = 0;
    /// The child frames, in tree order of their elements
    virtual std::vector<FrameId> childrenOf(FrameId frame) = 0;
    /// The element that holds the frame, in the parent's document; null for a top frame
    virtual DOMElement* elementOf(FrameId frame) = 0;
    virtual bool alive(FrameId frame) = 0;                  ///< false once its element or tab is gone

    /// window.name, which a frame's name attribute starts
    virtual std::string nameOf(FrameId frame) = 0;
    virtual void setName(FrameId frame, const std::string& name) = 0;

    /// The frame's scripts and window. For a frame whose document has none
    /// yet (a blank frame nobody scripted) they are made now. Null when the
    /// frame is gone. The context of a document stays alive, though it no
    /// longer runs, while scripts of other frames may hold its objects.
    virtual ScriptContext* contextOf(FrameId frame) = 0;

    /// The origin of the frame's document: "https://a.test", or "null" for an
    /// opaque one (sandboxed, data:)
    virtual std::string originOf(FrameId frame) = 0;
    /// Whether scripts of `from` may reach into `to` (HTML "same origin-domain")
    virtual bool sameOrigin(FrameId from, FrameId to) = 0;

    /// For a document without an address of its own (about:blank,
    /// about:srcdoc): the URL of the page it has its origin from. That is the
    /// page that navigated the frame, not always the one around it. Empty:
    /// not known, the scripting layer goes by originOf() alone.
    virtual std::string originUrlOf(FrameId) { return {}; }
    /// The URL that addresses in such a document resolve against (HTML
    /// 2.4.1, "fallback base URL"); empty: originUrlOf()
    virtual std::string fallbackBaseOf(FrameId) { return {}; }

    /// The URL that stands for the frame's page when SameSite cookies are
    /// judged (RFC 6265bis 5.2, "site for cookies"), where `url` is the one its
    /// origin comes from. With a page of another site around the frame it is
    /// one that is of no site. document.cookie and EventSource ask.
    virtual std::string cookieInitiatorOf(FrameId, const std::string& url) { return url; }

    /// The frame was just inserted and shows its initial about:blank for good:
    /// `load` is due at its element before the insertion returns (HTML 4.8.5,
    /// "process the iframe attributes" with initialInsertion). True: the browser
    /// leaves that event to the scripting layer, which fires it now, and
    /// fires none itself.
    virtual bool initialLoadFired(FrameId) { return false; }

    /// The frame's element got its src, now or with its insertion. A blob:
    /// URL is looked up at once: the page may revoke it right after.
    virtual void sourceSet(FrameId) {}

    /// `source` set `target`'s location, or a link, form or window.open()
    /// named it: the browser checks that it may (HTML "allowed by sandboxing
    /// to navigate", and a user gesture for the top frame) and loads `url`
    /// (absolute) after the script task.
    virtual NavigationAnswer navigate(FrameId source, FrameId target, const std::string& url, bool replace) = 0;

    /// window.focus(), or a script of the frame focused an element of its
    /// page (which has it already): keyboard input goes to the frame from now
    /// on, the frame elements around it get focus, and the page that had it
    /// loses it. The browser decides whether the frame may take it.
    virtual void focus(FrameId frame) = 0;

    /// Runs `work` with the frame's page in place, so what its scripts measure
    /// and style is its own. Does nothing when the frame is gone or its scripts
    /// are held.
    virtual void runIn(FrameId frame, const std::function<void()>& work) = 0;

    /// Something waits to run in the frame (a posted message): the browser
    /// calls its context's processTimers() soon, even when nothing else moves
    virtual void wake(FrameId frame) = 0;
};

/// Sandboxing flags that concern scripts (HTML 7.1.5), as they were when the
/// frame's document was made; all false for a frame without `sandbox`
struct FrameSandbox {
    bool active = false;                 ///< the frame has a sandbox attribute (or an ancestor's applies)
    bool opaqueOrigin = false;           ///< no allow-same-origin
    bool scripts = false;                ///< no allow-scripts: nothing of the page runs
    bool forms = false;                  ///< no allow-forms
    bool popups = false;                 ///< no allow-popups
    bool modals = false;                 ///< no allow-modals
    bool topNavigation = false;          ///< no allow-top-navigation
    bool topNavigationByUser = false;    ///< nor allow-top-navigation-by-user-activation
};

/// The flags of a `sandbox` attribute's value (its tokens are ASCII
/// case-insensitive), joined with those of the page around it
FrameSandbox parseFrameSandbox(const std::string& attribute, const FrameSandbox& around);

} // namespace Zepra::WebCore
