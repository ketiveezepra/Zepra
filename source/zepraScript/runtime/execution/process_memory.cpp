// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file process_memory.cpp
 * @brief Resident memory of the current process (for ResourceMonitor)
 */

#include "runtime/execution/Sandbox.h"

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <psapi.h>
#elif defined(__APPLE__)
#  include <mach/mach.h>
#elif defined(__linux__)
#  include <atomic>
#  include <cstdio>
#  include <sys/resource.h>
#  include <unistd.h>
#endif

namespace Zepra::Runtime {

#if defined(__linux__)
namespace {
std::atomic<int> g_statm{-1};
}

void setResidentMemoryFile(int descriptor) { g_statm = descriptor; }
#else
void setResidentMemoryFile(int) {}
#endif

size_t processResidentBytes() {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS pmc;
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        return pmc.WorkingSetSize;
    }
    return 0;
#elif defined(__APPLE__)
    mach_task_basic_info_data_t info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                  reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS) {
        return static_cast<size_t>(info.resident_size);
    }
    return 0;
#elif defined(__linux__)
    unsigned long totalPages = 0;
    unsigned long residentPages = 0;
    int fields = 0;
    if (const int statm = g_statm; statm >= 0) {
        char text[128];
        const ssize_t size = pread(statm, text, sizeof text - 1, 0);
        text[size > 0 ? size : 0] = '\0';
        fields = std::sscanf(text, "%lu %lu", &totalPages, &residentPages);
    } else if (std::FILE* f = std::fopen("/proc/self/statm", "r")) {
        fields = std::fscanf(f, "%lu %lu", &totalPages, &residentPages);
        std::fclose(f);
    }
    if (fields == 2) return residentPages * static_cast<size_t>(sysconf(_SC_PAGESIZE));
    // The most it ever used, and at first the most of the process that started
    // it: too high, but 0 would switch the limits off
    rusage usage{};
    return getrusage(RUSAGE_SELF, &usage) == 0 ? static_cast<size_t>(usage.ru_maxrss) * 1024 : 0;
#else
    return 0;
#endif
}

} // namespace Zepra::Runtime
