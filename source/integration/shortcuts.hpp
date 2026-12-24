// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file shortcuts.hpp
 * @brief The browser's keyboard shortcuts: one table that the key handler
 *        dispatches from and the Help panel lists.
 *
 * A chord names its modifiers by role: `Primary` is Cmd on macOS and Ctrl
 * elsewhere; `Ctrl` and `Meta` are those keys themselves. A chord matches
 * only the exact modifiers it names, so Ctrl+T never takes Ctrl+Shift+T.
 *
 * On NeolyxOS the primary key is Ctrl too: the desktop keeps the NX key for
 * itself (NX+W closes the window, NX+M minimizes it, NX+S is Stage, NX+Tab,
 * NX+Space and NX+arrows move between and place windows), so no chord here
 * may use Meta there. Its key names follow the NeolyxOS keyboard: "NX".
 *
 * Reserved shortcuts run before the page sees the key (pages cannot cancel
 * them); the others run after it, only when the page did not cancel the key.
 * A shortcut that does not repeat ignores the key's auto-repeat (holding
 * Ctrl+T opens one tab).
 */
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "input/events.h"

namespace ZepraBrowser::Shortcuts {

enum Mod : uint8_t {
    NoMod = 0,
    Primary = 1,   ///< Cmd on macOS, Ctrl elsewhere
    Shift = 2,
    Alt = 4,       ///< Option on macOS
    Ctrl = 8,      ///< the Control key itself (on macOS too)
    Meta = 16,     ///< the Cmd / Windows / NX key itself
};

struct Chord {
    NXRender::KeyCode key = NXRender::KeyCode::Unknown;
    uint8_t mods = NoMod;
};

/// Where a shortcut exists
enum class Platforms { All, MacOnly, NotMac };

/// The system whose keys and key names the table uses
enum class System { Windows, Linux, Mac, Neolyx };

struct Shortcut {
    std::string id;
    std::vector<Chord> chords;          ///< the first is the one the Help panel shows first
    std::function<bool()> run;          ///< false: it did not apply (the key goes on)
    std::string label;                  ///< for the Help panel; empty to leave it out
    bool reserved = false;              ///< runs before the page and pages cannot cancel it
    bool allowRepeat = true;            ///< runs again on the key's auto-repeat
    Platforms platforms = Platforms::All;
};

enum class Phase { PrePage, PostPage };

#ifdef __APPLE__
inline constexpr bool kMac = true;
#else
inline constexpr bool kMac = false;
#endif

/// The system this build is for. A Linux build may still run on NeolyxOS:
/// the browser asks at run time (systemFor).
inline constexpr System kSystem =
#if defined(__APPLE__)
    System::Mac;
#elif defined(PLATFORM_NEOLYX)
    System::Neolyx;
#elif defined(_WIN32)
    System::Windows;
#else
    System::Linux;
#endif

inline constexpr System systemFor(bool onNeolyxOS) { return onNeolyxOS ? System::Neolyx : kSystem; }

class Table {
public:
    explicit Table(System system = kSystem) : system_(system), mac_(system == System::Mac) {}

    System system() const { return system_; }
    bool mac() const { return mac_; }
    void add(Shortcut shortcut) { entries_.push_back(std::move(shortcut)); }
    void clear() { entries_.clear(); }
    /// Every shortcut, including the other platform's (see applies())
    const std::vector<Shortcut>& entries() const { return entries_; }
    bool applies(const Shortcut& s) const;

    /// The modifier keys a chord needs here
    NXRender::Modifiers resolve(uint8_t mods) const;
    /// The key with exactly the chord's modifiers
    bool matches(const Chord& chord, NXRender::KeyCode key, const NXRender::Modifiers& held) const;
    /// The first shortcut here with a chord for the key (any phase), or nullptr
    const Shortcut* find(NXRender::KeyCode key, const NXRender::Modifiers& held) const;

    /**
     * Runs the shortcut for the key in this phase. True when the key was used:
     * a shortcut ran (its run() returned true), or the key is the auto-repeat
     * of one that does not repeat (it is swallowed).
     */
    bool dispatch(NXRender::KeyCode key, const NXRender::Modifiers& held, bool repeat, Phase phase) const;

    /// The keys of the shortcut with this id here, "" when there is none
    std::string keysFor(const std::string& id) const;
    /// "Ctrl+Shift+T" (macOS: the ⌃⌥⇧⌘ glyphs, then the key)
    std::string chordText(const Chord& chord) const;
    /// The first `maxChords` chords, ", " between them
    std::string keysText(const Shortcut& s, size_t maxChords = 2) const;

private:
    System system_;
    bool mac_;
    std::vector<Shortcut> entries_;
};

/// The key's name in chordText ("T", "F5", "PgDn", "=", "←")
std::string keyName(NXRender::KeyCode key, bool mac);

}  // namespace ZepraBrowser::Shortcuts
