// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file storage_view.hpp
 * @brief What the DevTools Storage tab shows: the page's localStorage and
 *        sessionStorage items and the cookies its host would be sent, as
 *        rows, with the filter the tab's search box applies. No drawing here
 *        (storage_panel.cpp draws it), so the rules are unit-tested.
 */
#pragma once

#include <string>
#include <vector>

namespace Zepra::WebCore { class StorageArea; }
namespace Zepra::Networking { struct Cookie; }

namespace ZepraBrowser::DevTools {

enum class StorageSection { Local, Session, Cookies };

/// One row of the Storage tab: an item (name, value) or a cookie
struct StorageEntry {
    std::string name;
    std::string value;
    // Cookies only
    std::string domain;
    std::string path;
    std::string expires;    ///< "Session", or the expiry in UTC ("2027-01-02 10:00:00 UTC")
    std::string sameSite;   ///< "None", "Lax" or "Strict"
    bool secure = false;
    bool httpOnly = false;
};

/// The items of a storage area in insertion order (none for a null area)
std::vector<StorageEntry> areaEntries(const Zepra::WebCore::StorageArea* area);

/// The host of an origin as storageOriginOf() gives it: "https://a.b:8080"
/// is "a.b", "https://[::1]" is "[::1]"; "" for file:// and opaque origins
std::string hostOfOrigin(const std::string& origin);

/// Whether a cookie stored for `cookieDomain` goes to `host` (RFC 6265
/// §5.1.3 domain-match): the same host, or a subdomain of a Domain= cookie
/// (stored with or without its leading dot). Case-insensitive.
bool cookieDomainMatches(const std::string& cookieDomain, const std::string& host);

/// The cookies of `all` that `host` is sent, sorted by name, then domain and path
std::vector<StorageEntry> cookieEntries(const std::vector<Zepra::Networking::Cookie>& all, const std::string& host);

/// "Session" for a cookie without an expiry, else its expiry in UTC
std::string formatCookieExpiry(const Zepra::Networking::Cookie& cookie);

/// Whether a row passes the tab's filter: a case-insensitive substring of
/// its name or value (an empty filter passes everything)
bool storageEntryMatches(const StorageEntry& entry, const std::string& filter);

} // namespace ZepraBrowser::DevTools
