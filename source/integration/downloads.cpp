// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#include "downloads.hpp"
#include "security_policy.hpp"
#include "user_data.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>

#if defined(__APPLE__)
#include <sys/xattr.h>
#endif

namespace fs = std::filesystem;

namespace ZepraBrowser::Downloads {

static std::string lower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

static std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

static std::string percentDecode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && std::isxdigit((unsigned char)s[i + 1]) &&
            std::isxdigit((unsigned char)s[i + 2])) {
            out += (char)std::stoi(s.substr(i + 1, 2), nullptr, 16);
            i += 2;
        } else {
            out += s[i];
        }
    }
    return out;
}

/// The MIME type without parameters, lower case ("text/html; charset=utf-8" -> "text/html")
static std::string essence(const std::string& mimeType) {
    return lower(trim(mimeType.substr(0, mimeType.find(';'))));
}

// ---------------------------------------------------------------------------
// Names
// ---------------------------------------------------------------------------

std::string filenameFromContentDisposition(const std::string& header) {
    std::string plain, extended;
    // Parameters are separated by ';' outside quotes
    std::vector<std::string> params;
    std::string current;
    bool quoted = false;
    for (size_t i = 0; i < header.size(); ++i) {
        char c = header[i];
        if (c == '"') quoted = !quoted;
        if (c == '\\' && quoted && i + 1 < header.size()) {
            current += c;
            current += header[++i];
            continue;
        }
        if (c == ';' && !quoted) {
            params.push_back(current);
            current.clear();
        } else {
            current += c;
        }
    }
    params.push_back(current);
    for (const std::string& raw : params) {
        std::string param = trim(raw);
        size_t eq = param.find('=');
        if (eq == std::string::npos) continue;
        std::string name = lower(trim(param.substr(0, eq)));
        std::string value = trim(param.substr(eq + 1));
        if (name == "filename*") {
            // charset'language'percent-encoded
            size_t q1 = value.find('\'');
            size_t q2 = q1 == std::string::npos ? std::string::npos : value.find('\'', q1 + 1);
            extended = percentDecode(q2 == std::string::npos ? value : value.substr(q2 + 1));
        } else if (name == "filename") {
            if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
                std::string unq;
                for (size_t i = 1; i + 1 < value.size(); ++i) {
                    if (value[i] == '\\' && i + 2 < value.size()) ++i;
                    unq += value[i];
                }
                value = unq;
            }
            plain = value;
        }
    }
    return !extended.empty() ? extended : plain;
}

bool isAttachment(const std::string& contentDisposition) {
    std::string type = lower(trim(contentDisposition.substr(0, contentDisposition.find(';'))));
    return type == "attachment";
}

std::string filenameFromUrl(const std::string& url) {
    std::string path = url.substr(0, url.find_first_of("?#"));
    size_t scheme = path.find("://");
    size_t pathStart = scheme == std::string::npos ? 0 : path.find('/', scheme + 3);
    if (pathStart == std::string::npos) return "";
    size_t slash = path.find_last_of('/');
    if (slash == std::string::npos || slash < pathStart) return "";
    return percentDecode(path.substr(slash + 1));
}

std::string sanitizeFilename(const std::string& name) {
    std::string out;
    for (unsigned char c : name) {
        if (c < 0x20 || c == 0x7F || c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' ||
            c == '<' || c == '>' || c == '|') {
            out += '_';
        } else {
            out += (char)c;
        }
    }
    out = trim(out);
    while (!out.empty() && (out.front() == '.' || out.front() == ' ')) out.erase(out.begin());
    while (!out.empty() && (out.back() == '.' || out.back() == ' ')) out.pop_back();
    if (out.size() > 200) {
        size_t dot = out.rfind('.');
        std::string ext = (dot != std::string::npos && out.size() - dot <= 12) ? out.substr(dot) : "";
        out = out.substr(0, 200 - ext.size()) + ext;
    }
    return out.empty() ? "download" : out;
}

std::string extensionForMimeType(const std::string& mimeType) {
    static const std::unordered_map<std::string, std::string> map = {
        {"application/pdf", ".pdf"},       {"application/zip", ".zip"},
        {"application/gzip", ".gz"},       {"application/x-gzip", ".gz"},
        {"application/x-tar", ".tar"},     {"application/x-xz", ".xz"},
        {"application/x-bzip2", ".bz2"},   {"application/x-7z-compressed", ".7z"},
        {"application/vnd.rar", ".rar"},   {"application/x-rar-compressed", ".rar"},
        {"application/json", ".json"},     {"application/xml", ".xml"},
        {"application/vnd.debian.binary-package", ".deb"},
        {"application/x-rpm", ".rpm"},     {"application/x-iso9660-image", ".iso"},
        {"application/x-msdownload", ".exe"}, {"application/vnd.microsoft.portable-executable", ".exe"},
        {"application/x-apple-diskimage", ".dmg"},
        {"application/msword", ".doc"},
        {"application/vnd.openxmlformats-officedocument.wordprocessingml.document", ".docx"},
        {"application/vnd.ms-excel", ".xls"},
        {"application/vnd.openxmlformats-officedocument.spreadsheetml.sheet", ".xlsx"},
        {"application/vnd.openxmlformats-officedocument.presentationml.presentation", ".pptx"},
        {"text/plain", ".txt"},            {"text/html", ".html"},
        {"text/csv", ".csv"},              {"text/css", ".css"},
        {"image/png", ".png"},             {"image/jpeg", ".jpg"},
        {"image/gif", ".gif"},             {"image/webp", ".webp"},
        {"image/svg+xml", ".svg"},         {"audio/mpeg", ".mp3"},
        {"audio/ogg", ".ogg"},             {"audio/wav", ".wav"},
        {"video/mp4", ".mp4"},             {"video/webm", ".webm"},
        {"video/x-matroska", ".mkv"},      {"font/woff2", ".woff2"},
    };
    auto it = map.find(essence(mimeType));
    return it == map.end() ? "" : it->second;
}

std::string suggestedFilename(const std::string& url, const std::string& contentDisposition,
                              const std::string& mimeType, const std::string& linkName) {
    std::string name = filenameFromContentDisposition(contentDisposition);
    if (name.empty() && !linkName.empty()) {
        // (a path in it is no folder: "a/b" becomes "a_b")
        name = sanitizeFilename(linkName);
    } else if (name.empty() && url.compare(0, 5, "data:") != 0) {
        name = filenameFromUrl(url);
    }
    // Only the last segment of a name that carries a path
    if (size_t slash = name.find_last_of("/\\"); slash != std::string::npos) name = name.substr(slash + 1);
    name = sanitizeFilename(name);
    if (name.find('.') == std::string::npos) name += extensionForMimeType(mimeType);
    return name;
}

std::string uniquePath(const std::string& dir, const std::string& filename) {
    std::error_code ec;
    fs::path base(dir);
    fs::path first = base / filename;
    auto taken = [&](const fs::path& p) {
        return fs::exists(p, ec) || fs::exists(p.string() + ".part", ec);
    };
    if (!taken(first)) return first.string();
    // "archive.tar.gz" keeps ".tar.gz" together
    std::string stem = filename, ext;
    size_t dot = filename.find('.', 1);
    if (dot != std::string::npos) {
        stem = filename.substr(0, dot);
        ext = filename.substr(dot);
    }
    for (int n = 1; n < 10000; ++n) {
        fs::path candidate = base / (stem + " (" + std::to_string(n) + ")" + ext);
        if (!taken(candidate)) return candidate.string();
    }
    return (base / (stem + " (" + std::to_string(std::time(nullptr)) + ")" + ext)).string();
}

bool isRenderableMimeType(const std::string& mimeType) {
    std::string type = essence(mimeType);
    if (type.empty()) return true;   // unknown: let the page loader sniff it
    if (type.rfind("text/", 0) == 0 || type.rfind("image/", 0) == 0) return true;
    static const char* shown[] = {
        "application/xhtml+xml", "application/xml", "application/json", "application/javascript",
        "application/x-javascript", "application/ecmascript", "application/pdf", "application/rss+xml",
        "application/atom+xml", "application/ld+json", "application/manifest+json",
    };
    for (const char* s : shown) {
        if (type == s) return true;
    }
    return false;
}

bool isDownloadResponse(const std::string& mimeType, const std::string& contentDisposition) {
    if (isAttachment(contentDisposition)) return true;
    return !isRenderableMimeType(mimeType);
}

bool hasDownloadExtension(const std::string& url) {
    std::string name = lower(filenameFromUrl(url));
    static const char* exts[] = {
        ".zip", ".7z", ".rar", ".tar", ".gz", ".tgz", ".xz", ".bz2", ".zst", ".exe", ".msi", ".dmg", ".pkg",
        ".deb", ".rpm", ".apk", ".appimage", ".iso", ".img", ".bin", ".mp4", ".mkv", ".webm", ".avi", ".mov",
        ".mp3", ".flac", ".wav", ".ogg", ".m4a", ".docx", ".xlsx", ".pptx", ".odt", ".ods", ".torrent",
    };
    for (const char* ext : exts) {
        size_t n = std::char_traits<char>::length(ext);
        if (name.size() > n && name.compare(name.size() - n, n, ext) == 0) return true;
    }
    return false;
}

bool isDangerousFile(const std::string& filename) {
    std::string name = lower(filename);
    while (!name.empty() && (name.back() == '.' || name.back() == ' ')) name.pop_back();   // "setup.exe."
    static const char* exts[] = {
        ".exe", ".msi", ".msix", ".com", ".scr", ".bat", ".cmd", ".ps1", ".vbs", ".js", ".jse", ".wsf", ".hta",
        ".lnk", ".reg", ".dmg", ".pkg", ".mpkg", ".app", ".command", ".deb", ".rpm", ".appimage", ".flatpak",
        ".flatpakref", ".snap", ".run", ".sh", ".bash", ".zsh", ".csh", ".ksh", ".py", ".pl", ".rb", ".jar",
        ".desktop", ".apk",
    };
    for (const char* ext : exts) {
        size_t n = std::char_traits<char>::length(ext);
        if (name.size() > n && name.compare(name.size() - n, n, ext) == 0) return true;
    }
    return false;
}

#if defined(__APPLE__)
// Gatekeeper checks a file marked as downloaded before it first opens
static void markQuarantined(const std::string& path, const std::string& url) {
    std::string value = "0081;" + std::to_string((long long)std::time(nullptr)) + ";ZepraBrowser;";
    (void)url;
    setxattr(path.c_str(), "com.apple.quarantine", value.data(), value.size(), 0, 0);
}
#else
static void markQuarantined(const std::string&, const std::string&) {}
#endif

std::string formatBytes(int64_t bytes) {
    if (bytes < 0) return "?";
    char buf[32];
    if (bytes < 1024) {
        std::snprintf(buf, sizeof buf, "%lld B", (long long)bytes);
    } else if (bytes < 1024 * 1024) {
        std::snprintf(buf, sizeof buf, "%.0f KB", bytes / 1024.0);
    } else if (bytes < 1024LL * 1024 * 1024) {
        std::snprintf(buf, sizeof buf, "%.1f MB", bytes / (1024.0 * 1024.0));
    } else {
        std::snprintf(buf, sizeof buf, "%.2f GB", bytes / (1024.0 * 1024.0 * 1024.0));
    }
    return buf;
}

bool parseContentRange(const std::string& header, int64_t& first, int64_t& last, int64_t& total) {
    std::string h = trim(header);
    if (lower(h).rfind("bytes", 0) != 0) return false;
    h = trim(h.substr(5));
    size_t dash = h.find('-'), slash = h.find('/');
    if (dash == std::string::npos || slash == std::string::npos || dash > slash) return false;
    try {
        first = std::stoll(h.substr(0, dash));
        last = std::stoll(h.substr(dash + 1, slash - dash - 1));
        std::string t = trim(h.substr(slash + 1));
        total = t == "*" ? -1 : std::stoll(t);
    } catch (...) {
        return false;
    }
    return first >= 0 && last >= first;
}

double Info::progress() const {
    if (state == State::Completed) return 1.0;
    if (total <= 0) return -1.0;
    return std::min(1.0, (double)received / (double)total);
}

// ---------------------------------------------------------------------------
// The engine
// ---------------------------------------------------------------------------

struct Manager::Impl {
    mutable std::mutex mutex;
    mutable std::condition_variable changed;
    std::vector<Info> items;                       // oldest first
    std::unordered_map<int, std::shared_ptr<std::atomic<bool>>> cancelFlags;
    RangeFetcher fetcher;
    std::string historyPath;
    std::string dir;
    int nextId = 1;
    int connections = 1;
    std::atomic<uint64_t> version{1};
    int running = 0;

    Info* find(int id) {
        for (Info& i : items) {
            if (i.id == id) return &i;
        }
        return nullptr;
    }

    void bump() {
        version++;
        changed.notify_all();
    }

    // The finished downloads, one per line (caller holds the mutex)
    void saveHistoryLocked() const {
        if (historyPath.empty()) return;
        std::string out;
        int kept = 0;
        for (auto it = items.rbegin(); it != items.rend() && kept < 200; ++it) {
            if (it->active()) continue;
            const char* state = it->state == State::Completed ? (it->awaitingKeep ? "unconfirmed" : "completed")
                              : it->state == State::Cancelled ? "cancelled" : "failed";
            out = UserData::escapeField(it->url) + "\t" + UserData::escapeField(it->path) + "\t" +
                  UserData::escapeField(it->mimeType) + "\t" + state + "\t" + std::to_string(it->received) + "\t" +
                  std::to_string((long long)it->started) + "\t" + std::to_string((long long)it->finished) + "\t" +
                  UserData::escapeField(it->error) + "\n" + out;
            kept++;
        }
        UserData::writeFileAtomic(historyPath, out);
    }

    void loadHistoryLocked() {
        if (historyPath.empty()) return;
        std::ifstream in(historyPath);
        std::string line;
        while (std::getline(in, line)) {
            auto f = UserData::splitFields(line);
            if (f.size() < 7) continue;
            Info info;
            info.id = nextId++;
            info.url = f[0];
            info.path = f[1];
            info.filename = fs::path(f[1]).filename().string();
            info.mimeType = f[2];
            info.state = f[3] == "completed" || f[3] == "unconfirmed" ? State::Completed
                       : f[3] == "cancelled" ? State::Cancelled : State::Failed;
            // Kept as "<name>.part" until the user says (only while that file is still there)
            std::error_code ec;
            info.awaitingKeep = f[3] == "unconfirmed" && fs::exists(info.path + ".part", ec);
            if (f[3] == "unconfirmed" && !info.awaitingKeep) info.state = State::Cancelled;
            info.received = std::atoll(f[4].c_str());
            info.total = info.state == State::Completed ? info.received : -1;
            info.started = (std::time_t)std::atoll(f[5].c_str());
            info.finished = (std::time_t)std::atoll(f[6].c_str());
            if (f.size() > 7) info.error = f[7];
            items.push_back(std::move(info));
        }
    }

    void finish(int id, State state, const std::string& error) {
        std::lock_guard<std::mutex> lock(mutex);
        if (Info* info = find(id)) {
            info->state = state;
            info->error = error;
            info->finished = std::time(nullptr);
            info->bytesPerSecond = 0;
            if (state == State::Completed) info->total = info->received;
        }
        cancelFlags.erase(id);
        running--;
        saveHistoryLocked();
        bump();
    }
};

// Fetches the pieces of [from, total) on `connections` threads; each piece is
// written at its own offset of the (already full-size) part file. Returns ""
// or the first error.
static std::string fetchPiecesInParallel(const std::string& url, const std::string& partPath, int64_t from,
                                         int64_t total, int connections, const std::atomic<bool>& cancelled,
                                         const RangeFetcher& fetch, const std::function<void(int64_t)>& onBytes) {
    std::atomic<int64_t> next{from};
    std::atomic<bool> stop{false};
    std::mutex errorMutex;
    std::string error;
    auto setError = [&](const std::string& e) {
        std::lock_guard<std::mutex> lock(errorMutex);
        if (error.empty()) error = e;
        stop = true;
    };

    Receiver receiver;
    receiver.wanted = [&]() { return !stop.load() && !cancelled.load(); };
    auto worker = [&]() {
        std::fstream file(partPath, std::ios::binary | std::ios::in | std::ios::out);
        if (!file) return setError("Cannot write to " + partPath);
        while (!stop.load() && !cancelled.load()) {
            int64_t at = next.fetch_add(Manager::kChunkSize);
            if (at >= total) return;
            int64_t to = std::min(at + Manager::kChunkSize, total) - 1;
            std::string pieceError;
            bool done = false;
            // A dropped connection is retried: with many at once one fails now and then
            for (int attempt = 0; attempt < 3 && !done && !stop.load() && !cancelled.load(); attempt++) {
                RangeResponse part = fetch(url, at, to, receiver);
                int64_t a, b, t;
                if (part.status != 206) {
                    pieceError = part.status == 0 ? (part.error.empty() ? "Network error" : part.error)
                                                  : "Server answered " + std::to_string(part.status);
                    if (part.status >= 400 && part.status < 500) break;   // asking again will not help
                    continue;
                }
                if (!parseContentRange(part.contentRange, a, b, t) || a != at || b != to ||
                    (int64_t)part.body.size() != to - at + 1) {
                    pieceError = "Server sent the wrong part of the file";
                    continue;
                }
                file.seekp(at);
                file.write(part.body.data(), (std::streamsize)part.body.size());
                if (!file) return setError("Disk write failed");
                onBytes((int64_t)part.body.size());
                done = true;
            }
            if (!done && !cancelled.load()) return setError(pieceError.empty() ? "Download stopped" : pieceError);
        }
    };

    int64_t pieces = (total - from + Manager::kChunkSize - 1) / Manager::kChunkSize;
    int threads = (int)std::max<int64_t>(1, std::min<int64_t>(connections, pieces));
    std::vector<std::thread> pool;
    for (int i = 0; i < threads; i++) pool.emplace_back(worker);
    for (auto& t : pool) t.join();
    return error;
}

static void runDownload(std::shared_ptr<Manager::Impl> impl, int id, std::string url, std::string fixedName,
                        std::string linkName, std::shared_ptr<std::atomic<bool>> cancelled, RangeFetcher fetch, int connections) {
    using Clock = std::chrono::steady_clock;
    std::string dir;
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        dir = impl->dir;
    }
    if (!fetch) {
        impl->finish(id, State::Failed, "No network");
        return;
    }

    std::string path, partPath;
    std::ofstream out;
    int64_t received = 0, total = -1;
    const auto started = Clock::now();

    auto fail = [&](State state, const std::string& error) {
        out.close();
        std::error_code ec;
        if (!partPath.empty()) fs::remove(partPath, ec);
        impl->finish(id, state, error);
    };

    // Names the download after its first answer and opens its .part file
    std::string name;
    auto open = [&](const RangeResponse& answer, int pieces) -> bool {
        // The page's link names files of its own origin only: one
        // it was redirected to elsewhere is called what that server says
        if (!answer.finalUrl.empty() && !Security::sameOrigin(url, answer.finalUrl)) linkName.clear();
        name = fixedName.empty()
            ? suggestedFilename(answer.finalUrl.empty() ? url : answer.finalUrl, answer.contentDisposition, answer.contentType, linkName)
            : sanitizeFilename(fixedName);
        std::lock_guard<std::mutex> lock(impl->mutex);
        std::error_code ec;
        fs::create_directories(dir, ec);
        path = uniquePath(dir, name);
        partPath = path + ".part";
        out.open(partPath, std::ios::binary | std::ios::trunc);   // claims the name for uniquePath
        if (Info* info = impl->find(id)) {
            info->filename = fs::path(path).filename().string();
            info->path = path;
            info->mimeType = essence(answer.contentType);
            info->state = State::InProgress;
            info->total = total;
            info->connections = pieces;
        }
        impl->bump();
        return (bool)out;
    };
    auto showProgress = [&]() {
        double secs = std::chrono::duration<double>(Clock::now() - started).count();
        std::lock_guard<std::mutex> lock(impl->mutex);
        if (Info* info = impl->find(id)) {
            info->received = received;
            info->bytesPerSecond = secs > 0.05 ? received / secs : 0;
        }
        impl->bump();
    };

    // The first answer decides the name and whether the server takes ranges.
    // One without ranges sends the whole file: written as it arrives
    bool streamed = false;
    std::string diskError;
    Clock::time_point shown;
    Receiver receiver;
    receiver.wanted = [&]() { return !cancelled->load(); };
    Receiver firstReceiver = receiver;
    firstReceiver.wholeFile = [&](const RangeResponse& head, int64_t length) {
        streamed = true;
        total = length;
        if (!open(head, 1)) diskError = "Cannot write to " + dir;
        return diskError.empty();
    };
    firstReceiver.write = [&](const char* data, size_t size) {
        if (cancelled->load()) return false;
        out.write(data, (std::streamsize)size);
        if (!out) {
            diskError = "Disk write failed";
            return false;
        }
        received += (int64_t)size;
        if (Clock::now() - shown >= std::chrono::milliseconds(100)) {
            shown = Clock::now();
            showProgress();
        }
        return true;
    };
    RangeResponse first = fetch(url, 0, Manager::kChunkSize - 1, firstReceiver);
    if (first.status == 416) first = fetch(url, -1, -1, firstReceiver);   // an empty file has no byte 0
    if (cancelled->load()) return fail(State::Cancelled, "");
    if (!diskError.empty()) return fail(State::Failed, diskError);
    if (first.status == 0) return fail(State::Failed, first.error.empty() ? "Network error" : first.error);
    if (first.status >= 400) return fail(State::Failed, "Server answered " + std::to_string(first.status));

    bool ranged = false;
    if (!streamed && first.status == 206) {
        int64_t a, b, t;
        if (parseContentRange(first.contentRange, a, b, t) && a == 0) {
            ranged = true;
            total = t;
        }
    }
    if (!ranged && !streamed) total = (int64_t)first.body.size();   // the whole file came at once

    if (!streamed) {
        // As many as there are pieces left after the first, at most
        int64_t rest = ranged ? (total - (int64_t)first.body.size() + Manager::kChunkSize - 1) / Manager::kChunkSize : 0;
        if (!open(first, (int)std::max<int64_t>(1, std::min<int64_t>(connections, rest)))) {
            return fail(State::Failed, "Cannot write to " + dir);
        }
    }

    auto write = [&](const std::string& body) -> bool {
        out.write(body.data(), (std::streamsize)body.size());
        if (!out) return false;
        received += (int64_t)body.size();
        showProgress();
        return true;
    };

    if (streamed) showProgress();
    else if (!write(first.body)) return fail(State::Failed, "Disk write failed");

    // Fast downloads: the rest of the file over several connections at once
    if (ranged && connections > 1 && total > received) {
        out.close();
        std::error_code sizeEc;
        fs::resize_file(partPath, (uintmax_t)total, sizeEc);
        if (sizeEc) return fail(State::Failed, "Cannot write to " + dir);
        std::mutex progressMutex;
        std::string error = fetchPiecesInParallel(url, partPath, received, total, connections, *cancelled, fetch,
                                                  [&](int64_t bytes) {
            std::lock_guard<std::mutex> lock(progressMutex);
            received += bytes;
            showProgress();
        });
        if (cancelled->load()) return fail(State::Cancelled, "");
        if (!error.empty()) return fail(State::Failed, error);
    }

    while (ranged && (total < 0 || received < total)) {
        if (cancelled->load()) return fail(State::Cancelled, "");
        int64_t to = received + Manager::kChunkSize - 1;
        if (total > 0) to = std::min(to, total - 1);
        RangeResponse part = fetch(url, received, to, receiver);
        if (cancelled->load()) return fail(State::Cancelled, "");
        if (part.status == 416 && total < 0) break;    // past the end of a file of unknown size
        if (part.status != 206) {
            return fail(State::Failed, part.status == 0 ? (part.error.empty() ? "Network error" : part.error)
                                                        : "Server answered " + std::to_string(part.status));
        }
        int64_t a, b, t;
        if (!parseContentRange(part.contentRange, a, b, t) || a != received) {
            return fail(State::Failed, "Server sent the wrong part of the file");
        }
        if (part.body.empty()) break;
        if (!write(part.body)) return fail(State::Failed, "Disk write failed");
    }

    if (out.is_open()) {
        out.close();   // writes what is still buffered
        if (!out) return fail(State::Failed, "Disk write failed");
    }
    if (cancelled->load()) return fail(State::Cancelled, "");
    if (isDangerousFile(name) || isDangerousFile(path)) {
        // A program or script: it keeps its .part name until the user keeps it
        {
            std::lock_guard<std::mutex> lock(impl->mutex);
            if (Info* info = impl->find(id)) info->awaitingKeep = true;
        }
        impl->finish(id, State::Completed, "");
        return;
    }
    std::error_code ec;
    fs::rename(partPath, path, ec);
    if (ec) return fail(State::Failed, "Cannot rename " + partPath);
    markQuarantined(path, url);
    impl->finish(id, State::Completed, "");
}

Manager::Manager() : impl_(std::make_shared<Impl>()) { impl_->dir = UserData::defaultDownloadDir(); }

Manager::~Manager() {
    // Running downloads hold the Impl and stop soon
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (auto& [id, flag] : impl_->cancelFlags) flag->store(true);
}

void Manager::setFetcher(RangeFetcher fetcher) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->fetcher = std::move(fetcher);
}

void Manager::setHistoryPath(const std::string& path) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->historyPath = path;
    impl_->items.erase(std::remove_if(impl_->items.begin(), impl_->items.end(),
                                      [](const Info& i) { return !i.active(); }),
                       impl_->items.end());
    impl_->loadHistoryLocked();
    impl_->bump();
}

void Manager::setDownloadDir(const std::string& dir) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->dir = dir;
}

void Manager::setConnections(int connections) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->connections = std::clamp(connections, 1, 32);
}

int Manager::connections() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->connections;
}

std::string Manager::downloadDir() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->dir;
}

int Manager::start(const std::string& url, const std::string& filename, const std::string& linkName) {
    auto flag = std::make_shared<std::atomic<bool>>(false);
    int id;
    RangeFetcher fetch;
    int connections;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        fetch = impl_->fetcher;
        connections = impl_->connections;
        id = impl_->nextId++;
        Info info;
        info.id = id;
        info.url = url;
        info.filename = filename.empty() ? suggestedFilename(url, "", "", linkName) : sanitizeFilename(filename);
        info.started = std::time(nullptr);
        impl_->items.push_back(std::move(info));
        impl_->cancelFlags[id] = flag;
        impl_->running++;
        impl_->bump();
    }
    std::thread(runDownload, impl_, id, url, filename, linkName, flag, std::move(fetch), connections).detach();
    return id;
}

int Manager::saveResponse(const std::string& url, const std::string& mimeType,
                          const std::string& contentDisposition, std::string body, const std::string& linkName) {
    // The body is all here: a fetcher that hands it over once
    auto data = std::make_shared<std::string>(std::move(body));
    RangeFetcher once = [url, mimeType, contentDisposition, data](const std::string&, int64_t, int64_t) {
        RangeResponse r;
        r.status = 200;
        r.contentType = mimeType;
        r.contentDisposition = contentDisposition;
        r.finalUrl = url;
        r.body = std::move(*data);
        return r;
    };
    auto flag = std::make_shared<std::atomic<bool>>(false);
    int id;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        id = impl_->nextId++;
        Info info;
        info.id = id;
        info.url = url;
        info.filename = suggestedFilename(url, contentDisposition, mimeType, linkName);
        info.started = std::time(nullptr);
        impl_->items.push_back(std::move(info));
        impl_->cancelFlags[id] = flag;
        impl_->running++;
        impl_->bump();
    }
    // Same path as a network download, with this response as its only answer
    std::thread(runDownload, impl_, id, url, std::string(), linkName, flag, std::move(once), 1).detach();
    return id;
}

void Manager::cancel(int id) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->cancelFlags.find(id);
    if (it != impl_->cancelFlags.end()) it->second->store(true);
}

bool Manager::keep(int id) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    Info* info = impl_->find(id);
    if (!info || !info->awaitingKeep || info->state != State::Completed) return false;
    const std::string part = info->path + ".part";
    std::error_code ec;
    if (!fs::exists(part, ec)) return false;
    // The name may have been taken since (uniquePath counts .part files as taken, so not by this one)
    std::string target = info->path;
    if (fs::exists(target, ec)) {
        fs::path p(target);
        target = uniquePath(p.parent_path().string(), p.filename().string());
    }
    fs::rename(part, target, ec);
    if (ec) return false;
    markQuarantined(target, info->url);
    info->path = target;
    info->filename = fs::path(target).filename().string();
    info->awaitingKeep = false;
    impl_->saveHistoryLocked();
    impl_->bump();
    return true;
}

void Manager::discard(int id) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    Info* info = impl_->find(id);
    if (!info || !info->awaitingKeep) return;
    std::error_code ec;
    fs::remove(info->path + ".part", ec);
    info->awaitingKeep = false;
    info->state = State::Cancelled;
    info->error = "Discarded";
    impl_->saveHistoryLocked();
    impl_->bump();
}

void Manager::remove(int id) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = std::find_if(impl_->items.begin(), impl_->items.end(), [&](const Info& i) { return i.id == id; });
    if (it == impl_->items.end() || it->active()) return;
    std::error_code ec;
    if (it->awaitingKeep) fs::remove(it->path + ".part", ec);   // never kept: nothing stays behind
    impl_->items.erase(it);
    impl_->saveHistoryLocked();
    impl_->bump();
}

void Manager::clearFinished() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (const Info& i : impl_->items) {
        std::error_code ec;
        if (i.awaitingKeep) fs::remove(i.path + ".part", ec);
    }
    impl_->items.erase(std::remove_if(impl_->items.begin(), impl_->items.end(),
                                      [](const Info& i) { return !i.active(); }),
                       impl_->items.end());
    impl_->saveHistoryLocked();
    impl_->bump();
}

std::vector<Info> Manager::list() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return std::vector<Info>(impl_->items.rbegin(), impl_->items.rend());
}

bool Manager::hasActive() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->running > 0;
}

uint64_t Manager::version() const { return impl_->version.load(); }

bool Manager::waitIdle(int timeoutMs) const {
    std::unique_lock<std::mutex> lock(impl_->mutex);
    return impl_->changed.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] { return impl_->running == 0; });
}

}  // namespace ZepraBrowser::Downloads
