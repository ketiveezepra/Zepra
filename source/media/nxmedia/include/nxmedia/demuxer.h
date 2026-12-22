// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

#include "nxmedia/types.h"

#include <memory>
#include <string>
#include <vector>

namespace nxmedia {

enum class Container { Unknown, WAV, AIFF, MP3, ADTS, FLAC, Ogg, MP4, Matroska };

const char* containerName(Container c);

// Guess the container from the first bytes; falls back to the MIME type and
// then the URL's extension when the bytes say nothing.
Container probeContainer(const uint8_t* data, size_t size,
                         const std::string& mimeType = {}, const std::string& url = {});

class Demuxer {
public:
    virtual ~Demuxer() = default;

    // Parse headers. False (with error()) when the data isn't this format
    // or is damaged beyond use.
    virtual bool open() = 0;
    virtual Container container() const = 0;
    const std::vector<TrackInfo>& tracks() const { return tracks_; }
    double duration() const;          // longest track, seconds

    // Next packet in decode order across all tracks. False at end of data.
    virtual bool readPacket(Packet& out) = 0;
    // After readPacket() returned false: more data may still come
    virtual bool waiting() const { return false; }

    // Position so the next packets start at or before `seconds` (the
    // nearest earlier keyframe of the video track when there is one).
    virtual bool seek(double seconds) = 0;

    const std::string& error() const { return error_; }

protected:
    std::vector<TrackInfo> tracks_;
    std::string error_;
};

// Demuxer for whatever probeContainer finds; nullptr when nothing fits.
std::unique_ptr<Demuxer> createDemuxer(Bytes data, const std::string& mimeType = {},
                                       const std::string& url = {});

// Individual demuxers (exposed for tests).
std::unique_ptr<Demuxer> createWavDemuxer(Bytes data);   // WAV and AIFF
std::unique_ptr<Demuxer> createMp3Demuxer(Bytes data);
std::unique_ptr<Demuxer> createAdtsDemuxer(Bytes data);
std::unique_ptr<Demuxer> createFlacDemuxer(Bytes data);
std::unique_ptr<Demuxer> createOggDemuxer(Bytes data);
std::unique_ptr<Demuxer> createMp4Demuxer(Bytes data);
std::unique_ptr<Demuxer> createMp4SegmentDemuxer(Bytes data);   // ftyp and moov, with or without fragments after them
std::unique_ptr<Demuxer> createMatroskaDemuxer(Bytes data);

} // namespace nxmedia
