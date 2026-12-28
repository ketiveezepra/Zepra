// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file frame_bindings.hpp
 * @brief The windows of a page's other frames, as the scripts of one frame
 *        see them, and what moves between frames
 *
 * FrameRealm belongs to the ScriptContext of a frame. It answers
 * window.parent, top, frames, length, window[i], frameElement and
 * iframe.contentWindow from the browser's frame tree (FrameHost).
 *
 * A nested frame has one WindowProxy (HTML 7.2.3), the same object for the
 * scripts of every frame and for its own window, self, globalThis and `this`,
 * across all its navigations. Each operation on it looks at who asks:
 *  - a script of the document it shows: that document's window
 *  - one of the same origin: the window the frame shows now
 *  - any other: a view made in the asking realm that answers the members
 *    allowed across origins (HTML 7.2.1.3) and reaches the frame through the
 *    browser alone, so that it holds no object of the other realm
 * A top page cannot navigate while its frames live, so its scripts and those
 * of its origin get the real window; others get a WindowProxy of it.
 *
 * Messages between windows and between MessagePorts of different realms are
 * serialized in the sender's realm and made again in the receiver's.
 */

#pragma once

#include "scripting/frame_host.hpp"
#include "scripting/platform_apis_hub.hpp"
#include "heap/heap.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace Zepra::WebCore {

class DOMBindings;
class WindowProxy;
struct FrameWindows;
struct MessagePipe;

/// One end of a pipe between two MessagePorts
struct PortRef {
    std::shared_ptr<MessagePipe> pipe;
    int side = 0;
};

/// A message on its way: the serialized data and the ports sent along
struct PortMessage {
    ClonedMessage data;
    std::vector<PortRef> ports;
};

/// Two entangled ports of which one at least has moved to another realm
/// (HTML 9.4.3). A side without a page is on its way, and collects messages.
struct MessagePipe {
    struct Side {
        ScriptContext* page = nullptr;
        Zepra::Runtime::Object* port = nullptr;   // rooted by the page
        std::deque<PortMessage> waiting;
        bool closed = false;
    };
    Side sides[2];
};

/// A page's messaging: the script functions behind MessagePort (they make and
/// take apart this realm's ports) and the pipe ends its ports have
struct MessagingRealm {
    Zepra::Runtime::Object* transferList = nullptr;   // (options) -> the checked list
    Zepra::Runtime::Object* detachPort = nullptr;     // (port) -> its pipe end
    Zepra::Runtime::Object* receivePort = nullptr;    // (end) -> a new port
    Zepra::Runtime::Object* fireMessage = nullptr;    // (data, origin, source, ports), native
    std::vector<std::shared_ptr<MessagePipe>> pipes;
};

/// A message to a window (window.postMessage)
struct WindowMessage {
    PortMessage message;
    bool anyOrigin = false;        // targetOrigin "*"
    bool senderOrigin = false;     // targetOrigin "/"
    std::string targetOrigin;      // else this origin
    FrameId source = 0;            // the sender's frame; 0 without a frame host
    std::string sourceOrigin;
    bool fromItself = false;       // the window posted to itself
};

class FrameRealm {
public:
    FrameRealm(ScriptContext& page, FrameHost* host, FrameId frame, const FrameSandbox& sandbox);
    ~FrameRealm();
    FrameRealm(const FrameRealm&) = delete;
    FrameRealm& operator=(const FrameRealm&) = delete;

    FrameHost& host() const { return *host_; }
    FrameId frame() const { return frame_; }
    const FrameSandbox& sandbox() const { return sandbox_; }
    /// True for a frame inside another one
    bool nested() const { return host_->parentOf(frame_) != 0; }

    /// Makes the frame's WindowProxy stand for this page's window (a nested
    /// frame's). Before any script of the page runs
    void showWindow();
    /// Defines the window's members about frames, and the DOM's
    void install();
    /// The document is gone: only the origin it had counts from now on
    void discard();
    /// The page is about to be destroyed: what other pages hold lets go of its window
    void release();
    /// The document is the one the frame shows. A function of any other acts
    /// on nothing: the frame may show a page of someone else by now
    bool active() const { return !discarded_ && host_->alive(frame_); }
    /// The origin the browser gives the document now is the one it keeps
    /// once the frame is gone
    void noteOrigin();
    /// A page's part, null for one without a frame host
    static FrameRealm* of(const ScriptContext& page);
    /// What the WindowProxy of a frame is for the scripts of this page
    Zepra::Runtime::Object* behind(const WindowProxy& proxy);

    /// The document's origin; "null" for an opaque one
    std::string origin() const;
    /// Whether scripts of this document may reach into `target`
    bool reaches(FrameId target) const;
    /// The window of `target` as scripts get it: its WindowProxy, or the real
    /// one of a top page this one may reach. Null once the frame is gone
    Zepra::Runtime::Value windowFor(FrameId target);
    Zepra::Runtime::Value documentFor(FrameId target);
    /// The frame a target name stands for (HTML 7.3.1.7): _self, _parent, _top
    /// or a frame's name; 0 for a new window
    FrameId frameNamed(const std::string& target) const;
    /// This document's script navigates `target`; `url` may be relative.
    /// Throws a SecurityError where the sandbox forbids it
    void navigate(FrameId target, const std::string& url, bool replace);
    /// For a document without an address: the URL its origin comes from, and
    /// the one its addresses resolve against
    void inheritedUrls(std::string& originUrl, std::string& baseUrl) const;

private:
    /// What this realm holds for a frame of another origin
    struct Remote {
        Zepra::Runtime::Object* window = nullptr;
        Zepra::Runtime::Object* location = nullptr;
        std::map<std::string, Zepra::Runtime::Object*> functions;   // the same ones each time
    };
    Zepra::Runtime::Value crossOriginWindow(FrameId target);
    Zepra::Runtime::Value crossOriginLocation(FrameId target);
    /// CrossOriginGetOwnPropertyHelper; false where a SecurityError is due
    bool describe(FrameId target, bool location, const std::string& key, Zepra::Runtime::PropertyDescriptor& out);
    Zepra::Runtime::Object* function(FrameId target, bool location, const std::string& name);
    Zepra::Runtime::Object* makeProxy(FrameId target, bool location);
    bool frameAt(uint32_t index, Zepra::Runtime::Value& out);
    bool frameByName(const std::string& name, Zepra::Runtime::Value& out);
    [[noreturn]] void refuse() const;
    WindowProxy* proxyOf(FrameId target);
    /// `load` of a frame just inserted that only ever shows about:blank
    void fireInitialLoad(DOMElement* element, FrameId inner);

    ScriptContext& page_;
    FrameHost* const host_;
    const FrameId frame_;
    const FrameSandbox sandbox_;
    bool discarded_ = false;
    std::string lastOrigin_ = "null";   // for when the frame is gone or shows another document
    std::shared_ptr<FrameWindows> windows_;
    WindowProxy* own_ = nullptr;   // the frame's, for a nested one
    uint32_t realm_ = 0;           // the page's, once showWindow() ran
    std::map<FrameId, Remote> remotes_;
    Zepra::Runtime::RootTracer roots_{[this](Zepra::Runtime::Tracer& t) { trace(t); }};
    void trace(Zepra::Runtime::Tracer& tracer) const;
};

} // namespace Zepra::WebCore
