// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_process_sandbox.hpp
 * @brief Locks a page process down before it gets any bytes of a page
 *
 * After enterPageProcessSandbox() the process can compute, use memory and
 * threads, and talk over the descriptors it already has. It cannot open
 * files, start programs, make or connect sockets, send descriptors, or reach
 * other processes. The list of allowed system calls is the wall; Landlock is
 * a second one behind it where the kernel has it.
 *
 * The caller first does everything that needs files: libraries, graphics,
 * tzset(), the main thread's stack bounds (the C library reads /proc for
 * them), Ipc::Channel objects.
 *
 * Linux on x86-64 only. Elsewhere the call fails, and it never pretends.
 */

#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace Zepra::PageSandbox {

/// Numbers are stable: a page process reports them to the browser
enum class Failure : int {
    None = 0,
    NotEntered = 1,             // enterPageProcessSandbox() was not called
    UnsupportedPlatform = 2,
    AlreadyEntered = 3,         // called twice, or again after a failure
    DescriptorCheck = 4,        // /proc/self/fd or maps could not be read
    UnexpectedDescriptor = 5,   // open but not listed, or opened meanwhile; detail names it
    DeviceDescriptor = 6,       // something in /dev other than /dev/null
    SocketDescriptor = 7,       // a socket that is not a connected SEQPACKET one
    DeviceMapping = 8,          // memory of a device, such as a GPU
    NoNewPrivileges = 9,
    Dumpable = 10,
    ResourceLimits = 11,
    Landlock = 12,              // the kernel has it but it could not be applied
    SeccompInstall = 13,
    ThreadNotCovered = 14,      // a running thread could not take the filter
    Verification = 15,          // everything was applied but a test call got through
    WritableFile = 16,          // a file or shared memory this process could change
};

enum class LandlockState : int {
    NotApplied = 0,
    Unsupported = 1,          // no Landlock in this kernel, or switched off
    NewThreadsOnly = 2,       // this thread and those it starts; others have only the filter
    AllThreads = 3,
};

struct State {
    Failure failure = Failure::NotEntered;
    int errorNumber = 0;      // errno of the step that failed, or 0
    std::string detail;       // for a log; may name a descriptor or a mapping
    LandlockState landlock = LandlockState::NotApplied;
    int landlockVersion = 0;

    /// Only this means that the sandbox is on. `landlock` may still be less
    /// than AllThreads; that is worth a line in the log.
    bool active() const { return failure == Failure::None; }
};

struct Options {
    /// The descriptors the page process needs. Any other open one is a
    /// failure, except 0, 1 and 2 when they are /dev/null. A listed file or
    /// shared memory must be read-only or sealed against writing; memory both
    /// sides write comes later, in a message.
    std::vector<int> descriptors;
    /// RLIMIT_NOFILE. Descriptors that are already open stay.
    size_t mostDescriptors = 64;
};

/**
 * @brief Applies the whole sandbox to every thread of this process.
 *
 * Unless the result is active(), the process must exit without reading
 * anything from the browser: some steps may be in force and others not, and
 * none can be taken back. Call it once, while other threads are idle: a file
 * that one of them opens during the call makes it fail.
 */
[[nodiscard]] State enterPageProcessSandbox(const Options& options);

const char* describe(Failure failure);
const char* describe(LandlockState state);

} // namespace Zepra::PageSandbox
