// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#pragma once

#include <cstdint>

namespace zepra::os {

/// Milliseconds from an arbitrary fixed point (NeolyxOS: since boot)
uint64_t monotonicMs();
/// NeolyxOS only counts milliseconds: there this is monotonicMs() * 1e6
uint64_t monotonicNs();
/// Seconds since 1970-01-01 UTC
int64_t unixSeconds();
void sleepMs(uint32_t ms);

} // namespace zepra::os
