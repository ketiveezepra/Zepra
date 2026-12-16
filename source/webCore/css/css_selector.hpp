// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file css_selector.hpp
 * @brief Selector specificity (Selectors 4 §17). Parsing is in
 *        selector_parser.hpp, matching in selector_matcher.cpp.
 */

#pragma once

#include <tuple>

namespace Zepra::WebCore {

class Selector {
public:
    struct Specificity {
        int a = 0;  // ID selectors
        int b = 0;  // Class, attribute, pseudo-class
        int c = 0;  // Type, pseudo-element

        bool operator<(const Specificity& o) const { return std::tie(a, b, c) < std::tie(o.a, o.b, o.c); }
        bool operator>(const Specificity& o) const { return o < *this; }
        bool operator==(const Specificity& o) const { return a == o.a && b == o.b && c == o.c; }
    };
};

} // namespace Zepra::WebCore
