// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "context_menu_builder.hpp"

namespace ZepraBrowser::ContextMenus {

namespace {

std::string keys(const std::function<std::string(const std::string&)>& shortcut, const char* id) {
    return shortcut ? shortcut(id) : std::string();
}

/// Bytes of the UTF-8 sequence starting with lead byte c (1 for a stray continuation byte)
size_t sequenceLength(unsigned char c) {
    if (c >= 0xF0) return 4;
    if (c >= 0xE0) return 3;
    if (c >= 0xC0) return 2;
    return 1;
}

/// Wraps a run, or nothing when it is unset (the row is then disabled)
std::function<void()> bind(const std::function<void(const std::string&)>& f, const std::string& arg) {
    if (!f) return nullptr;
    return [f, arg] { f(arg); };
}

}  // namespace

std::string collapseForLabel(const std::string& text, size_t maxBytes) {
    std::string out;
    bool space = false;
    for (size_t i = 0; i < text.size();) {
        unsigned char c = (unsigned char)text[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
            space = !out.empty();
            i++;
            continue;
        }
        size_t n = sequenceLength(c);
        if (i + n > text.size()) break;   // a sequence cut off at the end
        if (out.size() + (space ? 1 : 0) + n > maxBytes) break;
        if (space) out += ' ';
        space = false;
        out.append(text, i, n);
        i += n;
    }
    return out;
}

std::string searchLabel(const std::string& engineName, const std::string& selection, float maxWidth,
                        const ContextMenu::Measure& measure) {
    const std::string head = "Search " + engineName + " for \"";
    std::string words = collapseForLabel(selection, 200);
    auto label = [&](const std::string& w, bool cut) { return head + w + (cut ? "...\"" : "\""); };
    if (!measure || measure(label(words, false)) <= maxWidth) return label(words, false);
    // Shorter by a character at a time, at a UTF-8 boundary
    while (!words.empty()) {
        size_t end = words.size() - 1;
        while (end > 0 && ((unsigned char)words[end] & 0xC0) == 0x80) end--;
        words.erase(end);
        while (!words.empty() && words.back() == ' ') words.pop_back();
        if (measure(label(words, true)) <= maxWidth) break;
    }
    return label(words, true);
}

void buildPageMenu(ContextMenu& menu, const ContextInfo& info, const PageActions& a) {
    menu.clear();
    const bool onLink = !info.linkUrl.empty();
    const bool onImage = !info.imageUrl.empty();
    const bool onMedia = info.mediaEl != nullptr || !info.mediaSrc.empty();
    const bool onSelection = info.hasSelection && !info.selection.empty() && !info.editable;

    if (onLink) {
        menu.add("Open Link", bind(a.openInThisTab, info.linkUrl), (bool)a.openInThisTab);
        menu.add("Open Link in New Tab", bind(a.openInBackgroundTab, info.linkUrl), (bool)a.openInBackgroundTab);
        menu.add("Download Linked File", bind(a.download, info.linkUrl), (bool)a.download);
        menu.addSeparator();
        menu.add("Copy Link Address", bind(a.copyText, info.linkUrl), (bool)a.copyText);
        std::string text = collapseForLabel(info.linkText, 4096);
        if (!text.empty()) menu.add("Copy Link Text", bind(a.copyText, text), (bool)a.copyText);
        if (a.bookmark) {
            std::string url = info.linkUrl, title = text;
            auto bookmark = a.bookmark;
            menu.add("Bookmark Link", [bookmark, url, title] { bookmark(url, title); });
        }
        menu.addSeparator();
    }
    if (onImage) {
        menu.add("Open Image in New Tab", bind(a.openInBackgroundTab, info.imageUrl), (bool)a.openInBackgroundTab);
        menu.add("Save Image", bind(a.download, info.imageUrl), (bool)a.download);
        menu.add("Copy Image Address", bind(a.copyText, info.imageUrl), (bool)a.copyText);
        menu.addSeparator();
    }
    if (onMedia) {
        const char* kind = info.mediaIsVideo ? "Video" : "Audio";
        // A blob: or stream source cannot be opened or saved by its address
        bool addressable = info.mediaSrc.rfind("http://", 0) == 0 || info.mediaSrc.rfind("https://", 0) == 0 ||
                           info.mediaSrc.rfind("file://", 0) == 0;
        if (addressable) {
            menu.add(std::string("Open ") + kind + " in New Tab", bind(a.openInBackgroundTab, info.mediaSrc),
                     (bool)a.openInBackgroundTab);
            menu.add(std::string("Save ") + kind, bind(a.download, info.mediaSrc), (bool)a.download);
            menu.add(std::string("Copy ") + kind + " Address", bind(a.copyText, info.mediaSrc), (bool)a.copyText);
        }
        if (a.mediaItems) {
            menu.addSeparator();
            a.mediaItems(menu, info);
        }
        menu.addSeparator();
    }
    if (info.editable) {
        menu.add("Cut", a.cut, info.editableHasSelection && a.cut, keys(a.shortcut, "edit.cut"));
        menu.add("Copy", a.copy, info.editableHasSelection && a.copy, keys(a.shortcut, "edit.copy"));
        menu.add("Paste", a.paste, info.clipboardHasText && a.paste, keys(a.shortcut, "edit.paste"));
        menu.add("Select All", a.selectAll, (bool)a.selectAll, keys(a.shortcut, "edit.selectAll"));
        menu.addSeparator();
    }
    if (onSelection || (info.editable && info.editableHasSelection && !info.selection.empty())) {
        if (onSelection) menu.add("Copy", a.copy, (bool)a.copy, keys(a.shortcut, "edit.copy"));
        if (a.search) {
            float maxW = ContextMenu::kMaxWidth - 2 * ContextMenu::kTextInset;
            menu.add(searchLabel(a.searchEngineName, info.selection, maxW, a.measure),
                     bind(a.search, collapseForLabel(info.selection, 1024)));
        }
        menu.addSeparator();
    }
    if (!onLink && !onImage && !onMedia && !onSelection && !info.editable) {
        menu.add("Back", a.back, info.canBack && a.back, keys(a.shortcut, "page.back"));
        menu.add("Forward", a.forward, info.canFwd && a.forward, keys(a.shortcut, "page.forward"));
        menu.add("Reload", a.reload, info.canReload && a.reload, keys(a.shortcut, "page.reload"));
        menu.addSeparator();
    }
    if (info.canInspect && a.inspect) menu.add("Inspect Element", a.inspect, true, "");
    menu.trimSeparators();
}

void buildTabMenu(ContextMenu& menu, const TabInfo& tab, const TabActions& a) {
    menu.clear();
    const int id = tab.id;
    auto withId = [id](const std::function<void(int)>& f) -> std::function<void()> {
        if (!f) return nullptr;
        return [f, id] { f(id); };
    };
    menu.add("New Tab", a.newTab, (bool)a.newTab, keys(a.shortcut, "tab.new"));
    menu.addSeparator();
    menu.add("Reload Tab", withId(a.reload), (bool)a.reload);
    menu.add("Duplicate Tab", withId(a.duplicate), tab.canDuplicate && a.duplicate);
    if (a.setPinned) {
        auto setPinned = a.setPinned;
        bool pin = !tab.pinned;
        menu.add(tab.pinned ? "Unpin Tab" : "Pin Tab", [setPinned, id, pin] { setPinned(id, pin); });
    }
    if (tab.canMute && a.setMuted) {
        auto setMuted = a.setMuted;
        bool mute = !tab.muted;
        menu.add(tab.muted ? "Unmute Tab" : "Mute Tab", [setMuted, id, mute] { setMuted(id, mute); });
    }
    menu.addSeparator();
    menu.add("Close Tab", withId(a.close), (bool)a.close, keys(a.shortcut, "tab.close"));
    menu.add("Close Other Tabs", withId(a.closeOthers), tab.count > 1 && a.closeOthers);
    menu.add("Close Tabs to the Right", withId(a.closeToRight), tab.index < tab.count - 1 && a.closeToRight);
    menu.addSeparator();
    menu.add("Reopen Closed Tab", a.reopenClosed, tab.canReopenClosed && a.reopenClosed,
             keys(a.shortcut, "tab.reopen"));
    menu.trimSeparators();
}

void buildAddressMenu(ContextMenu& menu, const AddressInfo& info, const AddressActions& a) {
    menu.clear();
    menu.add("Cut", a.cut, info.hasSelection && a.cut, keys(a.shortcut, "edit.cut"));
    menu.add("Copy", a.copy, info.hasSelection && a.copy, keys(a.shortcut, "edit.copy"));
    menu.add("Paste", a.paste, info.clipboardHasText && a.paste, keys(a.shortcut, "edit.paste"));
    menu.add("Paste and Go", a.pasteAndGo, info.clipboardHasText && a.pasteAndGo);
    menu.addSeparator();
    menu.add("Select All", a.selectAll, info.hasText && a.selectAll, keys(a.shortcut, "edit.selectAll"));
}

void buildBookmarkMenu(ContextMenu& menu, const std::string& url, const BookmarkActions& a) {
    menu.clear();
    menu.add("Open", bind(a.open, url), (bool)a.open);
    menu.add("Open in New Tab", bind(a.openInBackgroundTab, url), (bool)a.openInBackgroundTab);
    menu.addSeparator();
    menu.add("Delete", bind(a.remove, url), (bool)a.remove);
}

} // namespace ZepraBrowser::ContextMenus
