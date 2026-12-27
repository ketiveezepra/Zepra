// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file uint8array_text.cpp
 * @brief Uint8Array to and from base64 and hex
 */

#include "builtins/uint8array_text.hpp"
#include "builtins/builtin_helpers.hpp"
#include "builtins/list_iterator.hpp"
#include "builtins/typed_array.hpp"
#include "runtime/execution/vm.hpp"

#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace Zepra::Builtins {

using Runtime::FunctionCallInfo;
using Runtime::JSError;
using Runtime::VM;

namespace {

constexpr size_t kNoLimit = std::numeric_limits<size_t>::max();

enum class LastChunk : uint8_t { Loose, Strict, StopBeforePartial };

/** What was decoded before the end or the first error */
struct Decoded {
    std::vector<uint8_t> bytes;
    size_t read = 0;
    const char* error = nullptr;   // the message of a SyntaxError
};

int base64Digit(char c, bool url) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == (url ? '-' : '+')) return 62;
    if (c == (url ? '_' : '/')) return 63;
    return -1;
}

size_t skipWhitespace(const std::string& text, size_t index) {
    while (index < text.size() && (text[index] == ' ' || text[index] == '\t' || text[index] == '\n' ||
                                   text[index] == '\f' || text[index] == '\r')) {
        ++index;
    }
    return index;
}

// FromBase64. `read` counts whole chunks, whose characters are all ASCII, so
// a byte offset is the code unit offset the script sees.
Decoded decodeBase64(const std::string& text, bool url, LastChunk lastChunk, size_t maxLength) {
    Decoded out;
    if (maxLength == 0) return out;
    auto fail = [&out](const char* message) {
        out.error = message;
        return out;
    };
    uint32_t chunk = 0;
    int digits = 0;
    // The two or three digits before the padding or the end
    auto finish = [&](bool refuseExtraBits) {
        const uint32_t bits = chunk << (6 * (4 - digits));
        if (refuseExtraBits && (bits & (digits == 2 ? 0xFFFF : 0xFF))) {
            out.error = "Base64 string has extra bits in its last chunk";
            return;
        }
        out.bytes.push_back(static_cast<uint8_t>(bits >> 16));
        if (digits == 3) out.bytes.push_back(static_cast<uint8_t>(bits >> 8));
        out.read = text.size();
    };

    size_t index = 0;
    for (;;) {
        index = skipWhitespace(text, index);
        if (index == text.size()) {
            if (digits == 0) {
                out.read = index;
            } else if (lastChunk == LastChunk::Strict || (lastChunk == LastChunk::Loose && digits == 1)) {
                return fail("Base64 string ends in an incomplete chunk");
            } else if (lastChunk == LastChunk::Loose) {
                finish(false);
            }
            return out;
        }
        const char c = text[index++];
        if (c == '=') {
            if (digits < 2) return fail("Base64 string has padding in the wrong place");
            index = skipWhitespace(text, index);
            if (digits == 2) {
                if (index == text.size()) {
                    if (lastChunk == LastChunk::StopBeforePartial) return out;
                    return fail("Base64 string has incomplete padding");
                }
                if (text[index] == '=') index = skipWhitespace(text, index + 1);
            }
            if (index < text.size()) return fail("Base64 string goes on after its padding");
            finish(lastChunk == LastChunk::Strict);
            return out;
        }
        const int digit = base64Digit(c, url);
        if (digit < 0) return fail("Base64 string has an invalid character");
        // A chunk that would not fit is left unread
        const size_t room = maxLength - out.bytes.size();
        if ((room == 1 && digits == 2) || (room == 2 && digits == 3)) return out;
        chunk = chunk << 6 | static_cast<uint32_t>(digit);
        if (++digits < 4) continue;
        out.bytes.push_back(static_cast<uint8_t>(chunk >> 16));
        out.bytes.push_back(static_cast<uint8_t>(chunk >> 8));
        out.bytes.push_back(static_cast<uint8_t>(chunk));
        chunk = 0;
        digits = 0;
        out.read = index;
        if (out.bytes.size() == maxLength) return out;
    }
}

int hexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// FromHex; `length` is the string's in code units
Decoded decodeHex(const std::string& text, size_t length, size_t maxLength) {
    Decoded out;
    if (length % 2 != 0) {
        out.error = "Hex string has an odd number of characters";
        return out;
    }
    while (out.read < text.size() && out.bytes.size() < maxLength) {
        const int high = hexDigit(text[out.read]);
        const int low = out.read + 1 < text.size() ? hexDigit(text[out.read + 1]) : -1;
        if (high < 0 || low < 0) {
            out.error = "Hex string has an invalid character";
            return out;
        }
        out.bytes.push_back(static_cast<uint8_t>(high << 4 | low));
        out.read += 2;
    }
    return out;
}

VM& runningVM() {
    VM* vm = VM::current();
    if (!vm) throw JSError("TypeError", "Uint8Array used outside a running script");
    return *vm;
}

// ValidateUint8Array
TypedArrayObject& thisUint8Array(const FunctionCallInfo& info, const char* method) {
    const Value self = info.thisValue();
    auto* array = self.isObject() ? dynamic_cast<TypedArrayObject*>(self.asObject()) : nullptr;
    if (!array || array->type() != TypedArrayType::Uint8) {
        throw JSError("TypeError", std::string("Uint8Array.prototype.") + method + " called on a value that is not a Uint8Array");
    }
    return *array;
}

// The array's bytes can be used: TypeError once its buffer is detached or too short
void requireInBounds(const TypedArrayObject& array, const char* method) {
    if (array.isOutOfBounds()) {
        throw JSError("TypeError", std::string("Uint8Array.prototype.") + method + ": the array's buffer is detached or too short");
    }
}

const Runtime::String& textArgument(const FunctionCallInfo& info) {
    if (!info.argument(0).isString()) throw JSError("TypeError", "The text to decode is not a string");
    return *info.argument(0).asString();
}

/** A string option, of the `allowed` ones (the first is the default): its index. Never coerced. */
size_t option(VM& vm, const Value& options, const char* name, std::initializer_list<const char*> allowed) {
    if (options.isUndefined()) return 0;
    if (!options.isObject() || options.isBigInt()) throw JSError("TypeError", "The options are not an object");
    const Value value = vm.getMember(options, name);
    if (value.isUndefined()) return 0;
    size_t index = 0;
    for (const char* text : allowed) {
        if (value.isString() && value.asString()->value() == text) return index;
        ++index;
    }
    throw JSError("TypeError", std::string("Invalid value for the option ") + name);
}

bool urlAlphabet(VM& vm, const Value& options) { return option(vm, options, "alphabet", {"base64", "base64url"}) == 1; }

Decoded decodeWithOptions(const FunctionCallInfo& info, const std::string& text, TypedArrayObject* into) {
    VM& vm = runningVM();
    const bool url = urlAlphabet(vm, info.argument(1));
    const auto lastChunk = static_cast<LastChunk>(
        option(vm, info.argument(1), "lastChunkHandling", {"loose", "strict", "stop-before-partial"}));
    // Reading the options ran script
    if (into) requireInBounds(*into, "setFromBase64");
    return decodeBase64(text, url, lastChunk, into ? into->length() : kNoLimit);
}

Value newArray(Runtime::Function* constructor, const Decoded& decoded) {
    if (decoded.error) throw JSError("SyntaxError", decoded.error);
    const Value array = runningVM().construct(constructor, {Value::number(static_cast<double>(decoded.bytes.size()))});
    if (!decoded.bytes.empty()) {
        std::memcpy(static_cast<TypedArrayObject*>(array.asObject())->data(), decoded.bytes.data(), decoded.bytes.size());
    }
    return array;
}

// SetUint8ArrayBytes: what came before an error is written too
Value writeInto(TypedArrayObject& array, const Decoded& decoded) {
    if (!decoded.bytes.empty()) std::memcpy(array.data(), decoded.bytes.data(), decoded.bytes.size());
    if (decoded.error) throw JSError("SyntaxError", decoded.error);
    auto* result = new Object();
    result->setPrototype(runningVM().intrinsic(VM::Intrinsic::Object));
    result->set("read", Value::number(static_cast<double>(decoded.read)));
    result->set("written", Value::number(static_cast<double>(decoded.bytes.size())));
    return Value::object(result);
}

Value toBase64(const FunctionCallInfo& info) {
    TypedArrayObject& array = thisUint8Array(info, "toBase64");
    VM& vm = runningVM();
    const Value options = info.argument(0);
    const bool url = urlAlphabet(vm, options);
    const bool pad = options.isUndefined() || !vm.getMember(options, "omitPadding").toBoolean();
    // Reading the options ran script
    requireInBounds(array, "toBase64");
    const char* const last = url ? "-_" : "+/";
    auto digit = [last](uint32_t value) {
        value &= 63;
        return static_cast<char>(value < 26 ? 'A' + value : value < 52 ? 'a' + value - 26
                                 : value < 62 ? '0' + value - 52 : last[value - 62]);
    };
    const uint8_t* bytes = array.data();
    const size_t length = array.length();
    std::string text;
    text.reserve((length + 2) / 3 * 4);
    for (size_t i = 0; i < length; i += 3) {
        const size_t left = length - i;
        const uint32_t bits = static_cast<uint32_t>(bytes[i]) << 16 |
                              (left > 1 ? static_cast<uint32_t>(bytes[i + 1]) << 8 : 0) | (left > 2 ? bytes[i + 2] : 0);
        text += digit(bits >> 18);
        text += digit(bits >> 12);
        if (left > 1) text += digit(bits >> 6);
        else if (pad) text += '=';
        if (left > 2) text += digit(bits);
        else if (pad) text += '=';
    }
    return makeString(text);
}

Value toHex(const FunctionCallInfo& info) {
    const TypedArrayObject& array = thisUint8Array(info, "toHex");
    requireInBounds(array, "toHex");
    static const char kDigits[] = "0123456789abcdef";
    const uint8_t* bytes = array.data();
    std::string text;
    text.reserve(array.length() * 2);
    for (size_t i = 0; i < array.length(); ++i) {
        text += kDigits[bytes[i] >> 4];
        text += kDigits[bytes[i] & 15];
    }
    return makeString(text);
}

} // namespace

void installUint8ArrayText(Function* constructor, Object* prototype) {
    // Statics use this constructor whatever their receiver is; it outlives them as their holder
    Runtime::retaining(defineStandardMethod(constructor, "fromBase64", [constructor](const FunctionCallInfo& info) {
        const std::string& text = textArgument(info).value();
        return newArray(constructor, decodeWithOptions(info, text, nullptr));
    }, 1), constructor);
    Runtime::retaining(defineStandardMethod(constructor, "fromHex", [constructor](const FunctionCallInfo& info) {
        const Runtime::String& text = textArgument(info);
        return newArray(constructor, decodeHex(text.value(), text.length(), kNoLimit));
    }, 1), constructor);

    defineStandardMethod(prototype, "setFromBase64", [](const FunctionCallInfo& info) {
        TypedArrayObject& array = thisUint8Array(info, "setFromBase64");
        return writeInto(array, decodeWithOptions(info, textArgument(info).value(), &array));
    }, 1);
    defineStandardMethod(prototype, "setFromHex", [](const FunctionCallInfo& info) {
        TypedArrayObject& array = thisUint8Array(info, "setFromHex");
        const Runtime::String& text = textArgument(info);
        requireInBounds(array, "setFromHex");
        return writeInto(array, decodeHex(text.value(), text.length(), array.length()));
    }, 1);
    defineStandardMethod(prototype, "toBase64", toBase64, 0);
    defineStandardMethod(prototype, "toHex", toHex, 0);
}

} // namespace Zepra::Builtins
