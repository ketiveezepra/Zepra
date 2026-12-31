// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file remote_page.cpp
 * @brief The life of a page process as the main thread sees it: start,
 *        document, input, and the end
 */

#include "remote_page.hpp"

#include "input/events.h"
#include "page_address.hpp"
#include "page_state.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <utility>

namespace ZepraBrowser {

namespace PP = Zepra::PageProcess;
using Keep = PageConnection::Keep;
using std::chrono::milliseconds;

namespace {

constexpr double kStartWindowMs = 10000;
constexpr milliseconds kRoomRetry{10};
constexpr milliseconds kExitGrace{100};
constexpr milliseconds kReapRetry{20};

const char* nameOf(PageFailure failure) {
    switch (failure) {
        case PageFailure::None: return "None";
        case PageFailure::Unsupported: return "Unsupported";
        case PageFailure::Launch: return "Launch";
        case PageFailure::NoAnswer: return "NoAnswer";
        case PageFailure::OtherBuild: return "OtherBuild";
        case PageFailure::Sandbox: return "Sandbox";
        case PageFailure::Protocol: return "Protocol";
        case PageFailure::Ended: return "Ended";
        case PageFailure::Stuck: return "Stuck";
    }
    return "";
}

/// A press that counts as the user's doing (HTML: not Escape, not a modifier
/// alone, and not the release of the mouse: a click is one)
bool activates(const PP::InputEvent& event) {
    if (event.kind == PP::InputKind::Down) return true;
    if (event.kind != PP::InputKind::Key || event.repeat) return false;   // (a key that is held is one press)
    switch (static_cast<NXRender::KeyCode>(event.key)) {
        case NXRender::KeyCode::Escape:
        case NXRender::KeyCode::Shift:
        case NXRender::KeyCode::Ctrl:
        case NXRender::KeyCode::Alt:
        case NXRender::KeyCode::Meta:
        case NXRender::KeyCode::CapsLock:
        case NXRender::KeyCode::NumLock:
        case NXRender::KeyCode::ScrollLock: return false;
        default: return true;
    }
}

} // namespace

bool siteIsolationAsked() {
    static const bool asked = [] {
        const char* value = std::getenv("ZEPRA_SITE_ISOLATION");
        return value && std::string(value) == "1";
    }();
    return asked;
}

// ---------------------------------------------------------------------------
// One page
// ---------------------------------------------------------------------------

RemotePage::State::State(std::shared_ptr<PageHost::Shared> shared, int tab)
    : host(std::move(shared)), tabId(tab), picture(host->wiring) {
    host->pages.insert(this);
}

RemotePage::State::~State() {
    end();
    host->pages.erase(this);
}

void RemotePage::State::end() {
    if (connection) connection->close();
    connection.reset();
    asked.clear();
    host->collect(*this);
}

void RemotePage::State::fail(PageFailure why, const std::string& reason) {
    if (!works()) return;
    failure = why;
    detail = reason;
    std::cerr << "[Isolation] page process " + std::to_string(process.pid()) + " tab " + std::to_string(tabId) +
                     " failed: " + nameOf(why) + ": " + reason + "\n";
    end();
    newestKey.reset();
    held.reset();
    host->wiring->wake(true);
}

void RemotePage::State::tick() {
    if (!connection || leaving) return;
    const auto now = Clock::now();
    const PageConnection::Status status = connection->status();
    if (status.failure != PageFailure::None) return fail(status.failure, status.detail);
    if (!status.ready) {
        const auto until = started + host->wiring->limits.ready;
        if (now >= until) return fail(PageFailure::NoAnswer, "not ready in time");
        return host->queues->wakeMainAt(until);
    }
    if (!ready) becameReady();
    if (const auto since = connection->stuckSince()) {
        const auto until = *since + host->wiring->limits.stuck;
        if (now >= until) return fail(PageFailure::Stuck, "it does not read its messages");
        host->queues->wakeMainAt(until);
    }
    if (newestKey && now < keyEnd()) host->queues->wakeMainAt(keyEnd());
    if (!front && now < nextLook && (connection->hasNews() || !asked.empty())) host->queues->wakeMainAt(nextLook);
    sendMove();
    if (!picture.giveBuffers(*connection)) host->queues->wakeMainAt(now + kRoomRetry);
    if (const auto until = picture.adoptedUntil()) {
        if (now < *until) {
            host->queues->wakeMainAt(*until);
        } else {
            picture.endAdoption();
            host->wiring->wake(true);
        }
    }
}

void RemotePage::State::becameReady() {
    ready = true;
    std::cerr << "[Isolation] page process " + std::to_string(process.pid()) + " tab " + std::to_string(tabId) +
                     " ready, " + connection->status().detail + "\n";
    if (environment) connection->send(*environment, Keep::Newest);
    if (view) connection->send(*view, Keep::Newest);
    if (visibility) connection->send(*visibility, Keep::Newest);
    sendCommit();
}

void RemotePage::State::sendCommit() {
    if (!ready || !commit) return;
    connection->send(*commit);
    commit.reset();
    if (entry) connection->sendEntry(*entry);
    entry.reset();
}

void RemotePage::State::sendMove() {
    if (move) connection->send(*move, Keep::IfRoom);
    move.reset();
}

RemotePage::RemotePage(std::unique_ptr<State> state) : state_(std::move(state)) {}
RemotePage::~RemotePage() = default;

int RemotePage::tabId() const { return state_->tabId; }
PageFailure RemotePage::failure() const { return state_->failure; }
const std::string& RemotePage::failureDetail() const { return state_->detail; }
bool RemotePage::committed() const { return state_->committed; }

std::string RemotePage::failureText() const {
    switch (state_->failure) {
        case PageFailure::None: return {};
        case PageFailure::Unsupported: return "Pages in their own process are not available on this system.";
        case PageFailure::Launch:
        case PageFailure::NoAnswer:
        case PageFailure::Sandbox:
            return "Zepra could not start the protected process for this site, so it did not load the page.";
        case PageFailure::OtherBuild: return "Zepra was updated while it was running. Restart it to go on.";
        case PageFailure::Protocol: return "Zepra stopped this page because it sent something it should not.";
        case PageFailure::Ended: return "The process that showed this page ended.";
        case PageFailure::Stuck: return "Zepra stopped this page because it did not answer any more.";
    }
    return {};
}

Broker::FrameToken RemotePage::token() const {
    return state_->connection ? state_->connection->tokenOf(PP::kTabDocument) : Broker::FrameToken();
}

bool RemotePage::commit(RemoteDocument document) {
    State& page = *state_;
    const std::optional<std::string> url = browserUrl(document.head.url);
    if (!page.works() || page.committed || !url || !Security::isHttpScheme(*url)) return false;
    PP::Commit& head = document.head;
    head.url = *url;
    head.doc = PP::kTabDocument;
    head.bodySize = document.body.size();
    head.packCssSize = document.packCss.size();
    const auto keep = [&page](std::string& bytes, uint32_t& id) {
        id = bytes.empty() ? 0 : page.connection->keepBody(std::make_shared<const std::string>(std::move(bytes)));
        return id != 0 || bytes.empty();
    };
    if (!keep(document.body, head.bodyId) || !keep(document.packCss, head.packCssId) || PP::encode(head).empty()) return false;

    FramePolicy::ContentPolicies policies;
    for (const std::string& text : head.policies) policies.push_back(FramePolicy::parsePolicy(text));
    Broker::FrameRecord record = Broker::FrameRecord::forDocument(page.tabId, page.tabId, *url, losesOrigin(policies), *url);
    record.framePolicies = std::move(policies);
    if (!page.connection->begin(std::move(record))) return false;
    page.committed = true;
    UA::resetForNewPage(page.tabId);
    page.commit = std::move(head);
    page.sendCommit();
    return true;
}

void RemotePage::resize(const PP::ResizeView& view) {
    State& page = *state_;
    if (page.view == view || !page.works()) return;
    page.view = view;
    const auto pixels = [&view](uint32_t side) {
        return static_cast<uint32_t>(std::clamp(std::lround(double(side) * view.scale), 1L, long{PP::kMostSurfaceSide}));
    };
    page.picture.want(pixels(view.width), pixels(view.height));
    if (!page.ready) return;
    page.connection->send(view, Keep::Newest);
    page.tick();
}

void RemotePage::environment(const PP::Environment& environment) {
    State& page = *state_;
    if (page.environment == environment || !page.works()) return;
    page.environment = environment;
    if (page.ready) page.connection->send(environment, Keep::Newest);
}

void RemotePage::show(const PP::Visibility& visibility, bool front) {
    State& page = *state_;
    if (front && !page.front) {
        // What it asked for behind is judged as such
        page.nextLook = {};
        page.behind = page.takeNews();
        page.host->queues->wakeMain(true);
    }
    page.front = front;
    if (page.connection) page.connection->setFront(front);
    page.focused = visibility.windowFocused && visibility.pageFocused;
    if (!front || !page.focused) {
        page.newestKey.reset();
        page.copyUntil.reset();
    }
    if (page.visibility == visibility || !page.works()) return;
    page.visibility = visibility;
    if (page.ready) page.connection->send(visibility, Keep::Newest);
}

void RemotePage::input(PP::InputEvent event) {
    State& page = *state_;
    if (!page.ready || !page.committed || !page.works()) return;
    event.sequence = ++page.sequence;
    if (event.kind == PP::InputKind::Move) {
        if (!page.move) page.host->queues->wakeMain(false);
        page.move = std::move(event);
        return;
    }
    page.sendMove();
    if (activates(event)) UA::notifyActivation(page.tabId);
    if (event.kind == PP::InputKind::Up) UA::renewActivation(page.tabId);   // (a link that was held)
    if (event.kind == PP::InputKind::Key) {
        const auto now = State::Clock::now();
        const bool again = page.newestKey && page.newestKey->event.key == event.key &&
                           page.newestKey->event.modifiers == event.modifiers;
        page.newestKey = {event, now, again ? page.newestKey->since : now};
        page.host->queues->wakeMainAt(page.keyEnd());
        if (copies(event)) page.openCopy();
    }
    page.connection->send(event, event.kind == PP::InputKind::Wheel || event.repeat ? Keep::IfRoom : Keep::Always);
}

void RemotePage::edit(PP::EditCommand command) {
    State& page = *state_;
    if (!page.ready || !page.committed || !page.works()) return;
    if (command.kind == PP::EditKind::Copy || command.kind == PP::EditKind::Cut) page.openCopy();
    if (command.text.size() > PP::kMostPaste) {
        command.text = PP::fitText(command.text, PP::kMostPaste);
        page.connection->note("Only the first part of the pasted text was used: it is too long.");
    }
    page.sendMove();
    page.connection->send(command);
}

void RemotePage::showEntry(const std::string& address, std::shared_ptr<const std::string> state, bool manualScroll,
                           float scrollY, uint32_t historyLength) {
    State& page = *state_;
    const std::optional<std::string> url = browserUrl(address);
    if (!page.works() || !page.committed || !url || !page.host->wiring->frames->setDocumentUrl(token(), *url)) return;
    PP::ShowEntry entry;
    entry.url = *url;
    if (state && !state->empty() && (entry.stateId = page.connection->keepBody(state)) != 0) {
        entry.hasState = true;
        entry.stateSize = state->size();
    }
    entry.manualScroll = manualScroll;
    entry.scrollY = scrollY;
    entry.historyLength = historyLength;
    if (page.ready) return page.connection->sendEntry(entry);
    if (page.entry && page.entry->stateId != 0) page.connection->dropBody(page.entry->stateId);
    page.entry = std::move(entry);
}

std::vector<PageNews> RemotePage::takeNews() { return state_->takeNews(); }

const PageLook& RemotePage::look() {
    if (state_->connection && state_->front) state_->look = state_->connection->look();
    return state_->look;
}

void RemotePage::adoptPicture(RemotePage& before) {
    const auto until = State::Clock::now() + state_->host->wiring->limits.oldPicture;
    state_->picture.adopt(before.state_->picture, until);
    state_->host->queues->wakeMainAt(until);
}

uint32_t RemotePage::picture(int* width, int* height) {
    if (state_->connection) state_->picture.update(*state_->connection);
    return state_->picture.texture(width, height);
}

bool RemotePage::hasPainted() const {
    if (state_->connection) state_->picture.update(*state_->connection);
    return state_->picture.painted();
}

// ---------------------------------------------------------------------------
// All of them
// ---------------------------------------------------------------------------

PageHost::Shared::Shared(PageHostWiring given)
    : wiring(std::make_shared<const PageHostWiring>(std::move(given))),
      queues(std::make_shared<PageQueues>(wiring->wake)),
      memory(std::make_shared<PageMemory>(wiring->limits.allBytes)),
      io(std::make_unique<PageIo>(queues)) {}

void PageHost::Shared::collect(RemotePage::State& page) {
    if (!page.process.open()) return;
    const bool itself = page.failure == PageFailure::Ended;
    if (!itself) page.process.kill();
    ended.push_back({std::move(page.process), page.tabId, PageQueues::Clock::now() + (itself ? kExitGrace : milliseconds(0)), !itself});
    queues->wakeMain(false);
}

bool PageHost::Shared::mayStartPage(int tabId) {
    return starts.try_emplace(tabId, wiring->limits.pageStarts, kStartWindowMs).first->second.allow(UA::nowMs());
}

std::shared_ptr<const std::string> PageHost::Shared::keepState(int tabId, PageUpload& state) {
    auto& kept = states[tabId];
    size_t bytes = state.size();
    std::erase_if(kept, [&bytes](const auto& weak) {
        const auto other = weak.lock();
        if (other) bytes += other->size();
        return !other;
    });
    if (bytes > wiring->limits.stateBytes) return nullptr;
    auto whole = std::make_shared<const std::string>(state.join());
    kept.push_back(whole);
    return whole;
}

PageHost::PageHost(PageHostWiring wiring) : shared_(std::make_shared<Shared>(std::move(wiring))) {}

PageHost::~PageHost() {
    shared_->leaving.clear();
    shared_->ended.clear();
    shared_->io.reset();
    // Documents that the io thread let go of are still to be revoked
    while (shared_->queues->runMain(std::chrono::seconds(1))) {}
    shared_->queues->stop();
}

std::unique_ptr<RemotePage> PageHost::start(int tabId) {
    auto state = std::make_unique<RemotePage::State>(shared_, tabId);
    PageEnds ends;
    shared_->wiring->launch(ends);
    if (!ends.error.empty() || !ends.process.open()) {
        state->fail(PageFailure::Launch, ends.error);
    } else {
        state->connection = std::make_shared<PageConnection>(shared_->wiring, shared_->queues, shared_->memory, tabId, ends);
        state->process = std::move(ends.process);
        state->connection->send(PP::Hello{PP::buildId()});
        shared_->io->add(state->connection);
        shared_->queues->wakeMainAt(state->started + shared_->wiring->limits.ready);
    }
    return std::unique_ptr<RemotePage>(new RemotePage(std::move(state)));
}

void PageHost::leave(std::unique_ptr<RemotePage> page) {
    if (!page) return;
    RemotePage::State& state = *page->state_;
    if (!state.ready || !state.committed || !state.works()) return;
    PP::Visibility hidden;
    state.leaving = true;
    state.connection->leave();
    state.connection->send(hidden, Keep::Newest);
    state.connection->sendUnload();
    const auto until = PageQueues::Clock::now() + shared_->wiring->limits.leaving;
    shared_->leaving.push_back({std::move(page->state_), until});
    shared_->queues->wakeMainAt(until);
}

void PageHost::runMainThreadCalls() {
    Shared& shared = *shared_;
    if (shared.queues->runMain(kMainTime)) shared.queues->wakeMain(false);
    const auto now = PageQueues::Clock::now();

    std::erase_if(shared.leaving, [now](const Shared::Leaving& leaving) {
        const auto& connection = leaving.page->connection;
        return now >= leaving.until || !connection || connection->closed();
    });
    for (const Shared::Leaving& leaving : shared.leaving) shared.queues->wakeMainAt(leaving.until);
    for (RemotePage::State* page : shared.pages) page->tick();

    std::erase_if(shared.ended, [now](Shared::Ended& ended) {
        if (const auto status = ended.process.tryReap()) {
            // (what we killed ourselves has its line already)
            if (!ended.killed && status->known)
                std::cerr << "[Isolation] page process " + std::to_string(ended.process.pid()) + " tab " +
                                 std::to_string(ended.tabId) + (status->signaled ? " ended by signal " : " ended with code ") +
                                 std::to_string(status->code) + "\n";
            return true;
        }
        if (!ended.killed && now >= ended.killAt) {
            ended.process.kill();
            ended.killed = true;
        }
        return false;
    });
    if (!shared.ended.empty()) shared.queues->wakeMainAt(now + kReapRetry);
}

void PageHost::setLocked(bool locked) { shared_->locked = locked; }
bool PageHost::mayStartPage(int tabId) { return shared_->mayStartPage(tabId); }

void PageHost::forgetTab(int tabId) {
    shared_->starts.erase(tabId);
    shared_->states.erase(tabId);
}

} // namespace ZepraBrowser
