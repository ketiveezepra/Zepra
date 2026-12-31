// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file window_interfaces_script.hpp
 * @brief Window, document and form members kept in script: the interface
 *        objects pages test for, window.on<event>, visualViewport, scheduler,
 *        document.fonts, labels, and XPath
 */

#pragma once

namespace Zepra::WebCore {

/// JavaScript source, run once per page after the other platform scripts
const char* windowInterfacesScript();

/// Puts the members of navigator, performance and crypto on their interfaces'
/// prototypes. For after the last script that adds to them.
const char* interfaceMembersScript();
/// JavaScript source: XPathEvaluator, XPathResult and document.evaluate()
/// (DOM Level 3 XPath, over XPath 1.0)
const char* xpathScript();

} // namespace Zepra::WebCore
