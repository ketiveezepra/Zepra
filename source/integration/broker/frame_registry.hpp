// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file frame_registry.hpp
 * @brief Which documents are shown, and who each of them is
 *
 * The browser registers every document it commits and gives the page an opaque
 * token for it. A request or cookie access names that token and nothing else:
 * the document's URL, origin and site for cookies are looked up here, never
 * taken from the page. A token nobody handed out, or whose document is gone,
 * is refused; an empty identity never means "trusted".
 */

#pragma once

#include "frame_policy.hpp"
#include "security_policy.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ZepraBrowser::Broker {

/// Names one document. A random 64-bit value: it says nothing about any other
/// token. The default one (0) names none.
class FrameToken {
public:
    constexpr FrameToken() = default;
    /// The token a page sent (any value: lookup() judges it)
    static constexpr FrameToken fromValue(uint64_t value) { return FrameToken(value); }
    constexpr uint64_t value() const { return value_; }
    constexpr explicit operator bool() const { return value_ != 0; }
    friend constexpr bool operator==(FrameToken, FrameToken) = default;

private:
    constexpr explicit FrameToken(uint64_t value) : value_(value) {}
    uint64_t value_ = 0;
};

/// Who asks for something
enum class Requester {
    User,          ///< typed address, bookmark, reload: never a document, so it has no token
    BrowserPage,   ///< one of the browser's own pages (zepra:)
    Site,          ///< a document from the web, or one with an opaque origin
    File,          ///< a local file
};

struct FrameRecord {
    Requester kind = Requester::Site;
    int pageId = -1;            ///< the tab's or frame's id in the browser
    int tabId = -1;             ///< the tab it is in (its mixed content shows in the lock)
    /// The URL that what it may load goes by and relative URLs resolve
    /// against. For about:blank and srcdoc the one they inherit from the page around.
    std::string documentUrl;
    Security::Origin origin;    ///< opaque for a sandboxed frame, data:, a file, an error page
    /// Sandboxed without allow-same-origin, or an error page. (`origin` does not
    /// say it of a local file and a browser page, whose own is lost with it.)
    bool opaqueOrigin = false;
    /// The site for cookies: the page's URL, or Security::kOpaqueInitiator
    /// when a page of another site is around it
    std::string cookieInitiator;
    /// A local file's only: the folder (a file: URL that ends in "/") whose
    /// scripts it may run. With one it may also show pictures, media, fonts and
    /// style sheets from anywhere on the disk, but never read a file. Empty: no
    /// file but its own. Only the browser grants it.
    std::string localFolder;
    /// What localFolder is on the disk, after symbolic links, and the folder
    /// the document's own file is really in (file: URLs that end in "/", as
    /// TransportResponse::url writes them). What runs has to be in one of
    /// them, wherever the path that names it seems to be. Empty: localFolder.
    std::vector<std::string> realFolders;
    /// siteOf() the tab's page. commit() knows it for the tab's own document;
    /// a frame's has it from the page around (setAround). Empty: that page has
    /// none (data:, about:blank), or nobody said; then nothing is cached.
    std::string topSite;
    /// setAround() said what is around the frame
    bool aroundKnown = false;
    /// It or a page around it came over https: what it asks for over http is mixed content
    bool insideSecurePage = false;
    /// Its Content-Security-Policy about frames, that of its <meta> elements too
    FramePolicy::ContentPolicies framePolicies;
    /// The origins of the pages around it, the next one's first ("null": opaque)
    std::vector<std::string> ancestorOrigins;
    uint64_t documentSeq = 0;   ///< set by commit(): later documents have higher numbers

    /// The record of a document at `url`. `opaqueOrigin`: sandboxed without allow-same-origin
    static FrameRecord forDocument(int pageId, int tabId, const std::string& url, bool opaqueOrigin,
                                   const std::string& cookieInitiator);

    /// For a frame: takes over from the page around it what holds for what is
    /// in it. Without it the frame is taken to be in a secure page of no known site.
    void setAround(const FrameRecord& around);

    /// The folder of a local document as localFolder has it; "" for other
    /// URLs and for one right at the root of the disk
    static std::string folderOf(const std::string& url);

    /// Same origin as `url`; an opaque origin is the same as none
    bool sameOriginAs(const std::string& url) const;
    /// What the scheme gate and mixed content go by, also for a document
    /// whose URL has no host but that inherited an origin
    std::string rulesUrl() const;
    /// Whose requests these are for Origin and Referer: kOpaqueInitiator for an opaque origin
    std::string initiatorUrl() const;
    /// Its origin as an Origin header says it: "null" for an opaque one, a
    /// local file and a browser page, whose origin means nothing to a server
    std::string requestOrigin() const;
    /// Whether `target` is mixed content for the document, by the pages around it too
    Security::MixedContent mixedContent(const std::string& target, Security::RequestKind kind) const;
    /// The part of the HTTP cache its requests use: another site's page never
    /// gets an answer that came with cookies its own request would not have
    /// carried. "" for an opaque origin, which shares with no other document:
    /// nothing is cached for it.
    std::string cachePartition() const;
    /// Which documents it shares decoded pictures with: those of its origin
    /// with the same site around them. "" when with no other one.
    std::string imagePartition() const;
    /// The ancestorOrigins of a document in one of its frames
    std::vector<std::string> frameAncestors() const;
    /// siteOf() the document, "" for an opaque origin
    std::string ownSite() const;
};

/// The site of a URL as the cache tells them apart: "https://a.test" for all
/// of a.test's hosts, "file:" and the like for other schemes, "" for none
std::string siteOf(const std::string& url);

/// cachePartition() of the document that a navigation to `url` ends in, a
/// tab's or that of a frame with only its own site around it
std::string documentCachePartition(const std::string& url);

/// Whether the policy (origins) and the network and cookie code read the same
/// host out of an http(s) or ws(s) URL. One they read differently is never used.
bool hostIsUnambiguous(const std::string& url);

/// The one form of a URL that is judged and then sent: its host in ASCII,
/// without userinfo and fragment
std::string settledUrl(const std::string& resolved);

/// Safe to call from any thread.
class FrameRegistry {
public:
    FrameRegistry() = default;
    FrameRegistry(const FrameRegistry&) = delete;
    FrameRegistry& operator=(const FrameRegistry&) = delete;

    /// Registers a document the browser commits. The zero token when the
    /// record makes no sense (a site's with a zepra: URL, an origin that is not
    /// its URL's, no URL) or the system has no secure random numbers.
    FrameToken commit(FrameRecord record);

    /// The document is the same one at another URL: a fragment, or
    /// history.pushState(). False, and nothing changes, when it may not be
    /// there: another origin, or for a local file or a browser page anything
    /// but a fragment. (One without a URL of its own keeps the one it inherited.)
    bool setDocumentUrl(FrameToken token, const std::string& url);

    /// The document has these policies besides those it was registered with (a
    /// <meta> was found). It never loses one.
    void addFramePolicies(FrameToken token, const FramePolicy::ContentPolicies& policies);

    /// The document is gone; its token is refused from now on, and never handed out again
    void revoke(FrameToken token);

    /// Called with every token that was revoked, once it is refused, on the
    /// thread that revoked it. Returns the listener's number for dropListener().
    uint64_t onRevoked(std::function<void(FrameToken)> listener);
    void dropListener(uint64_t listener);

    /// A copy of the document's record, or nothing for an unknown or revoked token
    std::optional<FrameRecord> lookup(FrameToken token) const;

private:
    mutable std::mutex mutex_;
    std::unordered_map<uint64_t, FrameRecord> records_;
    std::unordered_set<uint64_t> issued_;   // every token ever handed out
    uint64_t nextSeq_ = 1;
    std::map<uint64_t, std::function<void(FrameToken)>> listeners_;   // in the order they came
    uint64_t nextListener_ = 1;
};

} // namespace ZepraBrowser::Broker
