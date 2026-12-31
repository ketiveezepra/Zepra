// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

// User activation (HTML "transient" and "sticky" activation), per tab.
//
// A trusted press, key or pointer release on a tab's page activates it. For
// kTransientMs afterwards the page may do things that need a user gesture
// (open a pop-up, start a download); opening a pop-up uses the activation up
// (consume), so one click opens one window. Sticky activation ("the user has
// interacted with this page") lasts until the tab shows another page.
//
// Also here: RateLimiter, a sliding-window counter for script navigations.
// No window, DOM or network code: the browser glue calls these, and the
// clock can be replaced for tests.

#include <cstddef>
#include <deque>
#include <functional>

namespace ZepraBrowser::UA {

/// How long one activation lasts, in milliseconds
inline constexpr double kTransientMs = 1000.0;

/// The clock, in milliseconds (steady); tests set their own. Null restores the default.
void setClock(std::function<double()> nowMs);
double nowMs();

/// A trusted mousedown, keydown (not a bare modifier or Escape) or pointerup
/// on the tab's page
void notifyActivation(int tabId);
/// The release of a press: its activation lasts from now on, unless it was used
void renewActivation(int tabId);
/// Activated within the last kTransientMs and not consumed since
bool hasTransientActivation(int tabId);
/// The page was activated at some point since it was shown
bool hasBeenActive(int tabId);
/// Uses the transient activation up; true when there was one
bool consume(int tabId);
/// The tab shows a new page: no activation of either kind
void resetForNewPage(int tabId);
/// The tab is gone
void forget(int tabId);
/// Every tab forgotten (tests)
void clearAll();

/// At most `limit` events in any `windowMs`; older ones fall out
class RateLimiter {
public:
    RateLimiter(size_t limit, double windowMs) : limit_(limit), windowMs_(windowMs) {}
    /// Records an event at `now` when it is within the limit; false (nothing recorded) when it is not
    bool allow(double now);
    size_t count(double now);
    void reset() { times_.clear(); }

private:
    void expire(double now);
    size_t limit_;
    double windowMs_;
    std::deque<double> times_;
};

/// Script navigations a page may make: 200 in 10 s (as Chromium allows)
inline constexpr size_t kScriptNavigationLimit = 200;
inline constexpr double kScriptNavigationWindowMs = 10000.0;

/// Whether the tab's page may navigate from script now (and counts it).
/// A page over the limit is refused until older navigations fall out of the window.
bool allowScriptNavigation(int tabId);

}  // namespace ZepraBrowser::UA
