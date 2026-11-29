// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file media_panel.cpp
 * @brief DevTools "Media": every <video>/<audio> of the page (and each
 *        new Audio()) with its source, container and codecs, which decoder
 *        plays it, resolution, time, buffered and played ranges, states,
 *        errors, playback statistics and its recent events.
 */

#include "devtools_panel.hpp"
#include "panel_internal.hpp"

#include "browser/dom.hpp"
#include "nxmedia/decoder.h"
#include "nxmedia/media_element.h"
#include "scripting/media_bindings.hpp"
#include "scripting/script_context.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace ZepraBrowser::DevTools {

namespace {

const char* readyName(int s) {
    static const char* n[] = {"HAVE_NOTHING", "HAVE_METADATA", "HAVE_CURRENT_DATA", "HAVE_FUTURE_DATA", "HAVE_ENOUGH_DATA"};
    return s >= 0 && s <= 4 ? n[s] : "?";
}

const char* networkName(int s) {
    static const char* n[] = {"NETWORK_EMPTY", "NETWORK_IDLE", "NETWORK_LOADING", "NETWORK_NO_SOURCE"};
    return s >= 0 && s <= 3 ? n[s] : "?";
}

const char* errorName(int c) {
    static const char* n[] = {"", "MEDIA_ERR_ABORTED", "MEDIA_ERR_NETWORK", "MEDIA_ERR_DECODE", "MEDIA_ERR_SRC_NOT_SUPPORTED"};
    return c >= 0 && c <= 4 ? n[c] : "?";
}

std::string seconds(double t) {
    if (std::isnan(t)) return "NaN";
    if (std::isinf(t)) return "Infinity";
    char buf[32];
    snprintf(buf, sizeof buf, "%.3f s", t);
    return buf;
}

std::string fileName(const std::string& url) {
    std::string u = url.substr(0, url.find_first_of("?#"));
    size_t slash = u.find_last_of('/');
    std::string name = slash == std::string::npos ? u : u.substr(slash + 1);
    return name.empty() ? url : name;
}

struct Status { const char* label; uint32_t color; };

Status statusOf(const nxmedia::MediaElement& m) {
    if (m.errorCode()) return {"error", kErrorText};
    if (m.ended()) return {"ended", kMuted};
    if (m.seeking()) return {"seeking", kWarnText};
    if (!m.paused() && m.readyState() < nxmedia::MediaElement::HAVE_FUTURE_DATA) return {"waiting", kWarnText};
    if (!m.paused()) return {"playing", kOk};
    if (m.networkState() == nxmedia::MediaElement::NETWORK_LOADING) return {"loading", kAccent};
    if (m.networkState() == nxmedia::MediaElement::NETWORK_EMPTY) return {"empty", kMuted};
    return {"paused", kText};
}

} // namespace

void DevToolsPanel::drawMedia(const Painter& p, const Page& page, const Rect& area, float mouseX, float mouseY) {
    mediaRows_.clear();
    Zepra::WebCore::MediaRegistry* registry = page.script ? page.script->media() : nullptr;
    std::vector<Zepra::WebCore::MediaRegistry::Entry> entries;
    if (registry) entries = registry->elements();
    if (entries.empty()) {
        p.text("No <video> or <audio> on this page.", area.x + 16, area.y + 28, kMuted, kFont);
        mediaSelected_ = nullptr;
        return;
    }
    bool selectedAlive = false;
    for (auto& e : entries) if (e.element == mediaSelected_) selectedAlive = true;
    if (!selectedAlive) mediaSelected_ = entries.front().element;

    // ---- list
    float listW = std::min(300.0f, area.w * 0.32f);
    mediaList_ = {area.x, area.y, listW, area.h};
    p.rect(area.x + listW, area.y, 1, area.h, kBorder, 255);
    float y = area.y + 4;
    for (auto& e : entries) {
        Rect r{area.x, y, listW, 38};
        bool sel = e.element == mediaSelected_;
        if (sel) p.rect(r.x, r.y, r.w, r.h, kSelection, 255);
        else if (r.contains(mouseX, mouseY)) p.rect(r.x, r.y, r.w, r.h, kHover, 255);
        const nxmedia::MediaElement& m = *e.media;
        // a small film/note glyph
        float gx = r.x + 10, gy = r.y + 10;
        if (m.isVideo()) {
            p.rect(gx, gy + 2, 14, 10, kTag, 255);
            p.triangle(gx + 14, gy + 7, gx + 19, gy + 3, gx + 19, gy + 11, kTag);
        } else {
            p.rect(gx + 9, gy, 2, 11, kAttrName, 255);
            p.rect(gx + 3, gy + 8, 7, 5, kAttrName, 255);
        }
        std::string name = std::string(m.isVideo() ? "<video> " : "<audio> ") + fileName(m.currentSrc());
        if (m.currentSrc().empty()) name = m.isVideo() ? "<video> (no source)" : "<audio> (no source)";
        float maxW = listW - 44;
        while (name.size() > 4 && p.textWidth(name, kFont) > maxW) name = name.substr(0, name.size() - 4) + "...";
        p.text(name, r.x + 34, r.y + 16, kText, kFont);
        Status st = statusOf(m);
        double d = m.duration();
        std::string line = std::string(st.label) + "  " + seconds(m.currentTime()).substr(0, 8) +
                           (std::isfinite(d) ? " / " + seconds(d) : "");
        p.text(line, r.x + 34, r.y + 31, st.color, kSmallFont);
        mediaRows_.push_back({r, e.element});
        y += 40;
    }

    // ---- details of the selected element
    const nxmedia::MediaElement* m = nullptr;
    for (auto& e : entries) if (e.element == mediaSelected_) m = e.media;
    if (!m) return;
    mediaDetail_ = {area.x + listW + 1, area.y, area.w - listW - 1, area.h};
    p.pushClip(mediaDetail_.x, mediaDetail_.y, mediaDetail_.w, mediaDetail_.h);
    float x = mediaDetail_.x + 16, keyW = 170;
    y = mediaDetail_.y + 8 - mediaDetailScroll_;
    auto section = [&](const std::string& title) {
        y += 8;
        p.text(title, x, y + 12, kAccent, kSmallFont);
        p.rect(x, y + 17, mediaDetail_.w - 32, 1, kBorder, 255);
        y += 22;
    };
    auto row = [&](const std::string& key, const std::string& value, uint32_t color = kText) {
        p.text(key, x, y + 13, kMuted, kFont);
        std::string v = value;
        float maxW = mediaDetail_.w - keyW - 40;
        while (v.size() > 4 && p.textWidth(v, kFont) > maxW) v = v.substr(0, v.size() - 4) + "...";
        p.text(v, x + keyW, y + 13, color, kFont);
        y += kRowH;
    };

    const auto& player = m->player();
    nxmedia::MediaInfo info = player.info();
    nxmedia::PlayerStats stats = player.stats();

    section("SOURCE");
    row("currentSrc", m->currentSrc().empty() ? "(none)" : m->currentSrc(), kAttrValue);
    if (info.container != nxmedia::Container::Unknown) row("container", nxmedia::containerName(info.container));

    section("STATE");
    Status st = statusOf(*m);
    row("status", st.label, st.color);
    row("currentTime", seconds(m->currentTime()));
    row("duration", seconds(m->duration()));
    {
        double b = m->bufferedEnd();
        row("buffered", b > 0 ? "[0, " + seconds(b) + "]  (whole file in memory)" : "none");
        std::string played;
        for (auto& r : m->played()) {
            char buf[64];
            snprintf(buf, sizeof buf, "%s[%.2f, %.2f]", played.empty() ? "" : " ", r.first, r.second);
            played += buf;
        }
        row("played", played.empty() ? "none" : played);
    }
    row("readyState", std::to_string(m->readyState()) + "  " + readyName(m->readyState()));
    row("networkState", std::to_string(m->networkState()) + "  " + networkName(m->networkState()));
    {
        char buf[96];
        snprintf(buf, sizeof buf, "%.2f%s   rate %.2fx", m->volume(), m->muted() ? " (muted)" : "", m->playbackRate());
        row("volume", buf);
    }
    row("flags", std::string(m->autoplay() ? "autoplay " : "") + (m->loop() ? "loop " : "") +
                     (m->seeking() ? "seeking " : "") + (m->paused() ? "paused" : "playing"));
    if (m->errorCode()) {
        row("error", std::to_string(m->errorCode()) + "  " + errorName(m->errorCode()), kErrorText);
        row("message", m->errorMessage(), kErrorText);
    }

    if (info.hasVideo || info.video.codec != nxmedia::Codec::Unknown) {
        section("VIDEO");
        row("codec", info.video.codecString.empty() ? nxmedia::codecName(info.video.codec)
                                                    : info.video.codecString + "  (" + nxmedia::codecName(info.video.codec) + ")");
        row("decoder", info.hasVideo ? info.videoDecoder : "none: " + info.videoError, info.hasVideo ? kText : kErrorText);
        row("resolution", std::to_string(info.video.width) + " x " + std::to_string(info.video.height));
        if (info.video.frameRate > 0) {
            char buf[32];
            snprintf(buf, sizeof buf, "%.3g fps", info.video.frameRate);
            row("frame rate", buf);
        }
        row("frames", std::to_string(stats.videoFramesDecoded) + " decoded, " + std::to_string(stats.videoFramesShown) +
                          " shown, " + std::to_string(stats.videoFramesDropped) + " dropped",
            stats.videoFramesDropped > stats.videoFramesShown / 10 + 2 ? kWarnText : kText);
    }
    if (info.hasAudio || info.audio.codec != nxmedia::Codec::Unknown) {
        section("AUDIO");
        row("codec", info.audio.codecString.empty() ? nxmedia::codecName(info.audio.codec)
                                                    : info.audio.codecString + "  (" + nxmedia::codecName(info.audio.codec) + ")");
        row("decoder", info.hasAudio ? info.audioDecoder : "none: " + info.audioError, info.hasAudio ? kText : kErrorText);
        row("format", std::to_string(info.audio.sampleRate) + " Hz, " + std::to_string(info.audio.channels) + " ch");
        row("output", stats.audioOutput.empty() ? "(not started)" : "NXAudio / " + stats.audioOutput);
        row("underruns", std::to_string(stats.audioUnderruns), stats.audioUnderruns > 5 ? kWarnText : kText);
    }
    if (info.container != nxmedia::Container::Unknown) {
        section("ENGINE");
        row("system codecs", nxmedia::avcodecAvailable() ? "libavcodec " + nxmedia::avcodecVersion() : "not installed (own decoders only)");
    }

    const auto& events = m->recentEvents();
    if (!events.empty()) {
        section("EVENTS");
        double last = events.back().time;
        for (auto it = events.rbegin(); it != events.rend(); ++it) {
            char buf[32];
            snprintf(buf, sizeof buf, "-%.2f s", last - it->time);
            row(buf, it->name, it->name == "error" ? kErrorText : kTag);
        }
    }
    float contentH = (y + mediaDetailScroll_) - mediaDetail_.y + 12;
    mediaDetailMax_ = std::max(0.0f, contentH - mediaDetail_.h);
    p.popClip();
}

void DevToolsPanel::onMediaClick(float x, float y, const Page&) {
    for (const auto& [r, el] : mediaRows_) {
        if (r.contains(x, y)) {
            if (mediaSelected_ != el) mediaDetailScroll_ = 0;
            mediaSelected_ = el;
            return;
        }
    }
}

} // namespace ZepraBrowser::DevTools
