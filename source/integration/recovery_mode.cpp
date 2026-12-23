// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#include "recovery_mode.hpp"

#include "user_data.hpp"

#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <system_error>
#ifdef _WIN32
#include <process.h>
#else
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace ZepraBrowser::Recovery {

namespace {

struct State {
    std::string path;   // the temporary profile ("" outside recovery mode)
    std::string base;   // the folder it was made in
};

State& state() {
    static State s;
    return s;
}

long currentPid() {
#ifdef _WIN32
    return static_cast<long>(_getpid());
#else
    return static_cast<long>(getpid());
#endif
}

bool startsWith(const std::string& text, const std::string& prefix) {
    return text.compare(0, prefix.size(), prefix) == 0;
}

// A folder we made: <base>/zepra-rescue-XXXXXX, a real folder, not a link
bool isOurFolder(const fs::path& path) {
    if (!startsWith(path.filename().string(), kFolderPrefix)) return false;
    std::error_code ec;
    fs::file_status st = fs::symlink_status(path, ec);
    if (ec || !fs::is_directory(st)) return false;
#ifndef _WIN32
    struct stat info {};
    if (lstat(path.c_str(), &info) != 0 || info.st_uid != getuid()) return false;
#endif
    return true;
}

// Whether the process named in the folder's owner file has gone. A folder
// without a readable owner file is left alone (it may be being made).
bool ownerGone(const fs::path& folder) {
    std::ifstream in(folder / kOwnerFile);
    long pid = 0;
    if (!(in >> pid) || pid <= 0) return false;
    if (pid == currentPid()) return false;
#ifdef _WIN32
    return false;   // no cheap check; the system cleans its temporary folder
#else
    return kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH;
#endif
}

fs::path makeFolder(const fs::path& base, std::string* error) {
#ifndef _WIN32
    std::string pattern = (base / (std::string(kFolderPrefix) + "XXXXXX")).string();
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back('\0');
    if (!mkdtemp(buffer.data())) {   // 0700, a name nobody else has
        if (error) *error = "cannot make a folder in " + base.string() + ": " + std::strerror(errno);
        return {};
    }
    return fs::path(buffer.data());
#else
    static constexpr char kChars[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    std::random_device random;
    for (int attempt = 0; attempt < 32; ++attempt) {
        std::string name = kFolderPrefix;
        for (int i = 0; i < 6; ++i) name += kChars[random() % (sizeof(kChars) - 1)];
        fs::path candidate = base / name;
        std::error_code ec;
        if (fs::create_directory(candidate, ec)) return candidate;
        if (ec) {
            if (error) *error = "cannot make a folder in " + base.string() + ": " + ec.message();
            return {};
        }
    }
    if (error) *error = "cannot find a free folder name in " + base.string();
    return {};
#endif
}

std::string escapeHtml(const char* text) {
    std::string out;
    for (const char* p = text; *p; ++p) {
        switch (*p) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&#39;"; break;
            default: out += *p;
        }
    }
    return out;
}

size_t findCaseless(const std::string& text, const std::string& needle) {
    if (needle.empty() || text.size() < needle.size()) return std::string::npos;
    for (size_t i = 0; i + needle.size() <= text.size(); ++i) {
        size_t j = 0;
        while (j < needle.size() &&
               std::tolower(static_cast<unsigned char>(text[i + j])) == static_cast<unsigned char>(needle[j])) {
            ++j;
        }
        if (j == needle.size()) return i;
    }
    return std::string::npos;
}

}  // namespace

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

CommandLine parseCommandLine(int argc, const char* const* argv) {
    CommandLine out;
    bool options = true;
    for (int i = 1; i < argc && argv; ++i) {
        if (!argv[i]) continue;
        std::string arg = argv[i];
        if (options && arg == "--") {
            options = false;
        } else if (options && arg == kFlag) {
            out.recovery = true;
        } else if (options && arg.rfind("--account=", 0) == 0) {
            // read by local_accounts.cpp (accountArgument)
        } else if (options && !arg.empty() && arg[0] == '-') {
            out.ignored.push_back(std::move(arg));
        } else if (out.startArg.empty() && !arg.empty()) {
            out.startArg = std::move(arg);
        } else {
            out.ignored.push_back(std::move(arg));
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// The temporary profile
// ---------------------------------------------------------------------------

std::string temporaryBase() {
    std::error_code ec;
#ifdef _WIN32
    fs::path dir = fs::temp_directory_path(ec);
    if (!ec && fs::is_directory(dir, ec)) return dir.string();
    return ".";
#else
    if (const char* env = std::getenv("TMPDIR"); env && env[0] == '/' && fs::is_directory(env, ec)) {
        std::string dir = env;
        while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
        return dir;
    }
    return "/tmp";
#endif
}

size_t removeStaleProfiles(const std::string& base) {
    size_t removed = 0;
    std::error_code ec;
    fs::directory_iterator it(base, fs::directory_options::skip_permission_denied, ec);
    if (ec) return 0;
    std::vector<fs::path> stale;
    for (const fs::directory_entry& entry : it) {
        const fs::path& path = entry.path();
        if (path.string() == state().path) continue;
        if (isOurFolder(path) && ownerGone(path)) stale.push_back(path);
    }
    for (const fs::path& path : stale) {
        std::error_code removeError;
        if (fs::remove_all(path, removeError) != static_cast<std::uintmax_t>(-1) && !removeError) ++removed;
    }
    return removed;
}

bool enter(const std::string& base, std::string* error) {
    if (active()) return true;
    std::error_code ec;
    fs::path where(base);
    if (base.empty() || !where.is_absolute() || !fs::is_directory(where, ec)) {
        if (error) *error = "no temporary folder at \"" + base + "\"";
        return false;
    }
    removeStaleProfiles(base);
    fs::path folder = makeFolder(where, error);
    if (folder.empty()) return false;
    fs::permissions(folder, fs::perms::owner_all, fs::perm_options::replace, ec);
    {
        std::ofstream owner(folder / kOwnerFile, std::ios::trunc);
        owner << currentPid() << '\n';
        if (!owner) {
            if (error) *error = "cannot write in " + folder.string();
            fs::remove_all(folder, ec);
            return false;
        }
    }
    state().path = folder.string();
    state().base = where.string();
    UserData::setTemporaryProfile(state().path);
    return true;
}

void leave() {
    State& s = state();
    if (s.path.empty()) return;
    const fs::path folder(s.path);
    s.path.clear();
    s.base.clear();
    UserData::setTemporaryProfile("");
    // Only the folder enter() made: never follow a link put in its place
    if (isOurFolder(folder)) {
        std::error_code ec;
        fs::remove_all(folder, ec);
    }
}

bool active() { return !state().path.empty(); }

const std::string& profilePath() { return state().path; }

// ---------------------------------------------------------------------------
// What recovery mode changes
// ---------------------------------------------------------------------------

const char* windowTitle() { return active() ? kWindowTitle : kNormalWindowTitle; }

bool sessionRestoreAllowed() { return !active(); }

bool extensionsAllowed() { return !active(); }

bool updatesAllowed() { return !active(); }

bool passwordSavingAllowed() { return !active(); }

bool userStartPageAllowed() { return !active(); }

std::string bannerHtml() {
    // Inline styles: the start page's theme.css restyles its own classes, and
    // the renderer centres boxes with margin auto (see resources/start/style.css)
    std::string out =
        "<div class=\"rescue-banner\" style=\"width: calc(100% - 32px); max-width: 920px; "
        "margin: 0 auto 32px auto; padding: 18px 24px; background: #FFFFFF; color: #1B1B1F; "
        "border-radius: 18px; text-align: center;\">"
        "<div class=\"rescue-title\" style=\"font-size: 20px; font-weight: 700;\">";
    out += escapeHtml(kName);
    out += "</div><div class=\"rescue-note\" style=\"font-size: 14px; margin-top: 8px;\">"
           "This is a temporary session. History, cookies, site data and downloads are kept in a "
           "temporary folder and deleted when Zepra closes.</div>"
           "<div class=\"rescue-links\" style=\"display: flex; flex-wrap: wrap; justify-content: center; "
           "gap: 10px; margin-top: 14px;\">";
    for (const HelpLink& link : kHelpLinks) {
        out += "<a class=\"rescue-link\" href=\"";
        out += escapeHtml(link.url);
        out += "\" style=\"padding: 8px 18px; background: #8A54DE; color: #FFFFFF; border-radius: 18px; "
               "font-size: 14px; text-decoration: none;\">";
        out += escapeHtml(link.title);
        out += "</a>";
    }
    out += "</div></div>";
    return out;
}

std::string injectBanner(std::string html) {
    size_t body = findCaseless(html, "<body");
    if (body == std::string::npos) return html;
    size_t open = html.find('>', body);
    if (open == std::string::npos) return html;
    html.insert(open + 1, bannerHtml());
    return html;
}

}  // namespace ZepraBrowser::Recovery
