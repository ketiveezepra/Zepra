// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file indexeddb_bindings.hpp
 * @brief indexedDB for pages (Indexed Database API 3.0).
 *
 * The interfaces (IDBFactory, IDBDatabase, IDBTransaction, IDBObjectStore,
 * IDBIndex, IDBCursor, IDBKeyRange, IDBRequest, ...) are written in script
 * (indexeddb_script.cpp) over the natives this file defines on the global
 * __zepraIdbBackend. The natives reach the databases of the page's origin
 * (indexeddb_store.hpp), which every page of that origin in the process
 * shares; a page without an origin (about:blank, data:) gets databases of
 * its own that are never written to disk.
 *
 * The natives take and give only text, numbers and booleans, and this side
 * keeps no script value: requests, callbacks and events live in the script.
 * The natives are reachable by page script, so each one checks what it is
 * given and touches only what the page's own origin holds.
 *
 * What another page does (it closes a connection, ends a transaction, asks
 * for a version change) reaches the script as a task of the page's event
 * loop: pumpIndexedDb() calls __zepraIdbBackend.wake.
 *
 * A page that goes away closes its connections and its unfinished
 * transactions are undone.
 */

#pragma once

#include "scripting/script_context.hpp"

#include <functional>
#include <memory>
#include <string>

namespace Zepra::WebCore {

class IndexedDbHost;

/// What indexedDB needs from its ScriptContext that is not public
struct IndexedDbPageHooks {
    /// The page's storage origin (storageOriginOf() of its URL), read when the page first uses indexedDB
    std::function<std::string()> origin;
    /// Runs page script work as a task (run limits, errors reported, microtasks after)
    std::function<void(const std::function<void()>&, const char*)> runTask;
};

/**
 * @brief Defines indexedDB and the IDB* interfaces on the page's global
 * object. The host lives as long as the returned pointer: destroy it before
 * the page's VM. Null when the page has no VM.
 */
std::shared_ptr<IndexedDbHost> installIndexedDb(ScriptContext& page, IndexedDbPageHooks hooks);

/**
 * @brief Tells the page's script, as a task, that something it may wait
 * for changed in another page. Called from the page's event loop; null
 * does nothing.
 */
void pumpIndexedDb(IndexedDbHost* host);

} // namespace Zepra::WebCore
