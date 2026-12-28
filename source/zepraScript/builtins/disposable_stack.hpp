#pragma once

// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file disposable_stack.hpp
 * @brief DisposableStack and AsyncDisposableStack (ECMAScript Explicit
 * Resource Management): a list of resources released together, last first
 */

#include "runtime/objects/function.hpp"

namespace Zepra::Builtins {

/// DisposableStack, or AsyncDisposableStack for `async`. `suppressedError` is
/// the constructor of the error that joins two failed releases.
Runtime::Function* createDisposableStackConstructor(bool async, Runtime::Function* suppressedError);

/// %AsyncIteratorPrototype%[Symbol.asyncDispose]: closes the iterator with return()
void defineAsyncIteratorDispose(Runtime::Object* prototype);

} // namespace Zepra::Builtins
