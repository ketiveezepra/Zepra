// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// The download engine's requests, over the browser's HTTP client (NXNet).
#pragma once

#include "downloads.hpp"

#include <cstdint>
#include <string>

namespace ZepraBrowser::Downloads {

/// The most an answer to a request for a whole file holds in memory when
/// nobody takes it piece by piece (the update manifest)
inline constexpr int64_t kMaxHeldAnswer = 16 * 1024 * 1024;

/// A RangeFetcher but for the last argument: who asks, for the cookie jar.
/// What it holds in memory is no more than the range asked for: an answer that
/// is the whole file goes to `receiver`, and any other that is larger is an error.
RangeResponse fetchOverHttp(const std::string& url, int64_t from, int64_t to, const Receiver& receiver,
                            const std::string& cookieInitiator);

}  // namespace ZepraBrowser::Downloads
