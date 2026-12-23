// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

#include <deque>

namespace Zepra::WebCore {

/// What the browser keeps about one page's alert/confirm/prompt dialogs
/// (ScriptContext::dialogHistory; the browser's dialog code reads and writes it)
struct DialogHistory {
    std::deque<double> recentMs;   ///< when its dialogs opened, recent ones only
    bool suppressed = false;       ///< the user asked for no more dialogs from this page
};

}  // namespace Zepra::WebCore
