// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file media_controls.hpp
 * @brief Zepra's own player for <video>/<audio>: paints video frames and
 *        the controls (a floating glass bar: play, seek bar with buffered
 *        range and hover time, time, volume, speed, picture-in-picture,
 *        fullscreen), the full-window and picture-in-picture overlays, and
 *        handles mouse and keyboard (space/k, arrows, j/l, m, f, Escape).
 *
 * Draws through a Painter so it has no tie to the browser's GPU code.
 */
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace nxmedia { class MediaElement; }
namespace Zepra::WebCore { class DOMElement; class MediaRegistry; }

namespace ZepraBrowser::Media {

struct Painter {
    std::function<void(float x, float y, float w, float h, uint32_t rgb, uint8_t a)> rect;
    std::function<void(float x, float y, float w, float h, float r, uint32_t rgb, uint8_t a)> rrect;
    std::function<void(float cx, float cy, float r, uint32_t rgb, uint8_t a)> circle;
    std::function<void(const std::string& s, float x, float baseline, uint32_t rgb, float size)> text;
    std::function<float(const std::string& s, float size)> textWidth;
    /// An SVG icon (24x24 viewBox, drawn in `rgb`)
    std::function<void(const std::string& key, const std::string& svg, float x, float y, float size, uint32_t rgb)> icon;
    /// Upload RGBA pixels: returns the texture (creates one when id is 0)
    std::function<uint32_t(uint32_t id, int w, int h, const uint8_t* rgba)> upload;
    std::function<void(float x, float y, float w, float h, uint32_t texture)> texture;
    std::function<void(float x, float y, float w, float h)> pushClip;
    std::function<void()> popClip;
};

enum class MouseAction { Move, Down, Up, Wheel };

class Controls {
public:
    /// Size a media element lays out at before CSS: a video's intrinsic size
    /// (300x150 until known), an <audio controls> bar
    static void naturalSize(Zepra::WebCore::MediaRegistry* registry, Zepra::WebCore::DOMElement* element,
                            float& w, float& h);
    /// Whether the element is laid out at all (<audio> needs controls)
    static bool rendered(Zepra::WebCore::DOMElement* element);

    /// Start of a frame: forget last frame's hit areas
    void beginFrame(Zepra::WebCore::MediaRegistry* registry, double nowSeconds);

    /// The page that is painted, when it changed since beginFrame (a load that
    /// finished in this frame): forgets the players of the one before
    void setPage(Zepra::WebCore::MediaRegistry* registry);
    /// The pages in frames of that page: their players work like its own
    void setFramePages(std::vector<Zepra::WebCore::MediaRegistry*> registries);
    /// A page is about to be freed: nothing of it is touched again, its
    /// picture-in-picture included
    void forgetPage(const Zepra::WebCore::MediaRegistry* registry);

    /// Paint a media element's box (page coordinates on screen)
    void paintElement(const Painter& p, Zepra::WebCore::DOMElement* element, float x, float y, float w, float h);

    /// Full-window and picture-in-picture players, on top of everything
    void paintOverlays(const Painter& p, float windowW, float windowH, float topInset);

    /// Mouse input; true when the controls used it (the page doesn't get it)
    bool mouse(MouseAction action, float x, float y, float wheelDelta = 0);
    /// Keys for the player under the mouse or in the overlay; true when used.
    /// `key` is a DOM key name ("ArrowLeft", " ", "f", "Escape", ...)
    bool key(const std::string& key, bool ctrlOrMeta);

    /// The page of the player a press at a point, or a key, is for; null: none
    Zepra::WebCore::MediaRegistry* pageAt(float x, float y) const;
    Zepra::WebCore::MediaRegistry* pageOfKeys() const;

    /// The seek or volume bar is held: it keeps the pointer wherever it goes
    bool dragging() const { return drag_ != Part::None; }

    bool fullscreenActive() const { return fullscreen_ != nullptr; }
    void leaveFullscreen() { if (fullscreen_) toggleFullscreen(fullscreen_); }
    /// The full-window player for a video of the current page, or back
    void toggleFullscreen(Zepra::WebCore::DOMElement* el);
    /// The page went away (navigation, tab switch): drop the state of its
    /// players. Picture-in-picture videos play on
    void reset();

    // ---- picture-in-picture: up to kMaxPip videos, at most one per page,
    //      each in a window of its own; they play on while their tabs are in
    //      the background
    static constexpr size_t kMaxPip = 4;
    /// How a picture-in-picture video leaves its window
    enum class PipClose {
        Pause,       ///< the user closed it: the video pauses
        BackToTab,   ///< back to its page, which comes to the front (takePipReturn)
        Keep,        ///< it goes on playing in its page (another took its place)
    };
    bool pipActive() const { return !pips_.empty(); }
    bool pipIn(const Zepra::WebCore::MediaRegistry* page) const;
    bool isPip(const Zepra::WebCore::DOMElement* el) const;
    /// The current page's video into picture-in-picture (a page's own
    /// request, the context menu): true when it is there now. The page's
    /// other one leaves; past kMaxPip the oldest closes, paused.
    bool enterPip(Zepra::WebCore::DOMElement* el);
    /// Picture-in-picture for the video, or back out of it
    void togglePip(Zepra::WebCore::DOMElement* el);
    void closePip(Zepra::WebCore::DOMElement* el, PipClose how);
    /// The media of every open page, the background tabs' too: ends
    /// picture-in-picture for videos that are gone. Call before anything below
    void keepPip(const std::vector<Zepra::WebCore::MediaRegistry*>& open);
    /// Picture-in-picture for the page's largest playing video, or back
    void togglePipShortcut();

    // The windows, by index (0 .. pipCount()-1, oldest first)
    size_t pipCount() const { return pips_.size(); }
    Zepra::WebCore::DOMElement* pipElement(size_t i) const { return i < pips_.size() ? pips_[i].element : nullptr; }
    Zepra::WebCore::MediaRegistry* pipRegistry(size_t i) const { return i < pips_.size() ? pips_[i].registry : nullptr; }
    /// Width / height of the video
    float pipAspect(size_t i);
    /// The platform window it is drawn in: 0 none yet, -1 refused (it is
    /// then drawn in a corner of the browser window by paintOverlays)
    int pipWindow(size_t i) const { return i < pips_.size() ? pips_[i].window : 0; }
    void setPipWindow(size_t i, int window) { if (i < pips_.size()) pips_[i].window = window; }
    /// The entry drawn in `window` (pipCount() when none)
    size_t pipIndexOfWindow(int window) const;
    void paintPip(size_t i, const Painter& p, float w, float h);
    /// Mouse in its window; true when a press was on a control
    bool pipMouse(size_t i, MouseAction action, float x, float y);
    void pipMouseLeft(size_t i);
    void pipPlayPause(size_t i);
    /// Every picture-in-picture window closes (a Local account locking)
    void closeAllPip(PipClose how) { while (!pips_.empty()) closePipAt(pips_.size() - 1, how); }
    /// Once after "back to the page": the page whose tab to show
    Zepra::WebCore::MediaRegistry* takePipReturn();

    /// Wants the next frames painted (an animation is running)
    bool animating() const { return animating_; }

private:
    enum class Part { None, Surface, Play, BigPlay, Seek, Mute, Volume, Speed, SpeedItem, Pip, Fullscreen, ClosePip, BackFromPip };
    struct Hit {
        float x, y, w, h;
        Part part;
        Zepra::WebCore::DOMElement* element;
        float a = 0, b = 0;   // seek/volume: track x and width; speed item: the rate
    };
    struct UiState {   // per element
        Zepra::WebCore::DOMElement* element = nullptr;
        double lastActivity = -10;   // mouse moved over it
        double flash = -10;          // play/pause pulse in the middle
        bool flashPlay = false;
        bool speedMenu = false;
        double lastClick = -10;
        float hoverSeekX = -1;       // mouse over the seek bar (screen x)
        double volumeOpen = -10;
    };

    void paintVideoFrame(const Painter& p, Zepra::WebCore::DOMElement* el, nxmedia::MediaElement& m,
                         float x, float y, float w, float h, bool fill);
    void paintVideoControls(const Painter& p, Zepra::WebCore::DOMElement* el, nxmedia::MediaElement& m,
                            float x, float y, float w, float h, bool overlay);
    void paintAudioControls(const Painter& p, Zepra::WebCore::DOMElement* el, nxmedia::MediaElement& m,
                            float x, float y, float w, float h);
    void paintSeekBar(const Painter& p, Zepra::WebCore::DOMElement* el, nxmedia::MediaElement& m,
                      float x, float y, float w, bool dark);
    void paintSpeedMenu(const Painter& p, Zepra::WebCore::DOMElement* el, nxmedia::MediaElement& m,
                        float anchorX, float anchorY, bool dark);
    void paintStatus(const Painter& p, nxmedia::MediaElement& m, float x, float y, float w, float h);
    UiState& ui(Zepra::WebCore::DOMElement* el);
    nxmedia::MediaElement* media(Zepra::WebCore::DOMElement* el);
    Zepra::WebCore::MediaRegistry* registryOf(Zepra::WebCore::DOMElement* el) const;
    void paintPipContents(const Painter& p, Zepra::WebCore::DOMElement* el, nxmedia::MediaElement& m, float x, float y,
                          float w, float h, float mouseX, float mouseY, std::vector<Hit>& hits);
    void paintPipToggle(const Painter& p, float topInset);
    void addHit(float x, float y, float w, float h, Part part, Zepra::WebCore::DOMElement* el, float a = 0, float b = 0);
    const Hit* hitAt(float x, float y) const;
    void togglePlay(Zepra::WebCore::DOMElement* el);
    void seekFromX(Zepra::WebCore::DOMElement* el, float x, float trackX, float trackW);
    void volumeFromX(Zepra::WebCore::DOMElement* el, float x, float trackX, float trackW);
    Zepra::WebCore::DOMElement* keyTarget() const;
    void closePipAt(size_t i, PipClose how);
    bool controlsVisible(Zepra::WebCore::DOMElement* el, nxmedia::MediaElement& m) const;

    /// Which of the pages in front has the element; null: none
    Zepra::WebCore::MediaRegistry* pageOf(const Zepra::WebCore::DOMElement* el) const;

    Zepra::WebCore::MediaRegistry* registry_ = nullptr;
    std::vector<Zepra::WebCore::MediaRegistry*> framePages_;
    double now_ = 0;
    std::vector<Hit> hits_, building_;
    std::vector<UiState> ui_;
    Zepra::WebCore::DOMElement* fullscreen_ = nullptr;
    struct PipEntry {
        Zepra::WebCore::DOMElement* element = nullptr;
        Zepra::WebCore::MediaRegistry* registry = nullptr;   // its page, maybe in a background tab
        int window = 0;                                       // see pipWindow()
        float mouseX = -1, mouseY = -1;                       // the mouse in its window
        std::vector<Hit> hits;
    };
    std::vector<PipEntry> pips_;
    Zepra::WebCore::MediaRegistry* pipReturn_ = nullptr;
    PipEntry* pipEntry(const Zepra::WebCore::DOMElement* el);
    struct VideoBox { Zepra::WebCore::DOMElement* element; float x, y, w, h; };
    std::vector<VideoBox> videos_;               // painted this frame, without controls of their own
    Zepra::WebCore::DOMElement* hovered_ = nullptr;   // element under the mouse
    Zepra::WebCore::DOMElement* lastUsed_ = nullptr;  // element last clicked
    // dragging the seek or volume slider
    Part drag_ = Part::None;
    Zepra::WebCore::DOMElement* dragElement_ = nullptr;
    float dragTrackX_ = 0, dragTrackW_ = 0;
    bool resumeAfterDrag_ = false;
    float mouseX_ = -1, mouseY_ = -1;
    bool animating_ = false;
};

/// The page Zepra shows for a media file opened directly (a local .mp4 or
/// a URL that is a video/audio file): a full-window player
std::string viewerPage(const std::string& url, bool video, const std::string& title);
/// Whether a URL's extension or a MIME type is media we'd rather play than download
bool isPlayableMedia(const std::string& url, const std::string& mimeType, bool* video = nullptr);

} // namespace ZepraBrowser::Media
