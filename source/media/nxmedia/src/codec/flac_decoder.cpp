// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// FLAC decoder (RFC 9639): CONSTANT, VERBATIM, FIXED (order 0-4) and LPC
// (order 1-32) subframes, wasted bits, partitioned Rice residuals (4- and
// 5-bit parameters, escape codes) and left/right/mid-side stereo, at 4-32
// bits per sample. One packet = one frame.

#include "nxmedia/decoder.h"
#include "../flac_common.h"

#include <cstring>

namespace nxmedia {
namespace {

// Fast MSB-first reader for the frame body.
struct Bits {
    const uint8_t* p;
    size_t n;
    size_t pos = 0;   // bit position
    bool bad = false;

    Bits(const uint8_t* d, size_t len) : p(d), n(len) {}

    uint32_t read(int count) {   // count <= 32
        if (count == 0) return 0;
        if (pos + size_t(count) > n * 8) { bad = true; pos = n * 8; return 0; }
        uint64_t v = 0;
        size_t byte = pos >> 3;
        int have = 0;
        while (have < count + int(pos & 7)) { v = (v << 8) | p[byte++]; have += 8; }
        v >>= (have - count - int(pos & 7));
        pos += size_t(count);
        return uint32_t(v & ((count == 32) ? 0xFFFFFFFFull : ((1ull << count) - 1)));
    }
    int32_t readSigned(int count) {
        if (count == 0) return 0;
        uint32_t v = read(count);
        if (count < 32 && (v & (1u << (count - 1)))) v |= ~0u << count;
        return int32_t(v);
    }
    uint32_t unary() {   // count zeros before a 1
        uint32_t z = 0;
        while (true) {
            if (pos >= n * 8) { bad = true; return z; }
            if ((p[pos >> 3] >> (7 - (pos & 7))) & 1) { ++pos; return z; }
            ++pos;
            ++z;
        }
    }
    void alignByte() { pos = (pos + 7) & ~size_t(7); }
};

class FlacDecoder : public AudioDecoder {
public:
    const char* implementation() const override { return "nxmedia"; }

    bool open(const TrackInfo& t) override {
        if (t.extradata.size() >= 34) flac::parseStreamInfo(t.extradata.data(), t.extradata.size(), info_);
        if (!info_.sampleRate) { info_.sampleRate = t.sampleRate; info_.channels = t.channels; info_.bitsPerSample = t.bitsPerSample; }
        if (!info_.sampleRate || !info_.channels) { error_ = "FLAC: missing STREAMINFO"; return false; }
        return true;
    }

    bool decode(const Packet& pk, std::vector<AudioFrame>& out) override {
        const uint8_t* d = pk.data.data();
        size_t n = pk.data.size();
        flac::FrameHeader h;
        if (!flac::parseFrameHeader(d, n, h)) { error_ = "FLAC: bad frame header"; return false; }
        uint32_t bps = h.bitsPerSample ? h.bitsPerSample : info_.bitsPerSample;
        uint32_t rate = h.sampleRate ? h.sampleRate : info_.sampleRate;
        uint32_t bs = h.blockSize;
        if (!bps || bps > 32 || !bs || bs > 65535) { error_ = "FLAC: bad frame parameters"; return false; }

        Bits br(d + h.headerBytes, n - h.headerBytes);
        std::vector<std::vector<int64_t>> ch(h.channels, std::vector<int64_t>(bs));
        for (uint32_t c = 0; c < h.channels; ++c) {
            uint32_t sbps = bps;
            // the side channel carries one extra bit
            if ((h.channelAssign == 8 && c == 1) || (h.channelAssign == 9 && c == 0) || (h.channelAssign == 10 && c == 1)) ++sbps;
            if (!decodeSubframe(br, ch[c].data(), bs, sbps)) {
                error_ = "FLAC: damaged subframe";
                return false;
            }
        }
        // stereo decorrelation
        if (h.channelAssign == 8) {          // left/side
            for (uint32_t i = 0; i < bs; ++i) ch[1][i] = ch[0][i] - ch[1][i];
        } else if (h.channelAssign == 9) {   // side/right
            for (uint32_t i = 0; i < bs; ++i) ch[0][i] = ch[0][i] + ch[1][i];
        } else if (h.channelAssign == 10) {  // mid/side
            for (uint32_t i = 0; i < bs; ++i) {
                int64_t mid = ch[0][i] * 2 | (ch[1][i] & 1);
                int64_t side = ch[1][i];
                ch[0][i] = (mid + side) >> 1;
                ch[1][i] = (mid - side) >> 1;
            }
        }
        AudioFrame f;
        f.pts = pk.pts;
        f.sampleRate = rate;
        f.channels = uint16_t(h.channels);
        f.samples.resize(size_t(bs) * h.channels);
        double scale = 1.0 / double(1ull << (bps - 1));
        for (uint32_t i = 0; i < bs; ++i)
            for (uint32_t c = 0; c < h.channels; ++c)
                f.samples[size_t(i) * h.channels + c] = float(double(ch[c][i]) * scale);
        out.push_back(std::move(f));
        return true;
    }

    void flush() override {}

private:
    bool decodeSubframe(Bits& br, int64_t* out, uint32_t bs, uint32_t bps) {
        if (br.read(1) != 0) return false;   // padding bit
        uint32_t type = br.read(6);
        uint32_t wasted = 0;
        if (br.read(1)) { wasted = br.unary() + 1; if (wasted >= bps) return false; bps -= wasted; }
        if (type == 0) {                        // CONSTANT
            int64_t v = br.readSigned(int(bps));
            for (uint32_t i = 0; i < bs; ++i) out[i] = v;
        } else if (type == 1) {                 // VERBATIM
            for (uint32_t i = 0; i < bs; ++i) out[i] = br.readSigned(int(bps));
        } else if (type >= 8 && type <= 12) {   // FIXED
            uint32_t order = type - 8;
            if (order > bs) return false;
            for (uint32_t i = 0; i < order; ++i) out[i] = br.readSigned(int(bps));
            if (!residual(br, out, bs, order)) return false;
            for (uint32_t i = order; i < bs; ++i) {
                switch (order) {
                case 1: out[i] += out[i - 1]; break;
                case 2: out[i] += 2 * out[i - 1] - out[i - 2]; break;
                case 3: out[i] += 3 * out[i - 1] - 3 * out[i - 2] + out[i - 3]; break;
                case 4: out[i] += 4 * out[i - 1] - 6 * out[i - 2] + 4 * out[i - 3] - out[i - 4]; break;
                }
            }
        } else if (type >= 32) {                // LPC
            uint32_t order = (type & 31) + 1;
            if (order > bs) return false;
            for (uint32_t i = 0; i < order; ++i) out[i] = br.readSigned(int(bps));
            uint32_t precision = br.read(4) + 1;
            if (precision == 16) return false;
            int shift = br.readSigned(5);
            if (shift < 0) return false;
            int32_t coef[32];
            for (uint32_t i = 0; i < order; ++i) coef[i] = br.readSigned(int(precision));
            if (!residual(br, out, bs, order)) return false;
            for (uint32_t i = order; i < bs; ++i) {
                int64_t sum = 0;
                for (uint32_t j = 0; j < order; ++j) sum += int64_t(coef[j]) * out[i - 1 - j];
                out[i] += sum >> shift;
            }
        } else {
            return false;   // reserved
        }
        if (wasted) for (uint32_t i = 0; i < bs; ++i) out[i] <<= wasted;
        return !br.bad;
    }

    // Residuals are written into out[order..bs) (added to by the predictor).
    bool residual(Bits& br, int64_t* out, uint32_t bs, uint32_t order) {
        uint32_t method = br.read(2);
        if (method > 1) return false;
        int paramBits = method == 0 ? 4 : 5;
        uint32_t escape = method == 0 ? 15 : 31;
        uint32_t partOrder = br.read(4);
        uint32_t parts = 1u << partOrder;
        if ((bs >> partOrder) < order && partOrder) return false;
        uint32_t idx = order;
        for (uint32_t p = 0; p < parts; ++p) {
            uint32_t count = (p == 0) ? (bs >> partOrder) - order : (bs >> partOrder);
            uint32_t k = br.read(paramBits);
            if (k == escape) {
                uint32_t raw = br.read(5);
                for (uint32_t i = 0; i < count; ++i) out[idx++] = br.readSigned(int(raw));
            } else {
                for (uint32_t i = 0; i < count; ++i) {
                    uint32_t q = br.unary();
                    uint32_t v = (q << k) | br.read(int(k));
                    out[idx++] = (v & 1) ? -int64_t(v >> 1) - 1 : int64_t(v >> 1);
                }
            }
            if (br.bad || idx > bs) return false;
        }
        return true;
    }

    flac::StreamInfo info_;
};

} // namespace

std::unique_ptr<AudioDecoder> createFlacDecoder() { return std::make_unique<FlacDecoder>(); }

} // namespace nxmedia
