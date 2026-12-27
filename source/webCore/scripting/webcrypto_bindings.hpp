// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file webcrypto_bindings.hpp
 * @brief crypto.subtle (W3C Web Cryptography API) for a page or a worker:
 *        SubtleCrypto, CryptoKey and the natives behind them
 *
 * SubtleCrypto and CryptoKey are script (webCryptoScript) over a few
 * natives. The script converts the arguments as WebIDL asks and normalizes
 * the algorithms; a native copies the input bytes, runs the operation
 * (scripting/webcrypto_algorithms.hpp) and makes the result. Every check of
 * a key's usages, type and extractability is made in C++ against the key
 * itself, so script that reaches the natives directly gains nothing.
 *
 * A CryptoKey is a script object that owns its key in C++. The key's bytes
 * leave it only through exportKey and wrapKey, which refuse a key that is
 * not extractable.
 *
 * Operations run during the call and their promise is settled before it
 * returns, except the slow ones: RSA key generation and PBKDF2 run on a
 * worker thread that sees no script value, and the script asks for their
 * result from timer tasks of its own realm. C++ keeps no script value
 * between tasks. A realm that goes away abandons what it still waits for.
 *
 * crypto.subtle is undefined unless the page is a secure context.
 */

#pragma once

#include "scripting/script_context.hpp"

namespace Zepra::WebCore {

/// Defines crypto.subtle, SubtleCrypto and CryptoKey on the page's global
/// object (after `crypto` itself). Does nothing for a page without a VM.
void installWebCrypto(ScriptContext& page);

/**
 * @brief Installs the natives in a worker of `page` (its VM is `vm`); the
 * caller then evaluates webCryptoScript() in the worker. The worker is a
 * secure context when its page is one as the worker starts.
 */
void installWorkerWebCrypto(Zepra::Runtime::VM* vm, const ScriptContext& page);

/// The script that defines SubtleCrypto and CryptoKey; evaluated once per
/// realm, after the natives are in place and after `crypto`
const char* webCryptoScript();

} // namespace Zepra::WebCore
