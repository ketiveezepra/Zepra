// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_frames.hpp
 * @brief The pages in <iframe> and <frame> elements
 *
 * A frame's page is loaded, styled, laid out and run by the same code as a
 * tab's: PageScope puts it in the page globals for as long as something is
 * done with it. This file has the frame tree, the loads of the frames, their
 * part of each browser frame, their painting, and which page gets the input.
 *
 * Nothing of a frame is freed while a script may be on the stack: a frame
 * whose element is gone is marked dead, a page that was replaced is retired,
 * and sweepFrames() frees them from the main loop.
 *
 * Included once into zepra_browser.cpp, after page_text_selection.hpp.
 */

#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "browser/box_transform.h"
#include "networking/site.hpp"
#include "scripting/worker_bindings.hpp"

namespace FramePolicy = ZepraBrowser::FramePolicy;
using Zepra::WebCore::FrameHost;
using Zepra::WebCore::FrameId;
using Zepra::WebCore::FrameSandbox;
using Zepra::WebCore::NavigationAnswer;

static bool jsDialogModalRunning();                                                        // page_dialogs.hpp
/// Saves what a link with a download attribute names; false when the link is
/// to be followed instead. `name`: what the attribute says
static bool saveLinkedFile(int pageId, int tabId, const std::string& url, const std::string& name, bool byScript);
static void syncWindowFocus();                                                             // keyboard_focus.hpp
static void logToTab(int tabId, const std::string& level, const std::string& message);
static void saveFrameDownload(int tabId, const std::string& pageUrl, Broker::DocumentAnswer& file, bool gesture);
static Tab* tabById(int tabId);
static DOMElement* findElementAt(LayoutBox* box, float x, float y);
static bool scrollToFragment(const std::string& fragment);
static std::string documentBaseUrl();
static std::optional<std::string> runJavascriptUrl(const std::string& url, const std::string& initiator);
static void setInteractionState(DOMElement* hovered, DOMElement* active, DOMElement* focused);
// The session history of the frames (page_history.hpp)
struct FramePage;
static void startFrameHistory(FramePage& frame);
static bool enterFrameDocument(FramePage& frame, const std::string& url, const std::string& origin);
static void leaveForErrorPage(FramePage& frame);
static void settleFrameHistory(FramePage& frame);
static void commitHistoryRecord(int pageId, uint64_t documentId, const Zepra::WebCore::HistoryRecord& record, bool push);

// ============================================================================
// A page that is not in the page globals
// ============================================================================

/// What the page globals hold of a page. The page in place has its state in
/// the globals, and nothing of worth in here.
struct PageSlot {
    std::unique_ptr<DOMDocument> document;
    std::unique_ptr<CSSEngine> cssEngine;
    std::unique_ptr<LayoutBox> layoutRoot;
    std::unique_ptr<ScriptContext> scriptContext;
    Zepra::WebCore::CSSAnimationController* animations = nullptr;
    std::string currentUrl;
    int pageId = 0;
    uint64_t layoutDomVersion = 0, layoutPass = 0;
    bool layoutPending = false, layoutPainted = false;
    LayoutInputs laidOutWith;
    PageHeightCache height;
    LayoutBox* focusedBox = nullptr;
    DOMElement* styledFocus = nullptr;
    bool hasCanvasBg = false;
    uint32_t canvasBgColor = 0xFFFFFF;
    uint8_t canvasBgAlpha = 255;
    PagePress pagePress;
    FieldDrag fieldDrag;
    std::vector<LinkHitBox> linkHitBoxes;
    std::unordered_map<const DOMElement*, ListNumbering> listNumbering;
    std::unordered_map<const DOMElement*, PaintOnlyBackground> paintOnlyBgBefore;
    std::decay_t<decltype(Zepra::WebCore::interactionState())> interaction;
    std::vector<SEL::Run> selRuns;
    SEL::Point selAnchor, selFocus;
    bool selRunsStale = true, selPressed = false, selDragged = false;
    ZepraBrowser::PageLayoutState layoutState;
    Zepra::WebCore::PageMediaState mediaState;

    // How the style changes stood when the page left the globals: the ones
    // since then are other pages' (domMutationVersion() counts for all)
    bool clean = false;
    uint64_t undescribedAt = 0, ownAt = 0;

    void swap() {
        std::swap(document, g_document);
        std::swap(cssEngine, g_cssEngine);
        std::swap(layoutRoot, g_layoutRoot);
        std::swap(scriptContext, g_scriptContext);
        std::swap(animations, g_animations);
        std::swap(currentUrl, g_currentUrl);
        std::swap(pageId, g_activeTabId);
        std::swap(layoutDomVersion, g_layoutDomVersion);
        std::swap(layoutPass, g_layoutPass);
        std::swap(layoutPending, g_layoutPending);
        std::swap(layoutPainted, g_layoutPainted);
        std::swap(laidOutWith, g_laidOutWith);
        std::swap(height, g_pageHeightCache);
        std::swap(focusedBox, g_focusedBox);
        std::swap(styledFocus, g_styledFocus);
        std::swap(hasCanvasBg, g_hasCanvasBg);
        std::swap(canvasBgColor, g_canvasBgColor);
        std::swap(canvasBgAlpha, g_canvasBgAlpha);
        std::swap(pagePress, g_pagePress);
        std::swap(fieldDrag, g_fieldDrag);
        std::swap(linkHitBoxes, g_linkHitBoxes);
        std::swap(listNumbering, g_listNumbering);
        std::swap(paintOnlyBgBefore, g_paintOnlyBgBefore);
        std::swap(interaction, Zepra::WebCore::interactionState());
        std::swap(selRuns, g_selRunsCache);
        std::swap(selAnchor, g_selAnchor);
        std::swap(selFocus, g_selFocus);
        std::swap(selRunsStale, g_selRunsStale);
        std::swap(selPressed, g_selPressed);
        std::swap(selDragged, g_selDragged);
        layoutState.swap();
        mediaState.swap();
    }

    void markChanges() {
        undescribedAt = OwnChanges::undescribed();
        ownAt = OwnChanges::total;
    }

    /// The page in place goes in here
    void park() {
        clean = Zepra::WebCore::domMutationVersion() == g_layoutDomVersion;
        markChanges();
        swap();
    }

    /// The page in here goes in place, dirty only when something of it changed
    void unpark() {
        swap();
        const uint64_t undescribed = OwnChanges::undescribed() - undescribedAt;
        const uint64_t others = std::min(undescribed, OwnChanges::total - ownAt);
        // Only a script that reaches into this page can have changed it unseen
        const bool perhapsMine =
            undescribed > others && g_scriptContext && g_scriptContext->sharedWithOtherFrames();
        if (g_cssEngine) g_cssEngine->ignoreUndescribedChanges(perhapsMine ? others : undescribed);
        const bool same = clean && !perhapsMine &&
                          !(g_document && Zepra::WebCore::styleChangesPending(g_document.get()));
        const uint64_t now = Zepra::WebCore::domMutationVersion();
        g_layoutDomVersion = same ? now : now - 1;
    }
};

/// The tab's page while a frame's is in place
static PageSlot& tabSlot() {
    static PageSlot slot;
    return slot;
}

// ============================================================================
// The frame tree
// ============================================================================

/// The page that asks for a navigation, as it was then (HTML "source snapshot
/// params"): when the load starts, its frame may show another document
struct AskingPage {
    int id = 0;
    std::string url;                       ///< the URL its origin comes from
    std::string initiator;                 ///< whose referrer and downloads they are: see pageInitiator()
    std::string originKey;
    FramePolicy::ContentPolicies policies;
    bool gesture = false;                  ///< the user had just clicked or typed in it
    bool mayDownload = true;
    /// Who it is for the broker: the browser's own record of it, taken when it asked
    std::optional<Broker::FrameRecord> record;
    FrameToken token;                      ///< ... and which document that was
};

/// What a blob: URL named when a navigation to it was asked for (it may be
/// revoked right after)
struct FrameBlob {
    std::string data, type;
};

/// What a navigation does to the session history once its document is shown
enum class HistoryHandling {
    Push,       ///< a new entry
    Replace,    ///< another one in place of the current entry
    Reload,     ///< the current entry stays, with its state
    Traverse    ///< the document is that of the current entry: back() or forward() went there
};

/// Where a frame is to go
struct FrameNavigation {
    std::string url;                       ///< absolute
    std::optional<std::string> srcdoc;     ///< the document itself (about:srcdoc)
    std::optional<NavigationPost> post;
    std::shared_ptr<const FrameBlob> blob;
    AskingPage asking;
    uint64_t targetDocument = 0;           ///< the frame's document then (0: none yet), which a javascript: URL is for
    std::string base;                      ///< the base URL of a blank page; empty: `asking.url`
    std::string referrerPolicy;
    HistoryHandling history = HistoryHandling::Push;
    bool initial = false;                  ///< the first one, that the element's attributes ask for
};

/// A document in a frame's session history: how it is loaded again
struct FrameDocumentSource {
    FrameNavigation source;
    std::string origin;                    ///< whose the states of its entries are
};

struct FramePage {
    int id = 0;
    int parent = 0;                        ///< a frame's id, or the tab's
    int tab = 0;
    DOMElement* element = nullptr;         ///< in the parent's document; null once destroyed
    size_t order = 0;                      ///< among its siblings, in tree order
    bool dead = false;                     ///< its element or tab is gone; freed by sweepFrames()
    bool tabGone = false;                  ///< with the whole page of the tab

    PageSlot slot;
    std::unique_ptr<Zepra::WebCore::CSSAnimationController> animations;
    std::unique_ptr<BrowserPageGeometry> geometry;
    uint64_t documentId = 0;               ///< PageLoad::pageId of the document in it

    std::string name;
    /// What location says. g_currentUrl is the URL its origin comes from: of a
    /// blank or srcdoc page that of the page that made it
    std::string documentUrl = "about:blank";
    std::string fallbackBase;              ///< the base URL of a blank or srcdoc page; empty: g_currentUrl
    std::string originKey;                 ///< equal for pages of one origin (see originKeyOf)
    std::string referrer;                  ///< document.referrer
    FrameSandbox sandbox;                  ///< of the document in it
    FramePolicy::SandboxLimits limits;     ///< the same sandbox, what the browser alone has to know
    bool blank = true;                     ///< the document is an empty about:blank
    bool errorPage = false;                ///< the document is the browser's: what was to come did not load
    bool scriptsWanted = false;            ///< something needs the window of a page that waits for one

    // The element's attributes as last looked at
    bool attributesRead = false, hasSrcdoc = false;
    uint32_t sourceSets = 0;               ///< DOMElement::sourceSets()
    std::string src, srcdoc, nameAttribute;
    /// The Blob its src named when it was set, and that URL
    std::optional<std::pair<std::string, std::shared_ptr<const FrameBlob>>> sourceBlob;
    bool sourceReplaces = false;           ///< src was set while its document was still loading: no history entry

    // Session history (page_history.hpp)
    PageEntries history;
    std::shared_ptr<FrameDocumentSource> shown;   ///< the document in it; null: an error page, which has no entry
    /// The entry the document in it had, while the one of the current entry is on its way
    std::optional<PageEntry> left;
    size_t leftIndex = 0;                  ///< where that is in `history`, unless entries went since
    size_t leftBehind = 0;                 ///< ... and Tab::joint: JointHistory::behind() then
    bool initialDocument = true;           ///< the about:blank it was made with: what comes next takes its entry
    bool reloadSource = false;             ///< location.reload() of a srcdoc page: the attributes are read again
    float scrollBack = 0;                  ///< scroll here once the page is tall enough...
    float scrollFrom = 0;                  ///< ...unless it has moved from here
    double scrollBackUntilMs = 0;          ///< ...or not at all after this

    std::optional<FrameNavigation> next;   ///< starts at the frame's next turn
    std::shared_ptr<const FrameNavigation> coming;   ///< what the document on its way is loaded for
    uint64_t navigationId = 0;
    std::shared_ptr<std::atomic<bool>> loadCancel;   ///< of the document on its way; null: none is
    bool loading = false;                  ///< `load` at the element is still to come
    bool loadEventDue = false;             ///< ... and may be fired now
    bool lazyWaiting = false;              ///< loading=lazy, and not near the viewport yet
    std::string scrollTarget;              ///< the fragment to go to once the page is there

    // Its viewport: the content box of the element, in the coordinates the
    // parent's boxes are painted at, and from those to the screen
    float x = 0, y = 0, width = 300, height = 150;
    ZepraBrowser::Affine matrix;
    bool hasBox = false;
    const LayoutBox* box = nullptr;        ///< as placeFrames() found it: good until the parent is laid out again
    uint64_t paintedAt = 0;                ///< g_paintSerial when it was last painted
    float scrollY = 0, reportedScrollY = 0;

    bool woken = false;
    double timersAt = 0;                   ///< not painted: its timers do not run before
    /// Not painted, with something queued that may be a posted message: when it
    /// gets another turn. Later each time, as it may be animation frames only.
    double recheckAt = std::numeric_limits<double>::infinity(), recheckDelay = 0;
};

static std::unordered_map<int, std::unique_ptr<FramePage>> g_frames;
static uint64_t g_paintSerial = 1;         ///< counts the paints of the window
/// Browser frames that still have to come, as something of the frames goes on.
/// Two: what a frame does can let the page around it go on in the one after.
static int g_frameWork = 0;
static constexpr int kFrameWork = 2;
static int g_pageScopes = 0;               ///< PageScopes that exchanged a page

/// What is known of every page with regard to frames: a tab's or a frame's
struct PageFrames {
    uint64_t scannedAt = ~0ull;            ///< domMutationVersion() when its frames were last looked for
    const DOMDocument* scanned = nullptr;
    std::string originKey;                 ///< a tab's page (a frame has its own)
    FramePolicy::ContentPolicies policies, metaPolicies;
    std::vector<std::string> metaTexts;          ///< the <meta> policies in metaPolicies
    FramePolicy::ContentPolicies nextPolicies;   ///< of the answer the tab is about to show
    PageSandbox sandbox;                         ///< of the document a tab shows (a frame has its own)
    std::string nextReferrer;                    ///< document.referrer of that page
    Zepra::WebCore::NavigationTiming nextTiming;   ///< when that page's load's steps happened
    uint32_t nextNumber = 0;                     ///< in a page process: see nextDocumentNumber()
    const LayoutBox* placedRoot = nullptr;       ///< the layout its frames were last sized by
    uint64_t placedPass = 0;
};
static std::unordered_map<int, PageFrames> g_pageFrames;

/// Pages that were replaced or whose frame is gone
struct RetiredPage {
    int tab = 0;
    bool keep = false;   ///< other frames may hold its objects: until the tab's page goes
    std::unique_ptr<DOMDocument> document;
    std::unique_ptr<CSSEngine> cssEngine;
    std::unique_ptr<LayoutBox> layoutRoot;
    std::unique_ptr<Zepra::WebCore::CSSAnimationController> animations;
    std::unique_ptr<BrowserPageGeometry> geometry;
    std::unique_ptr<ScriptContext> scripts;
};
static std::vector<std::unique_ptr<RetiredPage>> g_retiredPages;

// Which tab a frame is in, and the pages around it (their URLs, or
// Security::kOpaqueInitiator), also for the fetch threads. The pages around a
// frame stay the same as long as it lives.
static std::mutex g_frameTabsMutex;
// (neither map is destroyed: a fetch thread may still be there while the browser exits)
static auto& g_frameTabs = *new std::unordered_map<int, int>();
static auto& g_pagesAround = *new std::unordered_map<int, std::vector<std::string>>();

static int tabOfPage(int pageId) {
    std::lock_guard<std::mutex> lock(g_frameTabsMutex);
    auto it = g_frameTabs.find(pageId);
    return it == g_frameTabs.end() ? pageId : it->second;
}

/// The initiator the cookies of a page's request are judged by. For a page
/// with one of another site around it, no request is of its own site (RFC
/// 6265bis 5.2.1, "site for cookies").
static std::string cookieInitiator(int pageId, const std::string& initiator) {
    if (initiator.empty()) return initiator;
    std::lock_guard<std::mutex> lock(g_frameTabsMutex);
    auto it = g_pagesAround.find(pageId);
    if (it == g_pagesAround.end()) return initiator;
    const bool within = std::all_of(it->second.begin(), it->second.end(), [&](const std::string& around) {
        return Zepra::Networking::isSameSite(around, initiator);
    });
    return within ? initiator : std::string(ZepraBrowser::Security::kOpaqueInitiator);
}

/// A frame is gone. What was around it is remembered for a while: requests of
/// its page may still be on their way to a fetch thread.
static void forgetFrameTab(int id) {
    constexpr size_t kRemembered = 1024;
    static std::deque<int> gone;
    std::lock_guard<std::mutex> lock(g_frameTabsMutex);
    g_frameTabs.erase(id);
    gone.push_back(id);
    if (gone.size() <= kRemembered) return;
    g_pagesAround.erase(gone.front());
    gone.pop_front();
}

static FramePage* framePage(int id) {
    if (g_frames.empty()) return nullptr;
    auto it = g_frames.find(id);
    return it == g_frames.end() || it->second->dead ? nullptr : it->second.get();
}

static FramePage* frameOfElement(const DOMElement* element) {
    if (!element) return nullptr;
    for (const auto& [id, frame] : g_frames) {
        if (frame->element == element && !frame->dead) return frame.get();
    }
    return nullptr;
}

static bool tabHasFrames(int tabId) {
    return std::any_of(g_frames.begin(), g_frames.end(),
                       [tabId](const auto& f) { return f.second->tab == tabId && !f.second->dead; });
}

static bool isFrameElement(const DOMElement* element) {
    if (!element) return false;
    const std::string& tag = element->tagName();
    if (tag.size() != 6 && tag.size() != 5) return false;
    return ZepraBrowser::Security::schemeOf(tag + ":") == (tag.size() == 6 ? "iframe" : "frame");
}

// ============================================================================
// Pages by id: a tab's (its page may be in place, aside, or in its Tab) or a frame's
// ============================================================================

static int frontTabId() { return g_frame ? tabSlot().pageId : g_activeTabId; }

struct PageParts {
    DOMDocument* document = nullptr;
    CSSEngine* cssEngine = nullptr;
    LayoutBox* layoutRoot = nullptr;
    ScriptContext* scripts = nullptr;
};

static PageParts partsOf(int pageId) {
    if (pageId == g_activeTabId) return {g_document.get(), g_cssEngine.get(), g_layoutRoot.get(), g_scriptContext.get()};
    const PageSlot* slot = nullptr;
    if (g_frame && pageId == tabSlot().pageId) slot = &tabSlot();
    else if (const FramePage* frame = framePage(pageId)) slot = &frame->slot;
    if (slot) return {slot->document.get(), slot->cssEngine.get(), slot->layoutRoot.get(), slot->scriptContext.get()};
    if (const Tab* tab = tabById(pageId))
        return {tab->document.get(), tab->cssEngine.get(), tab->layoutRoot.get(), tab->scriptContext.get()};
    return {};
}

/// The page that shows `document`; 0 when none does
static int pageOfDocument(const DOMDocument* document) {
    if (!document) return 0;
    if (g_document.get() == document) return g_activeTabId;
    if (g_frame && tabSlot().document.get() == document) return tabSlot().pageId;
    for (const auto& [id, frame] : g_frames) {
        if (!frame->dead && frame->slot.document.get() == document) return id;
    }
    for (const Tab& tab : g_tabs) if (tab.document.get() == document) return tab.id;
    return 0;
}

static std::string urlOfPage(int pageId) {
    if (pageId == g_activeTabId) return g_currentUrl;
    if (g_frame && pageId == tabSlot().pageId) return tabSlot().currentUrl;
    if (const FramePage* frame = framePage(pageId)) return frame->slot.currentUrl;
    const Tab* tab = tabById(pageId);
    return tab ? shownUrl(*tab) : std::string();
}

/// An address's origin as pages are compared by: opaque ones equal no other
static std::string originKeyFor(const std::string& url) {
    static uint64_t opaque = 0;
    if (ZepraBrowser::Security::isHttpScheme(url)) return ZepraBrowser::Security::originOf(url).serialize();
    return "opaque:" + std::to_string(++opaque);
}

static std::string originKeyOf(int pageId) {
    if (const FramePage* frame = framePage(pageId)) return frame->originKey;
    auto it = g_pageFrames.find(pageId);
    return it == g_pageFrames.end() ? std::string() : it->second.originKey;
}

static std::string serializedOriginOf(int pageId) {
    const std::string key = originKeyOf(pageId);
    return key.empty() || key.compare(0, 7, "opaque:") == 0 ? std::string("null") : key;
}

static bool pagesSameOrigin(int a, int b) {
    if (a == b) return true;
    const std::string key = originKeyOf(a);
    return !key.empty() && key == originKeyOf(b);
}

static FramePolicy::ContentPolicies policiesOfPage(int pageId) {
    auto it = g_pageFrames.find(pageId);
    if (it == g_pageFrames.end()) return {};
    FramePolicy::ContentPolicies all = it->second.policies;
    all.insert(all.end(), it->second.metaPolicies.begin(), it->second.metaPolicies.end());
    return all;
}

static PageSandbox sandboxOf(int pageId) {
    if (const FramePage* frame = framePage(pageId)) return {frame->sandbox, frame->limits};
    auto it = g_pageFrames.find(pageId);
    return it == g_pageFrames.end() ? PageSandbox{} : it->second.sandbox;
}

/// pageInitiator() of a page that need not be in place
static std::string initiatorOf(int pageId) {
    if (sandboxOf(pageId).flags.opaqueOrigin) return ZepraBrowser::Security::kOpaqueInitiator;
    const std::string url = urlOfPage(pageId);
    return ZepraBrowser::Security::schemeOf(url) == "zepra" ? std::string() : url;
}

/// document.referrer of a page without an address that `initiator` made: its
/// URL, as the referrer policy leaves it for its own origin
static std::string makerReferrer(const std::string& initiator, const std::string& policy = {}) {
    return ZepraBrowser::Security::referrerUnder(policy, initiator, initiator);
}

static AskingPage askingPage(int pageId) {
    const FrameToken token = tokenOfPage(pageId);
    return {pageId, urlOfPage(pageId), initiatorOf(pageId), originKeyOf(pageId), policiesOfPage(pageId),
            ZepraBrowser::UA::hasTransientActivation(pageId), !sandboxOf(pageId).limits.downloads,
            frameRegistry().lookup(token), token};
}

/// In a page process: the browser's number for the document that `initiator`
/// (see initiatorOf) stands for
static uint32_t numberOfInitiator(const std::string& initiator) {
    const int tabId = frontTabId();
    if (initiator != initiatorOf(tabId)) {
        for (const auto& [id, frame] : g_frames) {
            if (frame->dead || initiatorOf(id) != initiator) continue;
            if (const uint32_t number = ToBrowser::numberOf(tokenOfPage(id))) return number;
        }
    }
    return ToBrowser::numberOf(tokenOfPage(tabId));
}

static std::vector<int> childFramesOf(int pageId) {
    std::vector<const FramePage*> children;
    for (const auto& [id, frame] : g_frames) {
        if (frame->parent == pageId && !frame->dead) children.push_back(frame.get());
    }
    std::sort(children.begin(), children.end(), [](const FramePage* a, const FramePage* b) {
        return a->order != b->order ? a->order < b->order : a->id < b->id;
    });
    std::vector<int> ids;
    for (const FramePage* child : children) ids.push_back(child->id);
    return ids;
}

// ============================================================================
// PageScope
// ============================================================================

PageScope::PageScope(int pageId, uint64_t documentId) {
    FramePage* target = nullptr;
    if (pageId != 0 && pageId != frontTabId()) {
        target = framePage(pageId);
        if (!target || (documentId && target->documentId != documentId)) return;
    }
    entered_ = true;
    from_ = g_frame;
    to_ = target;
    if (from_ == to_) return;
    ++g_pageScopes;
    if (to_) noPause_.emplace();
    nested_ = std::make_unique<ZepraBrowser::NestedLayout>();
    fontPage_ = Zepra::Fonts::FontManager::instance().setWebFontPage(to_ ? (uint64_t)to_->id : 0);
    (from_ ? from_->slot : tabSlot()).park();
    g_frame = to_;
    (to_ ? to_->slot : tabSlot()).unpark();
}

PageScope::~PageScope() {
    if (!entered_ || from_ == to_) return;
    (to_ ? to_->slot : tabSlot()).park();
    g_frame = from_;
    (from_ ? from_->slot : tabSlot()).unpark();
    Zepra::Fonts::FontManager::instance().setWebFontPage(fontPage_);
    --g_pageScopes;
}

static float pageScrollY() {
    if (g_frame) return g_frame->scrollY;
    const Tab* tab = activeTab();
    return tab ? tab->scrollY : 0;
}
static void setPageScrollY(float y) {
    if (g_frame) g_frame->scrollY = y;
    else if (Tab* tab = activeTab()) tab->scrollY = y;
}
static float pageOriginX() { return g_frame ? g_frame->x : g_pageView.x; }
static float pageOriginY() { return g_frame ? g_frame->y : g_pageView.y; }
static std::string pageFallbackBase() {
    return g_frame && !g_frame->fallbackBase.empty() ? g_frame->fallbackBase : g_currentUrl;
}
static float frameWidth() { return g_frame ? g_frame->width : 0; }
static float frameHeight() { return g_frame ? g_frame->height : 0; }

/// Whether the user can scroll the frame in place: not with scrolling=no, nor
/// when the root (else the body) hides what overflows
static bool pageScrolls() {
    if (g_frame) {
        if (!g_frame->element) return false;
        const std::string scrolling = g_frame->element->getAttribute("scrolling");
        for (const char* no : {"no", "off", "noscroll"}) if (strcasecmp(scrolling.c_str(), no) == 0) return false;
    }
    if (!g_document || !g_cssEngine) return true;
    using Zepra::WebCore::OverflowValue;
    auto hides = [](const CSSComputedStyle* style) {
        return style && (style->overflowY == OverflowValue::Hidden || style->overflowY == OverflowValue::Clip);
    };
    DOMElement* html = g_document->documentElement();
    const CSSComputedStyle* root = html ? g_cssEngine->getComputedStyle(html) : nullptr;
    if (hides(root)) return false;
    if (root && root->overflowY != OverflowValue::Visible) return true;
    return !(g_document->body() && hides(g_cssEngine->getComputedStyle(g_document->body())));
}

// ============================================================================
// Making, retiring and freeing frames
// ============================================================================

/// A frame stopped loading without a `load` at its element: the window's
/// load event of the page around it may have waited for that
static void frameStoppedLoading(FramePage& frame) {
    frame.loading = frame.loadEventDue = false;
    if (FramePage* around = framePage(frame.parent)) around->woken = true;
    g_frameWork = kFrameWork;
}

static void markFrameDead(FramePage& frame, bool withTab) {
    frame.tabGone = frame.tabGone || withTab;
    if (frame.dead && !withTab) return;
    const bool wasDead = std::exchange(frame.dead, true);
    if (frame.loadCancel) frame.loadCancel->store(true);
    frame.next.reset();
    frameStoppedLoading(frame);
    revokeDocuments(frame.id);
    if (wasDead) return;
    if (Tab* tab = tabById(frame.tab)) tab->joint.forget(frame.id);
    for (auto& [id, child] : g_frames) if (child->parent == frame.id) markFrameDead(*child, withTab);
}

/// Takes a page out of use. Its scripts stop now; it is freed by sweepFrames().
static RetiredPage* retirePage(int tabId, std::unique_ptr<DOMDocument>& document, std::unique_ptr<CSSEngine>& css,
                               std::unique_ptr<LayoutBox>& boxes, std::unique_ptr<ScriptContext>& scripts) {
    if (!document && !css && !boxes && !scripts) return nullptr;
    auto retired = std::make_unique<RetiredPage>();
    retired->tab = tabId;
    if (scripts) {
        retired->keep = scripts->sharedWithOtherFrames();
        if (scripts->media()) g_mediaControls.forgetPage(scripts->media());
        scripts->frameDiscarded();
    }
    retired->document = std::move(document);
    retired->cssEngine = std::move(css);
    retired->layoutRoot = std::move(boxes);
    retired->scripts = std::move(scripts);
    g_retiredPages.push_back(std::move(retired));
    g_frameWork = kFrameWork;
    return g_retiredPages.back().get();
}

/// The document in the frame in place makes way for another one
static void retireFrameDocument() {
    FramePage& frame = *g_frame;
    frame.documentId = 0;   // (functions of the old page that others hold ask for nothing in the new one's name)
    for (auto& [id, child] : g_frames) if (child->parent == frame.id) markFrameDead(*child, false);
    ZepraBrowser::g_lazyImageLoader.cancelTab(frame.id);   // (they point at its boxes)
    ZepraBrowser::g_lazyImageLoader.releaseTab(frame.id);
    if (RetiredPage* old = retirePage(frame.tab, g_document, g_cssEngine, g_layoutRoot, g_scriptContext)) {
        old->animations = std::move(frame.animations);
        old->geometry = std::move(frame.geometry);
        frame.animations = std::make_unique<Zepra::WebCore::CSSAnimationController>();
        g_animations = frame.animations.get();
    }
    g_focusedBox = nullptr;
    g_styledFocus = nullptr;
    g_pagePress = {};
    g_fieldDrag = {};
    g_linkHitBoxes.clear();
    g_listNumbering.clear();
    g_paintOnlyBgBefore.clear();
    g_hasCanvasBg = false;
    Zepra::WebCore::interactionState() = {};
    Zepra::WebCore::clearContainers();
    clearPageSelection();
    g_pageLoads.erase(frame.id);
    g_pageResources.erase(frame.id);
    revokeDocuments(frame.id);
    g_pageFrames.erase(frame.id);
    frame.scriptsWanted = false;
    frame.scrollY = frame.reportedScrollY = 0;
    // Where it wanted to go goes with it
    if (frame.next && frame.next->asking.id == frame.id) frame.next.reset();
}

static void dropPagesOfTab(int tabId, std::unique_ptr<DOMDocument>& document, std::unique_ptr<CSSEngine>& css,
                           std::unique_ptr<LayoutBox>& boxes, std::unique_ptr<ScriptContext>& scripts) {
    if (Tab* tab = tabById(tabId)) {   // the steps back and forward within the page
        tab->joint.clear();
        tab->history = {};
    }
    bool any = scripts && scripts->sharedWithOtherFrames();
    for (auto& [id, frame] : g_frames) {
        if (frame->tab != tabId) continue;
        markFrameDead(*frame, true);
        any = true;
    }
    for (auto& page : g_retiredPages) {
        if (page->tab != tabId) continue;
        page->keep = false;
        any = true;
    }
    if (!any) return;   // the usual page: its caller replaces it
    if (RetiredPage* old = retirePage(tabId, document, css, boxes, scripts)) old->keep = false;
}

/// The page of the tab in front is over, though still painted: neither it nor
/// its frames run a script any more
static void holdPagesOfTab(int tabId) {
    if (g_scriptContext) g_scriptContext->holdScripts(true);
    for (auto& [id, frame] : g_frames)
        if (frame->tab == tabId && frame->slot.scriptContext) frame->slot.scriptContext->holdScripts(true);
}

/// Frees dead frames and retired pages. Only from the main loop.
static void sweepFrames(bool closing = false) {
    if (g_frames.empty() && g_retiredPages.empty()) return;
    if (g_frame || g_pageScopes > 0 || (!closing && jsDialogModalRunning())) return;
    std::vector<int> dead;
    for (const auto& [id, frame] : g_frames) {
        if (closing || (frame->dead && !scriptPausedIn(frame->tab))) dead.push_back(id);
    }
    for (int id : dead) {
        FramePage& frame = *g_frames[id];
        ZepraBrowser::g_lazyImageLoader.cancelTab(id);
        ZepraBrowser::g_lazyImageLoader.releaseTab(id);
        PageSlot& page = frame.slot;
        if (RetiredPage* old = retirePage(frame.tab, page.document, page.cssEngine, page.layoutRoot, page.scriptContext)) {
            old->animations = std::move(frame.animations);
            old->geometry = std::move(frame.geometry);
            if (frame.tabGone) old->keep = false;
        }
        Zepra::Fonts::FontManager::instance().clearWebFonts((uint64_t)id);
        ZepraBrowser::Security::forgetTab(id);
        ZepraBrowser::UA::forget(id);
        g_pageLoads.erase(id);
        g_pageResources.erase(id);
        revokeDocuments(id);
        g_pageFrames.erase(id);
        g_frames.erase(id);
        forgetFrameTab(id);
    }
    std::vector<std::unique_ptr<RetiredPage>> going;
    for (auto& page : g_retiredPages) {
        if (closing || (!page->keep && !scriptPausedIn(page->tab))) going.push_back(std::move(page));
    }
    std::erase(g_retiredPages, nullptr);
    // They may hold each other's objects: no script is left when the first document goes
    for (auto& page : going) page->scripts.reset();
    going.clear();
}

/// The sandbox a document loaded into the frame gets from its element and the page around
static FrameSandbox sandboxFor(const FramePage& frame) {
    const FrameSandbox around = sandboxOf(frame.parent).flags;
    if (!frame.element || !frame.element->hasAttribute("sandbox")) return around;
    return Zepra::WebCore::parseFrameSandbox(frame.element->getAttribute("sandbox"), around);
}

static FramePolicy::SandboxLimits limitsFor(const FramePage& frame) {
    const FramePolicy::SandboxLimits around = sandboxOf(frame.parent).limits;
    if (!frame.element || !frame.element->hasAttribute("sandbox")) return around;
    return FramePolicy::sandboxLimits(frame.element->getAttribute("sandbox"), around);
}

static float frameLength(const DOMElement& element, const char* name, float otherwise) {
    const std::string text = element.getAttribute(name);
    char* end = nullptr;
    const float value = std::strtof(text.c_str(), &end);
    return end == text.c_str() || !std::isfinite(value) || value < 0 || text.find('%') != std::string::npos ? otherwise
                                                                                                           : value;
}

/// The frame of an element that has none yet. Null: it may not have one.
static FramePage* makeFrame(int parentId, DOMElement* element) {
    constexpr int kDeepest = 20;
    constexpr size_t kMostInTab = 1000;
    int depth = 0;
    for (const FramePage* around = framePage(parentId); around; around = framePage(around->parent)) ++depth;
    const int tabId = tabOfPage(parentId);
    const size_t inTab = (size_t)std::count_if(g_frames.begin(), g_frames.end(),
                                               [tabId](const auto& f) { return f.second->tab == tabId; });
    if (depth >= kDeepest || inTab >= kMostInTab) return nullptr;

    auto made = std::make_unique<FramePage>();
    FramePage& frame = *made;
    frame.id = g_nextTabId++;
    frame.parent = parentId;
    frame.tab = tabId;
    frame.element = element;
    frame.order = std::numeric_limits<size_t>::max();   // (until the page is looked through)
    frame.name = frame.nameAttribute = element->getAttribute("name");
    frame.width = frameLength(*element, "width", 300);
    frame.height = frameLength(*element, "height", 150);
    frame.animations = std::make_unique<Zepra::WebCore::CSSAnimationController>();
    frame.slot.animations = frame.animations.get();
    frame.slot.pageId = frame.id;
    frame.slot.markChanges();
    // The page it starts with is blank, and of the parent's origin
    frame.sandbox = sandboxFor(frame);
    frame.limits = limitsFor(frame);
    frame.originKey = frame.sandbox.opaqueOrigin ? originKeyFor({}) : originKeyOf(parentId);
    {
        PageScope around(parentId);
        frame.slot.currentUrl = urlOfPage(parentId);
        if (around) frame.fallbackBase = documentBaseUrl();
    }
    frame.referrer = makerReferrer(initiatorOf(parentId));
    ZepraBrowser::Security::setTabPage(frame.id, frame.slot.currentUrl);
    {
        const std::string parentUrl = initiatorOf(parentId);
        std::lock_guard<std::mutex> lock(g_frameTabsMutex);
        g_frameTabs[frame.id] = tabId;
        std::vector<std::string> around;
        if (auto outer = g_pagesAround.find(parentId); outer != g_pagesAround.end()) around = outer->second;
        around.push_back(ZepraBrowser::Security::isHttpScheme(parentUrl) ? parentUrl
                                                                         : std::string(ZepraBrowser::Security::kOpaqueInitiator));
        g_pagesAround[frame.id] = std::move(around);
    }
    g_pageFrames[frame.id].policies = policiesOfPage(parentId);
    startFrameHistory(frame);
    g_frames.emplace(frame.id, std::move(made));
    g_frameWork = kFrameWork;
    NXRender::requestFrame();
    return &frame;
}

/// The frame elements of a tree in order, and the policies of the <meta>
/// elements in its <head> (HTML 4.2.5.3: elsewhere they do not count)
static void findFrameElements(const DOMNode* node, std::vector<DOMElement*>& frames, std::vector<std::string>& policies) {
    const bool head = node->nodeType() == NodeType::Element && static_cast<const DOMElement*>(node)->tagName() == "head";
    for (const auto& child : node->childNodes()) {
        if (child->nodeType() == NodeType::Element) {
            auto* element = static_cast<DOMElement*>(child.get());
            const std::string& tag = element->tagName();
            if (isFrameElement(element)) frames.push_back(element);
            else if (head && tag == "meta" && element->hasAttribute("http-equiv") &&
                     strcasecmp(element->getAttribute("http-equiv").c_str(), "Content-Security-Policy") == 0)
                policies.push_back(element->getAttribute("content"));
            if (const auto* shadow = element->shadowRoot()) findFrameElements(shadow, frames, policies);
        }
        if (!child->childNodes().empty()) findFrameElements(child.get(), frames, policies);
    }
}

/// The same for a page without frame elements: its <head> is all there is to look at
static void findHeadPolicies(const DOMDocument& document, std::vector<std::string>& policies) {
    const DOMElement* html = document.documentElement();
    if (!html) return;
    std::vector<DOMElement*> none;
    for (const auto& child : html->childNodes()) {
        if (child->nodeType() == NodeType::Element && static_cast<const DOMElement*>(child.get())->tagName() == "head")
            findFrameElements(child.get(), none, policies);
    }
}

/// Matches the frames of a page with the frame elements in its document,
/// when that changed since the last time. Runs no script and loads nothing.
static void syncFrames(int pageId) {
    const DOMDocument* document = partsOf(pageId).document;
    const uint64_t version = Zepra::WebCore::domMutationVersion();
    PageFrames& page = g_pageFrames[pageId];
    if (page.scannedAt == version && page.scanned == document) return;
    page.scannedAt = version;
    if (page.scanned != document) {
        page.metaPolicies.clear();
        page.metaTexts.clear();
    }
    page.scanned = document;
    std::vector<DOMElement*> elements;
    std::vector<std::string> policies;
    if (document && Zepra::WebCore::mayHaveFrameElements(document)) findFrameElements(document, elements, policies);
    else if (document) findHeadPolicies(*document, policies);
    // A policy holds for as long as the document does, also when its element goes
    std::vector<std::string> news;
    for (std::string& text : policies) {
        if (std::find(page.metaTexts.begin(), page.metaTexts.end(), text) != page.metaTexts.end()) continue;
        FramePolicy::ContentPolicies found;
        FramePolicy::addMetaPolicy(found, text);
        frameRegistry().addFramePolicies(tokenOfPage(pageId), found);
        page.metaPolicies.insert(page.metaPolicies.end(), found.begin(), found.end());
        if (inPageProcess()) news.push_back(text);
        page.metaTexts.push_back(std::move(text));
    }
    // (the browser has to know them before it is asked for a frame's document)
    if (!news.empty() && !ToBrowser::policies(tokenOfPage(pageId), news)) {
        for (const std::string& text : news) std::erase(page.metaTexts, text);
        elements.clear();
    }
    if (elements.empty() && g_frames.empty()) return;
    std::vector<FramePage*> gone;
    std::vector<DOMElement*> fresh = elements;
    for (auto& [id, frame] : g_frames) {
        if (frame->parent != pageId || frame->dead) continue;
        auto at = std::find(elements.begin(), elements.end(), frame->element);
        if (at == elements.end()) {
            gone.push_back(frame.get());
            continue;
        }
        frame->order = (size_t)(at - elements.begin());
        std::erase(fresh, frame->element);
    }
    for (FramePage* frame : gone) markFrameDead(*frame, false);
    for (DOMElement* element : fresh) {
        FramePage* frame = makeFrame(pageId, element);
        if (!frame) break;
        frame->order = (size_t)(std::find(elements.begin(), elements.end(), element) - elements.begin());
    }
}

/// The window's load event of a page waits for these
static bool childFramesLoading(int pageId) {
    syncFrames(pageId);
    for (const auto& [id, frame] : g_frames) {
        if (frame->parent != pageId || frame->dead || frame->lazyWaiting) continue;
        if (!frame->attributesRead || frame->loading || frame->next) return true;
    }
    return false;
}

// ============================================================================
// Commits (called by commitPageLoad and startPageScripts)
// ============================================================================

static void frameDocumentCommitted(uint64_t documentId) {
    g_frame->documentId = documentId;
    g_frame->geometry = std::make_unique<BrowserPageGeometry>(g_frame->id, documentId);
}

static bool frameShowsDocument(int pageId, uint64_t documentId) {
    const FramePage* frame = framePage(pageId);
    return frame && frame->documentId == documentId;
}
/// Whether anything in a document runs script, plays, or has a page of its
/// own to wait for
static bool needsScripts(const DOMNode* node) {
    for (const auto& child : node->childNodes()) {
        if (child->nodeType() == NodeType::Element) {
            const auto* element = static_cast<const DOMElement*>(child.get());
            const std::string& tag = element->tagName();
            for (const char* name : {"script", "video", "audio", "iframe", "frame", "object", "embed"})
                if (strcasecmp(tag.c_str(), name) == 0) return true;
            for (const auto& attribute : element->attributes())
                if (strncasecmp(attribute.first.c_str(), "on", 2) == 0) return true;
        }
        if (!child->childNodes().empty() && needsScripts(child.get())) return true;
    }
    return false;
}
/// A script context costs megabytes, and most of the frames of an advert are
/// pages without a script. The frame in place gets one when its document needs
/// it (`parsed`: all of it is there), and otherwise once a script reaches for
/// its window (contextOf) or the user turns to it (wakeFrameScripts).
static bool frameWaitsForScripts(bool parsed) {
    if (!g_frame || g_frame->scriptsWanted) return false;
    return g_frame->blank || (parsed && !needsScripts(g_document.get()));
}
/// The document of the frame in place is there, without a window whose load event would say so
static void frameLoadedWithoutScripts() {
    if (!g_frame || g_frame->blank) return;
    if (g_frame->loading) g_frame->loadEventDue = true;
    if (PageResources* res = activePageResources()) res->styles->takeLinkEvents();   // no one listens
}
static bool showsErrorPage() {
    if (g_frame) return g_frame->errorPage;
    const Tab* tab = tabById(g_activeTabId);
    return tab && tab->showingErrorPage;
}
static int parentOfFrame() { return g_frame ? g_frame->parent : 0; }
static FramePolicy::ContentPolicies nextDocumentPolicies() {
    const PageFrames& page = g_pageFrames[g_activeTabId];
    return g_frame ? page.policies : page.nextPolicies;
}
static uint32_t nextDocumentNumber() {
    if (!g_frame) return 1;   // (kTabDocument)
    if (const uint32_t given = std::exchange(g_pageFrames[g_activeTabId].nextNumber, 0)) return given;
    // The blank page a frame starts with
    const uint32_t around = ToBrowser::numberOf(tokenOfPage(g_frame->parent));
    return ToBrowser::localDocument(around, around, frameHasOpaqueOrigin());
}
/// The origin of the document in place, a tab's or a frame's, is not that of its
/// address (sandboxed, or made by a page that is). A file has none others could name anyway.
static bool frameHasOpaqueOrigin() {
    return sandboxOf(g_activeTabId).flags.opaqueOrigin ||
           (g_frame && ZepraBrowser::Security::isHttpScheme(g_currentUrl) && g_frame->originKey.compare(0, 7, "opaque:") == 0);
}
/// Whether the sandbox of a page, a tab's or a frame's, keeps it from opening
/// `url` in a new tab. Without allow-popups-to-escape-sandbox the new page would
/// have to keep the sandbox: a tab has only that of its own answer, so none opens.
static bool frameMayNotOpenTabs(int pageId, const std::string& url) {
    const PageSandbox sandbox = sandboxOf(pageId);
    if (!sandbox.flags.popups && !sandbox.limits.popupsKeepIt) return false;
    logToTab(tabOfPage(pageId), "error", "A sandboxed page may not open a new tab for " + url);
    return true;
}
static bool frameForbidsScripts() { return sandboxOf(g_activeTabId).flags.scripts; }
static bool frameForbidsForms() { return sandboxOf(g_activeTabId).flags.forms; }

/// Each policy's `sandbox` holds for a document as a frame's attribute does
static void applyPolicySandbox(const FramePolicy::ContentPolicies& policies, FrameSandbox& flags, FramePolicy::SandboxLimits& limits) {
    for (const FramePolicy::ContentPolicy& policy : policies) {
        if (!policy.sandbox) continue;
        flags = Zepra::WebCore::parseFrameSandbox(*policy.sandbox, flags);
        limits = FramePolicy::sandboxLimits(*policy.sandbox, limits);
    }
}
static PageSandbox nextTabSandbox() {
    PageSandbox sandbox;
    if (!showsErrorPage()) applyPolicySandbox(g_pageFrames[g_activeTabId].nextPolicies, sandbox.flags, sandbox.limits);
    return sandbox;
}
static void tabDocumentCommitted(int tabId, const PageSandbox& sandbox) { g_pageFrames[tabId].sandbox = sandbox; }
static std::string frameDocumentUrl() { return g_frame ? g_frame->documentUrl : g_currentUrl; }
static Zepra::WebCore::PageGeometry* geometryOfPage() {
    return g_frame && g_frame->geometry ? g_frame->geometry.get() : pageGeometry();
}

static FrameHost& frameHost();

/// A duplicate of a tab, and one a page opens (HTML 7.3.1.7), starts with a copy of its sessionStorage
static void copySessionStorage(int fromTab, int toTab) {
    if (tabById(fromTab) && tabById(toTab)) storageBroker().copySession(fromTab, toTab);
}

static void connectFrameScripts() {
    const int id = g_activeTabId;
    std::string referrer = g_frame ? g_frame->referrer : std::string();
    if (!g_frame) {
        PageFrames& page = g_pageFrames[id];
        FramePolicy::ContentPolicies policies = std::move(page.nextPolicies);
        referrer = std::move(page.nextReferrer);
        g_scriptContext->setNavigationTiming(std::exchange(page.nextTiming, {}));
        const PageSandbox sandbox = page.sandbox;
        page = {};
        page.policies = std::move(policies);
        page.sandbox = sandbox;
        page.originKey = originKeyFor(sandbox.flags.opaqueOrigin ? std::string() : g_currentUrl);
    }
    g_scriptContext->setFrame(&frameHost(), (FrameId)id, sandboxOf(id).flags);
    g_scriptContext->setReferrer(referrer);
    g_scriptContext->setChildFramesLoading([id] { return childFramesLoading(id); });
    if (!g_frame) return;
    // After the window's own load event, `load` fires at the element (once
    // the script is done, with the parent's page in place)
    g_scriptContext->addEventListener("load", [id, documentId = g_frame->documentId] {
        FramePage* frame = framePage(id);
        if (frame && frame->documentId == documentId && frame->loading) frame->loadEventDue = true;
    });
}

// ============================================================================
// Navigation
// ============================================================================

/// The page a target names, seen from `source`; 0: a new tab
static int resolveTarget(int source, const std::string& target) {
    if (target.empty() || strcasecmp(target.c_str(), "_self") == 0) return source;
    if (strcasecmp(target.c_str(), "_blank") == 0) return 0;
    if (strcasecmp(target.c_str(), "_top") == 0) return tabOfPage(source);
    if (strcasecmp(target.c_str(), "_parent") == 0) {
        const FramePage* frame = framePage(source);
        return frame ? frame->parent : source;
    }
    const FramePage* own = framePage(source);
    if (own && own->name == target) return source;
    // Its own frames first, then the others of the tab
    for (int start : {source, tabOfPage(source)}) {
        std::vector<int> pages{start};
        for (size_t i = 0; i < pages.size(); ++i) {
            const FramePage* frame = framePage(pages[i]);
            if (frame && frame->name == target) return frame->id;
            for (int child : childFramesOf(pages[i])) pages.push_back(child);
        }
    }
    return 0;
}

/// The Blob a blob: URL names, for the page `source`: it is in the registry of
/// the page that made it, one of the same origin
static std::shared_ptr<const FrameBlob> blobFor(int source, const std::string& url) {
    const int tabId = tabOfPage(source);
    std::vector<int> pages{source, tabId};
    for (const auto& [id, frame] : g_frames) if (frame->tab == tabId && !frame->dead) pages.push_back(id);
    for (int id : pages) {
        ScriptContext* scripts = pagesSameOrigin(source, id) ? partsOf(id).scripts : nullptr;
        FrameBlob blob;
        if (scripts && Zepra::WebCore::readInMemoryUrl(scripts->vm(), url, blob.data, blob.type))
            return std::make_shared<const FrameBlob>(std::move(blob));
    }
    return nullptr;
}

/// The `load` listeners of a page's window ran (HTML "completely loaded")
static bool documentLoaded(int pageId) {
    if (const ScriptContext* scripts = partsOf(pageId).scripts) return scripts->completelyLoaded();
    return g_pageLoads.count(pageId) == 0;   // (a blank page without a window)
}

/// Loads `url` into the page `target`, when `source` may do that (HTML
/// "allowed by sandboxing to navigate"). It starts after the script task.
/// `unlessLoading`: it adds no history entry while the target still loads,
/// but with a click or key press of the user's (location, a page's own form)
static NavigationAnswer requestNavigation(int source, int target, const std::string& url, const NavigationPost* post,
                                          HistoryHandling history = HistoryHandling::Push, bool unlessLoading = false) {
    const int tabId = tabOfPage(target);
    auto refuse = [&](const char* why, NavigationAnswer answer = NavigationAnswer::Refused) {
        logToTab(tabId, "error", "A frame may not navigate " + std::string(target == tabId ? "the page around it" : "another frame") +
                                     " to " + url + ": " + why);
        return answer;
    };
    const FramePage* from = framePage(source);
    FramePage* frame = framePage(target);
    // A page that is gone asks for nothing (its scripts may still be held by others)
    if ((!from && !tabById(source)) || (!frame && !tabById(target))) return NavigationAnswer::Refused;
    AskingPage asking = askingPage(source);
    if (asking.url.empty()) return NavigationAnswer::Refused;
    const std::string scheme = ZepraBrowser::Security::schemeOf(url);
    if (history == HistoryHandling::Push && unlessLoading && !asking.gesture && !documentLoaded(target))
        history = HistoryHandling::Replace;
    if (!frame) {
        if (from) {
            const bool gesture = asking.gesture;
            if (from->sandbox.topNavigation && !(gesture && !from->sandbox.topNavigationByUser))
                return refuse("it is sandboxed", NavigationAnswer::Sandboxed);
            if (!gesture && !pagesSameOrigin(source, target)) return refuse("it needs a click or key press");
            if (scheme == "javascript") return refuse("script of another page");
        }
        if (!ZepraBrowser::UA::allowScriptNavigation(target)) return NavigationAnswer::Refused;
        if (post) g_pendingSubmission = {url, false, target, true, *post, asking.initiator, history != HistoryHandling::Push, from != nullptr};
        else g_pendingScriptNavigation = {url, target, asking.initiator, history != HistoryHandling::Push};
        NXRender::requestFrame();
        return NavigationAnswer::Started;
    }
    if (source != target) {
        bool inside = false, reaches = pagesSameOrigin(source, target);
        for (int around = frame->parent; around; ) {
            inside = inside || around == source;
            reaches = reaches || pagesSameOrigin(source, around);
            const FramePage* page = framePage(around);
            around = page ? page->parent : 0;
        }
        if (!inside && from && from->sandbox.active) return refuse("it is sandboxed", NavigationAnswer::Sandboxed);
        if (!inside && !reaches) return refuse("it is of another origin");
        if (scheme == "javascript" && !pagesSameOrigin(source, target)) return refuse("script of another origin");
    }
    if (!ZepraBrowser::UA::allowScriptNavigation(tabId)) return NavigationAnswer::Refused;
    // To the address it shows (HTML 7.4.2.2 "navigate", step 12)
    if (history == HistoryHandling::Push && frame->shown && url == frame->documentUrl && pagesSameOrigin(source, target))
        history = HistoryHandling::Replace;
    FrameNavigation next;
    next.url = url;
    if (post) next.post = *post;
    if (scheme == "blob") next.blob = blobFor(source, url);
    next.asking = std::move(asking);
    next.targetDocument = frame->documentId;
    next.history = history;
    frame->next = std::move(next);
    frame->lazyWaiting = false;
    g_frameWork = kFrameWork;
    NXRender::requestFrame();
    return NavigationAnswer::Started;
}

/// Whether what a page's link or form asks for is decided here: in a frame
/// always, on a tab's page when the target is one of its frames
static bool frameTargeted(int pageId, const std::string& target) {
    if (framePage(pageId)) return true;
    if (target.empty() || target[0] == '_' || g_frames.empty()) return false;
    const int page = resolveTarget(pageId, target);
    return page != 0 && page != pageId;
}

static void submitToFrame(int pageId, const std::string& url, const std::string& target, const NavigationPost* post,
                          bool form) {
    if (const int page = resolveTarget(pageId, target)) {
        requestNavigation(pageId, page, url, post, HistoryHandling::Push, form && page == pageId);
        return;
    }
    const FramePage* frame = framePage(pageId);
    if (!frame || ZepraBrowser::Security::schemeOf(url) == "javascript") return;
    if (frameMayNotOpenTabs(pageId, url)) return;
    const std::string initiator = initiatorOf(pageId);
    if (!mayOpenPopup(frame->tab, initiator, pageId)) {
        notePopupBlocked(frame->tab, post ? std::string() : url);
        return;
    }
    submitLater({url, true, frame->tab, post != nullptr, post ? *post : NavigationPost{}, initiator});
}

/// A script of the page in place clicked a link: goes there once its task is over
static void followScriptedLink(int pageId, int tabId, const std::string& href, const std::string& target,
                               const std::optional<std::string>& download) {
    namespace Sec = ZepraBrowser::Security;
    std::string url = resolveUrl(documentBaseUrl(), href);
    if (url.empty()) return;
    if (download && saveLinkedFile(pageId, tabId, url, *download, true)) return;
    // (a fragment is one of the document itself, also of one without an address)
    if (g_frame && !href.empty() && href[0] == '#') url = Sec::withoutFragment(g_frame->documentUrl) + href;
    if (frameTargeted(pageId, target)) {
        submitToFrame(pageId, url, target, nullptr, false);
        return;
    }
    const bool newTab = strcasecmp(target.c_str(), "_blank") == 0;
    if (newTab && Sec::schemeOf(url) == "javascript") return;
    if (newTab && frameMayNotOpenTabs(pageId, url)) return;
    if (newTab && !mayOpenPopup(tabId, g_currentUrl)) {
        notePopupBlocked(tabId, url);
        return;
    }
    if (!newTab && !ZepraBrowser::UA::allowScriptNavigation(tabId)) return;
    submitLater({url, newTab, tabId, false, {}, navigationInitiator(url)});
    NXRender::requestFrame();
}

/// Whether a document's address is where its origin comes from: not that of a
/// blank, srcdoc or blob: one (see FramePage::documentUrl)
static bool addressHasOrigin(const std::string& url) {
    const std::string scheme = ZepraBrowser::Security::schemeOf(url);
    return scheme != "about" && scheme != "blob";
}

/// about:blank, with or without a query or a fragment
static bool isBlankAddress(const std::string& url) {
    static const std::string kBlank = "about:blank";
    return url.compare(0, kBlank.size(), kBlank) == 0 &&
           (url.size() == kBlank.size() || url[kBlank.size()] == '?' || url[kBlank.size()] == '#');
}

/// A move to a #fragment of the document the frame shows: nothing loads
static bool staysInDocument(const FramePage& frame, const FrameNavigation& to) {
    namespace Sec = ZepraBrowser::Security;
    if (to.history == HistoryHandling::Reload || to.history == HistoryHandling::Traverse) return false;
    return !to.srcdoc && !to.post && frame.shown && to.url.find('#') != std::string::npos && partsOf(frame.id).document &&
           Sec::withoutFragment(to.url) == Sec::withoutFragment(frame.documentUrl);
}

/// An address the document in a frame may take while it stays: none of another
/// origin (its scripts cannot ask for one, a history entry must not have one)
static bool mayShowAddress(const FramePage& frame, const std::string& url) {
    namespace Sec = ZepraBrowser::Security;
    return !Sec::isHttpScheme(url) || Sec::sameOrigin(urlOfPage(frame.id), url);
}

static bool noteFrameNavigation(int pageId, uint64_t documentId, const Zepra::WebCore::NavigationRequest& request) {
    using Zepra::WebCore::NavigationKind;
    if (tabOfPage(pageId) == pageId) return false;   // a tab's page
    FramePage* frame = framePage(pageId);
    if (!frame || frame->documentId != documentId) return true;
    if (request.kind == NavigationKind::SameDocument) {
        if (!mayShowAddress(*frame, request.url)) return true;
        PageScope page(pageId);
        if (page && addressHasOrigin(frame->documentUrl)) {
            g_currentUrl = request.url;
            documentUrlChanged();
        }
        frame->documentUrl = request.url;
        return true;
    }
    if (request.kind == NavigationKind::Reload && frame->hasSrcdoc && frame->documentUrl == "about:srcdoc") {
        frame->attributesRead = false;   // the attribute is its source
        frame->reloadSource = true;
        g_frameWork = kFrameWork;
        return true;
    }
    requestNavigation(pageId, pageId, request.url, nullptr,
                      request.kind == NavigationKind::Reload    ? HistoryHandling::Reload
                      : request.kind == NavigationKind::Replace ? HistoryHandling::Replace
                                                                : HistoryHandling::Push,
                      true);
    return true;
}

// -- Links -------------------------------------------------------------------

/// A link the user followed: gone after once the event is over, as opening a
/// tab moves the page globals
struct FollowedLink {
    enum Where { Target, ForegroundTab, BackgroundTab } where = Target;
    int source = 0;
    uint64_t document = 0;   ///< FramePage::documentId
    std::string url, target, initiator;
};
static std::vector<FollowedLink> g_followedLinks;

static void followFrameLink(const std::string& href, const std::string& url, const std::string& target, bool newTab,
                            bool foreground) {
    FollowedLink link;
    link.source = g_activeTabId;
    link.document = g_frame ? g_frame->documentId : 0;
    link.url = url;
    // (a fragment is one of the document itself, also of one without an address)
    if (g_frame && !href.empty() && href[0] == '#')
        link.url = ZepraBrowser::Security::withoutFragment(g_frame->documentUrl) + href;
    link.target = target;
    link.initiator = pageInitiator();
    if (newTab) link.where = foreground ? FollowedLink::ForegroundTab : FollowedLink::BackgroundTab;
    g_followedLinks.push_back(std::move(link));
    NXRender::requestFrame();
}

static void runFollowedLinks() {
    std::vector<FollowedLink> links;
    links.swap(g_followedLinks);
    for (const FollowedLink& link : links) {
        const FramePage* frame = framePage(link.source);
        const int tabId = tabOfPage(link.source);
        if (tabId != g_activeTabId || (!frame && tabId != link.source)) continue;
        if (frame && frame->documentId != link.document) continue;   // its page is gone
        const int target = link.where == FollowedLink::Target ? resolveTarget(link.source, link.target) : 0;
        if (target) {
            requestNavigation(link.source, target, link.url, nullptr);
        } else if (frame && ZepraBrowser::Security::schemeOf(link.url) == "javascript") {
            continue;   // (there is no page in a new tab that it could be for)
        } else if (frameMayNotOpenTabs(link.source, link.url)) {
            continue;
        } else if (link.where == FollowedLink::BackgroundTab) {
            openBackgroundTab(link.url, link.initiator, tabId);
        } else {
            openNewTab(link.url, nullptr, link.initiator);
        }
    }
}

// ============================================================================
// Loading
// ============================================================================

static const char* const kBlankPage = "<html><head></head><body></body></html>";

/// A document fetched for a frame, for the UI thread
struct FrameLoadResult {
    int frameId = 0;
    uint64_t navigationId = 0;
    AskingPage asking;
    FrameSandbox sandbox;
    FramePolicy::SandboxLimits limits;
    Broker::DocumentAnswer answer;
    // In a page process
    uint32_t number = 0;       ///< the browser's for the document, which is given back when it is not shown
    bool otherOrigin = false;  ///< there is no document: it is of another origin
};
static std::mutex g_frameLoadMutex;
// (never destroyed: a loading thread may still be there while the browser exits)
static auto& g_frameLoadResults = *new std::vector<FrameLoadResult>();

/// The document of a frame, and what comes with it
struct FrameDocument {
    std::string html;
    std::string url;         ///< what location says
    std::string base;        ///< the URL its origin comes from (see FramePage::documentUrl)
    std::string fallbackBase;
    std::string originKey;
    std::string referrer;
    FrameSandbox sandbox;
    FramePolicy::SandboxLimits limits;
    FramePolicy::ContentPolicies policies;
    bool error = false;      ///< the browser's own page: no entry in the session history
    // In a page process
    uint32_t number = 0;     ///< the browser's for it; 0: it is one that this process made, for...
    FrameToken maker;        ///< ...this document (none: the one around the frame)
};

/// The origin that the states of a document's history entries belong to: equal
/// again when the document is loaded again, an opaque one's too
static std::string historyOriginOf(const FrameDocument& document) {
    namespace Sec = ZepraBrowser::Security;
    const std::string origin = Sec::isHttpScheme(document.base) ? Sec::originOf(document.base).serialize()
                                                                : Sec::withoutFragment(document.base);
    return document.sandbox.opaqueOrigin ? "sandboxed " + origin : origin;
}

/// (also for a document that has the policies of the page that made it)
static void applyPolicySandbox(FrameDocument& document) {
    applyPolicySandbox(document.policies, document.sandbox, document.limits);
}

/// In a page process: the number of a document that is about to be shown. One
/// that was not asked for is made in the name of another, which must not be gone yet.
static uint32_t numberFor(const FramePage& frame, const FrameDocument& shown) {
    if (shown.number) return shown.number;
    const uint32_t around = ToBrowser::numberOf(tokenOfPage(frame.parent));
    const uint32_t maker = shown.error ? around : shown.maker ? ToBrowser::numberOf(shown.maker) : around;
    const bool opaque = shown.error || shown.sandbox.opaqueOrigin || !ZepraBrowser::Security::isHttpScheme(shown.base);
    if (const uint32_t number = ToBrowser::localDocument(around, maker, opaque)) return number;
    return ToBrowser::localDocument(around, around, true);
}

/// Shows a document in the frame. Its old page is gone from here on.
static void showDocument(FramePage& frame, FrameDocument shown) {
    PageScope page(frame.id);
    if (!page) {
        ToBrowser::dropNumber(shown.number);
        return;
    }
    if (inPageProcess()) shown.number = numberFor(frame, shown);
    // (while the old page is there: the entry it had keeps how far it was scrolled)
    bool scrollsBack = false;
    if (shown.error) leaveForErrorPage(frame);
    else scrollsBack = enterFrameDocument(frame, shown.url, historyOriginOf(shown));
    retireFrameDocument();
    g_pageFrames[frame.id].policies = std::move(shown.policies);
    g_pageFrames[frame.id].nextNumber = shown.number;
    frame.sandbox = shown.sandbox;
    frame.limits = shown.limits;
    frame.originKey = shown.sandbox.opaqueOrigin ? originKeyFor({}) : std::move(shown.originKey);
    frame.errorPage = shown.error;
    frame.blank = isBlankAddress(shown.url) && shown.html == kBlankPage;
    frame.documentUrl = std::move(shown.url);
    frame.fallbackBase = std::move(shown.fallbackBase);
    frame.referrer = std::move(shown.referrer);
    frame.scrollTarget = scrollsBack ? std::string() : ZepraBrowser::Security::fragmentOf(frame.documentUrl);
    g_currentUrl = shown.base;
    ZepraBrowser::Security::setTabPage(frame.id, shown.base);
    parseWithWebCore(shown.html, shown.error ? DocumentSource::ErrorPage : frame.blank ? DocumentSource::BrowserPage
                                                                           : documentSourceOf(shown.base));
    // (nothing fires in a blank page without a window)
    if (frame.blank && !g_scriptContext) frame.loadEventDue = true;
}

static void showFrameError(FramePage& frame, const std::string& url, const std::string& message) {
    using ZepraBrowser::SessionStore::htmlEscape;
    FrameDocument error;
    error.html = "<!doctype html><html><head><meta charset=\"utf-8\"><title>Not loaded</title></head>"
                 "<body style=\"margin:0;padding:16px;background:#f7f5f8;color:#4a4350;font:13px sans-serif\">"
                 "<b>This content could not be shown</b><p style=\"margin:8px 0;word-break:break-all\">" +
                 htmlEscape(url.substr(0, 300)) + "</p><p style=\"margin:0\">" + htmlEscape(message) + "</p></body></html>";
    error.url = error.base = url;
    error.originKey = originKeyFor({});
    error.sandbox = sandboxFor(frame);
    error.limits = limitsFor(frame);
    error.error = true;
    showDocument(frame, std::move(error));
}

/// What is in the frame is of another origin, whose documents this process
/// does not get (a page process, or the browser when it has those). `url` is what the page asked for.
static void showOtherOrigin(FramePage& frame, const std::string& url) {
    using ZepraBrowser::SessionStore::htmlEscape;
    FrameDocument other;
    other.html = "<!doctype html><html><head><meta charset=\"utf-8\"><title>Content from another site</title></head>"
                 "<body style=\"margin:0;padding:16px;background:#f7f5f8;color:#4a4350;font:13px sans-serif\">"
                 "<b>Content from another site</b><p style=\"margin:8px 0;word-break:break-all\">"
                 "<a target=\"_blank\" href=\"" + htmlEscape(url) + "\">" + htmlEscape(url.substr(0, 300)) +
                 "</a></p><p style=\"margin:0\">It is not shown here. The link opens it in a new tab.</p></body></html>";
    other.url = other.base = url;
    other.originKey = originKeyFor({});
    other.sandbox = sandboxFor(frame);
    other.sandbox.opaqueOrigin = true;
    other.limits = limitsFor(frame);
    other.error = true;
    showDocument(frame, std::move(other));
}

static std::string base64Of(const std::string& data) {
    static const char kDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((data.size() + 2) / 3 * 4);
    for (size_t i = 0; i < data.size(); i += 3) {
        uint32_t bits = 0;
        for (size_t k = 0; k < 3; ++k) bits = bits << 8 | (i + k < data.size() ? (uint8_t)data[i + k] : 0u);
        for (size_t k = 0; k < 4; ++k) out += i + k > data.size() ? '=' : kDigits[bits >> (18 - 6 * k) & 63];
    }
    return out;
}

/// A frame's document came, or an error did
static void showFrameResponse(FramePage& frame, FrameLoadResult& result) {
    namespace Sec = ZepraBrowser::Security;
    Broker::DocumentAnswer& answer = result.answer;
    const std::string url = answer.url;
    if (result.otherOrigin) {
        showOtherOrigin(frame, url);
        return;
    }
    // Before any viewer looks at it
    if (isolating() && answer.error.empty() &&
        documentSourceOf(Sec::schemeOf(url) == "blob" ? result.asking.url : url) == DocumentSource::Site) {
        showOtherOrigin(frame, url);
        return;
    }
    // (nothing below but the last line shows the document that came)
    struct Number {
        uint32_t& given;
        ~Number() { if (given) ToBrowser::dropNumber(given); }
    } number{result.number};
    if (!answer.reason.empty()) logToTab(frame.tab, "error", answer.reason);
    if (!answer.error.empty() && !answer.tooLarge) {
        showFrameError(frame, url, answer.error);
        return;
    }
    if (answer.status == 204 || answer.status == 205) {   // the page stays
        frameStoppedLoading(frame);
        return;
    }
    std::string type = answer.contentType.substr(0, answer.contentType.find(';'));
    while (!type.empty() && type.back() == ' ') type.pop_back();
    std::transform(type.begin(), type.end(), type.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    const bool attachment = strncasecmp(answer.disposition.c_str(), "attachment", 10) == 0;
    bool video = false;
    const bool media = !attachment && ZepraBrowser::Media::isPlayableMedia(url, answer.contentType, &video);
    if (!media && ZepraBrowser::Downloads::isDownloadResponse(answer.contentType, answer.disposition)) {
        frameStoppedLoading(frame);
        if (result.limits.downloads || !result.asking.mayDownload) {
            logToTab(frame.tab, "error", "A sandboxed frame may not download " + url);
            return;
        }
        // The click counts in the page that asked, not anywhere in the tab
        const bool gesture = result.asking.gesture || ZepraBrowser::UA::hasTransientActivation(result.asking.id) ||
                             ZepraBrowser::UA::hasTransientActivation(frame.id);
        saveFrameDownload(frame.tab, urlOfPage(frame.parent), answer, gesture);
        return;
    }
    if (answer.tooLarge) {
        showFrameError(frame, url, answer.error);
        return;
    }

    FrameDocument shown;
    shown.url = shown.base = url;
    shown.referrer = std::move(answer.referrer);
    shown.sandbox = result.sandbox;
    shown.limits = result.limits;
    const bool blob = Sec::schemeOf(url) == "blob";
    if (blob) {   // the origin and the policies of the page that made it
        shown.base = result.asking.url;
        shown.originKey = result.asking.originKey;
        shown.policies = result.asking.policies;
        shown.maker = result.asking.token;
    } else {
        shown.originKey = originKeyFor(url);
        shown.policies = std::move(answer.policies);
    }
    applyPolicySandbox(shown);
    using ZepraBrowser::SessionStore::htmlEscape;
    const std::string name = url.substr(url.find_last_of('/') + 1, 200);
    static const std::vector<std::string> textTypes{"text/plain", "text/css", "text/javascript", "application/javascript",
                                                    "application/json", "text/csv", "text/markdown"};
    if (media) {
        Zepra::WebCore::MediaRegistry::stashResource(url, answer.body, answer.contentType);
        shown.html = ZepraBrowser::Media::viewerPage(url, video, name);
    } else if (type.compare(0, 6, "image/") == 0) {
        // (the image loader has no blob: URLs)
        const std::string source = blob ? "data:" + type + ";base64," + base64Of(answer.body) : url;
        shown.html = "<!doctype html><html><body style=\"margin:0\"><img src=\"" + htmlEscape(source) + "\"></body></html>";
    } else if (type == "application/pdf") {
        auto pdf = nxrender::pdf::Document::OpenFromMemory(answer.body);
        const int pages = pdf ? pdf->GetPageCount() : 0;
        shown.html = pages > 0 ? ZepraBrowser::UI::getPdfViewerHTML(name, pages,
                                                                    [&pdf](int page) { return pdf->ExtractText(page); })
                               : std::string("<html><body>This PDF document could not be read.</body></html>");
    } else if (std::find(textTypes.begin(), textTypes.end(), type) != textTypes.end()) {
        shown.html = "<!doctype html><html><body><pre style=\"white-space:pre-wrap;word-wrap:break-word\">" +
                     htmlEscape(answer.body) + "</pre></body></html>";
    } else {
        shown.html = std::move(answer.body);
    }
    shown.number = std::exchange(result.number, 0);
    showDocument(frame, std::move(shown));
}

/// Asks the broker for the document: who may show it, and what of it, is decided there
static void fetchFrameDocument(FramePage& frame, const FrameNavigation& to) {
    if (isolating() && ZepraBrowser::Security::isHttpScheme(to.url)) {   // (in a file: page)
        showOtherOrigin(frame, to.url);
        return;
    }
    frame.loadCancel = std::make_shared<std::atomic<bool>>(false);
    Broker::DocumentRequest request;
    request.url = to.url;
    request.referrerPolicy = to.referrerPolicy;
    if (to.post) {
        request.method = "POST";
        request.body = to.post->body;
        request.contentType = to.post->contentType;
    }
    framePool().post(ZepraBrowser::FetchPool::hostOf(to.url), ZepraBrowser::FetchPool::Priority::High,
                          [request = std::move(request), cancelled = frame.loadCancel, frameId = frame.id,
                           around = tokenOfPage(frame.parent), navigationId = frame.navigationId, asking = to.asking,
                           sandbox = sandboxFor(frame), limits = limitsFor(frame)] {
        if (cancelled->load()) return;
        FrameLoadResult result;
        result.frameId = frameId;
        result.navigationId = navigationId;
        result.asking = asking;
        result.sandbox = sandbox;
        result.limits = limits;
        if (inPageProcess()) {
            ToBrowser::FrameAnswer got = remoteDocument(asking.record, asking.token, around, request, sandbox.opaqueOrigin,
                                                        [&] { return !cancelled->load(); });
            result.answer = std::move(got.document);
            result.number = got.number;
            result.otherOrigin = got.otherOrigin;
        } else {
            result.answer = brokerDocument(asking.record, around, frameId, request, [&] { return !cancelled->load(); });
        }
        // (a number is given back on the main thread: see takeFrameLoads)
        if (cancelled->load() && !result.number) return;
        {
            std::lock_guard<std::mutex> lock(g_frameLoadMutex);
            g_frameLoadResults.push_back(std::move(result));
        }
        NXRender::wake();
    });
}

/// Starts the navigation the frame waits for (its parent's page is in place)
static void startFrameLoad(FramePage& frame) {
    namespace Sec = ZepraBrowser::Security;
    FrameNavigation to = std::move(*frame.next);
    frame.next.reset();
    const std::string scheme = Sec::schemeOf(to.url);

    if (staysInDocument(frame, to)) {
        PageScope page(frame.id);
        if (!page) return;
        // The entry comes first: the one that is left keeps how far the page was scrolled
        const bool replace = to.history == HistoryHandling::Replace;
        if (g_scriptContext) g_scriptContext->navigateToFragment(to.url, replace);
        else if (to.url != frame.documentUrl) commitHistoryRecord(frame.id, frame.documentId, {to.url, nullptr, false}, !replace);
        frame.documentUrl = to.url;
        if (addressHasOrigin(to.url)) {
            g_currentUrl = to.url;
            documentUrlChanged();
        }
        scrollToFragment(Sec::fragmentOf(to.url));
        return;
    }
    if (scheme == "mailto" || scheme == "tel") {
        if (!ZepraBrowser::UA::hasTransientActivation(to.asking.id)) return;
        if (inPageProcess())
            ToBrowser::navigate(ToBrowser::numberOf(to.asking.token), ToBrowser::Where::OtherApp, to.url, nullptr, false);
        else g_externalLinkPrompt = to.url;
        return;
    }
    if (scheme == "javascript") {
        // Runs in the frame, when it still shows the document this was meant for
        const bool sameDocument = !to.targetDocument || to.targetDocument == frame.documentId;
        const bool sameOrigin = !to.asking.originKey.empty() && to.asking.originKey == frame.originKey;
        std::optional<std::string> html;
        if (sameDocument && sameOrigin && frameHost().contextOf((FrameId)frame.id)) {
            const uint64_t document = frame.documentId;
            PageScope page(frame.id);
            if (page) html = runJavascriptUrl(to.url, g_currentUrl);
            if (frame.documentId != document) html.reset();
        }
        if (frame.dead) return;
        if (!html) {   // nothing replaces the page (HTML 7.4.2.3.2)
            if (to.initial) frame.loading = frame.loadEventDue = true;
            return;
        }
        // A string is the HTML of a page that takes the place of this one, with its address and origin
        FrameDocument shown;
        shown.html = std::move(*html);
        shown.url = frame.documentUrl;
        shown.base = urlOfPage(frame.id);
        shown.fallbackBase = frame.fallbackBase;
        shown.originKey = frame.originKey;
        shown.sandbox = frame.sandbox;
        shown.limits = frame.limits;
        shown.policies = policiesOfPage(frame.id);
        shown.maker = tokenOfPage(frame.id);
        if (frame.loadCancel) frame.loadCancel->store(true);
        frame.loadCancel.reset();
        ++frame.navigationId;
        frame.loading = true;
        frame.loadEventDue = false;
        // It takes the entry; loaded again, that is the document it was made in
        FrameNavigation made = frame.shown ? frame.shown->source : FrameNavigation{};
        made.history = HistoryHandling::Replace;
        frame.coming = std::make_shared<const FrameNavigation>(std::move(made));
        showDocument(frame, std::move(shown));
        return;
    }

    if (frame.loadCancel) frame.loadCancel->store(true);
    frame.loadCancel.reset();
    ++frame.navigationId;
    frame.loading = true;
    frame.loadEventDue = false;
    frame.coming = std::make_shared<const FrameNavigation>(to);
    if (to.srcdoc || isBlankAddress(to.url)) {
        FrameDocument shown;
        shown.html = to.srcdoc ? *to.srcdoc : std::string(kBlankPage);
        shown.url = to.url;
        shown.base = to.asking.url;
        shown.referrer = makerReferrer(to.asking.initiator, to.referrerPolicy);
        shown.fallbackBase = to.base;
        shown.originKey = to.asking.originKey;
        shown.sandbox = sandboxFor(frame);
        shown.limits = limitsFor(frame);
        shown.policies = to.asking.policies;
        shown.maker = to.asking.token;
        applyPolicySandbox(shown);
        showDocument(frame, std::move(shown));
        return;
    }
    // A page inside itself would go on forever
    for (int page = frame.parent; page;) {
        const FramePage* ancestor = framePage(page);
        const std::string shown = ancestor ? ancestor->documentUrl : urlOfPage(page);
        if (Sec::withoutFragment(shown) == Sec::withoutFragment(to.url)) {
            logToTab(frame.tab, "warning", "A page is not shown in a frame inside itself: " + to.url);
            frame.loadEventDue = true;
            return;
        }
        page = ancestor ? ancestor->parent : 0;
    }
    if (scheme != "blob") {
        fetchFrameDocument(frame, to);
        return;
    }
    // Nothing is sent for a Blob: what it held was read when it was asked for
    FrameLoadResult result;
    Broker::DocumentAnswer& answer = result.answer;
    answer.url = to.url;
    answer.error = documentBroker().refusal(to.asking.record, tokenOfPage(frame.parent), to.url);
    if (!answer.error.empty()) {
        answer.reason = "Refused to load " + to.url + " in a frame. " + answer.error;
    } else if (!to.blob) {
        answer.error = "The page could not be loaded";
    } else {
        answer.status = 200;
        answer.contentType = to.blob->type;
        answer.body = to.blob->data;
        answer.referrer = makerReferrer(to.asking.initiator, to.referrerPolicy);
    }
    result.asking = std::move(to.asking);
    result.sandbox = sandboxFor(frame);
    result.limits = limitsFor(frame);
    showFrameResponse(frame, result);
}

/// The blank page a frame starts with is what its element asks for: it gets
/// that address (its parent's page is in place)
static void keepBlankPage(FramePage& frame, const std::string& url) {
    if (url == frame.documentUrl) return;
    frame.documentUrl = url;
    frame.history.current().record.url = url;
    PageScope page(frame.id);
    if (page && g_scriptContext) g_scriptContext->setPageUrl(url);
}

/// HTML "process the iframe attributes", when they changed (the parent's page is in place)
static void readFrameAttributes(FramePage& frame) {
    DOMElement& element = *frame.element;
    if (const std::string& name = element.attributeRef("name"); name != frame.nameAttribute)
        frame.name = frame.nameAttribute = name;
    const bool first = !std::exchange(frame.attributesRead, true);
    const bool hasSrcdoc = element.hasAttribute("srcdoc") && element.tagName().size() == 6;
    const std::string& srcdoc = element.attributeRef("srcdoc");
    const std::string& src = element.attributeRef("src");
    // (setting src to what it is loads it again)
    const uint32_t sets = std::exchange(frame.sourceSets, element.sourceSets());
    const bool changed = first || hasSrcdoc != frame.hasSrcdoc || sets != frame.sourceSets ||
                         (hasSrcdoc ? srcdoc != frame.srcdoc : src != frame.src);
    if (!changed) return;
    auto sourceBlob = std::exchange(frame.sourceBlob, std::nullopt);
    frame.hasSrcdoc = hasSrcdoc;
    frame.srcdoc = hasSrcdoc ? srcdoc : std::string();
    frame.src = src;
    const bool reload = std::exchange(frame.reloadSource, false);
    const bool early = std::exchange(frame.sourceReplaces, false);
    if (first && frame.next) return;   // a script was faster

    FrameNavigation to;
    to.asking = askingPage(frame.parent);
    to.targetDocument = frame.documentId;
    to.base = documentBaseUrl();
    to.initial = first;
    if (hasSrcdoc) {
        to.srcdoc = srcdoc;
        to.url = "about:srcdoc";
    } else if (src.empty()) {
        if (first) {   // the blank page it has is all
            frame.loading = frame.loadEventDue = true;
            return;
        }
        if (!element.hasAttribute("src")) return;
        to.url = "about:blank";
    } else {
        to.url = resolveUrl(to.base, src);
        if (to.url.empty()) to.url = "about:blank";
        if (first && isBlankAddress(to.url)) {   // it is there already, and scripts may have written into it
            keepBlankPage(frame, to.url);
            frame.loading = frame.loadEventDue = true;
            return;
        }
    }
    to.referrerPolicy = element.getAttribute("referrerpolicy");
    std::transform(to.referrerPolicy.begin(), to.referrerPolicy.end(), to.referrerPolicy.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    if (ZepraBrowser::Security::schemeOf(to.url) == "blob") {
        if (sourceBlob && sourceBlob->first == to.url) to.blob = std::move(sourceBlob->second);
        else to.blob = blobFor(frame.parent, to.url);
    }
    // (HTML "navigate an iframe or frame": a click makes no difference here)
    if (reload) to.history = HistoryHandling::Reload;
    else if (early || !documentLoaded(frame.id) ||
             (frame.shown && to.url == frame.documentUrl && pagesSameOrigin(frame.parent, frame.id)))
        to.history = HistoryHandling::Replace;
    frame.lazyWaiting = strcasecmp(element.getAttribute("loading").c_str(), "lazy") == 0;
    frame.next = std::move(to);
    g_frameWork = kFrameWork;
}

/// Whether a navigation gives the frame another document
static bool replacesLoad(const FramePage& frame, const FrameNavigation& to) {
    const std::string scheme = ZepraBrowser::Security::schemeOf(to.url);
    return scheme != "javascript" && scheme != "mailto" && scheme != "tel" && !staysInDocument(frame, to);
}

/// The documents that came for frames of the tab in front (others wait for their tab)
static void takeFrameLoads() {
    std::vector<FrameLoadResult> results, later;
    {
        std::lock_guard<std::mutex> lock(g_frameLoadMutex);
        if (g_frameLoadResults.empty()) return;
        results.swap(g_frameLoadResults);
    }
    for (FrameLoadResult& result : results) {
        FramePage* frame = framePage(result.frameId);
        // (a newer navigation, which starts now, ends this one)
        if (!frame || frame->navigationId != result.navigationId ||
            (frame->next && !frame->lazyWaiting && replacesLoad(*frame, *frame->next))) {
            if (result.number) ToBrowser::dropNumber(result.number);
            continue;
        }
        if (frame->tab != g_activeTabId || scriptPausedIn(frame->tab)) later.push_back(std::move(result));
        else {
            frame->loadCancel.reset();
            showFrameResponse(*frame, result);
        }
    }
    if (later.empty()) return;
    std::lock_guard<std::mutex> lock(g_frameLoadMutex);
    for (FrameLoadResult& result : later) g_frameLoadResults.push_back(std::move(result));
}

/// Whether a document for a frame of the tab is on its way
static bool frameLoadsUnderWay(int tabId) {
    return std::any_of(g_frames.begin(), g_frames.end(), [tabId](const auto& entry) {
        return entry.second->tab == tabId && !entry.second->dead && entry.second->loadCancel;
    });
}

/// The document on its way to a frame, or asked for, is dropped: the frame
/// keeps what it shows
static void dropFrameLoad(FramePage& frame) {
    const bool waits = frame.next && !frame.lazyWaiting;
    if (!waits && !frame.loadCancel) return;
    if (waits) frame.next.reset();
    if (frame.loadCancel) frame.loadCancel->store(true);
    frame.loadCancel.reset();
    frame.coming.reset();
    ++frame.navigationId;   // (an answer that still comes is for no navigation)
    frameStoppedLoading(frame);
}

/// The Stop command: for all frames of the tab
static void stopFrameLoads(int tabId) {
    for (auto& [id, frame] : g_frames) {
        if (frame->tab == tabId && !frame->dead) dropFrameLoad(*frame);
    }
}

// ============================================================================
// FrameHost: what page scripts ask
// ============================================================================

static DOMElement* focusedIn(int pageId);   // see "Input" below
static int pageAround(int pageId);

class BrowserFrames : public FrameHost {
public:
    FrameId frameOf(DOMElement* element) override {
        if (!isFrameElement(element)) return 0;
        if (const FramePage* frame = frameOfElement(element)) return connected(element) ? (FrameId)frame->id : 0;
        const int page = connected(element) ? pageOfDocument(element->ownerDocument()) : 0;
        const FramePage* made = page ? makeFrame(page, element) : nullptr;
        if (made) g_pageFrames[page].scannedAt = ~0ull;   // its place among the others
        return made ? (FrameId)made->id : 0;
    }
    FrameId parentOf(FrameId frame) override {
        const FramePage* page = framePage((int)frame);
        return page ? (FrameId)page->parent : 0;
    }
    FrameId topOf(FrameId frame) override { return (FrameId)tabOfPage((int)frame); }
    std::vector<FrameId> childrenOf(FrameId frame) override {
        if (alive(frame)) syncFrames((int)frame);
        std::vector<FrameId> ids;
        for (int id : childFramesOf((int)frame)) ids.push_back((FrameId)id);
        return ids;
    }
    DOMElement* elementOf(FrameId frame) override {
        const FramePage* page = framePage((int)frame);
        return page ? page->element : nullptr;
    }
    bool alive(FrameId frame) override {
        if (const FramePage* page = framePage((int)frame)) return page->element && connected(page->element);
        return tabById((int)frame) != nullptr;
    }
    std::string nameOf(FrameId frame) override {
        if (const FramePage* page = framePage((int)frame)) return page->name;
        auto it = tabNames_.find((int)frame);
        return it == tabNames_.end() ? std::string() : it->second;
    }
    void setName(FrameId frame, const std::string& name) override {
        if (FramePage* page = framePage((int)frame)) page->name = name;
        else if (tabById((int)frame)) tabNames_[(int)frame] = name;
    }
    ScriptContext* contextOf(FrameId id) override {
        const int pageId = (int)id;
        if (ScriptContext* scripts = partsOf(pageId).scripts) return scripts;
        FramePage* frame = framePage(pageId);
        if (!frame) return nullptr;
        PageScope page(pageId);
        if (!page) return nullptr;
        frame->scriptsWanted = true;
        if (auto load = g_pageLoads.find(pageId); load != g_pageLoads.end() && load->second.document) {
            commitPageLoad(pageId, load->second);   // (its style sheets are still on the way)
            return g_scriptContext.get();
        }
        if (!g_document) {
            parseWithWebCore(kBlankPage, DocumentSource::BrowserPage);
        } else {
            PageLoad& load = g_pageLoads[pageId];
            if (!load.html) load.html = std::make_shared<const std::string>(frame->blank ? kBlankPage : "");
            load.url = g_currentUrl;
            load.pageId = frame->documentId;
            load.token = pageToken();
            startPageScripts(pageId, load);
        }
        // A page without scripts is complete at once (a turn may end early)
        for (int turns = 0; turns < 3 && g_scriptContext && (turns == 0 || g_pageLoads.count(pageId)); ++turns) pumpPageLoad();
        return g_scriptContext.get();
    }
    std::string originOf(FrameId frame) override { return serializedOriginOf((int)frame); }
    bool sameOrigin(FrameId from, FrameId to) override { return pagesSameOrigin((int)from, (int)to); }
    std::string originUrlOf(FrameId frame) override { return urlOfPage((int)frame); }
    std::string fallbackBaseOf(FrameId frame) override {
        const FramePage* page = framePage((int)frame);
        return page ? page->fallbackBase : std::string();
    }
    bool initialLoadFired(FrameId id) override {
        FramePage* frame = framePage((int)id);
        if (!frame || !frame->element || !frame->blank || frame->attributesRead || frame->next) return false;
        const DOMElement& element = *frame->element;
        std::string url = "about:blank";
        if (const std::string src = element.getAttribute("src"); !src.empty()) {
            PageScope around(frame->parent);
            if (around) url = resolveUrl(documentBaseUrl(), src);
        }
        // What readFrameAttributes() would find
        frame->attributesRead = true;
        if (const std::string& name = element.attributeRef("name"); name != frame->nameAttribute)
            frame->name = frame->nameAttribute = name;
        frame->hasSrcdoc = false;
        frame->srcdoc.clear();
        frame->src = element.getAttribute("src");
        frame->sourceSets = element.sourceSets();
        if (isBlankAddress(url)) keepBlankPage(*frame, url);
        return true;
    }
    void sourceSet(FrameId id) override {
        FramePage* frame = framePage((int)id);
        if (!frame || !frame->element) return;
        frame->sourceBlob.reset();
        // (it may have finished by the time the attribute is read)
        frame->sourceReplaces = frame->sourceReplaces || !documentLoaded((int)id);
        if (frame->element->hasAttribute("srcdoc") && frame->element->tagName().size() == 6) return;   // it decides
        const std::string src = frame->element->getAttribute("src");
        if (strncasecmp(src.c_str(), "blob:", 5) != 0) return;
        PageScope around(frame->parent);
        if (!around) return;
        const std::string url = resolveUrl(documentBaseUrl(), src);
        if (auto blob = blobFor(frame->parent, url)) frame->sourceBlob.emplace(url, std::move(blob));
    }
    NavigationAnswer navigate(FrameId source, FrameId target, const std::string& url, bool replace) override {
        return requestNavigation((int)source, (int)target, url, nullptr,
                                 replace ? HistoryHandling::Replace : HistoryHandling::Push, true);
    }
    void focus(FrameId frame) override { takeFocus((int)frame); }
    void runIn(FrameId frame, const std::function<void()>& work) override {
        if (!alive(frame)) return;
        PageScope page((int)frame);
        if (!page || !g_scriptContext || g_scriptContext->scriptsHeld()) return;
        work();
    }
    void wake(FrameId frame) override {
        if (FramePage* page = framePage((int)frame)) page->woken = true;
        g_frameWork = kFrameWork;
        NXRender::requestFrame();
    }

    /// Makes a page the one with focus: in each page around it, its element has it
    static void focusPage(int pageId) {
        std::vector<int> chain;
        for (int page = pageId; framePage(page); page = pageAround(page)) chain.push_back(page);
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            const FramePage* frame = framePage(*it);   // (a listener may have taken it out)
            if (!frame || !frame->element) return;
            PageScope around(frame->parent);
            if (around && g_scriptContext && g_scriptContext->focusedElement() != frame->element)
                g_scriptContext->focusElement(frame->element);
        }
        PageScope page(pageId);
        if (page && g_scriptContext && isFrameElement(g_scriptContext->focusedElement())) g_scriptContext->focusElement(nullptr);
    }

    /// A script (of the page in place) gives a page the keyboard: the pages
    /// that are not around it lose their focus. Their styles follow at their
    /// next turn, as scripts may be on the stack.
    static void takeFocus(int pageId) {
        const int tabId = tabOfPage(pageId);
        if (!tabHasFrames(tabId) || tabId != frontTabId() || (pageId != tabId && !framePage(pageId))) return;
        if (!mayTakeFocus(pageId)) return;
        // Listeners of blur and focus may give it to others in turn: the last one wins
        static int nested = 0;
        static uint64_t moves = 0;
        if (nested >= 4) return;
        struct Nested {
            Nested() { ++nested; }
            ~Nested() { --nested; }
        } entered;
        const uint64_t move = ++moves;
        std::vector<int> left{tabId};
        for (const auto& [id, frame] : g_frames) if (frame->tab == tabId && !frame->dead) left.push_back(id);
        for (int page = pageId; page; page = pageAround(page)) std::erase(left, page);
        std::erase_if(left, [](int id) { return !focusedIn(id); });
        for (int id : left) {
            PageScope page(id);
            if (page && g_scriptContext) g_scriptContext->focusElement(nullptr);
            if (move != moves) return;
        }
        focusPage(pageId);
        for (int page = pageId; page; page = pageAround(page)) left.push_back(page);
        for (int id : left) if (FramePage* frame = framePage(id)) frame->woken = true;
        syncWindowFocus();
        g_frameWork = kFrameWork;
        NXRender::requestFrame();
    }
    void forgetTab(int tabId) { tabNames_.erase(tabId); }

private:
    /// A page gives away the focus it, or a frame in it, has. One of another
    /// origin gets it too, but not from under the user who types in a field,
    /// unless they just clicked or typed in that page.
    static bool mayTakeFocus(int pageId) {
        const int asking = g_activeTabId, focused = focusedPageId();
        if (pageId == focused || pagesSameOrigin(asking, focused)) return true;
        for (int page = focused; page; page = pageAround(page)) if (page == asking) return true;
        return ZepraBrowser::UA::hasTransientActivation(asking) || !Zepra::WebCore::isTextControl(focusedIn(focused));
    }
    static bool connected(const DOMElement* element) {
        const DOMNode* node = element;
        while (node) {
            if (node->nodeType() == NodeType::Document) return true;
            const DOMNode* up = node->parentNode();
            if (!up && node->nodeType() == NodeType::DocumentFragment) {
                const auto* shadow = dynamic_cast<const Zepra::WebCore::DOMShadowRoot*>(node);
                up = shadow ? shadow->host() : nullptr;
            }
            node = up;
        }
        return false;
    }
    std::unordered_map<int, std::string> tabNames_;
};

static BrowserFrames& browserFrames() {
    static BrowserFrames frames;
    return frames;
}
static FrameHost& frameHost() { return browserFrames(); }

// ============================================================================
// The frames' part of a browser frame
// ============================================================================

/// Painted the last time the window was
static bool frameShown(const FramePage& frame) { return frame.paintedAt == g_paintSerial && NXRender::windowVisible(); }

static bool pageDirty() { return g_layoutRoot && Zepra::WebCore::domMutationVersion() != g_layoutDomVersion; }

/// Sizes the frames by the boxes of the page in place, once per layout of it
static void placeFrames() {
    PageFrames& page = g_pageFrames[g_activeTabId];
    if (!g_layoutRoot || (page.placedRoot == g_layoutRoot.get() && page.placedPass == g_layoutPass)) return;
    page.placedRoot = g_layoutRoot.get();
    page.placedPass = g_layoutPass;
    std::unordered_map<const DOMElement*, FramePage*> frames;
    for (auto& [id, frame] : g_frames) {
        if (frame->parent != g_activeTabId || frame->dead) continue;
        frame->hasBox = false;
        frame->box = nullptr;
        frames.emplace(frame->element, frame.get());
    }
    if (frames.empty()) return;
    std::vector<const LayoutBox*> stack{g_layoutRoot.get()};
    while (!stack.empty()) {
        const LayoutBox* box = stack.back();
        stack.pop_back();
        for (const LayoutBox& child : box->children) stack.push_back(&child);
        if (!box->isCanvas || !box->noNaturalRatio) continue;
        auto it = frames.find(box->domElement);
        if (it == frames.end()) continue;
        it->second->hasBox = true;
        it->second->box = box;
        it->second->width = std::max(0.0f, box->contentWidth());
        it->second->height = std::max(0.0f, box->contentHeight());
    }
}

/// Ends the wait of the frames with loading=lazy that are near the viewport of
/// the page in place, whose boxes placeFrames() just looked through
static void wakeLazyFrames(const std::vector<int>& children) {
    constexpr float kMargin = 1250;
    bool placed = false;
    for (int id : children) {
        FramePage* frame = framePage(id);
        if (!frame || !frame->lazyWaiting || !frame->box || !g_layoutRoot) continue;
        if (!std::exchange(placed, true)) {
            // (what is off screen has not been painted where it is now)
            const PageFrame around = pageFrame();
            ZepraBrowser::placeBoxes(*g_layoutRoot, pageOriginX() + around.originX, pageOriginY() + around.originY,
                                     pageScrollY());
        }
        const float top = frame->box->screenY - pageOriginY();
        if (top < pageViewportHeight() + kMargin && top + frame->box->height > -kMargin) frame->lazyWaiting = false;
    }
}

/// Brings the styles and boxes of the frame in place up to date
static void settleFrame() {
    if (pageDirty()) relayoutDocument();
    else if (g_scriptContext) g_scriptContext->releaseDetachedNodes();
    syncPageFocus();
    updateMediaViewport();
    if (g_scriptContext) g_scriptContext->evaluateMediaQueries();
    if (pageDirty()) relayoutDocument();
    applyPaintOnlyChanges();
    pumpPageFonts();
    fireLinkEvents();
}

static void stepChildFrames(double now);

/// The page a frame came back to: scrolls to where it was once it is tall enough
static void restoreFrameScroll(FramePage& frame) {
    if (frame.scrollBack <= 0 || !g_layoutRoot) return;
    if (frame.scrollY != frame.scrollFrom) {   // the user, or the page, scrolled already
        frame.scrollBack = 0;
        return;
    }
    const float reach = std::max(0.0f, pageHeight() - pageViewportHeight());
    if (reach < frame.scrollBack && steadyMs() < frame.scrollBackUntilMs) return;
    frame.scrollY = std::min(reach, frame.scrollBack);
    frame.scrollBack = 0;
}

// Set when a thread left something for a page (a script, a message of a
// socket or worker, an image): the frames that are not painted look for it too
static std::atomic<bool> g_resultsCame{false};
static bool g_lookForResults = false;   ///< in this browser frame

/// What background threads call to have their results taken
static void wakeForResults() {
    g_resultsCame.store(true);
    NXRender::wake();
}

/// When a frame that is not painted runs next by itself: its timers, or a
/// look at what is queued
static double unpaintedTurnAt(const FramePage& frame) {
    const ScriptContext* scripts = frame.slot.scriptContext.get();
    if (!scripts) return std::numeric_limits<double>::infinity();
    // Queued after its last turn (a load event or a focus listener posted it): now, then as recheckAt says
    if (scripts->wantsFrame() && std::isinf(frame.recheckAt)) return 0;
    return std::min(std::max(frame.timersAt, scripts->nextTimerDeadlineMs()), frame.recheckAt);
}

/// Whether something of a frame waits for its turn
static bool frameWaits(const FramePage& frame) {
    return frame.woken || frame.loadEventDue || !frame.attributesRead || (frame.next && !frame.lazyWaiting) ||
           g_pageLoads.count(frame.id) > 0;
}

/// ... or of a frame inside it, which gets its turn in this one's
static bool innerFrameWaits(const FramePage& frame, double now) {
    return std::any_of(g_frames.begin(), g_frames.end(), [&](const auto& entry) {
        const FramePage& inner = *entry.second;
        if (inner.dead || inner.tab != frame.tab || !(frameWaits(inner) || now >= unpaintedTurnAt(inner))) return false;
        for (const FramePage* around = framePage(inner.parent); around; around = framePage(around->parent))
            if (around == &frame) return true;
        return false;
    });
}

/// When the script tasks of the frames, all together, have had their time
static std::chrono::steady_clock::time_point g_framesTurnEnd;

/// Timers, events and animations of one frame, then of those in it. One that
/// is not painted (hidden, scrolled away) goes without animation frames; its
/// timers run as they come due, in a hidden window once a second.
static void stepFrame(FramePage& frame, double now) {
    constexpr double kTimersMs = 4, kHiddenWindowTimersMs = 1000;
    const bool shown = frameShown(frame), windowVisible = NXRender::windowVisible();
    const bool due = shown || frame.loading || frame.woken || now >= unpaintedTurnAt(frame);
    if (!due && !g_lookForResults && !g_pageLoads.count(frame.id) && !innerFrameWaits(frame, now)) return;
    PageScope page(frame.id);
    if (!page) return;
    const bool woken = std::exchange(frame.woken, false);
    if (woken) frame.recheckDelay = 0;
    // (a frame that only goes on with its tasks in a hidden window leaves the timers for their time)
    const bool timers = shown || windowVisible || frame.loading || woken || now >= frame.timersAt;
    pumpPageLoad();
    if (g_scriptContext) {
        g_scriptContext->setVisible(windowVisible);
        {
            ScriptTurn turn(g_framesTurnEnd);
            g_scriptContext->backgroundTick(timers, turn.deadline);
        }
        if (timers) frame.timersAt = now + (windowVisible ? kTimersMs : kHiddenWindowTimersMs);
        if (shown && !frame.dead) {
            if (frame.scrollY != frame.reportedScrollY) {
                frame.reportedScrollY = frame.scrollY;
                g_scriptContext->fireViewportScroll();
            } else {
                g_scriptContext->viewportScrollSettled();
            }
            g_scriptContext->runAnimationFrames();
        }
    }
    if (shown && !frame.dead && g_layoutRoot) {
        {
            OwnChanges animated;
            g_animations->tick(g_frameTimeMs);
        }
        Zepra::WebCore::CSSAnimationEvent event;
        for (size_t n = g_animations->queuedEvents(); n > 0 && g_animations->nextEvent(event); --n)
            if (g_scriptContext) g_scriptContext->fireAnimationEvent(event.target, event.type, event.name, event.elapsedSeconds);
    }
    if (frame.dead) return;
    if (g_layoutRoot && g_document) settleFrame();
    if (!shown && g_scriptContext && g_scriptContext->tasksWait()) {
        frame.recheckDelay = 0;   // out of time, with tasks to run: at the next frame
        frame.recheckAt = now;
    } else if (!shown && g_scriptContext && g_scriptContext->wantsFrame()) {
        frame.recheckDelay = std::clamp(frame.recheckDelay * 2, windowVisible ? kTimersMs : kHiddenWindowTimersMs, 1000.0);
        frame.recheckAt = now + frame.recheckDelay;
    } else {
        frame.recheckDelay = 0;
        frame.recheckAt = std::numeric_limits<double>::infinity();
    }
    if (!frame.scrollTarget.empty() && g_layoutRoot && !g_pageLoads.count(frame.id)) scrollToFragment(std::exchange(frame.scrollTarget, {}));
    restoreFrameScroll(frame);
    stepChildFrames(now);
}

/// The frames of the page in place
static void stepChildFrames(double now) {
    const int pageId = g_activeTabId;
    syncFrames(pageId);
    const std::vector<int> children = childFramesOf(pageId);
    if (children.empty()) return;
    if (pageDirty()) relayoutDocument();
    layoutPageIfNeeded();
    placeFrames();
    for (int id : children) {
        if (FramePage* frame = framePage(id); frame && frame->element) readFrameAttributes(*frame);
    }
    wakeLazyFrames(children);
    for (int id : children) {
        FramePage* frame = framePage(id);
        if (!frame || !frame->element) continue;
        readFrameAttributes(*frame);   // (a frame before it may have changed them)
        if (frame->next && !frame->lazyWaiting) startFrameLoad(*frame);
        settleFrameHistory(*frame);
        stepFrame(*frame, now);
        if (frame->dead || !frame->loadEventDue || frame->next) continue;
        frame->loadEventDue = false;
        frame->loading = false;
        g_frameWork = kFrameWork;   // (the parent's own load may have waited for this)
        if (g_scriptContext && frame->element) g_scriptContext->fireFrameElementLoad(frame->element);
    }
    if (pageDirty()) relayoutDocument();
    applyPaintOnlyChanges();
}

/// Lays out the frames of the page in place, which is laid out itself: before
/// the paint, which then only draws
static void layoutChildFrames() {
    if (!g_layoutRoot) return;
    placeFrames();
    for (int id : childFramesOf(g_activeTabId)) {
        FramePage* frame = framePage(id);
        if (!frame || !frame->hasBox || !frame->slot.layoutRoot) continue;
        PageScope page(id);
        if (!page || !g_layoutRoot) continue;
        updateMediaViewport();
        if (pageDirty()) relayoutDocument();
        layoutPageIfNeeded();
        frame->scrollY = std::clamp(frame->scrollY, 0.0f, std::max(0.0f, pageHeight() - pageViewportHeight()));
        layoutChildFrames();
    }
}

/// From render(), after the tab's page had its turn. `imagesCame`: boxes of
/// any page may have another size now.
static void stepFrames(bool imagesCame) {
    if (g_frame || pageScriptPaused()) return;
    if (g_frameWork > 0) --g_frameWork;
    if (nextPageWaits(g_activeTabId)) {   // nothing goes on in the page that is over
        g_followedLinks.clear();
        return;
    }
    g_lookForResults = g_resultsCame.exchange(false);
    runFollowedLinks();
    takeFrameLoads();
    if (imagesCame) for (auto& [id, frame] : g_frames) frame->slot.layoutPending = true;
    g_framesTurnEnd = ScriptTurn::endFromNow();
    if (g_document) stepChildFrames(steadyMs());
    if (tabHasFrames(g_activeTabId) && g_layoutRoot) {
        layoutPageIfNeeded();
        layoutChildFrames();
    }
    sweepFrames();
}

/// The frames of a background tab whose page plays on (its page is in place)
static void tickBackgroundFrames(bool timers) {
    std::vector<int> ids;
    for (const auto& [id, frame] : g_frames) if (frame->tab == g_activeTabId && !frame->dead) ids.push_back(id);
    for (int id : ids) {
        PageScope page(id);
        if (page && g_scriptContext) g_scriptContext->backgroundTick(timers);
    }
}

static void addFramesDemand(ZepraBrowser::FrameSchedule::Demand& demand) {
    if (g_frameWork > 0 || !g_followedLinks.empty()) demand.animating = true;
    for (const auto& [id, frame] : g_frames) {
        if (frame->dead || frame->tab != g_activeTabId) continue;
        if (frame->element && frameWaits(*frame)) demand.animating = true;
        const ScriptContext* scripts = frame->slot.scriptContext.get();
        const bool shown = frameShown(*frame);
        if (shown && frame->slot.layoutRoot && frame->animations && frame->animations->active()) demand.animating = true;
        if (!scripts) continue;
        if (shown) {
            if (scripts->wantsFrame()) demand.animating = true;
            demand.nextDeadlineMs = std::min(demand.nextDeadlineMs, scripts->nextTimerDeadlineMs());
        } else {
            demand.nextDeadlineMs = std::min(demand.nextDeadlineMs, unpaintedTurnAt(*frame));
        }
    }
}

// ============================================================================
// Painting
// ============================================================================

/// The page in a frame, into the content box of its element (x, y, w, h), in
/// the middle of its parent's paint
static void paintFrame(DOMElement* element, float x, float y, float w, float h) {
    FramePage* frame = frameOfElement(element);
    if (!frame || w <= 0 || h <= 0) return;
    frame->x = x;
    frame->y = y;
    frame->paintedAt = g_paintSerial;
    PageScope page(frame->id);
    ZepraBrowser::NestedLayout* nested = page ? page.nested() : nullptr;
    if (!nested) return;
    float m[9];
    nested->transformAround(m);
    frame->matrix = {m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8]};
    if (!g_layoutRoot) return;   // still loading: what is behind it shows
    // (laid out before; only a box that got its size in this very paint differs)
    frame->width = w;
    frame->height = h;
    layoutPageIfNeeded();
    g_linkHitBoxes.clear();
    const float opacity = nested->opacityAround();
    if (g_hasCanvasBg && g_canvasBgAlpha > 0) {
        nested->paintInside(x, y, w, h, [&] {
            pageRect(x, y, w, h, g_canvasBgColor & 0xFFFFFF, (uint8_t)std::lround(g_canvasBgAlpha * opacity));
        });
    }
    markFocusedTextField();
    nested->paintPage(*g_layoutRoot, x, y, w, h, 0, frame->scrollY);
    g_layoutPainted = true;
    nested->paintInside(x, y, w, h, [&] {
        paintPageSelection(y, y + h);
        const float bar = pageScrollbarWidth(), whole = pageHeight();
        if (bar <= 0 || w < bar || whole <= h) return;
        const float thumb = std::min(h, std::max(24.0f, h / whole * h));
        const float at = std::clamp(frame->scrollY / (whole - h), 0.0f, 1.0f) * (h - thumb);
        const uint8_t alpha = (uint8_t)std::lround(255 * opacity);
        pageRect(x + w - bar, y, bar, h, 0xF5F5F5, alpha);
        layout_gfx_rrect(x + w - bar + 2, y + at, bar - 4, thumb, 5, 0xCCCCCC, alpha);
    });
}

static void collectFrameTextures(std::unordered_set<uint32_t>& live) {
    for (const auto& [id, frame] : g_frames) collectLiveTextures(frame->slot.layoutRoot.get(), live);
    for (const auto& page : g_retiredPages) collectLiveTextures(page->layoutRoot.get(), live);
    if (g_frame) collectLiveTextures(tabSlot().layoutRoot.get(), live);
}

static bool otherFramesUseStyleAttributeSelectors() {
    if (g_frame && tabSlot().cssEngine && tabSlot().cssEngine->usesStyleAttributeSelectors()) return true;
    return std::any_of(g_frames.begin(), g_frames.end(), [](const auto& f) {
        return f.second->slot.cssEngine && f.second->slot.cssEngine->usesStyleAttributeSelectors();
    });
}

// ============================================================================
// Elements that change or go while their page is not in place
// ============================================================================

static void forgetElementOfFrames(DOMElement* element) {
    if (!g_paintOnlyElsewhere.empty()) std::erase(g_paintOnlyElsewhere, element);
    if (g_frames.empty()) return;
    auto forget = [element](PageSlot& slot) {
        if (slot.styledFocus == element) slot.styledFocus = nullptr;
        if (slot.fieldDrag.field == element) slot.fieldDrag = {};
        if (slot.interaction.hovered == element) slot.interaction.hovered = nullptr;
        if (slot.interaction.active == element) slot.interaction.active = nullptr;
        if (slot.interaction.focused == element) slot.interaction.focused = nullptr;
        if (slot.interaction.focusStart == element) slot.interaction.focusStart = nullptr;
        slot.paintOnlyBgBefore.erase(element);
        if (slot.animations && slot.animations != g_animations) slot.animations->forget(element);
    };
    if (g_frame) forget(tabSlot());
    for (auto& [id, frame] : g_frames) {
        forget(frame->slot);
        if (frame->element != element) continue;
        frame->element = nullptr;
        markFrameDead(*frame, false);
    }
}

static bool notePaintOnlyInFrame(DOMElement* element) {
    if (g_frames.empty()) return false;
    PageSlot* slot = nullptr;
    const DOMDocument* document = element->ownerDocument();
    if (g_frame && tabSlot().document.get() == document) slot = &tabSlot();
    for (auto& [id, frame] : g_frames) if (frame->slot.document.get() == document) slot = &frame->slot;
    if (!slot || !slot->cssEngine) return false;
    if (const CSSComputedStyle* style = slot->cssEngine->getComputedStyle(element)) {
        slot->paintOnlyBgBefore.emplace(element, PaintOnlyBackground{cssColorToRGB(style->backgroundColor),
                                                                     style->backgroundColor.a});
    }
    slot->cssEngine->invalidate(element);
    return true;
}

// ============================================================================
// Input: which page it is for
// ============================================================================

/// A point on a page, in the coordinates that page is painted at
struct PagePoint {
    int pageId = 0;   ///< 0: the tab's page
    float x = 0, y = 0;
};

static int g_pressPage = 0;   ///< the page the left button went down on: a drag stays with it
static int g_hoverPage = 0;   ///< the page the pointer was last over

/// A point of the tab's page as one of the page `pageId`
static PagePoint pointInPage(int pageId, float px, float py) {
    const FramePage* frame = framePage(pageId);
    ZepraBrowser::Affine back;
    if (!frame || !frame->matrix.invert(back)) return {0, px, py};
    PagePoint point{pageId, px, py};
    back.map(point.x, point.y);
    return point;
}

/// The innermost page under a point of the tab's page (which is in place)
static PagePoint pagePointAt(float px, float py) {
    PagePoint at{0, px, py};
    if (g_frame || !tabHasFrames(g_activeTabId)) return at;
    for (;;) {
        const FramePage* inner = nullptr;
        {
            PageScope page(at.pageId);
            if (!page || !g_layoutRoot || !g_layoutPainted) return at;
            DOMElement* element = findElementAt(g_layoutRoot.get(), at.x, at.y);
            inner = isFrameElement(element) ? frameOfElement(element) : nullptr;
        }
        if (!inner || inner->paintedAt != g_paintSerial || !inner->slot.document) return at;
        const PagePoint in = pointInPage(inner->id, px, py);
        // (its border and padding are the parent's)
        if (in.pageId != inner->id || in.x < inner->x || in.y < inner->y || in.x >= inner->x + inner->width ||
            in.y >= inner->y + inner->height)
            return at;
        at = in;
    }
}

/// The element with focus in a page that need not be in place
static DOMElement* focusedIn(int pageId) {
    if (pageId == g_activeTabId) return Zepra::WebCore::interactionState().focused;
    if (g_frame && pageId == tabSlot().pageId) return tabSlot().interaction.focused;
    const FramePage* frame = framePage(pageId);
    return frame ? frame->slot.interaction.focused : nullptr;
}

static int focusedPageId() {
    int at = frontTabId();
    if (g_frames.empty()) return at;
    for (int depth = 0; depth < 64; ++depth) {
        const DOMElement* focused = focusedIn(at);
        const FramePage* inner = focused ? frameOfElement(focused) : nullptr;
        if (!inner) return at;
        at = inner->id;
    }
    return at;
}

/// The page around a page; 0 for a tab's
static int pageAround(int pageId) {
    const FramePage* frame = framePage(pageId);
    return frame ? frame->parent : 0;
}

/// The user turns to a page: one that waited for a reason to have a window has it now
static void wakeFrameScripts(int pageId) {
    const FramePage* frame = framePage(pageId);
    if (!frame || frame->dead || !frame->element || frame->blank) return;
    const PageParts page = partsOf(pageId);
    if (page.document && page.layoutRoot && !page.scripts) frameHost().contextOf((FrameId)pageId);
}

/// The user pressed on a page: the field that had focus in another one loses
/// it, and the frame elements around the page get it
static void moveFocusToPage(int pageId) {
    if (g_frames.empty()) return;
    if (pageId == 0) pageId = frontTabId();
    wakeFrameScripts(pageId);
    const int before = focusedPageId();
    if (before == pageId) return;
    bool around = false;
    for (int page = pageId; page && !around; page = pageAround(page)) around = page == before;
    if (!around) {
        PageScope old(before);
        if (old && g_scriptContext) {
            g_scriptContext->focusElement(nullptr);
            syncPageFocus();
        }
    }
    BrowserFrames::focusPage(pageId);
    for (int page = pageId; page; page = pageAround(page)) {
        PageScope scope(page);
        if (scope) syncPageFocus();
    }
    syncWindowFocus();
}

static void notifyPageActivation(int pageId) {
    if (pageId == 0) pageId = frontTabId();
    for (int page = pageId; page; page = pageAround(page)) ZepraBrowser::UA::notifyActivation(page);
}

/// Uses up the click or key press a page was given, for all of the tab's pages
static bool consumePageActivation(int pageId) {
    if (!ZepraBrowser::UA::consume(pageId)) return false;
    const int tabId = tabOfPage(pageId);
    ZepraBrowser::UA::consume(tabId);
    for (const auto& [id, frame] : g_frames) if (frame->tab == tabId) ZepraBrowser::UA::consume(id);
    return true;
}

/// The pointer is over another page than before: the old one is left, and
/// the pages around the new one have it over their frame element
static void hoverPage(const PagePoint& to, float px, float py) {
    if (to.pageId == g_hoverPage) return;
    const int before = std::exchange(g_hoverPage, to.pageId);
    auto over = [&](int pageId, DOMElement* element) {
        PageScope page(pageId);
        if (!page || !g_layoutRoot || !g_layoutPainted) return;
        const PagePoint at = pointInPage(pageId, px, py);
        const auto state = Zepra::WebCore::interactionState();
        setInteractionState(element, state.active, state.focused);
        if (g_scriptContext) g_scriptContext->mouseMove(element, at.x - pageOriginX(), at.y - pageOriginY(), g_mouseDown);
        placeUnpaintedBoxes();
    };
    for (int page = before; page; page = pageAround(page)) if (framePage(page)) over(page, nullptr);
    for (const FramePage* frame = framePage(to.pageId); frame; frame = framePage(frame->parent))
        over(frame->parent, frame->element);
}

/// The element of the page in place under a point of it. A drag that left
/// its frame is over the frame's root element.
static DOMElement* elementUnder(const PagePoint& at) {
    if (g_frame && g_document &&
        (at.x < g_frame->x || at.y < g_frame->y || at.x >= g_frame->x + g_frame->width || at.y >= g_frame->y + g_frame->height))
        return g_document->documentElement();
    return g_layoutRoot ? findElementAt(g_layoutRoot.get(), at.x, at.y) : nullptr;
}

/// A page's point in window pixels as that page is painted, before the
/// transforms around it (link boxes are kept so). For the tab's page that
/// is the window's own point (mx, my).
static NXRender::Point windowPoint(const PagePoint& at, float mx, float my) {
    return at.pageId ? NXRender::Point(g_pageView.toWindowX(at.x), g_pageView.toWindowY(at.y)) : NXRender::Point(mx, my);
}

/// Whether the pointer is over a link in a frame (after the paint)
static bool overFrameLink() {
    if (!tabHasFrames(g_activeTabId) || g_mouseY <= chromeBottom()) return false;
    const PagePoint at = pagePointAt(g_pageView.toPageX(g_mouseX), g_pageView.toPageY(g_mouseY));
    if (!at.pageId) return false;
    PageScope page(at.pageId);
    const NXRender::Point in = windowPoint(at, g_mouseX, g_mouseY);
    return page && std::any_of(g_linkHitBoxes.begin(), g_linkHitBoxes.end(), [&](const LinkHitBox& link) {
        return in.x >= link.x && in.x <= link.x + link.w && in.y >= link.y && in.y <= link.y + link.h;
    });
}

static NXRender::Rect boxInWindow(const LayoutBox& box) {
    float x = box.screenX, y = box.screenY, w = box.width, h = box.height;
    if (g_frame) g_frame->matrix.mapRect(x, y, w, h);
    return zoomed(x, y, w, h);
}

/// Scrolls what is under the point in the page in place, or that page.
/// False when neither moves that way (a tab's page takes it in any case).
static bool wheelScrollsPage(float px, float py, float dy) {
    if (g_layoutRoot && g_layoutPainted) {
        if (const LayoutBox* box = ZepraBrowser::userScrollContainerAt(*g_layoutRoot, px, py, 0, dy)) {
            const ZepraBrowser::ScrollOffset at = ZepraBrowser::scrollOffsetOf(*box);
            ZepraBrowser::scrollContainerTo(*box, at.x, at.y + dy);
            return true;
        }
    }
    const float reach = g_layoutRoot ? std::max(0.0f, pageHeight() - pageViewportHeight()) : std::numeric_limits<float>::max();
    const float to = std::clamp(pageScrollY() + dy, 0.0f, reach);
    if (!pageScrolls() || (g_frame && (!g_layoutRoot || to == g_frame->scrollY))) return false;
    setPageScrollY(to);
    return true;
}

// ============================================================================
// A tab's frames
// ============================================================================

/// The players in the frames of a tab
static std::vector<Zepra::WebCore::MediaRegistry*> frameMedia(int tabId) {
    std::vector<Zepra::WebCore::MediaRegistry*> found;
    for (const auto& [id, frame] : g_frames) {
        if (frame->tab != tabId || frame->dead) continue;
        ScriptContext* scripts = partsOf(id).scripts;
        if (scripts && scripts->media()) found.push_back(scripts->media());
    }
    return found;
}

/// The frame whose page has these players; 0 when none does
static int frameOfMedia(const Zepra::WebCore::MediaRegistry* media) {
    for (const auto& [id, frame] : g_frames) {
        ScriptContext* scripts = frame->dead ? nullptr : partsOf(id).scripts;
        if (scripts && media && scripts->media() == media) return id;
    }
    return 0;
}

/// The user worked a player's controls: a gesture on its page, which may play sound now
static void notifyMediaActivation(const Zepra::WebCore::MediaRegistry* media) { notifyPageActivation(frameOfMedia(media)); }

/// Whether the page around a frame shares its right to play sound with it:
/// the `allow` attribute says so, or they are of one origin
static bool frameGetsAutoplay(const FramePage& frame) {
    if (!frame.element) return false;
    const bool sameOrigin = pagesSameOrigin(frame.id, frame.parent);
    const std::string around = urlOfPage(frame.parent), url = urlOfPage(frame.id);
    // (a srcdoc or blank page is of the origin its element names)
    const std::string src = addressHasOrigin(frame.documentUrl) ? resolveUrl(around, frame.src) : url;
    return FramePolicy::allowAttributeGives(frame.element->getAttribute("allow"), "autoplay", url, src, around)
        .value_or(sameOrigin);
}

/// visibilitychange in the frames of the tab that leaves the front
static void hideFramesOfTab(int tabId) {
    std::vector<int> ids;
    for (const auto& [id, frame] : g_frames) if (frame->tab == tabId && !frame->dead) ids.push_back(id);
    for (int id : ids) {
        PageScope page(id);
        if (page && g_scriptContext) g_scriptContext->setVisible(false);
    }
    g_pressPage = g_hoverPage = 0;
    g_resultsCame.store(true);   // (what came for the other tab's frames while it was behind)
}

/// Whether unloading the tab would lose something of its frames
static bool framesHoldState(int tabId, bool& openSocket) {
    bool typed = false;
    for (const auto& [id, frame] : g_frames) {
        if (frame->tab != tabId || frame->dead) continue;
        typed = typed || Zepra::WebCore::hasUnsavedInput(frame->slot.document.get());
        if (const ScriptContext* scripts = frame->slot.scriptContext.get())
            openSocket = openSocket || Zepra::WebCore::openWebSocketCount(*scripts) > 0;
    }
    return typed;
}

/// The tab is closed: nothing of its pages is known any more
static void forgetFramesOfTab(int tabId) {
    g_pageFrames.erase(tabId);
    browserFrames().forgetTab(tabId);
}

/// Before the tabs' pages go at the end of the program
static void closeAllFrames() {
    for (auto& [id, frame] : g_frames) markFrameDead(*frame, true);
    sweepFrames(true);
}
