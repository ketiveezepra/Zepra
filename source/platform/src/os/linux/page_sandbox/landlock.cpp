// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file landlock.cpp
 * @brief Landlock rule set without rules, for each kernel version
 *
 * The constants are written out because the headers of the systems we build
 * on are older than the kernels we run on.
 */

#include "landlock.hpp"

#if defined(__linux__)

#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>

namespace Zepra::PageSandbox {

namespace {

constexpr long kCreateRuleset = 444;
constexpr long kRestrictSelf = 446;
constexpr uint32_t kAskVersion = 1U << 0;
constexpr uint32_t kAllThreads = 1U << 3;   // version 8

struct Ruleset {
    uint64_t files;
    uint64_t network;   // version 4
    uint64_t scopes;    // version 6
};

// Everything the version can refuse. Handled and never allowed means refused.
Ruleset everything(int version) {
    Ruleset rules{(1ULL << 13) - 1, 0, 0};                  // execute to make-symlink
    if (version >= 2) rules.files |= 1ULL << 13;            // rename and link across folders
    if (version >= 3) rules.files |= 1ULL << 14;            // truncate
    if (version >= 4) rules.network = (1ULL << 0) | (1ULL << 1);   // TCP bind and connect
    if (version >= 5) rules.files |= 1ULL << 15;            // ioctl on devices
    if (version >= 6) rules.scopes = (1ULL << 0) | (1ULL << 1);    // abstract sockets and signals outside
    return rules;
}

} // namespace

LandlockResult refuseAllWithLandlock(bool singleThread) {
    LandlockResult result;
    const long version = syscall(kCreateRuleset, nullptr, 0UL, kAskVersion);
    if (version < 0) {
        // ENOSYS: not built in. EOPNOTSUPP: not in the kernel's list of security modules.
        if (errno == ENOSYS || errno == EOPNOTSUPP) result.state = LandlockState::Unsupported;
        else result.errorNumber = errno;
        return result;
    }
    result.version = static_cast<int>(version);

    // Older kernels take the longer structure as long as the rest is zero
    const Ruleset rules = everything(result.version);
    const long ruleset = syscall(kCreateRuleset, &rules, sizeof rules, 0U);
    if (ruleset < 0) {
        result.errorNumber = errno;
        return result;
    }
    const bool sync = result.version >= 8;
    const long restricted = syscall(kRestrictSelf, ruleset, sync ? kAllThreads : 0U);
    const int error = errno;
    close(static_cast<int>(ruleset));
    if (restricted != 0) result.errorNumber = error;
    else result.state = sync || singleThread ? LandlockState::AllThreads : LandlockState::NewThreadsOnly;
    return result;
}

} // namespace Zepra::PageSandbox

#endif
