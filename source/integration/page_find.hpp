// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Find in page: where a query occurs in the page's painted text.
//
// It works on the runs of page_selection.hpp, so a match is a selection
// range: highlightRects() draws it and textBetween() gives its text.
#pragma once

#include "page_selection.hpp"

#include <string>
#include <vector>

namespace ZepraBrowser::Find {

struct Match {
    Selection::Point from, to;
};

/// Every place `query` occurs in the page, in document order, without
/// overlaps. Upper and lower case are the same (Latin, Greek and Cyrillic),
/// and any white space matches any other. A match may cross inline elements
/// and wrapped lines, but not from one block into the next.
std::vector<Match> findAll(const std::vector<Selection::Run>& runs, const std::string& query);

}  // namespace ZepraBrowser::Find
