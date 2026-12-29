// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * layout_engine.cpp - CSS Layout Engine Implementation
 */

#include "layout_engine.h"
#include "layout_flow.h"
#include <algorithm>
#include <iostream>
#include <cfloat>
#include <cmath>
#include <cstdlib>
#include <sstream>

#include "../css/css_computed_style.hpp"
#include "../css/css_value_text.hpp"
#include "../dom/form_controls.hpp"
#include "gradient_raster.h"
#include "border_raster.h"
#include "box_shadow.h"
#include "box_transform.h"
#include "css_filter.h"
#include "clip_path.h"
#include "bidi.h"

// Viewport dimensions (defined in zepra_browser.cpp)
extern int g_width;
extern int g_height;

namespace ZepraBrowser {

// =============================================================================
// RENDERING CALLBACKS (set by main browser)
// =============================================================================

// These are set by the main browser code to connect layout to rendering
static void (*s_gfx_rect)(float, float, float, float, uint32_t) = nullptr;
static void (*s_gfx_border)(float, float, float, float, uint32_t, float) = nullptr;
static void (*s_text_render)(const std::string&, float, float, uint32_t, float, const LayoutBox*) = nullptr;
static float (*s_text_width)(const std::string&, float, const LayoutBox*) = nullptr;
static bool (*s_font_metrics)(const LayoutBox&, float&, float&, float&) = nullptr;
static void (*s_register_link)(float, float, float, float, const std::string&, const std::string&) = nullptr;
static void (*s_gfx_texture)(float, float, float, float, uint32_t) = nullptr;
static void (*s_gfx_line)(float, float, float, float, uint32_t, float) = nullptr;

// Extended callbacks (set via setLayoutCallbacks2)
static void (*s_gfx_rrect)(float, float, float, float, float, uint32_t, uint8_t) = nullptr;
static void (*s_gfx_gradient)(float, float, float, float, uint32_t, uint32_t) = nullptr;
static void (*s_gfx_svg)(float, float, float, float, const std::string&, const std::string&, uint32_t) = nullptr;
// An SVG's alpha filled with one colour (mask-image over a background colour)
static void (*s_gfx_svg_mask)(float, float, float, float, const std::string&, const std::string&, uint32_t,
                              uint8_t) = nullptr;
static void (*s_gfx_canvas)(float, float, float, float, Zepra::WebCore::DOMElement*) = nullptr;
static void (*s_gfx_hgradient)(float, float, float, float, uint32_t, uint32_t) = nullptr;
static void (*s_gfx_gradient_bg)(float, float, const GradientBackground&) = nullptr;
static void (*s_push_clip)(float, float, float, float) = nullptr;
static void (*s_pop_clip)() = nullptr;

// ---------------------------------------------------------------------------
// Transforms: a transformed box paints through a matrix the renderer applies
// to everything drawn between push and pop. Coordinates inside stay the
// untransformed ones; what leaves the drawing calls for the screen (clip
// rectangles, link areas, read-backs of the framebuffer) is mapped here.
// ---------------------------------------------------------------------------

static void (*s_push_transform)(const float matrix[9]) = nullptr;
static void (*s_pop_transform)() = nullptr;

namespace {

// The product of the transforms being painted through (outermost first)
struct PaintTransform {
    bool active = false;
    Affine matrix;
};
thread_local PaintTransform t_transform;

void pushMatrix(const Affine& m) {
    const float values[9] = {m.a, m.b, m.c, m.d, m.e, m.f, m.g, m.h, m.i};
    s_push_transform(values);
}

// Runs `draw` with the renderer back at screen coordinates, when the
// transform in force only moves things: (dx, dy) is how far. False (and
// nothing drawn) under a transform that turns or resizes.
template <typename Draw>
bool atScreenCoordinates(Draw draw) {
    if (!t_transform.active) {
        draw(0.0f, 0.0f);
        return true;
    }
    Affine inverse;
    if (!t_transform.matrix.isTranslation() || !t_transform.matrix.invert(inverse)) return false;
    pushMatrix(inverse);
    draw(t_transform.matrix.e, t_transform.matrix.f);
    s_pop_transform();
    return true;
}

void (*s_raw_push_clip)(float, float, float, float) = nullptr;
void (*s_raw_register_link)(float, float, float, float, const std::string&, const std::string&) = nullptr;

// A clip is a screen rectangle: under a transform, the bounds of where the
// clipping box appears
void pushScreenClip(float x, float y, float w, float h) {
    if (t_transform.active) t_transform.matrix.mapRect(x, y, w, h);
    s_raw_push_clip(x, y, w, h);
}

// A link is clicked where it appears
void registerScreenLink(float x, float y, float w, float h, const std::string& href, const std::string& target) {
    if (t_transform.active) t_transform.matrix.mapRect(x, y, w, h);
    s_raw_register_link(x, y, w, h, href, target);
}

}  // namespace

static void (*s_backdrop_blur)(float, float, float, float, float, float) = nullptr;

void setBackdropBlurCallback(void (*backdrop_blur)(float, float, float, float, float, float)) {
    s_backdrop_blur = backdrop_blur;
}

static void (*s_backdrop_filter)(float, float, float, float, float, const std::vector<FilterOp>&) = nullptr;

void setBackdropFilterCallback(void (*backdrop_filter)(float, float, float, float, float, const std::vector<FilterOp>&)) {
    s_backdrop_filter = backdrop_filter;
}

static void (*s_backdrop_mask)(float, float, float, float, const std::vector<FilterOp>&, const std::vector<uint8_t>&, int,
                               int) = nullptr;

void setBackdropMaskCallback(void (*backdrop_mask)(float, float, float, float, const std::vector<FilterOp>&,
                                                   const std::vector<uint8_t>&, int, int)) {
    s_backdrop_mask = backdrop_mask;
}

static int (*s_region_save)(float, float, float, float, bool) = nullptr;
static void (*s_region_restore)(int, float, const std::vector<uint8_t>*, int, int) = nullptr;

void setRegionCallbacks(int (*save)(float, float, float, float, bool),
                        void (*restore)(int, float, const std::vector<uint8_t>*, int, int)) {
    s_region_save = save && restore ? save : nullptr;
    s_region_restore = save && restore ? restore : nullptr;
}

static bool (*s_filter_layer)(int, float, float, float, float, const std::vector<FilterOp>*) = nullptr;

void setFilterLayerCallback(bool (*filter_layer)(int, float, float, float, float, const std::vector<FilterOp>*)) {
    s_filter_layer = filter_layer;
}

void setTransformCallbacks(void (*push_transform)(const float matrix[9]), void (*pop_transform)()) {
    s_push_transform = push_transform && pop_transform ? push_transform : nullptr;
    s_pop_transform = push_transform && pop_transform ? pop_transform : nullptr;
}

void setLayoutMaskCallback(void (*gfx_svg_mask)(float, float, float, float, const std::string&, const std::string&,
                                                uint32_t, uint8_t)) {
    s_gfx_svg_mask = gfx_svg_mask;
}

void setLayoutClipCallbacks(void (*push_clip)(float, float, float, float), void (*pop_clip)()) {
    s_raw_push_clip = push_clip;
    s_push_clip = push_clip ? pushScreenClip : nullptr;
    s_pop_clip = pop_clip;
}

static int (*s_save_corners)(float, float, float, float, float) = nullptr;
static void (*s_restore_corners)(int) = nullptr;
static int (*s_raw_save_corners)(float, float, float, float, float) = nullptr;
static void (*s_raw_restore_corners)(int) = nullptr;

// The corners are read from and drawn back to the framebuffer: under a
// transform that only moves the box, at the place it is moved to; under any
// other transform the box clips to its rectangle only
static int saveScreenCorners(float x, float y, float w, float h, float r) {
    int token = -1;
    atScreenCoordinates([&](float dx, float dy) { token = s_raw_save_corners(x + dx, y + dy, w, h, r); });
    return token;
}

static void restoreScreenCorners(int token) {
    atScreenCoordinates([&](float, float) { s_raw_restore_corners(token); });
}

void setRoundedClipCallbacks(int (*save_corners)(float, float, float, float, float), void (*restore_corners)(int)) {
    s_raw_save_corners = save_corners;
    s_raw_restore_corners = restore_corners;
    s_save_corners = save_corners ? saveScreenCorners : nullptr;
    s_restore_corners = restore_corners ? restoreScreenCorners : nullptr;
}

// Corners that differ (top-left, top-right, bottom-right, bottom-left): the
// four horizontal radii, then the four vertical ones
static int (*s_raw_save_corners4)(float, float, float, float, const float*) = nullptr;

void setUnevenRoundedClipCallback(int (*save_corners)(float, float, float, float, const float radii[4])) {
    s_raw_save_corners4 = save_corners;
}

// -1 when they cannot be kept (no callback, or a transform that turns the box)
static int saveUnevenCorners(float x, float y, float w, float h, const float radii[4]) {
    int token = -1;
    if (!s_raw_save_corners4 || !s_restore_corners) return token;
    atScreenCoordinates([&](float dx, float dy) { token = s_raw_save_corners4(x + dx, y + dy, w, h, radii); });
    return token;
}

static void (*s_gfx_polygon)(const float* xy, int count, uint32_t color, uint8_t alpha) = nullptr;

// Screen pixels to a CSS px (page zoom times the display's scale)
static float s_paintScale = 1;

void setPaintScale(float scale) { s_paintScale = scale > 0 ? scale : 1; }

void setPolygonCallback(void (*gfx_polygon)(const float* xy, int count, uint32_t color, uint8_t alpha)) {
    s_gfx_polygon = gfx_polygon;
}

// =============================================================================
// TEXT FIELDS: the value (masked for passwords), the selection and the caret
// =============================================================================

namespace {

/// The field with keyboard focus and how far its text is scrolled to keep
/// the caret in view (only that field scrolls; the others show their start)
struct FocusedField {
    const Zepra::WebCore::DOMElement* element = nullptr;
    bool caretVisible = true;
    float scrollX = 0;
    float scrollY = 0;
} s_field;

constexpr uint32_t kSelectionColor = 0x3390FF;

bool isTextField(const LayoutBox& box) {
    return box.isInput && box.domElement && Zepra::WebCore::isTextControl(box.domElement);
}

bool isPassword(const LayoutBox& box) {
    return box.domElement && Zepra::WebCore::inputType(box.domElement) == "password" &&
           box.inputType != "textarea";
}

/// What the field shows for `text`: a bullet per character in a password
std::string shownText(const LayoutBox& box, const std::string& text) {
    if (!isPassword(box)) return text;
    std::string out;
    for (char c : text) {
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) out += "\xE2\x80\xA2";
    }
    return out;
}

/// The field's text area on screen and how it lays its lines out
struct FieldGeometry {
    float x0, y0, x1, y1;   // the content box
    float textX, baseline;  // where the first line starts (before scrolling)
    float lineHeight;
    bool multiline;
};

FieldGeometry fieldGeometry(const LayoutBox& box) {
    FieldGeometry g;
    g.multiline = box.inputType == "textarea";
    g.x0 = box.screenX + box.borderLeft + box.paddingLeft;
    g.y0 = box.screenY + box.borderTop + box.paddingTop;
    g.x1 = std::max(g.x0, box.screenX + box.width - box.borderRight - box.paddingRight);
    g.y1 = std::max(g.y0, box.screenY + box.height - box.borderBottom - box.paddingBottom);
    g.lineHeight = box.fontSize + 4;
    g.textX = box.screenX + box.paddingLeft + 4;
    g.baseline = g.multiline ? box.screenY + box.paddingTop + box.fontSize + 2
                             : (g.y0 + g.y1) / 2 + box.fontSize * 0.35f;
    return g;
}

std::vector<std::pair<size_t, size_t>> fieldLines(const std::string& value, bool multiline) {
    std::vector<std::pair<size_t, size_t>> lines;
    size_t start = 0;
    while (true) {
        size_t end = multiline ? value.find('\n', start) : std::string::npos;
        if (end == std::string::npos) {
            lines.push_back({start, value.size()});
            return lines;
        }
        lines.push_back({start, end});
        start = end + 1;
    }
}

float prefixWidth(const LayoutBox& box, const std::string& value, size_t lineStart, size_t offset) {
    if (!s_text_width || offset <= lineStart) return 0;
    return s_text_width(shownText(box, value.substr(lineStart, offset - lineStart)), box.fontSize, &box);
}

/// Paints a text control: placeholder or value, the selection behind it and
/// the caret, clipped to the content box. Returns false for boxes it does
/// not handle (the generic text painting draws those).
bool paintTextField(const LayoutBox& box) {
    if (!isTextField(box)) return false;
    const Zepra::WebCore::DOMElement* element = box.domElement;
    std::string value = Zepra::WebCore::formControlValue(element);
    bool focused = element == s_field.element;
    FieldGeometry g = fieldGeometry(box);
    auto lines = fieldLines(value, g.multiline);
    Zepra::WebCore::TextSelection selection = Zepra::WebCore::formControlSelection(element);

    // Scroll so the caret stays inside the content box
    if (focused) {
        size_t line = 0;
        while (line + 1 < lines.size() && selection.caret() > lines[line].second) line++;
        float caretX = g.textX + prefixWidth(box, value, lines[line].first, selection.caret());
        float room = g.x1 - 2;
        if (caretX - s_field.scrollX > room) s_field.scrollX = caretX - room;
        if (caretX - s_field.scrollX < g.x0) s_field.scrollX = std::max(0.0f, caretX - g.x0);
        float caretBottom = g.y0 + (line + 1) * g.lineHeight;
        if (caretBottom - s_field.scrollY > g.y1) s_field.scrollY = caretBottom - g.y1;
        if (g.y0 + line * g.lineHeight - s_field.scrollY < g.y0) s_field.scrollY = line * g.lineHeight;
    }
    float dx = focused ? s_field.scrollX : 0, dy = focused ? s_field.scrollY : 0;

    if (s_push_clip) s_push_clip(g.x0, g.y0, g.x1 - g.x0, g.y1 - g.y0);
    if (value.empty()) {
        std::string placeholder = element->getAttribute("placeholder");
        if (placeholder.empty() && !Zepra::WebCore::supportsTextSelection(element)) placeholder = box.placeholder;
        if (s_text_render && !placeholder.empty() && !g.multiline) {
            s_text_render(placeholder, g.textX, g.baseline, 0x999999, box.fontSize, &box);
        } else if (s_text_render && !placeholder.empty()) {
            auto placeholderLines = fieldLines(placeholder, true);
            for (size_t i = 0; i < placeholderLines.size(); i++) {
                const auto& [a, b] = placeholderLines[i];
                s_text_render(placeholder.substr(a, b - a), g.textX, g.baseline + i * g.lineHeight, 0x999999,
                              box.fontSize, &box);
            }
        }
    }
    for (size_t i = 0; i < lines.size(); i++) {
        const auto& [a, b] = lines[i];
        float baseline = g.baseline + i * g.lineHeight - dy;
        if (baseline < g.y0 - g.lineHeight || baseline > g.y1 + g.lineHeight) continue;
        // The selection behind the text
        if (focused && !selection.collapsed() && selection.start <= b && selection.end >= a) {
            size_t from = std::max(selection.start, a), to = std::min(selection.end, b);
            float x0 = g.textX + prefixWidth(box, value, a, from) - dx;
            float x1 = g.textX + prefixWidth(box, value, a, to) - dx;
            // A selected line break shows as a little space
            if (selection.end > b && i + 1 < lines.size()) x1 += box.fontSize * 0.3f;
            float top = baseline - box.fontSize - 1;
            if (s_gfx_rrect) s_gfx_rrect(x0, top, x1 - x0, box.fontSize + 5, 0, kSelectionColor, 90);
            else if (s_gfx_rect) s_gfx_rect(x0, top, x1 - x0, box.fontSize + 5, 0xB4D5FE);
        }
        if (s_text_render && b > a) s_text_render(shownText(box, value.substr(a, b - a)), g.textX - dx, baseline, box.color, box.fontSize, &box);
        // The caret
        size_t caret = selection.caret();
        bool onLine = caret >= a && caret <= b && (caret < b || i + 1 == lines.size() || caret != lines[i + 1].first);
        if (focused && s_field.caretVisible && onLine && s_gfx_rect) {
            float x = g.textX + prefixWidth(box, value, a, caret) - dx;
            s_gfx_rect(x, baseline - box.fontSize - 1, 1.0f, box.fontSize + 5, box.color);
        }
    }
    if (s_pop_clip) s_pop_clip();
    return true;
}

}  // namespace

void setFocusedTextField(const Zepra::WebCore::DOMElement* field, bool caretVisible) {
    if (field != s_field.element) s_field = {};
    s_field.element = field;
    s_field.caretVisible = caretVisible;
}

size_t textFieldOffsetAt(const LayoutBox& box, float x, float y) {
    if (!isTextField(box)) return 0;
    std::string value = Zepra::WebCore::formControlValue(box.domElement);
    FieldGeometry g = fieldGeometry(box);
    bool focused = box.domElement == s_field.element;
    float dx = focused ? s_field.scrollX : 0, dy = focused ? s_field.scrollY : 0;
    auto lines = fieldLines(value, g.multiline);
    float firstTop = g.baseline - box.fontSize - 2 - dy;
    long index = static_cast<long>(std::floor((y - firstTop) / g.lineHeight));
    size_t line = static_cast<size_t>(std::clamp(index, 0L, static_cast<long>(lines.size()) - 1));
    const auto& [a, b] = lines[line];
    // The character boundary nearest to x
    size_t best = a;
    float bestDistance = FLT_MAX;
    for (size_t offset = a;; offset = Zepra::WebCore::nextCharacter(value, offset)) {
        float distance = std::fabs(g.textX + prefixWidth(box, value, a, offset) - dx - x);
        if (distance < bestDistance) {
            best = offset;
            bestDistance = distance;
        }
        if (offset >= b) break;
    }
    return best;
}

// =============================================================================
// OVERFLOW AND SCROLL CONTAINERS
// =============================================================================

namespace {

bool clipsAxis(int overflow) { return overflow != kOverflowVisible; }

// Visible computes to auto when the other axis is neither visible nor clip
// (CSS Overflow 3, 3.1)
int usedOverflow(int self, int other) {
    if (self == kOverflowVisible && other != kOverflowVisible && other != kOverflowClip) return kOverflowAuto;
    return self;
}

// The paint clip in force (screen coordinates), for link hit boxes: a link
// scrolled out of its container must not be clickable where it would be
struct ClipRect {
    float x0, y0, x1, y1;
    float radius = 0;  // the clipping box's inner corner radius (rounded clip)
    // Corners that differ: the four inner radii (top-left, top-right,
    // bottom-right, bottom-left), horizontal and then vertical; `radius` is
    // then 0
    bool uneven = false;
    float radii[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    // The box the corners are of (the clip may be cut to an outer one)
    float left = 0, top = 0, right = 0, bottom = 0;
};

// The used radii of a box's corners (CSS Backgrounds 3 §5.5): percentages
// are of its width and height, and radii that would overlap along a side
// are all scaled down together. borderRadius becomes the largest radius of a
// circle inside them, which is what draws a box whose corners are alike.
void resolveCornerRadii(const LayoutBox& box) {
    box.ellipticRadii = false;
    // (the declared radius where there is one: borderRadius is what the last
    // paint fitted to the box, which may have been smaller, or an image
    // still without a height)
    const bool declared = !box.unevenRadii && box.cornerRadius[0] > 0;
    if (!box.unevenRadii && !declared && box.borderRadius <= 0 && box.borderRadiusPercent <= 0) {
        for (int i = 0; i < 4; i++) box.usedCornerRadius[i] = box.usedCornerRadiusY[i] = 0;
        return;
    }
    for (int i = 0; i < 4; i++) {
        const float percent = box.unevenRadii ? box.cornerRadiusPercent[i] : box.borderRadiusPercent;
        const float px = box.unevenRadii || declared ? box.cornerRadius[i] : box.borderRadius;
        const bool own = box.cornerRadiusY[i] >= 0;
        const float percentY = own ? box.cornerRadiusPercentY[i] : percent;
        box.usedCornerRadius[i] = percent > 0 ? box.width * percent / 100.0f : px;
        box.usedCornerRadiusY[i] = percentY > 0 ? box.height * percentY / 100.0f : own ? box.cornerRadiusY[i] : px;
    }
    fitCornerRadii(box.width, box.height, box.usedCornerRadius, box.usedCornerRadiusY);
    float largest = 0;
    for (int i = 0; i < 4; i++) {
        largest = std::max(largest, std::min(box.usedCornerRadius[i], box.usedCornerRadiusY[i]));
        if (std::fabs(box.usedCornerRadius[i] - box.usedCornerRadiusY[i]) > 0.5f) box.ellipticRadii = true;
    }
    box.borderRadius = largest;
}

// The inner radii of a clipping box's corners, horizontal then vertical:
// each used radius less the border on its side. False when none is rounded.
bool innerClipRadii(const LayoutBox& box, float radii[8]) {
    resolveCornerRadii(box);
    const float across[4] = {box.borderLeft, box.borderRight, box.borderRight, box.borderLeft};
    const float down[4] = {box.borderTop, box.borderTop, box.borderBottom, box.borderBottom};
    bool any = false;
    for (int i = 0; i < 4; i++) {
        radii[i] = std::max(0.0f, box.usedCornerRadius[i] - across[i]);
        radii[i + 4] = std::max(0.0f, box.usedCornerRadiusY[i] - down[i]);
        if (radii[i] <= 0.5f || radii[i + 4] <= 0.5f) radii[i] = radii[i + 4] = 0;
        any = any || radii[i] > 0;
    }
    return any;
}

// The rounding a clipping box gives `clip`, whose padding box is the
// rectangle given. One without any keeps that of the clip around it.
void roundClip(const LayoutBox& box, float left, float top, float right, float bottom, const ClipRect* outer, ClipRect& clip) {
    float radii[8];
    if (!innerClipRadii(box, radii)) {
        if (outer && (outer->uneven || outer->radius > 0)) {
            clip.radius = outer->radius;
            clip.uneven = outer->uneven;
            std::copy(outer->radii, outer->radii + 8, clip.radii);
            clip.left = outer->left;
            clip.top = outer->top;
            clip.right = outer->right;
            clip.bottom = outer->bottom;
        }
        return;
    }
    clip.left = left;
    clip.top = top;
    clip.right = right;
    clip.bottom = bottom;
    bool alike = true;
    for (int i = 1; i < 8; i++) alike = alike && std::fabs(radii[i] - radii[0]) < 0.01f;
    if (alike) {
        clip.radius = radii[0];
    } else {
        clip.uneven = true;
        std::copy(radii, radii + 8, clip.radii);
    }
}
thread_local std::vector<ClipRect> t_clipStack;

bool insideClip(float& x, float& y, float& w, float& h) {
    if (t_clipStack.empty()) return true;
    const ClipRect& c = t_clipStack.back();
    float x0 = std::max(x, c.x0), y0 = std::max(y, c.y0);
    float x1 = std::min(x + w, c.x1), y1 = std::min(y + h, c.y1);
    if (x1 <= x0 || y1 <= y0) return false;
    x = x0; y = y0; w = x1 - x0; h = y1 - y0;
    return true;
}

struct Extent {
    float right = 0, bottom = 0;
    void add(float x, float y) {
        right = std::max(right, x);
        bottom = std::max(bottom, y);
    }
};

// Bottom-right corner of the furthest border box in `box`'s content,
// relative to `box`'s border-box origin. A clipping box counts with its own
// size: its content is scrolled inside it. Transformed boxes count where
// they appear (CSS Overflow 3 §2.2): `outer` is the transforms around `box`.
// `laidOut` is where the content was placed: a scroller's end padding comes
// after that, not after where a transform moves it.
void contentExtent(const LayoutBox& box, float x, float y, Extent& seen, Extent& laidOut, const Affine* outer = nullptr) {
    for (const LayoutBox& child : box.children) {
        if (child.type == LayoutType::None || child.positionType == 3) continue;  // fixed: viewport's
        const float cx = x + child.x, cy = y + child.y;
        const Affine* around = outer;
        Affine own;
        if (!child.transform.empty() && boxTransform(child, cx, cy, own)) {
            if (outer) own = *outer * own;
            around = &own;
        }
        float left = cx, top = cy, w = child.width, h = child.height;
        if (around) around->mapRect(left, top, w, h);
        seen.add(left + w, top + h);
        if (!outer && (!around || child.positionType != 2)) laidOut.add(cx + child.width, cy + child.height);
        if (!clipsContent(child)) contentExtent(child, cx, cy, seen, laidOut, around);
    }
}

}  // namespace

bool sharesSpace(const LayoutBox& box) {
    return box.preserve3d && box.opacity >= 0.999f && box.filter.empty() && box.maskGradient.empty() &&
           box.clipPath.empty() && box.blendMode == 0 && !clipsContent(box);
}

bool clipsContent(const LayoutBox& box) {
    if (!box.domElement || box.anonymous) return false;
    if (box.type == LayoutType::Inline || box.type == LayoutType::Text || box.type == LayoutType::None ||
        box.type == LayoutType::TableRow || box.type == LayoutType::TableRowGroup) return false;
    return clipsAxis(box.overflowX) || clipsAxis(box.overflowY);
}

bool takesPointerAt(const LayoutBox& box, float x, float y) {
    return !box.pointerEventsNone && !box.visibilityHidden && x >= box.screenX && x < box.screenX + box.width &&
           y >= box.screenY && y < box.screenY + box.height;
}

bool isScrollContainer(const LayoutBox& box) {
    return clipsContent(box) && !(box.overflowX == kOverflowClip && box.overflowY == kOverflowClip);
}

bool userScrollableX(const LayoutBox& box) {
    int o = usedOverflow(box.overflowX, box.overflowY);
    return isScrollContainer(box) && (o == kOverflowScroll || o == kOverflowAuto);
}

bool userScrollableY(const LayoutBox& box) {
    int o = usedOverflow(box.overflowY, box.overflowX);
    return isScrollContainer(box) && (o == kOverflowScroll || o == kOverflowAuto);
}

ScrollOffset ElementScrollOffsets::get(const Zepra::WebCore::DOMElement* element) const {
    for (const auto& [el, offset] : offsets_) {
        if (el == element) return offset;
    }
    return {};
}

void ElementScrollOffsets::set(const Zepra::WebCore::DOMElement* element, ScrollOffset offset) {
    for (auto& entry : offsets_) {
        if (entry.first == element) {
            if (entry.second.x != offset.x || entry.second.y != offset.y) noteScrolled(element);
            entry.second = offset;
            return;
        }
    }
    if (offset.x != 0 || offset.y != 0) {
        offsets_.push_back({element, offset});
        noteScrolled(element);
    }
}

std::vector<const Zepra::WebCore::DOMElement*> ElementScrollOffsets::takeScrolled() {
    std::vector<const Zepra::WebCore::DOMElement*> out;
    out.swap(scrolled_);
    return out;
}

const Zepra::WebCore::DOMElement* ElementScrollOffsets::nextScrolled() {
    if (scrolled_.empty()) return nullptr;
    const Zepra::WebCore::DOMElement* element = scrolled_.front();
    scrolled_.erase(scrolled_.begin());
    return element;
}

void ElementScrollOffsets::prune(const LayoutBox& root, const Zepra::WebCore::DOMDocument* document) {
    if (offsets_.empty()) return;
    // (the elements are all alive: a destroyed one is forgotten at once)
    auto elsewhere = [document](const Zepra::WebCore::DOMElement* element) {
        return document && element->ownerDocument() != document;
    };
    std::vector<const Zepra::WebCore::DOMElement*> live;
    std::vector<const LayoutBox*> stack{&root};
    while (!stack.empty()) {
        const LayoutBox* box = stack.back();
        stack.pop_back();
        if (isScrollContainer(*box)) live.push_back(box->domElement);
        for (const LayoutBox& child : box->children) stack.push_back(&child);
    }
    offsets_.erase(std::remove_if(offsets_.begin(), offsets_.end(),
                                  [&](const auto& entry) {
                                      return std::find(live.begin(), live.end(), entry.first) == live.end() &&
                                             !elsewhere(entry.first);
                                  }),
                   offsets_.end());
    // An element that stopped being a scroll container gets no event
    scrolled_.erase(std::remove_if(scrolled_.begin(), scrolled_.end(),
                                   [&](const auto* element) {
                                       return std::find(live.begin(), live.end(), element) == live.end() &&
                                              !elsewhere(element);
                                   }),
                    scrolled_.end());
}

ElementScrollOffsets& elementScrollOffsets() {
    // Never destroyed: elements that go at exit still tell it (forget())
    static auto* offsets = new ElementScrollOffsets;
    return *offsets;
}

void scrollableSize(const LayoutBox& box, float& width, float& height) {
    float padX = box.borderLeft, padY = box.borderTop;
    float padW = std::max(0.0f, box.width - box.borderLeft - box.borderRight);
    float padH = std::max(0.0f, box.height - box.borderTop - box.borderBottom);
    Extent seen{padX, padY}, laidOut{padX, padY};
    contentExtent(box, 0, 0, seen, laidOut);
    width = std::max({padW, seen.right - padX, laidOut.right - padX + (laidOut.right > padX ? box.paddingRight : 0)});
    height = std::max({padH, seen.bottom - padY, laidOut.bottom - padY + (laidOut.bottom > padY ? box.paddingBottom : 0)});
}

float pageContentHeight(const LayoutBox& root) {
    Extent seen, laidOut;
    contentExtent(root, 0, 0, seen, laidOut);
    // The root box is body's: the page starts above its margin and ends below it
    return root.y + std::max(root.height + std::max(0.0f, root.marginBottom), seen.bottom);
}

ScrollOffset maxScrollOffset(const LayoutBox& box) {
    if (!isScrollContainer(box)) return {};
    float w = 0, h = 0;
    scrollableSize(box, w, h);
    float padW = std::max(0.0f, box.width - box.borderLeft - box.borderRight);
    float padH = std::max(0.0f, box.height - box.borderTop - box.borderBottom);
    // Only the axes that clip scroll (overflow-x: hidden; overflow-y: visible
    // still makes y auto, see usedOverflow)
    ScrollOffset max;
    if (usedOverflow(box.overflowX, box.overflowY) != kOverflowVisible) max.x = std::max(0.0f, w - padW);
    if (usedOverflow(box.overflowY, box.overflowX) != kOverflowVisible) max.y = std::max(0.0f, h - padH);
    return max;
}

ScrollOffset scrollOffsetOf(const LayoutBox& box) {
    if (!isScrollContainer(box)) return {};
    ScrollOffset stored = elementScrollOffsets().get(box.domElement);
    if (stored.x == 0 && stored.y == 0) return stored;
    ScrollOffset max = maxScrollOffset(box);
    return {std::clamp(stored.x, 0.0f, max.x), std::clamp(stored.y, 0.0f, max.y)};
}

bool scrollContainerTo(const LayoutBox& box, float x, float y) {
    if (!isScrollContainer(box)) return false;
    if (!std::isfinite(x)) x = 0;
    if (!std::isfinite(y)) y = 0;
    ScrollOffset max = maxScrollOffset(box);
    elementScrollOffsets().set(box.domElement, {std::clamp(x, 0.0f, max.x), std::clamp(y, 0.0f, max.y)});
    return true;
}

const LayoutBox* userScrollContainerAt(const LayoutBox& root, float x, float y, float dx, float dy) {
    const LayoutBox* found = nullptr;
    // Depth-first along every box under the point; a deeper match wins, and
    // the content of a clipping box is only reached through the box itself
    std::vector<const LayoutBox*> stack{&root};
    while (!stack.empty()) {
        const LayoutBox* box = stack.back();
        stack.pop_back();
        if (box->type == LayoutType::None) continue;
        bool inside = x >= box->screenX && x < box->screenX + box->width &&
                      y >= box->screenY && y < box->screenY + box->height;
        if (clipsContent(*box) && !inside) continue;
        if (inside && box != &root && isScrollContainer(*box)) {
            ScrollOffset at = scrollOffsetOf(*box), max = maxScrollOffset(*box);
            bool canX = userScrollableX(*box) && ((dx > 0 && at.x < max.x) || (dx < 0 && at.x > 0));
            bool canY = userScrollableY(*box) && ((dy > 0 && at.y < max.y) || (dy < 0 && at.y > 0));
            if (canX || canY) found = box;
        }
        // Later siblings paint on top: visit them last so they win
        for (auto it = box->children.rbegin(); it != box->children.rend(); ++it) stack.push_back(&*it);
    }
    return found;
}

std::string cssUrl(const std::string& value) {
    size_t i = value.find("url(");
    if (i == std::string::npos) return "";
    i = value.find_first_not_of(" \t\n\r\f", i + 4);
    if (i == std::string::npos) return "";
    // A quoted URL ends at its own quote: a data: SVG may hold ')', and the
    // same quote escaped (CSS Syntax 3 §4.3.5, §4.3.6)
    const bool quoted = value[i] == '"' || value[i] == '\'';
    const char end = quoted ? value[i++] : ')';
    std::string url;
    while (i < value.size() && value[i] != end) {
        if (value[i] == '\\') Zepra::WebCore::appendCssEscape(value, i, url);
        else url += value[i++];
    }
    if (i >= value.size()) return "";
    // (a URL has no white space around it)
    const size_t a = url.find_first_not_of(" \t\n\r\f");
    const size_t b = url.find_last_not_of(" \t\n\r\f");
    return a == std::string::npos ? "" : url.substr(a, b - a + 1);
}

// Set rendering callbacks
void setLayoutCallbacks(
    void (*gfx_rect)(float, float, float, float, uint32_t),
    void (*gfx_border)(float, float, float, float, uint32_t, float),
    void (*text_render)(const std::string&, float, float, uint32_t, float, const LayoutBox*),
    float (*text_width)(const std::string&, float, const LayoutBox*),
    void (*register_link)(float, float, float, float, const std::string&, const std::string&),
    void (*gfx_texture)(float, float, float, float, uint32_t),
    void (*gfx_line)(float, float, float, float, uint32_t, float)
) {
    s_gfx_rect = gfx_rect;
    s_gfx_border = gfx_border;
    s_text_render = text_render;
    s_text_width = text_width;
    s_raw_register_link = register_link;
    s_register_link = register_link ? registerScreenLink : nullptr;
    s_gfx_texture = gfx_texture;
    s_gfx_line = gfx_line;
}

void setLayoutCallbacks2(
    void (*gfx_rrect)(float, float, float, float, float, uint32_t, uint8_t),
    void (*gfx_gradient)(float, float, float, float, uint32_t, uint32_t),
    void (*gfx_svg)(float, float, float, float, const std::string&, const std::string&, uint32_t),
    void (*gfx_hgradient)(float, float, float, float, uint32_t, uint32_t)
) {
    s_gfx_rrect = gfx_rrect;
    s_gfx_gradient = gfx_gradient;
    s_gfx_svg = gfx_svg;
    s_gfx_hgradient = gfx_hgradient;
}

static void (*s_gfx_blend_fill)(float, float, float, float, float, uint32_t, uint8_t, uint8_t) = nullptr;

void setBlendFillCallback(void (*gfx_blend_fill)(float, float, float, float, float, uint32_t, uint8_t, uint8_t)) {
    s_gfx_blend_fill = gfx_blend_fill;
}

static void (*s_gfx_shadow)(float, float, const ShadowBox&, const BoxShadow&) = nullptr;

void setShadowPaintCallback(void (*gfx_shadow)(float, float, const ShadowBox&, const BoxShadow&)) {
    s_gfx_shadow = gfx_shadow;
}

// The box's outer (inset = false) or inset shadows, bottom one first
static void paintShadows(const LayoutBox& box, float x, float y, bool inset) {
    if (!s_gfx_shadow || box.boxShadow.empty() || box.boxShadow == "none") return;
    std::vector<BoxShadow> shadows = parseBoxShadow(box.boxShadow, box.color, box.fontSize);
    if (shadows.empty()) return;
    ShadowBox sb;
    sb.width = box.width;
    sb.height = box.height;
    sb.borderTop = box.borderTop;
    sb.borderRight = box.borderRight;
    sb.borderBottom = box.borderBottom;
    sb.borderLeft = box.borderLeft;
    sb.radius = box.borderRadius;
    if (box.unevenRadii || box.ellipticRadii) {
        for (int i = 0; i < 4; i++) {
            sb.radiusX[i] = box.usedCornerRadius[i];
            sb.radiusY[i] = box.usedCornerRadiusY[i];
        }
    }
    for (size_t i = shadows.size(); i-- > 0;) {
        if (shadows[i].inset == inset) s_gfx_shadow(x, y, sb, shadows[i]);
    }
}

static void (*s_text_shadow)(const std::string&, float, float, float, const LayoutBox&, const BoxShadow&) = nullptr;

void setTextShadowCallback(void (*text_shadow)(const std::string&, float, float, float, const LayoutBox&,
                                               const BoxShadow&)) {
    s_text_shadow = text_shadow;
}

static void (*s_gfx_raster)(const std::string&, float, float, int, int,
                            const std::function<bool(std::vector<uint8_t>&)>&) = nullptr;

void setRasterCallback(void (*gfx_raster)(const std::string&, float, float, int, int,
                                          const std::function<bool(std::vector<uint8_t>&)>&)) {
    s_gfx_raster = gfx_raster;
}

void setGradientPaintCallback(void (*gfx_gradient_bg)(float, float, const GradientBackground&)) {
    s_gfx_gradient_bg = gfx_gradient_bg;
}

void setCanvasPaintCallback(void (*gfx_canvas)(float, float, float, float, Zepra::WebCore::DOMElement*)) {
    s_gfx_canvas = gfx_canvas;
}

// =============================================================================
// VIEWPORT
// =============================================================================

static float s_viewportW = 0;
static float s_viewportH = 0;
// Where the root box sits inside the viewport (the browser's page gutter)
static float s_rootOffsetX = 0;
static float s_rootOffsetY = 0;
static float s_scrollbarW = 0;

void setLayoutViewport(float width, float height, float rootOffsetX, float rootOffsetY, float scrollbarWidth) {
    s_viewportW = width;
    s_viewportH = height;
    s_rootOffsetX = rootOffsetX;
    s_rootOffsetY = rootOffsetY;
    s_scrollbarW = scrollbarWidth;
    setTransformViewport(layoutViewportWidth(), layoutViewportHeight());
}

float layoutViewportWidth() { return s_viewportW > 0 ? s_viewportW : (float)g_width; }
float layoutViewportHeight() { return s_viewportH > 0 ? s_viewportH : (float)g_height; }

// =============================================================================
// LAYOUT ALGORITHM
// =============================================================================

// Content that is this much wider than the line still fits it: widths are
// sums of float glyph advances, and a shrink-to-fit box exactly as wide as
// its content must not wrap its last word from rounding
static constexpr float kLineFitSlop = 0.01f;

// Restores what a layout pass overwrites to the values the box was built
// with (recording them on the first pass)
static void resetLayoutState(LayoutBox& box) {
    box.laidPass = 0;
    if (!box.specSaved) {
        box.specSaved = true;
        box.specType = box.type;
        box.specWidth = box.width;
        box.specHeight = box.height;
        box.specMarginTop = box.marginTop;
        box.specMarginRight = box.marginRight;
        box.specMarginBottom = box.marginBottom;
        box.specMarginLeft = box.marginLeft;
    } else {
        box.type = box.specType;
        box.width = box.specWidth;
        box.height = box.specHeight;
        box.marginTop = box.specMarginTop;
        box.marginRight = box.specMarginRight;
        box.marginBottom = box.specMarginBottom;
        box.marginLeft = box.specMarginLeft;
    }
    for (auto& child : box.children) resetLayoutState(child);
}

// Lays a flex item out again at a given border-box width (its fit-content
// or flexed width), as a block filling exactly that width
static void layoutAtWidth(LayoutBox& item, float width) { layoutBoxAtSize(item, width, -1); }

// The layout pass the results cached on boxes belong to
static uint32_t s_layoutPass = 0;
static thread_local float s_percentHeightBase = -1;

void layoutBoxAtSize(LayoutBox& item, float width, float height) {
    width = std::max(0.0f, width);
    if (s_layoutPass != 0 && item.laidPass == s_layoutPass && item.laidWidth == width &&
        item.laidGivenHeight == height && item.laidBase == s_percentHeightBase) {
        // Laid out like this already, and nothing inside moved since
        item.type = item.specType;
        item.marginTop = item.specMarginTop; item.marginRight = item.specMarginRight;
        item.marginBottom = item.specMarginBottom; item.marginLeft = item.specMarginLeft;
        item.width = width;
        setUsedHeight(item, item.laidHeight);
        return;
    }
    resetLayoutState(item);
    LayoutType type = item.type;
    LayoutLength cssWidth = item.cssWidth, cssMinWidth = item.cssMinWidth, cssMaxWidth = item.cssMaxWidth;
    LayoutLength cssHeight = item.cssHeight, cssMinHeight = item.cssMinHeight, cssMaxHeight = item.cssMaxHeight;
    bool mla = item.marginLeftAuto, mra = item.marginRightAuto;
    int sizing = item.boxSizing;

    if (!isBlockLevel(type)) item.type = LayoutType::Block;
    // As a length, so neither aspect-ratio nor negative margins change it
    const float edges = item.paddingLeft + item.paddingRight + item.borderLeft + item.borderRight;
    item.cssWidth = LayoutLength::px(sizing == 1 || height >= 0 ? width : width - edges);
    item.cssMinWidth = item.cssMaxWidth = LayoutLength::none();
    item.marginLeftAuto = item.marginRightAuto = false;
    if (height >= 0) {
        item.cssHeight = LayoutLength::px(height);
        item.cssMinHeight = item.cssMaxHeight = LayoutLength::none();
        item.boxSizing = 1;
        item.height = height;
    }
    layoutBlock(item, width + item.marginLeft + item.marginRight, 0);

    item.type = type;
    item.cssWidth = cssWidth; item.cssMinWidth = cssMinWidth; item.cssMaxWidth = cssMaxWidth;
    item.cssHeight = cssHeight; item.cssMinHeight = cssMinHeight; item.cssMaxHeight = cssMaxHeight;
    item.marginLeftAuto = mla; item.marginRightAuto = mra;
    item.boxSizing = sizing;
    item.width = width;
    if (height >= 0) setUsedHeight(item, height);
    item.laidPass = s_layoutPass;
    item.laidWidth = width;
    item.laidGivenHeight = height;
    item.laidHeight = item.height;
    item.laidBase = s_percentHeightBase;
}

float boxContentHeight(LayoutBox& box, float width) {
    if (s_layoutPass != 0 && box.measuredPass == s_layoutPass && box.measuredWidth == width &&
        box.measuredBase == s_percentHeightBase)
        return box.measuredHeight;
    LayoutLength cssHeight = box.cssHeight, cssMinHeight = box.cssMinHeight, cssMaxHeight = box.cssMaxHeight;
    float specHeight = box.specHeight, ownHeight = box.height;
    const bool control = box.isInput || box.isSelect;  // their default size is in `height`
    if (!control) {
        box.cssHeight = box.cssMinHeight = box.cssMaxHeight = LayoutLength::none();
        box.specHeight = 0;
        if (!box.specSaved) box.height = 0;
    }
    box.laidPass = 0;
    layoutBoxAtSize(box, width, -1);
    const bool ownAuto = !cssHeight.isSet() || cssHeight.isAuto();
    const bool limits = (cssMinHeight.isSet() && !cssMinHeight.isAuto()) || (cssMaxHeight.isSet() && !cssMaxHeight.isAuto());
    // The layout stands as the box's own only where its height has no say
    if (!ownAuto || limits) box.laidPass = 0;
    box.cssHeight = cssHeight; box.cssMinHeight = cssMinHeight; box.cssMaxHeight = cssMaxHeight;
    if (!control) box.specHeight = specHeight;
    (void)ownHeight;
    box.measuredPass = s_layoutPass;
    box.measuredWidth = width;
    box.measuredBase = s_percentHeightBase;
    box.measuredHeight = box.height;
    return box.measuredHeight;
}

bool usesDefiniteHeight(const LayoutBox& box) {
    if (box.specType == LayoutType::Flex || box.specType == LayoutType::Grid || box.type == LayoutType::Flex ||
        box.type == LayoutType::Grid || box.alignContent)
        return true;
    for (const LayoutBox& child : box.children) {
        if (child.type == LayoutType::None || child.positionType == 2 || child.positionType == 3) continue;
        if (child.cssHeight.isPercent() || child.cssMinHeight.isPercent() || child.cssMaxHeight.isPercent()) return true;
        if (child.anonymous && usesDefiniteHeight(child)) return true;
    }
    return false;
}

bool usedWidth(const LayoutBox& box, const LayoutLength& length, float containingWidth, float& width) {
    if (!length.isSet()) return false;
    const float edges = box.paddingLeft + box.paddingRight + box.borderLeft + box.borderRight;
    if (length.isKeyword()) {
        const float stretch = containingWidth - box.marginLeft - box.marginRight;
        if (length.unit == LayoutLength::Unit::Stretch) {
            width = std::max(edges, stretch);
            return true;
        }
        float cmin, cmax;
        contentWidths(box, cmin, cmax);
        width = length.unit == LayoutLength::Unit::MinContent ? cmin
              : length.unit == LayoutLength::Unit::MaxContent ? cmax
              : std::min(cmax, std::max(cmin, stretch));
        return true;
    }
    if (length.isAuto()) return false;
    float v = length.resolve(containingWidth, box.fontSize, layoutViewportWidth(), layoutViewportHeight());
    width = std::max(edges, box.boxSizing == 1 ? v : v + edges);
    if (box.type == LayoutType::Table) width = std::max(width, tableMinWidth(box));
    return true;
}

bool usedHeight(const LayoutBox& box, const LayoutLength& length, float containingHeight, float& height) {
    if (!length.isSet() || length.isAuto() || (length.isPercent() && containingHeight < 0)) return false;
    const float edges = box.paddingTop + box.paddingBottom + box.borderTop + box.borderBottom;
    float v = length.resolve(containingHeight, box.fontSize, layoutViewportWidth(), layoutViewportHeight());
    height = std::max(edges, box.boxSizing == 1 ? v : v + edges);
    return true;
}

void layoutAtomicInline(LayoutBox& box, float containingWidth) {
    const PercentHeightsScope heights(box, s_percentHeightBase);
    if (box.isImage) {
        imageSize(box, containingWidth, box.width, box.height);
        return;
    }
    if (box.isInput || box.isSelect) {
        // Form controls have the size they were given unless CSS sets one
        if (box.width == 0) box.width = 200;
        if (box.height == 0) box.height = std::max(24.0f, box.fontSize + 8);
        float v;
        if (usedWidth(box, box.cssWidth, containingWidth, v)) box.width = v;
        if (usedWidth(box, box.cssMaxWidth, containingWidth, v)) box.width = std::min(box.width, v);
        if (usedWidth(box, box.cssMinWidth, containingWidth, v)) box.width = std::max(box.width, v);
        if (usedHeight(box, box.cssHeight, -1, v)) box.height = v;
        if (usedHeight(box, box.cssMaxHeight, -1, v)) box.height = std::min(box.height, v);
        if (usedHeight(box, box.cssMinHeight, -1, v)) box.height = std::max(box.height, v);
        if (!box.children.empty()) layoutBoxAtSize(box, box.width, box.height);
        return;
    }
    float width;
    if (!usedWidth(box, box.cssWidth, containingWidth, width)) {
        // Shrink to fit (CSS 2.1 §10.3.5, §10.3.9)
        float cmin, cmax;
        contentWidths(box, cmin, cmax);
        const float available = containingWidth - box.marginLeft - box.marginRight;
        width = std::min(cmax, std::max(cmin, available));
        float h;
        if (box.aspectRatio > 0 && usedHeight(box, box.cssHeight, -1, h)) {
            const float edgesH = box.paddingLeft + box.paddingRight + box.borderLeft + box.borderRight;
            const float edgesV = box.paddingTop + box.paddingBottom + box.borderTop + box.borderBottom;
            width = box.boxSizing == 1 ? h * box.aspectRatio : (h - edgesV) * box.aspectRatio + edgesH;
        }
    }
    float limit;
    if (usedWidth(box, box.cssMaxWidth, containingWidth, limit)) width = std::min(width, limit);
    if (usedWidth(box, box.cssMinWidth, containingWidth, limit)) width = std::max(width, limit);
    layoutBoxAtSize(box, width, -1);
}

float deferredLength(int math, float percentBase) { return Zepra::WebCore::evaluateDeferredMath(math, percentBase); }

float layoutFixedWidth() { return layoutViewportWidth() - s_scrollbarW; }

float nextTabStop(const LayoutBox& run, float x) {
    const float space = measureTextWidth(" ", run.fontSize, &run);
    const float tab = run.tabSize < 0 ? -run.tabSize : run.tabSize * space;
    if (tab <= 0) return x;
    float stop = (std::floor(x / tab + 0.001f) + 1) * tab;
    if (stop - x < space / 2) stop += tab;
    return stop;
}

float textRunWidth(const LayoutBox& run, size_t start, size_t end, float x) {
    const float from = x;
    for (size_t i = start; i < end;) {
        const size_t tab = run.preserveSpaces ? std::min(run.text.find('\t', i), end) : end;
        if (tab > i) x += measureTextWidth(run.text.substr(i, tab - i), run.fontSize, &run);
        if (tab < end) x = nextTabStop(run, x);
        i = tab + 1;
    }
    return x - from;
}

void layoutBoxAtWidth(LayoutBox& box, float width) { layoutAtWidth(box, width); }

// Whether the picture of an <img> is not there: the image loader leaves its
// state in the box's text, "[IMG: Loading...]" or the reason it failed
static bool imageMarker(const LayoutBox& img) { return img.text.compare(0, 5, "[IMG:") == 0; }
static bool imageLoading(const LayoutBox& img) { return img.text == "[IMG: Loading...]"; }

void imageSize(const LayoutBox& img, float containingWidth, float& width, float& height) {
    float vpW = layoutViewportWidth(), vpH = layoutViewportHeight();
    float edgesW = img.paddingLeft + img.paddingRight + img.borderLeft + img.borderRight;
    float edgesH = img.paddingTop + img.paddingBottom + img.borderTop + img.borderBottom;
    // Content-box length, or false when it is auto (a percentage height has
    // no definite container height to resolve against)
    auto resolve = [&](const LayoutLength& len, bool horizontal, float& out) {
        if (!len.isSet() || len.isAuto()) return false;
        if (len.isPercent() && (!horizontal || containingWidth <= 0)) return false;
        out = len.resolve(containingWidth, img.fontSize, vpW, vpH);
        if (img.boxSizing == 1) out -= horizontal ? edgesW : edgesH;
        out = std::max(0.0f, out);
        return true;
    };

    float w = 0, h = 0;
    bool hasW = resolve(img.cssWidth, true, w);
    bool hasH = resolve(img.cssHeight, false, h);
    const bool pending = imageMarker(img);   // not loaded, or failed
    float ratio = (img.naturalWidth > 0 && img.naturalHeight > 0) ? img.naturalWidth / img.naturalHeight : 0;
    if (pending && ratio <= 0) ratio = img.expectedRatio;
    // aspect-ratio stands above the picture's own (CSS Sizing 4 §5.1); it is
    // of the box that box-sizing names
    const bool ownRatio = img.aspectRatio > 0;
    if (ownRatio) ratio = img.aspectRatio;
    else if (img.noNaturalRatio) ratio = 0;
    const float outerW = ownRatio && img.boxSizing == 1 ? edgesW : 0, outerH = ownRatio && img.boxSizing == 1 ? edgesH : 0;
    auto heightFor = [&](float width) { return std::max(0.0f, (width + outerW) / ratio - outerH); };
    auto widthFor = [&](float height) { return std::max(0.0f, (height + outerH) * ratio - outerW); };
    if (!hasW && !hasH) {
        if (ratio > 0 && img.naturalRatioOnly) {
            // (nothing to fill while intrinsic widths are measured: 0)
            w = std::max(0.0f, containingWidth - img.marginLeft - img.marginRight - edgesW);
            h = heightFor(w);
        } else if (img.naturalWidth > 0 && img.naturalHeight > 0) {
            w = img.naturalWidth;
            h = ownRatio ? heightFor(w) : img.naturalHeight;
        } else if (pending && !img.placeholder.empty() && !imageLoading(img)) {
            // Not there: as big as the text that stands for it (nothing
            // while it may still come)
            w = measureTextWidth(img.placeholder, img.fontSize, &img);
            h = img.fontSize + 4;
        }
    } else if (!hasW) {
        w = ratio > 0 ? widthFor(h) : img.noNaturalRatio ? img.naturalWidth : pending ? 0 : h;
    } else if (!hasH) {
        h = ratio > 0 ? heightFor(w) : img.noNaturalRatio ? img.naturalHeight : pending ? 0 : w;
    }

    // min/max constraints keep the aspect ratio of a dimension that was not given
    float limit;
    if (resolve(img.cssMaxWidth, true, limit) && w > limit) {
        if (!hasH && ratio > 0) h = heightFor(limit);
        w = limit;
    }
    if (resolve(img.cssMinWidth, true, limit) && w < limit) {
        if (!hasH && ratio > 0) h = heightFor(limit);
        w = limit;
    }
    if (resolve(img.cssMaxHeight, false, limit) && h > limit) {
        if (!hasW && ratio > 0) w = widthFor(limit);
        h = limit;
    }
    if (resolve(img.cssMinHeight, false, limit) && h < limit) {
        if (!hasW && ratio > 0) w = widthFor(limit);
        h = limit;
    }
    width = w + edgesW;
    height = h + edgesH;
}

// Whether collapsed white space sits at the start (end) of an inline-level
// box's content: its own text run's, or for an inline element with
// children, its first (last) child's. Atomic inlines (inline-block,
// images) keep their inner white space to themselves.
static bool edgeSpace(const LayoutBox& box, bool atStart) {
    if (atStart ? box.spaceBefore : box.spaceAfter) return true;
    if (box.type != LayoutType::Inline || !box.text.empty() || box.isImage || box.children.empty()) return false;
    const LayoutBox* edge = nullptr;
    for (const auto& child : box.children) {
        if (child.type == LayoutType::None || child.positionType == 2 || child.positionType == 3) continue;
        if (!edge || !atStart) edge = &child;
        if (atStart) break;
    }
    return edge && edgeSpace(*edge, atStart);
}

float inlineSpacing(const LayoutBox& before, const LayoutBox& after) {
    if (edgeSpace(before, false)) return measureTextWidth(" ", before.fontSize, &before);
    if (edgeSpace(after, true)) return measureTextWidth(" ", after.fontSize, &after);
    return 0;
}

bool isBlockLevel(LayoutType type) {
    switch (type) {
        case LayoutType::Block:
        case LayoutType::Flex:
        case LayoutType::Grid:
        case LayoutType::Table:
        case LayoutType::TableRowGroup:
        case LayoutType::TableRow:
        case LayoutType::TableCell:
        case LayoutType::TableCaption:
            return true;
        default:
            return false;
    }
}

// Percentage heights (CSS 2.1 §10.5) resolve against the containing block's
// height when it is definite, else they behave as auto. s_percentHeightBase
// is that height for the boxes layoutBlock is laying out now (-1 when it is
// not definite); each box sets it for its own children.
static float s_rootPercentageBase = -1;

void setRootPercentageBase(float height) { s_rootPercentageBase = height; }
bool percentHeightsAreDefinite() { return s_percentHeightBase >= 0; }

namespace {
struct PercentHeightBaseScope {
    float saved;
    explicit PercentHeightBaseScope(float base) : saved(s_percentHeightBase) { s_percentHeightBase = base; }
    ~PercentHeightBaseScope() { s_percentHeightBase = saved; }
};

// What percentage padding and margins of an inline box's children resolve
// against: the content width of the block around them (an inline box is no
// containing block). -1 outside any block.
static thread_local float s_percentWidthBase = -1;

struct PercentWidthBaseScope {
    float saved;
    explicit PercentWidthBaseScope(float base) : saved(s_percentWidthBase) { s_percentWidthBase = base; }
    ~PercentWidthBaseScope() { s_percentWidthBase = saved; }
};
}  // namespace

// Resolves a box's percentage and viewport-unit padding and margins against
// its containing block width. Margins also become the box's specified ones,
// so a later reset of the layout state keeps them.
void resolveBoxModelLengths(LayoutBox& box, float containingWidth) {
    float vpW = layoutViewportWidth(), vpH = layoutViewportHeight();
    float* padding[4] = {&box.paddingTop, &box.paddingRight, &box.paddingBottom, &box.paddingLeft};
    float* margin[4] = {&box.marginTop, &box.marginRight, &box.marginBottom, &box.marginLeft};
    float* specMargin[4] = {&box.specMarginTop, &box.specMarginRight, &box.specMarginBottom, &box.specMarginLeft};
    float base = std::max(0.0f, containingWidth);
    for (int side = 0; side < 4; ++side) {
        if (box.cssPadding[side].isSet())
            *padding[side] = std::max(0.0f, box.cssPadding[side].resolve(base, box.fontSize, vpW, vpH));
        if (box.cssMargin[side].isSet()) {
            *margin[side] = box.cssMargin[side].resolve(base, box.fontSize, vpW, vpH);
            *specMargin[side] = *margin[side];
        }
    }
}

// The formatting context around the block layoutFlowChild is laying out, and
// what its flow came to. Taken by the next layoutBlock; null for any other.
static thread_local const FlowOrigin* t_flowOrigin = nullptr;
static thread_local FlowResult t_flowResult;

FlowResult layoutFlowChild(LayoutBox& box, float containingWidth, FloatContext& floats, float x, float y) {
    // (x, y): its containing block's content edge and its border box's top
    FlowOrigin origin{&floats, x, y};
    t_flowOrigin = &origin;
    t_flowResult = FlowResult();
    layoutBlock(box, containingWidth, 0);
    t_flowOrigin = nullptr;
    return t_flowResult;
}

float layoutFlowBlock(LayoutBox& box, float containingWidth, FloatContext& floats, float x, float y) {
    CollapsedMargin below;
    if (startsFormattingContext(box)) {
        layoutBlock(box, containingWidth, 0);
    } else {
        below = layoutFlowChild(box, containingWidth, floats, x, y + box.marginTop).after;
    }
    below.add(box.marginBottom);
    return below.total();
}

void contentArea(const LayoutBox& box, float& above, float& below) {
    if (box.fontAscent > 0) {
        above = box.fontAscent;
        below = box.fontDescent;
        return;
    }
    above = box.fontSize + box.halfLeadingShift();
    below = box.lineBoxHeight() - above;
}

void setFontMetricsCallback(bool (*metrics)(const LayoutBox&, float&, float&, float&)) {
    s_font_metrics = metrics;
}

// Every box's font metrics, from the callback
static void applyFontMetrics(LayoutBox& box) {
    float ascent = 0, descent = 0, gap = 0;
    if (box.fontSize > 0 && s_font_metrics(box, ascent, descent, gap)) {
        box.fontAscent = ascent;
        box.fontDescent = descent;
        box.fontLineGap = gap;
    } else {
        box.fontAscent = box.fontDescent = box.fontLineGap = 0;
    }
    if (box.marker) applyFontMetrics(*box.marker);
    for (auto& child : box.children) applyFontMetrics(child);
}

void offsetRelative(LayoutBox& box, float contentWidth, float contentHeight) {
    auto shift = [&](const LayoutLength& l, float base, float& out) {
        if (!l.isSet() || l.isAuto() || (l.isPercent() && base < 0)) return false;
        out = l.resolve(base, box.fontSize, layoutViewportWidth(), layoutViewportHeight());
        return true;
    };
    float d;
    if (shift(box.cssTop, contentHeight, d)) box.y += d;
    else if (shift(box.cssBottom, contentHeight, d)) box.y -= d;
    if (shift(box.cssLeft, contentWidth, d)) box.x += d;
    else if (shift(box.cssRight, contentWidth, d)) box.x -= d;
}

// How many blocks are being laid out inside each other
static thread_local int s_depth = 0;

void layoutBlock(LayoutBox& box, float containingWidth, float startY) {
    const FlowOrigin* outer = t_flowOrigin;
    t_flowOrigin = nullptr;
    const FlowOrigin around = outer ? *outer : FlowOrigin();
    // Guards the stack. Component frameworks nest well past a hundred boxes;
    // each level takes one or two of these frames
    if (s_depth == 0 && !outer && s_font_metrics) applyFontMetrics(box);
    if (++s_depth > 1024) { --s_depth; return; }
    struct DepthGuard { ~DepthGuard() { --s_depth; } } guard;

    // A pass over the whole tree starts from the boxes as built; the root's
    // own percentage padding and margins resolve against the viewport width
    // it is given (everyone else's are resolved by their parent)
    if (s_depth == 1) {
        if (++s_layoutPass == 0) s_layoutPass = 1;
        resetLayoutState(box);
        resolveBoxModelLengths(box, containingWidth);
    }

    box.laidPass = 0;
    for (auto& child : box.children) child.laidPass = 0;
    box.firstBaseline = box.lastBaseline = -1;

    // Percentage heights become lengths against a definite containing block
    // height, or auto (none for the limits) without one; restored when this
    // layout ends, as the box may be laid out again in another context
    const PercentHeightsScope ownHeights(box, s_depth == 1 ? s_rootPercentageBase : s_percentHeightBase);
    // What this box's children's percentages resolve against: its content
    // height when that is specified
    float childBase = -1;
    if (box.cssHeight.isSet() && !box.cssHeight.isAuto()) {
        float h = box.cssHeight.resolve(0, box.fontSize, layoutViewportWidth(), layoutViewportHeight());
        if (box.boxSizing == 1) h -= box.paddingTop + box.paddingBottom + box.borderTop + box.borderBottom;
        childBase = std::max(0.0f, h);
    }
    // An inline box is no containing block: a block inside it (a <div> in a
    // <label> or <a>) takes its percentages from the block around both
    // (nor is an anonymous block: CSS 2.1 §9.2.1.1)
    if ((box.type == LayoutType::Inline && !box.isImage && !box.isInput && !box.isSelect) ||
        (box.anonymous && box.type == LayoutType::Block && childBase < 0)) {
        childBase = s_percentHeightBase;
    }
    PercentHeightBaseScope percentBase(childBase);

    if (box.type == LayoutType::Table) {
        // Rows and cells: the table's width is not known yet, so their
        // percentages take the table's containing block width
        for (auto& child : box.children) resolveBoxModelLengths(child, containingWidth);
        PercentWidthBaseScope widthBase(containingWidth);
        layoutTable(box, containingWidth, startY);
        return;
    }

    if (box.isImage) {
        imageSize(box, containingWidth, box.width, box.height);
        const float free = std::max(0.0f, containingWidth - box.width - box.marginLeft - box.marginRight);
        if (box.marginLeftAuto && box.marginRightAuto) box.marginLeft = box.marginRight = free / 2;
        else if (box.marginLeftAuto) box.marginLeft = free;
        else if (box.marginRightAuto) box.marginRight = free;
        box.x = box.marginLeft;
        box.y = startY + box.marginTop;
        return;
    }

    float vpW = layoutViewportWidth();
    float vpH = layoutViewportHeight();
    
    // Resolve deferred CSS width
    const float edgesW = box.paddingLeft + box.paddingRight + box.borderLeft + box.borderRight;
    const float edgesH = box.paddingTop + box.paddingBottom + box.borderTop + box.borderBottom;
    const bool definiteWidth = usedWidth(box, box.cssWidth, containingWidth, box.width);
    const bool definiteHeight = box.cssHeight.isSet() && !box.cssHeight.isAuto();
    if (definiteWidth) {
        // (a length or a sizing keyword)
    } else if (box.aspectRatio > 0 && definiteHeight) {
        float h;
        usedHeight(box, box.cssHeight, 0, h);
        box.width = box.boxSizing == 1 ? h * box.aspectRatio : (h - edgesH) * box.aspectRatio + edgesW;
    } else if (isBlockLevel(box.type)) {
        // Block and Flex containers fill their containing block width (CSS2 §10.3.3)
        float w = containingWidth - box.marginLeft - box.marginRight;
        box.width = std::max(edgesW, w > 0 ? w : 0.0f);
    }
    
    // Resolve deferred CSS height (container height is 0 for now — auto)
    if (box.cssHeight.isSet() && !box.cssHeight.isAuto()) {
        box.height = box.cssHeight.resolve(0, box.fontSize, vpW, vpH);
        if (box.boxSizing == 0) {
            box.height += edgesH;
        }
        // (border-box: never less than its padding and borders, CSS Sizing 3 §3.3)
        box.height = std::max(box.height, edgesH);
    }
    
    // Apply max, then min width constraints (min wins, CSS 2.1 §10.4)
    if (float maxW; usedWidth(box, box.cssMaxWidth, containingWidth, maxW)) box.width = std::min(box.width, maxW);
    if (float minW; usedWidth(box, box.cssMinWidth, containingWidth, minW)) box.width = std::max(box.width, minW);

    // aspect-ratio gives an auto height (CSS Sizing 4 §5.1); taller content
    // still grows the box below, as min-height: auto does
    if (box.aspectRatio > 0 && !definiteHeight) {
        float h = box.boxSizing == 1 ? box.width / box.aspectRatio : (box.width - edgesW) / box.aspectRatio + edgesH;
        box.height = std::max(h, edgesH);
    }
    
    // Resolve margin: auto (horizontal centering for block elements with explicit width)
    if (box.marginLeftAuto && box.marginRightAuto && box.width > 0 && box.width < containingWidth) {
        float remaining = containingWidth - box.width;
        box.marginLeft = remaining / 2.0f;
        box.marginRight = remaining / 2.0f;
    } else if (box.marginLeftAuto && box.width > 0) {
        box.marginLeft = containingWidth - box.width - box.marginRight;
        if (box.marginLeft < 0) box.marginLeft = 0;
    } else if (box.marginRightAuto && box.width > 0) {
        box.marginRight = containingWidth - box.width - box.marginLeft;
        if (box.marginRight < 0) box.marginRight = 0;
    }
    
    // Position
    box.x = box.marginLeft;
    box.y = startY + box.marginTop;
    
    // Layout children
    float childY = box.paddingTop + box.borderTop;
    float childX = box.paddingLeft + box.borderLeft;
    float contentWidth = box.width - box.paddingLeft - box.paddingRight - box.borderLeft - box.borderRight;
    if (contentWidth < 0) contentWidth = 0;

    // Children's percentage padding and margins: against this box's content
    // width, or, inside an inline box, against the block around it
    float childWidthBase = contentWidth;
    if (box.type == LayoutType::Inline && !box.isImage && !box.isInput && !box.isSelect && s_percentWidthBase >= 0)
        childWidthBase = s_percentWidthBase;
    for (auto& child : box.children) resolveBoxModelLengths(child, childWidthBase);
    PercentWidthBaseScope widthBase(childWidthBase);
    
    // Flex containers: pre-loop pass handles all children at once
    // Pre-resolve min-height for flex justify-content centering
    // cssHeight already resolved at line 93-97. Only apply min-height constraint here.
    if (box.cssMinHeight.isSet() && !box.cssMinHeight.isAuto()) {
        float minH = box.cssMinHeight.resolve(0, box.fontSize, vpW, vpH);
        if (box.boxSizing == 0) minH += box.paddingTop + box.paddingBottom + box.borderTop + box.borderBottom;
        if (box.height < minH) box.height = minH;
    }
    
    FlowResult flow;
    flow.empty = false;
    if (box.type == LayoutType::Grid) {
        childY = layoutGrid(box, contentWidth, childX, childY);
    } else if (box.type == LayoutType::Flex) {
        childY += layoutFlex(box, contentWidth, childX, childY);
    } else {
        // Blocks, floats and lines (layout_flow.cpp)
        FlowOrigin origin;
        if (around.floats && !startsFormattingContext(box)) {
            origin = around;
            origin.x += box.marginLeft;
        }
        const bool inFlow = origin.floats != nullptr;
        flow = layoutFlow(box, contentWidth, childX, childY, origin, inFlow && collapsesThroughTop(box),
                          inFlow && collapsesThroughBottom(box));
        childY = flow.bottom;
    }

    // Calculate height from children (auto height)
    // For auto-height boxes, use children's computed height but never shrink below
    // a pre-resolved min-height (e.g. flex column pre-resolve sets height from min-height)
    float computedHeight = childY + box.paddingBottom + box.borderBottom;
    if (box.cssHeight.isAuto() || !box.cssHeight.isSet()) {
        if (box.height <= 0) {
            box.height = computedHeight;
        } else {
            box.height = std::max(box.height, computedHeight);
        }
    }
    
    // Apply min/max height constraints (accounting for box-sizing)
    if (box.cssMinHeight.isSet() && !box.cssMinHeight.isAuto()) {
        float minH = box.cssMinHeight.resolve(0, box.fontSize, vpW, vpH);
        if (box.boxSizing == 0) minH += box.paddingTop + box.paddingBottom + box.borderTop + box.borderBottom;
        if (box.height < minH) box.height = minH;
    }
    if (box.cssMaxHeight.isSet() && !box.cssMaxHeight.isAuto()) {
        float maxH = box.cssMaxHeight.resolve(0, box.fontSize, vpW, vpH);
        if (box.boxSizing == 0) maxH += edgesH;
        maxH = std::max(maxH, edgesH);
        if (box.height > maxH) box.height = maxH;
    }
    
    // align-content in a block container (CSS Align 3 §5.1.1), and a button's
    // content, which is centred: the content moves as one when the box is
    // taller than it. Overflowing content stays at the start.
    if (box.alignContent && box.type != LayoutType::Flex && box.type != LayoutType::Grid) {
        const float free = box.height - computedHeight;
        const float shift = free <= 0.01f ? 0 : box.alignContent == 2 ? free : box.alignContent == 3 ? free / 2 : 0;
        if (shift > 0) {
            for (auto& child : box.children) {
                child.y += shift;
                child.staticY += shift;
            }
            if (box.firstBaseline >= 0) box.firstBaseline += shift;
            if (box.lastBaseline >= 0) box.lastBaseline += shift;
        }
    }

    // If block has no children but has text (leaf block), ensure minimum height
    if (box.type == LayoutType::Block && box.children.empty() && (!box.text.empty() || box.isInput)) {
        box.height = std::max(box.height, (box.isInput ? box.fontSize + 4 : box.lineBoxHeight()) +
                                              box.paddingTop + box.paddingBottom);
    }
    
    // Relatively positioned children move from their place in the flow.
    // Percentages are of this box's content box; top and bottom ones need
    // its height to be definite (CSS 2.1 §9.4.3)
    for (auto& child : box.children)
        if (child.positionType == 1) offsetRelative(child, contentWidth, childBase);
    t_flowResult = flow;

    // The flow is final: place what is out of it
    if (s_depth == 1) layoutPositioned(box, 0, 0, vpW, vpH);
}

// =============================================================================
// PAINTING
// =============================================================================

namespace {

struct GradientStop {
    uint32_t color;
    float pos;  // 0..1 along the gradient line, or -1 when not given
};

uint32_t lerpColor(uint32_t a, uint32_t b, float t) {
    auto channel = [&](int shift) {
        float va = (float)((a >> shift) & 0xFF), vb = (float)((b >> shift) & 0xFF);
        return (uint32_t)std::lround(va + (vb - va) * t) << shift;
    };
    return channel(16) | channel(8) | channel(0);
}

uint32_t colorAt(const std::vector<GradientStop>& stops, float t) {
    if (t <= stops.front().pos) return stops.front().color;
    for (size_t i = 1; i < stops.size(); i++) {
        if (t <= stops[i].pos) {
            float span = stops[i].pos - stops[i - 1].pos;
            return span > 0 ? lerpColor(stops[i - 1].color, stops[i].color, (t - stops[i - 1].pos) / span)
                            : stops[i].color;
        }
    }
    return stops.back().color;
}

// CSS angle of a linear-gradient direction (0deg = to top, clockwise), or
// false when the token isn't one
bool parseGradientAngle(const std::string& token, float w, float h, float& deg) {
    if (token.compare(0, 3, "to ") == 0) {
        bool top = token.find("top") != std::string::npos, bottom = token.find("bottom") != std::string::npos;
        bool left = token.find("left") != std::string::npos, right = token.find("right") != std::string::npos;
        float dx = right ? 1.0f : left ? -1.0f : 0.0f;
        float dy = bottom ? 1.0f : top ? -1.0f : 0.0f;
        // A corner direction is perpendicular to the diagonal between the
        // other two corners (CSS Images 3 §3.1.1)
        if (dx != 0 && dy != 0) { dx *= h; dy *= w; }
        deg = std::atan2(dx, -dy) * 180.0f / 3.14159265f;
        return true;
    }
    char* end = nullptr;
    float v = std::strtof(token.c_str(), &end);
    if (end == token.c_str()) return false;
    std::string unit(end);
    if (unit == "deg") deg = v;
    else if (unit == "turn") deg = v * 360.0f;
    else if (unit == "rad") deg = v * 180.0f / 3.14159265f;
    else if (unit == "grad") deg = v * 0.9f;
    else return false;
    return true;
}

}  // namespace

// Paints the top gradient layer of a background: linear-gradient() at any
// angle with any number of stops; other gradient kinds get their first colour
// One axis of background-position: a keyword, percentage or length. The
// result is the offset of the tile in an area 'area' wide, the tile 'tile'.
static float backgroundOffset(const std::string& token, float area, float tile) {
    if (token == "left" || token == "top") return 0;
    if (token == "center") return (area - tile) / 2;
    if (token == "right" || token == "bottom") return area - tile;
    char* end = nullptr;
    float v = std::strtof(token.c_str(), &end);
    if (end == token.c_str()) return 0;
    if (*end == '%') return (area - tile) * v / 100.0f;
    return v;
}

// background-image: url() — CSS Backgrounds 3 §3.6-3.9: size (auto, cover,
// contain, lengths, percentages), position (keywords, %, px), repeat. The tile
// is positioned in the padding box and the painting clipped to the border box.
// One image layer laid out by size/position/repeat in the padding box
// (background-image, mask-image); drawTile paints one tile
static void paintImageLayer(const LayoutBox& box, float x, float y, float nw, float nh,
                            const std::string& sizeCss, const std::string& positionCss,
                            const std::string& repeatCss,
                            const std::function<void(float, float, float, float)>& drawTile) {
    if (nw <= 0 || nh <= 0 || box.width <= 0 || box.height <= 0) return;
    float ax = x + box.borderLeft, ay = y + box.borderTop;
    float aw = box.width - box.borderLeft - box.borderRight;
    float ah = box.height - box.borderTop - box.borderBottom;
    if (aw <= 0 || ah <= 0) return;

    auto words = [](const std::string& s) {
        std::vector<std::string> out;
        std::istringstream in(s);
        for (std::string w; in >> w;) {
            for (char& c : w) c = (char)std::tolower((unsigned char)c);
            out.push_back(w);
        }
        return out;
    };

    // Size and position (CSS Backgrounds 3 §3.6, §3.9): keywords, lengths
    // in any unit, percentages, edge offsets ("right .75rem center")
    float tw = nw, th = nh, ox = 0, oy = 0;
    backgroundTile(sizeCss, positionCss, aw, ah, nw, nh, box.fontSize, tw, th, ox, oy);
    if (tw < 0.5f || th < 0.5f) return;

    std::vector<std::string> rep = words(repeatCss);
    bool repeatX = true, repeatY = true;
    if (rep.size() == 1) {
        if (rep[0] == "no-repeat") repeatX = repeatY = false;
        else if (rep[0] == "repeat-x") repeatY = false;
        else if (rep[0] == "repeat-y") repeatX = false;
    } else if (rep.size() >= 2) {
        repeatX = rep[0] != "no-repeat";
        repeatY = rep[1] != "no-repeat";
    }

    float x0 = ax + ox, y0 = ay + oy;
    float x1 = x0 + tw, y1 = y0 + th;
    if (repeatX) { x0 -= std::ceil((x0 - x) / tw) * tw; x1 = x + box.width; }
    if (repeatY) { y0 -= std::ceil((y0 - y) / th) * th; y1 = y + box.height; }
    if ((x1 - x0) / tw * (y1 - y0) / th > 10000) return;  // a 1px tile over a page

    if (s_push_clip) s_push_clip(x, y, box.width, box.height);
    for (float ty = y0; ty < y1 - 0.01f; ty += th) {
        for (float tx = x0; tx < x1 - 0.01f; tx += tw) {
            drawTile(tx, ty, tw, th);
            if (!repeatX) break;
        }
        if (!repeatY) break;
    }
    if (s_pop_clip) s_pop_clip();
}

// The box's url() background image, which is layer `layer` of its
// background-image list (its size, position and repeat are that layer's)
static void paintBackgroundImage(const LayoutBox& box, float x, float y, size_t layer = 0) {
    if (box.bgSvgKey.empty() && !box.bgSvgData.empty())
        box.bgSvgKey = "bg_svg_" + std::to_string(std::hash<std::string>()(box.bgSvgData));
    paintImageLayer(box, x, y, box.bgNaturalWidth, box.bgNaturalHeight, backgroundListItem(box.bgSize, layer),
                    backgroundListItem(box.bgPosition, layer), backgroundListItem(box.bgRepeat, layer),
                    [&box](float tx, float ty, float tw, float th) {
        if (!box.bgSvgData.empty()) {
            // Its own document: currentColor is black, not the box's color
            if (s_gfx_svg) s_gfx_svg(tx, ty, tw, th, box.bgSvgData, box.bgSvgKey, 0x000000);
        } else if (s_gfx_texture) {
            s_gfx_texture(tx, ty, tw, th, box.bgTextureId);
        }
    });
}

// A box with an SVG mask-image: its background colour shows through the
// mask's alpha (mask-mode: alpha), tile by tile. Without a natural size the
// mask covers the padding box. Returns false when there is nothing to draw
// it with (the caller then paints the background as usual).
static bool paintMaskedBackground(const LayoutBox& box, float x, float y, uint8_t alpha) {
    if (!s_gfx_svg_mask || box.maskSvgData.empty()) return false;
    if (box.maskSvgKey.empty())
        box.maskSvgKey = "mask_svg_" + std::to_string(std::hash<std::string>()(box.maskSvgData));
    float aw = box.width - box.borderLeft - box.borderRight;
    float ah = box.height - box.borderTop - box.borderBottom;
    float nw = box.maskNaturalWidth > 0 ? box.maskNaturalWidth : aw;
    float nh = box.maskNaturalHeight > 0 ? box.maskNaturalHeight : ah;
    if (box.hasBgColor) {
        paintImageLayer(box, x, y, nw, nh, box.maskSize, box.maskPosition, box.maskRepeat,
                        [&box, alpha](float tx, float ty, float tw, float th) {
            s_gfx_svg_mask(tx, ty, tw, th, box.maskSvgData, box.maskSvgKey, box.bgColor, alpha);
        });
    }
    return true;
}

static void paintGradient(const std::string& css, float x, float y, float w, float h, uint32_t fallback) {
    size_t kind = css.find("gradient(");
    bool isLinear = kind != std::string::npos && kind >= 7 && css.compare(kind - 7, 7, "linear-") == 0;
    // The gradient's own parentheses (a url() layer may come first, more
    // gradient layers may follow)
    size_t open = css.find('(', kind);
    size_t close = std::string::npos;
    for (size_t i = open, depth = 0; i < css.size(); i++) {
        if (css[i] == '(') depth++;
        else if (css[i] == ')' && --depth == 0) { close = i; break; }
    }
    float deg = 180.0f;
    std::vector<GradientStop> stops;
    if (open != std::string::npos && close != std::string::npos && close > open) {
        std::string inner = css.substr(open + 1, close - open - 1);
        // Split at top-level commas (not the ones inside rgb() or hsl())
        std::vector<std::string> tokens;
        int depth = 0;
        size_t from = 0;
        for (size_t i = 0; i <= inner.size(); i++) {
            if (i < inner.size() && inner[i] == '(') depth++;
            else if (i < inner.size() && inner[i] == ')') depth--;
            else if (i == inner.size() || (inner[i] == ',' && depth == 0)) {
                std::string t = inner.substr(from, i - from);
                size_t a = t.find_first_not_of(" \t\n"), b = t.find_last_not_of(" \t\n");
                tokens.push_back(a == std::string::npos ? "" : t.substr(a, b - a + 1));
                from = i + 1;
            }
        }
        for (size_t i = 0; i < tokens.size(); i++) {
            const std::string& token = tokens[i];
            if (token.empty()) continue;
            if (i == 0 && parseGradientAngle(token, w, h, deg)) continue;
            // Radial/conic shape, size and position ("circle at center", "from 90deg")
            if (i == 0 && !isLinear && token[0] != '#' && token.find('(') == std::string::npos &&
                (token.find("circle") != std::string::npos || token.find("ellipse") != std::string::npos ||
                 token.find("closest") != std::string::npos || token.find("farthest") != std::string::npos ||
                 token.compare(0, 3, "at ") == 0 || token.compare(0, 5, "from ") == 0)) continue;
            // "<color> [<position>]": the position follows the colour's ')' or first space
            size_t split = token.rfind(')');
            split = token.find(' ', split == std::string::npos ? 0 : split);
            std::string colorText = split == std::string::npos ? token : token.substr(0, split);
            float pos = -1;
            if (split != std::string::npos) {
                std::string p = token.substr(split + 1);
                char* end = nullptr;
                float v = std::strtof(p.c_str(), &end);
                if (end != p.c_str() && *end == '%') pos = v / 100.0f;
            }
            Zepra::WebCore::CSSColor col = Zepra::WebCore::CSSColor::parse(colorText);
            // Transparent stops have no RGB to draw
            if (col.a > 0) stops.push_back({(uint32_t)((col.r << 16) | (col.g << 8) | col.b), pos});
        }
    }
    if (stops.empty()) {
        if (css.find("transparent") == std::string::npos) s_gfx_rect(x, y, w, h, fallback);
        return;
    }
    if (stops.size() == 1 || !isLinear) {
        s_gfx_rect(x, y, w, h, stops[0].color);
        return;
    }

    // Unpositioned stops: the first at 0, the last at 1, the others spread
    // evenly between their positioned neighbours; positions never go back
    if (stops.front().pos < 0) stops.front().pos = 0;
    if (stops.back().pos < 0) stops.back().pos = 1;
    for (size_t i = 1; i < stops.size(); i++) {
        if (stops[i].pos >= 0) continue;
        size_t j = i;
        while (stops[j].pos < 0) j++;
        for (size_t k = i; k < j; k++)
            stops[k].pos = stops[i - 1].pos + (stops[j].pos - stops[i - 1].pos) * (float)(k - i + 1) / (float)(j - i + 1);
    }
    for (size_t i = 1; i < stops.size(); i++) stops[i].pos = std::max(stops[i].pos, stops[i - 1].pos);

    deg = std::fmod(std::fmod(deg, 360.0f) + 360.0f, 360.0f);
    float rad = deg * 3.14159265f / 180.0f;
    float dx = std::sin(rad), dy = -std::cos(rad);  // gradient direction, y down
    if (std::fabs(dx) < 1e-4f) dx = 0;
    if (std::fabs(dy) < 1e-4f) dy = 0;

    // Fills a band whose gradient position runs from t0 at 'start' to t1 at
    // 'start + length' along x (horizontal) or y, one 2-colour piece per stop
    auto drawBand = [&](float t0, float t1, float start, float length, bool horizontal,
                        float bx, float by, float bw, float bh) {
        std::vector<float> cuts{t0};
        for (const auto& st : stops) if (st.pos > t0 && st.pos < t1) cuts.push_back(st.pos);
        cuts.push_back(t1);
        for (size_t i = 0; i + 1 < cuts.size(); i++) {
            float a = start + (cuts[i] - t0) / (t1 - t0) * length;
            float b = start + (cuts[i + 1] - t0) / (t1 - t0) * length;
            uint32_t ca = colorAt(stops, cuts[i]), cb = colorAt(stops, cuts[i + 1]);
            if (b < a) { std::swap(a, b); std::swap(ca, cb); }
            if (horizontal) s_gfx_hgradient(a, by, b - a + 0.5f, bh, ca, cb);
            else s_gfx_gradient(bx, a, bw, b - a + 0.5f, ca, cb);
        }
    };

    if (dx == 0 || !s_gfx_hgradient) {
        // Vertical (without a horizontal primitive the angle is dropped)
        bool down = dy >= 0;
        drawBand(0, 1, down ? y : y + h, down ? h : -h, false, x, y, w, h);
    } else if (dy == 0) {
        bool right = dx > 0;
        drawBand(0, 1, right ? x : x + w, right ? w : -w, true, x, y, w, h);
    } else {
        // Any other angle: thin rows, each a horizontal gradient between
        // the positions its two ends reach (CSS Images 3 §3.1.1)
        float len = std::fabs(w * dx) + std::fabs(h * dy);
        float rowH = std::max(4.0f, h / 64.0f);
        for (float ry = 0; ry < h; ry += rowH) {
            float rh = std::min(rowH, h - ry);
            float cy = ry + rh / 2 - h / 2;
            float tl = 0.5f + (-w / 2 * dx + cy * dy) / len;
            float tr = 0.5f + (w / 2 * dx + cy * dy) / len;
            if (tl < tr) drawBand(tl, tr, x, w, true, x, y + ry, w, rh);
            else drawBand(tr, tl, x + w, -w, true, x, y + ry, w, rh);
        }
    }
}

static void dumpLayoutTree(const LayoutBox& box, int depth = 0) {
    static FILE* fp = nullptr;
    if (depth == 0) fp = fopen("/tmp/layout_dump.txt", "w");
    if (fp) {
        for (int i=0; i<depth; i++) fprintf(fp, "  ");
        fprintf(fp, "Type:%d xy=(%.1f, %.1f) wh=(%.1f, %.1f) text='%s'\n", 
            (int)box.type, box.x, box.y, box.width, box.height, box.text.c_str());
        for (const auto& c : box.children) dumpLayoutTree(c, depth + 1);
        if (depth == 0) { fclose(fp); fp = nullptr; }
    }
}

// ---------------------------------------------------------------------------
// Styled and rounded borders (CSS Backgrounds 3 §4): dashes, dots, double
// lines and rings around rounded corners, drawn as rectangles, circles and
// convex quads
// ---------------------------------------------------------------------------

namespace {

constexpr int kBorderSolid = 2, kBorderDashed = 3, kBorderDotted = 4, kBorderDouble = 5;

// A point of a border's centre line: position, outward normal, distance
// along the line from its start
struct LinePoint {
    float x, y, nx, ny, s;
};

// The centre line of a rounded rectangle, clockwise from the start of the
// top edge, closed (the last point repeats the first)
std::vector<LinePoint> roundedLine(float x, float y, float w, float h, float r) {
    r = std::max(0.0f, std::min({r, w / 2, h / 2}));
    int seg = std::max(2, (int)std::ceil(r * 1.5707963f / 2.0f));  // ~2px pieces
    struct Corner { float cx, cy, from; };
    const Corner corners[4] = {{x + w - r, y + r, -90}, {x + w - r, y + h - r, 0},
                               {x + r, y + h - r, 90}, {x + r, y + r, 180}};
    std::vector<LinePoint> pts;
    for (const Corner& c : corners) {
        for (int k = 0; k <= seg; k++) {
            float a = (c.from + 90.0f * (float)k / (float)seg) * 3.14159265f / 180.0f;
            float nx = std::cos(a), ny = std::sin(a);
            pts.push_back({c.cx + r * nx, c.cy + r * ny, nx, ny, 0});
        }
    }
    // Start at the top edge's left end (the top-left arc's last point)
    pts.insert(pts.begin(), pts.back());
    pts.pop_back();
    pts.push_back(pts.front());
    for (size_t i = 1; i < pts.size(); i++)
        pts[i].s = pts[i - 1].s + std::hypot(pts[i].x - pts[i - 1].x, pts[i].y - pts[i - 1].y);
    return pts;
}

LinePoint pointAt(const std::vector<LinePoint>& line, float s) {
    float total = line.back().s;
    s = std::fmod(std::fmod(s, total) + total, total);
    for (size_t i = 1; i < line.size(); i++) {
        if (line[i].s < s) continue;
        const LinePoint& a = line[i - 1];
        const LinePoint& b = line[i];
        float t = b.s > a.s ? (s - a.s) / (b.s - a.s) : 0;
        float nx = a.nx + (b.nx - a.nx) * t, ny = a.ny + (b.ny - a.ny) * t;
        float len = std::hypot(nx, ny);
        if (len > 0) { nx /= len; ny /= len; }
        return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, nx, ny, s};
    }
    return line.back();
}

// A band of `thickness` along the line from distance `from` to `to`
void strokeRange(const std::vector<LinePoint>& line, float from, float to, float thickness, uint32_t color) {
    if (!s_gfx_polygon || to <= from) return;
    float total = line.back().s;
    if (to - from >= total) { from = 0; to = total; }
    std::vector<LinePoint> pts{pointAt(line, from)};
    float base = std::floor(from / total) * total;
    // Line vertices inside the range, going round past the start if needed
    for (float lap = base; lap < to; lap += total) {
        for (const LinePoint& p : line) {
            float s = lap + p.s;
            if (s > from && s < to) pts.push_back({p.x, p.y, p.nx, p.ny, s});
        }
    }
    pts.push_back(pointAt(line, to));
    float h = thickness / 2;
    for (size_t i = 0; i + 1 < pts.size(); i++) {
        const LinePoint& a = pts[i];
        const LinePoint& b = pts[i + 1];
        float quad[8] = {a.x + a.nx * h, a.y + a.ny * h, b.x + b.nx * h, b.y + b.ny * h,
                         b.x - b.nx * h, b.y - b.ny * h, a.x - a.nx * h, a.y - a.ny * h};
        s_gfx_polygon(quad, 4, color, 255);
    }
}

void dot(float cx, float cy, float d, uint32_t color, uint8_t alpha = 255) {
    if (d <= 2.0f && alpha < 255 && s_gfx_rrect) {
        s_gfx_rrect(cx - d / 2, cy - d / 2, d, d, 0, color, alpha);
    } else if (d <= 2.0f || !s_gfx_rrect) {
        if (s_gfx_rect) s_gfx_rect(cx - d / 2, cy - d / 2, d, d, color);
    } else {
        s_gfx_rrect(cx - d / 2, cy - d / 2, d, d, d / 2, color, alpha);
    }
}

// Fills a rectangle; a translucent colour goes through the fill that takes
// an alpha
void fillAlpha(float x, float y, float w, float h, uint32_t color, uint8_t alpha) {
    if (alpha < 255 && s_gfx_rrect) s_gfx_rrect(x, y, w, h, 0, color, alpha);
    else if (alpha > 0 && s_gfx_rect) s_gfx_rect(x, y, w, h, color);
}

// One side of a square-cornered box, from corner to corner along its centre
// line: dashes start and end at the corners, dots sit at both ends. Only what
// lies `from` to `to` along it is drawn (a translucent corner is one side's).
void styledSide(float x0, float y0, float x1, float y1, float t, int style, uint32_t color, uint8_t alpha = 255,
                float from = 0, float to = FLT_MAX) {
    if (!s_gfx_rect || alpha == 0) return;
    bool horizontal = y0 == y1;
    float length = horizontal ? x1 - x0 : y1 - y0;
    if (length <= 0) return;
    auto piece = [&](float a, float b) {
        a = std::max(a, from);
        b = std::min(b, to);
        if (b <= a) return;
        if (horizontal) fillAlpha(x0 + a, y0 - t / 2, b - a, t, color, alpha);
        else fillAlpha(x0 - t / 2, y0 + a, t, b - a, color, alpha);
    };
    if (style == kBorderDotted) {
        int n = std::max(1, (int)std::lround(std::min(1.0e5f, length / (2 * std::max(t, 0.5f)))));
        float span = length - t;
        for (int i = 0; i <= n; i++) {
            float c = t / 2 + (n > 0 ? span * (float)i / (float)n : 0);
            if (c < from || c > to) continue;
            if (horizontal) dot(x0 + c, y0, t, color, alpha);
            else dot(x0, y0 + c, t, color, alpha);
        }
        return;
    }
    float dash, gap;
    dashLengths(std::max(t, 1.0f), dash, gap);
    fitDashes(length, false, dash, gap);
    // (counted, so that it ends however long the side is; the last dash ends
    // with the side, whatever rounding does)
    const double period = std::max(1.0, static_cast<double>(dash) + gap);
    const int count = static_cast<int>(std::min(1.0e5, std::ceil((length - 0.01) / period)));
    for (int i = 0; i < count; i++) {
        const float a = static_cast<float>(i * period);
        piece(a, std::min(length, a + dash));
    }
}

// A box's border as border_raster.h draws it, with the used radii
BorderSpec borderSpecOf(const LayoutBox& box) {
    BorderSpec spec;
    spec.width = box.width;
    spec.height = box.height;
    const float widths[4] = {box.borderTop, box.borderRight, box.borderBottom, box.borderLeft};
    for (int i = 0; i < 4; i++) {
        spec.widths[i] = std::max(0.0f, std::min(widths[i], i % 2 ? box.width : box.height));
        spec.styles[i] = box.sidesDiffer ? box.sideStyle[i] : box.borderStyle;
        spec.colors[i] = box.sidesDiffer ? box.sideColor[i] : box.borderColor;
        spec.alphas[i] = box.sidesDiffer ? box.sideAlpha[i] : box.borderVisible ? box.borderAlpha : 0;
        spec.radiusX[i] = box.usedCornerRadius[i];
        spec.radiusY[i] = box.usedCornerRadiusY[i];
    }
    return spec;
}

// The sides of a border at (x, y), on whole pixels: straight ones as
// rectangles, and the corners (or all of a small box) as bitmaps drawn once.
// False when it is left to the painters below: no bitmaps can be drawn, or
// all sides are alike, solid and square.
bool paintBorderPieces(const LayoutBox& box, float x, float y) {
    if (!s_gfx_raster || !s_gfx_rect) return false;
    BorderSpec spec = borderSpecOf(box);
    const bool rounded = spec.rounded();
    bool plain = true, dashed = false, thin = true;
    for (int i = 0; i < 4; i++) {
        if (spec.widths[i] <= 0) continue;
        plain = plain && spec.styles[i] <= BorderSpec::Solid;
        dashed = dashed || spec.styles[i] == BorderSpec::Dashed || spec.styles[i] == BorderSpec::Dotted;
        thin = thin && spec.widths[i] <= 1;
    }
    if (plain && !rounded && !box.sidesDiffer) return false;
    // (a bitmap has a pixel to a CSS px: enlarged it would be blurred, and
    // the painters below draw the usual circular corners at any scale)
    if (plain && !box.sidesDiffer && !box.ellipticRadii && s_paintScale > 1.01f && s_gfx_polygon) return false;
    const float opacity = std::round(std::clamp(box.paintOpacity, 0.0f, 1.0f) * 64.0f) / 64.0f;
    auto shown = [opacity](uint8_t alpha) { return (uint8_t)std::lround(alpha * opacity); };
    auto fill = [&](const BorderBand& b) { fillAlpha(x + b.x, y + b.y, b.width, b.height, b.color, shown(b.alpha)); };

    if (dashed && !rounded) {
        // Dashes and dots run from corner to corner along each side
        std::vector<BorderBand> bands;
        for (int i = 0; i < 4; i++) {
            const float t = spec.widths[i];
            if (t <= 0) continue;
            if (spec.styles[i] != BorderSpec::Dashed && spec.styles[i] != BorderSpec::Dotted) {
                borderBands(spec, i, 0, i % 2 ? spec.height : spec.width, bands);
                continue;
            }
            const float middle = i == 0 || i == 3 ? t / 2 : (i == 1 ? spec.width : spec.height) - t / 2;
            // (the corners are painted with the top and bottom sides: twice, they would show darker when translucent)
            auto taken = [&](int side) { return shown(spec.alphas[i]) < 255 && spec.alphas[side] > 0 ? spec.widths[side] : 0.0f; };
            if (i % 2) styledSide(x + middle, y, x + middle, y + spec.height, t, spec.styles[i], spec.colors[i], shown(spec.alphas[i]),
                                  taken(0), spec.height - taken(2));
            else styledSide(x, y + middle, x + spec.width, y + middle, t, spec.styles[i], spec.colors[i], shown(spec.alphas[i]));
        }
        for (const BorderBand& b : bands) fill(b);
        return true;
    }
    if (thin && !rounded) {
        // Hairlines have no mitre to see
        std::vector<BorderBand> bands;
        borderBands(spec, 0, 0, spec.width, bands);
        borderBands(spec, 2, 0, spec.width, bands);
        borderBands(spec, 1, spec.widths[0], spec.height - spec.widths[2], bands);
        borderBands(spec, 3, spec.widths[0], spec.height - spec.widths[2], bands);
        for (const BorderBand& b : bands) fill(b);
        return true;
    }

    // On whole pixels (a bitmap between two would be blurred)
    const float right = std::round(x + box.width), bottom = std::round(y + box.height);
    x = std::round(x);
    y = std::round(y);
    spec.width = right - x;
    spec.height = bottom - y;
    if (spec.width <= 0 || spec.height <= 0) return true;
    fitCornerRadii(spec.width, spec.height, spec.radiusX, spec.radiusY);
    const int w = (int)spec.width, h = (int)spec.height;
    auto tile = [&](int tx, int ty, int tw, int th) {
        if (tw <= 0 || th <= 0) return;
        s_gfx_raster(borderKey(spec, tx, ty, tw, th, opacity), x + tx, y + ty, tw, th, [&](std::vector<uint8_t>& rgba) {
            return rasterizeBorder(spec, tx, ty, tw, th, opacity, rgba);
        });
    };
    // The corners: as large as the curve and the sides that meet there
    int across[4], down[4];
    for (int i = 0; i < 4; i++) {
        across[i] = (int)std::ceil(std::max(spec.radiusX[i], spec.widths[i == 0 || i == 3 ? 3 : 1]));
        down[i] = (int)std::ceil(std::max(spec.radiusY[i], spec.widths[i < 2 ? 0 : 2]));
    }
    const bool meet = across[0] + across[1] > w || across[3] + across[2] > w || down[0] + down[3] > h || down[1] + down[2] > h;
    // (turned by a transform, the seams between the pieces would show)
    const bool turned = t_transform.active && !t_transform.matrix.isTranslation();
    if (dashed || meet || (double)w * h <= 64 * 64 || (turned && (double)w * h <= 1024 * 1024)) {
        if ((double)w * h > 4.0e6) return false;
        tile(0, 0, w, h);
        return true;
    }
    tile(0, 0, across[0], down[0]);
    tile(w - across[1], 0, across[1], down[1]);
    tile(w - across[2], h - down[2], across[2], down[2]);
    tile(0, h - down[3], across[3], down[3]);
    std::vector<BorderBand> bands;
    borderBands(spec, 0, (float)across[0], (float)(w - across[1]), bands);
    borderBands(spec, 1, (float)down[1], (float)(h - down[2]), bands);
    borderBands(spec, 2, (float)across[3], (float)(w - across[2]), bands);
    borderBands(spec, 3, (float)down[0], (float)(h - down[3]), bands);
    for (const BorderBand& b : bands) fill(b);
    return true;
}

} // namespace

// Paints a border whose style is not plain solid on square corners: dashed,
// dotted and double, and any style around rounded corners. False when it
// left the border to the solid painter.
// One side of a solid border around rounded corners: a band of the side's
// own width from the middle of the corner before it to the middle of the
// corner after it (each corner's arc is shared by the two sides that meet
// there). A square corner is mitred against the neighbouring side, or cut
// straight when that side has no border. `side`: 0 top, 1 right, 2 bottom,
// 3 left; `radii`: top-left, top-right, bottom-right, bottom-left;
// `widths`: top, right, bottom, left.
static void strokeRoundedSide(int side, float x, float y, float w, float h, const float radii[4],
                              const float widths[4], uint32_t color, uint8_t alpha) {
    const float t = widths[side];
    if (!s_gfx_polygon || t <= 0 || alpha == 0) return;
    // Along the side (clockwise) and out of the box
    static const float kDir[4][2] = {{1, 0}, {0, 1}, {-1, 0}, {0, -1}};
    static const float kOut[4][2] = {{0, -1}, {1, 0}, {0, 1}, {-1, 0}};
    const float corner[4][2] = {{x, y}, {x + w, y}, {x + w, y + h}, {x, y + h}};
    const float dx = kDir[side][0], dy = kDir[side][1], nx = kOut[side][0], ny = kOut[side][1];
    const int startCorner = side, endCorner = (side + 1) % 4;
    const float before = widths[(side + 3) % 4], after = widths[(side + 1) % 4];
    const float half = t / 2;

    std::vector<LinePoint> pts;
    auto arc = [&](int which, bool atStart) {
        const float r = radii[which], rho = r - half;
        // The corner's centre, and its arc from the side's normal towards
        // the neighbouring side: 45 degrees of it belong to this side
        const float along = atStart ? r : -r;
        const float cx = corner[which][0] + dx * along - nx * r, cy = corner[which][1] + dy * along - ny * r;
        const float sx = atStart ? -dx : dx, sy = atStart ? -dy : dy;
        const int seg = std::max(2, (int)std::ceil(r * 0.7853982f / 2.0f));  // ~2px pieces
        for (int k = 0; k <= seg; k++) {
            const float f = (float)k / (float)seg;
            const float a = (atStart ? 1.0f - f : f) * 0.7853982f;
            const float ux = nx * std::cos(a) + sx * std::sin(a), uy = ny * std::cos(a) + sy * std::sin(a);
            pts.push_back({cx + rho * ux, cy + rho * uy, ux, uy, 0});
        }
    };
    auto square = [&](int which, bool atStart, float neighbour) {
        const float sx = atStart ? dx : -dx, sy = atStart ? dy : -dy;  // into the side
        if (neighbour > 0) {
            // The mitre runs from the outer corner to the inner one
            pts.push_back({corner[which][0] + sx * neighbour / 2 - nx * half,
                           corner[which][1] + sy * neighbour / 2 - ny * half, nx - sx * neighbour / t,
                           ny - sy * neighbour / t, 0});
        } else {
            pts.push_back({corner[which][0] - nx * half, corner[which][1] - ny * half, nx, ny, 0});
        }
    };
    if (radii[startCorner] > half) arc(startCorner, true);
    else square(startCorner, true, before);
    if (radii[endCorner] > half) arc(endCorner, false);
    else square(endCorner, false, after);

    for (size_t i = 0; i + 1 < pts.size(); i++) {
        const LinePoint& a = pts[i];
        const LinePoint& b = pts[i + 1];
        const float quad[8] = {a.x + a.nx * half, a.y + a.ny * half, b.x + b.nx * half, b.y + b.ny * half,
                               b.x - b.nx * half, b.y - b.ny * half, a.x - a.nx * half, a.y - a.ny * half};
        s_gfx_polygon(quad, 4, color, alpha);
    }
}

static bool paintStyledBorder(const LayoutBox& box, float x, float y) {
    if (paintBorderPieces(box, x, y)) return true;
    float t = std::max({box.borderTop, box.borderRight, box.borderBottom, box.borderLeft});
    t = std::min({t, box.width / 2.0f, box.height / 2.0f});
    if (t <= 0) return true;
    int style = box.borderStyle;
    if (style != kBorderDashed && style != kBorderDotted && style != kBorderDouble) style = kBorderSolid;
    float radius = std::min({box.borderRadius, box.width / 2.0f, box.height / 2.0f});
    uint32_t color = box.borderColor;
    float w = box.width, h = box.height;

    if (radius <= 0) {
        if (style == kBorderSolid) return false;
        if (style == kBorderDouble) {
            // Two lines a third of the width each, with a third between
            float third = t / 3.0f;
            if (!s_gfx_rect) return false;
            for (float inset : {0.0f, 2 * third}) {
                float bx = x + inset, by = y + inset, bw = w - 2 * inset, bh = h - 2 * inset;
                if (bw <= 0 || bh <= 0) continue;
                if (box.borderTop > 0) s_gfx_rect(bx, by, bw, third, color);
                if (box.borderBottom > 0) s_gfx_rect(bx, by + bh - third, bw, third, color);
                if (box.borderLeft > 0) s_gfx_rect(bx, by + third, third, bh - 2 * third, color);
                if (box.borderRight > 0) s_gfx_rect(bx + bw - third, by + third, third, bh - 2 * third, color);
            }
            return true;
        }
        float h2 = t / 2;
        const uint8_t alpha = (uint8_t)std::lround(box.borderAlpha * std::clamp(box.paintOpacity, 0.0f, 1.0f));
        if (box.borderTop > 0) styledSide(x, y + h2, x + w, y + h2, t, style, color, alpha);
        if (box.borderBottom > 0) styledSide(x, y + h - h2, x + w, y + h - h2, t, style, color, alpha);
        if (box.borderLeft > 0) styledSide(x + h2, y, x + h2, y + h, t, style, color, alpha);
        if (box.borderRight > 0) styledSide(x + w - h2, y, x + w - h2, y + h, t, style, color, alpha);
        return true;
    }

    if (!s_gfx_polygon && style != kBorderDotted) return false;
    if (style == kBorderSolid) {
        // Each side that has a border, in its own width, around the four
        // corners (which may differ)
        float radii[4] = {radius, radius, radius, radius};
        if (box.unevenRadii) {
            for (int i = 0; i < 4; i++) radii[i] = std::min(box.usedCornerRadius[i], box.usedCornerRadiusY[i]);
        }
        const float widths[4] = {std::min(box.borderTop, h / 2), std::min(box.borderRight, w / 2),
                                 std::min(box.borderBottom, h / 2), std::min(box.borderLeft, w / 2)};
        const uint8_t alpha = (uint8_t)std::lround(box.borderAlpha * std::clamp(box.paintOpacity, 0.0f, 1.0f));
        for (int side = 0; side < 4; side++) strokeRoundedSide(side, x, y, w, h, radii, widths, color, alpha);
        return true;
    }
    if (style == kBorderDouble) {
        float third = t / 3.0f;
        for (float inset : {third / 2, t - third / 2}) {
            auto line = roundedLine(x + inset, y + inset, w - 2 * inset, h - 2 * inset, radius - inset);
            strokeRange(line, 0, line.back().s, third, color);
        }
        return true;
    }
    auto line = roundedLine(x + t / 2, y + t / 2, w - t, h - t, radius - t / 2);
    float total = line.back().s;
    if (total <= 0) return true;
    if (style == kBorderSolid) {
        strokeRange(line, 0, total, t, color);
    } else if (style == kBorderDotted) {
        int n = std::max(4, (int)std::lround(total / (2 * t)));
        for (int i = 0; i < n; i++) {
            LinePoint p = pointAt(line, total * (float)i / (float)n);
            dot(p.x, p.y, t, color);
        }
    } else {
        float dash = std::max(3.0f * t, 3.0f);
        int n = std::max(2, (int)std::lround(total / (2 * dash)));
        float period = total / (float)n, len = period / 2;
        for (int i = 0; i < n; i++) strokeRange(line, i * period - len / 2, i * period + len / 2, t, color);
    }
    return true;
}

// The outline: a border of its own around the border box, outline-offset
// away from it, following its rounded corners
static void paintOutline(const LayoutBox& box, float x, float y) {
    if (box.outlineWidth <= 0 || box.width <= 0 || box.height <= 0) return;
    float ow = box.outlineWidth, gap = box.outlineOffset;
    LayoutBox ring;
    ring.width = box.width + 2 * (gap + ow);
    ring.height = box.height + 2 * (gap + ow);
    if (ring.width <= 0 || ring.height <= 0) return;
    ring.borderTop = ring.borderRight = ring.borderBottom = ring.borderLeft = ow;
    ring.borderStyle = box.outlineStyle;
    ring.borderColor = box.outlineColor;
    ring.borderAlpha = box.outlineAlpha;
    ring.paintOpacity = box.paintOpacity;
    ring.borderRadius = box.borderRadius > 0 ? std::max(0.0f, box.borderRadius + gap + ow) : 0;
    ring.unevenRadii = box.unevenRadii || box.ellipticRadii;
    for (int i = 0; i < 4; i++) {
        // Each corner follows its own curve; a square one stays square
        const bool square = box.usedCornerRadius[i] <= 0 || box.usedCornerRadiusY[i] <= 0;
        ring.usedCornerRadius[i] = square ? 0 : std::max(0.0f, box.usedCornerRadius[i] + gap + ow);
        ring.usedCornerRadiusY[i] = square ? 0 : std::max(0.0f, box.usedCornerRadiusY[i] + gap + ow);
    }
    float rx = x - gap - ow, ry = y - gap - ow;
    if (paintStyledBorder(ring, rx, ry) || !s_gfx_rect) return;
    const uint8_t alpha = (uint8_t)std::lround(ring.borderAlpha * std::clamp(ring.paintOpacity, 0.0f, 1.0f));
    fillAlpha(rx, ry, ring.width, ow, ring.borderColor, alpha);
    fillAlpha(rx, ry + ring.height - ow, ring.width, ow, ring.borderColor, alpha);
    fillAlpha(rx, ry + ow, ow, ring.height - 2 * ow, ring.borderColor, alpha);
    fillAlpha(rx + ring.width - ow, ry + ow, ow, ring.height - 2 * ow, ring.borderColor, alpha);
}

static void paintChildren(const LayoutBox& box, float screenX, float screenY, float viewportHeight);

namespace {

// A box painted out of tree order by its stacking context: where it goes on
// screen and the clip in force where it sits in the tree
struct PaintLayer {
    const LayoutBox* box;
    float x, y;                      // paintBox offset (its parent's origin)
    bool clipped;
    ClipRect clip;
    std::vector<ClipRect> scrollports;
    bool context;                    // starts a stacking context of its own
    // The box of its parent element, where its border box is: the
    // perspective the layer is seen in is that box's
    const LayoutBox* parent = nullptr;
    float parentX = 0, parentY = 0;
};

// One frame's paint: the viewport fixed boxes are placed in, the scroll
// containers sticky boxes stick to, and the box budget
struct PaintFrame {
    bool active = false;
    float viewX = 0, viewY = 0, viewW = 0, viewBottom = 0;
    const LayoutBox* root = nullptr;
    const LayoutBox* contextLayer = nullptr;  // the layer being painted, when it starts a context
    std::vector<ClipRect> scrollports;        // innermost last; empty: the viewport
    int count = 0;
    int depth = 0;
    // The product of the opacity of the boxes being painted (no layer
    // compositing yet: each box's own paint is scaled by it)
    float opacity = 1.0f;
};
thread_local PaintFrame t_frame;

// How much of each cell of the screen rectangle (a cell to a px) the rounded
// rectangle covers, as it is seen through `matrix`
std::vector<uint8_t> roundedMask(const Affine& matrix, float left, float top, float width, float height,
                                 const float radiusX[4], const float radiusY[4], float x, float y, int columns, int rows) {
    std::vector<uint8_t> mask(static_cast<size_t>(columns) * rows, 0);
    Affine back;
    if (!matrix.invert(back)) return mask;
    const float scale = std::max(0.001f, matrix.scaleAt(left + width / 2, top + height / 2));
    for (int j = 0; j < rows; j++) {
        for (int i = 0; i < columns; i++) {
            float px = x + i + 0.5f, py = y + j + 0.5f;
            if (matrix.isProjective() && !back.shows(px, py)) continue;
            back.map(px, py);
            mask[static_cast<size_t>(j) * columns + i] = static_cast<uint8_t>(
                std::lround(roundedRectCoverage(px - left, py - top, width, height, radiusX, radiusY, scale) * 255));
        }
    }
    return mask;
}

// The screen rectangle in whole px that holds a rectangle seen through
// `matrix`, cut to the viewport and to the clip in force. False when none of
// it shows.
bool screenRect(const Affine& matrix, float left, float top, float width, float height, float& x, float& y, int& columns,
                int& rows) {
    x = left;
    y = top;
    matrix.mapRect(x, y, width, height);
    float right = x + width, bottom = y + height;
    auto within = [&](float x0, float y0, float x1, float y1) {
        x = std::max(x, x0);
        y = std::max(y, y0);
        right = std::min(right, x1);
        bottom = std::min(bottom, y1);
    };
    if (t_frame.viewW > 0 && t_frame.viewBottom > t_frame.viewY)
        within(t_frame.viewX, t_frame.viewY, t_frame.viewX + t_frame.viewW, t_frame.viewBottom);
    if (!t_clipStack.empty()) {
        const ClipRect& clip = t_clipStack.back();
        float cx = clip.x0, cy = clip.y0, cw = clip.x1 - clip.x0, ch = clip.y1 - clip.y0;
        if (t_transform.active) t_transform.matrix.mapRect(cx, cy, cw, ch);
        within(cx, cy, cx + cw, cy + ch);
    }
    x = std::floor(x);
    y = std::floor(y);
    if (!(right - x >= 0.5f) || !(bottom - y >= 0.5f) || right - x > 16384 || bottom - y > 16384) return false;
    columns = static_cast<int>(std::ceil(right - x));
    rows = static_cast<int>(std::ceil(bottom - y));
    return true;
}

// A clip that is not a rectangle of the screen: rounded corners, or a box
// turned by a transform. Content paints inside its bounds, and what is
// outside the shape is then put back.
struct ShapeClip {
    int corners = -1;  // the token of a corner callback
    bool scaled = false;  // of the corners as a transform that only scales shows them
    int region = -1;   // or of a kept region
    ClipRect clip;
    float x = 0, y = 0;
    int columns = 0, rows = 0;
};

// Runs `draw` with the renderer at screen coordinates under any transform
template <typename Draw>
bool onScreen(Draw draw) {
    if (!t_transform.active) {
        draw();
        return true;
    }
    Affine inverse;
    if (!t_transform.matrix.invert(inverse)) return false;
    pushMatrix(inverse);
    draw();
    s_pop_transform();
    return true;
}

ShapeClip beginShapeClip(const ClipRect& clip) {
    ShapeClip shape;
    const bool round = clip.uneven || clip.radius > 0.5f;
    const float width = clip.right - clip.left, height = clip.bottom - clip.top;
    if (!t_transform.active || t_transform.matrix.isTranslation()) {
        if (clip.uneven) shape.corners = saveUnevenCorners(clip.left, clip.top, width, height, clip.radii);
        else if (round && s_save_corners && s_restore_corners)
            shape.corners = s_save_corners(clip.left, clip.top, width, height, clip.radius);
        return shape;
    }
    const Affine& m = t_transform.matrix;
    const bool upright = !m.isProjective() && ((m.b == 0 && m.c == 0) || (m.a == 0 && m.d == 0));
    if (upright && round && m.a > 0 && m.d > 0 && s_raw_save_corners4 && s_raw_restore_corners) {
        // Only resized (a card that grows under the pointer): the corners
        // are enough, and much less to read than all of the box
        float radii[8];
        for (int i = 0; i < 8; i++) radii[i] = (clip.uneven ? clip.radii[i] : clip.radius) * (i < 4 ? m.a : m.d);
        shape.scaled = onScreen([&] {
            shape.corners = s_raw_save_corners4(m.a * clip.left + m.e, m.d * clip.top + m.f, width * m.a, height * m.d, radii);
        });
        return shape;
    }
    if (!s_region_save || (upright && !round) || width <= 0 || height <= 0) return shape;
    if (!screenRect(m, clip.left, clip.top, width, height, shape.x, shape.y, shape.columns, shape.rows)) return shape;
    shape.clip = clip;
    if (!clip.uneven) {
        for (float& r : shape.clip.radii) r = clip.radius;
    }
    onScreen([&] {
        shape.region = s_region_save(shape.x, shape.y, (float)shape.columns, (float)shape.rows, true);
    });
    return shape;
}

void endShapeClip(const ShapeClip& shape) {
    if (shape.corners >= 0) {
        if (shape.scaled) onScreen([&] { s_raw_restore_corners(shape.corners); });
        else s_restore_corners(shape.corners);
    }
    if (shape.region < 0) return;
    const ClipRect& c = shape.clip;
    const std::vector<uint8_t> mask = roundedMask(t_transform.matrix, c.left, c.top, c.right - c.left, c.bottom - c.top,
                                                  c.radii, c.radii + 4, shape.x, shape.y, shape.columns, shape.rows);
    onScreen([&] { s_region_restore(shape.region, 1, &mask, shape.columns, shape.rows); });
}

// The box being painted or hit whose matrix is not only its own transform's:
// its parent has a perspective, or it is in a 3D rendering context
struct Placed3d {
    const LayoutBox* box = nullptr;
    Matrix4 matrix;      // from where it is laid out to where it is seen
    bool alone = false;  // its layers are painted apart from it (planesBackToFront)
    bool away = false;   // its back is towards the viewer
};
thread_local Placed3d t_placed;

struct Placed3dScope {
    Placed3d outer = t_placed;
    Placed3dScope(const LayoutBox& box, const Matrix4& matrix, bool alone, bool away) { t_placed = {&box, matrix, alone, away}; }
    ~Placed3dScope() { t_placed = outer; }
    Placed3dScope(const Placed3dScope&) = delete;
    Placed3dScope& operator=(const Placed3dScope&) = delete;
};

// The matrix `box` paints through when its border box is at (x, y)
bool seenThrough(const LayoutBox& box, float x, float y, Affine& out) {
    if (t_placed.box != &box) return boxTransform(box, x, y, out);
    out = t_placed.matrix.flatten();
    return !out.isIdentity();
}

void collectFixed(const LayoutBox& box, std::vector<const LayoutBox*>& out) {
    for (const LayoutBox& child : box.children) {
        if (child.type == LayoutType::None || child.opacity <= 0.001f) continue;
        if (child.positionType == 3) out.push_back(&child);
        collectFixed(child, out);
    }
}

// Starts a stacking context: its layered descendants paint inside it
// (CSS 2.1 §9.9.1; fixed, sticky and opacity from CSS Positioned Layout 3
// and CSS Color 4)
bool startsContext(const LayoutBox& box, bool flexItem) {
    if (box.positionType == 3 || box.positionType == 4) return true;
    if (!box.zIndexAuto && (box.positionType != 0 || flexItem)) return true;
    if (!box.transform.empty() || box.preserve3d) return true;  // CSS Transforms 1 §3, 2 §5
    if (!box.filter.empty()) return true;     // Filter Effects 1 §5
    if (!box.maskGradient.empty()) return true;  // CSS Masking 1 §6.1
    if (!box.clipPath.empty()) return true;      // CSS Masking 1 §5.1
    if (box.perspective > 0) return true;        // CSS Transforms 2 §4
    if (box.blendMode != 0) return true;         // Compositing 1 §3.1
    if (box.isolates) return true;
    return box.opacity < 0.999f;
}

// Painted by its stacking context, not in tree order: positioned boxes, and
// those that start a context of their own, at z-index 0 when they have none
bool isLayered(const LayoutBox& child, const LayoutBox& parent) {
    return child.positionType != 0 || startsContext(child, parent.type == LayoutType::Flex || parent.type == LayoutType::Grid);
}

int layerZ(const LayoutBox& box) { return box.zIndexAuto ? 0 : box.zIndex; }

// How far a position: sticky child moves from its in-flow place so it stays
// `top`/`bottom`/`left`/`right` inside its scrollport, without leaving its
// parent's content box (CSS Positioned Layout 3, §3.4)
void stickyShift(const LayoutBox& child, const LayoutBox& parent, float parentX, float parentY,
                 const std::vector<ClipRect>& scrollports, float& dx, float& dy) {
    dx = dy = 0;
    ClipRect port = scrollports.empty()
        ? ClipRect{t_frame.viewX, t_frame.viewY, t_frame.viewX + t_frame.viewW, t_frame.viewBottom}
        : scrollports.back();
    float vpW = layoutViewportWidth(), vpH = layoutViewportHeight();
    float parentW = parent.width, parentH = parent.height;
    if (isScrollContainer(parent)) scrollableSize(parent, parentW, parentH);
    float cbLeft = parentX + parent.borderLeft + parent.paddingLeft;
    float cbTop = parentY + parent.borderTop + parent.paddingTop;
    float cbRight = parentX + parentW - parent.borderRight - parent.paddingRight;
    float cbBottom = parentY + parentH - parent.borderBottom - parent.paddingBottom;
    float x = parentX + child.x, y = parentY + child.y;
    auto given = [](const LayoutLength& l) { return l.isSet() && !l.isAuto(); };

    if (given(child.cssTop)) {
        float want = port.y0 + child.cssTop.resolve(port.y1 - port.y0, child.fontSize, vpW, vpH) - y;
        if (want > 0) dy = std::max(0.0f, std::min(want, cbBottom - child.marginBottom - (y + child.height)));
    }
    if (dy == 0 && given(child.cssBottom)) {
        float want = port.y1 - child.cssBottom.resolve(port.y1 - port.y0, child.fontSize, vpW, vpH) - (y + child.height);
        if (want < 0) dy = std::min(0.0f, std::max(want, cbTop + child.marginTop - y));
    }
    if (given(child.cssLeft)) {
        float want = port.x0 + child.cssLeft.resolve(port.x1 - port.x0, child.fontSize, vpW, vpH) - x;
        if (want > 0) dx = std::max(0.0f, std::min(want, cbRight - child.marginRight - (x + child.width)));
    }
    if (dx == 0 && given(child.cssRight)) {
        float want = port.x1 - child.cssRight.resolve(port.x1 - port.x0, child.fontSize, vpW, vpH) - (x + child.width);
        if (want < 0) dx = std::min(0.0f, std::max(want, cbLeft + child.marginLeft - x));
    }
}

// The layered descendants a stacking context paints, in tree order, with
// where each sits. It walks the same offsets, scrolling and clips as
// paintChildren, and passes through positioned boxes with z-index: auto
// (their layered descendants belong to this context), but not into boxes
// that start a context of their own.
struct LayerWalk {
    std::vector<PaintLayer>& out;
    std::vector<ClipRect> clips;
    std::vector<ClipRect> ports;
    // The box of the element the children visited are of (not an anonymous one)
    const LayoutBox* holder = nullptr;
    float holderX = 0, holderY = 0;
    // In a 3D rendering context every layer is a plane that holds its own
    // layers, whether it starts a stacking context or not
    bool planes = false;
    bool transparent = false;  // with the boxes of opacity: 0, which are hit

    void children(const LayoutBox& box, float x, float y) {
        for (const LayoutBox& child : box.children) {
            if (child.type == LayoutType::None || (child.opacity <= 0.001f && !transparent)) continue;
            if (child.positionType == 3) continue;  // fixed: the frame's root paints them
            float dx = 0, dy = 0;
            if (child.positionType == 4) stickyShift(child, box, x, y, ports, dx, dy);
            bool flexItem = box.type == LayoutType::Flex || box.type == LayoutType::Grid;
            bool layered = isLayered(child, box);
            bool context = startsContext(child, flexItem) || (planes && layered);
            if (layered) {
                PaintLayer layer{&child, x + dx, y + dy, !clips.empty(), {}, ports, layered && context,
                                 holder, holderX, holderY};
                if (layer.clipped) layer.clip = clips.back();
                out.push_back(std::move(layer));
            }
            if (!context) descend(child, x + dx + child.x, y + dy + child.y);
        }
    }

    void descend(const LayoutBox& box, float x, float y) {
        if (box.children.empty()) return;
        struct HolderScope {
            LayerWalk& walk;
            const LayoutBox* box = walk.holder;
            float x = walk.holderX, y = walk.holderY;
            ~HolderScope() {
                walk.holder = box;
                walk.holderX = x;
                walk.holderY = y;
            }
        } outer{*this};
        if (!box.anonymous) {
            holder = &box;
            holderX = x;
            holderY = y;
        }
        if (!clipsContent(box)) {
            children(box, x, y);
            return;
        }
        const float padX = x + box.borderLeft, padY = y + box.borderTop;
        ClipRect clip{padX, padY, padX + std::max(0.0f, box.width - box.borderLeft - box.borderRight),
                      padY + std::max(0.0f, box.height - box.borderTop - box.borderBottom)};
        bool port = isScrollContainer(box);
        if (port) ports.push_back(clip);
        if (!clips.empty()) {
            const ClipRect& o = clips.back();
            clip = {std::max(clip.x0, o.x0), std::max(clip.y0, o.y0), std::min(clip.x1, o.x1), std::min(clip.y1, o.y1)};
        }
        roundClip(box, padX, padY, padX + std::max(0.0f, box.width - box.borderLeft - box.borderRight),
                  padY + std::max(0.0f, box.height - box.borderTop - box.borderBottom), clips.empty() ? nullptr : &clips.back(),
                  clip);
        clips.push_back(clip);
        ScrollOffset offset = scrollOffsetOf(box);
        children(box, x - offset.x, y - offset.y);
        clips.pop_back();
        if (port) ports.pop_back();
    }
};

// The planes of the 3D rendering context `layer` is in, in document order:
// its box and, when that shares its space, the layers inside it, each with
// the product of the matrices down to it (CSS Transforms 2 §4.1). `outer`:
// that of the box around it, null at the root of the context. A child of a
// flat element in the box is no part of its context: what it and the layers in
// it show lies in the plane of the box, seen through `flatIn`.
struct Plane {
    PaintLayer layer;
    Matrix4 matrix;
    bool away = false;  // its back is towards the viewer
};
void collectPlanes(PaintLayer layer, const Matrix4* flatIn, const Matrix4* outer, bool transparent,
                   std::vector<Plane>& out) {
    constexpr size_t kMaxPlanes = 2000;
    if (out.size() >= kMaxPlanes) return;
    const LayoutBox& box = *layer.box;
    const float x = layer.x + box.x, y = layer.y + box.y;
    Matrix4 own;
    boxMatrix(box, x, y, layer.parent, layer.parentX, layer.parentY, own);
    if (outer) own = *outer * own;
    Matrix4 matrix = own;
    if (flatIn) {
        for (int column = 0; column < 4; column++) matrix.m[column * 4 + 2] = 0;
        matrix = *flatIn * matrix;
    }
    std::vector<PaintLayer> inside;
    if (sharesSpace(box)) {
        LayerWalk walk{inside, {}, layer.scrollports, layer.parent, layer.parentX, layer.parentY, true, transparent};
        if (!box.anonymous) {
            walk.holder = &box;
            walk.holderX = x;
            walk.holderY = y;
        }
        walk.children(box, x, y);
        std::stable_sort(inside.begin(), inside.end(),
                         [](const PaintLayer& a, const PaintLayer& b) { return layerZ(*a.box) < layerZ(*b.box); });
        // A clip inside this plane, where it is seen (the clip around the
        // context stays in force)
        const Affine seen = matrix.flatten();
        for (PaintLayer& inner : inside) {
            if (inner.clipped) {
                ClipRect& c = inner.clip;
                float cx = c.x0, cy = c.y0, cw = c.x1 - c.x0, ch = c.y1 - c.y0;
                seen.mapRect(cx, cy, cw, ch);
                c = {cx, cy, cx + cw, cy + ch};
                if (layer.clipped) {
                    const ClipRect& o = layer.clip;
                    c = {std::max(c.x0, o.x0), std::max(c.y0, o.y0), std::min(c.x1, o.x1), std::min(c.y1, o.y1)};
                }
            } else if (layer.clipped) {
                inner.clipped = true;
                inner.clip = layer.clip;
            }
        }
    }
    out.push_back({std::move(layer), matrix, own.showsBack()});
    for (PaintLayer& inner : inside) {
        const bool child = inner.parent == &box;
        collectPlanes(std::move(inner), child ? flatIn : &matrix, child ? &own : nullptr, transparent, out);
    }
}

// The planes of the context whose root is `layer`, back to front
std::vector<Plane> planesBackToFront(const PaintLayer& layer, bool transparent) {
    std::vector<Plane> planes;
    collectPlanes(layer, nullptr, nullptr, transparent, planes);
    if (planes.size() < 2) return planes;
    std::vector<ProjectedBox> seen;
    seen.reserve(planes.size());
    for (const Plane& p : planes)
        seen.push_back(projectBox(p.matrix, p.layer.x + p.layer.box->x, p.layer.y + p.layer.box->y, p.layer.box->width,
                                  p.layer.box->height));
    std::vector<Plane> sorted;
    sorted.reserve(planes.size());
    for (int i : depthOrder(seen)) sorted.push_back(std::move(planes[(size_t)i]));
    return sorted;
}

void paintPlacedLayer(const PaintLayer& layer);

void paintLayer(const PaintLayer& layer) {
    const LayoutBox& box = *layer.box;
    if (s_push_transform && sharesSpace(box)) {
        for (const Plane& plane : planesBackToFront(layer, false)) {
            Placed3dScope placed(*plane.layer.box, plane.matrix, sharesSpace(*plane.layer.box), plane.away);
            paintPlacedLayer(plane.layer);
        }
        return;
    }
    Matrix4 matrix;
    if (layer.parent && layer.parent->perspective > 0 && !box.transform.empty() &&
        boxMatrix(box, layer.x + box.x, layer.y + box.y, layer.parent, layer.parentX, layer.parentY, matrix)) {
        Placed3dScope placed(box, matrix, false, matrix.showsBack());
        paintPlacedLayer(layer);
        return;
    }
    paintPlacedLayer(layer);
}

void paintPlacedLayer(const PaintLayer& layer) {
    std::vector<ClipRect> clips, ports = layer.scrollports;
    clips.swap(t_clipStack);
    ports.swap(t_frame.scrollports);
    if (layer.clipped) {
        t_clipStack.push_back(layer.clip);
        if (s_push_clip) s_push_clip(layer.clip.x0, layer.clip.y0, std::max(0.0f, layer.clip.x1 - layer.clip.x0),
                                     std::max(0.0f, layer.clip.y1 - layer.clip.y0));
    }
    // A positioned box inside a rounded clipping box is clipped to its curve too
    ShapeClip shape;
    if (layer.clipped) shape = beginShapeClip(layer.clip);
    const LayoutBox* outer = t_frame.contextLayer;
    t_frame.contextLayer = layer.context ? layer.box : nullptr;
    paintBox(*layer.box, layer.x, layer.y, t_frame.viewBottom, 0);
    t_frame.contextLayer = outer;
    endShapeClip(shape);
    if (layer.clipped && s_pop_clip) s_pop_clip();
    clips.swap(t_clipStack);
    ports.swap(t_frame.scrollports);
}

// Paints `box`'s children whose top-left is relative to (x, y). In-flow
// children paint in tree order; layered ones are left to their stacking
// context. When `box` starts a context, it paints its layers around its
// in-flow content (CSS 2.1 Appendix E): negative z-index first, then the
// rest by z-index, z-index: auto counting as 0. The frame's root also
// paints the fixed boxes, at the viewport, unscrolled and unclipped.
void paintChildBoxes(const LayoutBox& box, float x, float y, float viewportHeight, bool context) {
    std::vector<PaintLayer> layers;
    // (the layers of a box in a 3D rendering context are planes beside it)
    if (context && t_placed.alone && t_placed.box == &box) context = false;
    if (context) {
        LayerWalk walk{layers, {}, t_frame.scrollports};
        if (!t_clipStack.empty()) walk.clips.push_back(t_clipStack.back());
        if (!box.anonymous) {
            walk.holder = &box;
            walk.holderX = box.screenX;
            walk.holderY = box.screenY;
        }
        walk.children(box, x, y);
        if (&box == t_frame.root) {
            std::vector<const LayoutBox*> fixed;
            collectFixed(box, fixed);
            for (const LayoutBox* f : fixed)
                layers.push_back({f, t_frame.viewX, t_frame.viewY, false, {}, {}, true});
        }
        std::stable_sort(layers.begin(), layers.end(),
                         [](const PaintLayer& a, const PaintLayer& b) { return layerZ(*a.box) < layerZ(*b.box); });
    }
    size_t next = 0;
    for (; next < layers.size() && layerZ(*layers[next].box) < 0; ++next) paintLayer(layers[next]);
    for (const auto& child : box.children) {
        if (isLayered(child, box)) continue;
        paintBox(child, x, y, viewportHeight, 0);
    }
    for (; next < layers.size(); ++next) paintLayer(layers[next]);
}

} // namespace

std::vector<const LayoutBox*> fixedBoxesInPaintOrder(const LayoutBox& root) {
    std::vector<const LayoutBox*> out;
    if (root.positionType == 3) out.push_back(&root);
    collectFixed(root, out);
    std::stable_sort(out.begin(), out.end(),
                     [](const LayoutBox* a, const LayoutBox* b) { return layerZ(*a) < layerZ(*b); });
    return out;
}

namespace {

bool containsPoint(const LayoutBox& box, float x, float y) {
    return x >= box.screenX && x < box.screenX + box.width && y >= box.screenY && y < box.screenY + box.height;
}

struct HitLayer {
    const LayoutBox* box;
    bool context;
    const LayoutBox* parent = nullptr;  // its parent element's box (PaintLayer::parent)
};

// The layered descendants `box`'s stacking context holds (LayerWalk's, from
// where they were last placed), less those clipped away at the point
void collectHitLayers(const LayoutBox& box, float x, float y, std::vector<HitLayer>& out,
                      const LayoutBox* holder = nullptr) {
    if (clipsContent(box) && !containsPoint(box, x, y)) return;
    if (!box.anonymous) holder = &box;
    const bool items = box.type == LayoutType::Flex || box.type == LayoutType::Grid;
    for (const LayoutBox& child : box.children) {
        if (child.type == LayoutType::None || child.positionType == 3) continue;
        const bool context = startsContext(child, items);
        if (isLayered(child, box)) out.push_back({&child, context, holder});
        if (!context) collectHitLayers(child, x, y, out, holder);
    }
}

void collectFixedLayers(const LayoutBox& box, std::vector<HitLayer>& out) {
    for (const LayoutBox& child : box.children) {
        if (child.type == LayoutType::None) continue;
        if (child.positionType == 3) out.push_back({&child, true});
        collectFixedLayers(child, out);
    }
}

// The 3D space of the preserve-3d boxes around the one being painted or hit
// (preserve-3d makes a stacking context: what is in it is visited inside it)
thread_local bool t_in3d = false;
thread_local Matrix4 t_space3d;

struct Space3dScope {
    bool away = false;  // backface-visibility: hidden, seen from behind
    bool changed = false;
    bool wasIn3d = false;
    Matrix4 outer;

    explicit Space3dScope(const LayoutBox& box) {
        const bool placed = t_placed.box == &box;
        if (!t_in3d && !box.preserve3d && !box.backfaceHidden) return;
        Matrix4 own;
        if (placed) {
            own = t_placed.matrix;
        } else {
            if (!box.transform.empty() && !parseTransformList(box.transform, box.width, box.height, box.fontSize, own))
                own = Matrix4();
            if (t_in3d) own = t_space3d * own;
        }
        away = box.backfaceHidden && (placed ? t_placed.away : own.showsBack());
        changed = true;
        wasIn3d = t_in3d;
        outer = t_space3d;
        t_in3d = sharesSpace(box);
        t_space3d = own;
    }
    ~Space3dScope() {
        if (!changed) return;
        t_in3d = wasIn3d;
        t_space3d = outer;
    }
    Space3dScope(const Space3dScope&) = delete;
    Space3dScope& operator=(const Space3dScope&) = delete;
};

const LayoutBox* hitBox(const LayoutBox& box, float x, float y, bool context, bool root);

// While boxesAtPoint asks: what is hit is noted here, and looked behind
thread_local std::vector<const LayoutBox*>* t_allHits = nullptr;

// paintLayer backwards
const LayoutBox* hitLayer(const HitLayer& layer, float x, float y) {
    const LayoutBox& box = *layer.box;
    const bool shares = sharesSpace(box);
    if (!shares && !(layer.parent && layer.parent->perspective > 0 && !box.transform.empty()))
        return hitBox(box, x, y, layer.context, false);
    PaintLayer at{&box, box.screenX - box.x, box.screenY - box.y, false, {}, {}, layer.context, layer.parent};
    if (at.parent) {
        at.parentX = at.parent->screenX;
        at.parentY = at.parent->screenY;
    }
    std::vector<Plane> planes = shares ? planesBackToFront(at, true) : std::vector<Plane>();
    if (!shares) {
        Matrix4 matrix;
        boxMatrix(box, box.screenX, box.screenY, at.parent, at.parentX, at.parentY, matrix);
        planes.push_back({std::move(at), matrix, matrix.showsBack()});
    }
    for (auto plane = planes.rbegin(); plane != planes.rend(); ++plane) {
        const ClipRect& clip = plane->layer.clip;
        if (plane->layer.clipped && (x < clip.x0 || x >= clip.x1 || y < clip.y0 || y >= clip.y1)) continue;
        const LayoutBox& hittable = *plane->layer.box;
        const bool alone = sharesSpace(hittable);
        Placed3dScope placed(hittable, plane->matrix, alone, plane->away);
        if (const LayoutBox* hit = hitBox(hittable, x, y, plane->layer.context && !alone, false)) return hit;
    }
    return nullptr;
}

// paintChildBoxes backwards: what paints last is on top, and hit first
const LayoutBox* hitBox(const LayoutBox& box, float x, float y, bool context, bool root) {
    // A transformed box is hit where it appears: the point is taken back to
    // where the box and its content were laid out
    if (Affine seen, back; seenThrough(box, box.screenX, box.screenY, seen)) {
        if (!seen.invert(back) || !back.shows(x, y)) return nullptr;
        back.map(x, y);
    }
    // What clip-path cuts off takes no pointer events, nor does the content
    // there (CSS Masking 1 §5)
    if (ClipShape shape; !box.clipPath.empty() &&
                         parseClipPath(box.clipPath, box.width, box.height, box.fontSize, shape) &&
                         !clipShapeContains(shape, x - box.screenX, y - box.screenY))
        return nullptr;
    Space3dScope space(box);
    if (space.away) return nullptr;
    std::vector<HitLayer> layers;
    if (context) {
        collectHitLayers(box, x, y, layers);
        if (root) collectFixedLayers(box, layers);
        std::stable_sort(layers.begin(), layers.end(),
                         [](const HitLayer& a, const HitLayer& b) { return layerZ(*a.box) < layerZ(*b.box); });
    }
    auto layer = layers.rbegin();
    for (; layer != layers.rend() && layerZ(*layer->box) >= 0; ++layer) {
        if (const LayoutBox* hit = hitLayer(*layer, x, y)) return hit;
    }
    // A clipping box's content is only visible (and hit) inside it
    if (!clipsContent(box) || containsPoint(box, x, y)) {
        for (auto child = box.children.rbegin(); child != box.children.rend(); ++child) {
            if (child->type == LayoutType::None || isLayered(*child, box)) continue;
            if (const LayoutBox* hit = hitBox(*child, x, y, startsContext(*child, false), false)) return hit;
        }
    }
    for (; layer != layers.rend(); ++layer) {
        if (const LayoutBox* hit = hitLayer(*layer, x, y)) return hit;
    }
    if (!takesPointerAt(box, x, y)) return nullptr;
    if (!t_allHits) return &box;
    t_allHits->push_back(&box);
    return nullptr;
}

} // namespace

const LayoutBox* boxAtPoint(const LayoutBox& root, float x, float y) {
    return hitBox(root, x, y, true, true);
}

std::vector<const LayoutBox*> boxesAtPoint(const LayoutBox& root, float x, float y) {
    std::vector<const LayoutBox*> hits;
    t_allHits = &hits;
    hitBox(root, x, y, true, true);
    t_allHits = nullptr;
    return hits;
}

static void paintBoxImpl(const LayoutBox& box, float offsetX, float offsetY, float viewportHeight, float scrollY);

namespace {

// While a transformed box paints: its matrix is pushed on the renderer and
// multiplied into the frame's, and the clip in force is restated in the
// box's own (untransformed) coordinates
struct TransformScope {
    bool active = false;
    bool flat = false;  // scale(0) and the like: the box has no area to paint
    PaintTransform outer;
    std::vector<ClipRect> outerClips;

    TransformScope(const LayoutBox& box, float x, float y) {
        Affine m, inverse;
        if ((box.transform.empty() && t_placed.box != &box) || !s_push_transform || !seenThrough(box, x, y, m)) return;
        if (!m.invert(inverse)) {
            flat = true;
            return;
        }
        active = true;
        outer = t_transform;
        t_transform.matrix = outer.active ? outer.matrix * m : m;
        t_transform.active = true;
        pushMatrix(m);
        outerClips.swap(t_clipStack);
        if (!outerClips.empty()) {
            ClipRect clip = outerClips.back();
            float cx = clip.x0, cy = clip.y0, cw = clip.x1 - clip.x0, ch = clip.y1 - clip.y0;
            inverse.mapRect(cx, cy, cw, ch);
            ClipRect inside = clip;
            inside.x0 = cx;
            inside.y0 = cy;
            inside.x1 = cx + cw;
            inside.y1 = cy + ch;
            if (m.isTranslation()) {
                inside.left -= m.e;
                inside.right -= m.e;
                inside.top -= m.f;
                inside.bottom -= m.f;
            } else {
                inside.radius = 0;
                inside.uneven = false;
            }
            t_clipStack.push_back(inside);
        }
    }
    ~TransformScope() {
        if (!active) return;
        t_clipStack.swap(outerClips);
        s_pop_transform();
        t_transform = outer;
    }
};

}  // namespace

// ---------------------------------------------------------------------------
// background-clip: text (CSS Backgrounds 4 §2.1): the background of the
// nearest such box, sampled under each character of its text
// ---------------------------------------------------------------------------

namespace {

struct ClipTextBackground {
    const LayoutBox* box = nullptr;
    float x = 0, y = 0;            // its border box on screen (a table: its grid)
    float height = 0;
    bool sampled = false;
    int pw = 0, ph = 0;
    std::vector<uint8_t> pixels;   // its gradient, coarsely (straight RGBA)
};
thread_local ClipTextBackground* s_clipText = nullptr;

// While a background-clip: text box paints (itself and its children)
struct ClipTextScope {
    ClipTextBackground background;
    ClipTextBackground* previous = nullptr;
    bool active = false;
    ClipTextScope(const LayoutBox& box, float x, float y) {
        if (!box.bgClipText) return;
        background.box = &box;
        background.x = x;
        background.y = y + box.captionTop;
        background.height = box.height - box.captionTop - box.captionBottom;
        previous = s_clipText;
        s_clipText = &background;
        active = true;
    }
    ~ClipTextScope() {
        if (active) s_clipText = previous;
    }
};

// The clip-text background's colour at a screen point; false where it has none
bool clipTextColor(ClipTextBackground& bg, float x, float y, uint32_t& color) {
    const LayoutBox& box = *bg.box;
    // A table's captions are outside its background
    if ((box.captionTop != 0 && y < bg.y) || (box.captionBottom != 0 && y > bg.y + bg.height)) return false;
    if (isGradientBackground(box.backgroundImage)) {
        if (!bg.sampled) {
            bg.sampled = true;
            GradientBackground g;
            g.image = box.backgroundImage;
            g.size = box.bgSize;
            g.position = box.bgPosition;
            g.repeat = box.bgRepeat;
            g.width = box.width;
            g.height = bg.height;
            g.borderTop = box.borderTop;
            g.borderRight = box.borderRight;
            g.borderBottom = box.borderBottom;
            g.borderLeft = box.borderLeft;
            bg.pw = std::clamp((int)std::lround(box.width / 2), 1, 512);
            bg.ph = std::clamp((int)std::lround(bg.height / 2), 1, 64);
            if (!rasterizeGradientBackground(g, bg.pw, bg.ph, bg.pixels)) bg.pixels.clear();
        }
        if (!bg.pixels.empty()) {
            int i = std::clamp((int)((x - bg.x) / box.width * bg.pw), 0, bg.pw - 1);
            int j = std::clamp((int)((y - bg.y) / bg.height * bg.ph), 0, bg.ph - 1);
            const uint8_t* p = &bg.pixels[((size_t)j * bg.pw + i) * 4];
            if (p[3] >= 128) {
                color = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
                return true;
            }
        }
    }
    if (box.hasBgColor) {
        color = box.bgColor;
        return true;
    }
    return false;
}

} // namespace

// Text as it goes to the font: the small capitals of font-variant-caps are
// capitals of a smaller size. Calls f(part, x, font size); returns where it ends.
template <typename F>
static float eachFontRun(const std::string& text, float x, float fontSize, const LayoutBox* font, F f) {
    auto width = [&](const std::string& part, float size) {
        return s_text_width ? s_text_width(part, size, font) : part.length() * size * 0.5f;  // rough estimate
    };
    if (!font || (!font->smallCapsLower && !font->smallCapsUpper)) {
        f(text, x, fontSize);
        return x + width(text, fontSize);
    }
    for (const CapsSegment& part : capsSegments(text, font->smallCapsLower, font->smallCapsUpper)) {
        const float size = part.small ? fontSize * kSmallCapsScale : fontSize;
        f(part.text, x, size);
        x += width(part.text, size);
    }
    return x;
}

// The ascent a marker's bullet is sized by
static float markerAscent(const LayoutBox& marker) {
    return marker.fontAscent > 0 ? marker.fontAscent : std::round(marker.fontSize * 0.93f);
}

bool markerImageSize(const LayoutBox& marker, float& width, float& height) {
    if (!marker.isMarker || (marker.bgTextureId == 0 && marker.bgSvgData.empty())) return false;
    width = marker.bgNaturalWidth;
    height = marker.bgNaturalHeight;
    // An image without a size of its own is a square of half the ascent
    if (width <= 0 || height <= 0) width = height = std::floor(markerAscent(marker) / 2);
    return true;
}

static void fillRect(float x, float y, float w, float h, uint32_t color, uint8_t alpha) {
    if (alpha < 255 && s_gfx_rrect) s_gfx_rrect(x, y, w, h, 0, color, alpha);
    else if (s_gfx_rect) s_gfx_rect(x, y, w, h, color);
}

static uint8_t scaledAlpha(uint8_t alpha, float opacity) {
    return (uint8_t)std::lround(alpha * std::clamp(opacity, 0.0f, 1.0f));
}

// A list marker that isn't text: its image, or its bullet, with the start of
// the marker at `x` (for a right-to-left item, its end: x is the right side)
static bool paintMarkerGraphic(const LayoutBox& marker, float x, float baseline) {
    float w, h;
    if (markerImageSize(marker, w, h)) {
        const float left = marker.rtl ? x - w : x;
        if (!marker.bgSvgData.empty()) {
            if (marker.bgSvgKey.empty())
                marker.bgSvgKey = "web_svg_" + std::to_string(std::hash<std::string>()(marker.bgSvgData));
            if (s_gfx_svg) s_gfx_svg(left, baseline - h, w, h, marker.bgSvgData, marker.bgSvgKey, 0x000000);
        } else if (s_gfx_texture) {
            s_gfx_texture(left, baseline - h, w, h, marker.bgTextureId);
        }
        return true;
    }
    if (marker.markerSymbol == MarkerSymbol::Text) return false;
    const float ascent = markerAscent(marker);
    const BulletBox bullet = bulletBox(ascent);
    const uint8_t alpha = scaledAlpha(marker.colorAlpha, marker.paintOpacity);
    const float left = std::round(marker.rtl ? x - bullet.size : x), top = std::round(baseline - ascent + bullet.top);
    if (bullet.size <= 0 || alpha == 0) return true;
    if (marker.markerSymbol == MarkerSymbol::Square || !s_gfx_raster) {
        fillRect(left, top, bullet.size, bullet.size, marker.color, alpha);
        return true;
    }
    const int side = (int)bullet.size + 2;
    const std::string key = "bullet:" + std::to_string((int)marker.markerSymbol) + ":" + std::to_string(side) + ":" +
                            std::to_string(marker.color) + ":" + std::to_string(alpha);
    s_gfx_raster(key, left - 1, top - 1, side, side, [&](std::vector<uint8_t>& rgba) {
        return rasterizeBullet(marker.markerSymbol, bullet.size, marker.color, alpha, rgba);
    });
    return true;
}

// One run of text. With a transparent -webkit-text-fill-color the glyphs
// show the enclosing background-clip: text box's background instead (one
// colour per character, sampled at its middle), or nothing.
static void drawTextRun(const std::string& text, float x, float y, uint32_t color, const LayoutBox& box) {
    if (!s_text_render) return;
    if (!box.textFillTransparent) {
        eachFontRun(text, x, box.fontSize, &box, [&](const std::string& part, float at, float size) {
            s_text_render(part, at, y, color, size, &box);
        });
        return;
    }
    if (!s_clipText || !s_text_width) return;
    size_t i = 0;
    while (i < text.size()) {
        // One code point (UTF-8)
        unsigned char lead = (unsigned char)text[i];
        size_t n = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
        n = std::min(n, text.size() - i);
        const std::string ch = text.substr(i, n);
        const float before = measureTextWidth(text.substr(0, i), box.fontSize, &box);
        const float width = measureTextWidth(ch, box.fontSize, &box);
        uint32_t c;
        if (ch != " " && clipTextColor(*s_clipText, x + before + width / 2, y - box.fontSize * 0.35f, c)) {
            // The glyph shows the background, which is opaque there: the
            // run's own (transparent) fill alpha is not the glyph's
            LayoutBox& run = const_cast<LayoutBox&>(box);  // restored below
            const uint8_t ownAlpha = run.colorAlpha;
            run.colorAlpha = 255;
            eachFontRun(ch, x + before, box.fontSize, &box, [&](const std::string& part, float at, float size) {
                s_text_render(part, at, y, c, size, &box);
            });
            run.colorAlpha = ownAlpha;
        }
        i += n;
    }
}

// The lines of a box's text-decoration that are in `which`, from x0 to x1.
// `shadow`: in its colour, moved by its offset, instead of their own
static void paintDecorations(const LayoutBox& box, uint8_t which, float x0, float x1, float baseline,
                             const BoxShadow* shadow) {
    if (x1 <= x0) return;
    const float ascent = box.fontAscent > 0 ? box.fontAscent : std::round(box.fontSize * 0.93f);
    for (const TextDecorationLines& d : box.decorations) {
        uint32_t color = d.color;
        uint8_t alpha = d.alpha;
        float dx = 0, dy = 0;
        if (shadow) {
            color = (uint32_t)shadow->r << 16 | (uint32_t)shadow->g << 8 | shadow->b;
            alpha = shadow->a;
            dx = shadow->offsetX;
            dy = shadow->offsetY;
        }
        alpha = scaledAlpha(alpha, box.paintOpacity);
        if (alpha == 0) continue;
        for (const uint8_t line : {TextDecorationLines::Underline, TextDecorationLines::Overline,
                                   TextDecorationLines::LineThrough}) {
            if (!(d.lines & which & line)) continue;
            for (const DecorationStroke& stroke : decorationStrokes(d, line, ascent)) {
                const float left = x0 + dx, right = x1 + dx, t = stroke.thickness;
                const float y = std::round(baseline) + stroke.y + dy;
                if (shadow && shadow->blur > 0) {
                    ShadowBox around;
                    around.width = x1 - x0;
                    around.height = t;
                    BoxShadow blurred = *shadow;
                    blurred.a = alpha;
                    const float top = d.style == TextDecorationLines::Wavy ? stroke.y - t / 2 : stroke.y;
                    if (s_gfx_shadow) s_gfx_shadow(x0, std::round(baseline) + top, around, blurred);
                } else if (d.style == TextDecorationLines::Wavy && s_gfx_raster) {
                    // The middle is between two rows or on one, as the thickness asks
                    const int half = (int)std::ceil(waveExtent(t)) + 1;
                    const int height = 2 * half + 1, width = (int)std::ceil(right - left);
                    char key[96];
                    std::snprintf(key, sizeof key, "wave:%.2f:%06x:%d:%d", t, color, (int)alpha, width);
                    s_gfx_raster(key, left, std::floor(y) - (float)half, width, height, [&](std::vector<uint8_t>& rgba) {
                        return rasterizeWave(t, color, alpha, width, height, rgba);
                    });
                } else if (d.style == TextDecorationLines::Dotted || d.style == TextDecorationLines::Dashed) {
                    const bool round = d.style == TextDecorationLines::Dotted && t > 3 && s_gfx_rrect;
                    for (const auto& [from, to] : decorationMarks(d.style, t, right - left)) {
                        if (round) s_gfx_rrect(left + from, y, t, t, t / 2, color, alpha);
                        else fillRect(std::round(left + from), y, std::round(to - from), t, color, alpha);
                    }
                } else {
                    fillRect(left, y, right - left, t, color, alpha);
                }
            }
        }
    }
}

// A stretch of a line of text with its shadows and decorations (CSS Text
// Decoration 3 §2.1, §4): the shadows under everything, first one on top,
// then underlines and overlines, the glyphs, and line-through over them.
// `spaceLeft` and `spaceRight` are spaces beside it that are decorated too.
static void paintTextLine(const std::string& text, float x, float baseline, float width, uint32_t color,
                          const LayoutBox& box, float wordSpacing = 0, float spaceLeft = 0, float spaceRight = 0) {
    constexpr uint8_t kUnder = TextDecorationLines::Underline | TextDecorationLines::Overline;
    // Each word at its place where a justified line widens the spaces
    auto eachWord = [&](auto draw) {
        if (wordSpacing <= 0) {
            draw(text, x);
            return;
        }
        float extra = 0;
        for (size_t i = 0; i < text.size();) {
            const size_t end = std::min(text.find(' ', i), text.size());
            if (end > i) draw(text.substr(i, end - i), x + extra + (i ? measureTextWidth(text.substr(0, i), box.fontSize, &box) : 0));
            extra += wordSpacing;
            i = end + 1;
        }
    };
    if (!box.decorations.empty() && width < 0) width = measureTextWidth(text, box.fontSize, &box);
    const float x0 = x - spaceLeft, x1 = x + width + spaceRight;
    const bool glyphs = text != "\t";
    if (!box.textShadow.empty()) {
        const std::vector<BoxShadow> shadows = parseBoxShadow(box.textShadow, box.color, box.fontSize);
        for (size_t i = shadows.size(); i-- > 0;) {
            const BoxShadow& shadow = shadows[i];
            paintDecorations(box, 0xFF, x0, x1, baseline, &shadow);
            if (!glyphs || !s_text_shadow) continue;
            eachWord([&](const std::string& word, float at) {
                eachFontRun(word, at, box.fontSize, &box, [&](const std::string& part, float partX, float size) {
                    s_text_shadow(part, partX + shadow.offsetX, baseline + shadow.offsetY, size, box, shadow);
                });
            });
        }
    }
    paintDecorations(box, kUnder, x0, x1, baseline, nullptr);
    if (glyphs) eachWord([&](const std::string& word, float at) { drawTextRun(word, at, baseline, color, box); });
    paintDecorations(box, TextDecorationLines::LineThrough, x0, x1, baseline, nullptr);
}

// A list item's marker outside it, on the baseline of its first line. An
// item that clips its content clips the marker away too.
static void paintMarker(const LayoutBox& box, float screenX, float screenY) {
    const LayoutBox& marker = *box.marker;
    marker.paintOpacity = box.paintOpacity;
    const bool clips = clipsContent(box);
    if (clips && s_push_clip) {
        s_push_clip(screenX + box.borderLeft, screenY + box.borderTop,
                    std::max(0.0f, box.width - box.borderLeft - box.borderRight),
                    std::max(0.0f, box.height - box.borderTop - box.borderBottom));
    }
    const float edge = marker.rtl ? screenX + box.width - box.borderRight - box.paddingRight
                                  : screenX + box.borderLeft + box.paddingLeft;
    const float baseline = screenY + (box.firstBaseline >= 0 ? box.firstBaseline
                                      : box.borderTop + box.paddingTop + marker.fontSize + marker.halfLeadingShift());
    float w, h;
    const float away = markerImageSize(marker, w, h) ? w + kMarkerImageGap : bulletBox(markerAscent(marker)).outside;
    if (!paintMarkerGraphic(marker, marker.rtl ? edge + away : edge - away, baseline) && !marker.text.empty()) {
        const float width = measureTextWidth(marker.text, marker.fontSize, &marker);
        paintTextLine(marker.rtl ? visualText(marker.text, true) : marker.text, marker.rtl ? edge : edge - width, baseline,
                      width, marker.color, marker);
    }
    if (clips && s_pop_clip) s_pop_clip();
}

void paintBox(const LayoutBox& box, float offsetX, float offsetY,
              float viewportHeight, float scrollY) {
    if (t_frame.active) {
        paintBoxImpl(box, offsetX, offsetY, viewportHeight, scrollY);
        return;
    }
    // A new frame: (offsetX, offsetY) is where the root box paints; the
    // viewport (fixed boxes' containing block) starts the gutter before it
    t_frame.active = true;
    t_frame.viewX = offsetX - s_rootOffsetX;
    t_frame.viewY = offsetY - s_rootOffsetY;
    t_frame.viewW = layoutViewportWidth();
    t_frame.viewBottom = viewportHeight;
    t_frame.root = &box;
    t_frame.contextLayer = nullptr;
    t_frame.scrollports.clear();
    t_frame.count = 0;
    t_frame.depth = 0;
    t_frame.opacity = 1.0f;
    t_transform = {};
    paintBoxImpl(box, offsetX, offsetY, viewportHeight, scrollY);
    t_frame.active = false;
    t_frame.root = nullptr;
}

// The box whose two filter passes are being painted (it paints as usual)
static thread_local const LayoutBox* t_filterPass = nullptr;
// The same box when its layer's mask does its clip-path
static thread_local const LayoutBox* t_clipInMask = nullptr;

// backdrop-filter: the page under the box, filtered, behind its background
static void paintBackdrop(const LayoutBox& box, float screenX, float screenY) {
    if (box.backdropFilter.empty() && box.backdropBlur <= 0) return;
    std::vector<FilterOp> ops;
    if (!box.backdropFilter.empty() &&
        (!parseFilterList(box.backdropFilter, box.fontSize, box.color, ops) || ops.empty()))
        return;
    if (box.backdropFilter.empty()) {
        FilterOp blur;
        blur.kind = FilterOp::Kind::Blur;
        blur.amount = box.backdropBlur;
        ops.push_back(blur);
    }
    const bool upright = !t_transform.active || t_transform.matrix.isTranslation();
    if (upright && ((!box.unevenRadii && !box.ellipticRadii) || !s_backdrop_mask)) {
        atScreenCoordinates([&](float dx, float dy) {
            if (box.backdropFilter.empty() && s_backdrop_blur)
                s_backdrop_blur(screenX + dx, screenY + dy, box.width, box.height, box.borderRadius, box.backdropBlur);
            else if (s_backdrop_filter)
                s_backdrop_filter(screenX + dx, screenY + dy, box.width, box.height, box.borderRadius, ops);
        });
        return;
    }
    if (!s_backdrop_mask || box.width <= 0 || box.height <= 0) return;
    // Any other shape is a mask over the screen rectangle that holds it
    const Affine matrix = t_transform.active ? t_transform.matrix : Affine();
    float x = 0, y = 0;
    int columns = 0, rows = 0;
    if (!screenRect(matrix, screenX, screenY, box.width, box.height, x, y, columns, rows)) return;
    const std::vector<uint8_t> mask = roundedMask(matrix, screenX, screenY, box.width, box.height, box.usedCornerRadius,
                                                  box.usedCornerRadiusY, x, y, columns, rows);
    const float scale = matrix.scaleAt(screenX + box.width / 2, screenY + box.height / 2);
    if (!(scale > 0) || !std::isfinite(scale)) return;
    for (FilterOp& op : ops) {
        if (op.kind != FilterOp::Kind::Blur && op.kind != FilterOp::Kind::DropShadow) continue;
        op.amount *= scale;
        op.offsetX *= scale;
        op.offsetY *= scale;
    }
    onScreen([&] { s_backdrop_mask(x, y, (float)columns, (float)rows, ops, mask, columns, rows); });
}

// A box's shadows and background at its border box's screen position
static void paintBackground(const LayoutBox& box, float screenX, float screenY) {
    // The background colour's own alpha (rgba(), #rrggbbaa) times opacity
    uint8_t alpha = (uint8_t)std::lround(box.bgAlpha * box.paintOpacity);
    
    // Outer shadows under everything the box paints (CSS Backgrounds 3 §7.1)
    paintShadows(box, screenX, screenY, false);

    paintBackdrop(box, screenX, screenY);

    // Row and row-group backgrounds show through their cells only, not the
    // border-spacing between them (CSS 2.1 §17.5.1)
    // mask-image: the background shows through the mask's alpha; while an
    // SVG mask is loading (or a raster one, not drawn) the box paints no
    // background rather than a solid block where an icon belongs
    const bool masked = box.hasMask;
    bool imagePainted = false;  // the url() layer went between its gradient layers
    if (masked) {
        paintMaskedBackground(box, screenX, screenY, alpha);
    } else if (box.bgClipText) {
        // background-clip: text: the background is painted through the
        // glyphs of the box's text (drawTextRun), not here
    } else if (box.hasBgColor && (box.type == LayoutType::TableRow || box.type == LayoutType::TableRowGroup)) {
        auto paintCells = [&](const LayoutBox& row, float rowX, float rowY) {
            for (const auto& cell : row.children) {
                if (cell.type == LayoutType::TableCell && s_gfx_rect)
                    s_gfx_rect(rowX + cell.x, rowY + cell.y, cell.width, cell.height, box.bgColor);
            }
        };
        if (box.type == LayoutType::TableRow) {
            paintCells(box, screenX, screenY);
        } else {
            for (const auto& row : box.children)
                paintCells(row, screenX + row.x, screenY + row.y);
        }
    } else if (box.hasBgColor && !s_gfx_gradient_bg && isGradientBackground(box.backgroundImage) &&
               s_gfx_gradient && s_gfx_rect) {
        // Without a gradient painter: linear gradients as bands of the GPU's
        // two-colour fills (the top layer only)
        paintGradient(box.backgroundImage, screenX, screenY, box.width, box.height, box.bgColor);
    } else {
        // The layers of background-image, the first on top (CSS Backgrounds
        // 3 §2.11.1): gradients are drawn by the gradient painter, the
        // url() image (one, the first) as a texture between them
        const std::vector<std::string> layers = backgroundLayers(box.backgroundImage);
        const size_t count = layers.size();
        std::vector<char> isGradient(count, 0);
        size_t imageLayer = count;
        for (size_t i = 0; i < count; i++) {
            if (isGradientLayer(layers[i])) isGradient[i] = 1;
            else if (imageLayer == count && layers[i].find("url(") != std::string::npos) imageLayer = i;
        }
        const bool hasImage = imageLayer < count && !box.isMarker && (box.bgTextureId > 0 || !box.bgSvgData.empty());
        auto gradientsIn = [&](size_t from, size_t to) {
            for (size_t i = from; i < to && i < count; i++) if (isGradient[i]) return true;
            return false;
        };
        // Corners that differ or are ellipses, and a background-clip other
        // than the border box, are drawn by the gradient painter, the
        // colour with them
        const bool rasterColor = box.hasBgColor && s_gfx_gradient_bg && box.blendMode == 0 && alpha > 0 &&
                                 (((box.unevenRadii || box.ellipticRadii) && box.borderRadius > 0) || !box.bgClip.empty());
        // The gradient layers from..to (and the colour under them)
        auto paintLayers = [&](size_t from, size_t to, bool withColor) {
            GradientBackground bg;
            if (from == 0 && to >= count && !gradientsIn(0, 0) && imageLayer == count) {
                bg.image = box.backgroundImage;  // every layer, as written
            } else {
                for (size_t i = 0; i < count; i++) {
                    if (i) bg.image += ", ";
                    bg.image += i >= from && i < to && isGradient[i] ? layers[i] : std::string("none");
                }
            }
            bg.size = box.bgSize;
            bg.position = box.bgPosition;
            bg.repeat = box.bgRepeat;
            bg.clip = box.bgClip;
            bg.origin = box.bgOrigin;
            bg.width = box.width;
            bg.height = box.height;
            bg.borderTop = box.borderTop;
            bg.borderRight = box.borderRight;
            bg.borderBottom = box.borderBottom;
            bg.borderLeft = box.borderLeft;
            bg.paddingTop = box.paddingTop;
            bg.paddingRight = box.paddingRight;
            bg.paddingBottom = box.paddingBottom;
            bg.paddingLeft = box.paddingLeft;
            bg.fontSize = box.fontSize;
            bg.radius = box.borderRadius;
            if (box.unevenRadii || box.ellipticRadii) {
                for (int i = 0; i < 4; i++) {
                    bg.radii[i] = box.usedCornerRadius[i];
                    bg.radiiY[i] = box.usedCornerRadiusY[i];
                }
            }
            // opacity, in 64 steps (a fade does not draw a bitmap a frame)
            bg.opacity = std::round(std::clamp(box.paintOpacity, 0.0f, 1.0f) * 64.0f) / 64.0f;
            if (withColor) {
                bg.colorR = (box.bgColor >> 16) & 0xFF;
                bg.colorG = (box.bgColor >> 8) & 0xFF;
                bg.colorB = box.bgColor & 0xFF;
                bg.colorA = box.bgAlpha;
            }
            s_gfx_gradient_bg(screenX, screenY, bg);
        };

        if (!box.hasBgColor || rasterColor) {
            // no colour of its own, or painted with the layers below
        } else if (box.blendMode != 0 && s_gfx_blend_fill && t_filterPass != &box) {
            // mix-blend-mode: mixed with what is already drawn under it
            // (it reads the screen under the box: a box that is turned or
            // resized by a transform is filled without the blend)
            bool blended = atScreenCoordinates([&](float dx, float dy) {
                s_gfx_blend_fill(screenX + dx, screenY + dy, box.width, box.height, box.borderRadius, box.bgColor,
                                 alpha, box.blendMode);
            });
            if (!blended && s_gfx_rrect)
                s_gfx_rrect(screenX, screenY, box.width, box.height, box.borderRadius, box.bgColor, alpha);
        } else if ((box.borderRadius > 0 || alpha < 255) && s_gfx_rrect) {
            // Translucent fills go through the rounded-rect path, the one that
            // takes an alpha (a radius of 0 is a plain rectangle)
            s_gfx_rrect(screenX, screenY, box.width, box.height, box.borderRadius, box.bgColor, alpha);
        } else if (s_gfx_rect) {
            s_gfx_rect(screenX, screenY, box.width, box.height, box.bgColor);
        }
        if (s_gfx_gradient_bg) {
            // Under the image: the colour and the layers after it
            const size_t below = hasImage ? imageLayer + 1 : 0;
            if (rasterColor || gradientsIn(below, count)) paintLayers(below, count, rasterColor);
        }
        if (hasImage) {
            paintBackgroundImage(box, screenX, screenY, imageLayer);
            imagePainted = true;
            // Over the image: the layers before it (a tint over a photo)
            if (s_gfx_gradient_bg && gradientsIn(0, imageLayer)) paintLayers(0, imageLayer, false);
        }
    }
    if (!imagePainted && !masked && !box.bgClipText && !box.isMarker && (box.bgTextureId > 0 || !box.bgSvgData.empty()))
        paintBackgroundImage(box, screenX, screenY);
}

// Its inset shadows and border, over the background
static void paintBorder(const LayoutBox& box, float screenX, float screenY) {
    // Inset shadows over the background, under the border and content
    paintShadows(box, screenX, screenY, true);
    
    // Draw border, inside the border box (CSS Backgrounds 3, 4): each side is
    // a rectangle of its own width along that edge. Strokes are centered on
    // their path, so a stroke is only used for rounded boxes, inset by half
    // its width so it stays inside the box too.
    if ((box.borderTop > 0 || box.borderRight > 0 || box.borderBottom > 0 || box.borderLeft > 0) &&
        (box.borderVisible || box.sidesDiffer) && (s_gfx_rect || s_gfx_border)) {
        if (paintStyledBorder(box, screenX, screenY)) {
            // dashed, dotted, double, or around rounded corners
        } else if ((box.borderRadius > 0 || !s_gfx_rect) && s_gfx_border) {
            float thickness = std::max({box.borderTop, box.borderRight, box.borderBottom, box.borderLeft});
            float t = std::min({thickness, box.width / 2.0f, box.height / 2.0f});
            if (t > 0) {
                s_gfx_border(screenX + t / 2.0f, screenY + t / 2.0f, box.width - t, box.height - t,
                             box.borderColor, t);
            }
        } else {
            // Top and bottom span the full width; left and right fill the
            // height between them (only the sides that have a width:
            // border-bottom alone is a rule, not a frame)
            float top = std::min(box.borderTop, box.height);
            float bottom = std::min(box.borderBottom, std::max(0.0f, box.height - top));
            float middle = box.height - top - bottom;
            float left = std::min(box.borderLeft, box.width);
            float right = std::min(box.borderRight, std::max(0.0f, box.width - left));
            // A translucent border colour (rgba(), #rrggbbaa) goes through the
            // fill that takes an alpha, as the background does
            const float opacity = std::clamp(box.paintOpacity, 0.0f, 1.0f);
            auto side = [&](int which, float sx, float sy, float sw, float sh) {
                const uint8_t alpha = box.sidesDiffer ? box.sideAlpha[which] : box.borderAlpha;
                fillAlpha(sx, sy, sw, sh, box.sidesDiffer ? box.sideColor[which] : box.borderColor,
                          (uint8_t)std::lround(alpha * opacity));
            };
            if (top > 0) side(0, screenX, screenY, box.width, top);
            if (bottom > 0) side(2, screenX, screenY + box.height - bottom, box.width, bottom);
            if (middle > 0 && left > 0) side(3, screenX, screenY + top, left, middle);
            if (middle > 0 && right > 0) side(1, screenX + box.width - right, screenY + top, right, middle);
        }
    }
}

// ---------------------------------------------------------------------------
// filter (Filter Effects 1 §5): the box and everything in it are one layer
// the filter functions are applied to. There are no off-screen layers: the
// box is painted twice inside the screen rectangle its filtered result can
// reach, over black and over white, and the renderer recovers the layer
// from the two, filters it and draws it over what was there (css_filter.h).
// ---------------------------------------------------------------------------

namespace {

// Grows (x0, y0)-(x1, y1) to hold `box` at (x, y), its outline and outer
// shadows, and the boxes inside it that it does not clip
void growPaintBounds(const LayoutBox& box, float x, float y, float& x0, float& y0, float& x1, float& y1, int depth,
                     const LayoutBox* parent = nullptr) {
    float bx = x, by = y, bw = box.width, bh = box.height;
    Affine own;
    if (depth > 0 && !box.transform.empty()) {
        if (parent && parent->perspective > 0) {
            Matrix4 matrix;
            if (boxMatrix(box, x, y, parent, x - box.x, y - box.y, matrix)) matrix.flatten().mapRect(bx, by, bw, bh);
        } else if (boxTransform(box, x, y, own)) {
            own.mapRect(bx, by, bw, bh);
        }
    }
    float extra = box.outlineWidth > 0 ? box.outlineWidth + std::max(0.0f, box.outlineOffset) : 0.0f;
    // Glyphs reach out of a line box set tight, and of their advance
    if (box.type == LayoutType::Text) extra = std::max(extra, box.fontSize * 0.25f);
    if (!box.boxShadow.empty() && box.boxShadow != "none") {
        for (const BoxShadow& shadow : parseBoxShadow(box.boxShadow, box.color, box.fontSize)) {
            if (shadow.inset) continue;
            extra = std::max(extra, std::max(std::fabs(shadow.offsetX), std::fabs(shadow.offsetY)) +
                                        std::max(0.0f, shadow.spread) + shadow.blur * 1.5f + 1.0f);
        }
    }
    x0 = std::min(x0, bx - extra);
    y0 = std::min(y0, by - extra);
    x1 = std::max(x1, bx + bw + extra);
    y1 = std::max(y1, by + bh + extra);
    if (depth > 48 || clipsContent(box)) return;
    for (const LayoutBox& child : box.children) {
        if (child.type == LayoutType::None || child.positionType == 3) continue;
        growPaintBounds(child, x + child.x, y + child.y, x0, y0, x1, y1, depth + 1, &box);
    }
}

}  // namespace

// The alpha of a box's gradient mask over its border box (mask-origin:
// border-box, the initial value), as a mask function for its layer. The
// last few are kept: a mask is the same from frame to frame.
static bool gradientMaskOp(const LayoutBox& box, FilterOp& op) {
    if (box.width < 1 || box.height < 1) return false;
    GradientBackground mask;
    mask.image = box.maskGradient;
    mask.size = box.maskSize;
    mask.position = box.maskPosition;
    mask.repeat = box.maskRepeat;
    mask.origin = "border-box";
    mask.width = box.width;
    mask.height = box.height;
    mask.fontSize = box.fontSize;
    int pw = 0, ph = 0;
    gradientPixelSize(box.width, box.height, pw, ph);
    struct Kept {
        std::string key;
        std::shared_ptr<const std::vector<uint8_t>> alpha;
    };
    thread_local std::vector<Kept> kept;
    const std::string key = gradientBackgroundKey(mask, pw, ph);
    std::shared_ptr<const std::vector<uint8_t>> alpha;
    for (const Kept& k : kept) {
        if (k.key == key) { alpha = k.alpha; break; }
    }
    if (!alpha) {
        std::vector<uint8_t> rgba;
        if (!rasterizeGradientBackground(mask, pw, ph, rgba) || rgba.size() < (size_t)pw * ph * 4) return false;
        auto values = std::make_shared<std::vector<uint8_t>>((size_t)pw * ph);
        for (size_t i = 0; i < values->size(); i++) (*values)[i] = rgba[i * 4 + 3];
        alpha = values;
        if (kept.size() >= 16) kept.erase(kept.begin());
        kept.push_back({key, alpha});
    }
    op = FilterOp();
    op.kind = FilterOp::Kind::Mask;
    op.mask = alpha;
    op.maskPixelWidth = pw;
    op.maskPixelHeight = ph;
    op.maskWidth = box.width;
    op.maskHeight = box.height;
    return true;
}

// A clip-path as a mask function over the bounds of `shape` (which may be cut
// to what the box paints): how much of each cell it covers, `scale` cells to
// the CSS px
static void clipPathOp(const LayoutBox& box, const ClipShape& shape, float scale, FilterOp& op) {
    const float w = shape.x1 - shape.x0, h = shape.y1 - shape.y0;
    // At most about two million cells, larger ones for a larger shape: the mask
    // of an animated clip-path is made anew for every frame
    constexpr float kCells = 2e6f;
    if (w * scale * h * scale > kCells) scale = std::sqrt(kCells / w / h);
    const int columns = static_cast<int>(std::clamp(std::ceil(w * scale), 1.0f, 4096.0f));
    // (every side is looked at for every row: fewer rows for a great many)
    const float mostRows = std::clamp(1.5e7f / static_cast<float>(shape.points.size() + 1), 64.0f, 4096.0f);
    const int rows = static_cast<int>(std::clamp(std::ceil(h * scale), 1.0f, mostRows));
    struct Kept {
        std::string key;
        std::shared_ptr<const std::vector<uint8_t>> alpha;
    };
    thread_local std::vector<Kept> kept;
    const std::string key = box.clipPath + "|" + std::to_string(box.width) + "x" + std::to_string(box.height) + "|" +
                            std::to_string(box.fontSize) + "|" + std::to_string(columns) + "x" + std::to_string(rows) + "|" +
                            std::to_string(shape.x0) + "," + std::to_string(shape.y0) + "," + std::to_string(shape.x1) +
                            "," + std::to_string(shape.y1);
    std::shared_ptr<const std::vector<uint8_t>> alpha;
    for (const Kept& k : kept) {
        if (k.key == key) { alpha = k.alpha; break; }
    }
    if (!alpha) {
        alpha = std::make_shared<const std::vector<uint8_t>>(clipShapeCoverage(shape, columns, rows));
        if (kept.size() >= 16) kept.erase(kept.begin());
        kept.push_back({key, alpha});
    }
    op = FilterOp();
    op.kind = FilterOp::Kind::Mask;
    op.mask = alpha;
    op.maskPixelWidth = columns;
    op.maskPixelHeight = rows;
    op.maskWidth = std::max(w, 0.001f);
    op.maskHeight = std::max(h, 0.001f);
}

// A mask laid out in a box's own coordinates (its offset there), as the
// screen rectangle shows it when the box is seen through `matrix`
static bool warpMask(FilterOp& op, const Affine& matrix, float x, float y, float w, float h) {
    Affine back;
    if (!op.mask || op.maskPixelWidth < 1 || op.maskPixelHeight < 1 || !matrix.invert(back)) return false;
    constexpr float kCells = 1.5e6f;
    const float density = std::min(1.0f, std::sqrt(kCells / std::max(1.0f, w * h)));
    const int columns = std::max(1, (int)std::ceil(w * density)), rows = std::max(1, (int)std::ceil(h * density));
    const int pw = op.maskPixelWidth, ph = op.maskPixelHeight;
    const std::vector<uint8_t>& from = *op.mask;
    auto at = [&](int i, int j) { return i < 0 || j < 0 || i >= pw || j >= ph ? 0.0f : (float)from[(size_t)j * pw + i]; };
    auto out = std::make_shared<std::vector<uint8_t>>((size_t)columns * rows, (uint8_t)0);
    for (int j = 0; j < rows; j++) {
        for (int i = 0; i < columns; i++) {
            float px = x + (i + 0.5f) * w / columns, py = y + (j + 0.5f) * h / rows;
            if (!back.shows(px, py)) continue;
            back.map(px, py);
            const float u = (px - op.offsetX) / op.maskWidth * pw - 0.5f, v = (py - op.offsetY) / op.maskHeight * ph - 0.5f;
            if (!(u > -1 && v > -1 && u < pw && v < ph)) continue;
            const int i0 = (int)std::floor(u), j0 = (int)std::floor(v);
            const float fu = u - i0, fv = v - j0;
            const float value = (at(i0, j0) * (1 - fu) + at(i0 + 1, j0) * fu) * (1 - fv) +
                                (at(i0, j0 + 1) * (1 - fu) + at(i0 + 1, j0 + 1) * fu) * fv;
            (*out)[(size_t)j * columns + i] = (uint8_t)std::lround(value);
        }
    }
    op.mask = std::move(out);
    op.maskPixelWidth = columns;
    op.maskPixelHeight = rows;
    op.maskWidth = w;
    op.maskHeight = h;
    op.offsetX = x;
    op.offsetY = y;
    return true;
}

// mix-blend-mode (Compositing 1 §4.1) mixes all a box paints with what is
// under it. A box that is a plain colour is filled with the mixed colour
// (paintBackground); any other is painted as a layer first.
static bool blendsAsLayer(const LayoutBox& box) {
    if (box.blendMode == 0) return false;
    const bool plain = box.children.empty() && box.text.empty() && !box.isImage && !box.isCanvas && !box.isInput &&
                       box.backgroundImage.empty() && box.bgTextureId == 0 && box.bgSvgData.empty() &&
                       box.boxShadow.empty() && box.borderTop + box.borderRight + box.borderBottom + box.borderLeft <= 0 &&
                       !box.unevenRadii && box.borderRadiusPercent <= 0 && box.filter.empty() &&
                       box.maskGradient.empty() && box.clipPath.empty();
    return !plain;
}

namespace {

// What a box paints itself, over each other: background, border, text,
// pictures. Pictures count as two: they are drawn opaque.
int paintedParts(const LayoutBox& box) {
    if (box.visibilityHidden) return 0;
    const bool border = (box.borderTop > 0 || box.borderRight > 0 || box.borderBottom > 0 || box.borderLeft > 0) &&
                        (box.sidesDiffer || (box.borderVisible && box.borderAlpha > 0));
    int parts = (box.hasBgColor && box.bgAlpha > 0) + (box.backgroundImage.empty() ? 0 : 1) + border +
                (box.text.empty() || box.text == "\n" ? 0 : 1);
    if (box.isImage || box.isCanvas || box.isInput || box.isSelect) parts += 2;
    if (!box.boxShadow.empty() && box.boxShadow != "none") parts++;
    return parts;
}

// Whether anything the box and what is in it paint lies over something else
// of it. Such a box is made translucent as a group (CSS Color 4 §3.2): were
// each part drawn translucent, one would show through the other.
bool overlapsItself(const LayoutBox& box, float x, float y, std::vector<ClipRect>& seen, int depth = 0) {
    if (box.type == LayoutType::None) return false;
    if (depth > 48) return true;   // (not looked into further)
    const int parts = paintedParts(box);
    if (parts > 1 || seen.size() > 128) return true;
    if (parts == 1) {
        for (const ClipRect& other : seen) {
            if (x + 0.5f < other.x1 && other.x0 + 0.5f < x + box.width && y + 0.5f < other.y1 && other.y0 + 0.5f < y + box.height)
                return true;
        }
        seen.push_back({x, y, x + box.width, y + box.height});
    }
    for (const LayoutBox& child : box.children) {
        if (child.positionType == 3) continue;
        // (moved by a transform: where it ends up is not worked out here)
        if (!child.transform.empty() && !seen.empty()) return true;
        if (overlapsItself(child, x + child.x, y + child.y, seen, depth + 1)) return true;
    }
    return false;
}

// How much of each cell of a columns x rows layer its masks leave, times
// `opacity`. The masks' offsets are in the layer.
std::vector<uint8_t> maskCells(const std::vector<FilterOp>& ops, int columns, int rows, float opacity) {
    std::vector<uint8_t> out(static_cast<size_t>(columns) * rows, static_cast<uint8_t>(std::lround(opacity * 255)));
    for (const FilterOp& op : ops) {
        if (op.kind != FilterOp::Kind::Mask || !op.mask || op.maskPixelWidth < 1 || op.maskPixelHeight < 1) continue;
        const int pw = op.maskPixelWidth, ph = op.maskPixelHeight;
        const std::vector<uint8_t>& from = *op.mask;
        const float toX = pw / op.maskWidth, toY = ph / op.maskHeight;
        // The cells of the mask under each column, and how far between them
        // (its edge cells reach half a cell further; nothing is outside)
        struct Step { int first, second; float between, weight; };
        auto steps = [](int count, float offset, float to, int size) {
            std::vector<Step> list(static_cast<size_t>(count));
            for (int i = 0; i < count; i++) {
                const float u = (i + 0.5f - offset) * to;
                Step& s = list[static_cast<size_t>(i)];
                s.weight = std::clamp(std::min(u, size - u) / to + 0.5f, 0.0f, 1.0f);
                const float at = std::clamp(u - 0.5f, 0.0f, static_cast<float>(size - 1));
                s.first = static_cast<int>(at);
                s.second = std::min(size - 1, s.first + 1);
                s.between = at - s.first;
            }
            return list;
        };
        const std::vector<Step> across = steps(columns, op.offsetX, toX, pw), down = steps(rows, op.offsetY, toY, ph);
        for (int j = 0; j < rows; j++) {
            const Step& v = down[static_cast<size_t>(j)];
            const uint8_t* upper = &from[static_cast<size_t>(v.first) * pw];
            const uint8_t* lower = &from[static_cast<size_t>(v.second) * pw];
            uint8_t* row = &out[static_cast<size_t>(j) * columns];
            for (int i = 0; i < columns; i++) {
                if (!row[i]) continue;
                const Step& u = across[static_cast<size_t>(i)];
                const float top = upper[u.first] + (upper[u.second] - upper[u.first]) * u.between;
                const float low = lower[u.first] + (lower[u.second] - lower[u.first]) * u.between;
                const float value = (top + (low - top) * v.between) * u.weight * v.weight / 255.0f;
                row[i] = static_cast<uint8_t>(std::lround(row[i] * value));
            }
        }
    }
    return out;
}

}  // namespace

// The box whose opacity is applied to its layer, not to each thing it paints
static thread_local const LayoutBox* t_opacityInLayer = nullptr;

// Paints a box with a filter, a gradient mask, a clip-path or a group's
// opacity. False when it has none that can be drawn (the caller then paints
// it as it is).
static bool paintFiltered(const LayoutBox& box, float offsetX, float offsetY, float viewportHeight, float scrollY) {
    if ((!s_filter_layer && !s_region_save) || !s_raw_push_clip || !s_pop_clip) return false;
    std::vector<FilterOp> ops;
    if (!box.filter.empty() && !parseFilterList(box.filter, box.fontSize, box.color, ops)) ops.clear();
    FilterOp maskOp;
    const bool masked = !box.maskGradient.empty() && gradientMaskOp(box, maskOp);
    ClipShape shape;
    FilterOp clipOp;
    bool clipped = !box.clipPath.empty() && parseClipPath(box.clipPath, box.width, box.height, box.fontSize, shape);
    // Nothing of it shows: paintBoxImpl clips it away
    auto hides = [&shape] { return !(shape.x1 - shape.x0 >= 0.5f) || !(shape.y1 - shape.y0 >= 0.5f); };
    if (clipped && hides()) return false;
    const bool blended = blendsAsLayer(box);
    const float opacity = std::clamp(box.opacity, 0.0f, 1.0f);
    std::vector<ClipRect> painted;
    const bool grouped = opacity < 0.999f && s_region_save && overlapsItself(box, 0, 0, painted);

    const float screenX = offsetX + box.x, screenY = offsetY + box.y - scrollY;
    // Where it appears: through the box's own transform and the ones it is
    // painted through
    Affine total;
    bool mapped = t_transform.active;
    if (mapped) total = t_transform.matrix;
    Affine own;
    if ((!box.transform.empty() || t_placed.box == &box) && s_push_transform && seenThrough(box, screenX, screenY, own)) {
        total = mapped ? total * own : own;
        mapped = true;
    }
    if (clipped && shape.rectangle) {
        // A plain rectangle is a clip of the renderer (paintBoxImpl), unless a
        // transform turns it, or the box has a filter, which comes first
        const bool upright = !total.isProjective() && ((total.b == 0 && total.c == 0) || (total.a == 0 && total.d == 0));
        if (ops.empty() && upright) {
            clipped = false;
        } else {
            shape.rectangle = false;
            shape.points = {{shape.x0, shape.y0}, {shape.x1, shape.y0}, {shape.x1, shape.y1}, {shape.x0, shape.y1}};
        }
    }
    if (ops.empty() && !masked && !clipped && !blended && !grouped) return false;
    // A clip-path, a mask and opacity leave the box's paint as it is: it is
    // painted once, over the page, and what they take away is put back.
    // Filters and blending need the layer by itself.
    const bool once = ops.empty() && !blended && s_region_save;
    if (!once && !s_filter_layer) return false;

    float x0 = screenX, y0 = screenY, x1 = screenX + box.width, y1 = screenY + box.height;
    growPaintBounds(box, screenX, screenY, x0, y0, x1, y1, 0);
    // The mask need not reach past what the box and its filter paint, nor
    // the layer past the shape
    const float spread = filterOutset(ops);
    if (clipped) {
        shape.x0 = std::max(shape.x0, x0 - screenX - spread - 1);
        shape.y0 = std::max(shape.y0, y0 - screenY - spread - 1);
        shape.x1 = std::min(shape.x1, x1 - screenX + spread + 1);
        shape.y1 = std::min(shape.y1, y1 - screenY + spread + 1);
        if (hides()) return false;
        if (ops.empty()) {
            x0 = std::max(x0, screenX + shape.x0);
            y0 = std::max(y0, screenY + shape.y0);
            x1 = std::min(x1, screenX + shape.x1);
            y1 = std::min(y1, screenY + shape.y1);
        }
    }
    float rx = x0, ry = y0, rw = x1 - x0, rh = y1 - y0, scale = 1;
    if (mapped) {
        total.mapRect(rx, ry, rw, rh);
        scale = total.scaleAt((x0 + x1) / 2, (y0 + y1) / 2);
        if (!(scale > 0.001f) || !std::isfinite(scale)) return false;
    }
    const float outset = spread * scale + 1.0f;
    rx -= outset;
    ry -= outset;
    rw += 2 * outset;
    rh += 2 * outset;
    // Nothing shows outside the viewport (the renderer would cut the layer
    // there, and the masks would then lie off it) and the clip in force
    auto within = [&](float left, float top, float right, float bottom) {
        right = std::min(rx + rw, right);
        bottom = std::min(ry + rh, bottom);
        rx = std::max(rx, left);
        ry = std::max(ry, top);
        rw = right - rx;
        rh = bottom - ry;
    };
    if (t_frame.viewW > 0 && t_frame.viewBottom > t_frame.viewY) {
        within(std::max(0.0f, t_frame.viewX - outset), std::max(0.0f, t_frame.viewY - outset),
               t_frame.viewX + t_frame.viewW + outset, t_frame.viewBottom + outset);
    }
    if (!t_clipStack.empty()) {
        const ClipRect& clip = t_clipStack.back();
        float cx = clip.x0, cy = clip.y0, cw = clip.x1 - clip.x0, ch = clip.y1 - clip.y0;
        if (t_transform.active) t_transform.matrix.mapRect(cx, cy, cw, ch);
        within(cx, cy, cx + cw, cy + ch);
    }
    if (!(rw >= 1.0f) || !(rh >= 1.0f)) return false;

    // The mask is laid over the box as it stands on screen: under a transform
    // that turns or resizes the box it is drawn again through that (below)
    const bool moved = mapped && total.isTranslation();
    const bool warped = mapped && !moved;
    {
        // (offsets are made relative to the layer below; clipping comes
        // before masking, Filter Effects 1 §1)
        const float atX = screenX + (moved ? total.e : 0), atY = screenY + (moved ? total.f : 0);
        if (clipped) {
            // (finer cells for a box that is enlarged, in steps of two)
            clipPathOp(box, shape, scale > 1.5f ? scale > 3 ? 8.0f : 4.0f : 2.0f, clipOp);
            clipOp.offsetX = atX + shape.x0;
            clipOp.offsetY = atY + shape.y0;
            ops.push_back(clipOp);
        }
        if (masked) {
            maskOp.offsetX = atX;
            maskOp.offsetY = atY;
            ops.push_back(maskOp);
        }
        if (grouped && !once) {
            FilterOp group;
            group.kind = FilterOp::Kind::Opacity;
            group.amount = opacity;
            ops.push_back(group);
        }
        if (blended) {
            FilterOp blend;
            blend.kind = FilterOp::Kind::Blend;
            blend.blendMode = box.blendMode;
            ops.push_back(blend);
        }
    }
    rx = std::floor(rx);
    ry = std::floor(ry);
    rw = std::ceil(rw) + 1;
    rh = std::ceil(rh) + 1;

    for (FilterOp& op : ops) {
        if (op.kind != FilterOp::Kind::Mask) continue;
        if (warped && !warpMask(op, total, rx, ry, rw, rh)) return false;
        op.offsetX -= rx;
        op.offsetY -= ry;
    }
    // Lengths of the functions, as large as the box appears
    if (scale != 1) {
        for (FilterOp& op : ops) {
            if (op.kind != FilterOp::Kind::Blur && op.kind != FilterOp::Kind::DropShadow) continue;
            op.amount *= scale;
            op.offsetX *= scale;
            op.offsetY *= scale;
        }
    }

    // The renderer reads and draws at screen coordinates
    Affine toScreen;
    if (t_transform.active && !t_transform.matrix.invert(toScreen)) return false;
    if (once) {
        const bool shaped = clipped || masked;
        int token = -1;
        auto screen = [&](auto draw) {
            if (t_transform.active) pushMatrix(toScreen);
            draw();
            if (t_transform.active) s_pop_transform();
        };
        screen([&] { token = s_region_save(rx, ry, rw, rh, shaped); });
        if (token < 0) return false;
        const LayoutBox* outer[3] = {t_filterPass, t_clipInMask, t_opacityInLayer};
        s_raw_push_clip(rx, ry, rw, rh);
        t_filterPass = &box;
        t_clipInMask = clipped ? &box : nullptr;
        t_opacityInLayer = grouped ? &box : nullptr;
        paintBoxImpl(box, offsetX, offsetY, viewportHeight, scrollY);
        t_filterPass = outer[0];
        t_clipInMask = outer[1];
        t_opacityInLayer = outer[2];
        s_pop_clip();
        const float left = grouped ? opacity : 1.0f;
        if (shaped) {
            const std::vector<uint8_t> mask = maskCells(ops, (int)rw, (int)rh, left);
            screen([&] { s_region_restore(token, 1, &mask, (int)rw, (int)rh); });
        } else {
            screen([&] { s_region_restore(token, left, nullptr, 0, 0); });
        }
        return true;
    }
    auto step = [&](int which, const std::vector<FilterOp>* list) {
        if (t_transform.active) pushMatrix(toScreen);
        const bool ok = s_filter_layer(which, rx, ry, rw, rh, list);
        if (t_transform.active) s_pop_transform();
        return ok;
    };
    if (!step(0, nullptr)) return false;
    s_raw_push_clip(rx, ry, rw, rh);
    const LayoutBox* outerPass = t_filterPass;
    const LayoutBox* outerClip = t_clipInMask;
    const LayoutBox* outerOpacity = t_opacityInLayer;
    const int count = t_frame.count;
    t_opacityInLayer = grouped ? &box : nullptr;
    t_filterPass = &box;
    t_clipInMask = clipped ? &box : nullptr;
    paintBoxImpl(box, offsetX, offsetY, viewportHeight, scrollY);  // over black
    t_frame.count = count;  // the box budget counts one of the two passes
    step(1, nullptr);
    t_opacityInLayer = grouped ? &box : nullptr;
    t_filterPass = &box;
    t_clipInMask = clipped ? &box : nullptr;
    paintBoxImpl(box, offsetX, offsetY, viewportHeight, scrollY);  // over white
    t_filterPass = outerPass;
    t_clipInMask = outerClip;
    t_opacityInLayer = outerOpacity;
    s_pop_clip();
    step(2, &ops);
    return true;
}

// Gives a table the height of its grid while its background and border are
// painted: the captions are outside them (CSS 2.1 §17.4)
struct GridHeightScope {
    LayoutBox& box;
    const float height;
    explicit GridHeightScope(const LayoutBox& b) : box(const_cast<LayoutBox&>(b)), height(b.height) {
        box.height = std::max(0.0f, height - box.captionTop - box.captionBottom);
    }
    ~GridHeightScope() { box.height = height; }
};

static void paintBoxImpl(const LayoutBox& box, float offsetX, float offsetY,
                         float viewportHeight, float scrollY) {
    // Budget: limit total painted boxes per frame to prevent UI hang on complex pages
    if (t_frame.count++ > 4000 || t_frame.depth > 64) return;
    t_frame.depth++;
    struct PaintGuard { ~PaintGuard() { --t_frame.depth; } } pg;
    
    if (box.type == LayoutType::None) return;
    if (box.opacity <= 0.001f) return;
    if ((!box.filter.empty() || !box.maskGradient.empty() || !box.clipPath.empty() || box.blendMode != 0 ||
         box.opacity < 0.999f) &&
        t_filterPass != &box &&
        paintFiltered(box, offsetX, offsetY, viewportHeight, scrollY))
        return;
    // Opacity applies to the box and everything inside it (CSS Color 4 §3.2):
    // its own paint and its descendants' are scaled by the running product
    // (or, when its parts overlap, as a whole once painted: paintFiltered)
    box.paintOpacity = t_frame.opacity * (t_opacityInLayer == &box ? 1.0f : std::clamp(box.opacity, 0.0f, 1.0f));
    if (box.paintOpacity <= 0.001f) return;
    struct OpacityGuard {
        float saved;
        ~OpacityGuard() { t_frame.opacity = saved; }
    } og{t_frame.opacity};
    t_frame.opacity = box.paintOpacity;

    float screenX = offsetX + box.x;
    float screenY = offsetY + box.y - scrollY;

    // Save for hit testing (where the box was laid out: a transform is
    // applied on top of it, see toBoxSpace)
    box.screenX = screenX;
    box.screenY = screenY;

    // A transformed box, and everything in it, is drawn through its matrix
    TransformScope transformed(box, screenX, screenY);
    if (transformed.flat) return;
    Space3dScope space(box);
    if (space.away) return;

    // clip: rect(): the box and everything in it are drawn only inside the
    // rectangle; an empty one hides them (a skip link until it has focus)
    struct ClipRectScope {
        bool pushed = false;
        ~ClipRectScope() {
            if (!pushed) return;
            if (s_pop_clip) s_pop_clip();
            t_clipStack.pop_back();
        }
    } clipRectScope;
    if (box.hasClipRect) {
        auto edge = [](float v, float fallback) { return std::isnan(v) ? fallback : v; };
        ClipRect clip{screenX + edge(box.clipLeft, 0), screenY + edge(box.clipTop, 0),
                      screenX + edge(box.clipRight, box.width), screenY + edge(box.clipBottom, box.height)};
        if (!t_clipStack.empty()) {
            const ClipRect& outer = t_clipStack.back();
            clip = {std::max(clip.x0, outer.x0), std::max(clip.y0, outer.y0),
                    std::min(clip.x1, outer.x1), std::min(clip.y1, outer.y1)};
        }
        if (clip.x1 - clip.x0 < 0.5f || clip.y1 - clip.y0 < 0.5f) return;
        t_clipStack.push_back(clip);
        if (s_push_clip) s_push_clip(clip.x0, clip.y0, clip.x1 - clip.x0, clip.y1 - clip.y0);
        clipRectScope.pushed = true;
    }
    // clip-path: the rectangular shapes (inset(0 50% 0 0)) are a clip like
    // the one above; the others are a mask of the box's layer (paintFiltered).
    ClipRectScope clipPathScope;
    if (ClipShape shape; !box.clipPath.empty() && t_clipInMask != &box &&
                         parseClipPath(box.clipPath, box.width, box.height, box.fontSize, shape)) {
        ClipRect clip{screenX + shape.x0, screenY + shape.y0, screenX + shape.x1, screenY + shape.y1};
        if (!t_clipStack.empty()) {
            const ClipRect& outer = t_clipStack.back();
            clip = {std::max(clip.x0, outer.x0), std::max(clip.y0, outer.y0),
                    std::min(clip.x1, outer.x1), std::min(clip.y1, outer.y1)};
        }
        if (clip.x1 - clip.x0 < 0.5f || clip.y1 - clip.y0 < 0.5f) return;
        t_clipStack.push_back(clip);
        if (s_push_clip) s_push_clip(clip.x0, clip.y0, clip.x1 - clip.x0, clip.y1 - clip.y0);
        clipPathScope.pushed = true;
    }

    if (box.visibilityHidden) {
        // visibility:hidden — skip painting this box but still paint children
        // (children inherit visibility but can override to visible)
        paintChildren(box, screenX, screenY, viewportHeight);
        return;
    }

    // Percentages, and radii that would overlap (Tailwind's rounded-full is
    // 3.4e38px): the used ones
    {
        GridHeightScope grid(box);
        resolveCornerRadii(box);
    }
    const float gridY = screenY + box.captionTop;

    // Skip if off-screen (culling), where the box appears. Not the root: its
    // content is the page the viewport scrolls over, and it runs past the
    // root's own height when html, body { height: 100% } (each child culls itself)
    if (&box != t_frame.root) {
        float cullX = screenX, cullY = screenY, cullW = box.width, cullH = box.height;
        if (t_transform.active) t_transform.matrix.mapRect(cullX, cullY, cullW, cullH);
        if (cullY + cullH < 0 || cullY > viewportHeight) return;
    }
    
    if (box.fragmented) {
        // An inline box over several lines: a background and border on each,
        // the side borders on the first and last (box-decoration-break: slice)
        LayoutBox& b = const_cast<LayoutBox&>(box);  // restored below
        const float width = b.width, height = b.height, left = b.borderLeft, right = b.borderRight;
        for (const LayoutBox::InlineFragment& f : box.fragments) {
            b.width = f.width;
            b.height = f.height;
            b.borderLeft = f.first ? left : 0;
            b.borderRight = f.last ? right : 0;
            paintBackground(box, screenX + f.x, screenY + f.y);
            paintBorder(box, screenX + f.x, screenY + f.y);
        }
        b.width = width; b.height = height;
        b.borderLeft = left; b.borderRight = right;
    } else {
        // The bitmaps of a border are drawn on whole pixels: the background
        // under them is then laid on the same ones, else it would show
        // outside the border by a part of a pixel
        GridHeightScope grid(box);
        const float left = std::round(screenX), top = std::round(gridY);
        if (s_gfx_raster && s_paintScale <= 1.01f && (left != screenX || top != gridY || std::round(box.width) != box.width || std::round(box.height) != box.height) &&
            box.borderRadius > 0 && box.borderTop + box.borderRight + box.borderBottom + box.borderLeft > 0) {
            LayoutBox& b = const_cast<LayoutBox&>(box);  // restored below
            const float width = b.width, height = b.height;
            b.width = std::round(screenX + width) - left;
            b.height = std::round(gridY + height) - top;
            if (b.width > 0 && b.height > 0) paintBackground(box, left, top);
            b.width = width;
            b.height = height;
        } else {
            paintBackground(box, screenX, gridY);
        }
    }
    // Text inside a background-clip: text box shows its background
    ClipTextScope clipText(box, screenX, screenY);
    if (!box.fragmented) {
        GridHeightScope grid(box);
        paintBorder(box, screenX, gridY);
    }

    // Draw a canvas bitmap (stretched to the content box, as CSS sizes it)
    if (box.isCanvas) {
        if (s_gfx_canvas && box.domElement) {
            // The page in a frame stays inside its rounded corners
            ShapeClip shape;
            const float right = screenX + box.width - box.borderRight, bottom = screenY + box.height - box.borderBottom;
            float radii[8];
            const bool rounded = box.noNaturalRatio && innerClipRadii(box, radii);
            if (rounded) {
                ClipRect clip{screenX + box.borderLeft, screenY + box.borderTop, right, bottom};
                roundClip(box, clip.x0, clip.y0, right, bottom, nullptr, clip);
                shape = beginShapeClip(clip);
            }
            s_gfx_canvas(screenX + box.borderLeft + box.paddingLeft, screenY + box.borderTop + box.paddingTop,
                         box.contentWidth(), box.contentHeight(), box.domElement);
            if (rounded) endShapeClip(shape);
        }
    } else if (box.isImage) {
        // The image fills the content box; padding and border surround it
        float ix = screenX + box.borderLeft + box.paddingLeft, iy = screenY + box.borderTop + box.paddingTop;
        float iw = std::max(0.0f, box.contentWidth()), ih = std::max(0.0f, box.contentHeight());
        if (!box.svgData.empty() && s_gfx_svg) {
            // SVG: rasterized on the main thread; currentColor is the element's color
            if (box.svgKey.empty()) {
                std::hash<std::string> hasher;
                box.svgKey = "web_svg_" + std::to_string(hasher(box.svgData));
            }
            s_gfx_svg(ix, iy, iw, ih, box.svgData, box.svgKey, box.color);
        } else if (box.textureId > 0 && s_gfx_texture) {
            s_gfx_texture(ix, iy, iw, ih, box.textureId);
        } else if (imageMarker(box) && !imageLoading(box)) {
            // There is no picture: a thin frame in a box of a given size, and
            // the text that stands for it (HTML Rendering 15.4.3)
            const bool sized = (box.cssWidth.isSet() && !box.cssWidth.isAuto()) || (box.cssHeight.isSet() && !box.cssHeight.isAuto());
            const float inset = sized ? 2.0f : 0.0f;
            if (sized && iw > 2 && ih > 2 && s_gfx_border) s_gfx_border(ix + 0.5f, iy + 0.5f, iw - 1.0f, ih - 1.0f, 0xC0C0C0, 1.0f);
            if (!box.placeholder.empty() && s_text_render && iw > 0 && ih > 0) {
                if (s_push_clip) s_push_clip(ix, iy, iw, ih);
                s_text_render(box.placeholder, ix + inset, iy + inset + box.fontSize, box.color, box.fontSize, &box);
                if (s_pop_clip) s_pop_clip();
            }
        }
    }

    // Draw text content (a text field paints its own)
    if (paintTextField(box)) {
        // nothing more: its value, selection and caret are drawn
    } else if (box.isImage) {
        // (its text is the state of the picture)
    } else if (box.isSelect) {
        float x0 = screenX + box.borderLeft + box.paddingLeft;
        float x1 = screenX + box.width - box.borderRight - box.paddingRight;
        float midY = screenY + box.height / 2;
        if (s_push_clip) s_push_clip(x0, screenY, std::max(0.0f, x1 - x0), box.height);
        if (s_text_render && !box.text.empty())
            s_text_render(box.text, x0, midY + box.fontSize * 0.35f, box.color, box.fontSize, &box);
        if (s_pop_clip) s_pop_clip();
        // The arrow: a small chevron in the padding on the right
        float ax = screenX + box.width - box.borderRight - 13, ay = midY - 2;
        if (s_gfx_rect && box.selectArrow) {
            for (int row = 0; row < 4; row++) s_gfx_rect(ax + row, ay + row, 8.0f - 2 * row, 1.0f, box.color);
        }
    } else if ((!box.text.empty() || !box.placeholder.empty()) && 
        (box.type == LayoutType::Text || box.type == LayoutType::Inline || 
         box.type == LayoutType::Block || box.type == LayoutType::InlineBlock ||
         box.type == LayoutType::FlexItem)) {
        
        float textX = screenX + box.paddingLeft + (box.isInput ? 4 : 0);
        float textY = screenY + box.paddingTop + box.fontSize + (box.isInput ? 2 : box.halfLeadingShift());
        
        std::string drawText = box.text;
        uint32_t drawColor = box.color;
        
        if (box.isInput && drawText.empty() && !box.placeholder.empty()) {
            drawText = box.placeholder;
            drawColor = 0x999999;
        }
        
        if (box.textAlign > 0 && s_text_width && !drawText.empty() && box.textLines.empty()) {
            float textW = measureTextWidth(drawText, box.fontSize, &box);
            if (box.textAlign == 1) textX = screenX + (box.width - textW) / 2.0f;
            else if (box.textAlign == 2) textX = screenX + box.width - box.paddingRight - textW;
        }
        
        bool wrapped = !box.textLines.empty() && !box.isInput && drawText == box.text;
        if (box.isMarker && (box.markerSymbol != MarkerSymbol::Text || box.bgTextureId || !box.bgSvgData.empty())) {
            paintMarkerGraphic(box, box.rtl ? screenX + box.width : textX, textY);
        } else if (wrapped) {
            for (const auto& tl : box.textLines) {
                std::string text = drawText.substr(tl.start, std::min(tl.length, tl.shown));
                if (tl.rtl) text = visualText(text, true);
                if (tl.ellipsis) text += "\xE2\x80\xA6";
                const float baseline = screenY + tl.y + box.fontSize + box.halfLeadingShift();
                const bool cut = tl.ellipsis || tl.shown < tl.length;
                if (!text.empty() && text != "\n") {
                    paintTextLine(text, screenX + tl.x, baseline, cut ? -1 : tl.width, drawColor, box, tl.wordSpacing,
                                  tl.spaceLeft, cut ? 0 : tl.spaceRight);
                }
                // Each line is its own link area
                if (box.isLink && !box.pointerEventsNone && !box.href.empty() && s_register_link) {
                    float lx = screenX + tl.x, ly = screenY + tl.y, lw = tl.width, lh = box.lineBoxHeight();
                    if (insideClip(lx, ly, lw, lh)) s_register_link(lx, ly, lw, lh, box.href, box.target);
                }
            }
        } else if (!drawText.empty() && drawText != "\n") {
            paintTextLine(drawText, textX, textY, -1, drawColor, box);
        }
        
        // Register link hit box
        if (!wrapped && box.isLink && !box.pointerEventsNone && !box.href.empty() && s_register_link) {
            float lx = screenX, ly = screenY, lw = box.width, lh = box.height;
            if (insideClip(lx, ly, lw, lh)) s_register_link(lx, ly, lw, lh, box.href, box.target);
        }
    }
    
    if (box.marker) paintMarker(box, screenX, screenY);
    paintChildren(box, screenX, screenY, viewportHeight);
    paintOutline(box, screenX, screenY);
}

// A box's children at its screen position. A clipping box (overflow other
// than visible) keeps them inside its padding box and draws them moved by
// its scroll position, with a scroll thumb when the user can scroll it.
static void paintChildren(const LayoutBox& box, float screenX, float screenY, float viewportHeight) {
    if (box.children.empty()) return;
    // The frame's root, a layer that starts a context, or an in-flow box
    // that does (opacity) paints its own layers
    bool context = &box == t_frame.root || &box == t_frame.contextLayer ||
                   (box.positionType == 0 && startsContext(box, false));
    if (!clipsContent(box)) {
        paintChildBoxes(box, screenX, screenY, viewportHeight, context);
        return;
    }
    const float padX = screenX + box.borderLeft, padY = screenY + box.borderTop;
    const float padW = std::max(0.0f, box.width - box.borderLeft - box.borderRight);
    const float padH = std::max(0.0f, box.height - box.borderTop - box.borderBottom);
    ClipRect clip{padX, padY, padX + padW, padY + padH};
    if (!t_clipStack.empty()) {
        const ClipRect& outer = t_clipStack.back();
        clip = {std::max(clip.x0, outer.x0), std::max(clip.y0, outer.y0),
                std::min(clip.x1, outer.x1), std::min(clip.y1, outer.y1)};
    }
    // A rounded box clips to its inner border edge's curve (CSS Backgrounds
    // 3 §5.3): the corners outside it are put back after the content
    ClipRect own{padX, padY, padX + padW, padY + padH};
    own.left = own.x0;
    own.top = own.y0;
    own.right = own.x1;
    own.bottom = own.y1;
    roundClip(box, padX, padY, padX + padW, padY + padH, nullptr, own);
    t_clipStack.push_back(clip);
    if (s_push_clip) s_push_clip(padX, padY, padW, padH);
    const ShapeClip shape = beginShapeClip(own);
    ScrollOffset offset = scrollOffsetOf(box);
    bool scrollport = isScrollContainer(box);
    if (scrollport) t_frame.scrollports.push_back({padX, padY, padX + padW, padY + padH});
    paintChildBoxes(box, screenX - offset.x, screenY - offset.y, viewportHeight, context);
    if (scrollport) t_frame.scrollports.pop_back();
    endShapeClip(shape);
    if (s_pop_clip) s_pop_clip();
    t_clipStack.pop_back();

    // Overlay scroll thumbs (no gutter: layout keeps the full padding box)
    if (!s_gfx_rect) return;
    ScrollOffset max = maxScrollOffset(box);
    const float thick = 6, inset = 2, minThumb = 16;
    if (!box.hideScrollbarY && userScrollableY(box) && max.y > 0.5f && padH > minThumb + 2 * inset) {
        float track = padH - 2 * inset;
        float thumb = std::max(minThumb, track * padH / (padH + max.y));
        float y = padY + inset + (track - thumb) * (offset.y / max.y);
        s_gfx_rect(padX + padW - thick - inset, y, thick, thumb, 0x9AA0A6);
    }
    if (!box.hideScrollbarX && userScrollableX(box) && max.x > 0.5f && padW > minThumb + 2 * inset) {
        float track = padW - 2 * inset;
        float thumb = std::max(minThumb, track * padW / (padW + max.x));
        float x = padX + inset + (track - thumb) * (offset.x / max.x);
        s_gfx_rect(x, padY + padH - thick - inset, thumb, thick, 0x9AA0A6);
    }
}

// =============================================================================
// TEXT MEASUREMENT
// =============================================================================

float measureTextWidth(const std::string& text, float fontSize, const LayoutBox* font) {
    if (font && font->isMarker) {
        float w, h;
        if (markerImageSize(*font, w, h)) return w + kMarkerImageGap;
        if (font->markerSymbol != MarkerSymbol::Text) return bulletBox(markerAscent(*font)).size + 1 + fontSize;
    }
    return eachFontRun(text, 0, fontSize, font, [](const std::string&, float, float) {});
}


// =============================================================================
// TEXT EXTRACTION
// =============================================================================

std::string getAllText(const LayoutBox& root) {
    std::string s;
    if (!root.text.empty() && !root.isMarker) s += root.text;
    
    for (const auto& child : root.children) {
        s += getAllText(child);
    }
    
    if (root.type == LayoutType::Block || root.type == LayoutType::TableRow ||
        root.type == LayoutType::TableCaption) s += "\n";
    else if (root.type == LayoutType::TableCell) s += "\t";
    return s;
}

std::string getTextInRect(const LayoutBox& root, float x, float y, float w, float h) {
    std::string s;
    
    // Check intersection (AABB)
    bool intersects = (root.screenX < x + w && root.screenX + root.width > x &&
                       root.screenY < y + h && root.screenY + root.height > y);
                       
    if (intersects && !root.text.empty() && !root.isMarker) {
        // Optimization: Could check specific character bounds, but box-level is okay for now
        s += root.text; 
    }
    
    // Optimization: If parent doesn't intersect at all, children probably don't either? 
    // BUT children are relative to parent content. If overflow is hidden... 
    // And cached screenX/Y are absolute.
    // If the box is completely outside, we might skip children, BUT layout overflow exists.
    // Culling is usually safe if we check cached screen coordinates.
    // However, generous bounds or just traversing all is safer to catch everything inside the rect.
    
    for (const auto& child : root.children) {
        s += getTextInRect(child, x, y, w, h);
    }
    
    if (intersects && root.type == LayoutType::Block && !s.empty()) {
        // Avoid double newlines if children already added them
        if (s.back() != '\n') s += "\n";
    }
    
    return s;
}

// =============================================================================
// PAGES INSIDE PAGES
// =============================================================================

struct PageLayoutState::State {
    float viewportW = 0, viewportH = 0, rootOffsetX = 0, rootOffsetY = 0, scrollbarW = 0;
    float rootPercentageBase = -1;
    FocusedField field;
};

PageLayoutState::PageLayoutState() : state_(std::make_unique<State>()) {}
PageLayoutState::~PageLayoutState() = default;

void PageLayoutState::swap() {
    std::swap(state_->viewportW, s_viewportW);
    std::swap(state_->viewportH, s_viewportH);
    std::swap(state_->rootOffsetX, s_rootOffsetX);
    std::swap(state_->rootOffsetY, s_rootOffsetY);
    std::swap(state_->scrollbarW, s_scrollbarW);
    std::swap(state_->rootPercentageBase, s_rootPercentageBase);
    std::swap(state_->field, s_field);
    setTransformViewport(layoutViewportWidth(), layoutViewportHeight());
}

struct NestedLayout::Around {
    // Layout
    float percentHeightBase = s_percentHeightBase, percentWidthBase = s_percentWidthBase;
    const FlowOrigin* flowOrigin = t_flowOrigin;
    FlowResult flowResult = t_flowResult;
    int depth = s_depth;
    // Painting (s_layoutPass and the caches it guards only move forward)
    float paintScale = s_paintScale;
    PaintTransform transform = t_transform;
    std::vector<ClipRect> clips = std::move(t_clipStack);
    PaintFrame frame = std::move(t_frame);
    Placed3d placed = t_placed;
    bool in3d = t_in3d;
    Matrix4 space3d = t_space3d;
    ClipTextBackground* clipText = s_clipText;
    const LayoutBox* filterPass = t_filterPass;
    const LayoutBox* clipInMask = t_clipInMask;
    const LayoutBox* opacityInLayer = t_opacityInLayer;
    // Hit tests
    std::vector<const LayoutBox*>* allHits = t_allHits;
};

static void clearNestedState() {
    s_percentHeightBase = s_percentWidthBase = -1;
    t_flowOrigin = nullptr;
    t_flowResult = {};
    s_depth = 0;
    t_transform = {};
    t_clipStack.clear();
    t_frame = {};
    t_placed = {};
    t_in3d = false;
    t_space3d = {};
    s_clipText = nullptr;
    t_filterPass = t_clipInMask = t_opacityInLayer = nullptr;
    t_allHits = nullptr;
}

NestedLayout::NestedLayout() : around_(std::make_unique<Around>()) { clearNestedState(); }

NestedLayout::~NestedLayout() {
    Around& a = *around_;
    s_percentHeightBase = a.percentHeightBase;
    s_percentWidthBase = a.percentWidthBase;
    t_flowOrigin = a.flowOrigin;
    t_flowResult = a.flowResult;
    s_depth = a.depth;
    s_paintScale = a.paintScale;
    t_transform = a.transform;
    t_clipStack = std::move(a.clips);
    t_frame = std::move(a.frame);
    t_placed = a.placed;
    t_in3d = a.in3d;
    t_space3d = a.space3d;
    s_clipText = a.clipText;
    t_filterPass = a.filterPass;
    t_clipInMask = a.clipInMask;
    t_opacityInLayer = a.opacityInLayer;
    t_allHits = a.allHits;
}

void NestedLayout::transformAround(float matrix[9]) const {
    const Affine m = around_->transform.active ? around_->transform.matrix : Affine();
    const float values[9] = {m.a, m.b, m.c, m.d, m.e, m.f, m.g, m.h, m.i};
    std::copy(values, values + 9, matrix);
}

float NestedLayout::opacityAround() const { return around_->frame.active ? around_->frame.opacity : 1.0f; }

void NestedLayout::paintInside(float x, float y, float w, float h, const std::function<void()>& draw) {
    // (inside the clip of the box around, whose rounding stays its own)
    t_transform = around_->transform;
    t_clipStack.clear();
    if (!around_->clips.empty()) t_clipStack.push_back(around_->clips.back());
    float cx = x, cy = y, cw = w, ch = h;
    if (insideClip(cx, cy, cw, ch)) {
        ClipRect clip;
        clip.x0 = clip.left = cx;
        clip.y0 = clip.top = cy;
        clip.x1 = clip.right = cx + cw;
        clip.y1 = clip.bottom = cy + ch;
        t_clipStack.push_back(clip);
        if (s_push_clip) s_push_clip(cx, cy, cw, ch);
        draw();
        if (s_push_clip && s_pop_clip) s_pop_clip();
    }
    clearNestedState();
}

void NestedLayout::paintPage(const LayoutBox& root, float x, float y, float w, float h, float scrollX, float scrollY) {
    paintInside(x, y, w, h, [&] {
        t_frame.active = true;
        t_frame.viewX = x;
        t_frame.viewY = y;
        t_frame.viewW = layoutViewportWidth();
        t_frame.viewBottom = y + h;
        t_frame.root = &root;
        t_frame.opacity = opacityAround();
        paintBoxImpl(root, x + s_rootOffsetX - scrollX, y + s_rootOffsetY, y + h, scrollY);
    });
}

} // namespace ZepraBrowser
