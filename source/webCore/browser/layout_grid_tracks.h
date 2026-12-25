// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * layout_grid_tracks.h - The grid track sizing algorithm (CSS Grid 2 §12)
 */

#pragma once

#include <vector>

namespace ZepraBrowser {

/// A track's sizing functions with percentages already resolved (against an
/// indefinite size they are auto, CSS Grid §7.2.1)
struct GridTrack {
    enum class Min { Fixed, Auto, MinContent, MaxContent };
    enum class Max { Fixed, Flex, Auto, MinContent, MaxContent, FitContent };
    Min min = Min::Auto;
    Max max = Max::Auto;
    float minPx = 0;       ///< for Min::Fixed
    float maxPx = 0;       ///< for Max::Fixed, and fit-content()'s limit
    float flex = 0;        ///< for Max::Flex
    bool collapsed = false;  ///< an empty auto-fit track: no size, no gap
};

/// What an item adds to the tracks it spans on one axis (outer sizes)
struct GridContribution {
    int start = 0, span = 1;
    float minContent = 0, maxContent = 0;
    /// Its minimum contribution (§12.5): its own when `automatic` is false,
    /// else the content-based automatic minimum size, or `empty` (its edges
    /// alone) where that does not apply (§6.6)
    float minimum = 0;
    bool automatic = true;
    float empty = 0;
};

/// The space the tracks are sized for
struct GridSpace {
    enum class Constraint { None, MinContent, MaxContent };
    float available = -1;   ///< the container's content size; < 0: indefinite
    float minimum = 0;      ///< its min-width/-height, used when indefinite
    float maximum = -1;     ///< its max-width/-height (< 0: none), used when indefinite
    float gap = 0;
    bool stretch = false;   ///< auto tracks share what is left (content alignment normal or stretch)
    Constraint constraint = Constraint::None;
};

std::vector<float> sizeGridTracks(const std::vector<GridTrack>& tracks, const std::vector<GridContribution>& items,
                                  const GridSpace& space);

}  // namespace ZepraBrowser
