// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "neolyx_platform.h"

#include "neolyx_keymap.h"

#include <algorithm>
#include <cstring>

namespace NXRender {

namespace {

constexpr int kNetworkWaitCapMs = 10;

Event makeEvent(EventType type) {
    Event e;
    e.type = type;
    return e;
}

/// Title within NXW_TITLE_MAX - 1 bytes, not cut inside a UTF-8 sequence
std::string clampTitle(const std::string& title) {
    if (title.size() < NXW_TITLE_MAX) return title;
    size_t n = NXW_TITLE_MAX - 1;
    while (n > 0 && (static_cast<unsigned char>(title[n]) & 0xC0) == 0x80) n--;
    return title.substr(0, n);
}

} // namespace

NeolyxPlatform::NeolyxPlatform(EventSink sink) : sink_(std::move(sink)) {}

NeolyxPlatform::~NeolyxPlatform() { shutdown(); }

bool NeolyxPlatform::init(int width, int height, const std::string& title) {
    if (window_) return true;
    std::memset(&info_, 0, sizeof(info_));
    int rc = nxw_connect(&info_);
    if (rc < 0 && rc != -NXW_EISCONN) return false;
    uint32_t maxSize = info_.max_size ? info_.max_size : NXW_SIZE_MAX;
    uint32_t w = static_cast<uint32_t>(std::clamp(width, 1, static_cast<int>(maxSize)));
    uint32_t h = static_cast<uint32_t>(std::clamp(height, 1, static_cast<int>(maxSize)));
    // Leave room for the desktop's title bar and dock on small screens
    if (info_.screen_w && w > info_.screen_w) w = info_.screen_w;
    if (info_.screen_h && h > info_.screen_h) h = info_.screen_h;
    std::string t = clampTitle(title.empty() ? std::string("Zepra") : title);
    nxw_window_desc_t desc{};
    desc.title = t.c_str();
    desc.width = w;
    desc.height = h;
    desc.x = NXW_POS_AUTO;
    desc.y = NXW_POS_AUTO;
    desc.flags = NXW_WIN_RESIZABLE;
    if (nxw_window_create(&desc, &window_) < 0) {
        window_ = nullptr;
        nxw_disconnect();
        return false;
    }
    uint32_t gw = w, gh = h, state = 0;
    nxw_window_get_size(window_, &gw, &gh, &state);
    width_ = static_cast<int>(gw);
    height_ = static_cast<int>(gh);
    focused_ = (state & NXW_STATE_ACTIVE) != 0;
    return true;
}

void NeolyxPlatform::shutdown() {
    if (!window_) return;
    nxw_window_destroy(window_);
    window_ = nullptr;
    nxw_disconnect();
    pending_ = false;
    pendingDamage_.clear();
}

void NeolyxPlatform::setTitle(const std::string& title) {
    if (!window_) return;
    std::string t = clampTitle(title);
    nxw_window_set_title(window_, t.c_str());
}

void NeolyxPlatform::pollEvents() {
    nxw_event_t ev;
    // Bounded: a flood of events must not starve drawing
    for (int i = 0; i < 256 && nxw_poll_event(&ev) == 1; i++) handleEvent(ev);
}

bool NeolyxPlatform::waitForEventsEx(int timeoutMs) {
    if (!window_) return false;
    if (networkBusy_ && (timeoutMs < 0 || timeoutMs > kNetworkWaitCapMs)) timeoutMs = kNetworkWaitCapMs;
    nxw_event_t ev;
    uint64_t t = timeoutMs < 0 ? NX_WAIT_FOREVER : static_cast<uint64_t>(timeoutMs);
    if (nxw_wait_event(&ev, t) != 1) return false;
    handleEvent(ev);
    pollEvents();
    return true;
}

void NeolyxPlatform::handleEvent(const nxw_event_t& ev) {
    switch (ev.type) {
        case NXW_EV_CONFIGURE: {
            int w = static_cast<int>(ev.configure.width), h = static_cast<int>(ev.configure.height);
            if (w > 0 && h > 0 && (w != width_ || h != height_)) {
                width_ = w;
                height_ = h;
                // The next frame_begin gives a new, zeroed buffer: repaint all
                pendingFull_ = true;
                Event e = makeEvent(EventType::Resize);
                e.window.width = w;
                e.window.height = h;
                emit(e);
            }
            bool active = (ev.configure.state & NXW_STATE_ACTIVE) != 0;
            if (active != focused_) {
                focused_ = active;
                emit(makeEvent(active ? EventType::Focus : EventType::Blur));
            }
            break;
        }
        case NXW_EV_CLOSE:
            emit(makeEvent(EventType::Close));
            break;
        case NXW_EV_DISCONNECTED:
            // Every window is gone; nxw_* calls fail from now on
            window_ = nullptr;
            pending_ = false;
            emit(makeEvent(EventType::Close));
            break;
        case NXW_EV_FRAME:
            if (pending_) tryPresent();
            break;
        case NXW_EV_POINTER: {
            const auto& p = ev.pointer;
            const float x = static_cast<float>(p.x), y = static_cast<float>(p.y);
            auto mouse = [&](EventType type, MouseButton button) {
                Event e = makeEvent(type);
                e.mouse.x = x;
                e.mouse.y = y;
                e.mouse.button = button;
                e.mouse.modifiers = mods_;
                e.timestamp = p.time_ms;
                return e;
            };
            if (p.kind == NXW_PTR_WHEEL) {
                // > 0 scrolls toward the end (down); NXRender's > 0 is up
                if (p.wheel != 0) {
                    Event e = mouse(EventType::MouseWheel, MouseButton::None);
                    e.mouse.wheelDelta = static_cast<float>(-p.wheel);
                    emit(e);
                }
                break;
            }
            if (p.kind == NXW_PTR_ENTER) { emit(mouse(EventType::MouseEnter, MouseButton::None)); break; }
            if (p.kind == NXW_PTR_LEAVE) { emit(mouse(EventType::MouseLeave, MouseButton::None)); break; }
            if (p.kind == NXW_PTR_MOTION) emit(mouse(EventType::MouseMove, MouseButton::None));
            // MOTION can also carry button changes; BUTTON always does
            const uint32_t changed = p.buttons ^ buttons_;
            static const struct { uint32_t bit; MouseButton button; } kButtons[] = {
                {NXW_BUTTON_LEFT, MouseButton::Left},
                {NXW_BUTTON_MIDDLE, MouseButton::Middle},
                {NXW_BUTTON_RIGHT, MouseButton::Right},
            };
            for (const auto& b : kButtons) {
                if (!(changed & b.bit)) continue;
                emit(mouse((p.buttons & b.bit) ? EventType::MouseDown : EventType::MouseUp, b.button));
            }
            buttons_ = p.buttons;
            break;
        }
        case NXW_EV_KEY: {
            const auto& k = ev.key;
            mods_ = Neolyx::modifiersFrom(k.modifiers);
            Event e = makeEvent(k.pressed ? EventType::KeyDown : EventType::KeyUp);
            e.key.key = Neolyx::keyFromScancode(k.scancode, k.ascii);
            e.key.modifiers = mods_;
            e.timestamp = k.time_ms;
            // As the X11 backend: the typed text rides on KeyDown
            if (k.pressed) e.textInput = Neolyx::textFromKey(k.ascii, k.modifiers);
            emit(e);
            break;
        }
        case NXW_EV_OPEN_PATH: {
            Event e = makeEvent(EventType::FileDrop);
            char path[NXW_PATH_MAX + 1];
            std::memcpy(path, ev.open_path.path, NXW_PATH_MAX);
            path[NXW_PATH_MAX] = '\0';
            e.droppedFiles.push_back(path);
            emit(e);
            break;
        }
        case NXW_EV_ERROR:
        default:
            break;
    }
}

bool NeolyxPlatform::presentSoftware(const Soft::Framebuffer& fb, const Soft::IntRect* damage, int count) {
    if (!window_ || !fb.pixels) return false;
    pendingFb_ = fb;
    if (count <= 0 || !damage) {
        pendingFull_ = true;
    } else {
        pendingDamage_.insert(pendingDamage_.end(), damage, damage + count);
    }
    pending_ = true;
    tryPresent();
    return window_ != nullptr;
}

bool NeolyxPlatform::tryPresent() {
    if (!window_ || !pending_) return false;
    nxw_frame_t f;
    std::memset(&f, 0, sizeof(f));
    int rc = nxw_frame_begin(window_, &f);
    if (rc == -NXW_EBUSY) return false;  // NXW_EV_FRAME will call again
    if (rc < 0 || !f.pixels) {
        pending_ = false;
        pendingDamage_.clear();
        return false;
    }
    const Soft::Framebuffer& fb = pendingFb_;
    const Soft::IntRect bounds{0, 0, std::min(fb.width, static_cast<int>(f.width)),
                               std::min(fb.height, static_cast<int>(f.height))};
    const bool full = f.full || pendingFull_;
    std::vector<Soft::IntRect> rects;
    if (full) {
        rects.push_back(bounds);
    } else {
        for (const auto& r : pendingDamage_) {
            Soft::IntRect c = r.intersect(bounds);
            if (!c.empty()) rects.push_back(c);
        }
    }
    const size_t dstStride = f.stride / 4;
    const size_t srcStride = static_cast<size_t>(fb.strideBytes) / 4;
    for (const auto& r : rects) {
        for (int y = r.y; y < r.y + r.h; y++) {
            std::memcpy(f.pixels + static_cast<size_t>(y) * dstStride + r.x,
                        fb.pixels + static_cast<size_t>(y) * srcStride + r.x,
                        static_cast<size_t>(r.w) * 4);
        }
    }
    if (full) {
        nxw_frame_commit(window_, nullptr, 0);
    } else {
        Soft::mergeDamage(rects, NXW_DAMAGE_MAX);
        nxw_rect_t out[NXW_DAMAGE_MAX];
        uint32_t n = 0;
        for (const auto& r : rects) {
            out[n].x = r.x;
            out[n].y = r.y;
            out[n].w = static_cast<uint32_t>(r.w);
            out[n].h = static_cast<uint32_t>(r.h);
            n++;
        }
        // Nothing changed: no commit, so the buffer stays free
        if (n > 0) nxw_frame_commit(window_, out, n);
    }
    pending_ = false;
    pendingFull_ = false;
    pendingDamage_.clear();
    return true;
}

} // namespace NXRender
