// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file keyboard_focus.hpp
 * @brief The Tab key through a page and the frames in it, and which page has
 *        the focus as its scripts see it (document.hasFocus(), focus and
 *        blur at the window).
 *
 * The order inside of one document is nextFocusStop()'s; here a frame is
 * gone into and out of. That is the user's move, not a script's: another
 * origin makes no difference.
 *
 * Included once into zepra_browser.cpp, after page_frames.hpp.
 */

#pragma once

#include <algorithm>
#include <utility>
#include <vector>

#include "dom/focus_navigation.hpp"

// ============================================================================
// Which window has the focus
// ============================================================================

/// The browser's window has the keyboard, as the system last said. Until it
/// says something it has: a display without a window manager never does.
static bool g_windowFocused = true;

static std::vector<int> pagesOfTab(int tabId) {
    std::vector<int> pages{tabId};
    for (const auto& [id, frame] : g_frames) if (frame->tab == tabId && !frame->dead) pages.push_back(id);
    return pages;
}

/// Tells the pages of the tab in front when the focus came or went
static void syncWindowFocus() {
    using Events = ScriptContext::WindowFocusEvents;
    static bool running = false;   // (a listener that moves the focus: the next frame looks again)
    if (running || g_backgroundTurnTabId != 0 || jsDialogModalRunning()) return;
    struct Running {
        Running() { running = true; }
        ~Running() { running = false; }
    } entered;
    const int tabId = frontTabId(), focused = g_windowFocused ? focusedPageId() : 0;
    std::vector<int> holders;   // the page with focus, and those around it
    for (int page = focused; page; page = pageAround(page)) holders.push_back(page);
    const ScriptContext* tabPage = partsOf(tabId).scripts;
    // The whole tab got or lost it, not one of its pages from another
    const bool all = tabPage && tabPage->documentFocused() != (focused != 0);
    auto tell = [&](bool gaining) {
        for (int id : pagesOfTab(tabId)) {
            const ScriptContext* scripts = partsOf(id).scripts;
            const bool holds = std::find(holders.begin(), holders.end(), id) != holders.end(), own = id == focused;
            if (!scripts || own != gaining || (scripts->documentFocused() == holds && scripts->windowFocused() == own)) continue;
            PageScope page(id);
            if (page && g_scriptContext) g_scriptContext->setWindowFocus(holds, own, all ? Events::WindowAndElement : Events::Window);
        }
    };
    tell(false);   // blur comes before focus
    tell(true);
}

/// The tab goes to the back: its pages have no focus until it is in front again
static void blurPagesOfTab(int tabId) {
    for (int id : pagesOfTab(tabId)) {
        PageScope page(id);
        if (page && g_scriptContext)
            g_scriptContext->setWindowFocus(false, false, ScriptContext::WindowFocusEvents::WindowAndElement);
    }
}

/// How it is for the page in place, whose scripts are about to start
static void startWindowFocus(int pageId) {
    if (!g_scriptContext) return;
    const int focused = g_windowFocused && tabOfPage(pageId) == frontTabId() && !g_backgroundTurnTabId ? focusedPageId() : 0;
    bool holds = false;
    for (int page = focused; page && !holds; page = pageAround(page)) holds = page == pageId;
    g_scriptContext->setWindowFocus(holds, pageId == focused, ScriptContext::WindowFocusEvents::Silent);
}

// ============================================================================
// Tab
// ============================================================================

/// Scrolls an element with focus into view: in the scroll containers around
/// it, in its page, and the frames it is in in theirs. What is out of view
/// goes to the middle, what is partly in view to the nearer edge.
static void showFocused(int pageId, const DOMElement* element) {
    using Zepra::WebCore::ElementGeometry;
    using Zepra::WebCore::GeometryRect;
    GeometryRect inside;   // the place in the frame `element`, once out of a frame
    bool inFrame = false;
    while (element) {
        PageScope page(pageId);
        if (!page || !g_document || !g_layoutRoot) return;
        Zepra::WebCore::PageGeometry* geometry = geometryOfPage();
        auto place = [&]() -> GeometryRect {
            const ElementGeometry box = geometry->elementGeometry(element, false);
            GeometryRect at = box.bounds();
            if (!inFrame) return at;
            return {at.x + box.borderLeft + inside.x, at.y + box.borderTop + inside.y, inside.width, inside.height};
        };
        if (!geometry->elementGeometry(element, false).hasBox) return;
        // Where to scroll to, from `at`, to show [start, start + size] in a view of a size
        auto shown = [](double at, double start, double size, double view) {
            const bool before = start < 0, after = start + size > view;
            if (before == after) return at;   // in view, or all over it
            if (size > view) return at + start;
            if (start >= view || start + size <= 0) return at + start + size / 2 - view / 2;
            return before ? at + start : at + start + size - view;
        };
        for (const DOMElement* e = Zepra::WebCore::flatTreeParentElement(element); e && e != g_document->documentElement();
             e = Zepra::WebCore::flatTreeParentElement(e)) {
            const ElementGeometry box = geometry->elementGeometry(e, false);
            if (!box.hasBox || !box.scrollContainer || box.rects.empty()) continue;
            const GeometryRect at = place(), &port = box.rects[0];
            const double x = shown(box.scrollLeft, at.x - port.x - box.borderLeft, at.width,
                                   std::max(0.0, port.width - box.borderLeft - box.borderRight));
            const double y = shown(box.scrollTop, at.y - port.y - box.borderTop, at.height,
                                   std::max(0.0, port.height - box.borderTop - box.borderBottom));
            if (x != box.scrollLeft || y != box.scrollTop) geometry->scrollElementTo(e, x, y);
        }
        const GeometryRect at = place();
        const double y = shown(geometry->scrollY(), at.y, at.height, geometry->viewportHeight());
        if (y != geometry->scrollY()) geometry->scrollTo(geometry->scrollX(), y);
        const FramePage* frame = framePage(pageId);
        if (!frame) return;
        inside = place();
        // (what of it the frame shows)
        const double left = std::max(0.0, inside.x), top = std::max(0.0, inside.y);
        inside.width = std::max(0.0, std::min(inside.x + inside.width, geometry->viewportWidth()) - left);
        inside.height = std::max(0.0, std::min(inside.y + inside.height, geometry->viewportHeight()) - top);
        inside.x = left;
        inside.y = top;
        inFrame = true;
        element = frame->element;
        pageId = frame->parent;
    }
}

/// Gives a stop of the Tab key the focus; `element` null: the page itself
/// (a frame with nothing to stop at, whose keys scroll it)
static void focusStop(int pageId, DOMElement* element) {
    auto start = [&]() -> DOMElement*& { return Zepra::WebCore::interactionState().focusStart; };
    {
        PageScope page(pageId);
        if (!page) return;
        start() = element;   // (null again when a listener below removes it)
    }
    moveFocusToPage(pageId);
    {
        PageScope page(pageId);
        if (!page || !g_scriptContext || start() != element) return;
        g_scriptContext->focusFromKeyboard(element);
        if (!element) start() = nullptr;
        DOMElement* focused = g_scriptContext->focusedElement();
        if (element && focused == element && Zepra::WebCore::isTextInput(focused))
            Zepra::WebCore::setFormControlSelection(focused, 0, Zepra::WebCore::formControlValue(focused).size());
        syncPageFocus();
        element = g_scriptContext->focusedElement();
    }
    if (element) {
        showFocused(pageId, element);
    } else if (const FramePage* frame = framePage(pageId)) {
        showFocused(frame->parent, frame->element);
    }
    NXRender::requestFrame();
}

/// Tab, or Shift+Tab: from the element with focus, or where the user last
/// pressed, to the next stop, through the frames, and around the page's end
static void moveFocusByTab(bool backward) {
    namespace WC = Zepra::WebCore;
    int pageId = focusedPageId();
    const DOMNode* from = nullptr;
    {
        PageScope page(pageId);
        if (page && g_document) {
            const auto& state = WC::interactionState();
            from = state.focused ? state.focused : state.focusStart;
            if (from && WC::shadowIncludingRoot(from) != g_document.get()) from = nullptr;
        }
    }
    bool entered = false, wrapped = false;   // `entered`: just came into the frame `pageId`
    for (;;) {
        DOMElement* stop = nullptr;
        {
            PageScope page(pageId);
            if (page && g_document && g_layoutRoot && g_cssEngine) {
                WC::PageGeometry* geometry = geometryOfPage();
                stop = WC::nextFocusStop(*g_document, from, backward, [&](const DOMElement* element) {
                    // (the geometry first: it brings the styles up to date)
                    if (!geometry->elementGeometry(element, false).hasBox) return false;
                    const CSSComputedStyle* style = g_cssEngine->getComputedStyle(const_cast<DOMElement*>(element));
                    return style && style->visibility == Visibility::Visible;
                });
            }
        }
        if (stop && isFrameElement(stop)) {
            const FramePage* inner = frameOfElement(stop);
            if (inner && inner->slot.document) {
                pageId = inner->id;
                from = nullptr;
                entered = true;
            } else {
                from = stop;   // nothing in it
                entered = false;
            }
            continue;
        }
        if (stop || entered) {
            focusStop(pageId, stop);
            return;
        }
        if (const FramePage* frame = framePage(pageId)) {
            from = frame->element;
            pageId = frame->parent;
            continue;
        }
        if (std::exchange(wrapped, true)) return;   // nothing to stop at
        from = nullptr;
    }
}
