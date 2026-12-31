// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_start.hpp
 * @brief The start of a page process, from main() to its loop
 *
 * Everything that needs files comes first: time zones, graphics, fonts, media
 * libraries. Then the sandbox, and only then is anything read from the
 * browser. A process that cannot get this far says why in Ready and ends.
 */

#pragma once

#include "page_client.hpp"
#include "page_platform.hpp"

#include <functional>
#include <string>
#include <vector>

namespace Zepra::PageProcess {

/// Where the browser puts the page's ends of the two pipes
constexpr int kEventsDescriptor = 3;
constexpr int kRpcDescriptor = 4;

/// The parts of the start that belong to the page's code
struct PageSteps {
    /// Before the sandbox, with NXRender running: whatever else opens files,
    /// starts threads that do, or makes graphics objects. No page exists yet.
    std::function<void()> prepare;
    /// Each message after Hello, from the loop
    std::function<void(Ipc::Message)> onMessage;
    /// In the sandbox: runs the loop. The result is the exit code.
    std::function<int(PageClient&, PagePlatform&)> run;
};

struct Prepared {
    PagePlatform* platform = nullptr;   ///< NXRender has it; null after a failure
    std::vector<int> descriptors;       ///< those opened here that stay open
    std::string error;
};

/// All that this process loads by itself. Call it before any thread starts.
Prepared prepareBeforeSandbox(Ipc::Channel& events, std::function<void(Ipc::Message)> onMessage);

/// The whole life of a page process. Never returns.
[[noreturn]] void runPageProcess(const PageSteps& steps);

} // namespace Zepra::PageProcess
