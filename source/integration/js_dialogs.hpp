// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

// A page's alert(), confirm() and prompt(), the "Leave this page?" question,
// and the pop-up blocker's bookkeeping.
//
// The engine is synchronous: confirm() returns only once the user answered.
// Controller::run() hands the dialog to a Runner that blocks until the
// dialog is done; the browser's runner pumps window events and paints frames
// (no page tasks run meanwhile), a test's runner answers at once. A dialog
// belongs to one tab and covers only that tab's content area. Its heading
// names the page's origin ("example.com says"), so a page cannot pass its
// text off as the browser's. Only its buttons (and Enter, Escape) close it.
//
// A tab in the background gets the cancel answer at once (false, null).
// From the third dialog within 10 s on one page the dialog offers "Prevent
// this page from creating more dialogs"; once ticked, the page's later
// dialogs return at once.
//
// No GPU or DOM code: layout() measures with a function the browser gives,
// and the browser draws what it returns.

#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "devtools/text_field.hpp"
#include "input/events.h"
#include "scripting/dialog_history.hpp"

namespace ZepraBrowser::JsDialogs {

enum class Kind { Alert, Confirm, Prompt, LeavePage };

struct Request {
    Kind kind = Kind::Alert;
    int tabId = 0;
    std::string origin;        ///< originLabel() of the page that asked
    std::string message;
    std::string defaultValue;  ///< prompt()'s second argument
};

struct Answer {
    bool accepted = false;     ///< OK (Leave for LeavePage); false for Cancel or no dialog
    std::string text;          ///< what the prompt's field held (accepted only)
};

/// What one page has asked for; it lives with the page (ScriptContext::dialogHistory)
using PageHistory = Zepra::WebCore::DialogHistory;
inline constexpr size_t kSuppressAfter = 3;
inline constexpr double kSuppressWindowMs = 10000.0;
/// A message longer than this is cut (at a code point) before it is shown
inline constexpr size_t kMaxMessageBytes = 16 * 1024;

/// Where keyboard focus is inside the dialog
enum class Focus { Field, Checkbox, Cancel, Ok };

struct Dialog {
    Request request;
    DevTools::TextField field;    ///< the prompt's text
    bool offerSuppress = false;
    bool suppressChecked = false;
    Focus focus = Focus::Ok;
    float scroll = 0;             ///< the message's scroll offset (a long message scrolls inside)
    bool done = false;
    Answer answer;

    bool hasCancel() const { return request.kind != Kind::Alert; }
    bool hasField() const { return request.kind == Kind::Prompt; }
};

/// Blocks until dialog.done (or gives up: an unfinished dialog is cancelled)
using Runner = std::function<void(Dialog& dialog)>;

/// What a key did to the open dialog
enum class KeyResult {
    Ignored,   ///< not the dialog's key (the browser may defer it)
    Used,      ///< handled (typed, moved focus, closed the dialog...)
    Copy,      ///< put the field's selectedText() on the clipboard
    Cut,       ///< put the field's lastCut() on the clipboard
    Paste,     ///< insert the clipboard's text with pasteText()
};

class Controller {
public:
    void setRunner(Runner runner) { runner_ = std::move(runner); }

    /// Shows a dialog for the page and waits for the answer. Without a
    /// runner, for a tab that is not `activeTabId`, while another dialog is
    /// open or after the page suppressed its dialogs, it returns the cancel
    /// answer at once. `history` (optional) is the asking page's.
    Answer run(const Request& request, int activeTabId, PageHistory* history);

    bool open() const { return current_ != nullptr; }
    Dialog* current() { return current_; }
    const Dialog* current() const { return current_; }

    /// A button: OK (Leave) when `accepted`, else Cancel (Stay)
    void finish(bool accepted);
    /// Closed from outside (the tab was switched, closed or navigated): Cancel
    void cancel() { finish(false); }

    KeyResult key(NXRender::KeyCode key, const std::string& text, bool primary, bool shift);
    void pasteText(const std::string& text);
    void toggleSuppress();

private:
    Runner runner_;
    Dialog* current_ = nullptr;
};

/// The browser's one controller
Controller& controller();

/// The name a dialog's heading uses for a page: its host (without "www."),
/// "This file" for file: pages, "This page" otherwise
std::string originLabel(const std::string& pageUrl);
/// "example.com says" / "Leave this page?"
std::string headingFor(const Request& request);
std::string okLabel(Kind kind);
std::string cancelLabel(Kind kind);
/// The fixed text of the Leave page question (a page's own text is never shown there)
const char* leavePageMessage();

/// Valid UTF-8 (invalid bytes become U+FFFD), "\r\n" and "\r" as "\n", tabs
/// as spaces, other control characters dropped, cut at kMaxMessageBytes
std::string sanitizeMessage(const std::string& message);

using Measure = std::function<float(const std::string&)>;
/// Lines no wider than maxW: split at "\n", broken between words, and a
/// word wider than a line broken between code points. Never empty (an
/// empty message is one empty line).
std::vector<std::string> wrapText(const std::string& text, float maxW, const Measure& measure,
                                  size_t maxLines = 2000);

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    bool contains(float px, float py) const { return px >= x && px < x + w && py >= y && py < y + h; }
};

/// Where everything of the dialog goes inside the tab's content rect
struct Layout {
    Rect box;
    Rect message;               ///< the visible part of the message (it scrolls inside)
    Rect field;                 ///< prompt only
    Rect checkbox;              ///< the tick box and its label (offerSuppress only)
    Rect cancel, ok;
    std::vector<std::string> lines;
    std::string checkboxLabel;  ///< cut to fit
    float lineHeight = 19;
    float maxScroll = 0;        ///< how far the message scrolls
};
inline constexpr float kMessageFontSize = 13.0f;
inline constexpr float kMaxHeightShare = 0.6f;   ///< of the content area's height

/// `measure` measures at kMessageFontSize
Layout layout(const Dialog& dialog, const Rect& content, const Measure& measure);

/// What a click at (x, y) does; true when it closed the dialog or used the click
/// (a click on the backdrop or the message is used and does nothing)
bool click(Controller& controller, const Layout& layout, float x, float y);

// ---------------------------------------------------------------------------
// Pop-ups
// ---------------------------------------------------------------------------

/// The pop-ups a tab's page tried to open without a user gesture
class PopupBlocker {
public:
    static constexpr size_t kMaxPerTab = 8;
    void note(int tabId, const std::string& url);
    /// Newest last
    std::vector<std::string> blocked(int tabId) const;
    size_t count(int tabId) const;
    /// The newest one, taken off the list
    std::optional<std::string> takeLatest(int tabId);
    /// The tab shows another page, or is gone
    void clearTab(int tabId);

private:
    std::unordered_map<int, std::vector<std::string>> blocked_;
};

/// The windows (tabs) pages opened with window.open, by the handle the
/// page's WindowProxy holds. A handle exists from window.open() on; its tab
/// is created once the script task is over (bind).
class OpenedWindows {
public:
    /// A new handle for a window `openerTabId` opens
    int reserve(int openerTabId);
    void bind(int handle, int tabId);
    /// The tab, or 0 while it is not created yet; -1 once it is gone
    int tabFor(int handle) const;
    int openerOf(int handle) const;
    void tabClosed(int tabId);
    /// Handles still waiting for their tab, oldest first, with the URL to load
    struct Pending {
        int handle = 0;
        int openerTabId = 0;
        std::string url;
        std::string initiator;
        bool noOpener = false;
    };
    void queue(Pending pending) { pending_.push_back(std::move(pending)); }
    /// A window still waiting for its tab loads `url` instead; false when it is not waiting
    bool retarget(int handle, const std::string& url);
    std::vector<Pending> takePending();
    bool hasPending() const { return !pending_.empty(); }

private:
    struct Entry { int opener = 0; int tab = 0; };
    std::unordered_map<int, Entry> entries_;
    std::vector<Pending> pending_;
    int next_ = 1;
};

}  // namespace ZepraBrowser::JsDialogs
