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

namespace ZepraBrowser {

/// Updates the media environment; when a query of the page now matches
/// differently the DOM version is bumped and the next frame restyles
void updatePageMediaEnvironment(double viewportWidth, double viewportHeight, double devicePixelRatio,
                                double screenWidth, double screenHeight);

}  // namespace ZepraBrowser
