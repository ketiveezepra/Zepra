// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file deadline.hpp
 * @brief The end of a wait, for any timeout a caller may pass
 */

#pragma once

#include <chrono>

namespace Zepra::Ipc {

/// Now plus `timeout`. A timeout too long for the clock, such as
/// milliseconds::max(), means "no limit"; the plain sum would overflow into
/// the past and end the wait at once.
inline std::chrono::steady_clock::time_point deadlineAfter(std::chrono::milliseconds timeout) {
    using Clock = std::chrono::steady_clock;
    const Clock::time_point now = Clock::now();
    if (timeout <= std::chrono::milliseconds::zero()) return now;
    const auto room = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::time_point::max() - now);
    return timeout < room ? now + timeout : Clock::time_point::max();
}

} // namespace Zepra::Ipc
