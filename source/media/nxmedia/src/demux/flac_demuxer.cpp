// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Native FLAC files: metadata blocks, then frames found by sync code and a
// valid header CRC-8. Every frame is indexed for exact seeking.

#include "nxmedia/demuxer.h"
#include "byte_reader.h"
#include "../flac_common.h"

#include <algorithm>

namespace nxmedia {
namespace {

class FlacDemuxer : public Demuxer {
public:
    explicit FlacDemuxer(Bytes d) : bytes_(std::move(d)) {}
    Container container() const override { return Container::FLAC; }

    bool open() override {
        const uint8_t* d = bytes_->data();
        size_t n = bytes_->size();
        size_t p = 0;
        // ID3v2 in front of FLAC happens in the wild
        while (p + 10 <= n && !memcmp(d + p, "ID3", 3))
            p += 10 + ((size_t(d[p + 6] & 0x7F) << 21) | (size_t(d[p + 7] & 0x7F) << 14) |
                       (size_t(d[p + 8] & 0x7F) << 7) | size_t(d[p + 9] & 0x7F));
        if (p + 4 > n || memcmp(d + p, "fLaC", 4)) { error_ = "not a FLAC file"; return false; }
        size_t metaStart = p + 4;
        p += 4;
        bool last = false, haveInfo = false;
        flac::StreamInfo si;
        while (!last && p + 4 <= n) {
            last = d[p] & 0x80;
            int type = d[p] & 0x7F;
            size_t len = rd24be(d + p + 1);
            if (p + 4 + len > n) break;
            if (type == 0) haveInfo = flac::parseStreamInfo(d + p + 4, len, si);
            p += 4 + len;
        }
        if (!haveInfo) { error_ = "missing STREAMINFO"; return false; }

        // The decoder wants STREAMINFO (and nothing else) as extradata.
        TrackInfo t;
        t.type = TrackType::Audio;
        t.codec = Codec::FLAC;
        t.codecString = "flac";
        t.sampleRate = si.sampleRate;
        t.channels = uint16_t(si.channels);
        t.bitsPerSample = uint16_t(si.bitsPerSample);
        t.extradata.assign(d + metaStart + 4, d + metaStart + 4 + 34);

        // Index frames: a frame runs to the next valid header.
        uint64_t samples = 0;
        std::vector<std::pair<size_t, flac::FrameHeader>> heads;
        for (size_t q = p; q + 6 <= n; ++q) {
            if (d[q] != 0xFF || (d[q + 1] & 0xFE) != 0xF8) continue;
            flac::FrameHeader h;
            if (!flac::parseFrameHeader(d + q, n - q, h)) continue;
            if (!h.sampleRate) h.sampleRate = si.sampleRate;
            if (h.sampleRate != si.sampleRate || h.channels != si.channels) continue;
            heads.push_back({q, h});
            q += h.headerBytes;   // skip at least the header
        }
        // A frame ends where the next header starts and its CRC-16 checks out;
        // a header that fails that was a false sync inside audio data.
        auto crcOk = [&](size_t a, size_t b) {
            return b >= a + 4 && flac::crc16(d + a, b - a - 2) == rd16be(d + b - 2);
        };
        for (size_t i = 0; i < heads.size();) {
            size_t j = i + 1;
            while (j < heads.size() && j < i + 8 && !crcOk(heads[i].first, heads[j].first)) ++j;
            if (j >= heads.size() || j >= i + 8) j = i + 1;   // damaged frame: keep the plain split
            size_t end = j < heads.size() ? heads[j].first : n;
            frames_.push_back({heads[i].first, end - heads[i].first, samples, heads[i].second.blockSize});
            samples += heads[i].second.blockSize;
            i = j;
        }
        if (frames_.empty()) { error_ = "no FLAC frames"; return false; }
        uint64_t total = si.totalSamples ? si.totalSamples : samples;
        t.duration = double(total) / si.sampleRate;
        tracks_.push_back(t);
        return true;
    }

    bool readPacket(Packet& out) override {
        if (next_ >= frames_.size()) return false;
        const auto& f = frames_[next_++];
        double rate = tracks_[0].sampleRate;
        out.track = 0;
        out.pts = out.dts = double(f.sample) / rate;
        out.duration = double(f.blockSize) / rate;
        out.keyframe = true;
        out.data.assign(bytes_->data() + f.offset, bytes_->data() + f.offset + f.size);
        return true;
    }

    bool seek(double seconds) override {
        uint64_t target = uint64_t(std::max(0.0, seconds) * tracks_[0].sampleRate);
        auto it = std::upper_bound(frames_.begin(), frames_.end(), target,
                                   [](uint64_t v, const Frame& f) { return v < f.sample; });
        next_ = it == frames_.begin() ? 0 : size_t(it - frames_.begin()) - 1;
        return true;
    }

private:
    struct Frame { size_t offset; size_t size; uint64_t sample; uint32_t blockSize; };
    Bytes bytes_;
    std::vector<Frame> frames_;
    size_t next_ = 0;
};

} // namespace

std::unique_ptr<Demuxer> createFlacDemuxer(Bytes data) { return std::make_unique<FlacDemuxer>(std::move(data)); }

} // namespace nxmedia
