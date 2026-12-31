// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file remote_page_news.cpp
 * @brief What a page wants from the browser, judged: whose doing it was is
 *        what the browser saw itself, never what the page says
 */

#include "input/events.h"
#include "page_state.hpp"

#include <utility>

namespace ZepraBrowser {

namespace PP = Zepra::PageProcess;

bool copies(const PP::InputEvent& event) {
    const auto key = static_cast<NXRender::KeyCode>(event.key);
    return event.kind == PP::InputKind::Key && (event.modifiers & (PP::kCtrl | PP::kMeta)) != 0 &&
           (key == NXRender::KeyCode::C || key == NXRender::KeyCode::X || key == NXRender::KeyCode::Insert);
}

bool pastes(const PP::InputEvent& event) {
    const auto key = static_cast<NXRender::KeyCode>(event.key);
    return (key == NXRender::KeyCode::V && (event.modifiers & (PP::kCtrl | PP::kMeta)) != 0) ||
           (key == NXRender::KeyCode::Insert && (event.modifiers & PP::kShift) != 0);
}

void RemotePage::State::openCopy() { copyUntil = Clock::now() + host->wiring->limits.copyAnswer; }

std::vector<PageNews> RemotePage::State::takeNews() {
    std::vector<PageNews> news = std::exchange(behind, {});
    if (!connection) return news;
    if (!front) {
        const auto now = Clock::now();
        if (now < nextLook) return news;   // (tick() has a wake for it)
        nextLook = now + kBehind;
    }
    connection->newsTaken();
    takeLook();
    if (front && held) {
        auto waited = std::move(*held);
        held.reset();
        if (auto got = std::visit([this](auto& asked) { return judge(std::move(asked)); }, waited)) news.push_back(std::move(*got));
    }
    if (asked.empty())
        for (PageConnection::Asked& one : connection->takeAsked()) asked.push_back(std::move(one));
    for (const auto end = Clock::now() + kMainTime; !asked.empty();) {
        PageConnection::Asked next = std::move(asked.front());
        asked.pop_front();
        if (auto got = std::visit([this](auto& one) { return judge(std::move(one)); }, next)) news.push_back(std::move(*got));
        if (!asked.empty() && Clock::now() >= end) {
            if (front) host->queues->wakeMain(true);
            else host->queues->wakeMainAt(nextLook);
            return news;
        }
    }
    if (const auto answer = connection->takeKeyAnswer())
        if (auto got = answeredKey(*answer)) news.push_back(std::move(*got));
    if (auto got = unansweredKey()) news.push_back(std::move(*got));
    return news;
}

void RemotePage::State::takeLook() {
    PageLook now = connection->look();
    // (for a page in front the io thread asked for a frame)
    const bool inStrip = now.title != look.title || now.loading != look.loading;
    look = std::move(now);
    if (inStrip && !front) host->wiring->wake(true);
}

std::optional<PageNews> RemotePage::State::judge(PageConnection::Navigation asked) {
    if (host->locked) return std::nullopt;
    PageNavigation& what = asked.what;
    const bool here = what.where == PP::NavigateWhere::Here;
    if (!front) {
        if (here) held = std::move(asked);
        return std::nullopt;
    }
    const auto from = host->wiring->frames->lookup(connection->tokenOf(asked.fromDoc));
    if (!from) return std::nullopt;
    what.initiator = from->initiatorUrl();
    if (what.where != PP::NavigateWhere::OtherApp &&
        !Security::pageMayLoad(what.initiator, what.url, Security::RequestKind::Navigation)) {
        connection->note("Not allowed to open " + PP::fitText(what.url, 300));
        return std::nullopt;
    }
    what.byUser = UA::consume(tabId);
    if (!what.byUser) {
        if (what.where == PP::NavigateWhere::OtherApp) {
            connection->note("Only a click or a key press may open another application.");
            return std::nullopt;
        }
        if (!here) return PagePopupBlocked{what.url};
        if (!host->mayStartPage(tabId)) {
            connection->note("The page goes to other pages too often: it stays here.");
            return std::nullopt;
        }
    }
    what.body = asked.body->join();
    return std::move(what);
}

std::optional<PageNews> RemotePage::State::judge(PageConnection::History asked) {
    PageHistoryEntry& entry = asked.entry;
    if (asked.state && !(entry.state = host->keepState(tabId, *asked.state)))
        connection->note("history.state is not kept: this tab has too much of it.");
    return std::move(entry);
}

std::optional<PageNews> RemotePage::State::judge(PageTraversal asked) {
    if (host->locked) return std::nullopt;
    if (!front) {
        held = asked;
        return std::nullopt;
    }
    asked.byUser = UA::consume(tabId);
    return asked;
}

std::optional<PageNews> RemotePage::State::judge(PageConnection::Copy copy) {
    const bool asked = copyUntil && Clock::now() <= *copyUntil;
    if (!asked || !front || host->locked) return std::nullopt;
    copyUntil.reset();
    // (repaired it may be longer)
    return PageCopy{PP::fitText(copy.text->join(), PP::kMostUpload)};
}

std::optional<PageNews> RemotePage::State::answeredKey(PageConnection::KeyAnswer answer) {
    if (!newestKey) return std::nullopt;
    if (newestKey->event.sequence != answer.sequence) {   // it had an older one: it does answer
        newestKey->since = newestKey->at;
        return std::nullopt;
    }
    if (!answer.used && Clock::now() - newestKey->at > host->wiring->limits.keyAnswer) return std::nullopt;   // as none
    const PP::InputEvent event = std::move(newestKey->event);
    newestKey.reset();
    // Pasting is done when the key is pressed. Here the page would decide when
    // it gets the clipboard.
    if (answer.used || !front || host->locked || pastes(event)) return std::nullopt;
    return PageKey{event};
}

RemotePage::State::Clock::time_point RemotePage::State::keyEnd() const {
    return newestKey->since + host->wiring->limits.keyAnswer;
}

std::optional<PageNews> RemotePage::State::unansweredKey() {
    if (!newestKey || Clock::now() < keyEnd()) return std::nullopt;
    const PP::InputEvent event = std::move(newestKey->event);
    newestKey.reset();
    // Nothing of the clipboard: what the page would copy is not known, and it is late to paste
    if (!front || host->locked || pastes(event) || copies(event)) return std::nullopt;
    return PageKey{event, true};
}

} // namespace ZepraBrowser
