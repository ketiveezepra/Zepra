// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

/**
 * @file attribute_list.hpp
 * @brief An element's attributes, in the order they were added
 *
 * Pages see this order in outerHTML, element.attributes and
 * getAttributeNames(). Changing a value keeps the attribute's place;
 * removing it and adding it again puts it last, as the DOM standard says.
 *
 * Elements have a handful of attributes, so a lookup walks the list. A list
 * longer than kIndexFrom also keeps an index by name: without it, a page
 * with a hundred thousand attributes on one tag would take minutes to parse.
 */

#include <cstddef>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Zepra::WebCore {

class AttributeList {
public:
    using value_type = std::pair<std::string, std::string>;   // name, value
    using iterator = std::vector<value_type>::iterator;
    using const_iterator = std::vector<value_type>::const_iterator;

    static constexpr std::size_t kIndexFrom = 32;

    AttributeList() = default;
    AttributeList(const AttributeList& other) : items_(other.items_) { rebuildIndex(); }
    AttributeList(AttributeList&&) noexcept = default;
    AttributeList& operator=(AttributeList other) noexcept {
        items_.swap(other.items_);
        index_.swap(other.index_);
        return *this;
    }

    const_iterator begin() const { return items_.begin(); }
    const_iterator end() const { return items_.end(); }
    iterator end() { return items_.end(); }
    std::size_t size() const { return items_.size(); }
    bool empty() const { return items_.empty(); }

    /// Change an attribute through the iterator's value only, never its name.
    /// Adding or removing any attribute invalidates iterators and references.
    iterator find(const std::string& name) { return items_.begin() + static_cast<std::ptrdiff_t>(position(name)); }
    const_iterator find(const std::string& name) const { return items_.begin() + static_cast<std::ptrdiff_t>(position(name)); }
    std::size_t count(const std::string& name) const { return position(name) < items_.size() ? 1 : 0; }

    /// The attribute's value; a new attribute goes last, with an empty value
    std::string& operator[](const std::string& name) {
        std::size_t at = position(name);
        if (at == items_.size()) {
            items_.emplace_back(name, std::string());
            if (index_) index_->emplace(name, at);
            else rebuildIndex();
        }
        return items_[at].second;
    }

    void erase(iterator it) {
        items_.erase(it);
        rebuildIndex();
    }

    /// Same attributes with the same values in the same order
    bool operator==(const AttributeList& other) const { return items_ == other.items_; }
    bool operator!=(const AttributeList& other) const { return !(*this == other); }

private:
    /// size() when there is no such attribute
    std::size_t position(const std::string& name) const {
        if (index_) {
            auto it = index_->find(name);
            return it != index_->end() ? it->second : items_.size();
        }
        std::size_t i = 0;
        while (i < items_.size() && items_[i].first != name) i++;
        return i;
    }

    void rebuildIndex() {
        if (items_.size() <= kIndexFrom) {
            index_.reset();
            return;
        }
        index_ = std::make_unique<std::unordered_map<std::string, std::size_t>>();
        index_->reserve(items_.size());
        for (std::size_t i = 0; i < items_.size(); i++) index_->emplace(items_[i].first, i);
    }

    std::vector<value_type> items_;
    std::unique_ptr<std::unordered_map<std::string, std::size_t>> index_;   // only in long lists
};

}  // namespace Zepra::WebCore
