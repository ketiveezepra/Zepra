// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file remote_page.hpp
 * @brief The browser's side of a tab's page that runs in a process of its own
 *
 * PageHost has the page processes and the thread that talks to them, RemotePage
 * is one of them and the document it shows. The process is taken to be hostile:
 * what it sends is checked, what it says about itself decides nothing, and
 * the main thread never waits for it.
 *
 * Everything here is for the main thread, unless it says otherwise.
 *
 * Where there are no page processes (no ZEPRA_PAGE_PROCESS) every start fails
 * as Unsupported: remote_page_stub.cpp.
 */

#pragma once

#include "broker/cookie_broker.hpp"
#include "broker/document_broker.hpp"
#include "broker/frame_registry.hpp"
#include "broker/net_broker.hpp"
#include "broker/storage_broker.hpp"
#include "page_messages.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace ZepraBrowser {

struct PageEnds;        // page_ends.hpp
class PageConnection;   // page_connection.hpp

/// ZEPRA_SITE_ISOLATION=1, read once
bool siteIsolationAsked();

// ---------------------------------------------------------------------------
// What the browser gives
// ---------------------------------------------------------------------------

struct PageLimits {
    using Time = std::chrono::milliseconds;
    Time ready{15000};        ///< from the start to Ready
    Time stuck{15000};        ///< the oldest message that cannot be dropped finds no room
    Time leaving{500};        ///< from leave() to the end
    Time oldPicture{1000};    ///< the page before stays in sight
    Time keyAnswer{1000};     ///< what became of a key
    Time copyAnswer{1000};    ///< CopyText after the copy or cut
    size_t pageStarts = 10;   ///< that scripts of a tab cause, in 10 s
    size_t stateBytes = 32 * 1024 * 1024;   ///< history.state of a tab, together
    uint32_t documents = 10000;             ///< that a process may ever have
    // Bytes the browser holds because of pages (page_memory.hpp)
    uint64_t processBytes = 512ull * 1024 * 1024;   ///< of one process
    uint64_t uploadBytes = 256ull * 1024 * 1024;    ///< of those, what it sent itself
    uint64_t copyBytes = 352ull * 1024 * 1024;      ///< besides, copies of uploads that are being sent, of one process
    uint64_t allBytes = 1024ull * 1024 * 1024;      ///< of all processes
    uint64_t leastBytes = 32ull * 1024 * 1024;      ///< that each may have when the others took the rest
};

enum class PagePool { Fetch, Frame };

/// For a transport that can stop: while it works for `fetch` or `document` on
/// this thread, it has this much of the answer's body by now. False: the page
/// has no room for more or does not want it. Always true on other threads.
/// Without it a body counts only once all of it is there.
bool pageBodyGrows(uint64_t bytes);

struct PageHostWiring {
    // ---- Called on a pool's thread ----
    /// brokerFetch(). `reason` is for the console.
    std::function<Broker::PageResponse(Broker::FrameToken, const Broker::PageRequest&, int pageId, std::string* reason)> fetch;
    /// brokerDocument()
    std::function<Broker::DocumentAnswer(const Broker::FrameRecord& asker, Broker::FrameToken around, int pageId,
                                         const Broker::DocumentRequest&, const std::function<bool()>& wanted)> document;

    // ---- Called on any thread ----
    /// Runs the job on fetchPool() or framePool(). `priority` as FetchPool's
    std::function<void(PagePool, const std::string& host, uint8_t priority, std::function<void()> job)> post;
    /// Makes the main thread call runMainThreadCalls() soon, and with `frame`
    /// paint too: NXRender::wakeLoop() and wake()
    std::function<void(bool frame)> wake;
    /// What page processes print, and what happened to them; whole lines. Empty: std::cerr
    std::function<void(const std::string&)> print;

    // ---- Called on the main thread ----
    /// pageLauncher()
    std::function<void(PageEnds&)> launch;
    /// A new page id in the tab, entered where tabOfPage() looks; and its end
    std::function<int(int tabId)> newPageId;
    std::function<void(int pageId)> forgetPageId;
    /// Puts RGBA rows without padding in `texture` (0: a new one) and gives its
    /// number, 0 when that failed. The page may write to them meanwhile.
    std::function<uint32_t(uint32_t texture, int width, int height, const uint8_t* pixels)> upload;
    std::function<void(uint32_t texture)> dropTexture;

    // They outlive the host
    Broker::FrameRegistry* frames = nullptr;
    Broker::CookieBroker* cookies = nullptr;
    Broker::StorageBroker* storage = nullptr;

    PageLimits limits;
};

// ---------------------------------------------------------------------------
// What a page wants from the browser
// ---------------------------------------------------------------------------

/// Another page. The browser has parsed the address and asked pageMayLoad().
struct PageNavigation {
    Zepra::PageProcess::NavigateWhere where = Zepra::PageProcess::NavigateWhere::Here;
    std::string url;           ///< http(s); mailto or tel with OtherApp
    std::string initiator;     ///< FrameRecord::initiatorUrl() of the document that asks
    /// The user pressed or typed just now, which is used up. Always so for a
    /// new tab and another application.
    bool byUser = false;
    bool post = false;
    std::string body, contentType;   ///< of the POST
    bool replace = false;
};

/// A new tab nobody clicked for
struct PagePopupBlocked {
    std::string url;
};

/// The document has a new entry, or another one in place of its current one.
/// Its record has the address already.
struct PageHistoryEntry {
    bool push = false;
    std::string url;
    std::shared_ptr<const std::string> state;   ///< as HistoryRecord's
    bool manualScroll = false;
    float leftAt = 0;          ///< how far the entry before was scrolled
};

struct PageTraversal {
    int delta = 0;
    bool byUser = false;       ///< if not, ask PageHost::mayStartPage() before it leaves the page
};

/// The page did nothing with this key: the browser's shortcuts may have it
struct PageKey {
    Zepra::PageProcess::InputEvent event;
    /// It did not even answer: only what gets the user away from it may be
    /// done, reload, back, forward and stop
    bool unanswered = false;
};

/// For the clipboard: the user copied or cut just now
struct PageCopy {
    std::string text;
};

using PageNews = std::variant<PageNavigation, PagePopupBlocked, PageHistoryEntry, PageTraversal, PageKey, PageCopy,
                              Zepra::PageProcess::ConsoleLine>;

/// What the page shows of itself around its picture. All of it is only text and numbers to paint.
struct PageLook {
    std::string title;         ///< one line; "" until the page says one
    bool overLink = false;
    std::optional<uint32_t> tint;   ///< 0xRRGGBB
    float scrollY = 0, pageHeight = 0;
    bool loading = true;
    bool tookTyping = false;
    bool operator==(const PageLook&) const = default;
};

// ---------------------------------------------------------------------------

enum class PageFailure {
    None,
    Unsupported,    ///< no page processes on this system
    Launch,
    NoAnswer,       ///< it did not get ready in time
    OtherBuild,
    Sandbox,
    Protocol,       ///< it sent something it should not
    Ended,          ///< it crashed or was killed
    Stuck,          ///< it took no more messages
};

/// A document for a process to show
struct RemoteDocument {
    /// `url`, `policies` (headerPolicyTexts() of the answer) and what the page
    /// is told. doc and the numbers and sizes of bodies are filled in.
    Zepra::PageProcess::Commit head;
    std::string body;
    std::string packCss;
};

class PageHost;

/// One page process. Made by PageHost::start(); its end is the process's.
class RemotePage {
public:
    ~RemotePage();
    RemotePage(const RemotePage&) = delete;
    RemotePage& operator=(const RemotePage&) = delete;

    int tabId() const;
    /// None: it works, or is still starting
    PageFailure failure() const;
    /// For the user, one sentence; and the technical reason, one line
    std::string failureText() const;
    const std::string& failureDetail() const;

    /**
     * @brief Shows this document, once per process, and holds it to the origin
     *        of its URL from then on.
     *
     * False, and nothing happens, when it is not one for a page process: no
     * http(s) URL with a clear host, or larger than a body may be. The caller then
     * shows its own message and never the document. The process may
     * still be starting.
     */
    [[nodiscard]] bool commit(RemoteDocument document);
    bool committed() const;
    /// The document's, as the registry has it; none before commit() and after a failure
    Broker::FrameToken token() const;

    // ---- What the page is told. Before it is ready the last of each is kept ----
    void resize(const Zepra::PageProcess::ResizeView& view);
    void environment(const Zepra::PageProcess::Environment& environment);
    /// `front`: its tab is the one in front. Only then do its requests act.
    void show(const Zepra::PageProcess::Visibility& visibility, bool front);
    /// A real event of the user's. Its `sequence` is filled in. Moves are
    /// joined until runMainThreadCalls().
    void input(Zepra::PageProcess::InputEvent event);
    /// Text to paste is read when the user presses the key, never because of takeNews()
    void edit(Zepra::PageProcess::EditCommand command);
    /// The document goes to another of its entries: `url` as takeNews() gave
    /// it. A page that is busy only gets the last of several in a row.
    void showEntry(const std::string& url, std::shared_ptr<const std::string> state, bool manualScroll, float scrollY,
                   uint32_t historyLength);

    // ---- What it says. For the page a tab shows, not for one on its way ----
    /// Call it after every wake, for tabs behind too: those have a turn twice a second at most
    std::vector<PageNews> takeNews();
    /// Of a tab behind as takeNews() found it
    const PageLook& look();

    // ---- Its picture ----
    /// The page before stays in sight until this one paints, or for a second
    void adoptPicture(RemotePage& before);
    /// The texture to paint, 0: nothing yet. With the picture's size in framebuffer pixels
    uint32_t picture(int* width = nullptr, int* height = nullptr);
    /// It has painted itself
    bool hasPainted() const;

private:
    friend class PageHost;
    struct State;
    explicit RemotePage(std::unique_ptr<State> state);
    std::unique_ptr<State> state_;
};

class PageHost {
public:
    /// The thread that makes it is the main thread
    explicit PageHost(PageHostWiring wiring);
    /// Ends every process. Every RemotePage must be gone.
    ~PageHost();
    PageHost(const PageHost&) = delete;
    PageHost& operator=(const PageHost&) = delete;

    /// Starts a process for a document of the tab. Never null: when it cannot
    /// be started the page has a failure(). It knows nothing of the document
    /// before commit(), so start it with the request.
    std::unique_ptr<RemotePage> start(int tabId);
    /// The tab goes elsewhere. The page may end what it does for half a second;
    /// nothing it wants for itself is done any more.
    void leave(std::unique_ptr<RemotePage> page);

    /// Storage calls and time limits. From NXRender's loop callback: it must
    /// not wait for a frame, and it runs in nested loops too. It takes a few
    /// milliseconds at most, and wakes the loop again when there is more.
    void runMainThreadCalls();

    /// The account is locked: what a page asks for is dropped
    void setLocked(bool locked);
    /// Counts a page that a script makes the tab load; false: too many just
    /// now. takeNews() has done it for a PageNavigation.
    bool mayStartPage(int tabId);
    /// The tab is closed
    void forgetTab(int tabId);

    struct Shared;   // with the pages

private:
    std::shared_ptr<Shared> shared_;
};

} // namespace ZepraBrowser
