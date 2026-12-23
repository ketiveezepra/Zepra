// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file favicons.hpp
 * @brief Site icons: finding them, decoding them, keeping them
 *
 * When a page commits, the browser hands in its <link rel=icon> elements
 * (from the DOM, or from the raw HTML of a page that loaded in a background
 * tab). The icon whose size is nearest 32px is fetched, else the origin's
 * /favicon.ico. PNG, JPEG and GIF are decoded with stb_image, SVG with the
 * browser's SVG rasterizer, ICO by reading its directory and decoding the
 * best entry (an embedded PNG, or a BMP/DIB at 1, 4, 8, 24 or 32 bits with
 * its AND mask).
 *
 * Every icon is scaled to 32x32 RGBA, kept in memory by host (lowercase,
 * without "www.") and written to <profile>/favicons/<host>.png, so the
 * bookmarks bar and the history rows show it on the next start before any
 * page of the site loads.
 *
 * Nothing here touches the GPU or the DOM: the browser turns the pixels
 * into textures (favicon_view.hpp) and supplies the network (Fetcher) and
 * its worker threads (Poster). Fetches and decoding run on those threads;
 * results are applied on the UI thread by pump().
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace ZepraBrowser::Favicons {

constexpr int kIconPx = 32;
/// The largest icon file read (network or disk)
constexpr size_t kMaxIconBytes = 1u << 20;
/// The largest image dimension decoded (anything bigger is refused unread)
constexpr int kMaxDecodeDimension = 2048;

/// Straight-alpha RGBA pixels
struct Image {
    int width = 0, height = 0;
    std::vector<uint8_t> rgba;
    bool empty() const { return width <= 0 || height <= 0 || rgba.size() != (size_t)width * height * 4; }
};

/// A <link> that may name an icon; `href` already resolved against the page
struct IconLink {
    std::string href;
    std::string rel;
    std::string sizes;
    std::string type;
};

// -- Choosing -------------------------------------------------------------------

/// The rel names a page icon: "icon", "shortcut icon", "apple-touch-icon",
/// "apple-touch-icon-precomposed" (case-insensitive tokens)
bool relIsIcon(const std::string& rel);

/// The largest square size in a sizes attribute ("16x16 32x32" gives 32;
/// "any" gives kAnySize), 0 when it names none
constexpr int kAnySize = 1 << 16;
int largestSize(const std::string& sizes);

/// The icon to fetch: among http(s) and data: links that are icons, the one
/// whose size is nearest `desiredPx` (from sizes, or 180 for apple-touch-icon
/// with none, or 16 for a plain icon with none), preferring a size at or
/// above it; SVG ("any" or image/svg+xml) counts as exact. "" when none.
std::string pickIconUrl(const std::vector<IconLink>& links, int desiredPx = kIconPx);

/// scheme://host[:port]/favicon.ico for an http(s) page, "" otherwise
std::string fallbackIconUrl(const std::string& pageUrl);

/// The key icons are kept under: the lowercase host without a leading
/// "www.", "" for anything but an http(s) URL
std::string hostKey(const std::string& url);

/// The <link> elements of an HTML document's head, read from its text up to
/// <body> (or the first 256 KiB). Attribute values are entity-decoded;
/// `href` is as written (the caller resolves it).
std::vector<IconLink> scanHtmlForIconLinks(const std::string& html);

// -- Decoding -------------------------------------------------------------------

struct IcoEntry {
    int width = 0, height = 0;   ///< 256 for a 0 in the directory
    int bitCount = 0;
    uint32_t size = 0, offset = 0;
    bool png = false;            ///< the entry's bytes are a PNG file
};

/// The entries of an ICO (or CUR) file, each checked to lie inside it.
/// False when it is not one, or has none that do.
bool parseIcoDirectory(const uint8_t* data, size_t len, std::vector<IcoEntry>& out);

/// The entry to use for `targetPx`: the smallest at least that big (more
/// colours first among equals), else the biggest; -1 for none
int chooseIcoEntry(const std::vector<IcoEntry>& entries, int targetPx);

/// An ICO entry's DIB (BITMAPINFOHEADER, the colour bitmap at twice the
/// height with the AND mask after it), at 1, 4, 8, 24 or 32 bits per pixel
bool decodeDib(const uint8_t* data, size_t len, Image& out);

/// The best entry of an ICO file for `targetPx`, at its own size
bool decodeIco(const uint8_t* data, size_t len, int targetPx, Image& out);

/// Any supported icon file (sniffed from its bytes; `contentType` only
/// decides for SVG), scaled to targetPx x targetPx (aspect kept, centred)
bool decodeIcon(const std::string& bytes, const std::string& contentType, int targetPx, Image& out);

/// `in` fitted into a px x px square: area-averaged down, bilinear up,
/// with alpha premultiplied while filtering
Image scaleToSquare(const Image& in, int px);

/// A PNG file of the image (8-bit RGBA, uncompressed deflate blocks)
std::string encodePng(const Image& image);

/// The file name an icon of `host` is stored under (host with anything
/// outside [a-z0-9.-] replaced, never starting with a dot) plus ".png"
std::string diskFileName(const std::string& host);

// -- The service ------------------------------------------------------------------

struct FetchResult {
    bool ok = false;           ///< a 2xx answer (or a decoded data: URL)
    std::string data;
    std::string contentType;
};

class Service {
public:
    /// Fetches `url` for the page `pageUrl` in tab `tabId`. Runs on a worker thread.
    using Fetcher = std::function<FetchResult(const std::string& url, const std::string& pageUrl, int tabId)>;
    /// Runs `job` on a worker thread (`url` is what it fetches)
    using Poster = std::function<void(const std::string& url, std::function<void()> job)>;
    using Clock = std::function<double()>;   ///< milliseconds, steady

    Service();

    /// `diskDir` empty: memory only
    void configure(Fetcher fetcher, Poster poster, const std::string& diskDir);
    void setClock(Clock clock) { clock_ = std::move(clock); }

    /// A page committed: fetch its icon unless the host's is fresh
    void onPageCommitted(const std::string& pageUrl, const std::vector<IconLink>& links, int tabId);

    /// The host's icon (32x32), loading the disk copy on the first ask; null
    /// while there is none. `version` changes whenever the pixels do.
    const Image* lookup(const std::string& host, uint64_t* version = nullptr);

    /// Applies finished fetches (UI thread). True when an icon changed.
    bool pump();

    /// A fetch is on its way for the host
    bool fetching(const std::string& host) const;

    size_t entryCount() const { return entries_.size(); }

    static constexpr size_t kMaxEntries = 512;
    static constexpr double kRefreshMs = 6.0 * 3600 * 1000;     ///< a fetched icon is fresh this long
    static constexpr double kRetryFailedMs = 3600.0 * 1000;     ///< a failed URL is not asked again sooner
    static constexpr double kMinIntervalMs = 30.0 * 1000;       ///< per host, between fetches

private:
    struct Entry {
        Image image;
        uint64_t version = 0;
        std::string sourceUrl;       ///< what the image came from ("" from disk)
        std::string failedUrl;
        double fetchedAtMs = -1e18;
        double failedAtMs = -1e18;
        double attemptAtMs = -1e18;
        bool fetching = false;
        uint64_t lastUse = 0;
    };
    struct Done {
        std::string host, url;
        bool ok = false;
        Image image;
    };
    struct Inbox {
        std::mutex mutex;
        std::vector<Done> done;
    };

    Entry& entry(const std::string& host);
    void loadFromDisk(const std::string& host, Entry& e);
    void evictIfNeeded();

    Fetcher fetcher_;
    Poster poster_;
    std::string diskDir_;
    Clock clock_;
    std::shared_ptr<Inbox> inbox_;
    std::unordered_map<std::string, Entry> entries_;
    uint64_t useClock_ = 0;
    uint64_t nextVersion_ = 1;
};

/// The browser's one service
Service& service();

} // namespace ZepraBrowser::Favicons
