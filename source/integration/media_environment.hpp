// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file media_environment.hpp
 * @brief What the page's media queries see from the browser window and the
 *        desktop: viewport and screen size, device pixel ratio, and the user's
 *        color scheme, reduced motion and contrast preferences.
 *
 * The preferences follow the desktop (GNOME's settings, polled in the
 * background) unless an environment variable fixes them:
 *   ZEPRA_COLOR_SCHEME=light|dark, ZEPRA_REDUCED_MOTION=0|1,
 *   ZEPRA_CONTRAST=no-preference|more|less, ZEPRA_FORCED_COLORS=0|1.
 */

#pragma once

#include <functional>

namespace Zepra::WebCore {
class DOMElement;
class CSSComputedStyle;
}

namespace ZepraBrowser {

struct LayoutBox;

/// Updates the media environment; when a query of the page now matches
/// differently the DOM version is bumped and the next frame restyles.
/// `scripting`: the page's scripts run (not in a frame sandboxed without allow-scripts)
void updatePageMediaEnvironment(double viewportWidth, double viewportHeight, double devicePixelRatio,
                                double screenWidth, double screenHeight, bool scripting = true);

/// After a layout: reports the page's size containers (container-type size
/// or inline-size) and their content boxes to container queries. When their
/// sizes changed since the last report the DOM version is bumped, so the next
/// frame restyles. Does nothing on pages without @container rules.
void reportPageContainers(const LayoutBox& root,
                          const std::function<const Zepra::WebCore::CSSComputedStyle*(Zepra::WebCore::DOMElement*)>& styleOf);

}  // namespace ZepraBrowser
