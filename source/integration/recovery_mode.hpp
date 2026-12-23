// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Recovery mode (`zepra_browser --recovery`), the browser that NeolyxOS
// Rescue opens so the user can read guides on the web while repairing the
// system. The run uses a temporary profile: a fresh folder made in the
// system's temporary directory, deleted when the browser quits. Settings,
// history, bookmarks, cookies, HSTS, localStorage, the HTTP cache, favicons,
// downloads and the crash log all go there, and the real profile is never
// opened. There is no session restore, no Extensions entry, no updates and
// no password saving. TLS certificates are verified as in a normal run.
//
// Nothing here draws; zepra_browser.cpp asks active() and uses the texts.
#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace ZepraBrowser::Recovery {

inline constexpr const char* kFlag = "--recovery";
inline constexpr const char* kName = "NeolyxOS Rescue";
/// The window title in recovery mode (UTF-8: the dash is U+2014)
inline constexpr const char* kWindowTitle = "Zepra \xE2\x80\x94 NeolyxOS Rescue";
/// The window title of a normal run
inline constexpr const char* kNormalWindowTitle = "Zepra Browser";
/// Temporary profiles are folders named this plus six random characters
inline constexpr const char* kFolderPrefix = "zepra-rescue-";
/// The file in a temporary profile that names the process using it
inline constexpr const char* kOwnerFile = ".zepra-rescue-owner";

struct HelpLink {
    const char* title;
    const char* url;
};

/// The links the start page's NeolyxOS Rescue banner offers. This is the
/// only list: change the help pages here.
inline constexpr HelpLink kHelpLinks[] = {
    {"Zepra help", "https://zepra.ketivee.com/docs"},
    {"Ketivee documentation", "https://docs.ketivee.com"},
};

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

struct CommandLine {
    bool recovery = false;
    std::string startArg;               // the first argument that is not an option (URL or file)
    std::vector<std::string> ignored;   // other options, and arguments after the start one
};

/// Reads zepra_browser's arguments: options anywhere ("--" ends them), and
/// at most one URL or file path
CommandLine parseCommandLine(int argc, const char* const* argv);

// ---------------------------------------------------------------------------
// The temporary profile
// ---------------------------------------------------------------------------

/// Where temporary profiles are made: $TMPDIR when it is an existing absolute
/// folder, else /tmp (on Windows the system temporary folder)
std::string temporaryBase();

/// Makes a fresh folder in `base` (owner-only, 0700), records this process in
/// it and makes it the profile (UserData::setTemporaryProfile). Folders left
/// in `base` by earlier recovery runs whose process is gone (a crash) are
/// removed first. Returns false, with a reason in `error`, when no folder
/// could be made: the caller must not go on with the real profile.
bool enter(const std::string& base, std::string* error = nullptr);

/// Deletes the temporary profile and goes back to the normal one. Safe to
/// call more than once (and when enter() was never called).
void leave();

/// Whether this run is in recovery mode (between enter() and leave())
bool active();

/// The temporary profile folder, or "" outside recovery mode
const std::string& profilePath();

/// Removes `base`/zepra-rescue-* folders that belong to this user and name a
/// process that no longer runs. Returns how many were removed.
size_t removeStaleProfiles(const std::string& base);

// ---------------------------------------------------------------------------
// What recovery mode changes
// ---------------------------------------------------------------------------

/// kWindowTitle in recovery mode, else kNormalWindowTitle
const char* windowTitle();

/// Whether the last session may be restored or offered (never in recovery mode)
bool sessionRestoreAllowed();

/// Whether the app menu offers Extensions (never in recovery mode)
bool extensionsAllowed();

/// Whether the browser may check for, download or install updates
bool updatesAllowed();

/// Whether a password may be saved to the password vault or the system
/// keyring. The vault is not wired into the browser yet; any code that offers
/// to save a password must ask this first.
bool passwordSavingAllowed();

/// Whether the user's own start page files (<config>/start) may be used.
/// Recovery mode shows the built-in page, so its banner always appears.
bool userStartPageAllowed();

/// The banner the start page shows in recovery mode: the name, what happens
/// to the data, and kHelpLinks
std::string bannerHtml();

/// The page with bannerHtml() at the top of <body>. A page without <body> is
/// returned unchanged.
std::string injectBanner(std::string html);

}  // namespace ZepraBrowser::Recovery
