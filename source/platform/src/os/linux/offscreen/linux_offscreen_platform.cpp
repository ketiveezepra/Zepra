// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "platform/linux_offscreen_platform.h"
#include "platform/linux_offscreen.h"
#include "nxgfx/gl_includes.h"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <poll.h>
#include <string_view>
#include <unistd.h>

namespace NXRender {

OffscreenScreen parseOffscreenScreen(const char* value) {
    OffscreenScreen screen;
    const std::string_view text = value ? value : "";
    if (text.empty() || text == "0") return screen;
    screen.asked = true;
    int width = 0, height = 0, end = 0;
    if (std::sscanf(value, "%5dx%5d%n", &width, &height, &end) == 2 && static_cast<size_t>(end) == text.size() &&
        OffscreenContext::validSize(width, height)) {
        screen.width = width;
        screen.height = height;
    }
    return screen;
}

const OffscreenScreen& offscreenScreen() {
    static const OffscreenScreen screen = parseOffscreenScreen(std::getenv("ZEPRA_OFFSCREEN"));
    return screen;
}

namespace {

std::unique_ptr<OffscreenContext> g_prepared;   // keeps EGL open until the platform has its own

std::unique_ptr<OffscreenContext> makeContext(int width, int height) {
    std::string error;
    auto context = OffscreenContext::create(width, height, error);
    if (!context) std::cerr << "[Platform] ZEPRA_OFFSCREEN: " << error << std::endl;
    return context;
}

class OffscreenPlatform : public Platform {
public:
    bool init(int width, int height, const std::string&) override {
        context_ = makeContext(width, height);
        g_prepared.reset();
        if (!context_) return false;
        std::cout << "[Platform] Offscreen, no window (" << width << "x" << height << ", " << context_->renderer()
                  << ")" << std::endl;
        return true;
    }
    void shutdown() override { context_.reset(); }
    void pollEvents() override {}
    void swapBuffers() override { glFlush(); }   // one buffer: the frame stays where it was drawn
    void setTitle(const std::string&) override {}

    bool canWaitForEvents() const override { return true; }
    // No events come, only wake() and the time
    bool waitForEvents(int timeoutMs, int wakeFd) override {
        pollfd wake{wakeFd, POLLIN, 0};
        int rc;
        do {
            rc = ::poll(&wake, wakeFd >= 0 ? 1 : 0, timeoutMs < 0 ? -1 : timeoutMs);
        } while (rc < 0 && errno == EINTR);
        if (rc > 0 && (wake.revents & POLLIN)) {
            uint64_t counter;
            ssize_t got = ::read(wakeFd, &counter, sizeof counter);
            (void)got;
        }
        return true;
    }

private:
    std::unique_ptr<OffscreenContext> context_;
};

} // namespace

bool prepareOffscreenPlatform() {
    if (!offscreenScreen().asked) return true;
    g_prepared = makeContext(1, 1);
    return g_prepared != nullptr;
}

Platform* createOffscreenPlatform() { return new OffscreenPlatform(); }

} // namespace NXRender
