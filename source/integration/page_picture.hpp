// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_picture.hpp
 * @brief The memory a page process draws in, and the texture made of it.
 *        Main thread only.
 */

#pragma once

#include "page_connection.hpp"
#include "shared_memory.hpp"

#include <array>
#include <chrono>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace ZepraBrowser {

class PagePicture {
public:
    using Clock = PageQueues::Clock;

    explicit PagePicture(std::shared_ptr<const PageHostWiring> wiring) : wiring_(std::move(wiring)) {}
    ~PagePicture();
    PagePicture(const PagePicture&) = delete;
    PagePicture& operator=(const PagePicture&) = delete;

    /// The page shall draw in this size, in framebuffer pixels
    void want(uint32_t width, uint32_t height);
    /// Hands out new buffers when they are wanted and there is room.
    /// False: call it again soon.
    bool giveBuffers(PageConnection& page);
    /// Takes the newest picture over, and gives the buffers back
    void update(PageConnection& page);

    /// Shows what the other one shows until `until`, or until the page paints
    void adopt(PagePicture& before, Clock::time_point until);
    /// The time adopt() gave, while it matters
    std::optional<Clock::time_point> adoptedUntil() const { return adoptedUntil_; }
    /// That time is over
    void endAdoption() { adoptedUntil_.reset(); }

    uint32_t texture(int* width, int* height);
    bool painted() const { return painted_; }

private:
    /// Two buffers of one size: the page draws in one while the other is shown
    struct Generation {
        uint32_t number = 0, width = 0, height = 0;
        std::array<std::optional<Zepra::Ipc::SharedMemory>, 2> memory;
        size_t given = 0;
    };

    const std::shared_ptr<const PageHostWiring> wiring_;
    std::vector<std::unique_ptr<Generation>> generations_;   // the oldest first, two at most
    uint32_t lastNumber_ = 0;
    uint32_t wantedWidth_ = 0, wantedHeight_ = 0;            // 0: nothing new is wanted
    uint32_t texture_ = 0;
    int width_ = 0, height_ = 0;
    bool painted_ = false;
    std::optional<Clock::time_point> adoptedUntil_;
};

} // namespace ZepraBrowser
