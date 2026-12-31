// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_history.hpp
 * @brief The session history of a tab's page and its frames (HTML 7.4)
 *
 * Tab::backStack and forwardStack have the pages before and after the one a
 * tab shows. What happens while it shows that one is in between: Tab::joint
 * has the steps in their order, by page, and each page has its own entries
 * (Tab::history, FramePage::history). Those of a frame may be of several
 * documents; one that is not there any more is loaded again. When a tab's page
 * is left, its own entries become pages of the stacks (navigationAccepted).
 *
 * A step moves the current entry of its pages at once. A document that has to
 * be loaded for that comes later: until then the frame shows one that is not
 * the current entry's (showsItsEntry).
 *
 * Included once into zepra_browser.cpp, after page_frames.hpp.
 */

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "joint_history.hpp"
#include "runtime/execution/js_error.hpp"

using Zepra::WebCore::HistoryRecord;

// ---------------------------------------------------------------------------
// Entries
// ---------------------------------------------------------------------------

static uint64_t newEntryId() {
    static uint64_t last = 0;
    return ++last;
}

static PageEntries* entriesOfPage(int pageId) {
    if (FramePage* frame = framePage(pageId)) return &frame->history;
    Tab* tab = tabById(pageId);
    return tab ? &tab->history : nullptr;
}

/// Whether the document in the frame is the one of its current entry. Not
/// while that is on its way, nor with an error page.
static bool showsItsEntry(const FramePage& frame) {
    return frame.shown && frame.history.current().document == frame.shown;
}

/// (one that waits to scroll back is still where it was)
static float scrollOfFrame(const FramePage& frame) {
    return frame.scrollBack > 0 && frame.scrollY == frame.scrollFrom ? frame.scrollBack : frame.scrollY;
}

static float scrollOfTab(const Tab& tab) {
    if (nextPageWaits(tab.id)) return 0;   // (scrollY is the page's before it)
    return tab.scrollTo > 0 && tab.scrollY == tab.scrollFrom ? tab.scrollTo : tab.scrollY;
}

static void scrollNoFurther(Tab& tab, int pageId) {
    if (FramePage* frame = framePage(pageId)) frame->scrollBack = 0;
    else if (pageId == tab.id) tab.scrollTo = 0;
}

/// The current entry is about to be left: it keeps how far the page is scrolled
static void noteEntryScroll(Tab& tab, int pageId) {
    if (FramePage* frame = framePage(pageId)) {
        if (showsItsEntry(*frame)) frame->history.current().scrollY = scrollOfFrame(*frame);
    } else if (pageId == tab.id) {
        PageEntry& entry = tab.history.current();
        entry.scrollY = scrollOfTab(tab);
        entry.title = tab.isLoading ? tab.previousTitle : tab.title;
    }
}

/// The entries of a tab's page, as pages. The current one as the page is now.
static std::vector<ZepraBrowser::UserData::SessionPage> ownPagesOf(const Tab& tab, bool previous) {
    std::vector<ZepraBrowser::UserData::SessionPage> own;
    for (const PageEntry& entry : tab.history.entries) own.push_back({entry.record.url, entry.title, entry.scrollY});
    auto& now = own[tab.history.index];
    if (now.url.empty()) now.url = previous ? tab.previousUrl : tab.url;
    now.title = previous ? tab.previousTitle : tab.title;
    // (a tab that was not loaded yet, or not again; with a step on its way it is that one's target)
    now.scrollY = tab.unloaded && tab.pendingMove.steps == 0 && tab.unloaded->url == now.url ? tab.unloaded->scrollY : scrollOfTab(tab);
    return own;
}

static ZepraBrowser::PagesAround pagesAroundTab(const Tab& tab) {
    ZepraBrowser::PagesAround around{tab.backStack, tab.forwardStack};
    if (tab.isLoading)
        return ZepraBrowser::afterMove(std::move(around), ownPagesOf(tab, true), tab.history.index, tab.pendingMove);
    return ZepraBrowser::withOwnEntries(std::move(around), ownPagesOf(tab, false), tab.history.index);
}

static void keepOwnEntries(Tab& tab) {
    ZepraBrowser::PagesAround around = pagesAroundTab(tab);
    tab.backStack = std::move(around.back);
    tab.forwardStack = std::move(around.forward);
    tab.pendingMove = {};
    tab.joint.clear();
    tab.history = {};
}

/// A new entry of one page: those ahead go in all of them (HTML 7.4.6.1,
/// "clear the forward session history"), and so do the pages ahead
static void pushEntry(Tab& tab, int pageId, PageEntry entry) {
    PageEntries* own = entriesOfPage(pageId);
    if (!own) return;
    noteEntryScroll(tab, pageId);
    scrollNoFurther(tab, pageId);
    auto dropAhead = [](PageEntries& history) {
        history.entries.erase(history.entries.begin() + (std::ptrdiff_t)history.index + 1, history.entries.end());
    };
    dropAhead(tab.history);
    for (auto& [id, frame] : g_frames) if (frame->tab == tab.id && !frame->dead) dropAhead(frame->history);
    // (unless the tab is on its way to one of them)
    if (!tab.isLoading || tab.pendingMove.steps <= 0) tab.forwardStack.clear();
    own->entries.push_back(std::move(entry));
    ++own->index;
    const int oldest = tab.joint.push(pageId);
    if (PageEntries* history = oldest ? entriesOfPage(oldest) : nullptr; history && history->index > 0) {
        history->entries.erase(history->entries.begin());
        --history->index;
    }
}

/// The step that left the shown document of the frame is taken back. Not when
/// it moved other pages too, or entries went since: then it cannot be alone.
static bool stepBackToShown(FramePage& frame) {
    Tab* tab = tabById(frame.tab);
    PageEntries& history = frame.history;
    if (!tab || !frame.left || frame.leftIndex >= history.entries.size() ||
        history.entries[frame.leftIndex].id != frame.left->id)
        return false;
    const int back = (int)frame.leftBehind - (int)tab->joint.behind();
    const ZepraBrowser::JointHistory::Moves alone{{frame.id, (int)frame.leftIndex - (int)history.index}};
    if (tab->joint.moves(back) != alone) return false;
    tab->joint.go(back);
    history.index = frame.leftIndex;
    frame.left.reset();
    return true;
}

/// The document of the current entry does not come: the one that is there
/// stays, with the entry it had (else it takes the current one)
static void keepShownDocument(FramePage& frame) {
    if (!frame.shown || showsItsEntry(frame) || stepBackToShown(frame)) return;
    PageEntry entry;
    if (frame.left) entry = *frame.left;   // (its script may have changed the address already, for a new entry)
    else entry.record.url = frame.documentUrl;
    entry.document = frame.shown;
    entry.id = newEntryId();
    frame.history.current() = std::move(entry);
    frame.left.reset();
}

/// The same once nothing is on its way: the load was stopped, or it was a
/// download or an empty answer
static void settleFrameHistory(FramePage& frame) {
    if (frame.left && !frame.next && !frame.loadCancel) keepShownDocument(frame);
}

/// The page's scripts, or a link, made an entry of the document that is there
static void commitHistoryRecord(int pageId, uint64_t documentId, const HistoryRecord& record, bool push) {
    Tab* tab = tabById(tabOfPage(pageId));
    FramePage* frame = framePage(pageId);
    if (!tab || (frame ? frame->documentId != documentId : pageId != tab->id)) return;
    if (tab->parked || tab->pendingLoad || nextPageWaits(tab->id)) return;   // the history is the next page's already
    if (frame && frame->initialDocument) push = false;   // HTML 7.4.4 step 5
    if (frame && !showsItsEntry(*frame)) {
        // (what a page replaces while it is being left is lost with it)
        if (!push || !frame->shown) return;
        // The step that is on its way ends here; a newer navigation goes on
        const bool newer = frame->next && frame->next->history != HistoryHandling::Traverse;
        if (!newer) dropFrameLoad(*frame);
        keepShownDocument(*frame);
    }
    PageEntry entry;
    entry.record = record;
    entry.document = frame ? frame->shown : nullptr;
    entry.id = newEntryId();
    if (push) pushEntry(*tab, pageId, std::move(entry));
    else (frame ? frame->history : tab->history).current() = std::move(entry);
}

// ---------------------------------------------------------------------------
// Documents of frames
// ---------------------------------------------------------------------------

/// The about:blank a frame is made with (its parent exists)
static void startFrameHistory(FramePage& frame) {
    FrameDocumentSource blank;
    blank.source.url = frame.documentUrl;
    blank.source.asking = askingPage(frame.parent);
    blank.source.base = frame.fallbackBase;
    frame.shown = std::make_shared<FrameDocumentSource>(std::move(blank));
    PageEntry& entry = frame.history.current();
    entry.record.url = frame.documentUrl;
    entry.document = frame.shown;
    entry.id = newEntryId();
}

/// The document `frame.coming` was loaded for is about to be shown, with this
/// address. True when it is one the frame had: it scrolls back to where it was.
static bool enterFrameDocument(FramePage& frame, const std::string& url, const std::string& origin) {
    const std::shared_ptr<const FrameNavigation> by = std::exchange(frame.coming, nullptr);
    Tab* tab = tabById(frame.tab);
    PageEntries& history = frame.history;
    if (showsItsEntry(frame)) history.current().scrollY = scrollOfFrame(frame);
    if (!by || !tab) {
        frame.scrollBack = frame.scrollFrom = 0;
        return false;
    }
    HistoryHandling how = by->history;
    if (how != HistoryHandling::Traverse) {
        if (frame.initialDocument) how = HistoryHandling::Replace;
        else if (!frame.shown) {
            // The error page there has no entry that could be taken. Loaded
            // again, it may be the current one's after all.
            const bool current = how == HistoryHandling::Reload && history.current().record.url == by->url;
            how = current ? HistoryHandling::Traverse : HistoryHandling::Push;
        }
        else if (how == HistoryHandling::Reload && !showsItsEntry(frame)) how = HistoryHandling::Replace;
    }
    frame.initialDocument = false;
    if (how == HistoryHandling::Push || how == HistoryHandling::Replace) {
        keepShownDocument(frame);   // (this navigation overtook a step back or forward)
        auto document = std::make_shared<FrameDocumentSource>(FrameDocumentSource{*by, origin});
        PageEntry entry;
        entry.record.url = url;
        entry.document = document;
        entry.id = newEntryId();
        if (how == HistoryHandling::Push) pushEntry(*tab, frame.id, std::move(entry));
        else history.current() = std::move(entry);
        frame.shown = std::move(document);
        frame.scrollBack = frame.scrollFrom = 0;   // (pushEntry looked at it)
        return false;
    }
    frame.left.reset();
    frame.scrollBack = frame.scrollFrom = 0;
    PageEntry& entry = history.current();
    if (entry.document && entry.document->origin != origin) {
        // Another origin answers now. This is not the document the other
        // entries are of, and what that one kept is not for it to read.
        entry.document = std::make_shared<FrameDocumentSource>(FrameDocumentSource{entry.document->source, origin});
        entry.record = {};
        entry.record.url = url;
        entry.scrollY = 0;
        frame.shown = entry.document;
        return false;
    }
    frame.shown = entry.document;
    entry.record.url = url;
    if (entry.record.manualScroll) return false;
    frame.scrollBack = entry.scrollY;
    frame.scrollBackUntilMs = steadyMs() + 10000;
    return true;
}

/// A page of the browser's says why a document could not be shown. It has no
/// entry: the current one stays, and loads again when a step leads there.
static void leaveForErrorPage(FramePage& frame) {
    if (showsItsEntry(frame)) frame.history.current().scrollY = scrollOfFrame(frame);
    frame.shown = nullptr;
    frame.left.reset();
    frame.coming.reset();
    frame.scrollBack = frame.scrollFrom = 0;
}

// ---------------------------------------------------------------------------
// Steps
// ---------------------------------------------------------------------------

/// Steps a script asked for, or the user (source 0)
struct HistoryTraversal {
    int tab = 0;
    int delta = 0;
    int source = 0;
    FrameSandbox sandbox;   ///< of the source, as it was then
    bool gesture = false;
};
static std::vector<HistoryTraversal> g_historyTraversals;

/// Finds the frames that came and went in all pages of the tab
static void syncFramesOfTab(int tabId) {
    if (nextPageWaits(tabId)) return;   // no new ones for the page that is over
    std::vector<int> pages{tabId};
    for (size_t i = 0; i < pages.size(); ++i) {
        syncFrames(pages[i]);
        for (int child : childFramesOf(pages[i])) pages.push_back(child);
    }
}

static int historyLength(int pageId) {
    const int tabId = tabOfPage(pageId);
    syncFramesOfTab(tabId);
    const Tab* tab = tabById(tabId);
    if (!tab) return 1;
    if (inPageProcess()) return ToBrowser::historyLength() + (int)tab->joint.size();
    return (int)(tab->backStack.size() + 1 + tab->joint.size() + tab->forwardStack.size());
}

static void navigationAccepted(Tab& tab) {
    ZepraBrowser::PagesAround around = ZepraBrowser::afterMove(
        {std::move(tab.backStack), std::move(tab.forwardStack)}, ownPagesOf(tab, true), tab.history.index, tab.pendingMove);
    tab.backStack = std::move(around.back);
    tab.forwardStack = std::move(around.forward);
    tab.pendingMove = {};
    tab.isLoading = false;
    // The steps of the page before, and those its scripts still asked for, go with it
    tab.joint.clear();
    tab.history = {};
    tab.history.current().record.url = tab.url;
    std::erase_if(g_historyTraversals, [&](const HistoryTraversal& step) { return step.tab == tab.id && step.source; });
}

/// In a page process: the page's own entries, as those of all pages of the
/// tab, are the browser's. Only the steps of its frames are kept here, and
/// those before a new entry of the page are not gone back to.
/// Throws for an entry that the browser would not take: neither side has it.
static void commitToBrowser(int tabId, const HistoryRecord& record, bool push) {
    Tab* tab = tabById(tabId);
    if (!tab) return;
    const float leftAt = scrollOfTab(*tab);
    if (const std::string refused = ToBrowser::entryChanged(record, push, leftAt); !refused.empty()) {
        // The page has the new address already
        const std::string before = tab->history.current().record.url;
        if (PageScope page(tabId); page && g_scriptContext && before != record.url) {
            g_scriptContext->setPageUrl(before);
            g_currentUrl = before;
            documentUrlChanged();
            noteShownUrl(*tab, before);
        }
        throw Zepra::Runtime::JSError("SecurityError", "This entry cannot be put into the history: " + refused);
    }
    if (push) {
        scrollNoFurther(*tab, tabId);
        ToBrowser::setHistoryLength(historyLength(tabId) + 1);
        tab->joint.clear();
    }
    tab->history.current().record = record;
    tab->history.current().id = newEntryId();
}

/// Gives the scripts of the page in place their history (its URL is set)
static void connectPageHistory() {
    const int id = g_activeTabId;
    if (g_frame && !g_frame->shown) return;   // an error page
    const uint64_t documentId = g_frame ? g_frame->documentId : 0;
    if (!g_frame) {   // the steps of the page before go with it
        Tab* tab = tabById(id);
        if (!tab) return;
        tab->joint.clear();
        tab->history = {};
        tab->history.current().record.url = g_currentUrl;
        tab->history.current().id = newEntryId();
    }
    Zepra::WebCore::HistoryHost host;
    host.commit = [id, documentId](const HistoryRecord& record, bool push) {
        if (inPageProcess() && tabOfPage(id) == id) commitToBrowser(id, record, push);
        else commitHistoryRecord(id, documentId, record, push);
    };
    host.length = [id] { return historyLength(id); };
    host.traverse = [id, documentId](int delta) {
        constexpr std::ptrdiff_t kMostWaiting = 100;   // of one tab: those in the background wait
        const FramePage* frame = framePage(id);
        const int tabId = tabOfPage(id);
        const auto waiting = std::count_if(g_historyTraversals.begin(), g_historyTraversals.end(),
                                           [tabId](const HistoryTraversal& step) { return step.tab == tabId; });
        if (waiting >= kMostWaiting || (frame && frame->documentId != documentId)) return;
        g_historyTraversals.push_back({tabId, delta, id, frame ? frame->sandbox : FrameSandbox{},
                                       ZepraBrowser::UA::hasTransientActivation(id)});
        NXRender::requestFrame();
    };
    host.scrollRestoration = [id](bool manual) {
        const FramePage* frame = framePage(id);
        if (frame && !showsItsEntry(*frame)) return;
        PageEntries* history = entriesOfPage(id);
        if (!history || std::exchange(history->current().record.manualScroll, manual) == manual) return;
        if (inPageProcess() && !frame && tabOfPage(id) == id) ToBrowser::entryChanged(history->current().record, false, 0);
    };
    g_scriptContext->setHistoryHost(std::move(host));
    if (g_frame && showsItsEntry(*g_frame)) {
        const HistoryRecord record = g_frame->history.current().record;
        g_scriptContext->startFromHistoryRecord(record);
    }
}

/// Whether the source of a step may move `page` (HTML "allowed by sandboxing to navigate")
static bool mayTraverse(const HistoryTraversal& by, int page) {
    if (!by.sandbox.active || page == by.source) return true;
    if (page == by.tab) return !by.sandbox.topNavigation || (by.gesture && !by.sandbox.topNavigationByUser);
    for (const FramePage* frame = framePage(page); frame; frame = framePage(frame->parent))
        if (frame->parent == by.source) return true;
    return false;
}

/// Moves the current entry of a frame, in a step from where `behind` of
/// Tab::joint were made. True when its document stays, and is to show the
/// entry; else the other document's load is asked for.
static bool moveFrameHistory(FramePage& frame, size_t target, size_t behind) {
    PageEntries& history = frame.history;
    if (showsItsEntry(frame)) {
        history.current().scrollY = scrollOfFrame(frame);
        frame.left = history.current();
        frame.leftIndex = history.index;
        frame.leftBehind = behind;
    }
    dropFrameLoad(frame);
    history.index = target;
    if (showsItsEntry(frame)) {
        // (there and back before the other document came: nothing happened)
        const bool moved = !frame.left || frame.left->id != history.current().id;
        frame.left.reset();
        return moved;
    }
    const PageEntry& entry = history.current();
    if (!entry.document) return false;
    FrameNavigation to = entry.document->source;
    // A form is not sent again: nobody was asked. The address alone is loaded,
    // as in a reload of the frame and when the tab goes back to a page.
    to.post.reset();
    to.url = entry.record.url;
    to.history = HistoryHandling::Traverse;
    to.initial = false;
    to.asking.id = 0;   // that page may be gone, and its user's click is long past
    to.asking.gesture = false;
    frame.next = std::move(to);
    frame.lazyWaiting = false;
    g_frameWork = kFrameWork;
    return false;
}

/// Tells a page whose document stays of its current entry
static void showCurrentEntry(int pageId, uint64_t entryId) {
    if (Tab* tab = tabById(pageId); tab && tab->remote) {
        if (tab->history.current().id == entryId) showRemoteEntry(*tab, tab->history.current());
        return;
    }
    PageScope page(pageId);
    const PageEntries* history = page ? entriesOfPage(pageId) : nullptr;
    if (!history || history->current().id != entryId) return;   // a listener of another page went on
    const PageEntry entry = history->current();
    Tab* tab = tabById(tabOfPage(pageId));
    if (!tab || (g_frame && !mayShowAddress(*g_frame, entry.record.url))) return;
    scrollNoFurther(*tab, pageId);
    if (g_scriptContext) {
        g_scriptContext->showHistoryRecord(entry.record);
    } else if (g_frame) {
        noteFrameNavigation(pageId, g_frame->documentId,
                            {entry.record.url, Zepra::WebCore::NavigationKind::SameDocument});
    }
    if (g_frame) g_frame->woken = true;
    // Its popstate listeners may have gone elsewhere
    history = entriesOfPage(pageId);
    if (!history || history->current().id != entryId || history->current().record.manualScroll || !g_layoutRoot) return;
    // The place the entry was left at comes after them, also when they scrolled
    // (HTML 7.4.6.2). A page they made longer from requestAnimationFrame counts
    // too; what comes later does not move it again.
    if (pageDirty()) relayoutDocument();
    layoutPageIfNeeded();
    const float reach = std::max(0.0f, pageHeight() - pageViewportHeight());
    const float at = std::clamp(entry.scrollY, 0.0f, reach);
    setPageScrollY(at);
    if (entry.scrollY <= reach || !(tab = tabById(tabOfPage(pageId)))) return;
    if (g_frame) {
        g_frame->scrollBack = entry.scrollY;
        g_frame->scrollFrom = at;
        g_frame->scrollBackUntilMs = 0;
    } else {
        tab->scrollTo = entry.scrollY;
        tab->scrollFrom = at;
        tab->scrollToUntilMs = 0;
    }
}

/// Goes `delta` steps: through those of the page and its frames, then on to other pages
static void traverseHistory(const HistoryTraversal& by) {
    if (by.tab != g_activeTabId || by.delta == 0) return;
    syncFramesOfTab(by.tab);
    Tab* tab = tabById(by.tab);
    if (!tab) return;
    if (by.source && nextPageWaits(by.tab)) return;   // the page that asked is over
    if (const int under = tab->isLoading ? tab->pendingMove.steps : 0) {
        // On the way to a page back or forward, the step goes on from there. The
        // way back to the page that is still shown ends that load.
        if (!mayTraverse(by, by.tab)) return;
        const long long steps = (long long)under + by.delta;
        if (steps == 0 || (steps < 0) != (under < 0)) stopLoading();
        else if (std::abs(steps) <= 1000000 && (!by.source || scriptMayLeavePage(*tab, by.gesture)))
            goToOtherPage((int)steps);
        return;
    }
    int past = 0;   // steps through the pages before or after this one
    if (!tab->joint.canGo(by.delta)) {
        past = by.delta < 0 ? by.delta + (int)tab->joint.behind() : by.delta - (int)tab->joint.ahead();
        if (inPageProcess()) {
            if (mayTraverse(by, by.tab)) ToBrowser::traverse(past);
            return;
        }
        const auto& pages = past < 0 ? tab->backStack : tab->forwardStack;
        if (pages.size() < (size_t)std::abs(past)) return;   // too far: nothing happens
    }

    struct Move {
        int page;
        size_t target;
    };
    std::vector<Move> moves;
    bool allowed = past == 0 || mayTraverse(by, by.tab), loads = past != 0;
    for (const auto& [page, steps] : tab->joint.moves(by.delta)) {
        const PageEntries* history = entriesOfPage(page);
        const long target = history ? (long)history->index + steps : -1;
        if (target < 0 || target >= (long)history->entries.size()) continue;
        allowed = allowed && mayTraverse(by, page);
        if (const FramePage* frame = framePage(page))
            loads = loads || history->entries[(size_t)target].document != frame->shown;
        moves.push_back({page, (size_t)target});
    }
    if (!allowed) {
        logToTab(by.tab, "error", "A sandboxed frame may not move the history of the pages around it");
        return;
    }
    if (by.source && loads && !scriptMayLeavePage(*tab, by.gesture)) return;   // a loop
    if (past != 0) {
        goToOtherPage(past);
        return;
    }

    // Every page has its entry before a script of any of them runs
    const size_t behind = tab->joint.behind();
    tab->joint.go(by.delta);
    std::vector<std::pair<int, uint64_t>> staying;
    for (const Move& move : moves) {
        if (FramePage* frame = framePage(move.page)) {
            if (moveFrameHistory(*frame, move.target, behind)) staying.emplace_back(move.page, frame->history.current().id);
        } else {
            noteEntryScroll(*tab, move.page);
            tab->history.index = move.target;
            staying.emplace_back(move.page, tab->history.current().id);
        }
    }
    for (const auto& [page, entry] : staying) showCurrentEntry(page, entry);
    NXRender::requestFrame();
}

static void goInHistory(int delta) {
    HistoryTraversal step;
    step.tab = g_activeTabId;
    step.delta = delta;
    traverseHistory(step);
}

/// The steps scripts asked for, one after the other. From the main loop.
static void runHistoryTraversals() {
    if (g_historyTraversals.empty() || pageScriptPaused()) return;
    for (const HistoryTraversal& step : std::exchange(g_historyTraversals, {})) {
        if (step.tab == g_activeTabId) traverseHistory(step);
        else if (tabById(step.tab)) g_historyTraversals.push_back(step);   // once its tab is in front
    }
}

static bool historyTraversalWaits() {
    return std::any_of(g_historyTraversals.begin(), g_historyTraversals.end(),
                       [](const HistoryTraversal& step) { return step.tab == g_activeTabId; });
}
