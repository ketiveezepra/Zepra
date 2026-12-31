// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

// Browser glue for what pages ask of the user (included by zepra_browser.cpp):
//
//  - alert/confirm/prompt and "Leave this page?" (js_dialogs.hpp): the
//    nested event loop that keeps the window alive while the script waits,
//    the input filter that keeps the page from seeing events meanwhile, and
//    the painting. A click on the browser's own UI (another tab, the address
//    bar) or a browser shortcut answers Cancel and is handled once the script
//    is done with the answer.
//  - window.open: the user-gesture gate, the pop-up blocker's bar ("Open",
//    "Always allow on <site>"), and what a WindowProxy asks for.
//  - Downloads a page starts without a gesture: an Allow / Cancel bar.
//  - Opening a downloaded program or script asks first.

#include "js_dialogs.hpp"
#include "user_activation.hpp"

namespace JD = ZepraBrowser::JsDialogs;

void handleNXEvent(const NXRender::Event& event);
void onCloseTab(int tabId);
static Tab* tabById(int tabId);
static ZepraBrowser::Shortcuts::Table& shortcutTable();
/// The press state a dialog's button release leaves behind (zepra_browser.cpp, with the press state)
static void resetPagePressAfterDialog();

static JD::PopupBlocker g_popupBlocker;
static JD::OpenedWindows g_openedWindows;
static int g_modalDepth = 0;

static bool jsDialogModalRunning() { return g_modalDepth > 0; }

// ---------------------------------------------------------------------------
// The tab-modal dialog
// ---------------------------------------------------------------------------

// Events that came while a dialog was open and belong to the browser (a
// click on a tab, Ctrl+W): handled once the script that asked is done
struct DeferredInput {
    NXRender::Event event;
    bool releaseOnly = false;   // a button release: only the press state is reset
};
static std::vector<DeferredInput> g_deferredInput;

static JD::Rect jsDialogContentRect() {
    const float x = getSidebarOffset(), y = pageTop();
    return {x, y, std::max(0.0f, (float)g_width - x), std::max(0.0f, contentAreaHeight())};
}

static JD::Layout jsDialogLayout(const JD::Dialog& dialog) {
    return JD::layout(dialog, jsDialogContentRect(),
                      [](const std::string& s) { return textWidth(s, JD::kMessageFontSize); });
}

// The runner: window events and frames, no page tasks, until the dialog closes
static void runJsDialogModal(JD::Dialog& dialog) {
    ++g_modalDepth;
    struct Leave {
        ~Leave() {
            --g_modalDepth;
            NXRender::requestFrame();
        }
    } leave;
    g_contextMenu.hide();
    if (g_selectPopup.isOpen()) g_selectPopup.close();
    NXRender::requestFrame();
    PageScope top(0);   // a frame's script may ask: the window shows the tab's page
    NXRender::runWhile([&dialog] { return !dialog.done; });
}

// The cancel answer to the open dialog, and the event saved for later
static void deferAndCancelDialog(const NXRender::Event& event) {
    JD::controller().cancel();
    g_deferredInput.push_back({event, false});
}

/// While a dialog is open: its keys and clicks; true when the event is used
/// (every input event is: the page sees none of them)
static bool jsDialogFilterEvent(const NXRender::Event& event) {
    if (!jsDialogModalRunning()) return false;
    if (event.type == NXRender::EventType::FileDrop) {
        // A drop opens the file in the tab: after the script that asked is done
        g_deferredInput.push_back({event, false});
        return true;
    }
    JD::Controller& dialogs = JD::controller();
    JD::Dialog* dialog = dialogs.current();
    if (!dialog || dialog->done) return event.isKeyboard() || event.isMouse();

    if (event.isKeyboard()) {
        if (event.type == NXRender::EventType::TextInput) {
            if (dialog->hasField() && dialog->focus == JD::Focus::Field && !event.textInput.empty())
                dialog->field.insert(event.textInput);
            NXRender::requestFrame();
            return true;
        }
        if (event.type != NXRender::EventType::KeyDown) return true;
        const auto key = static_cast<NXRender::KeyCode>(event.key.key);
        const auto& mods = event.key.modifiers;
        const bool primary = ZepraBrowser::Shortcuts::kMac ? mods.meta : mods.ctrl;
        switch (dialogs.key(key, event.textInput, primary, mods.shift)) {
            case JD::KeyResult::Copy:
                if (dialog->field.hasSelection()) ZepraBrowser::Clipboard::instance().copy(dialog->field.selectedText());
                break;
            case JD::KeyResult::Cut:
                if (!dialog->field.lastCut().empty()) ZepraBrowser::Clipboard::instance().copy(dialog->field.lastCut());
                break;
            case JD::KeyResult::Paste: dialogs.pasteText(ZepraBrowser::Clipboard::instance().paste()); break;
            case JD::KeyResult::Ignored:
                // A browser shortcut (close or switch the tab, new tab, quit): Cancel, then the shortcut
                if (shortcutTable().find(key, mods)) deferAndCancelDialog(event);
                break;
            case JD::KeyResult::Used: break;
        }
        NXRender::requestFrame();
        return true;
    }
    if (event.isMouse()) {
        const float x = event.mouse.x, y = event.mouse.y;
        g_mouseX = x;
        g_mouseY = y;
        const JD::Rect content = jsDialogContentRect();
        const bool left = event.mouse.button == NXRender::MouseButton::Left;
        if (event.type == NXRender::EventType::MouseDown) {
            if (!content.contains(x, y)) {
                // The browser's own UI: another tab, the address bar, a toolbar button
                if (left) deferAndCancelDialog(event);
            } else if (left) {
                JD::click(dialogs, jsDialogLayout(*dialog), x, y);
            }
        } else if (event.type == NXRender::EventType::MouseUp) {
            if (left) g_deferredInput.push_back({event, true});
        } else if (event.type == NXRender::EventType::MouseWheel) {
            JD::Layout l = jsDialogLayout(*dialog);
            if (l.box.contains(x, y))
                dialog->scroll = std::clamp(dialog->scroll - event.mouse.wheelDelta * 40.0f, 0.0f, l.maxScroll);
        }
        NXRender::requestFrame();
        return true;
    }
    return false;   // window events (resize, close, focus) as always
}

/// What waited for the dialog to close; called between events, never inside a script
static void replayDeferredInput() {
    if (jsDialogModalRunning() || g_deferredInput.empty()) return;
    std::vector<DeferredInput> events;
    events.swap(g_deferredInput);
    for (const DeferredInput& input : events) {
        if (input.releaseOnly) {
            // The press that came before the dialog is over: no drag, no click
            resetPagePressAfterDialog();
            continue;
        }
        handleNXEvent(input.event);
    }
}

// Light dialog colours (as the panels)
namespace DialogColor {
static const uint32_t bg = 0xFFFFFF, border = 0xE0D6E3, text = 0x231C2B, sub = 0x6F6577, accent = 0x8B5CF6,
                      accentText = 0xFFFFFF, button = 0xF3EEF5, buttonHover = 0xE8E0EC, field = 0xFFFFFF,
                      selection = 0xD9CCFB;
}

/// The open dialog over the tab's content area (the tab strip and toolbar stay usable)
static void paintJsDialog() {
    JD::Dialog* dialog = JD::controller().current();
    if (!dialog || dialog->done) return;
    const JD::Rect content = jsDialogContentRect();
    const JD::Layout l = jsDialogLayout(*dialog);
    dialog->scroll = std::clamp(dialog->scroll, 0.0f, l.maxScroll);
    const float size = JD::kMessageFontSize;

    gfx::rect(content.x, content.y, content.w, content.h, 0x000000, 96);
    gfx::rrect(l.box.x - 1, l.box.y - 1, l.box.w + 2, l.box.h + 2, 13, DialogColor::border);
    gfx::rrect(l.box.x, l.box.y, l.box.w, l.box.h, 12, DialogColor::bg);

    // "<origin> says": who is asking, never the page's own words
    const std::string heading = fitText(JD::headingFor(dialog->request), l.box.w - 40, size);
    text(heading, l.box.x + 20, l.box.y + 31, DialogColor::text, size);
    text(heading, l.box.x + 20.6f, l.box.y + 31, DialogColor::text, size);   // a heavier line

    // The message, scrolling inside its area when it is long
    g_nxGpu.pushClip(NXRender::Rect(l.message.x, l.message.y, l.message.w + 12, l.message.h));
    const size_t firstLine = (size_t)std::max(0.0f, std::floor(dialog->scroll / l.lineHeight));
    for (size_t i = firstLine; i < l.lines.size(); ++i) {
        const float top = l.message.y + i * l.lineHeight - dialog->scroll;
        if (top > l.message.y + l.message.h) break;
        text(l.lines[i], l.message.x, top + 14, DialogColor::text, size);
    }
    g_nxGpu.popClip();
    if (l.maxScroll > 0) {
        const float trackH = l.message.h, thumbH = std::max(18.0f, trackH * trackH / (trackH + l.maxScroll));
        const float thumbY = l.message.y + (trackH - thumbH) * (dialog->scroll / l.maxScroll);
        gfx::rrect(l.message.x + l.message.w + 6, thumbY, 4, thumbH, 2, 0xC9BED0);
    }

    // The prompt's field: selection, text, caret (scrolled so the caret shows)
    if (dialog->hasField()) {
        const bool focused = dialog->focus == JD::Focus::Field;
        gfx::rrect(l.field.x, l.field.y, l.field.w, l.field.h, 6, focused ? DialogColor::accent : DialogColor::border);
        gfx::rrect(l.field.x + (focused ? 2 : 1), l.field.y + (focused ? 2 : 1), l.field.w - (focused ? 4 : 2),
                   l.field.h - (focused ? 4 : 2), 5, DialogColor::field);
        const std::string& value = dialog->field.text();
        const float inner = l.field.w - 20;
        const float caretX = textWidth(value.substr(0, dialog->field.caret()), size);
        const float shift = std::max(0.0f, caretX - inner);
        const float tx = l.field.x + 10 - shift;
        g_nxGpu.pushClip(NXRender::Rect(l.field.x + 4, l.field.y, l.field.w - 8, l.field.h));
        if (dialog->field.hasSelection()) {
            const float a = textWidth(value.substr(0, dialog->field.selectionStart()), size);
            const float b = textWidth(value.substr(0, dialog->field.selectionEnd()), size);
            gfx::rect(tx + a, l.field.y + 7, b - a, l.field.h - 14, DialogColor::selection);
        }
        text(value, tx, l.field.y + 20, DialogColor::text, size);
        if (focused && (g_cursorBlink / 30) % 2 == 0) gfx::rect(tx + caretX, l.field.y + 7, 1.5f, l.field.h - 14, DialogColor::text);
        g_nxGpu.popClip();
    }

    // "Prevent this page from creating more dialogs"
    if (dialog->offerSuppress) {
        const float bx = l.checkbox.x, by = l.checkbox.y + 4;
        const bool focused = dialog->focus == JD::Focus::Checkbox;
        if (focused) gfx::rrect(bx - 2, by - 2, 18, 18, 4, DialogColor::accent);
        gfx::rrect(bx, by, 14, 14, 3, dialog->suppressChecked ? DialogColor::accent : DialogColor::border);
        if (!dialog->suppressChecked) gfx::rrect(bx + 1, by + 1, 12, 12, 2, DialogColor::bg);
        else svg("ui-check.svg", bx + 1, by + 1, 12, DialogColor::accentText);
        text(l.checkboxLabel, bx + 22, by + 12, DialogColor::sub, 12.0f);
        if (hit(l.checkbox.x, l.checkbox.y, l.checkbox.w, l.checkbox.h)) g_uiHoverHand = true;
    }

    auto button = [&](const JD::Rect& r, const std::string& label, bool primary, bool focused) {
        const bool over = hit(r.x, r.y, r.w, r.h);
        if (focused) gfx::rrect(r.x - 3, r.y - 3, r.w + 6, r.h + 6, 9, primary ? 0xC9B5FB : DialogColor::border);
        uint32_t fill = primary ? DialogColor::accent : (over ? DialogColor::buttonHover : DialogColor::button);
        gfx::rrect(r.x, r.y, r.w, r.h, 7, fill);
        if (primary && over) gfx::rrect(r.x, r.y, r.w, r.h, 7, 0x000000, 24);
        const float w = textWidth(label, size);
        text(label, r.x + (r.w - w) / 2, r.y + 21, primary ? DialogColor::accentText : DialogColor::text, size);
        if (over) g_uiHoverHand = true;
    };
    if (dialog->hasCancel())
        button(l.cancel, JD::cancelLabel(dialog->request.kind), false, dialog->focus == JD::Focus::Cancel);
    button(l.ok, JD::okLabel(dialog->request.kind), true, dialog->focus == JD::Focus::Ok);
}

static void logToTab(int tabId, const std::string& level, const std::string& message) {
    if (Tab* tab = tabById(tabId)) {
        Zepra::WebCore::ConsoleMessage entry;
        entry.level = level;
        entry.text = message;
        if (inPageProcess()) ToBrowser::console(entry);
        else tab->logConsole(std::move(entry));
    }
}

/// While one of these lives, pages are being left: alert(), confirm() and
/// prompt() return at once (HTML's termination nesting level)
struct LeavingPages {
    static inline int count = 0;
    LeavingPages() { ++count; }
    ~LeavingPages() { --count; }
    LeavingPages(const LeavingPages&) = delete;
    LeavingPages& operator=(const LeavingPages&) = delete;
};

static JD::Answer askUser(JD::Kind kind, int tabId, const std::string& pageUrl, Zepra::WebCore::DialogHistory* history,
                          const std::string& message, const std::string& defaultValue = {}) {
    if (inPageProcess()) {
        if (kind != JD::Kind::LeavePage) logToTab(tabId, "warning", "A dialog from this page was not shown: " + message);
        return {};
    }
    if (!tabInFront(tabId)) {
        logToTab(tabId, "warning", "A dialog from this tab was dismissed: the tab is in the background");
        return {};
    }
    if (LeavingPages::count && kind != JD::Kind::LeavePage) {
        logToTab(tabId, "warning", "A dialog from this page was dismissed: the page is being left");
        return {};
    }
    JD::Request request;
    request.kind = kind;
    request.tabId = tabId;
    request.origin = JD::originLabel(pageUrl);
    request.message = message;
    request.defaultValue = defaultValue;
    return JD::controller().run(request, frontTabId(), history);
}

// ---------------------------------------------------------------------------
// Pop-ups and windows opened by pages
// ---------------------------------------------------------------------------

static bool sitePopupsAllowed(const std::string& pageUrl) {
    const std::string site = siteOfUrl(pageUrl);
    return !site.empty() &&
           g_sitePermissions.get(site, UD::SitePermission::Popups) == UD::PermissionSetting::Allow;
}

/// Whether the tab's page may open a new tab now: a click or key the
/// user just gave it (used up by this), or the site allowed pop-ups
/// (`pageId`: the frame that asks; the site is the tab's)
static bool mayOpenPopup(int tabId, const std::string& pageUrl, int pageId) {
    if (tabId != frontTabId()) return false;
    if (!pageId) pageId = tabId;
    if (inPageProcess()) {   // the browser decides, by what it saw itself
        consumePageActivation(pageId);
        return true;
    }
    return consumePageActivation(pageId) || sitePopupsAllowed(pageId == tabId ? pageUrl : urlOfPage(tabId));
}

/// A pop-up the tab's page may not open: the bar offers it (an empty URL,
/// a form's POST, is only reported: it cannot be sent again from the bar)
static void notePopupBlocked(int tabId, const std::string& url) {
    if (tabId == frontTabId() && !url.empty()) g_popupBlocker.note(tabId, url);
    logToTab(tabId, "warning", "A pop-up was blocked (opening a new tab needs a click or key press)" +
                                   (url.empty() ? std::string() : ": " + url));
    NXRender::requestFrame();
}

// What WindowProxies asked for during the last script task
struct WindowAction {
    enum Kind { Close, Focus, Navigate } kind = Close;
    int tabId = 0;
    std::string url;
    std::string initiator;
};
static std::vector<WindowAction> g_windowActions;

/// window.open, location on a WindowProxy, the bars' buttons: run once the script task is over
static void runQueuedWindowWork() {
    for (JD::OpenedWindows::Pending& open : g_openedWindows.takePending()) {
        if (scriptPausedIn(open.openerTabId)) {   // its page asked before it was paused: opens once it goes on
            g_openedWindows.queue(std::move(open));
            continue;
        }
        if (open.openerTabId != g_activeTabId || !tabById(open.openerTabId)) continue;
        if (open.url.empty()) openNewTab(ZepraBrowser::UI::kStartPageUrl);
        else openNewTab(open.url, nullptr, open.initiator);
        // openNewTab makes the new tab active (unless the page may not open that URL)
        if (g_activeTabId != open.openerTabId) {
            if (!open.noOpener) copySessionStorage(open.openerTabId, g_activeTabId);
            g_openedWindows.bind(open.handle, g_activeTabId);
        }
        else g_openedWindows.bind(open.handle, -1);
    }
    std::vector<WindowAction> actions;
    actions.swap(g_windowActions);
    for (const WindowAction& action : actions) {
        Tab* tab = tabById(action.tabId);
        if (!tab) continue;
        switch (action.kind) {
            case WindowAction::Close: onCloseTab(action.tabId); break;
            case WindowAction::Focus: onSelectTab(action.tabId); break;
            case WindowAction::Navigate:
                if (afterPausedScript(action.tabId, [action] { g_windowActions.push_back(action); })) break;
                if (action.tabId == g_activeTabId) {
                    navigateFromPage(action.url, action.initiator);
                } else {
                    // Loads when it is selected (nothing of the old page is shown again)
                    tab->parked.reset();
                    if (tab->loadCancel) tab->loadCancel->store(true);
                    ++tab->navigationId;
                    noteNavigation(*tab, action.url);
                    tab->pendingLoad = true;
                    tab->pendingUrl = action.url;
                    tab->pendingInitiator = action.initiator;
                    tab->url = action.url;
                    navigationAccepted(*tab);
                }
                break;
        }
    }
}

static bool hasQueuedWindowWork() { return g_openedWindows.hasPending() || !g_windowActions.empty(); }

/// Who asks when a page, a tab's at `pageUrl` or a frame's, opens a window
static std::string openerInitiator(int pageId, const std::string& pageUrl) {
    return framePage(pageId) || sandboxOf(pageId).flags.opaqueOrigin ? initiatorOf(pageId) : pageUrl;
}

/// window.open, WindowProxy and navigator.userActivation for a page (the
/// tab's, or the frame `pageId` in it), and its dialogs
static void installPageDialogs(Zepra::WebCore::ScriptContext& scripts, int tabId, const std::string& pageUrl, int pageId) {
    using namespace Zepra::WebCore;
    ScriptContext* page = &scripts;   // the handlers live in it, so it outlives them
    scripts.setAlertHandler([page, tabId, pageUrl](const std::string& message) {
        askUser(JD::Kind::Alert, tabId, pageUrl, &page->dialogHistory(), message);
    });
    scripts.setConfirmHandler([page, tabId, pageUrl](const std::string& message) {
        return askUser(JD::Kind::Confirm, tabId, pageUrl, &page->dialogHistory(), message).accepted;
    });
    scripts.setPromptHandler([page, tabId, pageUrl](const std::string& message,
                                                    const std::string& defaultValue) -> std::optional<std::string> {
        JD::Answer answer = askUser(JD::Kind::Prompt, tabId, pageUrl, &page->dialogHistory(), message, defaultValue);
        if (!answer.accepted) return std::nullopt;
        return answer.text;
    });
    scripts.setActivationQuery([pageId](bool sticky) {
        return sticky ? ZepraBrowser::UA::hasBeenActive(pageId) : ZepraBrowser::UA::hasTransientActivation(pageId);
    });
    scripts.setWindowOpenHandler([tabId, pageUrl, pageId](const WindowOpenRequest& request) -> int {
        if (!request.url.empty() &&
            !ZepraBrowser::Security::pageMayLoad(pageUrl, request.url, ZepraBrowser::Security::RequestKind::Navigation)) {
            logToTab(tabId, "error", "Not allowed to open " + request.url);
            return 0;
        }
        if (frameMayNotOpenTabs(pageId, request.url)) return 0;
        if (inPageProcess()) {
            logToTab(tabId, "warning", "window.open() cannot open a window for this page yet: " + request.url);
            return 0;
        }
        if (!mayOpenPopup(tabId, pageUrl, pageId)) {
            notePopupBlocked(tabId, request.url.empty() ? std::string(ZepraBrowser::UI::kStartPageUrl) : request.url);
            return 0;
        }
        const int handle = g_openedWindows.reserve(tabId);
        g_openedWindows.queue({handle, tabId, request.url, openerInitiator(pageId, pageUrl), request.noOpener});
        return handle;
    });
    scripts.setWindowControlHandler([tabId, pageUrl, pageId](int handle, WindowControl control, const std::string& url) -> bool {
        const int target = g_openedWindows.tabFor(handle);
        switch (control) {
            case WindowControl::IsClosed: return target < 0 || (target > 0 && !tabById(target));
            case WindowControl::Close:
                // Only a window this page opened
                if (target > 0 && g_openedWindows.openerOf(handle) == tabId) g_windowActions.push_back({WindowAction::Close, target, {}, {}});
                return true;
            case WindowControl::Focus:
                if (target > 0 && tabId == frontTabId()) g_windowActions.push_back({WindowAction::Focus, target, {}, {}});
                return true;
            case WindowControl::Navigate:
                if (!ZepraBrowser::Security::pageMayLoad(pageUrl, url, ZepraBrowser::Security::RequestKind::Navigation)) return false;
                if (target == 0) return g_openedWindows.retarget(handle, url);
                if (target > 0) g_windowActions.push_back({WindowAction::Navigate, target, url, openerInitiator(pageId, pageUrl)});
                return target > 0;
        }
        return false;
    });
}

/// A page's own UI asks before the tab leaves it (beforeunload), once the
/// user interacted with it. False: the user chose to stay.
static bool confirmLeavingPage() {
    if (jsDialogModalRunning() || !g_scriptContext) return true;
    Tab* tab = activeTab();
    if (!tab || !ZepraBrowser::UA::hasBeenActive(tab->id)) return true;
    NoScriptPause noPause;   // the caller is halfway through leaving the page
    {
        LeavingPages leaving;
        if (!g_scriptContext->beforeUnloadWantsConfirm()) return true;
    }
    if (!g_scriptContext) return true;   // a handler cannot take the page away, but be sure
    return askUser(JD::Kind::LeavePage, tab->id, g_currentUrl, nullptr, {}).accepted;
}

// ---------------------------------------------------------------------------
// Downloads a page started without a gesture
// ---------------------------------------------------------------------------

struct DownloadRequest {
    int tabId = 0;
    std::string url;
    std::string pageUrl;
    std::string filename;
    std::string linkName;   // what the link's download attribute says
    // A navigation's response that turned out to be a file (else the URL is fetched on Allow)
    bool haveBody = false;
    std::string mimeType;
    std::string contentDisposition;
    std::shared_ptr<std::string> body;
};
static std::vector<DownloadRequest> g_downloadRequests;   // at most one per tab

/// Whether a download the active tab's page asks for (initiator non-empty)
/// needs the user's yes: no click or key went with it
static bool downloadNeedsConsent(const std::string& initiator) {
    return !initiator.empty() && !ZepraBrowser::UA::hasTransientActivation(g_activeTabId);
}

static void askToDownload(DownloadRequest request) {
    if (request.filename.empty()) {
        request.filename = ZepraBrowser::Downloads::suggestedFilename(request.url, request.contentDisposition, request.mimeType,
                                                                      request.linkName);
    }
    g_downloadRequests.erase(std::remove_if(g_downloadRequests.begin(), g_downloadRequests.end(),
                                            [&](const DownloadRequest& r) { return r.tabId == request.tabId; }),
                             g_downloadRequests.end());
    std::cout << "[Downloads] Asking before " << request.url << " (no user gesture)" << std::endl;
    g_downloadRequests.push_back(std::move(request));
    NXRender::requestFrame();
}

/// A file that came for a frame: saved when the user clicked, else asked about first
static void saveFrameDownload(int tabId, const std::string& pageUrl, Broker::DocumentAnswer& file, bool gesture) {
    if (inPageProcess()) {
        logToTab(tabId, "warning", "A file from a frame of this page cannot be saved yet: " + file.url.substr(0, 200));
        return;
    }
    if (!siteAllowsDownloads(pageUrl)) {
        showNotice("Download blocked: " + siteOfUrl(pageUrl) + " may not download files");
        return;
    }
    if (gesture) {
        if (file.tooLarge) g_downloads.start(file.url);   // (its body is not here)
        else g_downloads.saveResponse(file.url, file.contentType, file.disposition, std::move(file.body));
        openPanel(SidebarPanel::Downloads);
        return;
    }
    DownloadRequest request;
    request.tabId = tabId;
    request.url = file.url;
    request.pageUrl = pageUrl;
    request.haveBody = !file.tooLarge;
    request.mimeType = file.contentType;
    request.contentDisposition = file.disposition;
    request.body = std::make_shared<std::string>(std::move(file.body));
    askToDownload(std::move(request));
}

/// A link with a download attribute was clicked, by the user or `byScript`:
/// false when it is one to follow. A click of the user lets scripts save one
/// file; for more the user is asked.
static bool saveLinkedFile(int pageId, int tabId, const std::string& url, const std::string& name, bool byScript) {
    namespace Sec = ZepraBrowser::Security;
    const std::string scheme = Sec::schemeOf(url);
    const bool inMemory = scheme == "blob" || scheme == "data";
    if (inPageProcess()) {   // the browser saves what the server says is a file
        if (inMemory) logToTab(tabId, "warning", "A file this page made cannot be saved yet: " + url.substr(0, 200));
        return inMemory;
    }
    const AskingPage asking = askingPage(pageId);
    // A file of another origin is gone to like any link: that site decides
    // with its Content-Disposition
    if (!inMemory && !((scheme == "http" || scheme == "https") && Sec::sameOrigin(asking.initiator, url))) return false;
    if (!asking.mayDownload) {
        logToTab(tabId, "error", "A sandboxed page may not download " + url.substr(0, 200));
        return true;
    }
    const std::string pageUrl = urlOfPage(tabId);
    if (!siteAllowsDownloads(pageUrl)) {
        showNotice("Download blocked: " + siteOfUrl(pageUrl) + " may not download files");
        return true;
    }
    DownloadRequest request;
    request.tabId = tabId;
    request.url = url;
    request.pageUrl = pageUrl;
    request.linkName = name;
    if (inMemory) {
        // Read now: the page may revoke the URL right after the click
        const std::shared_ptr<const FrameBlob> file = blobFor(pageId, url);
        if (!file) {
            logToTab(tabId, "error", "There is no file to download at " + url.substr(0, 200));
            return true;
        }
        request.haveBody = true;
        request.mimeType = file->type;
        request.body = std::make_shared<std::string>(file->data);
        if (scheme == "data") request.url = url.substr(0, 200);   // (what the list shows)
    }
    if (byScript ? !consumePageActivation(pageId) : !asking.gesture) {
        askToDownload(std::move(request));
        return true;
    }
    std::cout << "[Downloads] " << request.url << std::endl;
    if (inMemory) g_downloads.saveResponse(request.url, request.mimeType, "", std::move(*request.body), name);
    else g_downloads.start(url, "", name);
    openPanel(SidebarPanel::Downloads);
    return true;
}

static void answerDownloadRequest(int tabId, bool allow) {
    auto it = std::find_if(g_downloadRequests.begin(), g_downloadRequests.end(),
                           [&](const DownloadRequest& r) { return r.tabId == tabId; });
    if (it == g_downloadRequests.end()) return;
    DownloadRequest request = std::move(*it);
    g_downloadRequests.erase(it);
    if (!allow) return;
    if (!siteAllowsDownloads(request.pageUrl.empty() ? request.url : request.pageUrl)) {
        showNotice("Download blocked: " + siteOfUrl(request.pageUrl) + " may not download files");
        return;
    }
    if (request.haveBody && request.body) {
        g_downloads.saveResponse(request.url, request.mimeType, request.contentDisposition, std::move(*request.body), request.linkName);
    } else {
        g_downloads.start(request.url, "", request.linkName);
    }
    openPanel(SidebarPanel::Downloads);
}

/// The tab shows another page or is gone: its bars go
static void pageAskingTabChanged(int tabId, bool closed) {
    g_popupBlocker.clearTab(tabId);
    g_downloadRequests.erase(std::remove_if(g_downloadRequests.begin(), g_downloadRequests.end(),
                                            [&](const DownloadRequest& r) { return r.tabId == tabId; }),
                             g_downloadRequests.end());
    if (closed) {
        ZepraBrowser::UA::forget(tabId);
        g_openedWindows.tabClosed(tabId);
    } else {
        ZepraBrowser::UA::resetForNewPage(tabId);
    }
}

// ---------------------------------------------------------------------------
// The bars at the top of the page: pop-ups blocked, a download to allow
// ---------------------------------------------------------------------------

static float drawPageBar(float y, const std::string& message, const std::vector<std::pair<std::string, std::function<void()>>>& buttons,
                         std::function<void()> close) {
    const JD::Rect content = jsDialogContentRect();
    const float h = 40, x = content.x, w = content.w;
    chromeButton(x, y, w, h, [] {});   // the bar takes its clicks: the page under it gets none
    gfx::rect(x, y, w, h, 0xF6F1F8);
    gfx::rect(x, y + h - 1, w, 1, 0xE0D6E3);
    // Buttons right to left: close, then the actions
    float right = x + w - 12;
    const bool overClose = chromeButton(right - 24, y + 8, 24, 24, std::move(close));
    if (overClose) gfx::circle(right - 12, y + 20, 12, 0xE7DAEA);
    svg("ui-close.svg", right - 19, y + 13, 14, overClose ? 0xD9485F : 0x7A6F80);
    right -= 34;
    for (auto it = buttons.rbegin(); it != buttons.rend(); ++it) {
        const float bw = textWidth(it->first, 12.0f) + 22;
        right -= bw;
        const bool primary = it == buttons.rbegin();
        const bool over = chromeButton(right, y + 7, bw, 26, it->second);
        gfx::rrect(right, y + 7, bw, 26, 6, primary ? (over ? 0x7C4DEB : 0x8B5CF6) : (over ? 0xEDE5F1 : 0xFFFFFF));
        if (!primary) Glass::outline(right, y + 7, bw, 26, 6, 0xE0D6E3);
        text(it->first, right + 11, y + 24, primary ? 0xFFFFFF : 0x2A2233, 12.0f);
        right -= 8;
    }
    text(fitText(message, std::max(40.0f, right - x - 24), 12.5f), x + 16, y + 25, 0x2A2233, 12.5f);
    return h;
}

static void renderPageBars() {
    if (jsDialogModalRunning() || g_pageFullscreen) return;
    const int tabId = g_activeTabId;
    float y = pageTop();
    if (size_t blocked = g_popupBlocker.count(tabId)) {
        const std::string page = ZepraBrowser::Security::tabPage(tabId);
        const std::string asker = openerInitiator(tabId, page);
        const std::string site = siteOfUrl(page);
        std::vector<std::string> urls = g_popupBlocker.blocked(tabId);
        std::string message = "Pop-up blocked: " + (urls.empty() ? std::string() : urls.back());
        if (blocked > 1) message = std::to_string(blocked) + " pop-ups blocked, the last: " + urls.back();
        std::vector<std::pair<std::string, std::function<void()>>> buttons;
        if (!site.empty()) {
            buttons.push_back({"Always allow on " + site, [tabId, site, asker]() {
                g_sitePermissions.set(site, UD::SitePermission::Popups, UD::PermissionSetting::Allow);
                g_sitePermissions.save();
                if (auto url = g_popupBlocker.takeLatest(tabId)) openNewTab(*url, nullptr, asker);
                g_popupBlocker.clearTab(tabId);
            }});
        }
        buttons.push_back({"Open", [tabId, asker]() {
            if (auto url = g_popupBlocker.takeLatest(tabId)) openNewTab(*url, nullptr, asker);
        }});
        y += drawPageBar(y, message, buttons, [tabId]() { g_popupBlocker.clearTab(tabId); });
    }
    for (const DownloadRequest& request : g_downloadRequests) {
        if (request.tabId != tabId) continue;
        std::string site = siteOfUrl(request.pageUrl);
        std::string what = request.filename;
        if (request.haveBody && request.body) what += " (" + ZepraBrowser::Downloads::formatBytes((int64_t)request.body->size()) + ")";
        std::string message = (site.empty() ? std::string("This page") : site) + " wants to download " + what;
        if (ZepraBrowser::Downloads::isDangerousFile(request.filename)) message += " - this type of file can harm your computer";
        y += drawPageBar(y, message,
                         {{"Cancel", [tabId]() { answerDownloadRequest(tabId, false); }},
                          {"Allow", [tabId]() { answerDownloadRequest(tabId, true); }}},
                         [tabId]() { answerDownloadRequest(tabId, false); });
        break;
    }
}

// ---------------------------------------------------------------------------
// Opening a downloaded program or script
// ---------------------------------------------------------------------------

static void paintOpenFileConfirm() {
    if (g_openFileConfirm.empty()) return;
    const float w = std::min(460.0f, (float)g_width - 40), h = 168;
    const float x = (g_width - w) / 2, y = (g_height - h) / 3;
    gfx::rect(0, 0, g_width, g_height, 0x000000, 90);
    gfx::rrect(x - 1, y - 1, w + 2, h + 2, 13, DialogColor::border);
    gfx::rrect(x, y, w, h, 12, DialogColor::bg);
    const std::string name = std::filesystem::path(g_openFileConfirm).filename().string();
    text(fitText("Open \"" + name + "\"?", w - 40, 14.0f), x + 20, y + 34, DialogColor::text, 14.0f);
    text(fitText("It is a program or script downloaded from the internet.", w - 40, 12.5f), x + 20, y + 62,
         DialogColor::sub, 12.5f);
    text(fitText("Open it only if you trust where it came from.", w - 40, 12.5f), x + 20, y + 82, DialogColor::sub, 12.5f);
    const float bw = 96, bh = 32, by = y + h - bh - 18;
    const float openX = x + w - bw - 20, cancelX = openX - bw - 12;
    const bool overCancel = hit(cancelX, by, bw, bh), overOpen = hit(openX, by, bw, bh);
    gfx::rrect(cancelX, by, bw, bh, 7, overCancel ? DialogColor::buttonHover : DialogColor::button);
    text("Cancel", cancelX + (bw - textWidth("Cancel", 13.0f)) / 2, by + 21, DialogColor::text, 13.0f);
    gfx::rrect(openX, by, bw, bh, 7, DialogColor::accent);
    text("Open", openX + (bw - textWidth("Open", 13.0f)) / 2, by + 21, DialogColor::accentText, 13.0f);
    if (overCancel || overOpen) g_uiHoverHand = true;
}

/// A click while the question shows: Open launches the file, anything else cancels
static bool openFileConfirmClick(float mx, float my) {
    if (g_openFileConfirm.empty()) return false;
    const float w = std::min(460.0f, (float)g_width - 40), h = 168;
    const float x = (g_width - w) / 2, y = (g_height - h) / 3;
    const float bw = 96, bh = 32, by = y + h - bh - 18, openX = x + w - bw - 20, cancelX = openX - bw - 12;
    if (mx >= openX && mx <= openX + bw && my >= by && my <= by + bh) launchExternally(g_openFileConfirm);
    if ((mx >= openX && mx <= openX + bw && my >= by && my <= by + bh) ||
        (mx >= cancelX && mx <= cancelX + bw && my >= by && my <= by + bh) ||
        !(mx >= x && mx <= x + w && my >= y && my <= y + h)) {
        g_openFileConfirm.clear();
    }
    return true;
}

static bool openFileConfirmKey(NXRender::KeyCode key) {
    if (g_openFileConfirm.empty()) return false;
    if (key == NXRender::KeyCode::Enter) launchExternally(g_openFileConfirm);
    if (key == NXRender::KeyCode::Enter || key == NXRender::KeyCode::Escape) g_openFileConfirm.clear();
    return true;
}
