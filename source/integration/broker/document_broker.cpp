// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file document_broker.cpp
 * @brief The rules for a frame's document. See document_broker.hpp
 */

#include "broker/document_broker.hpp"

#include "broker/request_rules.hpp"

#include "site.hpp"

#include <iostream>
#include <utility>

namespace ZepraBrowser::Broker {

namespace {

namespace Sec = ZepraBrowser::Security;
using Sec::RequestKind;
using namespace Rules;

constexpr const char* kNoPage = "The page around the frame is gone.";
constexpr const char* kNoAsker = "No page asked for this.";
constexpr const char* kNotAllowed = "The page may not show this address.";

/// Whether the two pages let the frame go to `url`; "" when they do
std::string judge(const FrameRecord& asker, const FrameRecord& around, const std::string& url, bool redirected) {
    for (const FrameRecord* page : {&around, &asker}) {
        if (!Sec::pageMayLoad(page->rulesUrl(), url, RequestKind::Frame)) return kNotAllowed;
    }
    if (Sec::isHttpScheme(url) && !hostIsUnambiguous(url)) return "The address has no valid host.";
    for (const FrameRecord* page : {&around, &asker}) {
        if (page->mixedContent(url, RequestKind::Frame) == Sec::MixedContent::Allow) continue;
        Sec::noteMixedContent(around.tabId);
        return "A secure page may not show an insecure one.";
    }
    if (!FramePolicy::mayFrame(around.framePolicies, around.rulesUrl(), url, redirected))
        return "The page's Content Security Policy does not allow it.";
    return {};
}

/// Whose request it is for SameSite cookies: the asker's when every page around
/// the frame is of its site, else nobody's (RFC 6265bis 5.2.1). A browser page
/// that shows a frame does so for the user, which is the empty string.
std::string siteForCookies(const FrameRecord& asker, const FrameRecord& around) {
    if (asker.kind == Requester::BrowserPage && around.kind == Requester::BrowserPage) return {};
    const std::string initiator = asker.initiatorUrl();
    // (that of the page around is its own only when those around it are of its site)
    return Zepra::Networking::isSameSite(around.cookieInitiator, initiator) ? initiator
                                                                          : std::string(Sec::kOpaqueInitiator);
}

/// The Referrer-Policy of an answer: the last one it names that there is
/// (Referrer Policy 8.1). "" when it has none.
std::string referrerPolicyOf(const Sec::HeaderList& headers) {
    std::string found;
    for (const auto& [name, value] : headers) {
        if (lower(name) != "referrer-policy") continue;
        std::string word;
        for (const char c : value + ",") {
            if (c == ' ' || c == '\t') continue;
            if (c != ',') {
                word += c;
                continue;
            }
            word = lower(word);
            for (const char* policy : {"no-referrer", "no-referrer-when-downgrade", "same-origin", "origin", "strict-origin",
                                       "origin-when-cross-origin", "strict-origin-when-cross-origin", "unsafe-url"}) {
                if (word == policy) found = word;
            }
            word.clear();
        }
    }
    return found;
}

/// For messages: a data: URL may be megabytes long
std::string shortened(const std::string& url) { return url.size() > 300 ? url.substr(0, 300) + "..." : url; }

} // namespace

DocumentBroker::DocumentBroker(const FrameRegistry& frames, NetBroker::Transport transport)
    : frames_(frames), transport_(std::move(transport)) {}

std::string DocumentBroker::refusal(const std::optional<FrameRecord>& asker, FrameToken around,
                                    const std::string& url) const {
    const std::optional<FrameRecord> outer = frames_.lookup(around);
    return !outer ? kNoPage : !asker ? kNoAsker : judge(*asker, *outer, url, false);
}

DocumentAnswer DocumentBroker::fetch(const std::optional<FrameRecord>& asker, FrameToken aroundToken, int frameId,
                                     const DocumentRequest& asked, const std::function<bool()>& wanted) const {
    const auto refused = [](const std::string& url, const std::string& why, const std::string& detail = {}) {
        DocumentAnswer answer;
        answer.url = url;
        answer.error = why;
        answer.reason = "Refused to load " + shortened(url) + " in a frame. " + why + (detail.empty() ? "" : " ") + detail;
        std::cerr << "[Security] " + answer.reason + "\n";
        return answer;
    };
    const std::optional<FrameRecord> around = frames_.lookup(aroundToken);
    if (!around) return refused(asked.url, kNoPage);
    if (!asker) return refused(asked.url, kNoAsker);

    // The page's part of the request, as the shared rules take it
    PageRequest request;
    request.method = asked.method;
    if (request.method == "POST") {
        request.body = asked.body;
        request.headers = {{"Content-Type", asked.contentType}};
    } else if (request.method != "GET") {
        return refused(asked.url, "Method not allowed");
    }
    if (!headersAreWellFormed(request.headers)) return refused(asked.url, "Invalid request header");

    // (a browser page's requests are the user's: they name no page)
    const std::string initiator = asker->kind == Requester::BrowserPage ? std::string() : asker->initiatorUrl();
    const std::string cookieSite = siteForCookies(*asker, *around);
    std::string url = Sec::resolveUrl(asker->rulesUrl(), asked.url);
    std::string fragment;
    // What is left of the page's address by the policy; once a hop took some
    // of it away it stays away (Referrer Policy 8.3)
    std::string referrer = asker->initiatorUrl();
    std::string referrerPolicy = asked.referrerPolicy;
    RedirectState state;
    const std::string first = url;
    const auto left = [] {
        DocumentAnswer answer;
        answer.error = kNotAllowed;
        answer.leftOrigin = true;
        return answer;
    };

    while (true) {
        if (asked.sameOriginOnly && state.count > 0 && !Sec::sameOrigin(first, url)) return left();
        // ---- May the frame go there, and does anybody still want it to? ----
        if (state.count > 0 && !frames_.lookup(aroundToken)) return refused(url + fragment, kNoPage);
        if (wanted && !wanted()) return refused(url + fragment, "The frame went elsewhere.");
        const std::string scheme = Sec::schemeOf(url);
        const bool http = Sec::isHttpScheme(url);
        if (scheme != "data") {
            // (the last fragment counts, and stays in the browser)
            if (const size_t hash = url.find('#'); hash != std::string::npos) fragment = url.substr(hash);
            url = http ? settledUrl(url) : Sec::withoutFragment(url);
        }
        if (const std::string why = judge(*asker, *around, url, state.count > 0); !why.empty())
            return refused(url + fragment, why);
        if (!http && (state.count > 0 || (scheme != "data" && scheme != "file")))
            return refused(url + fragment, kNotAllowed);

        TransportRequest send;
        send.url = url;
        send.method = http ? request.method : "GET";
        send.destination = "iframe";
        send.pageId = frameId;
        send.pageUrl = asker->rulesUrl();
        send.initiator = initiator;
        send.cookieInitiator = cookieSite;
        send.forUser = initiator.empty();
        if (http) {
            send.headers = request.headers;
            send.body = request.body;
            if (state.originTainted && request.method != "GET") send.headers.emplace_back("Origin", "null");
            Sec::applyInitiatorHeaders(send.headers, request.method, initiator, url, RequestKind::Frame);
            dropHeaders(send.headers, {"referer"});
            // (the page's own policy is not known here and may be a stricter one:
            // where only a redirect leads, another origin is told nothing)
            if (state.count > 0 && referrerPolicy.empty() && !Sec::sameOrigin(referrer, url)) referrer.clear();
            referrer = Sec::referrerUnder(referrerPolicy, referrer, url);
            if (!referrer.empty()) send.headers.emplace_back("Referer", referrer);
            send.sendCookies = true;
            // An answer that came with fewer cookies than the site's own page would get is not kept
            if (cookieSite.empty() || Zepra::Networking::isSameSite(cookieSite, url))
                send.cachePartition = documentCachePartition(url);
            send.dropStored = state.dropStored;
        }
        TransportResponse got = transport_(send);
        // (http became https; what came of it is not said either)
        if (http && asked.sameOriginOnly && !got.url.empty() && !Sec::sameOrigin(first, got.url)) return left();

        const bool tooLarge = got.tooLarge && http && got.status > 0 && request.method == "GET" && !redirects(got);
        if ((!got.error.empty() && !tooLarge) || got.status <= 0) {
            DocumentAnswer answer;
            answer.url = url + fragment;
            answer.error = got.error.empty() ? "The page could not be loaded" : got.error;
            return answer;
        }
        if (!got.url.empty() && got.url != url) {
            if (http && !answeredBy(url, got.url))
                return refused(url + fragment, "The answer is not from this address.", shortened(got.url));
            url = scheme == "data" ? url : Sec::withoutFragment(got.url);
        }
        if (http && redirects(got)) {
            if (const std::string policy = referrerPolicyOf(got.headers); !policy.empty()) referrerPolicy = policy;
            std::string why, detail;
            if (!followRedirect(got, *asker, request, url, state, why, detail)) return refused(url + fragment, why, shortened(detail));
            continue;
        }

        // ---- May it be shown? ----
        if (!frames_.lookup(aroundToken)) return refused(url + fragment, kNoPage);
        DocumentAnswer answer;
        answer.status = got.status;
        answer.url = url + fragment;
        if (got.status == 204 || got.status == 205) return answer;   // (the frame keeps what it shows)
        if (http) {
            if (!FramePolicy::mayBeFramed(got.headers, url, around->frameAncestors()))
                return refused(answer.url, "This site does not allow other pages to show it.");
            answer.policies = FramePolicy::policiesOf(got.headers);
            for (const auto& [name, value] : got.headers)
                if (lower(name) == "content-security-policy") answer.policyHeaders.push_back(value);
            answer.referrer = Sec::referrerUnder(referrerPolicy, referrer, url);
        }
        answer.contentType = contentType(got.headers);
        answer.disposition = lastValue(got.headers, "content-disposition");
        answer.body = std::move(got.body);
        answer.tooLarge = tooLarge;
        answer.error = std::move(got.error);
        return answer;
    }
}

} // namespace ZepraBrowser::Broker
