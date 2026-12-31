// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_state.hpp
 * @brief The insides of RemotePage and PageHost. Main thread only.
 */

#pragma once

#include "page_connection.hpp"
#include "page_picture.hpp"
#include "user_activation.hpp"

#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <variant>
#include <vector>

namespace ZepraBrowser {

/// The main thread does no more for pages in one go
constexpr std::chrono::milliseconds kMainTime{4};
/// How often a tab behind is looked at, however much its page says
constexpr std::chrono::milliseconds kBehind{500};

/// Keys of the clipboard (page_state.hpp's two files need them)
bool copies(const Zepra::PageProcess::InputEvent& event);
bool pastes(const Zepra::PageProcess::InputEvent& event);

struct RemotePage::State {
    using Clock = PageQueues::Clock;

    State(std::shared_ptr<PageHost::Shared> host, int tab);
    ~State();

    /// Time limits, and what waited for the process or for room
    void tick();
    /// Ends the page and its process
    void fail(PageFailure why, const std::string& detail);
    /// Without its connection nothing is left of the page but its picture
    void end();
    bool works() const { return failure == PageFailure::None; }
    bool talks() const { return works() && connection && connection->status().ready; }

    void becameReady();
    void sendCommit();
    void sendMove();

    // remote_page_news.cpp
    std::vector<PageNews> takeNews();
    void takeLook();
    /// Nothing: refused, blocked or kept for later
    std::optional<PageNews> judge(PageConnection::Navigation asked);
    std::optional<PageNews> judge(PageConnection::History asked);
    std::optional<PageNews> judge(PageTraversal asked);
    std::optional<PageNews> judge(PageConnection::Copy copy);
    std::optional<PageNews> judge(Zepra::PageProcess::ConsoleLine line) { return line; }
    std::optional<PageNews> answeredKey(PageConnection::KeyAnswer answer);
    /// The page has had its time for the newest key
    std::optional<PageNews> unansweredKey();
    /// When that is
    Clock::time_point keyEnd() const;
    void openCopy();

    const std::shared_ptr<PageHost::Shared> host;
    const int tabId;
    const Clock::time_point started = Clock::now();
    std::shared_ptr<PageConnection> connection;
    Zepra::Ipc::ChildProcess process;
    PageFailure failure = PageFailure::None;
    std::string detail;
    PageLook look;
    PagePicture picture;

    bool ready = false;       // becameReady() is over
    bool committed = false;
    bool leaving = false;     // PageHost::leave() has it; its end is no failure
    bool front = false;
    bool focused = false;
    std::optional<Zepra::PageProcess::Commit> commit;   // until it is sent
    std::optional<Zepra::PageProcess::ShowEntry> entry;
    std::optional<Zepra::PageProcess::Environment> environment;
    std::optional<Zepra::PageProcess::ResizeView> view;
    std::optional<Zepra::PageProcess::Visibility> visibility;

    uint64_t sequence = 0;
    std::optional<Zepra::PageProcess::InputEvent> move;
    struct Key {
        Zepra::PageProcess::InputEvent event;
        Clock::time_point at;
        Clock::time_point since;   // of the first of its kind that the page left without an answer
    };
    std::optional<Key> newestKey;                 // only while the page may still give it back
    std::optional<Clock::time_point> copyUntil;
    std::deque<PageConnection::Asked> asked;      // still to be judged
    Clock::time_point nextLook{};                 // at a tab behind
    std::vector<PageNews> behind;                 // from its last moment behind
    /// What the page wants the tab to do, for when the tab is in front again
    std::optional<std::variant<PageConnection::Navigation, PageTraversal>> held;
};

struct PageHost::Shared {
    explicit Shared(PageHostWiring given);

    /// The process is killed, and collected once it has ended
    void collect(RemotePage::State& page);
    bool mayStartPage(int tabId);
    /// The state for the tab to keep; null: it has too much of them
    std::shared_ptr<const std::string> keepState(int tabId, PageUpload& state);

    const std::shared_ptr<const PageHostWiring> wiring;
    const std::shared_ptr<PageQueues> queues;
    const std::shared_ptr<PageMemory> memory;   // of all processes
    std::unique_ptr<PageIo> io;
    std::unordered_set<RemotePage::State*> pages;
    struct Leaving {
        std::unique_ptr<RemotePage::State> page;
        PageQueues::Clock::time_point until;
    };
    std::vector<Leaving> leaving;
    struct Ended {
        Zepra::Ipc::ChildProcess process;
        int tabId;
        PageQueues::Clock::time_point killAt;   // later for one that ended itself: its exit code tells more
        bool killed;
    };
    std::vector<Ended> ended;
    std::map<int, UA::RateLimiter> starts;
    std::map<int, std::vector<std::weak_ptr<const std::string>>> states;   // of history entries, by tab
    bool locked = false;
};

} // namespace ZepraBrowser
