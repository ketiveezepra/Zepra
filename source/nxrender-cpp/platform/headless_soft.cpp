// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "headless_soft.h"

#include "zepra/os/fs.h"
#include "zepra/os/time.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <sstream>

namespace NXRender {

namespace {

bool keyFromName(const std::string& name, KeyCode& out) {
    if (name.size() == 1) {
        char c = name[0];
        if (c >= 'A' && c <= 'Z') { out = static_cast<KeyCode>(static_cast<int>(KeyCode::A) + (c - 'A')); return true; }
        if (c >= 'a' && c <= 'z') { out = static_cast<KeyCode>(static_cast<int>(KeyCode::A) + (c - 'a')); return true; }
        if (c >= '0' && c <= '9') { out = static_cast<KeyCode>(static_cast<int>(KeyCode::Num0) + (c - '0')); return true; }
    }
    static const struct { const char* name; KeyCode key; } kNames[] = {
        {"Enter", KeyCode::Enter}, {"Tab", KeyCode::Tab}, {"Escape", KeyCode::Escape},
        {"Backspace", KeyCode::Backspace}, {"Delete", KeyCode::Delete}, {"Left", KeyCode::Left},
        {"Right", KeyCode::Right}, {"Up", KeyCode::Up}, {"Down", KeyCode::Down},
        {"Home", KeyCode::Home}, {"End", KeyCode::End}, {"PageUp", KeyCode::PageUp},
        {"PageDown", KeyCode::PageDown}, {"Space", KeyCode::Space}, {"Insert", KeyCode::Insert},
    };
    for (const auto& k : kNames) {
        if (name == k.name) { out = k.key; return true; }
    }
    return false;
}

bool buttonFromName(const std::string& name, MouseButton& out) {
    if (name.empty() || name == "left") { out = MouseButton::Left; return true; }
    if (name == "middle") { out = MouseButton::Middle; return true; }
    if (name == "right") { out = MouseButton::Right; return true; }
    return false;
}

} // namespace

HeadlessPlatform::HeadlessPlatform(EventSink sink, Options options, Clock clock)
    : sink_(std::move(sink)), options_(std::move(options)), clock_(std::move(clock)) {}

uint64_t HeadlessPlatform::now() const {
    return clock_ ? clock_() : zepra::os::monotonicMs();
}

bool HeadlessPlatform::init(int width, int height, const std::string& title) {
    if (width <= 0 || height <= 0) return false;
    width_ = width;
    height_ = height;
    title_ = title;
    startMs_ = now();
    if (!options_.framesDir.empty() && !zepra::os::createDirectories(options_.framesDir)) return false;
    return true;
}

bool HeadlessPlatform::loadScript(const std::string& text, std::string* error) {
    script_.clear();
    next_ = 0;
    std::istringstream in(text);
    std::string line;
    int lineNo = 0;
    auto fail = [&](const char* why) {
        if (error) *error = "line " + std::to_string(lineNo) + ": " + why;
        script_.clear();
        return false;
    };
    while (std::getline(in, line)) {
        lineNo++;
        size_t hash = line.find('#');
        if (hash != std::string::npos) line.resize(hash);
        std::istringstream ls(line);
        long long at;
        std::string kind;
        if (!(ls >> at)) {
            if (line.find_first_not_of(" \t\r") == std::string::npos) continue;
            return fail("expected a time in ms");
        }
        if (at < 0 || !(ls >> kind)) return fail("expected an event");
        Event e;
        if (kind == "resize") {
            int w, h;
            if (!(ls >> w >> h) || w <= 0 || h <= 0 || w > 16384 || h > 16384) return fail("resize <w> <h>");
            e.type = EventType::Resize;
            e.window.width = w;
            e.window.height = h;
        } else if (kind == "move" || kind == "down" || kind == "up" || kind == "wheel") {
            float x, y;
            if (!(ls >> x >> y)) return fail("expected <x> <y>");
            e.type = kind == "move" ? EventType::MouseMove : kind == "down" ? EventType::MouseDown
                   : kind == "up" ? EventType::MouseUp : EventType::MouseWheel;
            e.mouse.x = x;
            e.mouse.y = y;
            if (kind == "wheel") {
                float d;
                if (!(ls >> d)) return fail("wheel <x> <y> <delta>");
                e.mouse.wheelDelta = d;
            } else if (kind != "move") {
                std::string b;
                ls >> b;
                if (!buttonFromName(b, e.mouse.button)) return fail("button must be left, middle or right");
            }
        } else if (kind == "key") {
            std::string name, mod;
            if (!(ls >> name) || !keyFromName(name, e.key.key)) return fail("unknown key name");
            e.type = EventType::KeyDown;
            while (ls >> mod) {
                if (mod == "shift") e.key.modifiers.shift = true;
                else if (mod == "ctrl") e.key.modifiers.ctrl = true;
                else if (mod == "alt") e.key.modifiers.alt = true;
                else if (mod == "meta") e.key.modifiers.meta = true;
                else return fail("unknown modifier");
            }
        } else if (kind == "text") {
            std::string rest;
            std::getline(ls, rest);
            size_t start = rest.find_first_not_of(' ');
            if (start == std::string::npos) return fail("text needs characters");
            e.type = EventType::TextInput;
            e.textInput = rest.substr(start);
        } else if (kind == "focus") {
            e.type = EventType::Focus;
        } else if (kind == "blur") {
            e.type = EventType::Blur;
        } else if (kind == "close") {
            e.type = EventType::Close;
        } else {
            return fail("unknown event");
        }
        script_.push_back({static_cast<uint64_t>(at), e});
    }
    std::stable_sort(script_.begin(), script_.end(),
                     [](const Scripted& a, const Scripted& b) { return a.atMs < b.atMs; });
    return true;
}

bool HeadlessPlatform::loadScriptFile(const std::string& path, std::string* error) {
    std::string text;
    if (!zepra::os::readFile(path, text)) {
        if (error) *error = "cannot read " + path;
        return false;
    }
    return loadScript(text, error);
}

void HeadlessPlatform::pollEvents() {
    const uint64_t elapsed = now() - startMs_;
    while (next_ < script_.size() && script_[next_].atMs <= elapsed) {
        Event e = script_[next_].event;
        e.timestamp = startMs_ + script_[next_].atMs;
        next_++;
        if (e.type == EventType::Resize) {
            width_ = e.window.width;
            height_ = e.window.height;
        }
        if (sink_) sink_(e);
    }
}

bool HeadlessPlatform::waitForEventsEx(int timeoutMs) {
    const uint64_t elapsed = now() - startMs_;
    if (next_ < script_.size()) {
        uint64_t due = script_[next_].atMs;
        if (due > elapsed) {
            uint64_t wait = due - elapsed;
            if (timeoutMs >= 0 && wait > static_cast<uint64_t>(timeoutMs)) wait = static_cast<uint64_t>(timeoutMs);
            if (wait > 0 && !clock_) zepra::os::sleepMs(static_cast<uint32_t>(wait));
        }
    } else if (timeoutMs > 0 && !clock_) {
        zepra::os::sleepMs(static_cast<uint32_t>(timeoutMs));
    }
    size_t before = next_;
    pollEvents();
    return next_ != before;
}

bool HeadlessPlatform::presentSoftware(const Soft::Framebuffer& fb, const Soft::IntRect* damage, int count) {
    (void)damage;
    (void)count;
    if (!fb.pixels) return false;
    frames_++;
    if (options_.framesDir.empty() || frames_ > options_.maxFrames) return true;
    char name[32];
    std::snprintf(name, sizeof(name), "frame-%04d.ppm", frames_);
    std::string path = zepra::os::joinPath(options_.framesDir, name);
    if (!Soft::writePpm(fb, path.c_str())) return false;
    lastFrame_ = path;
    return true;
}

} // namespace NXRender
