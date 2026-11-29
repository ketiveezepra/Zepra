// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// FLAC frame header parsing shared by the FLAC demuxer and decoder.
#pragma once

#include <cstddef>
#include <cstdint>

namespace nxmedia {
namespace flac {

struct StreamInfo {
    uint32_t minBlock = 0, maxBlock = 0;
    uint32_t sampleRate = 0;
    uint32_t channels = 0;
    uint32_t bitsPerSample = 0;
    uint64_t totalSamples = 0;
};

// Parse the 34-byte STREAMINFO block body.
inline bool parseStreamInfo(const uint8_t* p, size_t n, StreamInfo& si) {
    if (n < 34) return false;
    si.minBlock = (uint32_t(p[0]) << 8) | p[1];
    si.maxBlock = (uint32_t(p[2]) << 8) | p[3];
    si.sampleRate = (uint32_t(p[10]) << 12) | (uint32_t(p[11]) << 4) | (p[12] >> 4);
    si.channels = ((p[12] >> 1) & 7) + 1;
    si.bitsPerSample = (((p[12] & 1u) << 4) | (p[13] >> 4)) + 1;
    si.totalSamples = (uint64_t(p[13] & 15) << 32) | (uint64_t(p[14]) << 24) | (uint64_t(p[15]) << 16) |
                      (uint64_t(p[16]) << 8) | p[17];
    return si.sampleRate > 0;
}

inline uint8_t crc8(const uint8_t* p, size_t n) {
    uint8_t c = 0;
    for (size_t i = 0; i < n; ++i) {
        c ^= p[i];
        for (int b = 0; b < 8; ++b) c = (c & 0x80) ? uint8_t((c << 1) ^ 0x07) : uint8_t(c << 1);
    }
    return c;
}

inline uint16_t crc16(const uint8_t* p, size_t n) {
    uint16_t c = 0;
    for (size_t i = 0; i < n; ++i) {
        c ^= uint16_t(p[i]) << 8;
        for (int b = 0; b < 8; ++b) c = (c & 0x8000) ? uint16_t((c << 1) ^ 0x8005) : uint16_t(c << 1);
    }
    return c;
}

struct FrameHeader {
    uint32_t blockSize = 0;
    uint32_t sampleRate = 0;      // 0 = take from STREAMINFO
    uint32_t channelAssign = 0;   // 0-7 independent (n+1 ch), 8 left/side, 9 side/right, 10 mid/side
    uint32_t channels = 0;
    uint32_t bitsPerSample = 0;   // 0 = take from STREAMINFO
    bool variableBlock = false;
    uint64_t number = 0;          // frame number (fixed) or first sample (variable)
    size_t headerBytes = 0;       // including the CRC-8
};

// Parse a frame header at p (n bytes available). Checks the sync code,
// reserved bits and CRC-8, so a hit is very unlikely to be a false sync.
inline bool parseFrameHeader(const uint8_t* p, size_t n, FrameHeader& h) {
    if (n < 6 || p[0] != 0xFF || (p[1] & 0xFE) != 0xF8) return false;
    h.variableBlock = p[1] & 1;
    uint32_t bsCode = p[2] >> 4, srCode = p[2] & 15;
    h.channelAssign = p[3] >> 4;
    uint32_t ssCode = (p[3] >> 1) & 7;
    if (h.channelAssign > 10 || ssCode == 3 || (p[3] & 1) || srCode == 15 || bsCode == 0) return false;
    size_t i = 4;
    // UTF-8 style coded number (up to 7 bytes)
    uint8_t lead = p[i++];
    int extra = 0;
    uint64_t v;
    if (!(lead & 0x80)) { v = lead; }
    else if ((lead & 0xE0) == 0xC0) { v = lead & 0x1F; extra = 1; }
    else if ((lead & 0xF0) == 0xE0) { v = lead & 0x0F; extra = 2; }
    else if ((lead & 0xF8) == 0xF0) { v = lead & 0x07; extra = 3; }
    else if ((lead & 0xFC) == 0xF8) { v = lead & 0x03; extra = 4; }
    else if ((lead & 0xFE) == 0xFC) { v = lead & 0x01; extra = 5; }
    else if (lead == 0xFE) { v = 0; extra = 6; }
    else return false;
    if (i + size_t(extra) > n) return false;
    for (int k = 0; k < extra; ++k) {
        if ((p[i] & 0xC0) != 0x80) return false;
        v = (v << 6) | (p[i++] & 0x3F);
    }
    h.number = v;
    if (bsCode == 1) h.blockSize = 192;
    else if (bsCode <= 5) h.blockSize = 576u << (bsCode - 2);
    else if (bsCode == 6) { if (i + 1 > n) return false; h.blockSize = p[i++] + 1u; }
    else if (bsCode == 7) { if (i + 2 > n) return false; h.blockSize = ((uint32_t(p[i]) << 8) | p[i + 1]) + 1u; i += 2; }
    else h.blockSize = 256u << (bsCode - 8);
    static const uint32_t rates[12] = {0, 88200, 176400, 192000, 8000, 16000, 22050, 24000, 32000, 44100, 48000, 96000};
    if (srCode < 12) h.sampleRate = rates[srCode];
    else if (srCode == 12) { if (i + 1 > n) return false; h.sampleRate = p[i++] * 1000u; }
    else if (srCode == 13) { if (i + 2 > n) return false; h.sampleRate = (uint32_t(p[i]) << 8) | p[i + 1]; i += 2; }
    else { if (i + 2 > n) return false; h.sampleRate = ((uint32_t(p[i]) << 8) | p[i + 1]) * 10u; i += 2; }
    static const uint32_t sizes[8] = {0, 8, 12, 0, 16, 20, 24, 32};
    h.bitsPerSample = sizes[ssCode];
    h.channels = h.channelAssign < 8 ? h.channelAssign + 1 : 2;
    if (i + 1 > n) return false;
    if (crc8(p, i) != p[i]) return false;
    h.headerBytes = i + 1;
    return true;
}

} // namespace flac
} // namespace nxmedia
