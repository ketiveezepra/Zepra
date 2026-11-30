// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// Compiled with -DZEPRA_FAKE_OS_NEOLYX on Linux: zepra/os/os.h must answer
// NeolyxOS (even though the compiler defines __linux__), and thread.h must
// give the single-threaded primitives. Only these headers are included here.

#include "zepra/os/os.h"
#include "zepra/os/thread.h"

#if !defined(ZEPRA_FAKE_OS_NEOLYX)
#error "build this file with -DZEPRA_FAKE_OS_NEOLYX"
#endif

static_assert(ZEPRA_OS_NEOLYX == 1, "NeolyxOS must be detected");
static_assert(ZEPRA_OS_LINUX == 0, "a NeolyxOS build must not be treated as Linux");
static_assert(ZEPRA_OS_POSIX == 0, "NeolyxOS has no POSIX layer");
static_assert(ZEPRA_SINGLE_THREAD == 1, "NeolyxOS builds are single-threaded");
static_assert(!zepra::os::threadsAvailable(), "no threads on NeolyxOS");

// thread_local must disappear: NeolyxOS has no TLS
static ZEPRA_THREAD_LOCAL int g_counter = 0;

const char* fakeNeolyxOsName() { return ZEPRA_OS_NAME; }

/// Exercises the single-thread TaskQueue; returns the order tasks ran in
int fakeNeolyxTaskOrder() {
    zepra::os::TaskQueue queue;
    int order = 0;
    zepra::os::Mutex m;
    {
        zepra::os::LockGuard<zepra::os::Mutex> lock(m);  // a no-op, must compile
    }
    bool spawned = zepra::os::spawnThread([] {});
    zepra::os::runInBackground(queue, [&] { order = order * 10 + 1; });
    queue.post([&] {
        order = order * 10 + 2;
        // Posted from inside a task: runs on the next runPending()
        queue.post([&] { order = order * 10 + 3; });
    });
    size_t first = queue.runPending();
    size_t second = queue.runPending();
    g_counter++;
    if (spawned || first != 2 || second != 1 || g_counter != 1) return -1;
    return order;
}
