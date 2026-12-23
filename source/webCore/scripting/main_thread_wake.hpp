// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

/**
 * @file main_thread_wake.hpp
 * @brief Lets network threads tell the browser's main loop that results wait
 *
 * The browser sleeps between frames when nothing changes. A thread that
 * leaves work for the main thread (a fetch response, a script's source)
 * calls wakeMainThread() so the next frame comes at once. The browser
 * installs the waker (NXRender::wake); without one this does nothing.
 */

#include <atomic>

namespace Zepra::WebCore {

using MainThreadWaker = void (*)();

inline std::atomic<MainThreadWaker>& mainThreadWakerSlot() {
    static std::atomic<MainThreadWaker> waker{nullptr};
    return waker;
}

/// Installs the function wakeMainThread() calls (any thread may call it)
inline void setMainThreadWaker(MainThreadWaker waker) { mainThreadWakerSlot().store(waker); }

/// Asks for a main-loop frame soon; safe from any thread
inline void wakeMainThread() {
    if (MainThreadWaker waker = mainThreadWakerSlot().load()) waker();
}

} // namespace Zepra::WebCore
