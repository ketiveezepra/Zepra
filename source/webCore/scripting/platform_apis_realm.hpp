// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file platform_apis_realm.hpp
 * @brief BroadcastChannel, navigator.locks, CompressionStream and
 *        DecompressionStream, navigator.clipboard, navigator.storage,
 *        navigator.permissions and navigator.onLine for a page or a worker
 *
 * The classes are script (platformApisScript) over natives on one object,
 * __zepraPlatform. Every callback and promise stays in the script's own
 * tables, so C++ keeps no script value between tasks. What another realm
 * causes (a channel message, a granted lock) reaches the script as a task
 * of the realm's event loop, through __zepraPlatform.deliver.
 *
 * What is shared goes through the realm's PlatformHost (page_services.hpp):
 * the browser decides whose channels, locks and clipboard text these are.
 * What the realm checks itself only picks which members and errors a page
 * sees. Without a host a channel reaches nobody, and locks are refused.
 *
 * The same script replaces structuredClone with the realm-to-realm
 * serializer (binary data, Blob, { transfer }).
 *
 * A realm that goes away (the page closes or navigates, the worker ends)
 * gives up its host: its channels close and its locks are released.
 */

#pragma once

#include "scripting/clone_codec.hpp"
#include "scripting/platform_apis_hub.hpp"
#include "scripting/script_context.hpp"
#include "runtime/objects/value.hpp"   // whole, for the default arguments below

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace Zepra::WebCore {

class PlatformRealm;

/// What a page's realm needs from its ScriptContext that is not public
struct PlatformPageHooks {
    /// Runs page script work as a task (run limits, errors reported, microtasks after)
    std::function<void(const std::function<void()>&, const char*)> runTask;
    /// Whether the page has transient activation, for the text of clipboard errors
    std::function<bool()> transientActivation;
};

/**
 * @brief Defines the APIs on the page's global object. The realm lives as
 * long as the returned pointer: destroy it before the page's VM. Null when
 * the page has no VM.
 */
std::shared_ptr<PlatformRealm> installPlatformApis(ScriptContext& page, PlatformPageHooks hooks);

/**
 * @brief Installs the natives in a worker of `page` (its VM is `vm`); the
 * caller then evaluates platformApisScript() in the worker. `runTask` runs
 * worker script work as a task, or drops it once the worker is ending. The
 * realm must go before the worker's VM does, or with it.
 */
std::shared_ptr<PlatformRealm> installWorkerPlatformApis(Zepra::Runtime::VM* vm, ScriptContext& page,
                                                         std::function<void(const std::function<void()>&)> runTask);

/**
 * @brief Runs what waits for the page's realm and for its workers' realms
 * (channel messages, lock answers, online/offline), each as a task. Called
 * from the page's event loop; null does nothing.
 */
void pumpPlatformApis(PlatformRealm* realm);

/**
 * @brief The page's URL was set: navigator.locks, navigator.storage and
 * navigator.clipboard are defined when the page is a secure context and
 * removed when it is not. From here on the page is told when the browser goes
 * offline. Runs no script; null does nothing.
 */
void platformPageUrlChanged(PlatformRealm* realm);

/**
 * @brief ScriptContext::setPageServices was called: the page and its workers
 * leave the host they had, if any, and get one of the new services. Runs no
 * script; null does nothing.
 */
void platformServicesChanged(PlatformRealm* realm);

/// The script that defines the classes; evaluated once per realm, after the
/// natives are in place and after EventTarget, DOMException and the streams
const char* platformApisScript();

/// StructuredSerialize in `vm`'s realm (worker_bindings.cpp). Throws a
/// "DataCloneError" DOMException there, its message starting with `what`.
/// The objects of `transferred` are not copied: `received` has what takes
/// their places in the other realm, in the same order.
/// With `limits` (those encodeForBrowser() will hold it to) it throws as soon
/// as the value is over them, not when all of it has been copied.
ClonedRecord serializeForRealms(Zepra::Runtime::VM* vm, const Zepra::Runtime::Value& value, const std::string& what,
                                const std::vector<Zepra::Runtime::Object*>& transferred = {},
                                const CloneLimits* limits = nullptr);
/// StructuredDeserialize into `vm`'s realm; throws when a value cannot be made there
Zepra::Runtime::Value deserializeInRealm(Zepra::Runtime::VM* vm, const ClonedRecord& record,
                                         const std::vector<Zepra::Runtime::Value>& received = {});

/// The record as bytes, for what the browser keeps or hands on. Throws a
/// "DataCloneError" DOMException in `vm`'s realm when it is over the limits.
ClonedMessage encodeForBrowser(Zepra::Runtime::VM* vm, const Serialized& record, const std::string& what,
                               const CloneLimits& limits);
/// A value from bytes that are not trusted. Throws, also when they cannot be
/// read ("DataCloneError").
Zepra::Runtime::Value deserializeBytes(Zepra::Runtime::VM* vm, const ClonedMessage& bytes, const CloneLimits& limits);

} // namespace Zepra::WebCore
