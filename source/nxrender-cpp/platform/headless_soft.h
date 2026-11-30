// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// A platform with no window: frames go to PPM files and input comes from a
// script. It runs the software renderer anywhere (Linux CI, NeolyxOS smoke
// tests) and is how a rendered frame is checked pixel by pixel.
//
// Event script: one event per line, '#' starts a comment.
//   <ms> resize <w> <h>
//   <ms> move <x> <y>
//   <ms> down|up <x> <y> [left|middle|right]
//   <ms> wheel <x> <y> <delta>          (delta > 0 scrolls up)
//   <ms> key <name> [shift] [ctrl] [alt] [meta]   (name: A..Z, 0..9, Enter, Tab,
//                                                  Escape, Backspace, Delete,
//                                                  Left, Right, Up, Down, Home,
//                                                  End, PageUp, PageDown, Space)
//   <ms> text <characters...>
//   <ms> focus | blur | close
// <ms> is the time since start at which the event is delivered.

#pragma once

#include "platform/platform.h"
#include "platform/soft_present.h"
#include "input/events.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace NXRender {

class HeadlessPlatform : public Platform, public SoftwarePresenter {
public:
    using EventSink = std::function<void(const Event&)>;
    using Clock = std::function<uint64_t()>;  // milliseconds

    struct Options {
        std::string framesDir;   // empty: frames are not written
        int maxFrames = 1000;    // stop writing after this many
    };

    HeadlessPlatform(EventSink sink, Options options, Clock clock = nullptr);

    bool init(int width, int height, const std::string& title) override;
    void shutdown() override {}
    void pollEvents() override;
    void swapBuffers() override {}
    void setTitle(const std::string& title) override { title_ = title; }

    bool presentSoftware(const Soft::Framebuffer& fb, const Soft::IntRect* damage, int count) override;
    bool waitForEventsEx(int timeoutMs) override;

    /// Parses an event script; false with *error set on a bad line
    bool loadScript(const std::string& text, std::string* error);
    bool loadScriptFile(const std::string& path, std::string* error);
    bool scriptDone() const { return next_ >= script_.size(); }

    int framesPresented() const { return frames_; }
    /// Path of the last frame written, "" when none
    const std::string& lastFramePath() const { return lastFrame_; }
    const std::string& title() const { return title_; }
    int width() const { return width_; }
    int height() const { return height_; }

private:
    struct Scripted { uint64_t atMs; Event event; };

    EventSink sink_;
    Options options_;
    Clock clock_;
    uint64_t startMs_ = 0;
    std::vector<Scripted> script_;
    size_t next_ = 0;
    int width_ = 0, height_ = 0;
    int frames_ = 0;
    std::string lastFrame_;
    std::string title_;

    uint64_t now() const;
};

} // namespace NXRender
