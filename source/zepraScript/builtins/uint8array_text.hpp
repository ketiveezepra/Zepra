// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

/**
 * @file uint8array_text.hpp
 * @brief Uint8Array to and from base64 and hex (ECMA-262 23.3)
 */

#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"

namespace Zepra::Builtins {

/** Adds fromBase64 and fromHex to the Uint8Array constructor, toBase64, toHex, setFromBase64 and setFromHex to its prototype. */
void installUint8ArrayText(Runtime::Function* constructor, Runtime::Object* prototype);

} // namespace Zepra::Builtins
