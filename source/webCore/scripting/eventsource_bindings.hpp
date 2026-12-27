// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file eventsource_bindings.hpp
 * @brief EventSource (HTML "Server-sent events") and navigator.sendBeacon
 *        (Beacon) for page scripts
 *
 * An EventSource's request is a GET with `Accept: text/event-stream` in
 * CORS mode, made for the page like a fetch(). Its body is needed while it
 * arrives, so it goes to the EventStreamHandler when the browser installed
 * one (eventsource_stream.hpp has the one that uses the network). Without one it goes to the page's FetchHandler, which answers once
 * the server has closed the response: every event of that response is then
 * dispatched at once and the connection is reestablished, as after any
 * other end of stream.
 *
 * The handlers call back from any thread. The callbacks only leave what
 * arrived in an inbox; the events are fired on the page's thread, each as a
 * task, from pumpEventSources() (ScriptContext::processTimers calls it).
 */

#pragma once

#include "scripting/script_context.hpp"

#include <functional>
#include <memory>
#include <string>

namespace Zepra::WebCore {

class EventSourceHost;

/**
 * @brief Where a streaming response reports, from any thread.
 *
 * `opened` comes first and once: the response head (status, headers, final
 * URL; the body is ignored), or a non-empty `error` when no response
 * arrived, after which nothing else is called. Then `data` for each piece
 * of the body in order, then `closed` once: the body ended (empty error) or
 * the connection broke. `closed` without `opened` before it also counts as
 * no response.
 */
struct EventStreamCallbacks {
    std::function<void(FetchResponse head)> opened;
    std::function<void(std::string bytes)> data;
    std::function<void(std::string error)> closed;
};

/**
 * @brief Performs `request` and reports the response as it arrives. The
 * same rules as for a FetchHandler apply to the request (cookies, CORS,
 * mixed content). `request.aborted` is set once the page no longer wants
 * the stream: the handler then drops the connection; calls made after that
 * are ignored.
 */
using EventStreamHandler = std::function<void(const FetchRequest& request, EventStreamCallbacks callbacks)>;

/// What the bindings need from their page's ScriptContext that is not public
struct EventSourceHooks {
    /// The page's fetch handler (sendBeacon, and EventSource without a stream handler)
    std::function<FetchHandler()> fetchHandler;
    /// Runs page script work as a task (run limits, errors reported, microtasks after)
    std::function<void(const std::function<void()>&, const char*)> runPageTask;
};

/**
 * @brief Defines EventSource and navigator.sendBeacon on the page's global
 * object. The host lives as long as the returned pointer: destroy it before
 * the page's VM. Destroying it gives up every open stream.
 */
std::shared_ptr<EventSourceHost> installEventSource(ScriptContext& page, EventSourceHooks hooks);

/// Where the page's EventSource requests go from now on (see EventStreamHandler)
void setEventStreamHandler(ScriptContext& page, EventStreamHandler handler);

/// Fires the events of what arrived since the last call; the page's thread only
void pumpEventSources(EventSourceHost* host);

/// EventSource objects of the page that are not closed
size_t openEventSourceCount(const ScriptContext& page);

} // namespace Zepra::WebCore
