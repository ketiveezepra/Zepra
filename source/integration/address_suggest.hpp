// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file address_suggest.hpp
 * @brief The rows of the address bar's drop-down while something is typed:
 *        pages from history, then bookmarks, then a search for the text;
 *        and the inline completion (the best matching host).
 *
 * Pure logic over plain lists, so it does not depend on the stores.
 */
#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace ZepraBrowser::AddressSuggest {

/// A page the user has been to or bookmarked
struct Page {
    std::string url;
    std::string title;
    int visits = 0;        ///< history visit count (0 for a bookmark)
};

struct Row {
    enum class Kind { History, Bookmark, Search };
    Kind kind = Kind::History;
    std::string url;       ///< where Enter goes (for Search: what is typed)
    std::string title;     ///< page title; for Search the query
};

/// The URL without "http://", "https://" and "www.": what people type
std::string stripForDisplay(const std::string& url);

/**
 * The drop-down for `typed`.
 * @param history  most recent first
 * @param bookmarks in the user's order
 * @param maxPages history and bookmark rows together
 * The last row is always a Search for `typed` (none when it is blank).
 * A page whose stripped URL starts with the text comes before one that only
 * contains it; among those, more visits first. Every word must appear in the
 * URL or the title (any ASCII case). A URL is listed once.
 */
std::vector<Row> build(const std::string& typed, const std::vector<Page>& history,
                       const std::vector<Page>& bookmarks, size_t maxPages = 6);

/**
 * The inline completion for `typed`: the host (and port) of the most visited
 * page whose stripped URL starts with it, written as typed ("git" ->
 * "github.com"; "github.com/ke" -> the whole stripped URL that matches).
 * Empty when nothing matches, `typed` has a space, or it would add nothing.
 */
std::string inlineCompletion(const std::string& typed, const std::vector<Page>& history,
                             const std::vector<Page>& bookmarks);

}  // namespace ZepraBrowser::AddressSuggest
