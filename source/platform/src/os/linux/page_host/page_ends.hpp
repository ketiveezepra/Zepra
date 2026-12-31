// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_ends.hpp
 * @brief The browser's ends of what connects it to a page process, how one is
 *        started, and the waiting for many of them at once
 */

#pragma once

#include "process_launcher.hpp"
#include "unique_fd.hpp"

#include <chrono>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace ZepraBrowser {

struct PageEnds {
    Zepra::Ipc::UniqueFd events, rpc;    // SOCK_SEQPACKET, for a Channel each
    Zepra::Ipc::UniqueFd output;         // what the process prints; reading it never waits
    Zepra::Ipc::ChildProcess process;
    std::string error;                   // why there is no process
};

/**
 * @brief Starts this program again as a page process, each time it is called.
 *
 * Opens the program now, so call it at startup. `environment` ("NAME=value")
 * comes on top of what a page process needs of the browser's own. The result
 * is for the main thread, and waits only until the program runs.
 */
std::function<void(PageEnds&)> pageLauncher(std::vector<std::string> environment);

/// The output end, and the other one for the process
bool makeOutputPipe(Zepra::Ipc::UniqueFd& reading, Zepra::Ipc::UniqueFd& writing);

enum class OutputRead { Some, Nothing, Ended };
/// Adds what there is to `out`, up to 64 KB
OutputRead readOutput(int fd, std::string& out);

/// "Permission denied (13)", "" for 0
std::string describeErrno(int number);

struct Watch {
    int fd = -1;
    bool write = false;    // wake for room too, not only for something to read
    bool ready = false;    // set by wait(): readable, writable or ended
};

/// poll(), and a way to end it from another thread
class Waiter {
public:
    Waiter();
    /// Any thread; the next wait() returns at once when none is under way
    void wake();
    /// Until one is ready, wake(), or the time is over (none: no limit)
    void wait(std::span<Watch> watches, std::optional<std::chrono::milliseconds> timeout);

private:
    Zepra::Ipc::UniqueFd wake_;
};

} // namespace ZepraBrowser
