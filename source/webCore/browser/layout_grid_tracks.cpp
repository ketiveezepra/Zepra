// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * layout_grid_tracks.cpp - The grid track sizing algorithm (see
 * layout_grid_tracks.h). Section numbers are CSS Grid 2's.
 */

#include "layout_grid_tracks.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace ZepraBrowser {

namespace {

constexpr float kInfinity = std::numeric_limits<float>::infinity();
constexpr float kEpsilon = 0.01f;

using Min = GridTrack::Min;
using Max = GridTrack::Max;
using Constraint = GridSpace::Constraint;

class TrackSizer {
public:
    TrackSizer(const std::vector<GridTrack>& tracks, const std::vector<GridContribution>& items, const GridSpace& space)
        : tracks_(tracks), items_(items), space_(space), base_(tracks.size(), 0), limit_(tracks.size(), 0),
          growable_(tracks.size(), false), planned_(tracks.size(), 0), touched_(tracks.size(), false) {}

    std::vector<float> run() {
        initialize();
        resolveIntrinsic();
        maximize();
        expandFlexible();
        stretchAuto();
        return base_;
    }

private:
    struct Range { size_t from, to; };

    Range rangeOf(const GridContribution& c) const {
        const size_t n = tracks_.size();
        const size_t from = std::min(n, static_cast<size_t>(std::max(0, c.start)));
        return {from, std::min(n, from + static_cast<size_t>(std::max(1, c.span)))};
    }
    bool isFlex(size_t i) const { return tracks_[i].max == Max::Flex; }
    bool intrinsicMin(size_t i) const { return tracks_[i].min != Min::Fixed; }
    bool intrinsicMax(size_t i) const { return tracks_[i].max != Max::Fixed && tracks_[i].max != Max::Flex; }
    bool spansFlex(const GridContribution& c) const {
        const Range r = rangeOf(c);
        for (size_t i = r.from; i < r.to; ++i)
            if (isFlex(i)) return true;
        return false;
    }
    float gapsIn(size_t from, size_t to) const {
        int open = 0;
        for (size_t i = from; i < to; ++i) open += !tracks_[i].collapsed;
        return space_.gap * static_cast<float>(std::max(0, open - 1));
    }
    float used() const {
        float sum = 0;
        for (float b : base_) sum += b;
        return sum;
    }

    // §12.4
    void initialize() {
        for (size_t i = 0; i < tracks_.size(); ++i) {
            const GridTrack& t = tracks_[i];
            if (t.collapsed) continue;
            base_[i] = t.min == Min::Fixed ? t.minPx : 0;
            limit_[i] = t.max == Max::Fixed ? std::max(t.maxPx, base_[i]) : kInfinity;
        }
    }

    // An item's minimum contribution (§12.5, §6.6)
    float minimumOf(const GridContribution& c) const {
        if (!c.automatic) return c.minimum;
        const Range r = rangeOf(c);
        bool spansAuto = false, flex = false, fixed = true;
        float room = gapsIn(r.from, r.to);
        for (size_t i = r.from; i < r.to; ++i) {
            spansAuto |= tracks_[i].min == Min::Auto;
            flex |= isFlex(i);
            if (tracks_[i].max == Max::Fixed) room += std::max(tracks_[i].maxPx, tracks_[i].minPx);
            else fixed = false;
        }
        if (!spansAuto || (flex && r.to - r.from > 1)) return c.empty;
        return fixed ? std::max(c.empty, std::min(c.minContent, room)) : c.minContent;
    }

    // Min- or max-content contribution, limited by the tracks' own fixed
    // maximums (what auto minimums take under a content constraint)
    float limited(const GridContribution& c, float size) const {
        const Range r = rangeOf(c);
        float room = gapsIn(r.from, r.to);
        for (size_t i = r.from; i < r.to; ++i) {
            if (tracks_[i].max != Max::Fixed && tracks_[i].max != Max::FitContent) return size;
            room += tracks_[i].maxPx;
        }
        return std::max(minimumOf(c), std::min(size, room));
    }

    // §12.5.1: shares `extra` between `affected`, first up to each track's
    // limit, then between `beyond` without one
    void distribute(const std::vector<size_t>& affected, const std::vector<size_t>& beyond, float extra, bool toLimits,
                    bool byFlex) {
        std::vector<float> increase(affected.size(), 0);
        auto room = [&](size_t k) {
            const size_t i = affected[k];
            if (toLimits) return std::isinf(limit_[i]) || growable_[i] ? kInfinity : 0.0f;
            return limit_[i] - base_[i] - increase[k];
        };
        float flexSum = 0;
        for (size_t i : affected) flexSum += byFlex ? tracks_[i].flex : 0;
        auto weight = [&](size_t i) { return byFlex && flexSum > 0 ? tracks_[i].flex : 1.0f; };
        for (size_t pass = 0; pass <= affected.size() && extra > kEpsilon; ++pass) {
            float weights = 0;
            for (size_t k = 0; k < affected.size(); ++k)
                if (room(k) > kEpsilon) weights += weight(affected[k]);
            if (weights <= 0) break;
            const float share = extra / weights;
            for (size_t k = 0; k < affected.size(); ++k) {
                const float left = room(k);
                if (left <= kEpsilon) continue;
                const float add = std::min(left, share * weight(affected[k]));
                increase[k] += add;
                extra -= add;
            }
        }
        if (extra > kEpsilon && !beyond.empty()) {
            const float share = extra / static_cast<float>(beyond.size());
            for (size_t k = 0; k < affected.size(); ++k)
                if (std::find(beyond.begin(), beyond.end(), affected[k]) != beyond.end()) increase[k] += share;
        }
        for (size_t k = 0; k < affected.size(); ++k)
            planned_[affected[k]] = std::max(planned_[affected[k]], increase[k]);
    }

    // One step of §12.5: grows the base sizes (or growth limits) of the
    // tracks `affects` picks until the group's items fit
    template <typename Affects, typename Beyond, typename Size>
    void grow(const std::vector<const GridContribution*>& group, bool limits, bool flexOnly, Affects affects,
              Beyond goesBeyond, Size size) {
        std::fill(planned_.begin(), planned_.end(), 0.0f);
        std::fill(touched_.begin(), touched_.end(), false);
        for (const GridContribution* c : group) {
            const Range r = rangeOf(*c);
            std::vector<size_t> affected, beyond;
            float have = gapsIn(r.from, r.to);
            for (size_t i = r.from; i < r.to; ++i) {
                have += limits && !std::isinf(limit_[i]) ? limit_[i] : base_[i];
                if (tracks_[i].collapsed || (flexOnly && !isFlex(i)) || !affects(i)) continue;
                affected.push_back(i);
                touched_[i] = true;
                if (goesBeyond(i)) beyond.push_back(i);
            }
            if (affected.empty()) continue;
            const float extra = size(*c) - have;
            if (extra > kEpsilon) distribute(affected, beyond.empty() ? affected : beyond, extra, limits, flexOnly);
        }
        for (size_t i = 0; i < tracks_.size(); ++i) {
            if (!touched_[i]) continue;
            if (!limits) {
                base_[i] += planned_[i];
            } else if (std::isinf(limit_[i])) {
                limit_[i] = base_[i] + planned_[i];
                growable_[i] = true;
            } else {
                limit_[i] += planned_[i];
            }
        }
    }

    void resolveGroup(const std::vector<const GridContribution*>& group, bool flexOnly) {
        if (group.empty()) return;
        const bool constrained = space_.constraint != Constraint::None;
        auto intrinsic = [&](size_t i) { return intrinsicMax(i); };
        auto maxContentMax = [&](size_t i) { return tracks_[i].max == Max::MaxContent || tracks_[i].max == Max::Auto; };

        // Intrinsic, content-based, then max-content minimums
        grow(group, false, flexOnly, [&](size_t i) { return intrinsicMin(i); }, intrinsic, [&](const GridContribution& c) {
            return constrained ? std::max(minimumOf(c), limited(c, c.minContent)) : minimumOf(c);
        });
        grow(group, false, flexOnly,
             [&](size_t i) { return tracks_[i].min == Min::MinContent || tracks_[i].min == Min::MaxContent; }, intrinsic,
             [&](const GridContribution& c) { return c.minContent; });
        if (space_.constraint == Constraint::MaxContent)
            grow(group, false, flexOnly,
                 [&](size_t i) { return tracks_[i].min == Min::Auto || tracks_[i].min == Min::MaxContent; },
                 maxContentMax, [&](const GridContribution& c) { return limited(c, c.maxContent); });
        grow(group, false, flexOnly, [&](size_t i) { return tracks_[i].min == Min::MaxContent; }, maxContentMax,
             [&](const GridContribution& c) { return c.maxContent; });
        for (size_t i = 0; i < tracks_.size(); ++i) limit_[i] = std::max(limit_[i], base_[i]);
        if (flexOnly) return;

        // Intrinsic, then max-content maximums
        auto any = [](size_t) { return true; };
        grow(group, true, false, intrinsic, any, [&](const GridContribution& c) { return c.minContent; });
        clampFitContent();
        grow(group, true, false, [&](size_t i) { return maxContentMax(i) || tracks_[i].max == Max::FitContent; }, any,
             [&](const GridContribution& c) { return c.maxContent; });
        clampFitContent();
        std::fill(growable_.begin(), growable_.end(), false);
    }

    void clampFitContent() {
        for (size_t i = 0; i < tracks_.size(); ++i)
            if (tracks_[i].max == Max::FitContent && !std::isinf(limit_[i]))
                limit_[i] = std::max(base_[i], std::min(limit_[i], tracks_[i].maxPx));
    }

    // §12.5: items in one track, then spanning ones by span, then those
    // that span flexible tracks
    void resolveIntrinsic() {
        std::vector<const GridContribution*> order, flexible, group;
        for (const GridContribution& c : items_) {
            const Range r = rangeOf(c);
            if (r.from >= r.to) continue;
            (r.to - r.from > 1 && spansFlex(c) ? flexible : order).push_back(&c);
        }
        auto span = [&](const GridContribution* c) { const Range r = rangeOf(*c); return r.to - r.from; };
        std::stable_sort(order.begin(), order.end(),
                         [&](const GridContribution* a, const GridContribution* b) { return span(a) < span(b); });
        for (size_t k = 0; k < order.size();) {
            group.clear();
            const size_t size = span(order[k]);
            for (; k < order.size() && span(order[k]) == size; ++k) group.push_back(order[k]);
            resolveGroup(group, false);
        }
        resolveGroup(flexible, true);
        for (size_t i = 0; i < tracks_.size(); ++i)
            if (std::isinf(limit_[i])) limit_[i] = base_[i];
    }

    // §12.6
    void maximize() {
        if (space_.constraint == Constraint::MinContent) return;
        float available = space_.available;
        if (available < 0 || space_.constraint == Constraint::MaxContent) {
            // Indefinite space: every track reaches its limit, unless the
            // grid then passes the container's maximum size, which is
            // shared out instead
            float total = gapsIn(0, tracks_.size());
            for (size_t i = 0; i < tracks_.size(); ++i) total += std::max(base_[i], limit_[i]);
            if (space_.constraint == Constraint::MaxContent || space_.maximum < 0 || total <= space_.maximum) {
                for (size_t i = 0; i < tracks_.size(); ++i) base_[i] = std::max(base_[i], limit_[i]);
                return;
            }
            available = space_.maximum;
        }
        float free = available - gapsIn(0, tracks_.size()) - used();
        for (size_t pass = 0; pass <= tracks_.size() && free > kEpsilon; ++pass) {
            std::vector<size_t> open;
            for (size_t i = 0; i < tracks_.size(); ++i)
                if (base_[i] < limit_[i] - kEpsilon) open.push_back(i);
            if (open.empty()) break;
            const float share = free / static_cast<float>(open.size());
            for (size_t i : open) {
                const float add = std::min(share, limit_[i] - base_[i]);
                base_[i] += add;
                free -= add;
            }
        }
    }

    // §12.7.1: the size of an fr when the tracks of a range fill `size`
    float frSize(Range r, float size) const {
        std::vector<bool> inflexible(tracks_.size(), false);
        for (size_t pass = 0; pass <= r.to - r.from; ++pass) {
            float leftover = size - gapsIn(r.from, r.to), factors = 0;
            for (size_t i = r.from; i < r.to; ++i) {
                if (isFlex(i) && !tracks_[i].collapsed && !inflexible[i]) factors += tracks_[i].flex;
                else leftover -= base_[i];
            }
            if (factors <= 0) return 0;
            const float fr = std::max(0.0f, leftover) / std::max(factors, 1.0f);
            bool restart = false;
            for (size_t i = r.from; i < r.to; ++i) {
                if (!isFlex(i) || tracks_[i].collapsed || inflexible[i] || fr * tracks_[i].flex >= base_[i]) continue;
                inflexible[i] = restart = true;
            }
            if (!restart) return fr;
        }
        return 0;
    }

    // §12.7
    void expandFlexible() {
        const Range all{0, tracks_.size()};
        bool any = false;
        for (size_t i = 0; i < tracks_.size(); ++i) any |= isFlex(i) && !tracks_[i].collapsed;
        if (!any || space_.constraint == Constraint::MinContent) return;
        float fr = 0;
        if (space_.available >= 0 && space_.constraint == Constraint::None) {
            fr = frSize(all, space_.available);
        } else {
            for (size_t i = 0; i < tracks_.size(); ++i)
                if (isFlex(i) && !tracks_[i].collapsed) fr = std::max(fr, base_[i] / std::max(1.0f, tracks_[i].flex));
            for (const GridContribution& c : items_)
                if (spansFlex(c)) fr = std::max(fr, frSize(rangeOf(c), c.maxContent));
            float total = gapsIn(0, tracks_.size());
            for (size_t i = 0; i < tracks_.size(); ++i)
                total += isFlex(i) && !tracks_[i].collapsed ? std::max(base_[i], fr * tracks_[i].flex) : base_[i];
            if (space_.maximum >= 0 && total > space_.maximum) {
                fr = frSize(all, space_.maximum);
                total = space_.maximum;
            }
            if (total < space_.minimum) fr = frSize(all, space_.minimum);
        }
        for (size_t i = 0; i < tracks_.size(); ++i)
            if (isFlex(i) && !tracks_[i].collapsed) base_[i] = std::max(base_[i], fr * tracks_[i].flex);
    }

    // §12.8
    void stretchAuto() {
        if (!space_.stretch || space_.constraint != Constraint::None) return;
        const float room = space_.available >= 0 ? space_.available : space_.minimum;
        const float free = room - gapsIn(0, tracks_.size()) - used();
        std::vector<size_t> open;
        for (size_t i = 0; i < tracks_.size(); ++i)
            if (tracks_[i].max == Max::Auto && !tracks_[i].collapsed) open.push_back(i);
        if (free <= kEpsilon || open.empty()) return;
        for (size_t i : open) base_[i] += free / static_cast<float>(open.size());
    }

    const std::vector<GridTrack>& tracks_;
    const std::vector<GridContribution>& items_;
    const GridSpace& space_;
    std::vector<float> base_, limit_;
    std::vector<bool> growable_;   // "infinitely growable" (§12.5)
    std::vector<float> planned_;
    std::vector<bool> touched_;
};

}  // namespace

std::vector<float> sizeGridTracks(const std::vector<GridTrack>& tracks, const std::vector<GridContribution>& items,
                                  const GridSpace& space) {
    return TrackSizer(tracks, items, space).run();
}

}  // namespace ZepraBrowser
