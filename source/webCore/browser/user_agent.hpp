// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file user_agent.hpp
 * @brief The one User-Agent Zepra sends and reports (beta plan, Step 2.1)
 *
 * A Chrome-compatible string with Zepra's name at the end, as Edge and Brave
 * do: sites that sniff the UA serve their standard pages. Every HTTP client,
 * navigator.userAgent, navigator.appVersion and navigator.platform read it
 * from here.
 */

#pragma once

namespace Zepra::Networking {

#if defined(_WIN32)
#define ZEPRA_UA_PLATFORM "Windows NT 10.0; Win64; x64"
inline constexpr const char* kNavigatorPlatform = "Win32";
#elif defined(__APPLE__)
#define ZEPRA_UA_PLATFORM "Macintosh; Intel Mac OS X 10_15_7"
inline constexpr const char* kNavigatorPlatform = "MacIntel";
#else
#define ZEPRA_UA_PLATFORM "X11; Linux x86_64"
inline constexpr const char* kNavigatorPlatform = "Linux x86_64";
#endif

#define ZEPRA_UA_TAIL ZEPRA_UA_PLATFORM ") AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36 Zepra/0.1"

/// The User-Agent header and navigator.userAgent
inline constexpr const char* kUserAgent = "Mozilla/5.0 (" ZEPRA_UA_TAIL;
/// navigator.appVersion: the User-Agent after "Mozilla/"
inline constexpr const char* kAppVersion = "5.0 (" ZEPRA_UA_TAIL;

#undef ZEPRA_UA_TAIL
#undef ZEPRA_UA_PLATFORM

/// The Accept header of image requests (Fetch: an <img> or CSS image). A
/// server that varies on Accept must not answer an image with a document,
/// as a bot check does for "text/html". No AVIF: Zepra does not decode it.
inline constexpr const char* kImageAccept = "image/webp,image/apng,image/svg+xml,image/*,*/*;q=0.8";

} // namespace Zepra::Networking
