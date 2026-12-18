#pragma once

/**
 * @file weakref.hpp
 * @brief JavaScript WeakRef and FinalizationRegistry builtins
 */

#include "runtime/objects/function.hpp"

namespace Zepra::Builtins {

/// `new WeakRef(target)`
Runtime::Function* createWeakRefConstructor(Runtime::Object* objectPrototype);

/// `new FinalizationRegistry(cleanupCallback)`
Runtime::Function* createFinalizationRegistryConstructor(Runtime::Object* objectPrototype);

} // namespace Zepra::Builtins
