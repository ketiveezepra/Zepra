// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file media_query.hpp
 * @brief Media queries (Media Queries Level 4/5): parsing a media query list
 *        such as "screen and (min-width: 600px), print" and matching it
 *        against the page's viewport.
 *
 * A style rule inside `@media` keeps the query lists around it; the cascade
 * matches the rule only while every one of them matches the current
 * MediaEnvironment. When the viewport changes so that some live query list
 * changes its result, setMediaEnvironment() reports it (and bumps
 * domMutationVersion(), so the browser restyles the page).
 *
 * @see https://drafts.csswg.org/mediaqueries-5/
 */

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace Zepra::WebCore {

class DOMElement;

/// What media queries are matched against (lengths in CSS pixels)
struct MediaEnvironment {
    enum class Pointer { None, Coarse, Fine };
    enum class Contrast { NoPreference, More, Less, Custom };
    enum class Gamut { SRGB, P3, Rec2020 };

    double width = 1280;    ///< viewport width
    double height = 800;    ///< viewport height
    double screenWidth = 0;   ///< device-width; 0 = the viewport's
    double screenHeight = 0;  ///< device-height; 0 = the viewport's
    double devicePixelRatio = 1;
    double fontSize = 16;   ///< the initial font size, for em/rem in queries
    std::string mediaType = "screen";  ///< "screen" or "print"
    bool prefersDark = false;
    bool prefersReducedMotion = false;
    bool prefersReducedTransparency = false;
    bool prefersReducedData = false;
    Contrast prefersContrast = Contrast::NoPreference;
    bool forcedColors = false;
    bool invertedColors = false;
    bool hover = true;      ///< the primary pointer can hover (a mouse)
    bool anyHover = true;
    Pointer pointer = Pointer::Fine;
    Pointer anyPointer = Pointer::Fine;
    bool scripting = true;
    std::string displayMode = "browser";
    Gamut colorGamut = Gamut::SRGB;
    bool highDynamicRange = false;

    double deviceWidth() const { return screenWidth > 0 ? screenWidth : width; }
    double deviceHeight() const { return screenHeight > 0 ? screenHeight : height; }

    bool operator==(const MediaEnvironment& o) const {
        return width == o.width && height == o.height && screenWidth == o.screenWidth &&
               screenHeight == o.screenHeight && devicePixelRatio == o.devicePixelRatio &&
               fontSize == o.fontSize && mediaType == o.mediaType && prefersDark == o.prefersDark &&
               prefersReducedMotion == o.prefersReducedMotion &&
               prefersReducedTransparency == o.prefersReducedTransparency &&
               prefersReducedData == o.prefersReducedData && prefersContrast == o.prefersContrast &&
               forcedColors == o.forcedColors && invertedColors == o.invertedColors && hover == o.hover &&
               anyHover == o.anyHover && pointer == o.pointer && anyPointer == o.anyPointer &&
               scripting == o.scripting && displayMode == o.displayMode && colorGamut == o.colorGamut &&
               highDynamicRange == o.highDynamicRange;
    }
    bool operator!=(const MediaEnvironment& o) const { return !(*this == o); }
};

/// The environment every query is matched against
const MediaEnvironment& mediaEnvironment();

/// Changes the environment. Returns true when some live MediaQueryList now
/// matches differently; then it also calls noteDomMutation() so styles are
/// recomputed. Unchanged values do nothing.
bool setMediaEnvironment(const MediaEnvironment& env);

/// Bumped each time setMediaEnvironment() changes some list's result
uint64_t mediaMatchVersion();

/// Notes that a style used a viewport unit (vw, vh, vmin, vmax): from then
/// on a change of the viewport's size also restyles (noteDomMutation())
void noteViewportUnitUse();

/**
 * @brief A parsed media query list. An empty list matches everything; a
 *        query that cannot be parsed matches nothing ("not all"), as the
 *        spec asks, without affecting the other queries of the list.
 */
class MediaQueryList {
public:
    struct Node;  // a parsed query or condition (media_query.cpp)

    static std::shared_ptr<MediaQueryList> parse(const std::string& text);
    /// Forgets the lists that are gone (a closed page's); returns how many live
    static size_t dropExpired();
    ~MediaQueryList();

    bool matches(const MediaEnvironment& env) const;
    bool matches() const { return matches(mediaEnvironment()); }

    /// The list serialized as CSSOM does for MediaList.mediaText (normalized
    /// whitespace and lowercase, the queries joined by ", ")
    const std::string& mediaText() const { return text_; }

private:
    MediaQueryList() = default;
    std::string text_;
    std::vector<std::shared_ptr<const Node>> queries_;  // null = "not all"
};

/**
 * @brief The width an image takes, from an `<img sizes>` / `<source sizes>`
 *        value such as "(max-width: 600px) 100vw, 50vw" (HTML §4.8.4.2.2):
 *        the length of the first entry whose condition matches. Returns a
 *        negative value when no entry is valid (the caller uses 100vw).
 */
double evaluateSourceSizes(const std::string& sizes, const MediaEnvironment& env);
inline double evaluateSourceSizes(const std::string& sizes) { return evaluateSourceSizes(sizes, mediaEnvironment()); }

/**
 * @brief The prelude of an `@container` rule (CSS Conditional 5 §2): an
 *        optional container name and a condition on the container's size
 *        (width, height, inline-size, block-size, aspect-ratio,
 *        orientation). style() and scroll-state() queries are unknown.
 *
 * A rule inside `@container` applies to an element while the condition holds
 * for its nearest ancestor size container (with that name) — one the layout
 * reported through reportContainer().
 */
class ContainerQuery {
public:
    /// Null when the prelude cannot be parsed (the block's rules never apply)
    static std::shared_ptr<ContainerQuery> parse(const std::string& prelude);
    ~ContainerQuery();

    const std::string& name() const { return name_; }
    const std::string& conditionText() const { return text_; }
    bool matches(const DOMElement* element) const;

private:
    ContainerQuery() = default;
    std::string name_, text_;
    std::shared_ptr<const MediaQueryList::Node> condition_;
    bool needsWidth_ = false, needsHeight_ = false;
};

/// True when every query matches for the element (an empty vector matches;
/// a null entry, an unparsable prelude, never does)
bool allContainersMatch(const std::vector<std::shared_ptr<const ContainerQuery>>& queries, const DOMElement* element);

/// Whether a style sheet had an `@container` rule (the layout reports
/// containers only then)
bool containerQueriesUsed();

/// A container query unit (cqw, cqi, ...) was read: from then on the layout
/// reports containers, and styles are resolved against them
void noteContainerUnitUse();
bool containerUnitsUsed();
/// The content width and height the units of `element` mean: of its nearest
/// ancestor container with that axis, -1 without one
void containerSizeFor(const DOMElement* element, float& width, float& height);

/// After each layout the browser reports every size container (an element
/// whose container-type is size or inline-size) with its content box, between
/// beginContainerReport() and endContainerReport(). The latter returns true
/// when the sizes differ from the last report: the styles must be computed
/// again (it calls noteDomMutation()). A few changes in a row at most, so a
/// query that resizes its own container settles.
void beginContainerReport();
void reportContainer(const DOMElement* element, const std::string& containerType, const std::string& containerName,
                     double contentWidth, double contentHeight);
bool endContainerReport();
/// Forgets every container (a new page)
void clearContainers();

/**
 * @brief The media environment and the size containers of a page that is not
 *        the current one: the page of a frame while its parent's is handled,
 *        or the other way round. swap() exchanges them with the current ones;
 *        it changes no style and reports nothing.
 */
class PageMediaState {
public:
    /// Starts with the current environment and no containers
    PageMediaState();
    ~PageMediaState();
    PageMediaState(const PageMediaState&) = delete;
    PageMediaState& operator=(const PageMediaState&) = delete;
    void swap();

private:
    struct State;
    std::unique_ptr<State> state_;
};

/// True when every list matches (an empty vector matches)
bool allMediaMatch(const std::vector<std::shared_ptr<const MediaQueryList>>& lists);

}  // namespace Zepra::WebCore
