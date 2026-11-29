// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file media_bindings.hpp
 * @brief <video> and <audio> for page scripts: HTMLMediaElement backed by
 *        NXMedia (source/media/nxmedia). Each media element of the page gets
 *        an nxmedia::MediaElement; a JS layer (kMediaShim) defines the
 *        HTMLMediaElement/HTMLVideoElement API on top of a few natives on
 *        the hidden __zepraMedia object, and pump() dispatches the element's
 *        events each frame.
 */

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace nxmedia { class MediaElement; struct FetchResult; }
namespace Zepra::Runtime { class Object; class VM; }

namespace Zepra::WebCore {

class DOMBindings;
class DOMElement;

class MediaRegistry {
public:
    using TaskRunner = std::function<void(const std::function<void()>&, const char* what)>;
    using Fetcher = std::function<void(const std::string& url, std::function<void(nxmedia::FetchResult)> done)>;

    MediaRegistry(Zepra::Runtime::VM* vm, DOMBindings* dom, TaskRunner runTask);
    ~MediaRegistry();
    MediaRegistry(const MediaRegistry&) = delete;
    MediaRegistry& operator=(const MediaRegistry&) = delete;

    /// How media resources are fetched (the page's network; relative URLs
    /// resolve against the page)
    void setFetcher(Fetcher fetcher) { fetcher_ = std::move(fetcher); }

    /// The JS layer, evaluated after the platform shims
    static const char* shimSource();

    /// Main thread, every frame: finds new media elements, reads their
    /// markup (src, <source>, autoplay, loop, preload), advances playback
    /// and dispatches events
    void pump();

    /// The playback object of a media element (null if it has none yet)
    nxmedia::MediaElement* find(const DOMElement* element);
    /// ...making one if needed
    nxmedia::MediaElement* ensure(DOMElement* element);

    /// Every media element of the page, for DevTools
    struct Entry { DOMElement* element; nxmedia::MediaElement* media; };
    std::vector<Entry> elements();

    /// Texture of a <video>'s current frame, owned by whoever paints it
    struct PaintState { uint32_t textureId = 0; uint64_t version = 0; };
    PaintState* paintState(const DOMElement* element);
    void setTextureReleaser(std::function<void(uint32_t)> releaser) { releaseTexture_ = std::move(releaser); }

    /// A media file the browser already fetched (a video opened directly):
    /// the next fetch of that URL is served from it
    static void stashResource(const std::string& url, const std::string& body, const std::string& mimeType);
    /// The stashed bytes of `url`, if any
    static bool takeStashed(const std::string& url, std::string& body, std::string& mimeType);

    /// Dispatch an event to a media element's page listeners now (the
    /// player controls use it for user actions such as fullscreen)
    void dispatch(DOMElement* element, const std::string& type);

private:
    struct Item;
    Zepra::Runtime::VM* vm_;
    DOMBindings* dom_;
    TaskRunner runTask_;
    Fetcher fetcher_;
    Zepra::Runtime::Object* root_ = nullptr;   // keeps wrappers of media elements alive
    std::unordered_map<const DOMElement*, std::unique_ptr<Item>> items_;
    std::vector<const DOMElement*> order_;     // creation order
    uint64_t scannedVersion_ = ~0ull;
    int nextId_ = 1;
    std::function<void(uint32_t)> releaseTexture_;

    void installNatives();
    void scanDocument();
    void syncMarkup(Item& item);
    void forget(const DOMElement* element);
    Item* itemFor(const Zepra::Runtime::Object* wrapper);
};

} // namespace Zepra::WebCore
