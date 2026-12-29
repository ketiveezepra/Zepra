// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * layout_engine.h - CSS Layout Engine for ZepraBrowser
 * 
 * Implements Block Formatting Context (BFC) algorithm for laying out
 * HTML elements according to CSS box model rules.
 */

#pragma once

#include "list_marker.h"
#include "text_decoration.h"

#include <functional>
#include <memory>
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>
#include <list>
#include <memory>
#include <cstdint>

namespace Zepra::WebCore { class DOMDocument; class DOMElement; class DOMNode; struct GridTracks; }
namespace Zepra::Fonts { struct FontAxes; }

namespace ZepraBrowser {

// =============================================================================
// LAYOUT TYPES
// =============================================================================

enum class LayoutType {
    Block,       // Block-level element (div, p, h1, etc.)
    Inline,      // Inline element (span, a, etc.)
    InlineBlock, // Inline-block element
    Flex,        // Flexbox container
    FlexItem,    // Child of flexbox container
    Grid,        // CSS Grid container (display: grid / inline-grid)
    None,        // display: none
    Text,        // Text node
    // CSS 2.1 §17 table boxes; LayoutBox children follow the table model
    // (Table > RowGroup/Row/Caption, RowGroup > Row, Row > Cell), with
    // anonymous boxes filling the gaps (§17.2.1)
    Table,
    TableRowGroup,
    TableRow,
    TableCell,
    TableCaption
};

// =============================================================================
// LAYOUT LENGTH — Deferred CSS dimension resolution
// =============================================================================

/// The px of a percentage expression interned by the CSS parser
/// (CSSLength::math: "min(100%, 600px)") against its base
float deferredLength(int math, float percentBase);

struct LayoutLength {
    enum class Unit { None, Px, Percent, Em, Rem, Vw, Vh, Auto, MinContent, MaxContent, FitContent, Stretch };

    float value = 0;
    Unit unit = Unit::None;
    float offset = 0;   // px added to a percentage: calc(100% - 20px)
    int math = 0;       // a deferred min()/max()/clamp() added to it (0: none)

    /// A sizing keyword (min-content, ...); usedWidth() resolves them. They
    /// count as auto for code that only handles lengths.
    bool isKeyword() const {
        return unit == Unit::MinContent || unit == Unit::MaxContent || unit == Unit::FitContent || unit == Unit::Stretch;
    }
    bool isAuto() const { return unit == Unit::Auto || isKeyword(); }
    bool isPercent() const { return unit == Unit::Percent; }
    bool isSet() const { return unit != Unit::None; }

    float resolve(float containerSize, float fontSize, float vpW, float vpH) const {
        switch (unit) {
            case Unit::Px:      return value;
            case Unit::Percent: {
                float v = value / 100.0f * containerSize + offset;
                return math ? v + deferredLength(math, containerSize) : v;
            }
            case Unit::Em:      return value * fontSize;
            case Unit::Rem:     return value * 16.0f;
            case Unit::Vw:      return value / 100.0f * vpW;
            case Unit::Vh:      return value / 100.0f * vpH;
            default:            return 0;
        }
    }

    static LayoutLength none()    { return {0, Unit::None}; }
    static LayoutLength px(float v) { return {v, Unit::Px}; }
    static LayoutLength pct(float v) { return {v, Unit::Percent}; }
    static LayoutLength autoVal() { return {0, Unit::Auto}; }
};

/// vertical-align of inline-level boxes (CSS 2.1 §10.8.1)
enum class InlineAlign : uint8_t { Baseline, Sub, Super, TextTop, TextBottom, Middle, Top, Bottom, Length };

// =============================================================================
// LAYOUT BOX
// =============================================================================

/**
 * @brief Represents a box in the layout tree with position and dimensions
 * 
 * Each LayoutBox corresponds to a DOM element and contains:
 * - Position (x, y relative to parent)
 * - Dimensions (width, height)
 * - Box model properties (margin, padding, border)
 * - Style properties for rendering
 * - Children in document order
 */
struct LayoutBox {
    // Position and dimensions
    float x = 0;
    float y = 0;
    float width = 0;
    float height = 0;
    
    // Cached screen position (calculated during paint)
    mutable float screenX = 0;
    mutable float screenY = 0;

    // DOM element this box was generated for (hit-testing for :hover/:active)
    Zepra::WebCore::DOMElement* domElement = nullptr;
    
    // Box model
    float marginTop = 0, marginRight = 0, marginBottom = 0, marginLeft = 0;
    float paddingTop = 0, paddingRight = 0, paddingBottom = 0, paddingLeft = 0;
    float borderTop = 0, borderRight = 0, borderBottom = 0, borderLeft = 0;

    /// Padding and margins that need the containing block: percentages
    /// (of its width, on every side, CSS 2.1 §8.3/§8.4) and viewport units.
    /// Indexed top, right, bottom, left; unset for plain lengths. Layout
    /// writes the resolved values into the padding and margin fields above.
    LayoutLength cssPadding[4];
    LayoutLength cssMargin[4];

    // Box sizing context
    int boxSizing = 0; // 0=ContentBox, 1=BorderBox
    
    // Margin auto flags (for centering)
    bool marginLeftAuto = false;
    bool marginRightAuto = false;
    bool marginTopAuto = false;
    bool marginBottomAuto = false;
    
    // Raw CSS dimensions — resolved in layoutBlock() with correct containing width
    LayoutLength cssWidth;
    LayoutLength cssHeight;
    
    // Min/max dimension constraints
    LayoutLength cssMinWidth;
    LayoutLength cssMinHeight;
    LayoutLength cssMaxWidth;
    LayoutLength cssMaxHeight;
    
    /// aspect-ratio (width / height; 0: none), of the box boxSizing names
    float aspectRatio = 0;

    // Display type
    LayoutType type = LayoutType::Block;
    /// inline-flex, inline-grid and inline-table: laid out inside as `type`,
    /// placed on a line like an inline-block
    bool inlineLevel = false;
    bool rtl = false;                ///< direction: rtl
    int flexDirection = 0; // 0=Row, 1=Column, 2=RowReverse, 3=ColumnReverse
    
    // Content (for text nodes)
    std::string text;
    /// Of a text node's run: the node. Only to be followed while the tree is
    /// up to date with the DOM (a script may have removed the node since).
    const Zepra::WebCore::DOMNode* textNode = nullptr;
    
    // Style properties for rendering
    uint32_t color = 0x000000;
    uint32_t bgColor = 0x00000000;
    uint8_t bgAlpha = 255;       // background-color alpha (rgba(), #rrggbbaa, transparent stops)
    uint32_t borderColor = 0x000000;
    bool borderVisible = true;   // false for a transparent border colour (it still takes space)
    uint8_t borderAlpha = 255;   // the border colour's alpha (rgba(), #rrggbbaa)
    int borderStyle = 2;         // Zepra::WebCore::BorderStyle of the painted sides: 2 solid, 3 dashed, 4 dotted, 5 double
    // Sides that are not all drawn alike (a spinner's border-top-color, a
    // CSS triangle): each side's own colour, alpha and style, in the order
    // top, right, bottom, left, used instead of the four above
    bool sidesDiffer = false;
    uint32_t sideColor[4] = {0, 0, 0, 0};
    uint8_t sideAlpha[4] = {0, 0, 0, 0};
    uint8_t sideStyle[4] = {2, 2, 2, 2};
    float fontSize = 16.0f;
    float lineHeight = 0;        // used line-height in px; 0 = normal
    // The font's ascent, descent and line gap in whole px (set from the
    // font-metrics callback when a layout starts); 0 ascent: not known, so
    // typical sans metrics stand in
    float fontAscent = 0;
    float fontDescent = 0;
    float fontLineGap = 0;
    // Collapsed white space at the start/end of a text run (or a white-space
    // only text node after this box): one space between it and its neighbour
    bool spaceBefore = false;
    bool spaceAfter = false;
    /// Height of one line of this box's text: its line-height, or for
    /// normal the font's ascent + descent + line gap (fontSize + 4 when the
    /// font isn't known)
    float lineBoxHeight() const {
        if (lineHeight > 0) return lineHeight;
        if (fontSize <= 0) return 0;
        return fontAscent > 0 ? fontAscent + fontDescent + fontLineGap : fontSize + 4;
    }
    /// How far the baseline sits below where fontSize under the line's top
    /// would put it. The glyphs' content area (ascent + descent) is centred
    /// in the line (CSS Inline 3 §5.2, half-leading on each side; the top
    /// half rounded down, as Blink does). Without the font's metrics:
    /// typical sans ones (ascent 0.93em, descent 0.24em) for a set
    /// line-height, and fontSize for normal.
    float halfLeadingShift() const {
        if (fontAscent > 0) {
            const float leading = lineBoxHeight() - fontAscent - fontDescent;
            return fontAscent + std::floor(leading / 2.0f) - fontSize;
        }
        return lineHeight > 0 ? lineHeight / 2.0f + 0.345f * fontSize - fontSize : 0.0f;
    }
    bool bold = false;
    bool italic = false;
    std::string fontFamily;      // CSS font-family list ("" = the system font)
    int fontWeight = 400;        // 100..900; bold is set too at 600 and above
    std::shared_ptr<const Zepra::Fonts::FontAxes> fontAxes;  // font-stretch, font-variation-settings, ...; null: initial
    float letterSpacing = 0;     // px added after each character (text runs)
    float wordSpacing = 0;       // px added to each space
    bool hasBgColor = false;
    bool bgFromStyle = false;    // bgColor/bgAlpha/hasBgColor are the style's background-color as is
                                 // (a paint-only background change may update them in place)
    
    // Outline (CSS UI 4 §5): drawn outside the border box, over the content
    float outlineWidth = 0;      // 0: none
    float outlineOffset = 0;
    uint32_t outlineColor = 0x000000;
    uint8_t outlineAlpha = 255;
    int outlineStyle = 2;        // as borderStyle

    // Border radius (uniform for now); a percentage radius is resolved
    // against the box's size when it is painted
    mutable float borderRadius = 0;
    float borderRadiusPercent = 0;
    // Corners that are not all alike (rounded-t-lg, a button group's ends):
    // the four radii as declared, top-left, top-right, bottom-right,
    // bottom-left (px, or a percentage of the box's width when that is
    // > 0), and the used ones once painted (CSS Backgrounds 3 §5.5).
    // borderRadius is then the largest used radius.
    // The vertical radii are the same (percentages: of the height) unless
    // cornerRadiusY >= 0 (border-radius: 50% / 20%).
    bool unevenRadii = false;
    float cornerRadius[4] = {0, 0, 0, 0};
    float cornerRadiusPercent[4] = {0, 0, 0, 0};
    float cornerRadiusY[4] = {-1, -1, -1, -1};
    float cornerRadiusPercentY[4] = {0, 0, 0, 0};
    mutable float usedCornerRadius[4] = {0, 0, 0, 0};
    mutable float usedCornerRadiusY[4] = {0, 0, 0, 0};
    mutable bool ellipticRadii = false;  // a used corner is not a circle's
    
    // Opacity (0.0 = transparent, 1.0 = opaque)
    float opacity = 1.0f;

    // pointer-events: none: presses go to what is behind the box
    bool pointerEventsNone = false;
    
    // The box's transform functions (CSS Transforms: the translate, rotate
    // and scale properties' first, then `transform`; "" for none) and its
    // transform-origin ("" is 50% 50%). Paint, hit testing and script
    // geometry apply them (box_transform.h); layout does not.
    std::string transform;
    std::string transformOrigin;
    // transform-style: preserve-3d and backface-visibility: hidden (CSS
    // Transforms 2 §5, §6): a box turned away from the viewer, with the
    // preserve-3d boxes around it, is neither painted nor hit
    bool preserve3d = false;
    bool backfaceHidden = false;
    // perspective (px, 0 for none) and perspective-origin ("" is 50% 50%):
    // how its children's transforms are seen (CSS Transforms 2 §4)
    float perspective = 0;
    std::string perspectiveOrigin;
    // backdrop-filter: blur(N) (Filter Effects 2 §3): what is painted under
    // the box shows through its background blurred by N px (0: none)
    float backdropBlur = 0;
    // The whole list when it has functions other than blur() ("" otherwise)
    std::string backdropFilter;

    // mix-blend-mode (blend_modes.h; 0 normal)
    uint8_t blendMode = 0;
    // background-clip: text: the background shows through the text of the
    // box and its descendants only
    bool bgClipText = false;
    // Text (runs): -webkit-text-fill-color is transparent, so the glyphs show
    // the background of an enclosing background-clip: text box
    bool textFillTransparent = false;
    uint8_t colorAlpha = 255;        // the text colour's own alpha (rgba(), transparent)
    float textStrokeWidth = 0;       // -webkit-text-stroke (0: none)
    uint32_t textStrokeColor = 0;
    uint8_t textStrokeAlpha = 255;
    // Set while painting: the product of this box's and its ancestors'
    // opacity, which its text is drawn with (no layer compositing yet)
    mutable float paintOpacity = 1.0f;
    // box-shadow (CSS text; drawn by setShadowPaintCallback)
    std::string boxShadow;
    // filter (CSS text, "" for none; css_filter.h): the box and everything
    // in it are painted as one layer the functions are applied to
    std::string filter;
    // mask-image when every layer is a gradient ("" otherwise): that layer
    // shows through the gradients' alpha, laid out by maskSize,
    // maskPosition and maskRepeat in the border box
    std::string maskGradient;
    // clip-path (CSS text, "" for none; clip_path.h): the box and everything
    // in it show only inside the shape
    std::string clipPath;

    // Background image / gradient (CSS string)
    std::string backgroundImage;
    // background-clip and background-origin of its layers (comma lists of
    // border-box, padding-box, content-box; "" for the initial values)
    std::string bgClip, bgOrigin;
    bool hasBgGradient = false;  // backgroundImage is all gradients: drawn by setGradientPaintCallback
    // background-image: url(...), loaded by LazyImageLoader like an <img>
    // (texture, or SVG text painted at tile size), and how it is laid out
    uint32_t bgTextureId = 0;
    std::string bgSvgData;
    mutable std::string bgSvgKey;
    float bgNaturalWidth = 0;
    float bgNaturalHeight = 0;
    std::string bgRepeat = "repeat";
    std::string bgSize;      // "", auto, cover, contain, or one/two lengths
    std::string bgPosition;  // "" = 0% 0%
    // mask-image: url(...) of an SVG (data: or loaded): the box's background
    // is painted only where the mask is opaque (icon fonts' replacement:
    // a currentColor box masked by an SVG)
    bool hasMask = false;
    std::string maskSvgData;
    mutable std::string maskSvgKey;
    float maskNaturalWidth = 0;
    float maskNaturalHeight = 0;
    std::string maskRepeat = "repeat";
    std::string maskSize;
    std::string maskPosition;
    
    // Overflow clipping
    bool overflowHidden = false;
    /// overflow-x / overflow-y of an element's box (kOverflow*). A box whose
    /// overflow is not visible clips its content to its padding box, and
    /// is a scroll container unless it is `clip` (see isScrollContainer).
    int overflowX = 0, overflowY = 0;
    /// It scrolls, but shows no scroll thumb (scrollbar-width: none, ::-webkit-scrollbar)
    bool hideScrollbarX = false, hideScrollbarY = false;
    
    // CSS Positioning: 0=static, 1=relative, 2=absolute, 3=fixed, 4=sticky
    int positionType = 0;
    LayoutLength cssTop;
    LayoutLength cssRight;
    LayoutLength cssBottom;
    LayoutLength cssLeft;
    /// Absolute descendants are placed in this box though it is not
    /// positioned itself (filter, contain, will-change: transform)
    bool absoluteContainer = false;
    /// Starts a stacking context for a reason no other field tells:
    /// isolation, contain, will-change or backdrop-filter
    bool isolates = false;
    /// Where an out-of-flow box would be in the flow, from its parent's
    /// border box: its place when it has no insets (the static position)
    float staticX = 0, staticY = 0;
    bool bidiIsolate = false;        ///< unicode-bidi: an inline box whose text is ordered on its own
    bool staticInline = false;       ///< display was inline before blockification
    int zIndex = 0;
    bool zIndexAuto = true;  ///< z-index: auto (no stacking context of its own when positioned)
    
    // Float: 0=none, 1=left, 2=right
    int floatType = 0;
    // clear: 0=none, 1=left, 2=right, 3=both (bit 1 left, bit 2 right)
    int clearType = 0;
    
    // Visibility: hidden (takes space in layout but not painted)
    bool visibilityHidden = false;
    /// clip: rect() of an absolutely positioned box: px from its border box's
    /// top left corner; NaN is an auto edge (that side of the border box)
    bool hasClipRect = false;
    float clipTop = 0, clipRight = 0, clipBottom = 0, clipLeft = 0;
    
    // Flex container properties
    int justifyContent = 0; // 0=start, 1=end, 2=center, 3=space-between, 4=space-around, 5=space-evenly
    int alignItems = 0;     // 0=stretch, 1=start, 2=end, 3=center, 4=baseline
    int alignContent = 0;   // 0=stretch, 1=start, 2=end, 3=center, 4=space-between, 5=space-around
                            // (a block container: 2 and 3 only; a button's content is 3)
    bool flexWrap = false;
    bool wrapReverse = false;
    float gap = 0;
    float rowGap = 0;       // Explicit row-gap (fallback to gap)
    float columnGap = 0;    // Explicit column-gap (fallback to gap)

    // Flex item properties
    float flexGrow = 0;
    float flexShrink = 1;
    LayoutLength flexBasis;  // auto = use content size, otherwise resolved value
    int alignSelf = -1;      // -1=auto (inherit alignItems), 0=stretch, 1=start, 2=end, 3=center
    int order = 0;

    // Grid container properties (CSS Grid 1), kept as CSS text and parsed
    // by layoutGrid; justify-items uses the alignItems numbering
    std::string gridTemplateColumns, gridTemplateRows, gridTemplateAreas;
    std::string gridAutoColumns, gridAutoRows;
    bool gridAutoFlowColumn = false;  // grid-auto-flow: column
    bool gridAutoFlowDense = false;   // dense: items go back to fill holes
    int justifyItems = 0;             // 0=stretch (normal), 1=start, 2=end, 3=center
    std::shared_ptr<const Zepra::WebCore::GridTracks> gridTracks;  ///< the laid-out tracks (set by layoutGrid)

    // Grid item properties: grid-row/column-start/end as CSS text
    std::string gridColumnStart, gridColumnEnd, gridRowStart, gridRowEnd;
    int justifySelf = -1;             // -1=auto, then as justifyItems
    /// An absolutely positioned child of a grid container: the edges of the
    /// grid area it is placed in, from the container's border box (NaN: the
    /// container's padding edge). Set by layoutGrid (CSS Grid 2 §9.1)
    bool gridAreaSet = false;
    float gridAreaLeft = 0, gridAreaTop = 0, gridAreaRight = 0, gridAreaBottom = 0;
    
    /// The text-decoration lines on this box's text: its element's own, over
    /// those of the elements around it (CSS Text Decoration 3 §2)
    std::vector<TextDecorationLines> decorations;
    std::string textShadow;      ///< as boxShadow, without spreads ("" none)
    /// font-variant-caps: which letters are drawn as small capitals
    bool smallCapsLower = false, smallCapsUpper = false;

    /// A list item's marker outside its box (list-style-position: outside):
    /// text, a bullet or an image (its background image), painted at the
    /// first line. One inside is an inline child.
    std::shared_ptr<LayoutBox> marker;
    bool isMarker = false;       ///< this box is a marker
    MarkerSymbol markerSymbol = MarkerSymbol::Text;  ///< of a marker: the bullet drawn instead of its text
    
    // Text alignment: 0=left, 1=center, 2=right
    int textAlign = 0;           ///< 0 left, 1 center, 2 right, 3 justify
    // HTML "align descendants" (<center>, align attributes): block children
    // narrower than this box are aligned too. 0=none, 1=left, 2=center, 3=right
    int alignChildren = 0;

    // Tables
    bool anonymous = false;      // generated by the table fix-up, no element of its own
    float borderSpacingH = 0;    // Table: horizontal / vertical border-spacing
    float borderSpacingV = 0;
    bool tableLayoutFixed = false;
    bool captionAtBottom = false; // TableCaption: caption-side: bottom
    // Table: the height its captions take above and below. The box is the
    // table wrapper; its background and border are the grid's, between them
    float captionTop = 0;
    float captionBottom = 0;
    float tableContentHeight = 0;  // what its rows and captions need at least
    int rowGroupKind = 0;        // TableRowGroup: 0=body, 1=header, 2=footer
    int colSpan = 1;             // TableCell
    int rowSpan = 1;             // TableCell: 0 = to the end of the row group
    int verticalAlign = 0;       // TableCell: 0=baseline, 1=top, 2=middle, 3=bottom
    bool noWrap = false;         // white-space nowrap/pre (table cells and text runs)
    InlineAlign inlineAlign = InlineAlign::Baseline;  ///< vertical-align of an inline-level box
    LayoutLength inlineAlignLength;  ///< for InlineAlign::Length; percentages are of the line height
    int wordBreak = 0;           ///< words that do not fit: 0 overflow, 1 break anywhere, 2 break-all
    int lineBreak = 0;           ///< 1: <br>, 2: <wbr>
    /// Text whose spaces and tabs are kept: 0 no, 1 yes (white-space: pre,
    /// pre-wrap), 2 yes, and those at a line's end take space (break-spaces)
    int preserveSpaces = 0;
    float tabSize = 8;           ///< in spaces, or px below 0 (-32 is 32px)
    LayoutLength textIndent;     ///< of a block container's first line; percentages are of its content width
    int lineClamp = 0;           ///< a block container cut after this many lines (-webkit-line-clamp; 0: none)
    bool textOverflowEllipsis = false;  ///< text-overflow: ellipsis (for a box that clips its content)
    bool flowRoot = false;       ///< display: flow-root: a block formatting context of its own
    /// Baselines of the first and last line in the box's flow, from its
    /// border box's top; -1 without lines
    float firstBaseline = -1, lastBaseline = -1;

    /// An inline box on several lines: its border box on each, relative to
    /// this box, which spans them all (CSS 2.1 §9.2.2). The start edge is on
    /// the first fragment, the end edge on the last.
    struct InlineFragment {
        float x = 0, y = 0, width = 0, height = 0;
        bool first = true, last = true;
    };
    std::vector<InlineFragment> fragments;
    bool fragmented = false;     ///< painted as `fragments` (none: it has no lines of its own)

    /// A text run broken over several lines: each line's byte range in
    /// `text` and its position relative to the box (the box spans from the
    /// line box's start edge, and its first line may start further in)
    struct TextLine {
        size_t start = 0, length = 0;
        float x = 0, y = 0, width = 0;
        float wordSpacing = 0;       ///< what text-align: justify adds to each space
        /// Bytes of it painted, and whether an ellipsis follows them (text-overflow, line-clamp)
        size_t shown = std::string::npos;
        bool ellipsis = false;
        bool rtl = false;            ///< ordered right to left: painted as visualText() of it
        /// The spaces beside it that are the run's too, which its
        /// decorations also cover
        float spaceLeft = 0, spaceRight = 0;
    };
    std::vector<TextLine> textLines;  // empty: one line, drawn at the box's origin

    // Min-/max-content border-box widths, cached per viewport width
    mutable float intrinsicMin = 0;
    mutable float intrinsicMax = 0;
    mutable int intrinsicKey = -1;
    
    // Input properties
    bool isInput = false;
    bool isSelect = false;      // a drop-down <select>: its label and an arrow
    bool selectArrow = true;    // (no arrow with appearance: none)
    std::string inputType;
    std::string placeholder;
    
    // Link properties
    bool isLink = false;
    std::string href;
    std::string target;

    // Image properties
    bool isImage = false;
    /// The ratio an image's width and height attributes give, for as long as
    /// its picture is not there ("auto w / h")
    float expectedRatio = 0;
    uint32_t textureId = 0; // 0 = no texture
    std::string svgData;    // Raw SVG string for NxSVG rendering on main thread
    mutable std::string svgKey; // Cached hash key for NxSVG
    // Natural size once the image has loaded (0 until then); layout sizes the
    // box from CSS width/height and this (CSS 2.1 §10.3.2, §10.6.2)
    float naturalWidth = 0;
    float naturalHeight = 0;
    // An SVG with a viewBox but no size of its own: the natural size is only
    // a ratio, and an auto width fills the containing block (CSS 2.1 §10.3.2)
    bool naturalRatioOnly = false;
    /// <iframe>: a natural width and height (300 by 150), but no ratio: one
    /// that CSS sets does not change the other
    bool noNaturalRatio = false;
    // <canvas>: sized like an image (natural size = its width/height
    // attributes); the bitmap is painted by the gfx_canvas callback
    bool isCanvas = false;

    // Type, size and margins as built. Layout overwrites them (flex items
    // become FlexItem, auto margins and stretched sizes are written back), so
    // each top-level layoutBlock call restores these first: laying out the
    // same tree twice gives the same boxes.
    bool specSaved = false;
    LayoutType specType = LayoutType::Block;
    float specWidth = 0, specHeight = 0;
    float specMarginTop = 0, specMarginRight = 0, specMarginBottom = 0, specMarginLeft = 0;

    // Results kept within one layout pass, so a box measured by several
    // ancestors is not laid out once for each (see boxContentHeight)
    uint32_t measuredPass = 0, laidPass = 0;
    float measuredWidth = 0, measuredHeight = 0, measuredBase = 0;
    float laidWidth = 0, laidGivenHeight = 0, laidHeight = 0, laidBase = 0;

    // Children (using list for stable pointers - vector invalidates on realloc)
    std::list<LayoutBox> children;
    
    // Helper methods
    float contentX() const { return x + marginLeft + borderLeft + paddingLeft; }
    float contentY() const { return y + marginTop + borderTop + paddingTop; }
    float contentWidth() const { return width - paddingLeft - paddingRight - borderLeft - borderRight; }
    float contentHeight() const { return height - paddingTop - paddingBottom - borderTop - borderBottom; }
    
    float totalWidth() const { return width + marginLeft + marginRight; }
    float totalHeight() const { return height + marginTop + marginBottom; }
};

// =============================================================================
// OVERFLOW AND SCROLL CONTAINERS
// =============================================================================

enum : int { kOverflowVisible = 0, kOverflowHidden = 1, kOverflowScroll = 2, kOverflowAuto = 3, kOverflowClip = 4 };

/// Whether the box clips its content to its padding box: an element's block
/// box whose overflow is not visible (text runs and inline boxes never clip)
bool clipsContent(const LayoutBox& box);
/// Whether the box's children share its 3D space: transform-style:
/// preserve-3d, unless something flattens the box's content into one layer
/// (clipping, opacity, a filter, a mask: CSS Transforms 2 §5.1)
bool sharesSpace(const LayoutBox& box);

/// Whether a press at the point (in the box's own space, toBoxSpace) lands on
/// the box itself: not with pointer-events: none or visibility: hidden. Its
/// children are asked first, each with its own value.
bool takesPointerAt(const LayoutBox& box, float x, float y);

/// Whether the box is a scroll container (CSS Overflow 3, 2): it clips and
/// is not `overflow: clip`. Scripts can scroll every one; the user only
/// those that show a scrolling mechanism (scroll or auto) in that axis.
bool isScrollContainer(const LayoutBox& box);
bool userScrollableX(const LayoutBox& box);
bool userScrollableY(const LayoutBox& box);

struct ScrollOffset {
    float x = 0, y = 0;
};

/**
 * @brief How far each scroll container is scrolled, by element. The box tree
 * is rebuilt on every relayout, so the positions live here, not in the
 * boxes; readers clamp them to the box's current range.
 */
class ElementScrollOffsets {
public:
    ScrollOffset get(const Zepra::WebCore::DOMElement* element) const;
    void set(const Zepra::WebCore::DOMElement* element, ScrollOffset offset);
    void clear() {
        offsets_.clear();
        scrolled_.clear();
    }
    bool empty() const { return offsets_.empty(); }
    /// Forgets elements that are no longer scroll containers in `root`'s
    /// tree (removed, or restyled), so a freed element's address is not
    /// reused with an old position
    /// (`document` is whose tree that is: other documents' elements keep
    /// their positions; null: every element not in the tree is forgotten)
    void prune(const LayoutBox& root, const Zepra::WebCore::DOMDocument* document = nullptr);
    /// The elements whose scroll position changed since the last call, each
    /// once, in order (they get a `scroll` event, CSSOM View §13.1)
    std::vector<const Zepra::WebCore::DOMElement*> takeScrolled();
    /// The first of them alone (null: none): a listener may destroy the others
    const Zepra::WebCore::DOMElement* nextScrolled();
    size_t queuedScrolls() const { return scrolled_.size(); }
    /// Forgets one element (it is being destroyed)
    void forget(const Zepra::WebCore::DOMElement* element) {
        std::erase(scrolled_, element);
        std::erase_if(offsets_, [element](const auto& entry) { return entry.first == element; });
    }

private:
    std::vector<std::pair<const Zepra::WebCore::DOMElement*, ScrollOffset>> offsets_;
    std::vector<const Zepra::WebCore::DOMElement*> scrolled_;
    void noteScrolled(const Zepra::WebCore::DOMElement* element) {
        if (std::find(scrolled_.begin(), scrolled_.end(), element) == scrolled_.end()) scrolled_.push_back(element);
    }
};

/// The page's scroll containers (the one set paintBox and the geometry read)
ElementScrollOffsets& elementScrollOffsets();

/// The scrollable overflow of a box, from its padding-box origin: the
/// padding box, grown to the furthest border box of its content plus the end
/// padding (what scrollWidth/scrollHeight report). Content of a nested
/// clipping box counts with that box's size only.
void scrollableSize(const LayoutBox& box, float& width, float& height);

/// How tall the page is for scrolling: the root (body) box's height, grown
/// to the bottom of its content (CSS Overflow 3: the viewport scrolls the
/// root's scrollable overflow). A body held to the viewport by
/// `html, body { height: 100% }` still scrolls to its last line. Fixed boxes
/// do not count. (body's overflow is not carried to the root box yet, so
/// `body { overflow: hidden }` does not stop the page scrolling.)
float pageContentHeight(const LayoutBox& root);

/// The furthest a scroll container can scroll (0 when its content fits)
ScrollOffset maxScrollOffset(const LayoutBox& box);

/// The box's scroll position, clamped to its range; {0, 0} for a box that
/// is not a scroll container
ScrollOffset scrollOffsetOf(const LayoutBox& box);

/// Scrolls a scroll container to (x, y), clamped to its range (positions
/// that are not finite are 0). Returns false for another box.
bool scrollContainerTo(const LayoutBox& box, float x, float y);

/**
 * @brief The innermost scroll container under the point (screen
 * coordinates, as paintBox last placed the boxes) that the user can scroll
 * by (dx, dy): one that scrolls in that direction and is not already at the
 * end of its range. Null when the page itself should scroll.
 */
const LayoutBox* userScrollContainerAt(const LayoutBox& root, float x, float y, float dx, float dy);

// =============================================================================
// LAYOUT FUNCTIONS
// =============================================================================

/**
 * @brief Initialize layout rendering callbacks
 * 
 * Must be called before using paintBox() to connect layout engine
 * to the browser's rendering system.
 */
void setLayoutCallbacks(
    void (*gfx_rect)(float x, float y, float w, float h, uint32_t color),
    void (*gfx_border)(float x, float y, float w, float h, uint32_t color, float thickness),
    void (*text_render)(const std::string& text, float x, float y, uint32_t color, float fontSize,
                        const LayoutBox* font),
    float (*text_width)(const std::string& text, float fontSize, const LayoutBox* font),
    void (*register_link)(float x, float y, float w, float h, const std::string& href, const std::string& target),
    void (*gfx_texture)(float x, float y, float w, float h, uint32_t textureId),
    void (*gfx_line)(float x1, float y1, float x2, float y2, uint32_t color, float thickness) = nullptr
);

/// Set extended rendering callbacks (rounded rect, gradients: gfx_gradient
/// runs top to bottom, gfx_hgradient left to right)
void setLayoutCallbacks2(
    void (*gfx_rrect)(float x, float y, float w, float h, float radius, uint32_t color, uint8_t alpha),
    void (*gfx_gradient)(float x, float y, float w, float h, uint32_t c1, uint32_t c2),
    void (*gfx_svg)(float x, float y, float w, float h, const std::string& svgData, const std::string& svgKey,
                    uint32_t currentColor) = nullptr,
    void (*gfx_hgradient)(float x, float y, float w, float h, uint32_t c1, uint32_t c2) = nullptr
);

/// Clip callbacks: painting between push and pop stays inside the rectangle
/// (intersected with any enclosing clip). Used for background-image tiles.
/// mask-image: draws an SVG's alpha filled with one colour (and alpha)
void setLayoutMaskCallback(void (*gfx_svg_mask)(float x, float y, float w, float h, const std::string& svgData,
                                                const std::string& svgKey, uint32_t color, uint8_t alpha));

/// The font-metrics callback: a box's font's ascent, descent and line gap
/// in whole px at its font size; false when the font isn't known. Each
/// layout (the outermost layoutBlock call) fills every box's fontAscent,
/// fontDescent and fontLineGap from it first.
void setFontMetricsCallback(bool (*metrics)(const LayoutBox& box, float& ascent, float& descent, float& lineGap));

void setLayoutClipCallbacks(void (*push_clip)(float x, float y, float w, float h), void (*pop_clip)());

/// Fills a convex polygon of `count` points (x, y pairs in `xy`): the pieces
/// of styled and rounded borders
void setPolygonCallback(void (*gfx_polygon)(const float* xy, int count, uint32_t color, uint8_t alpha));

/// The text field with keyboard focus (null: none), whose selection and
/// caret are painted; `caretVisible` blinks the caret
void setFocusedTextField(const Zepra::WebCore::DOMElement* field, bool caretVisible);
/// The offset in a text field's value nearest to the screen point (x, y),
/// for placing the caret with a click; the box must have been painted
size_t textFieldOffsetAt(const LayoutBox& box, float x, float y);

/// The URL inside the first url(...) of a CSS value, its escapes decoded
/// ("" when there is none)
std::string cssUrl(const std::string& value);

struct GradientBackground;
/// Set the callback that paints a gradient background (gradient_raster.h)
/// over a box's border box at (x, y)
void setGradientPaintCallback(void (*gfx_gradient_bg)(float x, float y, const GradientBackground& bg));

/// Rounded overflow clips: `save` keeps the pixels in the corners of the
/// padding box (x, y, w, h) with inner radius r before its content paints
/// and returns a token; `restore` puts back those outside the rounded
/// corners afterwards, so the content is clipped to the curve
void setRoundedClipCallbacks(int (*save_corners)(float x, float y, float w, float h, float radius),
                             void (*restore_corners)(int token));
/// The same for a box whose four corners differ (`radii`: top-left,
/// top-right, bottom-right, bottom-left); restored by restore_corners.
/// Without it such a box clips to its rectangle.
void setUnevenRoundedClipCallback(int (*save_corners)(float x, float y, float w, float h, const float radii[4]));
/// Set the callback that fills a box's background colour with a
/// mix-blend-mode (blend_modes.h) against what is already drawn under it
void setBlendFillCallback(void (*gfx_blend_fill)(float x, float y, float w, float h, float radius, uint32_t color,
                                                 uint8_t alpha, uint8_t mode));
struct ShadowBox;
struct BoxShadow;
/// Set the callback that paints one box-shadow (box_shadow.h) of the box
/// whose border box is at (x, y)
void setShadowPaintCallback(void (*gfx_shadow)(float x, float y, const ShadowBox& box, const BoxShadow& shadow));

/// Set the callback that paints one text-shadow of `text`, whose baseline
/// starts at (x, y) already moved by the shadow's offset; the font is the
/// box's at `fontSize`
void setTextShadowCallback(void (*text_shadow)(const std::string& text, float x, float y, float fontSize,
                                               const LayoutBox& box, const BoxShadow& shadow));

/// Set the callback that paints a width x height px bitmap at (x, y). It is
/// drawn once per key, as straight RGBA, by `draw`.
void setRasterCallback(void (*gfx_raster)(const std::string& key, float x, float y, int width, int height,
                                          const std::function<bool(std::vector<uint8_t>&)>& draw));

/// The size of a loaded marker image (list-style-image); false until then
bool markerImageSize(const LayoutBox& marker, float& width, float& height);

/// Set the callback that paints a <canvas> bitmap into its content box
void setCanvasPaintCallback(
    void (*gfx_canvas)(float x, float y, float w, float h, Zepra::WebCore::DOMElement* canvas));

/**
 * @brief Set the viewport that vw/vh units and percentages of it resolve
 * against: the page's content area, not the whole window. Until it is set,
 * the window size (g_width x g_height) is used.
 */
// rootOffset: where the root box sits inside the viewport (page gutter);
// scrollbarWidth: the part of the width the page's scrollbar covers, which
// position: fixed boxes do not lay out under (their containing block is the
// viewport minus its scrollbar, CSS 2.1 §10.1; vw units still include it)
/// The height a percentage height on the root box (the body) resolves
/// against: the <html> element's definite height, or -1 when html's height
/// is auto (the body's percentage then behaves as auto, CSS 2.1 §10.5)
void setRootPercentageBase(float height);
/// Whether the percentage heights of the boxes being laid out have a
/// definite containing block height to be of
bool percentHeightsAreDefinite();
void setLayoutViewport(float width, float height, float rootOffsetX = 0, float rootOffsetY = 0,
                       float scrollbarWidth = 0);
float layoutViewportWidth();
float layoutViewportHeight();

/**
 * @brief Border-box size of an image box: CSS width/height (or the width and
 * height attributes), the other dimension from the natural aspect ratio,
 * else the natural size; min/max-width and -height scale it. Before the
 * image loads, a missing dimension comes from its placeholder text.
 * Percentages resolve against containingWidth (ignored when it is 0).
 */
void imageSize(const LayoutBox& img, float containingWidth, float& width, float& height);

/**
 * @brief Layout a block formatting context
 * 
 * Implements the CSS Block Formatting Context algorithm:
 * - Block boxes stack vertically
 * - Inline boxes flow horizontally with line wrapping
 * - Width is calculated from containing block
 * - Height is calculated from children
 * 
 * @param box The box to layout (modified in place)
 * @param containingWidth Width of the containing block
 * @param startY Starting Y position
 */
void layoutBlock(LayoutBox& box, float containingWidth, float startY = 0);

/**
 * @brief Lay out a Table box (CSS 2.1 §17.5): column widths from the cells'
 * min-/max-content widths (automatic or fixed algorithm, colspan/rowspan),
 * then row heights and cell vertical alignment. Called by layoutBlock.
 */
void layoutTable(LayoutBox& table, float containingWidth, float startY);

/**
 * @brief Lay out a Grid container's items (CSS Grid 1) in its content box,
 * which starts at (contentX, contentY) and is contentWidth wide. Returns
 * the y of the content's bottom edge. Called by layoutBlock.
 */
float layoutGrid(LayoutBox& box, float contentWidth, float contentX, float contentY);

/// Min-/max-content widths of a Grid container's content (no edges)
void gridIntrinsicWidths(const LayoutBox& box, float& minWidth, float& maxWidth);

/// Narrows the containing block (x, y, width, height: the grid container's
/// padding box) of a grid container's absolutely positioned child to its
/// grid area, when its placement names one. The container's border box is
/// at (gridX, gridY) in the same coordinates
void gridAbsoluteArea(const LayoutBox& child, float gridX, float gridY, float& x, float& y, float& width,
                      float& height);

// Percentage heights (min and max too) as lengths of a containing block
// `base` high while a box is sized. Without a definite one (-1) the height
// is auto and the limits are none (CSS 2.1 §10.5, §10.7)
struct PercentHeightsScope {
    LayoutBox& box;
    const LayoutLength height, minHeight, maxHeight;
    PercentHeightsScope(LayoutBox& b, float base) : box(b), height(b.cssHeight), minHeight(b.cssMinHeight), maxHeight(b.cssMaxHeight) {
        for (LayoutLength* length : {&box.cssHeight, &box.cssMinHeight, &box.cssMaxHeight}) {
            if (!length->isPercent()) continue;
            *length = base >= 0 ? LayoutLength::px(std::max(0.0f, length->resolve(base, box.fontSize, 0, 0)))
                    : length == &box.cssHeight ? LayoutLength::autoVal() : LayoutLength::none();
        }
    }
    ~PercentHeightsScope() {
        box.cssHeight = height;
        box.cssMinHeight = minHeight;
        box.cssMaxHeight = maxHeight;
    }
    PercentHeightsScope(const PercentHeightsScope&) = delete;
    PercentHeightsScope& operator=(const PercentHeightsScope&) = delete;
};

/**
 * @brief Lay out a Flex container's items (CSS Flexbox 1) in its content
 * box, which starts at (contentX, contentY) and is innerWidth wide. Returns
 * the height of its content. Called by layoutBlock.
 */
float layoutFlex(LayoutBox& box, float innerWidth, float contentX, float contentY);

/// Min-/max-content widths of a Flex container's content (no edges)
void flexIntrinsicWidths(const LayoutBox& box, float& minWidth, float& maxWidth);

/**
 * @brief Lays out every absolutely positioned and fixed box under `root`
 * (the rest of the tree is final): against the padding box of its nearest
 * positioned ancestor, the initial containing block (the rectangle given) or
 * the viewport. Called once at the end of a layout pass.
 */
void layoutPositioned(LayoutBox& root, float viewportX, float viewportY, float viewportW, float viewportH);
/// Whether absolutely positioned descendants are placed in this box
bool isAbsoluteContainer(const LayoutBox& box);
/// Width of the containing block of fixed boxes (the viewport less its scrollbar)
float layoutFixedWidth();

/// Lays a box out again as a block exactly `width` wide (border box),
/// ignoring its own width and min/max-width
void layoutBoxAtWidth(LayoutBox& box, float width);
/// The same with a definite border-box height too (below 0: the box's own)
void layoutBoxAtSize(LayoutBox& box, float width, float height);
/// The border-box height the box's content gives it at a border-box width,
/// ignoring its height and min/max-height. Measured once per layout pass.
float boxContentHeight(LayoutBox& box, float width);
/// Whether the box's content depends on its height being definite
bool usesDefiniteHeight(const LayoutBox& box);

/// The border-box width a width, min-width or max-width gives the box,
/// sizing keywords included; false when it is auto (or not set)
bool usedWidth(const LayoutBox& box, const LayoutLength& length, float containingWidth, float& width);
/// The same for a height; a percentage needs a definite containing height
/// (not below 0)
bool usedHeight(const LayoutBox& box, const LayoutLength& length, float containingHeight, float& height);

/// The narrowest a table gets whatever its width says: its columns, and the
/// longest word of its captions (CSS 2.1 §17.5.2)
float tableMinWidth(const LayoutBox& table);
/// Gives a box that is laid out the border-box height its container has for
/// it. A table is no lower than its content, and its bottom captions move
void setUsedHeight(LayoutBox& box, float height);

/// Lays a float or an inline-level box that is placed as a whole
/// (inline-block, inline-flex, a control, an image) out at its used width
void layoutAtomicInline(LayoutBox& box, float containingWidth);

/// Resolves percentage and viewport-unit padding and margins
void resolveBoxModelLengths(LayoutBox& box, float containingWidth);

/// Moves a relatively positioned box from its place in the flow; percentages
/// are of a content box contentWidth wide and contentHeight tall (-1: not
/// definite, CSS 2.1 §9.4.3)
void offsetRelative(LayoutBox& box, float contentWidth, float contentHeight);

/// The content area of an inline box over and under its baseline: what its
/// background covers, whatever its line-height (CSS Inline 3 §5)
void contentArea(const LayoutBox& box, float& above, float& below);

/// Where a word may be broken without a space: between ideographs, after a
/// hyphen, anywhere with word-break: break-all (byte offsets in the text)
std::vector<size_t> wordBreaks(const LayoutBox& run, size_t start, size_t length);

/// The first baseline of a box's content, from its border-box top; false
/// when it has no text
bool boxBaseline(const LayoutBox& box, float& baseline);
/// Gives a flex or grid container the baseline of its first item: the
/// item's own, or its bottom border edge (CSS Align 3 §9.1)
void takeItemBaseline(LayoutBox& container, const LayoutBox& item);

/// The x of the tab stop after x (from the block's content edge): multiples
/// of the box's tab-size, at least half a space away (CSS Text 3 §4.2)
float nextTabStop(const LayoutBox& run, float x);
/// The width of [start, end) of a text run, starting at x, tabs included
float textRunWidth(const LayoutBox& run, size_t start, size_t end, float x);

/**
 * @brief Min-content and max-content border-box widths of a box (the
 * shrink-to-fit inputs for table cells), excluding its margins
 */
void intrinsicWidths(const LayoutBox& box, float& minWidth, float& maxWidth);
/// The same from the content alone, ignoring the box's own width and
/// min/max-width (what min-content and max-content name)
void contentWidths(const LayoutBox& box, float& minWidth, float& maxWidth);

/// Drop cached intrinsic widths (an image's size changed after loading)
void invalidateIntrinsicWidths();

/// Block-level in a block formatting context (blocks, flex, tables; stray
/// table-internal boxes are treated as blocks)
bool isBlockLevel(LayoutType type);

/// The space between two inline-level boxes next to each other on a line:
/// one space of the font on the side the collapsed white space came from,
/// or 0 when there was none between them
float inlineSpacing(const LayoutBox& before, const LayoutBox& after);


/**
 * @brief Paint a layout box and its children
 * 
 * Recursively renders the layout box tree:
 * 1. Draw background
 * 2. Draw border
 * 3. Draw text content (if text node)
 * 4. Paint children: negative z-index, then in flow, then positioned
 *    (z-index 0, then positive), so later ones paint on top
 * 5. Register link hit boxes
 *
 * position: fixed boxes are painted last, by z-index, at viewport
 * coordinates (offsetX, offsetY is the viewport origin), unscrolled and
 * unclipped by their ancestors; negative z-index ones go just above the
 * root's background. position: sticky boxes are moved to stay inside their
 * nearest scroll container (or the viewport) while their parent is visible.
 * 
 * @param box The box to paint
 * @param offsetX X offset from viewport origin
 * @param offsetY Y offset from viewport origin
 * @param viewportHeight Height of visible area (for culling)
 * @param scrollY Current scroll position
 */
void paintBox(const LayoutBox& box, float offsetX, float offsetY, 
              float viewportHeight, float scrollY);

/**
 * @brief What of the layout and paint state belongs to a page: its viewport,
 * the base of its root's percentages, and the text field with focus with how
 * far that is scrolled. The page of a frame has one of its own; swap()
 * exchanges it with the current page's.
 */
class PageLayoutState {
public:
    PageLayoutState();
    ~PageLayoutState();
    PageLayoutState(const PageLayoutState&) = delete;
    PageLayoutState& operator=(const PageLayoutState&) = delete;
    void swap();

private:
    struct State;
    std::unique_ptr<State> state_;
};

/**
 * @brief While one lives, layout, painting and hit tests start afresh, for
 * another page than the one they may be in the middle of (the page of a
 * frame inside its parent's paint, or a page a script of another one asked
 * about). The state of what goes on around it comes back when it ends.
 */
class NestedLayout {
public:
    NestedLayout();
    ~NestedLayout();
    NestedLayout(const NestedLayout&) = delete;
    NestedLayout& operator=(const NestedLayout&) = delete;

    /// Paints the page `root` into the rectangle (x, y, w, h) of the page
    /// that was being painted: through that one's transforms, inside its
    /// clip, with the opacity around the box. The page is scrolled by
    /// (scrollX, scrollY); its viewport is the rectangle.
    void paintPage(const LayoutBox& root, float x, float y, float w, float h, float scrollX, float scrollY);
    /// `draw` with the same clip and transforms, for what lies under or over
    /// that page (its canvas, its scroll bars)
    void paintInside(float x, float y, float w, float h, const std::function<void()>& draw);
    /// The transforms in force around, as an Affine: from the coordinates
    /// the page is painted at to the screen
    void transformAround(float matrix[9]) const;
    /// The opacity of the boxes around, which paintPage() applies itself
    float opacityAround() const;

private:
    struct Around;
    std::unique_ptr<Around> around_;
};

/// A transformed box paints between push (the matrix its content is drawn
/// through, as CSS matrix(a, b, c, d, e, f), on top of the ones already
/// pushed) and pop. Without them transforms are not painted.
/// `matrix` goes on with the perspective row g, h, i (Affine): 9 numbers.
void setTransformCallbacks(void (*push_transform)(const float matrix[9]), void (*pop_transform)());

/// Blurs what is already painted inside the rectangle (screen coordinates,
/// rounded corners of `radius`) by a Gaussian of `blur` px (backdrop-filter)
void setBackdropBlurCallback(void (*backdrop_blur)(float x, float y, float w, float h, float radius, float blur));
struct FilterOp;
/// Screen pixels to a CSS px (page zoom times the display's scale), before
/// paintBox: what is drawn as a bitmap of CSS px is not used where it would
/// be enlarged and there is another way
void setPaintScale(float scale);

/// The same for a list with other functions too
void setBackdropFilterCallback(void (*backdrop_filter)(float x, float y, float w, float h, float radius,
                                                       const std::vector<FilterOp>& ops));
/// The same for a box of any shape (turned by a transform, elliptical
/// corners) inside the screen rectangle: `mask` holds how much of each of
/// its columns x rows cells the box covers, 0 to 255
void setBackdropMaskCallback(void (*backdrop_mask)(float x, float y, float w, float h, const std::vector<FilterOp>& ops,
                                                   const std::vector<uint8_t>& mask, int columns, int rows));

/// What is on screen in the rectangle is kept, painted over and partly put
/// back: how a group of boxes is drawn once and then clipped to a shape,
/// masked, or made translucent as a whole. `save` returns a token (-1: it
/// cannot) and restore() ends the last one: with a `mask` (columns x rows
/// cells, 0 to 255: how much of what was painted stays), else `opacity` of
/// it stays everywhere. `masked` says beforehand which it will be.
void setRegionCallbacks(int (*save)(float x, float y, float w, float h, bool masked),
                        void (*restore)(int token, float opacity, const std::vector<uint8_t>* mask, int columns, int rows));

/// `filter`: a filtered box is painted twice inside the rectangle (screen
/// coordinates) that holds it and what its filter adds around it. Step 0
/// keeps what is painted there and clears it to black; step 1 reads the
/// box's paint over black and clears the rectangle to white; step 2 reads
/// its paint over white, puts back what was kept and draws the box's layer
/// through `ops` over it (`ops` is given at step 2 only; its lengths are
/// in the units of the rectangle). False from step 0: filters cannot be
/// drawn there, and the box paints unfiltered. Without the callback
/// filters are not painted.
void setFilterLayerCallback(bool (*filter_layer)(int step, float x, float y, float w, float h,
                                                 const std::vector<FilterOp>* ops));

/// The position: fixed boxes under `root`, in paint order (bottom first:
/// by z-index, then tree order).
std::vector<const LayoutBox*> fixedBoxesInPaintOrder(const LayoutBox& root);

/// The topmost box a press at the point lands on, from where the boxes were
/// last placed: paint order backwards (z-index, stacking contexts, clips and
/// transforms as paintBox has them). Null where there is none.
const LayoutBox* boxAtPoint(const LayoutBox& root, float x, float y);
/// Every box a press at the point would land on, the topmost first, as if
/// the ones above it were not there
std::vector<const LayoutBox*> boxesAtPoint(const LayoutBox& root, float x, float y);

/**
 * @brief Calculate text width using current font
 * 
 * @param text Text to measure
 * @param fontSize Font size in pixels
 * @param font The box whose font family, weight and style to use (null: the system font)
 * @return Width in pixels
 */
float measureTextWidth(const std::string& text, float fontSize, const LayoutBox* font = nullptr);

/**
 * @brief Extract all text from the layout tree
 * 
 * @param root Root box
 * @return Concatenated text
 */
std::string getAllText(const LayoutBox& root);

/**
 * @brief Extract text within a screen rectangle
 * 
 * @param root Root box
 * @param x Selection X
 * @param y Selection Y
 * @param w Selection Width
 * @param h Selection Height
 * @return Text intersecting the rectangle
 */
std::string getTextInRect(const LayoutBox& root, float x, float y, float w, float h);

} // namespace ZepraBrowser
