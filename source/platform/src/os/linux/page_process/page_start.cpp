// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_start.cpp
 * @brief Loads what needs files, enters the sandbox, greets the browser
 */

#include "page_start.hpp"

#include "builtins/intl_datetime.hpp"
#include "media_environment.hpp"
#include "nxfont.h"
#include "nxgfx/text.h"
#include "nxmedia/decoder.h"
#include "nxmedia/player.h"
#include "nxrender_cpp.h"
#include "page_process_sandbox.hpp"
#include "platform/display_info.h"
#include "rendering/canvas_fonts.hpp"
#include "runtime/execution/Sandbox.h"
#include "utils/native_stack.hpp"

#include <execinfo.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <exception>
#include <memory>
#include <utility>

namespace Zepra::PageProcess {

namespace {

// Until the browser's Environment and Resize; nothing is laid out before them
constexpr int kFirstScreenWidth = 1920, kFirstScreenHeight = 1080;
constexpr int kFirstWidth = 1280, kFirstHeight = 720;

// Without TZ the C library reads /etc/localtime again in each mktime(), and
// once that is refused the whole process is on UTC
void loadTimeZones() {
    if (!std::getenv("TZ")) ::setenv("TZ", IntlCore::hostTimeZone().c_str(), 1);
    ::tzset();
    IntlCore::preloadTimeZones();
}

void loadFontsAndMedia() {
    nxfont::preloadFontFiles();
    NXRender::TextRenderer::instance();
    Fonts::connectCanvasFonts();
    nxmedia::avcodecAvailable();
    // An audio device would need a socket
    nxmedia::MediaPlayer::setAudioOutputEnabled(false);
    // Or a thread would start to run gsettings every few seconds
    ZepraBrowser::setDesktopPreferences(false, false, 0);
    // Both read files when first used: the stack's bounds, and libgcc for the crash handler
    Utils::nativeStackLow();
    void* frame[1];
    ::backtrace(frame, 1);
}

void sendReady(Ipc::Channel& events, const PageSandbox::State& state) {
    Ready ready;
    ready.buildId = buildId();
    ready.failure = static_cast<uint8_t>(state.failure);
    ready.errorNumber = state.errorNumber;
    ready.detail = state.detail;
    ready.landlock = static_cast<uint8_t>(state.landlock);
    ready.landlockVersion = static_cast<uint32_t>(state.landlockVersion);
    events.sendWaiting(Ready::kType, encode(ready), std::chrono::seconds(5));
}

/// The memory limit of scripts reads this process's size again and again
void keepMemoryFile(std::vector<int>& descriptors) {
    const int statm = ::open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
    if (statm < 0) return;
    descriptors.push_back(statm);
    Runtime::setResidentMemoryFile(statm);
}

/// Waits for Hello, the browser's first message
bool sameBuildAsBrowser(Ipc::Channel& events) {
    for (;;) {
        Ipc::Message message;
        const Ipc::ReceiveResult result = events.receive(message);
        if (result == Ipc::ReceiveResult::Message) {
            Hello hello;
            return message.type == Hello::kType && decode(message.payload, hello) && hello.buildId == buildId();
        }
        if (result != Ipc::ReceiveResult::Empty) return false;
        pollfd wait{events.fd(), POLLIN, 0};
        ::poll(&wait, 1, -1);
    }
}

} // namespace

Prepared prepareBeforeSandbox(Ipc::Channel& events, std::function<void(Ipc::Message)> onMessage) {
    Prepared prepared;
    loadTimeZones();   // changes the environment: Mesa's threads come after it

    auto context = NXRender::OffscreenContext::create(kFirstWidth, kFirstHeight, prepared.error);
    if (!context) return prepared;
    if (!context->releaseDriverFiles(prepared.descriptors)) {
        prepared.error = "could not close the graphics driver's files";
        return prepared;
    }
    loadFontsAndMedia();
    keepMemoryFile(prepared.descriptors);

    // Set, or NXRender asks a display for it
    NXRender::DisplayInfo::instance().setScreenSize(kFirstScreenWidth, kFirstScreenHeight);
    auto platform = std::make_unique<PagePlatform>(std::move(context), events, std::move(onMessage));
    PagePlatform* const kept = platform.get();
    NXRender::usePlatform(std::move(platform));
    NXRender::InitOptions options;
    options.width = kFirstWidth;
    options.height = kFirstHeight;
    if (!NXRender::initWithOptions(options)) {
        prepared.error = "could not start drawing";
        return prepared;
    }
    nxfont::FontManager::instance().loadSystemFont(14);
    if (const int wake = NXRender::wakeDescriptor(); wake >= 0) prepared.descriptors.push_back(wake);
    prepared.platform = kept;
    return prepared;
}

// _exit(), as in page_platform.cpp
void runPageProcess(const PageSteps& steps) {
    // Before the sandbox, which refuses the calls that check a socket
    static Ipc::Channel events(Ipc::UniqueFd(kEventsDescriptor), {Ipc::Side::Page, Ipc::Pipe::Events, Ipc::LockKind::Web});
    static Ipc::Channel rpc(Ipc::UniqueFd(kRpcDescriptor), {Ipc::Side::Page, Ipc::Pipe::Rpc, Ipc::LockKind::Web});
    if (events.closed() || rpc.closed()) {
        std::fprintf(stderr, "[Page] only the browser can start a page process\n");
        _exit(2);
    }

    Prepared prepared;
    try {
        prepared = prepareBeforeSandbox(events, steps.onMessage);
        if (prepared.platform && steps.prepare) steps.prepare();
    } catch (const std::exception& problem) {
        prepared.platform = nullptr;
        prepared.error = problem.what();
    }

    PageSandbox::State state;   // NotEntered
    if (prepared.platform) {
        PageSandbox::Options options;
        options.descriptors = std::move(prepared.descriptors);
        options.descriptors.insert(options.descriptors.end(), {1, 2, kEventsDescriptor, kRpcDescriptor});
        state = PageSandbox::enterPageProcessSandbox(options);
    } else {
        state.detail = prepared.error;
    }
    sendReady(events, state);
    if (!state.active()) {
        std::fprintf(stderr, "[Page] not started: %s: %s\n", PageSandbox::describe(state.failure), state.detail.c_str());
        _exit(1);
    }
    if (!sameBuildAsBrowser(events)) {
        std::fprintf(stderr, "[Page] the browser is another build, or gone\n");
        _exit(1);
    }

    static PageClient client(events, rpc);
    const int code = steps.run(client, *prepared.platform);
    std::fflush(nullptr);
    _exit(code);
}

} // namespace Zepra::PageProcess
