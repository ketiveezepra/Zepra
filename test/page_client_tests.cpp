// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_client_tests.cpp
 * @brief A page process's side of the pipes: what it asks for, what it makes
 *        of the answers, and how it starts
 *
 * PageClient runs here against a browser that the test plays, on a thread of
 * its own. For the PageStart tests this program starts itself again as a page
 * process with the real sandbox. Those need Mesa's EGL and are skipped without
 * it; with CI set they fail instead.
 */

#include "page_client.hpp"
#include "page_start.hpp"

#include "html/html_parser.hpp"
#include "builtins/intl_datetime.hpp"
#include "nxfont.h"
#include "nxrender_cpp.h"
#include "page_process_sandbox.hpp"
#include "process_launcher.hpp"
#include "runtime/execution/Sandbox.h"
#include "scripting/indexeddb_calls.hpp"
#include "scripting/script_context.hpp"
#include "scripting/web_storage.hpp"

#include <gtest/gtest.h>

#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

// Viewport size the layout engine reads (zepra_browser.cpp defines these)
int g_width = 1280;
int g_height = 800;

using namespace Zepra::PageProcess;
using namespace std::chrono_literals;
namespace Ipc = Zepra::Ipc;
namespace Web = Zepra::WebCore;
namespace Broker = ZepraBrowser::Broker;
namespace PageSandbox = Zepra::PageSandbox;
using Ipc::Channel;
using Ipc::RpcStatus;
using Ipc::UniqueFd;
using Kind = FrameDocumentAnswer::Kind;

namespace {

constexpr Ipc::ChannelOptions kBrowserEvents{Ipc::Side::Browser, Ipc::Pipe::Events, Ipc::LockKind::Web};
constexpr Ipc::ChannelOptions kBrowserRpc{Ipc::Side::Browser, Ipc::Pipe::Rpc, Ipc::LockKind::Web};
constexpr Ipc::ChannelOptions kPageEvents{Ipc::Side::Page, Ipc::Pipe::Events, Ipc::LockKind::Web};
constexpr Ipc::ChannelOptions kPageRpc{Ipc::Side::Page, Ipc::Pipe::Rpc, Ipc::LockKind::Web};

/// Text that no two pieces of are alike
std::string longText(size_t size) {
    std::string text;
    while (text.size() < size) text += std::to_string(text.size()) + "\xFF,";
    text.resize(size);
    return text;
}

template <class T>
T decoded(const std::vector<uint8_t>& bytes) {
    T message;
    EXPECT_TRUE(decode(bytes, message)) << Ipc::ruleFor(static_cast<uint16_t>(T::kType))->name;
    return message;
}

/// The page's client, and the browser at the other end. `handle` gets every
/// call but BodyRead and UploadChunk, on the browser's thread.
struct Pipes {
    struct Call {
        MessageType type{};
        std::vector<uint8_t> body;
        std::function<void(RpcStatus, const std::vector<uint8_t>&)> answer;
        template <class T> T as() const { return decoded<T>(body); }
        template <class T> void ok(const T& message) const { answer(RpcStatus::Ok, encode(message)); }
        void ok() const { answer(RpcStatus::Ok, {}); }
        void refuse() const { answer(RpcStatus::Refused, {}); }
    };
    using Handler = std::function<void(const Call&)>;

    /// `idle` runs on the browser's thread, between the calls
    explicit Pipes(Handler handler, std::function<void()> idle = {}) : handle(std::move(handler)), idle(std::move(idle)) {
        UniqueFd ends[4];
        EXPECT_TRUE(Channel::makePair(ends[0], ends[1]) && Channel::makePair(ends[2], ends[3]));
        browserEvents = std::make_unique<Channel>(std::move(ends[0]), kBrowserEvents);
        pageEvents = std::make_unique<Channel>(std::move(ends[1]), kPageEvents);
        browserRpc = std::make_unique<Channel>(std::move(ends[2]), kBrowserRpc);
        pageRpc = std::make_unique<Channel>(std::move(ends[3]), kPageRpc);
        client = std::make_unique<PageClient>(*pageEvents, *pageRpc);
        thread = std::thread([this] { serve(); });
    }
    ~Pipes() {
        stop = true;
        thread.join();
        client.reset();
    }

    /// `body` in an answer, the rest of it to be read
    template <class T> T with(T answer, const std::string& body) {
        const uint32_t id = nextBody++;
        EXPECT_TRUE(startBody(answer, body, id));
        if (answer.body.id != 0) bodies[id] = body;
        return answer;
    }

    /// The next event of the page; one of type Hello when none comes
    Ipc::Message event() {
        Ipc::Message message;
        for (int i = 0; i < 500; ++i) {
            if (browserEvents->receive(message) == Ipc::ReceiveResult::Message) return message;
            pollfd wait{browserEvents->fd(), POLLIN, 0};
            ::poll(&wait, 1, 10);
        }
        message.type = MessageType::Hello;
        return message;
    }

    void serve() {
        while (!stop) {
            Ipc::Message message;
            while (browserRpc->receive(message) == Ipc::ReceiveResult::Message) {
                Ipc::RpcRequests::Request request;
                ASSERT_EQ(requests.accept(std::move(message), request), Ipc::RpcRequests::Accept::Ok);
                mostOpen = std::max<size_t>(mostOpen, requests.open());
                calls.push_back(request.type);
                one({request.type, std::move(request.body),
                     [this, id = request.id](RpcStatus status, const std::vector<uint8_t>& body) {
                         ASSERT_EQ(requests.answer(*browserRpc, id, status, body), Ipc::SendResult::Sent);
                     }});
            }
            if (idle) idle();
            pollfd wait{browserRpc->fd(), POLLIN, 0};
            ::poll(&wait, 1, 5);
        }
    }

    void one(const Call& call) {
        if (call.type == MessageType::BodyRead) {
            const auto read = call.as<BodyRead>();
            const auto body = bodies.find(read.bodyId);
            if (body == bodies.end() || read.offset >= body->second.size()) return call.refuse();
            const BodyReadAnswer answer{body->second.substr(read.offset, kBodyPiece)};
            if (read.offset + answer.piece.size() == body->second.size()) bodies.erase(body);
            return call.ok(answer);
        }
        if (call.type == MessageType::UploadChunk) {
            const auto chunk = call.as<UploadChunk>();
            EXPECT_FALSE(complete.count(chunk.uploadId));
            uploads[chunk.uploadId] += chunk.piece;
            if (chunk.last) complete[chunk.uploadId] = std::move(uploads[chunk.uploadId]);
            return call.ok();
        }
        handle(call);
    }

    long asked(MessageType type) const { return std::count(calls.begin(), calls.end(), type); }

    Handler handle;
    std::function<void()> idle;
    std::unique_ptr<Channel> browserEvents, pageEvents, browserRpc, pageRpc;
    std::unique_ptr<PageClient> client;
    Ipc::RpcRequests requests{64};
    std::atomic<size_t> mostOpen{0};
    std::vector<MessageType> calls;   // read these after a call returned
    std::map<uint32_t, std::string> bodies, uploads, complete;
    uint32_t nextBody = 1;
    std::atomic<bool> stop{false};
    std::thread thread;
};

void unexpected(const Pipes::Call& call) {
    ADD_FAILURE() << "asked for " << Ipc::ruleFor(static_cast<uint16_t>(call.type))->name;
    call.refuse();
}

Broker::PageRequest get(const std::string& url) {
    Broker::PageRequest request;
    request.url = url;
    return request;
}

} // namespace

// ---------------------------------------------------------------------------
// Requests
// ---------------------------------------------------------------------------

TEST(PageClientFetch, TheRequestAndTheAnswerArriveWhole) {
    FetchRequest seen;
    const std::string large = longText(200'000);
    Pipes* at = nullptr;
    Pipes pipes([&](const Pipes::Call& call) {
        seen = call.as<FetchRequest>();
        FetchAnswer answer;
        answer.status = 203;
        answer.statusText = "Fine";
        answer.headers = {{"Content-Type", "text/css"}, {"X-Raw", "\xFF"}};
        answer.url = "https://a.test/after";
        answer.tainted = true;
        call.ok(at->with(answer, seen.url == "/large" ? large : "small"));
    });
    at = &pipes;

    Broker::PageRequest request = get("/small");
    request.headers = {{"Accept", "text/css"}};
    request.destination = "style";
    request.mode = "no-cors";
    request.credentials = "include";
    const Broker::PageResponse response = pipes.client->fetch(7, request, 2, true);
    EXPECT_EQ(response.error, "");
    EXPECT_EQ(response.status, 203);
    EXPECT_EQ(response.statusText, "Fine");
    EXPECT_EQ(response.headers, (HeaderList{{"Content-Type", "text/css"}, {"X-Raw", "\xFF"}}));
    EXPECT_EQ(response.url, "https://a.test/after");
    EXPECT_EQ(response.body, "small");
    EXPECT_TRUE(response.tainted);
    EXPECT_FALSE(response.opaque);
    EXPECT_EQ(seen.doc, 7u);
    EXPECT_EQ(seen.method, "GET");
    EXPECT_EQ(seen.headers, request.headers);
    EXPECT_EQ(seen.destination, "style");
    EXPECT_EQ(seen.mode, "no-cors");
    EXPECT_EQ(seen.credentials, "include");
    EXPECT_EQ(seen.priority, 2);
    EXPECT_TRUE(seen.keepalive);
    EXPECT_EQ(seen.uploadId, 0u);
    EXPECT_EQ(pipes.asked(MessageType::BodyRead), 0);

    EXPECT_EQ(pipes.client->fetch(7, get("/large")).body, large);
    EXPECT_EQ(pipes.asked(MessageType::BodyRead), 3);
    EXPECT_TRUE(pipes.bodies.empty());
}

TEST(PageClientFetch, ABodyGoesUpBeforeItsRequest) {
    FetchRequest seen;
    Pipes pipes([&](const Pipes::Call& call) {
        seen = call.as<FetchRequest>();
        call.ok(FetchAnswer{});
    });
    Broker::PageRequest request = get("/form");
    request.body = longText(150'000);
    pipes.client->fetch(1, request);
    EXPECT_EQ(pipes.asked(MessageType::UploadChunk), 0) << "a GET has no body";
    request.method = "POST";
    pipes.client->fetch(1, request);
    ASSERT_NE(seen.uploadId, 0u);
    EXPECT_EQ(pipes.complete[seen.uploadId], request.body);
    EXPECT_EQ(pipes.asked(MessageType::UploadChunk), 3);

    // Too much, or a request that cannot be sent: nothing is left with the browser
    const size_t before = pipes.calls.size();
    request.url = "https://a.test/" + std::string(kMostUrl, 'x');
    EXPECT_EQ(pipes.client->fetch(1, request).error, "No response");
    request.url = "/form";
    request.headers.assign(kMostHeaders + 1, {"A", "b"});
    EXPECT_EQ(pipes.client->fetch(1, request).error, "No response");
    request.headers.clear();
    request.body.assign(kMostUpload + 1, 'x');
    EXPECT_EQ(pipes.client->fetch(1, request).error, "No response");
    EXPECT_EQ(pipes.calls.size(), before);
}

TEST(PageClientFetch, DataUrlsStayHere) {
    Pipes pipes(unexpected);
    const auto module = pipes.client->fetch(1, get("data:text/javascript;base64,ZXhwb3J0IDE="));
    EXPECT_EQ(module.status, 200);
    EXPECT_EQ(module.body, "export 1");
    EXPECT_EQ(module.headers, (HeaderList{{"Content-Type", "text/javascript"}}));
    EXPECT_FALSE(module.opaque || module.tainted);
    const std::string large(3 * kMostUrl, 'a');
    EXPECT_EQ(pipes.client->fetch(1, get("DATA:," + large)).body, large);
    EXPECT_EQ(pipes.client->fetch(1, get("data:,x")).headers, (HeaderList{{"Content-Type", "text/plain"}}));
    EXPECT_NE(pipes.client->fetch(1, get("data:nothing")).error, "");
}

TEST(PageClientFetch, WhateverGoesWrongIsANetworkError) {
    const std::string body = longText(100'000);
    Pipes* at = nullptr;
    Pipes pipes([&](const Pipes::Call& call) {
        if (call.type == MessageType::FetchCancel) return call.ok();
        const std::string url = call.as<FetchRequest>().url;
        FetchAnswer answer;
        answer.status = 200;
        if (url == "/refused") return call.refuse();
        if (url == "/nonsense") return call.answer(RpcStatus::Ok, {1, 2, 3});
        if (url == "/error") {
            answer.error = "Mixed content";
            return call.ok(answer);
        }
        answer = at->with(answer, body);
        if (url == "/lost") at->bodies.clear();
        call.ok(answer);
    });
    at = &pipes;
    for (const char* url : {"/refused", "/nonsense", "/lost"}) {
        const auto response = pipes.client->fetch(1, get(url));
        EXPECT_EQ(response.error, "No response") << url;
        EXPECT_TRUE(response.status == 0 && response.body.empty() && response.headers.empty()) << url;
    }
    EXPECT_EQ(pipes.client->fetch(1, get("/error")).error, "Mixed content");

    // Nobody waits for the image any more: its body is given up, not read
    const long before = pipes.asked(MessageType::BodyRead);
    EXPECT_NE(pipes.client->fetch(1, get("/unwanted"), 1, false, [] { return false; }).error, "");
    EXPECT_EQ(pipes.asked(MessageType::BodyRead), before);
    EXPECT_EQ(pipes.asked(MessageType::FetchCancel), 1);
}

TEST(PageClientFetch, ManyThreadsKeepBelowTheLimitOfOpenCalls) {
    std::vector<Pipes::Call> held;
    std::atomic<bool> release{false};
    Pipes pipes([&](const Pipes::Call& call) {
        if (call.type == MessageType::CookieGet) return call.ok(CookieGetAnswer{{0, 3, "a=b"}});
        held.push_back(call);
    }, [&] {
        if (!release) return;
        for (const auto& call : held) call.ok(FetchAnswer{});
        held.clear();
    });
    std::atomic<int> done{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 100; ++i)
        threads.emplace_back([&] {
            pipes.client->fetch(1, get("/slow"));
            ++done;
        });
    for (int i = 0; i < 500 && pipes.mostOpen < 40; ++i) std::this_thread::sleep_for(10ms);
    std::this_thread::sleep_for(50ms);
    EXPECT_EQ(pipes.mostOpen, 40u);
    // The main thread does not wait for any of them
    EXPECT_EQ(pipes.client->cookies(1), "a=b");
    EXPECT_EQ(done, 0);
    release = true;
    for (std::thread& thread : threads) thread.join();
    EXPECT_EQ(done, 100);
    EXPECT_LE(pipes.mostOpen, 41u);
}

// ---------------------------------------------------------------------------
// Documents
// ---------------------------------------------------------------------------

TEST(PageClientDocuments, AFramesDocument) {
    const std::string large = longText(130'000);
    FrameDocument seen;
    Pipes* at = nullptr;
    Pipes pipes([&](const Pipes::Call& call) {
        if (call.type == MessageType::FetchCancel) return call.ok();
        seen = call.as<FrameDocument>();
        FrameDocumentAnswer answer;
        if (seen.url == "/refused") return call.refuse();
        if (seen.url == "/other") return call.ok(answer);
        if (seen.url == "/none") answer.kind = Kind::NoContent;
        if (seen.url == "/error") {
            answer.kind = Kind::Error;
            answer.error = "This site does not allow other pages to show it.";
        }
        if (answer.kind != Kind::OtherOrigin) return call.ok(answer);
        answer.kind = Kind::Document;
        answer.doc = 12;
        answer.status = 404;
        answer.url = "https://a.test/frame#top";
        answer.contentType = "text/html";
        answer.disposition = "inline";
        answer.referrer = "https://a.test/";
        answer.policies = {"frame-src 'none'", "sandbox allow-scripts"};
        call.ok(at->with(answer, large));
    });
    at = &pipes;

    FrameAsk ask;
    ask.around = 1;
    ask.asker = 9;
    ask.opaque = true;
    ask.request.url = "/frame";
    ask.request.referrerPolicy = "origin";
    ask.request.method = "POST";
    ask.request.contentType = "text/plain";
    ask.request.body = "a=1";
    const FrameAnswer frame = pipes.client->frameDocument(ask);
    EXPECT_EQ(frame.kind, Kind::Document);
    EXPECT_EQ(frame.doc, 12u);
    EXPECT_EQ(frame.document.status, 404);
    EXPECT_EQ(frame.document.url, "https://a.test/frame#top");
    EXPECT_EQ(frame.document.contentType, "text/html");
    EXPECT_EQ(frame.document.disposition, "inline");
    EXPECT_EQ(frame.document.referrer, "https://a.test/");
    EXPECT_EQ(frame.document.body, large);
    ASSERT_EQ(frame.document.policies.size(), 2u);
    EXPECT_TRUE(frame.document.policies[0].frameSources.has_value());
    EXPECT_EQ(frame.document.policies[1].sandbox, "allow-scripts");
    EXPECT_TRUE(seen.around == 1 && seen.asker == 9 && seen.opaque && seen.post);
    EXPECT_EQ(seen.referrerPolicy, "origin");
    EXPECT_EQ(pipes.complete[seen.uploadId], "a=1");

    ask.request = {};
    const auto kindOf = [&](const char* url) {
        ask.request.url = url;
        return pipes.client->frameDocument(ask);
    };
    EXPECT_EQ(kindOf("/other").kind, Kind::OtherOrigin);
    EXPECT_EQ(kindOf("/none").document.status, 204);
    EXPECT_EQ(kindOf("/error").document.error, "This site does not allow other pages to show it.");
    EXPECT_EQ(kindOf("/refused").kind, Kind::Error);
    EXPECT_NE(kindOf("/refused").document.error, "");

    // Given up while its body came: the browser hears that nobody has the document
    ask.request.url = "/frame";
    EXPECT_EQ(pipes.client->frameDocument(ask, [] { return false; }).kind, Kind::Error);
    EXPECT_EQ(decoded<DocumentGone>(pipes.event().payload).doc, 12u);
    EXPECT_EQ(pipes.asked(MessageType::FetchCancel), 1);

    const long before = pipes.asked(MessageType::FrameDocument);
    ask.request.url = "data:text/html,<p>hi";
    const FrameAnswer data = pipes.client->frameDocument(ask);
    EXPECT_EQ(data.kind, Kind::Document);
    EXPECT_EQ(data.doc, 0u);
    EXPECT_EQ(data.document.body, "<p>hi");
    EXPECT_EQ(data.document.contentType, "text/html");
    EXPECT_EQ(pipes.asked(MessageType::FrameDocument), before);
}

TEST(PageClientDocuments, NumbersAndPolicies) {
    DocumentPolicies policies;
    Pipes pipes([&](const Pipes::Call& call) {
        if (call.type == MessageType::LocalDocument) {
            const auto asked = call.as<LocalDocument>();
            if (asked.maker == 99) return call.refuse();
            return call.ok(LocalDocumentAnswer{asked.maker + (asked.opaque ? 100 : 10)});
        }
        policies = call.as<DocumentPolicies>();
        if (policies.doc == 99) return call.refuse();
        call.ok();
    });
    EXPECT_EQ(pipes.client->localDocument({1, 2, false}), 12u);
    EXPECT_EQ(pipes.client->localDocument({1, 2, true}), 102u);
    EXPECT_EQ(pipes.client->localDocument({1, 99, false}), 0u);

    EXPECT_TRUE(pipes.client->documentPolicies(3, {"img-src 'none'"}));
    EXPECT_EQ(pipes.asked(MessageType::DocumentPolicies), 0) << "nothing about frames";
    EXPECT_TRUE(pipes.client->documentPolicies(3, {"script-src x; frame-src 'self', y"}));
    EXPECT_EQ(policies.doc, 3u);
    EXPECT_EQ(policies.policies, std::vector<std::string>{"frame-src 'self', y"});
    EXPECT_FALSE(pipes.client->documentPolicies(99, {"frame-src 'self'"}));

    pipes.client->documentGone(kTabDocument);   // the tab's own is never reported
    pipes.client->documentGone(12);
    const Ipc::Message gone = pipes.event();
    ASSERT_EQ(gone.type, MessageType::DocumentGone);
    EXPECT_EQ(decoded<DocumentGone>(gone.payload).doc, 12u);
}

TEST(PageClientDocuments, Cookies) {
    const std::string many = longText(90'000);
    std::string set;
    Pipes* at = nullptr;
    Pipes pipes([&](const Pipes::Call& call) {
        if (call.type == MessageType::CookieGet) {
            if (call.as<CookieGet>().doc == 2) return call.refuse();
            return call.ok(at->with(CookieGetAnswer{}, many));
        }
        set = call.as<CookieSet>().text;
        call.ok(CookieSetAnswer{set != "bad"});
    });
    at = &pipes;
    EXPECT_EQ(pipes.client->cookies(1), many);
    EXPECT_EQ(pipes.client->cookies(2), "");
    EXPECT_TRUE(pipes.client->setCookie(1, "a=\xFF"));
    EXPECT_EQ(set, "a=\xFF");
    EXPECT_FALSE(pipes.client->setCookie(1, "bad"));
    EXPECT_FALSE(pipes.client->setCookie(1, std::string(kMostCookieText + 1, 'x')));
    EXPECT_EQ(set, "bad");
}

// ---------------------------------------------------------------------------
// Storage
// ---------------------------------------------------------------------------

namespace {

/// Answers StorageOp from a real area
struct StorageServer {
    Web::StorageArea areas[2];
    std::vector<StorageChange> changes;
    Pipes* pipes = nullptr;
    std::chrono::milliseconds delay{0};

    void operator()(const Pipes::Call& call) {
        const auto op = call.as<StorageOp>();
        std::this_thread::sleep_for(delay);
        if (op.doc == 99) return call.refuse();
        Web::StorageArea& area = areas[static_cast<int>(op.area)];
        StorageOpAnswer answer;
        std::optional<std::string> text;
        switch (op.op) {
            case StorageOpKind::Get: text = area.getItem(op.key); break;
            case StorageOpKind::Key: text = area.key(op.index); break;
            case StorageOpKind::Set:
                answer.ok = area.setItem(op.key, op.uploadId ? pipes->complete.at(op.uploadId) : op.value);
                break;
            case StorageOpKind::Remove: area.removeItem(op.key); break;
            case StorageOpKind::Clear: area.clear(); break;
            case StorageOpKind::Length: answer.number = area.length(); break;
            case StorageOpKind::TakeChanges: text = packChanges(std::exchange(changes, {})); break;
        }
        answer.found = text.has_value();
        call.ok(pipes->with(answer, text.value_or("")));
    }
};

} // namespace

TEST(PageClientStorage, TheBrowsersAreas) {
    StorageServer server;
    Pipes pipes([&](const Pipes::Call& call) { server(call); });
    server.pipes = &pipes;
    const auto storage = pipes.client->servicesOf(4).storage;
    using enum Web::StorageKind;
    EXPECT_EQ(storage->use(), Web::StorageUse::Kept);
    EXPECT_EQ(storage->get(Local, "none"), std::nullopt);
    const std::string key = "k\xFF\0y", large = longText(150'000);   // no UTF-8
    EXPECT_TRUE(storage->set(Local, key, ""));
    EXPECT_EQ(storage->get(Local, key), "");
    EXPECT_TRUE(storage->set(Session, key, large));
    EXPECT_EQ(storage->get(Session, key), large);
    EXPECT_EQ(storage->get(Local, key), "");
    EXPECT_TRUE(storage->set(Local, "b", "2"));
    EXPECT_EQ(storage->length(Local), 2u);
    EXPECT_EQ(storage->key(Local, 1), "b");
    EXPECT_EQ(storage->key(Local, 2), std::nullopt);
    storage->remove(Local, key);
    EXPECT_EQ(storage->key(Local, 0), "b");
    storage->clear(Local);
    EXPECT_EQ(storage->length(Local), 0u);
    EXPECT_EQ(storage->length(Session), 1u);

    // Over the quota: by the browser's word, or because it could not even be asked for
    EXPECT_TRUE(storage->set(Local, "a", std::string(3'000'000, 'x')));
    EXPECT_FALSE(storage->set(Local, "c", std::string(3'000'000, 'x')));
    const size_t before = pipes.calls.size();
    EXPECT_FALSE(storage->set(Local, "c", std::string(6'000'000, 'x')));
    EXPECT_FALSE(storage->set(Local, std::string(kMostStorageKey + 1, 'x'), "1"));
    EXPECT_EQ(storage->get(Local, std::string(kMostStorageKey + 1, 'x')), std::nullopt);
    EXPECT_EQ(pipes.calls.size(), before);
    EXPECT_EQ(storage->use(), Web::StorageUse::Kept);
}

TEST(PageClientStorage, ChangesAreAskedForWhenThereIsNews) {
    StorageServer server;
    Pipes pipes([&](const Pipes::Call& call) { server(call); });
    server.pipes = &pipes;
    pipes.client->storageNews(4);   // before the page has its storage
    const auto storage = pipes.client->servicesOf(4).storage;
    int news = 0;
    storage->setNews([&] { ++news; });
    server.changes = {{StorageArea::Session, false, "k", std::nullopt, longText(100'000), "https://a.test/"},
                      {StorageArea::Local, true, "", std::nullopt, std::nullopt, "https://a.test/b"}};
    const auto changes = storage->takeChanges();
    ASSERT_EQ(changes.size(), 2u);
    EXPECT_EQ(changes[0].kind, Web::StorageKind::Session);
    EXPECT_EQ(changes[0].key, "k");
    EXPECT_EQ(changes[0].oldValue, nullptr);
    ASSERT_NE(changes[0].newValue, nullptr);
    EXPECT_EQ(*changes[0].newValue, longText(100'000));
    EXPECT_EQ(changes[0].url, "https://a.test/");
    EXPECT_TRUE(changes[1].cleared);
    EXPECT_EQ(changes[1].kind, Web::StorageKind::Local);

    EXPECT_TRUE(storage->takeChanges().empty());
    EXPECT_EQ(pipes.asked(MessageType::StorageOp), 1) << "a page without news asks nothing";
    pipes.client->storageNews(5);
    EXPECT_EQ(news, 0);
    pipes.client->storageNews(4);
    EXPECT_EQ(news, 1);
    EXPECT_TRUE(storage->takeChanges().empty());
    EXPECT_EQ(pipes.asked(MessageType::StorageOp), 2);
}

TEST(PageClientStorage, ADocumentThatIsGoneIsDenied) {
    StorageServer server;
    Pipes pipes([&](const Pipes::Call& call) { server(call); });
    server.pipes = &pipes;
    const auto kept = pipes.client->servicesOf(4).storage;
    const auto other = pipes.client->servicesOf(5).storage;
    pipes.client->documentGone(4);
    EXPECT_EQ(kept->use(), Web::StorageUse::Denied);
    EXPECT_EQ(other->use(), Web::StorageUse::Kept);
    EXPECT_FALSE(kept->set(Web::StorageKind::Local, "a", "1"));
    EXPECT_EQ(kept->length(Web::StorageKind::Local), 0u);
    EXPECT_EQ(pipes.asked(MessageType::StorageOp), 0);

    // The browser says so first
    const auto refused = pipes.client->servicesOf(99).storage;
    EXPECT_FALSE(refused->set(Web::StorageKind::Local, "a", "1"));
    EXPECT_EQ(refused->use(), Web::StorageUse::Denied);
    EXPECT_EQ(pipes.client->servicesOf(0).storage->use(), Web::StorageUse::Denied);

    const auto own = pipes.client->servicesOf(6, Web::StorageUse::Private).storage;
    EXPECT_EQ(own->use(), Web::StorageUse::Private);
    pipes.client->storageNews(6);
    EXPECT_TRUE(own->takeChanges().empty());
    EXPECT_EQ(pipes.asked(MessageType::StorageOp), 1);
}

TEST(PageClientStorage, WhatThereIsNoneOfYet) {
    Pipes pipes(unexpected);
    const Web::PageServices services = pipes.client->servicesOf(1);
    EXPECT_EQ(services.indexedDb->use(), Web::StorageUse::Denied);
    EXPECT_FALSE(services.indexedDb->call({}).ok);
    struct Client : Web::PlatformClient {
        void channelMessage(uint64_t, const Web::ClonedMessage&, const std::string&) override {}
        void lockAnswer(uint64_t, Web::LockAnswer) override {}
        void onlineChanged(bool) override {}
    } client;
    const auto platform = services.platform(client, false);
    EXPECT_TRUE(platform->online());
    EXPECT_EQ(platform->openChannel("a"), 0u);
    EXPECT_EQ(platform->requestLock("a", false, false, false), 0u);
    std::string text;
    EXPECT_EQ(platform->readClipboard(text), Web::ClipboardRead::Denied);
    EXPECT_EQ(platform->writeClipboard("a"), Web::ClipboardRead::Denied);
}

// A script is stopped after 3 s. Waiting for a busy browser is not running.
TEST(PageClientStorage, WaitingIsNotTheScriptsTime) {
    StorageServer server;
    server.delay = 400ms;
    Pipes pipes([&](const Pipes::Call& call) { server(call); });
    server.pipes = &pipes;
    Web::HTMLParser parser;
    const auto document = parser.parse("<html><body></body></html>");
    Web::ScriptContext script;
    script.initialize(document.get());
    script.setPageUrl("https://a.test/");
    script.setPageServices(pipes.client->servicesOf(1));
    const Web::ScriptResult result = script.evaluate(
        "for (var i = 0; i < 10; i++) { localStorage.setItem('n', i); for (var k = 0; k < 20000; k++); } localStorage.getItem('n')");
    EXPECT_TRUE(result.success) << result.error;
    EXPECT_EQ(result.value, "9");
}

// ---------------------------------------------------------------------------
// Events
// ---------------------------------------------------------------------------

TEST(PageClientEvents, AFullPipeIsWaitedFor) {
    Pipes pipes(unexpected);
    const std::string text(15'000, 'x');
    int arrived = 0;
    std::thread reader([&] {
        std::this_thread::sleep_for(100ms);
        for (; arrived < 2000; ++arrived) {
            const Ipc::Message message = pipes.event();
            if (message.type != MessageType::Console || decoded<ConsoleLine>(message.payload).line != uint32_t(arrived)) return;
        }
    });
    for (uint32_t i = 0; i < 2000; ++i) EXPECT_TRUE(pipes.client->send(ConsoleLine{ConsoleLevel::Log, text, "", i}));
    // (the main loop does this)
    for (int i = 0; i < 1000 && pipes.pageEvents->flush() == Ipc::SendResult::Queued; ++i) std::this_thread::sleep_for(5ms);
    reader.join();
    EXPECT_EQ(arrived, 2000);
    EXPECT_FALSE(pipes.client->send(HistoryUpdate{true, std::string(kMostUrl + 1, 'x')}));
}

TEST(PageClientEvents, EveryKeyHasAnAnswer) {
    Pipes pipes(unexpected);
    pipes.client->keyAnswer(7, false);
    pipes.client->keyAnswer(8, true);
    Ipc::Message message = pipes.event();
    EXPECT_EQ(message.type, MessageType::UnhandledKey);
    EXPECT_EQ(decoded<UnhandledKey>(message.payload).sequence, 7u);
    message = pipes.event();
    EXPECT_EQ(message.type, MessageType::InputAck);
    EXPECT_EQ(decoded<UnhandledKey>(message.payload).sequence, 8u);
}

TEST(PageClientEvents, TheConsoleHasALimit) {
    Pipes pipes(unexpected);
    const auto started = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < 5000; ++i) pipes.client->console({ConsoleLevel::Log, "line", "", i});
    if (std::chrono::steady_clock::now() - started > 900ms) GTEST_SKIP() << "this machine is too slow to tell";
    pipes.client->send(Title{"end"});
    int lines = 0;
    Ipc::Message message = pipes.event();
    ConsoleLine last;
    for (; message.type == MessageType::Console; message = pipes.event(), ++lines) last = decoded<ConsoleLine>(message.payload);
    EXPECT_EQ(message.type, MessageType::Title);
    EXPECT_EQ(lines, 201);
    EXPECT_EQ(last.level, ConsoleLevel::Warn);
}

TEST(PageClientHistory, OnlyTheNewestReplacementGoesOut) {
    Pipes pipes(unexpected);
    const auto state = [](int i) { return std::make_shared<const std::string>("state " + std::to_string(i)); };
    for (int i = 0; i < 60'000; ++i)
        ASSERT_EQ(pipes.client->historyEntry({false, "https://a.test/#" + std::to_string(i), state(i)}), "");
    EXPECT_EQ(pipes.asked(MessageType::UploadChunk), 0);
    // Before whatever comes after it
    ASSERT_EQ(pipes.client->historyEntry({true, "https://a.test/new", nullptr, true, 40}), "");
    HistoryUpdate update = decoded<HistoryUpdate>(pipes.event().payload);
    EXPECT_FALSE(update.push);
    EXPECT_EQ(update.url, "https://a.test/#59999");
    ASSERT_TRUE(update.hasState);
    EXPECT_EQ(pipes.complete[update.uploadId], "state 59999");
    EXPECT_EQ(decoded<HistoryUpdate>(pipes.event().payload), (HistoryUpdate{true, "https://a.test/new", false, 0, true, 40}));

    ASSERT_EQ(pipes.client->historyEntry({false, "https://a.test/b"}), "");
    pipes.client->traverse(-1);
    EXPECT_EQ(decoded<HistoryUpdate>(pipes.event().payload).url, "https://a.test/b");
    EXPECT_EQ(decoded<HistoryTraverse>(pipes.event().payload).delta, -1);
    ASSERT_EQ(pipes.client->historyEntry({false, "https://a.test/c"}), "");
    pipes.client->navigate({1, NavigateWhere::Here, NavigateCause::Script, "https://a.test/d"});
    EXPECT_EQ(decoded<HistoryUpdate>(pipes.event().payload).url, "https://a.test/c");
    EXPECT_EQ(decoded<NavigateRequest>(pipes.event().payload).url, "https://a.test/d");
    ASSERT_EQ(pipes.client->historyEntry({false, "https://a.test/e"}), "");
    pipes.client->sendHistory();
    pipes.client->sendHistory();
    EXPECT_EQ(decoded<HistoryUpdate>(pipes.event().payload).url, "https://a.test/e");
    pipes.client->send(Title{"end"});
    EXPECT_EQ(pipes.event().type, MessageType::Title) << "one was sent twice";
}

TEST(PageClientHistory, ANewAddressIsThereBeforeTheNextCall) {
    // What the browser had read of the events when the page asked for its cookies
    std::string address;
    std::atomic<int> empty{0};
    std::atomic<bool> stop{false};
    Pipes* at = nullptr;
    Pipes pipes([&](const Pipes::Call& call) {
        for (const int before = empty; empty < before + 2;) std::this_thread::sleep_for(1ms);
        call.ok(at->with(CookieGetAnswer{}, address));
    });
    at = &pipes;
    std::thread reader([&] {
        std::this_thread::sleep_for(50ms);
        while (!stop) {
            Ipc::Message message;
            if (pipes.browserEvents->receive(message) != Ipc::ReceiveResult::Message) {
                ++empty;
                std::this_thread::sleep_for(1ms);
            } else if (message.type == MessageType::HistoryUpdate) {
                address = decoded<HistoryUpdate>(message.payload).url;
            }
        }
    });
    // More than fits into the pipe: the rest waits in the page
    for (uint32_t i = 0; i < 100; ++i) pipes.client->send(ConsoleLine{ConsoleLevel::Log, std::string(15'000, 'x'), "", i});
    ASSERT_EQ(pipes.client->historyEntry({true, "https://a.test/new"}), "");
    EXPECT_EQ(pipes.client->cookies(1), "https://a.test/new");
    // One that takes another's place waits for the next call, and no longer
    ASSERT_EQ(pipes.client->historyEntry({false, "https://a.test/b", std::make_shared<const std::string>("state")}), "");
    EXPECT_EQ(pipes.client->cookies(1), "https://a.test/b");
    EXPECT_EQ(pipes.asked(MessageType::UploadChunk), 1);
    stop = true;
    reader.join();
}

TEST(PageClientHistory, WhatTheBrowserWouldNotTakeIsRefused) {
    Pipes pipes(unexpected);
    const std::string longUrl = "https://a.test/" + std::string(kMostUrl, 'x');
    const auto large = std::make_shared<const std::string>(kMostUpload + 1, 'x');
    ASSERT_EQ(pipes.client->historyEntry({false, "https://a.test/kept"}), "");
    EXPECT_NE(pipes.client->historyEntry({false, longUrl}), "");
    EXPECT_NE(pipes.client->historyEntry({true, longUrl}), "");
    pipes.client->sendHistory();
    EXPECT_EQ(decoded<HistoryUpdate>(pipes.event().payload).url, "https://a.test/kept");
    EXPECT_NE(pipes.client->historyEntry({true, "https://a.test/", large}), "");

    // The page has this one already: the browser gets what it can, and the page hears of it
    ASSERT_EQ(pipes.client->historyEntry({false, "https://a.test/large", large}), "");
    pipes.client->sendHistory();
    EXPECT_EQ(decoded<ConsoleLine>(pipes.event().payload).level, ConsoleLevel::Error);
    EXPECT_EQ(decoded<HistoryUpdate>(pipes.event().payload), (HistoryUpdate{false, "https://a.test/large"}));
}

TEST(PageClientHistory, NewEntriesHaveALimit) {
    Pipes pipes(unexpected);
    const auto started = std::chrono::steady_clock::now();
    int taken = 0;
    for (int i = 0; i < 30'000; ++i) taken += pipes.client->historyEntry({true, "https://a.test/"}).empty();
    if (std::chrono::steady_clock::now() - started > 900ms) GTEST_SKIP() << "this machine is too slow to tell";
    EXPECT_GE(taken, 50);
    EXPECT_LE(taken, 200);
    pipes.client->send(Title{"end"});
    int sent = 0;
    while (pipes.event().type == MessageType::HistoryUpdate) ++sent;
    EXPECT_EQ(sent, taken);
    std::this_thread::sleep_for(1s);
    EXPECT_EQ(pipes.client->historyEntry({true, "https://a.test/"}), "");
}

TEST(PageClientNavigation, WhatCannotBeAskedForIsSaid) {
    Pipes pipes(unexpected);
    const auto said = [&] {
        const Ipc::Message message = pipes.event();
        EXPECT_EQ(message.type, MessageType::Console);
        return message.type == MessageType::Console ? decoded<ConsoleLine>(message.payload).text : std::string();
    };
    NavigateRequest request{1, NavigateWhere::Here, NavigateCause::Form, "https://a.test/" + std::string(kMostUrl, 'x')};
    pipes.client->navigate(request);
    EXPECT_NE(said().find("too long"), std::string::npos);
    request.post = true;
    request.contentType = "text/plain";
    pipes.client->navigate(request, "body");
    EXPECT_NE(said().find("too long"), std::string::npos);
    EXPECT_EQ(pipes.asked(MessageType::UploadChunk), 0);
    request.url = "https://a.test/send";
    pipes.client->navigate(request, std::string(kMostUpload + 1, 'x'));
    EXPECT_NE(said().find("too large"), std::string::npos);
    request.contentType = "application/json";
    pipes.client->navigate(request, "body");
    EXPECT_NE(said().find("application/json"), std::string::npos);

    request.contentType = "text/plain";
    pipes.client->navigate(request, "body");
    const auto sent = decoded<NavigateRequest>(pipes.event().payload);
    EXPECT_EQ(sent.url, "https://a.test/send");
    EXPECT_EQ(pipes.complete[sent.uploadId], "body");

    // A script that clicks a link to a new tab again and again
    const auto started = std::chrono::steady_clock::now();
    for (int i = 0; i < 30'000; ++i) pipes.client->navigate({1, NavigateWhere::NewTab, NavigateCause::Link, "https://a.test/"});
    if (std::chrono::steady_clock::now() - started > 900ms) GTEST_SKIP() << "this machine is too slow to tell";
    pipes.client->send(Title{"end"});
    int navigations = 0, lines = 0;
    for (Ipc::Message message = pipes.event(); message.type != MessageType::Title; message = pipes.event()) {
        ASSERT_TRUE(message.type == MessageType::NavigateRequest || message.type == MessageType::Console);
        ++(message.type == MessageType::Console ? lines : navigations);
    }
    EXPECT_LE(navigations, 200);
    EXPECT_GE(lines, 1);
    EXPECT_LE(lines, 2);
}

TEST(PageClientEventsDeathTest, WithoutTheBrowserThePageEnds) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(
        {
            Pipes pipes(unexpected);
            pipes.browserEvents->close();
            pipes.client->send(Title{"x"});
            _exit(7);
        },
        ::testing::ExitedWithCode(0), "");
}

// ---------------------------------------------------------------------------
// The start, in a real process with the real sandbox
// ---------------------------------------------------------------------------

namespace {

void require(bool holds, const std::string& what) {
    if (!holds) throw std::runtime_error(what);
}

long hostOffset() {
    const time_t january = 1'768'478'400;   // 2026-01-15 12:00 UTC
    tm local{};
    localtime_r(&january, &local);
    std::mktime(&local);   // reads /etc/localtime again when TZ is not set
    localtime_r(&january, &local);
    return local.tm_gmtoff;
}
long offsetAtStart = 0;

/// What works in the sandbox because it was loaded before
void useWhatWasLoaded() {
    errno = 0;
    require(::open("/etc/passwd", O_RDONLY) < 0 && errno == EPERM, "files can be opened");
    // Sizes and faces that nothing asked for yet
    for (int size : {17, 41}) {
        nxfont::Font* font = nxfont::FontManager::instance().getFontFor("DejaVu Sans, sans-serif", 700, false, size);
        require(font && font->measureText("Sandbox") > 3.0f * size, "text of " + std::to_string(size) + " pixels");
    }
    std::string zone;
    require(Zepra::IntlCore::canonicalTimeZone("asia/tokyo", zone) && zone == "Asia/Tokyo", "time zones");
    require(hostOffset() == offsetAtStart, "the host's zone, after mktime()");
    // The memory in use, not the most there ever was
    constexpr size_t kLarge = 256 << 20, kSmall = 64 << 20;
    const size_t before = Zepra::Runtime::processResidentBytes();
    void* const memory = ::mmap(nullptr, kLarge, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    require(memory != MAP_FAILED, "memory");
    std::memset(memory, 1, kLarge);
    const size_t with = Zepra::Runtime::processResidentBytes();
    ::munmap(memory, kLarge);
    const size_t after = Zepra::Runtime::processResidentBytes();
    require(with > before + kLarge - kSmall && after < before + kSmall,
            "memory in use: " + std::to_string(before >> 20) + ", " + std::to_string(with >> 20) + ", " +
                std::to_string(after >> 20) + " MB");
}

/// Modes: "page"; "leak", which leaves a file open; "throw"
[[noreturn]] void runChild(const std::string& mode) {
    static PageClient* client = nullptr;
    offsetAtStart = hostOffset();
    PageSteps steps;
    steps.prepare = [&mode] {
        require(NXRender::gpu() != nullptr, "drawing has not started");
        if (mode == "leak") (void)!::open("/etc/passwd", O_RDONLY | O_CLOEXEC);
        if (mode == "throw") throw std::runtime_error("no layout engine");
    };
    steps.onMessage = [](Ipc::Message message) {
        if (message.type == MessageType::Unload) return NXRender::requestQuit();
        // The page's own code, from the loop
        try {
            useWhatWasLoaded();
            const auto response = client->fetch(kTabDocument, get("/script.js"));
            client->send(Title{"got " + response.body + response.error});
        } catch (const std::exception& problem) {
            std::fprintf(stderr, "failed: %s\n", problem.what());
            NXRender::requestQuit();
        }
    };
    steps.run = [](PageClient& made, PagePlatform& platform) {
        client = &made;
        require(platform.context() != nullptr, "no context");
        NXRender::run();
        return 5;
    };
    runPageProcess(steps);
}

struct Child {
    std::unique_ptr<Channel> events, rpc;
    Ipc::ChildProcess process;
    UniqueFd output;

    explicit Child(const std::string& mode, bool withPipes = true) {
        static const UniqueFd program = Ipc::openOwnProgram();
        UniqueFd ends[4];
        int out[2] = {-1, -1};
        EXPECT_TRUE(Channel::makePair(ends[0], ends[1]) && Channel::makePair(ends[2], ends[3]));
        EXPECT_EQ(pipe2(out, O_CLOEXEC | O_NONBLOCK), 0);
        output.reset(out[0]);
        const UniqueFd writing(out[1]);
        Ipc::LaunchOptions options;
        options.program = program.get();
        options.arguments = {"zepra-page", "--child", mode};
        options.environment = NXRender::OffscreenContext::sandboxEnvironment();
        for (std::string& one : Ipc::copyEnvironment({"HOME"})) options.environment.push_back(std::move(one));
        options.environment.insert(options.environment.end(),
                                   {"ASAN_OPTIONS=detect_leaks=0", "UBSAN_OPTIONS=halt_on_error=1"});
        options.descriptors = {{writing.get(), 1}, {writing.get(), 2}};
        if (withPipes) {
            options.descriptors.push_back({ends[1].get(), kEventsDescriptor});
            options.descriptors.push_back({ends[3].get(), kRpcDescriptor});
        }
        Ipc::LaunchResult result = Ipc::launch(options);
        EXPECT_EQ(result.error, Ipc::LaunchError::None) << describe(result.error);
        process = std::move(result.process);
        events = std::make_unique<Channel>(std::move(ends[0]), kBrowserEvents);
        rpc = std::make_unique<Channel>(std::move(ends[2]), kBrowserRpc);
    }

    /// False when the child ends or says nothing for a minute
    static bool next(Channel& channel, Ipc::Message& message) {
        for (int i = 0; i < 600; ++i) {
            const Ipc::ReceiveResult result = channel.receive(message);
            if (result != Ipc::ReceiveResult::Empty) return result == Ipc::ReceiveResult::Message;
            pollfd wait{channel.fd(), POLLIN, 0};
            ::poll(&wait, 1, 100);
        }
        return false;
    }

    Ready ready() {
        Ipc::Message message;
        if (!next(*events, message) || message.type != MessageType::Ready) {
            ADD_FAILURE() << "no Ready: " << said();
            return {};
        }
        return decoded<Ready>(message.payload);
    }
    std::string said() {
        std::string text(65'536, '\0');
        const ssize_t size = ::read(output.get(), text.data(), text.size());
        text.resize(size > 0 ? static_cast<size_t>(size) : 0);
        return text;
    }
    int exitCode() {
        const auto status = process.waitFor(60s);
        return status && status->known && !status->signaled ? status->code : -1;
    }
};

// In CI a missing library is a failure, or the tests would pass by not running
#define NEED_GRAPHICS(ready)                                                                        \
    if ((ready).detail.find("EGL") != std::string::npos) {                                          \
        if (std::getenv("CI")) FAIL() << "must run in CI: " << (ready).detail;                      \
        GTEST_SKIP() << (ready).detail;                                                             \
    }

} // namespace

TEST(PageStart, ThePageRunsInTheSandbox) {
    Child child("page");
    // Before Ready, as the browser does it
    ASSERT_EQ(child.events->send(Hello::kType, encode(Hello{buildId()})), Ipc::SendResult::Sent);
    const Ready ready = child.ready();
    NEED_GRAPHICS(ready);
    ASSERT_EQ(ready.failure, 0) << ready.detail << child.said();
    EXPECT_EQ(ready.buildId, buildId());
    EXPECT_NE(ready.landlock, 0);

    ASSERT_EQ(child.events->send(Visibility::kType, encode(Visibility{true, true, true})), Ipc::SendResult::Sent);
    Ipc::Message message;
    ASSERT_TRUE(Child::next(*child.rpc, message)) << child.said();
    Ipc::RpcRequests requests(4);
    Ipc::RpcRequests::Request request;
    ASSERT_EQ(requests.accept(std::move(message), request), Ipc::RpcRequests::Accept::Ok);
    EXPECT_EQ(decoded<FetchRequest>(request.body).url, "/script.js");
    FetchAnswer answer;
    answer.status = 200;
    ASSERT_TRUE(startBody(answer, "it", 0));
    requests.answer(*child.rpc, request.id, RpcStatus::Ok, encode(answer));
    ASSERT_TRUE(Child::next(*child.events, message)) << child.said();
    ASSERT_EQ(message.type, MessageType::Title);
    EXPECT_EQ(decoded<Title>(message.payload).title, "got it");

    ASSERT_EQ(child.events->send(MessageType::Unload, {}), Ipc::SendResult::Sent);
    EXPECT_EQ(child.exitCode(), 5) << child.said();
}

TEST(PageStart, AFailureIsReportedAndNothingRuns) {
    for (const auto& [mode, failure, detail] :
         {std::tuple{"leak", PageSandbox::Failure::UnexpectedDescriptor, "/etc/passwd"},
          std::tuple{"throw", PageSandbox::Failure::NotEntered, "no layout engine"}}) {
        Child child(mode);
        child.events->send(Hello::kType, encode(Hello{buildId()}));
        const Ready ready = child.ready();
        NEED_GRAPHICS(ready);
        EXPECT_EQ(ready.failure, static_cast<uint8_t>(failure)) << mode;
        EXPECT_NE(ready.detail.find(detail), std::string::npos) << ready.detail;
        EXPECT_EQ(child.exitCode(), 1) << mode;
        EXPECT_NE(child.said().find("[Page] not started"), std::string::npos);
    }
}

TEST(PageStart, AnotherBuildOrAnotherMessageEndsIt) {
    for (const bool hello : {true, false}) {
        Child child("page");
        if (hello) child.events->send(Hello::kType, encode(Hello{"another build"}));
        else child.events->send(Visibility::kType, encode(Visibility{}));
        const Ready ready = child.ready();
        NEED_GRAPHICS(ready);
        EXPECT_EQ(ready.buildId, buildId());
        EXPECT_EQ(child.exitCode(), 1);
    }
}

TEST(PageStart, OnlyTheBrowserStartsOne) {
    Child child("page", false);
    EXPECT_EQ(child.exitCode(), 2);
    EXPECT_NE(child.said().find("only the browser"), std::string::npos);
}

int main(int argc, char** argv) {
    if (argc > 2 && std::string_view(argv[1]) == "--child") runChild(argv[2]);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
