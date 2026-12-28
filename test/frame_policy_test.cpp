// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * frame_policy_test.cpp - which pages may be shown in a frame
 * (source/integration/frame_policy.cpp): X-Frame-Options, frame-ancestors,
 * frame-src and what it falls back to, and the sandbox directive.
 */

#include <gtest/gtest.h>

#include "frame_policy.hpp"

#include <string>
#include <vector>

using namespace ZepraBrowser::FramePolicy;

namespace {

const std::string kPage = "https://shop.test/pay";

bool framed(const HeaderList& headers, const std::vector<std::string>& ancestors) {
    return mayBeFramed(headers, kPage, ancestors);
}

}  // namespace

TEST(FramePolicy, XFrameOptions) {
    EXPECT_TRUE(framed({}, {"https://other.test"}));
    EXPECT_FALSE(framed({{"X-Frame-Options", "DENY"}}, {"https://shop.test"}));
    EXPECT_TRUE(framed({{"x-frame-options", "SameOrigin"}}, {"https://shop.test"}));
    EXPECT_FALSE(framed({{"x-frame-options", "SAMEORIGIN"}}, {"https://other.test"}));
    // Every ancestor counts, not only the parent or the top
    EXPECT_FALSE(framed({{"x-frame-options", "SAMEORIGIN"}}, {"https://shop.test", "https://other.test"}));
    EXPECT_FALSE(framed({{"x-frame-options", "SAMEORIGIN"}}, {"https://shop.test", "https://other.test", "https://shop.test"}));
    EXPECT_FALSE(framed({{"x-frame-options", "SAMEORIGIN"}}, {"null"}));
    // No protection: ALLOWALL and what nobody defined
    EXPECT_TRUE(framed({{"x-frame-options", "ALLOWALL"}}, {"https://other.test"}));
    EXPECT_TRUE(framed({{"x-frame-options", "ALLOW-FROM https://a.test"}}, {"https://other.test"}));
    // Repeated is fine, contradicting is a refusal
    EXPECT_TRUE(framed({{"x-frame-options", "SAMEORIGIN, sameorigin"}}, {"https://shop.test"}));
    EXPECT_FALSE(framed({{"x-frame-options", "SAMEORIGIN"}, {"x-frame-options", "ALLOWALL"}}, {"https://shop.test"}));
}

TEST(FramePolicy, FrameAncestorsWinsOverXFrameOptions) {
    const HeaderList headers = {{"X-Frame-Options", "DENY"},
                                {"Content-Security-Policy", "frame-ancestors 'self' https://*.partner.test"}};
    EXPECT_TRUE(framed(headers, {"https://shop.test"}));
    EXPECT_TRUE(framed(headers, {"https://www.partner.test"}));
    EXPECT_FALSE(framed(headers, {"https://partner.test"}));
    EXPECT_FALSE(framed(headers, {"https://www.partner.test", "https://other.test"}));
    EXPECT_FALSE(framed({{"content-security-policy", "frame-ancestors 'none'"}}, {"https://shop.test"}));
    EXPECT_FALSE(framed({{"content-security-policy", "frame-ancestors *"}}, {"null"}));
    EXPECT_TRUE(framed({{"content-security-policy", "frame-ancestors *"}}, {"http://any.test:8080"}));
    // Each policy has to allow it
    EXPECT_FALSE(framed({{"content-security-policy", "frame-ancestors *, frame-ancestors 'self'"}}, {"https://a.test"}));
}

TEST(FramePolicy, FrameSourcesAndTheirFallbacks) {
    auto may = [](const std::string& policy, const std::string& url, bool redirected = false) {
        return mayFrame({parsePolicy(policy)}, "https://shop.test/", url, redirected);
    };
    EXPECT_TRUE(may("script-src 'self'", "https://any.test/"));
    EXPECT_FALSE(may("default-src 'self'", "https://any.test/"));
    EXPECT_TRUE(may("default-src 'self'; child-src https:", "https://any.test/"));
    EXPECT_FALSE(may("default-src *; child-src https:; frame-src a.test", "https://any.test/"));
    EXPECT_TRUE(may("frame-src a.test", "https://a.test/x"));
    EXPECT_FALSE(may("frame-src a.test", "http://a.test/x"));       // the page's scheme, or a safer one
    EXPECT_FALSE(may("frame-src a.test", "https://a.test:8443/x"));
    EXPECT_TRUE(may("frame-src a.test:*", "https://a.test:8443/x"));
    EXPECT_FALSE(may("frame-src", "https://a.test/"));
    EXPECT_FALSE(may("frame-src *", "data:text/html,x"));
    EXPECT_TRUE(may("frame-src data:", "data:text/html,x"));
    EXPECT_TRUE(may("frame-src 'none'", "about:blank"));
    EXPECT_TRUE(may("frame-src 'none'", "about:srcdoc"));
    // Paths, which a redirect may leave
    EXPECT_TRUE(may("frame-src https://a.test/embed/", "https://a.test/embed/1?x"));
    EXPECT_FALSE(may("frame-src https://a.test/embed/", "https://a.test/other"));
    EXPECT_TRUE(may("frame-src https://a.test/embed/", "https://a.test/other", true));
    // The first of a directive given twice
    EXPECT_FALSE(may("frame-src 'none'; frame-src *", "https://a.test/"));
}

TEST(FramePolicy, SandboxAndMeta) {
    ContentPolicies policies = policiesOf({{"Content-Security-Policy", "sandbox allow-scripts  allow-forms"}, {"Other", "x"}});
    ASSERT_EQ(policies.size(), 1u);
    ASSERT_TRUE(policies[0].sandbox.has_value());
    EXPECT_EQ(*policies[0].sandbox, "allow-scripts allow-forms");
    addMetaPolicy(policies, "sandbox; frame-ancestors 'none'; frame-src 'self'");
    ASSERT_EQ(policies.size(), 2u);
    EXPECT_FALSE(policies[1].sandbox.has_value());
    EXPECT_FALSE(policies[1].frameAncestors.has_value());
    EXPECT_FALSE(mayFrame(policies, "https://shop.test/", "https://a.test/"));
}

// --- Parsing ---------------------------------------------------------------

TEST(FramePolicyHeaders, DirectiveNamesSpacesAndRepeats) {
    const ContentPolicy policy = parsePolicy(" ;; Frame-Ancestors\t'self'   https://a.test ;SANDBOX;frame-ancestors 'none'; ");
    ASSERT_TRUE(policy.frameAncestors.has_value());
    EXPECT_EQ(*policy.frameAncestors, (ContentPolicy::Sources{"'self'", "https://a.test"}));
    ASSERT_TRUE(policy.sandbox.has_value());
    EXPECT_EQ(*policy.sandbox, "");
    EXPECT_FALSE(policy.frameSources.has_value());
    EXPECT_TRUE(parsePolicy("").empty());
    EXPECT_TRUE(parsePolicy("script-src 'self'; frame-ancestorsx *").empty());
}

TEST(FramePolicyHeaders, OneHeaderSeveralPoliciesAndSeveralHeaders) {
    const ContentPolicies policies = policiesOf({{"content-SECURITY-policy", "frame-src a.test, img-src *, frame-ancestors 'self'"},
                                                 {"Content-Security-Policy", "sandbox"},
                                                 {"Content-Security-Policy-Report-Only", "frame-src 'none'; frame-ancestors 'none'"}});
    ASSERT_EQ(policies.size(), 3u);
    EXPECT_TRUE(policies[0].frameSources.has_value());
    EXPECT_FALSE(policies[0].frameAncestors.has_value());
    EXPECT_TRUE(policies[1].frameAncestors.has_value());
    EXPECT_TRUE(policies[2].sandbox.has_value());
    // A policy that only reports refuses nothing
    EXPECT_TRUE(framed({{"Content-Security-Policy-Report-Only", "frame-ancestors 'none'"}}, {"https://other.test"}));
    EXPECT_FALSE(framed({{"Content-Security-Policy-Report-Only", "frame-ancestors *"}, {"X-Frame-Options", "DENY"}}, {"https://other.test"}));
}

// A comma does not separate policies in a <meta> element (HTML 4.2.5.3)
TEST(FramePolicyHeaders, AMetaElementHasOnePolicy) {
    ContentPolicies policies;
    addMetaPolicy(policies, "frame-src https://a.test, frame-src https://b.test");
    EXPECT_EQ(policies.size(), 1u);
}

TEST(FramePolicyHeaders, XFrameOptionsValues) {
    EXPECT_FALSE(framed({{"X-FRAME-OPTIONS", " deny "}}, {"https://shop.test"}));
    EXPECT_FALSE(framed({{"x-frame-options", "DENY"}, {"x-frame-options", "deny"}}, {"https://shop.test"}));
    EXPECT_FALSE(framed({{"x-frame-options", "SAMEORIGIN, DENY"}}, {"https://shop.test"}));
    EXPECT_FALSE(framed({{"x-frame-options", "SAMEORIGIN, nonsense"}}, {"https://shop.test"}));
    EXPECT_TRUE(framed({{"x-frame-options", ""}}, {"https://other.test"}));
    EXPECT_TRUE(framed({{"x-frame-options", "nonsense"}}, {"https://other.test"}));
    // Another scheme or port is another origin
    EXPECT_FALSE(framed({{"x-frame-options", "SAMEORIGIN"}}, {"http://shop.test"}));
    EXPECT_FALSE(framed({{"x-frame-options", "SAMEORIGIN"}}, {"https://shop.test:8443"}));
}

TEST(FramePolicyHeaders, FrameAncestorSources) {
    auto by = [](const std::string& sources, const std::string& ancestor) {
        return framed({{"Content-Security-Policy", "frame-ancestors " + sources}}, {ancestor});
    };
    EXPECT_FALSE(by("", "https://shop.test"));                            // no source at all: 'none'
    EXPECT_TRUE(by("https:", "https://any.test"));
    EXPECT_FALSE(by("https:", "http://any.test"));
    EXPECT_TRUE(by("http://A.test", "https://a.test"));                    // the same or a safer scheme
    EXPECT_TRUE(by("https://a.test:*", "https://a.test:8443"));
    EXPECT_FALSE(by("https://a.test", "https://sub.a.test"));
    EXPECT_FALSE(by("https://*.a.test", "https://nota.test"));
    EXPECT_FALSE(by("https://a.test", "https://a.test.evil.test"));
    EXPECT_FALSE(by("'self'", "http://shop.test"));
    // The page's own policy says nothing about the frames in it by falling back
    EXPECT_TRUE(framed({{"Content-Security-Policy", "default-src 'none'; frame-src 'none'"}}, {"https://other.test"}));
}

// What a sandbox forbids, and what a page inside another sandbox cannot get back
TEST(FramePolicySandbox, DownloadsAndEscapingPopups) {
    EXPECT_FALSE(SandboxLimits{}.downloads);
    EXPECT_TRUE(sandboxLimits("").downloads);
    EXPECT_TRUE(sandboxLimits("allow-popups").popupsKeepIt);
    const SandboxLimits open = sandboxLimits(" ALLOW-DOWNLOADS\tallow-popups-to-escape-sandbox ");
    EXPECT_FALSE(open.downloads);
    EXPECT_FALSE(open.popupsKeepIt);
    const SandboxLimits inner = sandboxLimits("allow-downloads allow-popups-to-escape-sandbox", sandboxLimits(""));
    EXPECT_TRUE(inner.downloads);
    EXPECT_TRUE(inner.popupsKeepIt);
}

TEST(FramePolicyAllow, WhoGetsAFeature) {
    auto gives = [](const std::string& allow, const std::string& url = "https://player.test/v/1") {
        return allowAttributeGives(allow, "autoplay", url, "https://player.test/embed", "https://shop.test/");
    };
    EXPECT_EQ(gives(""), std::nullopt);
    EXPECT_EQ(gives("fullscreen; camera *"), std::nullopt);
    EXPECT_EQ(gives("fullscreen; AutoPlay; camera"), true);
    EXPECT_EQ(gives("autoplay", "https://elsewhere.test/"), false);   // it went away from its src
    EXPECT_EQ(gives("autoplay *", "https://elsewhere.test/"), true);
    EXPECT_EQ(gives("autoplay 'none'"), false);
    EXPECT_EQ(gives("autoplay 'self'"), false);
    EXPECT_EQ(gives("autoplay 'self'", "https://shop.test/x"), true);
    EXPECT_EQ(gives("autoplay 'self' https://player.test"), true);
}
