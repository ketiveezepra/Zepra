// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#include "js_dialogs.hpp"

#include <algorithm>
#include <cmath>

#include "text_fit.hpp"
#include "user_activation.hpp"

namespace ZepraBrowser::JsDialogs {

namespace TF = ZepraBrowser::TextFit;

// ---------------------------------------------------------------------------
// Running a dialog
// ---------------------------------------------------------------------------

Controller& controller() {
    static Controller c;
    return c;
}

Answer Controller::run(const Request& request, int activeTabId, PageHistory* history) {
    const bool leave = request.kind == Kind::LeavePage;
    if (!runner_ || current_ || request.tabId != activeTabId) return {};
    if (!leave && history && history->suppressed) return {};

    Dialog dialog;
    dialog.request = request;
    dialog.request.message = leave ? std::string(leavePageMessage()) : sanitizeMessage(request.message);
    if (!leave && history) {
        const double now = UA::nowMs();
        auto& recent = history->recentMs;
        while (!recent.empty() && now - recent.front() >= kSuppressWindowMs) recent.pop_front();
        recent.push_back(now);
        dialog.offerSuppress = recent.size() >= kSuppressAfter;
    }
    if (dialog.hasField()) {
        dialog.field.setText(sanitizeMessage(request.defaultValue), true);
        dialog.focus = Focus::Field;
    }

    current_ = &dialog;
    try {
        runner_(dialog);
    } catch (...) {
        current_ = nullptr;
        throw;
    }
    current_ = nullptr;
    if (!dialog.done) return {};
    if (!leave && history && dialog.offerSuppress && dialog.suppressChecked) history->suppressed = true;
    return dialog.answer;
}

void Controller::finish(bool accepted) {
    if (!current_ || current_->done) return;
    current_->done = true;
    current_->answer.accepted = accepted;
    if (accepted && current_->hasField()) current_->answer.text = current_->field.text();
}

void Controller::toggleSuppress() {
    if (current_ && current_->offerSuppress) current_->suppressChecked = !current_->suppressChecked;
}

void Controller::pasteText(const std::string& text) {
    if (current_ && current_->hasField() && current_->focus == Focus::Field) current_->field.insert(text);
}

// The focus order: field, tick box, Cancel, OK
static std::vector<Focus> focusOrder(const Dialog& d) {
    std::vector<Focus> order;
    if (d.hasField()) order.push_back(Focus::Field);
    if (d.offerSuppress) order.push_back(Focus::Checkbox);
    if (d.hasCancel()) order.push_back(Focus::Cancel);
    order.push_back(Focus::Ok);
    return order;
}

static void moveFocus(Dialog& d, bool back) {
    std::vector<Focus> order = focusOrder(d);
    auto it = std::find(order.begin(), order.end(), d.focus);
    size_t at = it == order.end() ? 0 : (size_t)(it - order.begin());
    at = back ? (at + order.size() - 1) % order.size() : (at + 1) % order.size();
    d.focus = order[at];
}

KeyResult Controller::key(NXRender::KeyCode key, const std::string& text, bool primary, bool shift) {
    using NXRender::KeyCode;
    Dialog* d = current_;
    if (!d) return KeyResult::Ignored;

    if (key == KeyCode::Escape) {
        // An alert has one answer; Escape gives it too
        finish(d->request.kind == Kind::Alert);
        return KeyResult::Used;
    }
    if (d->focus == Focus::Field) {
        using R = DevTools::TextField::Result;
        switch (d->field.onKey(key, text, primary, shift)) {
            case R::Commit: finish(true); return KeyResult::Used;
            case R::Cancel: finish(false); return KeyResult::Used;
            case R::Next: moveFocus(*d, false); return KeyResult::Used;
            case R::Previous: moveFocus(*d, true); return KeyResult::Used;
            case R::Copy: return KeyResult::Copy;
            case R::Cut: return KeyResult::Cut;
            case R::Paste: return KeyResult::Paste;
            case R::Changed:
            case R::Moved: return KeyResult::Used;
            case R::Ignored: break;
        }
        // Keys the field leaves (Ctrl+W, Ctrl+Tab, F-keys): the browser's
        return primary || (key >= KeyCode::F1 && key <= KeyCode::F12) ? KeyResult::Ignored : KeyResult::Used;
    }
    switch (key) {
        case KeyCode::Tab:
            if (primary) return KeyResult::Ignored;   // Ctrl+Tab switches tabs
            moveFocus(*d, shift);
            return KeyResult::Used;
        case KeyCode::Left:
        case KeyCode::Up:
            if (d->focus == Focus::Ok && d->hasCancel()) d->focus = Focus::Cancel;
            return KeyResult::Used;
        case KeyCode::Right:
        case KeyCode::Down:
            if (d->focus == Focus::Cancel) d->focus = Focus::Ok;
            return KeyResult::Used;
        case KeyCode::Enter:
            finish(d->focus != Focus::Cancel);
            return KeyResult::Used;
        case KeyCode::Space:
            if (d->focus == Focus::Checkbox) toggleSuppress();
            else finish(d->focus == Focus::Ok);
            return KeyResult::Used;
        case KeyCode::C:
            if (primary) return KeyResult::Used;   // nothing selectable outside the field
            break;
        default:
            break;
    }
    // Shortcuts (Ctrl+W, Ctrl+T, F5...) are the browser's to decide; plain keys do nothing
    if (primary || (key >= KeyCode::F1 && key <= KeyCode::F12)) return KeyResult::Ignored;
    return KeyResult::Used;
}

// ---------------------------------------------------------------------------
// Text
// ---------------------------------------------------------------------------

std::string originLabel(const std::string& pageUrl) {
    size_t colon = pageUrl.find(':');
    if (colon == std::string::npos) return "This page";
    std::string scheme = pageUrl.substr(0, colon);
    std::transform(scheme.begin(), scheme.end(), scheme.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    if (scheme == "file") return "This file";
    if (pageUrl.compare(colon, 3, "://") != 0) return "This page";
    size_t start = colon + 3;
    size_t end = pageUrl.find_first_of("/?#", start);
    std::string host = pageUrl.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (size_t at = host.rfind('@'); at != std::string::npos) host = host.substr(at + 1);
    std::transform(host.begin(), host.end(), host.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    if (host.rfind("www.", 0) == 0) host = host.substr(4);
    if (host.empty()) return "This page";
    // A port other than the scheme's default is part of who asks
    if (size_t port = host.rfind(':'); port != std::string::npos && host.find(']') == std::string::npos) {
        std::string p = host.substr(port + 1);
        if ((scheme == "https" && p == "443") || (scheme == "http" && p == "80")) host = host.substr(0, port);
    }
    return host;
}

std::string headingFor(const Request& request) {
    if (request.kind == Kind::LeavePage) return "Leave this page?";
    return (request.origin.empty() ? std::string("This page") : request.origin) + " says";
}

std::string okLabel(Kind kind) { return kind == Kind::LeavePage ? "Leave" : "OK"; }
std::string cancelLabel(Kind kind) { return kind == Kind::LeavePage ? "Stay" : "Cancel"; }

const char* leavePageMessage() { return "Changes you made may not be saved."; }

// The length of the valid UTF-8 sequence at s[i], or 0
static size_t validSequence(const std::string& s, size_t i) {
    auto b = [&](size_t k) { return static_cast<unsigned char>(s[k]); };
    unsigned char c = b(i);
    size_t n = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;
    if (n == 0 || i + n > s.size()) return 0;
    for (size_t k = 1; k < n; ++k) {
        if ((b(i + k) & 0xC0) != 0x80) return 0;
    }
    if (n == 2 && c < 0xC2) return 0;                                         // overlong
    if (n == 3) {
        unsigned char c1 = b(i + 1);
        if (c == 0xE0 && c1 < 0xA0) return 0;                                 // overlong
        if (c == 0xED && c1 >= 0xA0) return 0;                                // surrogate
    }
    if (n == 4) {
        unsigned char c1 = b(i + 1);
        if ((c == 0xF0 && c1 < 0x90) || c > 0xF4 || (c == 0xF4 && c1 >= 0x90)) return 0;
    }
    return n;
}

std::string sanitizeMessage(const std::string& message) {
    std::string out;
    out.reserve(std::min(message.size(), kMaxMessageBytes));
    for (size_t i = 0; i < message.size() && out.size() < kMaxMessageBytes;) {
        unsigned char c = static_cast<unsigned char>(message[i]);
        if (c == '\r') {
            out += '\n';
            i += (i + 1 < message.size() && message[i + 1] == '\n') ? 2 : 1;
            continue;
        }
        if (c == '\n') { out += '\n'; ++i; continue; }
        if (c == '\t') { out += ' '; ++i; continue; }
        if (c < 0x20 || c == 0x7F) { ++i; continue; }
        size_t n = validSequence(message, i);
        if (n == 0) {
            out += "\xEF\xBF\xBD";
            ++i;
            continue;
        }
        if (out.size() + n > kMaxMessageBytes) break;
        out.append(message, i, n);
        i += n;
    }
    return out;
}

// One paragraph (no "\n") into lines
static void wrapParagraph(const std::string& p, float maxW, const Measure& measure, std::vector<std::string>& out,
                          size_t maxLines) {
    if (p.empty()) {
        out.emplace_back();
        return;
    }
    // Where each code point starts, and the end
    std::vector<size_t> bounds;
    for (size_t i = 0; i < p.size(); i = TF::nextBoundary(p, i)) bounds.push_back(i);
    bounds.push_back(p.size());

    size_t first = 0;   // index into bounds of the line's start
    while (first + 1 < bounds.size() && out.size() < maxLines) {
        const size_t start = bounds[first];
        // The most code points that fit (at least one, so a narrow box still advances)
        size_t lo = first + 1, hi = bounds.size() - 1;
        if (measure(p.substr(start, bounds[hi] - start)) <= maxW) {
            lo = hi;
        } else {
            while (lo < hi) {
                size_t mid = lo + (hi - lo + 1) / 2;
                if (measure(p.substr(start, bounds[mid] - start)) <= maxW) lo = mid;
                else hi = mid - 1;
            }
        }
        size_t end = bounds[lo];
        // Break after the last space within the fit, when the fit ends inside a word
        if (end < p.size() && p[end] != ' ') {
            size_t space = p.rfind(' ', end - 1);
            if (space != std::string::npos && space > start) end = space + 1;
        }
        std::string line = p.substr(start, end - start);
        while (!line.empty() && line.back() == ' ') line.pop_back();
        out.push_back(std::move(line));
        while (end < p.size() && p[end] == ' ') ++end;
        first = static_cast<size_t>(std::lower_bound(bounds.begin(), bounds.end(), end) - bounds.begin());
    }
}

std::vector<std::string> wrapText(const std::string& text, float maxW, const Measure& measure, size_t maxLines) {
    std::vector<std::string> lines;
    if (maxLines == 0) maxLines = 1;
    size_t start = 0;
    while (lines.size() < maxLines) {
        size_t nl = text.find('\n', start);
        std::string paragraph = text.substr(start, nl == std::string::npos ? std::string::npos : nl - start);
        wrapParagraph(paragraph, std::max(1.0f, maxW), measure, lines, maxLines);
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    if (lines.empty()) lines.emplace_back();
    if (lines.size() > maxLines) lines.resize(maxLines);
    return lines;
}

// ---------------------------------------------------------------------------
// Layout and clicks
// ---------------------------------------------------------------------------

Layout layout(const Dialog& dialog, const Rect& content, const Measure& measure) {
    Layout l;
    constexpr float pad = 20, headingH = 26, gap = 12, fieldH = 30, checkH = 22, buttonH = 32;
    const float boxW = std::max(220.0f, std::min(460.0f, content.w - 32));
    const float textW = boxW - 2 * pad;
    l.lines = wrapText(dialog.request.message, textW, measure);
    l.lineHeight = 19;

    float fixed = pad + headingH + gap + buttonH + pad;
    if (dialog.hasField()) fixed += fieldH + gap;
    if (dialog.offerSuppress) fixed += checkH + gap;
    const float wanted = l.lines.size() * l.lineHeight;
    const float maxBox = std::max(fixed + l.lineHeight, content.h * kMaxHeightShare);
    const float messageH = std::max(l.lineHeight, std::min(wanted, maxBox - fixed));
    l.maxScroll = std::max(0.0f, wanted - messageH);

    const float boxH = fixed + messageH;
    const float x = content.x + std::floor((content.w - boxW) / 2);
    const float y = content.y + std::floor(std::max(16.0f, std::min(96.0f, (content.h - boxH) / 3)));
    l.box = {x, y, boxW, boxH};

    float cy = y + pad + headingH;
    l.message = {x + pad, cy, textW, messageH};
    cy += messageH + gap;
    if (dialog.hasField()) {
        l.field = {x + pad, cy, textW, fieldH};
        cy += fieldH + gap;
    }
    if (dialog.offerSuppress) {
        l.checkbox = {x + pad, cy, textW, checkH};
        l.checkboxLabel = TF::fit("Prevent this page from creating more dialogs", textW - 24, measure);
        cy += checkH + gap;
    }
    auto buttonW = [&](const std::string& label) { return std::max(84.0f, std::ceil(measure(label)) + 32); };
    const float okW = buttonW(okLabel(dialog.request.kind));
    l.ok = {x + boxW - pad - okW, cy, okW, buttonH};
    if (dialog.hasCancel()) {
        const float cancelW = buttonW(cancelLabel(dialog.request.kind));
        l.cancel = {l.ok.x - 10 - cancelW, cy, cancelW, buttonH};
    }
    return l;
}

bool click(Controller& controller, const Layout& layout, float x, float y) {
    Dialog* d = controller.current();
    if (!d) return false;
    if (layout.ok.contains(x, y)) {
        controller.finish(true);
    } else if (d->hasCancel() && layout.cancel.contains(x, y)) {
        controller.finish(false);
    } else if (d->offerSuppress && layout.checkbox.contains(x, y)) {
        controller.toggleSuppress();
        d->focus = Focus::Checkbox;
    } else if (d->hasField() && layout.field.contains(x, y)) {
        d->focus = Focus::Field;
    }
    // Anywhere else (the backdrop, the message) does nothing: only buttons close it
    return true;
}

// ---------------------------------------------------------------------------
// Pop-ups
// ---------------------------------------------------------------------------

void PopupBlocker::note(int tabId, const std::string& url) {
    auto& list = blocked_[tabId];
    list.erase(std::remove(list.begin(), list.end(), url), list.end());
    list.push_back(url);
    if (list.size() > kMaxPerTab) list.erase(list.begin(), list.begin() + (list.size() - kMaxPerTab));
}

std::vector<std::string> PopupBlocker::blocked(int tabId) const {
    auto it = blocked_.find(tabId);
    return it == blocked_.end() ? std::vector<std::string>{} : it->second;
}

size_t PopupBlocker::count(int tabId) const {
    auto it = blocked_.find(tabId);
    return it == blocked_.end() ? 0 : it->second.size();
}

std::optional<std::string> PopupBlocker::takeLatest(int tabId) {
    auto it = blocked_.find(tabId);
    if (it == blocked_.end() || it->second.empty()) return std::nullopt;
    std::string url = std::move(it->second.back());
    it->second.pop_back();
    if (it->second.empty()) blocked_.erase(it);
    return url;
}

void PopupBlocker::clearTab(int tabId) { blocked_.erase(tabId); }

int OpenedWindows::reserve(int openerTabId) {
    int handle = next_++;
    entries_[handle] = {openerTabId, 0};
    return handle;
}

void OpenedWindows::bind(int handle, int tabId) {
    auto it = entries_.find(handle);
    if (it != entries_.end()) it->second.tab = tabId;
}

int OpenedWindows::tabFor(int handle) const {
    auto it = entries_.find(handle);
    return it == entries_.end() ? -1 : it->second.tab;
}

int OpenedWindows::openerOf(int handle) const {
    auto it = entries_.find(handle);
    return it == entries_.end() ? 0 : it->second.opener;
}

void OpenedWindows::tabClosed(int tabId) {
    for (auto& [handle, entry] : entries_) {
        if (entry.tab == tabId) entry.tab = -1;
        if (entry.opener == tabId) entry.opener = 0;
    }
    pending_.erase(std::remove_if(pending_.begin(), pending_.end(),
                                  [&](const Pending& p) { return p.openerTabId == tabId; }),
                   pending_.end());
}

bool OpenedWindows::retarget(int handle, const std::string& url) {
    for (Pending& p : pending_) {
        if (p.handle == handle) {
            p.url = url;
            return true;
        }
    }
    return false;
}

std::vector<OpenedWindows::Pending> OpenedWindows::takePending() {
    std::vector<Pending> out;
    out.swap(pending_);
    return out;
}

}  // namespace ZepraBrowser::JsDialogs
