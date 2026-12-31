// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file eventsource_bindings.hpp
 * @brief EventSource (HTML "Server-sent events") and navigator.sendBeacon
 *        (Beacon) for page scripts
 *
 * An EventSource's stream is the browser's: the object has the number of one
 * and takes what arrived through the page's EventStreamHost
 * (page_connections.hpp). A page without a host asks its FetchHandler (a GET
 * with `Accept: text/event-stream` in CORS mode), which answers once the
 * server has closed the response: every event of that response is then
 * dispatched at once and the connection is reestablished, as after any other
 * end of stream.
 *
 * Both report from any thread. That only leaves what arrived, or that
 * something did, in an inbox; the events are fired on the page's thread, each
 * as a task, from pumpEventSources() (ScriptContext::processTimers calls it).
 */

#pragma once

#include "scripting/page_connections.hpp"
#include "scripting/script_context.hpp"

#include <functional>
#include <memory>

namespace Zepra::WebCore {

class EventSourceHost;

/// What the bindings need from their page's ScriptContext that is not public
struct EventSourceHooks {
    /// The page's fetch handler (sendBeacon, and EventSource without a host)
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

/// Where the page's event streams come from, from now on
void setEventStreamHost(ScriptContext& page, EventStreamHost host);

/// Fires the events of what arrived since the last call; the page's thread only
void pumpEventSources(EventSourceHost* host);

/// EventSource objects of the page that are not closed
size_t openEventSourceCount(const ScriptContext& page);

} // namespace Zepra::WebCore
