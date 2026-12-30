// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file syscall_filter.hpp
 * @brief The system calls a page process may make, as a seccomp BPF program
 */

#pragma once

#if defined(__linux__) && defined(__x86_64__)

#include <linux/filter.h>
#include <sys/types.h>

#include <vector>

namespace Zepra::PageSandbox {

/**
 * @brief The filter for process `self`.
 *
 * What is not listed is refused: with EPERM for the calls that were known
 * when the list was written, with ENOSYS for later ones, so that a newer C
 * library falls back to the older call. 32-bit and x32 calls end the process.
 */
std::vector<sock_filter> pageProcessFilter(pid_t self);

} // namespace Zepra::PageSandbox

#endif
