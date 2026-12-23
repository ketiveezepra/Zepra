// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "nxmedia/player.h"
#include "nxmedia/decoder.h"

#include <nxaudio/nxaudio.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace nxmedia {

namespace {

std::atomic<bool> g_audioOutputEnabled{true};

// One NXAudio context for every player in the process.
nxaudio_context_t sharedAudioContext() {
    static std::once_flag once;
    static nxaudio_context_t ctx = NXAUDIO_INVALID_HANDLE;
    std::call_once(once, [] {
        if (nxaudio_init() != NXAUDIO_SUCCESS) return;
        ctx = nxaudio_context_create();
    });
    return ctx;
}

double nowSeconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

constexpr size_t kVideoQueueLow = 8;      // keep demuxing while fewer frames wait
constexpr size_t kVideoQueueMax = 30;
constexpr double kAudioPendingLow = 0.1;  // seconds of PCM waiting for ring space
constexpr double kAudioPendingMax = 2.0;

// Interleaved -> stereo
void toStereo(const AudioFrame& f, std::vector<float>& out) {
    size_t n = f.frames();
    size_t base = out.size();
    out.resize(base + n * 2);
    float* o = out.data() + base;
    const float* s = f.samples.data();
    int ch = f.channels;
    if (ch == 1) {
        for (size_t i = 0; i < n; ++i) o[2 * i] = o[2 * i + 1] = s[i];
    } else if (ch == 2) {
        std::copy(s, s + n * 2, o);
    } else {
        // ITU downmix of the common layouts: L R C LFE SL SR (...)
        const float k = 0.7071f;
        for (size_t i = 0; i < n; ++i) {
            const float* x = s + i * ch;
            float l = x[0], r = x[1];
            if (ch >= 3) { l += k * x[2]; r += k * x[2]; }
            if (ch >= 5) { l += k * x[ch >= 6 ? 4 : 3]; r += k * x[ch >= 6 ? 5 : 4]; }
            float norm = ch >= 5 ? 1.0f / (1.0f + 2 * k) : ch >= 3 ? 1.0f / (1.0f + k) : 1.0f;
            o[2 * i] = l * norm;
            o[2 * i + 1] = r * norm;
        }
    }
}

} // namespace

struct MediaPlayer::Impl {
    mutable std::mutex m;
    std::condition_variable cv;
    std::thread worker;
    bool quit = false;

    // load request
    bool loadRequested = false;
    Bytes data;
    std::string mime, url;
    uint64_t generation = 0;              // bumps on load/reset; stale work is dropped

    // set up by the worker
    State st = State::Empty;
    std::string err;
    MediaInfo mediaInfo;
    std::unique_ptr<Demuxer> demux;       // worker only after open
    std::unique_ptr<Demuxer> source, nextSource;   // load(source): becomes demux
    TrackInfo audioConfig, videoConfig;   // what the decoders were made for
    std::shared_ptr<const TrackInfo> audioSeen, videoSeen;
    std::unique_ptr<AudioDecoder> adec;
    std::unique_ptr<VideoDecoder> vdec;
    int audioTrack = -1, videoTrack = -1;

    // commands
    bool seekRequested = false;
    double seekTarget = 0;
    bool isSeeking = false;

    // playback state (guarded by m)
    bool isPaused = true;
    bool isEnded = false;
    bool loop = false;
    double volume = 1.0;
    bool muted = false;
    double tabGain = 1.0;
    double rate = 1.0;

    // audio output
    nxaudio_stream_t stream = NXAUDIO_INVALID_HANDLE;
    uint32_t streamRate = 0;
    double audioSegStart = 0;             // media time at stream position 0
    bool audioEndSent = false;
    bool audioFinished = false;
    std::vector<float> pendingPcm;        // stereo, at streamRate, already rate-scaled
    double pendingPts = 0;
    double resampleFrac = 0;              // linear resampler state for rate != 1
    float resampleLast[2] = {0, 0};

    // wall clock (no audio, or audio already finished)
    bool wallClock = true;
    double wallBase = 0;                  // media time at wallAnchor
    double wallAnchor = 0;                // steady seconds; valid while playing

    // demux/decode progress
    bool demuxEof = false;
    bool videoDrained = false;
    double trimBefore = 0;                // drop audio before this media time (exact seek)

    // video (queue guarded by m; current frame main-thread only)
    std::deque<VideoFrame> vq;
    VideoFrame current;
    bool haveCurrent = false;
    uint64_t version = 0;
    bool wantFrame = false;

    PlayerStats stats;
    std::vector<Event> events;

    // ---------------------------------------------------------------

    double clockLocked() const {
        double d = mediaInfo.duration;
        if (isEnded) return d;
        double t;
        if (!wallClock && stream != NXAUDIO_INVALID_HANDLE) {
            t = audioSegStart + nxaudio_stream_position(stream) * rate;
        } else {
            t = wallBase;
            if (!isPaused && !isSeeking) t += (nowSeconds() - wallAnchor) * rate;
        }
        if (d > 0) t = std::min(t, d);
        return std::max(0.0, t);
    }

    void freezeWall(double t) {
        wallBase = t;
        wallAnchor = nowSeconds();
    }

    void applyGain() {
        if (stream != NXAUDIO_INVALID_HANDLE) nxaudio_stream_set_gain(stream, muted ? 0.0f : float(volume * tabGain));
    }

    void destroyStream() {
        if (stream != NXAUDIO_INVALID_HANDLE) nxaudio_stream_destroy(stream);
        stream = NXAUDIO_INVALID_HANDLE;
        streamRate = 0;
    }

    void clearPlayback() {
        destroyStream();
        demux.reset();
        adec.reset();
        vdec.reset();
        audioTrack = videoTrack = -1;
        vq.clear();
        pendingPcm.clear();
        demuxEof = videoDrained = audioEndSent = audioFinished = false;
        seekRequested = isSeeking = false;
        isEnded = false;
        wallClock = true;
        freezeWall(0);
        haveCurrent = false;
        current = VideoFrame();
        wantFrame = false;
    }

    // ---- worker ----

    void run() {
        std::unique_lock<std::mutex> lk(m);
        while (!quit) {
            if (loadRequested) {
                loadRequested = false;
                uint64_t gen = generation;
                Bytes bytes = data;
                std::string mt = mime, u = url;
                std::unique_ptr<Demuxer> given = std::move(source);
                lk.unlock();
                open(std::move(given), bytes, mt, u, gen);
                lk.lock();
                continue;
            }
            if (st != State::Ready || !demux) { cv.wait(lk); continue; }
            if (seekRequested) {
                seekRequested = false;
                doSeek(seekTarget, lk);
                continue;
            }
            bool worked = step(lk);
            if (!worked) cv.wait_for(lk, std::chrono::milliseconds(5));
        }
    }

    void open(std::unique_ptr<Demuxer> given, Bytes bytes, const std::string& mt, const std::string& u, uint64_t gen) {
        std::string error;
        auto d = std::move(given);
        if (d) {
            if (!d->open()) { error = d->error(); d.reset(); }
        } else {
            d = createDemuxer(bytes, mt, u);
        }
        MediaInfo mi;
        std::unique_ptr<AudioDecoder> a;
        std::unique_ptr<VideoDecoder> v;
        int at = -1, vt = -1;
        if (!d) {
            Container c = bytes && error.empty() ? probeContainer(bytes->data(), bytes->size(), mt, u) : Container::Unknown;
            if (error.empty()) error = c == Container::Unknown ? "unrecognised media format" : std::string("could not read ") + containerName(c) + " file";
        } else {
            mi.container = d->container();
            mi.duration = d->duration();
            std::string aerr, verr;
            for (const auto& t : d->tracks()) {
                if (t.type == TrackType::Audio && at < 0) {
                    a = createAudioDecoder(t, &aerr);
                    if (a) { at = t.id; mi.hasAudio = true; mi.audio = t; mi.audioDecoder = a->implementation(); }
                } else if (t.type == TrackType::Video && vt < 0) {
                    v = createVideoDecoder(t, &verr);
                    if (v) { vt = t.id; mi.hasVideo = true; mi.video = t; mi.videoDecoder = v->implementation(); }
                }
            }
            if (at < 0 && vt < 0) error = !verr.empty() ? verr : !aerr.empty() ? aerr : "no playable track";
            mi.audioError = at < 0 ? aerr : "";
            mi.videoError = vt < 0 ? verr : "";
            if (!avcodecAvailable()) {
                for (const auto& t : d->tracks()) {
                    bool unplayed = (t.type == TrackType::Audio && at < 0) || (t.type == TrackType::Video && vt < 0);
                    if (unplayed && !canDecode(t.codec)) mi.needsFfmpeg = true;
                }
            }
            // keep info about a track we can't decode, for DevTools
            if (at < 0) for (const auto& t : d->tracks()) if (t.type == TrackType::Audio) { mi.audio = t; break; }
            if (vt < 0) for (const auto& t : d->tracks()) if (t.type == TrackType::Video) { mi.video = t; break; }
        }
        std::lock_guard<std::mutex> g(m);
        if (gen != generation) return;   // superseded by another load/reset
        if (!error.empty()) {
            st = State::Error;
            err = error;
            mediaInfo = mi;
            events.push_back(Event::Error);
            return;
        }
        demux = std::move(d);
        adec = std::move(a);
        vdec = std::move(v);
        audioTrack = at;
        videoTrack = vt;
        mediaInfo = mi;
        audioConfig = mi.audio;
        videoConfig = mi.video;
        audioSeen.reset();
        videoSeen.reset();
        st = State::Ready;
        wallClock = true;
        freezeWall(0);
        trimBefore = 0;
        wantFrame = true;
        events.push_back(Event::MetadataLoaded);
    }

    void ensureStream(uint32_t sampleRate) {
        if (!g_audioOutputEnabled) return;
        if (stream != NXAUDIO_INVALID_HANDLE && streamRate == sampleRate) return;
        double t = clockLocked();
        destroyStream();
        nxaudio_context_t ctx = sharedAudioContext();
        if (ctx == NXAUDIO_INVALID_HANDLE) return;
        stream = nxaudio_stream_create(ctx, sampleRate, 2, NXAUDIO_FORMAT_F32);
        if (stream == NXAUDIO_INVALID_HANDLE) return;
        streamRate = sampleRate;
        stats.audioOutput = nxaudio_context_backend(ctx);
        audioSegStart = t;
        nxaudio_stream_flush(stream, 0);
        applyGain();
        wallClock = false;
        if (!isPaused) nxaudio_stream_play(stream);
    }

    void doSeek(double target, std::unique_lock<std::mutex>& lk) {
        (void)lk;
        double d = mediaInfo.duration;
        if (d > 0) target = std::min(target, d);
        target = std::max(0.0, target);
        demux->seek(target);
        if (adec) adec->flush();
        if (vdec) vdec->flush();
        vq.clear();
        pendingPcm.clear();
        resampleFrac = 0;
        resampleLast[0] = resampleLast[1] = 0;
        demuxEof = videoDrained = audioEndSent = audioFinished = false;
        trimBefore = target;
        isEnded = false;
        if (stream != NXAUDIO_INVALID_HANDLE) {
            nxaudio_stream_flush(stream, 0);
            audioSegStart = target;
            wallClock = false;
        } else {
            wallClock = true;
        }
        freezeWall(target);
        wantFrame = true;
        isSeeking = false;
        events.push_back(Event::SeekDone);
    }

    // Append decoded audio to pendingPcm (trimmed, stereo, rate-scaled).
    void queueAudio(AudioFrame& f) {
        stats.audioFramesDecoded += f.frames();
        if (!g_audioOutputEnabled) return;
        ensureStream(f.sampleRate);
        if (stream == NXAUDIO_INVALID_HANDLE) return;
        std::vector<float> st2;
        toStereo(f, st2);
        size_t n = st2.size() / 2;
        size_t skip = 0;
        if (f.pts < trimBefore && f.sampleRate) {
            double over = (trimBefore - f.pts) * f.sampleRate;
            skip = size_t(std::min<double>(n, std::floor(over)));
        }
        if (skip >= n) return;
        if (std::abs(rate - 1.0) < 1e-6) {
            pendingPcm.insert(pendingPcm.end(), st2.begin() + skip * 2, st2.end());
            return;
        }
        // linear resample by `rate` (pitch follows speed)
        for (size_t i = skip; i < n;) {
            float l = st2[2 * i], r = st2[2 * i + 1];
            while (resampleFrac < 1.0) {
                float a = float(resampleFrac);
                pendingPcm.push_back(resampleLast[0] + (l - resampleLast[0]) * a);
                pendingPcm.push_back(resampleLast[1] + (r - resampleLast[1]) * a);
                resampleFrac += rate;
            }
            resampleFrac -= 1.0;
            resampleLast[0] = l;
            resampleLast[1] = r;
            ++i;
        }
    }

    // One unit of work. Returns false when there was nothing to do.
    bool step(std::unique_lock<std::mutex>& lk) {
        bool worked = false;
        // 1. hand PCM to the ring
        if (stream != NXAUDIO_INVALID_HANDLE && !pendingPcm.empty()) {
            size_t frames = pendingPcm.size() / 2;
            size_t space = nxaudio_stream_space(stream);
            size_t n = std::min(frames, space);
            if (n > 0 && nxaudio_stream_write(stream, pendingPcm.data(), n) == NXAUDIO_SUCCESS) {
                pendingPcm.erase(pendingPcm.begin(), pendingPcm.begin() + ptrdiff_t(n * 2));
                worked = true;
            }
        }
        if (stream != NXAUDIO_INVALID_HANDLE) stats.audioUnderruns = nxaudio_stream_underruns(stream);

        // Nobody is taking frames (a background tab doesn't call update()):
        // drop the late ones so audio keeps flowing.
        if (vq.size() >= kVideoQueueMax) {
            double now = clockLocked();
            while (vq.size() > 1 && vq[1].pts < now) { vq.pop_front(); ++stats.videoFramesDropped; }
        }

        // 2. demux more?
        double pendingSec = streamRate ? double(pendingPcm.size() / 2) / streamRate : 0;
        bool audioHungry = audioTrack >= 0 && pendingSec < kAudioPendingLow;
        bool videoHungry = videoTrack >= 0 && vq.size() < kVideoQueueLow;
        bool roomLeft = pendingSec < kAudioPendingMax && vq.size() < kVideoQueueMax;
        // With no audio output, decoded audio is dropped: don't race ahead of
        // the clock on audio-only media.
        if (audioTrack >= 0 && stream == NXAUDIO_INVALID_HANDLE && videoTrack < 0 && st == State::Ready) {
            audioHungry = !g_audioOutputEnabled ? lastAudioPts < clockLocked() + 0.5 : true;
        }
        if (!demuxEof && roomLeft && (audioHungry || videoHungry)) {
            uint64_t gen = generation;
            Packet p;
            // Decoding runs without the lock so the main thread never waits on
            // it; load/reset wait for workerBusy to clear before touching the
            // demuxer and decoders.
            workerBusy = true;
            lk.unlock();
            bool got = demux->readPacket(p);
            const bool waiting = !got && demux->waiting();
            std::vector<AudioFrame> afr;
            std::vector<VideoFrame> vfr;
            bool decodeFailed = false;
            std::string decodeError;
            if (got) {
                followConfig(p, vfr);
                if (p.track == audioTrack && adec) {
                    if (!adec->decode(p, afr)) { decodeError = adec->error(); }
                } else if (p.track == videoTrack && vdec) {
                    if (!vdec->decode(p, vfr)) { decodeError = vdec->error(); decodeFailed = true; }
                }
            }
            lk.lock();
            workerBusy = false;
            cv.notify_all();
            if (gen != generation || seekRequested) return true;   // work is stale
            if (waiting) return worked;   // the data is on its way
            if (!got) {
                demuxEof = true;
            } else {
                for (auto& f : afr) { lastAudioPts = f.pts; queueAudio(f); }
                pushVideo(vfr);
                if (decodeFailed && ++decodeErrors > 50 && stats.videoFramesDecoded == 0) {
                    // a stream that never decodes is an error, not a stall
                    st = State::Error;
                    err = decodeError.empty() ? "video decode failed" : decodeError;
                    events.push_back(Event::Error);
                }
            }
            return true;
        }

        // 3. end of data
        if (demuxEof) {
            if (videoTrack >= 0 && !videoDrained && vdec) {
                std::vector<VideoFrame> vfr;
                uint64_t gen = generation;
                workerBusy = true;
                lk.unlock();
                vdec->drain(vfr);
                lk.lock();
                workerBusy = false;
                cv.notify_all();
                if (gen != generation) return true;
                pushVideo(vfr);
                videoDrained = true;
                worked = true;
            }
            if (stream != NXAUDIO_INVALID_HANDLE && pendingPcm.empty() && !audioEndSent) {
                nxaudio_stream_end(stream);
                audioEndSent = true;
                worked = true;
            }
        }
        return worked;
    }

    /// A stream switched to another quality: its frames need new decoders.
    /// Runs without the lock, like decoding
    void followConfig(const Packet& p, std::vector<VideoFrame>& leftOver) {
        const bool audio = p.track == audioTrack && adec, video = p.track == videoTrack && vdec;
        auto& seen = audio ? audioSeen : videoSeen;
        if (!p.config || !(audio || video) || p.config == seen) return;
        seen = p.config;
        TrackInfo& current = audio ? audioConfig : videoConfig;
        const TrackInfo& c = *p.config;
        if (c.codec == current.codec && c.extradata == current.extradata && c.width == current.width &&
            c.height == current.height && c.sampleRate == current.sampleRate && c.channels == current.channels) return;
        std::string why;
        if (audio) {
            if (auto d = createAudioDecoder(c, &why)) adec = std::move(d);
        } else if (auto d = createVideoDecoder(c, &why)) {
            vdec->drain(leftOver);
            vdec = std::move(d);
        }
        current = c;
    }

    void pushVideo(std::vector<VideoFrame>& frames) {
        for (auto& f : frames) {
            ++stats.videoFramesDecoded;
            if (f.width != mediaInfo.video.width || f.height != mediaInfo.video.height) {
                mediaInfo.video.width = f.width;
                mediaInfo.video.height = f.height;
                events.push_back(Event::Resized);
            }
            // decoders hand frames out in presentation order; keep it sorted anyway
            auto it = std::upper_bound(vq.begin(), vq.end(), f.pts,
                                       [](double t, const VideoFrame& x) { return t < x.pts; });
            vq.insert(it, std::move(f));
        }
    }

    double lastAudioPts = 0;
    int decodeErrors = 0;
    bool workerBusy = false;

    void waitIdle(std::unique_lock<std::mutex>& lk) { cv.wait(lk, [&] { return !workerBusy; }); }
};

// ------------------------------------------------------------------- API

void MediaPlayer::setAudioOutputEnabled(bool enabled) { g_audioOutputEnabled = enabled; }

MediaPlayer::MediaPlayer() : impl_(std::make_unique<Impl>()) {
    impl_->worker = std::thread([this] { impl_->run(); });
}

MediaPlayer::~MediaPlayer() {
    {
        std::lock_guard<std::mutex> g(impl_->m);
        impl_->quit = true;
        ++impl_->generation;
    }
    impl_->cv.notify_all();
    if (impl_->worker.joinable()) impl_->worker.join();
    impl_->clearPlayback();
}

void MediaPlayer::load(Bytes data, const std::string& mimeType, const std::string& url) {
    auto& I = *impl_;
    std::unique_lock<std::mutex> lk(I.m);
    ++I.generation;
    I.waitIdle(lk);
    I.clearPlayback();
    I.decodeErrors = 0;
    I.data = std::move(data);
    I.source = std::move(I.nextSource);
    I.mime = mimeType;
    I.url = url;
    I.loadRequested = true;
    I.st = State::Loading;
    I.err.clear();
    I.mediaInfo = MediaInfo();
    I.stats = PlayerStats();
    I.events.clear();
    I.cv.notify_all();
}

void MediaPlayer::load(std::unique_ptr<Demuxer> source) {
    {
        std::lock_guard<std::mutex> g(impl_->m);
        impl_->nextSource = std::move(source);
    }
    load(Bytes(), {}, {});
}

void MediaPlayer::setDuration(double seconds) {
    std::lock_guard<std::mutex> g(impl_->m);
    impl_->mediaInfo.duration = std::isfinite(seconds) ? std::max(0.0, seconds) : 0;
}

void MediaPlayer::reset() {
    auto& I = *impl_;
    std::unique_lock<std::mutex> lk(I.m);
    ++I.generation;
    I.waitIdle(lk);
    I.clearPlayback();
    I.loadRequested = false;
    I.data.reset();
    I.st = State::Empty;
    I.err.clear();
    I.mediaInfo = MediaInfo();
    I.events.clear();
    I.isPaused = true;
}

void MediaPlayer::play() {
    auto& I = *impl_;
    std::lock_guard<std::mutex> g(I.m);
    if (I.isEnded) {
        // playing an ended element starts it over
        I.isEnded = false;
        I.seekRequested = true;
        I.seekTarget = 0;
        I.isSeeking = true;
        I.freezeWall(0);
    }
    if (!I.isPaused) return;
    if (I.wallClock || I.stream == NXAUDIO_INVALID_HANDLE) I.freezeWall(I.wallBase);
    I.isPaused = false;
    if (I.stream != NXAUDIO_INVALID_HANDLE) nxaudio_stream_play(I.stream);
    I.cv.notify_all();
}

void MediaPlayer::pause() {
    auto& I = *impl_;
    std::lock_guard<std::mutex> g(I.m);
    if (I.isPaused) return;
    double t = I.clockLocked();
    I.isPaused = true;
    if (I.stream != NXAUDIO_INVALID_HANDLE) nxaudio_stream_pause(I.stream);
    I.freezeWall(t);
}

void MediaPlayer::seek(double seconds) {
    auto& I = *impl_;
    std::lock_guard<std::mutex> g(I.m);
    if (!std::isfinite(seconds)) return;
    I.seekRequested = true;
    I.seekTarget = seconds;
    I.isSeeking = true;
    I.isEnded = false;
    double d = I.mediaInfo.duration;
    I.freezeWall(std::max(0.0, d > 0 ? std::min(seconds, d) : seconds));
    I.cv.notify_all();
}

void MediaPlayer::setVolume(double v) {
    auto& I = *impl_;
    std::lock_guard<std::mutex> g(I.m);
    I.volume = std::clamp(v, 0.0, 1.0);
    I.applyGain();
}

void MediaPlayer::setMuted(bool mu) {
    auto& I = *impl_;
    std::lock_guard<std::mutex> g(I.m);
    I.muted = mu;
    I.applyGain();
}

void MediaPlayer::setTabGain(double gain) {
    auto& I = *impl_;
    std::lock_guard<std::mutex> g(I.m);
    I.tabGain = std::isfinite(gain) ? std::clamp(gain, 0.0, 1.0) : 1.0;
    I.applyGain();
}

void MediaPlayer::setRate(double r) {
    auto& I = *impl_;
    std::lock_guard<std::mutex> g(I.m);
    r = std::clamp(r, 0.0625, 16.0);
    if (std::abs(r - I.rate) < 1e-9) return;
    double t = I.clockLocked();
    I.rate = r;
    I.freezeWall(t);
    // Queued audio was scaled for the old rate: re-seek to here.
    if (I.st == State::Ready && I.audioTrack >= 0 && I.stream != NXAUDIO_INVALID_HANDLE) {
        I.seekRequested = true;
        I.seekTarget = t;
        I.isSeeking = true;
        I.cv.notify_all();
    }
}

void MediaPlayer::setLoop(bool loop) {
    std::lock_guard<std::mutex> g(impl_->m);
    impl_->loop = loop;
}

bool MediaPlayer::update() {
    auto& I = *impl_;
    std::lock_guard<std::mutex> g(I.m);
    if (I.st != State::Ready) return false;

    // audio ran out before the video did: carry on with the wall clock
    if (!I.wallClock && I.stream != NXAUDIO_INVALID_HANDLE && I.audioEndSent && !I.audioFinished &&
        nxaudio_stream_finished(I.stream)) {
        I.audioFinished = true;
        double t = I.clockLocked();
        I.wallClock = true;
        I.freezeWall(t);
    }

    double clock = I.clockLocked();
    bool newFrame = false;
    if (!I.isSeeking && !I.seekRequested && !I.vq.empty()) {
        bool show = false;
        // drop frames whose successor is already due
        while (I.vq.size() >= 2 && I.vq[1].pts <= clock) {
            I.vq.pop_front();
            ++I.stats.videoFramesDropped;
        }
        if (I.vq.front().pts <= clock + 0.004) show = true;
        // after load/seek show the first frame at once, even while paused
        if (I.wantFrame && (I.vq.back().pts >= clock - 0.001 || I.videoDrained || I.vq.size() >= kVideoQueueLow))
            show = true;
        if (show) {
            I.current = std::move(I.vq.front());
            I.vq.pop_front();
            I.haveCurrent = true;
            ++I.version;
            ++I.stats.videoFramesShown;
            I.wantFrame = false;
            newFrame = true;
        }
    }

    // the end
    if (!I.isEnded && !I.isSeeking && !I.seekRequested && I.demuxEof) {
        bool audioDone = I.audioTrack < 0 || I.stream == NXAUDIO_INVALID_HANDLE || I.audioFinished ||
                         (I.audioEndSent && nxaudio_stream_finished(I.stream));
        bool videoDone = I.videoTrack < 0 || (I.videoDrained && I.vq.empty());
        // with no audio output, audio-only media ends when the clock gets there
        if (I.audioTrack >= 0 && I.stream == NXAUDIO_INVALID_HANDLE && I.videoTrack < 0)
            audioDone = clock >= I.mediaInfo.duration - 1e-3;
        if (I.videoTrack >= 0 && I.audioTrack < 0) videoDone = videoDone && clock >= I.mediaInfo.duration - 0.05;
        if (audioDone && videoDone && !I.isPaused) {
            if (I.loop) {
                I.seekRequested = true;
                I.seekTarget = 0;
                I.isSeeking = true;
                I.freezeWall(0);
                I.cv.notify_all();
            } else {
                if (I.mediaInfo.duration <= 0) I.mediaInfo.duration = clock;
                I.isEnded = true;
                I.isPaused = true;
                if (I.stream != NXAUDIO_INVALID_HANDLE) nxaudio_stream_pause(I.stream);
                I.freezeWall(I.mediaInfo.duration);
                I.events.push_back(Event::Ended);
            }
        }
    }
    I.cv.notify_all();   // the worker may be waiting for queue room
    return newFrame;
}

MediaPlayer::State MediaPlayer::state() const { std::lock_guard<std::mutex> g(impl_->m); return impl_->st; }
std::string MediaPlayer::error() const { std::lock_guard<std::mutex> g(impl_->m); return impl_->err; }
MediaInfo MediaPlayer::info() const { std::lock_guard<std::mutex> g(impl_->m); return impl_->mediaInfo; }
PlayerStats MediaPlayer::stats() const { std::lock_guard<std::mutex> g(impl_->m); return impl_->stats; }
double MediaPlayer::currentTime() const { std::lock_guard<std::mutex> g(impl_->m); return impl_->clockLocked(); }
double MediaPlayer::duration() const { std::lock_guard<std::mutex> g(impl_->m); return impl_->mediaInfo.duration; }
bool MediaPlayer::paused() const { std::lock_guard<std::mutex> g(impl_->m); return impl_->isPaused; }
bool MediaPlayer::ended() const { std::lock_guard<std::mutex> g(impl_->m); return impl_->isEnded; }
bool MediaPlayer::seeking() const { std::lock_guard<std::mutex> g(impl_->m); return impl_->isSeeking || impl_->seekRequested; }

const VideoFrame* MediaPlayer::currentVideoFrame() const {
    return impl_->haveCurrent ? &impl_->current : nullptr;
}

uint64_t MediaPlayer::videoFrameVersion() const { return impl_->version; }

std::vector<MediaPlayer::Event> MediaPlayer::pollEvents() {
    std::lock_guard<std::mutex> g(impl_->m);
    std::vector<Event> out;
    out.swap(impl_->events);
    return out;
}

} // namespace nxmedia
