// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file document_broker.hpp
 * @brief The documents of frames: who may show which, and what of the answer
 *        goes on to build the page
 *
 * Two documents have a say: the one that asks (its link, its script, the one
 * whose element it is) and the one around the frame. Each URL on the way, the
 * first and every redirect's, passes the scheme gate for both, mixed content,
 * the host rules and the frame-src of the page around; the answer passes
 * frame-ancestors or X-Frame-Options for every page around. What is refused
 * has no bytes, and of the headers only what the page is built by is left:
 * no cookie among them.
 *
 * The page around is named by its token. The one that asks may be gone by the
 * time the navigation starts, or since long when history goes back to it, so it
 * comes as the record the browser took of it when it asked: never as something
 * a page says of itself.
 *
 * The document of a tab is the browser's own to load, not this one's.
 */

#pragma once

#include "broker/frame_registry.hpp"
#include "broker/net_broker.hpp"
#include "frame_policy.hpp"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace ZepraBrowser::Broker {

/// What a page asks for. Nothing in it is believed.
struct DocumentRequest {
    std::string url;              ///< absolute
    std::string method = "GET";   ///< or POST
    std::string body;             ///< a POST's
    std::string contentType;      ///< of the body
    std::string referrerPolicy;   ///< the element's; empty: the default one
    /// Go no further than to a redirect out of the first address's origin:
    /// the answer then has `leftOrigin` and says nothing else
    bool sameOriginOnly = false;
};

/// With an `error` there is no document: only `url`, `error` and `reason` are set,
/// and with `tooLarge` all but the body
struct DocumentAnswer {
    int status = 0;
    std::string url;                         ///< after redirects, with the fragment
    std::string contentType, disposition;    ///< Content-Type and Content-Disposition
    FramePolicy::ContentPolicies policies;   ///< its Content-Security-Policy, as far as it is about frames
    std::vector<std::string> policyHeaders;  ///< the values those are from
    std::string referrer;                    ///< document.referrer
    std::string body;
    std::string error;    ///< for the user, in place of the document
    std::string reason;   ///< for the console of the tab, when the browser refused it
    bool tooLarge = false;   ///< the error; a GET, so a file can be downloaded instead
    bool leftOrigin = false;   ///< see DocumentRequest::sameOriginOnly; there is an `error` too
};

class DocumentBroker {
public:
    /// `transport` as NetBroker's
    DocumentBroker(const FrameRegistry& frames, NetBroker::Transport transport);

    /// Fetches the document for a frame in the document `around`; `frameId` is
    /// the frame's page id. Blocks; safe to call from several threads at once
    /// when the transport is. Without the page around there is no answer, and
    /// once it is gone, or `wanted` says no, no redirect is followed.
    DocumentAnswer fetch(const std::optional<FrameRecord>& asker, FrameToken around, int frameId,
                         const DocumentRequest& request, const std::function<bool()>& wanted = {}) const;

    /// Whether the frame may go to `url`, for a document that no request is
    /// made for (blob:): the error for the user, or "" when it may
    std::string refusal(const std::optional<FrameRecord>& asker, FrameToken around, const std::string& url) const;

private:
    const FrameRegistry& frames_;
    const NetBroker::Transport transport_;
};

} // namespace ZepraBrowser::Broker
