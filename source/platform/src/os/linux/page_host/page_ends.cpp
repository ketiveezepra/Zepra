// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_ends.cpp
 * @brief Sockets, the output pipe, the start of the program, and poll()
 */

#include "page_ends.hpp"

#include "channel.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <memory>
#include <system_error>
#include <utility>

namespace ZepraBrowser {

using Zepra::Ipc::UniqueFd;

namespace {

// Where page_start.hpp expects them
constexpr int kEventsDescriptor = 3, kRpcDescriptor = 4;

} // namespace

std::string describeErrno(int number) {
    if (number == 0) return {};
    return std::generic_category().message(number) + " (" + std::to_string(number) + ")";
}

bool makeOutputPipe(UniqueFd& reading, UniqueFd& writing) {
    int ends[2];
    if (::pipe2(ends, O_CLOEXEC) != 0) return false;
    reading.reset(ends[0]);
    writing.reset(ends[1]);
    return ::fcntl(ends[0], F_SETFL, O_NONBLOCK) == 0;
}

std::function<void(PageEnds&)> pageLauncher(std::vector<std::string> environment) {
    // Fonts and their settings, the language, and what the user forces on pages
    for (std::string& entry : Zepra::Ipc::copyEnvironment(
             {"HOME", "XDG_DATA_DIRS", "XDG_DATA_HOME", "XDG_CONFIG_HOME", "XDG_CACHE_HOME", "FONTCONFIG_FILE",
              "FONTCONFIG_PATH", "LANG", "LC_ALL", "LC_MESSAGES", "NXMEDIA_NO_AVCODEC", "ZEPRA_COLOR_SCHEME",
              "ZEPRA_REDUCED_MOTION", "ZEPRA_FORCED_COLORS", "ZEPRA_CONTRAST"}))
        environment.push_back(std::move(entry));
    auto program = std::make_shared<UniqueFd>(Zepra::Ipc::openOwnProgram());
    return [program, environment = std::move(environment)](PageEnds& ends) {
        UniqueFd pageEvents, pageRpc, pageOutput;
        if (!Zepra::Ipc::Channel::makePair(ends.events, pageEvents) || !Zepra::Ipc::Channel::makePair(ends.rpc, pageRpc) ||
            !makeOutputPipe(ends.output, pageOutput)) {
            ends.error = "no sockets: " + describeErrno(errno);
            return;
        }
        Zepra::Ipc::LaunchOptions options;
        options.program = program->get();
        options.arguments = {"zepra_browser", "--page-process"};
        options.environment = environment;
        // A pipe and not our own output, which may be a file the page could write to
        options.descriptors = {{pageOutput.get(), 1}, {pageOutput.get(), 2},
                               {pageEvents.get(), kEventsDescriptor}, {pageRpc.get(), kRpcDescriptor}};
        Zepra::Ipc::LaunchResult result = Zepra::Ipc::launch(options);
        if (result.error == Zepra::Ipc::LaunchError::None) {
            ends.process = std::move(result.process);
            return;
        }
        ends.error = Zepra::Ipc::describe(result.error);
        if (result.errorNumber != 0) ends.error += ": " + describeErrno(result.errorNumber);
    };
}

OutputRead readOutput(int fd, std::string& out) {
    char bytes[4096];
    for (int i = 0; i < 16; ++i) {
        const ssize_t got = ::read(fd, bytes, sizeof bytes);
        if (got > 0) {
            out.append(bytes, static_cast<size_t>(got));
        } else if (got == 0) {
            return OutputRead::Ended;
        } else if (errno != EINTR) {
            if (errno != EAGAIN) return OutputRead::Ended;
            return i == 0 ? OutputRead::Nothing : OutputRead::Some;
        }
    }
    return OutputRead::Some;
}

Waiter::Waiter() : wake_(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {}

void Waiter::wake() {
    const uint64_t one = 1;
    // (EAGAIN: it is awake already)
    while (::write(wake_.get(), &one, sizeof one) < 0 && errno == EINTR) {}
}

void Waiter::wait(std::span<Watch> watches, std::optional<std::chrono::milliseconds> timeout) {
    std::vector<pollfd> fds{{wake_.get(), POLLIN, 0}};
    for (const Watch& watch : watches)
        fds.push_back({watch.fd, static_cast<short>(POLLIN | (watch.write ? POLLOUT : 0)), 0});
    // Without the descriptor nobody could wake it
    if (!wake_) timeout = std::min(timeout.value_or(std::chrono::milliseconds(10)), std::chrono::milliseconds(10));
    const int limit = timeout ? static_cast<int>(std::clamp<long long>(timeout->count(), 0, INT_MAX)) : -1;
    const bool any = ::poll(fds.data(), fds.size(), limit) > 0;
    for (size_t i = 0; i < watches.size(); ++i) watches[i].ready = any && fds[i + 1].revents != 0;
    if (any && fds[0].revents != 0) {
        uint64_t count;
        while (::read(wake_.get(), &count, sizeof count) < 0 && errno == EINTR) {}
    }
}

} // namespace ZepraBrowser
