// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file response_filter.cpp
 * @brief Cross-Origin-Resource-Policy, nosniff and Opaque Response Blocking
 *        (see response_filter.hpp)
 */

#include "response_filter.hpp"

#include "security_policy.hpp"
#include "site.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>

namespace ZepraBrowser::Broker {

namespace {

using HeaderList = std::vector<std::pair<std::string, std::string>>;
using namespace std::string_view_literals;

// ---------------------------------------------------------------------------
// Headers (Fetch 2.2.2, 3.5, 3.6)
// ---------------------------------------------------------------------------

bool isHttpSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }
bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool isLetter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

std::string_view trimmed(std::string_view s) {
    while (!s.empty() && isHttpSpace(s.front())) s.remove_prefix(1);
    while (!s.empty() && isHttpSpace(s.back())) s.remove_suffix(1);
    return s;
}

// Not std::tolower: that follows the locale
std::string lowered(std::string_view s) {
    std::string out(s);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    return out;
}

bool startsWith(std::string_view s, std::string_view start) { return s.substr(0, start.size()) == start; }
bool endsWith(std::string_view s, std::string_view end) {
    return s.size() >= end.size() && s.substr(s.size() - end.size()) == end;
}
bool oneOf(std::string_view s, std::initializer_list<std::string_view> list) {
    return std::find(list.begin(), list.end(), s) != list.end();
}

/// Fetch "get": the values of every header of that name joined with ", "
std::optional<std::string> headerValue(const HeaderList& headers, std::string_view lowerName) {
    std::optional<std::string> out;
    for (const auto& [name, value] : headers) {
        if (lowered(name) != lowerName) continue;
        if (out) *out += ", ";
        else out.emplace();
        *out += trimmed(value);
    }
    return out;
}

/// Fetch "get, decode, and split": at commas outside of quotes
std::vector<std::string_view> splitValues(std::string_view s) {
    std::vector<std::string_view> out;
    size_t start = 0;
    bool quoted = false;
    for (size_t i = 0; i < s.size(); i++) {
        if (quoted && s[i] == '\\') i++;
        else if (s[i] == '"') quoted = !quoted;
        else if (s[i] == ',' && !quoted) {
            out.push_back(trimmed(s.substr(start, i - start)));
            start = i + 1;
        }
    }
    out.push_back(trimmed(s.substr(start)));
    return out;
}

bool isNosniff(const HeaderList& headers) {
    const auto value = headerValue(headers, "x-content-type-options");
    return value && lowered(splitValues(*value).front()) == "nosniff";
}

bool isToken(std::string_view s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) {
        return isLetter(c) || isDigit(c) || "!#$%&'*+-.^_`|~"sv.find(c) != std::string_view::npos;
    });
}

struct MimeType {
    std::string essence;   ///< lower case; empty: none given, or none that can be read
    std::string charset;   ///< lower case

    bool known() const { return !essence.empty(); }
    bool is(std::initializer_list<std::string_view> list) const { return oneOf(essence, list); }
};

/// Fetch "extract a MIME type": the last readable one counts
MimeType mimeTypeOf(const HeaderList& headers) {
    MimeType out;
    const auto value = headerValue(headers, "content-type");
    if (!value) return out;
    for (std::string_view one : splitValues(*value)) {
        const size_t semicolon = one.find(';');
        const std::string_view name = trimmed(one.substr(0, semicolon));
        const size_t slash = name.find('/');
        if (slash == std::string_view::npos || !isToken(name.substr(0, slash)) || !isToken(name.substr(slash + 1)) ||
            name == "*/*")
            continue;
        std::string essence = lowered(name);
        if (essence != out.essence) out = {std::move(essence), ""};
        const std::string parameters = semicolon == std::string_view::npos ? "" : lowered(one.substr(semicolon));
        // Only UTF-16 matters to the checks below, so quotes are not parsed further
        if (const size_t at = parameters.find("charset="); at != std::string::npos) {
            std::string_view charset = std::string_view(parameters).substr(at + 8);
            charset = trimmed(charset.substr(0, charset.find(';')));
            if (charset.size() >= 2 && charset.front() == '"' && charset.back() == '"')
                charset = charset.substr(1, charset.size() - 2);
            out.charset = charset;
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// MIME types (MIME Sniffing 4.6, ORB "MIME type sets")
// ---------------------------------------------------------------------------

bool isJavaScript(const MimeType& type) {
    return type.is({"application/ecmascript", "application/javascript", "application/x-ecmascript",
                    "application/x-javascript", "text/ecmascript", "text/javascript", "text/javascript1.0",
                    "text/javascript1.1", "text/javascript1.2", "text/javascript1.3", "text/javascript1.4",
                    "text/javascript1.5", "text/jscript", "text/livescript", "text/x-ecmascript",
                    "text/x-javascript"});
}

/// "opaque-response-blocklisted": HTML, JSON and XML
bool isDocumentOrData(const MimeType& type) {
    return type.is({"text/html", "application/json", "text/json", "text/xml", "application/xml"}) ||
           endsWith(type.essence, "+json") || (endsWith(type.essence, "+xml") && type.essence != "image/svg+xml");
}

/// "opaque-response-blocklisted-never-sniffed": whatever the bytes look like
bool isNeverSniffed(const MimeType& type) {
    return type.is({"application/gzip", "application/msexcel", "application/mspowerpoint", "application/msword",
                    "application/msword-template", "application/pdf", "application/vnd.ces-quickpoint",
                    "application/vnd.ces-quicksheet", "application/vnd.ces-quickword", "application/vnd.ms-excel",
                    "application/vnd.ms-excel.sheet.macroenabled.12", "application/vnd.ms-powerpoint",
                    "application/vnd.ms-powerpoint.presentation.macroenabled.12", "application/vnd.ms-word",
                    "application/vnd.ms-word.document.12", "application/vnd.ms-word.document.macroenabled.12",
                    "application/vnd.msword", "application/vnd.presentation-openxml",
                    "application/vnd.presentation-openxmlm", "application/vnd.spreadsheet-openxml",
                    "application/vnd.wordprocessing-openxml", "application/x-gzip", "application/x-protobuf",
                    "application/x-protobuffer", "application/zip", "multipart/byteranges", "multipart/signed",
                    "text/csv", "text/event-stream"}) ||
           // The standard names six of these; the others are office files as well
           startsWith(type.essence, "application/vnd.openxmlformats-officedocument.");
}

/// The safelisted media types: a piece of such a stream, a playlist or a
/// manifest cannot be told by its first bytes
bool isUnsniffableMedia(const MimeType& type) {
    return type.is({"application/dash+xml", "application/vnd.apple.mpegurl", "audio/aac", "audio/aacp", "audio/mpeg",
                    "audio/mpegurl"});
}

bool isPicturesOrSound(const MimeType& type) {
    return startsWith(type.essence, "image/") || startsWith(type.essence, "audio/") ||
           startsWith(type.essence, "video/");
}

// ---------------------------------------------------------------------------
// First bytes (MIME Sniffing 6)
// ---------------------------------------------------------------------------

uint8_t byteAt(std::string_view b, size_t i) { return i < b.size() ? static_cast<uint8_t>(b[i]) : 0; }
bool hasAt(std::string_view b, size_t at, std::string_view what) {
    return b.size() >= at + what.size() && b.substr(at, what.size()) == what;
}

/// An ISO media file whose first box is `ftyp`, with one of these brands
bool hasBrand(std::string_view b, std::initializer_list<std::string_view> brands) {
    if (!hasAt(b, 4, "ftyp")) return false;
    const size_t box = (size_t{byteAt(b, 0)} << 24) | (size_t{byteAt(b, 1)} << 16) | (size_t{byteAt(b, 2)} << 8) |
                       byteAt(b, 3);
    const size_t end = std::min({box, b.size(), size_t{1024}});
    for (size_t i = 8; i + 4 <= end; i += i == 8 ? 8 : 4)   // the word after the first is its version
        if (oneOf(b.substr(i, 4), brands)) return true;
    return false;
}

bool looksLikeImage(std::string_view b) {
    if (hasAt(b, 0, "\x89PNG\r\n\x1a\n") || hasAt(b, 0, "\xff\xd8\xff") || hasAt(b, 0, "GIF87a") ||
        hasAt(b, 0, "GIF89a") || (hasAt(b, 0, "RIFF") && hasAt(b, 8, "WEBPVP")) || hasAt(b, 0, "\0\0\1\0"sv) ||
        hasAt(b, 0, "\0\0\2\0"sv))
        return true;
    // Differs: "BM" alone is a BMP to the standard, and also the start of a
    // text about BMWs. The size of the next header (12 to 124) must follow.
    if (hasAt(b, 0, "BM") && b.size() >= 18 && byteAt(b, 14) >= 12 && byteAt(b, 14) <= 124 && hasAt(b, 15, "\0\0\0"sv))
        return true;
    // Differs: AVIF, HEIF and JPEG XL are not in the standard's table yet,
    // which would block every one of them
    return hasBrand(b, {"avif", "avis", "mif1", "msf1", "heic", "heix"}) ||
           hasAt(b, 0, "\0\0\0\x0cJXL \r\n\x87\n"sv) || hasAt(b, 0, "\xff\x0a");
}

/// The length of the MPEG audio (layer III) frame at the start of `b`; 0: none
size_t mp3FrameLength(std::string_view b) {
    if (b.size() < 4 || byteAt(b, 0) != 0xff || (byteAt(b, 1) & 0xe0) != 0xe0) return 0;
    const int version = (byteAt(b, 1) >> 3) & 3;   // 0: 2.5, 2: 2, 3: 1
    const int layer = (byteAt(b, 1) >> 1) & 3;     // 1: layer III
    const int rate = byteAt(b, 2) >> 4;
    const int sample = (byteAt(b, 2) >> 2) & 3;
    if (version == 1 || layer != 1 || rate == 0 || rate == 15 || sample == 3) return 0;
    static constexpr std::array<int, 15> kRates1 = {0,   32,  40,  48,  56,  64,  80, 96,
                                                    112, 128, 160, 192, 224, 256, 320};
    static constexpr std::array<int, 15> kRates2 = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
    static constexpr std::array<int, 3> kSamples = {44100, 48000, 32000};
    const int samplesPerSecond = kSamples[sample] >> (version == 3 ? 0 : version == 2 ? 1 : 2);
    const int bitsPerSecond = (version == 3 ? kRates1 : kRates2)[rate] * 1000;
    return static_cast<size_t>((version == 3 ? 144 : 72) * bitsPerSecond / samplesPerSecond + ((byteAt(b, 2) >> 1) & 1));
}

/// The length of the AAC (ADTS) frame at the start of `b`; 0: none
size_t adtsFrameLength(std::string_view b) {
    if (b.size() < 7 || byteAt(b, 0) != 0xff || (byteAt(b, 1) & 0xf6) != 0xf0) return 0;
    const size_t length = (size_t{byteAt(b, 3)} & 3) << 11 | size_t{byteAt(b, 4)} << 3 | byteAt(b, 5) >> 5;
    return length >= 7 ? length : 0;
}

bool looksLikeMedia(std::string_view b) {
    if ((hasAt(b, 0, "FORM") && hasAt(b, 8, "AIFF")) || hasAt(b, 0, "OggS\0"sv) || hasAt(b, 0, "MThd\0\0\0\6"sv) ||
        (hasAt(b, 0, "RIFF") && (hasAt(b, 8, "AVI ") || hasAt(b, 8, "WAVE"))))
        return true;
    // Differs: "ID3" alone starts a text as well; a version below 16 must follow
    if (hasAt(b, 0, "ID3") && b.size() >= 10 && byteAt(b, 3) < 0x10) return true;
    if (const size_t n = mp3FrameLength(b); n && n < b.size() && mp3FrameLength(b.substr(n))) return true;
    if (const size_t n = adtsFrameLength(b); n && n < b.size() && adtsFrameLength(b.substr(n))) return true;
    // Differs: any ISO media file, also without an "mp4" brand (QuickTime, M4A,
    // the segments of a stream), any Matroska file and not WebM alone, FLAC,
    // MPEG-TS and HLS playlists by their first line, whose type is often wrong
    if (b.size() >= 12 && byteAt(b, 0) == 0 && (hasAt(b, 4, "ftyp") || hasAt(b, 4, "styp") || hasAt(b, 4, "moof") ||
                                                hasAt(b, 4, "moov") || hasAt(b, 4, "sidx")))
        return true;
    if (hasAt(b, 0, "\x1a\x45\xdf\xa3") || hasAt(b, 0, "fLaC\0"sv)) return true;
    if (byteAt(b, 0) == 0x47 && byteAt(b, 188) == 0x47 && byteAt(b, 376) == 0x47) return true;
    if (hasAt(b, 0, "\xef\xbb\xbf")) b.remove_prefix(3);
    return hasAt(b, 0, "#EXTM3U");
}

/// WOFF, WOFF2, OpenType, TrueType and collections. The byte after a tag in
/// letters is always 0, which no text has.
bool looksLikeFont(std::string_view b) {
    return hasAt(b, 0, "wOFF") || hasAt(b, 0, "wOF2") || hasAt(b, 0, "\0\1\0\0"sv) || hasAt(b, 0, "OTTO\0"sv) ||
           hasAt(b, 0, "ttcf\0"sv) || hasAt(b, 0, "true\0"sv);
}

/// WebVTT 4.1: the word, then nothing, a space or the end of the line
bool looksLikeTextTrack(std::string_view b) {
    if (hasAt(b, 0, "\xef\xbb\xbf")) b.remove_prefix(3);
    return hasAt(b, 0, "WEBVTT") && (b.size() == 6 || isHttpSpace(b[6]));
}

// ---------------------------------------------------------------------------
// Text that has to be told by its grammar
// ---------------------------------------------------------------------------

/// UTF-16 text as bytes (kept in `storage`), with one placeholder for what is
/// not ASCII; other encodings as they are (all of them have ASCII where the
/// grammar looks)
std::string_view bytesOfText(std::string_view body, const std::string& charset, std::string& storage) {
    const bool little = hasAt(body, 0, "\xff\xfe"), big = hasAt(body, 0, "\xfe\xff");
    if (!little && !big && !startsWith(charset, "utf-16")) return body;
    const size_t high = big || (!little && charset == "utf-16be") ? 0 : 1;
    storage.reserve(body.size() / 2);
    for (size_t i = little || big ? 2 : 0; i + 1 < body.size(); i += 2)
        storage += byteAt(body, i + high) == 0 && byteAt(body, i + 1 - high) < 0x80 ? body[i + 1 - high] : '\x80';
    return storage;
}

/**
 * @brief Whether text is a script, by its tokens.
 *
 * Differs: the standard parses the whole text as JavaScript and lets it pass
 * when that works and it is not JSON. That would run a full parser over every
 * site's bytes in the browser process, which is what a hostile site would aim
 * at. This reads tokens only, without recursion, and refuses
 *  - what no script has: two words side by side, an operator without a left
 *    side ("<html>"), brackets that do not match, an open string
 *  - what is a script by accident only, and passes the standard's parser: CSV
 *    ("id,balance"), "key: value", KEY="value" and JSON behind "for(;;);".
 *    Somewhere the text has to call, declare or fill something in.
 * Text that is a script by that measure too ("Balance (total)") passes, as it
 * does in the standard; Cross-Origin-Resource-Policy is a site's defence.
 */
class ScriptCheck {
public:
    explicit ScriptCheck(std::string_view text) : s_(text) {}

    bool passes() {
        if (hasAt(s_, 0, "\xef\xbb\xbf")) i_ = 3;
        if (hasAt(s_, i_, "#!")) skipLine();
        while (true) {
            if (!skipSpace()) return false;
            if (i_ >= s_.size()) break;
            if (!token()) return false;
        }
        // A file of nothing but comments shows nothing, and pages wait for its load event
        if (prev_ == Prev::Start) return true;
        return open_.empty() && !dangling_ && acts_;
    }

private:
    /// What stands before the next token
    enum class Prev {
        Start,       ///< nothing yet
        Operator,    ///< an operand has to follow (or a statement)
        Operand,     ///< a value: only an operator, a bracket or a new line may follow
        Keyword,     ///< return, var, if, ...
        MaybeWord,   ///< let, get, async, ...: a keyword or a name
        Block        ///< '}', or the ')' of if (...): either may follow
    };
    struct Bracket {
        char kind;            ///< ( [ { or ` for ${ in a template
        bool control = false; ///< the ( of if, for, while, with
        bool value = false;   ///< a { where a value is expected: an object
    };

    char at(size_t ahead = 0) const { return i_ + ahead < s_.size() ? s_[i_ + ahead] : '\0'; }
    void skipLine() {
        while (i_ < s_.size() && s_[i_] != '\n' && s_[i_] != '\r') i_++;
    }
    static bool startsName(char c) {
        return isLetter(c) || c == '$' || c == '_' || static_cast<unsigned char>(c) >= 0x80;
    }

    /// Spaces and comments; false for a comment that does not end
    bool skipSpace() {
        while (i_ < s_.size()) {
            const char c = s_[i_];
            if (c == '\n' || c == '\r') { newLine_ = true; i_++; }
            else if (c == ' ' || c == '\t' || c == '\v' || c == '\f') i_++;
            else if (hasAt(s_, i_, "\xc2\xa0")) i_ += 2;
            else if (hasAt(s_, i_, "\xe2\x80\xa8") || hasAt(s_, i_, "\xe2\x80\xa9")) { newLine_ = true; i_ += 3; }
            else if (hasAt(s_, i_, "\xef\xbb\xbf")) i_ += 3;
            else if (hasAt(s_, i_, "//") || hasAt(s_, i_, "<!--") || (newLine_ && hasAt(s_, i_, "-->"))) skipLine();
            else if (hasAt(s_, i_, "/*")) {
                const size_t end = s_.find("*/", i_ + 2);
                if (end == std::string_view::npos) return false;
                if (s_.substr(i_, end - i_).find('\n') != std::string_view::npos) newLine_ = true;
                i_ = end + 2;
            } else break;
        }
        return true;
    }

    /// Whether a value may start here. A new line ends a statement, but not
    /// inside ( ) and [ ].
    bool mayStartOperand() const {
        if (prev_ == Prev::Keyword && needsParen_) return false;   // "for example"
        if (prev_ != Prev::Operand) return true;
        return newLine_ && (open_.empty() || open_.back().kind == '{' || open_.back().kind == '`');
    }
    bool hasLeftSide() const {
        return prev_ == Prev::Operand || prev_ == Prev::MaybeWord || prev_ == Prev::Block;
    }
    bool inside(char kind) const { return !open_.empty() && open_.back().kind == kind; }

    void became(Prev prev) {
        prev_ = prev;
        newLine_ = needsParen_ = declares_ = member_ = dangling_ = afterDot_ = false;
    }
    bool operand() {
        if (!mayStartOperand()) return false;
        if (declares_) acts_ = true;
        became(Prev::Operand);
        return true;
    }

    bool token() {
        const char c = at();
        if (afterDot_ && !startsName(c) && c != '#' && c != '\\') return false;
        if (startsName(c) || c == '\\' || c == '#') return name();
        if (isDigit(c) || (c == '.' && isDigit(at(1)) && prev_ != Prev::Operand && prev_ != Prev::MaybeWord)) return number();
        if (c == '"' || c == '\'') return string();
        if (c == '`') {
            if (prev_ != Prev::Operand && !operand()) return false;
            i_++;
            return templateText();
        }
        if (c == '(' || c == '[' || c == '{') return openBracket();
        if (c == ')' || c == ']' || c == '}') return closeBracket();
        if (c == '/' && !(prev_ == Prev::Operand || prev_ == Prev::MaybeWord || (prev_ == Prev::Block && value_)))
            return regularExpression();
        return punctuator();
    }

    bool name() {
        const size_t start = i_;
        if (at() == '#') i_++;   // a private name
        while (i_ < s_.size()) {
            if (s_[i_] == '\\') {
                if (at(1) != 'u') return false;
                i_ += 2;
                if (at() == '{') {
                    i_ = s_.find('}', i_);
                    if (i_ == std::string_view::npos) return false;
                    i_++;
                }
            } else if (hasAt(s_, i_, "\xc2\xa0") || hasAt(s_, i_, "\xe2\x80\xa8") || hasAt(s_, i_, "\xe2\x80\xa9")) {
                break;
            } else if (startsName(s_[i_]) || isDigit(s_[i_])) {
                i_++;
            } else {
                break;
            }
        }
        const std::string_view word = s_.substr(start, i_ - start);
        if (word == "#") return false;
        if (afterDot_) {   // any word names a property
            became(Prev::Operand);
            member_ = true;
            return true;
        }
        if (oneOf(word, {"in", "instanceof", "extends"}) || (word == "of" && inside('('))) {
            became(Prev::Keyword);
            return true;
        }
        const bool declares = oneOf(word, {"var", "const", "function", "class"});
        const bool control = oneOf(word, {"if", "for", "while", "with", "switch", "catch"});
        if (declares || control ||
            oneOf(word, {"return", "typeof", "new", "delete", "void", "case", "do", "else", "throw", "await", "yield",
                         "default", "try", "finally", "break", "continue", "import", "export"})) {
            const bool awaited = word == "await" && prev_ == Prev::Keyword && word_ == "for";   // for await (...)
            if (!mayStartOperand() && !awaited) return false;
            became(Prev::Keyword);
            declares_ = declares;
            needsParen_ = control || awaited;
            word_ = word;
            afterStatement_ = oneOf(word, {"else", "do", "try", "finally"});
            return true;
        }
        // Words of the language where they can be, names everywhere else
        if (oneOf(word, {"let", "async"}) || (inside('{') && oneOf(word, {"get", "set", "static"}))) {
            if (!mayStartOperand()) return false;
            became(Prev::MaybeWord);
            declares_ = word == "let";
            return true;
        }
        return operand();
    }

    bool number() {
        if (!operand()) return false;
        auto digits = [&] { while (isDigit(at()) || at() == '_') i_++; };
        if (at() == '0' && isLetter(at(1)) && oneOf(lowered(s_.substr(i_ + 1, 1)), {"x", "o", "b"})) {
            i_ += 2;
            while (isDigit(at()) || at() == '_' || (lowered(s_.substr(i_, 1)) >= "a" && lowered(s_.substr(i_, 1)) <= "f"))
                i_++;
        } else {
            digits();
            if (at() == '.') { i_++; digits(); }
            if ((at() == 'e' || at() == 'E') && (isDigit(at(1)) || ((at(1) == '+' || at(1) == '-') && isDigit(at(2))))) {
                i_ += 2;
                digits();
            }
        }
        if (at() == 'n') i_++;
        return !startsName(at());   // "3rd"
    }

    bool string() {
        if (!operand()) return false;
        const char quote = s_[i_++];
        while (i_ < s_.size() && s_[i_] != quote) {
            if (s_[i_] == '\n' || s_[i_] == '\r') return false;
            if (s_[i_] == '\\') i_ += hasAt(s_, i_ + 1, "\r\n") ? 2 : 1;
            i_++;
        }
        return i_++ < s_.size();
    }

    /// The text of a template up to its end or the next ${
    bool templateText() {
        while (i_ < s_.size()) {
            if (s_[i_] == '`') {
                i_++;
                became(Prev::Operand);
                return true;
            }
            if (hasAt(s_, i_, "${")) {
                i_ += 2;
                open_.push_back({'`'});
                became(Prev::Operator);
                return true;
            }
            i_ += s_[i_] == '\\' ? 2 : 1;
        }
        return false;
    }

    bool regularExpression() {
        if (!operand()) return false;
        bool set = false;
        for (i_++; i_ < s_.size(); i_++) {
            const char c = s_[i_];
            if (c == '\n' || c == '\r') return false;
            if (c == '\\') i_++;
            else if (c == '[') set = true;
            else if (c == ']') set = false;
            else if (c == '/' && !set) break;
        }
        if (i_ >= s_.size()) return false;
        i_++;
        while (isLetter(at())) i_++;
        return true;
    }

    bool openBracket() {
        const char c = s_[i_++];
        Bracket bracket{c};
        bracket.control = c == '(' && prev_ == Prev::Keyword && needsParen_;
        bracket.value = c == '{' && (prev_ == Prev::Operator || prev_ == Prev::Keyword) && !afterStatement_;
        if (prev_ == Prev::Keyword && needsParen_ && c != '(' && word_ != "catch") return false;
        if (declares_ || (c == '(' && (prev_ == Prev::Operand || prev_ == Prev::MaybeWord) && !newLine_)) acts_ = true;
        open_.push_back(bracket);
        became(Prev::Operator);
        afterStatement_ = c == '{';
        return true;
    }

    bool closeBracket() {
        const char c = s_[i_++];
        if (open_.empty()) return false;
        const Bracket bracket = open_.back();
        open_.pop_back();
        if (c == '}' && bracket.kind == '`') return templateText();
        if (bracket.kind != (c == ')' ? '(' : c == ']' ? '[' : '{')) return false;
        became(c == '}' || bracket.control ? Prev::Block : Prev::Operand);
        value_ = bracket.value;
        member_ = c == ']';
        return true;
    }

    bool punctuator() {
        const char c = at();
        // Those that may stand before a value
        if (hasAt(s_, i_, "++") || hasAt(s_, i_, "--")) {
            i_ += 2;
            if (prev_ != Prev::Operand) became(Prev::Operator);
            return true;
        }
        if (hasAt(s_, i_, "...")) return op(3);
        if (c == ';' || c == ',' || c == ':') {
            op(1);
            afterStatement_ = c == ';';
            dangling_ = c != ';';
            return true;
        }
        if (c == '+' || c == '-') return op(at(1) == '=' ? 2 : 1);
        if ((c == '!' && at(1) != '=') || c == '~') return mayStartOperand() && op(1);
        // function* and yield*, and { *name() {} }
        if (c == '*' && (prev_ == Prev::Keyword || (prev_ == Prev::Operator && !open_.empty()))) {
            const bool declares = declares_;
            op(1);
            declares_ = declares;
            return true;
        }
        if (c == '.') {   // also import.meta and new.target
            if (!hasLeftSide() && prev_ != Prev::Keyword) return false;
            op(1);
            return afterDot_ = true;
        }
        // Those that need something on their left
        if (!hasLeftSide()) return false;
        if (hasAt(s_, i_, "=>")) {
            acts_ = true;
            op(2);
            return afterStatement_ = true;
        }
        if (hasAt(s_, i_, "?.") && !isDigit(at(2))) {
            op(2);
            // a?.(b), a?.[b]
            return at() == '(' || at() == '[' ? (prev_ = Prev::Operand, true) : (afterDot_ = true);
        }
        if (c == '=' && at(1) != '=') {
            const bool member = member_;
            op(1);
            if (!skipSpace()) return false;
            if (member || at() == '{' || at() == '[') acts_ = true;
            return true;
        }
        if ("=!<>&|^?%*/"sv.find(c) == std::string_view::npos) return false;   // '@' and control characters too
        // The longest operator; ">>>=" is the longest there is
        size_t length = 1;
        while (length < 4 && ((at(length) == c && c != '!' && c != '^' && c != '%' && c != '/') || at(length) == '=')) length++;
        return op(length);
    }

    bool op(size_t length) {
        i_ += length;
        became(Prev::Operator);
        afterStatement_ = false;
        dangling_ = true;
        return true;
    }

    std::string_view s_;
    size_t i_ = 0;
    std::vector<Bracket> open_;
    Prev prev_ = Prev::Start;
    std::string_view word_;         ///< the last keyword
    bool newLine_ = true;           ///< a line ended since the last token
    bool needsParen_ = false;       ///< the last word was if, for, ...
    bool declares_ = false;         ///< the last word was var, function, ...
    bool member_ = false;           ///< the last token was .name or [index]
    bool afterDot_ = false;         ///< a property name has to follow
    bool afterStatement_ = true;    ///< a { here opens a block
    bool value_ = false;            ///< the last } closed an object
    bool dangling_ = false;         ///< the text may not end here
    bool acts_ = false;             ///< it called, declared or filled something in
};

/**
 * @brief Whether text without a type is a style sheet, by its first rule: a
 * known @rule, or a selector and a block that is empty or starts with "name:"
 *
 * Differs: ORB lets everything without a type pass, because style sheets of
 * old servers come that way. CSS reads any text and skips what it does not
 * know, so only a proper start tells a style sheet from prose and data.
 */
bool looksLikeStylesheet(std::string_view s) {
    size_t i = hasAt(s, 0, "\xef\xbb\xbf") ? 3 : 0;
    auto skipSpace = [&] {
        while (i < s.size()) {
            if (isHttpSpace(s[i]) || s[i] == '\f') i++;
            else if (hasAt(s, i, "/*")) {
                const size_t end = s.find("*/", i + 2);
                i = end == std::string_view::npos ? s.size() : end + 2;
            } else break;
        }
    };
    auto isNameChar = [](char c) {
        return isLetter(c) || isDigit(c) || c == '-' || c == '_' || c == '\\' || static_cast<unsigned char>(c) >= 0x80;
    };
    auto name = [&] {
        const size_t start = i;
        while (i < s.size() && isNameChar(s[i])) i++;
        return s.substr(start, i - start);
    };
    skipSpace();
    if (i == s.size()) return true;   // nothing in it to show
    if (s[i] == '@') {
        i++;
        const std::string rule = lowered(name());
        return startsWith(rule, "-") ||
               oneOf(rule, {"charset", "import", "namespace", "media", "supports", "layer", "font-face", "keyframes",
                            "page", "property", "container", "counter-style", "font-feature-settings", "scope"});
    }
    const size_t selector = i;
    bool attribute = false;
    while (true) {
        skipSpace();
        if (i >= s.size()) return false;
        const char c = s[i];
        if (c == '{' && !attribute) break;
        if (attribute) {   // [href="..."]: anything up to its end, on one line
            if (c == '\n' || c == '{' || c == '}') return false;
            attribute = c != ']';
        } else if (c == '.' || c == '#' || c == ':') {
            // A name has to follow: "# Title" and the end of a sentence have none
            if (i + 1 >= s.size() || !(isNameChar(s[i + 1]) || (c == ':' && s[i + 1] == ':'))) return false;
        } else if (c == '[') {
            attribute = true;
        } else if (!isNameChar(c) && ",>+~*()&|%"sv.find(c) == std::string_view::npos) {
            return false;
        }
        i++;
    }
    if (i == selector) return false;
    i++;
    skipSpace();
    if (i < s.size() && s[i] == '}') return true;
    // A nested rule first: .name, #name, [name], &
    if (i + 1 < s.size() && (s[i] == '&' || (".#["sv.find(s[i]) != std::string_view::npos && isNameChar(s[i + 1]))))
        return true;
    if (i < s.size() && s[i] == '*') i++;   // "*zoom: 1", for old browsers
    if (name().empty()) return false;
    skipSpace();
    return i < s.size() && s[i] == ':';
}

// ---------------------------------------------------------------------------
// Rules
// ---------------------------------------------------------------------------

/// Fetch "cross-origin resource policy internal check", without an embedder
/// policy: Zepra has no Cross-Origin-Embedder-Policy
bool resourcePolicyAllows(const HeaderList& headers, const std::string& url, const std::string& requester) {
    // Case matters, and two values together are none of the three
    const auto policy = headerValue(headers, "cross-origin-resource-policy");
    if (!policy || (*policy != "same-origin" && *policy != "same-site")) return true;
    const Security::Origin from = Security::originOf(requester), to = Security::originOf(url);
    if (from.opaque || to.opaque || from.host.empty()) return false;
    if (*policy == "same-origin") return from.sameOriginWith(to);
    // "schemelessly same site", but what came over TLS only goes to an https page
    return (from.scheme == "https" || to.scheme != "https") &&
           (from.host == to.host || Zepra::Networking::registrableDomain(from.host) ==
                                        Zepra::Networking::registrableDomain(to.host));
}

/// Whether Content-Range names a piece that starts with the first byte
/// ("validate a partial response" given 0)
bool startsAtFirstByte(const HeaderList& headers) {
    const auto value = headerValue(headers, "content-range");
    if (!value || lowered(std::string_view(*value).substr(0, 5)) != "bytes") return false;
    const std::string_view s = trimmed(std::string_view(*value).substr(5));
    size_t i = 0;
    auto number = [&]() -> std::optional<uint64_t> {
        const size_t start = i;
        uint64_t n = 0;
        while (i < s.size() && isDigit(s[i]) && i - start < 19) n = n * 10 + static_cast<uint64_t>(s[i++] - '0');
        if (i == start) return std::nullopt;
        return n;
    };
    const auto first = number();
    if (!first || *first != 0 || i >= s.size() || s[i++] != '-') return false;
    const auto last = number();
    if (!last || i >= s.size() || s[i++] != '/') return false;
    if (s.substr(i) == "*") return true;
    const auto length = number();
    return length && i == s.size() && *last < *length;
}

enum class Wanted { Image, Script, Style, Font, Media, Track, Any };

Wanted wantedBy(const std::string& destination) {
    if (destination == "image") return Wanted::Image;
    if (destination == "style") return Wanted::Style;
    if (destination == "font") return Wanted::Font;
    if (destination == "audio" || destination == "video") return Wanted::Media;
    if (destination == "track") return Wanted::Track;
    if (oneOf(destination, {"script", "worker", "sharedworker", "serviceworker", "audioworklet", "paintworklet"}))
        return Wanted::Script;
    return Wanted::Any;
}

bool passes(Wanted wanted, int status, const HeaderList& headers, std::string_view body, bool mediaStartSeen) {
    const MimeType type = mimeTypeOf(headers);
    const bool nosniff = isNosniff(headers);
    const bool ok = status >= 200 && status <= 299;
    std::string storage;

    // Differs: the standard's check does not look at the destination, and lets
    // a style sheet pass as an image or a video as a script. What the element
    // could not use anyway stays out of the page here.

    // Differs: the standard asks for fonts and text tracks with CORS or from
    // the same origin only. Where Zepra asks without, their first bytes decide
    // and not the type, which servers seldom get right for fonts.
    if (wanted == Wanted::Font) return ok && looksLikeFont(body);
    if (wanted == Wanted::Track) return ok && looksLikeTextTrack(body);

    if (wanted == Wanted::Style) {
        // HTML: a style sheet of another origin has to say it is one, in
        // quirks mode too; only a missing type is forgiven
        if (type.known()) return type.essence == "text/css";
        return !nosniff && ok && looksLikeStylesheet(bytesOfText(body, type.charset, storage));
    }

    const bool any = wanted == Wanted::Any;
    // The types that need no look at the bytes
    if ((any || wanted == Wanted::Script) && isJavaScript(type)) return true;
    if (any && type.is({"text/css", "text/vtt"})) return true;
    if ((any || wanted == Wanted::Image) && type.is({"image/svg+xml", "multipart/x-mixed-replace"})) return true;
    if ((any || wanted == Wanted::Media) && isUnsniffableMedia(type)) return true;

    if (isNeverSniffed(type)) return false;
    if (status == 206 && isDocumentOrData(type)) return false;
    if (nosniff && (isDocumentOrData(type) || type.essence == "text/plain")) return false;

    // A later piece of a file whose start was looked at, and nothing else:
    // a whole answer (200) is looked at again
    if (wanted == Wanted::Media && status == 206 && mediaStartSeen) return true;
    if (status == 206 && !startsAtFirstByte(headers)) return false;

    // Pictures and media are told by their bytes whatever the type says, with
    // nosniff too. Pictures of an error page count, as in the standard.
    if ((any || wanted == Wanted::Image) && looksLikeImage(body)) return true;
    if ((any || wanted == Wanted::Media) && (status == 200 || status == 206) && looksLikeMedia(body)) return true;
    if (wanted == Wanted::Image || wanted == Wanted::Media) return false;

    // A script of another type: with nosniff never (Fetch 3.6), and never when
    // it says it is a picture or sound (Fetch 2.9; CSV is refused above).
    // Differs: without a type ORB lets anything pass here. The same check as
    // for a wrong type keeps another site's unlabelled pages and data out.
    if (nosniff || !ok || isPicturesOrSound(type)) return false;
    return ScriptCheck(bytesOfText(body, type.charset, storage)).passes();
}

}  // namespace

Verdict judgeOpaqueResponse(const std::string& destination, int status, const HeaderList& headers,
                            const std::string& url, std::string_view body, const OpaqueRequestFacts& facts) {
    const bool allowed = resourcePolicyAllows(headers, url, facts.requesterOrigin) &&
                         passes(wantedBy(destination), status, headers, body, facts.mediaStartSeen);
    return allowed ? Verdict::Allow : Verdict::Block;
}

Verdict judgeOpaqueResponse(const std::string& destination, int status, const HeaderList& headers,
                            const std::string& url, std::string_view body) {
    return judgeOpaqueResponse(destination, status, headers, url, body, {});
}

}  // namespace ZepraBrowser::Broker
