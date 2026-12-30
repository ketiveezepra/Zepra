// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file worker_bindings.hpp
 * @brief Dedicated workers: new Worker(url, { type, name })
 *
 * Each worker gets a ZepraScript VM of its own with a worker global scope
 * (self, postMessage, onmessage, importScripts, close, timers, console,
 * fetch, XMLHttpRequest, location, navigator, TextEncoder/TextDecoder, URL,
 * Blob, ...). Messages cross between the page and its workers as structured
 * clones and are delivered as tasks, never inside the postMessage call; the
 * ports and ArrayBuffers of a transfer list move with them (message_ports.hpp).
 *
 * The worker VMs run on the page's thread, driven by its event loop (a
 * timer of the page's ScriptContext pumps them): ZepraScript keeps state
 * that is shared by every VM of the process (built-in prototypes created on
 * first use in function-local statics, a non-atomic shape counter, the GC
 * write barrier's global state), so two VMs must not run at the same time
 * on two threads. A worker therefore gives a page concurrency in the
 * JavaScript sense (its own realm, its own event loop, asynchronous
 * messages), not parallelism.
 */

#pragma once

#include "scripting/script_context.hpp"

#include <functional>
#include <memory>
#include <string>

namespace Zepra::WebCore {

class WorkerHost;

/// What the workers need from their page's ScriptContext that is not public
struct WorkerHostHooks {
    /// The page's script fetcher (importScripts)
    std::function<ScriptFetcher()> scriptFetcher;
    /// The one for the script a worker is made from
    std::function<ScriptFetcher()> workerScriptFetcher;
    /// The one for what workers import
    std::function<ScriptFetcher()> moduleFetcher;
    /// The page's fetch handler (fetch() and XMLHttpRequest in workers)
    std::function<FetchHandler()> fetchHandler;
    /// Runs page script work as a task (run limits, errors reported, microtasks after)
    std::function<void(const std::function<void()>&, const char*)> runPageTask;
    /// The page's console (workers' console output and their uncaught errors)
    std::function<void(ConsoleMessage)> console;
};

/**
 * @brief Defines Worker on the page's global object. The host lives as long
 * as the returned pointer: destroy it before the page's VM.
 */
std::shared_ptr<WorkerHost> installWorkers(ScriptContext& page, WorkerHostHooks hooks);

/// What a blob: URL made in `vm` or a data: URL holds; false for any other
/// URL, a revoked blob: URL or malformed data
bool readInMemoryUrl(Zepra::Runtime::VM* vm, const std::string& url, std::string& body, std::string& mediaType);

} // namespace Zepra::WebCore
