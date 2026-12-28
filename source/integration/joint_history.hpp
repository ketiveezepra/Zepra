// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file joint_history.hpp
 * @brief The session history steps made while a tab shows one document: by
 *        that page itself (history.pushState, fragments) and by its frames
 *        (those, and the documents they went to), in the order they were made
 *
 * Pure: it knows pages by id and counts. What each entry is, the browser keeps
 * per page (UI/browser/page_history.hpp). Also what a navigation does to the
 * pages before and after the one shown.
 *
 * @see https://html.spec.whatwg.org/multipage/browsing-the-web.html#session-history-infrastructure
 */

#pragma once

#include "user_data.hpp"

#include <cstddef>
#include <utility>
#include <vector>

namespace ZepraBrowser {

class JointHistory {
public:
    /// A page id and how many of its entries it goes forward (back: negative)
    using Moves = std::vector<std::pair<int, int>>;
    static constexpr size_t kMostSteps = 100;

    /// `page` got a new entry: the steps ahead are gone. With too many, the
    /// oldest goes too: gives the page whose first entry that was, else 0.
    int push(int page);
    /// Whether `delta` steps stay among these (0 does not go anywhere)
    bool canGo(int delta) const;
    /// What `delta` steps mean for each page. Empty when canGo() says no.
    Moves moves(int delta) const;
    /// Makes the steps; gives their moves()
    Moves go(int delta);
    /// The page is gone, and its steps with it
    void forget(int page);
    void clear();

    size_t size() const { return steps_.size(); }
    size_t behind() const { return position_; }                 ///< steps back() can take
    size_t ahead() const { return steps_.size() - position_; }

private:
    std::vector<int> steps_;   ///< whose each is
    size_t position_ = 0;      ///< how many of them are made
};

/// The pages Back and Forward go to from the one a tab shows; the nearest are at the end
struct PagesAround {
    std::vector<UserData::SessionPage> back, forward;
};

/// What a navigation does to them once its page is there. Neither of the two:
/// that page takes the place of the one shown (a reload, location.replace)
struct PageMove {
    bool push = false;   ///< it comes after the one shown, and nothing after it
    int steps = 0;       ///< it is this many pages ahead (back: negative)
};

/// The entries `own` the page shown made (its address changed, but not the
/// document) each become a page: those before and after `own[current]`
PagesAround withOwnEntries(PagesAround pages, const std::vector<UserData::SessionPage>& own, size_t current);
/// The same once `move` led away from `own[current]`
PagesAround afterMove(PagesAround pages, const std::vector<UserData::SessionPage>& own, size_t current, PageMove move);

}  // namespace ZepraBrowser
