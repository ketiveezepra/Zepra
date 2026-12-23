// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file address_field.hpp
 * @brief The address bar's text while it is edited: caret, selection, undo,
 *        the inline completion, and what each key does to them. Pure logic:
 *        the browser draws the field, owns the clipboard and navigates.
 *
 * The editing itself (UTF-8 safe caret moves, word moves, Shift selection,
 * Ctrl+Backspace, Delete) is the DevTools TextField's; this adds what an
 * address bar needs on top:
 *   - focus() selects everything, so typing replaces the address;
 *   - the first Escape puts back the page's address (selected), the second
 *     one leaves the field;
 *   - an undo/redo stack (typing in a row is one step);
 *   - an inline completion: text after what was typed, selected, which
 *     typing replaces and Enter accepts.
 *
 * Offsets are byte offsets into the UTF-8 text, always on a code point
 * boundary.
 */
#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "devtools/text_field.hpp"
#include "input/events.h"

namespace ZepraBrowser {

class AddressField {
public:
    /// What a key did, for the browser to act on
    enum class Action {
        Ignored,    ///< not the field's key: a shortcut may use it
        Edited,     ///< the text changed (suggestions are out of date)
        Moved,      ///< used, the text is the same (caret, selection, nothing to do)
        Commit,     ///< Enter: go to text()
        Reverted,   ///< Escape put the page's address back
        Blur,       ///< Escape with nothing to revert: leave the field
        Copy,       ///< put selectedText() on the clipboard
        Cut,        ///< the selection is gone already: put lastCut() on the clipboard
        Paste,      ///< call paste() with the clipboard text
    };

    /// Starts editing `address` (the page's), all of it selected
    void focus(const std::string& address);
    /// Stops editing; the text stays until the next focus() or adopt()
    void blur();
    bool focused() const { return focused_; }

    /// The text shown: what was typed plus any inline completion
    const std::string& text() const { return field_.text(); }
    /// The text without the inline completion
    std::string typed() const;
    /// The address focus() started from (what Escape puts back)
    const std::string& original() const { return original_; }

    /// Someone else set the address (a page load, the active tab changed):
    /// take it over, caret at the end. Nothing happens when it is the same text.
    void adopt(const std::string& text);

    size_t caret() const { return field_.caret(); }
    size_t selectionStart() const { return field_.selectionStart(); }
    size_t selectionEnd() const { return field_.selectionEnd(); }
    bool hasSelection() const { return field_.hasSelection(); }
    /// Everything is selected (and there is something to select)
    bool allSelected() const;
    std::string selectedText() const { return field_.selectedText(); }
    const std::string& lastCut() const { return field_.lastCut(); }

    /**
     * A key while the field has focus.
     * @param primary Ctrl, or Cmd on macOS
     * @param ctrl    the Control key itself (on macOS Ctrl+A/E move to the
     *                line's start and end; elsewhere it equals primary)
     * @param mac     macOS keys: Option+Left/Right move by words, Cmd+Left/Right
     *                to the start and end, Cmd+Backspace erases to the start
     * Text arrives only for unmodified or Shift-only keys (and Option on macOS).
     */
    Action onKey(NXRender::KeyCode key, const std::string& text, bool primary, bool shift, bool alt,
                 bool mac = false, bool ctrl = false);

    /// Pasted (or dropped) text replaces the selection; newlines become spaces
    void paste(const std::string& text);
    void selectAll();
    void moveCaretTo(size_t offset, bool extendSelection = false);
    void selectWordAt(size_t offset);

    bool undo();
    bool redo();
    bool canUndo() const { return !undo_.empty(); }

    /**
     * Shows `full` as an inline completion of what was typed: the rest of it
     * goes after the caret, selected. Only when the caret is at the end of
     * the typed text, nothing is selected and `full` starts with the typed
     * text (any ASCII case). False when nothing was added.
     */
    bool complete(const std::string& full);
    bool hasCompletion() const { return completionFrom_ != std::string::npos; }
    /// Removes the completion (the typed text stays)
    void dropCompletion();

    /// The last edit typed text (not a deletion): a completion may follow it
    bool lastEditInserted() const { return lastInserted_; }

private:
    struct State {
        std::string text;
        size_t anchor = 0, caret = 0;
    };
    State state() const;
    void restore(const State& s);
    /// Before an edit: remember the text for undo. Typing in a row merges into one step.
    void remember(bool typing);
    /// Replaces the text, keeping the selection the given state had
    void setState(const std::string& text, size_t anchor, size_t caret);

    DevTools::TextField field_;
    std::string original_;
    std::vector<State> undo_, redo_;
    size_t completionFrom_ = std::string::npos;   ///< where the completion starts in text()
    bool focused_ = false;
    bool typingRun_ = false;
    bool lastInserted_ = false;
    static constexpr size_t kMaxUndo = 100;
};

}  // namespace ZepraBrowser
