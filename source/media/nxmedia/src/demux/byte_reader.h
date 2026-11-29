// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace nxmedia {

inline uint16_t rd16be(const uint8_t* p) { return uint16_t((p[0] << 8) | p[1]); }
inline uint32_t rd24be(const uint8_t* p) { return (uint32_t(p[0]) << 16) | (uint32_t(p[1]) << 8) | p[2]; }
inline uint32_t rd32be(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}
inline uint64_t rd64be(const uint8_t* p) { return (uint64_t(rd32be(p)) << 32) | rd32be(p + 4); }
inline uint16_t rd16le(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
inline uint32_t rd32le(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
inline uint64_t rd64le(const uint8_t* p) { return uint64_t(rd32le(p)) | (uint64_t(rd32le(p + 4)) << 32); }

// Bounds-checked big-endian cursor over a byte range. Reads past the end
// return 0 and set `overrun`, so parsers can check once at the end.
struct ByteReader {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t pos = 0;
    bool overrun = false;

    ByteReader() = default;
    ByteReader(const uint8_t* d, size_t n) : data(d), size(n) {}

    size_t remaining() const { return pos < size ? size - pos : 0; }
    bool has(size_t n) const { return remaining() >= n; }
    const uint8_t* cur() const { return data + (pos < size ? pos : size); }
    void skip(size_t n) { if (!has(n)) { overrun = true; pos = size; } else pos += n; }
    uint8_t u8() { if (!has(1)) { overrun = true; return 0; } return data[pos++]; }
    uint16_t u16() { if (!has(2)) { overrun = true; pos = size; return 0; } auto v = rd16be(data + pos); pos += 2; return v; }
    uint32_t u24() { if (!has(3)) { overrun = true; pos = size; return 0; } auto v = rd24be(data + pos); pos += 3; return v; }
    uint32_t u32() { if (!has(4)) { overrun = true; pos = size; return 0; } auto v = rd32be(data + pos); pos += 4; return v; }
    uint64_t u64() { if (!has(8)) { overrun = true; pos = size; return 0; } auto v = rd64be(data + pos); pos += 8; return v; }
    std::string fourcc() {
        if (!has(4)) { overrun = true; pos = size; return std::string(); }
        std::string s(reinterpret_cast<const char*>(data + pos), 4);
        pos += 4;
        return s;
    }
};

// MSB-first bit reader (MPEG/AAC/FLAC/H.264 headers).
struct BitReader {
    const uint8_t* data;
    size_t size;
    size_t bit = 0;
    BitReader(const uint8_t* d, size_t n) : data(d), size(n) {}
    size_t bitsLeft() const { return size * 8 > bit ? size * 8 - bit : 0; }
    uint32_t read(int n) {
        uint32_t v = 0;
        for (int i = 0; i < n; ++i) {
            v <<= 1;
            if (bit < size * 8) v |= (data[bit >> 3] >> (7 - (bit & 7))) & 1;
            ++bit;
        }
        return v;
    }
    void skip(size_t n) { bit += n; }
    // Exp-Golomb (H.264)
    uint32_t ue() {
        int zeros = 0;
        while (bitsLeft() && read(1) == 0 && zeros < 32) ++zeros;
        if (zeros == 0) return 0;
        return ((1u << zeros) - 1) + read(zeros);
    }
    int32_t se() {
        uint32_t k = ue();
        return (k & 1) ? int32_t((k + 1) / 2) : -int32_t(k / 2);
    }
};

} // namespace nxmedia
