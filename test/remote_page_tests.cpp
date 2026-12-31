// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * remote_page_tests.cpp - the browser's side of a page process
 * (source/integration/remote_page and what is behind it). The test plays the
 * page: it holds the other ends of the two pipes and sends what a healthy one
 * would, and what a hostile one might. The process itself only sleeps.
 */

#include <gtest/gtest.h>

#include "cookie_manager.hpp"
#include "fetch_pool.hpp"
#include "input/events.h"
#include "page_address.hpp"
#include "page_ends.hpp"
#include "page_messages.hpp"
#include "remote_page.hpp"
#include "rpc.hpp"
#include "scripting/page_url.hpp"
#include "shared_memory.hpp"
#include "user_activation.hpp"

#include <unistd.h>

#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <thread>

// webcore takes these from the browser
int g_width = 1280;
int g_height = 800;

using namespace ZepraBrowser;
using namespace std::chrono_literals;
namespace PP = Zepra::PageProcess;
namespace Ipc = Zepra::Ipc;
using Broker::FrameRecord;
using Broker::FrameToken;
using Ipc::MessageType;
using Ipc::RpcStatus;
using PP::InputKind;
using PP::NavigateWhere;
using Clock = std::chrono::steady_clock;

namespace {

const std::string kUrl = "https://a.test/dir/page.html";

/// The other ends of one process's pipes
struct Child {
    std::unique_ptr<Ipc::Channel> events, rpc;
    Ipc::UniqueFd output;
    pid_t pid = 0;
    std::vector<Ipc::Message> got;   // events
    std::map<uint64_t, std::pair<RpcStatus, std::vector<uint8_t>>> answers;
    uint64_t nextCall = 1;

    void read() {
        Ipc::Message message;
        while (events->receive(message) == Ipc::ReceiveResult::Message) got.push_back(std::move(message));
        while (rpc->receive(message) == Ipc::ReceiveResult::Message) {
            uint64_t id = 0;
            for (int i = 0; i < 8; ++i) id |= uint64_t{message.payload[i]} << (8 * i);
            EXPECT_FALSE(answers.count(id)) << "two answers";
            answers[id] = {static_cast<RpcStatus>(message.payload[8]), {message.payload.begin() + 9, message.payload.end()}};
        }
    }
    template <class T> void send(const T& message) {
        const auto payload = PP::encode(message);
        ASSERT_FALSE(payload.empty());
        events->sendWaiting(T::kType, payload, 5s);
    }
    uint64_t callRaw(MessageType type, const std::vector<uint8_t>& body) {
        const uint64_t id = nextCall++;
        std::vector<uint8_t> payload;
        for (int i = 0; i < 8; ++i) payload.push_back(static_cast<uint8_t>(id >> (8 * i)));
        payload.insert(payload.end(), body.begin(), body.end());
        rpc->sendWaiting(type, payload, 5s);
        return id;
    }
    template <class T> uint64_t call(const T& message) { return callRaw(T::kType, PP::encode(message)); }
    /// The events of one type so far
    template <class T> std::vector<T> all() {
        read();
        std::vector<T> out;
        for (const auto& message : got) {
            T one;
            if (message.type == T::kType && PP::decode(message.payload, one)) out.push_back(one);
        }
        return out;
    }
};

/// Holds the pool's jobs until it is opened
class Gate {
public:
    void pass() {
        std::unique_lock lock(mutex_);
        ++inside;
        opened_.wait(lock, [this] { return open_; });
    }
    void open() {
        std::lock_guard lock(mutex_);
        open_ = true;
        opened_.notify_all();
    }
    std::atomic<int> inside{0};

private:
    std::mutex mutex_;
    std::condition_variable opened_;
    bool open_ = false;
};

class RemotePageTest : public ::testing::Test {
protected:
    RemotePageTest() : storage(frames), cookies(frames, jar) {
        UA::clearAll();
        frames.onRevoked([this](FrameToken) {
            ++revoked;
            if (std::this_thread::get_id() != main) revokedElsewhere = true;
        });
        wiring.fetch = [this](FrameToken token, const Broker::PageRequest& request, int pageId, std::string* reason) {
            return fetch(token, request, pageId, reason);
        };
        wiring.document = [this](const FrameRecord& asker, FrameToken, int pageId, const Broker::DocumentRequest& request,
                                 const std::function<bool()>& wanted) {
            {
                std::lock_guard lock(mutex);
                documentAsks.push_back(request);
                askers.push_back(asker);
                framePages.push_back(pageId);
            }
            return document(request, wanted);
        };
        wiring.post = [this](PagePool pool, const std::string& host, uint8_t priority, std::function<void()> job) {
            (pool == PagePool::Fetch ? fetchPool : framePool)->post(host, static_cast<FetchPool::Priority>(priority), std::move(job));
        };
        wiring.wake = [this](bool frame) { frame ? ++frameWakes : ++wakes; };
        wiring.print = [this](const std::string& text) {
            std::lock_guard lock(mutex);
            printed += text;
        };
        wiring.launch = [this](PageEnds& ends) { launch(ends); };
        wiring.newPageId = [this](int) {
            pageIds.insert(++lastPageId);
            return lastPageId;
        };
        wiring.forgetPageId = [this](int id) { EXPECT_EQ(pageIds.erase(id), 1u); };
        wiring.upload = [this](uint32_t texture, int width, int height, const uint8_t* pixels) {
            uploads.push_back({width, height, pixels[0]});
            return texture ? texture : ++lastTexture;
        };
        wiring.dropTexture = [this](uint32_t texture) { dropped.insert(texture); };
        wiring.frames = &frames;
        wiring.cookies = &cookies;
        wiring.storage = &storage;
    }

    ~RemotePageTest() override {
        page.reset();
        gate.open();
        drain();
        host.reset();
        fetchPool.reset();   // the last jobs still use this object
        framePool.reset();
        UA::clearAll();
        UA::setClock({});
        EXPECT_FALSE(revokedElsewhere);
        EXPECT_TRUE(pageIds.empty()) << "a page id was not forgotten";
    }

    void launch(PageEnds& ends) {
        if (!launchError.empty()) {
            ends.error = launchError;
            return;
        }
        auto made = std::make_unique<Child>();
        Ipc::UniqueFd events, rpc;
        ASSERT_TRUE(Ipc::Channel::makePair(ends.events, events));
        ASSERT_TRUE(Ipc::Channel::makePair(ends.rpc, rpc));
        ASSERT_TRUE(makeOutputPipe(ends.output, made->output));
        made->events = std::make_unique<Ipc::Channel>(std::move(events),
                                                      Ipc::ChannelOptions{Ipc::Side::Page, Ipc::Pipe::Events, Ipc::LockKind::Web});
        made->rpc = std::make_unique<Ipc::Channel>(std::move(rpc),
                                                   Ipc::ChannelOptions{Ipc::Side::Page, Ipc::Pipe::Rpc, Ipc::LockKind::Web});
        const Ipc::UniqueFd program = Ipc::openProgram("/bin/sleep");
        Ipc::LaunchOptions options;
        options.program = program.get();
        options.arguments = {"sleep", "1000"};
        Ipc::LaunchResult result = Ipc::launch(options);
        ASSERT_EQ(result.error, Ipc::LaunchError::None);
        ends.process = std::move(result.process);
        made->pid = ends.process.pid();
        children.push_back(std::move(made));
    }

    PageHost& theHost() {
        if (!host) host = std::make_unique<PageHost>(wiring);
        return *host;
    }

    static RemoteDocument documentAt(const std::string& url) {
        RemoteDocument document;
        document.head.url = url;
        document.head.mimeType = "text/html";
        document.body = "<p>hello";
        return document;
    }

    static PP::Ready good() {
        PP::Ready ready;
        ready.buildId = PP::buildId();
        return ready;
    }

    /// A page of the tab, in front, that is ready and shows `url`
    std::unique_ptr<RemotePage> open(const std::string& url = kUrl, int tab = 1) {
        auto made = theHost().start(tab);
        made->show({true, true, true}, true);
        child().send(good());
        EXPECT_TRUE(made->commit(documentAt(url)));
        auto& mine = child();
        EXPECT_TRUE(until([&] { return !mine.all<PP::Commit>().empty(); }));
        return made;
    }
    void openPage(const std::string& url = kUrl) { page = open(url); }

    Child& child() { return *children.back(); }

    template <class Condition> bool until(Condition condition, std::chrono::milliseconds limit = 5s) {
        const auto end = Clock::now() + limit;
        for (;;) {
            theHost().runMainThreadCalls();
            if (page) for (PageNews& one : page->takeNews()) news.push_back(std::move(one));
            for (auto& one : children) one->read();
            if (condition()) return true;
            if (Clock::now() > end) return false;
            std::this_thread::sleep_for(1ms);
        }
    }
    void settle(std::chrono::milliseconds time = 60ms) {
        until([] { return false; }, time);
    }
    /// What a turn of the main thread is for the pages, without waiting for anything
    void turn(std::vector<std::unique_ptr<RemotePage>>& pages) {
        theHost().runMainThreadCalls();
        for (const auto& one : pages) one->takeNews();
        for (const auto& one : children) one->read();
    }
    /// The slowest of a page's document.cookie while `flood` keeps other pages'
    /// processes busy, each from a thread of its own
    std::chrono::milliseconds slowestCookie(int floods, const std::function<void(Child&, const std::atomic<bool>&)>& flood) {
        std::vector<std::unique_ptr<RemotePage>> bad;
        for (int i = 0; i < floods; ++i) bad.push_back(open("https://bad" + std::to_string(i) + ".test/", 10 + i));
        auto good = open("https://good.test/", 2);
        std::atomic<bool> stop{false};
        std::vector<std::thread> threads;
        // (the threads read what is for them; until() must not)
        std::vector<std::unique_ptr<Child>> theirs;
        while (children.size() > 1) {
            theirs.push_back(std::move(children.front()));
            children.erase(children.begin());
        }
        for (const auto& one : theirs) threads.emplace_back([&flood, &stop, &one] { flood(*one, stop); });
        std::this_thread::sleep_for(200ms);
        Clock::duration slowest{0};
        for (const auto begin = Clock::now(); Clock::now() < begin + 1500ms;) {
            const auto start = Clock::now();
            const uint64_t call = child().call(PP::CookieGet{1});
            while (!child().answers.count(call) && Clock::now() < start + 5s) {
                turn(bad);
                std::this_thread::sleep_for(100us);
            }
            slowest = std::max(slowest, Clock::now() - start);
            if (slowest > 5s) break;
        }
        for (const auto& one : bad) EXPECT_EQ(one->failure(), PageFailure::None) << one->failureDetail();
        stop = true;
        bad.clear();
        for (std::thread& thread : threads) thread.join();
        return std::chrono::ceil<std::chrono::milliseconds>(slowest);
    }
    /// An answer read on a flooding thread
    static bool waitFor(Child& mine, uint64_t call, const std::atomic<bool>& stop) {
        while (!stop && !mine.answers.count(call) && !mine.rpc->closed()) {
            mine.read();
            std::this_thread::yield();
        }
        return !stop && mine.answers.erase(call) != 0;
    }

    /// No job uses the test's own variables any more
    void drain() {
        while (fetchPool->running() + fetchPool->queued() + framePool->running() + framePool->queued() != 0)
            std::this_thread::sleep_for(1ms);
    }
    bool failsWith(PageFailure failure) {
        return until([&] { return page->failure() != PageFailure::None; }) && page->failure() == failure;
    }

    RpcStatus statusOf(uint64_t call) {
        EXPECT_TRUE(until([&] { return child().answers.count(call) != 0; })) << "no answer";
        return child().answers.count(call) ? child().answers[call].first : RpcStatus::Failed;
    }
    template <class T> T answerTo(uint64_t call) {
        T out;
        EXPECT_EQ(statusOf(call), RpcStatus::Ok);
        EXPECT_TRUE(PP::decode(child().answers[call].second, out));
        return out;
    }
    /// The whole body, read as the page does
    std::string bodyOf(PP::Body body) {
        std::string whole = body.first;
        while (body.id != 0 && whole.size() < body.size) {
            const auto piece = answerTo<PP::BodyReadAnswer>(child().call(PP::BodyRead{body.id, whole.size()})).piece;
            if (piece.empty()) break;
            whole += piece;
        }
        return whole;
    }
    uint32_t upload(std::string bytes) {
        const uint32_t id = ++lastUpload;
        do {
            const std::string piece = bytes.substr(0, PP::kBodyPiece);
            bytes.erase(0, piece.size());
            EXPECT_EQ(statusOf(child().call(PP::UploadChunk{id, piece, bytes.empty()})), RpcStatus::Ok);
        } while (!bytes.empty());
        return id;
    }

    PP::FrameDocument frameAt(const std::string& url) {
        PP::FrameDocument ask;
        ask.around = ask.asker = PP::kTabDocument;
        ask.url = url;
        return ask;
    }
    PP::FetchRequest fetchOf(const std::string& url, uint32_t id = 1, uint32_t doc = 1) {
        PP::FetchRequest ask;
        ask.fetchId = id;
        ask.doc = doc;
        ask.url = url;
        ask.method = "GET";
        ask.mode = "cors";
        ask.credentials = "same-origin";
        return ask;
    }
    PP::NavigateRequest navigateTo(const std::string& url, NavigateWhere where = NavigateWhere::Here) {
        PP::NavigateRequest ask;
        ask.fromDoc = PP::kTabDocument;
        ask.url = url;
        ask.where = where;
        return ask;
    }
    static PP::InputEvent key(NXRender::KeyCode code, uint8_t modifiers = 0) {
        PP::InputEvent event;
        event.kind = InputKind::Key;
        event.key = static_cast<uint32_t>(code);
        event.modifiers = modifiers;
        return event;
    }
    static PP::InputEvent mouse(InputKind kind, float x = 0) {
        PP::InputEvent event;
        event.kind = kind;
        event.x = x;
        return event;
    }
    template <class T> std::vector<T> newsOf() {
        std::vector<T> out;
        for (const PageNews& one : news)
            if (const T* mine = std::get_if<T>(&one)) out.push_back(*mine);
        return out;
    }
    bool consoleSays(const std::string& text) {
        for (const auto& line : newsOf<PP::ConsoleLine>())
            if (line.text.find(text) != std::string::npos) return true;
        return false;
    }

    const std::thread::id main = std::this_thread::get_id();
    std::atomic<int> revoked{0};
    std::atomic<bool> revokedElsewhere{false};
    Broker::FrameRegistry frames;
    Broker::StorageBroker storage;
    Zepra::Networking::CookieManager jar;
    Broker::CookieBroker cookies;

    std::mutex mutex;   // for what the pools and the io thread write
    std::vector<Broker::DocumentRequest> documentAsks;
    std::vector<FrameRecord> askers;
    std::vector<int> framePages;
    std::string printed;
    std::function<Broker::PageResponse(FrameToken, const Broker::PageRequest&, int, std::string*)> fetch =
        [](FrameToken, const Broker::PageRequest& request, int, std::string*) {
            Broker::PageResponse response;
            response.status = 200;
            response.body = "body of " + request.url;
            response.url = request.url;
            return response;
        };
    std::function<Broker::DocumentAnswer(const Broker::DocumentRequest&, const std::function<bool()>&)> document =
        [](const Broker::DocumentRequest& request, const std::function<bool()>&) {
            Broker::DocumentAnswer answer;
            answer.status = 200;
            answer.url = request.url;
            answer.contentType = "text/html";
            answer.body = "<p>frame";
            return answer;
        };

    Gate gate;   // for fetch and document
    std::string launchError;
    std::atomic<int> wakes{0}, frameWakes{0};
    std::set<int> pageIds;
    int lastPageId = 100;
    struct Upload {
        int width, height;
        uint8_t first;
    };
    std::vector<Upload> uploads;
    std::set<uint32_t> dropped;
    uint32_t lastTexture = 0;
    uint32_t lastUpload = 0;

    PageHostWiring wiring;
    std::unique_ptr<FetchPool> fetchPool = std::make_unique<FetchPool>(16, 16);
    std::unique_ptr<FetchPool> framePool = std::make_unique<FetchPool>(8, 8);
    std::vector<std::unique_ptr<Child>> children;
    std::unique_ptr<PageHost> host;
    std::unique_ptr<RemotePage> page;
    std::vector<PageNews> news;
};

} // namespace

// ---------------------------------------------------------------------------
// The start
// ---------------------------------------------------------------------------

TEST_F(RemotePageTest, TheDocumentGoesOnlyToAProcessThatIsReady) {
    page = theHost().start(1);
    page->environment({1920, 1080, true, false, PP::Contrast::More});
    page->resize({800, 600, 1, 2});
    page->show({true, true, true}, true);
    RemoteDocument document = documentAt(kUrl);
    document.body = std::string(200000, 'x');
    document.packCss = "p{}";
    ASSERT_TRUE(page->commit(std::move(document)));
    settle();
    ASSERT_EQ(child().got.size(), 1u);
    EXPECT_EQ(child().got[0].type, MessageType::Hello);

    child().send(good());
    ASSERT_TRUE(until([&] { return child().all<PP::Commit>().size() == 1 && child().all<PP::SurfaceBuffer>().size() == 2; }));
    EXPECT_EQ(child().all<PP::ResizeView>().size(), 1u);
    EXPECT_EQ(child().all<PP::Environment>().size(), 1u);
    EXPECT_EQ(child().all<PP::Visibility>().size(), 1u);
    const PP::SurfaceBuffer buffer = child().all<PP::SurfaceBuffer>()[0];
    EXPECT_EQ(buffer.width, 1600u);
    EXPECT_EQ(buffer.height, 1200u);
    const PP::Commit commit = child().all<PP::Commit>()[0];
    EXPECT_EQ(commit.url, kUrl);
    EXPECT_EQ(bodyOf({commit.bodyId, commit.bodySize, ""}), std::string(200000, 'x'));
    EXPECT_EQ(bodyOf({commit.packCssId, commit.packCssSize, ""}), "p{}");
    EXPECT_FALSE(page->commit(documentAt(kUrl))) << "one document in a process's life";
    const auto record = frames.lookup(page->token());
    ASSERT_TRUE(record);
    EXPECT_EQ(record->pageId, 1);
    EXPECT_EQ(record->cookieInitiator, kUrl);
}

TEST_F(RemotePageTest, WhatNoProcessMayShow) {
    page = theHost().start(1);
    for (const char* url : {"file:///etc/passwd", "zepra://start", "data:text/html,x", "about:blank", "nothing", ""})
        EXPECT_FALSE(page->commit(documentAt(url))) << url;
    EXPECT_FALSE(page->token());
    EXPECT_FALSE(page->committed());
}

TEST_F(RemotePageTest, StartsThatFail) {
    launchError = "no program";
    page = theHost().start(1);
    EXPECT_EQ(page->failure(), PageFailure::Launch);
    EXPECT_FALSE(page->commit(documentAt(kUrl)));
    launchError.clear();

    page = theHost().start(1);
    PP::Ready other = good();
    other.buildId = "another";
    child().send(other);
    EXPECT_TRUE(failsWith(PageFailure::OtherBuild));

    page = theHost().start(1);
    ASSERT_TRUE(page->commit(documentAt(kUrl)));
    const FrameToken token = page->token();
    EXPECT_TRUE(token);
    PP::Ready failed = good();
    failed.failure = 1;
    failed.errorNumber = EPERM;
    failed.detail = "line\none";
    child().send(failed);
    child().events->close();   // it ends at once
    child().rpc->close();
    EXPECT_TRUE(failsWith(PageFailure::Sandbox));
    EXPECT_NE(page->failureDetail().find("line one"), std::string::npos);
    EXPECT_FALSE(page->failureText().empty());
    EXPECT_FALSE(frames.lookup(token));
    EXPECT_TRUE(child().all<PP::Commit>().empty()) << "the document went to a process without a sandbox";
}

TEST_F(RemotePageTest, NoAnswerInTime) {
    wiring.limits.ready = 50ms;
    page = theHost().start(1);
    EXPECT_TRUE(failsWith(PageFailure::NoAnswer));
}

TEST_F(RemotePageTest, NothingComesBeforeReadyOrTheDocument) {
    page = theHost().start(1);
    child().send(PP::Title{"early"});
    EXPECT_TRUE(failsWith(PageFailure::Protocol));

    page = theHost().start(1);
    child().send(good());
    child().call(fetchOf(kUrl));
    EXPECT_TRUE(failsWith(PageFailure::Protocol)) << "a call before the document";

    page = theHost().start(1);
    child().send(good());
    settle();
    child().send(PP::FrameReady{1, 0});
    EXPECT_TRUE(failsWith(PageFailure::Protocol)) << "a picture before the document (F7)";

    page = theHost().start(1);
    child().send(good());
    child().send(PP::Title{"early"});
    EXPECT_TRUE(failsWith(PageFailure::Protocol)) << "a title before the document";

    openPage();
    child().send(good());
    EXPECT_TRUE(failsWith(PageFailure::Protocol)) << "Ready twice";
}

// ---------------------------------------------------------------------------
// Documents and their numbers
// ---------------------------------------------------------------------------

TEST_F(RemotePageTest, F1_GoneNumbersAreRefusedAndUnknownOnesEndIt) {
    openPage();
    const auto frame = answerTo<PP::FrameDocumentAnswer>(child().call(frameAt("https://a.test/f")));
    ASSERT_EQ(frame.kind, PP::FrameDocumentAnswer::Kind::Document);
    EXPECT_EQ(frame.doc, 2u);
    child().send(PP::DocumentGone{2});
    child().send(PP::DocumentGone{2});
    ASSERT_TRUE(until([&] { return revoked == 1; }));
    EXPECT_EQ(statusOf(child().call(PP::CookieGet{2})), RpcStatus::Refused);
    EXPECT_EQ(statusOf(child().call(fetchOf(kUrl, 1, 2))), RpcStatus::Refused);
    EXPECT_EQ(statusOf(child().call(PP::StorageOp{2})), RpcStatus::Refused);
    EXPECT_EQ(page->failure(), PageFailure::None);
    child().call(PP::CookieGet{3});
    EXPECT_TRUE(failsWith(PageFailure::Protocol));
}

TEST_F(RemotePageTest, ANumberMeansNothingInAnotherProcess) {
    auto first = open("https://a.test/", 1);
    ASSERT_EQ(answerTo<PP::FrameDocumentAnswer>(child().call(frameAt("https://a.test/f"))).doc, 2u);
    openPage("https://b.test/");
    child().call(PP::CookieGet{2});
    EXPECT_TRUE(failsWith(PageFailure::Protocol));
    EXPECT_EQ(first->failure(), PageFailure::None);
}

TEST_F(RemotePageTest, S1_S11_FramesOfOtherOriginsAreNotAskedFor) {
    openPage("https://www.a.test/");
    for (const char* url : {"https://a.test/", "http://www.a.test/", "https://www.a.test:444/", "https://b.test/"}) {
        const auto answer = answerTo<PP::FrameDocumentAnswer>(child().call(frameAt(url)));
        EXPECT_EQ(answer, PP::FrameDocumentAnswer{}) << url;   // OtherOrigin and nothing else
    }
    {
        std::lock_guard lock(mutex);
        EXPECT_TRUE(documentAsks.empty());
    }
    document = [](const Broker::DocumentRequest& request, const std::function<bool()>&) {
        EXPECT_TRUE(request.sameOriginOnly);
        Broker::DocumentAnswer answer;
        answer.leftOrigin = true;
        answer.error = "secret error";
        answer.reason = "secret reason";
        answer.url = "https://b.test/secret";
        return answer;
    };
    EXPECT_EQ(answerTo<PP::FrameDocumentAnswer>(child().call(frameAt("https://www.a.test/go"))), PP::FrameDocumentAnswer{});
    // Not even when the browser's own loader forgot to say so
    document = [](const Broker::DocumentRequest&, const std::function<bool()>&) {
        Broker::DocumentAnswer answer;
        answer.status = 200;
        answer.url = "https://b.test/secret";
        answer.body = "secret";
        return answer;
    };
    EXPECT_EQ(answerTo<PP::FrameDocumentAnswer>(child().call(frameAt("https://www.a.test/go"))), PP::FrameDocumentAnswer{});
    settle();
    EXPECT_FALSE(consoleSays("secret"));
}

TEST_F(RemotePageTest, S12_FramesHaveTheirOwnPageIdAndTheRecordOfTheBrowser) {
    openPage();
    document = [](const Broker::DocumentRequest& request, const std::function<bool()>&) {
        Broker::DocumentAnswer answer;
        answer.status = 200;
        answer.url = request.url;
        answer.policyHeaders = {"frame-src 'none'"};
        answer.policies = {FramePolicy::parsePolicy("frame-src 'none'")};
        answer.body = std::string(100000, 'f');
        return answer;
    };
    const auto frame = answerTo<PP::FrameDocumentAnswer>(child().call(frameAt("https://a.test/f")));
    EXPECT_EQ(frame.policies.size(), 1u);
    EXPECT_EQ(bodyOf(frame.body), std::string(100000, 'f'));
    ASSERT_EQ(pageIds.size(), 1u);

    std::optional<FrameRecord> record;
    fetch = [&](FrameToken token, const Broker::PageRequest&, int pageId, std::string*) {
        record = frames.lookup(token);
        EXPECT_EQ(pageId, record->pageId);
        return Broker::PageResponse{};
    };
    statusOf(child().call(fetchOf("https://a.test/x", 1, frame.doc)));
    ASSERT_TRUE(record);
    EXPECT_EQ(record->pageId, *pageIds.begin());
    EXPECT_EQ(record->tabId, 1);
    EXPECT_EQ(record->ancestorOrigins, std::vector<std::string>{"https://a.test"});
    EXPECT_EQ(record->cookieInitiator, "https://a.test/f");
    EXPECT_EQ(record->framePolicies.size(), 1u);

    // A frame cannot get more than its maker has
    PP::LocalDocument local{PP::kTabDocument, frame.doc, true};
    const uint32_t opaque = answerTo<PP::LocalDocumentAnswer>(child().call(local)).doc;
    local = {PP::kTabDocument, opaque, false};
    const uint32_t child2 = answerTo<PP::LocalDocumentAnswer>(child().call(local)).doc;
    statusOf(child().call(fetchOf("https://a.test/x", 2, child2)));
    EXPECT_TRUE(record->origin.opaque);
    EXPECT_EQ(record->framePolicies.size(), 1u);
}

TEST_F(RemotePageTest, ASandboxPolicyTakesTheOriginAway) {
    page = theHost().start(1);
    child().send(good());
    RemoteDocument sandboxed = documentAt(kUrl);
    sandboxed.head.policies = {"sandbox allow-scripts"};
    ASSERT_TRUE(page->commit(std::move(sandboxed)));
    EXPECT_TRUE(frames.lookup(page->token())->origin.opaque);
    // Nor may it get a document that has it
    EXPECT_EQ(answerTo<PP::FrameDocumentAnswer>(child().call(frameAt("https://a.test/f"))), PP::FrameDocumentAnswer{});
}

TEST_F(RemotePageTest, S14_ADocumentLimitForAProcessesLife) {
    wiring.limits.documents = 3;
    openPage();
    const PP::LocalDocument local{1, 1, false};
    for (uint32_t number : {2u, 3u}) {
        EXPECT_EQ(answerTo<PP::LocalDocumentAnswer>(child().call(local)).doc, number);
        child().send(PP::DocumentGone{number});
    }
    EXPECT_EQ(statusOf(child().call(local)), RpcStatus::Refused);
    EXPECT_EQ(answerTo<PP::FrameDocumentAnswer>(child().call(frameAt("https://a.test/"))).kind, PP::FrameDocumentAnswer::Kind::Error);
}

TEST_F(RemotePageTest, F2_PoliciesAreThereWhenTheCallIsAnswered) {
    openPage();
    const PP::DocumentPolicies message{1, PP::metaPolicyTexts({"frame-src 'none'"})};
    ASSERT_EQ(statusOf(child().call(message)), RpcStatus::Ok);
    EXPECT_EQ(frames.lookup(page->token())->framePolicies.size(), 1u);
    RpcStatus last = RpcStatus::Ok;
    for (int i = 0; i < 200 && last == RpcStatus::Ok; ++i) last = statusOf(child().call(message));
    EXPECT_EQ(last, RpcStatus::Refused);
    EXPECT_EQ(page->failure(), PageFailure::None);
}

TEST_F(RemotePageTest, S3_TokensAreRevokedOnTheMainThread) {
    openPage();
    const FrameToken token = page->token();
    answerTo<PP::FrameDocumentAnswer>(child().call(frameAt("https://a.test/1")));
    answerTo<PP::FrameDocumentAnswer>(child().call(frameAt("https://a.test/2")));
    child().send(PP::DocumentGone{2});
    std::this_thread::sleep_for(50ms);   // the io thread has read it
    EXPECT_EQ(revoked, 0);
    ASSERT_TRUE(until([&] { return revoked == 1; }));
    page.reset();
    EXPECT_EQ(revoked, 3);
    EXPECT_FALSE(frames.lookup(token));
    // (the destructor checks the thread)
}

// ---------------------------------------------------------------------------
// Calls
// ---------------------------------------------------------------------------

TEST_F(RemotePageTest, RequestsAndTheirBodies) {
    openPage();
    std::string sent;
    fetch = [&](FrameToken token, const Broker::PageRequest& request, int, std::string*) {
        EXPECT_EQ(token, page->token());
        sent = request.url + " " + request.method + " " + request.body;
        Broker::PageResponse response;
        response.status = 201;
        response.headers = {{"x", "y"}};
        response.body = std::string(150000, 'b');
        return response;
    };
    PP::FetchRequest post = fetchOf("https://user:word@A.test:443/p");
    post.method = "POST";
    post.uploadId = upload(std::string(100000, 'u'));
    const auto answer = answerTo<PP::FetchAnswer>(child().call(post));
    EXPECT_EQ(sent, "https://a.test/p POST " + std::string(100000, 'u'));
    EXPECT_EQ(answer.status, 201);
    EXPECT_EQ(answer.headers, (PP::HeaderList{{"x", "y"}}));
    EXPECT_EQ(bodyOf(answer.body), std::string(150000, 'b'));
    EXPECT_EQ(statusOf(child().call(PP::BodyRead{answer.body.id, 0})), RpcStatus::Refused) << "read to its end, it is gone";
    child().call(PP::BodyRead{answer.body.id + 1, 0});
    EXPECT_TRUE(failsWith(PageFailure::Protocol));
}

TEST_F(RemotePageTest, ABodyIsReadForwardOnly) {
    openPage();
    fetch = [](FrameToken, const Broker::PageRequest&, int, std::string*) {
        Broker::PageResponse response;
        response.status = 200;
        response.body = std::string(300000, 'b');
        return response;
    };
    const auto answer = answerTo<PP::FetchAnswer>(child().call(fetchOf(kUrl)));
    ASSERT_NE(answer.body.id, 0u);
    const uint64_t at = answer.body.first.size();
    answerTo<PP::BodyReadAnswer>(child().call(PP::BodyRead{answer.body.id, at}));
    child().call(PP::BodyRead{answer.body.id, at});
    EXPECT_TRUE(failsWith(PageFailure::Protocol));
}

TEST_F(RemotePageTest, F9_AHeadThatDoesNotFitFailsAndLeavesNothing) {
    openPage();
    size_t headers = 0;
    fetch = [&](FrameToken, const Broker::PageRequest&, int, std::string*) {
        Broker::PageResponse response;
        response.status = 200;
        response.headers = {{"big", std::string(headers, 'h')}};
        response.body = std::string(100000, 'b');
        return response;
    };
    headers = 80000;
    EXPECT_EQ(statusOf(child().call(fetchOf(kUrl))), RpcStatus::Failed);
    headers = 50000;
    const auto answer = answerTo<PP::FetchAnswer>(child().call(fetchOf(kUrl)));
    EXPECT_LT(answer.body.first.size(), 20000u);
    EXPECT_EQ(answer.body.id, 2u) << "1 is the document's, and the answer that did not fit took none";
}

TEST_F(RemotePageTest, S8_TenRequestsAtOnceAndACancelledOneIsDropped) {
    openPage();
    fetch = [&](FrameToken, const Broker::PageRequest& request, int, std::string*) {
        gate.pass();
        Broker::PageResponse response;
        response.status = 200;
        response.body = request.url;
        return response;
    };
    std::vector<uint64_t> calls;
    for (uint32_t i = 1; i <= 14; ++i) calls.push_back(child().call(fetchOf("https://a.test/" + std::to_string(i), i)));
    ASSERT_TRUE(until([&] { return gate.inside == 10; }));
    EXPECT_EQ(statusOf(child().call(PP::FetchCancel{1, 0})), RpcStatus::Ok);
    EXPECT_EQ(statusOf(calls[0]), RpcStatus::Failed);
    settle();
    EXPECT_EQ(gate.inside, 10) << "a cancelled request still has its thread";
    gate.open();
    for (size_t i = 1; i < calls.size(); ++i)
        EXPECT_EQ(answerTo<PP::FetchAnswer>(calls[i]).status, 200);
    settle();
    EXPECT_EQ(gate.inside, 14);
}

TEST_F(RemotePageTest, S8_BodiesNobodyReadsHaveALimit) {
    openPage();
    fetch = [](FrameToken, const Broker::PageRequest&, int, std::string*) {
        Broker::PageResponse response;
        response.status = 200;
        response.body = std::string(200u * 1024 * 1024, 'b');
        return response;
    };
    const auto first = answerTo<PP::FetchAnswer>(child().call(fetchOf(kUrl, 1)));
    EXPECT_EQ(statusOf(child().call(fetchOf(kUrl, 2))), RpcStatus::Ok);
    EXPECT_EQ(statusOf(child().call(fetchOf(kUrl, 3))), RpcStatus::Failed);
    EXPECT_EQ(statusOf(child().call(PP::FetchCancel{0, first.body.id})), RpcStatus::Ok);
    EXPECT_EQ(statusOf(child().call(fetchOf(kUrl, 4))), RpcStatus::Ok);
    EXPECT_EQ(page->failure(), PageFailure::None);
}

TEST_F(RemotePageTest, UploadsHaveALimitAndAreNamedOnce) {
    openPage();
    const std::string piece(PP::kBodyPiece, 'u');
    RpcStatus status = RpcStatus::Ok;
    size_t pieces = 0;
    for (; status == RpcStatus::Ok && pieces < 2000; ++pieces) status = statusOf(child().call(PP::UploadChunk{7, piece, false}));
    EXPECT_EQ(status, RpcStatus::Refused);
    EXPECT_EQ(pieces, PP::kMostUpload / PP::kBodyPiece + 1);
    EXPECT_EQ(statusOf(child().call(PP::UploadChunk{8, "all", true})), RpcStatus::Ok);
    PP::FetchRequest post = fetchOf(kUrl);
    post.method = "POST";
    post.uploadId = 8;
    answerTo<PP::FetchAnswer>(child().call(post));
    child().call(post);
    EXPECT_TRUE(failsWith(PageFailure::Protocol));
}

TEST_F(RemotePageTest, SixtyFiveOpenCallsEndIt) {
    openPage();
    fetch = [&](FrameToken, const Broker::PageRequest&, int, std::string*) {
        gate.pass();
        return Broker::PageResponse{};
    };
    for (uint32_t i = 1; i <= 64; ++i) child().call(fetchOf(kUrl, i));
    settle();
    EXPECT_EQ(page->failure(), PageFailure::None);
    child().call(fetchOf(kUrl, 65));
    EXPECT_TRUE(failsWith(PageFailure::Protocol));
    gate.open();
    drain();
}

TEST_F(RemotePageTest, TypesWithoutAHandlerAndBrokenOnesEndIt) {
    openPage();
    child().callRaw(MessageType::Dialog, {});
    EXPECT_TRUE(failsWith(PageFailure::Protocol));
    openPage();
    child().events->sendWaiting(MessageType::InputAck, {}, 1s);
    EXPECT_TRUE(failsWith(PageFailure::Protocol));
    openPage();
    child().callRaw(MessageType::CookieGet, {1, 0, 0});
    EXPECT_TRUE(failsWith(PageFailure::Protocol));
}

TEST_F(RemotePageTest, CookiesAndStorageAreTheDocuments) {
    openPage();
    auto other = open(kUrl, 2);
    std::swap(children[0], children[1]);   // child() is the page again, the other one is children[0]
    EXPECT_TRUE(answerTo<PP::CookieSetAnswer>(child().call(PP::CookieSet{1, "a=1"})).taken);
    EXPECT_EQ(bodyOf(answerTo<PP::CookieGetAnswer>(child().call(PP::CookieGet{1})).body), "a=1");

    PP::StorageOp op{1, PP::StorageOpKind::Set, PP::StorageArea::Local, "key", "", 0, 0};
    op.uploadId = upload(std::string(100000, 'v'));
    EXPECT_TRUE(answerTo<PP::StorageOpAnswer>(child().call(op)).ok);
    op = {1, PP::StorageOpKind::Set, PP::StorageArea::Local, "key2", "v2", 0, 0};
    EXPECT_TRUE(answerTo<PP::StorageOpAnswer>(child().call(op)).ok);
    op = {1, PP::StorageOpKind::Get, PP::StorageArea::Local, "key", "", 0, 0};
    EXPECT_EQ(bodyOf(answerTo<PP::StorageOpAnswer>(child().call(op)).body), std::string(100000, 'v'));
    op.op = PP::StorageOpKind::Length;
    op.key.clear();
    EXPECT_EQ(answerTo<PP::StorageOpAnswer>(child().call(op)).number, 2u);

    // The other page is told once, and asks for all of it
    ASSERT_TRUE(until([&] { return !children[0]->all<PP::StorageChanged>().empty(); }));
    EXPECT_EQ(children[0]->all<PP::StorageChanged>(), std::vector<PP::StorageChanged>{{1}});
    std::swap(children[0], children[1]);
    op.op = PP::StorageOpKind::TakeChanges;
    std::vector<PP::StorageChange> changes;
    ASSERT_TRUE(PP::unpackChanges(bodyOf(answerTo<PP::StorageOpAnswer>(child().call(op)).body), changes));
    ASSERT_EQ(changes.size(), 2u);
    EXPECT_EQ(changes[1].newValue, "v2");
}

TEST_F(RemotePageTest, ACallComesAfterTheEventsBeforeIt) {
    ASSERT_TRUE(jar.setCookie("one=1; Path=/one", "https://a.test/one/", {}));
    ASSERT_TRUE(jar.setCookie("two=2; Path=/two", "https://a.test/two/", {}));
    openPage();
    PP::HistoryUpdate update;
    for (int i = 0; i < 200; ++i) {
        const bool one = i % 2 == 0;
        // As pushState() and then document.cookie: nothing is waited for in between
        for (int j = 0; j < 5; ++j) {
            update.url = "https://a.test/other/" + std::to_string(j);
            child().send(update);
        }
        update.url = one ? "https://a.test/one/" : "https://a.test/two/";
        child().send(update);
        ASSERT_EQ(answerTo<PP::CookieGetAnswer>(child().call(PP::CookieGet{1})).body.first, one ? "one=1" : "two=2") << i;
    }
    EXPECT_EQ(page->failure(), PageFailure::None) << page->failureDetail();
}

// ---------------------------------------------------------------------------
// What the page wants
// ---------------------------------------------------------------------------

TEST_F(RemotePageTest, S4_OnlyTheNewestKeyComesBackAndSoon) {
    wiring.limits.keyAnswer = 150ms;
    openPage();
    const auto sequence = [&] {
        until([] { return true; });
        return child().all<PP::InputEvent>().back().sequence;
    };
    page->input(key(NXRender::KeyCode::A));
    const uint64_t old = sequence();
    page->input(key(NXRender::KeyCode::F5));
    child().send(PP::UnhandledKey{old});
    settle();
    EXPECT_TRUE(newsOf<PageKey>().empty()) << "not the newest";
    child().send(PP::UnhandledKey{sequence()});
    ASSERT_TRUE(until([&] { return newsOf<PageKey>().size() == 1; }));
    EXPECT_EQ(newsOf<PageKey>()[0].event.key, static_cast<uint32_t>(NXRender::KeyCode::F5));
    child().send(PP::UnhandledKey{sequence()});
    settle();
    EXPECT_EQ(newsOf<PageKey>().size(), 1u) << "once";

    page->input(key(NXRender::KeyCode::T, PP::kCtrl));
    page->show({true, false, false}, true);
    page->show({true, true, true}, true);
    child().send(PP::UnhandledKey{sequence()});
    settle();
    EXPECT_EQ(newsOf<PageKey>().size(), 1u) << "the window lost the focus since";

    page->input(key(NXRender::KeyCode::V, PP::kCtrl));
    child().send(PP::UnhandledKey{sequence()});
    settle();
    EXPECT_EQ(newsOf<PageKey>().size(), 1u) << "a page never makes the browser paste";

    page->input(key(NXRender::KeyCode::F5));
    const uint64_t late = sequence();
    ASSERT_TRUE(until([&] { return newsOf<PageKey>().size() == 2; }));
    child().send(PP::UnhandledKey{late});
    settle();
    EXPECT_EQ(newsOf<PageKey>().size(), 2u) << "too late";
    EXPECT_FALSE(newsOf<PageKey>()[0].unanswered);
    EXPECT_TRUE(newsOf<PageKey>()[1].unanswered);
}

TEST_F(RemotePageTest, S4_AKeyWithoutAnAnswerComesBackByItself) {
    wiring.limits.keyAnswer = 200ms;
    openPage();
    settle();
    const int before = wakes;
    const auto start = Clock::now();
    page->input(key(NXRender::KeyCode::F5));
    // The main loop sleeps until it is woken
    while (wakes == before && Clock::now() < start + 5s) std::this_thread::sleep_for(1ms);
    ASSERT_TRUE(until([&] { return !newsOf<PageKey>().empty(); }));
    EXPECT_GE(Clock::now() - start, 200ms);
    EXPECT_LT(Clock::now() - start, 2s);
    EXPECT_TRUE(newsOf<PageKey>()[0].unanswered);
    EXPECT_EQ(newsOf<PageKey>()[0].event.key, static_cast<uint32_t>(NXRender::KeyCode::F5));
    settle(300ms);
    EXPECT_EQ(newsOf<PageKey>().size(), 1u) << "once";

    // Pressed again and again it does not start anew
    news.clear();
    for (const auto again = Clock::now(); newsOf<PageKey>().empty() && Clock::now() < again + 2s;) {
        page->input(key(NXRender::KeyCode::F5));
        settle(50ms);
    }
    EXPECT_FALSE(newsOf<PageKey>().empty());

    // The page used it, it is of the clipboard, or the user is elsewhere by then
    settle(300ms);
    news.clear();
    page->input(key(NXRender::KeyCode::F5));
    until([] { return true; });
    child().events->sendWaiting(MessageType::InputAck, PP::encode(PP::UnhandledKey{child().all<PP::InputEvent>().back().sequence}), 1s);
    settle(300ms);
    for (const auto code : {NXRender::KeyCode::C, NXRender::KeyCode::X, NXRender::KeyCode::V, NXRender::KeyCode::Insert}) {
        page->input(key(code, PP::kCtrl));
        settle(250ms);
    }
    page->input(key(NXRender::KeyCode::Insert, PP::kShift));
    settle(250ms);
    page->input(key(NXRender::KeyCode::F5));
    page->show({true, false, false}, true);
    settle(250ms);
    page->show({true, true, true}, true);
    settle();
    EXPECT_TRUE(newsOf<PageKey>().empty());
    EXPECT_EQ(page->failure(), PageFailure::None);
}

TEST_F(RemotePageTest, S5_WhoseDoingANavigationIsTheBrowserKnowsItself) {
    wiring.limits.pageStarts = 2;
    openPage();
    PP::NavigateRequest link = navigateTo("https://b.test/");
    link.cause = PP::NavigateCause::Link;   // it says
    child().send(link);
    ASSERT_TRUE(until([&] { return newsOf<PageNavigation>().size() == 1; }));
    EXPECT_FALSE(newsOf<PageNavigation>()[0].byUser);
    EXPECT_EQ(newsOf<PageNavigation>()[0].initiator, kUrl);

    page->input(mouse(InputKind::Down));
    child().send(link);
    ASSERT_TRUE(until([&] { return newsOf<PageNavigation>().size() == 2; }));
    EXPECT_TRUE(newsOf<PageNavigation>()[1].byUser);

    child().send(link);   // the click is used up
    child().send(link);
    ASSERT_TRUE(until([&] { return consoleSays("too often"); }));
    EXPECT_EQ(newsOf<PageNavigation>().size(), 3u);

    for (const auto& ask : {navigateTo("https://b.test/", NavigateWhere::NewTab), navigateTo("mailto:x@y.test", NavigateWhere::OtherApp)})
        child().send(ask);
    ASSERT_TRUE(until([&] { return consoleSays("another application"); }));
    EXPECT_EQ(newsOf<PagePopupBlocked>().size(), 1u);
    EXPECT_EQ(newsOf<PageNavigation>().size(), 3u);
    page->input(key(NXRender::KeyCode::Enter));
    child().send(navigateTo("mailto:x@y.test", NavigateWhere::OtherApp));
    ASSERT_TRUE(until([&] { return newsOf<PageNavigation>().size() == 4; }));
}

TEST_F(RemotePageTest, S5_OneClickIsOnePress) {
    openPage();
    const PP::NavigateRequest ad = navigateTo("https://ads.test/", NavigateWhere::NewTab);
    page->input(mouse(InputKind::Down));
    child().send(ad);
    ASSERT_TRUE(until([&] { return newsOf<PageNavigation>().size() == 1; }));
    page->input(mouse(InputKind::Up));
    child().send(ad);
    ASSERT_TRUE(until([&] { return !newsOf<PagePopupBlocked>().empty(); }));
    EXPECT_EQ(newsOf<PageNavigation>().size(), 1u);
}

TEST_F(RemotePageTest, S5_AHeldPressLastsFromItsRelease) {
    openPage();
    double now = 1000;
    UA::setClock([&] { return now; });
    page->input(mouse(InputKind::Down));
    now += 5000;
    EXPECT_FALSE(UA::hasTransientActivation(page->tabId()));
    page->input(mouse(InputKind::Up));
    EXPECT_TRUE(UA::consume(page->tabId()));
    // Used, a release brings nothing back
    page->input(mouse(InputKind::Up));
    EXPECT_FALSE(UA::hasTransientActivation(page->tabId()));
    UA::setClock({});
}

TEST_F(RemotePageTest, S5_ATabBehindWaits) {
    openPage();
    page->show({false, false, false}, false);
    child().send(navigateTo("https://b.test/1"));
    child().send(navigateTo("https://b.test/2"));
    child().send(navigateTo("https://b.test/", NavigateWhere::NewTab));
    settle();
    EXPECT_TRUE(news.empty());
    page->show({true, true, true}, true);
    ASSERT_TRUE(until([&] { return !newsOf<PageNavigation>().empty(); }));
    EXPECT_EQ(newsOf<PageNavigation>().size(), 1u);
    EXPECT_EQ(newsOf<PageNavigation>()[0].url, "https://b.test/2");
}

TEST_F(RemotePageTest, SchemesAPageMayNotGoTo) {
    openPage();
    page->input(mouse(InputKind::Down));
    for (const char* url : {"file:///etc/passwd", "zepra://settings", "javascript:alert(1)", "data:text/html,x", "about:blank", "ssh://x"})
        for (const auto where : {NavigateWhere::Here, NavigateWhere::NewTab, NavigateWhere::OtherApp}) child().send(navigateTo(url, where));
    child().send(navigateTo("https://b.test/", NavigateWhere::OtherApp));
    settle(150ms);
    EXPECT_TRUE(newsOf<PageNavigation>().empty());
    EXPECT_TRUE(newsOf<PagePopupBlocked>().empty());
    EXPECT_TRUE(consoleSays("Not allowed to open"));
}

TEST_F(RemotePageTest, S9_OnlyTheTypesOfForms) {
    openPage();
    PP::NavigateRequest form = navigateTo("https://b.test/");
    form.post = true;
    form.contentType = "application/x-www-form-urlencoded";
    form.uploadId = upload("a=1");
    child().send(form);
    ASSERT_TRUE(until([&] { return !newsOf<PageNavigation>().empty(); }));
    EXPECT_EQ(newsOf<PageNavigation>()[0].body, "a=1");
    // encode() has the same rule: the type is changed in the bytes
    form.contentType = "text/plain";
    form.uploadId = 0;
    std::vector<uint8_t> bytes = PP::encode(form);
    const std::string type = "text/plain";
    const auto at = std::search(bytes.begin(), bytes.end(), type.begin(), type.end());
    ASSERT_NE(at, bytes.end());
    std::copy_n("text/jason", type.size(), at);
    child().events->sendWaiting(MessageType::NavigateRequest, bytes, 1s);
    EXPECT_TRUE(failsWith(PageFailure::Protocol));
}

TEST(BrowserUrlTest, S6_OnlyTheBrowsersOwnSerialisation) {
    const std::pair<const char*, const char*> good[] = {
        {"HTTPS://User:Word@A.Test:443/x y", "https://a.test/x%20y"},
        {"https://a.test:08443/", "https://a.test:8443/"},
        {"https://a.test\\b\\c?d\\e#f\\g", "https://a.test/b/c?d%5Ce#f%5Cg"},
        {"https://a.test/\xE2\x80\xAEmoc", "https://a.test/%E2%80%AEmoc"},
        {"https://a.test/\xC2\xA0#\xE2\x80\x8B", "https://a.test/%C2%A0#%E2%80%8B"},
        {"https://a.test/\xC3\xA9", "https://a.test/\xC3\xA9"},
        {"https://a.test/?q=\x7F", "https://a.test/?q=%7F"},
        {"https://[::1]:8080/", "https://[::1]:8080/"},
        {"mailto:a@b.test", "mailto:a@b.test"},
        {"https://a.test/\u3164\u2800\uFFA0x", "https://a.test/%E3%85%A4%E2%A0%80%EF%BE%A0x"},
        {"https://a.test/\u034F?\uFE0F#\U000E0041", "https://a.test/%CD%8F?%EF%B8%8F#%F3%A0%81%81"},
    };
    for (const auto& [text, want] : good) EXPECT_EQ(browserUrl(text).value_or("(none)"), want) << text;
    for (const char* text : {"", "x", "/x", "https://", "https://evil.test:www.bank.test/", "https://a.test:99999/", "https://a.test:0/",
                             "https://a b.test/", "https://a.test%00.b.test/", "https://a<b.test/"})
        EXPECT_FALSE(browserUrl(text)) << text << " -> " << *browserUrl(text);
    // What is seen is as location.href in the page has it
    for (const std::string text : {"https://a.test/\u00E9\u4E2D?\u0939#\u0416", "https://a.test/%C3%A9/a%20b", "https://a.test/\U0001F600"})
        EXPECT_EQ(browserUrl(text), Zepra::WebCore::PageUrl::parse(text).href());
    // Labels are at most 63 long, and are not encoded first to find that out
    std::string label;
    for (uint32_t c = 0x4E00; label.size() < 63 * 3; ++c)
        label += {static_cast<char>(0xE0 | c >> 12), static_cast<char>(0x80 | (c >> 6 & 63)), static_cast<char>(0x80 | (c & 63))};
    EXPECT_FALSE(browserUrl("https://" + label + "/")) << "too long once it is encoded";
    EXPECT_TRUE(browserUrl("https://" + std::string(63, 'a') + ".test/"));
    EXPECT_FALSE(browserUrl("https://" + std::string(64, 'a') + ".test/"));
    std::string many;
    for (int i = 0; i < 50; ++i) many += label;
    const auto start = Clock::now();
    for (int i = 0; i < 50; ++i) EXPECT_FALSE(browserUrl("https://" + many + "/"));
    EXPECT_LT(Clock::now() - start, 2s);
    EXPECT_FALSE(browserUrl("https://a.test/" + std::string(PP::kMostUrl, 'x')));
    EXPECT_FALSE(browserUrl("https://a.test/" + std::string(PP::kMostUrl / 2, ' ') + "x")) << "longer once it is encoded";
}

TEST_F(RemotePageTest, S6_HistoryStaysInItsOriginAndHasALimit) {
    wiring.limits.stateBytes = 1000;
    openPage();
    const auto update = [&](const std::string& url, bool push, const std::string& state = {}) {
        PP::HistoryUpdate message;
        message.push = push;
        message.url = url;
        message.hasState = !state.empty();
        if (message.hasState) message.uploadId = upload(state);
        child().send(message);
        settle(20ms);
    };
    update("https://u@a.test/new page", true, std::string(600, 's'));
    ASSERT_EQ(newsOf<PageHistoryEntry>().size(), 1u);
    EXPECT_EQ(newsOf<PageHistoryEntry>()[0].url, "https://a.test/new%20page");
    EXPECT_EQ(newsOf<PageHistoryEntry>()[0].state->size(), 600u);
    EXPECT_EQ(frames.lookup(page->token())->documentUrl, "https://a.test/new%20page");

    update("https://b.test/", true);
    update("https://a.test:444/", false);
    EXPECT_EQ(newsOf<PageHistoryEntry>().size(), 1u);
    EXPECT_EQ(frames.lookup(page->token())->documentUrl, "https://a.test/new%20page");

    update("https://a.test/2", true, std::string(600, 't'));
    ASSERT_EQ(newsOf<PageHistoryEntry>().size(), 2u);
    EXPECT_FALSE(newsOf<PageHistoryEntry>()[1].state) << "over the limit";
    news.clear();   // the entries are gone
    update("https://a.test/3", true, std::string(600, 'u'));
    ASSERT_EQ(newsOf<PageHistoryEntry>().size(), 1u);
    EXPECT_TRUE(newsOf<PageHistoryEntry>()[0].state);

    page->showEntry("https://a.test/new%20page", std::make_shared<const std::string>("state"), true, 5, 4);
    ASSERT_TRUE(until([&] { return child().all<PP::ShowEntry>().size() == 1; }));
    const auto entry = child().all<PP::ShowEntry>()[0];
    EXPECT_EQ(bodyOf({entry.stateId, entry.stateSize, ""}), "state");
    EXPECT_EQ(frames.lookup(page->token())->documentUrl, "https://a.test/new%20page");
}

TEST_F(RemotePageTest, S14_CopyOnlyWhenTheUserCopiesAndNothingWhileLocked) {
    wiring.limits.copyAnswer = 100ms;
    openPage();
    const auto copy = [&](const std::string& text) {
        child().send(PP::CopyText{upload(text), text.size()});
        settle(20ms);
    };
    copy("unasked");
    EXPECT_TRUE(newsOf<PageCopy>().empty());
    page->edit({PP::EditKind::Copy, ""});
    copy("ask\xff" "ed");   // (repaired: a clipboard takes text)
    copy("again");
    ASSERT_EQ(newsOf<PageCopy>().size(), 1u);
    EXPECT_EQ(newsOf<PageCopy>()[0].text, "ask\xEF\xBF\xBD" "ed");
    page->input(key(NXRender::KeyCode::C, PP::kCtrl));
    std::this_thread::sleep_for(150ms);
    copy("late");
    EXPECT_EQ(newsOf<PageCopy>().size(), 1u);

    theHost().setLocked(true);
    page->input(key(NXRender::KeyCode::C, PP::kCtrl));
    copy("locked");
    child().send(navigateTo("https://b.test/"));
    child().send(navigateTo("https://b.test/", NavigateWhere::NewTab));
    child().send(PP::HistoryTraverse{-1});
    child().send(PP::UnhandledKey{child().all<PP::InputEvent>().back().sequence});
    settle();
    EXPECT_EQ(news.size(), 1u);
}

TEST_F(RemotePageTest, TheConsoleHasALimit) {
    openPage();
    for (int i = 0; i < 1000; ++i) child().send(PP::ConsoleLine{PP::ConsoleLevel::Log, "line", "", 1});
    settle(100ms);
    EXPECT_GE(news.size(), 201u);
    EXPECT_LE(news.size(), 402u);   // (a second may end in between)
    EXPECT_TRUE(consoleSays("left out"));
}

TEST_F(RemotePageTest, WhatItSaysOfItselfIsOnlyText) {
    openPage();
    child().send(PP::Title{"a\nb\x1b[0m"});
    child().send(PP::ScrollState{500, 100});
    child().send(PP::LoadState{false, true});
    child().send(PP::Cursor{true});
    ASSERT_TRUE(until([&] { return page->look().overLink; }));
    EXPECT_EQ(page->look().title, "a b [0m");
    EXPECT_EQ(page->look().scrollY, 100);
    EXPECT_FALSE(page->look().loading);
}

// ---------------------------------------------------------------------------
// Pictures, floods, and pages that do not read
// ---------------------------------------------------------------------------

TEST_F(RemotePageTest, S7_PicturesOnlyFromBuffersThePageHas) {
    openPage();
    page->resize({10, 20, 1, 1});
    ASSERT_TRUE(until([&] { return child().all<PP::SurfaceBuffer>().size() == 2; }));
    std::vector<Ipc::SharedMemory> memory;
    for (auto& message : child().got) {
        PP::SurfaceBuffer buffer;
        if (message.type != MessageType::SurfaceBuffer || !PP::decode(message.payload, buffer)) continue;
        auto mapped = Ipc::SharedMemory::map(std::move(message.descriptor), buffer.size, Ipc::SharedMemory::Access::ReadWrite);
        ASSERT_TRUE(mapped);
        memory.push_back(std::move(*mapped));
    }
    ASSERT_EQ(memory.size(), 2u);
    EXPECT_EQ(page->picture(), 0u);
    memory[0].data()[0] = 11;
    memory[1].data()[0] = 22;
    child().send(PP::FrameReady{1, 0});
    child().send(PP::FrameReady{1, 1});
    settle();
    int width = 0, height = 0;
    EXPECT_NE(page->picture(&width, &height), 0u);
    EXPECT_EQ(width, 10);
    EXPECT_EQ(height, 20);
    ASSERT_EQ(uploads.size(), 1u) << "only the newest is worth showing";
    EXPECT_EQ(uploads[0].first, 22);
    ASSERT_TRUE(until([&] { return child().all<PP::FrameDone>().size() == 2; }));
    child().send(PP::FrameReady{1, 0});   // it has it again
    settle();
    EXPECT_EQ(page->failure(), PageFailure::None);
    child().send(PP::FrameReady{1, 0});
    EXPECT_TRUE(failsWith(PageFailure::Protocol));
}

TEST_F(RemotePageTest, S7_AGenerationItLeftIsGone) {
    openPage();
    page->resize({10, 10, 1, 1});
    page->resize({20, 20, 1, 1});
    for (uint32_t side = 21; side < 60; ++side) page->resize({side, side, 1, 1});
    settle();
    EXPECT_EQ(child().all<PP::SurfaceBuffer>().size(), 4u) << "two sizes at most until it draws";
    child().send(PP::FrameReady{2, 0});
    settle();
    EXPECT_NE(page->picture(), 0u);
    ASSERT_TRUE(until([&] { return child().all<PP::SurfaceBuffer>().size() == 6; }));
    EXPECT_EQ(child().all<PP::SurfaceBuffer>().back().width, 59u);
    child().send(PP::FrameReady{1, 0});
    EXPECT_TRUE(failsWith(PageFailure::Protocol));
}

TEST_F(RemotePageTest, S7_AFloodEndsIt) {
    openPage();
    std::thread flood([this, &mine = child()] {
        const auto payload = PP::encode(PP::Cursor{true});
        for (int i = 0; i < 200000 && !mine.events->closed(); ++i) mine.events->sendWaiting(MessageType::Cursor, payload, 1s);
    });
    // The other page's calls are still answered in between
    const bool failed = failsWith(PageFailure::Protocol);
    child().events->close();
    flood.join();
    EXPECT_TRUE(failed);
    EXPECT_NE(page->failureDetail().find("too many"), std::string::npos);
}

// ---------------------------------------------------------------------------
// One page and the others
// ---------------------------------------------------------------------------

// (sanitizers make the browser's side many times slower, and the flood with it)
#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(undefined_behavior_sanitizer)
#define ZEPRA_TEST_SANITIZED 1
#endif
#endif
#if defined(ZEPRA_TEST_SANITIZED) || defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr auto kSoon = 1000ms;
#else
constexpr auto kSoon = 50ms;
#endif

TEST_F(RemotePageTest, FloodOfAddressesLeavesTimeForOthers) {
    std::string host;   // characters that are all different: the slowest for punycode
    for (uint32_t c = 0x4E00; host.size() + 3 < 32000; ++c)
        host += {static_cast<char>(0xE0 | c >> 12), static_cast<char>(0x80 | (c >> 6 & 63)), static_cast<char>(0x80 | (c & 63))};
    const auto payload = PP::encode(navigateTo("https://" + host + "/"));
    EXPECT_LT(slowestCookie(5, [&](Child& mine, const std::atomic<bool>& stop) {
        while (!stop && !mine.events->closed()) mine.events->sendWaiting(MessageType::NavigateRequest, payload, 50ms);
    }), kSoon);
}

TEST_F(RemotePageTest, FloodOfCopiesLeavesTimeForOthers) {
    EXPECT_LT(slowestCookie(5, [](Child& mine, const std::atomic<bool>& stop) {
        const std::string piece(PP::kBodyPiece, '\xff');
        for (uint32_t id = 1; !stop; ++id) {
            for (int i = 0; i < 1000; ++i) {
                const uint64_t call = mine.call(PP::UploadChunk{id, piece, i == 999});
                if (!waitFor(mine, call, stop)) return;
            }
            mine.events->sendWaiting(MessageType::CopyText, PP::encode(PP::CopyText{id, 1000 * PP::kBodyPiece}), 1s);
        }
    }), kSoon);
}

TEST_F(RemotePageTest, FloodOfPoliciesLeavesTimeForOthers) {
    std::string text = "frame-src";
    while (text.size() + 2 <= PP::kMostPolicyText) text += " a";
    EXPECT_LT(slowestCookie(5, [&](Child& mine, const std::atomic<bool>& stop) {
        while (!stop) {
            std::vector<uint64_t> calls;
            for (int i = 0; i < 50; ++i) calls.push_back(mine.call(PP::DocumentPolicies{1, {text}}));
            for (const uint64_t call : calls)
                if (!waitFor(mine, call, stop)) return;
        }
    }), kSoon);
}

TEST(PolicyTest, ManyDirectivesTakeLittleTime) {
    std::string text;
    for (int i = 0; i < 200'000; ++i) text += "x" + std::to_string(i) + ";";
    const auto start = Clock::now();
    const auto policy = FramePolicy::parsePolicy(text + "frame-src a; frame-src b; sandbox x; sandbox");
    EXPECT_LT(Clock::now() - start, 2s);
    EXPECT_EQ(policy.frameSources, FramePolicy::ContentPolicy::Sources{"a"});
    EXPECT_EQ(policy.sandbox, "x");
}

TEST_F(RemotePageTest, StorageCallsLeaveTheMainThreadTime) {
    openPage();
    PP::StorageOp op{1, PP::StorageOpKind::Set, PP::StorageArea::Local, "key", "", 0, 0};
    op.uploadId = upload(std::string(5'000'000, 'v'));
    EXPECT_TRUE(answerTo<PP::StorageOpAnswer>(child().call(op)).ok);
    std::vector<uint64_t> calls;
    for (int i = 0; i < 60; ++i) {
        op = {1, i % 2 ? PP::StorageOpKind::Get : PP::StorageOpKind::Set, PP::StorageArea::Local, i % 2 ? "key" : "n",
              i % 2 ? "" : std::to_string(i), 0, 0};
        calls.push_back(child().call(op));
    }
    std::this_thread::sleep_for(100ms);   // the io thread has passed them on
    const int before = wakes;
    theHost().runMainThreadCalls();
    child().read();
    std::this_thread::sleep_for(30ms);
    child().read();
    EXPECT_LT(std::count_if(calls.begin(), calls.end(), [&](uint64_t call) { return child().answers.count(call); }), 60)
        << "all in one go";
    EXPECT_GT(wakes, before) << "nobody comes back for the others";
    for (const uint64_t call : calls) {
        ASSERT_EQ(statusOf(call), RpcStatus::Ok);
        const auto answer = answerTo<PP::StorageOpAnswer>(call);
        if (answer.body.id != 0) child().call(PP::FetchCancel{0, answer.body.id});
    }
    op = {1, PP::StorageOpKind::Get, PP::StorageArea::Local, "n", "", 0, 0};
    EXPECT_EQ(bodyOf(answerTo<PP::StorageOpAnswer>(child().call(op)).body), "58") << "not in their order";
}

// ---------------------------------------------------------------------------
// What a page makes the browser hold
// ---------------------------------------------------------------------------

TEST_F(RemotePageTest, UploadsCountUntilTheirRequestIsOver) {
    wiring.limits.uploadBytes = 5'000'000;
    openPage();
    fetch = [&](FrameToken, const Broker::PageRequest& request, int, std::string*) {
        gate.pass();
        Broker::PageResponse response;
        response.status = 200;
        response.body = std::to_string(request.body.size());
        return response;
    };
    const std::string piece(PP::kBodyPiece, 'u');
    std::vector<uint64_t> calls;
    const auto post = [&](uint32_t id) {
        for (int i = 0; i < 33; ++i)
            if (statusOf(child().call(PP::UploadChunk{id, piece, i == 32})) != RpcStatus::Ok) return false;
        PP::FetchRequest ask = fetchOf(kUrl, id);
        ask.method = "POST";
        ask.uploadId = id;
        calls.push_back(child().call(ask));
        return true;
    };
    EXPECT_TRUE(post(1));
    EXPECT_TRUE(post(2));
    EXPECT_FALSE(post(3)) << "4 MB are still held";
    ASSERT_TRUE(until([&] { return gate.inside == 2; }));
    EXPECT_EQ(statusOf(child().call(PP::FetchCancel{1, 0})), RpcStatus::Ok);
    EXPECT_FALSE(post(4)) << "a cancelled request that runs holds its own too";
    gate.open();
    EXPECT_EQ(answerTo<PP::FetchAnswer>(calls[1]).body.first, std::to_string(33 * PP::kBodyPiece));
    drain();
    settle();
    EXPECT_TRUE(post(5));
    EXPECT_EQ(page->failure(), PageFailure::None);
}

TEST_F(RemotePageTest, TheCopiesOfAnUploadCountWhileItIsSent) {
    wiring.limits.copyBytes = 40'000'000;
    openPage();
    std::set<size_t> sizes;
    fetch = [&](FrameToken, const Broker::PageRequest& request, int, std::string*) {
        gate.pass();
        std::lock_guard lock(mutex);
        sizes.insert(request.body.size());
        return Broker::PageResponse{};
    };
    std::vector<uint64_t> calls;
    const auto post = [&](uint32_t id, size_t bytes) {
        PP::FetchRequest ask = fetchOf(kUrl, id);
        ask.method = "POST";
        ask.uploadId = upload(std::string(bytes, 'u'));
        calls.push_back(child().call(ask));
    };
    for (uint32_t id = 1; id <= 3; ++id) post(id, 4'000'000 + id);
    settle(100ms);
    EXPECT_EQ(gate.inside, 1) << "the copies of two are more than there may be";
    for (uint32_t id = 4; id <= 6; ++id) post(id, 100 + id);
    EXPECT_TRUE(until([&] { return gate.inside == 4; })) << "small ones go on";
    gate.open();
    for (const uint64_t call : calls) EXPECT_EQ(statusOf(call), RpcStatus::Ok);
    EXPECT_EQ(sizes.size(), 6u);
    EXPECT_EQ(page->failure(), PageFailure::None);
}

TEST_F(RemotePageTest, TheLargestUploadHasRoomForItsCopies) {
    EXPECT_GT(wiring.limits.copyBytes, 5 * uint64_t(PP::kMostUpload));
}

TEST_F(RemotePageTest, CopiesOfUploadsRefuseNothingElse) {
    // What is held is 20 MB of uploads and 5 MB of answers; the copies come to 100 MB
    wiring.limits.processBytes = 30'000'000;
    wiring.limits.copyBytes = 50'000'000;
    openPage();
    fetch = [&](FrameToken, const Broker::PageRequest& request, int, std::string*) {
        Broker::PageResponse response;
        response.status = 200;
        if (request.body.empty()) response.body.assign(1'000'000, 'a');
        else gate.pass();
        return response;
    };
    std::vector<uint64_t> posts;
    for (uint32_t id = 1; id <= 5; ++id) {
        PP::FetchRequest ask = fetchOf(kUrl, id);
        ask.method = "POST";
        ask.uploadId = upload(std::string(4'000'000, 'u'));
        posts.push_back(child().call(ask));
    }
    ASSERT_TRUE(until([&] { return gate.inside == 2; }));
    for (uint32_t id = 6; id <= 10; ++id)
        EXPECT_EQ(bodyOf(answerTo<PP::FetchAnswer>(child().call(fetchOf(kUrl, id))).body).size(), 1'000'000u);
    gate.open();
    for (const uint64_t call : posts) EXPECT_EQ(statusOf(call), RpcStatus::Ok);
}

TEST_F(RemotePageTest, PoliciesAreCountedWithThoseTakenOver) {
    openPage();
    std::string text = "frame-src";
    while (text.size() + 2 <= PP::kMostPolicyText / 64) text += " a";
    const PP::DocumentPolicies many{1, std::vector<std::string>(64, text)};
    uint32_t doc = 1;
    size_t made = 0;
    for (; made < 20; ++made) {
        PP::DocumentPolicies more = many;
        more.doc = doc;
        if (statusOf(child().call(more)) != RpcStatus::Ok) break;
        doc = answerTo<PP::LocalDocumentAnswer>(child().call(PP::LocalDocument{1, doc, false})).doc;
    }
    EXPECT_EQ(made, 2u);
    // Refused once, for good
    EXPECT_EQ(statusOf(child().call(PP::DocumentPolicies{doc, {"frame-src b"}})), RpcStatus::Refused);
    EXPECT_EQ(page->failure(), PageFailure::None);
}

TEST_F(RemotePageTest, APageWithAHundredFrames) {
    openPage();
    // Each has the blank page it starts with until its own document is there
    for (int i = 0; i < 100; ++i) EXPECT_NE(answerTo<PP::LocalDocumentAnswer>(child().call(PP::LocalDocument{1, 1, false})).doc, 0u);
    std::vector<uint32_t> shown;
    for (int i = 0; i < 100; ++i) {
        const auto frame = answerTo<PP::FrameDocumentAnswer>(child().call(frameAt("https://a.test/" + std::to_string(i))));
        ASSERT_EQ(frame.kind, PP::FrameDocumentAnswer::Kind::Document) << i;
        shown.push_back(frame.doc);
    }
    PP::StorageOp op{1, PP::StorageOpKind::Set, PP::StorageArea::Local, "key", "v", 0, 0};
    EXPECT_TRUE(answerTo<PP::StorageOpAnswer>(child().call(op)).ok);
    ASSERT_TRUE(until([&] { return child().all<PP::StorageChanged>().size() == 200; }));
    op = {shown.back(), PP::StorageOpKind::TakeChanges, PP::StorageArea::Local, "", "", 0, 0};
    std::vector<PP::StorageChange> changes;
    ASSERT_TRUE(PP::unpackChanges(bodyOf(answerTo<PP::StorageOpAnswer>(child().call(op)).body), changes));
    EXPECT_EQ(changes.size(), 1u);
    // There is an end to it, and a document that goes makes room
    size_t more = 0;
    while (more < 1000 && statusOf(child().call(PP::LocalDocument{1, 1, false})) == RpcStatus::Ok) ++more;
    EXPECT_EQ(201 + more, 256u);
    child().send(PP::DocumentGone{shown[0]});
    ASSERT_TRUE(until([&] { return revoked == 1; }));
    EXPECT_EQ(statusOf(child().call(PP::LocalDocument{1, 1, false})), RpcStatus::Ok);
}

TEST_F(RemotePageTest, BodiesUnderWayCount) {
    wiring.limits.processBytes = 20'000'000;
    openPage();
    std::mutex counting;
    uint64_t now = 0, most = 0;
    fetch = [&](FrameToken, const Broker::PageRequest&, int, std::string*) {
        Broker::PageResponse response;
        response.status = 200;
        // As a transport that can stop
        while (response.body.size() < 10'000'000 && pageBodyGrows(response.body.size() + 1'000'000)) {
            response.body.append(1'000'000, 'b');
            std::lock_guard lock(counting);
            most = std::max(most, now += 1'000'000);
        }
        gate.pass();
        std::lock_guard lock(counting);
        now -= response.body.size();
        return response;
    };
    std::vector<uint64_t> calls;
    for (uint32_t i = 1; i <= 10; ++i) calls.push_back(child().call(fetchOf(kUrl, i)));
    ASSERT_TRUE(until([&] { return gate.inside == 10; }));
    EXPECT_LE(most, 20'000'000u);
    EXPECT_GE(most, 15'000'000u);
    gate.open();
    for (const uint64_t call : calls) {
        // Nothing that was cut short is given out as a whole
        if (statusOf(call) == RpcStatus::Ok) {
            const auto answer = answerTo<PP::FetchAnswer>(call);
            EXPECT_EQ(answer.body.size, 10'000'000u);
            child().call(PP::FetchCancel{0, answer.body.id});
        }
    }
    settle();
    EXPECT_EQ(answerTo<PP::FetchAnswer>(child().call(fetchOf(kUrl, 11))).body.size, 10'000'000u);
}

TEST_F(RemotePageTest, NobodyWantsTheBodyOfACancelledRequest) {
    openPage();
    std::atomic<bool> stopped{false};
    fetch = [&](FrameToken, const Broker::PageRequest&, int, std::string*) {
        ++gate.inside;
        while (pageBodyGrows(1)) std::this_thread::sleep_for(1ms);
        stopped = true;
        return Broker::PageResponse{};
    };
    child().call(fetchOf(kUrl, 1));
    ASSERT_TRUE(until([&] { return gate.inside == 1; }));
    settle(20ms);
    EXPECT_FALSE(stopped);
    child().call(PP::FetchCancel{1, 0});
    EXPECT_TRUE(until([&] { return stopped.load(); }));
    child().call(fetchOf(kUrl, 2));
    ASSERT_TRUE(until([&] { return gate.inside == 2; }));
    stopped = false;
    page.reset();
    EXPECT_TRUE(until([&] { return stopped.load(); }));
    EXPECT_TRUE(pageBodyGrows(PP::kMostBody + 1)) << "a thread that works for no page";
}

TEST_F(RemotePageTest, AllProcessesHaveALimitAndEachHasALittle) {
    wiring.limits.processBytes = 20'000'000;
    wiring.limits.allBytes = 22'000'000;
    wiring.limits.leastBytes = 6'000'000;
    size_t size = 0;
    fetch = [&](FrameToken, const Broker::PageRequest&, int, std::string*) {
        Broker::PageResponse response;
        response.status = 200;
        response.body = std::string(size, 'b');
        return response;
    };
    auto first = open("https://a.test/", 1);
    size = 18'000'000;
    const auto big = answerTo<PP::FetchAnswer>(child().call(fetchOf("https://a.test/", 1)));
    openPage("https://b.test/");
    size = 10'000'000;
    EXPECT_EQ(statusOf(child().call(fetchOf("https://b.test/", 1))), RpcStatus::Failed);
    size = 4'000'000;
    EXPECT_EQ(statusOf(child().call(fetchOf("https://b.test/", 2))), RpcStatus::Ok) << "the other page left it nothing";
    EXPECT_EQ(statusOf(child().call(fetchOf("https://b.test/", 3))), RpcStatus::Failed);
    children[0]->call(PP::FetchCancel{0, big.body.id});
    settle();
    EXPECT_EQ(statusOf(child().call(fetchOf("https://b.test/", 4))), RpcStatus::Ok);
}

// ---------------------------------------------------------------------------

TEST_F(RemotePageTest, S5_AHeldKeyIsOnePress) {
    openPage();
    page->input(key(NXRender::KeyCode::Down));
    for (int i = 0; i < 5; ++i) {
        PP::InputEvent again = key(NXRender::KeyCode::Down);
        again.repeat = true;
        page->input(again);
        child().send(navigateTo("https://ads.test/", NavigateWhere::NewTab));
        ASSERT_TRUE(until([&] { return news.size() == size_t(i + 1); }));
    }
    EXPECT_EQ(newsOf<PageNavigation>().size(), 1u);
    EXPECT_EQ(newsOf<PagePopupBlocked>().size(), 4u);
}

TEST_F(RemotePageTest, ACallBeforeReadyEndsIt) {
    page = theHost().start(1);
    page->show({true, true, true}, true);
    jar.setCookie("a=secret", kUrl, {});
    ASSERT_TRUE(page->commit(documentAt(kUrl)));
    const uint64_t call = child().call(PP::CookieGet{1});
    EXPECT_TRUE(failsWith(PageFailure::Protocol));
    EXPECT_EQ(child().answers.count(call), 0u);
}

TEST_F(RemotePageTest, S7_APageThatSaysNothingNewIsNotPainted) {
    openPage();
    child().send(PP::Cursor{true});
    ASSERT_TRUE(until([&] { return page->look().overLink; }));
    int before = frameWakes;
    for (int i = 0; i < 100; ++i) child().send(PP::Cursor{true});
    settle();
    EXPECT_EQ(frameWakes, before);
    child().send(PP::Cursor{false});
    settle();
    EXPECT_GT(frameWakes, before);

    page->show({false, false, false}, false);
    settle();
    before = frameWakes;
    const int others = wakes;
    for (int i = 0; i < 100; ++i) child().send(PP::ScrollState{0, 1000.0f + i});
    child().send(PP::ConsoleLine{PP::ConsoleLevel::Log, "line", "", 1});
    settle();
    EXPECT_EQ(frameWakes, before) << "a tab behind";
    EXPECT_GT(wakes, others);
    EXPECT_TRUE(until([&] { return page->look().pageHeight == 1099; }));
    EXPECT_EQ(frameWakes, before) << "a tab behind";
    child().send(PP::Title{"new"});
    EXPECT_TRUE(until([&] { return page->look().title == "new"; }));
    EXPECT_GT(frameWakes, before) << "the strip of tabs shows it";
}

TEST_F(RemotePageTest, S7_ATabBehindHasATurnNowAndThen) {
    openPage();
    page->show({false, false, false}, false);
    settle(600ms);
    const int frames = frameWakes, others = wakes;
    std::atomic<bool> stop{false};
    std::thread flood([&, &mine = child()] {
        for (int i = 0; !stop; ++i) {
            mine.send(PP::Title{std::to_string(i)});
            mine.send(PP::ConsoleLine{PP::ConsoleLevel::Log, "line", "", 1});
            mine.send(navigateTo("https://ads.test/", NavigateWhere::NewTab));
            std::this_thread::sleep_for(1ms);
        }
        mine.send(PP::Title{"the last"});
    });
    // (not settle(): the page's end is read by its own thread)
    const auto end = Clock::now() + 2s;
    int turns = 0;
    while (Clock::now() < end) {
        theHost().runMainThreadCalls();
        turns += !page->takeNews().empty();
        std::this_thread::sleep_for(1ms);
    }
    stop = true;
    flood.join();
    EXPECT_GE(turns, 2);
    EXPECT_LE(turns, 5);
    EXPECT_LE(frameWakes - frames, 5);
    EXPECT_LE(wakes - others, 20);
    EXPECT_TRUE(until([&] { return page->look().title == "the last"; }));
    // In front again it has its turn at once
    child().send(PP::Title{"now"});
    settle(20ms);
    page->show({true, true, true}, true);
    EXPECT_TRUE(until([&] { return page->look().title == "now"; }, 200ms));
    EXPECT_EQ(page->failure(), PageFailure::None);
}

TEST_F(RemotePageTest, S13_AnOldPictureDoesNotComeBack) {
    wiring.limits.oldPicture = 50ms;
    openPage();
    page->resize({10, 10, 1, 1});
    ASSERT_TRUE(until([&] { return child().all<PP::SurfaceBuffer>().size() == 2; }));
    child().send(PP::FrameReady{1, 0});
    ASSERT_TRUE(until([&] { return page->hasPainted(); }));
    auto second = open("https://b.test/", 1);
    second->adoptPicture(*page);
    EXPECT_NE(second->picture(), 0u);
    std::this_thread::sleep_for(60ms);
    settle(20ms);
    EXPECT_EQ(second->picture(), 0u);
    auto third = open("https://c.test/", 1);
    third->adoptPicture(*second);
    EXPECT_EQ(third->picture(), 0u);
}

TEST_F(RemotePageTest, S13_ThePageBeforeStaysForAMoment) {
    wiring.limits.oldPicture = 100ms;
    openPage();
    page->resize({10, 10, 1, 1});
    ASSERT_TRUE(until([&] { return child().all<PP::SurfaceBuffer>().size() == 2; }));
    child().send(PP::FrameReady{1, 0});
    ASSERT_TRUE(until([&] { return page->hasPainted(); }));
    const uint32_t texture = page->picture();
    auto next = open("https://b.test/");
    next->adoptPicture(*page);
    EXPECT_EQ(next->picture(), texture);
    EXPECT_FALSE(next->hasPainted());
    EXPECT_EQ(page->picture(), 0u);
    theHost().leave(std::move(page));
    const int before = frameWakes;
    std::this_thread::sleep_for(120ms);
    settle(20ms);
    EXPECT_EQ(next->picture(), 0u);
    EXPECT_GT(frameWakes, before);
    const int after = frameWakes;
    settle(50ms);
    EXPECT_LE(frameWakes - after, 2) << "it paints on and on";
    next.reset();
    EXPECT_TRUE(dropped.count(texture));
}

TEST_F(RemotePageTest, F18_WhatAPageMissesThatDoesNotRead) {
    openPage();
    // Not through until(), which reads
    for (int i = 0; i < 1000; ++i) {
        page->input(mouse(InputKind::Move, static_cast<float>(i)));
        theHost().runMainThreadCalls();
        page->input(mouse(InputKind::Down));
        page->input(mouse(InputKind::Up));
        page->show({true, true, i % 2 == 0}, true);
    }
    page->show({true, false, true}, true);
    EXPECT_EQ(page->failure(), PageFailure::None);
    ASSERT_TRUE(until([&] {
        const auto last = child().all<PP::Visibility>();
        return !last.empty() && last.back() == PP::Visibility{true, false, true};
    }));
    int moves = 0, downs = 0, ups = 0;
    uint64_t sequence = 0;
    for (const auto& event : child().all<PP::InputEvent>()) {
        EXPECT_GT(event.sequence, sequence);
        sequence = event.sequence;
        moves += event.kind == InputKind::Move;
        downs += event.kind == InputKind::Down;
        ups += event.kind == InputKind::Up;
    }
    EXPECT_EQ(downs, 1000);
    EXPECT_EQ(ups, 1000);
    EXPECT_LT(moves, 1000);
}

TEST_F(RemotePageTest, F18_WhatWaitsForAPageHasALimit) {
    openPage();
    const auto start = Clock::now();
    for (int i = 0; i < 6000; ++i) page->input(mouse(InputKind::Up));
    EXPECT_TRUE(failsWith(PageFailure::Stuck));
    openPage();
    PP::EditCommand paste{PP::EditKind::Paste, std::string(PP::kMostPaste, 'p')};
    for (size_t bytes = 0; bytes < 16 * 1024 * 1024; bytes += PP::kMostPaste) page->edit(paste);
    EXPECT_TRUE(failsWith(PageFailure::Stuck)) << "a few, but large";
    EXPECT_LT(Clock::now() - start, 10s) << "not because of the time";
}

TEST_F(RemotePageTest, F18_ReadingNowAndThenIsNotEnough) {
    wiring.limits.stuck = 400ms;
    openPage();
    for (int i = 0; i < 1500; ++i) page->input(mouse(InputKind::Up));
    ASSERT_EQ(page->failure(), PageFailure::None);
    // What it reads makes room for some that wait, but there are always more
    const auto start = Clock::now();
    Ipc::Message message;
    while (page->failure() == PageFailure::None && Clock::now() < start + 5s) {
        for (int i = 0; i < 10; ++i) {
            child().events->receive(message);
            page->input(mouse(InputKind::Up));
        }
        theHost().runMainThreadCalls();
        std::this_thread::sleep_for(10ms);
    }
    EXPECT_EQ(page->failure(), PageFailure::Stuck);
    EXPECT_LT(Clock::now() - start, 2s);
}

TEST_F(RemotePageTest, F18_OnlyTheLastEntryWaits) {
    wiring.limits.processBytes = 20'000'000;
    openPage();
    for (int i = 0; i < 1500; ++i) page->input(mouse(InputKind::Up));
    std::string last;
    for (int i = 0; i < 4000; ++i) {
        last = std::to_string(i) + std::string(10'000, 's');
        page->showEntry("https://a.test/" + std::to_string(i), std::make_shared<const std::string>(last), false, 0, 5);
    }
    ASSERT_EQ(page->failure(), PageFailure::None);
    ASSERT_TRUE(until([&] {
        const auto entries = child().all<PP::ShowEntry>();
        return !entries.empty() && entries.back().url == "https://a.test/3999";
    }));
    EXPECT_EQ(child().all<PP::ShowEntry>().size(), 1u);
    const PP::ShowEntry entry = child().all<PP::ShowEntry>().back();
    ASSERT_TRUE(entry.hasState) << "those nobody will read took the room";
    EXPECT_EQ(bodyOf({entry.stateId, entry.stateSize, ""}), last);
}

TEST_F(RemotePageTest, F18_APageThatNeverReadsIsEnded) {
    wiring.limits.stuck = 100ms;
    openPage();
    const auto end = Clock::now() + 5s;
    for (int i = 0; i < 3000; ++i) page->input(mouse(InputKind::Up));
    while (page->failure() == PageFailure::None && Clock::now() < end) {
        theHost().runMainThreadCalls();
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_EQ(page->failure(), PageFailure::Stuck);
}

// ---------------------------------------------------------------------------
// The end
// ---------------------------------------------------------------------------

TEST_F(RemotePageTest, F13_EndedProcessesAreCollectedWithoutWaiting) {
    openPage();
    const pid_t pid = child().pid;
    const FrameToken token = page->token();
    ASSERT_EQ(::kill(pid, 0), 0);
    const auto before = Clock::now();
    page.reset();
    EXPECT_LT(Clock::now() - before, 40ms);
    EXPECT_FALSE(frames.lookup(token));
    EXPECT_TRUE(until([&] { return ::kill(pid, 0) != 0; })) << "still there, or not collected";

    openPage();
    ::kill(child().pid, SIGKILL);
    child().events->close();
    child().rpc->close();
    EXPECT_TRUE(failsWith(PageFailure::Ended));
    EXPECT_TRUE(until([&] { return ::kill(child().pid, 0) != 0; }));
}

TEST_F(RemotePageTest, F17_LeavingEndsSoonAndWantsNothingMore) {
    wiring.limits.leaving = 200ms;
    openPage();
    const FrameToken token = page->token();
    const pid_t pid = child().pid;
    std::atomic<int> sent{0};
    fetch = [&](FrameToken, const Broker::PageRequest&, int, std::string*) {
        ++sent;
        return Broker::PageResponse{};
    };
    theHost().leave(std::move(page));
    settle(30ms);
    ASSERT_FALSE(child().all<PP::Visibility>().empty());
    EXPECT_FALSE(child().all<PP::Visibility>().back().visible);
    EXPECT_EQ(child().got.back().type, MessageType::Unload);
    EXPECT_TRUE(frames.lookup(token));
    PP::FetchRequest beacon = fetchOf(kUrl);
    EXPECT_EQ(statusOf(child().call(beacon)), RpcStatus::Refused);
    beacon.keepalive = true;
    EXPECT_EQ(statusOf(child().call(beacon)), RpcStatus::Ok);
    EXPECT_EQ(sent, 1);
    EXPECT_EQ(statusOf(child().call(frameAt("https://a.test/"))), RpcStatus::Refused);
    EXPECT_TRUE(until([&] { return ::kill(pid, 0) != 0; }, 2s));
    EXPECT_FALSE(frames.lookup(token));
}

TEST_F(RemotePageTest, AnswersForAPageThatIsGone) {
    openPage();
    fetch = [&](FrameToken, const Broker::PageRequest&, int, std::string*) {
        gate.pass();
        return Broker::PageResponse{};
    };
    document = [&](const Broker::DocumentRequest& request, const std::function<bool()>& wanted) {
        gate.pass();
        EXPECT_FALSE(wanted());
        Broker::DocumentAnswer answer;
        answer.status = 200;
        answer.url = request.url;
        return answer;
    };
    child().call(fetchOf(kUrl));
    child().call(frameAt("https://a.test/"));
    ASSERT_TRUE(until([&] { return gate.inside == 2; }));
    page.reset();
    gate.open();
    drain();
    EXPECT_TRUE(until([&] { return pageIds.empty(); }));
}

TEST_F(RemotePageTest, S14_WhatItPrintsHasItsNumberAndNoControlCharacters) {
    openPage();
    const std::string text = "one\x1b]0;evil\x07\r\ntwo\n" + std::string(5000, 'x') + "\nlast";
    ASSERT_EQ(::write(child().output.get(), text.data(), text.size()), static_cast<ssize_t>(text.size()));
    const std::string prefix = "[page " + std::to_string(child().pid) + "] ";
    ASSERT_TRUE(until([&] {
        std::lock_guard lock(mutex);
        return printed.find("two\n") != std::string::npos && printed.find("xxx\n") != std::string::npos;
    }));
    page.reset();
    ASSERT_TRUE(until([&] {
        std::lock_guard lock(mutex);
        return printed.find("last\n") != std::string::npos;
    }));
    std::lock_guard lock(mutex);
    EXPECT_EQ(printed.rfind(prefix + "one ]0;evil  \n" + prefix + "two\n", 0), 0u) << printed;
    for (size_t at = 0; at < printed.size(); at = printed.find('\n', at) + 1) EXPECT_EQ(printed.compare(at, prefix.size(), prefix), 0);
}
