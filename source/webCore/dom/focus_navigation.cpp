// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file focus_navigation.cpp
 * @brief The order of the Tab key (see focus_navigation.hpp).
 */

#include "dom/focus_navigation.hpp"
#include "dom/form_controls.hpp"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <map>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Zepra::WebCore {

namespace {

/// An element Tab stops at, or the place to start from when that is none
struct Stop {
    DOMElement* element = nullptr;   ///< null: only the place of `from`
    bool start = false;              ///< this is `from`
};

/// What stands at one place of a scope: an element, and the scope it opens
struct Entry {
    long tabIndex = 0;
    std::vector<Stop> stops;
};

class Order {
public:
    Order(const DOMNode* from, const RenderedTest& rendered) : from_(from), rendered_(rendered) {}

    bool foundStart() const { return foundStart_; }

    /// The stops of a scope: of a document or shadow root, or what a slot shows
    std::vector<Stop> scope(const std::vector<DOMNode*>& nodes, bool inert) {
        std::vector<Entry> entries;
        for (DOMNode* node : nodes) collect(node, inert, entries);
        // tabindex 1, 2, ... then 0; the same ones stay in tree order
        auto rank = [](const Entry& e) { return e.tabIndex > 0 ? e.tabIndex : std::numeric_limits<long>::max(); };
        std::stable_sort(entries.begin(), entries.end(), [&](const Entry& a, const Entry& b) { return rank(a) < rank(b); });
        std::vector<Stop> stops;
        for (Entry& entry : entries) stops.insert(stops.end(), entry.stops.begin(), entry.stops.end());
        return stops;
    }

    static std::vector<DOMNode*> childrenOf(const DOMNode* node) {
        std::vector<DOMNode*> out;
        for (const auto& child : node->childNodes()) out.push_back(child.get());
        return out;
    }

private:
    void collect(DOMNode* node, bool inert, std::vector<Entry>& entries) {
        const bool start = node == from_;
        foundStart_ = foundStart_ || start;
        if (node->nodeType() != NodeType::Element) {
            if (start) entries.push_back({0, {{nullptr, true}}});
            return;
        }
        auto* element = static_cast<DOMElement*>(node);
        inert = inert || element->hasAttribute("inert");
        long tabIndex = 0;
        parseTabIndex(element, tabIndex);
        const bool stop = !inert && tabIndex >= 0 && isFocusable(element) && rendered_(element);
        if (stop) entries.push_back({tabIndex, {{element, start}}});
        else if (start) entries.push_back({0, {{nullptr, true}}});

        DOMShadowRoot* shadow = element->shadowRoot();
        std::vector<DOMNode*> assigned;
        const bool slot = !shadow && isShadowSlot(element);
        if (slot) assigned = assignedNodes(element, false);
        if (!shadow && !slot) {
            for (const auto& child : element->childNodes()) collect(child.get(), inert, entries);
            return;
        }
        const bool startedBefore = foundStart_;
        std::vector<Stop> inside = scope(shadow ? childrenOf(shadow) : assigned.empty() ? childrenOf(element) : assigned, inert);
        // Tab does not go into a host with a negative tabindex, but comes out of one
        if (tabIndex < 0 && (startedBefore || !foundStart_)) return;
        if (stop) {
            auto& stops = entries.back().stops;
            stops.insert(stops.end(), inside.begin(), inside.end());
        } else {
            entries.push_back({std::max(0L, tabIndex), std::move(inside)});
        }
    }

    static bool isShadowSlot(const DOMElement* element) {
        return shadowRootsExist() && equalsIgnoringCase(element->tagName(), "slot") && asShadowRoot(treeRoot(element));
    }

    static bool equalsIgnoringCase(const std::string& a, const std::string& lower) {
        return a.size() == lower.size() && std::equal(a.begin(), a.end(), lower.begin(), [](char x, char y) {
            return (x >= 'A' && x <= 'Z' ? static_cast<char>(x + ('a' - 'A')) : x) == y;
        });
    }

    const DOMNode* from_;
    const RenderedTest& rendered_;
    bool foundStart_ = false;
};

/// Leaves one stop of each radio group: the radio Tab starts from, else the
/// checked one, else the first one reached
std::vector<Stop> withoutOtherRadios(const std::vector<Stop>& stops, bool backward) {
    // What makes a group (HTML, the Radio Button state), and which of its stops is left
    using Key = std::tuple<const DOMNode*, const DOMElement*, std::string>;
    struct Group {
        const DOMElement* kept = nullptr;
        int reason = 0;   // 1: the first one reached, 2: checked, 3: Tab starts there
    };
    std::map<Key, Group> groups;
    std::unordered_map<const DOMElement*, const Group*> radios;
    for (const Stop& stop : stops) {
        const DOMElement* radio = stop.element;
        if (!radio || !isCheckable(radio) || inputType(radio) != "radio") continue;
        std::string name = radio->getAttribute("name");
        if (name.empty()) continue;
        Group& group = groups[Key(treeRoot(radio), formOwner(radio), std::move(name))];
        radios[radio] = &group;   // (a map's elements stay where they are)
        const int reason = stop.start ? 3 : formControlChecked(radio) ? 2 : 1;
        if (reason < group.reason || (reason == group.reason && !(reason == 1 && backward))) continue;
        group = {radio, reason};
    }
    std::vector<Stop> out;
    for (const Stop& stop : stops) {
        const auto radio = radios.find(stop.element);
        if (radio == radios.end() || radio->second->kept == stop.element) out.push_back(stop);
    }
    return out;
}

/// The node around a node, out of shadow trees too
const DOMNode* around(const DOMNode* node) {
    if (const DOMShadowRoot* shadow = asShadowRoot(node)) return shadow->host();
    return node->parentNode();
}

}  // namespace

DOMElement* nextFocusStop(const DOMDocument& document, const DOMNode* from, bool backward,
                          const RenderedTest& rendered) {
    std::vector<Stop> stops;
    for (;;) {
        Order order(from, rendered);
        stops = order.scope(Order::childrenOf(&document), false);
        if (!from || order.foundStart()) break;
        // Not shown at all (a host's child without a slot): what is around it
        from = around(from);
        if (from == &document) from = nullptr;
    }
    stops = withoutOtherRadios(stops, backward);
    const std::ptrdiff_t count = static_cast<std::ptrdiff_t>(stops.size());
    std::ptrdiff_t at = backward ? count : -1;
    for (std::ptrdiff_t i = 0; i < count; i++) if (stops[static_cast<size_t>(i)].start) at = i;
    at += backward ? -1 : 1;
    return at >= 0 && at < count ? stops[static_cast<size_t>(at)].element : nullptr;
}

} // namespace Zepra::WebCore
