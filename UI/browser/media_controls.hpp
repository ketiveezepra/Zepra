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

    /// Paint a media element's box (page coordinates on screen)
    void paintElement(const Painter& p, Zepra::WebCore::DOMElement* element, float x, float y, float w, float h);

    /// Full-window and picture-in-picture players, on top of everything
    void paintOverlays(const Painter& p, float windowW, float windowH, float topInset);

    /// Mouse input; true when the controls used it (the page doesn't get it)
    bool mouse(MouseAction action, float x, float y, float wheelDelta = 0);
    /// Keys for the player under the mouse or in the overlay; true when used.
    /// `key` is a DOM key name ("ArrowLeft", " ", "f", "Escape", ...)
    bool key(const std::string& key, bool ctrlOrMeta);

    bool fullscreenActive() const { return fullscreen_ != nullptr; }
    void leaveFullscreen() { if (fullscreen_) toggleFullscreen(fullscreen_); }
    bool pipActive() const { return pip_ != nullptr; }
    bool pipIn(const Zepra::WebCore::MediaRegistry* page) const { return pip_ && pipRegistry_ == page; }
    /// The page went away (navigation, tab switch): drop the state of its
    /// players. A picture-in-picture video plays on
    void reset();

    /// The media of every open page, the background tabs' too: ends
    /// picture-in-picture when its video is gone. Call before anything below
    void keepPip(const std::vector<Zepra::WebCore::MediaRegistry*>& open);
    /// Picture-in-picture for the page's largest playing video, or back
    void togglePipShortcut();
    /// Width / height of the picture-in-picture video
    float pipAspect();
    /// It has a window of its own: paintOverlays() leaves it to paintPip()
    void setPipWindow(bool own) { pipWindow_ = own; }
    void paintPip(const Painter& p, float w, float h);
    /// Mouse in that window; true when a press was on a control
    bool pipMouse(MouseAction action, float x, float y);
    void pipMouseLeft() { pipX_ = pipY_ = -1; }
    void pipPlayPause() { togglePlay(pip_); }
    /// Back to the page; `pause` when the user closed it
    void closePip(bool pause);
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
    Zepra::WebCore::MediaRegistry* registryOf(Zepra::WebCore::DOMElement* el) const {
        return el && el == pip_ ? pipRegistry_ : registry_;
    }
    void paintPipContents(const Painter& p, nxmedia::MediaElement& m, float x, float y, float w, float h,
                          float mouseX, float mouseY, std::vector<Hit>& hits);
    void paintPipToggle(const Painter& p, float topInset);
    void addHit(float x, float y, float w, float h, Part part, Zepra::WebCore::DOMElement* el, float a = 0, float b = 0);
    const Hit* hitAt(float x, float y) const;
    void togglePlay(Zepra::WebCore::DOMElement* el);
    void seekFromX(Zepra::WebCore::DOMElement* el, float x, float trackX, float trackW);
    void volumeFromX(Zepra::WebCore::DOMElement* el, float x, float trackX, float trackW);
    void toggleFullscreen(Zepra::WebCore::DOMElement* el);
    void togglePip(Zepra::WebCore::DOMElement* el);
    Zepra::WebCore::DOMElement* keyTarget() const;
    bool controlsVisible(Zepra::WebCore::DOMElement* el, nxmedia::MediaElement& m) const;

    Zepra::WebCore::MediaRegistry* registry_ = nullptr;
    double now_ = 0;
    std::vector<Hit> hits_, building_;
    std::vector<UiState> ui_;
    Zepra::WebCore::DOMElement* fullscreen_ = nullptr;
    Zepra::WebCore::DOMElement* pip_ = nullptr;
    Zepra::WebCore::MediaRegistry* pipRegistry_ = nullptr;   // its page, maybe in a background tab
    Zepra::WebCore::MediaRegistry* pipReturn_ = nullptr;
    bool pipLeft_ = false;                       // it ended in a background tab: tell the page later
    Zepra::WebCore::DOMElement* pipLeftElement_ = nullptr;
    bool pipWindow_ = false;
    float pipX_ = -1, pipY_ = -1;                // the mouse in its window
    std::vector<Hit> pipHits_;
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
