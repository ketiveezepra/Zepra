// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file style_change_log.cpp
 * @brief The per-document logs of style-relevant DOM changes (see
 *        style_change_log.hpp)
 */

#include "browser/style_change_log.hpp"
#include "browser/dom.hpp"

#include <algorithm>
#include <cctype>
#include <unordered_map>

namespace Zepra::WebCore {

namespace {

/// A log keeps this many changes; past that the document restyles fully
/// (a page rebuilding itself is cheaper to restyle than to sort through)
constexpr size_t kMaxLoggedChanges = 50000;

/// Logs of the followed documents, by address (only compared)
std::unordered_map<const DOMDocument*, StyleChangeLog>& logs() {
    static std::unordered_map<const DOMDocument*, StyleChangeLog> all;
    return all;
}

std::unordered_map<const DOMDocument*, RemovedNodeDescriber>& describers() {
    static std::unordered_map<const DOMDocument*, RemovedNodeDescriber> all;
    return all;
}

const DOMDocument* documentOf(const DOMNode* node) {
    return node->nodeType() == NodeType::Document ? static_cast<const DOMDocument*>(node) : node->ownerDocument();
}

StyleChangeLog* logOf(const DOMNode* node) {
    auto& all = logs();
    if (!node || all.empty()) return nullptr;
    auto it = all.find(documentOf(node));
    return it != all.end() ? &it->second : nullptr;
}

bool sameTag(const std::string& tag, const char* name) {
    const std::string other(name);
    return tag.size() == other.size() &&
           std::equal(tag.begin(), tag.end(), other.begin(), [](unsigned char a, char b) { return std::tolower(a) == b; });
}

/// The <select> an option or <optgroup> in `parent` belongs to, else null
DOMElement* selectAround(DOMNode* parent, const DOMNode* child) {
    if (!child || child->nodeType() != NodeType::Element) return nullptr;
    const std::string& tag = static_cast<const DOMElement*>(child)->tagName();
    if (!sameTag(tag, "option") && !sameTag(tag, "optgroup")) return nullptr;
    for (int up = 0; parent && up < 2 && parent->nodeType() == NodeType::Element; up++, parent = parent->parentNode()) {
        auto* e = static_cast<DOMElement*>(parent);
        if (sameTag(e->tagName(), "select")) return e;
    }
    return nullptr;
}

}  // namespace

// Changes recorded through noteStyleChange (each bumps domMutationVersion
// once): a version step without one of these was a change nobody described
static uint64_t s_describedChanges = 0;
uint64_t describedStyleChangeCount() { return s_describedChanges; }

void trackStyleChanges(const DOMDocument* document, bool on) {
    if (!document) return;
    describers().erase(document);
    if (on) {
        StyleChangeLog& log = logs()[document];
        log.changes.clear();
        log.full = true;
    } else {
        logs().erase(document);
    }
}

StyleChangeLog takeStyleChanges(const DOMDocument* document) {
    StyleChangeLog out;
    auto it = logs().find(document);
    if (it == logs().end()) {
        out.full = true;
        return out;
    }
    std::swap(out, it->second);
    return out;
}

void setRemovedNodeDescriber(const DOMDocument* document, RemovedNodeDescriber describer) {
    describers()[document] = std::move(describer);
}

bool styleChangesPending(const DOMDocument* document) {
    auto it = logs().find(document);
    return it != logs().end() && (it->second.full || !it->second.changes.empty());
}

void noteStyleChange(const DOMNode* context, StyleChange change) {
    noteDomMutation();
    s_describedChanges++;
    StyleChangeLog* log = logOf(context);
    if (!log || log->full) return;
    if (log->changes.size() >= kMaxLoggedChanges) {
        log->full = true;
        log->changes.clear();
        log->changes.shrink_to_fit();
        return;
    }
    log->changes.push_back(std::move(change));
}

void noteChildInserted(DOMNode* parent, DOMNode* child) {
    noteCollectionChange();
    StyleChange c;
    c.kind = StyleChange::Kind::ChildInserted;
    c.parent = parent;
    c.node = child;
    noteStyleChange(parent, std::move(c));
    // Another option may be the chosen (:checked) one now; one more at the
    // end that does not say so changes nothing (a select being parsed)
    if (DOMElement* select = selectAround(parent, child);
        select && (parent->lastChild() != child || !sameTag(static_cast<DOMElement*>(child)->tagName(), "option") ||
                   static_cast<DOMElement*>(child)->hasAttribute("selected"))) {
        noteSubtreeStyleChange(select);
    }
}

void noteChildRemoved(DOMNode* parent, DOMNode* child) {
    noteCollectionChange();
    StyleChange c;
    c.kind = StyleChange::Kind::ChildRemoved;
    c.parent = parent;
    c.node = child;
    if (const StyleChangeLog* log = logOf(parent); child && log && !log->full) {
        auto it = describers().find(documentOf(parent));
        if (it != describers().end()) {
            it->second(child, c.hasArguments);
            c.described = true;
        }
    }
    noteStyleChange(parent, std::move(c));
    if (DOMElement* select = selectAround(parent, child)) noteSubtreeStyleChange(select);
}

void noteAttributeChange(DOMElement* element, const std::string& name, const std::string& oldValue) {
    if (name == "class" || name == "id" || name == "name" || name == "form" || name == "type") noteCollectionChange();
    StyleChange c;
    c.kind = StyleChange::Kind::Attribute;
    c.node = element;
    c.name = name;
    // Only class and id changes are compared token by token
    if (name == "class" || name == "id") c.oldValue = oldValue;
    noteStyleChange(element, std::move(c));
    // The select's other options may lose :checked
    if (name == "selected") {
        if (DOMElement* select = selectAround(element->parentNode(), element)) noteSubtreeStyleChange(select);
    }
}

void noteStateChange(DOMElement* element, const std::string& pseudoClass) {
    StyleChange c;
    c.kind = StyleChange::Kind::State;
    c.node = element;
    c.name = pseudoClass;
    noteStyleChange(element, std::move(c));
}

void noteSubtreeStyleChange(DOMElement* element) {
    StyleChange c;
    c.kind = StyleChange::Kind::Subtree;
    c.node = element;
    noteStyleChange(element, std::move(c));
}

void noteInteractionChange(const DOMDocument* document, DOMElement* from, DOMElement* to,
                           const char* pseudoClass) {
    StyleChange c;
    c.kind = StyleChange::Kind::Interaction;
    c.node = from;
    c.parent = to;
    c.name = pseudoClass;
    noteStyleChange(document, std::move(c));
}

void noteTextStyleChange(DOMNode* node) {
    StyleChange c;
    c.kind = StyleChange::Kind::Text;
    c.parent = node ? node->parentNode() : nullptr;
    c.node = node;
    noteStyleChange(node, std::move(c));
}

void noteElementStateChange(DOMElement* element, const char* pseudoClass) {
    noteStateChange(element, pseudoClass);
}

void noteFullStyleChange() {
    noteDomMutation();
    for (auto& [doc, log] : logs()) {
        log.full = true;
        log.changes.clear();
    }
}

} // namespace Zepra::WebCore
