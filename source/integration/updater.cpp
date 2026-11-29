// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#include "updater.hpp"
#include "version.h"   // ZEPRA_SELF_UPDATE

#include "nxjson.h"
#include "nxcrypto/nxcrypto.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace ZepraBrowser::Updates {

// ---------------------------------------------------------------------------
// Versions
// ---------------------------------------------------------------------------

namespace {

struct ParsedVersion {
    std::vector<long> numbers;
    std::string suffix;   // "" for a release
};

ParsedVersion parseVersion(const std::string& text) {
    ParsedVersion v;
    std::string s = text;
    if (!s.empty() && (s[0] == 'v' || s[0] == 'V')) s.erase(0, 1);
    size_t dash = s.find_first_of("-+");
    std::string core = s.substr(0, dash);
    if (dash != std::string::npos && s[dash] == '-') v.suffix = s.substr(dash + 1);
    std::istringstream in(core);
    std::string part;
    while (std::getline(in, part, '.')) {
        long n = 0;
        for (char c : part) {
            if (!std::isdigit((unsigned char)c)) break;
            n = n * 10 + (c - '0');
        }
        v.numbers.push_back(n);
    }
    for (char& c : v.suffix) c = (char)std::tolower((unsigned char)c);
    return v;
}

// alpha < beta < rc < anything else (nightly, dev, …) sorted by name; release beats all
int suffixRank(const std::string& s) {
    if (s.rfind("alpha", 0) == 0) return 0;
    if (s.rfind("beta", 0) == 0) return 1;
    if (s.rfind("rc", 0) == 0) return 2;
    return 3;
}

long trailingNumber(const std::string& s) {
    size_t i = s.size();
    while (i > 0 && std::isdigit((unsigned char)s[i - 1])) i--;
    return i < s.size() ? std::stol(s.substr(i)) : 0;
}

std::string jsonString(const NxJsonValue* obj, const char* key) {
    const NxJsonValue* v = obj ? nx_json_object_get(obj, key) : nullptr;
    if (!v || !nx_json_is_string(v)) return "";
    return std::string(nx_json_get_string(v), nx_json_get_string_len(v));
}

std::string lowerHex(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

bool isHex64(const std::string& s) {
    return s.size() == 64 && std::all_of(s.begin(), s.end(), [](char c) { return std::isxdigit((unsigned char)c); });
}

}  // namespace

int compareVersions(const std::string& a, const std::string& b) {
    ParsedVersion x = parseVersion(a), y = parseVersion(b);
    size_t n = std::max(x.numbers.size(), y.numbers.size());
    for (size_t i = 0; i < n; i++) {
        long p = i < x.numbers.size() ? x.numbers[i] : 0;
        long q = i < y.numbers.size() ? y.numbers[i] : 0;
        if (p != q) return p < q ? -1 : 1;
    }
    if (x.suffix == y.suffix) return 0;
    if (x.suffix.empty()) return 1;
    if (y.suffix.empty()) return -1;
    int rx = suffixRank(x.suffix), ry = suffixRank(y.suffix);
    if (rx != ry) return rx < ry ? -1 : 1;
    long nx = trailingNumber(x.suffix), ny = trailingNumber(y.suffix);
    if (nx != ny) return nx < ny ? -1 : 1;
    return x.suffix < y.suffix ? -1 : 1;
}

std::string platformKey() {
#if defined(_WIN32)
    std::string os = "windows";
#elif defined(__APPLE__)
    std::string os = "macos";
#else
    std::string os = isNeolyxOS() ? "neolyxos" : "linux";
#endif
#if defined(__x86_64__) || defined(_M_X64)
    return os + "-x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    return os + "-arm64";
#else
    return os + "-other";
#endif
}

bool isNeolyxOS() {
#if defined(PLATFORM_NEOLYX)
    return true;
#else
    if (const char* forced = std::getenv("ZEPRA_UPDATES")) {   // tests: "store" acts as NeolyxOS
        return std::string(forced) == "store";
    }
    std::ifstream in("/etc/os-release");
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("ID=", 0) == 0) {
            std::string id = lowerHex(line.substr(3));
            id.erase(std::remove(id.begin(), id.end(), '"'), id.end());
            return id == "neolyxos" || id == "neolyx";
        }
    }
    return false;
#endif
}

bool parseManifest(const std::string& json, const std::string& platform, Release& out, std::string* error) {
    auto setError = [&](const std::string& e) {
        if (error) *error = e;
        return false;
    };
    NxJsonParseError parseError{};
    NxJsonValue* root = nx_json_parse_len(json.data(), json.size(), &parseError);
    if (!root) return setError("The update information is not valid JSON");
    std::unique_ptr<NxJsonValue, void (*)(NxJsonValue*)> guard(root, nx_json_free);
    if (!nx_json_is_object(root)) return setError("The update information is not a JSON object");

    Release r;
    r.version = jsonString(root, "version");
    r.channel = jsonString(root, "channel");
    r.summary = jsonString(root, "summary");
    r.notesUrl = jsonString(root, "notes_url");
    if (const NxJsonValue* sec = nx_json_object_get(root, "security"); sec && nx_json_is_bool(sec)) {
        r.security = nx_json_get_bool(sec);
    }
    if (r.version.empty()) return setError("The update information names no version");

    const NxJsonValue* packages = nx_json_object_get(root, "packages");
    const NxJsonValue* pkg = packages ? nx_json_object_get(packages, platform.c_str()) : nullptr;
    if (!pkg || !nx_json_is_object(pkg)) return setError("No package for " + platform);
    r.packageUrl = jsonString(pkg, "url");
    r.sha256 = lowerHex(jsonString(pkg, "sha256"));
    if (const NxJsonValue* size = nx_json_object_get(pkg, "size"); size && nx_json_is_number(size)) {
        r.size = nx_json_get_int(size);
    }
    if (r.packageUrl.rfind("https://", 0) != 0) return setError("The package address must be https://");
    if (!isHex64(r.sha256)) return setError("The package has no valid sha256");
    out = std::move(r);
    return true;
}

std::string manifestUrl(const std::string& urlTemplate, const std::string& channel) {
    std::string url = urlTemplate;
    const std::string token = "{channel}";
    for (size_t at = url.find(token); at != std::string::npos; at = url.find(token, at + channel.size())) {
        url.replace(at, token.size(), channel);
    }
    return url;
}

std::string sha256File(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return "";
    NxSha256Context* ctx = nx_sha256_create();
    if (!ctx) return "";
    std::vector<char> buffer(1 << 16);
    while (in) {
        in.read(buffer.data(), (std::streamsize)buffer.size());
        if (in.gcount() > 0) nx_sha256_update(ctx, buffer.data(), (size_t)in.gcount());
    }
    uint8_t digest[NX_SHA256_DIGEST_SIZE];
    nx_sha256_final(ctx, digest);
    nx_sha256_free(ctx);
    static const char* hex = "0123456789abcdef";
    std::string out;
    for (uint8_t b : digest) {
        out += hex[b >> 4];
        out += hex[b & 15];
    }
    return out;
}

std::string describe(const State& s) {
    switch (s.status) {
        case Phase::Idle: return "Not checked yet";
        case Phase::ManagedByStore: return "Updated by the NeolyxOS App Store";
        case Phase::Disabled: return "Automatic updates are off";
        case Phase::Checking: return "Checking for updates…";
        case Phase::UpToDate: return "Zepra is up to date";
        case Phase::Downloading: {
            std::string text = "Downloading " + s.release.version;
            if (s.progress >= 0) text += " – " + std::to_string((int)(s.progress * 100)) + "%";
            return text;
        }
        case Phase::Ready: return "Version " + s.release.version + " is ready – restart to update";
        case Phase::Failed: return "Update check failed: " + s.error;
    }
    return "";
}

// ---------------------------------------------------------------------------
// Pending package record (<updates>/pending.ini)
// ---------------------------------------------------------------------------

static std::string pendingFile(const std::string& dir) { return (fs::path(dir) / "pending.ini").string(); }

std::string Updater::pendingPackage(const std::string& updatesDir, std::string* version) {
    std::ifstream in(pendingFile(updatesDir));
    std::string line, path, sha, ver;
    while (std::getline(in, line)) {
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq), value = line.substr(eq + 1);
        if (key == "path") path = value;
        else if (key == "sha256") sha = value;
        else if (key == "version") ver = value;
    }
    if (path.empty() || sha.empty()) return "";
    std::error_code ec;
    if (!fs::is_regular_file(path, ec) || sha256File(path) != sha) return "";
    if (version) *version = ver;
    return path;
}

static void writePending(const std::string& dir, const Release& r, const std::string& path) {
    std::ofstream out(pendingFile(dir), std::ios::trunc);
    out << "version=" << r.version << "\npath=" << path << "\nsha256=" << r.sha256 << "\n";
}

// ---------------------------------------------------------------------------
// Updater
// ---------------------------------------------------------------------------

struct Updater::Impl {
    std::string currentVersion, channel, urlTemplate, dir;
    Downloads::RangeFetcher fetch;
    mutable std::mutex mutex;
    mutable std::condition_variable changed;
    State state;
    bool running = false;
    std::atomic<uint64_t> version{1};
    std::atomic<bool> stopping{false};

    void set(const std::function<void(State&)>& change) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            change(state);
        }
        version++;
        changed.notify_all();
    }
};

Updater::Updater(std::string currentVersion, std::string channel, std::string urlTemplate, std::string updatesDir,
                 Downloads::RangeFetcher fetch)
    : impl_(std::make_shared<Impl>()) {
    impl_->currentVersion = std::move(currentVersion);
    impl_->channel = std::move(channel);
    impl_->urlTemplate = std::move(urlTemplate);
    impl_->dir = std::move(updatesDir);
    impl_->fetch = std::move(fetch);
    if (isNeolyxOS()) impl_->state.status = Phase::ManagedByStore;
    else if (impl_->urlTemplate.empty()) impl_->state.status = Phase::Disabled;
}

Updater::~Updater() { impl_->stopping = true; }

static void runCheck(std::shared_ptr<Updater::Impl> impl, bool download) {
    auto finish = [&](const std::function<void(State&)>& change) {
        impl->set([&](State& s) {
            change(s);
            s.checkedAt = std::time(nullptr);
        });
        std::lock_guard<std::mutex> lock(impl->mutex);
        impl->running = false;
        impl->changed.notify_all();
    };
    auto failed = [&](const std::string& error) {
        finish([&](State& s) {
            s.status = Phase::Failed;
            s.error = error;
        });
    };

    Downloads::RangeResponse resp = impl->fetch(manifestUrl(impl->urlTemplate, impl->channel), -1, -1);
    if (resp.status == 0) return failed(resp.error.empty() ? "No network" : resp.error);
    if (resp.status == 404) {   // nothing published for this channel yet
        return finish([](State& s) { s.status = Phase::UpToDate; });
    }
    if (resp.status != 200) return failed("Update server answered " + std::to_string(resp.status));

    Release release;
    std::string error;
    if (!parseManifest(resp.body, platformKey(), release, &error)) {
        // A manifest without this platform simply has nothing for us
        if (error.rfind("No package for", 0) == 0) return finish([](State& s) { s.status = Phase::UpToDate; });
        return failed(error);
    }
    if (compareVersions(release.version, impl->currentVersion) <= 0) {
        return finish([](State& s) { s.status = Phase::UpToDate; });
    }

    // Already downloaded and verified by an earlier run?
    std::string pendingVersion;
    std::string pending = Updater::pendingPackage(impl->dir, &pendingVersion);
    if (!pending.empty() && pendingVersion == release.version) {
        return finish([&](State& s) {
            s.status = Phase::Ready;
            s.release = release;
            s.packagePath = pending;
        });
    }
    if (!download) {
        return finish([&](State& s) {
            s.status = Phase::Idle;
            s.release = release;
        });
    }

    impl->set([&](State& s) {
        s.status = Phase::Downloading;
        s.release = release;
        s.progress = release.size > 0 ? 0 : -1;
    });
    std::error_code ec;
    fs::create_directories(impl->dir, ec);
    Downloads::Manager manager;   // its own engine: update packages stay out of the user's list
    manager.setFetcher(impl->fetch);
    manager.setDownloadDir(impl->dir);
    manager.setConnections(4);
    int id = manager.start(release.packageUrl);
    Downloads::Info info;
    for (;;) {
        bool idle = manager.waitIdle(250);
        for (const auto& i : manager.list()) {
            if (i.id == id) info = i;
        }
        if (impl->stopping) {
            manager.cancel(id);
            manager.waitIdle(5000);
            return;
        }
        impl->set([&](State& s) { s.progress = info.progress(); });
        if (idle) break;
    }
    if (info.state != Downloads::State::Completed) return failed(info.error.empty() ? "Download failed" : info.error);
    if (sha256File(info.path) != release.sha256) {
        fs::remove(info.path, ec);
        return failed("The downloaded package did not match its checksum");
    }
    writePending(impl->dir, release, info.path);
    finish([&](State& s) {
        s.status = Phase::Ready;
        s.packagePath = info.path;
        s.progress = 1;
    });
}

void Updater::checkAsync(bool download) {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->running || impl_->state.status == Phase::ManagedByStore || impl_->urlTemplate.empty() ||
            !impl_->fetch)
            return;
        impl_->running = true;
    }
    impl_->set([](State& s) {
        s.status = Phase::Checking;
        s.error.clear();
    });
    std::thread(runCheck, impl_, download).detach();
}

State Updater::state() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->state;
}

uint64_t Updater::version() const { return impl_->version.load(); }

bool Updater::waitIdle(int timeoutMs) const {
    std::unique_lock<std::mutex> lock(impl_->mutex);
    return impl_->changed.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] { return !impl_->running; });
}

bool applyPendingUpdate(const std::string& updatesDir, const std::string& exePath, std::string* error) {
#if defined(ZEPRA_SELF_UPDATE) && !defined(_WIN32)
    std::string package = Updater::pendingPackage(updatesDir);
    if (package.empty() || exePath.empty()) return false;
    std::error_code ec;
    std::string next = exePath + ".new", old = exePath + ".old";
    fs::copy_file(package, next, fs::copy_options::overwrite_existing, ec);
    if (!ec) fs::permissions(next, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                                       fs::perms::others_read | fs::perms::others_exec, ec);
    if (!ec) fs::rename(exePath, old, ec);
    if (!ec) {
        fs::rename(next, exePath, ec);
        std::error_code restoreEc;
        if (ec) fs::rename(old, exePath, restoreEc);   // put the old one back
    }
    if (ec) {
        if (error) *error = "Cannot replace " + exePath + ": " + ec.message();
        fs::remove(next, ec);
        return false;
    }
    fs::remove(pendingFile(updatesDir), ec);
    fs::remove(package, ec);
    return true;
#else
    (void)updatesDir;
    (void)exePath;
    if (error) error->clear();
    return false;
#endif
}

}  // namespace ZepraBrowser::Updates
