// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file process_launcher.hpp
 * @brief Starts a page process as a fresh program and watches over it
 *
 * The program runs through a descriptor opened when the browser started, so
 * an update that replaces the file cannot give a page process of another
 * version. The new process has only the listed descriptors (0, 1 and 2 are
 * /dev/null unless listed), only the listed environment, no signal handlers
 * or ignored signals of the browser, "/" as its folder, and is killed by the
 * kernel when the browser's main thread ends.
 *
 * Linux 5.11 or later (close_range with CLOSE_RANGE_CLOEXEC); on an older
 * kernel launch() fails instead of leaking descriptors.
 */

#pragma once

#include "unique_fd.hpp"

#include <sys/types.h>

#include <chrono>
#include <optional>
#include <string>
#include <vector>

namespace Zepra::Ipc {

/// How a process ended. `known` is false when someone else collected the
/// status first; the process is gone all the same.
struct ExitStatus {
    bool known = false;
    bool signaled = false;
    int code = 0;   // the exit code, or the signal number
};

/// A started process. The destructor kills and collects it.
class ChildProcess {
public:
    ChildProcess() = default;
    ChildProcess(pid_t pid, UniqueFd pidfd) : pid_(pid), pidfd_(std::move(pidfd)) {}
    ~ChildProcess();
    ChildProcess(ChildProcess&& other) noexcept;
    ChildProcess& operator=(ChildProcess&& other) noexcept;

    pid_t pid() const { return pid_; }
    /// For poll(): readable once the process has ended
    int pidfd() const { return pidfd_.get(); }
    /// Started and not collected yet
    bool open() const { return static_cast<bool>(pidfd_); }

    /// SIGKILL. Goes through the pidfd, so it can never hit another process
    /// that got the same number.
    void kill();
    /// Collects the process if it has ended; nothing while it runs
    std::optional<ExitStatus> tryReap();
    std::optional<ExitStatus> waitFor(std::chrono::milliseconds timeout);

private:
    void abandon();

    pid_t pid_ = -1;
    UniqueFd pidfd_;
    std::optional<ExitStatus> status_;
};

/// Collects killed processes that had not ended yet when their ChildProcess
/// was destroyed. launch() and the destructor call it; the number still left.
size_t reapAbandoned();

struct LaunchOptions {
    struct Descriptor {
        int source = -1;   // in this process
        int target = -1;   // its number in the new one, 0 to 255
    };

    int program = -1;                      // from openOwnProgram() or openProgram()
    std::vector<std::string> arguments;    // argv, the program name included
    std::vector<std::string> environment;  // "NAME=value"; nothing else is set
    std::vector<Descriptor> descriptors;
};

enum class LaunchError : int {
    None = 0,
    NotMainThread,     // the kernel ties the death signal to the thread that starts the process
    BadOptions,
    Resources,         // pipe, /dev/null or the clone call
    // From here on reported by the new process before it runs the program
    DeathSignal,
    ParentGone,
    Descriptors,
    Folder,
    Exec,
};
const char* describe(LaunchError error);

struct LaunchResult {
    ChildProcess process;
    LaunchError error = LaunchError::None;
    int errorNumber = 0;   // errno of the step that failed, or 0
};

/// The running program, even when its file was replaced since. Call at startup.
UniqueFd openOwnProgram();
UniqueFd openProgram(const std::string& path);

/// "NAME=value" for each of `names` that is set here
std::vector<std::string> copyEnvironment(const std::vector<std::string>& names);

/// Returns once the program runs or was refused. Main thread only. An error of
/// None means just that: a program can still end at once, when it is damaged or
/// killed. The caller waits for its first message with a time limit and watches
/// pidfd().
[[nodiscard]] LaunchResult launch(const LaunchOptions& options);

} // namespace Zepra::Ipc
