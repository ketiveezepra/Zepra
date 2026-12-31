// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file websocket_bindings.hpp
 * @brief The WebSocket interface (WHATWG WebSockets) for pages and workers
 *
 * The connections are the browser's: a WebSocket object has the number of
 * one, and says what it wants through the page's WebSocketHost
 * (page_connections.hpp). Without a host every connection fails. The open,
 * message, error and close events are fired on the page's thread, each as a
 * task, from pumpWebSockets()
 * (ScriptContext::processTimers calls it). A worker's sockets are pumped
 * with its page's.
 *
 * A realm that goes away (the page is closed or navigated, a worker ends)
 * gives its connections up: an established one is told 1001 (going away).
 */

#pragma once

#include "scripting/page_connections.hpp"
#include "scripting/script_context.hpp"

#include <cstddef>
#include <functional>
#include <memory>
#include <string>

namespace Zepra::Runtime {
class VM;
}

namespace Zepra::WebCore {

class WebSocketRealm;

/// What the bindings need from their page's ScriptContext that is not public
struct WebSocketHooks {
    /// Runs page script work as a task (run limits, errors reported, microtasks after)
    std::function<void(const std::function<void()>&, const char*)> runPageTask;
    /// Writes to the page's console (level, text)
    std::function<void(const std::string&, const std::string&)> console;
};

/**
 * @brief Defines WebSocket and CloseEvent on the page's global object. The
 * realm lives as long as the returned pointer: destroy it before the page's
 * VM. Null when the page has no VM.
 */
std::shared_ptr<WebSocketRealm> installWebSockets(ScriptContext& page, WebSocketHooks hooks);

/**
 * @brief Installs the natives in a worker of `page` (its VM is `vm`); the
 * caller then evaluates webSocketScript() in the worker. `baseUrl` gives the
 * URL relative WebSocket URLs are resolved against (the worker's script).
 * `runTask` runs worker script work as a task, or drops it once the worker
 * is ending. The realm must go before the worker's VM does, or with it.
 */
std::shared_ptr<WebSocketRealm> installWorkerWebSockets(Zepra::Runtime::VM* vm, ScriptContext& page,
                                                        std::function<std::string()> baseUrl,
                                                        std::function<void(const std::function<void()>&)> runTask);

/// The script that defines WebSocket and CloseEvent on the natives
const std::string& webSocketScript();

/// Where the connections of the page and of its workers come from, from now on
void setWebSocketHost(ScriptContext& page, WebSocketHost host);

/// Fires the events of what happened since the last call, in the page's
/// realm and in its workers'; the page's thread only. Null does nothing.
void pumpWebSockets(WebSocketRealm* realm);

/// WebSocket objects of the page and of its workers that are not closed
/// (connecting, open or closing)
size_t openWebSocketCount(const ScriptContext& page);

} // namespace Zepra::WebCore
