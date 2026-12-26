// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file shortcuts.cpp
 * @brief The shortcut table's matching, dispatch and key names.
 */
#include "shortcuts.hpp"

using NXRender::KeyCode;

namespace ZepraBrowser::Shortcuts {

bool Table::applies(const Shortcut& s) const {
    switch (s.platforms) {
    case Platforms::MacOnly: return mac_;
    case Platforms::NotMac: return !mac_;
    default: return true;
    }
}

NXRender::Modifiers Table::resolve(uint8_t mods) const {
    NXRender::Modifiers m;
    m.shift = (mods & Shift) != 0;
    m.alt = (mods & Alt) != 0;
    m.ctrl = (mods & Ctrl) != 0 || ((mods & Primary) && !mac_);
    m.meta = (mods & Meta) != 0 || ((mods & Primary) && mac_);
    return m;
}

bool Table::matches(const Chord& chord, KeyCode key, const NXRender::Modifiers& held) const {
    if (chord.key != key || key == KeyCode::Unknown) return false;
    NXRender::Modifiers want = resolve(chord.mods);
    return want.shift == held.shift && want.alt == held.alt && want.ctrl == held.ctrl && want.meta == held.meta;
}

const Shortcut* Table::find(KeyCode key, const NXRender::Modifiers& held) const {
    for (const Shortcut& s : entries_) {
        if (!applies(s)) continue;
        for (const Chord& c : s.chords) {
            if (matches(c, key, held)) return &s;
        }
    }
    return nullptr;
}

bool Table::dispatch(KeyCode key, const NXRender::Modifiers& held, bool repeat, Phase phase) const {
    for (const Shortcut& s : entries_) {
        if (!applies(s) || s.reserved != (phase == Phase::PrePage)) continue;
        bool hit = false;
        for (const Chord& c : s.chords) {
            if (matches(c, key, held)) { hit = true; break; }
        }
        if (!hit) continue;
        if (repeat && !s.allowRepeat) return true;   // held down: once is enough
        if (s.run && s.run()) return true;
    }
    return false;
}

std::string keyName(KeyCode key, bool mac) {
    int k = (int)key;
    if (k >= (int)KeyCode::A && k <= (int)KeyCode::Z) return std::string(1, (char)('A' + (k - (int)KeyCode::A)));
    if (k >= (int)KeyCode::Num0 && k <= (int)KeyCode::Num9) return std::string(1, (char)('0' + (k - (int)KeyCode::Num0)));
    if (k >= (int)KeyCode::F1 && k <= (int)KeyCode::F12) return "F" + std::to_string(1 + k - (int)KeyCode::F1);
    switch (key) {
    case KeyCode::Left: return mac ? "\xE2\x86\x90" : "Left";     // ←
    case KeyCode::Right: return mac ? "\xE2\x86\x92" : "Right";   // →
    case KeyCode::Up: return mac ? "\xE2\x86\x91" : "Up";
    case KeyCode::Down: return mac ? "\xE2\x86\x93" : "Down";
    case KeyCode::Home: return "Home";
    case KeyCode::End: return "End";
    case KeyCode::PageUp: return "PgUp";
    case KeyCode::PageDown: return "PgDn";
    case KeyCode::Backspace: return "Backspace";
    case KeyCode::Delete: return "Delete";
    case KeyCode::Insert: return "Insert";
    case KeyCode::ContextMenu: return "Menu";
    case KeyCode::Enter: return mac ? "Return" : "Enter";
    case KeyCode::Tab: return "Tab";
    case KeyCode::Escape: return "Esc";
    case KeyCode::Space: return "Space";
    case KeyCode::Comma: return ",";
    case KeyCode::Period: return ".";
    case KeyCode::Slash: return "/";
    case KeyCode::Backslash: return "\\";
    case KeyCode::Semicolon: return ";";
    case KeyCode::Quote: return "'";
    case KeyCode::LeftBracket: return "[";
    case KeyCode::RightBracket: return "]";
    case KeyCode::Minus: return "-";
    case KeyCode::Equals: return "=";
    case KeyCode::Backtick: return "`";
    case KeyCode::Plus: return "+";
    default: return "?";
    }
}

std::string Table::chordText(const Chord& chord) const {
    NXRender::Modifiers m = resolve(chord.mods);
    std::string out;
    if (mac_) {
        // Apple's order: Control, Option, Shift, Command
        if (m.ctrl) out += "\xE2\x8C\x83";    // ⌃
        if (m.alt) out += "\xE2\x8C\xA5";     // ⌥
        if (m.shift) out += "\xE2\x87\xA7";   // ⇧
        if (m.meta) out += "\xE2\x8C\x98";    // ⌘
        return out + keyName(chord.key, true);
    }
    if (m.ctrl) out += "Ctrl+";
    if (m.meta) out += system_ == System::Neolyx ? "NX+" : system_ == System::Windows ? "Win+" : "Super+";
    if (m.alt) out += "Alt+";
    if (m.shift) out += "Shift+";
    return out + keyName(chord.key, false);
}

std::string Table::keysFor(const std::string& id) const {
    for (const Shortcut& s : entries_) {
        if (s.id == id && applies(s) && !s.chords.empty()) return chordText(s.chords.front());
    }
    return {};
}

std::string Table::keysText(const Shortcut& s, size_t maxChords) const {
    std::string out;
    size_t n = 0;
    for (const Chord& c : s.chords) {
        if (n >= maxChords) break;
        if (n) out += ", ";
        out += chordText(c);
        ++n;
    }
    return out;
}

}  // namespace ZepraBrowser::Shortcuts
