// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Browser updates.
//
// On NeolyxOS the system App Store installs and updates the browser, so the
// browser itself never fetches anything: it only shows What's New when it
// finds it was updated. Everywhere else it reads a small JSON manifest (see
// docs/UPDATES.md for the format) from the update address, and when the
// manifest names a newer version for this platform it downloads the package
// with the download engine, checks its SHA-256 and keeps it in the profile's
// "updates" folder. Builds made with ZEPRA_SELF_UPDATE then swap it in on the
// next start; other builds (developer builds) leave the verified package
// there for the user to install.
#pragma once

#include "downloads.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace ZepraBrowser::Updates {

// ---------------------------------------------------------------------------
// Versions, platforms, manifests
// ---------------------------------------------------------------------------

/// Compares "0.2.0-beta" style versions: <0 when a is older, 0 equal, >0 newer.
/// Numbers compare as numbers; a release without a suffix is newer than one
/// with ("0.2.0" > "0.2.0-rc1" > "0.2.0-beta" > "0.2.0-alpha").
int compareVersions(const std::string& a, const std::string& b);

/// This build's platform key in a manifest: "linux-x86_64", "windows-x86_64", "macos-arm64", …
std::string platformKey();

/// Whether this is NeolyxOS, where the App Store owns updates
/// (PLATFORM_NEOLYX builds, or /etc/os-release says ID=neolyxos)
bool isNeolyxOS();

struct Release {
    std::string version;
    std::string channel;
    std::string summary;
    std::string notesUrl;
    std::string packageUrl;
    std::string sha256;       // lower-case hex
    int64_t size = -1;
    bool security = false;
};

/// Reads a manifest; false (with error) when it is not valid or has no
/// package for this platform
bool parseManifest(const std::string& json, const std::string& platform, Release& out, std::string* error = nullptr);

/// The manifest address for a channel: {channel} in the template is replaced
std::string manifestUrl(const std::string& urlTemplate, const std::string& channel);

/// SHA-256 of a file as lower-case hex, "" when it cannot be read
std::string sha256File(const std::string& path);

// ---------------------------------------------------------------------------
// The updater
// ---------------------------------------------------------------------------

enum class Phase {
    Idle,             // not checked yet
    ManagedByStore,   // NeolyxOS: the App Store updates the browser
    Disabled,         // updates are off in settings, or no update address
    Checking,
    UpToDate,
    Downloading,
    Ready,            // a verified package waits in the updates folder
    Failed,
};

struct State {
    Phase status = Phase::Idle;
    Release release;          // the newer release, when there is one
    std::string error;
    std::string packagePath;  // the verified package (Ready)
    double progress = -1;     // 0..1 while downloading, -1 unknown
    std::time_t checkedAt = 0;
};

/// Text for the settings panel ("Up to date", "Downloading 0.2.0 – 40%", …)
std::string describe(const State& state);

class Updater {
public:
    /// fetch: the browser's HTTP client (the manifest is fetched whole, the
    /// package in ranges through the download engine)
    Updater(std::string currentVersion, std::string channel, std::string urlTemplate, std::string updatesDir,
            Downloads::RangeFetcher fetch);
    ~Updater();

    /// Starts a check in the background (does nothing while one runs). With
    /// download, a newer release is downloaded and verified too.
    void checkAsync(bool download = true);
    State state() const;
    /// Changes whenever the state changes (the UI redraws on it)
    uint64_t version() const;
    bool waitIdle(int timeoutMs) const;   // tests

    /// The verified package left by an earlier run, if any ("" otherwise)
    static std::string pendingPackage(const std::string& updatesDir, std::string* version = nullptr);

    struct Impl;

private:
    std::shared_ptr<Impl> impl_;
};

/// At start-up, in builds made with ZEPRA_SELF_UPDATE: replaces the running
/// executable (exePath) with a verified single-file package from updatesDir
/// and keeps the old one as "<exe>.old". Returns true when it swapped; the
/// caller then starts the new executable. Other builds return false.
bool applyPendingUpdate(const std::string& updatesDir, const std::string& exePath, std::string* error = nullptr);

}  // namespace ZepraBrowser::Updates
