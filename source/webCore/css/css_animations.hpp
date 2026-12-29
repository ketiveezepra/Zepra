// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file css_animations.hpp
 * @brief CSS Animations 1 and CSS Transitions 1 over time.
 *
 * The controller follows the computed styles of a document: after a restyle
 * (update) it starts, keeps or cancels each element's CSS animations (by
 * animation-name) and starts transitions where a transitionable property's
 * value changed; on each frame (tick) it samples them and writes the values
 * into the element's cssAnimationStyle(), which the cascade applies in the
 * animations origin (setCssAnimationsDriven(true)). A change of opacity or
 * transform only is a paint-only change; anything else restyles the page.
 * The events to dispatch (animationstart, animationiteration, animationend,
 * transitionrun, transitionstart, transitionend) are collected for the
 * browser to fire.
 *
 * Interpolation is per value: colors channel by channel, values of the same
 * shape (the same text around the numbers: lengths, transform lists with
 * the same functions) number by number, `none` transforms as the identity
 * of the other side's functions; other values flip at the midpoint.
 */

#pragma once

#include <deque>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace Zepra::WebCore {

class DOMDocument;
class DOMElement;
class DOMNode;
class StyleResolver;
struct CSSComputedStyle;

/// A CSS <easing-function>: the eased progress at `t` in [0, 1]. An unknown
/// function is linear. `before` is the before flag for steps() (§2.3).
double cssEasing(const std::string& function, double t, bool before = false);

/// The value between `from` and `to` at `t` (0: from, 1: to; t may lie
/// outside [0, 1] for overshooting easings), for property `property`
std::string interpolateCssValue(const std::string& property, const std::string& from, const std::string& to, double t);

/// A time ("0.3s", "200ms") in milliseconds; 0 for anything else
double cssTimeMs(const std::string& token);

struct CSSAnimationEvent {
    DOMElement* target = nullptr;
    std::string type;          // animationstart, ..., transitionend
    std::string name;          // animationName or propertyName
    double elapsedSeconds = 0;
};

/// One CSS animation or transition as scripts see it (CSS Animations 2 §2,
/// CSS Transitions 2 §2: CSSAnimation and CSSTransition objects)
struct CSSAnimationInfo {
    uint64_t id = 0;                 // the same as long as it lives
    DOMElement* element = nullptr;
    bool transition = false;
    std::string name;                // the @keyframes name, or the property
    double currentMs = 0, rate = 1;  // its current time, delay included
    bool paused = false;
    bool ended = false;              // at its end (an animation that is still there then may fill)
    double durationMs = 0, delayMs = 0, iterations = 1;
    std::string direction = "normal", fill = "none", easing = "ease";
    struct Keyframe {
        double offset;
        std::string easing;
        std::map<std::string, std::string> values;
    };
    std::vector<Keyframe> keyframes;
};

class CSSAnimationController {
public:
    /// The document followed (null before the first update)
    const DOMDocument* document() const { return document_; }
    /// The animations and transitions with an effect on `root` (with
    /// `subtree`: and on its descendants) at `nowMs`, in composite order:
    /// transitions, then animations, each by element in tree order
    std::vector<CSSAnimationInfo> animations(const DOMNode* root, bool subtree, double nowMs);
    /// Reads one again, without its keyframes; false when it is gone
    bool read(uint64_t id, double nowMs, CSSAnimationInfo& out) const;
    /// Whether one that is gone ran to its end (it was cancelled otherwise)
    bool finished(uint64_t id) const { return finished_.count(id) > 0; }
    /// What an Animation object's methods do to it. Pause and Play hold
    /// until the page's animation-play-state changes; Seek takes the current
    /// time, Rate the playback rate. Nothing happens to one that is gone.
    enum class Control { Play, Pause, Cancel, Finish, Seek, Rate };
    void control(uint64_t id, Control what, double value, double nowMs);

    /// Follows the document's new styles at time `nowMs`: every element of
    /// `document` (light and shadow trees, not under display: none). Its
    /// cached computed styles are read from `resolver`. Records of elements
    /// no longer there are dropped. Returns whether anything runs.
    bool update(DOMDocument* document, StyleResolver& resolver, double nowMs);
    /// The same for some elements only (a paint-only style change); ones
    /// not connected to `document` are skipped
    bool updateElements(DOMDocument* document, const std::vector<DOMElement*>& elements, StyleResolver& resolver,
                        double nowMs);
    /// Samples every animation and transition at `nowMs` into the elements'
    /// cssAnimationStyle(), queueing their events
    void tick(double nowMs);
    /// The events queued since the last call, in order
    std::vector<CSSAnimationEvent> takeEvents();
    /// One at a time, so that a target destroyed by an earlier event's
    /// listener is never handed out; false when none is queued
    bool nextEvent(CSSAnimationEvent& event);
    size_t queuedEvents() const { return events_.size(); }
    /// Anything to sample on the next frame
    bool active() const;
    /// Forgets every element (a new document); touches none of them
    void clear();
    /// Forgets one element (it is being destroyed)
    void forget(const DOMElement* element) {
        if (states_.empty()) return;
        states_.erase(const_cast<DOMElement*>(element));
        std::erase_if(events_, [element](const CSSAnimationEvent& e) { return e.target == element; });
    }

private:
    struct Keyframe {
        double offset;
        std::map<std::string, std::string> values;
        std::string easing;  // animation-timing-function inside the keyframe ("" = the animation's)
    };
    /// The time of an animation or transition: `startMs` is when its current
    /// time was 0, at the rate it has now
    struct Clock {
        uint64_t id = 0;
        double rate = 1;
        bool paused = false;
        double pausedAtMs = 0;
        double startMs = 0;
        double stillMs = 0;          // its current time at rate 0
        double currentMs(double nowMs) const {
            return rate == 0 ? stillMs : ((paused ? pausedAtMs : nowMs) - startMs) * rate;
        }
        void seek(double toMs, double nowMs) {
            stillMs = toMs;
            if (rate != 0) startMs = (paused ? pausedAtMs : nowMs) - toMs / rate;
        }
    };
    struct Animation : Clock {
        std::string name;
        double durationMs = 0, delayMs = 0, iterations = 1;
        std::string direction = "normal", fill = "none", easing = "ease";
        bool stylePaused = false;    // animation-play-state, last seen
        bool cancelled = false;      // by a script: stays without effect until it is no longer named
        int phase = -1;          // last reported: -1 none, 0 before, 1 active, 2 after
        long iteration = 0;      // last reported current iteration
        std::vector<Keyframe> keyframes;  // with the implicit 0% and 100% filled in
    };
    struct Transition : Clock {
        std::string property, from, to, easing;
        double durationMs = 0, delayMs = 0;
        bool started = false;    // transitionstart sent
    };
    struct ElementState {
        std::string animationKey;              // the animation-* values last seen
        std::vector<Animation> animations;
        /// The computed style at the last update, and the same without the
        /// animated values (the same object when there were none)
        std::shared_ptr<const CSSComputedStyle> style, baseStyle;
        /// The values of baseStyle; empty when they were not needed yet
        std::map<std::string, std::string> baseValues;
        std::vector<Transition> transitions;
        std::map<std::string, std::string> applied;     // what cssAnimationStyle() holds
        bool seen = false;
    };

    void updateElement(DOMElement* element, const std::shared_ptr<const CSSComputedStyle>& shared,
                       const CSSComputedStyle* parentStyle, StyleResolver& resolver, double nowMs);
    /// `base` gives the element's own values, asked for only when a keyframe
    /// needs one; `variables`: its custom properties, for var() in the keyframes
    std::vector<Keyframe> keyframesFor(const std::string& name,
                                       const std::function<const std::map<std::string, std::string>&()>& base,
                                       const std::map<std::string, std::string>* variables,
                                       StyleResolver& resolver) const;
    void sample(DOMElement* element, ElementState& state, double nowMs);
    static CSSAnimationInfo infoOf(DOMElement* element, const Animation& a, double nowMs, bool keyframes);
    static CSSAnimationInfo infoOf(DOMElement* element, const Transition& t, double nowMs, bool keyframes);

    std::unordered_map<DOMElement*, ElementState> states_;
    std::deque<CSSAnimationEvent> events_;
    uint64_t lastId_ = 0;
    std::set<uint64_t> given_, finished_;   // transitions scripts know of; those that ran to their end
    const DOMDocument* document_ = nullptr;
};

}  // namespace Zepra::WebCore
