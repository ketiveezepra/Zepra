// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Zepra's player. The look: a floating rounded "glass" bar inset from the
// video's edges, a violet accent (the browser panels' accent), a round play
// button, a thin seek bar that thickens under the pointer with a time
// bubble, and a speed pill. Audio gets a light card in the panel colours.

#include "media_controls.hpp"

#include "browser/dom.hpp"
#include "nxmedia/decoder.h"
#include "nxmedia/media_element.h"
#include "scripting/media_bindings.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <utility>

namespace ZepraBrowser::Media {

using Zepra::WebCore::DOMElement;
using Zepra::WebCore::MediaRegistry;
using nxmedia::MediaElement;

namespace {

// ---- palette
constexpr uint32_t kAccent = 0x8B5CF6;      // panels' violet
constexpr uint32_t kAccentHi = 0xA78BFA;
constexpr uint32_t kGlass = 0x120E1A;       // the bar over video
constexpr uint32_t kWhite = 0xFFFFFF;
constexpr uint32_t kSoft = 0xD9D2E6;
// audio card (browser_panels.hpp PanelColor)
constexpr uint32_t kCardBg = 0xFBF8FC;
constexpr uint32_t kCardBorder = 0xE4D8E6;
constexpr uint32_t kCardText = 0x2A2233;
constexpr uint32_t kCardSub = 0x7A6F80;
constexpr uint32_t kCardTrack = 0xE9E1EE;

constexpr double kHideAfter = 2.5;          // seconds without the mouse before the bar fades
const double kSpeeds[] = {0.5, 0.75, 1.0, 1.25, 1.5, 2.0};

// ---- icons (24x24, currentColor)
const char* kIconPlay = R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24"><path fill="currentColor" d="M8 5.6v12.8c0 .9 1 1.4 1.7.9l10-6.4c.7-.4.7-1.4 0-1.8l-10-6.4C9 4.2 8 4.7 8 5.6z"/></svg>)";
const char* kIconPause = R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24"><rect fill="currentColor" x="6" y="5" width="4.2" height="14" rx="1.3"/><rect fill="currentColor" x="13.8" y="5" width="4.2" height="14" rx="1.3"/></svg>)";
const char* kIconReplay = R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24"><path fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round" d="M4.5 12a7.5 7.5 0 1 0 2.2-5.3M4.5 4.5v4h4"/></svg>)";
const char* kIconVolume = R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24"><path fill="currentColor" d="M4 9.2v5.6c0 .4.3.7.7.7h3.1l4.4 3.7c.5.4 1.2 0 1.2-.6V5.4c0-.6-.7-1-1.2-.6L7.8 8.5H4.7c-.4 0-.7.3-.7.7z"/><path fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" d="M16.3 8.8a4.6 4.6 0 0 1 0 6.4M18.8 6.3a8.2 8.2 0 0 1 0 11.4"/></svg>)";
const char* kIconVolumeLow = R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24"><path fill="currentColor" d="M4 9.2v5.6c0 .4.3.7.7.7h3.1l4.4 3.7c.5.4 1.2 0 1.2-.6V5.4c0-.6-.7-1-1.2-.6L7.8 8.5H4.7c-.4 0-.7.3-.7.7z"/><path fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" d="M16.3 8.8a4.6 4.6 0 0 1 0 6.4"/></svg>)";
const char* kIconMuted = R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24"><path fill="currentColor" d="M4 9.2v5.6c0 .4.3.7.7.7h3.1l4.4 3.7c.5.4 1.2 0 1.2-.6V5.4c0-.6-.7-1-1.2-.6L7.8 8.5H4.7c-.4 0-.7.3-.7.7z"/><path fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" d="M16.5 9.5l5 5M21.5 9.5l-5 5"/></svg>)";
const char* kIconFull = R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24"><path fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round" d="M4.5 9V4.5H9M15 4.5h4.5V9M19.5 15v4.5H15M9 19.5H4.5V15"/></svg>)";
const char* kIconExitFull = R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24"><path fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round" d="M9 4.5V9H4.5M19.5 9H15V4.5M15 19.5V15h4.5M4.5 15H9v4.5"/></svg>)";
const char* kIconPip = R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24"><rect fill="none" stroke="currentColor" stroke-width="2" x="3" y="5" width="18" height="14" rx="2.5"/><rect fill="currentColor" x="12" y="11.5" width="6.5" height="5" rx="1.2"/></svg>)";
const char* kIconClose = R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24"><path fill="none" stroke="currentColor" stroke-width="2.4" stroke-linecap="round" d="M6.5 6.5l11 11M17.5 6.5l-11 11"/></svg>)";
const char* kIconBack = R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24"><rect fill="none" stroke="currentColor" stroke-width="2" x="3" y="5" width="18" height="14" rx="2.5"/><path fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" d="M14.5 9.5L9.5 14.5M9.5 10.5v4h4"/></svg>)";
const char* kIconAlert = R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24"><circle fill="none" stroke="currentColor" stroke-width="2" cx="12" cy="12" r="9"/><path fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" d="M12 7.5v5.5M12 16.4v.1"/></svg>)";

std::string lower(std::string s) {
    for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string formatTime(double t) {
    if (!std::isfinite(t) || t < 0) t = 0;
    long s = long(t + 1e-6);
    char buf[32];
    if (s >= 3600) snprintf(buf, sizeof buf, "%ld:%02ld:%02ld", s / 3600, (s / 60) % 60, s % 60);
    else snprintf(buf, sizeof buf, "%ld:%02ld", s / 60, s % 60);
    return buf;
}

std::string formatRate(double r) {
    char buf[16];
    if (std::fabs(r - std::round(r)) < 1e-6) snprintf(buf, sizeof buf, "%.0fx", r);
    else if (std::fabs(r * 10 - std::round(r * 10)) < 1e-6) snprintf(buf, sizeof buf, "%.1fx", r);
    else snprintf(buf, sizeof buf, "%.2fx", r);
    return buf;
}

float clampf(float v, float a, float b) { return std::max(a, std::min(b, v)); }

// Fit a w x h picture into a box, letterboxed.
void fit(float boxX, float boxY, float boxW, float boxH, float pw, float ph, float& x, float& y, float& w, float& h) {
    if (pw <= 0 || ph <= 0) { x = boxX; y = boxY; w = boxW; h = boxH; return; }
    float s = std::min(boxW / pw, boxH / ph);
    w = pw * s;
    h = ph * s;
    x = boxX + (boxW - w) / 2;
    y = boxY + (boxH - h) / 2;
}

} // namespace

// ------------------------------------------------------------------ sizing

bool Controls::rendered(DOMElement* el) {
    if (!el) return false;
    std::string t = lower(el->tagName());
    if (t == "video") return true;
    return t == "audio" && el->hasAttribute("controls");
}

void Controls::naturalSize(MediaRegistry* registry, DOMElement* el, float& w, float& h) {
    std::string t = lower(el->tagName());
    if (t == "audio") { w = 300; h = 54; return; }
    w = 300;
    h = 150;
    if (MediaElement* m = registry ? registry->find(el) : nullptr) {
        if (m->videoWidth() && m->videoHeight()) {
            w = float(m->videoWidth());
            h = float(m->videoHeight());
        }
    }
}

// ------------------------------------------------------------------ state

void Controls::setPage(MediaRegistry* registry) {
    if (registry == registry_) return;
    reset();
    registry_ = registry;
}

void Controls::setFramePages(std::vector<MediaRegistry*> registries) { framePages_ = std::move(registries); }

MediaRegistry* Controls::pageOf(const DOMElement* el) const {
    if (!el) return nullptr;
    if (registry_ && registry_->find(el)) return registry_;
    for (MediaRegistry* page : framePages_) if (page->find(el)) return page;
    return nullptr;
}

void Controls::forgetPage(const MediaRegistry* registry) {
    if (!registry) return;
    if (std::erase(framePages_, registry) > 0) reset();   // (its players' controls may be among those shown)
    if (registry_ == registry) setPage(nullptr);
    if (pipReturn_ == registry) pipReturn_ = nullptr;
    pips_.erase(std::remove_if(pips_.begin(), pips_.end(), [&](const PipEntry& e) { return e.registry == registry; }),
                pips_.end());
}

void Controls::beginFrame(MediaRegistry* registry, double now) {
    setPage(registry);
    now_ = now;
    hits_.swap(building_);
    building_.clear();
    auto alive = [&](DOMElement* el) { return pageOf(el) != nullptr; };
    if (!alive(fullscreen_)) fullscreen_ = nullptr;
    if (!alive(hovered_)) hovered_ = nullptr;
    if (!alive(lastUsed_)) lastUsed_ = nullptr;
    if (!alive(dragElement_)) { dragElement_ = nullptr; drag_ = Part::None; }
    ui_.erase(std::remove_if(ui_.begin(), ui_.end(), [&](const UiState& s) { return !alive(s.element); }), ui_.end());
    animating_ = false;
    videos_.clear();
}

void Controls::keepPip(const std::vector<MediaRegistry*>& open) {
    auto isOpen = [&](MediaRegistry* r) { return r && std::find(open.begin(), open.end(), r) != open.end(); };
    if (!isOpen(pipReturn_)) pipReturn_ = nullptr;
    // A closed tab's page is gone, with its registry: nothing of it may be touched
    pips_.erase(std::remove_if(pips_.begin(), pips_.end(),
                               [&](const PipEntry& e) { return !isOpen(e.registry) || !e.registry->find(e.element); }),
                pips_.end());
}

bool Controls::pipIn(const MediaRegistry* page) const {
    for (const auto& e : pips_) if (e.registry == page) return true;
    return false;
}

bool Controls::isPip(const DOMElement* el) const {
    for (const auto& e : pips_) if (el && e.element == el) return true;
    return false;
}

Controls::PipEntry* Controls::pipEntry(const DOMElement* el) {
    for (auto& e : pips_) if (el && e.element == el) return &e;
    return nullptr;
}

size_t Controls::pipIndexOfWindow(int window) const {
    for (size_t i = 0; i < pips_.size(); ++i) if (window > 0 && pips_[i].window == window) return i;
    return pips_.size();
}

MediaRegistry* Controls::registryOf(DOMElement* el) const {
    for (const auto& e : pips_) if (el && e.element == el) return e.registry;
    if (!framePages_.empty()) if (MediaRegistry* page = pageOf(el)) return page;
    return registry_;
}

void Controls::reset() {
    hits_.clear();
    building_.clear();
    ui_.clear();
    fullscreen_ = hovered_ = lastUsed_ = dragElement_ = nullptr;
    drag_ = Part::None;
}

Controls::UiState& Controls::ui(DOMElement* el) {
    for (auto& s : ui_) if (s.element == el) return s;
    ui_.push_back(UiState{});
    ui_.back().element = el;
    return ui_.back();
}

MediaElement* Controls::media(DOMElement* el) {
    MediaRegistry* registry = registryOf(el);
    return registry && el ? registry->find(el) : nullptr;
}

void Controls::addHit(float x, float y, float w, float h, Part part, DOMElement* el, float a, float b) {
    building_.push_back(Hit{x, y, w, h, part, el, a, b});
}

const Controls::Hit* Controls::hitAt(float x, float y) const {
    // the last painted is on top; the overlays only see their own
    for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
        if (x >= it->x && x < it->x + it->w && y >= it->y && y < it->y + it->h) return &*it;
    }
    return nullptr;
}

bool Controls::controlsVisible(DOMElement* el, MediaElement& m) const {
    for (const auto& s : ui_) {
        if (s.element != el) continue;
        if (s.speedMenu) return true;
        if (now_ - s.lastActivity < kHideAfter) return true;
    }
    if (drag_ != Part::None && dragElement_ == el) return true;
    return m.paused() || m.ended() || m.readyState() < MediaElement::HAVE_CURRENT_DATA;
}

// ------------------------------------------------------------------ actions

void Controls::togglePlay(DOMElement* el) {
    MediaElement* m = media(el);
    if (!m) return;
    UiState& s = ui(el);
    s.flash = now_;
    if (m->paused() || m->ended()) { m->play(); s.flashPlay = true; }
    else { m->pause(); s.flashPlay = false; }
}

void Controls::seekFromX(DOMElement* el, float x, float trackX, float trackW) {
    MediaElement* m = media(el);
    if (!m || trackW <= 0) return;
    double d = m->duration();
    if (!std::isfinite(d) || d <= 0) return;
    double f = clampf((x - trackX) / trackW, 0, 1);
    m->setCurrentTime(f * d);
}

void Controls::volumeFromX(DOMElement* el, float x, float trackX, float trackW) {
    MediaElement* m = media(el);
    if (!m || trackW <= 0) return;
    double v = clampf((x - trackX) / trackW, 0, 1);
    m->setVolume(std::round(v * 100) / 100);
    if (v > 0 && m->muted()) m->setMuted(false);
}

void Controls::toggleFullscreen(DOMElement* el) {
    MediaRegistry* page = pageOf(el);
    if (!page) return;   // only the page in front's
    fullscreen_ = fullscreen_ == el ? nullptr : el;
    if (fullscreen_ && isPip(el)) closePip(el, PipClose::Keep);
    ui(el).lastActivity = now_;
    page->dispatch(el, "fullscreenchange");
}

bool Controls::enterPip(DOMElement* el) {
    MediaRegistry* page = pageOf(el);
    if (!page || lower(el->tagName()) != "video") return false;
    if (isPip(el)) return true;
    // One per page: the page's other video goes back into it
    for (size_t i = 0; i < pips_.size(); ++i) {
        if (pips_[i].registry == page) {
            closePipAt(i, PipClose::Keep);
            break;
        }
    }
    if (pips_.size() >= kMaxPip) closePipAt(0, PipClose::Pause);
    PipEntry entry;
    entry.element = el;
    entry.registry = page;
    pips_.push_back(std::move(entry));
    if (fullscreen_ == el) {
        fullscreen_ = nullptr;
        page->dispatch(el, "fullscreenchange");
    }
    page->notePictureInPicture(el, true);
    return true;
}

void Controls::togglePip(DOMElement* el) {
    if (isPip(el)) closePip(el, PipClose::BackToTab);
    else enterPip(el);
}

void Controls::closePip(DOMElement* el, PipClose how) {
    for (size_t i = 0; i < pips_.size(); ++i) {
        if (pips_[i].element == el) {
            closePipAt(i, how);
            return;
        }
    }
}

void Controls::closePipAt(size_t i, PipClose how) {
    if (i >= pips_.size()) return;
    PipEntry entry = std::move(pips_[i]);
    pips_.erase(pips_.begin() + static_cast<std::ptrdiff_t>(i));
    MediaElement* m = entry.registry ? entry.registry->find(entry.element) : nullptr;
    if (!m) return;
    if (how == PipClose::Pause && !m->paused()) m->pause();
    if (how == PipClose::BackToTab) pipReturn_ = entry.registry;
    // Its page gets leavepictureinpicture with its next pump, also in the background
    entry.registry->notePictureInPicture(entry.element, false);
}

MediaRegistry* Controls::takePipReturn() { return std::exchange(pipReturn_, nullptr); }

void Controls::togglePipShortcut() {
    for (size_t i = 0; i < pips_.size(); ++i) {
        if (pips_[i].registry == registry_) {
            closePipAt(i, PipClose::BackToTab);
            return;
        }
    }
    DOMElement* best = nullptr;
    double bestScore = 0;
    for (const auto& entry : registry_ ? registry_->elements() : std::vector<MediaRegistry::Entry>{}) {
        if (!entry.media || !entry.media->videoWidth() || lower(entry.element->tagName()) != "video") continue;
        if (entry.element->hasAttribute("disablepictureinpicture")) continue;
        double score = double(entry.media->videoWidth()) * entry.media->videoHeight() * (entry.media->paused() ? 1 : 1e9);
        if (score > bestScore) {
            best = entry.element;
            bestScore = score;
        }
    }
    if (best) enterPip(best);
}

float Controls::pipAspect(size_t i) {
    MediaElement* m = i < pips_.size() ? media(pips_[i].element) : nullptr;
    return m && m->videoWidth() && m->videoHeight() ? float(m->videoWidth()) / float(m->videoHeight()) : 16.0f / 9.0f;
}

// ------------------------------------------------------------------ painting

void Controls::paintVideoFrame(const Painter& p, DOMElement* el, MediaElement& m, float x, float y, float w, float h,
                               bool fill) {
    if (fill) p.rect(x, y, w, h, 0x000000, 255);
    const nxmedia::VideoFrame* frame = m.player().currentVideoFrame();
    MediaRegistry* registry = registryOf(el);
    MediaRegistry::PaintState* ps = registry ? registry->paintState(el) : nullptr;
    if (!frame || !ps || frame->rgba.empty()) return;
    uint64_t v = m.player().videoFrameVersion();
    if (!ps->textureId || ps->version != v) {
        ps->textureId = p.upload(ps->textureId, int(frame->width), int(frame->height), frame->rgba.data());
        ps->version = v;
    }
    if (!ps->textureId) return;
    float fx, fy, fw, fh;
    fit(x, y, w, h, float(frame->width), float(frame->height), fx, fy, fw, fh);
    p.texture(fx, fy, fw, fh, ps->textureId);
}

void Controls::paintStatus(const Painter& p, MediaElement& m, float x, float y, float w, float h) {
    float cx = x + w / 2, cy = y + h / 2;
    if (m.errorCode() != MediaElement::MEDIA_ERR_NONE) {
        p.rect(x, y, w, h, 0x0B0910, 235);
        float icon = std::min(40.0f, h * 0.3f);
        p.icon("m-alert", kIconAlert, cx - icon / 2, cy - icon - 6, icon, 0xF0A3B5);
        bool ffmpeg = m.player().info().needsFfmpeg;
        std::string msg = ffmpeg ? "This format needs FFmpeg"
                        : m.errorCode() == MediaElement::MEDIA_ERR_DECODE ? "This video can't be decoded"
                                                                          : "Zepra can't play this file";
        float tw = p.textWidth(msg, 14);
        if (w > 120) p.text(msg, cx - tw / 2, cy + 16, kWhite, 14);
        std::string detail = ffmpeg ? "Install FFmpeg (libavcodec) on this computer to play it" : m.errorMessage();
        if (detail.size() > 70) detail = detail.substr(0, 67) + "...";
        float dw = p.textWidth(detail, 11);
        if (w > 200 && h > 110 && dw < w - 16) p.text(detail, cx - dw / 2, cy + 34, kSoft, 11);
        return;
    }
    // the file has a video track we can't decode, but the sound plays
    if (m.readyState() >= MediaElement::HAVE_METADATA && !m.player().info().videoError.empty() && h >= 60) {
        bool ffmpeg = m.player().info().needsFfmpeg;
        std::string msg = ffmpeg ? "Video needs FFmpeg - playing the sound only" : "Can't decode this video - playing the sound only";
        float tw = p.textWidth(msg, 13);
        if (tw < w - 24) {
            p.rrect(cx - tw / 2 - 14, y + 14, tw + 28, 30, 15, kGlass, 210);
            p.text(msg, cx - tw / 2, y + 34, kWhite, 13);
        }
    }
    bool busy = m.seeking() || (!m.paused() && m.readyState() < MediaElement::HAVE_FUTURE_DATA) ||
                (m.networkState() == MediaElement::NETWORK_LOADING && m.readyState() == MediaElement::HAVE_NOTHING);
    if (busy) {
        // spinner: eight dots, the bright one going round
        float r = std::min(18.0f, std::min(w, h) * 0.12f);
        int lead = int(now_ * 10) % 8;
        for (int i = 0; i < 8; ++i) {
            double a = i * 3.14159265 / 4 - 3.14159265 / 2;
            int age = (lead - i + 8) % 8;
            p.circle(cx + float(std::cos(a)) * r, cy + float(std::sin(a)) * r, std::max(1.5f, r * 0.16f), kWhite,
                     uint8_t(230 - age * 26));
        }
        animating_ = true;
    }
}

void Controls::paintSeekBar(const Painter& p, DOMElement* el, MediaElement& m, float x, float y, float w, bool dark) {
    UiState& s = ui(el);
    bool hot = (s.hoverSeekX >= 0) || (drag_ == Part::Seek && dragElement_ == el);
    float th = hot ? 6 : 4;
    double d = m.duration();
    bool known = std::isfinite(d) && d > 0;
    double t = m.currentTime();
    float played = known ? clampf(float(t / d), 0, 1) : 0;
    float buffered = known ? clampf(float(m.bufferedEnd() / d), 0, 1) : 0;
    float ty = y - th / 2;
    uint32_t track = dark ? kWhite : kCardTrack;
    p.rrect(x, ty, w, th, th / 2, track, dark ? 46 : 255);
    if (buffered > 0) p.rrect(x, ty, w * buffered, th, th / 2, dark ? kWhite : 0xD8CBE3, dark ? 70 : 255);
    if (played > 0) p.rrect(x, ty, std::max(th, w * played), th, th / 2, dark ? kAccentHi : kAccent, 255);
    // knob
    float kx = x + w * played;
    if (hot || !dark) {
        p.circle(kx, y, hot ? 8 : 6, dark ? kWhite : kAccent, 255);
        if (dark) p.circle(kx, y, hot ? 4 : 3, kAccent, 255);
    }
    // hover time bubble
    if (s.hoverSeekX >= 0 && known) {
        float hx = clampf(s.hoverSeekX, x, x + w);
        std::string label = formatTime((hx - x) / w * d);
        float lw = p.textWidth(label, 12) + 14;
        float bx = clampf(hx - lw / 2, x - 4, x + w - lw + 4);
        float by = y - 34;
        p.rrect(bx, by, lw, 22, 8, dark ? 0x000000 : kCardText, dark ? 200 : 235);
        p.text(label, bx + 7, by + 15, kWhite, 12);
        p.rect(hx - 0.5f, ty - 2, 1, th + 4, dark ? kWhite : kCardText, 140);
    }
    addHit(x - 6, y - 10, w + 12, 20, Part::Seek, el, x, w);
}

void Controls::paintSpeedMenu(const Painter& p, DOMElement* el, MediaElement& m, float ax, float ay, bool dark) {
    const float itemH = 26, menuW = 76;
    int n = int(sizeof kSpeeds / sizeof kSpeeds[0]);
    float mh = itemH * n + 8;
    float mx = ax - menuW / 2, my = ay - mh - 8;
    p.rrect(mx, my, menuW, mh, 10, dark ? kGlass : kCardBg, dark ? 235 : 255);
    if (!dark) p.rrect(mx, my, menuW, mh, 10, kCardBorder, 60);
    for (int i = 0; i < n; ++i) {
        float iy = my + 4 + i * itemH;
        bool cur = std::fabs(m.playbackRate() - kSpeeds[i]) < 1e-6;
        bool hov = mouseX_ >= mx && mouseX_ < mx + menuW && mouseY_ >= iy && mouseY_ < iy + itemH;
        if (cur) p.rrect(mx + 4, iy, menuW - 8, itemH, 7, kAccent, dark ? 200 : 40);
        else if (hov) p.rrect(mx + 4, iy, menuW - 8, itemH, 7, dark ? kWhite : kAccent, dark ? 30 : 20);
        std::string label = formatRate(kSpeeds[i]);
        float lw = p.textWidth(label, 12);
        p.text(label, mx + (menuW - lw) / 2, iy + 17, dark ? kWhite : (cur ? kAccent : kCardText), 12);
        addHit(mx, iy, menuW, itemH, Part::SpeedItem, el, float(kSpeeds[i]), 0);
    }
}

void Controls::paintVideoControls(const Painter& p, DOMElement* el, MediaElement& m, float x, float y, float w, float h,
                                  bool overlay) {
    UiState& s = ui(el);
    // the whole box toggles play; double click goes fullscreen
    addHit(x, y, w, h, Part::Surface, el);
    if (m.errorCode() != MediaElement::MEDIA_ERR_NONE) return;

    float cx = x + w / 2, cy = y + h / 2;
    bool visible = controlsVisible(el, m);

    // the middle: a big play button while paused, a pulse on toggle
    double since = now_ - s.flash;
    if (since < 0.6) {
        float a = float(1 - since / 0.6);
        float r = 28 + float(since) * 30;
        p.circle(cx, cy, r, 0x000000, uint8_t(120 * a));
        p.icon(s.flashPlay ? "m-play" : "m-pause", s.flashPlay ? kIconPlay : kIconPause, cx - 14, cy - 14, 28, kWhite);
        animating_ = true;
    } else if ((m.paused() || m.ended()) && !m.seeking() && m.readyState() >= MediaElement::HAVE_METADATA &&
               std::min(w, h) >= 90) {
        float r = std::min(34.0f, std::min(w, h) * 0.18f);
        p.circle(cx, cy, r + 3, kWhite, 40);
        p.circle(cx, cy, r, kAccent, 235);
        float is = r * 0.95f;
        if (m.ended()) p.icon("m-replay", kIconReplay, cx - is / 2, cy - is / 2, is, kWhite);
        else p.icon("m-play", kIconPlay, cx - is / 2 + r * 0.06f, cy - is / 2, is, kWhite);
        addHit(cx - r, cy - r, 2 * r, 2 * r, Part::BigPlay, el);
    }
    if (!visible) return;

    // the glass bar
    float margin = clampf(w * 0.025f, 6, 16);
    float barH = 46;
    if (h < barH + 2 * margin) margin = std::max(0.0f, (h - barH) / 2);
    float bx = x + margin, by = y + h - margin - barH, bw = w - 2 * margin;
    if (bw < 120) return;
    p.rrect(bx, by, bw, barH, 15, kGlass, 196);
    p.rrect(bx, by, bw, 1, 0, kWhite, 18);

    float midY = by + barH / 2;
    float px = bx + 7;
    // play/pause
    const char* playIcon = m.ended() ? kIconReplay : (m.paused() ? kIconPlay : kIconPause);
    const char* playKey = m.ended() ? "m-replay" : (m.paused() ? "m-play" : "m-pause");
    bool hovPlay = mouseX_ >= px && mouseX_ < px + 32 && mouseY_ >= midY - 16 && mouseY_ < midY + 16;
    p.circle(px + 16, midY, 16, kAccent, hovPlay ? 255 : 225);
    p.icon(playKey, playIcon, px + 6, midY - 10, 20, kWhite);
    addHit(px, midY - 16, 32, 32, Part::Play, el);
    px += 32 + 12;

    // right side, from the edge inwards
    float rx = bx + bw - 8;
    auto iconButton = [&](const char* key, const char* svg, Part part) {
        rx -= 30;
        bool hov = mouseX_ >= rx && mouseX_ < rx + 30 && mouseY_ >= midY - 15 && mouseY_ < midY + 15;
        if (hov) p.circle(rx + 15, midY, 15, kWhite, 28);
        p.icon(key, svg, rx + 4, midY - 11, 22, hov ? kWhite : kSoft);
        addHit(rx, midY - 15, 30, 30, part, el);
        rx -= 2;
    };
    bool wide = bw >= 380, roomy = bw >= 300;
    bool isFull = fullscreen_ == el;
    iconButton(isFull ? "m-exitfull" : "m-full", isFull ? kIconExitFull : kIconFull, Part::Fullscreen);
    // On a narrow bar the speed pill goes first, picture-in-picture stays
    const bool pipButton = roomy && !overlay && m.videoWidth() && !el->hasAttribute("disablepictureinpicture");
    if (pipButton) iconButton("m-pip", kIconPip, Part::Pip);
    if (wide || (roomy && !pipButton)) {
        // speed pill
        std::string label = formatRate(m.playbackRate());
        float lw = p.textWidth(label, 12) + 16;
        rx -= lw;
        bool hov = (mouseX_ >= rx && mouseX_ < rx + lw && mouseY_ >= midY - 12 && mouseY_ < midY + 12) || s.speedMenu;
        p.rrect(rx, midY - 11, lw, 22, 11, kWhite, hov ? 46 : 22);
        p.text(label, rx + 8, midY + 4.5f, kWhite, 12);
        addHit(rx, midY - 13, lw, 26, Part::Speed, el);
        if (s.speedMenu) paintSpeedMenu(p, el, m, rx + lw / 2, by, true);
        rx -= 6;
    }
    // volume: the slider opens under the pointer
    {
        bool open = wide && (now_ - s.volumeOpen < 1.2 || (drag_ == Part::Volume && dragElement_ == el));
        float sliderW = open ? 64 : 0;
        if (open) {
            rx -= sliderW + 4;
            float vx = rx + 2, vw = sliderW - 4;
            float vol = m.muted() ? 0 : float(m.volume());
            p.rrect(vx, midY - 2, vw, 4, 2, kWhite, 50);
            p.rrect(vx, midY - 2, std::max(4.0f, vw * vol), 4, 2, kWhite, 230);
            p.circle(vx + vw * vol, midY, 6, kWhite, 255);
            addHit(vx - 4, midY - 10, vw + 8, 20, Part::Volume, el, vx, vw);
            animating_ = true;
        }
        const char* vIcon = m.muted() || m.volume() == 0 ? kIconMuted : (m.volume() < 0.5 ? kIconVolumeLow : kIconVolume);
        const char* vKey = m.muted() || m.volume() == 0 ? "m-muted" : (m.volume() < 0.5 ? "m-vollow" : "m-vol");
        iconButton(vKey, vIcon, Part::Mute);
    }

    // time and the seek bar in between
    double d = m.duration();
    std::string timeText = formatTime(m.currentTime()) + " / " + (std::isfinite(d) ? formatTime(d) : "--:--");
    float tw = p.textWidth(timeText, 12);
    float seekRight = rx - 10;
    if (seekRight - px > tw + 80) {
        p.text(timeText, seekRight - tw, midY + 4.5f, kSoft, 12);
        seekRight -= tw + 14;
    }
    if (seekRight - px > 40) paintSeekBar(p, el, m, px + 4, midY, seekRight - px - 4, true);
}

void Controls::paintAudioControls(const Painter& p, DOMElement* el, MediaElement& m, float x, float y, float w, float h) {
    UiState& s = ui(el);
    p.rrect(x, y, w, h, 14, kCardBorder, 255);
    p.rrect(x + 1, y + 1, w - 2, h - 2, 13, kCardBg, 255);
    float midY = y + h / 2;
    float px = x + 9;
    // play
    float r = std::min(18.0f, h / 2 - 7);
    const char* playIcon = m.ended() ? kIconReplay : (m.paused() ? kIconPlay : kIconPause);
    const char* playKey = m.ended() ? "m-replay" : (m.paused() ? "m-play" : "m-pause");
    bool hovPlay = std::hypot(mouseX_ - (px + r), mouseY_ - midY) < r;
    p.circle(px + r, midY, r, hovPlay ? kAccentHi : kAccent, 255);
    float is = r * 1.15f;
    p.icon(playKey, playIcon, px + r - is / 2 + (m.paused() && !m.ended() ? r * 0.05f : 0), midY - is / 2, is, kWhite);
    addHit(px, midY - r, 2 * r, 2 * r, Part::Play, el);
    px += 2 * r + 12;

    if (m.errorCode() != MediaElement::MEDIA_ERR_NONE) {
        p.icon("m-alert-a", kIconAlert, px, midY - 9, 18, 0xD9485F);
        p.text(m.player().info().needsFfmpeg ? "This format needs FFmpeg" : "Can't play this audio", px + 24, midY + 4.5f,
               kCardText, 12);
        return;
    }
    float rx = x + w - 8;
    // mute
    {
        rx -= 28;
        const char* vIcon = m.muted() || m.volume() == 0 ? kIconMuted : (m.volume() < 0.5 ? kIconVolumeLow : kIconVolume);
        const char* vKey = m.muted() || m.volume() == 0 ? "a-muted" : (m.volume() < 0.5 ? "a-vollow" : "a-vol");
        bool hov = mouseX_ >= rx && mouseX_ < rx + 28 && mouseY_ >= midY - 14 && mouseY_ < midY + 14;
        if (hov) p.circle(rx + 14, midY, 14, kAccent, 26);
        p.icon(vKey, vIcon, rx + 4, midY - 10, 20, hov ? kAccent : kCardSub);
        addHit(rx, midY - 14, 28, 28, Part::Mute, el);
    }
    if (w >= 280) {
        std::string label = formatRate(m.playbackRate());
        float lw = p.textWidth(label, 11) + 14;
        rx -= lw + 6;
        bool hov = (mouseX_ >= rx && mouseX_ < rx + lw && mouseY_ >= midY - 11 && mouseY_ < midY + 11) || s.speedMenu;
        p.rrect(rx, midY - 10, lw, 20, 10, kAccent, hov ? 46 : 22);
        p.text(label, rx + 7, midY + 4, kAccent, 11);
        addHit(rx, midY - 12, lw, 24, Part::Speed, el);
        if (s.speedMenu) paintSpeedMenu(p, el, m, rx + lw / 2, y, false);
    }
    double d = m.duration();
    std::string timeText = formatTime(m.currentTime()) + " / " + (std::isfinite(d) ? formatTime(d) : "--:--");
    float tw = p.textWidth(timeText, 11);
    float seekRight = rx - 10;
    if (seekRight - px > tw + 60) {
        p.text(timeText, seekRight - tw, midY + 4, kCardSub, 11);
        seekRight -= tw + 12;
    }
    if (seekRight - px > 30) paintSeekBar(p, el, m, px + 4, midY, seekRight - px - 4, false);
    if (m.seeking() || (!m.paused() && m.readyState() < MediaElement::HAVE_FUTURE_DATA)) animating_ = true;
}

void Controls::paintElement(const Painter& p, DOMElement* el, float x, float y, float w, float h) {
    MediaElement* m = media(el);
    if (!m || w <= 0 || h <= 0) return;
    bool video = lower(el->tagName()) == "video";
    bool controls = el->hasAttribute("controls");
    if (!m->paused()) animating_ = true;
    if (!video) {
        if (controls) paintAudioControls(p, el, *m, x, y, w, h);
        return;
    }
    p.pushClip(x, y, w, h);
    if (isPip(el) || fullscreen_ == el) {
        // the picture is elsewhere: say so in the box
        p.rect(x, y, w, h, 0x0B0910, 255);
        std::string msg = isPip(el) ? "Playing in picture-in-picture" : "Playing full window";
        float tw = p.textWidth(msg, 13);
        if (tw < w - 12) p.text(msg, x + (w - tw) / 2, y + h / 2 + 4, kSoft, 13);
        if (isPip(el) && controls) addHit(x, y, w, h, Part::BackFromPip, el);
        p.popClip();
        return;
    }
    paintVideoFrame(p, el, *m, x, y, w, h, controls || m->readyState() >= MediaElement::HAVE_METADATA);
    paintStatus(p, *m, x, y, w, h);
    if (controls) paintVideoControls(p, el, *m, x, y, w, h, false);
    else if (m->videoWidth() && w >= 160 && h >= 90 && !el->hasAttribute("disablepictureinpicture")) videos_.push_back({el, x, y, w, h});
    p.popClip();
}

void Controls::paintOverlays(const Painter& p, float W, float H, float topInset) {
    if (fullscreen_) {
        if (MediaElement* m = media(fullscreen_)) {
            p.rect(0, 0, W, H, 0x000000, 255);
            paintVideoFrame(p, fullscreen_, *m, 0, 0, W, H, true);
            paintStatus(p, *m, 0, 0, W, H);
            paintVideoControls(p, fullscreen_, *m, 0, 0, W, H, true);
            if (!m->paused()) animating_ = true;
        }
        return;
    }
    // No window of their own here: stacked up from the page's bottom right corner
    float bottom = H - 18;
    for (auto& entry : pips_) {
        if (entry.window != -1) continue;
        MediaElement* m = media(entry.element);
        if (!m) continue;
        float pw = std::min(360.0f, W * 0.4f), ph = pw / std::max(0.2f, m->videoWidth() && m->videoHeight()
                                                                        ? float(m->videoWidth()) / float(m->videoHeight())
                                                                        : 16.0f / 9.0f);
        float x = W - pw - 18, y = bottom - ph;
        if (y < topInset + 8) break;   // no room for more
        bottom = y - 12;
        // shadow and frame
        for (int i = 3; i >= 1; --i) p.rrect(x - i * 2, y - i * 2 + 3, pw + i * 4, ph + i * 4, 14 + i * 2, 0x000000, uint8_t(18 * i));
        p.rrect(x - 1, y - 1, pw + 2, ph + 2, 13, 0x2A2233, 255);
        p.pushClip(x, y, pw, ph);
        addHit(x, y, pw, ph, Part::Surface, entry.element);
        paintPipContents(p, entry.element, *m, x, y, pw, ph, mouseX_, mouseY_, building_);
        p.popClip();
        if (!m->paused()) animating_ = true;
    }
    paintPipToggle(p, topInset);
}

// On a video the page has its own controls for: a button that pops it out,
// while the mouse is over the video
void Controls::paintPipToggle(const Painter& p, float topInset) {
    for (auto v = videos_.rbegin(); v != videos_.rend(); ++v) {
        if (isPip(v->element) || mouseX_ < v->x || mouseX_ >= v->x + v->w || mouseY_ < std::max(v->y, topInset) ||
            mouseY_ >= v->y + v->h) continue;
        const float size = 36, x = v->x + v->w - size - 12, y = v->y + v->h / 2 - size / 2;
        if (y < topInset) return;
        bool hover = mouseX_ >= x && mouseX_ < x + size && mouseY_ >= y && mouseY_ < y + size;
        p.rrect(x, y, size, size, 10, hover ? kAccent : kGlass, hover ? 240 : 190);
        p.icon("m-pip", kIconPip, x + 7, y + 7, 22, kWhite);
        addHit(x, y, size, size, Part::Pip, v->element);
        return;
    }
}

void Controls::paintPipContents(const Painter& p, DOMElement* el, MediaElement& m, float x, float y, float w, float h,
                                float mouseX, float mouseY, std::vector<Hit>& hits) {
    paintVideoFrame(p, el, m, x, y, w, h, true);
    paintStatus(p, m, x, y, w, h);
    bool hover = mouseX >= x && mouseX < x + w && mouseY >= y && mouseY < y + h;
    if (!hover && !m.paused()) return;
    p.rect(x, y, w, h, 0x000000, 70);
    auto over = [&](float bx, float by, float size) {
        return mouseX >= bx && mouseX < bx + size && mouseY >= by && mouseY < by + size;
    };
    const float cx = x + w / 2, cy = y + h / 2;
    p.circle(cx, cy, 24, over(cx - 24, cy - 24, 48) ? kAccentHi : kAccent, 230);
    const bool ended = m.ended();
    p.icon(ended ? "m-replay" : m.paused() ? "m-play" : "m-pause", ended ? kIconReplay : m.paused() ? kIconPlay : kIconPause,
           cx - 12, cy - 12, 24, kWhite);
    hits.push_back(Hit{cx - 24, cy - 24, 48, 48, Part::Play, el});
    auto corner = [&](float bx, const char* key, const char* svg, Part part) {
        p.circle(bx + 14, y + 26, 14, over(bx, y + 12, 28) ? kAccent : 0x000000, over(bx, y + 12, 28) ? 230 : 140);
        p.icon(key, svg, bx + 5, y + 17, 18, kWhite);
        hits.push_back(Hit{bx, y + 12, 28, 28, part, el});
    };
    corner(x + w - 40, "m-close", kIconClose, Part::ClosePip);
    corner(x + 12, "m-back", kIconBack, Part::BackFromPip);
    // thin progress line along the bottom
    double d = m.duration();
    if (std::isfinite(d) && d > 0) {
        float f = clampf(float(m.currentTime() / d), 0, 1);
        p.rect(x, y + h - 3, w, 3, kWhite, 50);
        p.rect(x, y + h - 3, w * f, 3, kAccentHi, 255);
    }
}

void Controls::paintPip(size_t i, const Painter& p, float w, float h) {
    if (i >= pips_.size()) return;
    PipEntry& entry = pips_[i];
    MediaElement* m = media(entry.element);
    if (!m) return;
    // A background tab's players tick at its slower pace: take the frame due now
    if (entry.registry != registry_) m->player().update();
    entry.hits.clear();
    paintPipContents(p, entry.element, *m, 0, 0, w, h, entry.mouseX, entry.mouseY, entry.hits);
}

bool Controls::pipMouse(size_t i, MouseAction action, float x, float y) {
    if (i >= pips_.size()) return false;
    PipEntry& entry = pips_[i];
    entry.mouseX = x;
    entry.mouseY = y;
    if (action != MouseAction::Down) return false;
    for (auto it = entry.hits.rbegin(); it != entry.hits.rend(); ++it) {
        if (x < it->x || x >= it->x + it->w || y < it->y || y >= it->y + it->h) continue;
        if (it->part == Part::Play) togglePlay(entry.element);
        else closePipAt(i, it->part == Part::ClosePip ? PipClose::Pause : PipClose::BackToTab);
        return true;
    }
    return false;
}

void Controls::pipMouseLeft(size_t i) {
    if (i >= pips_.size()) return;
    pips_[i].mouseX = pips_[i].mouseY = -1;
}

void Controls::pipPlayPause(size_t i) {
    if (i < pips_.size()) togglePlay(pips_[i].element);
}

// ------------------------------------------------------------------ input

MediaRegistry* Controls::pageAt(float x, float y) const {
    const Hit* h = hitAt(x, y);
    return h ? registryOf(h->element) : nullptr;
}

MediaRegistry* Controls::pageOfKeys() const {
    DOMElement* el = keyTarget();
    return el ? registryOf(el) : nullptr;
}

DOMElement* Controls::keyTarget() const {
    if (fullscreen_) return fullscreen_;
    if (hovered_ && hovered_->hasAttribute("controls")) return hovered_;
    if (lastUsed_ && lastUsed_->hasAttribute("controls")) return lastUsed_;
    return nullptr;
}

bool Controls::mouse(MouseAction action, float x, float y, float wheelDelta) {
    (void)wheelDelta;
    mouseX_ = x;
    mouseY_ = y;
    const Hit* h = hitAt(x, y);
    if (action == MouseAction::Move) {
        hovered_ = h ? h->element : nullptr;
        for (auto& s : ui_) s.hoverSeekX = -1;
        if (h) {
            UiState& s = ui(h->element);
            s.lastActivity = now_;
            if (h->part == Part::Seek) s.hoverSeekX = x;
            if (h->part == Part::Mute || h->part == Part::Volume) s.volumeOpen = now_;
        }
        if (drag_ == Part::Seek && dragElement_) {
            seekFromX(dragElement_, x, dragTrackX_, dragTrackW_);
            ui(dragElement_).hoverSeekX = clampf(x, dragTrackX_, dragTrackX_ + dragTrackW_);
            return true;
        }
        if (drag_ == Part::Volume && dragElement_) {
            volumeFromX(dragElement_, x, dragTrackX_, dragTrackW_);
            ui(dragElement_).volumeOpen = now_;
            return true;
        }
        return false;
    }
    if (action == MouseAction::Up) {
        if (drag_ != Part::None) {
            if (drag_ == Part::Seek && dragElement_ && resumeAfterDrag_) {
                if (MediaElement* m = media(dragElement_)) m->play();
            }
            drag_ = Part::None;
            dragElement_ = nullptr;
            return true;
        }
        return h && h->part != Part::Surface ? true : (h && h->element->hasAttribute("controls"));
    }
    if (action == MouseAction::Wheel) return false;

    // Down
    if (!h) {
        for (auto& s : ui_) s.speedMenu = false;
        return false;
    }
    DOMElement* el = h->element;
    MediaElement* m = media(el);
    if (!m) return false;
    lastUsed_ = el;
    UiState& s = ui(el);
    s.lastActivity = now_;
    if (h->part != Part::Speed && h->part != Part::SpeedItem) s.speedMenu = false;
    switch (h->part) {
    case Part::Surface: {
        bool controls = el->hasAttribute("controls") || el == fullscreen_ || isPip(el);
        if (!controls) return false;
        if (now_ - s.lastClick < 0.35 && !isPip(el)) {
            // double click: undo the first click's toggle, go fullscreen
            togglePlay(el);
            toggleFullscreen(el);
            s.lastClick = -10;
        } else {
            togglePlay(el);
            s.lastClick = now_;
        }
        return true;
    }
    case Part::Play:
    case Part::BigPlay:
        togglePlay(el);
        return true;
    case Part::Seek:
        drag_ = Part::Seek;
        dragElement_ = el;
        dragTrackX_ = h->a;
        dragTrackW_ = h->b;
        resumeAfterDrag_ = !m->paused();
        if (resumeAfterDrag_) m->pause();
        seekFromX(el, x, h->a, h->b);
        return true;
    case Part::Volume:
        drag_ = Part::Volume;
        dragElement_ = el;
        dragTrackX_ = h->a;
        dragTrackW_ = h->b;
        volumeFromX(el, x, h->a, h->b);
        return true;
    case Part::Mute:
        m->setMuted(!m->muted());
        if (!m->muted() && m->volume() == 0) m->setVolume(0.5);
        s.volumeOpen = now_;
        return true;
    case Part::Speed:
        s.speedMenu = !s.speedMenu;
        return true;
    case Part::SpeedItem:
        m->setPlaybackRate(h->a);
        s.speedMenu = false;
        return true;
    case Part::Pip:
        togglePip(el);
        return true;
    case Part::Fullscreen:
        toggleFullscreen(el);
        return true;
    case Part::ClosePip:
        closePip(el, PipClose::Pause);
        return true;
    case Part::BackFromPip:
        togglePip(el);
        return true;
    case Part::None:
        break;
    }
    return false;
}

bool Controls::key(const std::string& k, bool ctrlOrMeta) {
    if (ctrlOrMeta) return false;
    if (k == "Escape") {
        if (fullscreen_) { toggleFullscreen(fullscreen_); return true; }
        for (auto& s : ui_) if (s.speedMenu) { s.speedMenu = false; return true; }
        return false;
    }
    DOMElement* el = keyTarget();
    MediaElement* m = media(el);
    if (!m) return false;
    ui(el).lastActivity = now_;
    double d = m->duration();
    auto seekBy = [&](double delta) {
        double t = m->currentTime() + delta;
        if (std::isfinite(d)) t = std::min(t, d);
        m->setCurrentTime(std::max(0.0, t));
    };
    std::string lk = k.size() == 1 ? lower(k) : k;
    if (lk == " " || lk == "k") { togglePlay(el); return true; }
    if (lk == "ArrowLeft") { seekBy(-5); return true; }
    if (lk == "ArrowRight") { seekBy(5); return true; }
    if (lk == "j") { seekBy(-10); return true; }
    if (lk == "l") { seekBy(10); return true; }
    if (lk == "ArrowUp" || lk == "ArrowDown") {
        double v = m->volume() + (lk == "ArrowUp" ? 0.1 : -0.1);
        m->setVolume(std::round(std::clamp(v, 0.0, 1.0) * 10) / 10);
        if (m->muted() && lk == "ArrowUp") m->setMuted(false);
        ui(el).volumeOpen = now_;
        return true;
    }
    if (lk == "m") { m->setMuted(!m->muted()); ui(el).volumeOpen = now_; return true; }
    if (lk == "f") { if (lower(el->tagName()) == "video") toggleFullscreen(el); return true; }
    if (lk == "Home") { m->setCurrentTime(0); return true; }
    if (lk == "End" && std::isfinite(d)) { m->setCurrentTime(d); return true; }
    if (lk.size() == 1 && lk[0] >= '0' && lk[0] <= '9' && std::isfinite(d)) {
        m->setCurrentTime(d * (lk[0] - '0') / 10.0);
        return true;
    }
    if (lk == ">" || lk == "<") {
        int n = int(sizeof kSpeeds / sizeof kSpeeds[0]);
        int cur = 2;
        for (int i = 0; i < n; ++i) if (std::fabs(m->playbackRate() - kSpeeds[i]) < 1e-6) cur = i;
        cur = std::clamp(cur + (lk == ">" ? 1 : -1), 0, n - 1);
        m->setPlaybackRate(kSpeeds[cur]);
        return true;
    }
    return false;
}

// ------------------------------------------------------------------ viewer

bool isPlayableMedia(const std::string& url, const std::string& mimeType, bool* video) {
    std::string m = lower(mimeType);
    auto semi = m.find(';');
    if (semi != std::string::npos) m.resize(semi);
    while (!m.empty() && m.back() == ' ') m.pop_back();
    if (m.rfind("video/", 0) == 0 || m.rfind("audio/", 0) == 0) {
        if (video) *video = m.rfind("video/", 0) == 0;
        if (!nxmedia::canPlayType(m).empty()) return true;
    }
    std::string u = lower(url);
    auto q = u.find_first_of("?#");
    if (q != std::string::npos) u.resize(q);
    auto dot = u.rfind('.');
    if (dot == std::string::npos || u.find('/', dot) != std::string::npos) return false;
    std::string ext = u.substr(dot + 1);
    static const char* videoExt[] = {"mp4", "m4v", "mov", "webm", "mkv", "ogv"};
    static const char* audioExt[] = {"mp3", "wav", "flac", "ogg", "oga", "opus", "m4a", "aac", "aif", "aiff"};
    for (const char* e : videoExt) if (ext == e) { if (video) *video = true; return true; }
    for (const char* e : audioExt) if (ext == e) { if (video) *video = false; return true; }
    return false;
}

static std::string escapeHtml(const std::string& s) {
    std::string o;
    for (char c : s) {
        switch (c) {
        case '&': o += "&amp;"; break;
        case '<': o += "&lt;"; break;
        case '>': o += "&gt;"; break;
        case '"': o += "&quot;"; break;
        default: o += c;
        }
    }
    return o;
}

std::string viewerPage(const std::string& url, bool video, const std::string& title) {
    std::string u = escapeHtml(url), t = escapeHtml(title);
    if (video) {
        return "<!DOCTYPE html><html><head><meta charset='utf-8'><title>" + t + "</title><style>"
               "html,body{margin:0;background:#0b0a10;height:100%}"
               "body{display:flex;align-items:center;justify-content:center}"
               "video{display:block;width:100%;height:100%;background:#000}"
               "</style></head><body><video controls autoplay src=\"" + u + "\"></video></body></html>";
    }
    return "<!DOCTYPE html><html><head><meta charset='utf-8'><title>" + t + "</title><style>"
           "html,body{margin:0;background:#f4eff7;height:100%;font-family:sans-serif}"
           "body{display:flex;align-items:center;justify-content:center}"
           ".card{background:#fff;border:1px solid #e4d8e6;border-radius:20px;padding:28px 28px 24px;width:560px}"
           ".kind{color:#8b5cf6;font-size:12px;letter-spacing:1px;margin:0 0 6px}"
           "h1{color:#2a2233;font-size:20px;font-weight:600;margin:0 0 18px;overflow:hidden}"
           "audio{display:block;width:560px;height:56px}"
           "</style></head><body><div class='card'><p class='kind'>AUDIO</p><h1>" + t +
           "</h1><audio controls autoplay src=\"" + u + "\"></audio></div></body></html>";
}

} // namespace ZepraBrowser::Media
