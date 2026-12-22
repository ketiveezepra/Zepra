// NXMedia: demuxers, decoders, canPlayType and the player.
// Fixtures in test/media are made by test/media/make_fixtures.sh (1 s of a
// 440 Hz sine; 64x48 video, red for 0.5 s then blue). Codecs that need the
// system libavcodec skip when it isn't installed.

#include "nxmedia/decoder.h"
#include "nxmedia/demuxer.h"
#include "nxmedia/player.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <thread>

using namespace nxmedia;

#ifndef NXMEDIA_FIXTURES
#define NXMEDIA_FIXTURES "test/media"
#endif

static Bytes readFixture(const std::string& name) {
    std::ifstream f(std::string(NXMEDIA_FIXTURES) + "/" + name, std::ios::binary);
    if (!f) return nullptr;
    return std::make_shared<std::vector<uint8_t>>(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

// Little WAV writer for synthetic tests.
static Bytes makeWav(uint32_t rate, uint16_t channels, const std::vector<int16_t>& samples) {
    auto v = std::make_shared<std::vector<uint8_t>>();
    auto u32 = [&](uint32_t x) { for (int i = 0; i < 4; ++i) v->push_back(uint8_t(x >> (8 * i))); };
    auto u16 = [&](uint16_t x) { v->push_back(uint8_t(x)); v->push_back(uint8_t(x >> 8)); };
    uint32_t dataBytes = uint32_t(samples.size() * 2);
    v->insert(v->end(), {'R', 'I', 'F', 'F'}); u32(36 + dataBytes);
    v->insert(v->end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '}); u32(16);
    u16(1); u16(channels); u32(rate); u32(rate * channels * 2); u16(uint16_t(channels * 2)); u16(16);
    v->insert(v->end(), {'d', 'a', 't', 'a'}); u32(dataBytes);
    for (int16_t s : samples) u16(uint16_t(s));
    return v;
}

// Decode a whole audio file; returns interleaved samples (first track).
static std::vector<float> decodeAll(const Bytes& b, TrackInfo* trackOut = nullptr, uint32_t* rate = nullptr,
                                    uint16_t* channels = nullptr, std::string hint = {}) {
    auto d = createDemuxer(b, "", hint);
    EXPECT_TRUE(d) << "no demuxer";
    if (!d) return {};
    const TrackInfo* audio = nullptr;
    for (auto& t : d->tracks()) if (t.type == TrackType::Audio) { audio = &t; break; }
    EXPECT_TRUE(audio);
    if (!audio) return {};
    if (trackOut) *trackOut = *audio;
    std::string err;
    auto dec = createAudioDecoder(*audio, &err);
    EXPECT_TRUE(dec) << err;
    if (!dec) return {};
    std::vector<float> out;
    Packet p;
    std::vector<AudioFrame> frames;
    while (d->readPacket(p)) {
        if (p.track != audio->id) continue;
        frames.clear();
        EXPECT_TRUE(dec->decode(p, frames)) << dec->error();
        for (auto& f : frames) {
            if (rate) *rate = f.sampleRate;
            if (channels) *channels = f.channels;
            out.insert(out.end(), f.samples.begin(), f.samples.end());
        }
    }
    return out;
}

// Crossings per second of one channel with a little hysteresis (so quiet
// noise doesn't count): ~2x the frequency of a sine.
static double estimateFrequency(const std::vector<float>& s, int channels, int ch, uint32_t rate, size_t skipFrames = 0) {
    size_t frames = s.size() / channels;
    size_t first = skipFrames, last = frames > 200 ? frames - 200 : frames;
    int crossings = 0, state = 0;
    size_t firstCross = 0, lastCross = 0;
    for (size_t i = first; i < last; ++i) {
        float x = s[i * channels + ch];
        int ns = x > 0.02f ? 1 : x < -0.02f ? -1 : state;
        if (state != 0 && ns != state) {
            if (crossings == 0) firstCross = i;
            lastCross = i;
            ++crossings;
        }
        state = ns;
    }
    if (crossings < 2) return 0;
    return (crossings - 1) / 2.0 / (double(lastCross - firstCross) / rate);
}

static double rms(const std::vector<float>& s) {
    double sum = 0;
    for (float x : s) sum += double(x) * x;
    return s.empty() ? 0 : std::sqrt(sum / s.size());
}

// ------------------------------------------------------------- probing

TEST(NxMediaProbe, MagicBytesThenMimeThenExtension) {
    const uint8_t wav[] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E'};
    EXPECT_EQ(probeContainer(wav, sizeof wav), Container::WAV);
    const uint8_t mp4[] = {0, 0, 0, 0x18, 'f', 't', 'y', 'p', 'i', 's', 'o', 'm'};
    EXPECT_EQ(probeContainer(mp4, sizeof mp4), Container::MP4);
    const uint8_t mkv[] = {0x1A, 0x45, 0xDF, 0xA3};
    EXPECT_EQ(probeContainer(mkv, sizeof mkv), Container::Matroska);
    const uint8_t id3[] = {'I', 'D', '3', 4, 0, 0, 0, 0, 0, 0};
    EXPECT_EQ(probeContainer(id3, sizeof id3), Container::MP3);
    const uint8_t junk[] = {1, 2, 3, 4};
    EXPECT_EQ(probeContainer(junk, sizeof junk, "audio/flac"), Container::FLAC);
    EXPECT_EQ(probeContainer(junk, sizeof junk, "", "https://x.test/a/b.webm?x=1"), Container::Matroska);
    EXPECT_EQ(probeContainer(junk, sizeof junk), Container::Unknown);
}

// ------------------------------------------------------------- WAV / PCM

TEST(NxMediaWav, SyntheticStereoRoundTrip) {
    std::vector<int16_t> s;
    for (int i = 0; i < 4410; ++i) { s.push_back(int16_t(i)); s.push_back(int16_t(-i)); }
    TrackInfo t;
    uint32_t rate = 0;
    uint16_t ch = 0;
    auto out = decodeAll(makeWav(44100, 2, s), &t, &rate, &ch);
    EXPECT_EQ(t.codec, Codec::PCM_S16LE);
    EXPECT_EQ(rate, 44100u);
    EXPECT_EQ(ch, 2);
    EXPECT_NEAR(t.duration, 0.1, 1e-9);
    ASSERT_EQ(out.size(), s.size());
    EXPECT_FLOAT_EQ(out[2 * 100], 100 / 32768.0f);
    EXPECT_FLOAT_EQ(out[2 * 100 + 1], -100 / 32768.0f);
}

TEST(NxMediaWav, SeekLandsOnTheRightFrame) {
    std::vector<int16_t> s(8000);
    for (int i = 0; i < 8000; ++i) s[i] = int16_t(i);
    auto d = createDemuxer(makeWav(8000, 1, s));
    ASSERT_TRUE(d);
    ASSERT_TRUE(d->seek(0.5));
    Packet p;
    ASSERT_TRUE(d->readPacket(p));
    EXPECT_NEAR(p.pts, 0.5, 1e-9);
    EXPECT_EQ(int16_t(p.data[0] | (p.data[1] << 8)), 4000);
}

TEST(NxMediaWav, FixtureIs440Hz) {
    auto b = readFixture("sine.wav");
    ASSERT_TRUE(b);
    uint32_t rate = 0;
    auto out = decodeAll(b, nullptr, &rate);
    EXPECT_EQ(rate, 8000u);
    EXPECT_NEAR(estimateFrequency(out, 1, 0, rate), 440, 5);
}

TEST(NxMediaWav, DamagedFilesFailCleanly) {
    auto b = std::make_shared<std::vector<uint8_t>>(std::vector<uint8_t>{'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm'});
    EXPECT_FALSE(createDemuxer(b));
    auto empty = std::make_shared<std::vector<uint8_t>>();
    EXPECT_FALSE(createDemuxer(empty));
}

// ------------------------------------------------------------- FLAC (our own decoder)

TEST(NxMediaFlac, MonoDecodesToTheSine) {
    auto b = readFixture("sine.flac");
    ASSERT_TRUE(b);
    TrackInfo t;
    uint32_t rate = 0;
    auto out = decodeAll(b, &t, &rate);
    EXPECT_EQ(t.codec, Codec::FLAC);
    EXPECT_NEAR(t.duration, 1.0, 0.01);
    EXPECT_EQ(out.size(), 8000u);
    EXPECT_NEAR(estimateFrequency(out, 1, 0, rate), 440, 5);
    EXPECT_GT(rms(out), 0.05);
}

TEST(NxMediaFlac, LosslessAgainstTheWav) {
    auto w = decodeAll(readFixture("sine.wav"));
    auto f = decodeAll(readFixture("sine.flac"));
    ASSERT_EQ(w.size(), f.size());
    for (size_t i = 0; i < w.size(); ++i) ASSERT_FLOAT_EQ(w[i], f[i]) << "sample " << i;
}

TEST(NxMediaFlac, StereoDecorrelation) {
    auto b = readFixture("stereo.flac");
    ASSERT_TRUE(b);
    uint32_t rate = 0;
    uint16_t ch = 0;
    auto out = decodeAll(b, nullptr, &rate, &ch);
    ASSERT_EQ(ch, 2);
    EXPECT_NEAR(estimateFrequency(out, 2, 0, rate), 440, 5);
    EXPECT_NEAR(estimateFrequency(out, 2, 1, rate), 880, 8);
}

TEST(NxMediaFlac, SeekIndexIsExact) {
    auto d = createDemuxer(readFixture("sine.flac"));
    ASSERT_TRUE(d);
    d->seek(0.6);
    Packet p;
    ASSERT_TRUE(d->readPacket(p));
    EXPECT_LE(p.pts, 0.6);
    EXPECT_GT(p.pts + 0.6, 0.6);   // within one block before
}

// ------------------------------------------------------------- MP3 / AAC / Ogg / Opus

TEST(NxMediaMp3, FramesIndexedAndDurationRight) {
    auto d = createDemuxer(readFixture("sine.mp3"));
    ASSERT_TRUE(d);
    EXPECT_EQ(d->container(), Container::MP3);
    ASSERT_EQ(d->tracks().size(), 1u);
    EXPECT_EQ(d->tracks()[0].codec, Codec::MP3);
    EXPECT_EQ(d->tracks()[0].sampleRate, 8000u);
    EXPECT_NEAR(d->duration(), 1.0, 0.15);   // encoder padding
}

TEST(NxMediaAdts, HeaderBecomesAudioSpecificConfig) {
    auto d = createDemuxer(readFixture("sine.aac"));
    ASSERT_TRUE(d);
    const auto& t = d->tracks()[0];
    EXPECT_EQ(t.codec, Codec::AAC);
    EXPECT_EQ(t.codecString, "mp4a.40.2");
    ASSERT_EQ(t.extradata.size(), 2u);
    EXPECT_EQ(t.extradata[0] >> 3, 2);   // AAC-LC
    EXPECT_EQ(t.sampleRate, 8000u);
}

TEST(NxMediaOgg, VorbisHeadersBecomeExtradata) {
    auto d = createDemuxer(readFixture("sine.ogg"));
    ASSERT_TRUE(d);
    const auto& t = d->tracks()[0];
    EXPECT_EQ(t.codec, Codec::Vorbis);
    EXPECT_EQ(t.sampleRate, 8000u);
    ASSERT_GT(t.extradata.size(), 30u);
    EXPECT_EQ(t.extradata[0], 2);   // Xiph lacing of three headers
    EXPECT_NEAR(d->duration(), 1.0, 0.02);
    Packet p;
    int packets = 0;
    while (d->readPacket(p)) ++packets;
    EXPECT_GT(packets, 5);
}

TEST(NxMediaOgg, OpusPreSkipAndDuration) {
    auto d = createDemuxer(readFixture("sine.opus"));
    ASSERT_TRUE(d);
    const auto& t = d->tracks()[0];
    EXPECT_EQ(t.codec, Codec::Opus);
    EXPECT_EQ(t.sampleRate, 48000u);
    EXPECT_GT(t.codecDelay, 0);
    EXPECT_NEAR(d->duration(), 1.0, 0.03);
}

class NxMediaAvcodec : public ::testing::Test {
protected:
    void SetUp() override {
        if (!avcodecAvailable()) GTEST_SKIP() << "libavcodec not installed";
    }
};

TEST_F(NxMediaAvcodec, CompressedAudioDecodesToTheSine) {
    for (const char* name : {"sine.mp3", "sine.m4a", "sine.aac", "sine.ogg", "sine.opus", "sine_opus.webm"}) {
        SCOPED_TRACE(name);
        auto b = readFixture(name);
        ASSERT_TRUE(b);
        uint32_t rate = 0;
        uint16_t ch = 0;
        auto out = decodeAll(b, nullptr, &rate, &ch, name);
        ASSERT_GT(ch, 0);
        ASSERT_GT(out.size(), size_t(rate / 2) * ch);
        // skip the encoder's start-up
        EXPECT_NEAR(estimateFrequency(out, ch, 0, rate, rate / 10), 440, 12);
        EXPECT_GT(rms(out), 0.05);
    }
}

// ------------------------------------------------------------- MP4 / WebM video

TEST(NxMediaMp4, TracksAndSampleTables) {
    auto d = createDemuxer(readFixture("video_h264.mp4"));
    ASSERT_TRUE(d);
    EXPECT_EQ(d->container(), Container::MP4);
    const TrackInfo* v = nullptr;
    const TrackInfo* a = nullptr;
    for (auto& t : d->tracks()) (t.type == TrackType::Video ? v : a) = &t;
    ASSERT_TRUE(v);
    ASSERT_TRUE(a);
    EXPECT_EQ(v->codec, Codec::H264);
    EXPECT_EQ(v->codecString.substr(0, 7), "avc1.64");   // High profile
    EXPECT_EQ(v->width, 64u);
    EXPECT_EQ(v->height, 48u);
    EXPECT_NEAR(v->frameRate, 10, 0.5);
    EXPECT_FALSE(v->extradata.empty());
    EXPECT_EQ(a->codec, Codec::AAC);
    EXPECT_EQ(a->codecString, "mp4a.40.2");
    EXPECT_NEAR(d->duration(), 1.0, 0.1);

    // packets come out interleaved by decode time; video has B-frames
    Packet p;
    int video = 0, audio = 0, keys = 0;
    bool reordered = false;
    double lastDts = -1;
    while (d->readPacket(p)) {
        if (p.track == v->id) {
            ++video;
            if (p.keyframe) ++keys;
            if (std::abs(p.pts - p.dts) > 1e-6) reordered = true;
            EXPECT_GE(p.dts, lastDts - 1e-9);
            lastDts = p.dts;
        } else {
            ++audio;
        }
    }
    EXPECT_EQ(video, 10);
    EXPECT_GE(keys, 2);   // GOP of 5
    EXPECT_TRUE(reordered);
    EXPECT_GT(audio, 5);
}

TEST(NxMediaMp4, SeekGoesToThePreviousKeyframe) {
    auto d = createDemuxer(readFixture("video_h264.mp4"));
    ASSERT_TRUE(d);
    d->seek(0.75);
    Packet p;
    while (d->readPacket(p) && d->tracks()[size_t(p.track)].type != TrackType::Video) {}
    EXPECT_TRUE(p.keyframe);
    EXPECT_LE(p.pts, 0.75);
    EXPECT_GE(p.pts, 0.45);
}

TEST(NxMediaMp4, FragmentedFile) {
    auto d = createDemuxer(readFixture("video_frag.mp4"));
    ASSERT_TRUE(d) << "fragmented MP4 should open";
    EXPECT_EQ(d->tracks()[0].codec, Codec::H264);
    Packet p;
    int n = 0;
    while (d->readPacket(p)) ++n;
    EXPECT_EQ(n, 10);
    EXPECT_NEAR(d->duration(), 1.0, 0.11);
}

TEST(NxMediaMatroska, Vp9WebM) {
    auto d = createDemuxer(readFixture("video_vp9.webm"));
    ASSERT_TRUE(d);
    EXPECT_EQ(d->container(), Container::Matroska);
    const auto& t = d->tracks()[0];
    EXPECT_EQ(t.codec, Codec::VP9);
    EXPECT_EQ(t.width, 64u);
    EXPECT_EQ(t.height, 48u);
    Packet p;
    int n = 0, keys = 0;
    while (d->readPacket(p)) { ++n; if (p.keyframe) ++keys; }
    EXPECT_EQ(n, 10);
    EXPECT_GE(keys, 2);
    EXPECT_NEAR(d->duration(), 1.0, 0.11);
}

TEST(NxMediaMatroska, OpusInWebM) {
    auto d = createDemuxer(readFixture("sine_opus.webm"));
    ASSERT_TRUE(d);
    EXPECT_EQ(d->tracks()[0].codec, Codec::Opus);
    EXPECT_FALSE(d->tracks()[0].extradata.empty());
}

static void expectColor(const VideoFrame& f, int r, int g, int b) {
    ASSERT_EQ(f.rgba.size(), size_t(f.width) * f.height * 4);
    const uint8_t* px = f.rgba.data() + (size_t(f.height / 2) * f.width + f.width / 2) * 4;
    EXPECT_NEAR(px[0], r, 24);
    EXPECT_NEAR(px[1], g, 24);
    EXPECT_NEAR(px[2], b, 24);
    EXPECT_EQ(px[3], 255);
}

static std::vector<VideoFrame> decodeVideo(const char* name) {
    auto d = createDemuxer(readFixture(name));
    EXPECT_TRUE(d);
    if (!d) return {};
    const TrackInfo* v = nullptr;
    for (auto& t : d->tracks()) if (t.type == TrackType::Video) v = &t;
    EXPECT_TRUE(v);
    std::string err;
    auto dec = v ? createVideoDecoder(*v, &err) : nullptr;
    EXPECT_TRUE(dec) << err;
    if (!dec) return {};
    std::vector<VideoFrame> out;
    Packet p;
    while (d->readPacket(p)) if (p.track == v->id) EXPECT_TRUE(dec->decode(p, out)) << dec->error();
    dec->drain(out);
    return out;
}

TEST_F(NxMediaAvcodec, H264FramesInPresentationOrder) {
    auto frames = decodeVideo("video_h264.mp4");
    ASSERT_EQ(frames.size(), 10u);
    for (size_t i = 1; i < frames.size(); ++i) EXPECT_GT(frames[i].pts, frames[i - 1].pts);
    EXPECT_EQ(frames[0].width, 64u);
    expectColor(frames[0], 255, 0, 0);
    expectColor(frames[9], 0, 0, 255);
}

TEST_F(NxMediaAvcodec, Vp9Frames) {
    auto frames = decodeVideo("video_vp9.webm");
    ASSERT_EQ(frames.size(), 10u);
    expectColor(frames[1], 255, 0, 0);
    expectColor(frames[8], 0, 0, 255);
}

// ------------------------------------------------------------- canPlayType

TEST(NxMediaCanPlayType, OwnCodecs) {
    EXPECT_EQ(canPlayType("audio/wav"), "probably");
    EXPECT_EQ(canPlayType("audio/flac"), "probably");
    EXPECT_EQ(canPlayType("audio/ogg; codecs=flac"), "probably");
    EXPECT_EQ(canPlayType("audio/wav; codecs=\"1\""), "probably");
    EXPECT_EQ(canPlayType("video/x-unknown"), "");
    EXPECT_EQ(canPlayType(""), "");
    EXPECT_EQ(canPlayType("audio/mp4; codecs=\"avc1.42E01E\""), "");   // video codec in audio/
    EXPECT_EQ(canPlayType("video/mp4; codecs=\"hev9.1\""), "");
}

TEST_F(NxMediaAvcodec, SystemCodecs) {
    EXPECT_EQ(canPlayType("audio/mpeg"), "probably");
    EXPECT_EQ(canPlayType("video/mp4"), "maybe");
    EXPECT_EQ(canPlayType("video/mp4; codecs=\"avc1.42E01E, mp4a.40.2\""), "probably");
    EXPECT_EQ(canPlayType("video/webm; codecs=\"vp9, opus\""), "probably");
    EXPECT_EQ(canPlayType("VIDEO/WEBM; CODECS=\"vp09.00.10.08\""), "probably");
    EXPECT_EQ(canPlayType("audio/ogg; codecs=opus"), "probably");
}

// ------------------------------------------------------------- player

class NxMediaPlayer : public ::testing::Test {
protected:
    static void SetUpTestSuite() { MediaPlayer::setAudioOutputEnabled(false); }
    static void TearDownTestSuite() { MediaPlayer::setAudioOutputEnabled(true); }

    // Pump update() until pred or timeout; collects events.
    template <typename P>
    bool pumpUntil(MediaPlayer& p, P pred, double seconds, std::vector<MediaPlayer::Event>* ev = nullptr) {
        auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (std::chrono::steady_clock::now() < end) {
            p.update();
            auto e = p.pollEvents();
            if (ev) ev->insert(ev->end(), e.begin(), e.end());
            if (pred()) {
                // The worker may have finished after the poll above: take the
                // events that came with what pred() saw
                e = p.pollEvents();
                if (ev) ev->insert(ev->end(), e.begin(), e.end());
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    }
    static bool has(const std::vector<MediaPlayer::Event>& ev, MediaPlayer::Event e) {
        return std::find(ev.begin(), ev.end(), e) != ev.end();
    }
};

TEST_F(NxMediaPlayer, LoadPlayEnd) {
    std::vector<int16_t> s(2000, 1000);   // 0.25 s at 8 kHz
    MediaPlayer p;
    std::vector<MediaPlayer::Event> ev;
    p.load(makeWav(8000, 1, s));
    ASSERT_TRUE(pumpUntil(p, [&] { return p.state() == MediaPlayer::State::Ready; }, 2, &ev));
    EXPECT_TRUE(has(ev, MediaPlayer::Event::MetadataLoaded));
    EXPECT_NEAR(p.duration(), 0.25, 1e-6);
    EXPECT_TRUE(p.paused());
    EXPECT_EQ(p.info().audioDecoder, "nxmedia");
    p.play();
    EXPECT_FALSE(p.paused());
    ASSERT_TRUE(pumpUntil(p, [&] { return p.ended(); }, 3, &ev));
    EXPECT_TRUE(has(ev, MediaPlayer::Event::Ended));
    EXPECT_TRUE(p.paused());
    EXPECT_NEAR(p.currentTime(), 0.25, 1e-6);
}

TEST_F(NxMediaPlayer, PauseFreezesTheClockAndSeekMovesIt) {
    std::vector<int16_t> s(16000, 0);   // 2 s
    MediaPlayer p;
    p.load(makeWav(8000, 1, s));
    ASSERT_TRUE(pumpUntil(p, [&] { return p.state() == MediaPlayer::State::Ready; }, 2));
    p.play();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    p.pause();
    double t = p.currentTime();
    EXPECT_GT(t, 0.08);
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    EXPECT_DOUBLE_EQ(p.currentTime(), t);

    std::vector<MediaPlayer::Event> ev;
    p.seek(1.5);   // the worker may finish it before we look
    ASSERT_TRUE(pumpUntil(p, [&] { return !p.seeking(); }, 2, &ev));
    EXPECT_TRUE(has(ev, MediaPlayer::Event::SeekDone));
    EXPECT_NEAR(p.currentTime(), 1.5, 1e-6);
    p.seek(99);   // past the end clamps to the duration
    ASSERT_TRUE(pumpUntil(p, [&] { return !p.seeking(); }, 2));
    EXPECT_NEAR(p.currentTime(), 2.0, 1e-6);
}

TEST_F(NxMediaPlayer, LoopRestarts) {
    std::vector<int16_t> s(800, 0);   // 0.1 s
    MediaPlayer p;
    p.load(makeWav(8000, 1, s));
    ASSERT_TRUE(pumpUntil(p, [&] { return p.state() == MediaPlayer::State::Ready; }, 2));
    p.setLoop(true);
    p.play();
    std::this_thread::sleep_for(std::chrono::milliseconds(350));
    for (int i = 0; i < 20; ++i) { p.update(); std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
    EXPECT_FALSE(p.ended());
    EXPECT_FALSE(p.paused());
}

TEST_F(NxMediaPlayer, GarbageIsAnError) {
    auto junk = std::make_shared<std::vector<uint8_t>>(1000, uint8_t(7));
    MediaPlayer p;
    std::vector<MediaPlayer::Event> ev;
    p.load(junk, "audio/wav");
    ASSERT_TRUE(pumpUntil(p, [&] { return p.state() == MediaPlayer::State::Error; }, 2, &ev));
    EXPECT_TRUE(has(ev, MediaPlayer::Event::Error));
    EXPECT_FALSE(p.error().empty());
}

TEST_F(NxMediaPlayer, ReloadWhilePlayingIsSafe) {
    std::vector<int16_t> s(80000, 0);
    MediaPlayer p;
    for (int i = 0; i < 5; ++i) {
        p.load(makeWav(8000, 1, s));
        p.play();
        p.update();
    }
    ASSERT_TRUE(pumpUntil(p, [&] { return p.state() == MediaPlayer::State::Ready; }, 2));
    p.reset();
    EXPECT_EQ(p.state(), MediaPlayer::State::Empty);
}

TEST_F(NxMediaPlayer, VideoFramesFollowTheClock) {
    if (!avcodecAvailable()) GTEST_SKIP() << "libavcodec not installed";
    MediaPlayer p;
    p.load(readFixture("video_h264.mp4"), "video/mp4");
    ASSERT_TRUE(pumpUntil(p, [&] { return p.state() == MediaPlayer::State::Ready; }, 2));
    auto info = p.info();
    EXPECT_TRUE(info.hasVideo);
    EXPECT_TRUE(info.hasAudio);
    EXPECT_EQ(info.videoDecoder, "libavcodec");
    // the first frame shows while paused
    ASSERT_TRUE(pumpUntil(p, [&] { return p.currentVideoFrame() != nullptr; }, 2));
    expectColor(*p.currentVideoFrame(), 255, 0, 0);
    // seek into the blue half
    p.seek(0.8);
    ASSERT_TRUE(pumpUntil(p, [&] {
        auto* f = p.currentVideoFrame();
        return !p.seeking() && f && f->pts >= 0.7;
    }, 2));
    expectColor(*p.currentVideoFrame(), 0, 0, 255);
    p.play();
    ASSERT_TRUE(pumpUntil(p, [&] { return p.ended(); }, 3));
    EXPECT_GE(p.stats().videoFramesShown, 2u);
}

// ------------------------------------------------------------- NXAudio live streams

#include <nxaudio/nxaudio.h>

TEST(NxAudioStream, QueuePlayFlushEnd) {
#ifdef _WIN32
    _putenv_s("NXAUDIO_BACKEND", "null");
#else
    setenv("NXAUDIO_BACKEND", "null", 1);
#endif   // paced like a real device, no sound
    ASSERT_EQ(nxaudio_init(), NXAUDIO_SUCCESS);
    nxaudio_context_t ctx = nxaudio_context_create();
    ASSERT_NE(ctx, NXAUDIO_INVALID_HANDLE);
    EXPECT_STREQ(nxaudio_context_backend(ctx), "null");
    EXPECT_EQ(nxaudio_stream_create(ctx, 48000, 2, NXAUDIO_FORMAT_S16), NXAUDIO_INVALID_HANDLE);
    nxaudio_stream_t s = nxaudio_stream_create(ctx, 24000, 2, NXAUDIO_FORMAT_F32);
    ASSERT_NE(s, NXAUDIO_INVALID_HANDLE);

    size_t space = nxaudio_stream_space(s);
    EXPECT_EQ(space, 12000u);   // half a second
    std::vector<float> pcm(2400 * 2, 0.25f);   // 0.1 s
    EXPECT_EQ(nxaudio_stream_write(s, pcm.data(), 2400), NXAUDIO_SUCCESS);
    EXPECT_EQ(nxaudio_stream_queued(s), 2400u);
    std::vector<float> big(20000 * 2);
    EXPECT_EQ(nxaudio_stream_write(s, big.data(), 20000), NXAUDIO_ERROR_BUSY);   // all or nothing

    // paused: nothing is consumed
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(nxaudio_stream_queued(s), 2400u);
    EXPECT_DOUBLE_EQ(nxaudio_stream_position(s), 0.0);

    nxaudio_stream_play(s);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    EXPECT_LT(nxaudio_stream_queued(s), 2400u);

    // flush drops the queue and restarts the position
    nxaudio_stream_flush(s, 0);
    EXPECT_EQ(nxaudio_stream_queued(s), 0u);
    EXPECT_FALSE(nxaudio_stream_finished(s));

    // underrun: keeps playing silence, then finishes once ended and drained
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    EXPECT_GT(nxaudio_stream_underruns(s), 0u);
    EXPECT_FALSE(nxaudio_stream_finished(s));
    EXPECT_EQ(nxaudio_stream_write(s, pcm.data(), 2400), NXAUDIO_SUCCESS);
    nxaudio_stream_end(s);
    for (int i = 0; i < 100 && !nxaudio_stream_finished(s); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_TRUE(nxaudio_stream_finished(s));
    EXPECT_NEAR(nxaudio_stream_position(s), 0.1, 0.03);

    nxaudio_stream_destroy(s);
    EXPECT_EQ(nxaudio_stream_queued(s), 0u);   // stale handle is harmless
    nxaudio_context_destroy(ctx);
}

// ------------------------------------------------------------- the HTML media element state machine

#include "nxmedia/media_element.h"

class NxMediaElement : public ::testing::Test {
protected:
    static void SetUpTestSuite() { MediaPlayer::setAudioOutputEnabled(false); }
    static void TearDownTestSuite() { MediaPlayer::setAudioOutputEnabled(true); }

    std::map<std::string, Bytes> files;
    std::vector<std::string> fetched;
    MediaFetcher fetcher() {
        return [this](const std::string& url, std::function<void(FetchResult)> done) {
            fetched.push_back(url);
            FetchResult r;
            auto it = files.find(url);
            if (it == files.end()) { r.status = 404; }
            else { r.ok = true; r.status = 200; r.data = it->second; r.url = url; }
            std::thread([done, r] { done(r); }).detach();   // like the network: another thread
        };
    }
    // Tick until `want` was dispatched (or timeout); returns all events.
    std::vector<std::string> tickUntil(MediaElement& e, const std::string& want, double seconds = 3) {
        std::vector<std::string> all;
        auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (std::chrono::steady_clock::now() < end) {
            auto ev = e.tick();
            all.insert(all.end(), ev.begin(), ev.end());
            if (std::find(ev.begin(), ev.end(), want) != ev.end()) return all;
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
        ADD_FAILURE() << "no '" << want << "' event";
        return all;
    }
    static std::string join(const std::vector<std::string>& v) {
        std::string s;
        for (auto& x : v) s += (s.empty() ? "" : " ") + x;
        return s;
    }
    static int indexOf(const std::vector<std::string>& v, const std::string& x) {
        auto it = std::find(v.begin(), v.end(), x);
        return it == v.end() ? -1 : int(it - v.begin());
    }
};

TEST_F(NxMediaElement, LoadEventsInSpecOrder) {
    files["a.wav"] = makeWav(8000, 1, std::vector<int16_t>(4000, 0));
    MediaElement e(false, fetcher());
    EXPECT_EQ(e.networkState(), MediaElement::NETWORK_EMPTY);
    EXPECT_TRUE(std::isnan(e.duration()));
    e.setSources({{"a.wav", ""}}, true);
    EXPECT_EQ(e.networkState(), MediaElement::NETWORK_LOADING);
    auto ev = tickUntil(e, "canplaythrough");
    EXPECT_EQ(join(ev), "loadstart durationchange loadedmetadata loadeddata canplay canplaythrough progress suspend");
    EXPECT_EQ(e.readyState(), MediaElement::HAVE_ENOUGH_DATA);
    EXPECT_EQ(e.networkState(), MediaElement::NETWORK_IDLE);
    EXPECT_NEAR(e.duration(), 0.5, 1e-9);
    EXPECT_NEAR(e.bufferedEnd(), 0.5, 1e-9);
    EXPECT_EQ(e.currentSrc(), "a.wav");
    EXPECT_TRUE(e.paused());
}

TEST_F(NxMediaElement, PlayBeforeReadyWaitsThenPlaysToTheEnd) {
    files["a.wav"] = makeWav(8000, 1, std::vector<int16_t>(2400, 0));   // 0.3 s
    MediaElement e(false, fetcher());
    e.setSources({{"a.wav", ""}}, true);
    EXPECT_EQ(e.play(), "");
    EXPECT_FALSE(e.paused());
    auto ev = tickUntil(e, "ended");
    // play and waiting right away, playing once ready, timeupdates, then the end
    EXPECT_EQ(ev[1], "play");
    EXPECT_EQ(ev[2], "waiting");
    int playing = indexOf(ev, "playing"), canplay = indexOf(ev, "canplay");
    EXPECT_GT(playing, canplay);
    EXPECT_GT(std::count(ev.begin(), ev.end(), "timeupdate"), 1);
    int ended = indexOf(ev, "ended");
    EXPECT_EQ(ev[size_t(ended - 1)], "pause");
    EXPECT_EQ(ev[size_t(ended - 2)], "timeupdate");
    EXPECT_TRUE(e.paused());
    EXPECT_TRUE(e.ended());
    EXPECT_NEAR(e.currentTime(), 0.3, 1e-6);
    auto played = e.played();
    ASSERT_EQ(played.size(), 1u);
    EXPECT_NEAR(played[0].second, 0.3, 0.02);
}

TEST_F(NxMediaElement, AutoplayAndPause) {
    files["a.wav"] = makeWav(8000, 1, std::vector<int16_t>(16000, 0));
    MediaElement e(false, fetcher());
    e.setAutoplay(true);
    e.setSources({{"a.wav", ""}}, true);
    auto ev = tickUntil(e, "playing");
    EXPECT_GT(indexOf(ev, "play"), indexOf(ev, "canplaythrough"));
    EXPECT_FALSE(e.paused());
    e.pause();
    auto after = e.tick();
    EXPECT_EQ(join(after), "timeupdate pause");
    EXPECT_TRUE(e.paused());
    EXPECT_TRUE(e.tick().empty());   // no timeupdates while paused
}

TEST_F(NxMediaElement, SeekingAndSeeked) {
    files["a.wav"] = makeWav(8000, 1, std::vector<int16_t>(16000, 0));
    MediaElement e(false, fetcher());
    e.setCurrentTime(0.5);   // before metadata: becomes the start position
    e.setSources({{"a.wav", ""}}, true);
    auto ev = tickUntil(e, "seeked");
    EXPECT_GT(indexOf(ev, "seeking"), indexOf(ev, "loadedmetadata"));
    EXPECT_NEAR(e.currentTime(), 0.5, 1e-6);
    e.setCurrentTime(1.25);
    EXPECT_TRUE(e.seeking());
    ev = tickUntil(e, "seeked");
    EXPECT_EQ(join(ev), "seeking timeupdate seeked");
    EXPECT_FALSE(e.seeking());
    EXPECT_NEAR(e.currentTime(), 1.25, 1e-6);
}

TEST_F(NxMediaElement, VolumeMutedRateEvents) {
    MediaElement e(false, fetcher());
    e.setDefaultMuted(true);
    EXPECT_TRUE(e.muted());
    e.setVolume(0.5);
    e.setVolume(0.5);   // unchanged: no event
    e.setMuted(false);
    e.setPlaybackRate(1.5);
    EXPECT_EQ(join(e.tick()), "volumechange volumechange ratechange");
    EXPECT_DOUBLE_EQ(e.volume(), 0.5);
    EXPECT_DOUBLE_EQ(e.playbackRate(), 1.5);
}

TEST_F(NxMediaElement, MissingFileIsSrcNotSupported) {
    MediaElement e(false, fetcher());
    e.setSources({{"missing.mp3", ""}}, true);
    auto ev = tickUntil(e, "error");
    EXPECT_EQ(join(ev), "loadstart error");
    EXPECT_EQ(e.errorCode(), MediaElement::MEDIA_ERR_SRC_NOT_SUPPORTED);
    EXPECT_EQ(e.networkState(), MediaElement::NETWORK_NO_SOURCE);
    EXPECT_NE(e.errorMessage().find("404"), std::string::npos);
    EXPECT_EQ(e.play(), "NotSupportedError");
}

TEST_F(NxMediaElement, UndecodableFileIsAnError) {
    files["junk.wav"] = std::make_shared<std::vector<uint8_t>>(500, uint8_t(1));
    MediaElement e(false, fetcher());
    e.setSources({{"junk.wav", ""}}, true);
    tickUntil(e, "error");
    EXPECT_EQ(e.errorCode(), MediaElement::MEDIA_ERR_SRC_NOT_SUPPORTED);
}

TEST_F(NxMediaElement, SourceChildrenSkipUnsupportedTypesAndFailures) {
    files["b.wav"] = makeWav(8000, 1, std::vector<int16_t>(800, 0));
    MediaElement e(false, fetcher());
    e.setSources({{"a.xyz", "video/x-nope"}, {"gone.wav", "audio/wav"}, {"b.wav", "audio/wav"}}, false);
    tickUntil(e, "loadedmetadata");
    EXPECT_EQ(fetched, (std::vector<std::string>{"gone.wav", "b.wav"}));
    EXPECT_EQ(e.currentSrc(), "b.wav");
}

TEST_F(NxMediaElement, ChangingSrcReloads) {
    files["a.wav"] = makeWav(8000, 1, std::vector<int16_t>(800, 0));
    files["b.wav"] = makeWav(8000, 1, std::vector<int16_t>(1600, 0));
    MediaElement e(false, fetcher());
    e.setSources({{"a.wav", ""}}, true);
    tickUntil(e, "canplaythrough");
    e.setSources({{"a.wav", ""}}, true);   // same: nothing happens
    EXPECT_TRUE(e.tick().empty());
    e.setSources({{"b.wav", ""}}, true);
    auto ev = tickUntil(e, "loadedmetadata");
    EXPECT_EQ(ev[0], "abort");
    EXPECT_EQ(ev[1], "emptied");
    EXPECT_EQ(ev[2], "loadstart");
    EXPECT_NEAR(e.duration(), 0.2, 1e-9);
}

TEST_F(NxMediaElement, PreloadNoneWaitsForPlay) {
    files["a.wav"] = makeWav(8000, 1, std::vector<int16_t>(800, 0));
    MediaElement e(false, fetcher());
    e.setPreloadNone(true);
    e.setSources({{"a.wav", ""}}, true);
    EXPECT_EQ(join(e.tick()), "loadstart suspend");
    EXPECT_TRUE(fetched.empty());
    e.play();
    tickUntil(e, "playing");
    EXPECT_EQ(fetched.size(), 1u);
}

TEST_F(NxMediaElement, RemovedFromDocumentPauses) {
    files["a.wav"] = makeWav(8000, 1, std::vector<int16_t>(16000, 0));
    MediaElement e(false, fetcher());
    e.setSources({{"a.wav", ""}}, true);
    e.play();
    tickUntil(e, "playing");
    e.setInDocument(false);
    EXPECT_TRUE(e.paused());
    EXPECT_EQ(join(e.tick()), "timeupdate pause");
}

// Without FFmpeg (NXMEDIA_NO_AVCODEC=1 or not installed): the formats it
// would decode say '' to canPlayType and fail with a clear reason.
TEST(NxMediaWithoutFfmpeg, ClearReasons) {
    if (avcodecAvailable()) GTEST_SKIP() << "run with NXMEDIA_NO_AVCODEC=1 to test the no-FFmpeg path";
    EXPECT_EQ(canPlayType("video/mp4; codecs=\"avc1.42E01E\""), "");
    EXPECT_EQ(canPlayType("video/webm; codecs=vp9"), "");
    EXPECT_EQ(canPlayType("audio/flac"), "probably");   // ours
    MediaPlayer::setAudioOutputEnabled(false);
    MediaPlayer p;
    p.load(readFixture("video_h264.mp4"), "video/mp4");
    for (int i = 0; i < 200 && p.state() != MediaPlayer::State::Error; ++i) {
        p.update();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_EQ(p.state(), MediaPlayer::State::Error);
    EXPECT_TRUE(p.info().needsFfmpeg);
    EXPECT_NE(p.error().find("needs FFmpeg"), std::string::npos) << p.error();
    MediaPlayer::setAudioOutputEnabled(true);
}

// The vendored decoders (minimp3, stb_vorbis) play MP3 and Vorbis with or
// without FFmpeg, from every container they come in.
TEST(NxMediaVendored, Mp3AndVorbisWithoutFfmpeg) {
    for (const char* name : {"sine.mp3", "sine.ogg", "sine_vorbis.webm"}) {
        SCOPED_TRACE(name);
        auto d = createDemuxer(readFixture(name), "", name);
        ASSERT_TRUE(d);
        const TrackInfo& t = d->tracks()[0];
        std::string err;
        auto dec = createAudioDecoder(t, &err);
        ASSERT_TRUE(dec) << err;
        EXPECT_STREQ(dec->implementation(), t.codec == Codec::MP3 ? "minimp3" : "stb_vorbis");
        std::vector<float> out;
        uint32_t rate = 0;
        uint16_t ch = 0;
        Packet p;
        std::vector<AudioFrame> frames;
        while (d->readPacket(p)) {
            frames.clear();
            ASSERT_TRUE(dec->decode(p, frames)) << dec->error();
            for (auto& f : frames) { rate = f.sampleRate; ch = f.channels; out.insert(out.end(), f.samples.begin(), f.samples.end()); }
        }
        ASSERT_GT(ch, 0);
        EXPECT_EQ(rate, 8000u);
        EXPECT_GT(out.size(), size_t(rate / 2) * ch);
        EXPECT_NEAR(estimateFrequency(out, ch, 0, rate, rate / 10), 440, 12);
        EXPECT_GT(rms(out), 0.05);
        // after a seek the decoder picks up again
        d->seek(0.5);
        dec->flush();
        frames.clear();
        size_t got = 0;
        for (int i = 0; i < 12 && d->readPacket(p); ++i) { frames.clear(); dec->decode(p, frames); for (auto& f : frames) got += f.frames(); }
        EXPECT_GT(got, 0u);
    }
    EXPECT_EQ(canPlayType("audio/mpeg"), "probably");
    EXPECT_EQ(canPlayType("audio/ogg; codecs=vorbis"), "probably");
}

// ------------------------------------------------------------------ streams

// Appends in pieces of `step` bytes, as a page that streams does
static StreamSource::Append appendIn(StreamSource& s, int id, const Bytes& b, size_t step) {
    for (size_t at = 0; at < b->size(); at += step) {
        auto r = s.append(id, b->data() + at, std::min(step, b->size() - at));
        if (r != StreamSource::Append::Ok) return r;
    }
    return StreamSource::Append::Ok;
}

static std::vector<Packet> readAll(Demuxer& d) {
    std::vector<Packet> out;
    Packet p;
    while (d.readPacket(p)) out.push_back(p);
    return out;
}

TEST(NxMediaStream, FragmentedMp4InSmallPieces) {
    auto file = readFixture("video_frag.mp4");
    ASSERT_TRUE(file);
    auto whole = createMp4Demuxer(file);
    ASSERT_TRUE(whole->open());
    auto expected = readAll(*whole);

    auto s = std::make_shared<StreamSource>();
    s->open();
    int id = s->addBuffer(false);
    EXPECT_FALSE(s->ready());
    ASSERT_EQ(appendIn(*s, id, file, 977), StreamSource::Append::Ok);
    ASSERT_TRUE(s->ready());
    auto ranges = s->buffered(id);
    ASSERT_EQ(ranges.size(), 1u);
    EXPECT_NEAR(ranges[0].second - ranges[0].first, whole->duration(), 0.1);

    auto d = s->demuxer();
    ASSERT_TRUE(d->open());
    auto got = readAll(*d);
    EXPECT_TRUE(d->waiting());   // more may come
    ASSERT_EQ(got.size(), expected.size());
    for (size_t i = 0; i < got.size(); ++i) {
        EXPECT_NEAR(got[i].pts, expected[i].pts, 1e-6);
        EXPECT_EQ(got[i].data, expected[i].data);
    }
    s->end();
    Packet p;
    EXPECT_FALSE(d->readPacket(p));
    EXPECT_FALSE(d->waiting());
    EXPECT_EQ(s->takeEvents(), (std::vector<std::string>{"sourceopen", "sourceended"}));
}

TEST(NxMediaStream, WebmSeekRemoveAndAppendAgain) {
    auto file = readFixture("sine_vorbis.webm");
    ASSERT_TRUE(file);
    auto s = std::make_shared<StreamSource>();
    s->open();
    int id = s->addBuffer(true);
    ASSERT_EQ(appendIn(*s, id, file, 500), StreamSource::Append::Ok);
    auto all = s->buffered(id);
    ASSERT_EQ(all.size(), 1u);
    const double end = all[0].second;
    ASSERT_GT(end, 0.9);

    s->remove(id, 0.3, 0.6);
    auto split = s->buffered(id);
    ASSERT_EQ(split.size(), 2u);
    EXPECT_NEAR(split[0].second, 0.3, 0.05);
    EXPECT_NEAR(split[1].first, 0.6, 0.05);

    auto d = s->demuxer();
    ASSERT_TRUE(d->open());
    Packet p;
    d->seek(0.45);
    EXPECT_FALSE(d->readPacket(p));
    EXPECT_TRUE(d->waiting());
    // The same data again fills the hole, and doubles nothing
    ASSERT_EQ(appendIn(*s, id, file, 4096), StreamSource::Append::Ok);
    EXPECT_EQ(s->buffered(id).size(), 1u);
    ASSERT_TRUE(d->readPacket(p));
    EXPECT_NEAR(p.pts, 0.45, 0.08);
    d->seek(0);
    EXPECT_EQ(readAll(*d).size(), readAll(*[&] { auto w = createMatroskaDemuxer(file); w->open(); return w; }()).size());
}

TEST(NxMediaStream, OffsetWindowAndSequenceMode) {
    auto file = readFixture("sine_vorbis.webm");
    auto s = std::make_shared<StreamSource>();
    s->open();
    int id = s->addBuffer(true);
    StreamSource::Settings settings;
    settings.timestampOffset = 10;
    settings.windowEnd = 10.5;
    s->setSettings(id, settings);
    ASSERT_EQ(appendIn(*s, id, file, 1 << 20), StreamSource::Append::Ok);
    auto r = s->buffered(id);
    ASSERT_EQ(r.size(), 1u);
    EXPECT_NEAR(r[0].first, 10, 0.05);
    EXPECT_NEAR(r[0].second, 10.5, 0.05);

    int next = s->addBuffer(true);
    settings = {};
    settings.sequence = true;
    s->setSettings(next, settings);
    ASSERT_EQ(appendIn(*s, next, file, 1 << 20), StreamSource::Append::Ok);
    const double once = s->buffered(next).back().second;
    s->resetParser(next);
    ASSERT_EQ(appendIn(*s, next, file, 1 << 20), StreamSource::Append::Ok);
    EXPECT_NEAR(s->buffered(next).back().second, 2 * once, 0.1);
}

TEST(NxMediaStream, BadDataAndTypes) {
    auto s = std::make_shared<StreamSource>();
    s->open();
    std::vector<uint8_t> junk(4000);
    for (size_t i = 0; i < junk.size(); ++i) junk[i] = uint8_t(i * 7 + 3);
    EXPECT_EQ(s->append(s->addBuffer(false), junk.data(), junk.size()), StreamSource::Append::BadData);
    std::fill(junk.begin(), junk.end(), 0);
    EXPECT_EQ(s->append(s->addBuffer(true), junk.data(), junk.size()), StreamSource::Append::BadData);
    EXPECT_TRUE(streamTypeSupported("audio/webm; codecs=\"vorbis\""));
    EXPECT_FALSE(streamTypeSupported("audio/webm; codecs=\"vorbis\"; channels=99"));
    EXPECT_FALSE(streamTypeSupported("video/webm; codecs=\"vp9\"; eotf=catavision"));
    EXPECT_FALSE(streamTypeSupported("audio/wav"));
}

// Every appended prefix of a damaged file: no crash, no read past the end
TEST(NxMediaStream, TruncatedAndCorruptedFiles) {
    for (const char* name : {"video_frag.mp4", "sine_vorbis.webm", "video_vp9.webm"}) {
        auto file = readFixture(name);
        ASSERT_TRUE(file);
        const bool webm = std::string(name).find("webm") != std::string::npos;
        for (int seed = 0; seed < 40; ++seed) {
            std::vector<uint8_t> bytes = *file;
            for (size_t i = size_t(seed) * 13 + 5; i < bytes.size(); i += 211 + size_t(seed) * 17) bytes[i] ^= uint8_t(seed * 31 + 1);
            auto s = std::make_shared<StreamSource>();
            s->open();
            int id = s->addBuffer(webm);
            appendIn(*s, id, std::make_shared<std::vector<uint8_t>>(bytes), 3001);
            auto d = s->demuxer();
            if (d->open()) readAll(*d);
        }
    }
}
