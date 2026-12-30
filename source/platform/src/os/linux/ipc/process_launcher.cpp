// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file process_launcher.cpp
 * @brief clone, set up, execveat, and collecting what ended
 */

#include "process_launcher.hpp"

#include "deadline.hpp"

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <mutex>

namespace Zepra::Ipc {

namespace {

constexpr int kMostTarget = 255;
constexpr auto kPidfdWait = static_cast<idtype_t>(3);   // P_PIDFD
constexpr unsigned kCloseRangeCloexec = 1U << 2;
#ifdef SYS_close_range
constexpr long kCloseRange = SYS_close_range;
#else
constexpr long kCloseRange = 436;
#endif

// What the new process tells the browser when it could not run the program
struct Failure {
    int error;
    int number;
};

// Everything the new process needs, made before the clone: another thread may
// hold a lock of the C library at that moment, and nobody would ever open it
// in the new process. So that one may only make plain system calls.
struct Plan {
    pid_t browser;
    int program;
    int report;
    char* const* arguments;
    char* const* environment;
    const LaunchOptions::Descriptor* descriptors;
    int* moved;   // room for one number per descriptor
    size_t count;
    int firstFree;   // above every target
};

[[noreturn]] void giveUp(int report, LaunchError error, int number) {
    const Failure failure{static_cast<int>(error), number};
    while (write(report, &failure, sizeof failure) < 0 && errno == EINTR) {}
    _exit(127);
}

[[noreturn]] void runProgram(const Plan& plan) {
    int report = plan.report;

    // The browser may have ended between the clone and prctl(); then the
    // signal never comes, but the parent is already another process
    if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) != 0) giveUp(report, LaunchError::DeathSignal, errno);
    if (getppid() != plan.browser) giveUp(report, LaunchError::ParentGone, 0);

    // No terminal: it could be used to type into the user's shell
    setsid();

    // exec resets handlers but keeps ignored signals ignored. All signals are
    // blocked here, so no handler of the browser runs in this process.
    // The bare call: sigaction() in glibc 2.41 and later takes a lock for
    // SIGABRT, which a fork() in another thread may have held at the clone.
    alignas(8) const char standard[64] = {};   // the kernel's structure, all zero: SIG_DFL
    for (int number = 1; number < NSIG; ++number) syscall(SYS_rt_sigaction, number, standard, nullptr, size_t{NSIG / 8});
    const rlimit none{0, 0};
    setrlimit(RLIMIT_CORE, &none);
    umask(077);
    if (chdir("/") != 0) giveUp(report, LaunchError::Folder, errno);

    // First everything above the targets, so that no target overwrites a
    // source; then every descriptor closes at exec; then the targets, which
    // dup2() leaves open
    const int highReport = fcntl(report, F_DUPFD_CLOEXEC, plan.firstFree);
    if (highReport < 0) giveUp(report, LaunchError::Descriptors, errno);
    report = highReport;
    const int program = fcntl(plan.program, F_DUPFD_CLOEXEC, plan.firstFree);
    if (program < 0) giveUp(report, LaunchError::Descriptors, errno);
    for (size_t i = 0; i < plan.count; ++i) {
        plan.moved[i] = fcntl(plan.descriptors[i].source, F_DUPFD_CLOEXEC, plan.firstFree);
        if (plan.moved[i] < 0) giveUp(report, LaunchError::Descriptors, errno);
    }
    if (syscall(kCloseRange, 0U, ~0U, kCloseRangeCloexec) != 0) giveUp(report, LaunchError::Descriptors, errno);
    for (size_t i = 0; i < plan.count; ++i)
        if (dup2(plan.moved[i], plan.descriptors[i].target) < 0) giveUp(report, LaunchError::Descriptors, errno);

    sigset_t nothing;
    sigemptyset(&nothing);
    sigprocmask(SIG_SETMASK, &nothing, nullptr);
    syscall(SYS_execveat, program, "", plan.arguments, plan.environment, AT_EMPTY_PATH);
    giveUp(report, LaunchError::Exec, errno);
}

bool hasNul(const std::vector<std::string>& texts) {
    return std::any_of(texts.begin(), texts.end(),
                       [](const std::string& text) { return text.find('\0') != std::string::npos; });
}

bool areValid(const LaunchOptions& options) {
    if (options.program < 0 || options.arguments.empty()) return false;
    if (hasNul(options.arguments) || hasNul(options.environment)) return false;
    std::vector<int> targets;
    for (const LaunchOptions::Descriptor& one : options.descriptors) {
        if (one.source < 0 || one.target < 0 || one.target > kMostTarget) return false;
        targets.push_back(one.target);
    }
    std::sort(targets.begin(), targets.end());
    return std::adjacent_find(targets.begin(), targets.end()) == targets.end();
}

std::vector<char*> pointersTo(const std::vector<std::string>& texts) {
    std::vector<char*> pointers;
    for (const std::string& text : texts) pointers.push_back(const_cast<char*>(text.c_str()));
    pointers.push_back(nullptr);
    return pointers;
}

// Killed processes the kernel had not ended yet. Never destroyed: threads may
// still use it while the browser exits.
struct Abandoned {
    std::mutex mutex;
    std::vector<UniqueFd> pidfds;
};
Abandoned& abandoned() {
    static Abandoned* const list = new Abandoned;
    return *list;
}

// Nothing while the process still runs
std::optional<ExitStatus> collect(int pidfd, bool wait) {
    siginfo_t info{};
    int result;
    do {
        info.si_pid = 0;
        result = waitid(kPidfdWait, static_cast<id_t>(pidfd), &info, WEXITED | (wait ? 0 : WNOHANG));
    } while (result != 0 && errno == EINTR);
    if (result != 0) return ExitStatus{};   // ECHILD: SIGCHLD is ignored or another wait took it
    if (info.si_pid == 0) return std::nullopt;
    return ExitStatus{true, info.si_code != CLD_EXITED, info.si_status};
}

} // namespace

const char* describe(LaunchError error) {
    switch (error) {
        case LaunchError::None: return "no error";
        case LaunchError::NotMainThread: return "not called from the main thread";
        case LaunchError::BadOptions: return "invalid launch options";
        case LaunchError::Resources: return "could not create the process";
        case LaunchError::DeathSignal: return "could not set the parent-death signal";
        case LaunchError::ParentGone: return "the browser ended while the process started";
        case LaunchError::Descriptors: return "could not set up the descriptors";
        case LaunchError::Folder: return "could not change to the root folder";
        case LaunchError::Exec: return "could not run the program";
    }
    return "unknown error";
}

// ---------------------------------------------------------------------------
// Launching
// ---------------------------------------------------------------------------

UniqueFd openProgram(const std::string& path) { return UniqueFd(::open(path.c_str(), O_PATH | O_CLOEXEC)); }

UniqueFd openOwnProgram() { return openProgram("/proc/self/exe"); }

std::vector<std::string> copyEnvironment(const std::vector<std::string>& names) {
    std::vector<std::string> copied;
    for (const std::string& name : names)
        if (const char* value = std::getenv(name.c_str())) copied.push_back(name + "=" + value);
    return copied;
}

LaunchResult launch(const LaunchOptions& options) {
    LaunchResult result;
    const auto failed = [&](LaunchError error, int number) {
        result.error = error;
        result.errorNumber = number;
        return std::move(result);
    };
    if (syscall(SYS_gettid) != getpid()) return failed(LaunchError::NotMainThread, 0);
    if (!areValid(options)) return failed(LaunchError::BadOptions, 0);
    reapAbandoned();

    const UniqueFd null(::open("/dev/null", O_RDWR | O_CLOEXEC));
    int ends[2];
    if (!null || pipe2(ends, O_CLOEXEC | O_NONBLOCK) != 0) return failed(LaunchError::Resources, errno);
    const UniqueFd reading(ends[0]);
    const UniqueFd writing(ends[1]);

    // A missing 0, 1 or 2 would later be some other file, and a stray print
    // would go into it
    std::vector<LaunchOptions::Descriptor> descriptors = options.descriptors;
    for (int standard = 0; standard <= 2; ++standard) {
        const bool listed = std::any_of(options.descriptors.begin(), options.descriptors.end(),
                                        [&](const auto& one) { return one.target == standard; });
        if (!listed) descriptors.push_back({null.get(), standard});
    }
    int highest = 0;
    for (const LaunchOptions::Descriptor& one : descriptors) highest = std::max(highest, one.target);
    std::vector<int> moved(descriptors.size(), -1);
    const std::vector<char*> arguments = pointersTo(options.arguments);
    const std::vector<char*> environment = pointersTo(options.environment);
    const Plan plan{getpid(),           options.program,    writing.get(), arguments.data(),  environment.data(),
                    descriptors.data(), moved.data(),       descriptors.size(), highest + 1};

    sigset_t all, before;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &before);
    // The raw call, not fork(): it gives the pidfd in the same step, and no
    // library's fork handler runs in either process. CLONE_VFORK makes the
    // kernel hold this thread until the new process runs the program or ends;
    // it still has its own copy of the memory.
    int pidfd = -1;
    const long pid =
        syscall(SYS_clone, static_cast<unsigned long>(CLONE_PIDFD | CLONE_VFORK | SIGCHLD), nullptr, &pidfd, nullptr, 0UL);
    if (pid == 0) runProgram(plan);
    const int cloneError = errno;
    pthread_sigmask(SIG_SETMASK, &before, nullptr);
    if (pid < 0) return failed(LaunchError::Resources, cloneError);
    result.process = ChildProcess(static_cast<pid_t>(pid), UniqueFd(pidfd));

    // A failure is in the pipe by now. Do not wait for its end: a fork() in
    // another thread may have copied the writing side and keep it for long.
    Failure failure{};
    ssize_t size;
    do size = read(reading.get(), &failure, sizeof failure);
    while (size < 0 && errno == EINTR);
    if (size <= 0) return result;
    collect(result.process.pidfd(), true);
    result.process = ChildProcess();
    if (size != sizeof failure) return failed(LaunchError::Resources, 0);
    return failed(static_cast<LaunchError>(failure.error), failure.number);
}

// ---------------------------------------------------------------------------
// The started process
// ---------------------------------------------------------------------------

ChildProcess::ChildProcess(ChildProcess&& other) noexcept
    : pid_(std::exchange(other.pid_, -1)), pidfd_(std::move(other.pidfd_)), status_(std::exchange(other.status_, {})) {}

ChildProcess& ChildProcess::operator=(ChildProcess&& other) noexcept {
    if (this != &other) {
        abandon();
        pid_ = std::exchange(other.pid_, -1);
        pidfd_ = std::move(other.pidfd_);
        status_ = std::exchange(other.status_, {});
    }
    return *this;
}

ChildProcess::~ChildProcess() { abandon(); }

void ChildProcess::kill() {
    if (pidfd_) syscall(SYS_pidfd_send_signal, pidfd_.get(), SIGKILL, nullptr, 0U);
}

std::optional<ExitStatus> ChildProcess::tryReap() {
    if (!status_ && pidfd_) {
        status_ = collect(pidfd_.get(), false);
        if (status_) pidfd_.reset();
    }
    return status_;
}

std::optional<ExitStatus> ChildProcess::waitFor(std::chrono::milliseconds timeout) {
    using Clock = std::chrono::steady_clock;
    const Clock::time_point end = deadlineAfter(timeout);
    while (!tryReap() && pidfd_) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - Clock::now()).count();
        if (left <= 0) break;
        pollfd wait{pidfd_.get(), POLLIN, 0};
        ::poll(&wait, 1, static_cast<int>(std::min<long long>(left, 60'000)));
    }
    return status_;
}

void ChildProcess::abandon() {
    if (!pidfd_) return;
    kill();
    if (!waitFor(std::chrono::milliseconds(50))) {
        // Busy in the kernel. The browser must not wait for that, and must
        // not forget the process either.
        std::lock_guard lock(abandoned().mutex);
        abandoned().pidfds.push_back(std::move(pidfd_));
    }
    reapAbandoned();
}

size_t reapAbandoned() {
    std::lock_guard lock(abandoned().mutex);
    std::vector<UniqueFd>& pidfds = abandoned().pidfds;
    std::erase_if(pidfds, [](const UniqueFd& pidfd) { return collect(pidfd.get(), false).has_value(); });
    return pidfds.size();
}

} // namespace Zepra::Ipc
