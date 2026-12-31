#pragma once

// A tab's media as the browser sees it: the speaker in the tab strip and tab
// muting (the page's own muted and volume stay as they are), the autoplay
// policy and picture-in-picture requests of each page, the rows a
// <video>/<audio> adds to the context menu, and document.visibilityState.
// The rules themselves are in tab_audio.hpp; the player in media_controls.cpp.
//
// Included once into zepra_browser.cpp, after browser_menus.hpp.

namespace TA = ZepraBrowser::TabAudio;

static TA::AudibleTracker g_tabAudible;

/// The media of a tab's page (the active tab's is in the page globals)
static Zepra::WebCore::MediaRegistry* tabMedia(const Tab& tab) {
    ScriptContext* scripts = tab.id == g_activeTabId ? g_scriptContext.get() : tab.scriptContext.get();
    return scripts ? scripts->media() : nullptr;
}

/// ... and those of its frames
static std::vector<Zepra::WebCore::MediaRegistry*> allTabMedia(const Tab& tab) {
    std::vector<Zepra::WebCore::MediaRegistry*> pages = frameMedia(tab.id);
    if (Zepra::WebCore::MediaRegistry* media = tabMedia(tab)) pages.push_back(media);
    return pages;
}

/// Whether the tab plays sound (or did a moment ago): checked every
/// AudibleTracker::kRecheckMs
static bool tabIsAudible(int tabId) {
    Tab* tab = tabById(tabId);
    if (!tab) return false;
    const double now = steadyMs();
    if (g_tabAudible.due(tabId, now)) {
        bool audible = false;
        for (Zepra::WebCore::MediaRegistry* media : allTabMedia(*tab)) audible = audible || media->audible();
        g_tabAudible.update(tabId, audible, now);
    }
    return g_tabAudible.recentlyAudible(tabId, now);
}

static TA::Icon tabAudioIcon(int tabId) {
    Tab* tab = tabById(tabId);
    if (!tab) return TA::Icon::Quiet;
    return TA::iconFor(tab->muted, tabIsAudible(tabId));
}

/// When a tab's speaker may change next: while one shows, its sound is checked again
static double nextTabAudioCheckMs() {
    const double now = steadyMs();
    for (const Tab& tab : g_tabs) {
        if (g_tabAudible.recentlyAudible(tab.id, now)) return now + TA::AudibleTracker::kRecheckMs;
    }
    return std::numeric_limits<double>::infinity();
}

static bool tabMuted(int tabId) {
    Tab* tab = tabById(tabId);
    return tab && tab->muted;
}

/// Mutes or unmutes everything the tab plays, now and after it navigates
static void setTabMuted(int tabId, bool muted) {
    Tab* tab = tabById(tabId);
    if (!tab) return;
    tab->muted = muted;
    for (Zepra::WebCore::MediaRegistry* media : allTabMedia(*tab)) media->setTabMuted(muted);
    NXRender::requestFrame();
}

static void toggleTabMuted(int tabId) { setTabMuted(tabId, !tabMuted(tabId)); }

/// Whether the page `pageId` (a tab's, a frame's) may start playing sound
/// without a click now. A click on the page around a frame counts for it when
/// that page lets it (a poster that makes way for the player's frame).
static bool pageMayPlaySound(int pageId, const std::string& pageUrl) {
    if (inPageProcess()) return ToBrowser::mayPlaySound() || ZepraBrowser::UA::hasBeenActive(pageId);
    const std::string site = siteOfUrl(pageUrl);
    const bool siteAllowed =
        !site.empty() && g_sitePermissions.get(site, UD::SitePermission::Autoplay) == UD::PermissionSetting::Allow;
    // A media file opened directly plays in the browser's own player page
    const bool browserPage = pageUrl.rfind("zepra:", 0) == 0 || ZepraBrowser::Media::isPlayableMedia(pageUrl, "");
    if (TA::mayPlayAudible(TA::autoplayFromString(g_settings.autoplay), siteAllowed,
                           ZepraBrowser::UA::hasBeenActive(pageId), browserPage))
        return true;
    const FramePage* frame = framePage(pageId);
    return frame && frameGetsAutoplay(*frame) && pageMayPlaySound(frame->parent, urlOfPage(frame->parent));
}

/// The size a new picture-in-picture window opens at (the platform's first
/// size: a third of the browser window, 320 to 640 wide)
static void pipOpeningSize(Zepra::WebCore::MediaRegistry* media, Zepra::WebCore::DOMElement* el, int& w, int& h) {
    w = std::clamp(g_width / 3, 320, 640);
    float aspect = 16.0f / 9.0f;
    if (nxmedia::MediaElement* m = media ? media->find(el) : nullptr) {
        if (m->videoWidth() && m->videoHeight()) aspect = float(m->videoWidth()) / float(m->videoHeight());
    }
    h = std::max(1, (int)std::lround(w / aspect));
}

/// A new page's media: the tab's mute, the autoplay policy, and its
/// requestPictureInPicture() / exitPictureInPicture()
static void installPageMedia(ScriptContext& scripts, int tabId, const std::string& pageUrl, int pageId) {
    Zepra::WebCore::MediaRegistry* media = scripts.media();
    if (!media) return;
    media->setTabMuted(inPageProcess() || tabMuted(tabId));   // (a page process has no sound yet)
    media->setAudiblePlaybackPolicy([pageId, pageUrl] { return pageMayPlaySound(pageId, pageUrl); });
    media->setPipHandler([tabId, pageId, media](Zepra::WebCore::DOMElement* el, bool enter) {
        using Answer = Zepra::WebCore::MediaRegistry::PipAnswer;
        using PipClose = ZepraBrowser::Media::Controls::PipClose;
        if (inPageProcess()) return Answer{"NotAllowedError"};
        if (!enter) {
            g_mediaControls.closePip(el, PipClose::Keep);
            return Answer{};
        }
        // Only the page in front, and only right after the user clicked or typed in it
        if (!tabInFront(tabId) || !ZepraBrowser::UA::hasTransientActivation(pageId)) return Answer{"NotAllowedError"};
        if (!g_mediaControls.enterPip(el)) return Answer{"InvalidStateError"};
        Answer answer;
        pipOpeningSize(media, el, answer.width, answer.height);
        NXRender::requestFrame();
        return answer;
    });
}

// -- The video and audio rows of the context menu --------------------------------

/// The element, if it is still the page in front's, or one of its frames'
static nxmedia::MediaElement* liveMedia(Zepra::WebCore::MediaRegistry* media, Zepra::WebCore::DOMElement* el) {
    const Tab* tab = tabById(frontTabId());
    if (!media || !tab) return nullptr;
    const std::vector<Zepra::WebCore::MediaRegistry*> pages = allTabMedia(*tab);
    return std::find(pages.begin(), pages.end(), media) != pages.end() ? media->find(el) : nullptr;
}

static void appendVideoMenuItems(ZepraBrowser::ContextMenu& menu, const CM::ContextInfo& info) {
    Zepra::WebCore::DOMElement* el = info.mediaEl;
    Zepra::WebCore::MediaRegistry* media = g_scriptContext ? g_scriptContext->media() : nullptr;
    nxmedia::MediaElement* m = el && media ? media->find(el) : nullptr;
    if (!m) return;
    const bool video = info.mediaIsVideo;
    auto act = [media, el, pageId = g_activeTabId](std::function<void(nxmedia::MediaElement&)> f) {
        return [media, el, pageId, f = std::move(f)] {
            notifyPageActivation(pageId);   // the user chose it: a gesture on the page
            if (nxmedia::MediaElement* now = liveMedia(media, el)) f(*now);
            NXRender::requestFrame();
        };
    };
    auto toggleAttribute = [media, el](const char* name) {
        return [media, el, name] {
            if (!liveMedia(media, el)) return;
            if (el->hasAttribute(name)) el->removeAttribute(name);
            else el->setAttribute(name, "");
            Zepra::WebCore::noteDomMutation();   // the controls change the box
            NXRender::requestFrame();
        };
    };
    const bool paused = m->paused() || m->ended();
    menu.add(paused ? "Play" : "Pause", act([](nxmedia::MediaElement& now) {
        if (now.paused() || now.ended()) now.play();
        else now.pause();
    }));
    menu.add(m->muted() ? "Unmute" : "Mute", act([](nxmedia::MediaElement& now) { now.setMuted(!now.muted()); }));
    menu.add("Loop", toggleAttribute("loop")).checked = el->hasAttribute("loop");
    menu.add("Show Controls", toggleAttribute("controls")).checked = el->hasAttribute("controls");
    if (!video) return;
    if (!el->hasAttribute("disablepictureinpicture")) {
        const bool inPip = g_mediaControls.isPip(el);
        menu.add(inPip ? "Exit Picture in Picture" : "Enter Picture in Picture", [media, el] {
            if (!liveMedia(media, el)) return;
            g_mediaControls.togglePip(el);
            NXRender::requestFrame();
        }, inPip || m->videoWidth() > 0);
    }
    const bool full = g_mediaControls.fullscreenActive();
    menu.add(full ? "Exit Full Screen" : "Enter Full Screen", [media, el] {
        if (!liveMedia(media, el)) return;
        g_mediaControls.toggleFullscreen(el);
        NXRender::requestFrame();
    }, m->videoWidth() > 0 || full);
}

// The menus' hooks (browser_menus.hpp), set before the first menu opens
static const bool g_tabMediaHooksSet = [] {
    g_mediaMenuItems = appendVideoMenuItems;
    g_tabIsMuted = tabMuted;
    g_setTabMuted = setTabMuted;
    return true;
}();

// -- document.visibilityState -------------------------------------------------------

/// The page in front is visible while the browser window is (not minimised or
/// covered); pages of background tabs are hidden (saveActiveTabState)
static void syncPageVisibility() {
    if (g_scriptContext) g_scriptContext->setVisible(NXRender::windowVisible());
}
