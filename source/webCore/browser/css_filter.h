// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file css_filter.h
 * @brief The `filter` property (Filter Effects 1 §5): parsing a filter
 *        function list and applying it to a layer on the CPU.
 *
 * A filtered box is painted into a layer of its own, the functions are
 * applied to that layer in order, and the result is drawn in the box's
 * place. The painter has no off-screen layers: the layer is recovered from
 * the box painted twice, over black and over white (layerFromBlackAndWhite).
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ZepraBrowser {

struct FilterOp {
    enum class Kind : uint8_t {
        Blur, Brightness, Contrast, Grayscale, HueRotate, Invert, Opacity, Saturate, Sepia, DropShadow,
        /// Not a filter function: the layer shows through a mask's alpha
        /// (mask-image with gradients, CSS Masking 1 §6)
        Mask,
        /// Not a filter function: mix-blend-mode, last in the list. The layer
        /// is mixed with what it is drawn over by blendMode.
        Blend
    };
    Kind kind = Kind::Blur;
    /// blur: the Gaussian's standard deviation, CSS px; hue-rotate: degrees;
    /// drop-shadow: its standard deviation too (its third length, unlike
    /// box-shadow's, is that: Filter Effects 1 §5.1);
    /// the others: the amount as a number (1 is 100%)
    float amount = 0;
    float offsetX = 0, offsetY = 0;         ///< drop-shadow, CSS px
    uint8_t r = 0, g = 0, b = 0, a = 255;   ///< drop-shadow colour
    /// Mask: the alpha of the mask image over the box, maskPixelWidth x
    /// maskPixelHeight values, top row first. The box is maskWidth x
    /// maskHeight CSS px with its top-left at (offsetX, offsetY) in the
    /// layer; outside it nothing shows.
    std::shared_ptr<const std::vector<uint8_t>> mask;
    int maskPixelWidth = 0, maskPixelHeight = 0;
    float maskWidth = 0, maskHeight = 0;
    uint8_t blendMode = 0;   ///< Blend: a BlendMode (blend_modes.h)
};

/**
 * Parses a `filter` (or `backdrop-filter`) value: "none", or a list of
 * blur(), brightness(), contrast(), drop-shadow(), grayscale(),
 * hue-rotate(), invert(), opacity(), saturate() and sepia(), separated by
 * white space (empty items, as a var() with an empty fallback leaves, are
 * skipped). Amounts are numbers or percentages, lengths take any unit and
 * the math functions; em is `fontSize` px. A drop-shadow without a colour
 * takes `currentColor` (0xRRGGBB).
 *
 * False for a value that is not valid (an unknown function, a negative
 * amount, url() references to SVG filters, which are not supported): the
 * box then paints unfiltered. "none" and an empty value give no functions.
 */
bool parseFilterList(const std::string& value, float fontSize, uint32_t currentColor, std::vector<FilterOp>& out);

/// How far, in CSS px, the filtered result can reach outside the bounds of
/// what was filtered (three deviations of each blur, a shadow's offset)
float filterOutset(const std::vector<FilterOp>& ops);

/**
 * The layer a box paints, recovered from the same paint over an opaque
 * black and an opaque white backdrop (`pixels` RGB triples each): over
 * black a pixel is colour x alpha, over white colour x alpha + (1 - alpha).
 * `premultiplied` gets `pixels` RGBA quadruples in 0..1, premultiplied.
 */
void layerFromBlackAndWhite(const uint8_t* onBlack, const uint8_t* onWhite, size_t pixels,
                            std::vector<float>& premultiplied);

/// A Gaussian blur of deviation `sigma` pixels over a premultiplied RGBA
/// layer (rows top to bottom); the edge pixels extend outwards
void blurLayer(std::vector<float>& premultiplied, int width, int height, float sigma);

/// Applies the functions in order to a premultiplied RGBA layer. `scale` is
/// the number of layer pixels in a CSS px (lengths are multiplied by it).
void applyFilters(std::vector<float>& premultiplied, int width, int height, const std::vector<FilterOp>& ops,
                  float scale);

/// The layer over an opaque backdrop (`pixels` RGB triples): `rgba` gets
/// `pixels` opaque RGBA quadruples. `blendMode` (blend_modes.h) mixes the
/// layer's colours with the backdrop's first; 0 is normal.
void compositeLayerOver(const std::vector<float>& premultiplied, const uint8_t* backdropRgb, size_t pixels,
                        std::vector<uint8_t>& rgba, uint8_t blendMode = 0);

} // namespace ZepraBrowser
