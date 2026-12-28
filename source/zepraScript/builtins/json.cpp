// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file json.cpp
 * @brief JSON builtin implementation (JSON.parse, JSON.stringify)
 */

#include "utils/native_stack.hpp"
#include "builtins/json.hpp"
#include "builtins/array.hpp"
#include <cmath>
#include "builtins/bigint.hpp"
#include "builtins/boolean.hpp"
#include "builtins/number.hpp"
#include "runtime/objects/number_conversion.hpp"
#include "runtime/objects/object_operations.hpp"
#include "runtime/objects/string_utf16.hpp"
#include "runtime/objects/well_known_symbols.hpp"
#include "builtins/builtin_helpers.hpp"
#include "runtime/execution/js_error.hpp"
#include "runtime/execution/vm.hpp"
#include <algorithm>
#include "runtime/objects/object.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/value.hpp"
#include <sstream>
#include <iomanip>
#include <cctype>
#include <stack>
#include <stdexcept>
#include <unordered_map>

namespace Zepra::Builtins {

// ============================================================================
// JSON Parser (Tokenizer + Recursive Descent)
// ============================================================================

enum class JsonTokenType {
    LeftBrace,    // {
    RightBrace,   // }
    LeftBracket,  // [
    RightBracket, // ]
    Colon,        // :
    Comma,        // ,
    String,
    Number,
    True,
    False,
    Null,
    EndOfInput,
    Error
};

struct JsonToken {
    JsonTokenType type;
    std::string value;
    double numValue = 0.0;
};

// A JSON Parse Record (ECMA-262 25.5.1): a parsed value with its source text,
// or with the records of its members. JSON.parse keeps them for a reviver,
// whose third argument holds the source of an unchanged primitive.
struct JsonRecord {
    Runtime::Value value;
    std::string source;
    std::vector<JsonRecord> children;                 // the elements or members, as written
    std::unordered_map<std::string, size_t> members;  // of an object: the place of each name in children
};

// The JSON grammar of ECMA-404, which JSON.parse must hold to exactly
// (ECMA-262 25.5.1): anything else is a SyntaxError.
class JsonLexer {
public:
    explicit JsonLexer(const std::string& input) : input_(input), pos_(0) {}

    JsonToken nextToken() {
        skipWhitespace();

        tokenStart_ = pos_;
        if (pos_ >= input_.size()) {
            return {JsonTokenType::EndOfInput, ""};
        }

        char c = input_[pos_];

        switch (c) {
            case '{': pos_++; return {JsonTokenType::LeftBrace, "{"};
            case '}': pos_++; return {JsonTokenType::RightBrace, "}"};
            case '[': pos_++; return {JsonTokenType::LeftBracket, "["};
            case ']': pos_++; return {JsonTokenType::RightBracket, "]"};
            case ':': pos_++; return {JsonTokenType::Colon, ":"};
            case ',': pos_++; return {JsonTokenType::Comma, ","};
            case '"': return scanString();
            case 't': return scanKeyword("true", JsonTokenType::True);
            case 'f': return scanKeyword("false", JsonTokenType::False);
            case 'n': return scanKeyword("null", JsonTokenType::Null);
            default:
                if (c == '-' || isDigit(c)) {
                    return scanNumber();
                }
                return error("Unexpected token in JSON at position " + std::to_string(pos_));
        }
    }

    // The last token as it is written
    std::string tokenSource() const { return input_.substr(tokenStart_, pos_ - tokenStart_); }

private:
    static bool isDigit(char c) { return c >= '0' && c <= '9'; }
    bool digitHere() const { return pos_ < input_.size() && isDigit(input_[pos_]); }
    static JsonToken error(std::string message) { return {JsonTokenType::Error, std::move(message)}; }

    // JSON WhiteSpace is tab, line feed, carriage return and space; no other
    // space character (vertical tab, form feed, U+00A0, ...) may appear
    void skipWhitespace() {
        while (pos_ < input_.size()) {
            const char c = input_[pos_];
            if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
            pos_++;
        }
    }

    // The four hex digits of a \u escape at pos_, or -1 when they are not four
    int scanHex4() {
        if (pos_ + 4 > input_.size()) return -1;
        int unit = 0;
        for (size_t i = 0; i < 4; ++i) {
            const char c = input_[pos_ + i];
            int digit;
            if (c >= '0' && c <= '9') digit = c - '0';
            else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
            else return -1;
            unit = unit * 16 + digit;
        }
        pos_ += 4;
        return unit;
    }

    JsonToken scanString() {
        pos_++; // Skip opening quote
        std::string result;

        while (true) {
            if (pos_ >= input_.size()) return error("Unterminated string in JSON");
            const unsigned char c = static_cast<unsigned char>(input_[pos_]);
            if (c == '"') {
                pos_++;
                break;
            }
            // U+0000 to U+001F must be escaped
            if (c < 0x20) return error("Bad control character in string literal in JSON");
            if (c != '\\') {
                const size_t start = pos_;
                while (pos_ < input_.size()) {
                    const unsigned char next = static_cast<unsigned char>(input_[pos_]);
                    if (next < 0x20 || next == '"' || next == '\\') break;
                    pos_++;
                }
                result.append(input_, start, pos_ - start);
                continue;
            }
            pos_++;
            if (pos_ >= input_.size()) return error("Unterminated string in JSON");
            switch (input_[pos_++]) {
                case '"': result += '"'; break;
                case '\\': result += '\\'; break;
                case '/': result += '/'; break;
                case 'b': result += '\b'; break;
                case 'f': result += '\f'; break;
                case 'n': result += '\n'; break;
                case 'r': result += '\r'; break;
                case 't': result += '\t'; break;
                case 'u': {
                    const int unit = scanHex4();
                    if (unit < 0) return error("Bad Unicode escape in JSON");
                    uint32_t code = static_cast<uint32_t>(unit);
                    // \uD83D\uDE00: the two halves of one code point. A half
                    // on its own stays a lone surrogate (WTF-8), as in a
                    // string literal.
                    if (Runtime::Utf16::isLeadSurrogate(code) && pos_ + 1 < input_.size() &&
                        input_[pos_] == '\\' && input_[pos_ + 1] == 'u') {
                        const size_t saved = pos_;
                        pos_ += 2;
                        const int trail = scanHex4();
                        if (trail >= 0 && Runtime::Utf16::isTrailSurrogate(static_cast<uint32_t>(trail))) {
                            code = 0x10000 + ((code - 0xD800) << 10) + (static_cast<uint32_t>(trail) - 0xDC00);
                        } else {
                            pos_ = saved;
                        }
                    }
                    Runtime::Utf16::appendWtf8(result, code);
                    break;
                }
                default:
                    return error("Bad escaped character in JSON");
            }
        }

        return {JsonTokenType::String, result};
    }

    // -? (0 | [1-9][0-9]*) (. [0-9]+)? ([eE] [+-]? [0-9]+)?
    JsonToken scanNumber() {
        size_t start = pos_;

        if (input_[pos_] == '-') pos_++;
        if (!digitHere()) return error("No number after minus sign in JSON");
        if (input_[pos_] == '0') {
            pos_++;   // a leading zero stands alone: "01" is two tokens, an error
        } else {
            while (digitHere()) pos_++;
        }

        if (pos_ < input_.size() && input_[pos_] == '.') {
            pos_++;
            if (!digitHere()) return error("Unterminated fractional number in JSON");
            while (digitHere()) pos_++;
        }

        if (pos_ < input_.size() && (input_[pos_] == 'e' || input_[pos_] == 'E')) {
            pos_++;
            if (pos_ < input_.size() && (input_[pos_] == '+' || input_[pos_] == '-')) {
                pos_++;
            }
            if (!digitHere()) return error("Exponent part is missing a number in JSON");
            while (digitHere()) pos_++;
        }

        std::string numStr = input_.substr(start, pos_ - start);
        JsonToken token{JsonTokenType::Number, numStr};
        // The same conversion as a numeric literal: 1e999 is Infinity, it never throws
        token.numValue = Runtime::NumberConversion::stringToNumber(numStr);
        return token;
    }

    JsonToken scanKeyword(const std::string& keyword, JsonTokenType type) {
        if (input_.compare(pos_, keyword.size(), keyword) == 0) {
            pos_ += keyword.size();
            return {type, keyword};
        }
        return error("Unexpected token in JSON at position " + std::to_string(pos_));
    }

    std::string input_;
    size_t pos_;
    size_t tokenStart_ = 0;
};

class JsonParser {
public:
    explicit JsonParser(const std::string& input) : lexer_(input) {
        advance();
    }
    
    // `record`, when given, receives the parse records
    Runtime::Value parse(JsonRecord* record = nullptr) {
        Runtime::Value result = parseValue(record);
        if (current_.type != JsonTokenType::EndOfInput) {
            throw std::runtime_error("Unexpected token after JSON value");
        }
        return result;
    }
    
private:
    void advance() {
        current_ = lexer_.nextToken();
        if (current_.type == JsonTokenType::Error) {
            throw std::runtime_error(current_.value);
        }
    }
    
    Runtime::Value parseValue(JsonRecord* record) {
        if (Utils::nativeStackLow()) throw Runtime::JSError("RangeError", "Maximum call stack size exceeded");
        if (!record) return parseAnyValue(nullptr);
        if (current_.type != JsonTokenType::LeftBrace && current_.type != JsonTokenType::LeftBracket) {
            record->source = lexer_.tokenSource();
        }
        record->value = parseAnyValue(record);
        return record->value;
    }

    Runtime::Value parseAnyValue(JsonRecord* record) {
        switch (current_.type) {
            case JsonTokenType::LeftBrace:
                return parseObject(record);
            case JsonTokenType::LeftBracket:
                return parseArray(record);
            case JsonTokenType::String:
                return parseString();
            case JsonTokenType::Number:
                return parseNumber();
            case JsonTokenType::True:
                advance();
                return Runtime::Value::boolean(true);
            case JsonTokenType::False:
                advance();
                return Runtime::Value::boolean(false);
            case JsonTokenType::Null:
                advance();
                return Runtime::Value::null();
            default:
                throw std::runtime_error("Unexpected token in JSON");
        }
    }
    
    Runtime::Value parseObject(JsonRecord* record) {
        advance(); // Skip {
        
        // An ordinary object (ES2024 §25.5.1: OrdinaryObjectCreate(%Object.prototype%))
        Runtime::Object* obj = Runtime::collectable(new Runtime::Object());
        if (Runtime::VM* vm = Runtime::VM::current()) obj->setPrototype(vm->intrinsic(Runtime::VM::Intrinsic::Object));
        
        if (current_.type == JsonTokenType::RightBrace) {
            advance();
            return Runtime::Value::object(obj);
        }
        
        while (true) {
            if (current_.type != JsonTokenType::String) {
                throw std::runtime_error("Expected string key in object");
            }
            std::string key = current_.value;
            advance();
            
            if (current_.type != JsonTokenType::Colon) {
                throw std::runtime_error("Expected ':' after key");
            }
            advance();
            
            JsonRecord* member = nullptr;
            if (record) {
                record->members[key] = record->children.size();   // the last of the same name counts
                member = &record->children.emplace_back();
            }
            Runtime::Value value = parseValue(member);
            obj->set(key, value);
            
            if (current_.type == JsonTokenType::RightBrace) {
                advance();
                break;
            }
            
            if (current_.type != JsonTokenType::Comma) {
                throw std::runtime_error("Expected ',' or '}' in object");
            }
            advance();
        }
        
        return Runtime::Value::object(obj);
    }
    
    Runtime::Value parseArray(JsonRecord* record) {
        advance(); // Skip [
        
        std::vector<Runtime::Value> elements;
        
        if (current_.type == JsonTokenType::RightBracket) {
            advance();
            return Runtime::Value::object(Runtime::collectable(new Runtime::Array(std::move(elements))));
        }
        
        while (true) {
            elements.push_back(parseValue(record ? &record->children.emplace_back() : nullptr));
            
            if (current_.type == JsonTokenType::RightBracket) {
                advance();
                break;
            }
            
            if (current_.type != JsonTokenType::Comma) {
                throw std::runtime_error("Expected ',' or ']' in array");
            }
            advance();
        }
        
        return Runtime::Value::object(Runtime::collectable(new Runtime::Array(std::move(elements))));
    }
    
    Runtime::Value parseString() {
        std::string value = current_.value;
        advance();
        return Runtime::Value::string(Runtime::collectable(new Runtime::String(value)));
    }
    
    Runtime::Value parseNumber() {
        double value = current_.numValue;
        advance();
        return Runtime::Value::number(value);
    }
    
    JsonLexer lexer_;
    JsonToken current_;
};

// ============================================================================
// JSON.stringify implementation
// ============================================================================

// The object JSON.rawJSON makes: no prototype, frozen, its text in `rawJSON`
class RawJsonObject final : public Runtime::Object {
public:
    explicit RawJsonObject(const std::string& text) {
        setNullPrototype();
        set("rawJSON", makeString(text));
        lockOwnProperties(true);
    }
};

// JSON.stringify per ECMA-262 SerializeJSONProperty: toJSON, the replacer
// (function or property list), the gap, getters (read through the VM),
// boxed primitives, shortest round-trip numbers, cycle detection, and
// lone surrogates written as \uXXXX escapes.
class JsonStringifier {
    // The longest string a script can have (as in string.cpp)
    static constexpr size_t kMaxTextLength = size_t(1) << 29;
    [[noreturn]] static void throwTooLong() { throw Runtime::JSError("RangeError", "Invalid string length"); }

public:
    JsonStringifier(std::string gap, Runtime::Value replacerFn, std::vector<std::string> propertyList, bool hasList)
        : gap_(std::move(gap)), replacer_(replacerFn), propertyList_(std::move(propertyList)), hasList_(hasList) {}

    // false: the result is undefined
    bool stringify(Runtime::Value value, std::string& out) {
        // 25.5.2 step 9: the holder is an ordinary object (it is the `this` of the replacer)
        Runtime::Object* wrapper = Runtime::VM::current() ? Runtime::Ops::newObject() : new Runtime::Object();
        wrapper->set("", value);
        return serializeProperty(Runtime::Value::object(wrapper), "", value, out);
    }

private:
    Runtime::Value get(const Runtime::Value& holder, const std::string& key) {
        if (Runtime::VM* vm = Runtime::VM::current()) return vm->getMember(holder, key);
        return holder.asObject()->get(key);
    }

public:
    // ToString (7.1.17)
    static std::string textOf(const Runtime::Value& value) {
        Runtime::Value primitive = value;
        if (value.isObject() && !value.isBigInt()) {
            if (Runtime::VM* vm = Runtime::VM::current()) primitive = vm->toPrimitiveValue(value, true);
        }
        if (primitive.isSymbol()) throw Runtime::JSError("TypeError", "Cannot convert a Symbol value to a string");
        return primitive.toString();
    }

    // LengthOfArrayLike (7.3.18)
    static size_t lengthOf(const Runtime::Value& length) {
        const double d = length.toNumber();
        if (!(d > 0)) return 0;
        return d >= 9007199254740991.0 ? static_cast<size_t>(9007199254740991ULL) : static_cast<size_t>(d);
    }

private:
    Runtime::Value call(const Runtime::Value& fn, const Runtime::Value& self, std::vector<Runtime::Value> args) {
        Runtime::VM* vm = Runtime::VM::current();
        if (!vm) return Runtime::Value::undefined();
        return vm->executeCallback(static_cast<Runtime::Function*>(fn.asObject()), self, args);
    }

    static bool isCallable(const Runtime::Value& v) { return v.isObject() && v.asObject()->isFunction(); }

    bool serializeProperty(const Runtime::Value& holder, const std::string& key, Runtime::Value value, std::string& out) {
        if (value.isObject()) {
            Runtime::Value toJSON = get(value, "toJSON");
            if (isCallable(toJSON)) value = call(toJSON, value, {Runtime::Value::string(Runtime::collectable(new Runtime::String(key)))});
        }
        if (isCallable(replacer_)) {
            value = call(replacer_, holder, {Runtime::Value::string(Runtime::collectable(new Runtime::String(key))), value});
        }
        if (value.isObject()) {
            Runtime::Object* obj = value.asObject();
            // 25.5.2.2 step 4: a Number or String object through ToNumber or
            // ToString (its valueOf/toString may be replaced), the others by their data
            if (dynamic_cast<NumberObject*>(obj)) value = Runtime::Value::number(value.toNumber());
            else if (auto* big = dynamic_cast<BigIntWrapper*>(obj)) value = big->primitive();
            else if (auto* b = dynamic_cast<BooleanObject*>(obj)) value = Runtime::Value::boolean(b->valueOf());
            else if (dynamic_cast<Runtime::String*>(obj)) value = makeString(textOf(value));
            else if (dynamic_cast<RawJsonObject*>(obj)) {
                out += obj->get("rawJSON").toString();
                return true;
            }
        }
        if (value.isBigInt()) throw Runtime::JSError("TypeError", "Do not know how to serialize a BigInt");
        if (value.isNull()) { out += "null"; return true; }
        if (value.isBoolean()) { out += value.asBoolean() ? "true" : "false"; return true; }
        if (value.isString()) { quote(value.asString()->value(), out); return true; }
        if (value.isNumber()) {
            const double d = value.asNumber();
            out += std::isfinite(d) ? Runtime::NumberConversion::toString(d) : "null";
            return true;
        }
        if (value.isObject() && !value.asObject()->isFunction()) {
            Runtime::Object* obj = value.asObject();
            if (std::find(stack_.begin(), stack_.end(), obj) != stack_.end()) {
                throw Runtime::JSError("TypeError", "Converting circular structure to JSON");
            }
            if (stack_.size() > 5000) throw Runtime::JSError("RangeError", "Maximum call stack size exceeded");
            stack_.push_back(obj);
            if (ArrayBuiltin::isArrayObject(obj)) serializeArray(value, out);
            else serializeObject(value, out);
            stack_.pop_back();
            return true;
        }
        return false;  // undefined, functions, symbols
    }

    void newline(std::string& out) {
        if (gap_.empty()) return;
        out += '\n';
        for (size_t i = 0; i < stack_.size(); ++i) out += gap_;
    }

    void serializeObject(const Runtime::Value& value, std::string& out) {
        std::vector<std::string> keys = hasList_ ? propertyList_ : value.asObject()->keys();
        out += '{';
        bool any = false;
        for (const auto& key : keys) {
            std::string member;
            if (!serializeProperty(value, key, get(value, key), member)) continue;
            if (any) out += ',';
            newline(out);
            quote(key, out);
            out += gap_.empty() ? ":" : ": ";
            out += member;
            any = true;
        }
        if (any) {
            stack_.pop_back();
            newline(out);
            stack_.push_back(value.asObject());
        }
        out += '}';
    }

    void serializeArray(const Runtime::Value& value, std::string& out) {
        const size_t length = lengthOf(get(value, "length"));
        // An element is at least a character and a comma: a sparse array such
        // as a[4e9] = 1 fails at once and not when the memory is full
        if (length > kMaxTextLength / 2) throwTooLong();
        Runtime::Object* array = value.asObject();
        out += '[';
        for (size_t i = 0; i < length; ++i) {
            if (out.size() > kMaxTextLength) throwTooLong();
            if (i) out += ',';
            newline(out);
            const std::string key = std::to_string(i);
            Runtime::Value item = array->get(static_cast<uint32_t>(i));
            // An accessor, or a gap that a prototype fills
            if (item.isUndefined() && !array->isAnyProxy()) item = get(value, key);
            if (!serializeProperty(value, key, item, out)) out += "null";
        }
        if (length) {
            stack_.pop_back();
            newline(out);
            stack_.push_back(value.asObject());
        }
        out += ']';
    }

    static void quote(const std::string& text, std::string& out) {
        static const char* hex = "0123456789abcdef";
        out += '"';
        for (size_t i = 0; i < text.size(); ++i) {
            const unsigned char c = static_cast<unsigned char>(text[i]);
            switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20) {
                        out += "\\u00";
                        out += hex[c >> 4];
                        out += hex[c & 15];
                    } else if (c == 0xED && i + 2 < text.size() &&
                               (static_cast<unsigned char>(text[i + 1]) & 0xE0) == 0xA0) {
                        // A lone surrogate (WTF-8): well-formed JSON.stringify escapes it
                        const unsigned unit = 0xD000 | ((static_cast<unsigned char>(text[i + 1]) & 0x3F) << 6) |
                                              (static_cast<unsigned char>(text[i + 2]) & 0x3F);
                        out += "\\u";
                        out += hex[(unit >> 12) & 15];
                        out += hex[(unit >> 8) & 15];
                        out += hex[(unit >> 4) & 15];
                        out += hex[unit & 15];
                        i += 2;
                    } else {
                        out += static_cast<char>(c);
                    }
            }
        }
        out += '"';
    }

    std::string gap_;
    Runtime::Value replacer_;
    std::vector<std::string> propertyList_;
    bool hasList_;
    std::vector<Runtime::Object*> stack_;
};

// ============================================================================
// JSON builtin methods
// ============================================================================

namespace {
// JSON.parse's reviver walk (InternalizeJSONProperty, 25.5.1.1), children
// first. The reviver may have replaced any part of the tree with anything, so
// every step goes through the object's own internal methods.
// `record` is what the parser read there, null for a value the reviver put in.
// (The records hold values no root reaches: no collection runs inside a
// builtin call.)
Runtime::Value internalize(Runtime::VM* vm, Runtime::Function* reviver, const Runtime::Value& holder,
                           const std::string& key, int depth, const JsonRecord* record) {
    if (Utils::nativeStackLow() || depth > 5000) {
        throw Runtime::JSError("RangeError", "Maximum call stack size exceeded");
    }
    Runtime::Value value = vm->getMember(holder, key);
    if (record && !Runtime::Ops::sameValue(record->value, value)) record = nullptr;   // changed by the reviver
    const bool isArray = Runtime::Ops::isObject(value) && Runtime::Ops::isArray(value);
    Runtime::Object* context = Runtime::Ops::newObject();
    if (Runtime::Ops::isObject(value)) {
        Runtime::Object* obj = value.asObject();
        const auto visit = [&](const std::string& k, const JsonRecord* child) {
            Runtime::Value element = internalize(vm, reviver, value, k, depth + 1, child);
            // [[Delete]] or CreateDataProperty; a failure of either is not an error
            if (element.isUndefined()) {
                obj->deleteProperty(k);
            } else {
                Runtime::Ops::createDataProperty(obj, k, element);
            }
        };
        if (isArray) {
            const size_t length = JsonStringifier::lengthOf(vm->getMember(value, "length"));
            for (size_t i = 0; i < length; ++i) {
                visit(std::to_string(i), record && i < record->children.size() ? &record->children[i] : nullptr);
            }
        } else {
            // EnumerableOwnProperties(val, key): string keys only
            std::vector<std::string> keys;
            for (const std::string& k : Runtime::Ops::ownPropertyKeys(obj)) {
                if (Runtime::Ops::isSymbolKey(k)) continue;
                const auto own = Runtime::Ops::getOwnProperty(obj, k);
                if (own && own->isEnumerable()) keys.push_back(k);
            }
            for (const std::string& k : keys) {
                const JsonRecord* child = nullptr;
                if (record) {
                    const auto member = record->members.find(k);
                    if (member != record->members.end()) child = &record->children[member->second];
                }
                visit(k, child);
            }
        }
    } else if (record) {
        context->set("source", makeString(record->source));
    }
    return vm->executeCallback(reviver, holder, {makeString(key), value, Runtime::Value::object(context)});
}
} // namespace

Runtime::Value JSONBuiltin::parse(const Runtime::FunctionCallInfo& info) {
    // 25.5.1 step 1: ToString(text), which throws for a Symbol
    std::string jsonStr = JsonStringifier::textOf(info.argument(0));
    const Runtime::Value reviver = info.argument(1);
    const bool revives = reviver.isObject() && reviver.asObject()->isFunction();
    JsonRecord record;
    Runtime::Value result;
    try {
        JsonParser parser(jsonStr);
        result = parser.parse(revives ? &record : nullptr);
    } catch (const Runtime::JSError&) {
        throw;
    } catch (const std::exception& e) {
        throw Runtime::JSError("SyntaxError", std::string(e.what()));
    }
    Runtime::VM* vm = Runtime::VM::current();
    if (vm && revives) {
        Runtime::Object* root = Runtime::Ops::newObject();
        root->set("", result);
        return internalize(vm, static_cast<Runtime::Function*>(reviver.asObject()), Runtime::Value::object(root), "", 0, &record);
    }
    return result;
}

Runtime::Value JSONBuiltin::stringify(const Runtime::FunctionCallInfo& info) {
    const Runtime::Value replacer = info.argument(1);
    Runtime::Value replacerFn = Runtime::Value::undefined();
    std::vector<std::string> list;
    bool hasList = false;
    Runtime::VM* vm = Runtime::VM::current();
    if (Runtime::Ops::isObject(replacer)) {
        if (replacer.asObject()->isFunction()) {
            replacerFn = replacer;
        } else if (Runtime::Ops::isArray(replacer)) {
            // 25.5.2 step 5.b: the property list. IsArray looks through a
            // proxy, and each element is read with [[Get]]. Strings and
            // numbers, also as String and Number objects, name a property.
            hasList = true;
            auto member = [&](const std::string& key) {
                return vm ? vm->getMember(replacer, key) : replacer.asObject()->get(key);
            };
            const size_t length = JsonStringifier::lengthOf(member("length"));
            for (size_t i = 0; i < length; ++i) {
                Runtime::Value item = member(std::to_string(i));
                std::string name;
                if (item.isString()) {
                    name = item.asString()->value();
                } else if (item.isNumber()) {
                    name = item.toString();
                } else if (Runtime::Ops::isObject(item) && (dynamic_cast<Runtime::String*>(item.asObject()) ||
                                                            dynamic_cast<NumberObject*>(item.asObject()))) {
                    name = JsonStringifier::textOf(item);
                } else {
                    continue;
                }
                if (std::find(list.begin(), list.end(), name) == list.end()) list.push_back(name);
            }
        }
    }
    // Step 6: a Number or String object as the space is converted first
    Runtime::Value space = info.argument(2);
    if (Runtime::Ops::isObject(space)) {
        if (dynamic_cast<NumberObject*>(space.asObject())) space = Runtime::Value::number(space.toNumber());
        else if (dynamic_cast<Runtime::String*>(space.asObject())) space = makeString(JsonStringifier::textOf(space));
    }
    std::string gap;
    if (space.isNumber()) {
        const double n = std::min(10.0, std::trunc(space.asNumber()));   // NaN compares false below
        if (n >= 1) gap.assign(static_cast<size_t>(n), ' ');
    } else if (space.isString()) {
        // The first ten code units
        const Runtime::String* text = space.asString();
        gap = text->length() <= 10 ? text->value() : text->substringUnits(0, 10);
    }

    JsonStringifier stringifier(gap, replacerFn, list, hasList);
    std::string result;
    if (!stringifier.stringify(info.argument(0), result)) return Runtime::Value::undefined();
    return Runtime::Value::string(Runtime::collectable(new Runtime::String(result)));
}

namespace {

// JSON.rawJSON(text): a primitive's JSON text, which JSON.stringify writes as it is
Runtime::Value rawJSON(const Runtime::FunctionCallInfo& info) {
    const std::string text = JsonStringifier::textOf(info.argument(0));
    const auto isSpace = [](char c) { return c == '\t' || c == '\n' || c == '\r' || c == ' '; };
    if (text.empty() || isSpace(text.front()) || isSpace(text.back()) || text.front() == '{' || text.front() == '[') {
        throw Runtime::JSError("SyntaxError", "Invalid value for JSON.rawJSON");
    }
    try {
        JsonParser(text).parse();
    } catch (const Runtime::JSError&) {
        throw;
    } catch (const std::exception& e) {
        throw Runtime::JSError("SyntaxError", std::string(e.what()));
    }
    return Runtime::Value::object(Runtime::collectable(new RawJsonObject(text)));
}

Runtime::Value isRawJSON(const Runtime::FunctionCallInfo& info) {
    const Runtime::Value value = info.argument(0);
    return Runtime::Value::boolean(value.isObject() && dynamic_cast<RawJsonObject*>(value.asObject()));
}

} // namespace

Runtime::Object* JSONBuiltin::createJSONObject(Runtime::Context*) {
    Runtime::Object* json = new Runtime::Object();
    
    defineMethod(json, "parse", parse, 2);
    defineMethod(json, "stringify", stringify, 3);
    defineMethod(json, "rawJSON", rawJSON, 1);
    defineMethod(json, "isRawJSON", isRawJSON, 1);
    defineHiddenReadOnly(json, Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::ToStringTag), makeString("JSON"));
    
    return json;
}

} // namespace Zepra::Builtins
