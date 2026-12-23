// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file address_field.cpp
 * @brief The address bar's editing model (see address_field.hpp).
 */
#include "address_field.hpp"

#include <cctype>

using NXRender::KeyCode;

namespace ZepraBrowser {

namespace {

bool sameIgnoringAsciiCase(const std::string& a, const std::string& b, size_t n) {
    if (a.size() < n || b.size() < n) return false;
    for (size_t i = 0; i < n; ++i) {
        if (std::tolower((unsigned char)a[i]) != std::tolower((unsigned char)b[i])) return false;
    }
    return true;
}

/// Pasted text for a one-line field: no line breaks around it, the ones
/// inside become spaces
std::string pastable(const std::string& in) {
    size_t from = 0, to = in.size();
    auto blank = [](char c) { return c == '\n' || c == '\r' || c == '\t' || c == ' '; };
    while (from < to && blank(in[from])) ++from;
    while (to > from && blank(in[to - 1])) --to;
    std::string out;
    out.reserve(to - from);
    for (size_t i = from; i < to; ++i) {
        char c = in[i];
        if (c == '\r') {
            if (i + 1 < to && in[i + 1] == '\n') continue;
            c = ' ';
        }
        if (c == '\n' || c == '\t') c = ' ';
        out += c;
    }
    return out;
}

}  // namespace

void AddressField::focus(const std::string& address) {
    original_ = address;
    field_.setText(address, true);
    undo_.clear();
    redo_.clear();
    completionFrom_ = std::string::npos;
    focused_ = true;
    typingRun_ = false;
    lastInserted_ = false;
}

void AddressField::blur() {
    focused_ = false;
    typingRun_ = false;
    if (hasCompletion()) dropCompletion();
}

std::string AddressField::typed() const {
    return hasCompletion() ? text().substr(0, completionFrom_) : text();
}

void AddressField::adopt(const std::string& text) {
    if (text == this->text() && !hasCompletion()) return;
    field_.setText(text, false);
    completionFrom_ = std::string::npos;
    typingRun_ = false;
    lastInserted_ = false;
}

bool AddressField::allSelected() const {
    return !text().empty() && selectionStart() == 0 && selectionEnd() == text().size();
}

AddressField::State AddressField::state() const {
    State s;
    if (hasCompletion()) {
        s.text = typed();
        s.anchor = s.caret = s.text.size();
    } else {
        s.text = text();
        s.caret = field_.caret();
        s.anchor = field_.caret() == field_.selectionStart() ? field_.selectionEnd() : field_.selectionStart();
    }
    return s;
}

void AddressField::setState(const std::string& text, size_t anchor, size_t caret) {
    field_.setText(text, false);
    field_.moveCaretTo(anchor);
    field_.moveCaretTo(caret, true);
}

void AddressField::restore(const State& s) {
    setState(s.text, s.anchor, s.caret);
    completionFrom_ = std::string::npos;
}

void AddressField::remember(bool typing) {
    if (typing && typingRun_ && !undo_.empty()) return;   // the same typing step
    undo_.push_back(state());
    if (undo_.size() > kMaxUndo) undo_.erase(undo_.begin());
    redo_.clear();
    typingRun_ = typing;
}

bool AddressField::undo() {
    if (undo_.empty()) return false;
    redo_.push_back(state());
    restore(undo_.back());
    undo_.pop_back();
    typingRun_ = false;
    return true;
}

bool AddressField::redo() {
    if (redo_.empty()) return false;
    undo_.push_back(state());
    restore(redo_.back());
    redo_.pop_back();
    typingRun_ = false;
    return true;
}

void AddressField::paste(const std::string& text) {
    std::string clean = pastable(text);
    if (clean.empty()) return;
    remember(false);
    completionFrom_ = std::string::npos;
    field_.insert(clean);
    typingRun_ = false;
    lastInserted_ = true;
}

void AddressField::selectAll() {
    if (hasCompletion()) completionFrom_ = std::string::npos;   // accepted, as on moving
    field_.selectAll();
    typingRun_ = false;
}

void AddressField::moveCaretTo(size_t offset, bool extendSelection) {
    if (hasCompletion()) completionFrom_ = std::string::npos;
    field_.moveCaretTo(offset, extendSelection);
    typingRun_ = false;
}

void AddressField::selectWordAt(size_t offset) {
    if (hasCompletion()) completionFrom_ = std::string::npos;
    field_.selectWordAt(offset);
    typingRun_ = false;
}

bool AddressField::complete(const std::string& full) {
    if (hasCompletion() || field_.hasSelection()) return false;
    const std::string& now = text();
    if (now.empty() || field_.caret() != now.size() || full.size() <= now.size()) return false;
    if (!sameIgnoringAsciiCase(now, full, now.size())) return false;
    // The rest must start on a code point boundary of `full`
    if (((unsigned char)full[now.size()] & 0xC0) == 0x80) return false;
    size_t from = now.size();
    setState(now + full.substr(from), from, full.size());
    completionFrom_ = from;
    return true;
}

void AddressField::dropCompletion() {
    if (!hasCompletion()) return;
    std::string kept = typed();
    completionFrom_ = std::string::npos;
    setState(kept, kept.size(), kept.size());
}

AddressField::Action AddressField::onKey(KeyCode key, const std::string& typedText, bool primary, bool shift,
                                         bool alt, bool mac, bool ctrl) {
    lastInserted_ = false;
    using R = DevTools::TextField::Result;

    if (key == KeyCode::Escape) {
        typingRun_ = false;
        if (text() != original_ || hasCompletion()) {
            remember(false);
            completionFrom_ = std::string::npos;
            field_.setText(original_, true);
            typingRun_ = false;
            return Action::Reverted;
        }
        return Action::Blur;
    }
    if (key == KeyCode::Enter) {
        completionFrom_ = std::string::npos;   // Enter takes the completion too
        return Action::Commit;
    }
    if (key == KeyCode::Tab || key == KeyCode::Up || key == KeyCode::Down) return Action::Ignored;

    // Undo and redo: primary+Z, primary+Shift+Z, and Ctrl+Y off macOS
    if (primary && !alt && key == KeyCode::Z) {
        bool done = shift ? redo() : undo();
        return done ? Action::Edited : Action::Moved;
    }
    if (primary && !alt && !shift && !mac && key == KeyCode::Y) return redo() ? Action::Edited : Action::Moved;

    // The platform's own editing keys, put in the field's terms
    bool word = primary;   // TextField: its "ctrl" moves and erases by words
    if (mac) {
        if (ctrl && !primary && !alt && (key == KeyCode::A || key == KeyCode::E)) {
            key = key == KeyCode::A ? KeyCode::Home : KeyCode::End;
            word = false;
        } else if (primary && (key == KeyCode::Left || key == KeyCode::Right)) {
            key = key == KeyCode::Left ? KeyCode::Home : KeyCode::End;
            word = false;
        } else if (primary && key == KeyCode::Backspace) {
            if (!field_.hasSelection()) field_.moveCaretTo(0, true);
            word = false;
        } else if (alt && (key == KeyCode::Left || key == KeyCode::Right || key == KeyCode::Backspace ||
                           key == KeyCode::Delete)) {
            word = true;
        } else if (ctrl && !primary) {
            return Action::Ignored;   // Control's other keys are the system's
        }
    } else if (alt) {
        return Action::Ignored;       // Alt+D, Alt+Left... belong to the browser
    }

    // Text comes only from unmodified or Shift-only keys
    const bool typing = !primary && !(ctrl && !mac) && (!typedText.empty() || key == KeyCode::Space);
    const std::string text = (primary || (ctrl && !mac)) ? std::string() : typedText;
    State before = state();
    const bool hadCompletion = hasCompletion();
    R result = field_.onKey(key, text, word, shift);
    switch (result) {
    case R::Changed:
    case R::Cut: {
        // The completion was selected: typing or erasing replaced it
        completionFrom_ = std::string::npos;
        if (result == R::Cut && lastCut().empty()) return Action::Moved;
        if (typing && typingRun_ && !undo_.empty()) {
            // part of the same typing step
        } else {
            undo_.push_back(before);
            if (undo_.size() > kMaxUndo) undo_.erase(undo_.begin());
            redo_.clear();
        }
        typingRun_ = typing;
        lastInserted_ = typing;
        return result == R::Cut ? Action::Cut : Action::Edited;
    }
    case R::Moved:
        typingRun_ = false;
        // Moving keeps the completed text as typed
        if (hadCompletion && completionFrom_ != std::string::npos) completionFrom_ = std::string::npos;
        return Action::Moved;
    case R::Copy:
        return Action::Copy;
    case R::Paste:
        return Action::Paste;
    case R::Commit:
        completionFrom_ = std::string::npos;
        return Action::Commit;
    default:
        return Action::Ignored;
    }
}

}  // namespace ZepraBrowser
