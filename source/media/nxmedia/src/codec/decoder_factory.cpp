// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Picks a decoder for a track and answers canPlayType.

#include "nxmedia/decoder.h"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace nxmedia {

static bool isPcm(Codec c) {
    switch (c) {
    case Codec::PCM_S16LE: case Codec::PCM_S24LE: case Codec::PCM_S32LE: case Codec::PCM_F32LE:
    case Codec::PCM_U8: case Codec::PCM_S16BE: case Codec::PCM_S24BE: case Codec::PCM_S32BE:
        return true;
    default:
        return false;
    }
}

std::unique_ptr<AudioDecoder> createAudioDecoder(const TrackInfo& t, std::string* error) {
    std::unique_ptr<AudioDecoder> d;
    if (isPcm(t.codec)) d = createPcmDecoder();
    else if (t.codec == Codec::FLAC) d = createFlacDecoder();
    else if (t.codec == Codec::MP3) d = createMp3Decoder();
    else if (t.codec == Codec::Vorbis) d = createVorbisDecoder();
    else d = createAvcodecAudioDecoder();
    if (!d) {
        if (error) *error = std::string(codecName(t.codec)) + " audio needs FFmpeg (libavcodec), which isn't installed";
        return nullptr;
    }
    if (!d->open(t)) {
        if (error) *error = d->error();
        return nullptr;
    }
    return d;
}

std::unique_ptr<VideoDecoder> createVideoDecoder(const TrackInfo& t, std::string* error) {
    auto d = createAvcodecVideoDecoder();
    if (!d) {
        if (error) *error = std::string(codecName(t.codec)) + " video needs FFmpeg (libavcodec), which isn't installed";
        return nullptr;
    }
    if (!d->open(t)) {
        if (error) *error = d->error();
        return nullptr;
    }
    return d;
}

bool canDecode(Codec c) {
    if (isPcm(c) || c == Codec::FLAC || c == Codec::MP3 || c == Codec::Vorbis) return true;
    return avcodecSupports(c);
}

namespace {

std::string trim(std::string s) {
    size_t a = s.find_first_not_of(" \t\"'");
    size_t b = s.find_last_not_of(" \t\"'");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

std::string lower(std::string s) {
    for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// RFC 6381 codec string to a codec; Unknown when we don't recognise it.
Codec codecFromString(const std::string& raw) {
    std::string c = lower(raw);
    auto starts = [&](const char* p) { return c.rfind(p, 0) == 0; };
    if (starts("avc1") || starts("avc3")) return Codec::H264;
    if (starts("hev1") || starts("hvc1")) return Codec::H265;
    if (starts("vp09") || c == "vp9" || c == "vp9.0") return Codec::VP9;
    if (c == "vp8" || c == "vp8.0" || starts("vp08")) return Codec::VP8;
    if (starts("av01")) return Codec::AV1;
    if (c == "mp4a.40.34" || c == "mp4a.6b" || c == "mp4a.69" || c == "mp3") return Codec::MP3;
    if (starts("mp4a.40") || c == "mp4a" || c == "aac") return Codec::AAC;
    if (c == "opus") return Codec::Opus;
    if (c == "vorbis") return Codec::Vorbis;
    if (c == "flac" || c == "fla") return Codec::FLAC;
    if (c == "1" || c == "pcm") return Codec::PCM_S16LE;
    return Codec::Unknown;
}

} // namespace

std::string canPlayType(const std::string& input) {
    std::string type = lower(trim(input));
    std::string params;
    auto semi = type.find(';');
    if (semi != std::string::npos) {
        params = input.substr(semi + 1);
        type = trim(type.substr(0, semi));
    }
    // containers we can demux, and the codec we'd assume without a codecs=
    struct Entry { const char* mime; Codec implied; bool needsCodecs; };
    static const Entry table[] = {
        {"audio/wav", Codec::PCM_S16LE, false}, {"audio/wave", Codec::PCM_S16LE, false},
        {"audio/x-wav", Codec::PCM_S16LE, false}, {"audio/vnd.wave", Codec::PCM_S16LE, false},
        {"audio/aiff", Codec::PCM_S16BE, false}, {"audio/x-aiff", Codec::PCM_S16BE, false},
        {"audio/flac", Codec::FLAC, false}, {"audio/x-flac", Codec::FLAC, false},
        {"audio/mpeg", Codec::MP3, false}, {"audio/mp3", Codec::MP3, false},
        {"audio/aac", Codec::AAC, false}, {"audio/aacp", Codec::AAC, false},
        {"audio/ogg", Codec::Vorbis, true}, {"application/ogg", Codec::Vorbis, true},
        {"audio/opus", Codec::Opus, false},
        {"audio/mp4", Codec::AAC, true}, {"audio/x-m4a", Codec::AAC, true}, {"audio/m4a", Codec::AAC, true},
        {"video/mp4", Codec::H264, true}, {"video/quicktime", Codec::H264, true},
        {"video/webm", Codec::VP9, true}, {"audio/webm", Codec::Opus, true},
        {"video/x-matroska", Codec::H264, true}, {"video/ogg", Codec::Vorbis, true},
    };
    const Entry* e = nullptr;
    for (const auto& t : table) if (type == t.mime) { e = &t; break; }
    if (!e) return "";

    // codecs="a, b"
    std::vector<std::string> codecs;
    std::string lp = lower(params);
    auto at = lp.find("codecs");
    if (at != std::string::npos) {
        auto eq = lp.find('=', at);
        if (eq != std::string::npos) {
            std::string list = params.substr(eq + 1);
            auto end = list.find(';');
            if (end != std::string::npos) list.resize(end);
            std::stringstream ss(list);
            std::string item;
            while (std::getline(ss, item, ',')) {
                item = trim(item);
                if (!item.empty()) codecs.push_back(item);
            }
        }
    }
    if (codecs.empty()) {
        // Without codecs we can only guess what's inside.
        if (!canDecode(e->implied)) return "";
        return e->needsCodecs ? "maybe" : "probably";
    }
    for (const auto& c : codecs) {
        Codec k = codecFromString(c);
        if (k == Codec::Unknown || !canDecode(k)) return "";
        bool video = !isAudioCodec(k);
        if (video && type.rfind("audio/", 0) == 0) return "";
    }
    return "probably";
}

} // namespace nxmedia
