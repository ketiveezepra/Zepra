// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "neolyx_keymap.h"

namespace NXRender::Neolyx {

namespace {

// NXW_MOD_* (nxwin_proto.h)
constexpr uint8_t kModShift = 0x1, kModCtrl = 0x2, kModAlt = 0x4, kModNx = 0x8;

KeyCode keyFromAscii(uint8_t c) {
    if (c >= 'a' && c <= 'z') return static_cast<KeyCode>(static_cast<int>(KeyCode::A) + (c - 'a'));
    if (c >= 'A' && c <= 'Z') return static_cast<KeyCode>(static_cast<int>(KeyCode::A) + (c - 'A'));
    if (c >= '0' && c <= '9') return static_cast<KeyCode>(static_cast<int>(KeyCode::Num0) + (c - '0'));
    switch (c) {
        case ' ': return KeyCode::Space;
        case '\r': case '\n': return KeyCode::Enter;
        case '\t': return KeyCode::Tab;
        case 0x08: return KeyCode::Backspace;
        case 0x1B: return KeyCode::Escape;
        case 0x7F: return KeyCode::Delete;
        case ',': case '<': return KeyCode::Comma;
        case '.': case '>': return KeyCode::Period;
        case '/': case '?': return KeyCode::Slash;
        case '\\': case '|': return KeyCode::Backslash;
        case ';': case ':': return KeyCode::Semicolon;
        case '\'': case '"': return KeyCode::Quote;
        case '[': case '{': return KeyCode::LeftBracket;
        case ']': case '}': return KeyCode::RightBracket;
        case '-': case '_': return KeyCode::Minus;
        case '=': return KeyCode::Equals;
        case '+': return KeyCode::Plus;
        case '`': case '~': return KeyCode::Backtick;
        default: return KeyCode::Unknown;
    }
}

KeyCode keyFromCode(uint8_t sc) {
    // Letters by position (US layout), for Ctrl+letter where the character
    // is a control code or 0
    static const char kRow[0x40] = {
        0, 0, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', 0, 0,          // 0x00
        'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', 0, 0, 'a', 's',     // 0x10
        'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`', 0, '\\', 'z', 'x', 'c', 'v', // 0x20
        'b', 'n', 'm', ',', '.', '/', 0, 0, 0, ' ', 0, 0, 0, 0, 0, 0,                   // 0x30
    };
    switch (sc) {
        case 0x01: return KeyCode::Escape;
        case 0x0E: return KeyCode::Backspace;
        case 0x0F: return KeyCode::Tab;
        case 0x1C: return KeyCode::Enter;
        case 0x1D: return KeyCode::Ctrl;
        case 0x2A: case 0x36: return KeyCode::Shift;
        case 0x38: return KeyCode::Alt;
        case 0x3A: return KeyCode::CapsLock;
        case 0x45: return KeyCode::NumLock;
        case 0x46: return KeyCode::ScrollLock;
        case 0x47: return KeyCode::Home;
        case 0x48: return KeyCode::Up;
        case 0x49: return KeyCode::PageUp;
        case 0x4B: return KeyCode::Left;
        case 0x4D: return KeyCode::Right;
        case 0x4F: return KeyCode::End;
        case 0x50: return KeyCode::Down;
        case 0x51: return KeyCode::PageDown;
        case 0x52: return KeyCode::Insert;
        case 0x53: return KeyCode::Delete;
        case 0x57: return KeyCode::F11;
        case 0x58: return KeyCode::F12;
        case 0x5B: case 0x5C: return KeyCode::Meta;
        default: break;
    }
    if (sc >= 0x3B && sc <= 0x44) return static_cast<KeyCode>(static_cast<int>(KeyCode::F1) + (sc - 0x3B));
    if (sc < 0x40 && kRow[sc]) return keyFromAscii(static_cast<uint8_t>(kRow[sc]));
    return KeyCode::Unknown;
}

} // namespace

KeyCode keyFromScancode(uint8_t scancode, uint8_t ascii) {
    uint8_t sc = scancode & 0x7F;  // a break code has bit 7 set
    // Printable characters follow the user's layout; everything else, and
    // control characters such as Ctrl+L's 0x0C, goes by position
    if (ascii >= 0x20 && ascii < 0x7F) {
        KeyCode k = keyFromAscii(ascii);
        if (k != KeyCode::Unknown) return k;
    }
    KeyCode k = keyFromCode(sc);
    if (k != KeyCode::Unknown) return k;
    return ascii ? keyFromAscii(ascii) : KeyCode::Unknown;
}

Modifiers modifiersFrom(uint8_t mods) {
    Modifiers m;
    m.shift = (mods & kModShift) != 0;
    m.ctrl = (mods & kModCtrl) != 0;
    m.alt = (mods & kModAlt) != 0;
    m.meta = (mods & kModNx) != 0;
    return m;
}

std::string textFromKey(uint8_t ascii, uint8_t mods) {
    if (ascii < 0x20 || ascii >= 0x7F) return std::string();
    if (mods & (kModCtrl | kModAlt | kModNx)) return std::string();
    return std::string(1, static_cast<char>(ascii));
}

} // namespace NXRender::Neolyx
