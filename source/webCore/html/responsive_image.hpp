// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file responsive_image.hpp
 * @brief Which URL an <img> shows: the first matching <source> of its
 *        <picture> (media, type), then a candidate of srcset chosen for the
 *        image's width (sizes) and the device pixel ratio, else src
 *        (HTML §4.8.4.3 "select an image source").
 */

#pragma once

#include "css/media_query.hpp"

#include <string>
#include <vector>

namespace Zepra::WebCore {

class DOMElement;

/// An image candidate of a srcset attribute
struct ImageCandidate {
    std::string url;
    double width = 0;    ///< the "w" descriptor; 0 when none
    double density = 0;  ///< the "x" descriptor; 0 when none
};

/// Parses a srcset attribute (HTML §4.8.4.3.10); URLs may contain commas
/// (data: URLs), invalid candidates are dropped
std::vector<ImageCandidate> parseSrcset(const std::string& srcset);

/// The candidate for a pixel ratio: with "w" descriptors each candidate's
/// density is its width over `sourceSize` (CSS px); the smallest density at
/// or above `devicePixelRatio`, else the largest. Empty when none.
std::string chooseImageCandidate(const std::vector<ImageCandidate>& candidates, double sourceSize,
                                 double devicePixelRatio);

/// Whether a <source type> is an image format the browser decodes
bool imageTypeSupported(const std::string& mimeType);

/// The URL (as written, unresolved) the <img> element shows; empty for none
std::string selectImageSource(const DOMElement* img, const MediaEnvironment& env);
inline std::string selectImageSource(const DOMElement* img) { return selectImageSource(img, mediaEnvironment()); }

}  // namespace Zepra::WebCore
