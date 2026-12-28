// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file geometry_interfaces.hpp
 * @brief Script source of the Geometry Interfaces Module Level 1 matrix and
 *        point types: DOMPointReadOnly, DOMPoint, DOMMatrixReadOnly,
 *        DOMMatrix and its legacy names WebKitCSSMatrix and SVGMatrix.
 */

#pragma once

namespace Zepra::WebCore {

/// The script that defines the interfaces; evaluated once per page realm,
/// after the platform shims (it uses DOMException and __zepraDefineGlobal)
const char* geometryInterfacesScript();

/// The script that adds the SVG DOM's animated values (transform.baseVal,
/// viewBox.baseVal, x.baseVal, points) and the <svg> factories
/// (createSVGPoint, ...); evaluated after geometryInterfacesScript()
const char* svgInterfacesScript();

} // namespace Zepra::WebCore
