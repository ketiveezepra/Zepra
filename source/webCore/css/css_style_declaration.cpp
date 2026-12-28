// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file css_style_declaration.cpp
 * @brief CSS Style Declaration implementation stub
 */

#include "css/css_style_declaration.hpp"
#include <sstream>
#include <algorithm>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace Zepra::WebCore {

namespace {

// Names of ordinary properties, shared by every declaration. Bounded: a
// page can make up names, so past the limit a name is the declaration's own.
const std::string* sharedPropertyName(const std::string& name) {
    static std::mutex mutex;
    static std::unordered_set<std::string>* names = new std::unordered_set<std::string>();
    std::lock_guard<std::mutex> lock(mutex);
    auto it = names->find(name);
    if (it != names->end()) return &*it;
    if (names->size() >= 4096) return nullptr;
    return &*names->insert(name).first;
}

bool isCustomName(const std::string& name) {
    return name.size() > 2 && name[0] == '-' && name[1] == '-';
}

}  // namespace

const std::string& standardPropertyName(const std::string& name) {
    if (name.compare(0, 8, "-webkit-") != 0) return name;
    static const auto* aliases = [] {
        auto* map = new std::unordered_map<std::string, std::string>();
        for (const char* standard :
             {"align-content", "align-items", "align-self", "animation", "animation-delay", "animation-direction",
              "animation-duration", "animation-fill-mode", "animation-iteration-count", "animation-name",
              "animation-play-state", "animation-timing-function", "backface-visibility", "background-origin",
              "background-size", "border-bottom-left-radius", "border-bottom-right-radius", "border-radius",
              "border-top-left-radius", "border-top-right-radius", "box-shadow", "box-sizing", "clip-path", "filter",
              "flex", "flex-basis", "flex-direction", "flex-flow", "flex-grow", "flex-shrink", "flex-wrap",
              "justify-content", "order", "perspective", "perspective-origin", "transform", "transform-origin",
              "transform-style", "transition", "transition-delay", "transition-duration", "transition-property",
              "transition-timing-function"}) {
            map->emplace(std::string("-webkit-") + standard, standard);
        }
        return map;
    }();
    auto it = aliases->find(name);
    return it == aliases->end() ? name : it->second;
}

CSSStyleDeclaration::Declaration::Declaration(const std::string& normalizedName, std::string v, bool imp)
    : value(std::move(v)), important(imp) {
    if (!isCustomName(normalizedName)) name = sharedPropertyName(normalizedName);
    if (!name) {
        name = new std::string(normalizedName);
        ownsName = true;
    }
}

CSSStyleDeclaration::Declaration::Declaration(const Declaration& other)
    : name(other.ownsName ? new std::string(*other.name) : other.name),
      value(other.value), important(other.important), ownsName(other.ownsName) {}

CSSStyleDeclaration::Declaration::Declaration(Declaration&& other) noexcept
    : name(other.name), value(std::move(other.value)), important(other.important), ownsName(other.ownsName) {
    other.name = nullptr;
    other.ownsName = false;
}

CSSStyleDeclaration::Declaration& CSSStyleDeclaration::Declaration::operator=(Declaration other) noexcept {
    std::swap(name, other.name);
    std::swap(value, other.value);
    std::swap(important, other.important);
    std::swap(ownsName, other.ownsName);
    return *this;
}

CSSStyleDeclaration::Declaration::~Declaration() {
    if (ownsName) delete name;
}

CSSStyleDeclaration::CSSStyleDeclaration(CSSRule* parentRule) 
    : parentRule_(parentRule) {}

const CSSStyleDeclaration::Declaration* CSSStyleDeclaration::find(const std::string& normalized) const {
    for (const Declaration& d : declarations_) {
        if (*d.name == normalized) return &d;
    }
    return nullptr;
}

std::string CSSStyleDeclaration::cssText() const {
    std::ostringstream oss;
    for (const Declaration& d : declarations_) {
        oss << *d.name << ": " << d.value;
        if (d.important) oss << " !important";
        oss << "; ";
    }
    return oss.str();
}

void CSSStyleDeclaration::setCssText(const std::string& text) {
    declarations_.clear();
    // Would parse CSS text - stub
}

std::string CSSStyleDeclaration::item(size_t index) const {
    if (index >= declarations_.size()) return "";
    return *declarations_[index].name;
}

std::string CSSStyleDeclaration::getPropertyValue(const std::string& property) const {
    const Declaration* d = find(normalizeProperty(property));
    return d ? d->value : "";
}

std::string CSSStyleDeclaration::getPropertyPriority(const std::string& property) const {
    const Declaration* d = find(normalizeProperty(property));
    return d && d->important ? "important" : "";
}

void CSSStyleDeclaration::setProperty(const std::string& property, const std::string& value,
                                       const std::string& priority) {
    std::string normalized = normalizeProperty(property);
    const bool important = priority == "important";
    hasUrls_ = hasUrls_ || value.find("url(") != std::string::npos || value.find("var(") != std::string::npos;
    // A property set again keeps its place in the order
    if (Declaration* d = const_cast<Declaration*>(find(normalized))) {
        d->value = value;
        d->important = important;
        return;
    }
    // Sized to fit: most blocks are parsed once and never grow again
    if (declarations_.size() == declarations_.capacity()) {
        declarations_.reserve(declarations_.empty() ? 4 : declarations_.size() + declarations_.size() / 2 + 1);
    }
    declarations_.emplace_back(normalized, value, important);
}

bool CSSStyleDeclaration::hasImportant() const {
    for (const Declaration& d : declarations_) {
        if (d.important) return true;
    }
    return false;
}

std::string CSSStyleDeclaration::removeProperty(const std::string& property) {
    std::string normalized = normalizeProperty(property);
    const Declaration* d = find(normalized);
    if (!d) return "";
    std::string value = d->value;
    declarations_.erase(declarations_.begin() + (d - declarations_.data()));
    return value;
}

std::string CSSStyleDeclaration::normalizeProperty(const std::string& property) const {
    // Custom properties (--name) are case-sensitive and kept as written
    if (property.size() > 2 && property[0] == '-' && property[1] == '-') return property;
    // Convert camelCase to kebab-case and lowercase
    std::string result;
    for (char c : property) {
        if (std::isupper(c)) {
            if (!result.empty()) result += '-';
            result += std::tolower(c);
        } else {
            result += c;
        }
    }
    return standardPropertyName(result);
}

} // namespace Zepra::WebCore
