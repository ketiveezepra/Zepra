// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file response_body.cpp
 * @brief Content-Encoding of response bodies. See response_body.hpp
 */

#include "response_body.hpp"

#include "core/brotli.hpp"
#include "core/inflate.hpp"

#include <algorithm>
#include <cctype>
#include <iostream>
#include <utility>

namespace ZepraBrowser::ResponseBody {

std::string tooLargeText(uint64_t limit) {
    return "The response is larger than " + std::to_string(limit >> 20) + " MB, the most that Zepra loads into a page";
}

bool decode(std::vector<uint8_t> body, std::string encoding, std::string& out, const MayHold& mayHold) {
    using namespace Zepra::Compress;
    out.clear();
    std::transform(encoding.begin(), encoding.end(), encoding.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    while (!encoding.empty() && std::isspace(static_cast<unsigned char>(encoding.back()))) encoding.pop_back();
    while (!encoding.empty() && std::isspace(static_cast<unsigned char>(encoding.front()))) encoding.erase(encoding.begin());

    if (!body.empty() && !encoding.empty() && encoding != "identity") {
        std::vector<uint8_t> decoded;
        bool stopped = false;
        const MayGrow mayGrow = [&](size_t size) {
            if (!mayHold(uint64_t(body.size()) + size)) stopped = true;
            return !stopped;
        };
        bool ok = false;
        if (encoding == "gzip" || encoding == "x-gzip") {
            ok = inflateGzip(body.data(), body.size(), decoded, kNoOutputLimit, mayGrow) == InflateStatus::Ok;
        } else if (encoding == "deflate") {
            // "deflate" is a zlib stream, but some servers send raw DEFLATE
            ok = inflateZlib(body.data(), body.size(), decoded, kNoOutputLimit, nullptr, mayGrow) == InflateStatus::Ok;
            if (!ok && !stopped) {
                decoded.clear();
                ok = inflateRaw(body.data(), body.size(), decoded, kNoOutputLimit, nullptr, mayGrow) == InflateStatus::Ok;
            }
        } else if (encoding == "br") {
            ok = brotliDecode(body.data(), body.size(), decoded, kNoOutputLimit, mayGrow) == BrotliStatus::Ok;
        }
        if (stopped) return false;
        if (ok) {
            body = std::move(decoded);
        } else {
            std::cerr << "[Browser] could not decode a " << encoding << " response body; keeping it as sent" << std::endl;
        }
    }
    if (!mayHold(body.size())) return false;
    out.assign(body.begin(), body.end());
    return true;
}

} // namespace ZepraBrowser::ResponseBody
