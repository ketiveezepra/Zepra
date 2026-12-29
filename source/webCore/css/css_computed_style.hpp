/**
 * @file css_computed_style.hpp
 * @brief Computed style values and resolution
 *
 * @see https://developer.mozilla.org/en-US/docs/Web/CSS/computed_value
 */

#pragma once

#include <string>
#include <utility>
#include <vector>
#include <unordered_map>
#include <optional>
#include <cstdint>
#include <memory>
#include "css/custom_properties.hpp"
#include "rendering/font_axes.hpp"

namespace Zepra::WebCore {

/// What font- and viewport-relative terms of a calc() resolve against at
/// computed-value time (CSS Values 4 §10.9: mixed units are combined there)
struct CSSLengthContext {
    float fontSize = 16.0f;        ///< the element's font size (em, ex, ch)
    float rootFontSize = 16.0f;    ///< rem
    float viewportWidth = 1920.0f; ///< vw, vmin, vmax
    float viewportHeight = 1080.0f;
    float lineHeight = 0;          ///< lh in px (0: not known, 1.2 font sizes)
    float rootLineHeight = 0;      ///< rlh
    float containerWidth = -1;     ///< cqw, cqi: the size of the nearest container that has it (-1: none, the viewport's)
    float containerHeight = -1;    ///< cqh, cqb
    const std::string* fontFamily = nullptr;  ///< with the weight and style, for ch
    int fontWeight = 400;
    bool italic = false;
};

/// The advance of "0" in a font, in px: what ch is (CSS Values 4 §6.1.2).
/// Set by the browser, which has the fonts; half the font size without it.
using ZeroAdvanceSource = float (*)(const std::string& family, float fontSize, int weight, bool italic);
void setZeroAdvanceSource(ZeroAdvanceSource source);

/**
 * @brief CSS length value with unit
 */
struct CSSLength {
    enum class Unit {
        Auto,
        Px, Em, Rem, Ex, Ch,
        Vw, Vh, Vmin, Vmax,
        Percent,
        Fr,     // Grid fraction
        Cm, Mm, In, Pt, Pc,
        // Sizing keywords (CSS Sizing 3 §5.1). isAuto() is true for them, so
        // code that only knows lengths keeps the automatic size
        MinContent, MaxContent, FitContent, Stretch,
    };

    float value = 0;
    Unit unit = Unit::Px;
    /// A percentage from calc() can carry a px part ("calc(100% - 20px)" is
    /// value 100, pxOffset -20), added once the percentage is resolved.
    /// 0 for every other length.
    float pxOffset = 0;
    /// A percentage from min(), max() or clamp() that mixes percentages with
    /// lengths ("min(100%, 600px)") is only known once its containing block
    /// is: this names the interned expression added to value and pxOffset
    /// (evaluateDeferredMath; 0 for none)
    int math = 0;

    bool isAuto() const { return unit == Unit::Auto || isSizingKeyword(); }
    bool isSizingKeyword() const {
        return unit == Unit::MinContent || unit == Unit::MaxContent || unit == Unit::FitContent ||
               unit == Unit::Stretch;
    }
    bool isPercent() const { return unit == Unit::Percent; }

    /// Resolve to pixels
    float toPx(float fontSize, float rootFontSize, float viewportWidth,
               float viewportHeight, float containerSize = 0) const;

    /// A length, percentage or math function (calc(), min(), max(),
    /// clamp()); auto for anything else, including the intrinsic sizing
    /// keywords (max-content, ...) and a math function that does not resolve
    static CSSLength parse(const std::string& str, const CSSLengthContext& ctx = {});
    static CSSLength px(float v) { return {v, Unit::Px}; }
    static CSSLength auto_() { return {0, Unit::Auto}; }
    static CSSLength percent(float v) { return {v, Unit::Percent}; }
};

/// The value of a math function: a number ("calc(2 / 1.5)") or a length /
/// percentage ("calc(.25rem * 6)", "clamp(4rem, 10vw, 9.5rem)")
struct CSSMathValue {
    bool isNumber = false;
    float number = 0;
    CSSLength length;
};

/// The px value of an interned percentage expression (CSSLength::math) against
/// `percentBase` (0 for id 0)
float evaluateDeferredMath(int id, float percentBase);

/// True when the value is a math function call: calc(), min(), max(),
/// clamp(), round(), abs() ... or -webkit-calc() (case-insensitive)
bool isCSSMathFunction(const std::string& value);

/**
 * Evaluates a math function (CSS Values 4 §10): + - * / with parentheses and
 * nested functions; lengths of one unit stay in it ("calc(.25rem * 6)" is
 * 1.5rem), mixed units are combined in px through `ctx`, and a percentage
 * mixed with lengths keeps the percentage with the lengths in pxOffset.
 * min()/max()/clamp() that mix percentages and lengths are deferred (see
 * CSSLength::math). False for a malformed or untyped expression (a number
 * added to a length, division by zero, an unknown function).
 */
bool evaluateCSSMath(const std::string& value, const CSSLengthContext& ctx, CSSMathValue& out);

/**
 * @brief RGBA Color
 */
struct CSSColor {
    uint8_t r = 0, g = 0, b = 0, a = 255;

    bool isTransparent() const { return a == 0; }
    uint32_t toRGBA() const { return (r << 24) | (g << 16) | (b << 8) | a; }
    uint32_t toARGB() const { return (a << 24) | (r << 16) | (g << 8) | b; }

    static CSSColor parse(const std::string& str);
    /// False, leaving `out`, when the text is no colour (an invalid
    /// declaration); parse() reads that as black
    static bool tryParse(const std::string& str, CSSColor& out);
    static bool isValid(const std::string& str) { CSSColor c; return tryParse(str, c); }
    static CSSColor fromHex(const std::string& hex);
    static CSSColor fromRGB(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255);

    // Named colors
    static CSSColor black() { return {0, 0, 0, 255}; }
    static CSSColor white() { return {255, 255, 255, 255}; }
    static CSSColor transparent() { return {0, 0, 0, 0}; }
};

/**
 * @brief Display value
 */
// Save and undefine X11 macro conflict (X11/X.h defines None as 0L)
#ifdef None
#pragma push_macro("None")
#undef None
#define _CSS_NONE_WAS_DEFINED
#endif
enum class DisplayValue {
    None,
    Block,
    Inline,
    InlineBlock,
    Flex,
    InlineFlex,
    Grid,
    InlineGrid,
    Table,
    TableRow,
    TableCell,
    ListItem,
    Contents,
    TableRowGroup,
    TableHeaderGroup,
    TableFooterGroup,
    TableColumn,
    TableColumnGroup,
    TableCaption,
    InlineTable,
};
// Restore X11 None macro
#ifdef _CSS_NONE_WAS_DEFINED
#pragma pop_macro("None")
#undef _CSS_NONE_WAS_DEFINED
#endif

/**
 * @brief Position value
 */
enum class PositionValue {
    Static,
    Relative,
    Absolute,
    Fixed,
    Sticky,
};

/**
 * @brief Flex direction
 */
enum class FlexDirection {
    Row,
    RowReverse,
    Column,
    ColumnReverse,
};

/**
 * @brief Justify/Align values
 */
enum class JustifyAlign {
    Start,
    End,
    Center,
    SpaceBetween,
    SpaceAround,
    SpaceEvenly,
    Stretch,
    FlexStart,
    FlexEnd,
    Baseline,
    Auto,       // align-self: auto (the container's align-items)
};

/**
 * @brief Text alignment
 */
enum class TextAlign {
    Left,
    Right,
    Center,
    Justify,
    Start,
    End,
};

/**
 * @brief Font weight
 */
enum class FontWeight {
    Normal = 400,
    Bold = 700,
    Lighter = 100,
    Bolder = 900,
    W100 = 100, W200 = 200, W300 = 300, W400 = 400,
    W500 = 500, W600 = 600, W700 = 700, W800 = 800, W900 = 900,
};

/**
 * @brief Font style
 */
enum class FontStyle {
    Normal,
    Italic,
    Oblique,
};

/// text-decoration-style (CSS Text Decoration 3 §2.2)
enum class TextDecorationStyle : uint8_t { Solid, Double, Dotted, Dashed, Wavy };

/// font-variant-caps (CSS Fonts 4 §6.7)
enum class FontCaps : uint8_t { Normal, SmallCaps, AllSmallCaps, PetiteCaps, AllPetiteCaps, Unicase, TitlingCaps };

/**
 * @brief Overflow value
 */
enum class OverflowValue {
    Visible,
    Hidden,
    Scroll,
    Auto,
    Clip,
};

/**
 * @brief Box sizing
 */
enum class BoxSizing {
    ContentBox,
    BorderBox,
};

/**
 * @brief border-style (CSS Backgrounds 3 §3.2)
 */
enum class BorderStyle : uint8_t {
    None,
    Hidden,
    Solid,
    Dashed,
    Dotted,
    Double,
    Groove,
    Ridge,
    Inset,
    Outset,
};

/// A border-style keyword; false for anything else
bool parseBorderStyle(const std::string& keyword, BorderStyle& out);

/**
 * @brief Visibility
 */
enum class Visibility {
    Visible,
    Hidden,
    Collapse,
};

/**
 * @brief Computed style - all resolved CSS properties
 */
class CSSComputedStyle {
public:
    CSSComputedStyle();
    ~CSSComputedStyle() = default;

    /// Create with inheritance from parent
    static CSSComputedStyle inherit(const CSSComputedStyle& parent);

    // =========================================================================
    // Box Model
    // =========================================================================

    // The initial value (CSS Display 3): elements the UA sheet does not list,
    // custom and unknown ones included, are inline as in every browser
    DisplayValue display = DisplayValue::Inline;
    PositionValue position = PositionValue::Static;
    Visibility visibility = Visibility::Visible;
    /// clip: rect(top, right, bottom, left) on an absolutely positioned box
    /// (CSS 2.1 §11.1.2); an Auto edge is the border box's own
    bool hasClipRect = false;
    CSSLength clipTop, clipRight, clipBottom, clipLeft;
    BoxSizing boxSizing = BoxSizing::ContentBox;
    float opacity = 1.0f;

    // Float
    int cssFloat = 0; // 0=none, 1=left, 2=right
    int cssClear = 0; // clear: 0=none, 1=left, 2=right, 3=both

    // Dimensions — default to auto per CSS spec (not 0px)
    CSSLength width = CSSLength::auto_();
    CSSLength height = CSSLength::auto_();
    CSSLength minWidth = CSSLength::auto_();
    CSSLength minHeight = CSSLength::auto_();
    CSSLength maxWidth = CSSLength::auto_();
    CSSLength maxHeight = CSSLength::auto_();

    // Margin
    CSSLength marginTop;
    CSSLength marginRight;
    CSSLength marginBottom;
    CSSLength marginLeft;

    // Padding
    CSSLength paddingTop;
    CSSLength paddingRight;
    CSSLength paddingBottom;
    CSSLength paddingLeft;

    // Border width
    float borderTopWidth = 0;
    float borderRightWidth = 0;
    float borderBottomWidth = 0;
    float borderLeftWidth = 0;

    // Border style (a side whose style is none or hidden has no width)
    BorderStyle borderTopStyle = BorderStyle::None;
    BorderStyle borderRightStyle = BorderStyle::None;
    BorderStyle borderBottomStyle = BorderStyle::None;
    BorderStyle borderLeftStyle = BorderStyle::None;

    // Border color
    CSSColor borderTopColor;
    CSSColor borderRightColor;
    CSSColor borderBottomColor;
    CSSColor borderLeftColor;
    // Sides whose colour was declared (bit 0 top, 1 right, 2 bottom, 3 left);
    // the others are currentColor and take `color` once the cascade is done
    uint8_t borderColorSet = 0;

    // Border radius
    float borderTopLeftRadius = 0;
    float borderTopRightRadius = 0;
    float borderBottomRightRadius = 0;
    float borderBottomLeftRadius = 0;
    // A percentage top-left radius ("50%"), resolved against the box at
    // paint time (0: the px radius above applies)
    float borderTopLeftRadiusPercent = 0;
    // The same for the other three corners
    float borderTopRightRadiusPercent = 0;
    float borderBottomRightRadiusPercent = 0;
    float borderBottomLeftRadiusPercent = 0;

    // Overflow
    OverflowValue overflowX = OverflowValue::Visible;
    OverflowValue overflowY = OverflowValue::Visible;

    // =========================================================================
    // Positioning
    // =========================================================================

    CSSLength top = CSSLength::auto_();
    CSSLength right = CSSLength::auto_();
    CSSLength bottom = CSSLength::auto_();
    CSSLength left = CSSLength::auto_();
    int zIndex = 0;
    bool zIndexAuto = true;

    // =========================================================================
    // Flexbox
    // =========================================================================

    FlexDirection flexDirection = FlexDirection::Row;
    bool flexWrap = false;
    bool wrapReverse = false;
    JustifyAlign justifyContent = JustifyAlign::FlexStart;
    JustifyAlign alignItems = JustifyAlign::Stretch;
    JustifyAlign alignContent = JustifyAlign::Stretch;
    JustifyAlign alignSelf = JustifyAlign::Auto;
    float flexGrow = 0;
    float flexShrink = 1;
    CSSLength flexBasis = CSSLength::auto_();
    int order = 0;

    // =========================================================================
    // Grid
    // =========================================================================

    std::string gridTemplateColumns;
    std::string gridTemplateRows;
    std::string gridTemplateAreas;
    std::string gridAutoColumns;
    std::string gridAutoRows;
    bool gridAutoFlowColumn = false;  // grid-auto-flow: column
    bool gridAutoFlowDense = false;
    // grid-row/column-start/end as CSS text ("auto", "2", "-1", "span 2", "main")
    std::string gridColumnStart, gridColumnEnd, gridRowStart, gridRowEnd;
    JustifyAlign justifyItems = JustifyAlign::Stretch;  // normal
    JustifyAlign justifySelf = JustifyAlign::Auto;
    bool justifyContentNormal = true;  // justify-content: normal (grid tracks stretch)
    CSSLength gap;
    CSSLength rowGap;
    CSSLength columnGap;

    // =========================================================================
    // Typography
    // =========================================================================

    CSSColor color;
    /// True while no declaration set `color`, here or on an ancestor: it is
    /// the initial value, CanvasText, which follows the colour scheme
    bool colorFromScheme = true;
    /// color-scheme (CSS Color Adjust 1 §2), inherited: the schemes the
    /// element may be rendered in; 0 is `normal`
    static constexpr uint8_t kSchemeLight = 1, kSchemeDark = 2;
    uint8_t colorScheme = 0;
    /// Whether the element is rendered in a dark scheme: it allows dark and
    /// either does not allow light or the user prefers dark
    bool usesDarkScheme(bool userPrefersDark) const {
        return (colorScheme & kSchemeDark) && (!(colorScheme & kSchemeLight) || userPrefersDark);
    }
    std::string fontFamily = "sans-serif";
    float fontSize = 16.0f;
    FontWeight fontWeight = FontWeight::Normal;
    using FontAxes = Fonts::FontAxes;
    std::shared_ptr<const FontAxes> fontAxes;   ///< font-stretch and the like (inherited); null: all initial
    FontStyle fontStyle = FontStyle::Normal;
    float lineHeight = 1.2f;         // as a multiple of font-size
    bool lineHeightNormal = true;    // line-height: normal (the font's own spacing)
    float lineHeightPx = 0;          // a length/percentage line-height in px (inherited
                                     // as is); 0 for normal and plain numbers
    /// The used line-height in px, or 0 for normal
    float usedLineHeight() const {
        if (lineHeightNormal) return 0;
        return lineHeightPx > 0 ? lineHeightPx : lineHeight * fontSize;
    }
    TextAlign textAlign = TextAlign::Start;
    bool rtl = false;              // direction: rtl (inherited)
    bool bidiIsolate = false;      // unicode-bidi: embed, isolate and the like: its text is ordered on its own
    // HTML "align descendants" (<center>, align attributes, -webkit-center):
    // block children are aligned too. 0=none, 1=left, 2=center, 3=right
    int legacyAlign = 0;
    /// text-decoration-line: "" when nothing was declared, "none", or the lines
    std::string textDecoration;
    TextDecorationStyle textDecorationStyle = TextDecorationStyle::Solid;
    bool textDecorationCurrentColor = true;   ///< currentcolor, the initial value
    CSSColor textDecorationColor;
    /// Auto (also from-font), px, or a percentage of 1em
    CSSLength textDecorationThickness = CSSLength::auto_();
    CSSLength textUnderlineOffset = CSSLength::auto_();  ///< inherited: auto, px, or a percentage of 1em
    /// inherited: "" is none; else "<colour> <x>px <y>px <blur>px" per shadow,
    /// comma-separated, the colour an rgba() or currentcolor
    std::string textShadow;
    FontCaps fontCaps = FontCaps::Normal;     ///< font-variant-caps (inherited)
    std::string textTransform;
    // -webkit-text-fill-color (inherited); without one, text fills with color
    bool hasTextFillColor = false;
    CSSColor textFillColor;
    // -webkit-text-stroke (inherited): width in px (0 = none) and colour
    // (currentcolor when hasTextStrokeColor is false)
    float textStrokeWidth = 0;
    bool hasTextStrokeColor = false;
    CSSColor textStrokeColor;
    float letterSpacing = 0;
    float wordSpacing = 0;
    std::string whiteSpace = "normal";
    std::string overflowWrap = "normal";  ///< inherited (word-wrap is its old name)
    std::string wordBreak = "normal";     ///< inherited
    CSSLength textIndent;                 ///< inherited: px, or a percentage of the block's own content width
    float tabSize = 8;                    ///< inherited: in spaces, or px below 0 (-32 is 32px)
    /// display: -webkit-box or -webkit-inline-box (Compatibility §4.2; the
    /// display is Flex or InlineFlex), its -webkit-box-orient, and
    /// -webkit-line-clamp (0: none). Once computed, lineClamp is only set
    /// on a vertical -webkit-box, which is then a block container
    bool webkitBox = false;
    bool webkitBoxVertical = false;
    int lineClamp = 0;
    bool flowRoot = false;                ///< display: flow-root (display is Block)
    std::string verticalAlign = "baseline";

    // =========================================================================
    // Lists (all inherited)
    // =========================================================================

    std::string listStyleType = "disc";   ///< a counter style's name, "none", or a quoted string
    bool listStyleInside = false;         ///< list-style-position
    std::string listStyleImage;           ///< "" is none

    // =========================================================================
    // Tables
    // =========================================================================

    float borderSpacingH = 0;   // inherited
    float borderSpacingV = 0;   // inherited
    bool borderCollapse = false; // inherited
    bool captionAtBottom = false; // caption-side, inherited
    bool tableLayoutFixed = false;

    // =========================================================================
    // Background
    // =========================================================================

    CSSColor backgroundColor = CSSColor::transparent();
    bool backgroundCurrentColor = false;   // currentcolor: `color` once the cascade is done
    std::string backgroundImage;
    std::string backgroundPosition;
    std::string backgroundSize;
    std::string backgroundRepeat = "repeat";
    bool backgroundClipText = false;   // background-clip: text (only under the glyphs)
    // background-clip and background-origin of the layers (comma lists of
    // border-box, padding-box, content-box), "" while every layer has the
    // initial value (border-box, padding-box)
    std::string backgroundClip;
    std::string backgroundOrigin;

    // mask-image and its layout (CSS Masking 1, one layer; -webkit-mask-*
    // too): the element shows only where the mask image is opaque
    std::string maskImage;
    std::string maskPosition;
    std::string maskSize;
    std::string maskRepeat = "repeat";

    // =========================================================================
    // Effects
    // =========================================================================

    std::string boxShadow;
    std::string transform;
    std::string transformOrigin;    // "" = 50% 50%
    // The individual transform properties (CSS Transforms 2 §5), as
    // declared; "" = none. They apply before `transform`.
    std::string translate;
    std::string rotate;
    std::string scale;
    std::string transition;

    /// Custom properties (--name), resolved and inherited; shared with the
    /// parent while the element declares none. Null when there are none.
    std::shared_ptr<const CustomPropertyMap> customProperties;
    std::string animation;
    // CSS Animations 1 longhands as declared (comma-separated lists, one
    // entry per animation; empty: the initial value). `animation` sets all.
    std::string animationName;
    std::string animationDuration;
    std::string animationDelay;
    std::string animationIterationCount;
    std::string animationDirection;
    std::string animationFillMode;
    std::string animationTimingFunction;
    std::string animationPlayState;
    // CSS Transitions 1 longhands as declared (comma-separated lists;
    // empty: the initial value). `transition` sets all four.
    std::string transitionProperty;
    std::string transitionDuration;
    std::string transitionDelay;
    std::string transitionTimingFunction;
    std::string filter;
    std::string cursor = "auto";
    std::string pointerEvents = "auto";
    std::string scrollbarWidth = "auto";   // auto, thin, none
    /// SVG `fill` as declared (SVG 2 §13.4: a colour, currentcolor, none or
    /// url(#id)); inherited. Empty: nothing declares it (the initial value,
    /// black). An inline <svg>'s shapes are painted with it (svg_inline.hpp).
    std::string fill;
    /// The other SVG painting properties (SVG 2 §13), all inherited. Each is
    /// kept as declared once checked, empty when nothing declares it (its
    /// initial value: stroke none, stroke-width 1, butt caps, miter joins,
    /// limit 4, no dashes, opacities 1, fill-rule nonzero). The group is
    /// shared down the tree until an element declares one of them.
    struct SvgPaint {
        std::string stroke;            ///< like fill
        std::string strokeWidth;       ///< a number, a length or a percentage
        std::string strokeLinecap;     ///< butt, round, square
        std::string strokeLinejoin;    ///< miter, round, bevel
        std::string strokeMiterlimit;  ///< a number
        std::string strokeDasharray;   ///< none, or lengths and percentages
        std::string strokeDashoffset;  ///< a number, a length or a percentage
        std::string fillOpacity;       ///< a number from 0 to 1
        std::string strokeOpacity;     ///< a number from 0 to 1
        std::string fillRule;          ///< nonzero, evenodd
        std::string textAnchor;        ///< start, middle, end
        std::string dominantBaseline;  ///< auto, middle, central, hanging, ...
    };
    std::shared_ptr<const SvgPaint> svgPaint;   ///< null: none of them is declared
    /// Properties few elements declare, none of them inherited: 3D space and
    /// clipping, and the SVG geometry properties (SVG 2 §7). As declared once
    /// checked, empty when nothing declares it.
    struct Effects {
        std::string perspectiveOrigin;   ///< "" = 50% 50%
        std::string transformStyle;      ///< flat, preserve-3d
        std::string backfaceVisibility;  ///< visible, hidden
        std::string transformBox;        ///< view-box, fill-box, ...
        std::string clipPath;            ///< none, or a basic shape or url()
        std::string cx, cy, r, x, y, rx, ry;  ///< a number, a length or a percentage
        std::string d;                   ///< the path data inside path("...")
        /// The vertical radii of the corners (top-left, top-right,
        /// bottom-right, bottom-left) when some differ from the horizontal
        /// ones: px, or a percentage where that is > 0; a corner below 0 has
        /// the same radii both ways
        bool verticalRadii = false;
        float verticalRadius[4] = {-1, -1, -1, -1};
        float verticalRadiusPercent[4] = {0, 0, 0, 0};
    };
    std::shared_ptr<const Effects> effects;   ///< null: none of them is declared
    
    // Tailwind/modern CSS properties
    std::string textOverflow;       // ellipsis, clip
    std::string objectFit;          // cover, contain, fill, etc.
    std::string objectPosition;     // center, top left, etc.
    std::string aspectRatio;        // auto, 16/9, 1, etc.
    std::string backdropFilter;     // blur(), brightness(), etc.
    std::string placeItems;         // center, stretch, etc.
    std::string placeContent;       // center, space-between, etc.
    std::string isolation;          // auto, isolate
    std::string containerType;      // normal, size, inline-size (container queries)
    std::string containerName;      // none or names
    std::string mixBlendMode;       // normal, multiply, ... ("" = normal)
    std::string contain;            // none, layout, paint, strict, content, ...
    std::string perspective;        // none or a length
    std::string willChange;         // auto, transform, opacity
    std::string content;            // for ::before/::after
    std::string userSelect;         // none, auto, text
    std::string appearance;         // none, auto
    std::string outlineStyle;       // none, solid, dashed
    float outlineWidth = 0;
    CSSColor outlineColor;
    bool outlineCurrentColor = true;    // currentcolor, the initial value here
    float outlineOffset = 0;

    // =========================================================================
    // Methods
    // =========================================================================

    /// Get property value as string
    std::string getPropertyValue(const std::string& property) const;

    /// Check if property inherits
    static bool inherits(const std::string& property);

    /// Get initial value for property
    static std::string initialValue(const std::string& property);
};

} // namespace Zepra::WebCore
