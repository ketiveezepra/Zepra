// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

#include "nxmedia/types.h"

#include <memory>
#include <string>
#include <vector>

namespace nxmedia {

class AudioDecoder {
public:
    virtual ~AudioDecoder() = default;
    virtual bool open(const TrackInfo& track) = 0;
    // Decode one packet; appends zero or more frames.
    virtual bool decode(const Packet& packet, std::vector<AudioFrame>& out) = 0;
    // Forget state (after a seek).
    virtual void flush() = 0;
    virtual const char* implementation() const = 0;   // "nxmedia" / "libavcodec"
    const std::string& error() const { return error_; }
protected:
    std::string error_;
};

class VideoDecoder {
public:
    virtual ~VideoDecoder() = default;
    virtual bool open(const TrackInfo& track) = 0;
    virtual bool decode(const Packet& packet, std::vector<VideoFrame>& out) = 0;
    // End of stream: return the frames still held for reordering.
    virtual void drain(std::vector<VideoFrame>& out) = 0;
    virtual void flush() = 0;
    virtual const char* implementation() const = 0;
    const std::string& error() const { return error_; }
protected:
    std::string error_;
};

// Our own decoders.
std::unique_ptr<AudioDecoder> createPcmDecoder();
std::unique_ptr<AudioDecoder> createFlacDecoder();
// Vendored public-domain decoders (source/media/thirdparty).
std::unique_ptr<AudioDecoder> createMp3Decoder();      // minimp3
std::unique_ptr<AudioDecoder> createVorbisDecoder();   // stb_vorbis

// The system's FFmpeg libavcodec, loaded on first use with dlopen. Nothing
// links against it: without it these return nullptr and the codecs it would
// cover report as unsupported.
bool avcodecAvailable();
std::string avcodecVersion();   // "" when not available
bool avcodecSupports(Codec c);
std::unique_ptr<AudioDecoder> createAvcodecAudioDecoder();
std::unique_ptr<VideoDecoder> createAvcodecVideoDecoder();

// Best decoder for the track (own first, then libavcodec); nullptr if none.
std::unique_ptr<AudioDecoder> createAudioDecoder(const TrackInfo& track, std::string* error = nullptr);
std::unique_ptr<VideoDecoder> createVideoDecoder(const TrackInfo& track, std::string* error = nullptr);

// Whether some decoder handles the codec.
bool canDecode(Codec c);

// HTMLMediaElement.canPlayType: "probably", "maybe" or "".
std::string canPlayType(const std::string& mimeWithCodecs);

} // namespace nxmedia
