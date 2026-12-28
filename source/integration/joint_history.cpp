// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file joint_history.cpp
 * @brief The joint session history of a tab's page and its frames
 */

#include "joint_history.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <utility>
#include <vector>

namespace ZepraBrowser {

int JointHistory::push(int page) {
    steps_.resize(position_);
    steps_.push_back(page);
    position_ = steps_.size();
    if (steps_.size() <= kMostSteps) return 0;
    const int oldest = steps_.front();
    steps_.erase(steps_.begin());
    --position_;
    return oldest;
}

bool JointHistory::canGo(int delta) const {
    const long long target = static_cast<long long>(position_) + delta;
    return delta != 0 && target >= 0 && target <= static_cast<long long>(steps_.size());
}

JointHistory::Moves JointHistory::moves(int delta) const {
    Moves net;
    if (!canGo(delta)) return net;
    const int direction = delta < 0 ? -1 : 1;
    size_t at = position_;
    for (int left = delta; left != 0; left -= direction) {
        const int page = steps_[direction < 0 ? at - 1 : at];
        at = direction < 0 ? at - 1 : at + 1;
        auto known = std::find_if(net.begin(), net.end(), [page](const auto& move) { return move.first == page; });
        if (known == net.end()) net.emplace_back(page, direction);
        else known->second += direction;
    }
    return net;
}

JointHistory::Moves JointHistory::go(int delta) {
    Moves net = moves(delta);
    if (!net.empty()) position_ = static_cast<size_t>(static_cast<long long>(position_) + delta);
    return net;
}

void JointHistory::forget(int page) {
    const auto made = steps_.begin() + static_cast<std::ptrdiff_t>(position_);
    position_ -= static_cast<size_t>(std::count(steps_.begin(), made, page));
    steps_.erase(std::remove(steps_.begin(), steps_.end(), page), steps_.end());
}

void JointHistory::clear() {
    steps_.clear();
    position_ = 0;
}

namespace {

/// The farthest ones go when there are too many
void trim(std::vector<UserData::SessionPage>& pages) {
    constexpr size_t kMostPages = 100;
    if (pages.size() > kMostPages) pages.erase(pages.begin(), pages.end() - static_cast<std::ptrdiff_t>(kMostPages));
}

void addOwnEntries(PagesAround& pages, const std::vector<UserData::SessionPage>& own, size_t current) {
    for (size_t i = 0; i < current && i < own.size(); ++i) pages.back.push_back(own[i]);
    for (size_t i = own.size(); i > current + 1; --i) pages.forward.push_back(own[i - 1]);
}

}  // namespace

PagesAround withOwnEntries(PagesAround pages, const std::vector<UserData::SessionPage>& own, size_t current) {
    addOwnEntries(pages, own, current);
    trim(pages.back);
    trim(pages.forward);
    return pages;
}

PagesAround afterMove(PagesAround pages, const std::vector<UserData::SessionPage>& own, size_t current, PageMove move) {
    const bool back = move.steps < 0;
    // How far the target is from the near end once the page's own entries are there too
    const size_t others = back ? pages.back.size() : pages.forward.size();
    const size_t steps = static_cast<size_t>(std::abs(static_cast<long long>(move.steps)));
    addOwnEntries(pages, own, current);
    const bool known = current < own.size() && !own[current].url.empty();
    if (move.push) {
        if (known) pages.back.push_back(own[current]);
        pages.forward.clear();
    } else if (steps > 0 && steps <= others) {
        auto& there = back ? pages.back : pages.forward;
        auto& behind = back ? pages.forward : pages.back;
        const size_t ownThere = back ? current : own.size() - std::min(own.size(), current + 1);
        if (known) behind.push_back(own[current]);
        for (size_t left = ownThere + steps; left > 1 && there.size() > 1; --left) {
            behind.push_back(std::move(there.back()));
            there.pop_back();
        }
        if (!there.empty()) there.pop_back();   // the target: it is the page shown now
    }
    trim(pages.back);
    trim(pages.forward);
    return pages;
}

}  // namespace ZepraBrowser
