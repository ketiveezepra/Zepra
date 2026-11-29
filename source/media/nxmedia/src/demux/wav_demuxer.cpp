// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// WAV (RIFF/WAVE, incl. WAVE_FORMAT_EXTENSIBLE) and AIFF/AIFC. The PCM data is
// handed out in packets of ~4096 frames.

#include "nxmedia/demuxer.h"
#include "byte_reader.h"

#include <algorithm>
#include <cmath>

namespace nxmedia {
namespace {

// 80-bit IEEE extended (AIFF sample rate)
double readExtended(const uint8_t* p) {
    int exp = ((p[0] & 0x7F) << 8) | p[1];
    uint64_t mant = rd64be(p + 2);
    if (exp == 0 && mant == 0) return 0;
    double v = std::ldexp(double(mant), exp - 16383 - 63);
    return (p[0] & 0x80) ? -v : v;
}

class WavDemuxer : public Demuxer {
public:
    explicit WavDemuxer(Bytes d) : bytes_(std::move(d)) {}

    Container container() const override { return aiff_ ? Container::AIFF : Container::WAV; }

    bool open() override {
        const uint8_t* d = bytes_->data();
        size_t n = bytes_->size();
        if (n < 12) { error_ = "file too short"; return false; }
        if (!memcmp(d, "RIFF", 4)) return openWav(d, n);
        if (!memcmp(d, "FORM", 4)) return openAiff(d, n);
        error_ = "not a WAV or AIFF file";
        return false;
    }

    bool readPacket(Packet& out) override {
        if (pos_ >= dataEnd_ || blockAlign_ == 0) return false;
        size_t frames = std::min<size_t>(4096, (dataEnd_ - pos_) / blockAlign_);
        if (frames == 0) return false;
        size_t bytes = frames * blockAlign_;
        const auto& t = tracks_[0];
        out.track = 0;
        out.pts = out.dts = double((pos_ - dataStart_) / blockAlign_) / t.sampleRate;
        out.duration = double(frames) / t.sampleRate;
        out.keyframe = true;
        out.data.assign(bytes_->data() + pos_, bytes_->data() + pos_ + bytes);
        pos_ += bytes;
        return true;
    }

    bool seek(double seconds) override {
        if (blockAlign_ == 0) return false;
        double s = std::max(0.0, seconds);
        uint64_t frame = uint64_t(s * tracks_[0].sampleRate);
        uint64_t total = (dataEnd_ - dataStart_) / blockAlign_;
        pos_ = dataStart_ + size_t(std::min(frame, total)) * blockAlign_;
        return true;
    }

private:
    bool finish(Codec codec, uint32_t rate, uint16_t channels, uint16_t bits) {
        if (rate == 0 || channels == 0 || codec == Codec::Unknown) {
            error_ = "unsupported sample format";
            return false;
        }
        blockAlign_ = size_t(channels) * ((bits + 7) / 8);
        TrackInfo t;
        t.type = TrackType::Audio;
        t.codec = codec;
        t.codecString = aiff_ ? "aiff" : "1";
        t.sampleRate = rate;
        t.channels = channels;
        t.bitsPerSample = bits;
        t.duration = double((dataEnd_ - dataStart_) / blockAlign_) / rate;
        tracks_.push_back(t);
        pos_ = dataStart_;
        return true;
    }

    bool openWav(const uint8_t* d, size_t n) {
        if (memcmp(d + 8, "WAVE", 4)) { error_ = "not a WAVE file"; return false; }
        size_t p = 12;
        uint16_t fmt = 0, channels = 0, bits = 0;
        uint32_t rate = 0;
        bool haveFmt = false, haveData = false;
        while (p + 8 <= n) {
            uint32_t sz = rd32le(d + p + 4);
            const uint8_t* body = d + p + 8;
            size_t avail = n - (p + 8);
            if (!memcmp(d + p, "fmt ", 4) && sz >= 16 && avail >= 16) {
                fmt = rd16le(body);
                channels = rd16le(body + 2);
                rate = rd32le(body + 4);
                bits = rd16le(body + 14);
                if (fmt == 0xFFFE && sz >= 40 && avail >= 40) fmt = rd16le(body + 24);  // SubFormat GUID
                haveFmt = true;
            } else if (!memcmp(d + p, "data", 4)) {
                dataStart_ = p + 8;
                // streamed WAVs leave the size at 0 or 0xFFFFFFFF
                dataEnd_ = (sz == 0 || sz == 0xFFFFFFFF || sz > avail) ? n : dataStart_ + sz;
                haveData = true;
                if (haveFmt) break;
            }
            p += 8 + sz + (sz & 1);
        }
        if (!haveFmt || !haveData) { error_ = "missing fmt or data chunk"; return false; }
        Codec c = Codec::Unknown;
        if (fmt == 1) {
            c = bits == 8 ? Codec::PCM_U8 : bits == 16 ? Codec::PCM_S16LE
              : bits == 24 ? Codec::PCM_S24LE : bits == 32 ? Codec::PCM_S32LE : Codec::Unknown;
        } else if (fmt == 3 && bits == 32) {
            c = Codec::PCM_F32LE;
        }
        return finish(c, rate, channels, bits);
    }

    bool openAiff(const uint8_t* d, size_t n) {
        aiff_ = true;
        bool aifc = !memcmp(d + 8, "AIFC", 4);
        size_t p = 12;
        uint16_t channels = 0, bits = 0;
        uint32_t rate = 0;
        std::string comp = "NONE";
        bool haveComm = false, haveData = false;
        while (p + 8 <= n) {
            uint32_t sz = rd32be(d + p + 4);
            const uint8_t* body = d + p + 8;
            size_t avail = n - (p + 8);
            if (!memcmp(d + p, "COMM", 4) && avail >= 18) {
                channels = rd16be(body);
                bits = rd16be(body + 6);
                rate = uint32_t(readExtended(body + 8) + 0.5);
                if (aifc && avail >= 22) comp.assign(reinterpret_cast<const char*>(body + 18), 4);
                haveComm = true;
            } else if (!memcmp(d + p, "SSND", 4) && avail >= 8) {
                uint32_t offset = rd32be(body);
                dataStart_ = p + 16 + offset;
                dataEnd_ = std::min(n, p + 8 + size_t(sz));
                haveData = dataStart_ <= dataEnd_;
            }
            p += 8 + sz + (sz & 1);
        }
        if (!haveComm || !haveData) { error_ = "missing COMM or SSND chunk"; return false; }
        Codec c = Codec::Unknown;
        if (comp == "NONE" || comp == "twos") {
            c = bits == 16 ? Codec::PCM_S16BE : bits == 24 ? Codec::PCM_S24BE
              : bits == 32 ? Codec::PCM_S32BE : Codec::Unknown;
            if (bits == 8) c = Codec::PCM_U8, signed8_ = true;
        } else if (comp == "sowt" && bits == 16) {
            c = Codec::PCM_S16LE;
        } else if ((comp == "fl32" || comp == "FL32") && bits == 32) {
            c = Codec::PCM_F32LE;   // AIFC float is big-endian; flag it below
            floatBE_ = true;
        }
        if (!finish(c, rate, channels, bits)) return false;
        // Carry the quirks to the decoder through the codec string.
        if (signed8_) tracks_[0].codecString = "aiff-s8";
        if (floatBE_) tracks_[0].codecString = "aiff-f32be";
        return true;
    }

    Bytes bytes_;
    size_t dataStart_ = 0, dataEnd_ = 0, pos_ = 0, blockAlign_ = 0;
    bool aiff_ = false, signed8_ = false, floatBE_ = false;
};

} // namespace

std::unique_ptr<Demuxer> createWavDemuxer(Bytes data) { return std::make_unique<WavDemuxer>(std::move(data)); }

} // namespace nxmedia
