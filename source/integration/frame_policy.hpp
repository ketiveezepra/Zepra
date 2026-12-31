// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file frame_policy.hpp
 * @brief Which pages may be shown in a frame, and where: X-Frame-Options and
 *        the directives of a Content-Security-Policy about frames
 *        (frame-ancestors, frame-src, child-src, default-src, sandbox)
 *
 * Pure: headers and URLs in, answers out.
 *
 * @see https://w3c.github.io/webappsec-csp/
 * @see https://html.spec.whatwg.org/multipage/document-lifecycle.html#the-x-frame-options-header
 */

#pragma once

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ZepraBrowser::FramePolicy {

using HeaderList = std::vector<std::pair<std::string, std::string>>;

/// One serialized policy: what it says about frames
struct ContentPolicy {
    using Sources = std::vector<std::string>;
    std::optional<Sources> frameAncestors;
    /// frame-src, else child-src, else default-src
    std::optional<Sources> frameSources;
    /// The value of its sandbox directive
    std::optional<std::string> sandbox;

    bool empty() const { return !frameAncestors && !frameSources && !sandbox; }
};
/// Every policy of a page: each of them has to allow what the page does
using ContentPolicies = std::vector<ContentPolicy>;

/// About how many bytes of memory they take: many times their text, when that is many short sources
size_t memoryOf(const ContentPolicies& policies);

/// One policy ("frame-src 'self'; sandbox"). Of a directive given twice the
/// first counts.
ContentPolicy parsePolicy(const std::string& text);
/// The policies of a response's Content-Security-Policy headers (a comma
/// separates policies in one header; those that say nothing of frames are left out)
ContentPolicies policiesOf(const HeaderList& headers);
/// The policy of a <meta http-equiv="Content-Security-Policy">, in which
/// frame-ancestors and sandbox do not count
void addMetaPolicy(ContentPolicies& policies, const std::string& content);

/// Whether a source list has `url`. `self` is the URL (or origin) of the
/// page whose policy it is, for 'self' and sources without a scheme. After a
/// redirect the paths of the sources are not compared.
bool sourcesMatch(const std::vector<std::string>& sources, const std::string& url, const std::string& self,
                  bool redirected = false);

/// Whether the page `self` with these policies may show `url` in a frame.
/// about:blank and about:srcdoc always may be.
bool mayFrame(const ContentPolicies& policies, const std::string& self, const std::string& url, bool redirected = false);

/// Whether the response `url` with these headers may be shown in a frame
/// whose ancestors have these origins, the parent's first ("null": opaque).
/// frame-ancestors decides alone when there is one, else X-Frame-Options.
bool mayBeFramed(const HeaderList& headers, const std::string& url, const std::vector<std::string>& ancestorOrigins);

/// Sandboxing flags that concern the browser alone; the others are
/// Zepra::WebCore::FrameSandbox. All false without a sandbox.
struct SandboxLimits {
    bool downloads = false;      ///< no allow-downloads
    bool popupsKeepIt = false;   ///< no allow-popups-to-escape-sandbox: a page it opens is sandboxed too
};
/// The limits of a `sandbox` attribute's (or directive's) value, joined with
/// those of the page around it
SandboxLimits sandboxLimits(const std::string& attribute, const SandboxLimits& around = {});

/// Whether an <iframe>'s `allow` attribute gives `feature` to the page `url`
/// in it (Permissions Policy 9.5). `src` is the address the element names,
/// `self` the page around it. Empty: the attribute does not name the feature,
/// and its default counts.
std::optional<bool> allowAttributeGives(const std::string& allow, const std::string& feature, const std::string& url,
                                        const std::string& src, const std::string& self);

}  // namespace ZepraBrowser::FramePolicy
