// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_address.hpp
 * @brief The addresses a page process sends, in the browser's own words
 *
 * A page's script gets its URLs through a parser, a page process that was
 * taken over may send any text. "https://evil.test:www.bank.test/" or a text
 * that runs right to left must not get to the address bar.
 */

#pragma once

#include <optional>
#include <string>

namespace ZepraBrowser {

/// `text` parsed and written again: no userinfo, of an http(s) URL the host in
/// ASCII and the port a number, and spaces, control characters and the marks
/// that turn or hide text percent-encoded. Nothing when it is no absolute URL.
std::optional<std::string> browserUrl(const std::string& text);

/// `text` as one line without control characters, for a title or a log
std::string plainLine(const std::string& text);

} // namespace ZepraBrowser
