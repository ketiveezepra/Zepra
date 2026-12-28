// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file font_variations_freetype.h
 * @brief Sets the axes of a variable font through FreeType's multiple master
 *        interface.
 */

#pragma once

#include "nxgfx/font_variations.h"

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H

#include <algorithm>

namespace NXRender {

/// Those of `wanted` that are for an axis `face` has: what tells apart the
/// faces made from one file
inline FontVariations fontVariationsOf(FT_Library library, FT_Face face, const FontVariations& wanted) {
    FontVariations out;
    FT_MM_Var* axes = nullptr;
    if (!face || !FT_HAS_MULTIPLE_MASTERS(face) || FT_Get_MM_Var(face, &axes) != 0 || !axes) return out;
    for (const FontVariation& v : wanted)
        for (FT_UInt i = 0; i < axes->num_axis; i++)
            if (axes->axis[i].tag == v.tag) { out.push_back(v); break; }
    FT_Done_MM_Var(library, axes);
    return out;
}

/// Sets the axes of `face` (of a later entry with the same tag the value
/// wins), each kept within its range, the others at their defaults. Call
/// before the size is set and before a HarfBuzz font is made from the face.
/// Does nothing to a font without axes or when FreeType was built without
/// variable font support.
inline FontAxisInfo setFontVariations(FT_Library library, FT_Face face, const FontVariations& wanted) {
    FontAxisInfo info;
    FT_MM_Var* axes = nullptr;
    if (!face || !FT_HAS_MULTIPLE_MASTERS(face) || FT_Get_MM_Var(face, &axes) != 0 || !axes) return info;
    std::vector<FT_Fixed> at(axes->num_axis);
    for (FT_UInt i = 0; i < axes->num_axis; i++) {
        const FT_Var_Axis& axis = axes->axis[i];
        at[i] = axis.def;
        if (axis.tag == fontAxisTag("wght")) {
            info.weight = true;
            info.weightMax = axis.maximum / 65536.0f;
        }
        for (const FontVariation& v : wanted) {
            if (v.tag != axis.tag) continue;
            // (in double: the ends of a file's range may be the largest fixed-point numbers)
            const double value = static_cast<double>(v.value) * 65536.0;
            if (value != value || axis.minimum > axis.maximum) continue;
            at[i] = static_cast<FT_Fixed>(std::clamp(value, static_cast<double>(axis.minimum), static_cast<double>(axis.maximum)));
        }
    }
    info.variable = FT_Set_Var_Design_Coordinates(face, axes->num_axis, at.data()) == 0;
    info.weight = info.weight && info.variable;
    FT_Done_MM_Var(library, axes);
    return info;
}

} // namespace NXRender
