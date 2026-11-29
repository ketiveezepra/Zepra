// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Vorbis through the vendored stb_vorbis (public domain / MIT,
// source/media/thirdparty/README.md). Its push API reads an Ogg stream, so
// each packet from our demuxers (Ogg or WebM) goes back into a one-packet
// Ogg page with a valid CRC; the three header packets come from the
// track's extradata (Xiph lacing, as both demuxers store it).

#include "nxmedia/decoder.h"

#include <cstring>

extern "C" {
typedef struct stb_vorbis stb_vorbis;
typedef struct { char* alloc_buffer; int alloc_buffer_length_in_bytes; } stb_vorbis_alloc;
stb_vorbis* stb_vorbis_open_pushdata(const unsigned char* datablock, int len, int* used, int* error,
                                     const stb_vorbis_alloc* alloc);
int stb_vorbis_decode_frame_pushdata(stb_vorbis* f, const unsigned char* datablock, int len, int* channels,
                                     float*** output, int* samples);
void stb_vorbis_flush_pushdata(stb_vorbis* f);
void stb_vorbis_close(stb_vorbis* f);
}

namespace nxmedia {
namespace {

uint32_t oggCrc(const uint8_t* p, size_t n) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t r = i << 24;
            for (int k = 0; k < 8; ++k) r = (r & 0x80000000u) ? (r << 1) ^ 0x04C11DB7u : r << 1;
            table[i] = r;
        }
        init = true;
    }
    uint32_t crc = 0;
    for (size_t i = 0; i < n; ++i) crc = (crc << 8) ^ table[((crc >> 24) ^ p[i]) & 0xFF];
    return crc;
}

// Split the Xiph-laced extradata into the three header packets.
bool splitXiph(const std::vector<uint8_t>& x, std::vector<std::vector<uint8_t>>& out) {
    if (x.empty() || x[0] != 2) return false;
    size_t pos = 1;
    size_t sizes[2];
    for (int i = 0; i < 2; ++i) {
        size_t s = 0;
        while (pos < x.size() && x[pos] == 255) { s += 255; ++pos; }
        if (pos >= x.size()) return false;
        s += x[pos++];
        sizes[i] = s;
    }
    if (pos + sizes[0] + sizes[1] > x.size()) return false;
    out.emplace_back(x.begin() + pos, x.begin() + pos + sizes[0]);
    pos += sizes[0];
    out.emplace_back(x.begin() + pos, x.begin() + pos + sizes[1]);
    pos += sizes[1];
    out.emplace_back(x.begin() + pos, x.end());
    return true;
}

class VorbisDecoder : public AudioDecoder {
public:
    ~VorbisDecoder() override { if (v_) stb_vorbis_close(v_); }
    const char* implementation() const override { return "stb_vorbis"; }

    bool open(const TrackInfo& t) override {
        track_ = t;
        std::vector<std::vector<uint8_t>> headers;
        if (!splitXiph(t.extradata, headers)) { error_ = "Vorbis: missing codec headers"; return false; }
        std::vector<uint8_t> stream;
        appendPage(stream, headers[0], 0x02);   // identification: alone, beginning of stream
        appendPage(stream, headers[1], 0);
        appendPage(stream, headers[2], 0);
        int used = 0, err = 0;
        v_ = stb_vorbis_open_pushdata(stream.data(), int(stream.size()), &used, &err, nullptr);
        if (!v_) { error_ = "Vorbis: bad codec headers (stb_vorbis error " + std::to_string(err) + ")"; return false; }
        buffer_.assign(stream.begin() + used, stream.end());
        return true;
    }

    bool decode(const Packet& p, std::vector<AudioFrame>& out) override {
        if (baseTime_ < 0) { baseTime_ = p.pts; produced_ = 0; }
        appendPage(buffer_, p.data, 0);
        while (!buffer_.empty()) {
            int ch = 0, n = 0;
            float** pcm = nullptr;
            int used = stb_vorbis_decode_frame_pushdata(v_, buffer_.data(), int(buffer_.size()), &ch, &pcm, &n);
            if (used == 0) break;   // needs the next page
            buffer_.erase(buffer_.begin(), buffer_.begin() + used);
            if (n <= 0 || ch <= 0) continue;
            AudioFrame f;
            f.sampleRate = track_.sampleRate;
            f.channels = uint16_t(ch);
            f.pts = baseTime_ + (f.sampleRate ? double(produced_) / f.sampleRate : 0);
            f.samples.resize(size_t(n) * ch);
            for (int i = 0; i < n; ++i)
                for (int c = 0; c < ch; ++c) f.samples[size_t(i) * ch + c] = pcm[c][i];
            produced_ += uint64_t(n);
            out.push_back(std::move(f));
        }
        return true;
    }

    void flush() override {
        stb_vorbis_flush_pushdata(v_);
        buffer_.clear();
        baseTime_ = -1;
    }

private:
    // One packet as one Ogg page (or several, for packets over 64 KB).
    void appendPage(std::vector<uint8_t>& out, const std::vector<uint8_t>& packet, uint8_t flags) {
        size_t off = 0;
        bool continued = false;
        do {
            std::vector<uint8_t> lacing;
            size_t take = 0;
            bool finished = false;
            while (lacing.size() < 255) {
                size_t left = packet.size() - off - take;
                if (left >= 255) { lacing.push_back(255); take += 255; }
                else { lacing.push_back(uint8_t(left)); take += left; finished = true; break; }
            }
            size_t start = out.size();
            const uint8_t hdr[] = {'O', 'g', 'g', 'S', 0,
                                   uint8_t((continued ? 0x01 : 0) | flags),
                                   0, 0, 0, 0, 0, 0, 0, 0,   // granule: stb_vorbis rejects -1; it only uses it at the last page
                                   0x5A, 0x45, 0x50, 0x52,                           // serial "ZEPR"
                                   uint8_t(seq_), uint8_t(seq_ >> 8), uint8_t(seq_ >> 16), uint8_t(seq_ >> 24),
                                   0, 0, 0, 0,                                       // CRC, below
                                   uint8_t(lacing.size())};
            out.insert(out.end(), hdr, hdr + sizeof hdr);
            out.insert(out.end(), lacing.begin(), lacing.end());
            out.insert(out.end(), packet.begin() + off, packet.begin() + off + take);
            uint32_t crc = oggCrc(out.data() + start, out.size() - start);
            for (int i = 0; i < 4; ++i) out[start + 22 + i] = uint8_t(crc >> (8 * i));
            ++seq_;
            off += take;
            continued = !finished;
            flags = 0;
        } while (continued);
    }

    TrackInfo track_;
    stb_vorbis* v_ = nullptr;
    std::vector<uint8_t> buffer_;
    uint32_t seq_ = 0;
    double baseTime_ = -1;
    uint64_t produced_ = 0;
};

} // namespace

std::unique_ptr<AudioDecoder> createVorbisDecoder() { return std::make_unique<VorbisDecoder>(); }

} // namespace nxmedia
