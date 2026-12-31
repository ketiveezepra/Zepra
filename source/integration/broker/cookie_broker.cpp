// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file cookie_broker.cpp
 * @brief Cookies by frame token. See cookie_broker.hpp
 */

#include "broker/cookie_broker.hpp"

#include "cookie_manager.hpp"

#include <optional>

namespace ZepraBrowser::Broker {

namespace {

namespace Sec = ZepraBrowser::Security;

Zepra::Networking::CookieContext contextOf(const FrameRecord& record, bool script) {
    Zepra::Networking::CookieContext context;
    context.initiator = record.cookieInitiator;   // (never empty: see FrameRegistry::commit)
    context.script = script;
    return context;
}

// The URL whose cookies the document's scripts see, "" when it has none
std::string scriptCookieUrl(const FrameRecord& record) {
    return record.kind == Requester::Site && !record.origin.opaque ? record.rulesUrl() : std::string();
}

// The http(s) form of a handshake's URL when it may carry the user's cookies, else ""
std::string handshakeCookieUrl(const FrameRecord& record, const std::string& url, const std::string& credentials) {
    const std::string scheme = Sec::schemeOf(url);
    if (scheme != "ws" && scheme != "wss" && !Sec::isHttpScheme(url)) return {};
    if (!hostIsUnambiguous(url)) return {};
    const std::string rules = record.rulesUrl();
    if (!Sec::pageMayLoad(rules, url, Sec::RequestKind::Fetch) ||
        record.mixedContent(url, Sec::RequestKind::Fetch) != Sec::MixedContent::Allow) return {};
    const std::string twin = scheme == "ws" ? "http" + url.substr(2) : scheme == "wss" ? "https" + url.substr(3) : url;
    if (credentials == "include" || (credentials == "same-origin" && record.sameOriginAs(twin))) return twin;
    return {};
}

} // namespace

std::string CookieBroker::readForScript(FrameToken token) const {
    const std::optional<FrameRecord> record = frames_.lookup(token);
    if (!record) return {};
    const std::string url = scriptCookieUrl(*record);
    return url.empty() ? std::string() : jar_.getCookiesForUrl(url, contextOf(*record, true));
}

bool CookieBroker::writeFromScript(FrameToken token, const std::string& text) {
    const std::optional<FrameRecord> record = frames_.lookup(token);
    if (!record) return false;
    const std::string url = scriptCookieUrl(*record);
    return !url.empty() && jar_.setCookie(text, url, contextOf(*record, true));
}

std::string CookieBroker::headerForHandshake(FrameToken token, const std::string& url,
                                             const std::string& credentials) const {
    const std::optional<FrameRecord> record = frames_.lookup(token);
    if (!record) return {};
    const std::string cookieUrl = handshakeCookieUrl(*record, url, credentials);
    return cookieUrl.empty() ? std::string() : jar_.getCookiesForUrl(cookieUrl, contextOf(*record, false));
}

void CookieBroker::storeFromHandshake(FrameToken token, const std::string& url, const std::string& credentials,
                                      const std::vector<std::string>& setCookies) {
    const std::optional<FrameRecord> record = frames_.lookup(token);
    if (!record) return;
    const std::string cookieUrl = handshakeCookieUrl(*record, url, credentials);
    if (cookieUrl.empty()) return;
    for (const std::string& cookie : setCookies) jar_.setCookie(cookie, cookieUrl, contextOf(*record, false));
}

} // namespace ZepraBrowser::Broker
