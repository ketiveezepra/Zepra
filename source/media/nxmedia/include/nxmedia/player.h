// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// MediaPlayer: plays one media resource. A worker thread demuxes and
// decodes; audio goes to an NXAudio stream, whose play position is the
// clock; decoded video frames wait in a queue and the main thread takes the
// one due now (update + currentVideoFrame). Without audio the clock is the
// wall clock.
#pragma once

#include "nxmedia/demuxer.h"
#include "nxmedia/types.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace nxmedia {

struct MediaInfo {
    Container container = Container::Unknown;
    double duration = 0;
    bool hasAudio = false, hasVideo = false;
    TrackInfo audio, video;
    std::string audioDecoder, videoDecoder;   // implementation names
    // Why a track present in the file can't be played ("" if it can)
    std::string audioError, videoError;
    // A track needs FFmpeg's libavcodec, which isn't installed
    bool needsFfmpeg = false;
};

struct PlayerStats {
    uint64_t audioFramesDecoded = 0;   // sample frames
    uint64_t videoFramesDecoded = 0;
    uint64_t videoFramesShown = 0;
    uint64_t videoFramesDropped = 0;
    uint64_t audioUnderruns = 0;
    std::string audioOutput;           // NXAudio backend: pulse/alsa/null...
};

class MediaPlayer {
public:
    enum class State { Empty, Loading, Ready, Error };

    // What happened since the last pollEvents(), in order.
    enum class Event { MetadataLoaded, Ended, Error, SeekDone, Resized };

    MediaPlayer();
    ~MediaPlayer();
    MediaPlayer(const MediaPlayer&) = delete;
    MediaPlayer& operator=(const MediaPlayer&) = delete;

    // Start playing a whole resource held in memory. Parsing happens on the
    // worker thread; MetadataLoaded or Error follows.
    void load(Bytes data, const std::string& mimeType = {}, const std::string& url = {});
    // ...or one read as it comes (its data may still be arriving)
    void load(std::unique_ptr<Demuxer> source);
    void setDuration(double seconds);   // 0: unknown
    void reset();   // back to Empty

    void play();
    void pause();
    void seek(double seconds);
    void setVolume(double v);          // 0..1
    void setMuted(bool m);
    // The browser's own gain on top of volume/muted (a muted tab: 0). The
    // page's volume and muted stay as the page set them.
    void setTabGain(double gain);      // 0..1
    void setRate(double r);            // 0.0625..16; audio pitch follows the rate
    void setLoop(bool loop);

    // Main thread, once per frame: advances the clock, picks the video
    // frame, notices the end. Returns true if a new video frame is due.
    bool update();

    State state() const;
    std::string error() const;
    MediaInfo info() const;
    PlayerStats stats() const;
    double currentTime() const;        // seconds
    double duration() const;
    bool paused() const;
    bool ended() const;
    bool seeking() const;

    // The frame to show now (valid after update returned true or earlier);
    // version increments with every new frame.
    const VideoFrame* currentVideoFrame() const;
    uint64_t videoFrameVersion() const;

    std::vector<Event> pollEvents();

    // For tests: run without opening an audio device (clock from the wall).
    static void setAudioOutputEnabled(bool enabled);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nxmedia
