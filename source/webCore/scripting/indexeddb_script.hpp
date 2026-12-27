// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file indexeddb_script.hpp
 * @brief Script source of the Indexed Database API objects (IDBFactory,
 *        IDBDatabase, IDBTransaction, IDBObjectStore, IDBIndex, IDBCursor,
 *        IDBKeyRange, IDBRequest, ...), written over the native backend
 *        object indexeddb_bindings.cpp passes it.
 */

#pragma once

namespace Zepra::WebCore {

/// The script that defines indexedDB and the IDB* interfaces. It reads the
/// backend from the global __zepraIdbBackend while it is evaluated;
/// evaluated once per page realm.
const char* indexedDbScript();

} // namespace Zepra::WebCore
