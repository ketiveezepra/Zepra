// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Uncompressed PCM (WAV, AIFF, Matroska A_PCM) to float.

#include "nxmedia/decoder.h"
#include "../demux/byte_reader.h"

namespace nxmedia {
namespace {

class PcmDecoder : public AudioDecoder {
public:
    const char* implementation() const override { return "nxmedia"; }

    bool open(const TrackInfo& t) override {
        track_ = t;
        switch (t.codec) {
        case Codec::PCM_U8: bytes_ = 1; break;
        case Codec::PCM_S16LE: case Codec::PCM_S16BE: bytes_ = 2; break;
        case Codec::PCM_S24LE: case Codec::PCM_S24BE: bytes_ = 3; break;
        case Codec::PCM_S32LE: case Codec::PCM_S32BE: case Codec::PCM_F32LE: bytes_ = 4; break;
        default: error_ = "not PCM"; return false;
        }
        if (!t.channels || !t.sampleRate) { error_ = "bad PCM format"; return false; }
        signed8_ = t.codecString == "aiff-s8";
        floatBE_ = t.codecString == "aiff-f32be";
        return true;
    }

    bool decode(const Packet& p, std::vector<AudioFrame>& out) override {
        size_t count = p.data.size() / bytes_;
        count -= count % track_.channels;
        if (!count) return true;
        AudioFrame f;
        f.pts = p.pts;
        f.sampleRate = track_.sampleRate;
        f.channels = track_.channels;
        f.samples.resize(count);
        const uint8_t* s = p.data.data();
        for (size_t i = 0; i < count; ++i, s += bytes_) {
            float v;
            switch (track_.codec) {
            case Codec::PCM_U8: v = signed8_ ? int8_t(s[0]) / 128.0f : (int(s[0]) - 128) / 128.0f; break;
            case Codec::PCM_S16LE: v = int16_t(rd16le(s)) / 32768.0f; break;
            case Codec::PCM_S16BE: v = int16_t(rd16be(s)) / 32768.0f; break;
            case Codec::PCM_S24LE: v = (int32_t(uint32_t(s[0] | (s[1] << 8) | (s[2] << 16)) << 8) >> 8) / 8388608.0f; break;
            case Codec::PCM_S24BE: v = (int32_t(rd24be(s) << 8) >> 8) / 8388608.0f; break;
            case Codec::PCM_S32LE: v = float(int32_t(rd32le(s)) / 2147483648.0); break;
            case Codec::PCM_S32BE: v = float(int32_t(rd32be(s)) / 2147483648.0); break;
            case Codec::PCM_F32LE: {
                uint32_t b = floatBE_ ? rd32be(s) : rd32le(s);
                memcpy(&v, &b, 4);
                break;
            }
            default: v = 0;
            }
            f.samples[i] = v;
        }
        out.push_back(std::move(f));
        return true;
    }

    void flush() override {}

private:
    TrackInfo track_;
    size_t bytes_ = 2;
    bool signed8_ = false, floatBE_ = false;
};

} // namespace

std::unique_ptr<AudioDecoder> createPcmDecoder() { return std::make_unique<PcmDecoder>(); }

} // namespace nxmedia
