// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file syscall_filter.cpp
 * @brief The allow-list and the classic BPF it becomes
 *
 * Written by hand because libseccomp is not a dependency. The program is a
 * row of blocks, one per system call: "if the number is N, run the checks of
 * N". Every block ends in a return, so jumps never leave their block.
 *
 * Arguments are compared the way the kernel reads them: only the low half of
 * an int, both halves of a pointer. A filter cannot look behind a pointer;
 * calls whose danger is there (open, connect, sendmsg) are refused whole.
 */

#include "syscall_filter.hpp"

#if defined(__linux__) && defined(__x86_64__)

#include <fcntl.h>
#include <linux/audit.h>
#include <linux/futex.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <initializer_list>

namespace Zepra::PageSandbox {

namespace {

// Newer than some C libraries we build with
constexpr uint32_t kClone3 = 435;
constexpr uint32_t kFutexWaitv = 449;
constexpr uint32_t kFutexWake = 454, kFutexWait = 455, kFutexRequeue = 456;
constexpr uint32_t kRseq = 334;
constexpr uint32_t kRseqSliceYield = 471;
constexpr uint32_t kNewestReviewed = 471;   // everything above it is answered with ENOSYS
constexpr uint32_t kX32Bit = 0x40000000;

constexpr uint32_t kLoadWord = BPF_LD | BPF_W | BPF_ABS;
constexpr uint32_t kJumpEqual = BPF_JMP | BPF_JEQ | BPF_K;
constexpr uint32_t kJumpAbove = BPF_JMP | BPF_JGT | BPF_K;
constexpr uint32_t kJumpAnyBit = BPF_JMP | BPF_JSET | BPF_K;
constexpr uint32_t kReturn = BPF_RET | BPF_K;

constexpr uint32_t lowHalf(int argument) {
    return static_cast<uint32_t>(offsetof(seccomp_data, args) + sizeof(uint64_t) * static_cast<size_t>(argument));
}
constexpr uint32_t highHalf(int argument) { return lowHalf(argument) + 4; }
constexpr uint32_t failWith(int error) { return SECCOMP_RET_ERRNO | (static_cast<uint32_t>(error) & SECCOMP_RET_DATA); }

// The checks of one system call. Each check either returns an error or goes
// on to the next; after the last one the call is allowed.
class Checks {
public:
    Checks& oneOf(int argument, std::initializer_list<uint32_t> values, int error = EPERM, uint32_t ignoredBits = 0) {
        add(kLoadWord, lowHalf(argument));
        if (ignoredBits) add(BPF_ALU | BPF_AND | BPF_K, ~ignoredBits);
        size_t left = values.size();
        for (uint32_t value : values) add(kJumpEqual, value, static_cast<uint8_t>(left--), 0);
        add(kReturn, failWith(error));
        return *this;
    }
    Checks& onlyBits(int argument, uint32_t bits) {
        add(kLoadWord, lowHalf(argument));
        add(kJumpAnyBit, ~bits, 0, 1);
        add(kReturn, failWith(EPERM));
        return *this;
    }
    Checks& atMost(int argument, uint32_t value, int error) {
        add(kLoadWord, lowHalf(argument));
        add(kJumpAbove, value, 0, 1);
        add(kReturn, failWith(error));
        return *this;
    }
    Checks& isNull(int argument) {
        for (uint32_t half : {lowHalf(argument), highHalf(argument)}) {
            add(kLoadWord, half);
            add(kJumpEqual, 0, 1, 0);
            add(kReturn, failWith(EPERM));
        }
        return *this;
    }
    // When the argument has this value, `then` decides alone
    Checks& when(int argument, uint32_t value, Checks then) {
        const std::vector<sock_filter> block = then.finish();
        add(kLoadWord, lowHalf(argument));
        add(kJumpEqual, value, 0, static_cast<uint8_t>(block.size()));
        code_.insert(code_.end(), block.begin(), block.end());
        return *this;
    }
    std::vector<sock_filter> finish() {
        add(kReturn, SECCOMP_RET_ALLOW);
        return code_;
    }

private:
    void add(uint32_t operation, uint32_t value, uint8_t ifTrue = 0, uint8_t ifFalse = 0) {
        code_.push_back({static_cast<uint16_t>(operation), ifTrue, ifFalse, value});
    }
    std::vector<sock_filter> code_;
};

class Filter {
public:
    Filter() {
        add(kLoadWord, offsetof(seccomp_data, arch));
        add(kJumpEqual, AUDIT_ARCH_X86_64, 1, 0);
        add(kReturn, SECCOMP_RET_KILL_PROCESS);
        add(kLoadWord, offsetof(seccomp_data, nr));
        add(kJumpAnyBit, kX32Bit, 0, 1);
        add(kReturn, SECCOMP_RET_KILL_PROCESS);
    }
    void allow(uint32_t call, Checks checks = {}) { block(call, checks.finish()); }
    void allowAll(std::initializer_list<uint32_t> calls) {
        for (uint32_t call : calls) allow(call);
    }
    void missing(uint32_t call) {
        block(call, {{static_cast<uint16_t>(kReturn), 0, 0, failWith(ENOSYS)}});
    }
    std::vector<sock_filter> finish() {
        add(kJumpAbove, kNewestReviewed, 0, 1);
        add(kReturn, failWith(ENOSYS));
        add(kReturn, failWith(EPERM));
        return std::move(code_);
    }

private:
    void add(uint32_t operation, uint32_t value, uint8_t ifTrue = 0, uint8_t ifFalse = 0) {
        code_.push_back({static_cast<uint16_t>(operation), ifTrue, ifFalse, value});
    }
    // The accumulator still holds the number after a block that did not match
    void block(uint32_t call, const std::vector<sock_filter>& body) {
        add(kJumpEqual, call, 0, static_cast<uint8_t>(body.size()));
        code_.insert(code_.end(), body.begin(), body.end());
    }
    std::vector<sock_filter> code_;
};

} // namespace

std::vector<sock_filter> pageProcessFilter(pid_t self) {
    const auto me = static_cast<uint32_t>(self);
    Filter filter;

    // --- Threads and locks ---------------------------------------------------
    // Without the PI operations, which only priority-inheriting mutexes use
    filter.allow(SYS_futex, Checks().oneOf(1, {FUTEX_WAIT, FUTEX_WAKE, FUTEX_REQUEUE, FUTEX_CMP_REQUEUE, FUTEX_WAKE_OP,
                                               FUTEX_WAIT_BITSET, FUTEX_WAKE_BITSET},
                                           ENOSYS, FUTEX_PRIVATE_FLAG | FUTEX_CLOCK_REALTIME));
    // Exactly what pthread_create() asks for: no new process, no namespace.
    // clone3() passes its flags behind a pointer, so it does not exist here;
    // EPERM instead of ENOSYS would make pthread_create() fail.
    filter.allow(SYS_clone, Checks().oneOf(0, {CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD |
                                               CLONE_SYSVSEM | CLONE_SETTLS | CLONE_PARENT_SETTID |
                                               CLONE_CHILD_CLEARTID}));
    filter.missing(kClone3);
    for (uint32_t call : {kFutexWaitv, kFutexWake, kFutexWait, kFutexRequeue, kRseqSliceYield}) filter.missing(call);
    filter.allowAll({SYS_set_robust_list, kRseq, SYS_sched_yield, SYS_gettid, SYS_exit, SYS_exit_group});
    // pthread_getattr_np() asks for the thread's own number, which a filter
    // cannot know. It takes ENOSYS for "no answer" but fails on EPERM, and
    // the script engine's stack guard would switch off.
    filter.allow(SYS_sched_getaffinity, Checks().oneOf(0, {0, me}, ENOSYS));

    // --- Memory --------------------------------------------------------------
    // Executable memory is allowed: software GL compiles its shaders
    filter.allowAll({SYS_munmap, SYS_mprotect, SYS_mremap, SYS_brk});
    filter.allow(SYS_mmap, Checks().onlyBits(3, MAP_SHARED | MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS | MAP_32BIT |
                                                    MAP_DENYWRITE | MAP_NORESERVE | MAP_POPULATE | MAP_STACK |
                                                    MAP_FIXED_NOREPLACE));
    // 0-4 normal to dontneed, 8 free, 14-19 huge pages, dump and fork rules,
    // 20-23 cold, pageout and populate, 25 collapse, 102-103 guard pages (stacks)
    filter.allow(SYS_madvise,
                 Checks().oneOf(2, {0, 1, 2, 3, 4, 8, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 25, 102, 103}, EINVAL));

    // --- Descriptors the process already has ---------------------------------
    filter.allowAll({SYS_read, SYS_write, SYS_readv, SYS_writev, SYS_pread64, SYS_pwrite64, SYS_lseek, SYS_close,
                     SYS_fstat, SYS_dup, SYS_poll, SYS_ppoll, SYS_eventfd2, SYS_shutdown});
    // Not F_SETOWN or F_SETSIG, which make the kernel signal other processes,
    // and not O_ASYNC, which turns them on
    filter.allow(SYS_fcntl,
                 Checks()
                     .when(1, F_SETFL, Checks().onlyBits(2, O_ACCMODE | O_NONBLOCK | O_APPEND | 0100000 /* O_LARGEFILE */))
                     .oneOf(1, {F_DUPFD, F_DUPFD_CLOEXEC, F_GETFD, F_SETFD, F_GETFL, F_GET_SEALS}));
    // sendto() without an address, so only to the connected peer. sendmsg()
    // is refused because it could send descriptors. MSG_OOB is left out: that
    // code of AF_UNIX had exploitable bugs.
    filter.allow(SYS_sendto, Checks().onlyBits(3, MSG_DONTWAIT | MSG_NOSIGNAL | MSG_EOR).isNull(4).oneOf(5, {0}));
    filter.allow(SYS_recvfrom, Checks().onlyBits(3, MSG_DONTWAIT | MSG_PEEK | MSG_TRUNC | MSG_WAITALL));
    filter.allow(SYS_recvmsg, Checks().onlyBits(2, MSG_DONTWAIT | MSG_PEEK | MSG_TRUNC | MSG_CMSG_CLOEXEC));

    // --- Signals, to this process only ---------------------------------------
    filter.allowAll({SYS_rt_sigaction, SYS_rt_sigprocmask, SYS_rt_sigreturn, SYS_sigaltstack, SYS_restart_syscall});
    filter.allow(SYS_tgkill, Checks().oneOf(0, {me}));

    // --- Time ----------------------------------------------------------------
    // Clock numbers above 11 are negative: the CPU clocks of other processes
    // and clock devices
    filter.allowAll({SYS_nanosleep, SYS_gettimeofday, SYS_time});
    for (uint32_t call : {SYS_clock_gettime, SYS_clock_getres, SYS_clock_nanosleep})
        filter.allow(call, Checks().atMost(0, 11, EINVAL));

    // --- Facts about this process and machine --------------------------------
    filter.allowAll({SYS_getpid, SYS_getuid, SYS_geteuid, SYS_getgid, SYS_getegid, SYS_getrandom, SYS_uname,
                     SYS_sysinfo, SYS_getcpu});
    // Reading limits, never setting them
    filter.allow(SYS_prlimit64, Checks().oneOf(0, {0, me}).isNull(2));
    filter.allow(SYS_getrusage, Checks().oneOf(0, {static_cast<uint32_t>(RUSAGE_SELF), static_cast<uint32_t>(RUSAGE_THREAD)}));
    filter.allow(SYS_prctl, Checks().oneOf(0, {PR_SET_NAME, PR_GET_NAME, 0x53564d41 /* PR_SET_VMA, names memory */,
                                               PR_GET_DUMPABLE, PR_GET_NO_NEW_PRIVS}));

    return filter.finish();
}

} // namespace Zepra::PageSandbox

#endif
