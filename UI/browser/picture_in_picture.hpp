#pragma once

// Picture-in-picture: videos in small windows of their own that stay above
// other apps, moved by dragging (let go, they settle in a screen corner) and
// resized at their edges. Several can be open, one per page; each plays on
// while its tab is in the background. Background tabs that play media keep
// running at a background pace, so a playlist moves on and `loop` restarts.
// Included once into zepra_browser.cpp, after the panels; the player itself is
// media_controls.cpp.

// Every open page's media: a video ends with its page
static bool jsDialogModalRunning();   // page_dialogs.hpp

static void keepPictureInPicture() {
    std::vector<Zepra::WebCore::MediaRegistry*> open;
    if (g_scriptContext && g_scriptContext->media()) open.push_back(g_scriptContext->media());
    for (const Tab& tab : g_tabs) {
        if (tab.scriptContext && tab.scriptContext->media()) open.push_back(tab.scriptContext->media());
        for (Zepra::WebCore::MediaRegistry* media : frameMedia(tab.id)) open.push_back(media);
    }
    g_mediaControls.keepPip(open);
}

// Runs `work` with a background tab's page in the page globals, so what its
// scripts measure and style is its own; the page in front comes back after.
static void runInBackgroundPage(size_t index, const std::function<void()>& work) {
    const int pageId = g_tabs[index].id;
    NoScriptPause noPause;   // DevTools shows the page in front
    auto swapPage = [pageId] {
        for (Tab& tab : g_tabs) {
            if (tab.id != pageId) continue;
            std::swap(g_document, tab.document);
            std::swap(g_cssEngine, tab.cssEngine);
            std::swap(g_layoutRoot, tab.layoutRoot);
            std::swap(g_scriptContext, tab.scriptContext);
        }
    };
    const int frontId = g_activeTabId;
    const uint64_t frontLaidOut = g_layoutDomVersion;
    const bool frontClean = Zepra::WebCore::domMutationVersion() == frontLaidOut;
    const std::string frontUrl = g_currentUrl, frontAddress = g_displayUrl, frontTyped = g_addressInput;
    const auto frontInteraction = Zepra::WebCore::interactionState();
    auto* frontFocus = g_focusedBox;
    const auto frontCanvas = std::make_tuple(g_hasCanvasBg, g_canvasBgColor, g_canvasBgAlpha);

    const std::string url = shownUrl(g_tabs[index]);
    swapPage();
    g_activeTabId = pageId;
    g_currentUrl = url;
    g_focusedBox = nullptr;
    Zepra::WebCore::interactionState() = {};
    if (g_tabs[index].changedInBackground) Zepra::WebCore::noteDomMutation();
    g_layoutDomVersion = Zepra::WebCore::domMutationVersion() - (g_tabs[index].changedInBackground ? 1 : 0);
    g_backgroundTurnTabId = pageId;
    work();
    g_backgroundTurnTabId = 0;
    const bool changed = Zepra::WebCore::domMutationVersion() != g_layoutDomVersion;
    // Nothing paints these boxes: removed nodes can go once they are laid out anew
    if (!changed && g_scriptContext) g_scriptContext->releaseDetachedNodes();
    swapPage();

    for (Tab& tab : g_tabs) if (tab.id == pageId) tab.changedInBackground = changed;
    g_activeTabId = frontId;
    g_currentUrl = frontUrl;
    g_displayUrl = frontAddress;
    g_addressInput = frontTyped;
    Zepra::WebCore::interactionState() = frontInteraction;
    g_focusedBox = frontFocus;
    std::tie(g_hasCanvasBg, g_canvasBgColor, g_canvasBgAlpha) = frontCanvas;
    // The changes were not the front page's
    g_layoutDomVersion = frontClean ? Zepra::WebCore::domMutationVersion() : frontLaidOut;
}

static bool tabInFront(int tabId) { return tabId == frontTabId() && tabId != g_backgroundTurnTabId; }

// How often a background page runs: one in a picture-in-picture window often
// enough to keep a streamed video fed (Media Source), one playing sound often
// enough for its media events, with its timers once a second
constexpr double kPipPageStepMs = 50;
constexpr double kPlayingPageStepMs = 250;
constexpr double kBackgroundTimersMs = 1000;

struct BackgroundPageClock { double stepAt = 0, timersAt = 0; };
static std::unordered_map<int, BackgroundPageClock> g_backgroundPages;

/// Whether a background tab's page runs now and then (it plays, is in a window,
/// or another page changed the storage they share)
static bool backgroundPageRuns(const Tab& tab, bool* inPip = nullptr) {
    if (tab.id == g_activeTabId || !tab.scriptContext || !tab.document || scriptPausedIn(tab.id)) return false;
    std::vector<Zepra::WebCore::MediaRegistry*> pages = frameMedia(tab.id);
    if (tab.scriptContext->media()) pages.push_back(tab.scriptContext->media());
    bool pip = false, playing = false;
    for (Zepra::WebCore::MediaRegistry* media : pages) {
        pip = pip || g_mediaControls.pipIn(media);
        playing = playing || media->playing();
    }
    if (inPip) *inPip = pip;
    return pip || playing || (!tab.scriptContext->scriptsHeld() && storageBroker().newsWaitsFor(tab.id));
}

static void stepBackgroundPages() {
    keepPictureInPicture();
    const double now = steadyMs();
    for (auto it = g_backgroundPages.begin(); it != g_backgroundPages.end();) {   // closed tabs
        const bool open = std::any_of(g_tabs.begin(), g_tabs.end(), [&](const Tab& t) { return t.id == it->first; });
        it = open ? std::next(it) : g_backgroundPages.erase(it);
    }
    for (size_t i = 0; i < g_tabs.size(); ++i) {
        bool pip = false;
        if (!backgroundPageRuns(g_tabs[i], &pip)) {
            // (until its next turn is due: news that keeps coming does not make it run more often)
            const auto clock = g_backgroundPages.find(g_tabs[i].id);
            if (clock != g_backgroundPages.end() && now >= clock->second.stepAt) g_backgroundPages.erase(clock);
            continue;
        }
        BackgroundPageClock& clock = g_backgroundPages[g_tabs[i].id];
        if (now < clock.stepAt) continue;
        clock.stepAt = now + (pip ? kPipPageStepMs : kPlayingPageStepMs);
        const bool timers = pip || now >= clock.timersAt;
        if (timers) clock.timersAt = now + kBackgroundTimersMs;
        runInBackgroundPage(i, [timers] {
            g_scriptContext->backgroundTick(timers);
            tickBackgroundFrames(timers);
        });
    }
}

/// When a background page runs next (+infinity: none does)
static double nextBackgroundStepMs() {
    double next = std::numeric_limits<double>::infinity();
    for (const Tab& tab : g_tabs) {
        if (!backgroundPageRuns(tab)) continue;
        auto it = g_backgroundPages.find(tab.id);
        next = std::min(next, it == g_backgroundPages.end() ? steadyMs() : it->second.stepAt);
    }
    return next;
}

static bool pictureInPictureInput(int window, const NXRender::FloatingEvent& event) {
    using Type = NXRender::FloatingEvent::Type;
    using ZepraBrowser::Media::MouseAction;
    keepPictureInPicture();   // its tab may have closed since the last frame
    const size_t i = g_mediaControls.pipIndexOfWindow(window);
    if (i >= g_mediaControls.pipCount()) return false;
    NXRender::requestFrame();
    // A page's alert/confirm/prompt is waiting: its script is stopped in the
    // middle of a call, so nothing may play, pause, close or switch tabs
    // under it. The window's controls work again once the dialog closes.
    if (jsDialogModalRunning() && (event.type == Type::Press || event.type == Type::Key || event.type == Type::Close))
        return true;
    if (event.type == Type::Press || event.type == Type::Key) {
        // The user works the video's page through its window: a gesture there (it may play sound)
        Zepra::WebCore::MediaRegistry* page = g_mediaControls.pipRegistry(i);
        for (const Tab& tab : g_tabs) {
            ScriptContext* scripts = tab.id == g_activeTabId ? g_scriptContext.get() : tab.scriptContext.get();
            if (scripts && scripts->media() == page) ZepraBrowser::UA::notifyActivation(tab.id);
        }
        if (const int frame = frameOfMedia(page)) notifyPageActivation(frame);
    }
    switch (event.type) {
    case Type::Move: g_mediaControls.pipMouse(i, MouseAction::Move, event.x, event.y); break;
    case Type::Press: return g_mediaControls.pipMouse(i, MouseAction::Down, event.x, event.y);
    case Type::Leave: g_mediaControls.pipMouseLeft(i); break;
    case Type::Close:
        g_mediaControls.closePip(g_mediaControls.pipElement(i), ZepraBrowser::Media::Controls::PipClose::Pause);
        break;
    case Type::Key:
        if (event.key == NXRender::KeyCode::Space) g_mediaControls.pipPlayPause(i);
        else if (event.key == NXRender::KeyCode::Escape)
            g_mediaControls.closePip(g_mediaControls.pipElement(i), ZepraBrowser::Media::Controls::PipClose::BackToTab);
        break;
    case Type::Release: break;
    }
    return false;
}

// The end of a frame: opens, draws and closes the windows
static void paintPictureInPicture() {
    static std::vector<int> open;   // the platform windows open now
    // Back to the video's tab: never while a dialog holds a script (it stays asked for)
    if (auto* page = jsDialogModalRunning() ? nullptr : g_mediaControls.takePipReturn()) {
        if (const int frame = frameOfMedia(page)) onSelectTab(tabOfPage(frame));
        else for (const Tab& tab : g_tabs) {   // back to the video's tab
            if (tab.scriptContext && tab.scriptContext->media() == page) {
                onSelectTab(tab.id);
                break;
            }
            if (tab.id == g_activeTabId && g_scriptContext && g_scriptContext->media() == page) break;
        }
    }
    keepPictureInPicture();
    // Windows whose video left
    for (auto it = open.begin(); it != open.end();) {
        if (g_mediaControls.pipIndexOfWindow(*it) < g_mediaControls.pipCount()) { ++it; continue; }
        NXRender::closeFloatingWindow(*it);
        it = open.erase(it);
    }
    for (size_t i = 0; i < g_mediaControls.pipCount(); ++i) {
        if (g_mediaControls.pipWindow(i) != 0) continue;
        auto window = std::make_shared<int>(0);
        int id = NXRender::openFloatingWindow("Picture-in-Picture", g_mediaControls.pipAspect(i),
                                              [window](const NXRender::FloatingEvent& e) {
                                                  return pictureInPictureInput(*window, e);
                                              });
        *window = id;
        g_mediaControls.setPipWindow(i, id > 0 ? id : -1);   // none here: drawn in the page's corner
        if (id > 0) open.push_back(id);
        else std::cerr << "[Media] Picture-in-picture: no floating window here, shown in the page" << std::endl;
    }
    for (size_t i = 0; i < g_mediaControls.pipCount(); ++i) {
        const int id = g_mediaControls.pipWindow(i);
        int w = 0, h = 0;
        if (id <= 0 || !NXRender::beginFloatingFrame(id, w, h)) continue;
        if (auto* page = g_mediaControls.pipRegistry(i)) page->notePipSize(w, h);
        g_nxGpu.setViewport(0, 0, w, h);
        g_nxGpu.beginFrame();
        g_mediaControls.paintPip(i, mediaPainter(), (float)w, (float)h);
        NXRender::endFloatingFrame(id);
    }
    g_nxGpu.setViewport(0, 0, g_width, g_height);
}
