// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file request_rules.hpp
 * @brief What the network and the document broker have in common: reading an
 *        answer's headers, and what a redirect makes of a request (Fetch).
 *        Only for the .cpp files of the broker.
 */

#pragma once

#include "broker/frame_registry.hpp"
#include "broker/net_broker.hpp"

#include "site.hpp"

#include <algorithm>
#include <initializer_list>
#include <set>
#include <string>

namespace ZepraBrowser::Broker::Rules {

constexpr int kMaxRedirects = 20;   // Fetch, HTTP-redirect fetch

inline std::string lower(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return text;
}

/// RFC 9110 5.6.2: a method or header name
inline bool isToken(const std::string& text) {
    return !text.empty() && text.find_first_not_of("!#$%&'*+-.^_`|~0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                                   "abcdefghijklmnopqrstuvwxyz") == std::string::npos;
}

/// Every name a token, and no value that could end its line
inline bool headersAreWellFormed(const Security::HeaderList& headers) {
    return std::all_of(headers.begin(), headers.end(), [](const auto& header) {
        return isToken(header.first) && header.second.find_first_of(std::string("\r\n\0", 3)) == std::string::npos;
    });
}

/// Every value the header has that says something, each once
inline std::set<std::string> headerValues(const Security::HeaderList& headers, const std::string& lowerName) {
    std::set<std::string> values;
    for (const auto& [name, value] : headers) {
        if (!value.empty() && lower(name) == lowerName) values.insert(value);
    }
    return values;
}

/// The last value that says something: the one the browser goes by
inline std::string lastValue(const Security::HeaderList& headers, const std::string& lowerName) {
    std::string last;
    for (const auto& [name, value] : headers) {
        if (!value.empty() && lower(name) == lowerName) last = value;
    }
    return last;
}

inline std::string contentType(const Security::HeaderList& headers) { return lastValue(headers, "content-type"); }

inline void dropHeaders(Security::HeaderList& headers, std::initializer_list<const char*> lowerNames) {
    std::erase_if(headers, [&](const auto& header) {
        const std::string name = lower(header.first);
        return std::any_of(lowerNames.begin(), lowerNames.end(), [&](const char* n) { return name == n; });
    });
}

/// Whether the answer came from where the request went: the same host, over
/// https at most where http was asked for (HSTS)
inline bool answeredBy(const std::string& asked, const std::string& answered) {
    return Security::sameOrigin(asked, answered) ||
           (Security::schemeOf(asked) == "http" && Security::schemeOf(answered) == "https" &&
            hostIsUnambiguous(answered) &&
            Zepra::Networking::hostOfUrl(asked) == Zepra::Networking::hostOfUrl(answered));
}

/// Whether the answer sends the request elsewhere (one that names no place is the answer itself)
inline bool redirects(const TransportResponse& answer) {
    const int status = answer.status;
    return (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) &&
           !headerValues(answer.headers, "location").empty();
}

/// What redirects make of a request besides its method, headers and body
struct RedirectState {
    int count = 0;
    /// It has been redirected from one other origin to a second: the first may
    /// not make the page speak to the second, so it speaks as "null"
    bool originTainted = false;
    /// What the cache has for the next URL is from before what the page just changed
    bool dropStored = false;
};

/// `answer` redirects the request that went to `url`: both become those of the
/// next one, which has still to be judged. False: it goes no further, `why`
/// says so and `detail` where.
inline bool followRedirect(const TransportResponse& answer, const FrameRecord& asker, PageRequest& request,
                           std::string& url, RedirectState& state, std::string& why, std::string& detail) {
    const std::set<std::string> locations = headerValues(answer.headers, "location");
    detail = url;
    if (state.count >= kMaxRedirects) return why = "Too many redirects", false;
    if (locations.size() != 1) return why = "Redirected to two URLs", false;
    detail = *locations.begin();
    const std::string next = Security::resolveUrl(url, detail);
    if (next.empty()) return why = "Redirected to an invalid URL", false;
    ++state.count;
    const bool leaves = !Security::sameOrigin(url, next);
    if (leaves && !asker.sameOriginAs(url)) state.originTainted = true;
    if (leaves) dropHeaders(request.headers, {"authorization"});
    if (((answer.status == 301 || answer.status == 302) && request.method == "POST") ||
        (answer.status == 303 && request.method != "GET" && request.method != "HEAD")) {
        request.method = "GET";
        request.body.clear();
        dropHeaders(request.headers, {"content-encoding", "content-language", "content-location", "content-type"});
        state.dropStored = true;
    }
    state.dropStored = state.dropStored && !leaves;   // (no site decides about what another one stored)
    url = next;
    return true;
}

} // namespace ZepraBrowser::Broker::Rules
