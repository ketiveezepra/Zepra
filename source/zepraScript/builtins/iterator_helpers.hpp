// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

/**
 * @file iterator_helpers.hpp
 * @brief The Iterator global and the methods of Iterator.prototype (ECMA-262 27.1)
 *
 * map, filter, take, drop, flatMap, chunks and windows give a lazy iterator
 * helper object; reduce, toArray, forEach, some, every, find, includes and
 * join run the iterator to an answer. Statics: from, concat, zip, zipKeyed.
 */

#include "runtime/objects/function.hpp"
#include "runtime/objects/object.hpp"
#include <functional>

namespace Zepra::Runtime { class VM; }

namespace Zepra::Builtins {

/** Fills the VM's %IteratorPrototype% and gives the Iterator constructor, whose `prototype` it is. */
Runtime::Function* createIteratorConstructor(Runtime::VM& vm);

/**
 * Calls `each` with every value of `iterable` as the iterator protocol says
 * (GetIterator, IteratorStepValue), and closes the iterator when `each` throws.
 * Unlike VM::forOf it takes no array-likes and sees an array's own [Symbol.iterator].
 */
void forEachValue(Runtime::VM& vm, const Runtime::Value& iterable,
                  const std::function<void(const Runtime::Value&)>& each);

} // namespace Zepra::Builtins
