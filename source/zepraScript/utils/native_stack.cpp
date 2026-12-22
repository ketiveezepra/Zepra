// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#include "utils/native_stack.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace Zepra::Utils {

namespace {

constexpr uintptr_t kReserve = 768 * 1024;       // for what runs after the check: destructors, the GL driver
constexpr uintptr_t kLargestStack = 8u << 20;    // "unlimited" stacks count as this

// The address below which the stack counts as low; 0 when the bounds are unknown
uintptr_t lowMark() {
    uintptr_t low = 0, high = 0;
#ifdef _WIN32
    ULONG_PTR lowLimit = 0, highLimit = 0;
    GetCurrentThreadStackLimits(&lowLimit, &highLimit);
    low = lowLimit;
    high = highLimit;
#elif defined(__APPLE__)
    high = reinterpret_cast<uintptr_t>(pthread_get_stackaddr_np(pthread_self()));
    low = high - pthread_get_stacksize_np(pthread_self());
#elif defined(__GLIBC__)
    pthread_attr_t attributes;
    if (pthread_getattr_np(pthread_self(), &attributes) == 0) {
        void* address = nullptr;
        size_t size = 0;
        if (pthread_attr_getstack(&attributes, &address, &size) == 0) {
            low = reinterpret_cast<uintptr_t>(address);
            high = low + size;
        }
        pthread_attr_destroy(&attributes);
    }
#endif
    if (high <= low) return 0;
    if (high - low > kLargestStack) low = high - kLargestStack;
    return low + std::min<uintptr_t>(kReserve, (high - low) / 4);
}

} // namespace

bool nativeStackLow() {
    static thread_local const uintptr_t mark = lowMark();
    return reinterpret_cast<uintptr_t>(__builtin_frame_address(0)) < mark;
}

} // namespace Zepra::Utils
