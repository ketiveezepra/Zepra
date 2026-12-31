// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file storage_panel.cpp
 * @brief DevTools "Storage": the page's localStorage (that of its storage
 *        key, kept on disk), its sessionStorage and the cookies its host is
 *        sent, as tables. A filter box narrows the rows; a double-click on a
 *        name or value edits it, "+" adds an item, the row's x (or Delete)
 *        removes it, "Clear all" empties the section. Changes go through
 *        the storage broker, so that open pages get their storage events, and
 *        straight to NXNet's cookie jar. The rows are read again on
 *        every draw, so the tab follows what the page writes.
 */

#include "devtools_panel.hpp"
#include "panel_internal.hpp"
#include "storage_view.hpp"

#include "broker/storage_broker.hpp"
#include "networking/cookie_manager.hpp"
#include "scripting/web_storage.hpp"

#include <algorithm>

namespace ZepraBrowser::DevTools {

using Zepra::Networking::Cookie;
using Zepra::Networking::getCookieManager;
using Zepra::WebCore::StorageArea;
using Zepra::WebCore::StorageKind;

namespace {

std::string storageId(const StorageEntry& e) { return e.name + '\x1f' + e.domain + '\x1f' + e.path; }

StorageKind kindOf(StorageSection section) {
    return section == StorageSection::Session ? StorageKind::Session : StorageKind::Local;
}

/// Null for cookies, and for a page whose storage is its own: the browser does not have it
const StorageArea* areaOf(StorageSection section, const Page& page) {
    return page.storage && section != StorageSection::Cookies ? page.storage->inspect(page.token, kindOf(section)) : nullptr;
}

std::string hostOf(const Page& page) { return hostOfOrigin(page.storageKey); }

std::vector<StorageEntry> entriesOf(StorageSection section, const Page& page) {
    if (section == StorageSection::Cookies) {
        std::string host = hostOf(page);
        return host.empty() ? std::vector<StorageEntry>{} : cookieEntries(getCookieManager().getAllCookies(), host);
    }
    return areaEntries(areaOf(section, page));
}

/// The jar's own copy of a listed cookie (expiry and flags included)
bool findCookie(const StorageEntry& e, Cookie& out) {
    for (const Cookie& c : getCookieManager().getAllCookies()) {
        if (c.name == e.name && c.domain == e.domain && c.path == e.path) { out = c; return true; }
    }
    return false;
}

void removeEntry(StorageSection section, const Page& page, const StorageEntry& e) {
    if (section == StorageSection::Cookies) getCookieManager().deleteCookie(e.domain, e.name, e.path);
    else if (page.storage) page.storage->inspectorRemove(page.token, kindOf(section), e.name);
}

void setEntry(StorageSection section, const Page& page, const StorageEntry& old, const std::string& name,
              const std::string& value) {
    if (name.empty()) return;
    if (section == StorageSection::Cookies) {
        Cookie c;
        if (!findCookie(old, c)) return;
        if (name != old.name) getCookieManager().deleteCookie(old.domain, old.name, old.path);
        c.name = name;
        c.value = value;
        getCookieManager().setCookie(c);
        return;
    }
    if (!page.storage) return;
    if (name != old.name) page.storage->inspectorRemove(page.token, kindOf(section), old.name);
    page.storage->inspectorSet(page.token, kindOf(section), name, value);   // over the quota: left as it was
}

const char* sectionTitle(StorageSection s) {
    switch (s) {
        case StorageSection::Local: return "Local Storage";
        case StorageSection::Session: return "Session Storage";
        case StorageSection::Cookies: return "Cookies";
    }
    return "";
}

} // namespace

void DevToolsPanel::beginStorageEdit(FieldKind kind, const StorageEntry& entry) {
    openField(kind, kind == FieldKind::StorageValue ? entry.value : kind == FieldKind::StorageName ? entry.name : "",
              false);
    field_.storage = entry;
    storageSelected_ = storageId(entry);
}

void DevToolsPanel::commitStorageField(const Page& page) {
    const FieldKind kind = field_.kind;
    const std::string text = field_.text.text();
    const StorageEntry entry = field_.storage;
    closeField();
    switch (kind) {
        case FieldKind::StorageFilter:
            storageFilter_ = text;
            break;
        case FieldKind::StorageValue:
            setEntry(storageSection_, page, entry, entry.name, text);
            break;
        case FieldKind::StorageName:
            if (!text.empty() && text != entry.name) {
                setEntry(storageSection_, page, entry, text, entry.value);
                StorageEntry renamed = entry;
                renamed.name = text;
                storageSelected_ = storageId(renamed);
            }
            break;
        case FieldKind::StorageNew:
            // A new item: its name first, then its value
            if (const StorageArea* area = areaOf(storageSection_, page); area && !text.empty()) {
                StorageEntry added;
                added.name = text;
                if (const std::string* value = area->find(text)) added.value = *value;
                else setEntry(storageSection_, page, added, text, "");
                beginStorageEdit(FieldKind::StorageValue, added);
            }
            break;
        default:
            break;
    }
}

void DevToolsPanel::drawStorage(const Painter& p, const Page& page, const Rect& area, float mouseX, float mouseY) {
    const float listW = std::min(220.0f, area.w * 0.22f), barH = 26, headH = 22;
    const bool cookies = storageSection_ == StorageSection::Cookies;

    // ---- sections
    storageSections_.clear();
    p.rect(area.x, area.y, listW, area.h, kBgAlt, 255);
    p.rect(area.x + listW, area.y, 1, area.h, kBorder, 255);
    const std::string host = hostOf(page);
    float y = area.y + 4;
    for (StorageSection s : {StorageSection::Local, StorageSection::Session, StorageSection::Cookies}) {
        Rect r{area.x, y, listW, 38};
        if (s == storageSection_) p.rect(r.x, r.y, r.w, r.h, kSelection, 255);
        else if (r.contains(mouseX, mouseY)) p.rect(r.x, r.y, r.w, r.h, kHover, 255);
        p.text(sectionTitle(s), r.x + 12, r.y + 16, kText, kFont);
        std::string sub = s == StorageSection::Cookies ? (host.empty() ? "(no host)" : host)
                        : s == StorageSection::Local ? (page.storageKey.empty() ? "(private to this page)" : page.storageKey)
                                                     : page.storageKey.empty() ? "(private to this page)" : "this tab";
        p.text(fitText(p, sub, kSmallFont, listW - 24), r.x + 12, r.y + 31, kMuted, kSmallFont);
        storageSections_.push_back({r, s});
        y += 40;
    }

    const Rect main{area.x + listW + 1, area.y, area.w - listW - 1, area.h};

    // ---- toolbar: filter, add, clear, count
    p.rect(main.x, main.y, main.w, barH, kToolbar, 255);
    p.rect(main.x, main.y + barH - 1, main.w, 1, kBorder, 255);
    storageFilterBox_ = {main.x + 8, main.y + 4, std::min(240.0f, std::max(120.0f, main.w * 0.25f)), barH - 8};
    if (field_.kind == FieldKind::StorageFilter) {
        drawField(p, storageFilterBox_.x, storageFilterBox_.y, storageFilterBox_.w, storageFilterBox_.h);
    } else {
        p.rect(storageFilterBox_.x, storageFilterBox_.y, storageFilterBox_.w, storageFilterBox_.h, kBg, 255);
        const bool empty = storageFilter_.empty();
        p.text(fitText(p, empty ? std::string(cookies ? "Filter cookies" : "Filter items") : storageFilter_,
                       kSmallFont, storageFilterBox_.w - 14),
               storageFilterBox_.x + 7, storageFilterBox_.y + 13, empty ? kMuted : kText, kSmallFont);
    }
    const std::string filter = field_.kind == FieldKind::StorageFilter ? field_.text.text() : storageFilter_;
    float bx = storageFilterBox_.x + storageFilterBox_.w + 8;
    auto button = [&](Rect& r, const std::string& label, bool enabled) {
        r = {bx, main.y + 4, p.textWidth(label, kSmallFont) + 16, barH - 8};
        p.rect(r.x, r.y, r.w, r.h, enabled && r.contains(mouseX, mouseY) ? kHover : kBg, 255);
        p.text(label, r.x + 8, r.y + 13, enabled ? kText : kMuted, kSmallFont);
        bx += r.w + 6;
    };
    const StorageArea* storageArea = areaOf(storageSection_, page);
    if (!cookies) button(storageAddButton_, "+ Add item", storageArea != nullptr);
    else storageAddButton_ = {};
    button(storageClearButton_, "Clear all", true);

    std::vector<StorageEntry> all = entriesOf(storageSection_, page);
    std::vector<StorageEntry> shown;
    for (auto& e : all) if (storageEntryMatches(e, filter)) shown.push_back(std::move(e));
    std::string count = std::to_string(shown.size()) + (shown.size() == 1 ? " row" : " rows");
    if (shown.size() != all.size()) count += " (of " + std::to_string(all.size()) + ")";
    if (!cookies && storageArea) count += ", " + std::to_string(storageArea->usedBytes()) + " bytes";
    p.text(count, bx + 8, main.y + 17, kMuted, kSmallFont);

    // ---- columns
    struct Col { const char* title; float share; };
    std::vector<Col> cols = cookies
        ? std::vector<Col>{{"Name", 0.16f}, {"Value", 0.26f}, {"Domain", 0.16f}, {"Path", 0.08f},
                           {"Expires", 0.17f}, {"Flags", 0.17f}}
        : std::vector<Col>{{"Key", 0.3f}, {"Value", 0.7f}};
    const float tableW = main.w - 28;   // room for the delete button
    std::vector<float> colX;
    float cx = main.x + 8;
    for (auto& c : cols) { colX.push_back(cx); cx += tableW * c.share; }
    colX.push_back(cx);

    float headY = main.y + barH;
    p.rect(main.x, headY, main.w, headH, kBgAlt, 255);
    p.rect(main.x, headY + headH - 1, main.w, 1, kBorder, 255);
    for (size_t i = 0; i < cols.size(); i++) p.text(cols[i].title, colX[i], headY + 15, kMuted, kSmallFont);

    // The selected row's full value below the table
    const StorageEntry* selected = nullptr;
    for (auto& e : shown) if (storageId(e) == storageSelected_) selected = &e;
    float detailH = selected ? std::min(140.0f, (area.h - barH - headH) * 0.4f) : 0;
    storageTable_ = {main.x, headY + headH, main.w, main.h - barH - headH - detailH};

    storageRows_.clear();
    if (shown.empty()) {
        std::string why = !page.script ? "No page."
                        : cookies && host.empty() ? "This page has no host, so it has no cookies."
                        : !all.empty() ? "No row matches the filter."
                        : cookies ? "No cookies for " + host + "."
                        : !storageArea ? "This page has no origin others share, so what it stores is its own and goes with it."
                                  : std::string("No items in ") + sectionTitle(storageSection_) + ".";
        p.text(why, storageTable_.x + 12, storageTable_.y + 22, kMuted, kFont);
    }
    storageMax_ = std::max(0.0f, shown.size() * kRowH - storageTable_.h + 4);
    storageScroll_ = clampScroll(storageScroll_, storageMax_);
    p.pushClip(storageTable_.x, storageTable_.y, storageTable_.w, storageTable_.h);
    y = storageTable_.y - storageScroll_;
    for (size_t i = 0; i < shown.size(); i++, y += kRowH) {
        const StorageEntry& e = shown[i];
        if (y + kRowH < storageTable_.y || y > storageTable_.y + storageTable_.h) {
            storageRows_.push_back({{main.x, y, main.w, kRowH}, e, colX[1], {}});
            continue;
        }
        Rect r{main.x, y, main.w, kRowH};
        const bool sel = storageId(e) == storageSelected_;
        if (sel) p.rect(r.x, r.y, r.w, r.h, storageFocused_ ? kSelection : kHover, 255);
        else if (r.contains(mouseX, mouseY)) p.rect(r.x, r.y, r.w, r.h, kHover, 255);
        else if (i % 2) p.rect(r.x, r.y, r.w, r.h, kBgAlt, 255);

        std::vector<std::string> cells{e.name, collapseText(e.value)};
        if (cookies) {
            std::string flags;
            if (e.secure) flags += "Secure ";
            if (e.httpOnly) flags += "HttpOnly ";
            flags += "SameSite=" + e.sameSite;
            cells.insert(cells.end(), {e.domain, e.path, e.expires, flags});
        }
        const bool editing = (field_.kind == FieldKind::StorageName || field_.kind == FieldKind::StorageValue) &&
                             storageId(field_.storage) == storageId(e);
        for (size_t c = 0; c < cells.size(); c++) {
            const float w = colX[c + 1] - colX[c] - 8;
            if (editing && c == (field_.kind == FieldKind::StorageName ? 0u : 1u)) {
                drawField(p, colX[c] - 4, y, w + 8, kRowH);
                continue;
            }
            uint32_t color = c == 0 ? kAttrName : c == 1 ? kAttrValue : kText;
            p.text(fitText(p, cells[c], kFont, w), colX[c], y + 13, color, kFont);
        }
        Rect remove{main.x + main.w - 22, y + 2, 16, kRowH - 4};
        if (r.contains(mouseX, mouseY) || sel) {
            uint32_t c = remove.contains(mouseX, mouseY) ? kErrorText : kMuted;
            p.line(remove.x + 4, remove.y + 3, remove.x + 12, remove.y + 11, c);
            p.line(remove.x + 12, remove.y + 3, remove.x + 4, remove.y + 11, c);
        }
        storageRows_.push_back({r, e, colX[1], remove});
    }
    // A new item's name, on a row of its own at the end
    if (field_.kind == FieldKind::StorageNew) {
        drawField(p, colX[0] - 4, y, colX[1] - colX[0], kRowH);
        p.text("(new key: Enter, then its value)", colX[1], y + 13, kMuted, kSmallFont);
    }
    p.popClip();

    // ---- the selected row in full
    storageDetail_ = {};
    if (selected && detailH > 0) {
        storageDetail_ = {main.x, storageTable_.y + storageTable_.h, main.w, detailH};
        p.rect(storageDetail_.x, storageDetail_.y, storageDetail_.w, 1, kBorder, 255);
        p.pushClip(storageDetail_.x, storageDetail_.y, storageDetail_.w, storageDetail_.h);
        float dy = storageDetail_.y + 16;
        p.text(fitText(p, selected->name, kFont, storageDetail_.w - 24), storageDetail_.x + 12, dy, kAttrName, kFont);
        dy += kRowH;
        // The value wrapped at the panel's width (the start of a long one)
        const std::string value = selected->value.substr(0, 8000);
        const float maxW = storageDetail_.w - 24;
        size_t start = 0;
        while (start < value.size() && dy < storageDetail_.y + storageDetail_.h) {
            size_t end = start, lastFit = start;
            while (end < value.size() && value[end] != '\n') {
                size_t next = end + 1;
                while (next < value.size() && ((unsigned char)value[next] & 0xC0) == 0x80) next++;
                if (p.textWidth(value.substr(start, next - start), kFont) > maxW) break;
                lastFit = end = next;
            }
            if (lastFit == start && end < value.size() && value[end] != '\n') lastFit = start + 1;   // one wide char
            p.text(value.substr(start, lastFit - start), storageDetail_.x + 12, dy, kText, kFont);
            dy += kRowH;
            start = lastFit < value.size() && value[lastFit] == '\n' ? lastFit + 1 : lastFit;
        }
        p.popClip();
    }
}

void DevToolsPanel::onStorageClick(float x, float y, const Page& page) {
    const bool inField = field_.kind != FieldKind::Closed && field_.box.contains(x, y);
    if (inField) return;
    if (field_.kind != FieldKind::Closed) commitStorageField(page);
    storageFocused_ = false;

    for (const auto& [r, s] : storageSections_) {
        if (r.contains(x, y)) {
            if (s != storageSection_) { storageSection_ = s; storageScroll_ = 0; storageSelected_.clear(); }
            return;
        }
    }
    if (storageFilterBox_.contains(x, y)) {
        openField(FieldKind::StorageFilter, storageFilter_, false);
        return;
    }
    if (storageAddButton_.w > 0 && storageAddButton_.contains(x, y)) {
        if (areaOf(storageSection_, page)) openField(FieldKind::StorageNew, "", false);
        return;
    }
    if (storageClearButton_.contains(x, y)) {
        if (storageSection_ == StorageSection::Cookies) {
            for (const auto& e : entriesOf(storageSection_, page)) removeEntry(storageSection_, page, e);
        } else if (page.storage) {
            page.storage->inspectorClear(page.token, kindOf(storageSection_));
        }
        storageSelected_.clear();
        return;
    }
    if (!storageTable_.contains(x, y)) return;
    for (const auto& hit : storageRows_) {
        if (!hit.r.contains(x, y)) continue;
        storageFocused_ = true;
        if (hit.remove.w > 0 && hit.remove.contains(x, y)) {
            removeEntry(storageSection_, page, hit.entry);
            if (storageSelected_ == storageId(hit.entry)) storageSelected_.clear();
            return;
        }
        const bool twice = isDoubleClick(x, y);
        storageSelected_ = storageId(hit.entry);
        if (twice) beginStorageEdit(x < hit.nameX1 ? FieldKind::StorageName : FieldKind::StorageValue, hit.entry);
        return;
    }
}

bool DevToolsPanel::onStorageKey(NXRender::KeyCode key, const Page& page) {
    using NXRender::KeyCode;
    if (!storageFocused_) return false;
    std::vector<StorageEntry> shown;
    for (auto& e : entriesOf(storageSection_, page)) if (storageEntryMatches(e, storageFilter_)) shown.push_back(e);
    int at = -1;
    for (size_t i = 0; i < shown.size(); i++) if (storageId(shown[i]) == storageSelected_) at = (int)i;
    switch (key) {
        case KeyCode::Up:
        case KeyCode::Down: {
            if (shown.empty()) return true;
            int next = at < 0 ? 0 : std::clamp(at + (key == KeyCode::Up ? -1 : 1), 0, (int)shown.size() - 1);
            storageSelected_ = storageId(shown[next]);
            // Keep it in view
            float top = next * kRowH;
            if (top < storageScroll_) storageScroll_ = top;
            else if (top + kRowH > storageScroll_ + storageTable_.h) storageScroll_ = top + kRowH - storageTable_.h;
            return true;
        }
        case KeyCode::Delete:
        case KeyCode::Backspace:
            if (at >= 0) {
                removeEntry(storageSection_, page, shown[at]);
                storageSelected_ = shown.size() > 1 ? storageId(shown[at + 1 < (int)shown.size() ? at + 1 : at - 1])
                                                    : std::string();
            }
            return true;
        case KeyCode::Enter:
        case KeyCode::F2:
            if (at >= 0) beginStorageEdit(FieldKind::StorageValue, shown[at]);
            return true;
        case KeyCode::Escape:
            storageFocused_ = false;
            return true;
        default:
            return false;
    }
}

} // namespace ZepraBrowser::DevTools
