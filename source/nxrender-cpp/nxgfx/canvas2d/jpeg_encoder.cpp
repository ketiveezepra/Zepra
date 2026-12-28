// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file jpeg_encoder.cpp
 * @brief Baseline JPEG files for canvas.toDataURL()/toBlob("image/jpeg"):
 *        three components without chroma subsampling, the quantization and
 *        Huffman tables ITU-T T.81 Annex K suggests.
 */

#include "nxgfx/canvas2d/canvas_context.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace NXRender::Canvas2D {

namespace {

constexpr uint8_t kZigZag[64] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
    41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
    30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

constexpr uint8_t kLuma[64] = {
    16, 11, 10, 16, 24,  40,  51,  61,  12, 12, 14, 19, 26,  58,  60,  55,
    14, 13, 16, 24, 40,  57,  69,  56,  14, 17, 22, 29, 51,  87,  80,  62,
    18, 22, 37, 56, 68,  109, 103, 77,  24, 35, 55, 64, 81,  104, 113, 92,
    49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99};
constexpr uint8_t kChroma[64] = {
    17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99,
    24, 26, 56, 99, 99, 99, 99, 99, 47, 66, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99};

// Huffman tables: how many codes of each length 1-16, then their values
struct HuffmanSpec {
    std::array<uint8_t, 16> counts;
    std::vector<uint8_t> values;
};

const HuffmanSpec& dcSpec(bool chroma) {
    static const HuffmanSpec luma = {{0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0}, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11}};
    static const HuffmanSpec other = {{0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0}, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11}};
    return chroma ? other : luma;
}

const HuffmanSpec& acSpec(bool chroma) {
    static const HuffmanSpec luma = {
        {0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d},
        {0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71,
         0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72,
         0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37,
         0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,
         0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83,
         0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3,
         0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
         0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
         0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa}};
    static const HuffmanSpec other = {
        {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77},
        {0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22,
         0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1,
         0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36,
         0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58,
         0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a,
         0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a,
         0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba,
         0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
         0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa}};
    return chroma ? other : luma;
}

struct HuffmanCodes {
    std::array<uint16_t, 256> code{};
    std::array<uint8_t, 256> length{};
    explicit HuffmanCodes(const HuffmanSpec& spec) {
        uint16_t next = 0;
        size_t at = 0;
        for (int bits = 1; bits <= 16; bits++) {
            for (int i = 0; i < spec.counts[bits - 1]; i++, at++) {
                code[spec.values[at]] = next++;
                length[spec.values[at]] = static_cast<uint8_t>(bits);
            }
            next = static_cast<uint16_t>(next << 1);
        }
    }
};

class BitWriter {
public:
    explicit BitWriter(std::vector<uint8_t>& out) : out_(out) {}
    void put(uint32_t value, int bits) {
        held_ = (held_ << bits) | (value & ((1u << bits) - 1));
        count_ += bits;
        while (count_ >= 8) {
            const uint8_t byte = static_cast<uint8_t>(held_ >> (count_ - 8));
            out_.push_back(byte);
            if (byte == 0xFF) out_.push_back(0);  // so that it is no marker
            count_ -= 8;
        }
    }
    void finish() { if (count_ > 0) put(0x7F, 8 - count_); }

private:
    std::vector<uint8_t>& out_;
    uint64_t held_ = 0;
    int count_ = 0;
};

// The forward DCT of one 8x8 block, orthonormal
void forwardDct(const float in[64], float out[64]) {
    static const auto kCos = [] {
        std::array<std::array<float, 8>, 8> t{};
        for (int u = 0; u < 8; u++) {
            for (int x = 0; x < 8; x++) {
                t[u][x] = static_cast<float>(std::cos((2 * x + 1) * u * 3.14159265358979323846 / 16) * (u ? 0.5 : std::sqrt(0.125)));
            }
        }
        return t;
    }();
    float rows[64];
    for (int y = 0; y < 8; y++) {
        for (int u = 0; u < 8; u++) {
            float sum = 0;
            for (int x = 0; x < 8; x++) sum += in[y * 8 + x] * kCos[u][x];
            rows[y * 8 + u] = sum;
        }
    }
    for (int u = 0; u < 8; u++) {
        for (int v = 0; v < 8; v++) {
            float sum = 0;
            for (int y = 0; y < 8; y++) sum += rows[y * 8 + u] * kCos[v][y];
            out[v * 8 + u] = sum;
        }
    }
}

int bitLength(int v) {
    v = std::abs(v);
    int bits = 0;
    while (v) { bits++; v >>= 1; }
    return bits;
}

void marker(std::vector<uint8_t>& out, uint8_t code, const std::vector<uint8_t>& body) {
    const size_t length = body.size() + 2;
    out.insert(out.end(), {0xFF, code, static_cast<uint8_t>(length >> 8), static_cast<uint8_t>(length)});
    out.insert(out.end(), body.begin(), body.end());
}

}  // namespace

std::vector<uint8_t> encodeJpeg(const uint8_t* rgba, int width, int height, double quality) {
    std::vector<uint8_t> out;
    if (!rgba || width <= 0 || height <= 0 || width > 65535 || height > 65535) return out;
    const int percent = std::clamp(static_cast<int>(std::lround(quality * 100)), 1, 100);
    const int scale = percent < 50 ? 5000 / percent : 200 - percent * 2;
    std::array<std::array<uint8_t, 64>, 2> tables;
    for (int i = 0; i < 64; i++) {
        tables[0][i] = static_cast<uint8_t>(std::clamp((kLuma[i] * scale + 50) / 100, 1, 255));
        tables[1][i] = static_cast<uint8_t>(std::clamp((kChroma[i] * scale + 50) / 100, 1, 255));
    }

    out.insert(out.end(), {0xFF, 0xD8});
    marker(out, 0xE0, {'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0});
    for (uint8_t t = 0; t < 2; t++) {
        std::vector<uint8_t> body{t};
        for (uint8_t at : kZigZag) body.push_back(tables[t][at]);
        marker(out, 0xDB, body);
    }
    marker(out, 0xC0, {8, static_cast<uint8_t>(height >> 8), static_cast<uint8_t>(height), static_cast<uint8_t>(width >> 8),
                       static_cast<uint8_t>(width), 3, 1, 0x11, 0, 2, 0x11, 1, 3, 0x11, 1});
    for (uint8_t t = 0; t < 2; t++) {
        for (uint8_t kind = 0; kind < 2; kind++) {
            const HuffmanSpec& spec = kind ? acSpec(t) : dcSpec(t);
            std::vector<uint8_t> body{static_cast<uint8_t>(kind << 4 | t)};
            body.insert(body.end(), spec.counts.begin(), spec.counts.end());
            body.insert(body.end(), spec.values.begin(), spec.values.end());
            marker(out, 0xC4, body);
        }
    }
    marker(out, 0xDA, {3, 1, 0x00, 2, 0x11, 3, 0x11, 0, 63, 0});

    static const HuffmanCodes dcCodes[2] = {HuffmanCodes(dcSpec(false)), HuffmanCodes(dcSpec(true))};
    static const HuffmanCodes acCodes[2] = {HuffmanCodes(acSpec(false)), HuffmanCodes(acSpec(true))};
    BitWriter bits(out);
    int previous[3] = {0, 0, 0};
    float block[3][64], frequencies[64];
    for (int by = 0; by < height; by += 8) {
        for (int bx = 0; bx < width; bx += 8) {
            for (int i = 0; i < 64; i++) {
                // Past the edge: the last row and column again
                const int x = std::min(bx + (i & 7), width - 1), y = std::min(by + (i >> 3), height - 1);
                const uint8_t* p = rgba + (static_cast<size_t>(y) * width + x) * 4;
                const float a = p[3] / 255.0f;
                const float r = p[0] * a, g = p[1] * a, b = p[2] * a;
                block[0][i] = 0.299f * r + 0.587f * g + 0.114f * b - 128;
                block[1][i] = -0.168736f * r - 0.331264f * g + 0.5f * b;
                block[2][i] = 0.5f * r - 0.418688f * g - 0.081312f * b;
            }
            for (int c = 0; c < 3; c++) {
                const int t = c ? 1 : 0;
                forwardDct(block[c], frequencies);
                int q[64];
                for (int i = 0; i < 64; i++) q[i] = static_cast<int>(std::lround(frequencies[kZigZag[i]] / tables[t][kZigZag[i]]));
                // A value goes as its bit length, then its bits (one's complement when negative)
                const auto value = [&bits](int v, int length) { if (length) bits.put(static_cast<uint32_t>(v < 0 ? v - 1 : v), length); };
                const int step = q[0] - previous[c];
                previous[c] = q[0];
                const int dcLength = bitLength(step);
                bits.put(dcCodes[t].code[dcLength], dcCodes[t].length[dcLength]);
                value(step, dcLength);
                int last = 63;
                while (last > 0 && q[last] == 0) last--;
                int zeros = 0;
                for (int i = 1; i <= last; i++) {
                    if (q[i] == 0) { zeros++; continue; }
                    for (; zeros > 15; zeros -= 16) bits.put(acCodes[t].code[0xF0], acCodes[t].length[0xF0]);
                    const int v = std::clamp(q[i], -1023, 1023);
                    const int length = bitLength(v), symbol = zeros << 4 | length;
                    bits.put(acCodes[t].code[symbol], acCodes[t].length[symbol]);
                    value(v, length);
                    zeros = 0;
                }
                if (last < 63) bits.put(acCodes[t].code[0], acCodes[t].length[0]);
            }
        }
    }
    bits.finish();
    out.insert(out.end(), {0xFF, 0xD9});
    return out;
}

}  // namespace NXRender::Canvas2D
