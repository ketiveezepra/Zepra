// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#include "user_activation.hpp"

#include <chrono>
#include <limits>
#include <unordered_map>

namespace ZepraBrowser::UA {

namespace {

struct TabActivation {
    double lastMs = -std::numeric_limits<double>::infinity();
    bool consumed = true;     // nothing to use until the first activation
    bool sticky = false;
    RateLimiter navigations{kScriptNavigationLimit, kScriptNavigationWindowMs};
};

std::function<double()>& clock() {
    static std::function<double()> c;
    return c;
}

std::unordered_map<int, TabActivation>& tabs() {
    static std::unordered_map<int, TabActivation> t;
    return t;
}

}  // namespace

void setClock(std::function<double()> now) { clock() = std::move(now); }

double nowMs() {
    if (clock()) return clock()();
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

void notifyActivation(int tabId) {
    TabActivation& t = tabs()[tabId];
    t.lastMs = nowMs();
    t.consumed = false;
    t.sticky = true;
}

void renewActivation(int tabId) {
    const auto it = tabs().find(tabId);
    if (it != tabs().end() && !it->second.consumed) it->second.lastMs = nowMs();
}

bool hasTransientActivation(int tabId) {
    auto it = tabs().find(tabId);
    if (it == tabs().end() || it->second.consumed) return false;
    double age = nowMs() - it->second.lastMs;
    return age >= 0 && age < kTransientMs;
}

bool hasBeenActive(int tabId) {
    auto it = tabs().find(tabId);
    return it != tabs().end() && it->second.sticky;
}

bool consume(int tabId) {
    if (!hasTransientActivation(tabId)) return false;
    tabs()[tabId].consumed = true;
    return true;
}

void resetForNewPage(int tabId) {
    auto it = tabs().find(tabId);
    if (it == tabs().end()) return;
    it->second.lastMs = -std::numeric_limits<double>::infinity();
    it->second.consumed = true;
    it->second.sticky = false;
    // The navigation count stays with the tab: a page that loads another
    // page from script (a redirect loop) is still the same run of navigations
}

void forget(int tabId) { tabs().erase(tabId); }

void clearAll() { tabs().clear(); }

bool allowScriptNavigation(int tabId) { return tabs()[tabId].navigations.allow(nowMs()); }

void RateLimiter::expire(double now) {
    while (!times_.empty() && now - times_.front() >= windowMs_) times_.pop_front();
}

bool RateLimiter::allow(double now) {
    expire(now);
    if (times_.size() >= limit_) return false;
    times_.push_back(now);
    return true;
}

size_t RateLimiter::count(double now) {
    expire(now);
    return times_.size();
}

}  // namespace ZepraBrowser::UA
