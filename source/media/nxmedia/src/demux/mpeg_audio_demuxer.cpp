// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Elementary MPEG audio streams: MP3 (MPEG-1/2/2.5 Layer I-III, ID3v2 tags,
// Xing/Info/VBRI headers) and ADTS AAC. Both index every frame on open so
// seeking is exact and duration is right for VBR files.

#include "nxmedia/demuxer.h"
#include "byte_reader.h"

#include <algorithm>

namespace nxmedia {
namespace {

struct FrameRef {
    size_t offset;
    uint32_t size;
    uint64_t sampleIndex;   // first sample of this frame
};

size_t skipId3v2(const uint8_t* d, size_t n) {
    size_t off = 0;
    while (off + 10 <= n && !memcmp(d + off, "ID3", 3)) {
        size_t sz = (size_t(d[off + 6] & 0x7F) << 21) | (size_t(d[off + 7] & 0x7F) << 14) |
                    (size_t(d[off + 8] & 0x7F) << 7) | size_t(d[off + 9] & 0x7F);
        off += 10 + sz + ((d[off + 5] & 0x10) ? 10 : 0);
    }
    return std::min(off, n);
}

// ---------------------------------------------------------------- MP3

struct MpegHeader {
    int version;        // 1, 2, or 25 (2.5)
    int layer;          // 1..3
    uint32_t bitrate;   // bits/s
    uint32_t sampleRate;
    int channels;
    uint32_t frameBytes;
    uint32_t samples;   // per frame
};

bool parseMpegHeader(const uint8_t* p, MpegHeader& h) {
    if (p[0] != 0xFF || (p[1] & 0xE0) != 0xE0) return false;
    int ver = (p[1] >> 3) & 3;          // 0=2.5, 1=reserved, 2=2, 3=1
    int lay = (p[1] >> 1) & 3;          // 1=III, 2=II, 3=I
    int bri = (p[2] >> 4) & 15;
    int sri = (p[2] >> 2) & 3;
    int pad = (p[2] >> 1) & 1;
    if (ver == 1 || lay == 0 || bri == 0 || bri == 15 || sri == 3) return false;
    static const uint16_t br[2][3][15] = {
        {{0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448},
         {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384},
         {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320}},
        {{0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256},
         {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160},
         {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160}}};
    static const uint32_t sr[3] = {44100, 48000, 32000};
    h.version = ver == 3 ? 1 : ver == 2 ? 2 : 25;
    h.layer = 4 - lay;
    bool lsf = h.version != 1;
    h.bitrate = br[lsf ? 1 : 0][h.layer - 1][bri] * 1000u;
    h.sampleRate = sr[sri] >> (h.version == 1 ? 0 : h.version == 2 ? 1 : 2);
    h.channels = ((p[3] >> 6) & 3) == 3 ? 1 : 2;
    if (h.layer == 1) {
        h.samples = 384;
        h.frameBytes = (12 * h.bitrate / h.sampleRate + pad) * 4;
    } else {
        h.samples = (h.layer == 3 && lsf) ? 576 : 1152;
        h.frameBytes = h.samples / 8 * h.bitrate / h.sampleRate + pad;
    }
    return h.frameBytes >= 4;
}

class Mp3Demuxer : public Demuxer {
public:
    explicit Mp3Demuxer(Bytes d) : bytes_(std::move(d)) {}
    Container container() const override { return Container::MP3; }

    bool open() override {
        const uint8_t* d = bytes_->data();
        size_t n = bytes_->size();
        size_t p = skipId3v2(d, n);
        // drop a trailing ID3v1 tag
        size_t end = n;
        if (end >= 128 && !memcmp(d + end - 128, "TAG", 3)) end -= 128;

        MpegHeader first{};
        uint64_t samples = 0;
        bool haveFirst = false;
        while (p + 4 <= end) {
            MpegHeader h;
            if (!parseMpegHeader(d + p, h)) { ++p; continue; }
            if (p + h.frameBytes > end) {
                if (haveFirst) break;   // truncated last frame
                ++p;
                continue;
            }
            // A lone sync can be junk: require the next frame to line up too
            // before trusting the first one.
            if (!haveFirst) {
                size_t nx = p + h.frameBytes;
                MpegHeader h2;
                if (nx + 4 <= end && !(parseMpegHeader(d + nx, h2) && h2.sampleRate == h.sampleRate)) { ++p; continue; }
                first = h;
                haveFirst = true;
                // Xing/Info/VBRI frame: carries the encoder delay, not audio
                if (isInfoFrame(d + p, h)) { readLameGapless(d + p, h); p += h.frameBytes; continue; }
            } else if (h.sampleRate != first.sampleRate || h.layer != first.layer) {
                ++p;
                continue;
            }
            frames_.push_back({p, h.frameBytes, samples});
            samples += h.samples;
            p += h.frameBytes;
        }
        if (frames_.empty()) { error_ = "no MPEG audio frames"; return false; }
        TrackInfo t;
        t.type = TrackType::Audio;
        t.codec = Codec::MP3;
        t.codecString = first.layer == 3 ? "mp3" : first.layer == 2 ? "mp2" : "mp1";
        t.sampleRate = first.sampleRate;
        t.channels = uint16_t(first.channels);
        // gapless: the encoder's delay and padding aren't part of the audio
        uint64_t trim = uint64_t(encDelay_) + encPadding_;
        t.duration = double(samples > trim ? samples - trim : samples) / first.sampleRate;
        if (encDelay_ || encPadding_) t.codecDelay = encDelay_ + 529;   // + the decoder's own delay
        tracks_.push_back(t);
        return true;
    }

    bool readPacket(Packet& out) override {
        if (next_ >= frames_.size()) return false;
        const auto& f = frames_[next_++];
        double rate = tracks_[0].sampleRate;
        out.track = 0;
        out.pts = out.dts = double(f.sampleIndex) / rate;
        uint64_t nextIdx = next_ < frames_.size() ? frames_[next_].sampleIndex : f.sampleIndex + 1152;
        out.duration = double(nextIdx - f.sampleIndex) / rate;
        out.keyframe = true;
        out.data.assign(bytes_->data() + f.offset, bytes_->data() + f.offset + f.size);
        return true;
    }

    bool seek(double seconds) override {
        uint64_t target = uint64_t(std::max(0.0, seconds) * tracks_[0].sampleRate);
        auto it = std::upper_bound(frames_.begin(), frames_.end(), target,
                                   [](uint64_t v, const FrameRef& f) { return v < f.sampleIndex; });
        size_t idx = it == frames_.begin() ? 0 : size_t(it - frames_.begin()) - 1;
        // Layer III frames borrow bits from earlier frames (bit reservoir):
        // start a little early so the decoder has them.
        next_ = idx >= 2 ? idx - 2 : 0;
        return true;
    }

private:
    static bool isInfoFrame(const uint8_t* f, const MpegHeader& h) {
        if (h.layer != 3) return false;
        size_t side = h.version == 1 ? (h.channels == 1 ? 17 : 32) : (h.channels == 1 ? 9 : 17);
        const uint8_t* x = f + 4 + side;
        if (4 + side + 4 <= h.frameBytes && (!memcmp(x, "Xing", 4) || !memcmp(x, "Info", 4))) return true;
        return 36 + 4 <= h.frameBytes && !memcmp(f + 36, "VBRI", 4);
    }

    // LAME tag after the Xing header: 12-bit encoder delay and padding.
    void readLameGapless(const uint8_t* f, const MpegHeader& h) {
        size_t side = h.version == 1 ? (h.channels == 1 ? 17 : 32) : (h.channels == 1 ? 9 : 17);
        size_t x = 4 + side;
        if (x + 8 > h.frameBytes || (memcmp(f + x, "Xing", 4) && memcmp(f + x, "Info", 4))) return;
        uint32_t flags = rd32be(f + x + 4);
        size_t p = x + 8;
        if (flags & 1) p += 4;     // frames
        if (flags & 2) p += 4;     // bytes
        if (flags & 4) p += 100;   // TOC
        if (flags & 8) p += 4;     // quality
        if (p + 24 > h.frameBytes) return;
        if (memcmp(f + p, "LAME", 4) && memcmp(f + p, "Lavc", 4) && memcmp(f + p, "Lavf", 4)) return;
        const uint8_t* g = f + p + 21;
        encDelay_ = (uint32_t(g[0]) << 4) | (g[1] >> 4);
        encPadding_ = (uint32_t(g[1] & 15) << 8) | g[2];
    }

    Bytes bytes_;
    std::vector<FrameRef> frames_;
    size_t next_ = 0;
    uint32_t encDelay_ = 0, encPadding_ = 0;
};

// ---------------------------------------------------------------- ADTS

class AdtsDemuxer : public Demuxer {
public:
    explicit AdtsDemuxer(Bytes d) : bytes_(std::move(d)) {}
    Container container() const override { return Container::ADTS; }

    bool open() override {
        const uint8_t* d = bytes_->data();
        size_t n = bytes_->size();
        size_t p = skipId3v2(d, n);
        static const uint32_t rates[13] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                           22050, 16000, 12000, 11025, 8000, 7350};
        int profile = -1, rateIdx = 0, chanCfg = 0;
        uint64_t samples = 0;
        while (p + 7 <= n) {
            if (d[p] != 0xFF || (d[p + 1] & 0xF6) != 0xF0) { ++p; continue; }
            bool noCrc = d[p + 1] & 1;
            int prof = d[p + 2] >> 6;
            int ri = (d[p + 2] >> 2) & 15;
            int cc = ((d[p + 2] & 1) << 2) | (d[p + 3] >> 6);
            uint32_t len = ((d[p + 3] & 3u) << 11) | (uint32_t(d[p + 4]) << 3) | (d[p + 5] >> 5);
            int rawBlocks = (d[p + 6] & 3) + 1;
            size_t hdr = noCrc ? 7 : 9;
            if (ri > 12 || len < hdr || p + len > n) { ++p; continue; }
            if (profile < 0) { profile = prof; rateIdx = ri; chanCfg = cc; }
            frames_.push_back({p + hdr, uint32_t(len - hdr), samples});
            samples += 1024u * rawBlocks;
            p += len;
        }
        if (frames_.empty()) { error_ = "no ADTS frames"; return false; }
        TrackInfo t;
        t.type = TrackType::Audio;
        t.codec = Codec::AAC;
        t.codecString = "mp4a.40." + std::to_string(profile + 1);
        t.sampleRate = rates[rateIdx];
        t.channels = uint16_t(chanCfg == 7 ? 8 : chanCfg);
        t.duration = double(samples) / t.sampleRate;
        // AudioSpecificConfig: objectType(5) rateIndex(4) channelConfig(4) 000
        int aot = profile + 1;
        t.extradata = {uint8_t((aot << 3) | (rateIdx >> 1)), uint8_t(((rateIdx & 1) << 7) | (chanCfg << 3))};
        tracks_.push_back(t);
        return true;
    }

    bool readPacket(Packet& out) override {
        if (next_ >= frames_.size()) return false;
        const auto& f = frames_[next_++];
        double rate = tracks_[0].sampleRate;
        out.track = 0;
        out.pts = out.dts = double(f.sampleIndex) / rate;
        out.duration = 1024.0 / rate;
        out.keyframe = true;
        out.data.assign(bytes_->data() + f.offset, bytes_->data() + f.offset + f.size);
        return true;
    }

    bool seek(double seconds) override {
        uint64_t target = uint64_t(std::max(0.0, seconds) * tracks_[0].sampleRate);
        auto it = std::upper_bound(frames_.begin(), frames_.end(), target,
                                   [](uint64_t v, const FrameRef& f) { return v < f.sampleIndex; });
        size_t idx = it == frames_.begin() ? 0 : size_t(it - frames_.begin()) - 1;
        next_ = idx >= 1 ? idx - 1 : 0;   // one frame of pre-roll for the MDCT overlap
        return true;
    }

private:
    Bytes bytes_;
    std::vector<FrameRef> frames_;
    size_t next_ = 0;
};

} // namespace

std::unique_ptr<Demuxer> createMp3Demuxer(Bytes data) { return std::make_unique<Mp3Demuxer>(std::move(data)); }
std::unique_ptr<Demuxer> createAdtsDemuxer(Bytes data) { return std::make_unique<AdtsDemuxer>(std::move(data)); }

} // namespace nxmedia
