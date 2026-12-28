// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file string.cpp
 * @brief String built-ins
 */

#include "builtins/string.hpp"
#include "builtins/builtin_helpers.hpp"
#include "builtins/intl_bindings.hpp"
#include "builtins/list_iterator.hpp"
#include "builtins/regexp.hpp"
#include "builtins/unicode_normalization.hpp"
#include "regex/regex_unicode.h"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/number_conversion.hpp"
#include "runtime/objects/object_operations.hpp"
#include "runtime/objects/well_known_symbols.hpp"
#include "runtime/objects/string_utf16.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>

namespace Zepra::Builtins {

using Runtime::Array;
using Runtime::FunctionCallInfo;
using Runtime::JSError;
using Runtime::String;
using Runtime::VM;
namespace Utf16 = Runtime::Utf16;

namespace {

constexpr size_t kMaxStringLength = size_t(1) << 29;

// ---- UTF-8 ------------------------------------------------------------------

size_t sequenceLength(unsigned char lead) {
    if (lead < 0x80) return 1;
    if ((lead >> 5) == 0x6) return 2;
    if ((lead >> 4) == 0xE) return 3;
    if ((lead >> 3) == 0x1E) return 4;
    return 1;  // stray continuation byte
}

bool isContinuation(unsigned char byte) { return (byte & 0xC0) == 0x80; }

// The code point that starts at text[i]; `length` receives the bytes it uses
uint32_t decodeAt(const std::string& text, size_t i, size_t& length) {
    const auto byte = [&](size_t k) { return static_cast<unsigned char>(text[k]); };
    length = std::min(sequenceLength(byte(i)), text.size() - i);
    if (length == 1) return byte(i);
    uint32_t code = byte(i) & (0x7F >> length);
    for (size_t k = 1; k < length; ++k) code = (code << 6) | (byte(i + k) & 0x3F);
    return code;
}

void appendCodePoint(std::string& out, uint32_t code) {
    if (code < 0x80) {
        out += static_cast<char>(code);
    } else if (code < 0x800) {
        out += static_cast<char>(0xC0 | (code >> 6));
        out += static_cast<char>(0x80 | (code & 0x3F));
    } else if (code < 0x10000) {
        out += static_cast<char>(0xE0 | (code >> 12));
        out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (code & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (code >> 18));
        out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (code & 0x3F));
    }
}

// Bytes from `i` to the start of the next code point
size_t stepOver(const std::string& text, size_t i) {
    size_t length;
    decodeAt(text, i, length);
    return length;
}

// ---- case mapping -----------------------------------------------------------

struct CaseMapping {
    uint32_t code;
    uint32_t mapped;
};

struct CaseExpansion {
    uint32_t code;
    uint32_t mapped[3];   // 0 ends the list
};

#include "builtins/string_case_data.inc"

template <typename Entry, size_t N>
const Entry* findCase(const Entry (&table)[N], uint32_t code) {
    const Entry* end = table + N;
    const Entry* entry = std::lower_bound(table, end, code, [](const Entry& e, uint32_t c) { return e.code < c; });
    return entry != end && entry->code == code ? entry : nullptr;
}

bool hasProperty(const std::vector<Regex::CharRange>& ranges, uint32_t code) {
    const auto at = std::lower_bound(ranges.begin(), ranges.end(), code,
                                     [](const Regex::CharRange& r, uint32_t c) { return r.hi < c; });
    return at != ranges.end() && at->lo <= code;
}

std::vector<Regex::CharRange> propertyRanges(const char* name) {
    std::vector<Regex::CharRange> ranges;
    Regex::Unicode::propertySet(name, "", ranges);
    return ranges;
}

// Final_Sigma (Unicode 3.13): the capital sigma at `i`, `length` bytes long,
// follows a cased letter and none comes after it, case-ignorable characters
// (marks, apostrophes) between them not counting
bool isFinalSigma(const std::string& text, size_t i, size_t length) {
    static const std::vector<Regex::CharRange> cased = propertyRanges("Cased");
    static const std::vector<Regex::CharRange> ignorable = propertyRanges("Case_Ignorable");
    bool preceded = false;
    for (size_t at = i; at > 0;) {
        do --at; while (at > 0 && isContinuation(static_cast<unsigned char>(text[at])));
        size_t bytes;
        const uint32_t code = decodeAt(text, at, bytes);
        if (hasProperty(ignorable, code)) continue;
        preceded = hasProperty(cased, code);
        break;
    }
    if (!preceded) return false;
    for (size_t at = i + length; at < text.size();) {
        size_t bytes;
        const uint32_t code = decodeAt(text, at, bytes);
        if (!hasProperty(ignorable, code)) return !hasProperty(cased, code);
        at += bytes;
    }
    return true;
}

// The languages whose letter i differs from the default mappings (SpecialCasing.txt)
bool hasDotlessI(const std::string& language) { return language == "tr" || language == "az"; }

constexpr uint32_t kDotAbove = 0x307;

// Whether the letter before byte `i` has a mark of the class 230 (above) on it:
// any (More_Above), or with `dot` a U+0307 before any other (Before_Dot)
bool hasMarkAbove(const std::string& text, size_t i, bool dot) {
    while (i < text.size()) {
        size_t length;
        const uint32_t code = decodeAt(text, i, length);
        const uint8_t combining = canonicalCombiningClass(code);
        if (combining == 230) return !dot || code == kDotAbove;
        if (combining == 0) return false;
        i += length;
    }
    return false;
}

// Lithuanian keeps the dot of i and j under other marks: a small letter shows
// it as U+0307, a capital has none. False when `code` has no such rule.
// `softDot`: the last letter was a small one with a dot, and no mark of the
// class 230 has followed it.
bool mapLithuanian(std::string& out, const std::string& text, size_t next, uint32_t code, bool upper, bool softDot) {
    if (upper) return code == kDotAbove && softDot;
    uint32_t letter = 0, mark = 0;
    switch (code) {
        case 'I': case 'J': case 0x12E:
            if (!hasMarkAbove(text, next, false)) return false;
            letter = code == 0x12E ? 0x12F : code + 32;
            break;
        case 0xCC: letter = 'i'; mark = 0x300; break;
        case 0xCD: letter = 'i'; mark = 0x301; break;
        case 0x128: letter = 'i'; mark = 0x303; break;
        default: return false;
    }
    appendCodePoint(out, letter);
    appendCodePoint(out, kDotAbove);
    if (mark) appendCodePoint(out, mark);
    return true;
}

// toLowercase and toUppercase of the Unicode Default Case Conversion
// (ECMA-262 22.1.3.28), tailored to `language` for the toLocale... methods
std::string mapCase(const std::string& text, bool upper, const std::string& language = std::string()) {
    const bool turkic = hasDotlessI(language);
    const bool lithuanian = language == "lt";
    bool dropDot = false;   // the I before was one with a U+0307, which goes
    bool softDot = false;   // see mapLithuanian
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        const auto lead = static_cast<unsigned char>(text[i]);
        if (lead < 0x80 && !turkic && !lithuanian) {
            const bool changes = upper ? (lead >= 'a' && lead <= 'z') : (lead >= 'A' && lead <= 'Z');
            out += static_cast<char>(changes ? lead ^ 0x20 : lead);
            ++i;
            continue;
        }
        size_t length;
        const uint32_t code = decodeAt(text, i, length);
        if (lithuanian) {
            if (mapLithuanian(out, text, i + length, code, upper, softDot)) {
                softDot = false;
                i += length;
                continue;
            }
            static const std::vector<Regex::CharRange> softDotted = propertyRanges("Soft_Dotted");
            const uint8_t combining = canonicalCombiningClass(code);
            if (combining == 0) softDot = hasProperty(softDotted, code);
            else if (combining == 230) softDot = false;
        }
        if (turkic && upper && code == 'i') {
            appendCodePoint(out, 0x130);
        } else if (turkic && !upper && code == 0x130) {
            out += 'i';
        } else if (turkic && !upper && code == 'I') {
            // I with a combining dot above is the capital of i
            dropDot = hasMarkAbove(text, i + 1, true);
            appendCodePoint(out, dropDot ? uint32_t('i') : 0x131);
        } else if (dropDot && code == kDotAbove) {
            dropDot = false;
        } else if (!upper && code == 0x3A3) {
            appendCodePoint(out, isFinalSigma(text, i, length) ? 0x3C2 : 0x3C3);
        } else if (const CaseExpansion* several = upper ? findCase(kUpperCaseExpansions, code)
                                                        : findCase(kLowerCaseExpansions, code)) {
            for (uint32_t mapped : several->mapped) {
                if (mapped) appendCodePoint(out, mapped);
            }
        } else {
            const CaseMapping* one = upper ? findCase(kUpperCase, code) : findCase(kLowerCase, code);
            appendCodePoint(out, one ? one->mapped : code);
        }
        i += length;
    }
    return out;
}

// ---- argument conversion ----------------------------------------------------

// ToString: strings and wrappers directly, other objects through valueOf/toString
std::string toText(const Value& value) {
    if (value.isString()) return value.asString()->value();
    // ToString (ECMA-262 7.1.17): an object through ToPrimitive (its own
    // toString may be replaced, also on a String wrapper); a Symbol throws
    Value primitive = value;
    if (value.isObject() && !value.isBigInt()) {
        if (VM* vm = VM::current()) {
            primitive = vm->toPrimitiveValue(value, true);
        } else if (auto* wrapper = dynamic_cast<String*>(value.asObject())) {
            return wrapper->value();
        }
    }
    if (primitive.isSymbol()) throw JSError("TypeError", "Cannot convert a Symbol value to a string");
    return primitive.toString();
}

std::string thisString(const FunctionCallInfo& info, const char* method) {
    const Value self = info.thisValue();
    if (self.isNull() || self.isUndefined()) {
        throw JSError("TypeError", std::string("String.prototype.") + method + " called on null or undefined");
    }
    return toText(self);
}

// The `this` string of a String.prototype method as a String object, so that
// its cached ASCII flag and UTF-16 form are reused across calls (a loop of
// s.charCodeAt(i) over non-ASCII text converts s once, not per call)
class ThisText {
public:
    ThisText(const FunctionCallInfo& info, const char* method) {
        const Value self = info.thisValue();
        if (self.isNull() || self.isUndefined()) {
            throw JSError("TypeError", std::string("String.prototype.") + method + " called on null or undefined");
        }
        if (self.isString()) {
            str_ = static_cast<String*>(self.asObject());
        } else if (self.isObject() && dynamic_cast<String*>(self.asObject())) {
            str_ = static_cast<String*>(self.asObject());
        } else {
            owned_ = std::make_unique<String>(toText(self));
            str_ = owned_.get();
        }
    }
    const String* operator->() const { return str_; }
    const String& operator*() const { return *str_; }
    const std::string& bytes() const { return str_->value(); }
    size_t length() const { return str_->length(); }

    // Index of `needle` at or after code unit `from`, npos when absent
    size_t find(const std::string& needle, size_t from) const {
        if (from > length()) return std::string::npos;
        if (str_->isAscii()) {
            if (!Utf16::isAscii(needle)) return std::string::npos;
            return bytes().find(needle, from);
        }
        return str_->utf16().find(Utf16::toUtf16(needle), from);
    }
    // Last index of `needle` at or before code unit `from`
    size_t rfind(const std::string& needle, size_t from) const {
        if (str_->isAscii()) {
            if (!Utf16::isAscii(needle)) return std::string::npos;
            return bytes().rfind(needle, from);
        }
        return str_->utf16().rfind(Utf16::toUtf16(needle), from);
    }
    // Code units of `needle` in the same unit space as this text
    size_t unitLength(const std::string& needle) const { return Utf16::length(needle); }

private:
    const String* str_ = nullptr;
    std::unique_ptr<String> owned_;
};

// ToIntegerOrInfinity
double integerOf(const Value& value) {
    double d = value.toNumber();
    return std::isnan(d) ? 0 : std::trunc(d);
}

// A position argument clamped into [0, length]
size_t clampPosition(const Value& value, size_t length, size_t fallback) {
    if (value.isUndefined()) return fallback;
    double d = integerOf(value);
    if (d < 0) return 0;
    return d > static_cast<double>(length) ? length : static_cast<size_t>(d);
}

// A slice-style index: negative counts from the end
size_t relativePosition(const Value& value, size_t length, size_t fallback) {
    if (value.isUndefined()) return fallback;
    double d = integerOf(value);
    if (d < 0) d = std::max(0.0, static_cast<double>(length) + d);
    return d > static_cast<double>(length) ? length : static_cast<size_t>(d);
}

// Code units [from, to) as a string value; the receiver itself when they are all of it
Value partOf(const Value& self, const String& text, size_t from, size_t to) {
    if (from >= to) return makeString("");
    if (from == 0 && to == text.length() && self.isString()) return self;
    return Value::string(text.substring(from, to));
}

RegExpObject* asRegExp(const Value& value) {
    return value.isObject() ? dynamic_cast<RegExpObject*>(value.asObject()) : nullptr;
}

std::string substringOf(const std::string& text, size_t from, size_t to) {
    return from < to ? text.substr(from, to - from) : std::string();
}

// ---- the regular expression protocol ----------------------------------------
//
// match, matchAll, replace, replaceAll, search and split hand the work to the
// argument's Symbol.match (...) method when it is an object that has one
// (ECMA-262 22.1.3); RegExp.prototype has them all (regexp.cpp).

bool isObjectValue(const Value& value) { return value.isObject() && !value.isBigInt(); }
bool isFunction(const Value& value) { return value.isObject() && value.asObject()->isCallable(); }

VM& runningVM(const char* method) {
    VM* vm = VM::current();
    if (!vm) throw JSError("TypeError", std::string(method) + " called outside a running script");
    return *vm;
}

// The `this` of a method, which may not be null or undefined
Value coercibleThis(const FunctionCallInfo& info, const char* method) {
    const Value self = info.thisValue();
    if (self.isNull() || self.isUndefined()) {
        throw JSError("TypeError", std::string("String.prototype.") + method + " called on null or undefined");
    }
    return self;
}

const std::string& textOfValue(const Value& string) { return string.asString()->value(); }

// ToString, as a string value
Value toStringValue(const Value& value) {
    if (value.isString()) return value;
    Value primitive = value;
    if (isObjectValue(value)) {
        if (VM* vm = VM::current()) primitive = vm->toPrimitiveValue(value, true);
    }
    if (primitive.isString()) return primitive;
    if (primitive.isSymbol()) throw JSError("TypeError", "Cannot convert a Symbol value to a string");
    return makeString(toText(primitive));
}

// GetMethod(value, @@symbol): null when the property is undefined or null
Runtime::Function* protocolMethod(VM& vm, const Value& value, uint32_t symbol) {
    const Value method = vm.getMember(value, Runtime::symbolPropertyKey(symbol));
    if (method.isNullOrUndefined()) return nullptr;
    if (!isFunction(method)) throw JSError("TypeError", "The Symbol method of the argument is not a function");
    return static_cast<Runtime::Function*>(method.asObject());
}

// Invoke(regexp, @@symbol, args)
Value invokeProtocol(VM& vm, const Value& regexp, uint32_t symbol, const std::vector<Value>& args) {
    const Value method = vm.getMember(regexp, Runtime::symbolPropertyKey(symbol));
    if (!isFunction(method)) throw JSError("TypeError", "The regular expression has no such Symbol method");
    return vm.executeCallback(static_cast<Runtime::Function*>(method.asObject()), regexp, args);
}

// matchAll and replaceAll refuse a regular expression without the g flag
void requireGlobalFlag(VM& vm, const Value& regexp, const char* method) {
    if (!RegExpBuiltin::isRegExp(vm, regexp)) return;
    const Value flags = vm.getMember(regexp, "flags");
    if (flags.isNullOrUndefined()) {
        throw JSError("TypeError", std::string("String.prototype.") + method + ": the flags of the argument are missing");
    }
    if (textOfValue(toStringValue(flags)).find('g') == std::string::npos) {
        throw JSError("TypeError", std::string("String.prototype.") + method + " called with a non-global RegExp argument");
    }
}

// Code units [from, to) of `text`
std::string unitsOf(const String* text, size_t from, size_t to) {
    if (from >= to) return std::string();
    return text->isAscii() ? text->value().substr(from, to - from) : text->substringUnits(from, to);
}

// out += piece; a lone lead surrogate and the trail that follows it become one character
void appendJoining(std::string& out, const std::string& piece) {
    if (Utf16::needsSurrogateJoin(out, piece)) out = Utf16::joinSurrogates(out, piece);
    else out += piece;
}

// GetSubstitution for a match without captures: $$, $&, $` and $'.
// `position` and `matchLength` are in code units
std::string expandReplacement(const std::string& pattern, const String* text, size_t position,
                              const std::string& matched, size_t matchLength) {
    std::string out;
    const size_t length = text->length();
    for (size_t i = 0; i < pattern.size(); ++i) {
        if (pattern[i] != '$' || i + 1 >= pattern.size()) {
            out += pattern[i];
            continue;
        }
        const char next = pattern[i + 1];
        if (next == '$') { out += '$'; ++i; }
        else if (next == '&') { appendJoining(out, matched); ++i; }
        else if (next == '`') { appendJoining(out, unitsOf(text, 0, position)); ++i; }
        else if (next == '\'') { appendJoining(out, unitsOf(text, std::min(length, position + matchLength), length)); ++i; }
        else out += '$';
    }
    return out;
}

// ---- the methods ------------------------------------------------------------

Value replaceImpl(const FunctionCallInfo& info, bool all) {
    const char* method = all ? "replaceAll" : "replace";
    const Value self = coercibleThis(info, method);
    VM& vm = runningVM(method);
    const Value search = info.argument(0);
    const Value replacer = info.argument(1);
    if (isObjectValue(search)) {
        if (all) requireGlobalFlag(vm, search, method);
        if (Runtime::Function* replace = protocolMethod(vm, search, Runtime::WellKnownSymbols::Replace)) {
            return vm.executeCallback(replace, search, {self, replacer});
        }
    }

    const Value input = toStringValue(self);
    const String* text = input.asString();
    const std::string needle = textOfValue(toStringValue(search));
    const bool functional = isFunction(replacer);
    const std::string templateText = functional ? std::string() : textOfValue(toStringValue(replacer));
    const size_t length = text->length();
    const size_t needleLength = Utf16::length(needle);

    // Index in code units of the needle at or after `from`
    const bool ascii = text->isAscii();
    const std::u16string needleUnits = ascii ? std::u16string() : Utf16::toUtf16(needle);
    const auto find = [&](size_t from) -> size_t {
        if (from > length) return std::string::npos;
        if (!ascii) return text->utf16().find(needleUnits, from);
        return Utf16::isAscii(needle) ? text->value().find(needle, from) : std::string::npos;
    };

    std::string out;
    size_t last = 0;
    bool found = false;
    for (size_t position = find(0); position != std::string::npos;
         position = find(position + std::max<size_t>(1, needleLength))) {
        found = true;
        std::string replacement;
        if (functional) {
            const Value replaced = vm.executeCallback(static_cast<Runtime::Function*>(replacer.asObject()), Value::undefined(),
                                                      {makeString(needle), Value::number(static_cast<double>(position)), input});
            replacement = textOfValue(toStringValue(replaced));
        } else {
            replacement = expandReplacement(templateText, text, position, needle, needleLength);
        }
        appendJoining(out, unitsOf(text, last, position));
        appendJoining(out, replacement);
        last = position + needleLength;
        if (!all) break;
    }
    if (!found) return input;
    appendJoining(out, unitsOf(text, last, length));
    return makeString(out);
}

Value splitImpl(const FunctionCallInfo& info) {
    const Value self = coercibleThis(info, "split");
    const Value separator = info.argument(0);
    if (isObjectValue(separator)) {
        VM& vm = runningVM("split");
        if (Runtime::Function* split = protocolMethod(vm, separator, Runtime::WellKnownSymbols::Split)) {
            return vm.executeCallback(split, separator, {self, info.argument(1)});
        }
    }

    const std::string text = textOfValue(toStringValue(self));
    double limitValue = 4294967295.0;
    if (!info.argument(1).isUndefined()) {
        const double number = integerOf(info.argument(1));
        limitValue = std::isfinite(number) ? std::fmod(number, 4294967296.0) : 0;
        if (limitValue < 0) limitValue += 4294967296.0;
    }
    const size_t limit = static_cast<size_t>(limitValue);
    const std::string needle = textOfValue(toStringValue(separator));

    std::vector<Value> parts;
    if (limit == 0) return Value::object(Runtime::collectable(new Array(std::move(parts))));
    if (separator.isUndefined()) {
        parts.push_back(makeString(text));
        return Value::object(Runtime::collectable(new Array(std::move(parts))));
    }

    if (needle.empty()) {
        // One part per UTF-16 code unit (a pair splits into two lone halves)
        for (size_t i = 0; i < text.size() && parts.size() < limit;) {
            size_t length;
            const uint32_t code = Utf16::decodeAt(text.data(), text.size(), i, length);
            if (code > 0xFFFF) {
                std::string half;
                Utf16::appendWtf8(half, 0xD800 + ((code - 0x10000) >> 10));
                parts.push_back(makeString(half));
                if (parts.size() == limit) break;
                half.clear();
                Utf16::appendWtf8(half, 0xDC00 + ((code - 0x10000) & 0x3FF));
                parts.push_back(makeString(half));
            } else {
                parts.push_back(makeString(text.substr(i, length)));
            }
            i += length;
        }
        return Value::object(Runtime::collectable(new Array(std::move(parts))));
    }
    size_t position = 0;
    while (parts.size() < limit) {
        const size_t found = text.find(needle, position);
        if (found == std::string::npos) {
            parts.push_back(makeString(text.substr(position)));
            break;
        }
        parts.push_back(makeString(text.substr(position, found - position)));
        position = found + needle.size();
    }
    return Value::object(Runtime::collectable(new Array(std::move(parts))));
}

// match, matchAll and search: the argument's own method, or that of the
// RegExp made from the argument (with `flags`)
Value delegateToRegExp(const FunctionCallInfo& info, const char* method, uint32_t symbol, const char* flags) {
    const Value self = coercibleThis(info, method);
    VM& vm = runningVM(method);
    const Value regexp = info.argument(0);
    if (isObjectValue(regexp)) {
        if (symbol == Runtime::WellKnownSymbols::MatchAll) requireGlobalFlag(vm, regexp, method);
        if (Runtime::Function* own = protocolMethod(vm, regexp, symbol)) return vm.executeCallback(own, regexp, {self});
    }
    const Value input = toStringValue(self);
    const Value created = RegExpBuiltin::create(vm, regexp, flags ? makeString(flags) : Value::undefined());
    return invokeProtocol(vm, created, symbol, {input});
}

Value matchImpl(const FunctionCallInfo& info) {
    return delegateToRegExp(info, "match", Runtime::WellKnownSymbols::Match, nullptr);
}

Value matchAllImpl(const FunctionCallInfo& info) {
    return delegateToRegExp(info, "matchAll", Runtime::WellKnownSymbols::MatchAll, "g");
}

Value searchImpl(const FunctionCallInfo& info) {
    return delegateToRegExp(info, "search", Runtime::WellKnownSymbols::Search, nullptr);
}

// IsRegExp (ECMA-262 7.2.8): the Symbol.match property decides when it is set
bool isRegExpArgument(const Value& value) {
    if (!isObjectValue(value)) return false;
    if (VM* vm = VM::current()) {
        const Value matcher = vm->getMember(value, Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::Match));
        if (!matcher.isUndefined()) return matcher.toBoolean();
    }
    return asRegExp(value) != nullptr;
}

[[noreturn]] void regExpNotAllowed(const char* method) {
    throw JSError("TypeError", std::string("First argument to String.prototype.") + method +
                               " must not be a regular expression");
}

Value padImpl(const FunctionCallInfo& info, bool atStart) {
    ThisText self(info, atStart ? "padStart" : "padEnd");
    const std::string& text = self.bytes();
    const double target = std::max(0.0, integerOf(info.argument(0)));
    const std::string filler = info.argument(1).isUndefined() ? " " : toText(info.argument(1));
    if (target <= static_cast<double>(self.length()) || filler.empty()) return makeString(text);
    if (target > static_cast<double>(kMaxStringLength)) throw JSError("RangeError", "Invalid string length");

    // Padding is counted in UTF-16 code units; a filler cut mid-pair keeps the lead half
    const size_t padding = static_cast<size_t>(target) - self.length();
    std::string fill;
    if (Utf16::isAscii(filler)) {
        fill.reserve(padding);
        while (fill.size() < padding) fill += filler;
        fill.resize(padding);
    } else {
        const std::u16string unit = Utf16::toUtf16(filler);
        std::u16string units;
        while (units.size() < padding) units += unit;
        units.resize(padding);
        fill = Utf16::fromUtf16(units);
    }
    return makeString(atStart ? fill + text : text + fill);
}

Value trimImpl(const FunctionCallInfo& info, bool start, bool end, const char* method) {
    const std::string text = thisString(info, method);
    const auto* data = reinterpret_cast<const unsigned char*>(text.data());
    size_t from = 0;
    if (start) {
        while (from < text.size()) {
            const size_t length = Runtime::NumberConversion::whitespaceLength(data + from, text.size() - from);
            if (length == 0) break;
            from += length;
        }
    }
    size_t to = text.size();
    if (end) {
        size_t lastNonSpace = from;
        for (size_t i = from; i < text.size();) {
            const size_t length = Runtime::NumberConversion::whitespaceLength(data + i, text.size() - i);
            if (length) { i += length; } else { ++i; lastNonSpace = i; }
        }
        to = lastNonSpace;
    }
    return makeString(substringOf(text, from, to));
}

// The code unit at a UTF-16 index as a one-unit string, "" out of range
std::string characterAt(const String& text, double index) {
    if (!(index >= 0) || index >= static_cast<double>(text.length())) return "";
    const size_t i = static_cast<size_t>(index);
    return text.substringUnits(i, i + 1);
}

// CreateHTML (ECMA-262 B.2.2.2.1): the receiver in a tag, with the first
// argument as its attribute when there is one
Value createHtml(const FunctionCallInfo& info, const char* method, const std::string& tag, const std::string& attribute) {
    const std::string text = thisString(info, method);
    std::string out = "<" + tag;
    if (!attribute.empty()) {
        out += " " + attribute + "=\"";
        for (char c : toText(info.argument(0))) {
            if (c == '"') out += "&quot;";
            else out += c;
        }
        out += "\"";
    }
    return makeString(out + ">" + text + "</" + tag + ">");
}

// The language of the toLocale... case methods: the first locale asked for
std::string caseLanguage(const FunctionCallInfo& info) {
    const Value locales = info.argument(0);
    return locales.isUndefined() ? std::string() : requestedLanguage(locales);
}

} // namespace

Runtime::Object* StringBuiltin::createStringPrototype(Runtime::Context*) {
    auto* prototype = new Runtime::Object();

    // thisStringValue (22.1.3): a string, or a String wrapper object
    for (const char* name : {"toString", "valueOf"}) {
        defineMethod(prototype, name, [name](const FunctionCallInfo& info) -> Value {
            const Value self = info.thisValue();
            if (self.isString()) return self;
            if (self.isObject()) {
                if (auto* wrapper = dynamic_cast<String*>(self.asObject())) return makeString(wrapper->value());
            }
            throw JSError("TypeError", std::string("String.prototype.") + name + " requires that 'this' be a String");
        }, 0);
    }

    defineMethod(prototype, "charAt", [](const FunctionCallInfo& info) -> Value {
        ThisText text(info, "charAt");
        return makeString(characterAt(*text, integerOf(info.argument(0))));
    }, 1);

    defineMethod(prototype, "at", [](const FunctionCallInfo& info) -> Value {
        ThisText text(info, "at");
        double index = integerOf(info.argument(0));
        if (index < 0) index += static_cast<double>(text.length());
        if (!(index >= 0) || index >= static_cast<double>(text.length())) return Value::undefined();
        return makeString(characterAt(*text, index));
    }, 1);

    defineMethod(prototype, "charCodeAt", [](const FunctionCallInfo& info) -> Value {
        ThisText text(info, "charCodeAt");
        const double index = integerOf(info.argument(0));
        if (!(index >= 0) || index >= static_cast<double>(text.length())) return Value::number(std::nan(""));
        return Value::number(text->codeUnitAt(static_cast<size_t>(index)));
    }, 1);

    defineMethod(prototype, "codePointAt", [](const FunctionCallInfo& info) -> Value {
        ThisText text(info, "codePointAt");
        const double index = integerOf(info.argument(0));
        if (!(index >= 0) || index >= static_cast<double>(text.length())) return Value::undefined();
        const size_t i = static_cast<size_t>(index);
        const uint32_t unit = text->codeUnitAt(i);
        if (Utf16::isLeadSurrogate(unit) && i + 1 < text.length()) {
            const uint32_t trail = text->codeUnitAt(i + 1);
            if (Utf16::isTrailSurrogate(trail)) {
                return Value::number(0x10000 + ((unit - 0xD800) << 10) + (trail - 0xDC00));
            }
        }
        return Value::number(unit);
    }, 1);

    defineMethod(prototype, "concat", [](const FunctionCallInfo& info) -> Value {
        std::string result = thisString(info, "concat");
        for (size_t i = 0; i < info.argumentCount(); i++) result += toText(info.argument(i));
        return makeString(result);
    }, 1);

    defineMethod(prototype, "includes", [](const FunctionCallInfo& info) -> Value {
        ThisText text(info, "includes");
        if (isRegExpArgument(info.argument(0))) regExpNotAllowed("includes");
        const std::string needle = toText(info.argument(0));
        return Value::boolean(text.find(needle, clampPosition(info.argument(1), text.length(), 0)) != std::string::npos);
    }, 1);

    defineMethod(prototype, "indexOf", [](const FunctionCallInfo& info) -> Value {
        ThisText text(info, "indexOf");
        const std::string needle = toText(info.argument(0));
        const size_t found = text.find(needle, clampPosition(info.argument(1), text.length(), 0));
        return Value::number(found == std::string::npos ? -1 : static_cast<double>(found));
    }, 1);

    defineMethod(prototype, "lastIndexOf", [](const FunctionCallInfo& info) -> Value {
        ThisText text(info, "lastIndexOf");
        const std::string needle = toText(info.argument(0));
        const double requested = info.argument(1).toNumber();
        const size_t from = std::isnan(requested) ? text.length() : clampPosition(Value::number(requested), text.length(), text.length());
        const size_t found = text.rfind(needle, from);
        return Value::number(found == std::string::npos ? -1 : static_cast<double>(found));
    }, 1);

    defineMethod(prototype, "startsWith", [](const FunctionCallInfo& info) -> Value {
        ThisText text(info, "startsWith");
        if (isRegExpArgument(info.argument(0))) regExpNotAllowed("startsWith");
        const std::string needle = toText(info.argument(0));
        const size_t from = clampPosition(info.argument(1), text.length(), 0);
        const size_t units = text.unitLength(needle);
        if (from + units > text.length()) return Value::boolean(false);
        return Value::boolean(text->substringUnits(from, from + units) == needle);
    }, 1);

    defineMethod(prototype, "endsWith", [](const FunctionCallInfo& info) -> Value {
        ThisText text(info, "endsWith");
        if (isRegExpArgument(info.argument(0))) regExpNotAllowed("endsWith");
        const std::string needle = toText(info.argument(0));
        const size_t end = clampPosition(info.argument(1), text.length(), text.length());
        const size_t units = text.unitLength(needle);
        if (units > end) return Value::boolean(false);
        return Value::boolean(text->substringUnits(end - units, end) == needle);
    }, 1);

    defineMethod(prototype, "slice", [](const FunctionCallInfo& info) -> Value {
        ThisText text(info, "slice");
        const size_t from = relativePosition(info.argument(0), text.length(), 0);
        const size_t to = relativePosition(info.argument(1), text.length(), text.length());
        return partOf(info.thisValue(), *text, from, to);
    }, 2);

    defineMethod(prototype, "substring", [](const FunctionCallInfo& info) -> Value {
        ThisText text(info, "substring");
        size_t from = clampPosition(info.argument(0), text.length(), 0);
        size_t to = clampPosition(info.argument(1), text.length(), text.length());
        if (from > to) std::swap(from, to);
        return partOf(info.thisValue(), *text, from, to);
    }, 2);

    defineMethod(prototype, "substr", [](const FunctionCallInfo& info) -> Value {
        ThisText text(info, "substr");
        const size_t from = relativePosition(info.argument(0), text.length(), 0);
        const double length = info.argument(1).isUndefined() ? static_cast<double>(text.length())
                                                             : std::max(0.0, integerOf(info.argument(1)));
        const size_t to = static_cast<size_t>(std::min(static_cast<double>(text.length()), static_cast<double>(from) + length));
        return partOf(info.thisValue(), *text, from, to);
    }, 2);

    defineMethod(prototype, "normalize", [](const FunctionCallInfo& info) -> Value {
        ThisText text(info, "normalize");
        const Value argument = info.argument(0);
        NormalizationForm form = NormalizationForm::NFC;
        if (!argument.isUndefined()) {
            const std::string name = toText(argument);
            if (name == "NFD") form = NormalizationForm::NFD;
            else if (name == "NFKC") form = NormalizationForm::NFKC;
            else if (name == "NFKD") form = NormalizationForm::NFKD;
            else if (name != "NFC") {
                throw JSError("RangeError", "The normalization form should be one of NFC, NFD, NFKC, NFKD.");
            }
        }
        if (text->isAscii()) return makeString(text.bytes());
        return makeString(normalizeText(text.bytes(), form));
    }, 0);

    defineMethod(prototype, "isWellFormed", [](const FunctionCallInfo& info) -> Value {
        ThisText text(info, "isWellFormed");
        if (text->isAscii()) return Value::boolean(true);
        const std::u16string& units = text->utf16();
        for (size_t i = 0; i < units.size(); ++i) {
            if (Utf16::isLeadSurrogate(units[i]) && i + 1 < units.size() && Utf16::isTrailSurrogate(units[i + 1])) { ++i; continue; }
            if (Utf16::isLeadSurrogate(units[i]) || Utf16::isTrailSurrogate(units[i])) return Value::boolean(false);
        }
        return Value::boolean(true);
    }, 0);

    // 22.1.3.31: each lone surrogate becomes U+FFFD
    defineMethod(prototype, "toWellFormed", [](const FunctionCallInfo& info) -> Value {
        ThisText text(info, "toWellFormed");
        if (text->isAscii()) return makeString(text.bytes());
        const std::u16string& units = text->utf16();
        std::string out;
        out.reserve(text.bytes().size());
        for (size_t i = 0; i < units.size(); ++i) {
            uint32_t code = units[i];
            if (Utf16::isLeadSurrogate(code) && i + 1 < units.size() && Utf16::isTrailSurrogate(units[i + 1])) {
                code = 0x10000 + ((code - 0xD800) << 10) + (units[i + 1] - 0xDC00);
                ++i;
            } else if (Utf16::isLeadSurrogate(code) || Utf16::isTrailSurrogate(code)) {
                code = 0xFFFD;
            }
            appendCodePoint(out, code);
        }
        return makeString(out);
    }, 0);

    defineMethod(prototype, "toLowerCase", [](const FunctionCallInfo& info) -> Value {
        return makeString(mapCase(thisString(info, "toLowerCase"), false));
    }, 0);
    defineMethod(prototype, "toUpperCase", [](const FunctionCallInfo& info) -> Value {
        return makeString(mapCase(thisString(info, "toUpperCase"), true));
    }, 0);
    defineMethod(prototype, "toLocaleLowerCase", [](const FunctionCallInfo& info) -> Value {
        const std::string text = thisString(info, "toLocaleLowerCase");
        return makeString(mapCase(text, false, caseLanguage(info)));
    }, 0);
    defineMethod(prototype, "toLocaleUpperCase", [](const FunctionCallInfo& info) -> Value {
        const std::string text = thisString(info, "toLocaleUpperCase");
        return makeString(mapCase(text, true, caseLanguage(info)));
    }, 0);

    defineMethod(prototype, "trim", [](const FunctionCallInfo& info) -> Value {
        return trimImpl(info, true, true, "trim");
    }, 0);
    Runtime::Function* trimStart = defineMethod(prototype, "trimStart", [](const FunctionCallInfo& info) -> Value {
        return trimImpl(info, true, false, "trimStart");
    }, 0);
    Runtime::Function* trimEnd = defineMethod(prototype, "trimEnd", [](const FunctionCallInfo& info) -> Value {
        return trimImpl(info, false, true, "trimEnd");
    }, 0);
    defineHidden(prototype, "trimLeft", Value::object(trimStart));
    defineHidden(prototype, "trimRight", Value::object(trimEnd));

    defineMethod(prototype, "padStart", [](const FunctionCallInfo& info) -> Value { return padImpl(info, true); }, 1);
    defineMethod(prototype, "padEnd", [](const FunctionCallInfo& info) -> Value { return padImpl(info, false); }, 1);

    defineMethod(prototype, "repeat", [](const FunctionCallInfo& info) -> Value {
        const std::string text = thisString(info, "repeat");
        const double count = integerOf(info.argument(0));
        if (count < 0 || std::isinf(count)) {
            throw JSError("RangeError", "Invalid count value: " + info.argument(0).toString());
        }
        if (count * static_cast<double>(text.size()) > static_cast<double>(kMaxStringLength)) {
            throw JSError("RangeError", "Invalid string length");
        }
        std::string result;
        result.reserve(text.size() * static_cast<size_t>(count));
        for (size_t i = 0; i < static_cast<size_t>(count); i++) result += text;
        return makeString(result);
    }, 1);

    defineMethod(prototype, "split", splitImpl, 2);
    defineMethod(prototype, "replace", [](const FunctionCallInfo& info) -> Value { return replaceImpl(info, false); }, 2);
    defineMethod(prototype, "replaceAll", [](const FunctionCallInfo& info) -> Value { return replaceImpl(info, true); }, 2);
    defineMethod(prototype, "match", matchImpl, 1);
    defineMethod(prototype, "matchAll", matchAllImpl, 1);
    defineMethod(prototype, "search", searchImpl, 1);

    defineMethod(prototype, "localeCompare", [](const FunctionCallInfo& info) -> Value {
        const std::string text = thisString(info, "localeCompare");
        const std::string other = toText(info.argument(0));
        const int order = compareStringsInLocale(text, other, info.argument(1), info.argument(2));
        return Value::number(order < 0 ? -1 : order > 0 ? 1 : 0);
    }, 1);

    // B.2.2.2-B.2.2.14
    static constexpr struct { const char* method; const char* tag; const char* attribute; } kHtmlMethods[] = {
        {"anchor", "a", "name"}, {"big", "big", ""}, {"blink", "blink", ""}, {"bold", "b", ""},
        {"fixed", "tt", ""}, {"fontcolor", "font", "color"}, {"fontsize", "font", "size"}, {"italics", "i", ""},
        {"link", "a", "href"}, {"small", "small", ""}, {"strike", "strike", ""}, {"sub", "sub", ""}, {"sup", "sup", ""},
    };
    for (const auto& html : kHtmlMethods) {
        defineMethod(prototype, html.method, [html](const FunctionCallInfo& info) -> Value {
            return createHtml(info, html.method, html.tag, html.attribute);
        }, *html.attribute ? 1 : 0);
    }

    // for-of and spread read strings natively; this serves explicit str[Symbol.iterator]()
    defineMethod(prototype, Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::Iterator),
                 [](const FunctionCallInfo& info) -> Value {
        const std::string text = thisString(info, "[Symbol.iterator]");
        std::vector<Value> characters;
        for (size_t i = 0; i < text.size();) {
            const size_t length = stepOver(text, i);
            characters.push_back(makeString(text.substr(i, length)));
            i += length;
        }
        return IteratorBuiltin::makeListIterator(std::move(characters), ListIteratorKind::String);
    }, 0);

    return prototype;
}

void StringBuiltin::installStatics(Runtime::Function* constructor) {
    defineMethod(constructor, "fromCharCode", [](const FunctionCallInfo& info) -> Value {
        std::string out;
        const size_t count = info.argumentCount();
        for (size_t i = 0; i < count; i++) {
            const uint32_t unit = static_cast<uint32_t>(static_cast<int64_t>(std::fmod(integerOf(info.argument(i)), 65536.0)) & 0xFFFF);
            if (unit >= 0xD800 && unit <= 0xDBFF && i + 1 < count) {
                const uint32_t low = static_cast<uint32_t>(static_cast<int64_t>(std::fmod(integerOf(info.argument(i + 1)), 65536.0)) & 0xFFFF);
                if (low >= 0xDC00 && low <= 0xDFFF) {
                    appendCodePoint(out, 0x10000 + ((unit - 0xD800) << 10) + (low - 0xDC00));
                    ++i;
                    continue;
                }
            }
            // A lone surrogate keeps its 3-byte (WTF-8) form
            Utf16::appendWtf8(out, unit);
        }
        return makeString(out);
    }, 1);

    defineMethod(constructor, "fromCodePoint", [](const FunctionCallInfo& info) -> Value {
        std::string out;
        for (size_t i = 0; i < info.argumentCount(); i++) {
            const double code = info.argument(i).toNumber();
            if (!(code >= 0 && code <= 0x10FFFF) || code != std::floor(code)) {
                throw JSError("RangeError", "Invalid code point " + info.argument(i).toString());
            }
            const uint32_t point = static_cast<uint32_t>(code);
            Utf16::appendWtf8(out, point);
        }
        return makeString(out);
    }, 1);

    defineMethod(constructor, "raw", [](const FunctionCallInfo& info) -> Value {
        VM* vm = VM::current();
        // 22.1.2.4: ToObject on the template and on its `raw`, ToLength of the
        // length, and each piece read with [[Get]] (it may be a getter)
        if (!vm) throw JSError("TypeError", "String.raw called outside a running script");
        const Value strings = Runtime::Ops::toObject(info.argument(0));
        const Value raw = Runtime::Ops::toObject(vm->getMember(strings, "raw"));
        const double length = integerOf(vm->getMember(raw, "length"));
        std::string out;
        for (uint32_t i = 0; i < length && i < (1u << 24); i++) {
            out += toText(vm->getMember(raw, std::to_string(i)));
            if (i + 1 < length && i + 1 < info.argumentCount()) out += toText(info.argument(i + 1));
        }
        return makeString(out);
    }, 1);
}

} // namespace Zepra::Builtins
