// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file landlock.hpp
 * @brief Landlock with no allowed path, port or outside process
 */

#pragma once

#include "page_process_sandbox.hpp"

namespace Zepra::PageSandbox {

struct LandlockResult {
    LandlockState state = LandlockState::NotApplied;   // stays so when a step failed
    int version = 0;
    int errorNumber = 0;
};

/// Needs no_new_privs. `singleThread` says that no other thread runs, so
/// that the calling thread is all of them on kernels without thread sync.
LandlockResult refuseAllWithLandlock(bool singleThread);

} // namespace Zepra::PageSandbox
