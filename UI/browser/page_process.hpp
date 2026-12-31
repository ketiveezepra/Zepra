// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_process.hpp
 * @brief The browser's program as the process of one page: `--page-process`
 *
 * One tab whose page fills the window, and no browser around it. The browser
 * process sends the document, the input and the size as messages, and gets
 * finished frames in shared memory. What the page asks for goes through
 * page_seams.hpp. How the process starts, up to the sandbox, is
 * runPageProcess() in source/platform/src/os/linux/page_process.
 *
 * Nothing is laid out or painted before Commit, and an idle page neither runs
 * nor paints.
 *
 * Included once into zepra_browser.cpp, at its end.
 */

#pragma once

#ifdef ZEPRA_PAGE_PROCESS

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <typeinfo>
#include <utility>

namespace PageChild {

namespace PP = Zepra::PageProcess;
using Zepra::Ipc::MessageType;
using Zepra::Ipc::SharedMemory;

constexpr int kTab = 1;

/// Memory for a frame. The browser gives two and reads one while the page fills the other.
struct Buffer {
    PP::SurfaceBuffer about;
    std::unique_ptr<SharedMemory> memory;
    bool shown = false;   ///< the browser has it
};

static PP::PagePlatform* platform = nullptr;
static Buffer buffers[2];
static bool committed = false;
static bool leaving = false;      ///< only what must still be sent keeps the process
static bool paintWaits = false;   ///< for one of the buffers
static float scale = 1;           ///< framebuffer pixels per window pixel
static bool tookTyping = false;   ///< a field holds what the user typed

/// Something came since the last turn: the user, the browser, or a result from another thread
static std::atomic<bool> stirred{true};
/// When the next turn is due only because an idle page has one now and then; 0: it has a reason
static double idleUntil = 0;
/// When the next timer of a script is due, which that turn may run after all
static double timerDueAt = 0;

/// Any thread
static void wakeForPage() {
    stirred = true;
    wakeForResults();
}

/// A message from the browser that makes no sense: there is nothing to go on with
[[noreturn]] static void broken(const char* what) {
    std::cerr << "[Page] the browser sent a broken message: " << what << std::endl;
    std::_Exit(1);
}

template <class T>
static T decoded(const Zepra::Ipc::Message& message) {
    T out;
    if (!PP::decode(message.payload, out)) broken(typeid(T).name());
    return out;
}

/// What the page can do without
static std::string bodyOf(uint32_t id, uint64_t size, const char* what) {
    std::optional<std::string> body = ToBrowser::client->readBody({id, size, ""});
    if (!body) std::cerr << "[Page] could not read " << what << std::endl;
    return std::move(body).value_or(std::string());
}

// ---------------------------------------------------------------------------
// The document
// ---------------------------------------------------------------------------

static void show(const PP::Commit& commit) {
    if (committed) broken("a second document");
    committed = true;
    PageLoadResult result;
    result.tabId = kTab;
    result.url = commit.url;
    result.title = commit.title;
    result.mimeType = commit.mimeType;
    std::optional<std::string> body = ToBrowser::client->readBody({commit.bodyId, commit.bodySize, ""});
    if (!body) broken("a document without its body");   // not an empty page
    result.content = std::move(*body);

    ToBrowser::told.packCss = bodyOf(commit.packCssId, commit.packCssSize, "the styles that packs add");
    ToBrowser::told.historyLength = static_cast<int>(commit.historyLength);
    ToBrowser::told.mayPlaySound = commit.mayPlaySound;

    Tab& tab = *activeTab();
    tab.url = commit.url;
    tab.title = commit.title;
    tab.isStart = false;
    tab.nextFromPost = commit.fromPost;
    tab.nextUserActed = commit.userActed;
    if (commit.scrollTo > 0) tab.unloaded = Tab::Unloaded{commit.url, static_cast<float>(commit.scrollTo)};
    ZepraBrowser::Security::setTabPage(kTab, commit.url);

    PageFrames& page = g_pageFrames[kTab];
    for (const std::string& text : commit.policies) page.nextPolicies.push_back(FramePolicy::parsePolicy(text));
    page.nextReferrer = commit.referrer;
    Zepra::WebCore::NavigationTiming& timing = page.nextTiming;
    double* const steps[] = {&timing.navigationStart, &timing.fetchStart, &timing.domainLookupStart, &timing.domainLookupEnd,
                             &timing.connectStart, &timing.connectEnd, &timing.secureConnectionStart, &timing.requestStart,
                             &timing.responseStart, &timing.responseEnd};
    static_assert(std::size(steps) == std::tuple_size_v<decltype(commit.timing)>);
    for (size_t i = 0; i < std::size(steps); ++i) *steps[i] = commit.timing[i];
    timing.reload = commit.reload;
    timing.status = static_cast<int>(commit.status);
    timing.transferSize = commit.transferSize;
    timing.bodySize = result.content.size();

    g_currentUrl = commit.url;
    updatePageView();
    showLoadedDocument(result);
}

/// Another entry of the document that is there
static void show(const PP::ShowEntry& entry) {
    Tab* tab = activeTab();
    if (!committed || !tab) return;
    ToBrowser::setHistoryLength(static_cast<int>(entry.historyLength) - static_cast<int>(tab->joint.size()));
    PageEntry& current = tab->history.current();
    current.record.url = entry.url;
    current.record.state = entry.hasState ? std::make_shared<const std::string>(bodyOf(entry.stateId, entry.stateSize, "history.state")) : nullptr;
    current.record.manualScroll = entry.manualScroll;
    current.scrollY = entry.scrollY;
    current.id = newEntryId();
    showCurrentEntry(kTab, current.id);
}

// ---------------------------------------------------------------------------
// The window
// ---------------------------------------------------------------------------

/// The page is laid out in framebuffer pixels, its zoom makes up for the scale
static void resize(const PP::ResizeView& view) {
    // As the browser has it for its buffers: a frame of another size is never painted
    const auto pixels = [&](uint32_t side) {
        return static_cast<int>(std::clamp(std::lround(double(side) * view.scale), 1L, long{PP::kMostSurfaceSide}));
    };
    const int width = pixels(view.width), height = pixels(view.height);
    NXRender::OffscreenContext& context = *platform->context();
    if ((context.width() != width || context.height() != height) && !context.resize(width, height)) {
        std::cerr << "[Page] no frame of " << width << "x" << height << std::endl;
        std::_Exit(1);
    }
    g_width = width;
    g_height = height;
    g_nxGpu.setViewport(0, 0, width, height);
    scale = view.scale;
    ToBrowser::told.zoom = view.zoom * view.scale;
    updatePageView();
    if (g_layoutRoot) g_layoutRoot->width = static_cast<float>(g_width);
    g_selectPopup.close();
    g_clampScroll = true;
}

static void take(const PP::SurfaceBuffer& about, Zepra::Ipc::Message& message) {
    if (about.index > 1 || !message.descriptor) broken("a buffer without its memory");
    for (Buffer& old : buffers) if (old.memory && old.about.generation < about.generation) old = {};
    Buffer& buffer = buffers[about.index];
    if (buffer.memory && buffer.about.generation >= about.generation) broken("a buffer twice");
    std::optional<SharedMemory> memory = SharedMemory::map(std::move(message.descriptor), about.size, SharedMemory::Access::ReadWrite);
    if (!memory) broken("memory that is not as large as it says");
    buffer.about = about;
    buffer.memory = std::make_unique<SharedMemory>(std::move(*memory));
    buffer.shown = false;
}

static void release(const PP::FrameDone& done) {
    for (Buffer& buffer : buffers)
        if (buffer.memory && buffer.about.generation == done.generation && buffer.about.index == done.index) buffer.shown = false;
    if (std::exchange(paintWaits, false)) NXRender::requestFrame();
}

// ---------------------------------------------------------------------------
// Input, as handleNXEvent() has it for a window of the browser's
// ---------------------------------------------------------------------------

/// After keys and pastes: walking the form fields each frame would cost too much
static void noteTyping() {
    if (!tookTyping) tookTyping = g_document && Zepra::WebCore::hasUnsavedInput(g_document.get());
}

static void copy(bool cut) {
    std::string copied;
    {
        PageScope page(focusedPageId());
        if (!page) return;
        DOMElement* field = pageFocusedElement();
        if (field && Zepra::WebCore::isTextControl(field)) {
            const Zepra::WebCore::TextSelection selected = Zepra::WebCore::formControlSelection(field);
            const std::string value = Zepra::WebCore::formControlValue(field);
            if (selected.end > selected.start && selected.end <= value.size())
                copied = value.substr(selected.start, selected.end - selected.start);
            if (cut && !copied.empty() && g_scriptContext) {
                g_scriptContext->insertText("", "deleteByCut");
                syncPageFocus();
            }
        } else if (!cut) {
            copied = pageSelectionText();
        }
    }
    if (copied.empty()) return;
    if (const uint32_t upload = ToBrowser::client->upload(copied))
        ToBrowser::client->send(PP::CopyText{upload, copied.size()});
}

static void edit(const PP::EditCommand& command) {
    switch (command.kind) {
        case PP::EditKind::Paste:
            pasteIntoFocused(command.text);
            noteTyping();
            break;
        case PP::EditKind::Copy: copy(false); break;
        case PP::EditKind::Cut: copy(true); break;
        case PP::EditKind::SelectAll: selectAllInFocus(); break;
    }
}

/// True when the page used the key
static bool keyDown(const PP::InputEvent& event, const NXRender::Modifiers& mods) {
    using NXRender::KeyCode;
    const auto key = static_cast<KeyCode>(event.key);
    const std::string domKey = ZepraBrowser::domKeyFor(key, event.text, mods, event.repeat).key;
    const bool mac = ZepraBrowser::Shortcuts::kMac;
    const bool primary = mac ? mods.meta : mods.ctrl;
    const Zepra::WebCore::MediaRegistry* player = g_mediaControls.pageOfKeys();
    if ((g_mediaControls.fullscreenActive() || !pageFocusedElement()) &&
        g_mediaControls.key(domKey, mods.ctrl || mods.meta)) {
        notifyMediaActivation(player);
        return true;
    }
    if (g_selectPopup.isOpen()) {
        const bool picks = mods.alt && (domKey == "ArrowUp" || domKey == "ArrowDown");
        switch (g_selectPopup.key(picks ? "Enter" : domKey)) {
            case ZepraBrowser::SelectPopup::KeyAction::Pick: pickFromSelectPopup(); break;
            case ZepraBrowser::SelectPopup::KeyAction::Close: g_selectPopup.close(); break;
            default: break;
        }
        return true;
    }
    const bool typing = !mods.ctrl && !mods.meta && (!mods.alt || mac);
    if (g_scriptContext && g_layoutRoot) {
        if (pageKey(key, event.text, mods, typing, event.repeat)) return true;
        if (key == KeyCode::Tab && !mods.ctrl && !mods.alt && !mods.meta) {
            moveFocusByTab(mods.shift);
            return true;
        }
    }
    if (browserTypedFieldKey(key, event.text, typing)) return true;
    if (primary && !mods.alt && !mods.shift && key == KeyCode::A) return selectAllInFocus(), true;
    if (primary && !mods.alt && !mods.shift && (key == KeyCode::C || key == KeyCode::X)) return copy(key == KeyCode::X), true;
    if (mods.ctrl && !mods.alt && !mods.shift && key == KeyCode::Insert) return copy(false), true;
    return keyboardScroll(key, mods.shift, primary, mods.alt, mods.ctrl, mac);
}

/// Events come faster than frames: what is under the pointer may not have been painted yet
static void placePages(float x, float y) {
    placeUnpaintedBoxes();
    const int under = pagePointAt(g_pageView.toPageX(x), g_pageView.toPageY(y)).pageId;
    if (under == kTab) return;
    if (PageScope page(under); page) placeUnpaintedBoxes();
}

static void mouse(const PP::InputEvent& event, const NXRender::Modifiers& mods) {
    using ZepraBrowser::Media::MouseAction;
    const float x = event.x * scale, y = event.y * scale;
    const bool left = event.button == static_cast<uint8_t>(NXRender::MouseButton::Left);
    const bool middle = event.button == static_cast<uint8_t>(NXRender::MouseButton::Middle);
    const bool right = event.button == static_cast<uint8_t>(NXRender::MouseButton::Right);
    const PP::InputKind kind = event.kind;
    g_mouseModifiers = mods;
    placePages(x, y);

    if (g_selectPopup.isOpen() && !g_mediaControls.fullscreenActive() && !g_mediaControls.dragging()) {
        if (kind == PP::InputKind::Move) g_mediaControls.mouse(MouseAction::Move, -1, -1);   // nothing hovered
    } else {
        const Zepra::WebCore::MediaRegistry* player = kind == PP::InputKind::Down ? g_mediaControls.pageAt(x, y) : nullptr;
        bool used = false;
        if (kind == PP::InputKind::Move) used = g_mediaControls.mouse(MouseAction::Move, x, y);
        else if (kind == PP::InputKind::Down && left) used = g_mediaControls.mouse(MouseAction::Down, x, y);
        else if (kind == PP::InputKind::Up && left) used = g_mediaControls.mouse(MouseAction::Up, x, y);
        if (used && kind == PP::InputKind::Down) notifyMediaActivation(player);
        if (used || (g_mediaControls.fullscreenActive() && kind != PP::InputKind::Move)) {
            g_mouseX = x;
            g_mouseY = y;
            return;
        }
    }

    switch (kind) {
        case PP::InputKind::Move:
            if (g_selectPopup.isOpen()) g_selectPopup.hover(x, y);
            g_mouseX = x;
            g_mouseY = y;
            pageMove(x, y, event.over);
            break;
        case PP::InputKind::Down: {
            g_mouseX = x;
            g_mouseY = y;
            const float px = g_pageView.toPageX(x), py = g_pageView.toPageY(y);
            if (g_selectPopup.isOpen()) {
                // A press on the open list picks; anywhere else closes it
                if (left && g_selectPopup.contains(x, y)) {
                    const int item = g_selectPopup.itemAt(x, y);
                    if (item >= 0 && !g_selectPopup.items()[static_cast<size_t>(item)].disabled) {
                        g_selectPopup.hover(x, y);
                        pickFromSelectPopup();
                    }
                    break;
                }
                g_selectPopup.close();
            }
            if (left) {
                g_pressPage = 0;   // pagePress sets it
                pagePress(x, y, event.over);
                g_mouseDown = true;
                pagePressed(x, y, px, py, event.over);
            } else if (middle && event.over) {
                middleButtonDown(x, y);
            } else if (right && event.over) {
                const PagePoint at = pagePointAt(px, py);
                moveFocusToPage(at.pageId);
                PageScope page(at.pageId);
                if (page && g_scriptContext && g_layoutRoot && g_layoutPainted) {
                    g_scriptContext->secondaryPress(findElementAt(g_layoutRoot.get(), at.x, at.y), at.x - pageOriginX(),
                                                    at.y - pageOriginY());
                    placeUnpaintedBoxes();
                    syncPageFocus();
                }
            }
            break;
        }
        case PP::InputKind::Up:
            if (left) {
                g_mouseDown = false;
                pageRelease(x, y, event.over, mods);
            } else if (middle) {
                middleButtonUp(x, y);
            }
            break;
        case PP::InputKind::Wheel:
            if (g_selectPopup.contains(x, y)) g_selectPopup.wheel(-event.wheel);
            else pageWheel(x, y, event.wheel, event.over);
            break;
        default: break;
    }
}

static void input(const PP::InputEvent& event) {
    if (!committed) return;
    g_lastInputMs = steadyMs();
    NXRender::Modifiers mods;
    mods.shift = (event.modifiers & PP::kShift) != 0;
    mods.ctrl = (event.modifiers & PP::kCtrl) != 0;
    mods.alt = (event.modifiers & PP::kAlt) != 0;
    mods.meta = (event.modifiers & PP::kMeta) != 0;
    switch (event.kind) {
        case PP::InputKind::Key:
            ToBrowser::client->keyAnswer(event.sequence, keyDown(event, mods));
            noteTyping();
            break;
        case PP::InputKind::KeyUp: {
            PageScope page(focusedPageId());
            if (page && g_scriptContext && g_layoutRoot)
                g_scriptContext->keyUp(ZepraBrowser::domKeyFor(static_cast<NXRender::KeyCode>(event.key), "", mods));
            break;
        }
        case PP::InputKind::Text:
            if (!event.text.empty() && !g_selectPopup.isOpen()) pageKey(NXRender::KeyCode::Unknown, event.text, {}, true, false);
            noteTyping();
            break;
        default: mouse(event, mods); break;
    }
}

// ---------------------------------------------------------------------------
// Messages
// ---------------------------------------------------------------------------

static void handle(Zepra::Ipc::Message& message) {
    switch (message.type) {
        case MessageType::Commit: show(decoded<PP::Commit>(message)); break;
        case MessageType::ShowEntry: show(decoded<PP::ShowEntry>(message)); break;
        case MessageType::Input: input(decoded<PP::InputEvent>(message)); break;
        case MessageType::EditCommand: if (committed) edit(decoded<PP::EditCommand>(message)); break;
        case MessageType::Resize: resize(decoded<PP::ResizeView>(message)); break;
        case MessageType::SurfaceBuffer: take(decoded<PP::SurfaceBuffer>(message), message); break;
        case MessageType::FrameDone: release(decoded<PP::FrameDone>(message)); break;
        case MessageType::Visibility: {
            const auto now = decoded<PP::Visibility>(message);
            platform->setVisible(now.visible);
            g_windowFocused = now.windowFocused && now.pageFocused;
            break;
        }
        case MessageType::Environment: {
            const auto now = decoded<PP::Environment>(message);
            ZepraBrowser::setDesktopPreferences(now.dark, now.reducedMotion, static_cast<int>(now.contrast));
            NXRender::DisplayInfo::instance().setScreenSize(static_cast<int>(now.screenWidth), static_cast<int>(now.screenHeight));
            break;
        }
        case MessageType::StorageChanged: ToBrowser::client->storageNews(decoded<PP::StorageChanged>(message).doc); break;
        case MessageType::Unload:   // the page is left: it learns that it is not seen any more
            if (committed) hideActivePage();
            leaving = true;
            break;
        default: broken("one that is not for a page"); break;
    }
}

/// An exception from one message (a page's handler) drops that message. Without
/// its document there is no page to go on with.
static void onMessage(Zepra::Ipc::Message message) {
    if (message.type != MessageType::FrameDone) stirred = true;
    try {
        handle(message);
    } catch (const std::exception& e) {
        if (message.type == MessageType::Commit) {
            std::cerr << "[Page] could not show the document: " << e.what() << std::endl;
            std::_Exit(1);
        }
        std::cerr << "[Page] dropped a message after an error: " << e.what() << std::endl;
    }
    // Not later: the next message may be about another entry
    ToBrowser::client->sendHistory();
}

// ---------------------------------------------------------------------------
// A frame
// ---------------------------------------------------------------------------

/// Sends what changed since the last time
template <class T>
static void sendIfNew(std::optional<T>& last, T now) {
    if (last == now) return;
    ToBrowser::client->send(now);
    last = std::move(now);
}

static bool overLink() {
    if (g_currentCursorIsHand || g_cursorIsPointer || g_uiHoverHand) return true;
    for (const LinkHitBox& box : g_linkHitBoxes)
        if (g_mouseX >= box.x && g_mouseX <= box.x + box.w && g_mouseY >= box.y && g_mouseY <= box.y + box.h) return true;
    return overFrameLink();
}

static bool loading() {
    return g_pageLoads.count(kTab) != 0 || (g_scriptContext && g_scriptContext->pendingScriptCount() != 0) ||
           childFramesLoading(kTab);
}

static void sendState() {
    static std::optional<PP::Title> title;
    static std::optional<PP::Cursor> cursor;
    static std::optional<PP::Tint> tint;
    static std::optional<PP::ScrollState> scroll;
    static std::optional<PP::LoadState> load;
    const Tab& tab = *activeTab();
    std::string name = g_document ? TF::cleanDisplayText(g_document->title()) : std::string();
    if (name.empty()) name = g_pageTitle;
    sendIfNew(title, PP::Title{PP::fitText(name, PP::kMostTitle)});
    sendIfNew(cursor, PP::Cursor{overLink()});
    g_uiHoverHand = false;
    const bool tinted = g_layoutRoot && g_hasCanvasBg && g_canvasBgAlpha == 255;
    sendIfNew(tint, PP::Tint{tinted, tinted ? g_canvasBgColor & 0xFFFFFF : 0});
    sendIfNew(scroll, PP::ScrollState{tab.scrollY, g_layoutRoot ? pageHeight() : 0});
    sendIfNew(load, PP::LoadState{loading(), tookTyping || tab.pageTookTyping});
}

/// What the page asked for during the last script tasks, as in render()
static void runPendingNavigations() {
    using PP::NavigateCause;
    if (!g_pendingSubmission.url.empty()) {
        const PendingSubmission submission = std::exchange(g_pendingSubmission, {});
        ToBrowser::cause = submission.byFrame && !submission.isPost ? NavigateCause::Link : NavigateCause::Form;
        g_navigationReplaces = submission.replace;
        navigateFromPage(submission.url, submission.initiator, submission.isPost ? &submission.post : nullptr);
    }
    if (!g_pendingScriptNavigation.url.empty()) {
        const PendingScriptNavigation navigation = std::exchange(g_pendingScriptNavigation, {});
        ToBrowser::cause = NavigateCause::Script;
        g_navigationReplaces = navigation.replace;
        navigateFromPage(navigation.url, navigation.initiator);
    }
    g_navigationReplaces = false;
    runHistoryTraversals();
    for (const PendingSubmission& submission : std::exchange(g_pendingNewTabs, {})) {
        ToBrowser::cause = submission.isPost ? NavigateCause::Form : NavigateCause::Link;
        openNewTab(submission.url, submission.isPost ? &submission.post : nullptr, submission.initiator);
    }
    ToBrowser::cause = NavigateCause::Link;
}

/// Paints the page and gives the frame to the browser, once it has a buffer to spare
static void paint() {
    NXRender::OffscreenContext& context = *platform->context();
    Buffer* free = nullptr;
    for (Buffer& buffer : buffers) {
        if (buffer.memory && !buffer.shown && static_cast<int>(buffer.about.width) == context.width() &&
            static_cast<int>(buffer.about.height) == context.height())
            free = &buffer;
    }
    if (!free) {
        paintWaits = true;
        return;
    }
    paintWaits = false;
    ++g_paintSerial;
    const float width = static_cast<float>(g_width), height = static_cast<float>(g_height);
    gfx::set2D();
    gfx::clear(0xFFFFFF);
    paintPageCanvas(0, 0, width, height);
    paintPageContent(0, 0);
    paintSelectPopup();
    paintPageScrollbar(0, 0, width, height);
    g_mediaControls.paintOverlays(mediaPainter(), width, height, 0);
    g_nxGpu.endFrame();
    if (!context.readFrame(free->memory->data(), free->about.stride, free->memory->size())) {
        std::cerr << "[Page] could not read a frame back" << std::endl;
        return;
    }
    free->shown = true;
    ToBrowser::client->send(PP::FrameReady{free->about.generation, free->about.index});
}

/// `idle`: nothing asked for this turn
static void turn(bool idle) {
    g_cursorBlink = static_cast<int>(steadyMs() / (1000.0 / 60.0));
    g_pageCaretShown = false;
    mediaFrameStart();
    updatePageView();
    takeArrivedResources();
    pumpPageLoad();
    restoreTabScroll(false);
    runPageTurn();
    freeClosedPages();
    returnFreedMemory();
    runPendingNavigations();

    const bool imagesCame = ZepraBrowser::g_lazyImageLoader.pollCompleted() > 0;
    if (imagesCame) g_layoutPending = true;
    static double trimmedAt = 0;
    if (ZepraBrowser::g_lazyImageLoader.texturesOverBudget() && g_frameTimeMs - trimmedAt > 1000) {
        trimmedAt = g_frameTimeMs;
        trimImageTextures(false);
    }
    stepFrames(imagesCame);
    g_mediaControls.setPage(g_scriptContext ? g_scriptContext->media() : nullptr);
    if (!activePageResources()) return;   // its style sheets are on their way
    const bool changed = !idle || steadyMs() >= timerDueAt || imagesCame || g_layoutPending || g_clampScroll ||
                         Zepra::WebCore::domMutationVersion() != g_layoutDomVersion;
    if (NXRender::windowVisible() && changed) paint();
    sendState();
}

/// When the page needs its next turn: its half of scheduleNextFrame()
static void scheduleNextTurn() {
    using namespace ZepraBrowser::FrameSchedule;
    const double now = steadyMs();
    Demand demand;
    auto& heap = Zepra::Runtime::CellHeap::current();
    demand.animating = g_pageLoads.count(kTab) > 0 || g_mouseDown || g_mediaControls.animating() ||
                       heap.pendingFinalization() != 0 || heap.majorInProgress() || !g_pendingSubmission.url.empty() ||
                       !g_pendingNewTabs.empty() || !g_pendingScriptNavigation.url.empty() || historyTraversalWaits() ||
                       ZepraBrowser::g_lazyImageLoader.takeAnimationPainted();
    if (g_scriptContext) {
        demand.animating = demand.animating || g_scriptContext->wantsFrame() || (g_layoutRoot && g_animations->active()) ||
                           tabPlaysMedia(*activeTab());
        demand.nextDeadlineMs = g_scriptContext->nextTimerDeadlineMs();
    }
    addFramesDemand(demand);
    double delay = delayUntilNextFrame(demand, now);
    if (g_pageCaretShown) {
        Demand caret;
        caret.caretShown = true;
        caret.caretEpochMs = g_pageCaretEpochMs;
        delay = std::min(delay, delayUntilNextFrame(caret, now));
    }
    idleUntil = delay >= kIdleRefreshMs ? now + delay : 0;
    timerDueAt = demand.nextDeadlineMs;
    if (delay <= 0) NXRender::requestFrame();
    else NXRender::scheduleFrameIn(delay);
}

static void renderFrame() {
    if (leaving) {   // beacons go out; the browser ends the process when that takes long
        if (fetchPool().running() + fetchPool().queued() == 0) NXRender::requestQuit();
        else NXRender::scheduleFrameIn(20);
        return;
    }
    if (!committed) return;
    ScriptTurn::frameBegins();
    const double start = steadyMs();
    const bool idle = !stirred.exchange(false) && idleUntil != 0 && start >= idleUntil - 1;
    try {
        turn(idle);
    } catch (const std::exception& e) {
        std::cerr << "[Page] a frame ended with an error: " << e.what() << std::endl;
    }
    ToBrowser::client->sendHistory();
    g_lastFrameMs = steadyMs() - start;
    scheduleNextTurn();
}

// ---------------------------------------------------------------------------
// The start
// ---------------------------------------------------------------------------

/// What the page's code sets up once, with files still in reach
static void prepare() {
    g_width = NXRender::viewportWidth();
    g_height = NXRender::viewportHeight();
    g_pageFullscreen = true;   // the page starts at the window's corner
    g_nxGpu.init(g_width, g_height);
    g_nxGpu.setViewport(0, 0, g_width, g_height);
    NXRender::setRenderCallback(renderFrame);
    Zepra::WebCore::setMainThreadWaker(&wakeForPage);
    fetchPool().setJobDoneHook(&wakeForPage);
    ZepraBrowser::g_lazyImageLoader.setResultNotifier(&wakeForPage);
    initLayoutEngine();
    if (!webcore_init()) throw std::runtime_error("could not start WebCore");
    startImageLoader();

    Tab tab;
    tab.id = kTab;
    g_tabs.push_back(std::move(tab));
    g_activeTabId = kTab;
}

static int run(PP::PageClient& client, PP::PagePlatform& window) {
    ToBrowser::client = &client;
    platform = &window;
    NXRender::run();
    window.pollEvents();   // what is still queued goes out
    return 0;
}

} // namespace PageChild

/// main() of a page process
[[noreturn]] void zepra_page_main() {
    g_inPageProcess = true;
    Zepra::PageProcess::PageSteps steps;
    steps.prepare = &PageChild::prepare;
    steps.onMessage = &PageChild::onMessage;
    steps.run = &PageChild::run;
    Zepra::PageProcess::runPageProcess(steps);
}

#endif
