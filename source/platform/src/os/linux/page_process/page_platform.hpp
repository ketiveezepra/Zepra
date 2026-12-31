// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_platform.hpp
 * @brief The "window" of a page process: an offscreen frame, and the browser's
 *        messages as its events
 *
 * Give it to NXRender::usePlatform(). NXRender::run() then sleeps until the
 * browser sends something, a frame is due, or NXRender::wake() or wakeLoop().
 *
 * Everything here is for the main thread. Channel::send() may be called from
 * other threads, but this loop only learns of what they left in the queue when
 * it wakes: a thread that gets Queued calls NXRender::wakeLoop().
 */

#pragma once

#include "platform/linux_offscreen.h"
#include "platform/platform.h"

#include "channel.hpp"

#include <functional>
#include <memory>
#include <string>

namespace Zepra::PageProcess {

class PagePlatform : public NXRender::Platform {
public:
    /// `events` is the page's end of the Events pipe and outlives this object.
    /// `onMessage` gets each message in order, from pollEvents(); it may run a
    /// nested loop, which then delivers the messages after it.
    PagePlatform(std::unique_ptr<NXRender::OffscreenContext> context, Ipc::Channel& events,
                 std::function<void(Ipc::Message)> onMessage);

    /// Takes the context as it is and gives it this size; false without one
    bool init(int width, int height, const std::string& title) override;
    void shutdown() override;

    /// Sends what is queued and hands out what has come. Every message but
    /// FrameDone also asks for a frame. Ends the process when the browser is gone or sent nonsense:
    /// a page has nothing to do without it.
    void pollEvents() override;
    bool canWaitForEvents() const override { return true; }
    bool waitForEvents(int timeoutMs, int wakeFd) override;

    /// What the last Visibility message said
    bool windowVisible() const override { return visible_; }
    void setVisible(bool visible) { visible_ = visible; }

    void swapBuffers() override;
    void setTitle(const std::string&) override {}   // pages report theirs in a message

    /// For readFrame() and resize(); null after shutdown()
    NXRender::OffscreenContext* context() { return context_.get(); }

private:
    void flushEvents();

    std::unique_ptr<NXRender::OffscreenContext> context_;
    Ipc::Channel& events_;
    std::function<void(Ipc::Message)> onMessage_;
    bool visible_ = true;
};

} // namespace Zepra::PageProcess
