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
