#pragma once

// Picture-in-picture: a video in a small window of its own that stays above
// other apps, moved by dragging and resized at its edges. It plays on while
// its tab is in the background. Included once into zepra_browser.cpp, after
// the panels; the player itself is media_controls.cpp.

// Every open page's media: the video ends with its page
static void keepPictureInPicture() {
    std::vector<Zepra::WebCore::MediaRegistry*> open;
    if (g_scriptContext && g_scriptContext->media()) open.push_back(g_scriptContext->media());
    for (const Tab& tab : g_tabs) {
        if (tab.scriptContext && tab.scriptContext->media()) open.push_back(tab.scriptContext->media());
    }
    g_mediaControls.keepPip(open);
}

// A background tab's scripts are paused, but a page that streams its video
// (Media Source) has to keep fetching it: the page of the video in the window
// runs on, at the slower pace of a background tab, without animation frames.
// Its globals stand in for the page in front meanwhile, so what its scripts
// measure and style is its own.
static void stepPictureInPicturePage() {
    static double lastMs = 0;
    keepPictureInPicture();
    if (!g_mediaControls.pipActive() || steadyMs() - lastMs < 50) return;
    size_t index = g_tabs.size();
    for (size_t i = 0; i < g_tabs.size(); ++i) {
        const auto& scripts = g_tabs[i].scriptContext;
        if (g_tabs[i].id != g_activeTabId && scripts && g_mediaControls.pipIn(scripts->media())) index = i;
    }
    if (index == g_tabs.size() || !g_tabs[index].document) return;
    lastMs = steadyMs();

    const int pageId = g_tabs[index].id;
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
    const auto frontLines = g_styledLines;
    auto* frontFocus = g_focusedBox;
    const auto frontCanvas = std::make_tuple(g_hasCanvasBg, g_canvasBgColor, g_canvasBgAlpha);

    swapPage();
    g_activeTabId = pageId;
    g_currentUrl = g_tabs[index].url;
    g_focusedBox = nullptr;
    Zepra::WebCore::interactionState() = {};
    if (g_tabs[index].changedInBackground) Zepra::WebCore::noteDomMutation();
    g_layoutDomVersion = Zepra::WebCore::domMutationVersion() - (g_tabs[index].changedInBackground ? 1 : 0);
    g_scriptContext->processTimers();
    const bool changed = Zepra::WebCore::domMutationVersion() != g_layoutDomVersion;
    // Nothing paints these boxes: removed nodes can go once they are laid out anew
    if (!changed) g_scriptContext->releaseDetachedNodes();
    swapPage();

    for (Tab& tab : g_tabs) if (tab.id == pageId) tab.changedInBackground = changed;
    g_activeTabId = frontId;
    g_currentUrl = frontUrl;
    g_displayUrl = frontAddress;
    g_addressInput = frontTyped;
    Zepra::WebCore::interactionState() = frontInteraction;
    g_styledLines = frontLines;
    g_focusedBox = frontFocus;
    std::tie(g_hasCanvasBg, g_canvasBgColor, g_canvasBgAlpha) = frontCanvas;
    // The changes were not the front page's
    g_layoutDomVersion = frontClean ? Zepra::WebCore::domMutationVersion() : frontLaidOut;
}

static bool pictureInPictureInput(const NXRender::FloatingEvent& event) {
    using Type = NXRender::FloatingEvent::Type;
    keepPictureInPicture();   // its tab may have closed since the last frame
    if (!g_mediaControls.pipActive()) return false;
    switch (event.type) {
    case Type::Move: g_mediaControls.pipMouse(ZepraBrowser::Media::MouseAction::Move, event.x, event.y); break;
    case Type::Press: return g_mediaControls.pipMouse(ZepraBrowser::Media::MouseAction::Down, event.x, event.y);
    case Type::Leave: g_mediaControls.pipMouseLeft(); break;
    case Type::Close: g_mediaControls.closePip(true); break;
    case Type::Key:
        if (event.key == NXRender::KeyCode::Space) g_mediaControls.pipPlayPause();
        else if (event.key == NXRender::KeyCode::Escape) g_mediaControls.closePip(false);
        break;
    case Type::Release: break;
    }
    return false;
}

// The end of a frame: opens, draws or closes the window
static void paintPictureInPicture() {
    static bool open = false;
    static bool refused = false;   // no such window here: the player stays in the page's corner
    if (auto* page = g_mediaControls.takePipReturn()) {
        for (const Tab& tab : g_tabs) {   // back to the video's tab
            if (tab.scriptContext && tab.scriptContext->media() == page) {
                onSelectTab(tab.id);
                break;
            }
        }
    }
    if (!g_mediaControls.pipActive()) {
        if (open) NXRender::closeFloatingWindow();
        open = refused = false;
        return;
    }
    if (!open && !refused) {
        open = NXRender::openFloatingWindow("Picture-in-Picture", g_mediaControls.pipAspect(), pictureInPictureInput);
        refused = !open;
        g_mediaControls.setPipWindow(open);
        std::cout << "[Media] Picture-in-picture " << (open ? "window opened" : "in the page: no floating window here") << std::endl;
    }
    int w = 0, h = 0;
    if (!open || !NXRender::beginFloatingFrame(w, h)) return;
    g_nxGpu.setViewport(0, 0, w, h);
    g_nxGpu.beginFrame();
    g_mediaControls.paintPip(mediaPainter(), (float)w, (float)h);
    NXRender::endFloatingFrame();
    g_nxGpu.setViewport(0, 0, g_width, g_height);
}
