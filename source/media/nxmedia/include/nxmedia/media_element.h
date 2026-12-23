// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// MediaElement: the state machine of an HTML media element (HTML 4.8.11)
// on top of MediaPlayer, without any script engine: the resource selection
// and fetch, networkState/readyState, paused/ended/seeking, volume, rate,
// autoplay and loop, and the events a page sees, in order. The page
// bindings feed it attribute values and method calls and dispatch the
// event names tick() returns.
#pragma once

#include "nxmedia/player.h"
#include "nxmedia/stream_source.h"

#include <cmath>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace nxmedia {

struct FetchResult {
    bool ok = false;               // 2xx (or a readable file)
    int status = 0;
    Bytes data;
    std::string mimeType;
    std::string url;               // final URL
    std::string error;             // network error text when !ok
    std::shared_ptr<StreamSource> stream;   // the URL names a MediaSource: no data, attach this
};

// Fetch a resource. `done` may be called from any thread, exactly once.
using MediaFetcher = std::function<void(const std::string& url, std::function<void(FetchResult)> done)>;

class MediaElement {
public:
    enum NetworkState { NETWORK_EMPTY = 0, NETWORK_IDLE = 1, NETWORK_LOADING = 2, NETWORK_NO_SOURCE = 3 };
    enum ReadyState { HAVE_NOTHING = 0, HAVE_METADATA = 1, HAVE_CURRENT_DATA = 2, HAVE_FUTURE_DATA = 3, HAVE_ENOUGH_DATA = 4 };
    enum ErrorCode { MEDIA_ERR_NONE = 0, MEDIA_ERR_ABORTED = 1, MEDIA_ERR_NETWORK = 2, MEDIA_ERR_DECODE = 3, MEDIA_ERR_SRC_NOT_SUPPORTED = 4 };

    MediaElement(bool isVideo, MediaFetcher fetcher);
    ~MediaElement();

    // ---- the element's markup, polled by the bindings every frame
    // Candidate sources in order: the src attribute, or each <source>'s
    // (resolved URL, type). A change runs the load algorithm.
    struct Source { std::string url; std::string type; };
    void setSources(const std::vector<Source>& sources, bool fromSrcAttribute);
    void setAutoplay(bool on) { autoplay_ = on; }
    void setLoop(bool on);
    void setDefaultMuted(bool on);   // the muted attribute, read at creation
    void setPreloadNone(bool on) { preloadNone_ = on; }
    // The autoplay policy: whether the autoplay attribute may start playback
    // now (the bindings decide; true by default). A blocked element stays
    // paused until play() is called.
    void setAutoplayAllowed(bool on) { autoplayAllowed_ = on; }
    bool autoplayAllowed() const { return autoplayAllowed_; }
    // The tab's gain (a muted tab: 0); muted() and volume() do not change
    void setTabGain(double gain) { tabGain_ = gain; player_->setTabGain(gain); }
    double tabGain() const { return tabGain_; }

    // ---- methods
    void load();
    // "" when play may proceed (the bindings settle the promise on
    // 'playing'), else the DOMException name to reject with.
    std::string play();
    void pause();
    void setCurrentTime(double t);
    void setVolume(double v);        // caller checks the [0,1] range
    void setMuted(bool m);
    void setPlaybackRate(double r);
    void setDefaultPlaybackRate(double r);
    // Leaving the document pauses (HTML "removed from a document").
    void setInDocument(bool in);

    // ---- state
    bool isVideo() const { return isVideo_; }
    NetworkState networkState() const { return network_; }
    ReadyState readyState() const { return ready_; }
    bool paused() const { return paused_; }
    bool ended() const;
    bool seeking() const { return seeking_; }
    bool autoplay() const { return autoplay_; }
    bool loop() const { return loop_; }
    double currentTime() const;
    double duration() const;          // NaN before metadata; +Inf when unknown
    double volume() const { return volume_; }
    bool muted() const { return muted_; }
    double playbackRate() const { return rate_; }
    double defaultPlaybackRate() const { return defaultRate_; }
    double bufferedEnd() const;       // end of the buffered range being played
    TimeRangeList buffered() const;
    TimeRangeList seekable() const;
    StreamSource* stream() const { return stream_.get(); }
    /// The page ended its stream with an error (endOfStream("decode"), ...)
    void streamFailed(ErrorCode code, const std::string& message) { enterError(code, message, ready_ == HAVE_NOTHING); }
    const std::string& currentSrc() const { return currentSrc_; }
    ErrorCode errorCode() const { return errorCode_; }
    const std::string& errorMessage() const { return errorMessage_; }
    uint32_t videoWidth() const;
    uint32_t videoHeight() const;
    // Seconds of the played ranges, merged: for the 'played' TimeRanges.
    std::vector<std::pair<double, double>> played() const;

    // The last events dispatched (time from `clock`, name), for DevTools.
    struct LoggedEvent { double time; std::string name; };
    const std::deque<LoggedEvent>& recentEvents() const { return recent_; }

    MediaPlayer& player() { return *player_; }
    const MediaPlayer& player() const { return *player_; }

    // Main thread, every frame. Returns the events to dispatch, in order.
    std::vector<std::string> tick();

    // Monotonic seconds used for timeupdate pacing (tests override it).
    std::function<double()> clock;

private:
    void selectAndFetch();
    void enterError(ErrorCode code, const std::string& message, bool duringLoad);
    void queue(const char* ev) { events_.emplace_back(ev); }
    void becameReady();
    void startPlayingIfReady();
    void notePlayed(double t);
    bool tryNextSource();
    void tickStream();
    void streamMetadata();
    void detachStream();
    ReadyState streamReadyState() const;

    bool isVideo_;
    MediaFetcher fetcher_;
    std::unique_ptr<MediaPlayer> player_;

    std::vector<Source> sources_;
    bool sourcesFromSrc_ = false;
    bool sourcesKnown_ = false;

    NetworkState network_ = NETWORK_EMPTY;
    ReadyState ready_ = HAVE_NOTHING;
    bool paused_ = true;
    bool seeking_ = false;
    bool autoplay_ = false;
    bool autoplayAllowed_ = true;
    double tabGain_ = 1.0;
    bool loop_ = false;
    bool preloadNone_ = false;
    bool inDocument_ = true;
    bool playRequested_ = false;      // play() before the resource was ready
    double volume_ = 1.0;
    bool muted_ = false;
    bool mutedTouched_ = false;
    double rate_ = 1.0;
    double defaultRate_ = 1.0;
    double startPosition_ = 0;        // currentTime set before metadata
    std::string currentSrc_;
    ErrorCode errorCode_ = MEDIA_ERR_NONE;
    std::string errorMessage_;
    double lastTimeUpdate_ = 0;
    double frozenTime_ = 0;           // currentTime while there is no player time
    std::vector<std::pair<double, double>> played_;
    double playStart_ = -1;
    size_t candidate_ = 0;            // index into sources_ being tried
    bool deferredFetch_ = false;      // preload=none: fetch on play()
    int pendingSeeks_ = 0;

    // Media Source Extensions: data arrives while it plays
    std::shared_ptr<StreamSource> stream_;
    bool streamLoaded_ = false;       // the player reads it
    bool streamSeekWaits_ = false;    // a seek went where there is no data yet
    bool streamShown_ = false;        // 'loadeddata' was sent
    double streamDuration_ = 0;
    uint64_t streamAppends_ = 0;

    // fetch results arrive on any thread
    struct Inbox {
        std::mutex m;
        uint64_t generation = 0;
        bool has = false;
        FetchResult result;
    };
    std::shared_ptr<Inbox> inbox_;
    uint64_t loadGeneration_ = 0;

    std::vector<std::string> events_;
    std::deque<LoggedEvent> recent_;
};

} // namespace nxmedia
