// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "nxmedia/media_element.h"
#include "nxmedia/decoder.h"

#include <algorithm>
#include <chrono>

namespace nxmedia {

static double steadySeconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

MediaElement::MediaElement(bool isVideo, MediaFetcher fetcher)
    : clock(steadySeconds), isVideo_(isVideo), fetcher_(std::move(fetcher)),
      player_(std::make_unique<MediaPlayer>()), inbox_(std::make_shared<Inbox>()) {}

MediaElement::~MediaElement() {
    std::lock_guard<std::mutex> g(inbox_->m);
    inbox_->generation = ~0ull;   // late fetch results are dropped
    if (stream_) stream_->close();
}

// ------------------------------------------------------------------ markup

void MediaElement::setSources(const std::vector<Source>& sources, bool fromSrcAttribute) {
    auto same = [&] {
        if (sources.size() != sources_.size() || fromSrcAttribute != sourcesFromSrc_) return false;
        for (size_t i = 0; i < sources.size(); ++i)
            if (sources[i].url != sources_[i].url || sources[i].type != sources_[i].type) return false;
        return true;
    };
    if (sourcesKnown_ && same()) return;
    bool first = !sourcesKnown_;
    bool srcChanged = fromSrcAttribute && (!sourcesFromSrc_ || first || !same());
    sources_ = sources;
    sourcesFromSrc_ = fromSrcAttribute;
    sourcesKnown_ = true;
    if (sources_.empty()) return;
    if (srcChanged) {
        load();   // setting src runs the load algorithm
    } else if (network_ == NETWORK_EMPTY) {
        selectAndFetch();   // a <source> was added to an element with no source
    }
}

void MediaElement::setLoop(bool on) {
    loop_ = on;
    player_->setLoop(on);
}

void MediaElement::setDefaultMuted(bool on) {
    if (mutedTouched_) return;
    muted_ = on;
    player_->setMuted(on);
}

// ------------------------------------------------------------------ load

void MediaElement::load() {
    {
        std::lock_guard<std::mutex> g(inbox_->m);
        inbox_->generation = ++loadGeneration_;
        inbox_->has = false;
    }
    detachStream();
    if (network_ == NETWORK_LOADING || network_ == NETWORK_IDLE) queue("abort");
    if (network_ != NETWORK_EMPTY) {
        queue("emptied");
        player_->reset();
        paused_ = true;          // pending play() promises reject (AbortError)
        playRequested_ = false;
        seeking_ = false;
        ready_ = HAVE_NOTHING;
        bool moved = currentTime() != 0;
        frozenTime_ = 0;
        startPosition_ = 0;
        if (moved) queue("timeupdate");
    }
    errorCode_ = MEDIA_ERR_NONE;
    errorMessage_.clear();
    if (rate_ != defaultRate_) {
        rate_ = defaultRate_;
        player_->setRate(rate_);
        queue("ratechange");
    }
    played_.clear();
    playStart_ = -1;
    candidate_ = 0;
    selectAndFetch();
}

void MediaElement::selectAndFetch() {
    if (sources_.empty()) {
        network_ = NETWORK_EMPTY;
        return;
    }
    if (network_ != NETWORK_LOADING) {
        network_ = NETWORK_LOADING;
        queue("loadstart");
    }
    // pick the next candidate we might play
    while (candidate_ < sources_.size()) {
        const Source& s = sources_[candidate_];
        if (!s.url.empty() && (sourcesFromSrc_ || s.type.empty() || !canPlayType(s.type).empty())) break;
        if (sourcesFromSrc_) break;
        ++candidate_;
    }
    if (candidate_ >= sources_.size() || sources_[candidate_].url.empty()) {
        enterError(MEDIA_ERR_SRC_NOT_SUPPORTED,
                   sourcesFromSrc_ ? "empty src attribute" : "no <source> with a supported type", true);
        return;
    }
    currentSrc_ = sources_[candidate_].url;
    if (preloadNone_ && !autoplay_ && !playRequested_) {
        // preload="none": wait for play() before fetching
        deferredFetch_ = true;
        network_ = NETWORK_IDLE;
        queue("suspend");
        return;
    }
    deferredFetch_ = false;
    uint64_t gen = loadGeneration_;
    std::weak_ptr<Inbox> weak = inbox_;
    fetcher_(currentSrc_, [weak, gen](FetchResult r) {
        auto in = weak.lock();
        if (!in) return;
        std::lock_guard<std::mutex> g(in->m);
        if (in->generation != gen) return;
        in->has = true;
        in->result = std::move(r);
    });
}

bool MediaElement::tryNextSource() {
    if (sourcesFromSrc_ || candidate_ + 1 >= sources_.size()) return false;
    ++candidate_;
    {
        std::lock_guard<std::mutex> g(inbox_->m);
        inbox_->generation = ++loadGeneration_;
        inbox_->has = false;
    }
    detachStream();
    player_->reset();
    selectAndFetch();
    return true;
}

void MediaElement::enterError(ErrorCode code, const std::string& message, bool duringLoad) {
    errorCode_ = code;
    errorMessage_ = message;
    network_ = duringLoad ? NETWORK_NO_SOURCE : NETWORK_IDLE;
    playRequested_ = false;
    queue("error");
}

// ------------------------------------------------------------------ methods

std::string MediaElement::play() {
    if (errorCode_ == MEDIA_ERR_SRC_NOT_SUPPORTED) return "NotSupportedError";
    if (network_ == NETWORK_EMPTY) load();
    if (errorCode_ == MEDIA_ERR_SRC_NOT_SUPPORTED) return "NotSupportedError";
    if (paused_) {
        paused_ = false;
        playRequested_ = true;
        queue("play");
        if (deferredFetch_) selectAndFetch();
        if (ready_ >= HAVE_FUTURE_DATA) {
            player_->play();
            queue("playing");
            lastTimeUpdate_ = clock();
            notePlayed(currentTime());
        } else {
            queue("waiting");
        }
    } else if (ended()) {
        player_->play();   // a looping-off element at its end starts over
    }
    return "";
}

void MediaElement::pause() {
    if (network_ == NETWORK_EMPTY) load();
    playRequested_ = false;
    if (paused_) return;
    paused_ = true;
    notePlayed(currentTime());
    playStart_ = -1;
    player_->pause();
    queue("timeupdate");
    queue("pause");
}

void MediaElement::setCurrentTime(double t) {
    if (!std::isfinite(t)) return;
    if (ready_ == HAVE_NOTHING) {
        startPosition_ = std::max(0.0, t);
        frozenTime_ = startPosition_;
        return;
    }
    double d = duration();
    if (stream_) player_->setDuration(d);   // may be newer than the last tick
    if (std::isfinite(d) && d > 0) t = std::min(t, d);
    t = std::max(0.0, t);
    notePlayed(currentTime());
    if (playStart_ >= 0) playStart_ = t;
    seeking_ = true;
    ++pendingSeeks_;
    queue("seeking");
    player_->seek(t);
}

void MediaElement::setVolume(double v) {
    if (v == volume_) return;
    volume_ = v;
    player_->setVolume(v);
    queue("volumechange");
}

void MediaElement::setMuted(bool m) {
    mutedTouched_ = true;
    if (m == muted_) return;
    muted_ = m;
    player_->setMuted(m);
    queue("volumechange");
}

void MediaElement::setPlaybackRate(double r) {
    if (!std::isfinite(r) || r == rate_) return;
    rate_ = r;
    if (r > 0) player_->setRate(r);
    queue("ratechange");
}

void MediaElement::setDefaultPlaybackRate(double r) {
    if (!std::isfinite(r) || r == defaultRate_) return;
    defaultRate_ = r;
    queue("ratechange");
}

void MediaElement::setInDocument(bool in) {
    if (inDocument_ && !in && !paused_) pause();
    inDocument_ = in;
}

// ------------------------------------------------------------------ state

bool MediaElement::ended() const { return !loop_ && player_->ended(); }

double MediaElement::currentTime() const {
    if (ready_ >= HAVE_METADATA && player_->state() == MediaPlayer::State::Ready) return player_->currentTime();
    return frozenTime_;
}

double MediaElement::duration() const {
    if (ready_ < HAVE_METADATA) return std::numeric_limits<double>::quiet_NaN();
    if (stream_) return stream_->duration();
    double d = player_->duration();
    return d > 0 ? d : std::numeric_limits<double>::infinity();
}

double MediaElement::bufferedEnd() const {
    if (ready_ < HAVE_METADATA) return 0;
    if (stream_) {
        double t = currentTime(), end = 0;
        for (const auto& range : stream_->buffered()) if (range.first <= t + 0.3) end = range.second;
        return end;
    }
    // the whole resource is in memory once metadata is known
    double d = player_->duration();
    return d > 0 ? d : 0;
}

TimeRangeList MediaElement::buffered() const {
    if (stream_) return stream_->buffered();
    double end = bufferedEnd();
    return end > 0 ? TimeRangeList{{0, end}} : TimeRangeList{};
}

TimeRangeList MediaElement::seekable() const {
    if (!stream_) return buffered();
    double d = stream_->duration();
    if (std::isfinite(d)) return d > 0 ? TimeRangeList{{0, d}} : TimeRangeList{};
    TimeRangeList b = stream_->buffered();
    return b.empty() ? TimeRangeList{} : TimeRangeList{{0, b.back().second}};   // live
}

uint32_t MediaElement::videoWidth() const {
    if (!isVideo_ || ready_ < HAVE_METADATA) return 0;
    return player_->info().video.width;
}

uint32_t MediaElement::videoHeight() const {
    if (!isVideo_ || ready_ < HAVE_METADATA) return 0;
    return player_->info().video.height;
}

void MediaElement::notePlayed(double t) {
    if (playStart_ < 0) { playStart_ = t; return; }
    double a = std::min(playStart_, t), b = std::max(playStart_, t);
    playStart_ = t;
    if (b - a < 1e-6) return;
    played_.push_back({a, b});
    std::sort(played_.begin(), played_.end());
    std::vector<std::pair<double, double>> merged;
    for (auto& r : played_) {
        if (!merged.empty() && r.first <= merged.back().second + 1e-6) merged.back().second = std::max(merged.back().second, r.second);
        else merged.push_back(r);
    }
    played_ = std::move(merged);
}

std::vector<std::pair<double, double>> MediaElement::played() const {
    auto out = played_;
    if (playStart_ >= 0 && !paused_) {
        double t = currentTime();
        out.push_back({std::min(playStart_, t), std::max(playStart_, t)});
    }
    return out;
}

void MediaElement::becameReady() {
    ready_ = HAVE_METADATA;
    queue("durationchange");
    if (isVideo_ && player_->info().hasVideo) queue("resize");
    queue("loadedmetadata");
    if (startPosition_ > 0) {
        double t = startPosition_;
        startPosition_ = 0;
        seeking_ = true;
        ++pendingSeeks_;
        queue("seeking");
        player_->seek(t);
    }
    // The whole resource is here: everything up to HAVE_ENOUGH_DATA at once.
    ready_ = HAVE_ENOUGH_DATA;
    queue("loadeddata");
    queue("canplay");
    queue("canplaythrough");
    network_ = NETWORK_IDLE;
    queue("progress");
    queue("suspend");
    if (paused_ && autoplay_ && autoplayAllowed_ && inDocument_) {
        paused_ = false;
        playRequested_ = true;
        queue("play");
    }
    startPlayingIfReady();
}

// ------------------------------------------------------------------ streams

void MediaElement::detachStream() {
    if (!stream_) return;
    player_->reset();
    stream_->close();
    stream_.reset();
}

// The player read the initialization segments; frames may still be missing
void MediaElement::streamMetadata() {
    ready_ = HAVE_METADATA;
    streamDuration_ = stream_->duration();
    queue("durationchange");
    if (isVideo_ && player_->info().hasVideo) queue("resize");
    queue("loadedmetadata");
    if (startPosition_ > 0) {
        double t = startPosition_;
        startPosition_ = 0;
        setCurrentTime(t);
    }
}

// What the data around the playback position allows
MediaElement::ReadyState MediaElement::streamReadyState() const {
    const double t = currentTime(), duration = stream_->duration();
    const bool ended = stream_->state() == StreamSource::State::Ended;
    for (const auto& [from, to] : stream_->buffered()) {
        if (t < from - 0.3 || t > to) continue;
        if (ended || (std::isfinite(duration) && to >= duration - 0.1)) return HAVE_ENOUGH_DATA;
        // Stops just before the data does, and starts again with a little more
        const double left = to - t;
        if (left < (ready_ >= HAVE_FUTURE_DATA ? 0.06 : 0.35)) return HAVE_CURRENT_DATA;
        return left < 3 ? HAVE_FUTURE_DATA : HAVE_ENOUGH_DATA;
    }
    return HAVE_METADATA;
}

void MediaElement::tickStream() {
    if (!stream_ || errorCode_ != MEDIA_ERR_NONE) return;
    if (!streamLoaded_ && stream_->ready()) {
        streamLoaded_ = true;
        player_->load(stream_->demuxer());
    }
    if (ready_ < HAVE_METADATA) return;
    const double duration = stream_->duration();
    if (duration != streamDuration_ && !(std::isnan(duration) && std::isnan(streamDuration_))) {
        streamDuration_ = duration;
        player_->setDuration(duration);
        queue("durationchange");
    }
    stream_->setPlayhead(currentTime());
    if (uint64_t appends = stream_->appends(); appends != streamAppends_) {
        streamAppends_ = appends;
        queue("progress");
    }
    if (player_->ended() || (seeking_ && !streamSeekWaits_)) return;

    const ReadyState before = ready_;
    ready_ = streamReadyState();
    if (ready_ >= HAVE_CURRENT_DATA && streamSeekWaits_) {
        streamSeekWaits_ = false;
        seeking_ = false;
        queue("timeupdate");
        queue("seeked");
    }
    if (ready_ >= HAVE_CURRENT_DATA && !streamShown_) {
        streamShown_ = true;
        queue("loadeddata");
    }
    if (ready_ >= HAVE_FUTURE_DATA && before < HAVE_FUTURE_DATA) {
        queue("canplay");
        if (paused_ && autoplay_ && autoplayAllowed_ && inDocument_) {
            paused_ = false;
            queue("play");
        }
        playRequested_ = !paused_;
        startPlayingIfReady();
    } else if (ready_ < HAVE_FUTURE_DATA && before >= HAVE_FUTURE_DATA && !paused_) {
        player_->pause();   // out of data, not paused by anyone
        queue("timeupdate");
        queue("waiting");
    }
    if (ready_ == HAVE_ENOUGH_DATA && before < HAVE_ENOUGH_DATA) queue("canplaythrough");
}

void MediaElement::startPlayingIfReady() {
    if (paused_ || !playRequested_ || ready_ < HAVE_FUTURE_DATA) return;
    player_->play();
    queue("playing");
    lastTimeUpdate_ = clock();
    notePlayed(currentTime());
}

// ------------------------------------------------------------------ tick

std::vector<std::string> MediaElement::tick() {
    // a fetch finished
    FetchResult fr;
    bool haveResult = false;
    {
        std::lock_guard<std::mutex> g(inbox_->m);
        if (inbox_->has && inbox_->generation == loadGeneration_) {
            fr = std::move(inbox_->result);
            inbox_->has = false;
            haveResult = true;
        }
    }
    if (haveResult) {
        if (fr.stream) {
            stream_ = fr.stream;
            streamLoaded_ = streamSeekWaits_ = streamShown_ = false;
            streamAppends_ = 0;
            player_->setVolume(volume_);
            player_->setMuted(muted_);
            player_->setRate(rate_ > 0 ? rate_ : 1.0);
            player_->setLoop(false);   // looping seeks back, which the page has to feed
            stream_->open();
        } else if (!fr.ok || !fr.data || fr.data->empty()) {
            if (!tryNextSource()) {
                std::string why = !fr.error.empty() ? fr.error
                                : fr.status ? "HTTP status " + std::to_string(fr.status) : "empty response";
                enterError(MEDIA_ERR_SRC_NOT_SUPPORTED, "could not load " + currentSrc_ + ": " + why, true);
            }
        } else {
            if (!fr.url.empty()) currentSrc_ = fr.url;
            player_->setVolume(volume_);
            player_->setMuted(muted_);
            player_->setRate(rate_ > 0 ? rate_ : 1.0);
            player_->setLoop(loop_);
            player_->load(fr.data, fr.mimeType, currentSrc_);
        }
    }

    player_->update();
    for (auto e : player_->pollEvents()) {
        switch (e) {
        case MediaPlayer::Event::MetadataLoaded:
            if (stream_) streamMetadata();
            else becameReady();
            break;
        case MediaPlayer::Event::Error:
            if (ready_ == HAVE_NOTHING) {
                if (!tryNextSource()) enterError(MEDIA_ERR_SRC_NOT_SUPPORTED, player_->error(), true);
            } else {
                enterError(MEDIA_ERR_DECODE, player_->error(), false);
            }
            break;
        case MediaPlayer::Event::SeekDone:
            if (pendingSeeks_ > 0 && --pendingSeeks_ == 0 && seeking_) {
                lastTimeUpdate_ = clock();
                if (stream_) {   // done once there is something to show there
                    streamSeekWaits_ = true;
                    continue;
                }
                seeking_ = false;
                queue("timeupdate");
                queue("seeked");
            }
            break;
        case MediaPlayer::Event::Ended:
            notePlayed(currentTime());
            playStart_ = -1;
            queue("timeupdate");
            if (!paused_) {
                paused_ = true;
                playRequested_ = false;
                queue("pause");
            }
            queue("ended");
            break;
        case MediaPlayer::Event::Resized:
            if (isVideo_ && ready_ >= HAVE_METADATA) queue("resize");
            break;
        }
    }

    tickStream();

    // timeupdate every 250 ms while playing
    if (!paused_ && !seeking_ && (!stream_ || ready_ >= HAVE_FUTURE_DATA) && ready_ >= HAVE_METADATA) {
        double now = clock();
        if (now - lastTimeUpdate_ >= 0.25) {
            lastTimeUpdate_ = now;
            queue("timeupdate");
        }
    }

    std::vector<std::string> out;
    out.swap(events_);
    if (!out.empty()) {
        double now = clock();
        for (const auto& e : out) {
            // timeupdate would push everything else out
            if (e == "timeupdate" && !recent_.empty() && recent_.back().name == "timeupdate") recent_.back().time = now;
            else recent_.push_back({now, e});
        }
        while (recent_.size() > 40) recent_.pop_front();
    }
    return out;
}

} // namespace nxmedia
