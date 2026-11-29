// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file media_environment.cpp
 * @brief The browser's media environment (see media_environment.hpp)
 */

#include "media_environment.hpp"
#include "css/media_query.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

namespace ZepraBrowser {

namespace {

using Zepra::WebCore::MediaEnvironment;

/// -1: follow the desktop, 0/1 fixed by an environment variable
int envFlag(const char* name) {
    const char* v = std::getenv(name);
    if (!v || !*v) return -1;
    std::string s(v);
    if (s == "1" || s == "dark" || s == "true" || s == "yes" || s == "reduce" || s == "active") return 1;
    return 0;
}

struct DesktopPreferences {
    std::atomic<bool> dark{false};
    std::atomic<bool> reducedMotion{false};
    std::atomic<int> contrast{0};  // MediaEnvironment::Contrast
};

DesktopPreferences& desktop() {
    static DesktopPreferences prefs;
    return prefs;
}

#ifndef _WIN32
/// One `gsettings get` value, trimmed of quotes; empty when unavailable
std::string gsetting(const char* schema, const char* key) {
    std::string cmd = std::string("gsettings get ") + schema + " " + key + " 2>/dev/null";
    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe) return "";
    char buf[256] = {0};
    std::string out;
    while (fgets(buf, sizeof buf, pipe)) out += buf;
    pclose(pipe);
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ' || out.back() == '\'')) out.pop_back();
    while (!out.empty() && out.front() == '\'') out.erase(out.begin());
    return out;
}

void readDesktop() {
    DesktopPreferences& p = desktop();
    std::string scheme = gsetting("org.gnome.desktop.interface", "color-scheme");
    if (!scheme.empty()) {
        p.dark = scheme == "prefer-dark";
    } else if (const char* theme = std::getenv("GTK_THEME")) {
        p.dark = std::strstr(theme, ":dark") != nullptr || std::strstr(theme, "-dark") != nullptr;
    }
    std::string animations = gsetting("org.gnome.desktop.interface", "enable-animations");
    if (!animations.empty()) p.reducedMotion = animations == "false";
    std::string contrast = gsetting("org.gnome.desktop.a11y.interface", "high-contrast");
    if (!contrast.empty()) p.contrast = contrast == "true" ? (int)MediaEnvironment::Contrast::More : 0;
}
#endif

/// Reads the desktop's settings once (before the first page) and then every
/// few seconds on a background thread, so a change of theme restyles pages
void startWatchingDesktop() {
    static std::once_flag once;
    std::call_once(once, [] {
#ifndef _WIN32
        if (std::getenv("ZEPRA_NO_DESKTOP_PREFERENCES")) return;
        readDesktop();
        std::thread([] {
            while (true) {
                std::this_thread::sleep_for(std::chrono::seconds(3));
                readDesktop();
            }
        }).detach();
#endif
    });
}

}  // namespace

void updatePageMediaEnvironment(double viewportWidth, double viewportHeight, double devicePixelRatio,
                                double screenWidth, double screenHeight) {
    startWatchingDesktop();
    MediaEnvironment env = Zepra::WebCore::mediaEnvironment();
    env.width = viewportWidth > 0 ? viewportWidth : 0;
    env.height = viewportHeight > 0 ? viewportHeight : 0;
    if (devicePixelRatio > 0) env.devicePixelRatio = devicePixelRatio;
    env.screenWidth = screenWidth;
    env.screenHeight = screenHeight;

    const DesktopPreferences& p = desktop();
    static const int scheme = envFlag("ZEPRA_COLOR_SCHEME");
    static const int motion = envFlag("ZEPRA_REDUCED_MOTION");
    static const int forced = envFlag("ZEPRA_FORCED_COLORS");
    static const char* contrastVar = std::getenv("ZEPRA_CONTRAST");
    env.prefersDark = scheme >= 0 ? scheme == 1 : p.dark.load();
    env.prefersReducedMotion = motion >= 0 ? motion == 1 : p.reducedMotion.load();
    env.forcedColors = forced == 1;
    if (contrastVar && *contrastVar) {
        std::string c(contrastVar);
        env.prefersContrast = c == "more" ? MediaEnvironment::Contrast::More
                            : c == "less" ? MediaEnvironment::Contrast::Less
                            : c == "custom" ? MediaEnvironment::Contrast::Custom
                                            : MediaEnvironment::Contrast::NoPreference;
    } else {
        env.prefersContrast = static_cast<MediaEnvironment::Contrast>(p.contrast.load());
    }
    Zepra::WebCore::setMediaEnvironment(env);
}

}  // namespace ZepraBrowser
