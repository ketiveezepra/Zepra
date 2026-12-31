// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_platform.cpp
 * @brief Waits for the browser's messages and for wakes in one poll()
 */

#include "page_platform.hpp"

#include "nxgfx/gl_includes.h"
#include "nxrender_cpp.h"

#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <utility>

namespace Zepra::PageProcess {

PagePlatform::PagePlatform(std::unique_ptr<NXRender::OffscreenContext> context, Ipc::Channel& events,
                           std::function<void(Ipc::Message)> onMessage)
    : context_(std::move(context)), events_(events), onMessage_(std::move(onMessage)) {}

bool PagePlatform::init(int width, int height, const std::string&) {
    if (!context_ || !context_->makeCurrent()) return false;
    return (context_->width() == width && context_->height() == height) || context_->resize(width, height);
}

void PagePlatform::shutdown() { context_.reset(); }

void PagePlatform::swapBuffers() { glFlush(); }   // one buffer: the frame stays where it was drawn

// _exit(): other threads still run, and the destructors of static objects
// would take things away under them
void PagePlatform::flushEvents() {
    if (events_.flush() == Ipc::SendResult::Closed) _exit(0);
}

void PagePlatform::pollEvents() {
    flushEvents();
    for (;;) {
        Ipc::Message message;
        switch (events_.receive(message)) {
            case Ipc::ReceiveResult::Message:
                // FrameDone answers our own frame: asking for the next one here
                // would repaint an idle page for ever
                if (message.type != Ipc::MessageType::FrameDone) NXRender::requestFrame();
                onMessage_(std::move(message));
                break;
            case Ipc::ReceiveResult::Empty:
                return;
            case Ipc::ReceiveResult::Closed:
                _exit(0);
            case Ipc::ReceiveResult::Violation:
                std::fprintf(stderr, "[Page] the browser broke the protocol: %s\n", events_.violation().c_str());
                _exit(1);
        }
    }
}

bool PagePlatform::waitForEvents(int timeoutMs, int wakeFd) {
    pollfd fds[2] = {{events_.fd(), POLLIN, 0}, {wakeFd, POLLIN, 0}};   // poll() skips a negative number
    if (events_.wantsWrite()) fds[0].events |= POLLOUT;
    if (events_.wantsRetry()) {
        const int retry = static_cast<int>(Ipc::kRetryDelay.count());
        timeoutMs = timeoutMs < 0 ? retry : std::min(timeoutMs, retry);
    }
    // Interrupted by a signal counts as an event: the loop asks again with the
    // time that is left
    if (::poll(fds, 2, timeoutMs < 0 ? -1 : timeoutMs) > 0 && (fds[1].revents & POLLIN)) {
        uint64_t counter;
        ssize_t got = ::read(wakeFd, &counter, sizeof counter);
        (void)got;
    }
    flushEvents();
    return true;
}

} // namespace Zepra::PageProcess
