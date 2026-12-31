// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// The browser's download engine. A download runs on its own thread and asks
// the server for the file in ranges (2 MiB at a time) so it can show
// progress and stop between ranges; the one answer of a server that ignores
// Range is written to disk as it arrives. With more than one connection (the "fast
// downloads" setting) the ranges after the first are fetched by several
// threads at once, each writing its pieces at their place in the file, the
// way download accelerators work; a server without ranges still gets one. The file is written as "<name>.part" and renamed
// when it is complete. The fetch itself is a function the browser supplies
// (its HTTP client), so the engine can be tested without a network.
#pragma once

#include <cstdint>
#include <ctime>
#include <functional>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace ZepraBrowser::Downloads {

// ---------------------------------------------------------------------------
// Deciding what is a download, and what to call it
// ---------------------------------------------------------------------------

/// The filename a Content-Disposition header gives (filename*=UTF-8''… wins
/// over filename="…"), or "" when it names none
std::string filenameFromContentDisposition(const std::string& header);

/// Whether the header asks for the response to be saved (attachment)
bool isAttachment(const std::string& contentDisposition);

/// The last path segment of a URL, percent-decoded, or "" ("https://a.b/" has none)
std::string filenameFromUrl(const std::string& url);

/// A name safe to create in a folder: no slashes, control characters or
/// leading dots; "download" when nothing is left
std::string sanitizeFilename(const std::string& name);

/// The extension a MIME type usually has (".pdf" for application/pdf), or ""
std::string extensionForMimeType(const std::string& mimeType);

/// The name to save a response as: Content-Disposition, else the URL, with an
/// extension from the MIME type when the name has none. `linkName`, what the
/// download attribute of the link says, comes before the URL.
std::string suggestedFilename(const std::string& url, const std::string& contentDisposition,
                              const std::string& mimeType, const std::string& linkName = "");

/// A path in dir that does not exist yet: "a.zip", then "a (1).zip", "a (2).zip"…
std::string uniquePath(const std::string& dir, const std::string& filename);

/// Whether the browser can show this MIME type itself (HTML, text, images, …)
bool isRenderableMimeType(const std::string& mimeType);

/// Whether a navigation's response is a file to save rather than a page to show
bool isDownloadResponse(const std::string& mimeType, const std::string& contentDisposition);

/// Whether a URL's path ends in an extension that is always a download
/// (.zip, .exe, .iso, .mp4, …): those go straight to the download engine
bool hasDownloadExtension(const std::string& url);

/// Whether a file of this name can run code when opened: programs,
/// installers, scripts and launchers (.exe .msi .dmg .pkg .deb .rpm
/// .appimage .sh .bat .jar .desktop .command, ...). Such a download stays
/// "<name>.part" until the user keeps it, and opening it asks first.
bool isDangerousFile(const std::string& filename);

/// "1.4 MB", "820 KB", "12 B"
std::string formatBytes(int64_t bytes);

// ---------------------------------------------------------------------------
// The engine
// ---------------------------------------------------------------------------

/// One range request's answer
struct RangeResponse {
    int status = 0;                 // 0: the request failed (see error)
    std::string error;
    std::string contentType;
    std::string contentDisposition;
    std::string contentRange;       // "bytes 0-2097151/73400320"
    std::string finalUrl;
    std::string body;
};

/// What a fetcher asks while a request runs, on the request's thread. Each may be empty.
struct Receiver {
    /// Now and then, also while nothing arrives: false gives the request up
    std::function<bool()> wanted;
    /// The answer is the whole file, not the range asked for: its head (no
    /// body) and its length, -1 when unknown. The body then goes to write()
    /// and not into the answer; false gives the request up.
    std::function<bool(const RangeResponse& head, int64_t length)> wholeFile;
    std::function<bool(const char* data, size_t size)> write;
};

/// Fetches url; with from >= 0 it asks for bytes from..to (to inclusive).
/// Made from a function of (url, from, to, receiver), or of (url, from, to)
/// when it has its answers in memory anyway.
class RangeFetcher {
public:
    RangeFetcher() = default;
    template <typename F>
        requires(!std::is_same_v<std::decay_t<F>, RangeFetcher> &&
                 (std::is_invocable_r_v<RangeResponse, F&, const std::string&, int64_t, int64_t> ||
                  std::is_invocable_r_v<RangeResponse, F&, const std::string&, int64_t, int64_t, const Receiver&>))
    RangeFetcher(F fetch) {
        if constexpr (std::is_invocable_r_v<RangeResponse, F&, const std::string&, int64_t, int64_t, const Receiver&>) {
            fetch_ = std::move(fetch);
        } else {
            fetch_ = [fetch = std::move(fetch)](const std::string& url, int64_t from, int64_t to,
                                                const Receiver&) mutable { return fetch(url, from, to); };
        }
    }
    explicit operator bool() const { return (bool)fetch_; }
    RangeResponse operator()(const std::string& url, int64_t from, int64_t to, const Receiver& receiver = {}) const {
        return fetch_(url, from, to, receiver);
    }

private:
    std::function<RangeResponse(const std::string&, int64_t, int64_t, const Receiver&)> fetch_;
};

enum class State { Starting, InProgress, Completed, Failed, Cancelled };

struct Info {
    int id = 0;
    std::string url;
    std::string filename;
    std::string path;               // where the file is (or will be once complete)
    std::string mimeType;
    State state = State::Starting;
    int64_t received = 0;
    int64_t total = -1;             // -1: unknown
    double bytesPerSecond = 0;
    int connections = 1;            // how many fetch the file at once
    std::string error;
    std::time_t started = 0;
    std::time_t finished = 0;
    /// A dangerous file (isDangerousFile) that is complete but still
    /// "<path>.part": keep() gives it its name, discard() deletes it
    bool awaitingKeep = false;

    bool active() const { return state == State::Starting || state == State::InProgress; }
    /// 0..1, or -1 while the size is unknown
    double progress() const;
};

/// Parses "bytes 0-99/1234" into first, last and total (total -1 for "*")
bool parseContentRange(const std::string& header, int64_t& first, int64_t& last, int64_t& total);

class Manager {
public:
    static constexpr int64_t kChunkSize = 2 * 1024 * 1024;

    Manager();
    ~Manager();

    void setFetcher(RangeFetcher fetcher);
    /// Where the finished list is kept between runs ("" keeps it in memory)
    void setHistoryPath(const std::string& path);
    void setDownloadDir(const std::string& dir);
    std::string downloadDir() const;
    /// Connections each new download may use (1: one after another, the default)
    void setConnections(int connections);
    int connections() const;

    /// Starts downloading url into the download folder; filename "" picks one
    /// from the server's answer, or `linkName` when that has none and is of
    /// the URL's origin. Returns the download's id.
    int start(const std::string& url, const std::string& filename = "", const std::string& linkName = "");

    /// Saves a response the browser already has (a navigation that turned out
    /// to be a file). Returns the download's id.
    int saveResponse(const std::string& url, const std::string& mimeType, const std::string& contentDisposition,
                     std::string body, const std::string& linkName = "");

    void cancel(int id);
    /// A completed dangerous download the user keeps: the .part file takes
    /// its name (another name when that one was taken meanwhile). False when
    /// the download does not wait for that or the file cannot be renamed.
    bool keep(int id);
    /// ...or does not keep: the .part file is deleted and the download cancelled
    void discard(int id);
    /// Removes a finished download from the list (the file stays)
    void remove(int id);
    /// Removes every finished download from the list
    void clearFinished();

    std::vector<Info> list() const;   // newest first
    bool hasActive() const;
    /// Changes each time a download's state or progress changes (the UI redraws on it)
    uint64_t version() const;

    /// Blocks until no download is running or the time runs out (tests)
    bool waitIdle(int timeoutMs) const;

    struct Impl;   // shared with the download threads

private:
    std::shared_ptr<Impl> impl_;
};

}  // namespace ZepraBrowser::Downloads
