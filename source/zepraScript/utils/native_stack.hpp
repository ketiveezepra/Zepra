// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

namespace Zepra::Utils {

/// Whether this thread's C++ stack is nearly used up. Native code that recurses
/// as deep as a page's data or source goes (JSON.parse, Array.prototype.join,
/// the compiler, ...) asks before each level and throws a RangeError when it is:
/// overflowing the stack would take the whole browser down.
bool nativeStackLow();

} // namespace Zepra::Utils
