// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * response_body_tests.cpp - Content-Encoding undone within a limit
 * (source/integration/response_body)
 */

#include <gtest/gtest.h>

#include "core/inflate.hpp"
#include "response_body.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace Body = ZepraBrowser::ResponseBody;
using Bytes = std::vector<uint8_t>;

namespace {

/// `runs` times 258 zeros and one more, as a DEFLATE stream of 13 bits each
Bytes deflatedZeros(size_t runs) {
    Bytes out;
    uint64_t buffer = 0;
    int count = 0;
    const auto put = [&](uint32_t bits, int n) {   // the first bit of a code is its highest
        for (int i = n - 1; i >= 0; --i) buffer |= uint64_t((bits >> i) & 1) << count++;
        for (; count >= 8; count -= 8, buffer >>= 8) out.push_back(static_cast<uint8_t>(buffer));
    };
    put(0b110, 3);           // the last block, fixed codes
    put(0b00110000, 8);      // a zero
    for (size_t i = 0; i < runs; ++i) put(0b1100010100000, 13);   // 258 bytes from 1 back
    put(0, 7);
    put(0, 7);               // (fills the last byte)
    return out;
}

void append32(Bytes& out, uint32_t value, bool bigEndian) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(value >> 8 * (bigEndian ? 3 - i : i)));
}

Bytes gzipOf(const Bytes& deflated, const Bytes& plain) {
    Bytes out{0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 0, 0};
    out.insert(out.end(), deflated.begin(), deflated.end());
    append32(out, Zepra::Compress::crc32(plain.data(), plain.size()), false);
    append32(out, static_cast<uint32_t>(plain.size()), false);
    return out;
}

Bytes zlibOf(const Bytes& deflated, const Bytes& plain) {
    Bytes out{0x78, 0x9C};
    out.insert(out.end(), deflated.begin(), deflated.end());
    append32(out, Zepra::Compress::adler32(plain.data(), plain.size()), true);
    return out;
}

/// 64 MB of zeros, by the reference encoder
Bytes brotliZeros() {
    const std::string hex =
        "cbffff3ff82700e2b14020f7fe8fffff7ff04f00c4611180eefd1fffffffe09f0088c30200ddfb3ffeffffc13f0110870500"
        "baf77ffcffff837f02200e0b0074effff8ffff07ff04401c1600e8defff1ffff0ffe0980382c00d0bdffcbffff3ffc130071"
        "5800a07bff07";
    Bytes out;
    for (size_t i = 0; i < hex.size(); i += 2) out.push_back(static_cast<uint8_t>(std::stoi(hex.substr(i, 2), nullptr, 16)));
    return out;
}

struct Limit {
    uint64_t most;
    uint64_t asked = 0;
    Body::MayHold mayHold() {
        return [this](uint64_t bytes) {
            asked = std::max(asked, bytes);
            return bytes <= most;
        };
    }
};

} // namespace

TEST(ResponseBody, DecodesWhatFits) {
    const Bytes plain(1 + 258 * 1000, 0);
    const Bytes deflated = deflatedZeros(1000);
    const std::string want(plain.size(), '\0');
    for (const auto& [encoding, body] : std::vector<std::pair<std::string, Bytes>>{
             {"gzip", gzipOf(deflated, plain)}, {" X-GZIP ", gzipOf(deflated, plain)},
             {"deflate", zlibOf(deflated, plain)}, {"deflate", deflated}, {"identity", plain}, {"", plain}}) {
        Limit limit{Body::kLimit};
        std::string out = "before";
        EXPECT_TRUE(Body::decode(body, encoding, out, limit.mayHold())) << encoding;
        EXPECT_EQ(out, want) << encoding;
        EXPECT_GE(limit.asked, plain.size()) << encoding;
    }
    Limit limit{Body::kLimit};
    std::string out;
    EXPECT_TRUE(Body::decode(brotliZeros(), "br", out, limit.mayHold()));
    EXPECT_EQ(out.size(), size_t(64) << 20);
}

TEST(ResponseBody, AStreamThatDoesNotDecodeIsKept) {
    const std::string text = "<p>not compressed at all";
    for (const char* encoding : {"gzip", "deflate", "br", "zstd"}) {
        Limit limit{1000};
        std::string out;
        EXPECT_TRUE(Body::decode(Bytes(text.begin(), text.end()), encoding, out, limit.mayHold()));
        EXPECT_EQ(out, text) << encoding;
    }
}

TEST(ResponseBody, WhatExpandsHugelyIsStopped) {
    // 3.3 MB that would be 516 MB
    const Bytes deflated = deflatedZeros(2'000'000);
    const Bytes none;
    for (const auto& [encoding, body] : std::vector<std::pair<std::string, Bytes>>{
             {"gzip", gzipOf(deflated, none)}, {"deflate", zlibOf(deflated, none)}, {"deflate", deflated},
             {"br", brotliZeros()}}) {
        Limit limit{10'000'000};
        std::string out = "before";
        EXPECT_FALSE(Body::decode(body, encoding, out, limit.mayHold())) << encoding;
        EXPECT_TRUE(out.empty()) << encoding;
        EXPECT_GT(limit.asked, limit.most) << encoding;
        // (a Brotli block says its size, up to 16 MB, before any of it is there)
        EXPECT_LE(limit.asked, limit.most + (encoding == "br" ? 16u << 20 : 70'000u)) << encoding;
    }
}

TEST(ResponseBody, ManySmallGzipMembersCountTogether) {
    const Bytes plain(1 + 258 * 10, 0);
    const Bytes member = gzipOf(deflatedZeros(10), plain);
    Bytes body;
    for (int i = 0; i < 1000; ++i) body.insert(body.end(), member.begin(), member.end());
    Limit limit{1'000'000};
    std::string out;
    EXPECT_FALSE(Body::decode(body, "gzip", out, limit.mayHold()));
    limit.most = 10'000'000;
    EXPECT_TRUE(Body::decode(body, "gzip", out, limit.mayHold()));
    EXPECT_EQ(out.size(), plain.size() * 1000);
}

TEST(ResponseBody, APlainBodyIsAskedForToo) {
    Limit limit{99};
    std::string out;
    EXPECT_FALSE(Body::decode(Bytes(100, 'x'), "", out, limit.mayHold()));
    limit.most = 100;
    EXPECT_TRUE(Body::decode(Bytes(100, 'x'), "", out, limit.mayHold()));
}
