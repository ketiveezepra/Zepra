// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file response_filter.hpp
 * @brief Whether another site's response, asked for without CORS, may reach
 *        the page: Cross-Origin-Resource-Policy, X-Content-Type-Options and
 *        Opaque Response Blocking (ORB)
 *
 * Pure: the response in, an answer out. For no-cors responses of another
 * origin only (with a redirect in between: the last URL). Same-origin
 * responses and those that passed CORS are not judged here.
 *
 * The texts followed, as read on 30 December 2026:
 * @see https://fetch.spec.whatwg.org/ (21 December 2026): 3.5 Content-Type,
 *      3.6 nosniff, 3.7 Cross-Origin-Resource-Policy, 2.9 MIME type rule
 * @see https://mimesniff.spec.whatwg.org/ (21 December 2026): 4.4, 4.6, 6
 * @see https://whatpr.org/fetch/1755.html (preview of 22 December 2026): the
 *      "opaque-response-safelist check". ORB is a proposal for the Fetch
 *      Standard, not yet part of it.
 * Where this differs on purpose, response_filter.cpp says so ("Differs:").
 */

#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ZepraBrowser::Broker {

enum class Verdict { Allow, Block };

/// What the browser itself knows about the request. Never filled in from what
/// the page says.
struct OpaqueRequestFacts {
    /// The origin (or URL) of the document that asks, for
    /// Cross-Origin-Resource-Policy; empty: unknown, so of no site at all
    std::string requesterOrigin;
    /// The start of this very URL was judged Allow for this document as audio
    /// or video before, so a later piece of it (206) needs no sniffing
    bool mediaStartSeen = false;
};

/**
 * @brief Judges a no-cors response of another origin.
 *
 * @param destination Fetch's request destination: "image", "script", "style",
 *        "font", "audio", "video", "track"; others and "" get what the
 *        standard allows for any of them
 * @param url  the response's URL, after redirects
 * @param body the body with its Content-Encoding undone. All of it for
 *        "script" and "style"; for the others the first 8193 bytes are enough.
 *
 * Without `facts` nothing is known of the requester: a response with
 * Cross-Origin-Resource-Policy: same-site is then blocked even for its own
 * site, and so is every piece of a media file but the first.
 */
Verdict judgeOpaqueResponse(const std::string& destination, int status,
                            const std::vector<std::pair<std::string, std::string>>& headers, const std::string& url,
                            std::string_view body);
Verdict judgeOpaqueResponse(const std::string& destination, int status,
                            const std::vector<std::pair<std::string, std::string>>& headers, const std::string& url,
                            std::string_view body, const OpaqueRequestFacts& facts);

}  // namespace ZepraBrowser::Broker
