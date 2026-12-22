// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// NXMedia: Zepra's media engine. Containers are parsed by our own demuxers
// (WAV, AIFF, MP3, ADTS AAC, FLAC, Ogg, MP4/ISO-BMFF, WebM/Matroska); audio
// and video packets go to decoders (our own PCM and FLAC decoders, plus the
// system's FFmpeg libavcodec loaded at run time when it is installed).
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace nxmedia {

enum class TrackType { Audio, Video };

// Codec of an elementary stream, independent of the container it came in.
enum class Codec {
    Unknown,
    // audio
    PCM_S16LE, PCM_S24LE, PCM_S32LE, PCM_F32LE, PCM_U8,
    PCM_S16BE, PCM_S24BE, PCM_S32BE,   // AIFF
    MP3, AAC, FLAC, Vorbis, Opus,
    // video
    H264, H265, VP8, VP9, AV1,
};

const char* codecName(Codec c);       // "h264", "aac", ...
bool isAudioCodec(Codec c);

struct TrackInfo {
    int id = 0;                       // index in Demuxer::tracks()
    TrackType type = TrackType::Audio;
    Codec codec = Codec::Unknown;
    std::string codecString;          // RFC 6381 style when known: "avc1.64001f", "mp4a.40.2"
    std::vector<uint8_t> extradata;   // avcC / esds AudioSpecificConfig / Vorbis headers / OpusHead / STREAMINFO
    // audio
    uint32_t sampleRate = 0;
    uint16_t channels = 0;
    uint16_t bitsPerSample = 0;
    // video
    uint32_t width = 0;
    uint32_t height = 0;
    double frameRate = 0;
    // timing
    double duration = 0;              // seconds; 0 if unknown
    int64_t codecDelay = 0;           // Opus pre-skip etc., in samples at sampleRate
};

struct Packet {
    int track = 0;
    double pts = 0;                   // presentation time, seconds
    double dts = 0;                   // decode time, seconds
    double duration = 0;              // seconds (0 if unknown)
    bool keyframe = true;
    std::vector<uint8_t> data;
    std::shared_ptr<const TrackInfo> config;   // streams: the decoder settings it needs, which may change
};

// Decoded audio: interleaved float samples in [-1, 1].
struct AudioFrame {
    double pts = 0;
    uint32_t sampleRate = 0;
    uint16_t channels = 0;
    std::vector<float> samples;       // frames * channels
    size_t frames() const { return channels ? samples.size() / channels : 0; }
};

// Decoded video: 8-bit RGBA, rows packed (stride = width * 4).
struct VideoFrame {
    double pts = 0;
    double duration = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> rgba;
};

// Bytes of a whole media resource. Shared so the demuxer and the player
// thread can hold it without copies.
using Bytes = std::shared_ptr<const std::vector<uint8_t>>;

} // namespace nxmedia
