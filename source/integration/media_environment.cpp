// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file media_environment.cpp
 * @brief The browser's media environment (see media_environment.hpp)
 */

#include "media_environment.hpp"
#include "css/media_query.hpp"
#include "css/css_computed_style.hpp"
#include "browser/layout_engine.h"
#include "browser/dom.hpp"

#include <algorithm>
#include <atomic>
#include <unordered_set>
#include <vector>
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

// Used up by whoever provides the settings: the watcher or setDesktopPreferences()
std::once_flag g_desktopSource;

/// Reads the desktop's settings once (before the first page) and then every
/// few seconds on a background thread, so a change of theme restyles pages
void startWatchingDesktop() {
    std::call_once(g_desktopSource, [] {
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

DesktopSettings desktopSettings() {
    startWatchingDesktop();
    const DesktopPreferences& p = desktop();
    return {p.dark.load(), p.reducedMotion.load(), p.contrast.load()};
}

void setDesktopPreferences(bool dark, bool reducedMotion, int contrast) {
    std::call_once(g_desktopSource, [] {});
    DesktopPreferences& p = desktop();
    p.dark = dark;
    p.reducedMotion = reducedMotion;
    const int last = static_cast<int>(MediaEnvironment::Contrast::Custom);
    p.contrast = contrast >= 0 && contrast <= last ? contrast : 0;
}

void updatePageMediaEnvironment(double viewportWidth, double viewportHeight, double devicePixelRatio,
                                double screenWidth, double screenHeight, bool scripting) {
    startWatchingDesktop();
    MediaEnvironment env = Zepra::WebCore::mediaEnvironment();
    env.width = viewportWidth > 0 ? viewportWidth : 0;
    env.height = viewportHeight > 0 ? viewportHeight : 0;
    if (devicePixelRatio > 0) env.devicePixelRatio = devicePixelRatio;
    env.screenWidth = screenWidth;
    env.screenHeight = screenHeight;
    env.scripting = scripting;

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

void reportPageContainers(const LayoutBox& root,
                          const std::function<const Zepra::WebCore::CSSComputedStyle*(Zepra::WebCore::DOMElement*)>& styleOf) {
    if (!Zepra::WebCore::containerQueriesUsed()) return;
    // Only when the layout may have moved something: a new tree or a new size
    static const LayoutBox* lastRoot = nullptr;
    static float lastWidth = -1, lastHeight = -1;
    static uint64_t lastDom = 0;
    uint64_t dom = Zepra::WebCore::domMutationVersion();
    if (&root == lastRoot && root.width == lastWidth && root.height == lastHeight && dom == lastDom) return;
    lastRoot = &root;
    lastWidth = root.width;
    lastHeight = root.height;
    lastDom = dom;

    Zepra::WebCore::beginContainerReport();
    std::unordered_set<const Zepra::WebCore::DOMElement*> seen;
    std::function<void(const LayoutBox&)> visit = [&](const LayoutBox& box) {
        Zepra::WebCore::DOMElement* element = box.domElement;
        // An element's first box is its principal box
        if (element && seen.insert(element).second) {
            const Zepra::WebCore::CSSComputedStyle* style = styleOf(element);
            if (style && (style->containerType == "size" || style->containerType == "inline-size")) {
                double w = box.width - box.paddingLeft - box.paddingRight - box.borderLeft - box.borderRight;
                double h = box.height - box.paddingTop - box.paddingBottom - box.borderTop - box.borderBottom;
                Zepra::WebCore::reportContainer(element, style->containerType, style->containerName, w, h);
            }
        }
        for (const LayoutBox& child : box.children) visit(child);
    };
    visit(root);
    if (Zepra::WebCore::endContainerReport()) lastDom = Zepra::WebCore::domMutationVersion();
}

}  // namespace ZepraBrowser
