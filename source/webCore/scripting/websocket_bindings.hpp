// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file websocket_bindings.hpp
 * @brief The WebSocket interface (WHATWG WebSockets) for pages and workers
 *
 * Each WebSocket object has a connection on a thread of its own
 * (websocket_connection.hpp). The connection's thread only queues what
 * happened; the open, message, error and close events are fired on the
 * page's thread, each as a task, from pumpWebSockets()
 * (ScriptContext::processTimers calls it). A worker's sockets are pumped
 * with its page's.
 *
 * A realm that goes away (the page is closed or navigated, a worker ends)
 * gives its connections up: an established one is told 1001 (going away).
 */

#pragma once

#include "scripting/script_context.hpp"

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace Zepra::Runtime {
class VM;
}

namespace Zepra::WebCore {

class WebSocketRealm;

/**
 * @brief What the browser decides for a page's WebSocket connections. A
 * member left empty keeps the default named with it. All are called on the
 * page's thread.
 */
struct WebSocketPolicy {
    /// Whether the page at `pageUrl` may connect to `url` (ws: or wss:). A
    /// refused connection fails like one the network refused. Default: an
    /// https: page may not open a ws: connection, except to this machine
    /// (W3C Mixed Content).
    std::function<bool(const std::string& pageUrl, const std::string& url)> mayConnect;
    /// The Cookie header for the opening handshake to `url`. Default: NXNet's
    /// cookie jar, asked as for a request of the page at `pageUrl`.
    std::function<std::string(const std::string& url, const std::string& pageUrl)> cookiesFor;
    /// Takes the handshake response's Set-Cookie values. Default: the same jar.
    std::function<void(const std::string& url, const std::string& pageUrl, const std::vector<std::string>& setCookies)>
        storeCookies;
    /// User-Agent header. Default: the browser's.
    std::string userAgent;
};

/// What the bindings need from their page's ScriptContext that is not public
struct WebSocketHooks {
    /// Runs page script work as a task (run limits, errors reported, microtasks after)
    std::function<void(const std::function<void()>&, const char*)> runPageTask;
    /// Writes to the page's console (level, text): why a connection failed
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

/// The rules for the page's connections, and its workers', from now on
void setWebSocketPolicy(ScriptContext& page, WebSocketPolicy policy);

/// Fires the events of what happened since the last call, in the page's
/// realm and in its workers'; the page's thread only. Null does nothing.
void pumpWebSockets(WebSocketRealm* realm);

/// WebSocket objects of the page and of its workers that are not closed
/// (connecting, open or closing)
size_t openWebSocketCount(const ScriptContext& page);

} // namespace Zepra::WebCore
