// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file context_menu_builder.hpp
 * @brief What each context menu holds: the page menu (link, image, video,
 *        selection, field, page), the tab menu, the address bar menu and a
 *        bookmark's menu.
 *
 * The builders only decide the rows; the browser hands in what was under the
 * pointer (ContextInfo) and the functions the rows call (the *Actions
 * structs), so the menus can be tested without a window.
 */
#pragma once

#include <functional>
#include <string>

#include "browser/mouse_handler.h"

namespace Zepra::WebCore {
class DOMElement;
}

namespace ZepraBrowser::ContextMenus {

/// What the pointer was on when the menu was asked for
struct ContextInfo {
    std::string linkUrl;     ///< resolved; empty when not on a link
    std::string linkText;
    std::string imageUrl;    ///< resolved <img> source
    std::string mediaSrc;    ///< resolved <video>/<audio> source (empty for a stream without one)
    bool mediaIsVideo = false;
    Zepra::WebCore::DOMElement* mediaEl = nullptr;
    bool editable = false;            ///< a text field, textarea or contenteditable
    bool editableHasSelection = false;
    bool hasSelection = false;        ///< page text is selected
    std::string selection;            ///< the selected text (page or field)
    bool clipboardHasText = false;
    bool canBack = false, canFwd = false;
    bool canReload = true;
    bool canInspect = true;
};

struct PageActions {
    std::function<void(const std::string&)> openInThisTab;
    std::function<void(const std::string&)> openInBackgroundTab;
    std::function<void(const std::string&)> download;
    std::function<void(const std::string&)> copyText;
    std::function<void(const std::string& url, const std::string& title)> bookmark;
    std::function<void(const std::string& query)> search;
    std::function<void()> back, forward, reload;
    std::function<void()> cut, copy, paste, selectAll;
    std::function<void()> inspect;
    /// More rows for a <video>/<audio> (play/pause, mute, loop, picture-in-picture);
    /// unset until the media controls provide them
    std::function<void(ContextMenu&, const ContextInfo&)> mediaItems;
    /// The keys shown for a shortcut id of the browser's table ("edit.copy"); may be unset
    std::function<std::string(const std::string& id)> shortcut;
    /// Text width at the menu's size: the search row is cut to fit
    ContextMenu::Measure measure;
    std::string searchEngineName = "the web";
};

/// The page menu, Safari-style: one menu with a section for each thing under
/// the pointer (link, image, media, selection or field), and Back, Forward,
/// Reload only on the bare page. Inspect closes every page menu.
void buildPageMenu(ContextMenu& menu, const ContextInfo& info, const PageActions& actions);

/// The selection's search row, e.g. Search Google for "a few words": spaces
/// collapsed and the text cut at a UTF-8 boundary so the label fits maxWidth
std::string searchLabel(const std::string& engineName, const std::string& selection, float maxWidth,
                        const ContextMenu::Measure& measure);

/// The text cut to at most maxBytes at a UTF-8 boundary, spaces collapsed
std::string collapseForLabel(const std::string& text, size_t maxBytes);

struct TabInfo {
    int id = 0;
    int index = 0;      ///< position in the strip
    int count = 1;      ///< tabs in the strip
    bool canDuplicate = true;
    bool canReopenClosed = false;
    bool canMute = false;   ///< the media controls can mute tabs (else the row is left out)
    bool muted = false;
    bool pinned = false;
};

struct TabActions {
    std::function<void()> newTab;
    std::function<void(int)> reload, duplicate, close, closeOthers, closeToRight;
    std::function<void(int, bool)> setMuted;
    std::function<void(int, bool)> setPinned;   ///< unset: no Pin row
    std::function<void()> reopenClosed;
    std::function<std::string(const std::string& id)> shortcut;
};

void buildTabMenu(ContextMenu& menu, const TabInfo& tab, const TabActions& actions);

struct AddressInfo {
    bool hasText = false;
    bool hasSelection = false;
    bool clipboardHasText = false;
};

struct AddressActions {
    std::function<void()> cut, copy, paste, pasteAndGo, selectAll;
    std::function<std::string(const std::string& id)> shortcut;
};

void buildAddressMenu(ContextMenu& menu, const AddressInfo& info, const AddressActions& actions);

struct BookmarkActions {
    std::function<void(const std::string&)> open, openInBackgroundTab, remove;
};

void buildBookmarkMenu(ContextMenu& menu, const std::string& url, const BookmarkActions& actions);

} // namespace ZepraBrowser::ContextMenus
