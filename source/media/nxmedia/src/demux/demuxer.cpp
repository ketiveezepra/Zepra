// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Container probing, the demuxer factory and codec names.

#include "nxmedia/demuxer.h"
#include "byte_reader.h"

#include <algorithm>
#include <cctype>

namespace nxmedia {

const char* codecName(Codec c) {
    switch (c) {
    case Codec::PCM_S16LE: case Codec::PCM_S16BE: return "pcm_s16";
    case Codec::PCM_S24LE: case Codec::PCM_S24BE: return "pcm_s24";
    case Codec::PCM_S32LE: case Codec::PCM_S32BE: return "pcm_s32";
    case Codec::PCM_F32LE: return "pcm_f32";
    case Codec::PCM_U8: return "pcm_u8";
    case Codec::MP3: return "mp3";
    case Codec::AAC: return "aac";
    case Codec::FLAC: return "flac";
    case Codec::Vorbis: return "vorbis";
    case Codec::Opus: return "opus";
    case Codec::H264: return "h264";
    case Codec::H265: return "hevc";
    case Codec::VP8: return "vp8";
    case Codec::VP9: return "vp9";
    case Codec::AV1: return "av1";
    case Codec::Unknown: break;
    }
    return "unknown";
}

bool isAudioCodec(Codec c) {
    switch (c) {
    case Codec::H264: case Codec::H265: case Codec::VP8: case Codec::VP9: case Codec::AV1:
    case Codec::Unknown:
        return false;
    default:
        return true;
    }
}

const char* containerName(Container c) {
    switch (c) {
    case Container::WAV: return "wav";
    case Container::AIFF: return "aiff";
    case Container::MP3: return "mp3";
    case Container::ADTS: return "aac";
    case Container::FLAC: return "flac";
    case Container::Ogg: return "ogg";
    case Container::MP4: return "mp4";
    case Container::Matroska: return "webm";
    case Container::Unknown: break;
    }
    return "unknown";
}

double Demuxer::duration() const {
    double d = 0;
    for (const auto& t : tracks_) d = std::max(d, t.duration);
    return d;
}

static bool isMpegAudioSync(const uint8_t* p) {
    // 11 sync bits, layer != reserved, bitrate != 15, rate != 3
    return p[0] == 0xFF && (p[1] & 0xE0) == 0xE0 && (p[1] & 0x06) != 0 &&
           (p[2] & 0xF0) != 0xF0 && (p[2] & 0x0C) != 0x0C;
}

static bool isAdtsSync(const uint8_t* p) {
    return p[0] == 0xFF && (p[1] & 0xF6) == 0xF0;   // layer bits must be 00
}

static std::string lower(std::string s) {
    for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

Container probeContainer(const uint8_t* d, size_t n, const std::string& mimeType, const std::string& url) {
    if (n >= 12 && !memcmp(d, "RIFF", 4) && !memcmp(d + 8, "WAVE", 4)) return Container::WAV;
    if (n >= 12 && !memcmp(d, "FORM", 4) && (!memcmp(d + 8, "AIFF", 4) || !memcmp(d + 8, "AIFC", 4)))
        return Container::AIFF;
    if (n >= 4 && !memcmp(d, "fLaC", 4)) return Container::FLAC;
    if (n >= 4 && !memcmp(d, "OggS", 4)) return Container::Ogg;
    if (n >= 4 && rd32be(d) == 0x1A45DFA3) return Container::Matroska;
    if (n >= 8) {
        const char* t = reinterpret_cast<const char*>(d + 4);
        if (!memcmp(t, "ftyp", 4) || !memcmp(t, "moov", 4) || !memcmp(t, "mdat", 4) ||
            !memcmp(t, "free", 4) || !memcmp(t, "skip", 4) || !memcmp(t, "wide", 4) || !memcmp(t, "styp", 4))
            return Container::MP4;
    }
    // ID3v2 before MPEG audio (or, rarely, AAC)
    size_t off = 0;
    if (n >= 10 && !memcmp(d, "ID3", 3)) {
        off = 10 + ((size_t(d[6] & 0x7F) << 21) | (size_t(d[7] & 0x7F) << 14) |
                    (size_t(d[8] & 0x7F) << 7) | size_t(d[9] & 0x7F));
        if (d[5] & 0x10) off += 10;   // footer
    }
    if (off + 4 <= n) {
        if (isAdtsSync(d + off)) return Container::ADTS;
        if (isMpegAudioSync(d + off)) return Container::MP3;
        if (off + 4 <= n && !memcmp(d + off, "fLaC", 4)) return Container::FLAC;
    }
    if (off > 0) return Container::MP3;   // an ID3 tag is all but certain to be MP3

    std::string m = lower(mimeType);
    auto semi = m.find(';');
    if (semi != std::string::npos) m.resize(semi);
    if (m == "audio/wav" || m == "audio/wave" || m == "audio/x-wav") return Container::WAV;
    if (m == "audio/aiff" || m == "audio/x-aiff") return Container::AIFF;
    if (m == "audio/mpeg" || m == "audio/mp3") return Container::MP3;
    if (m == "audio/aac" || m == "audio/aacp") return Container::ADTS;
    if (m == "audio/flac" || m == "audio/x-flac") return Container::FLAC;
    if (m == "audio/ogg" || m == "video/ogg" || m == "application/ogg") return Container::Ogg;
    if (m == "video/mp4" || m == "audio/mp4" || m == "audio/x-m4a" || m == "video/quicktime") return Container::MP4;
    if (m == "video/webm" || m == "audio/webm" || m == "video/x-matroska") return Container::Matroska;

    std::string u = lower(url);
    auto q = u.find_first_of("?#");
    if (q != std::string::npos) u.resize(q);
    auto dot = u.rfind('.');
    std::string ext = dot == std::string::npos ? std::string() : u.substr(dot + 1);
    if (ext == "wav") return Container::WAV;
    if (ext == "aif" || ext == "aiff" || ext == "aifc") return Container::AIFF;
    if (ext == "mp3") return Container::MP3;
    if (ext == "aac") return Container::ADTS;
    if (ext == "flac") return Container::FLAC;
    if (ext == "ogg" || ext == "oga" || ext == "ogv" || ext == "opus") return Container::Ogg;
    if (ext == "mp4" || ext == "m4a" || ext == "m4v" || ext == "mov") return Container::MP4;
    if (ext == "webm" || ext == "mkv" || ext == "mka") return Container::Matroska;
    return Container::Unknown;
}

std::unique_ptr<Demuxer> createDemuxer(Bytes data, const std::string& mimeType, const std::string& url) {
    if (!data) return nullptr;
    std::unique_ptr<Demuxer> d;
    switch (probeContainer(data->data(), data->size(), mimeType, url)) {
    case Container::WAV: case Container::AIFF: d = createWavDemuxer(data); break;
    case Container::MP3: d = createMp3Demuxer(data); break;
    case Container::ADTS: d = createAdtsDemuxer(data); break;
    case Container::FLAC: d = createFlacDemuxer(data); break;
    case Container::Ogg: d = createOggDemuxer(data); break;
    case Container::MP4: d = createMp4Demuxer(data); break;
    case Container::Matroska: d = createMatroskaDemuxer(data); break;
    case Container::Unknown: return nullptr;
    }
    if (d && d->open()) return d;
    return nullptr;
}

} // namespace nxmedia
