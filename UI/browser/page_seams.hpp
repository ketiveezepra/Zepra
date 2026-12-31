// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_seams.hpp
 * @brief Where the page's code turns to the browser process instead of to what
 *        is in this one
 *
 * In a page process (page_process.hpp) there is one tab with one page. What
 * its code would ask the brokers, the settings or the window for goes through
 * the functions of ToBrowser: every such place says `if (inPageProcess())`.
 * In the browser, and in builds without page processes, that is false and the
 * functions here do nothing.
 *
 * Included once into zepra_browser.cpp, before page_broker.hpp.
 */

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef ZEPRA_PAGE_PROCESS
#include "page_client.hpp"

#include <cstdlib>
#include <mutex>
#include <unordered_map>

/// Set once, before the process has a second thread
static bool g_inPageProcess = false;
static bool inPageProcess() { return g_inPageProcess; }
#else
constexpr bool inPageProcess() { return false; }
#endif

namespace ToBrowser {

using ZepraBrowser::Broker::DocumentAnswer;
using ZepraBrowser::Broker::DocumentRequest;
using ZepraBrowser::Broker::PageRequest;
using ZepraBrowser::Broker::PageResponse;
using Token = ZepraBrowser::Broker::FrameToken;

/// The document of a frame as the browser gave it
struct FrameAnswer {
    DocumentAnswer document;
    uint32_t number = 0;        ///< the browser's for it; 0: none yet
    bool otherOrigin = false;   ///< it is not for this process
};

enum class Where { Here, NewTab, BackgroundTab, OtherApp };

#ifdef ZEPRA_PAGE_PROCESS

namespace PP = Zepra::PageProcess;

static PP::PageClient* client = nullptr;   // from the start of the loop on

/// What Commit, Resize and ShowEntry said last
static struct {
    int historyLength = 1;   ///< without the steps of the frames, which only Tab::joint knows
    bool mayPlaySound = false;
    float zoom = 1;
    std::string packCss;
} told;

/// Why the page goes elsewhere, for the browser's console
static PP::NavigateCause cause = PP::NavigateCause::Link;

// The numbers the browser knows the documents by. Fetch threads ask too.
// (never destroyed: they may still be there when the process ends)
static std::mutex numbersMutex;
static auto& numbers = *new std::unordered_map<uint64_t, uint32_t>();

static uint32_t numberOf(Token token) {
    std::lock_guard<std::mutex> lock(numbersMutex);
    const auto found = numbers.find(token.value());
    return found == numbers.end() ? 0 : found->second;
}

static void registered(Token token, uint32_t number) {
    if (number == 0) return;   // refused: whatever it asks for fails here
    std::lock_guard<std::mutex> lock(numbersMutex);
    numbers[token.value()] = number;
}

/// Gives a number back that no document has, or no more
static void dropNumber(uint32_t number) {
    if (number > PP::kTabDocument) client->documentGone(number);
}

static void gone(Token token) {
    uint32_t number = 0;
    {
        std::lock_guard<std::mutex> lock(numbersMutex);
        const auto found = numbers.find(token.value());
        if (found == numbers.end()) return;
        number = found->second;
        numbers.erase(found);
    }
    dropNumber(number);
}

static PageResponse fetch(Token token, const PageRequest& request, bool keepalive) {
    const uint32_t number = numberOf(token);
    if (number == 0 && ZepraBrowser::Security::schemeOf(request.url) != "data") {
        PageResponse response;
        response.error = "No response";
        return response;
    }
    // (a sheet holds the first paint back)
    const bool urgent = request.destination == "style";
    return client->fetch(number, request, urgent ? 0 : 1, keepalive);
}

static FrameAnswer frameDocument(uint32_t around, uint32_t asker, const DocumentRequest& request, bool opaque,
                                 const std::function<bool()>& wanted) {
    FrameAnswer answer;
    if (around == 0) {
        answer.document.error = "The page could not be loaded";
    } else {
        PP::FrameAnswer got = client->frameDocument({around, asker, request, opaque}, wanted);
        answer.document = std::move(got.document);
        answer.number = got.doc;
        answer.otherOrigin = got.kind == PP::FrameDocumentAnswer::Kind::OtherOrigin;
    }
    if (answer.document.url.empty()) answer.document.url = request.url;
    return answer;
}

static uint32_t localDocument(uint32_t around, uint32_t maker, bool opaque) {
    return around && maker ? client->localDocument({around, maker, opaque}) : 0;
}

static bool policies(Token token, const std::vector<std::string>& contents) {
    const uint32_t number = numberOf(token);
    return number != 0 && client->documentPolicies(number, contents);
}

/// `kept`: false when nobody shares what it stores
static Zepra::WebCore::PageServices servicesOf(Token token, bool kept) {
    using Zepra::WebCore::StorageUse;
    return client->servicesOf(numberOf(token), kept ? StorageUse::Kept : StorageUse::Private);
}

static std::string cookies(Token token) {
    const uint32_t number = numberOf(token);
    return number ? client->cookies(number) : std::string();
}

static void setCookie(Token token, const std::string& text) {
    if (const uint32_t number = numberOf(token)) client->setCookie(number, text);
}

static void console(const Zepra::WebCore::ConsoleMessage& message) {
    static const std::pair<const char*, PP::ConsoleLevel> kLevels[] = {
        {"info", PP::ConsoleLevel::Info},   {"debug", PP::ConsoleLevel::Debug}, {"warn", PP::ConsoleLevel::Warn},
        {"warning", PP::ConsoleLevel::Warn}, {"error", PP::ConsoleLevel::Error}, {"trace", PP::ConsoleLevel::Trace},
        {"group", PP::ConsoleLevel::Group}, {"clear", PP::ConsoleLevel::Clear}};
    PP::ConsoleLine line;
    for (const auto& [name, level] : kLevels) if (message.level == name) line.level = level;
    line.text = message.text;
    line.source = message.sourceUrl;
    line.line = message.sourceLine > 0 ? static_cast<uint32_t>(message.sourceLine) : 0;
    client->console(line);
}

static void navigate(uint32_t from, Where where, const std::string& url, const NavigationPost* post, bool replace) {
    PP::NavigateRequest request;
    request.fromDoc = from;
    request.where = static_cast<PP::NavigateWhere>(where);
    request.cause = cause;
    request.url = url;
    request.replace = replace;
    request.post = post != nullptr;
    if (post) request.contentType = post->contentType;
    client->navigate(std::move(request), post ? std::string_view(post->body) : std::string_view());
}

/// The tab's page has another entry, or a new one: `leftAt` is where the one before it was scrolled to.
/// Not empty: why it cannot have it.
static std::string entryChanged(const Zepra::WebCore::HistoryRecord& record, bool push, float leftAt) {
    return client->historyEntry({push, record.url, record.state, record.manualScroll, leftAt});
}

static void traverse(int delta) { client->traverse(delta); }

static int historyLength() { return told.historyLength; }
static void setHistoryLength(int length) { told.historyLength = length; }
static bool mayPlaySound() { return told.mayPlaySound; }
static float zoom() { return told.zoom; }
static std::string packCss() { return std::exchange(told.packCss, {}); }

/// For what only the browser process has
static void notHere(const char* who) {
    std::cerr << "[Page] " << who << " is not in a page process" << std::endl;
    std::abort();
}

#else

[[maybe_unused]] static uint32_t numberOf(Token) { return 0; }
[[maybe_unused]] static void registered(Token, uint32_t) {}
[[maybe_unused]] static void dropNumber(uint32_t) {}
[[maybe_unused]] static void gone(Token) {}
[[maybe_unused]] static PageResponse fetch(Token, const PageRequest&, bool) { return {}; }
[[maybe_unused]] static FrameAnswer frameDocument(uint32_t, uint32_t, const DocumentRequest&, bool,
                                                  const std::function<bool()>&) { return {}; }
[[maybe_unused]] static uint32_t localDocument(uint32_t, uint32_t, bool) { return 0; }
[[maybe_unused]] static bool policies(Token, const std::vector<std::string>&) { return false; }
[[maybe_unused]] static Zepra::WebCore::PageServices servicesOf(Token, bool) { return {}; }
[[maybe_unused]] static std::string cookies(Token) { return {}; }
[[maybe_unused]] static void setCookie(Token, const std::string&) {}
[[maybe_unused]] static void console(const Zepra::WebCore::ConsoleMessage&) {}
[[maybe_unused]] static void navigate(uint32_t, Where, const std::string&, const NavigationPost*, bool) {}
[[maybe_unused]] static std::string entryChanged(const Zepra::WebCore::HistoryRecord&, bool, float) { return {}; }
[[maybe_unused]] static void traverse(int) {}
[[maybe_unused]] static int historyLength() { return 1; }
[[maybe_unused]] static void setHistoryLength(int) {}
[[maybe_unused]] static bool mayPlaySound() { return false; }
[[maybe_unused]] static float zoom() { return 1; }
[[maybe_unused]] static std::string packCss() { return {}; }
[[maybe_unused]] static void notHere(const char*) {}

#endif

/// The page may have no WebSocket: the browser does not open any for a page process yet
[[maybe_unused]] static Zepra::WebCore::WebSocketHost noSockets() {
    return {[](const std::string&, const std::vector<std::string>&, std::function<void()>) { return uint64_t{0}; },
            [](uint64_t) { return std::vector<Zepra::WebCore::SocketNews>(); }, [](uint64_t, std::string, bool) {},
            [](uint64_t, int, const std::string&, bool) {}, [](uint64_t) {}};
}

/// ... and no EventSource
[[maybe_unused]] static Zepra::WebCore::EventStreamHost noStreams() {
    return {[](const Zepra::WebCore::StreamRequest&, std::function<void()>) { return uint64_t{0}; },
            [](uint64_t) { return std::vector<Zepra::WebCore::StreamNews>(); }, [](uint64_t) {}};
}

} // namespace ToBrowser
