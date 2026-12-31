// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file response_body.hpp
 * @brief How much of a response body the browser holds, and its
 *        Content-Encoding undone within that.
 *
 * For what pages load. The download engine writes files to the disk and has
 * no limit.
 */

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ZepraBrowser::ResponseBody {

constexpr uint64_t kLimit = uint64_t(256) << 20;
/// Audio and video, which the player has in memory as a whole
constexpr uint64_t kMediaLimit = uint64_t(512) << 20;

/// The error of a response that is larger
std::string tooLargeText(uint64_t limit);

/// Asked with the bytes held by now, or about to be. False: stop.
using MayHold = std::function<bool(uint64_t bytes)>;

/// Puts `body` in `out`, decoded when `encoding` (a Content-Encoding) is gzip,
/// deflate or br. A stream that does not decode is kept as it came. `mayHold`
/// is asked for the encoded and the decoded bytes together. False: it said no,
/// and `out` is empty.
bool decode(std::vector<uint8_t> body, std::string encoding, std::string& out, const MayHold& mayHold);

} // namespace ZepraBrowser::ResponseBody
