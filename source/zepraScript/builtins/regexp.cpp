// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file regexp.cpp
 * @brief JavaScript RegExp builtin (ECMA-262 22.2), backed by the Zepra::Regex engine
 *
 * The constructor, RegExp.escape, the accessors and methods of
 * RegExp.prototype, the Symbol.match/matchAll/replace/search/split protocol
 * that String.prototype's methods call, and %RegExpStringIteratorPrototype%.
 */

#include "builtins/regexp.hpp"
#include "builtins/builtin_helpers.hpp"
#include "builtins/list_iterator.hpp"
#include "frontend/regexp_syntax.hpp"
#include "runtime/execution/js_error.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/string_utf16.hpp"
#include "runtime/objects/well_known_symbols.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>

namespace Zepra::Builtins {

using Runtime::FunctionCallInfo;
using Runtime::JSError;
using Runtime::PropertyAttribute;
using Runtime::PropertyDescriptor;
using Runtime::String;
using Runtime::VM;
namespace Utf16 = Runtime::Utf16;

// =============================================================================
// RegExpObject
// =============================================================================

RegExpObject::RegExpObject(const std::string& pattern, const std::string& flags)
    : Object(ObjectType::RegExp) {
    initialize(pattern, flags);
    PropertyDescriptor lastIndex;
    lastIndex.value = Value::number(0);
    lastIndex.attributes = PropertyAttribute::Writable;
    defineProperty("lastIndex", lastIndex);
}

void RegExpObject::initialize(const std::string& pattern, const std::string& flags) {
    pattern_ = pattern.empty() ? "(?:)" : pattern;
    flagStr_ = flags;
    flags_ = {};
    for (char f : flags) {
        switch (f) {
            case 'g': flags_.global = true; break;
            case 'i': flags_.ignoreCase = true; break;
            case 'm': flags_.multiline = true; break;
            case 's': flags_.dotAll = true; break;
            case 'u': flags_.unicode = true; break;
            case 'v': flags_.unicodeSets = true; break;
            case 'y': flags_.sticky = true; break;
            case 'd': flags_.hasIndices = true; break;
        }
    }

    // A literal in a loop, and the copies split and matchAll make, come here
    // with a pattern compiled before: the last programs are shared
    struct Compiled {
        std::string pattern;
        std::string flags;
        std::shared_ptr<const Regex::RegexProgram> program;
    };
    static thread_local std::array<Compiled, 128> recent;
    const std::string key = canonicalFlags();
    Compiled& known = recent[std::hash<std::string>{}(pattern_) % recent.size()];
    if (known.program && known.pattern == pattern_ && known.flags == key) {
        program_ = known.program;
        return;
    }

    Regex::RegexCompiler compiler(flags_);
    if (compiler.compile(pattern_)) {
        program_ = std::make_shared<const Regex::RegexProgram>(compiler.takeProgram());
        if (pattern_.size() <= 4096) known = {pattern_, key, program_};
        return;
    }
    program_.reset();
    // ZEPRA_JS_STACKS=1: report patterns the engine cannot compile
    static const bool report = std::getenv("ZEPRA_JS_STACKS") != nullptr;
    if (report) {
        std::cerr << "[regexp] cannot compile /" << pattern_.substr(0, 300) << "/" << flags << ": "
                  << compiler.error() << std::endl;
    }
}

const std::vector<std::string>& RegExpObject::groupNames() const {
    static const std::vector<std::string> none;
    return program_ ? program_->groupNames : none;
}

std::string RegExpObject::canonicalFlags() const {
    std::string out;
    for (char f : std::string("dgimsuvy")) {
        if (flagStr_.find(f) != std::string::npos) out += f;
    }
    return out;
}

bool RegExpObject::match(const String& text, size_t index, bool sticky, std::vector<int32_t>& slots) const {
    if (!program_) return false;
    Regex::RegexSubject subject;
    if (text.isAscii()) {
        const std::string& bytes = text.value();
        subject.bytes = bytes.data();
        subject.length = bytes.size();
    } else {
        const std::u16string& units = text.utf16();
        subject.units = units.data();
        subject.length = units.size();
    }
    Regex::RegexEngine engine(*program_);
    return engine.exec(subject, index, sticky, slots);
}

namespace {

// =============================================================================
// Abstract operations
// =============================================================================

[[noreturn]] void throwType(const std::string& message) { throw JSError("TypeError", message); }

VM& runningVM() {
    VM* vm = VM::current();
    if (!vm) throwType("RegExp method called outside a running script");
    return *vm;
}

const std::string& symbolKey(uint32_t symbol) {
    static const std::string match = Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::Match);
    static const std::string matchAll = Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::MatchAll);
    static const std::string replace = Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::Replace);
    static const std::string search = Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::Search);
    static const std::string split = Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::Split);
    static const std::string species = Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::Species);
    static const std::string tag = Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::ToStringTag);
    switch (symbol) {
        case Runtime::WellKnownSymbols::Match: return match;
        case Runtime::WellKnownSymbols::MatchAll: return matchAll;
        case Runtime::WellKnownSymbols::Replace: return replace;
        case Runtime::WellKnownSymbols::Search: return search;
        case Runtime::WellKnownSymbols::Split: return split;
        case Runtime::WellKnownSymbols::Species: return species;
        default: return tag;
    }
}

bool isObjectValue(const Value& value) { return value.isObject() && !value.isBigInt(); }
bool isCallableValue(const Value& value) { return value.isObject() && value.asObject()->isCallable(); }

RegExpObject* asRegExp(const Value& value) {
    return value.isObject() ? dynamic_cast<RegExpObject*>(value.asObject()) : nullptr;
}

// ToString, as a string value
Value toStringValue(VM& vm, const Value& value) {
    if (value.isString()) return value;
    const Value primitive = isObjectValue(value) ? vm.toPrimitiveValue(value, true) : value;
    if (primitive.isSymbol()) throwType("Cannot convert a Symbol value to a string");
    if (primitive.isString()) return primitive;
    return makeString(primitive.toString());
}

const std::string& textOf(const Value& string) { return string.asString()->value(); }

double toNumber(VM& vm, const Value& value) {
    if (value.isNumber()) return value.asNumber();
    const Value primitive = isObjectValue(value) ? vm.toPrimitiveValue(value, false) : value;
    if (primitive.isSymbol()) throwType("Cannot convert a Symbol value to a number");
    if (primitive.isBigInt()) throwType("Cannot convert a BigInt value to a number");
    return primitive.toNumber();
}

double toIntegerOrInfinity(VM& vm, const Value& value) {
    const double d = toNumber(vm, value);
    return std::isnan(d) ? 0 : std::trunc(d);
}

double toLength(VM& vm, const Value& value) {
    const double d = toIntegerOrInfinity(vm, value);
    if (d <= 0) return 0;
    return std::min(d, 9007199254740991.0);
}

bool sameValue(const Value& a, const Value& b) {
    if (a.isNumber() && b.isNumber()) {
        const double x = a.asNumber(), y = b.asNumber();
        if (std::isnan(x) && std::isnan(y)) return true;
        return x == y && std::signbit(x) == std::signbit(y);
    }
    return a.strictEquals(b);
}

// Set(object, name, value, true)
void setOrThrow(VM& vm, const Value& object, const std::string& name, const Value& value) {
    if (!vm.setMember(object.asObject(), name, value, object)) {
        throwType("Cannot assign to read only property '" + name + "' of object");
    }
}

void setLastIndex(VM& vm, const Value& regexp, double index) {
    setOrThrow(vm, regexp, "lastIndex", Value::number(index));
}

// Code units [from, to) of `text`
std::string unitsOf(const String* text, size_t from, size_t to) {
    if (from >= to) return std::string();
    return text->isAscii() ? text->value().substr(from, to - from) : text->substringUnits(from, to);
}

// out += piece; a lone lead surrogate and the trail that follows it become one character
void appendText(std::string& out, const std::string& piece) {
    if (Utf16::needsSurrogateJoin(out, piece)) out = Utf16::joinSurrogates(out, piece);
    else out += piece;
}

// AdvanceStringIndex
double advanceStringIndex(const String* text, double index, bool unicode) {
    if (!unicode) return index + 1;
    const size_t length = text->length();
    if (index + 1 >= static_cast<double>(length)) return index + 1;
    const size_t at = static_cast<size_t>(index);
    const bool pair = Utf16::isLeadSurrogate(text->codeUnitAt(at)) && Utf16::isTrailSurrogate(text->codeUnitAt(at + 1));
    return index + (pair ? 2 : 1);
}

Runtime::Function* asConstructor(const Value& value) {
    if (!isCallableValue(value)) return nullptr;
    auto* function = static_cast<Runtime::Function*>(value.asObject());
    const Runtime::Function* target = function;
    while (target->isBound() && target->boundTarget()) target = target->boundTarget();
    return target->isConstructor() ? function : nullptr;
}

void throwIfInvalid(const std::string& pattern, const std::string& flags) {
    // A literal in a loop comes here again on every pass: the patterns last
    // found valid are not checked twice
    struct Valid {
        std::string pattern;
        std::string flags;
    };
    static thread_local std::array<Valid, 64> recent;
    Valid& known = recent[std::hash<std::string>{}(pattern) % recent.size()];
    if (!pattern.empty() && known.pattern == pattern && known.flags == flags) return;

    const std::string invalid = Frontend::regExpSyntaxError(pattern, flags);
    if (!invalid.empty()) throw JSError("SyntaxError", invalid);
    if (pattern.size() <= 1024) known = {pattern, flags};
}

// =============================================================================
// The realm: %RegExp.prototype% and what its functions share
// =============================================================================

class RegExpPrototype final : public Object {
public:
    Runtime::Function* exec() const { return exec_; }
    Runtime::Function* constructor() const { return constructor_; }
    Object* iteratorPrototype() const { return iteratorPrototype_; }

    void setExec(Runtime::Function* exec) { exec_ = exec; gcWrite(exec); }
    void setConstructor(Runtime::Function* constructor) { constructor_ = constructor; gcWrite(constructor); }
    void setIteratorPrototype(Object* prototype) { iteratorPrototype_ = prototype; gcWrite(prototype); }

    void trace(Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.cell(exec_);
        tracer.cell(constructor_);
        tracer.cell(iteratorPrototype_);
        tracer.value(lastInput_);
        tracer.value(inputProperty_);
    }

    // The last successful match, for RegExp.$1, RegExp.lastMatch, ...
    // (Annex B's legacy static properties; path parsers are written with them)
    void recordMatch(const Value& input, const std::vector<int32_t>& slots) {
        lastInput_ = input;
        inputProperty_ = input;
        lastSlots_ = slots;
        gcWrite(input);
    }
    const Value& lastInput() const { return lastInput_; }
    const std::vector<int32_t>& lastSlots() const { return lastSlots_; }
    /// RegExp.input, which a script can also set
    const Value& inputProperty() const { return inputProperty_; }
    void setInputProperty(const Value& input) { inputProperty_ = input; gcWrite(input); }

private:
    Value lastInput_ = Value::undefined();       // a string once something matched
    Value inputProperty_ = Value::undefined();
    std::vector<int32_t> lastSlots_;
    Runtime::Function* exec_ = nullptr;          // the built-in RegExp.prototype.exec
    Runtime::Function* constructor_ = nullptr;   // %RegExp%
    Object* iteratorPrototype_ = nullptr;        // %RegExpStringIteratorPrototype%, made on first use
};

/// %RegExp%: its own type, so that the realm is found from the constructor
class RegExpConstructor final : public Runtime::Function {
public:
    RegExpConstructor(Runtime::BuiltinFn construct, RegExpPrototype* realm)
        : Function("RegExp", std::move(construct), 2), realm_(realm) {}

    RegExpPrototype* realm() const { return realm_; }

    void trace(Runtime::Tracer& tracer) const override {
        Function::trace(tracer);
        tracer.cell(realm_);
    }

private:
    RegExpPrototype* realm_;
};

// IsRegExp
bool isRegExpValue(VM& vm, const Value& value) {
    if (!isObjectValue(value)) return false;
    const Value matcher = vm.getMember(value, symbolKey(Runtime::WellKnownSymbols::Match));
    if (!matcher.isUndefined()) return matcher.toBoolean();
    return asRegExp(value) != nullptr;
}

// RegExpAlloc and RegExpInitialize for the realm's own constructor
Value constructRegExp(VM& vm, RegExpPrototype* realm, const Value& pattern, const Value& flags, bool patternIsRegExp) {
    Value source = pattern;
    Value flagsValue = flags;
    if (RegExpObject* existing = asRegExp(pattern)) {
        source = makeString(existing->pattern());
        if (flags.isUndefined()) flagsValue = makeString(existing->flags());
    } else if (patternIsRegExp) {
        source = vm.getMember(pattern, "source");
        if (flags.isUndefined()) flagsValue = vm.getMember(pattern, "flags");
    }
    const std::string sourceText = source.isUndefined() ? std::string() : textOf(toStringValue(vm, source));
    const std::string flagsText = flagsValue.isUndefined() ? std::string() : textOf(toStringValue(vm, flagsValue));
    throwIfInvalid(sourceText, flagsText);
    // A valid pattern this engine cannot compile yields a RegExp that never
    // matches, rather than throwing and aborting the page's whole script
    auto* regexp = new RegExpObject(sourceText, flagsText);
    regexp->setPrototype(realm);
    return Value::object(regexp);
}

// SpeciesConstructor(object, %RegExp%); undefined stands for the default
Value speciesConstructor(VM& vm, const Value& object) {
    const Value constructor = vm.getMember(object, "constructor");
    if (constructor.isUndefined()) return constructor;
    if (!isObjectValue(constructor)) throwType("object.constructor is not an object");
    const Value species = vm.getMember(constructor, symbolKey(Runtime::WellKnownSymbols::Species));
    if (species.isNullOrUndefined()) return Value::undefined();
    if (!asConstructor(species)) throwType("object.constructor[Symbol.species] is not a constructor");
    return species;
}

// Construct(species, [pattern, flags]), where an undefined or the realm's own species is %RegExp%
Value constructSpecies(VM& vm, RegExpPrototype* realm, const Value& species, const Value& pattern, const Value& flags) {
    if (species.isUndefined() || species.asObject() == realm->constructor()) {
        return constructRegExp(vm, realm, pattern, flags, isRegExpValue(vm, pattern));
    }
    const Value made = vm.construct(asConstructor(species), {pattern, flags});
    if (!isObjectValue(made)) throwType("The species constructor did not return an object");
    return made;
}

// =============================================================================
// exec
// =============================================================================

// The array exec() returns for a match
Value matchResult(const RegExpObject* regexp, const Value& input, const std::vector<int32_t>& slots) {
    const String* text = input.asString();
    const uint32_t groups = regexp->groupCount();
    std::vector<Value> captures;
    captures.reserve(groups);
    for (uint32_t i = 0; i < groups; ++i) {
        const int32_t from = slots[i * 2], to = slots[i * 2 + 1];
        if (from < 0 || to < 0) captures.push_back(Value::undefined());
        else captures.push_back(makeString(unitsOf(text, static_cast<size_t>(from), static_cast<size_t>(to))));
    }

    // Pairs of offsets, with the d flag
    Runtime::Array* indices = nullptr;
    if (regexp->hasIndices()) {
        std::vector<Value> pairs;
        pairs.reserve(groups);
        for (uint32_t i = 0; i < groups; ++i) {
            const int32_t from = slots[i * 2], to = slots[i * 2 + 1];
            if (from < 0 || to < 0) pairs.push_back(Value::undefined());
            else pairs.push_back(Value::object(new Runtime::Array({Value::number(from), Value::number(to)})));
        }
        indices = new Runtime::Array(std::move(pairs));
    }

    // groups: a property per name, in the pattern's order; of several groups
    // with one name the one that took part gives the value
    Value named = Value::undefined();
    Value namedIndices = Value::undefined();
    const std::vector<std::string>& names = regexp->groupNames();
    for (uint32_t i = 1; i < groups && i < names.size(); ++i) {
        if (names[i].empty()) continue;
        if (named.isUndefined()) {
            auto* object = new Object();
            object->setNullPrototype();
            named = Value::object(object);
            if (indices) {
                auto* indexObject = new Object();
                indexObject->setNullPrototype();
                namedIndices = Value::object(indexObject);
            }
        }
        Object* object = named.asObject();
        if (object->hasOwnProperty(names[i]) && captures[i].isUndefined()) continue;
        object->set(names[i], captures[i]);
        if (indices) namedIndices.asObject()->set(names[i], indices->at(i));
    }

    auto* array = new Runtime::Array(std::move(captures));
    Object* result = array;
    result->set("index", Value::number(slots[0]));
    result->set("input", input);
    result->set("groups", named);
    if (indices) {
        static_cast<Object*>(indices)->set("groups", namedIndices);
        result->set("indices", Value::object(indices));
    }
    return Value::object(array);
}

// RegExpBuiltinExec up to its result: reads and writes lastIndex, and leaves
// the match in `slots`. `input` is a string value.
bool builtinMatch(VM& vm, RegExpObject* regexp, const Value& input, std::vector<int32_t>& slots) {
    const Value self = Value::object(regexp);
    double lastIndex = toLength(vm, regexp->get("lastIndex"));
    const bool global = regexp->global();
    const bool sticky = regexp->sticky();
    if (!global && !sticky) lastIndex = 0;

    const String* text = input.asString();
    const bool matched = lastIndex <= static_cast<double>(text->length()) &&
                         regexp->match(*text, static_cast<size_t>(lastIndex), sticky, slots);
    if (!matched) {
        if (global || sticky) setLastIndex(vm, self, 0);
        return false;
    }
    if (global || sticky) setLastIndex(vm, self, slots[1]);
    if (auto* realm = dynamic_cast<RegExpPrototype*>(regexp->prototype())) realm->recordMatch(input, slots);
    return true;
}

// RegExpBuiltinExec; `input` is a string value
Value builtinExec(VM& vm, RegExpObject* regexp, const Value& input) {
    std::vector<int32_t> slots;
    if (!builtinMatch(vm, regexp, input, slots)) return Value::null();
    return matchResult(regexp, input, slots);
}

// RegExpExec. With `onlyWhether` the caller wants to know no more than
// whether there is a match: the built-in exec then answers `true` in place of
// its result array, which nothing could tell apart.
Value regExpExec(VM& vm, RegExpPrototype* realm, const Value& regexp, const Value& input, bool onlyWhether = false) {
    const Value exec = vm.getMember(regexp, "exec");
    RegExpObject* builtin = asRegExp(regexp);
    if (isCallableValue(exec) && !(builtin && exec.asObject() == realm->exec())) {
        const Value result = vm.executeCallback(static_cast<Runtime::Function*>(exec.asObject()), regexp, {input});
        if (!result.isNull() && !isObjectValue(result)) throwType("The exec method returned neither an object nor null");
        return result;
    }
    if (!builtin) throwType("RegExp.prototype.exec called on a value that is not a RegExp");
    if (onlyWhether) {
        std::vector<int32_t> slots;
        return builtinMatch(vm, builtin, input, slots) ? Value::boolean(true) : Value::null();
    }
    return builtinExec(vm, builtin, input);
}

// Get(result, index) of what exec returned
Value elementOf(VM& vm, const Value& result, size_t index) {
    Object* object = result.asObject();
    if (object->isArray() && !object->hasKeyedIndices()) return static_cast<Runtime::Array*>(object)->at(index);
    return vm.getMember(result, std::to_string(index));
}

// The receiver of a RegExp.prototype method
Value thisObject(const FunctionCallInfo& info, const char* method) {
    const Value self = info.thisValue();
    if (!isObjectValue(self)) throwType(std::string("RegExp.prototype") + method + " called on a value that is not an object");
    return self;
}

// After an empty match, lastIndex moves on by one character
void stepPastEmptyMatch(VM& vm, const Value& regexp, const String* text, bool unicode) {
    const double index = toLength(vm, vm.getMember(regexp, "lastIndex"));
    setLastIndex(vm, regexp, advanceStringIndex(text, index, unicode));
}

bool hasFlag(const std::string& flags, char flag) { return flags.find(flag) != std::string::npos; }

// =============================================================================
// GetSubstitution
// =============================================================================

std::string substitution(VM& vm, const std::string& matched, size_t matchLength, const String* text, size_t position,
                         const std::vector<Value>& captures, const Value& namedCaptures, const std::string& pattern) {
    std::string out;
    const size_t length = text->length();
    for (size_t i = 0; i < pattern.size(); ++i) {
        const char c = pattern[i];
        if (c != '$' || i + 1 >= pattern.size()) {
            out += c;
            continue;
        }
        const char next = pattern[i + 1];
        if (next == '$') {
            out += '$';
            ++i;
        } else if (next == '&') {
            appendText(out, matched);
            ++i;
        } else if (next == '`') {
            appendText(out, unitsOf(text, 0, position));
            ++i;
        } else if (next == '\'') {
            appendText(out, unitsOf(text, std::min(length, position + matchLength), length));
            ++i;
        } else if (next >= '0' && next <= '9') {
            size_t digits = 1;
            size_t index = static_cast<size_t>(next - '0');
            if (i + 2 < pattern.size() && pattern[i + 2] >= '0' && pattern[i + 2] <= '9') {
                const size_t two = index * 10 + static_cast<size_t>(pattern[i + 2] - '0');
                if (two <= captures.size()) {
                    index = two;
                    digits = 2;
                }
            }
            if (index >= 1 && index <= captures.size()) {
                const Value& capture = captures[index - 1];
                if (!capture.isUndefined()) appendText(out, textOf(capture));
                i += digits;
            } else {
                out += '$';
            }
        } else if (next == '<' && !namedCaptures.isUndefined()) {
            const size_t close = pattern.find('>', i + 2);
            if (close == std::string::npos) {
                out += '$';
                continue;
            }
            const Value capture = vm.getMember(namedCaptures, pattern.substr(i + 2, close - i - 2));
            if (!capture.isUndefined()) appendText(out, textOf(toStringValue(vm, capture)));
            i = close;
        } else {
            out += '$';
        }
    }
    return out;
}

// =============================================================================
// %RegExpStringIteratorPrototype%
// =============================================================================

class RegExpStringIterator final : public Object {
public:
    RegExpStringIterator(const Value& regexp, const Value& text, bool global, bool unicode)
        : regexp_(regexp), text_(text), global_(global), unicode_(unicode) {}

    Value regexp_;
    Value text_;
    bool global_;
    bool unicode_;
    bool done_ = false;

    void trace(Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.value(regexp_);
        tracer.value(text_);
    }
};

Object* iteratorPrototype(VM& vm, RegExpPrototype* realm) {
    if (Object* existing = realm->iteratorPrototype()) return existing;
    auto* prototype = new Object();
    prototype->setPrototype(IteratorPrototype::of(vm));
    Runtime::retaining(defineStandardMethod(prototype, "next", [realm](const FunctionCallInfo& info) -> Value {
        VM& vm = runningVM();
        const Value self = info.thisValue();
        auto* iterator = self.isObject() ? dynamic_cast<RegExpStringIterator*>(self.asObject()) : nullptr;
        if (!iterator) throwType("next method called on an incompatible receiver");
        if (iterator->done_) return iterationResult(vm, Value::undefined(), true);
        const Value match = regExpExec(vm, realm, iterator->regexp_, iterator->text_);
        if (match.isNull()) {
            iterator->done_ = true;
            return iterationResult(vm, Value::undefined(), true);
        }
        if (!iterator->global_) {
            iterator->done_ = true;
            return iterationResult(vm, match, false);
        }
        const Value matched = toStringValue(vm, elementOf(vm, match, 0));
        if (textOf(matched).empty()) {
            stepPastEmptyMatch(vm, iterator->regexp_, iterator->text_.asString(), iterator->unicode_);
        }
        return iterationResult(vm, match, false);
    }, 0), realm);
    defineHiddenReadOnly(prototype, symbolKey(Runtime::WellKnownSymbols::ToStringTag), makeString("RegExp String Iterator"));
    realm->setIteratorPrototype(prototype);
    return prototype;
}

// =============================================================================
// The Symbol.* protocol
// =============================================================================

// RegExp.prototype[Symbol.match](string)
Value symbolMatch(RegExpPrototype* realm, const FunctionCallInfo& info) {
    VM& vm = runningVM();
    const Value regexp = thisObject(info, "[Symbol.match]");
    const Value input = toStringValue(vm, info.argument(0));
    const std::string flags = textOf(toStringValue(vm, vm.getMember(regexp, "flags")));
    if (!hasFlag(flags, 'g')) return regExpExec(vm, realm, regexp, input);

    const bool unicode = hasFlag(flags, 'u') || hasFlag(flags, 'v');
    setLastIndex(vm, regexp, 0);
    std::vector<Value> matches;
    for (;;) {
        const Value result = regExpExec(vm, realm, regexp, input);
        if (result.isNull()) break;
        const Value matched = toStringValue(vm, elementOf(vm, result, 0));
        matches.push_back(matched);
        if (textOf(matched).empty()) stepPastEmptyMatch(vm, regexp, input.asString(), unicode);
    }
    if (matches.empty()) return Value::null();
    return Value::object(new Runtime::Array(std::move(matches)));
}

// RegExp.prototype[Symbol.matchAll](string)
Value symbolMatchAll(RegExpPrototype* realm, const FunctionCallInfo& info) {
    VM& vm = runningVM();
    const Value regexp = thisObject(info, "[Symbol.matchAll]");
    const Value input = toStringValue(vm, info.argument(0));
    const Value species = speciesConstructor(vm, regexp);
    const Value flagsValue = toStringValue(vm, vm.getMember(regexp, "flags"));
    const std::string flags = textOf(flagsValue);
    const Value matcher = constructSpecies(vm, realm, species, regexp, flagsValue);
    const double lastIndex = toLength(vm, vm.getMember(regexp, "lastIndex"));
    setLastIndex(vm, matcher, lastIndex);
    auto* iterator = new RegExpStringIterator(matcher, input, hasFlag(flags, 'g'),
                                              hasFlag(flags, 'u') || hasFlag(flags, 'v'));
    iterator->setPrototype(iteratorPrototype(vm, realm));
    return Value::object(iterator);
}

// RegExp.prototype[Symbol.replace](string, replaceValue)
Value symbolReplace(RegExpPrototype* realm, const FunctionCallInfo& info) {
    VM& vm = runningVM();
    const Value regexp = thisObject(info, "[Symbol.replace]");
    const Value input = toStringValue(vm, info.argument(0));
    const String* text = input.asString();
    const size_t length = text->length();
    Value replaceValue = info.argument(1);
    const bool functional = isCallableValue(replaceValue);
    if (!functional) replaceValue = toStringValue(vm, replaceValue);
    const std::string flags = textOf(toStringValue(vm, vm.getMember(regexp, "flags")));
    const bool global = hasFlag(flags, 'g');
    const bool unicode = hasFlag(flags, 'u') || hasFlag(flags, 'v');
    if (global) setLastIndex(vm, regexp, 0);

    std::vector<Value> results;
    for (;;) {
        const Value result = regExpExec(vm, realm, regexp, input);
        if (result.isNull()) break;
        results.push_back(result);
        if (!global) break;
        const Value matched = toStringValue(vm, elementOf(vm, result, 0));
        if (textOf(matched).empty()) stepPastEmptyMatch(vm, regexp, text, unicode);
    }

    std::string accumulated;
    size_t nextSourcePosition = 0;
    for (const Value& result : results) {
        const double resultLength = toLength(vm, vm.getMember(result, "length"));
        const size_t captureCount = resultLength > 1 ? static_cast<size_t>(std::min(resultLength - 1, 65535.0)) : 0;
        const Value matched = toStringValue(vm, elementOf(vm, result, 0));
        const size_t matchLength = matched.asString()->length();
        const double index = toIntegerOrInfinity(vm, vm.getMember(result, "index"));
        const size_t position = index <= 0 ? 0 : index >= static_cast<double>(length) ? length : static_cast<size_t>(index);
        std::vector<Value> captures;
        captures.reserve(captureCount);
        for (size_t n = 1; n <= captureCount; ++n) {
            Value capture = elementOf(vm, result, n);
            if (!capture.isUndefined()) capture = toStringValue(vm, capture);
            captures.push_back(capture);
        }
        const Value namedCaptures = vm.getMember(result, "groups");

        std::string replacement;
        if (functional) {
            std::vector<Value> args;
            args.reserve(captureCount + 4);
            args.push_back(matched);
            args.insert(args.end(), captures.begin(), captures.end());
            args.push_back(Value::number(static_cast<double>(position)));
            args.push_back(input);
            if (!namedCaptures.isUndefined()) args.push_back(namedCaptures);
            const Value replaced = vm.executeCallback(static_cast<Runtime::Function*>(replaceValue.asObject()),
                                                      Value::undefined(), args);
            replacement = textOf(toStringValue(vm, replaced));
        } else {
            if (namedCaptures.isNull()) throwType("Cannot convert null to object");
            replacement = substitution(vm, textOf(matched), matchLength, text, position, captures, namedCaptures,
                                       textOf(replaceValue));
        }
        if (position >= nextSourcePosition) {
            appendText(accumulated, unitsOf(text, nextSourcePosition, position));
            appendText(accumulated, replacement);
            nextSourcePosition = position + matchLength;
        }
    }
    if (results.empty()) return input;
    if (nextSourcePosition >= length) return makeString(accumulated);
    appendText(accumulated, unitsOf(text, nextSourcePosition, length));
    return makeString(accumulated);
}

// RegExp.prototype[Symbol.search](string)
Value symbolSearch(RegExpPrototype* realm, const FunctionCallInfo& info) {
    VM& vm = runningVM();
    const Value regexp = thisObject(info, "[Symbol.search]");
    const Value input = toStringValue(vm, info.argument(0));
    const Value previous = vm.getMember(regexp, "lastIndex");
    if (!sameValue(previous, Value::number(0))) setLastIndex(vm, regexp, 0);
    const Value result = regExpExec(vm, realm, regexp, input);
    const Value current = vm.getMember(regexp, "lastIndex");
    if (!sameValue(current, previous)) setOrThrow(vm, regexp, "lastIndex", previous);
    if (result.isNull()) return Value::number(-1);
    return vm.getMember(result, "index");
}

// RegExp.prototype[Symbol.split](string, limit)
Value symbolSplit(RegExpPrototype* realm, const FunctionCallInfo& info) {
    VM& vm = runningVM();
    const Value regexp = thisObject(info, "[Symbol.split]");
    const Value input = toStringValue(vm, info.argument(0));
    const String* text = input.asString();
    const Value species = speciesConstructor(vm, regexp);
    const std::string flags = textOf(toStringValue(vm, vm.getMember(regexp, "flags")));
    const bool unicode = hasFlag(flags, 'u') || hasFlag(flags, 'v');
    const Value splitter = constructSpecies(vm, realm, species, regexp, makeString(hasFlag(flags, 'y') ? flags : flags + "y"));

    std::vector<Value> parts;
    double limit = 4294967295.0;
    if (!info.argument(1).isUndefined()) {
        const double number = toNumber(vm, info.argument(1));
        limit = std::isfinite(number) ? std::fmod(std::trunc(number), 4294967296.0) : 0;
        if (limit < 0) limit += 4294967296.0;
    }
    if (limit == 0) return Value::object(new Runtime::Array(std::move(parts)));
    const size_t size = text->length();
    if (size == 0) {
        if (regExpExec(vm, realm, splitter, input, true).isNull()) parts.push_back(input);
        return Value::object(new Runtime::Array(std::move(parts)));
    }

    size_t p = 0;
    size_t q = 0;
    // A splitter made here by the realm's own constructor is sticky and
    // nothing a script can see: the engine looks for the next match itself,
    // instead of one sticky attempt per position. One that a species
    // constructor of the page returned may be any object, shared and not
    // sticky, and goes the long way.
    const bool madeHere = species.isUndefined() || species.asObject() == realm->constructor();
    RegExpObject* own = madeHere ? asRegExp(splitter) : nullptr;
    if (own && own->prototype() == realm && vm.getMember(splitter, "exec").isObject() &&
        vm.getMember(splitter, "exec").asObject() == realm->exec()) {
        std::vector<int32_t> slots;
        while (q < size && own->match(*text, q, false, slots)) {
            const size_t start = static_cast<size_t>(slots[0]);
            const size_t end = std::min(static_cast<size_t>(slots[1]), size);
            if (start >= size) break;
            realm->recordMatch(input, slots);
            if (end == p) {
                q = static_cast<size_t>(advanceStringIndex(text, static_cast<double>(start), unicode));
                continue;
            }
            parts.push_back(makeString(unitsOf(text, p, start)));
            if (static_cast<double>(parts.size()) == limit) return Value::object(new Runtime::Array(std::move(parts)));
            p = end;
            for (uint32_t i = 1; i < own->groupCount(); ++i) {
                const int32_t from = slots[i * 2], to = slots[i * 2 + 1];
                parts.push_back(from < 0 || to < 0 ? Value::undefined()
                                                    : makeString(unitsOf(text, static_cast<size_t>(from), static_cast<size_t>(to))));
                if (static_cast<double>(parts.size()) == limit) return Value::object(new Runtime::Array(std::move(parts)));
            }
            q = p;
        }
        parts.push_back(makeString(unitsOf(text, p, size)));
        return Value::object(new Runtime::Array(std::move(parts)));
    }

    while (q < size) {
        setLastIndex(vm, splitter, static_cast<double>(q));
        const Value z = regExpExec(vm, realm, splitter, input);
        if (z.isNull()) {
            q = static_cast<size_t>(advanceStringIndex(text, static_cast<double>(q), unicode));
            continue;
        }
        const size_t e = static_cast<size_t>(std::min(toLength(vm, vm.getMember(splitter, "lastIndex")), static_cast<double>(size)));
        if (e == p) {
            q = static_cast<size_t>(advanceStringIndex(text, static_cast<double>(q), unicode));
            continue;
        }
        parts.push_back(makeString(unitsOf(text, p, q)));
        if (static_cast<double>(parts.size()) == limit) return Value::object(new Runtime::Array(std::move(parts)));
        p = e;
        const double resultLength = toLength(vm, vm.getMember(z, "length"));
        const size_t captureCount = resultLength > 1 ? static_cast<size_t>(std::min(resultLength - 1, 65535.0)) : 0;
        for (size_t i = 1; i <= captureCount; ++i) {
            parts.push_back(elementOf(vm, z, i));
            if (static_cast<double>(parts.size()) == limit) return Value::object(new Runtime::Array(std::move(parts)));
        }
        q = p;
    }
    parts.push_back(makeString(unitsOf(text, p, size)));
    return Value::object(new Runtime::Array(std::move(parts)));
}

// =============================================================================
// source, flags
// =============================================================================

// EscapeRegExpPattern: "/" and line terminators escaped so that
// `/${source}/` reads back as the same literal
std::string escapedSource(const std::string& pattern) {
    if (pattern.empty()) return "(?:)";
    std::string out;
    bool inClass = false;
    // The line terminator at pattern[i] as an escape; 0 when there is none
    const auto lineTerminator = [&pattern](size_t i, size_t& bytes) -> const char* {
        bytes = 1;
        if (pattern[i] == '\n') return "n";
        if (pattern[i] == '\r') return "r";
        if (i + 2 < pattern.size() && pattern[i] == '\xE2' && pattern[i + 1] == '\x80' &&
            (pattern[i + 2] == '\xA8' || pattern[i + 2] == '\xA9')) {
            bytes = 3;
            return pattern[i + 2] == '\xA8' ? "u2028" : "u2029";
        }
        return nullptr;
    };
    for (size_t i = 0; i < pattern.size(); ++i) {
        const char c = pattern[i];
        size_t bytes;
        if (c == '\\' && i + 1 < pattern.size()) {
            out += c;
            // An escaped line terminator is the same character as its escape
            if (const char* escape = lineTerminator(i + 1, bytes)) {
                out += escape;
                i += bytes;
            } else {
                out += pattern[++i];
            }
            continue;
        }
        if (c == '[') inClass = true;
        else if (c == ']') inClass = false;
        if (c == '/' && !inClass) {
            out += "\\/";
        } else if (const char* escape = lineTerminator(i, bytes)) {
            out += '\\';
            out += escape;
            i += bytes - 1;
        } else {
            out += c;
        }
    }
    return out;
}

// RegExp.escape: EncodeForRegExpEscape of each code point
std::string escapeForRegExp(const std::string& text) {
    static const std::string syntax = "^$\\.*+?()[]{}|/";
    static const std::string punctuators = ",-=<>#&!%:;@~'`\"";
    const auto isSpace = [](uint32_t c) {
        return c == ' ' || c == 0xA0 || c == 0xFEFF || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 ||
               c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
    };
    std::string out;
    char buffer[16];
    for (size_t i = 0; i < text.size();) {
        size_t length;
        const uint32_t c = Utf16::decodeAt(text.data(), text.size(), i, length);
        const bool first = i == 0;
        i += length;
        if (first && ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) {
            std::snprintf(buffer, sizeof buffer, "\\x%02x", c);
            out += buffer;
        } else if (c < 0x80 && syntax.find(static_cast<char>(c)) != std::string::npos) {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c == '\t') {
            out += "\\t";
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\v') {
            out += "\\v";
        } else if (c == '\f') {
            out += "\\f";
        } else if (c == '\r') {
            out += "\\r";
        } else if ((c < 0x80 && punctuators.find(static_cast<char>(c)) != std::string::npos) || isSpace(c) ||
                   (c >= 0xD800 && c <= 0xDFFF)) {
            std::snprintf(buffer, sizeof buffer, c <= 0xFF ? "\\x%02x" : "\\u%04x", c);
            out += buffer;
        } else {
            Utf16::appendWtf8(out, c);
        }
    }
    return out;
}

void defineGetter(Object* target, const std::string& key, Runtime::Function* getter) {
    PropertyDescriptor desc;
    desc.accessor = true;
    desc.getter = Value::object(getter);
    desc.attributes = PropertyAttribute::Configurable;
    target->defineProperty(key, desc);
}

// RegExp.$1 ... $9, lastMatch ($&), lastParen ($+), leftContext ($`),
// rightContext ($'), input ($_): the legacy static properties every browser
// has. They read the realm's last match; only input can be set. As the legacy
// RegExp features proposal asks, %RegExp% itself is the only receiver.
void defineLegacyStatics(Object* constructor, RegExpPrototype* realm) {
    const auto define = [constructor, realm](std::initializer_list<const char*> names, std::function<Value()> read, bool settable) {
        for (const char* name : names) {
            const auto checkReceiver = [constructor, name](const FunctionCallInfo& info) {
                const Value self = info.thisValue();
                if (!self.isObject() || self.asObject() != constructor) {
                    throwType(std::string("RegExp.") + name + " called on incompatible receiver");
                }
            };
            PropertyDescriptor desc;
            desc.accessor = true;
            desc.getter = Value::object(Runtime::retaining(
                standardFunction(std::string("get ") + name, [read, checkReceiver](const FunctionCallInfo& info) -> Value {
                    checkReceiver(info);
                    return read();
                }, 0), realm));
            if (settable) {
                desc.setter = Value::object(Runtime::retaining(
                    standardFunction(std::string("set ") + name, [realm, checkReceiver](const FunctionCallInfo& info) -> Value {
                        checkReceiver(info);
                        realm->setInputProperty(toStringValue(runningVM(), info.argument(0)));
                        return Value::undefined();
                    }, 1), realm));
            }
            desc.attributes = PropertyAttribute::Configurable;
            constructor->defineProperty(name, desc);
        }
    };
    // The text of a group of the last match, "" for one that took no part
    const auto group = [realm](size_t index) -> Value {
        const std::vector<int32_t>& slots = realm->lastSlots();
        if (index * 2 + 1 >= slots.size() || slots[index * 2] < 0 || slots[index * 2 + 1] < 0) return makeString("");
        return makeString(unitsOf(realm->lastInput().asString(), static_cast<size_t>(slots[index * 2]),
                                  static_cast<size_t>(slots[index * 2 + 1])));
    };
    static constexpr const char* kGroups[] = {"$1", "$2", "$3", "$4", "$5", "$6", "$7", "$8", "$9"};
    for (size_t i = 0; i < 9; ++i) define({kGroups[i]}, [group, i] { return group(i + 1); }, false);
    define({"lastMatch", "$&"}, [group] { return group(0); }, false);
    define({"lastParen", "$+"}, [realm, group]() -> Value {
        const size_t groups = realm->lastSlots().size() / 2;
        return groups > 1 ? group(groups - 1) : makeString("");
    }, false);
    define({"leftContext", "$`"}, [realm]() -> Value {
        const std::vector<int32_t>& slots = realm->lastSlots();
        return makeString(slots.empty() ? std::string() : unitsOf(realm->lastInput().asString(), 0, static_cast<size_t>(slots[0])));
    }, false);
    define({"rightContext", "$'"}, [realm]() -> Value {
        const std::vector<int32_t>& slots = realm->lastSlots();
        if (slots.empty()) return makeString("");
        const String* text = realm->lastInput().asString();
        return makeString(unitsOf(text, static_cast<size_t>(slots[1]), text->length()));
    }, false);
    define({"input", "$_"}, [realm]() -> Value {
        return realm->inputProperty().isUndefined() ? makeString("") : realm->inputProperty();
    }, true);
}

} // namespace

// =============================================================================
// RegExpBuiltin
// =============================================================================

bool RegExpBuiltin::isRegExp(VM& vm, const Value& value) { return isRegExpValue(vm, value); }

Value RegExpBuiltin::create(VM& vm, const Value& pattern, const Value& flags) {
    const Value global = vm.getGlobal("RegExp");
    auto* constructor = global.isObject() ? dynamic_cast<RegExpConstructor*>(global.asObject()) : nullptr;
    RegExpPrototype* realm = constructor ? constructor->realm() : nullptr;
    if (!realm) {
        // The page replaced the global: a %RegExp% of its own stands in
        auto* prototype = static_cast<RegExpPrototype*>(createRegExpPrototype());
        prototype->setPrototype(vm.intrinsic(VM::Intrinsic::Object));
        createConstructor(prototype);
        realm = prototype;
    }
    // The pattern is the argument as a string, also when it is a RegExp
    // (one whose Symbol method was removed gives "/source/flags")
    const Value source = pattern.isUndefined() ? pattern : toStringValue(vm, pattern);
    return constructRegExp(vm, realm, source, flags, false);
}

Runtime::Function* RegExpBuiltin::createConstructor(Object* prototype) {
    auto* realm = static_cast<RegExpPrototype*>(prototype);
    auto* constructor = new RegExpConstructor([realm](const FunctionCallInfo& info) -> Value {
        VM& vm = runningVM();
        const Value pattern = info.argument(0);
        const Value flags = info.argument(1);
        const bool patternIsRegExp = isRegExpValue(vm, pattern);
        // `new` arrives with a fresh object inheriting from RegExp.prototype; a plain call does not
        const Value self = info.thisValue();
        const bool constructing = self.isObject() && !asRegExp(self) && self.asObject()->prototype() == realm;
        if (!constructing && patternIsRegExp && flags.isUndefined()) {
            const Value patternConstructor = vm.getMember(pattern, "constructor");
            if (patternConstructor.isObject() && patternConstructor.asObject() == realm->constructor()) return pattern;
        }
        return constructRegExp(vm, realm, pattern, flags, patternIsRegExp);
    }, realm);
    realm->setConstructor(constructor);
    defineConstant(constructor, "prototype", Value::object(realm));
    defineHidden(realm, "constructor", Value::object(constructor));

    defineGetter(constructor, symbolKey(Runtime::WellKnownSymbols::Species),
                 standardFunction("get [Symbol.species]", [](const FunctionCallInfo& info) -> Value {
                     return info.thisValue();
                 }, 0));

    defineStandardMethod(constructor, "escape", [](const FunctionCallInfo& info) -> Value {
        const Value text = info.argument(0);
        if (!text.isString()) throwType("RegExp.escape requires a string");
        return makeString(escapeForRegExp(textOf(text)));
    }, 1);
    defineLegacyStatics(constructor, realm);
    return constructor;
}

Object* RegExpBuiltin::createRegExpPrototype() {
    auto* proto = new RegExpPrototype();
    RegExpPrototype* realm = proto;

    realm->setExec(Runtime::retaining(defineStandardMethod(proto, "exec", [](const FunctionCallInfo& info) -> Value {
        VM& vm = runningVM();
        RegExpObject* regexp = asRegExp(info.thisValue());
        if (!regexp) throwType("RegExp.prototype.exec called on a value that is not a RegExp");
        return builtinExec(vm, regexp, toStringValue(vm, info.argument(0)));
    }, 1), realm));

    Runtime::retaining(defineStandardMethod(proto, "test", [realm](const FunctionCallInfo& info) -> Value {
        VM& vm = runningVM();
        const Value regexp = thisObject(info, ".test");
        return Value::boolean(!regExpExec(vm, realm, regexp, toStringValue(vm, info.argument(0)), true).isNull());
    }, 1), realm);

    defineStandardMethod(proto, "toString", [](const FunctionCallInfo& info) -> Value {
        VM& vm = runningVM();
        const Value regexp = thisObject(info, ".toString");
        std::string out = "/";
        appendText(out, textOf(toStringValue(vm, vm.getMember(regexp, "source"))));
        out += '/';
        appendText(out, textOf(toStringValue(vm, vm.getMember(regexp, "flags"))));
        return makeString(out);
    }, 0);

    // compile(pattern, flags) (Annex B). As the legacy RegExp features proposal
    // asks, not for a subclass's instances nor another global's.
    Runtime::retaining(defineStandardMethod(proto, "compile", [realm](const FunctionCallInfo& info) -> Value {
        VM& vm = runningVM();
        const Value self = info.thisValue();
        RegExpObject* regexp = asRegExp(self);
        if (!regexp) throwType("RegExp.prototype.compile called on a value that is not a RegExp");
        if (regexp->prototype() != realm) {
            throwType("RegExp.prototype.compile called on an instance of another RegExp class");
        }
        const Value source = info.argument(0);
        const Value flagsValue = info.argument(1);
        std::string pattern;
        std::string flags;
        if (RegExpObject* other = asRegExp(source)) {
            if (!flagsValue.isUndefined()) throwType("Invalid regular expression flags");
            pattern = other->pattern();
            flags = other->flags();
        } else {
            if (!source.isUndefined()) pattern = textOf(toStringValue(vm, source));
            if (!flagsValue.isUndefined()) flags = textOf(toStringValue(vm, flagsValue));
        }
        throwIfInvalid(pattern, flags);
        regexp->initialize(pattern, flags);
        setLastIndex(vm, self, 0);
        return self;
    }, 2), realm);

    // The flag accessors read the receiver's [[OriginalFlags]]; on
    // RegExp.prototype itself they are undefined
    const auto flagGetter = [proto, realm](const char* name, bool (RegExpObject::*read)() const) {
        defineGetter(proto, name, Runtime::retaining(standardFunction(std::string("get ") + name,
            [realm, read, name](const FunctionCallInfo& info) -> Value {
                const Value self = info.thisValue();
                if (RegExpObject* regexp = asRegExp(self)) return Value::boolean((regexp->*read)());
                if (self.isObject() && self.asObject() == realm) return Value::undefined();
                throwType(std::string("RegExp.prototype.") + name + " getter called on a value that is not a RegExp");
            }, 0), realm));
    };
    flagGetter("dotAll", &RegExpObject::dotAll);
    flagGetter("global", &RegExpObject::global);
    flagGetter("hasIndices", &RegExpObject::hasIndices);
    flagGetter("ignoreCase", &RegExpObject::ignoreCase);
    flagGetter("multiline", &RegExpObject::multiline);
    flagGetter("sticky", &RegExpObject::sticky);
    flagGetter("unicode", &RegExpObject::unicode);
    flagGetter("unicodeSets", &RegExpObject::unicodeSets);

    // flags: built from the properties, so that a subclass's own count
    defineGetter(proto, "flags", standardFunction("get flags", [](const FunctionCallInfo& info) -> Value {
        VM& vm = runningVM();
        const Value self = info.thisValue();
        if (!isObjectValue(self)) throwType("RegExp.prototype.flags getter called on a value that is not an object");
        static constexpr std::pair<const char*, char> kFlags[] = {
            {"hasIndices", 'd'}, {"global", 'g'}, {"ignoreCase", 'i'}, {"multiline", 'm'},
            {"dotAll", 's'}, {"unicode", 'u'}, {"unicodeSets", 'v'}, {"sticky", 'y'}};
        std::string out;
        for (const auto& [name, letter] : kFlags) {
            if (vm.getMember(self, name).toBoolean()) out += letter;
        }
        return makeString(out);
    }, 0));

    defineGetter(proto, "source", Runtime::retaining(standardFunction("get source",
        [realm](const FunctionCallInfo& info) -> Value {
            const Value self = info.thisValue();
            if (RegExpObject* regexp = asRegExp(self)) return makeString(escapedSource(regexp->pattern()));
            if (self.isObject() && self.asObject() == realm) return makeString("(?:)");
            throwType("RegExp.prototype.source getter called on a value that is not a RegExp");
        }, 0), realm));

    const auto protocol = [proto, realm](const char* name, uint32_t symbol,
                                         Value (*method)(RegExpPrototype*, const FunctionCallInfo&), size_t arity) {
        Runtime::retaining(defineStandardMethod(proto, name, [realm, method](const FunctionCallInfo& info) -> Value {
            return method(realm, info);
        }, arity, symbolKey(symbol)), realm);
    };
    protocol("[Symbol.match]", Runtime::WellKnownSymbols::Match, symbolMatch, 1);
    protocol("[Symbol.matchAll]", Runtime::WellKnownSymbols::MatchAll, symbolMatchAll, 1);
    protocol("[Symbol.replace]", Runtime::WellKnownSymbols::Replace, symbolReplace, 2);
    protocol("[Symbol.search]", Runtime::WellKnownSymbols::Search, symbolSearch, 1);
    protocol("[Symbol.split]", Runtime::WellKnownSymbols::Split, symbolSplit, 2);

    return proto;
}

} // namespace Zepra::Builtins
