// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file frame_registry.cpp
 * @brief The documents shown and their tokens. See frame_registry.hpp
 */

#include "broker/frame_registry.hpp"

#include "idn.hpp"
#include "site.hpp"

#include <openssl/rand.h>

#include <algorithm>
#include <iostream>
#include <utility>

namespace ZepraBrowser::Broker {

namespace {

namespace Sec = ZepraBrowser::Security;
namespace Net = Zepra::Networking;

// Makes the record consistent, or says that it cannot be a document's
bool settle(FrameRecord& record) {
    if (record.pageId < 0) return false;   // (-1 is "the active tab" elsewhere)
    const std::string scheme = Sec::schemeOf(record.documentUrl);
    switch (record.kind) {
        case Requester::User:
            return false;
        case Requester::BrowserPage:
            if (scheme != "zepra") return false;
            record.origin = Sec::originOf(record.documentUrl);
            break;
        case Requester::File:
            if (scheme != "file") return false;
            record.origin = Sec::originOf(record.documentUrl);
            if (record.localFolder != FrameRecord::folderOf(record.documentUrl)) record.localFolder.clear();
            break;
        case Requester::Site: {
            if (scheme.empty() || scheme == "javascript" || Sec::isPrivilegedScheme(record.documentUrl)) return false;
            const bool http = Sec::isHttpScheme(record.documentUrl);
            if (http && !hostIsUnambiguous(record.documentUrl)) return false;
            if (record.origin.opaque) {
                record.cookieInitiator = Sec::kOpaqueInitiator;
                break;
            }
            if (record.origin.scheme != "http" && record.origin.scheme != "https") return false;
            if (http && !record.sameOriginAs(record.documentUrl)) return false;
            // Its site for cookies is its own or none
            if (!Net::isSameSite(record.cookieInitiator, record.origin.serialize() + "/"))
                record.cookieInitiator = Sec::kOpaqueInitiator;
            break;
        }
    }
    if (record.kind != Requester::File) record.localFolder.clear();
    if (record.localFolder.empty()) record.realFolders.clear();
    if (Sec::schemeOf(record.rulesUrl()) == "https") record.insideSecurePage = true;
    if (record.pageId == record.tabId) {
        record.topSite = record.ownSite();
        record.ancestorOrigins.clear();
    } else if (!record.aroundKnown) {   // (nobody said what is around it: the strict answers)
        record.insideSecurePage = true;
        record.ancestorOrigins = {"null"};
    }
    // The cookie jar takes an empty initiator for the user
    if (record.cookieInitiator.empty()) record.cookieInitiator = Sec::kOpaqueInitiator;
    return true;
}

} // namespace

bool hostIsUnambiguous(const std::string& url) {
    std::string host = Sec::originOf(url).host;
    if (!host.empty() && host.back() == '.') host.pop_back();
    return !host.empty() && host == Net::hostOfUrl(url);
}

std::string settledUrl(const std::string& resolved) {
    return Sec::withoutUserinfo(Sec::withoutFragment(Net::Idn::asciiUrl(resolved)));
}

std::string siteOf(const std::string& url) {
    const std::string scheme = Sec::schemeOf(url);
    if (scheme.empty()) return {};
    return Sec::isHttpScheme(url) ? scheme + "://" + Net::registrableDomain(Net::hostOfUrl(url)) : scheme + ":";
}

std::string documentCachePartition(const std::string& url) {
    const std::string site = siteOf(url);
    return site.empty() ? site : site + " " + site;
}

// ---------------------------------------------------------------------------
// FrameRecord
// ---------------------------------------------------------------------------

FrameRecord FrameRecord::forDocument(int pageId, int tabId, const std::string& url, bool opaqueOrigin,
                                     const std::string& cookieInitiator) {
    FrameRecord record;
    const std::string scheme = Sec::schemeOf(url);
    record.kind = scheme == "zepra" ? Requester::BrowserPage : scheme == "file" ? Requester::File : Requester::Site;
    record.pageId = pageId;
    record.tabId = tabId;
    record.documentUrl = url;
    record.opaqueOrigin = opaqueOrigin;
    if (!opaqueOrigin) record.origin = Sec::originOf(url);
    record.cookieInitiator = cookieInitiator;
    return record;
}

std::string FrameRecord::folderOf(const std::string& url) {
    if (Sec::schemeOf(url) != "file") return {};
    const std::string file = Sec::withoutFragment(url);
    const std::string path = file.substr(0, file.find('?'));
    const std::string folder = path.substr(0, path.rfind('/') + 1);
    return std::count(folder.begin(), folder.end(), '/') > 3 ? folder : std::string();   // (not "file:///")
}

bool FrameRecord::sameOriginAs(const std::string& url) const {
    return !origin.opaque && origin.sameOriginWith(Sec::originOf(url));
}

std::string FrameRecord::rulesUrl() const {
    if (kind != Requester::Site || origin.opaque || Sec::isHttpScheme(documentUrl)) return documentUrl;
    return origin.serialize() + "/";
}

std::string FrameRecord::initiatorUrl() const {
    return kind == Requester::Site && origin.opaque ? std::string(Sec::kOpaqueInitiator) : rulesUrl();
}

std::string FrameRecord::requestOrigin() const {
    return kind == Requester::Site ? origin.serialize() : std::string("null");
}

Sec::MixedContent FrameRecord::mixedContent(const std::string& target, Sec::RequestKind kind) const {
    return Sec::mixedContentCheck(insideSecurePage ? "https:" : rulesUrl(), target, kind);
}

void FrameRecord::setAround(const FrameRecord& around) {
    topSite = around.topSite;
    insideSecurePage = around.insideSecurePage;
    ancestorOrigins = around.frameAncestors();
    aroundKnown = true;
}

std::vector<std::string> FrameRecord::frameAncestors() const {
    std::vector<std::string> all{requestOrigin()};
    all.insert(all.end(), ancestorOrigins.begin(), ancestorOrigins.end());
    return all;
}

std::string FrameRecord::ownSite() const {
    return kind == Requester::Site && origin.opaque ? std::string() : siteOf(rulesUrl());
}

std::string FrameRecord::cachePartition() const {
    const std::string own = ownSite();
    if (own.empty() || topSite.empty()) return {};
    // (a page of its own site with another site's around it: no SameSite cookies)
    const bool across = kind == Requester::Site && cookieInitiator == Sec::kOpaqueInitiator;
    return topSite + " " + own + (across ? " across" : "");
}

std::string FrameRecord::imagePartition() const {
    if (kind == Requester::BrowserPage) return "browser";
    if (kind == Requester::File) return Sec::withoutFragment(documentUrl);
    if (origin.opaque || topSite.empty()) return {};
    return topSite + " " + origin.serialize() + (cookieInitiator == Sec::kOpaqueInitiator ? " across" : "");
}

// ---------------------------------------------------------------------------
// FrameRegistry
// ---------------------------------------------------------------------------

FrameToken FrameRegistry::commit(FrameRecord record) {
    if (!settle(record)) {
        std::cerr << "[Security] no token for a document at \"" << record.documentUrl << "\"" << std::endl;
        return {};
    }
    std::lock_guard<std::mutex> lock(mutex_);
    uint64_t value = 0;
    do {
        // (without secure random numbers a token could be guessed: none is
        // given. OpenSSL's, as zepra::os is not on Windows and macOS yet.)
        if (RAND_bytes(reinterpret_cast<unsigned char*>(&value), sizeof(value)) != 1) return {};
    } while (value == 0 || issued_.count(value) != 0);
    issued_.insert(value);
    record.documentSeq = nextSeq_++;
    records_.emplace(value, std::move(record));
    return FrameToken::fromValue(value);
}

bool FrameRegistry::setDocumentUrl(FrameToken token, const std::string& url) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = records_.find(token.value());
    if (it == records_.end()) return false;
    FrameRecord& record = it->second;
    const bool http = Sec::isHttpScheme(record.documentUrl);
    if (record.kind != Requester::Site || !http) {
        if (Sec::withoutFragment(url) != Sec::withoutFragment(record.documentUrl)) return false;
    } else if (!Sec::sameOrigin(record.documentUrl, url) || !hostIsUnambiguous(url)) {
        return false;
    }
    record.documentUrl = url;
    return true;
}

void FrameRegistry::addFramePolicies(FrameToken token, const FramePolicy::ContentPolicies& policies) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = records_.find(token.value());
    if (it == records_.end()) return;
    FramePolicy::ContentPolicies& own = it->second.framePolicies;
    own.insert(own.end(), policies.begin(), policies.end());
}

void FrameRegistry::revoke(FrameToken token) {
    std::vector<std::function<void(FrameToken)>> listeners;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (records_.erase(token.value()) == 0) return;
        for (const auto& [id, listener] : listeners_) listeners.push_back(listener);
    }
    for (const auto& listener : listeners) listener(token);
}

uint64_t FrameRegistry::onRevoked(std::function<void(FrameToken)> listener) {
    std::lock_guard<std::mutex> lock(mutex_);
    listeners_.emplace(nextListener_, std::move(listener));
    return nextListener_++;
}

void FrameRegistry::dropListener(uint64_t listener) {
    std::lock_guard<std::mutex> lock(mutex_);
    listeners_.erase(listener);
}

std::optional<FrameRecord> FrameRegistry::lookup(FrameToken token) const {
    if (!token) return std::nullopt;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = records_.find(token.value());
    if (it == records_.end()) return std::nullopt;
    return it->second;
}

} // namespace ZepraBrowser::Broker
