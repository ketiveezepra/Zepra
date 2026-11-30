// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// NeolyxOS key events to NXRender keys.
//
// The window server sends a PS/2 scan code set 1 make code plus the ASCII
// character the kernel's keymap made of it (0 for keys that type nothing).
// The E0 prefix is not passed on, so the arrows and the navigation block
// share codes with the keypad (0x48 is both Up and keypad 8): a key with
// no character is the navigation key, a key with one is the digit.

#pragma once

#include "input/events.h"

#include <cstdint>
#include <string>

namespace NXRender::Neolyx {

KeyCode keyFromScancode(uint8_t scancode, uint8_t ascii);

/// NXW_MOD_* bits to modifiers (NX key = meta)
Modifiers modifiersFrom(uint8_t mods);

/// The text a key press types: the ASCII character when it is printable and
/// no Ctrl, Alt or NX modifier is held (those are shortcuts); "" otherwise
std::string textFromKey(uint8_t ascii, uint8_t mods);

} // namespace NXRender::Neolyx
