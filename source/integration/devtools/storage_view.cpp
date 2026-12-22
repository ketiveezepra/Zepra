// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file storage_view.cpp
 * @brief Rows of the DevTools Storage tab (see storage_view.hpp)
 */

#include "storage_view.hpp"

#include "networking/cookie_manager.hpp"
#include "scripting/web_storage.hpp"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <tuple>

namespace ZepraBrowser::DevTools {

namespace {

std::string lowered(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

const char* sameSiteName(Zepra::Networking::SameSite s) {
    switch (s) {
        case Zepra::Networking::SameSite::None: return "None";
        case Zepra::Networking::SameSite::Strict: return "Strict";
        case Zepra::Networking::SameSite::Lax: break;
    }
    return "Lax";
}

} // namespace

std::vector<StorageEntry> areaEntries(const Zepra::WebCore::StorageArea* area) {
    std::vector<StorageEntry> out;
    if (!area) return out;
    for (size_t i = 0; i < area->length(); i++) {
        auto key = area->key(i);
        if (!key) continue;
        StorageEntry e;
        e.name = *key;
        e.value = area->getItem(*key).value_or("");
        out.push_back(std::move(e));
    }
    return out;
}

std::string hostOfOrigin(const std::string& origin) {
    size_t start = origin.find("://");
    if (start == std::string::npos) return "";
    start += 3;
    std::string authority = origin.substr(start);
    if (authority.empty()) return "";   // file://
    if (authority.front() == '[') {     // an IPv6 literal keeps its brackets
        size_t close = authority.find(']');
        return close == std::string::npos ? authority : authority.substr(0, close + 1);
    }
    return authority.substr(0, authority.find(':'));
}

bool cookieDomainMatches(const std::string& cookieDomain, const std::string& host) {
    if (cookieDomain.empty() || host.empty()) return false;
    std::string d = lowered(cookieDomain), h = lowered(host);
    if (d.front() == '.') d.erase(0, 1);
    if (d.empty()) return false;
    if (h == d) return true;
    return h.size() > d.size() && h.compare(h.size() - d.size(), d.size(), d) == 0 &&
           h[h.size() - d.size() - 1] == '.';
}

std::string formatCookieExpiry(const Zepra::Networking::Cookie& cookie) {
    if (!cookie.persistent) return "Session";
    std::time_t t = std::chrono::system_clock::to_time_t(cookie.expires);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[40];
    std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S UTC", &tm);
    return buf;
}

std::vector<StorageEntry> cookieEntries(const std::vector<Zepra::Networking::Cookie>& all, const std::string& host) {
    std::vector<StorageEntry> out;
    for (const auto& c : all) {
        if (!cookieDomainMatches(c.domain, host) || (c.hostOnly && c.domain != lowered(host))) continue;
        StorageEntry e;
        e.name = c.name;
        e.value = c.value;
        e.domain = c.domain;
        e.path = c.path;
        e.expires = formatCookieExpiry(c);
        e.sameSite = sameSiteName(c.sameSite);
        e.secure = c.secure;
        e.httpOnly = c.httpOnly;
        out.push_back(std::move(e));
    }
    std::sort(out.begin(), out.end(), [](const StorageEntry& a, const StorageEntry& b) {
        return std::tie(a.name, a.domain, a.path) < std::tie(b.name, b.domain, b.path);
    });
    return out;
}

bool storageEntryMatches(const StorageEntry& entry, const std::string& filter) {
    if (filter.empty()) return true;
    std::string f = lowered(filter);
    return lowered(entry.name).find(f) != std::string::npos || lowered(entry.value).find(f) != std::string::npos;
}

} // namespace ZepraBrowser::DevTools
