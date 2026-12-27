// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * webcore_media_tests.cpp - <audio>/<video> for page scripts: the
 * HTMLMediaElement API backed by NXMedia, its events and play() promises,
 * new Audio(), markup-only elements (autoplay, <source>), and errors.
 */

#include <gtest/gtest.h>

#include "browser/dom.hpp"
#include "html/html_parser.hpp"
#include "nxmedia/media_element.h"
#include "nxmedia/player.h"
#include "scripting/media_bindings.hpp"
#include "scripting/script_context.hpp"
#include "media_controls.hpp"

#include <chrono>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

int g_width = 1280;
int g_height = 800;

using namespace Zepra::WebCore;

namespace {

std::string wav(uint32_t rate, size_t frames) {
    std::string v;
    auto u32 = [&](uint32_t x) { for (int i = 0; i < 4; ++i) v.push_back(char(x >> (8 * i))); };
    auto u16 = [&](uint16_t x) { v.push_back(char(x)); v.push_back(char(x >> 8)); };
    uint32_t bytes = uint32_t(frames * 2);
    v += "RIFF"; u32(36 + bytes); v += "WAVEfmt "; u32(16);
    u16(1); u16(1); u32(rate); u32(rate * 2); u16(2); u16(16);
    v += "data"; u32(bytes);
    v.append(bytes, '\0');
    return v;
}

struct Page {
    std::unique_ptr<DOMDocument> doc;
    std::unique_ptr<ScriptContext> script;
    std::vector<std::string> console;
    std::map<std::string, std::string> files;   // url -> body

    explicit Page(const std::string& html) {
        nxmedia::MediaPlayer::setAudioOutputEnabled(false);
        files["a.wav"] = wav(8000, 2400);      // 0.3 s
        files["long.wav"] = wav(8000, 80000);  // 10 s
        HTMLParser parser;
        doc = parser.parse(html);
        script = std::make_unique<ScriptContext>();
        script->setConsoleHandler([this](const std::string& level, const std::string& message) {
            console.push_back(level + ": " + message);
        });
        script->setFetchHandler([this](const FetchRequest& req, FetchDone done) {
            FetchResponse r;
            r.url = req.url;
            auto it = files.find(req.url);
            if (it == files.end()) { r.status = 404; r.statusText = "Not Found"; }
            else { r.status = 200; r.body = it->second; r.headers = {{"Content-Type", "audio/wav"}}; }
            std::thread([done, r] { done(r); }).detach();
        });
        script->initialize(doc.get());
    }

    std::string eval(const std::string& code) {
        ScriptResult r = script->evaluate(code, "test.js");
        EXPECT_TRUE(r.success) << r.error << "\n  in: " << code;
        return r.success ? r.value : "<error: " + r.error + ">";
    }

    // Run the event loop until `cond` (a JS expression) is true. A
    // background tab's loop (`background`) runs no timers.
    bool until(const std::string& cond, double seconds = 3, bool background = false) {
        auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (std::chrono::steady_clock::now() < end) {
            if (background) script->backgroundTick(false);
            else script->processTimers();
            if (eval(cond) == "true") return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        ADD_FAILURE() << "timed out waiting for " << cond << "\n  events: " << eval("String(window.log)");
        return false;
    }
};

const char* kLog = R"(
  window.log = [];
  window.watch = function (el) {
    ['loadstart','durationchange','loadedmetadata','loadeddata','canplay','canplaythrough','play','playing',
     'waiting','pause','ended','seeking','seeked','volumechange','ratechange','error','emptied','abort'].forEach(function (t) {
      el.addEventListener(t, function () { log.push(t); });
    });
  };
)";

}  // namespace

TEST(Media, CanPlayTypeAndConstants) {
    Page page("<body></body>");
    EXPECT_EQ(page.eval("document.createElement('audio').canPlayType('audio/wav')"), "probably");
    EXPECT_EQ(page.eval("document.createElement('audio').canPlayType('audio/flac')"), "probably");
    EXPECT_EQ(page.eval("document.createElement('video').canPlayType('video/x-nothing')"), "");
    EXPECT_EQ(page.eval("[HTMLMediaElement.HAVE_ENOUGH_DATA, HTMLMediaElement.NETWORK_NO_SOURCE].join()"), "4,3");
    EXPECT_EQ(page.eval("var a = new Audio(); [a.paused, a.readyState, a.networkState, isNaN(a.duration), a.error, a.volume, a.buffered.length].join()"),
              "true,0,0,true,,1,0");
}

TEST(Media, NewAudioPlaysToTheEndWithEventsAndPromise) {
    Page page("<body></body>");
    page.eval(kLog);
    page.eval("var a = new Audio('a.wav'); watch(a); window.result = 'pending';"
              "a.play().then(function () { result = 'resolved'; }, function (e) { result = 'rejected ' + e.name; });");
    ASSERT_TRUE(page.until("log.indexOf('ended') >= 0"));
    EXPECT_EQ(page.eval("result"), "resolved");
    EXPECT_EQ(page.eval("log.join(' ')"),
              "loadstart play waiting durationchange loadedmetadata loadeddata canplay canplaythrough playing pause ended");
    EXPECT_EQ(page.eval("[a.paused, a.ended, Math.round(a.currentTime * 10), Math.round(a.duration * 10)].join()"), "true,true,3,3");
    EXPECT_EQ(page.eval("a.played.length + ' ' + (a.played.end(0) > 0.25)"), "1 true");
}

TEST(Media, PauseRejectsThePendingPromise) {
    Page page("<body></body>");
    page.eval("var a = new Audio('long.wav'); window.result = 'pending';"
              "a.play().then(function () { result = 'resolved'; }, function (e) { result = e.name; }); a.pause();");
    ASSERT_TRUE(page.until("result !== 'pending'"));
    EXPECT_EQ(page.eval("result"), "AbortError");
}

TEST(Media, SeekingVolumeAndRate) {
    Page page("<body><audio id=m src='long.wav' preload=auto></audio></body>");
    page.eval(kLog);
    page.eval("var m = document.getElementById('m'); watch(m);");
    ASSERT_TRUE(page.until("m.readyState === 4"));
    EXPECT_EQ(page.eval("m.duration"), "10");
    page.eval("m.currentTime = 4.5");
    ASSERT_TRUE(page.until("log.indexOf('seeked') >= 0"));
    EXPECT_EQ(page.eval("m.currentTime"), "4.5");
    EXPECT_EQ(page.eval("m.seekable.end(0) + ' ' + m.buffered.start(0)"), "10 0");
    page.eval("m.volume = 0.25; m.muted = true; m.playbackRate = 2;");
    page.until("log.indexOf('ratechange') >= 0");
    EXPECT_EQ(page.eval("[m.volume, m.muted, m.playbackRate].join()"), "0.25,true,2");
    EXPECT_EQ(page.eval("try { m.volume = 2; 'no' } catch (e) { e.name }"), "IndexSizeError");
    EXPECT_EQ(page.eval("try { m.buffered.end(3); 'no' } catch (e) { e.name }"), "IndexSizeError");
}

TEST(Media, MarkupAutoplayAndSourceChildren) {
    Page page("<body><audio id=m autoplay onplaying='window.playingFired = true'>"
              "<source src='x.ogv' type='video/x-unknown'><source src='a.wav' type='audio/wav'></audio></body>");
    ASSERT_TRUE(page.until("window.playingFired === true"));
    EXPECT_EQ(page.eval("document.getElementById('m').currentSrc"), "a.wav");
    EXPECT_EQ(page.eval("document.getElementById('m').paused"), "false");
}

TEST(Media, MissingSourceIsAnError) {
    Page page("<body></body>");
    page.eval("var a = new Audio('nope.mp3'); window.result = 'pending'; a.onerror = function () { window.errorFired = true; };"
              "a.play().then(function () { result = 'resolved'; }, function (e) { result = e.name; });");
    ASSERT_TRUE(page.until("result !== 'pending'"));
    EXPECT_EQ(page.eval("result"), "NotSupportedError");
    EXPECT_EQ(page.eval("window.errorFired === true"), "true");
    EXPECT_EQ(page.eval("[a.error.code, a.error.code === MediaError.MEDIA_ERR_SRC_NOT_SUPPORTED, a.error instanceof MediaError, a.networkState].join()"),
              "4,true,true,3");
    EXPECT_EQ(page.eval("a.error === a.error"), "true");
    EXPECT_NE(page.eval("a.error.message").find("404"), std::string::npos);
    EXPECT_EQ(page.eval("a.play().catch(function (e) { window.second = e.name; }); 1"), "1");
    page.until("window.second === 'NotSupportedError'");
}

TEST(Media, VideoElementApi) {
    Page page("<body><video id=v width=320 height=180></video></body>");
    EXPECT_EQ(page.eval("var v = document.getElementById('v'); [v.videoWidth, v.videoHeight, typeof v.getVideoPlaybackQuality().totalVideoFrames, v.playsInline].join()"),
              "0,0,number,false");
    EXPECT_EQ(page.eval("v.requestPictureInPicture().catch(function (e) { window.pip = e.name; }); 1"), "1");
    page.until("window.pip === 'NotSupportedError'");
}

TEST(Media, ChangingSrcEmptiesAndReloads) {
    Page page("<body></body>");
    page.eval(kLog);
    page.eval("var a = new Audio('a.wav'); watch(a);");
    ASSERT_TRUE(page.until("a.readyState === 4"));
    page.eval("log = []; a.src = 'long.wav';");
    ASSERT_TRUE(page.until("a.readyState === 4 && a.duration === 10"));
    EXPECT_EQ(page.eval("log.slice(0, 3).join(' ')"), "abort emptied loadstart");
}

TEST(Media, RegistryListsElementsForDevTools) {
    Page page("<body><video id=v src='a.wav'></video><audio></audio></body>");
    page.script->processTimers();
    auto* reg = page.script->media();
    ASSERT_TRUE(reg);
    auto els = reg->elements();
    ASSERT_EQ(els.size(), 2u);
    EXPECT_TRUE(els[0].media->isVideo());
    EXPECT_FALSE(els[1].media->isVideo());
}

// ------------------------------------------------------------------ background tabs, tab mute, autoplay

TEST(MediaBackground, BackgroundTickFiresEndedWithoutTimers) {
    Page page("<body></body>");
    page.eval(kLog);
    page.eval("window.timerRan = false; setTimeout(function () { timerRan = true; }, 0);"
              "var a = new Audio('a.wav'); watch(a); a.play();");
    ASSERT_TRUE(page.until("log.indexOf('ended') >= 0", 3, true));
    EXPECT_EQ(page.eval("timerRan"), "false");   // timers wait for the browser's once-a-second turn
    page.script->backgroundTick(true);
    EXPECT_EQ(page.eval("timerRan"), "true");
}

TEST(MediaBackground, LoopRestartsInTheBackground) {
    Page page("<body><audio id=m loop src='a.wav'></audio></body>");
    page.eval(kLog);
    page.eval("var m = document.getElementById('m'); watch(m); window.last = 0; window.wrapped = false;"
              "m.addEventListener('timeupdate', function () { if (m.currentTime < last) wrapped = true; last = m.currentTime; });"
              "m.play();");
    ASSERT_TRUE(page.until("wrapped", 3, true));
    EXPECT_EQ(page.eval("[m.paused, m.ended, log.indexOf('ended')].join()"), "false,false,-1");
}

TEST(MediaBackground, TabMuteLeavesThePageVolumeAlone) {
    Page page("<body></body>");
    page.eval("var a = new Audio('long.wav'); a.volume = 0.5; a.play();");
    ASSERT_TRUE(page.until("!a.paused && a.readyState === 4"));
    auto* reg = page.script->media();
    ASSERT_TRUE(reg);
    EXPECT_TRUE(reg->audible());
    reg->setTabMuted(true);
    EXPECT_TRUE(reg->tabMuted());
    ASSERT_EQ(reg->elements().size(), 1u);
    EXPECT_EQ(reg->elements()[0].media->tabGain(), 0.0);
    EXPECT_EQ(page.eval("[a.muted, a.volume].join()"), "false,0.5");
    EXPECT_TRUE(reg->audible());   // the page plays sound; the tab silences it
    // An element made later in a muted tab is silent too
    page.eval("var b = new Audio('a.wav'); b.load();");
    page.script->processTimers();
    ASSERT_EQ(reg->elements().size(), 2u);
    EXPECT_EQ(reg->elements()[1].media->tabGain(), 0.0);
    reg->setTabMuted(false);
    EXPECT_EQ(reg->elements()[0].media->tabGain(), 1.0);
    page.eval("a.muted = true;");
    EXPECT_FALSE(reg->audible());
}

TEST(MediaAutoplay, SoundWithoutAGestureIsRefused) {
    Page page("<body><audio id=m autoplay src='a.wav'></audio><audio id=q autoplay muted src='a.wav'></audio></body>");
    bool gesture = false;
    page.script->media()->setAudiblePlaybackPolicy([&gesture] { return gesture; });
    page.eval("var m = document.getElementById('m'), q = document.getElementById('q'); window.result = 'pending';");
    ASSERT_TRUE(page.until("m.readyState === 4 && q.readyState === 4 && !q.paused"));
    EXPECT_EQ(page.eval("m.paused"), "true");   // the audible one stays paused
    page.eval("m.play().then(function () { result = 'resolved'; }, function (e) { result = e.name + ': ' + e.message; });");
    ASSERT_TRUE(page.until("result !== 'pending'"));
    EXPECT_EQ(page.eval("result.split(':')[0]"), "NotAllowedError");
    // Muted, or at volume 0, it may play
    page.eval("result = 'pending'; m.volume = 0; m.play().then(function () { result = 'resolved'; }, function (e) { result = e.name; });");
    ASSERT_TRUE(page.until("result !== 'pending'"));
    EXPECT_EQ(page.eval("result"), "resolved");
    // Turning the sound up without a gesture stops it
    page.eval("m.volume = 1;");
    ASSERT_TRUE(page.until("m.paused"));
    // After a gesture it plays with sound
    gesture = true;
    page.eval("result = 'pending'; m.play().then(function () { result = 'resolved'; }, function (e) { result = e.name; });");
    ASSERT_TRUE(page.until("result !== 'pending'"));
    EXPECT_EQ(page.eval("result + ' ' + m.paused"), "resolved false");
}

TEST(MediaAutoplay, AllowedPagesAutoplay) {
    Page page("<body><audio id=m autoplay src='a.wav'></audio></body>");
    page.script->media()->setAudiblePlaybackPolicy([] { return true; });
    ASSERT_TRUE(page.until("!document.getElementById('m').paused"));
}

// ------------------------------------------------------------------ document visibility

TEST(PageVisibility, HiddenAndVisibilityChange) {
    Page page("<body></body>");
    page.eval("window.changes = []; document.addEventListener('visibilitychange', function () {"
              " changes.push(document.visibilityState + '/' + document.hidden); });");
    EXPECT_EQ(page.eval("document.visibilityState + ' ' + document.hidden"), "visible false");
    EXPECT_TRUE(page.script->visible());
    page.script->setVisible(false);
    page.script->setVisible(false);   // no change: no event
    EXPECT_FALSE(page.script->visible());
    EXPECT_EQ(page.eval("document.visibilityState + ' ' + document.hidden"), "hidden true");
    page.script->setVisible(true);
    EXPECT_EQ(page.eval("changes.join()"), "hidden/true,visible/false");
}

// ------------------------------------------------------------------ picture-in-picture API

namespace {
struct PipPage : Page {
    std::string answer;   // what the browser answers
    std::vector<std::pair<bool, Zepra::WebCore::DOMElement*>> asked;
    explicit PipPage(const std::string& html) : Page(html) {
        script->media()->setPipHandler([this](Zepra::WebCore::DOMElement* el, bool enter) {
            asked.push_back({enter, el});
            MediaRegistry::PipAnswer a;
            a.error = enter ? answer : "";
            a.width = 400;
            a.height = 225;
            return a;
        });
        eval("window.events = []; ['enterpictureinpicture', 'leavepictureinpicture'].forEach(function (t) {"
             " document.addEventListener(t, function (e) { events.push(t + ':' + e.target.id + ':' + !!e.pictureInPictureWindow); }); });");
    }
};
}  // namespace

TEST(PictureInPicture, RequestAndExit) {
    PipPage page("<body><video id=v src='a.wav'></video><video id=w src='a.wav'></video></body>");
    page.eval("var v = document.getElementById('v'), w = document.getElementById('w');");
    EXPECT_EQ(page.eval("document.pictureInPictureEnabled + ' ' + document.pictureInPictureElement"), "true null");
    ASSERT_TRUE(page.until("v.readyState === 4 && w.readyState === 4"));
    page.eval("window.r = 'pending'; v.requestPictureInPicture().then(function (win) { r = win.width + 'x' + win.height; },"
              " function (e) { r = e.name; });");
    ASSERT_TRUE(page.until("r !== 'pending'"));
    EXPECT_EQ(page.eval("r"), "400x225");
    EXPECT_EQ(page.eval("document.pictureInPictureElement === v"), "true");
    EXPECT_EQ(page.eval("events.join()"), "enterpictureinpicture:v:true");
    ASSERT_EQ(page.asked.size(), 1u);
    EXPECT_TRUE(page.asked[0].first);

    page.eval("r = 'pending'; document.exitPictureInPicture().then(function () { r = 'exited'; }, function (e) { r = e.name; });");
    ASSERT_TRUE(page.until("r !== 'pending'"));
    EXPECT_EQ(page.eval("r + ' ' + document.pictureInPictureElement"), "exited null");
    EXPECT_EQ(page.eval("events.join()"), "enterpictureinpicture:v:true,leavepictureinpicture:v:true");
    page.eval("r = 'pending'; document.exitPictureInPicture().catch(function (e) { r = e.name; });");
    ASSERT_TRUE(page.until("r !== 'pending'"));
    EXPECT_EQ(page.eval("r"), "InvalidStateError");
}

TEST(PictureInPicture, RefusalsAndTheBrowsersOwnWindow) {
    PipPage page("<body><video id=v src='a.wav'></video><video id=d disablepictureinpicture src='a.wav'></video></body>");
    page.eval("var v = document.getElementById('v'), d = document.getElementById('d'); window.r = 'pending';");
    // Not loaded yet: nothing to show
    page.eval("v.requestPictureInPicture().catch(function (e) { r = e.name; });");
    ASSERT_TRUE(page.until("r !== 'pending'"));
    EXPECT_EQ(page.eval("r"), "InvalidStateError");
    ASSERT_TRUE(page.until("v.readyState === 4 && d.readyState === 4"));
    page.eval("r = 'pending'; d.requestPictureInPicture().catch(function (e) { r = e.name; });");
    ASSERT_TRUE(page.until("r !== 'pending'"));
    EXPECT_EQ(page.eval("r"), "InvalidStateError");
    // The browser refuses (no user gesture)
    page.answer = "NotAllowedError";
    page.eval("r = 'pending'; v.requestPictureInPicture().catch(function (e) { r = e.name; });");
    ASSERT_TRUE(page.until("r !== 'pending'"));
    EXPECT_EQ(page.eval("r + ' ' + document.pictureInPictureElement"), "NotAllowedError null");
    EXPECT_EQ(page.eval("events.length"), "0");

    // The user opens and closes the window from the browser: the page hears of it with its next turn
    Zepra::WebCore::DOMElement* v = nullptr;
    for (auto& e : page.script->media()->elements()) {
        if (e.element->getAttribute("id") == "v") v = e.element;
    }
    ASSERT_TRUE(v);
    page.script->media()->notePictureInPicture(v, true, 320, 180);
    EXPECT_EQ(page.eval("document.pictureInPictureElement === v"), "true");
    EXPECT_EQ(page.eval("events.length"), "0");
    page.script->processTimers();
    EXPECT_EQ(page.eval("events.join()"), "enterpictureinpicture:v:true");
    page.script->media()->notePictureInPicture(v, false);
    page.script->backgroundTick(false);   // also from a background tab's turn
    EXPECT_EQ(page.eval("events.join() + ' ' + document.pictureInPictureElement"),
              "enterpictureinpicture:v:true,leavepictureinpicture:v:true null");
}

// ------------------------------------------------------------------ picture-in-picture windows

namespace {
DOMElement* elementById(Page& page, const std::string& id) {
    for (auto& e : page.script->media()->elements()) {
        if (e.element->getAttribute("id") == id) return e.element;
    }
    return nullptr;
}
}  // namespace

// A reload finishes in the middle of a frame: the old page and its media are
// freed after beginFrame, and nothing may look at them again
TEST(MediaControls, ForgetsAPageThatIsFreedDuringAFrame) {
    using ZepraBrowser::Media::Controls;
    auto old = std::make_unique<Page>("<body><video id=v src='long.wav'></video></body>");
    old->script->processTimers();
    DOMElement* v = elementById(*old, "v");
    ASSERT_TRUE(v);
    Controls c;
    c.beginFrame(old->script->media(), 0);
    EXPECT_TRUE(c.enterPip(v));
    c.toggleFullscreen(v);
    EXPECT_TRUE(c.fullscreenActive());

    c.forgetPage(old->script->media());
    old.reset();
    EXPECT_FALSE(c.fullscreenActive());
    EXPECT_EQ(c.pipCount(), 0u);

    Page next("<body><video id=v src='long.wav'></video></body>");
    next.script->processTimers();
    DOMElement* v2 = elementById(next, "v");
    ASSERT_TRUE(v2);
    c.setPage(next.script->media());
    EXPECT_FALSE(c.mouse(ZepraBrowser::Media::MouseAction::Down, 10, 10));   // no areas of the old page
    EXPECT_TRUE(c.enterPip(v2));
}

TEST(PipWindows, OnePerPageSeveralAcrossTabs) {
    using ZepraBrowser::Media::Controls;
    Page one("<body><video id=v src='long.wav'></video><video id=w src='long.wav'></video><audio id=a src='a.wav'></audio></body>");
    Page two("<body><video id=v src='long.wav'></video></body>");
    one.script->processTimers();
    two.script->processTimers();
    MediaRegistry* r1 = one.script->media();
    MediaRegistry* r2 = two.script->media();
    DOMElement* v1 = elementById(one, "v");
    DOMElement* w1 = elementById(one, "w");
    DOMElement* a1 = elementById(one, "a");
    DOMElement* v2 = elementById(two, "v");
    ASSERT_TRUE(v1 && w1 && a1 && v2);

    Controls c;
    c.beginFrame(r1, 0);
    EXPECT_FALSE(c.enterPip(a1));   // audio has no picture
    EXPECT_TRUE(c.enterPip(v1));
    EXPECT_EQ(r1->pictureInPictureElement(), v1);
    EXPECT_TRUE(c.enterPip(w1));    // the page's other video takes its place
    EXPECT_EQ(c.pipCount(), 1u);
    EXPECT_TRUE(c.isPip(w1));
    EXPECT_FALSE(c.isPip(v1));
    EXPECT_EQ(r1->pictureInPictureElement(), w1);

    c.beginFrame(r2, 1);            // another tab in front: the first window stays
    EXPECT_TRUE(c.pipIn(r1));
    EXPECT_TRUE(c.enterPip(v2));
    EXPECT_EQ(c.pipCount(), 2u);
    EXPECT_EQ(c.pipRegistry(0), r1);
    EXPECT_EQ(c.pipRegistry(1), r2);
    c.setPipWindow(1, 7);
    EXPECT_EQ(c.pipIndexOfWindow(7), 1u);
    EXPECT_EQ(c.pipIndexOfWindow(8), c.pipCount());

    // Closing from the window pauses the video; "back to the page" names its page
    nxmedia::MediaElement* m2 = r2->find(v2);
    ASSERT_TRUE(m2);
    m2->play();
    c.closePip(v2, Controls::PipClose::Pause);
    EXPECT_TRUE(m2->paused());
    EXPECT_EQ(r2->pictureInPictureElement(), nullptr);
    c.closePip(w1, Controls::PipClose::BackToTab);
    EXPECT_EQ(c.takePipReturn(), r1);
    EXPECT_EQ(c.takePipReturn(), nullptr);
    EXPECT_FALSE(c.pipActive());

    // The page hears of all this with its next turn
    one.eval("window.events = []; ['enterpictureinpicture', 'leavepictureinpicture'].forEach(function (t) {"
             " document.addEventListener(t, function (e) { events.push(t.slice(0, 5) + ':' + e.target.id); }); });");
    one.script->processTimers();
    EXPECT_EQ(one.eval("events.join()"), "enter:v,leave:v,enter:w,leave:w");

    // A page that goes away takes its window with it
    c.beginFrame(r1, 2);
    EXPECT_TRUE(c.enterPip(v1));
    c.keepPip({r2});
    EXPECT_FALSE(c.pipActive());
}

TEST(PipWindows, TheOldestClosesPastTheLimit) {
    using ZepraBrowser::Media::Controls;
    std::vector<std::unique_ptr<Page>> pages;
    Controls c;
    for (size_t i = 0; i <= Controls::kMaxPip; ++i) {
        pages.push_back(std::make_unique<Page>("<body><video id=v src='long.wav'></video></body>"));
        pages.back()->script->processTimers();
        c.beginFrame(pages.back()->script->media(), double(i));
        ASSERT_TRUE(c.enterPip(elementById(*pages.back(), "v")));
    }
    EXPECT_EQ(c.pipCount(), Controls::kMaxPip);
    EXPECT_FALSE(c.pipIn(pages[0]->script->media()));
    EXPECT_TRUE(c.pipIn(pages.back()->script->media()));
}

// ------------------------------------------------------------------ Media Source Extensions

namespace {
std::string bytesLiteral(const std::string& name) {
    std::ifstream f(std::string(MEDIA_FIXTURES) + "/" + name, std::ios::binary);
    std::string out = "new Uint8Array([";
    for (std::istreambuf_iterator<char> it(f), end; it != end; ++it) out += std::to_string((unsigned char)*it) + ",";
    return out + "])";
}
}  // namespace

TEST(MediaSource, AppendsPlayAndEnd) {
    Page page("<body><audio id=m></audio></body>");
    page.eval(kLog);
    page.eval("var bytes = " + bytesLiteral("sine_vorbis.webm") + ";");
    page.eval(R"JS(
      var m = document.getElementById('m'), ms = new MediaSource(), b;
      watch(m);
      ms.onsourceopen = function () { log.push('sourceopen'); };
      ms.addEventListener('sourceended', function () { log.push('sourceended'); });
      var url = URL.createObjectURL(ms);
      m.src = url;
      URL.revokeObjectURL(url);
    )JS");
    ASSERT_TRUE(page.until("ms.readyState === 'open'"));
    EXPECT_EQ(page.eval("[isNaN(ms.duration), ms.sourceBuffers.length, m.readyState].join()"), "true,0,0");
    page.eval(R"JS(
      b = ms.addSourceBuffer('audio/webm; codecs="vorbis"');
      ms.duration = 60;
      var half = Math.floor(bytes.length * 0.9);   // the first 3 KB are codec headers
      b.appendBuffer(bytes.subarray(0, half));
      var busy = '';
      try { b.appendBuffer(bytes); } catch (e) { busy = e.name; }
      m.play();
    )JS");
    EXPECT_EQ(page.eval("[busy, b.updating, ms.sourceBuffers[0] === b].join()"), "InvalidStateError,true,true");
    ASSERT_TRUE(page.until("!b.updating && log.indexOf('playing') >= 0"));
    EXPECT_EQ(page.eval("[m.duration, b.buffered.length, m.buffered.length, b.buffered.end(0) < 0.9].join()"), "60,1,1,true");
    // It stops where the data does, still playing as far as the page can tell
    ASSERT_TRUE(page.until("log.lastIndexOf('waiting') > log.indexOf('playing')"));
    EXPECT_EQ(page.eval("[m.paused, m.ended, m.currentTime <= b.buffered.end(0)].join()"), "false,false,true");
    page.eval("log = []; b.addEventListener('updateend', function () { ms.endOfStream(); }); b.appendBuffer(bytes.buffer.slice(half));");
    ASSERT_TRUE(page.until("m.ended"));
    EXPECT_EQ(page.eval("log.join(' ')"), "sourceended durationchange canplay playing canplaythrough pause ended");
    EXPECT_EQ(page.eval("m.duration < 1.2 && ms.readyState"), "ended");
}

TEST(MediaSource, SeekWaitsForDataAndErrorsAreReported) {
    Page page("<body><audio id=m></audio></body>");
    page.eval(kLog);
    page.eval("var bytes = " + bytesLiteral("sine_vorbis.webm") + ";");
    page.eval("var m = document.getElementById('m'), ms = new MediaSource(); watch(m); m.src = URL.createObjectURL(ms);");
    ASSERT_TRUE(page.until("ms.readyState === 'open'"));
    page.eval("var b = ms.addSourceBuffer('audio/webm; codecs=\"vorbis\"'); b.appendBuffer(bytes); ms.sourceBuffers.length");
    ASSERT_TRUE(page.until("m.readyState >= 2"));
    page.eval("ms.duration = 100; m.currentTime = 50;");
    ASSERT_TRUE(page.until("m.seeking && m.readyState === 1"));
    for (int i = 0; i < 20; ++i) page.script->processTimers();
    EXPECT_EQ(page.eval("log.indexOf('seeked')"), "-1");
    page.eval("b.timestampOffset = 49.5; b.appendBuffer(bytes);");
    ASSERT_TRUE(page.until("log.indexOf('seeked') >= 0"));
    EXPECT_EQ(page.eval("[m.seeking, m.currentTime, b.buffered.length].join()"), "false,50,2");

    page.eval("var bad = []; b.onerror = function () { bad.push('error'); }; b.onupdateend = function () { bad.push('updateend'); };"
              "b.appendBuffer(new Uint8Array(300));");
    ASSERT_TRUE(page.until("m.error !== null"));
    EXPECT_EQ(page.eval("bad.join() + ' ' + m.error.code + ' ' + ms.readyState"), "error,updateend 3 ended");
    page.eval("m.removeAttribute('src'); m.load();");
    ASSERT_TRUE(page.until("ms.readyState === 'closed'"));
    EXPECT_EQ(page.eval("try { b.appendBuffer(bytes); 'no' } catch (e) { e.name }"), "InvalidStateError");
    EXPECT_EQ(page.eval("[MediaSource.isTypeSupported('audio/webm; codecs=\"vorbis\"'), MediaSource.isTypeSupported('audio/x-no')].join()"), "true,false");
}
