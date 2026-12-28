// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file font_axes.hpp
 * @brief What a style asks of a variable font besides weight, slope and size
 *        (font-stretch, font-optical-sizing, font-variation-settings).
 */

#pragma once

#include <string>
#include <utility>
#include <vector>

namespace Zepra::Fonts {

struct FontAxes {
    float stretch = 100;         ///< font-stretch, a percentage
    bool opticalSizing = true;   ///< font-optical-sizing: auto
    /// font-variation-settings: axis tags (four letters) and values, by tag
    std::vector<std::pair<std::string, float>> settings;
    std::string key;             ///< all of it as text, for caches of fonts

    void updateKey() {
        key = std::to_string(stretch) + (opticalSizing ? "o" : "n");
        for (const auto& [tag, value] : settings) key += tag + std::to_string(value);
    }
};

} // namespace Zepra::Fonts
