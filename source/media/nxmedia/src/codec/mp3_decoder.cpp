// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// MP3 (MPEG-1/2/2.5 Layer III, also Layers I/II) through the vendored
// minimp3 (CC0, source/media/thirdparty/README.md). One packet = one frame.

#include "nxmedia/decoder.h"

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_FLOAT_OUTPUT
#include "../../../thirdparty/minimp3/minimp3.h"

namespace nxmedia {
namespace {

class Mp3Decoder : public AudioDecoder {
public:
    const char* implementation() const override { return "minimp3"; }

    bool open(const TrackInfo& t) override {
        track_ = t;
        mp3dec_init(&dec_);
        return true;
    }

    bool decode(const Packet& p, std::vector<AudioFrame>& out) override {
        mp3dec_frame_info_t info{};
        int n = mp3dec_decode_frame(&dec_, p.data.data(), int(p.data.size()), pcm_, &info);
        // n == 0 with bytes consumed: the bit reservoir isn't filled yet
        // (just after a seek) or a damaged frame; skip it, keep going
        if (n <= 0 || info.channels <= 0 || info.hz <= 0) return true;
        AudioFrame f;
        f.pts = p.pts;
        f.sampleRate = uint32_t(info.hz);
        f.channels = uint16_t(info.channels);
        f.samples.assign(pcm_, pcm_ + size_t(n) * info.channels);
        out.push_back(std::move(f));
        return true;
    }

    void flush() override { mp3dec_init(&dec_); }

private:
    TrackInfo track_;
    mp3dec_t dec_{};
    float pcm_[MINIMP3_MAX_SAMPLES_PER_FRAME];
};

} // namespace

std::unique_ptr<AudioDecoder> createMp3Decoder() { return std::make_unique<Mp3Decoder>(); }

} // namespace nxmedia
