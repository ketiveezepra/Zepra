// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_picture.cpp
 * @brief Buffers to the page, pictures back. The page can write to a buffer at
 *        any time: what is read from one is pixels and nothing else.
 */

#include "page_picture.hpp"

#include <algorithm>
#include <iostream>
#include <utility>

namespace ZepraBrowser {

namespace PP = Zepra::PageProcess;

PagePicture::~PagePicture() {
    if (texture_ != 0) wiring_->dropTexture(texture_);
}

void PagePicture::want(uint32_t width, uint32_t height) {
    width = std::clamp(width, 1u, PP::kMostSurfaceSide);
    height = std::clamp(height, 1u, PP::kMostSurfaceSide);
    const bool same = !generations_.empty() && generations_.back()->width == width && generations_.back()->height == height;
    wantedWidth_ = same ? 0 : width;
    wantedHeight_ = same ? 0 : height;
}

bool PagePicture::giveBuffers(PageConnection& page) {
    // With two sizes out the page has not drawn in the newer one yet: a window
    // that is dragged larger would else take new memory with every step
    if (wantedWidth_ != 0 && generations_.size() < 2) {
        auto next = std::make_unique<Generation>();
        next->number = ++lastNumber_;
        next->width = std::exchange(wantedWidth_, 0);
        next->height = std::exchange(wantedHeight_, 0);
        for (auto& memory : next->memory) {
            auto made = Zepra::Ipc::SharedMemory::create(size_t{next->width} * next->height * 4);
            if (!made) {
                std::cerr << "[Isolation] no memory for a picture of " << next->width << "x" << next->height << "\n";
                return true;   // (the one before is stretched)
            }
            memory.emplace(std::move(*made));
        }
        generations_.push_back(std::move(next));
    }
    for (const auto& generation : generations_) {
        for (; generation->given < generation->memory.size(); ++generation->given) {
            const auto& memory = *generation->memory[generation->given];
            const PP::SurfaceBuffer buffer{generation->number, static_cast<uint8_t>(generation->given), generation->width,
                                           generation->height, generation->width * 4, memory.size()};
            if (!page.sendBuffer(buffer, memory.fd())) return false;
        }
    }
    return true;
}

void PagePicture::update(PageConnection& page) {
    const std::vector<PP::FrameReady> frames = page.takeFrames();
    for (const PP::FrameReady& frame : frames) {
        const auto found = std::find_if(generations_.begin(), generations_.end(),
                                        [&](const auto& generation) { return generation->number == frame.generation; });
        if (found == generations_.end()) continue;
        if (&frame == &frames.back()) {
            const Generation& from = **found;
            const uint32_t made = wiring_->upload(texture_, static_cast<int>(from.width), static_cast<int>(from.height),
                                                  from.memory[frame.index]->data());
            if (made != 0) {
                texture_ = made;
                width_ = static_cast<int>(from.width);
                height_ = static_cast<int>(from.height);
                painted_ = true;
                adoptedUntil_.reset();
            }
        }
        generations_.erase(generations_.begin(), found);   // the page has left those
        page.giveBack(frame);
    }
}

void PagePicture::adopt(PagePicture& before, Clock::time_point until) {
    if (painted_ || before.texture_ == 0 || &before == this) return;
    if (!before.painted_ && !before.adoptedUntil_) return;   // one it took over itself, whose time is over
    if (before.adoptedUntil_) until = std::min(until, *before.adoptedUntil_);   // not its own either
    if (texture_ != 0) wiring_->dropTexture(texture_);
    texture_ = std::exchange(before.texture_, 0);
    width_ = before.width_;
    height_ = before.height_;
    before.painted_ = false;
    adoptedUntil_ = until;
}

uint32_t PagePicture::texture(int* width, int* height) {
    if (width) *width = width_;
    if (height) *height = height_;
    return painted_ || (adoptedUntil_ && Clock::now() < *adoptedUntil_) ? texture_ : 0;
}

} // namespace ZepraBrowser
