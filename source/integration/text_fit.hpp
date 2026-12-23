// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file text_fit.hpp
 * @brief Cutting UI text to a width without splitting a UTF-8 character
 *
 * Tab titles, bookmark chips and panel rows keep the full string and are
 * cut only when drawn. The cut always lands on a code point boundary, so a
 * CJK title or an emoji never turns into broken bytes, and the width comes
 * from the font (a measure function), not from a byte count.
 */
#pragma once

#include <cstddef>
#include <functional>
#include <string>

namespace ZepraBrowser::TextFit {

using Measure = std::function<float(const std::string&)>;

/// Whether byte `b` continues a multi-byte UTF-8 sequence (10xxxxxx)
inline bool isContinuation(unsigned char b) { return (b & 0xC0) == 0x80; }

/// The start of the code point that holds byte `pos` (pos itself when it
/// starts one); `pos` past the end gives s.size(). A run of stray
/// continuation bytes longer than a sequence can be is split after 3 bytes.
size_t codepointStart(const std::string& s, size_t pos);

/// The boundary before `pos` (the start of the previous code point), 0 at the start
size_t prevBoundary(const std::string& s, size_t pos);

/// The boundary after `pos`, s.size() at the end
size_t nextBoundary(const std::string& s, size_t pos);

/// The longest prefix of whole code points
std::string prefixWithin(const std::string& s, size_t maxBytes);

/// `s` if it fits `maxW`, otherwise the longest whole-code-point prefix that
/// fits with `ellipsis` after it (trailing spaces dropped before the
/// ellipsis), or "" when not even the ellipsis fits
std::string fit(const std::string& s, float maxW, const Measure& measure, const std::string& ellipsis = "..");

/// Invalid UTF-8 bytes replaced with U+FFFD, control characters (tabs,
/// newlines) turned into spaces and runs of whitespace collapsed; leading
/// and trailing whitespace dropped. For page titles.
std::string cleanDisplayText(const std::string& s);

/// The common HTML character references decoded: &amp; &lt; &gt; &quot;
/// &apos; &nbsp; and numeric ones (&#38; &#x26;); anything else is left as
/// written. For titles and attribute values read from raw HTML.
std::string decodeBasicEntities(const std::string& s);

} // namespace ZepraBrowser::TextFit
