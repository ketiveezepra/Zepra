// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file intl_bindings.cpp
 * @brief The global Intl object (ECMA-402)
 *
 * Script-facing Intl: NumberFormat, DateTimeFormat, Collator, PluralRules,
 * ListFormat, RelativeTimeFormat, Segmenter, DisplayNames and Locale, plus
 * Intl.getCanonicalLocales and Intl.supportedValuesOf. This file reads and
 * checks the options as the specification says and keeps the resolved
 * options in the objects; the formatting itself and the locale data are in
 * intl.cpp, intl_number.cpp, intl_datetime.cpp and intl_text.cpp. A service
 * resolves to, and reports, only locales its tables have.
 */

#include "builtins/intl_bindings.hpp"
#include "builtins/intl.hpp"
#include "builtins/intl_datetime.hpp"
#include "builtins/intl_number.hpp"
#include "builtins/intl_text.hpp"
#include "builtins/builtin_helpers.hpp"
#include "builtins/date.hpp"
#include "builtins/list_iterator.hpp"
#include "runtime/builtins_api/bigint_object.hpp"
#include "runtime/execution/js_error.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/well_known_symbols.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <functional>
#include <optional>
#include <tuple>

namespace Zepra::Builtins {

using Runtime::Array;
using Runtime::Context;
using Runtime::FunctionCallInfo;
using Runtime::JSError;
namespace Core = Zepra::IntlCore;
using Core::Service;

namespace {

// ---- values --------------------------------------------------------------------

Value member(const Value& object, const std::string& name) {
    if (!object.isObject()) return Value::undefined();
    if (Runtime::VM* vm = Runtime::VM::current()) return vm->getMember(object, name);
    return object.asObject()->get(name);
}

// ToString; an object is asked through its own toString
std::string stringOf(const Value& v) {
    if (v.isSymbol()) throw JSError("TypeError", "Cannot convert a Symbol value to a string");
    if (v.isObject() && !v.isBigInt()) {
        if (Runtime::VM* vm = Runtime::VM::current()) return vm->toPrimitiveValue(v, true).toString();
    }
    return v.toString();
}

Value primitiveNumeric(const Value& v) {
    if (v.isObject() && !v.isBigInt()) {
        if (Runtime::VM* vm = Runtime::VM::current()) return vm->toPrimitiveValue(v, false);
    }
    return v;
}

// ToNumber
double numberOf(const Value& v) {
    const Value primitive = primitiveNumeric(v);
    if (primitive.isBigInt()) throw JSError("TypeError", "Cannot convert a BigInt value to a number");
    if (primitive.isSymbol()) throw JSError("TypeError", "Cannot convert a Symbol value to a number");
    return primitive.toNumber();
}

// ToIntlMathematicalValue: a BigInt or a decimal string keeps all its digits
Core::Decimal decimalOf(const Value& v) {
    const Value primitive = primitiveNumeric(v);
    Core::Decimal d;
    if (primitive.isBigInt()) {
        if (Core::Decimal::fromString(primitive.asBigInt()->toString(10), d)) return d;
    } else if (primitive.isString()) {
        if (Core::Decimal::fromString(primitive.toString(), d)) return d;
    }
    if (primitive.isSymbol()) throw JSError("TypeError", "Cannot convert a Symbol value to a number");
    return Core::Decimal::fromDouble(primitive.toNumber());
}

Value makeArray(const std::vector<std::string>& items) {
    std::vector<Value> values;
    values.reserve(items.size());
    for (const auto& s : items) values.push_back(makeString(s));
    return Value::object(new Array(std::move(values)));
}

Value partsArray(const std::vector<Core::Part>& parts) {
    std::vector<Value> values;
    for (const auto& [type, value] : parts) {
        auto* part = new Object();
        part->set("type", makeString(type));
        part->set("value", makeString(value));
        values.push_back(Value::object(part));
    }
    return Value::object(new Array(std::move(values)));
}

Value rangePartsArray(const std::vector<Core::RangePart>& parts) {
    std::vector<Value> values;
    for (const Core::RangePart& p : parts) {
        auto* part = new Object();
        part->set("type", makeString(p.type));
        part->set("value", makeString(p.value));
        part->set("source", makeString(p.source));
        values.push_back(Value::object(part));
    }
    return Value::object(new Array(std::move(values)));
}

template <typename Parts>
std::string joinParts(const Parts& parts) {
    std::string out;
    for (const auto& p : parts) out += std::get<1>(p);
    return out;
}

std::string joinRange(const std::vector<Core::RangePart>& parts) {
    std::string out;
    for (const Core::RangePart& p : parts) out += p.value;
    return out;
}

void defineGetter(Object* target, const std::string& name, Runtime::BuiltinFn fn) {
    Runtime::PropertyDescriptor desc;
    desc.accessor = true;
    desc.getter = Value::object(new Function("get " + name, std::move(fn), 0));
    desc.attributes = Runtime::PropertyAttribute::Configurable;
    target->defineProperty(name, desc);
}

// ---- options (ECMA-402 9.2) -------------------------------------------------------

// GetOptionsObject / CoerceOptionsToObject: undefined and primitives have no options
Value optionsObject(const Value& options) {
    if (options.isNull()) throw JSError("TypeError", "Cannot convert null to an object");
    return options.isObject() && !options.isBigInt() ? options : Value::undefined();
}

bool isOneOf(const std::string& value, const char* list) {
    const std::vector<std::string> items = Core::splitList(list);
    return std::find(items.begin(), items.end(), value) != items.end();
}

// GetOption for strings: `allowed` is "a|b|c", or null for any string
std::string stringOption(const Value& options, const char* name, const char* allowed, const std::string& fallback) {
    const Value v = member(options, name);
    if (v.isUndefined()) return fallback;
    const std::string text = stringOf(v);
    if (allowed && !isOneOf(text, allowed)) {
        throw JSError("RangeError", "Value " + text + " out of range for Intl option \"" + name + "\"");
    }
    return text;
}

// GetOption for booleans: -1 when absent
int booleanOption(const Value& options, const char* name) {
    const Value v = member(options, name);
    return v.isUndefined() ? -1 : v.toBoolean() ? 1 : 0;
}

// DefaultNumberOption
int numberOption(const Value& v, const char* name, int minimum, int maximum, int fallback) {
    if (v.isUndefined()) return fallback;
    const double d = numberOf(v);
    if (std::isnan(d) || d < minimum || d > maximum) {
        throw JSError("RangeError", std::string(name) + " value is out of range.");
    }
    return static_cast<int>(std::floor(d));
}

// A value of a Unicode extension keyword: groups of three to eight letters or digits
bool isKeywordType(const std::string& text) {
    size_t run = 0;
    for (char c : text) {
        if (c == '-') {
            if (run < 3) return false;
            run = 0;
            continue;
        }
        const bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (!alnum || ++run > 8) return false;
    }
    return run >= 3;
}

class LocaleObject : public Object {
public:
    Core::LocaleId id;
};

std::string canonicalTag(const std::string& tag) {
    Core::LocaleId id;
    if (!Core::parseLocale(tag, id)) throw JSError("RangeError", "Incorrect locale information provided");
    return id.toString();
}

// CanonicalizeLocaleList
std::vector<std::string> localeList(const Value& locales) {
    std::vector<std::string> out;
    auto add = [&out](const Value& item) {
        std::string tag;
        if (item.isString()) {
            tag = canonicalTag(item.toString());
        } else if (item.isObject() && !item.isBigInt()) {
            if (auto* locale = dynamic_cast<LocaleObject*>(item.asObject())) tag = locale->id.toString();
            else tag = canonicalTag(stringOf(item));
        } else {
            throw JSError("TypeError", "A locale must be a string or an object");
        }
        if (std::find(out.begin(), out.end(), tag) == out.end()) out.push_back(tag);
    };
    if (locales.isUndefined()) return out;
    if (locales.isNull()) throw JSError("TypeError", "Cannot convert null to an object");
    if (locales.isString() || (locales.isObject() && dynamic_cast<LocaleObject*>(locales.asObject()))) {
        add(locales);
        return out;
    }
    if (!locales.isObject() || locales.isBigInt()) return out;   // a number or boolean has no elements
    if (auto* array = dynamic_cast<Array*>(locales.asObject())) {
        for (size_t i = 0; i < array->length(); ++i) add(array->at(i));
        return out;
    }
    const Value length = member(locales, "length");
    const double n = length.isUndefined() ? 0 : numberOf(length);
    for (double i = 0; i < n && i < 4294967295.0; ++i) {
        const Value item = member(locales, std::to_string(static_cast<unsigned long long>(i)));
        if (!item.isUndefined()) add(item);
    }
    return out;
}

// base + "-u-key-value..." for the keywords the locale itself asked for and got
std::string withKeywords(const std::string& base, std::vector<std::pair<std::string, std::string>> keywords) {
    if (keywords.empty()) return base;
    std::sort(keywords.begin(), keywords.end());
    std::string out = base + "-u";
    for (const auto& [key, value] : keywords) {
        out += "-" + key;
        if (!value.empty() && value != "true") out += "-" + value;
    }
    return out;
}

void checkLocaleMatcher(const Value& options) { stringOption(options, "localeMatcher", "lookup|best fit", "best fit"); }

// The numbering system: the option, else the locale's -u-nu-, else the locale's default.
// `keywords` gets nu when the locale's own request is the one that is used.
std::string resolveNumberingSystem(const Value& options, const Core::ResolvedLocale& resolved,
                                   const std::string& fallback,
                                   std::vector<std::pair<std::string, std::string>>& keywords) {
    const Value option = member(options, "numberingSystem");
    std::string requested;
    if (!option.isUndefined()) {
        requested = stringOf(option);
        if (!isKeywordType(requested)) throw JSError("RangeError", "Invalid numberingSystem: " + requested);
        std::transform(requested.begin(), requested.end(), requested.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    }
    const std::string* extension = resolved.requested.keyword("nu");
    const bool extensionKnown = extension && Core::isNumberingSystem(*extension);
    if (!requested.empty() && Core::isNumberingSystem(requested)) {
        if (extensionKnown && *extension == requested) keywords.emplace_back("nu", requested);
        return requested;
    }
    if (extensionKnown) {
        keywords.emplace_back("nu", *extension);
        return *extension;
    }
    return fallback;
}

// ---- Intl objects ---------------------------------------------------------------------

// An Intl object whose format or compare getter hands out one bound function
class BoundHolder : public Object {
public:
    Value bound() const { return bound_.empty() ? Value::undefined() : bound_[0]; }
    void setBound(const Value& fn) {
        bound_.assign(1, fn);
        gcWrite(fn);
    }
    void trace(Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.values(bound_);
    }

private:
    std::vector<Value> bound_;
};

class NumberFormatObject : public BoundHolder {
public:
    Core::NumberOptions options;
    std::string locale;
};

class DateTimeFormatObject : public BoundHolder {
public:
    Core::DateTimeFormatter formatter;
    std::string locale;
};

class CollatorObject : public BoundHolder {
public:
    Core::CollatorOptions options;
    std::string locale;
};

class PluralRulesObject : public Object {
public:
    Core::NumberOptions digits;
    std::string locale;
    bool ordinal = false;
};

class ListFormatObject : public Object {
public:
    Core::ListOptions options;
};

class RelativeTimeFormatObject : public Object {
public:
    Core::RelativeTimeOptions options;
};

class SegmenterObject : public Object {
public:
    std::string locale;
    std::string granularity = "grapheme";
};

class DisplayNamesObject : public Object {
public:
    std::string locale, type, style = "long", fallback = "code", languageDisplay = "dialect";
};

template <typename T>
T* thisAs(const FunctionCallInfo& info, const char* what) {
    T* object = info.thisValue().isObject() ? dynamic_cast<T*>(info.thisValue().asObject()) : nullptr;
    if (!object) throw JSError("TypeError", std::string("Method ") + what + " called on incompatible receiver");
    return object;
}

// An accessor on `proto` that returns a function bound to the object, the same one each time
template <typename T>
void defineBoundGetter(Object* proto, const char* name, size_t arity,
                       std::function<Value(T*, const FunctionCallInfo&)> body) {
    defineGetter(proto, name, [name, arity, body](const FunctionCallInfo& info) -> Value {
        T* self = thisAs<T>(info, name);
        if (self->bound().isUndefined()) {
            auto* fn = Runtime::retaining(new Function("", [self, body](const FunctionCallInfo& call) -> Value {
                return body(self, call);
            }, arity), self);
            self->setBound(Value::object(fn));
        }
        return self->bound();
    });
}

// ---- NumberFormat -------------------------------------------------------------------------

// SetNumberFormatDigitOptions
void readDigitOptions(const Value& options, Core::NumberOptions& o, int minFractionDefault, int maxFractionDefault) {
    o.minimumIntegerDigits = numberOption(member(options, "minimumIntegerDigits"), "minimumIntegerDigits", 1, 21, 1);
    const Value minFraction = member(options, "minimumFractionDigits");
    const Value maxFraction = member(options, "maximumFractionDigits");
    const Value minSignificant = member(options, "minimumSignificantDigits");
    const Value maxSignificant = member(options, "maximumSignificantDigits");
    o.roundingIncrement = numberOption(member(options, "roundingIncrement"), "roundingIncrement", 1, 5000, 1);
    static const int increments[] = {1, 2, 5, 10, 20, 25, 50, 100, 200, 250, 500, 1000, 2000, 2500, 5000};
    if (std::find(std::begin(increments), std::end(increments), o.roundingIncrement) == std::end(increments)) {
        throw JSError("RangeError", "roundingIncrement value is out of range.");
    }
    o.roundingMode = stringOption(options, "roundingMode",
                                  "ceil|floor|expand|trunc|halfCeil|halfFloor|halfExpand|halfTrunc|halfEven", "halfExpand");
    const std::string priority = stringOption(options, "roundingPriority", "auto|morePrecision|lessPrecision", "auto");
    o.trailingZeroDisplay = stringOption(options, "trailingZeroDisplay", "auto|stripIfInteger", "auto");
    if (o.roundingIncrement != 1) maxFractionDefault = minFractionDefault;

    const bool hasSignificant = !minSignificant.isUndefined() || !maxSignificant.isUndefined();
    const bool hasFraction = !minFraction.isUndefined() || !maxFraction.isUndefined();
    bool needSignificant = true, needFraction = true;
    if (priority == "auto") {
        needSignificant = hasSignificant;
        if (needSignificant || (!hasFraction && o.notation == "compact")) needFraction = false;
    }
    if (needSignificant) {
        if (hasSignificant) {
            o.minimumSignificantDigits = numberOption(minSignificant, "minimumSignificantDigits", 1, 21, 1);
            o.maximumSignificantDigits = numberOption(maxSignificant, "maximumSignificantDigits",
                                                      o.minimumSignificantDigits, 21, 21);
        } else {
            o.minimumSignificantDigits = 1;
            o.maximumSignificantDigits = 21;
        }
    }
    if (needFraction) {
        if (hasFraction) {
            const int min = numberOption(minFraction, "minimumFractionDigits", 0, 100, -1);
            const int max = numberOption(maxFraction, "maximumFractionDigits", 0, 100, -1);
            if (min < 0) {
                o.maximumFractionDigits = max;
                o.minimumFractionDigits = std::min(minFractionDefault, max);
            } else if (max < 0) {
                o.minimumFractionDigits = min;
                o.maximumFractionDigits = std::max(maxFractionDefault, min);
            } else {
                if (min > max) throw JSError("RangeError", "maximumFractionDigits value is out of range.");
                o.minimumFractionDigits = min;
                o.maximumFractionDigits = max;
            }
        } else {
            o.minimumFractionDigits = minFractionDefault;
            o.maximumFractionDigits = maxFractionDefault;
        }
    }
    if (!needSignificant && !needFraction) {
        // Compact notation without digit options: whole numbers, but two digits of small ones
        o.minimumFractionDigits = 0;
        o.maximumFractionDigits = 0;
        o.minimumSignificantDigits = 1;
        o.maximumSignificantDigits = 2;
        o.roundingType = "morePrecision";
        o.roundingPriority = "morePrecision";
    } else if (priority == "morePrecision" || priority == "lessPrecision") {
        o.roundingType = priority;
        o.roundingPriority = priority;
    } else {
        o.roundingType = hasSignificant ? "significantDigits" : "fractionDigits";
        o.roundingPriority = "auto";
    }
    if (o.roundingIncrement != 1) {
        if (o.roundingType != "fractionDigits") {
            throw JSError("TypeError", "roundingIncrement cannot be used with significant digits or a rounding priority");
        }
        if (o.maximumFractionDigits != o.minimumFractionDigits) {
            throw JSError("RangeError", "With roundingIncrement, maximumFractionDigits and minimumFractionDigits must be equal");
        }
    }
}

// InitializeNumberFormat: the resolved options and the locale that is reported
Core::NumberOptions readNumberFormat(const Value& locales, const Value& optionsValue, std::string& locale) {
    const std::vector<std::string> requested = localeList(locales);
    const Value options = optionsObject(optionsValue);
    checkLocaleMatcher(options);
    const Core::ResolvedLocale resolved = Core::resolveLocale(Service::NumberFormat, requested);
    Core::NumberOptions o;
    o.locale = resolved.dataLocale;
    std::vector<std::pair<std::string, std::string>> keywords;
    o.numberingSystem = resolveNumberingSystem(options, resolved, Core::defaultNumberingSystem(o.locale), keywords);
    locale = withKeywords(resolved.dataLocale, keywords);

    o.style = stringOption(options, "style", "decimal|percent|currency|unit", "decimal");
    const Value currency = member(options, "currency");
    if (!currency.isUndefined()) {
        std::string code = stringOf(currency);
        const bool wellFormed = code.size() == 3 && std::all_of(code.begin(), code.end(), [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        });
        if (!wellFormed) throw JSError("RangeError", "Invalid currency code: " + code);
        std::transform(code.begin(), code.end(), code.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        if (o.style == "currency") o.currency = code;
    } else if (o.style == "currency") {
        throw JSError("TypeError", "Currency code is required with currency style.");
    }
    const std::string currencyDisplay = stringOption(options, "currencyDisplay", "code|symbol|narrowSymbol|name", "symbol");
    const std::string currencySign = stringOption(options, "currencySign", "standard|accounting", "standard");
    const Value unit = member(options, "unit");
    if (!unit.isUndefined()) {
        const std::string id = stringOf(unit);
        if (!Core::isWellFormedUnit(id)) throw JSError("RangeError", "Invalid unit argument for Intl.NumberFormat() 'unit'");
        if (o.style == "unit") o.unit = id;
    } else if (o.style == "unit") {
        throw JSError("TypeError", "Unit is required with unit style.");
    }
    const std::string unitDisplay = stringOption(options, "unitDisplay", "short|narrow|long", "short");
    if (o.style == "currency") {
        o.currencyDisplay = currencyDisplay;
        o.currencySign = currencySign;
    }
    if (o.style == "unit") o.unitDisplay = unitDisplay;

    o.notation = stringOption(options, "notation", "standard|scientific|engineering|compact", "standard");
    int minFractionDefault = 0, maxFractionDefault = o.style == "percent" ? 0 : 3;
    if (o.style == "currency" && o.notation == "standard") {
        minFractionDefault = maxFractionDefault = Core::currencyDigits(o.currency);
    }
    readDigitOptions(options, o, minFractionDefault, maxFractionDefault);
    const std::string compactDisplay = stringOption(options, "compactDisplay", "short|long", "short");
    if (o.notation == "compact") o.compactDisplay = compactDisplay;

    // useGrouping: a boolean, or one of the strings
    const std::string groupingDefault = o.notation == "compact" ? "min2" : "auto";
    const Value grouping = member(options, "useGrouping");
    if (grouping.isUndefined()) {
        o.useGrouping = groupingDefault;
    } else if (grouping.isBoolean() && grouping.toBoolean()) {
        o.useGrouping = "always";
    } else if (!grouping.toBoolean()) {
        o.useGrouping = "false";   // false, 0, "" and null all turn grouping off
    } else {
        const std::string text = stringOf(grouping);
        if (text == "true" || text == "false") o.useGrouping = groupingDefault;
        else if (isOneOf(text, "min2|auto|always")) o.useGrouping = text;
        else throw JSError("RangeError", "Value " + text + " out of range for Intl option \"useGrouping\"");
    }
    o.signDisplay = stringOption(options, "signDisplay", "auto|never|always|exceptZero|negative", "auto");
    return o;
}

void setDigitOptions(Object* out, const Core::NumberOptions& o) {
    out->set("minimumIntegerDigits", Value::number(o.minimumIntegerDigits));
    if (o.roundingType != "significantDigits") {
        out->set("minimumFractionDigits", Value::number(o.minimumFractionDigits));
        out->set("maximumFractionDigits", Value::number(o.maximumFractionDigits));
    }
    if (o.roundingType != "fractionDigits") {
        out->set("minimumSignificantDigits", Value::number(o.minimumSignificantDigits));
        out->set("maximumSignificantDigits", Value::number(o.maximumSignificantDigits));
    }
}

void setRoundingOptions(Object* out, const Core::NumberOptions& o) {
    out->set("roundingIncrement", Value::number(o.roundingIncrement));
    out->set("roundingMode", makeString(o.roundingMode));
    out->set("roundingPriority", makeString(o.roundingPriority));
    out->set("trailingZeroDisplay", makeString(o.trailingZeroDisplay));
}

Value numberFormatResolvedOptions(const NumberFormatObject* nf) {
    const Core::NumberOptions& o = nf->options;
    auto* out = new Object();
    out->set("locale", makeString(nf->locale));
    out->set("numberingSystem", makeString(o.numberingSystem));
    out->set("style", makeString(o.style));
    if (o.style == "currency") {
        out->set("currency", makeString(o.currency));
        out->set("currencyDisplay", makeString(o.currencyDisplay));
        out->set("currencySign", makeString(o.currencySign));
    }
    if (o.style == "unit") {
        out->set("unit", makeString(o.unit));
        out->set("unitDisplay", makeString(o.unitDisplay));
    }
    setDigitOptions(out, o);
    out->set("useGrouping", o.useGrouping == "false" ? Value::boolean(false) : makeString(o.useGrouping));
    out->set("notation", makeString(o.notation));
    if (o.notation == "compact") out->set("compactDisplay", makeString(o.compactDisplay));
    out->set("signDisplay", makeString(o.signDisplay));
    setRoundingOptions(out, o);
    return Value::object(out);
}

// The two ends of formatRange: neither may be undefined or NaN
void rangeArguments(const FunctionCallInfo& info, Core::Decimal& start, Core::Decimal& end) {
    if (info.argument(0).isUndefined() || info.argument(1).isUndefined()) {
        throw JSError("TypeError", "start and end of a range are required");
    }
    start = decimalOf(info.argument(0));
    end = decimalOf(info.argument(1));
    if (start.kind == Core::Decimal::Kind::NaN || end.kind == Core::Decimal::Kind::NaN) {
        throw JSError("RangeError", "Invalid number for a range");
    }
}

// ---- DateTimeFormat --------------------------------------------------------------------------

double currentTime() {
    return static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}

// The time value to format: now for undefined; RangeError for an invalid date
double dateArgument(const Value& v) {
    double t;
    if (v.isUndefined()) {
        t = currentTime();
    } else if (v.isObject() && dynamic_cast<DateObject*>(v.asObject())) {
        t = static_cast<DateObject*>(v.asObject())->getTime();
    } else {
        t = numberOf(v);
    }
    if (!std::isfinite(t) || std::fabs(t) > 8.64e15) throw JSError("RangeError", "Invalid time value");
    return std::trunc(t) + 0.0;
}

// CreateDateTimeFormat. `required` and `defaults` are as in the specification:
// DateFields::All stands for "any" as required and "all" as defaults.
Core::DateTimeFormatter readDateTimeFormat(const Value& locales, const Value& optionsValue, DateFields required,
                                           DateFields defaults, std::string& locale) {
    const std::vector<std::string> requested = localeList(locales);
    const Value options = optionsObject(optionsValue);
    checkLocaleMatcher(options);
    const Value calendar = member(options, "calendar");
    if (!calendar.isUndefined() && !isKeywordType(stringOf(calendar))) {
        throw JSError("RangeError", "Invalid calendar: " + stringOf(calendar));
    }
    const Core::ResolvedLocale resolved = Core::resolveLocale(Service::DateTimeFormat, requested);
    Core::DateTimeOptions o;
    o.locale = resolved.dataLocale;
    std::vector<std::pair<std::string, std::string>> keywords;
    o.numberingSystem = resolveNumberingSystem(options, resolved, Core::defaultDateNumberingSystem(o.locale), keywords);
    o.hour12 = booleanOption(options, "hour12");
    o.hourCycle = stringOption(options, "hourCycle", "h11|h12|h23|h24", "");
    if (o.hour12 >= 0) {
        o.hourCycle.clear();
    } else if (o.hourCycle.empty()) {
        const std::string* hc = resolved.requested.keyword("hc");
        if (hc && isOneOf(*hc, "h11|h12|h23|h24")) {
            o.hourCycle = *hc;
            keywords.emplace_back("hc", *hc);
        }
    }
    const std::string* ca = resolved.requested.keyword("ca");
    if (ca && *ca == "gregory") keywords.emplace_back("ca", *ca);
    locale = withKeywords(resolved.dataLocale, keywords);

    const Value zone = member(options, "timeZone");
    if (zone.isUndefined()) {
        o.timeZone = Core::hostTimeZone();
    } else {
        const std::string name = stringOf(zone);
        if (!Core::canonicalTimeZone(name, o.timeZone)) throw JSError("RangeError", "Invalid time zone specified: " + name);
    }

    o.weekday = stringOption(options, "weekday", "narrow|short|long", "");
    o.era = stringOption(options, "era", "narrow|short|long", "");
    o.year = stringOption(options, "year", "2-digit|numeric", "");
    o.month = stringOption(options, "month", "2-digit|numeric|narrow|short|long", "");
    o.day = stringOption(options, "day", "2-digit|numeric", "");
    const std::string dayPeriod = stringOption(options, "dayPeriod", "narrow|short|long", "");
    o.hour = stringOption(options, "hour", "2-digit|numeric", "");
    o.minute = stringOption(options, "minute", "2-digit|numeric", "");
    o.second = stringOption(options, "second", "2-digit|numeric", "");
    o.fractionalSecondDigits = numberOption(member(options, "fractionalSecondDigits"), "fractionalSecondDigits", 1, 3, 0);
    o.timeZoneName = stringOption(options, "timeZoneName",
                                  "short|long|shortOffset|longOffset|shortGeneric|longGeneric", "");
    stringOption(options, "formatMatcher", "basic|best fit", "best fit");
    o.dateStyle = stringOption(options, "dateStyle", "full|long|medium|short", "");
    o.timeStyle = stringOption(options, "timeStyle", "full|long|medium|short", "");

    const bool dateFields = !o.weekday.empty() || !o.year.empty() || !o.month.empty() || !o.day.empty();
    const bool timeFields = !dayPeriod.empty() || !o.hour.empty() || !o.minute.empty() || !o.second.empty() ||
                            o.fractionalSecondDigits > 0;
    if (!o.dateStyle.empty() || !o.timeStyle.empty()) {
        if (dateFields || timeFields || !o.era.empty() || !o.timeZoneName.empty()) {
            throw JSError("TypeError", "dateStyle and timeStyle cannot be used with other date and time options");
        }
        if (required == DateFields::Date && !o.timeStyle.empty()) {
            throw JSError("TypeError", "timeStyle cannot be used with toLocaleDateString");
        }
        if (required == DateFields::Time && !o.dateStyle.empty()) {
            throw JSError("TypeError", "dateStyle cannot be used with toLocaleTimeString");
        }
    } else {
        bool needDefaults = true;
        if (required != DateFields::Time && dateFields) needDefaults = false;
        if (required != DateFields::Date && timeFields) needDefaults = false;
        if (needDefaults && defaults != DateFields::Time) o.year = o.month = o.day = "numeric";
        if (needDefaults && defaults != DateFields::Date) o.hour = o.minute = o.second = "numeric";
    }
    return Core::makeDateTimeFormatter(o);
}

Value dateTimeResolvedOptions(const DateTimeFormatObject* f) {
    const Core::DateTimeOptions& r = f->formatter.resolved;
    auto* out = new Object();
    out->set("locale", makeString(f->locale));
    out->set("calendar", makeString("gregory"));
    out->set("numberingSystem", makeString(r.numberingSystem));
    out->set("timeZone", makeString(r.timeZone));
    if (!r.hourCycle.empty()) {
        out->set("hourCycle", makeString(r.hourCycle));
        out->set("hour12", Value::boolean(r.hourCycle == "h11" || r.hourCycle == "h12"));
    }
    const std::pair<const char*, const std::string*> fields[] = {
        {"weekday", &r.weekday}, {"era", &r.era}, {"year", &r.year}, {"month", &r.month}, {"day", &r.day},
        {"hour", &r.hour}, {"minute", &r.minute}, {"second", &r.second},
    };
    for (const auto& [name, value] : fields) {
        if (!value->empty()) out->set(name, makeString(*value));
    }
    if (r.fractionalSecondDigits > 0) out->set("fractionalSecondDigits", Value::number(r.fractionalSecondDigits));
    if (!r.timeZoneName.empty()) out->set("timeZoneName", makeString(r.timeZoneName));
    if (!r.dateStyle.empty()) out->set("dateStyle", makeString(r.dateStyle));
    if (!r.timeStyle.empty()) out->set("timeStyle", makeString(r.timeStyle));
    return Value::object(out);
}

// ---- lists of strings -----------------------------------------------------------------------------

// StringListFromIterable: the strings an iterable yields; anything that is not a string is a TypeError
std::vector<std::string> stringList(const Value& list) {
    std::vector<std::string> out;
    if (list.isUndefined()) return out;
    auto add = [&out](const Value& item) {
        if (!item.isString()) throw JSError("TypeError", "Iterable yielded a value that is not a string");
        out.push_back(item.toString());
    };
    const bool object = list.isObject() && !list.isBigInt();
    if (!list.isString() && !object) throw JSError("TypeError", "The list is not iterable");
    if (Runtime::VM* vm = Runtime::VM::current()) {
        // The iterator protocol; a value that is not a string closes the iterator
        vm->forOf(list, [&add](const Value& item) {
            add(item);
            return true;
        });
        return out;
    }
    // Without a running VM: strings, arrays and array-likes
    if (list.isString()) {
        // A string is iterated by code point
        const std::vector<uint32_t> codePoints = Core::decodeUtf8(list.toString());
        for (size_t i = 0; i < codePoints.size(); ++i) out.push_back(Core::encodeUtf8(codePoints, i, i + 1));
        return out;
    }
    if (auto* array = dynamic_cast<Array*>(list.asObject())) {
        for (size_t i = 0; i < array->length(); ++i) add(array->at(i));
        return out;
    }
    const Value length = member(list, "length");
    if (length.isUndefined()) throw JSError("TypeError", "The list is not iterable");
    const double n = numberOf(length);
    for (double i = 0; i < n && i < 4294967295.0; ++i) {
        add(member(list, std::to_string(static_cast<unsigned long long>(i))));
    }
    return out;
}

// ---- constructors -------------------------------------------------------------------------------------

// Defines Intl.<name> with a prototype; `make(locales, options)` builds an instance
// A service that negotiates locales gets supportedLocalesOf
Object* defineService(Object* intl, Object* objectPrototype, const char* name, std::optional<Service> service,
                      size_t arity, std::function<Value(const Value&, const Value&)> make) {
    auto* proto = new Object();
    proto->setPrototype(objectPrototype);
    auto* ctor = Runtime::retaining(Runtime::createNativeFunction(name,
        [proto, make](Context*, const std::vector<Value>& args) -> Value {
            Value instance = make(args.size() > 0 ? args[0] : Value::undefined(),
                                  args.size() > 1 ? args[1] : Value::undefined());
            if (instance.isObject()) instance.asObject()->setPrototype(proto);
            return instance;
        }, arity), proto);
    defineHidden(ctor, "prototype", Value::object(proto));
    defineHidden(proto, "constructor", Value::object(ctor));
    defineHiddenReadOnly(proto, Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::ToStringTag),
                         makeString(std::string("Intl.") + name));
    if (service) {
        defineMethod(ctor, "supportedLocalesOf", [service](const FunctionCallInfo& info) -> Value {
            const std::vector<std::string> requested = localeList(info.argument(0));
            checkLocaleMatcher(optionsObject(info.argument(1)));
            return makeArray(Core::supportedLocales(*service, requested));
        }, 1);
    }
    defineHidden(intl, name, Value::object(ctor));
    return proto;
}

void installNumberFormat(Object* intl, Object* objectPrototype) {
    Object* proto = defineService(intl, objectPrototype, "NumberFormat", Service::NumberFormat, 0,
        [](const Value& locales, const Value& options) {
            std::string locale;
            const Core::NumberOptions resolved = readNumberFormat(locales, options, locale);
            auto* nf = new NumberFormatObject();
            nf->options = resolved;
            nf->locale = locale;
            return Value::object(nf);
        });
    defineBoundGetter<NumberFormatObject>(proto, "format", 1, [](NumberFormatObject* nf, const FunctionCallInfo& info) {
        return makeString(Core::formatNumber(nf->options, decimalOf(info.argument(0))));
    });
    defineMethod(proto, "formatToParts", [](const FunctionCallInfo& info) -> Value {
        auto* nf = thisAs<NumberFormatObject>(info, "formatToParts");
        return partsArray(Core::formatNumberToParts(nf->options, decimalOf(info.argument(0))));
    }, 1);
    defineMethod(proto, "formatRange", [](const FunctionCallInfo& info) -> Value {
        auto* nf = thisAs<NumberFormatObject>(info, "formatRange");
        Core::Decimal start, end;
        rangeArguments(info, start, end);
        return makeString(joinRange(Core::formatNumberRangeToParts(nf->options, start, end)));
    }, 2);
    defineMethod(proto, "formatRangeToParts", [](const FunctionCallInfo& info) -> Value {
        auto* nf = thisAs<NumberFormatObject>(info, "formatRangeToParts");
        Core::Decimal start, end;
        rangeArguments(info, start, end);
        return rangePartsArray(Core::formatNumberRangeToParts(nf->options, start, end));
    }, 2);
    defineMethod(proto, "resolvedOptions", [](const FunctionCallInfo& info) -> Value {
        return numberFormatResolvedOptions(thisAs<NumberFormatObject>(info, "resolvedOptions"));
    }, 0);
}

void installDateTimeFormat(Object* intl, Object* objectPrototype) {
    Object* proto = defineService(intl, objectPrototype, "DateTimeFormat", Service::DateTimeFormat, 0,
        [](const Value& locales, const Value& options) {
            std::string locale;
            const Core::DateTimeFormatter formatter =
                readDateTimeFormat(locales, options, DateFields::All, DateFields::Date, locale);
            auto* f = new DateTimeFormatObject();
            f->formatter = formatter;
            f->locale = locale;
            return Value::object(f);
        });
    defineBoundGetter<DateTimeFormatObject>(proto, "format", 1, [](DateTimeFormatObject* f, const FunctionCallInfo& info) {
        return makeString(joinParts(Core::formatDateTimeToParts(f->formatter, dateArgument(info.argument(0)))));
    });
    defineMethod(proto, "formatToParts", [](const FunctionCallInfo& info) -> Value {
        auto* f = thisAs<DateTimeFormatObject>(info, "formatToParts");
        return partsArray(Core::formatDateTimeToParts(f->formatter, dateArgument(info.argument(0))));
    }, 1);
    auto range = [](const FunctionCallInfo& info, const char* method) {
        auto* f = thisAs<DateTimeFormatObject>(info, method);
        if (info.argument(0).isUndefined() || info.argument(1).isUndefined()) {
            throw JSError("TypeError", "startDate and endDate are required");
        }
        const double start = dateArgument(info.argument(0));
        const double end = dateArgument(info.argument(1));
        return Core::formatDateTimeRangeToParts(f->formatter, start, end);
    };
    defineMethod(proto, "formatRange", [range](const FunctionCallInfo& info) -> Value {
        return makeString(joinRange(range(info, "formatRange")));
    }, 2);
    defineMethod(proto, "formatRangeToParts", [range](const FunctionCallInfo& info) -> Value {
        return rangePartsArray(range(info, "formatRangeToParts"));
    }, 2);
    defineMethod(proto, "resolvedOptions", [](const FunctionCallInfo& info) -> Value {
        return dateTimeResolvedOptions(thisAs<DateTimeFormatObject>(info, "resolvedOptions"));
    }, 0);
}

// InitializeCollator (ECMA-402 10.1.2): the options a collator compares by;
// `locale` receives the resolved locale
Core::CollatorOptions readCollator(const Value& locales, const Value& optionsValue, std::string& locale) {
    const std::vector<std::string> requested = localeList(locales);
    const Value options = optionsObject(optionsValue);
    Core::CollatorOptions o;
    o.usage = stringOption(options, "usage", "sort|search", "sort");
    checkLocaleMatcher(options);
    const Value collation = member(options, "collation");
    if (!collation.isUndefined() && !isKeywordType(stringOf(collation))) {
        throw JSError("RangeError", "Invalid collation: " + stringOf(collation));
    }
    const int numeric = booleanOption(options, "numeric");
    const std::string caseFirst = stringOption(options, "caseFirst", "upper|lower|false", "");
    const Core::ResolvedLocale resolved = Core::resolveLocale(Service::Collator, requested);
    o.locale = resolved.dataLocale;
    std::vector<std::pair<std::string, std::string>> keywords;
    const std::string* kn = resolved.requested.keyword("kn");
    const bool knValue = kn && (kn->empty() || *kn == "true");
    const bool knKnown = kn && (knValue || *kn == "false");
    if (numeric >= 0) {
        o.numeric = numeric == 1;
        if (knKnown && knValue == o.numeric) keywords.emplace_back("kn", knValue ? "" : "false");
    } else if (knKnown) {
        o.numeric = knValue;
        keywords.emplace_back("kn", knValue ? "" : "false");
    }
    const std::string* kf = resolved.requested.keyword("kf");
    const bool kfKnown = kf && isOneOf(*kf, "upper|lower|false");
    if (!caseFirst.empty()) {
        o.caseFirst = caseFirst;
        if (kfKnown && *kf == caseFirst) keywords.emplace_back("kf", *kf);
    } else if (kfKnown) {
        o.caseFirst = *kf;
        keywords.emplace_back("kf", *kf);
    }
    o.sensitivity = stringOption(options, "sensitivity", "base|accent|case|variant", "variant");
    const int ignorePunctuation = booleanOption(options, "ignorePunctuation");
    o.ignorePunctuation = ignorePunctuation == 1;
    locale = withKeywords(resolved.dataLocale, keywords);
    return o;
}

void installCollator(Object* intl, Object* objectPrototype) {
    Object* proto = defineService(intl, objectPrototype, "Collator", Service::Collator, 0,
        [](const Value& locales, const Value& options) {
            std::string locale;
            const Core::CollatorOptions resolved = readCollator(locales, options, locale);
            auto* collator = new CollatorObject();
            collator->options = resolved;
            collator->locale = locale;
            return Value::object(collator);
        });
    defineBoundGetter<CollatorObject>(proto, "compare", 2, [](CollatorObject* collator, const FunctionCallInfo& info) {
        const std::string a = stringOf(info.argument(0));
        const std::string b = stringOf(info.argument(1));
        const int r = Core::collate(collator->options, a, b);
        return Value::number(r < 0 ? -1 : r > 0 ? 1 : 0);
    });
    defineMethod(proto, "resolvedOptions", [](const FunctionCallInfo& info) -> Value {
        auto* collator = thisAs<CollatorObject>(info, "resolvedOptions");
        const Core::CollatorOptions& o = collator->options;
        auto* out = new Object();
        out->set("locale", makeString(collator->locale));
        out->set("usage", makeString(o.usage));
        out->set("sensitivity", makeString(o.sensitivity));
        out->set("ignorePunctuation", Value::boolean(o.ignorePunctuation));
        out->set("collation", makeString("default"));
        out->set("numeric", Value::boolean(o.numeric));
        out->set("caseFirst", makeString(o.caseFirst));
        return Value::object(out);
    }, 0);
}

void installPluralRules(Object* intl, Object* objectPrototype) {
    Object* proto = defineService(intl, objectPrototype, "PluralRules", Service::PluralRules, 0,
        [](const Value& locales, const Value& optionsValue) {
            const std::vector<std::string> requested = localeList(locales);
            const Value options = optionsObject(optionsValue);
            checkLocaleMatcher(options);
            const std::string type = stringOption(options, "type", "cardinal|ordinal", "cardinal");
            Core::NumberOptions digits;
            readDigitOptions(options, digits, 0, 3);
            const Core::ResolvedLocale resolved = Core::resolveLocale(Service::PluralRules, requested);
            auto* rules = new PluralRulesObject();
            rules->digits = digits;
            rules->locale = resolved.dataLocale;
            rules->ordinal = type == "ordinal";
            return Value::object(rules);
        });
    defineMethod(proto, "select", [](const FunctionCallInfo& info) -> Value {
        auto* rules = thisAs<PluralRulesObject>(info, "select");
        const Core::Decimal n = Core::Decimal::fromDouble(numberOf(info.argument(0)));
        return makeString(Core::pluralCategory(rules->locale, rules->ordinal, Core::roundedDecimalString(rules->digits, n)));
    }, 1);
    defineMethod(proto, "selectRange", [](const FunctionCallInfo& info) -> Value {
        auto* rules = thisAs<PluralRulesObject>(info, "selectRange");
        if (info.argument(0).isUndefined() || info.argument(1).isUndefined()) {
            throw JSError("TypeError", "start and end of a range are required");
        }
        const double start = numberOf(info.argument(0));
        const double end = numberOf(info.argument(1));
        if (std::isnan(start) || std::isnan(end)) throw JSError("RangeError", "Invalid number for a range");
        return makeString(Core::pluralRangeCategory(rules->locale, rules->ordinal,
            Core::roundedDecimalString(rules->digits, Core::Decimal::fromDouble(start)),
            Core::roundedDecimalString(rules->digits, Core::Decimal::fromDouble(end))));
    }, 2);
    defineMethod(proto, "resolvedOptions", [](const FunctionCallInfo& info) -> Value {
        auto* rules = thisAs<PluralRulesObject>(info, "resolvedOptions");
        auto* out = new Object();
        out->set("locale", makeString(rules->locale));
        out->set("type", makeString(rules->ordinal ? "ordinal" : "cardinal"));
        setDigitOptions(out, rules->digits);
        out->set("pluralCategories", makeArray(Core::pluralCategories(rules->locale, rules->ordinal)));
        setRoundingOptions(out, rules->digits);
        return Value::object(out);
    }, 0);
}

void installListFormat(Object* intl, Object* objectPrototype) {
    Object* proto = defineService(intl, objectPrototype, "ListFormat", Service::ListFormat, 0,
        [](const Value& locales, const Value& optionsValue) {
            const std::vector<std::string> requested = localeList(locales);
            if (!optionsValue.isUndefined() && !optionsValue.isObject()) {
                throw JSError("TypeError", "Intl.ListFormat options must be an object");
            }
            const Value options = optionsObject(optionsValue);
            checkLocaleMatcher(options);
            Core::ListOptions o;
            o.type = stringOption(options, "type", "conjunction|disjunction|unit", "conjunction");
            o.style = stringOption(options, "style", "long|short|narrow", "long");
            o.locale = Core::resolveLocale(Service::ListFormat, requested).dataLocale;
            auto* list = new ListFormatObject();
            list->options = o;
            return Value::object(list);
        });
    defineMethod(proto, "format", [](const FunctionCallInfo& info) -> Value {
        auto* list = thisAs<ListFormatObject>(info, "format");
        return makeString(joinParts(Core::formatList(list->options, stringList(info.argument(0)))));
    }, 1);
    defineMethod(proto, "formatToParts", [](const FunctionCallInfo& info) -> Value {
        auto* list = thisAs<ListFormatObject>(info, "formatToParts");
        return partsArray(Core::formatList(list->options, stringList(info.argument(0))));
    }, 1);
    defineMethod(proto, "resolvedOptions", [](const FunctionCallInfo& info) -> Value {
        auto* list = thisAs<ListFormatObject>(info, "resolvedOptions");
        auto* out = new Object();
        out->set("locale", makeString(list->options.locale));
        out->set("type", makeString(list->options.type));
        out->set("style", makeString(list->options.style));
        return Value::object(out);
    }, 0);
}

void installRelativeTimeFormat(Object* intl, Object* objectPrototype) {
    Object* proto = defineService(intl, objectPrototype, "RelativeTimeFormat", Service::RelativeTimeFormat, 0,
        [](const Value& locales, const Value& optionsValue) {
            const std::vector<std::string> requested = localeList(locales);
            const Value options = optionsObject(optionsValue);
            checkLocaleMatcher(options);
            const Core::ResolvedLocale resolved = Core::resolveLocale(Service::RelativeTimeFormat, requested);
            Core::RelativeTimeOptions o;
            o.locale = resolved.dataLocale;
            std::vector<std::pair<std::string, std::string>> keywords;
            o.numberingSystem = resolveNumberingSystem(options, resolved, "latn", keywords);
            o.style = stringOption(options, "style", "long|short|narrow", "long");
            o.numeric = stringOption(options, "numeric", "always|auto", "always");
            auto* format = new RelativeTimeFormatObject();
            format->options = o;
            return Value::object(format);
        });
    // The parts of format(value, unit); `unit` is left in its singular form
    auto parts = [](const FunctionCallInfo& info, const char* method, std::string& unit) {
        auto* format = thisAs<RelativeTimeFormatObject>(info, method);
        const double value = numberOf(info.argument(0));
        unit = stringOf(info.argument(1));
        if (!std::isfinite(value)) throw JSError("RangeError", "Invalid value for Intl.RelativeTimeFormat");
        const std::string given = unit;
        if (!Core::singularRelativeTimeUnit(unit)) throw JSError("RangeError", "Invalid unit argument: " + given);
        return Core::formatRelativeTime(format->options, value, unit);
    };
    defineMethod(proto, "format", [parts](const FunctionCallInfo& info) -> Value {
        std::string unit;
        return makeString(joinParts(parts(info, "format", unit)));
    }, 2);
    defineMethod(proto, "formatToParts", [parts](const FunctionCallInfo& info) -> Value {
        std::string unit;
        std::vector<Value> values;
        for (const auto& [type, value] : parts(info, "formatToParts", unit)) {
            auto* part = new Object();
            part->set("type", makeString(type));
            part->set("value", makeString(value));
            if (type != "literal") part->set("unit", makeString(unit));
            values.push_back(Value::object(part));
        }
        return Value::object(new Array(std::move(values)));
    }, 2);
    defineMethod(proto, "resolvedOptions", [](const FunctionCallInfo& info) -> Value {
        auto* format = thisAs<RelativeTimeFormatObject>(info, "resolvedOptions");
        auto* out = new Object();
        out->set("locale", makeString(format->options.locale));
        out->set("style", makeString(format->options.style));
        out->set("numeric", makeString(format->options.numeric));
        out->set("numberingSystem", makeString(format->options.numberingSystem));
        return Value::object(out);
    }, 0);
}

void installSegmenter(Object* intl, Object* objectPrototype) {
    Object* proto = defineService(intl, objectPrototype, "Segmenter", Service::Segmenter, 0,
        [](const Value& locales, const Value& optionsValue) {
            const std::vector<std::string> requested = localeList(locales);
            if (!optionsValue.isUndefined() && !optionsValue.isObject()) {
                throw JSError("TypeError", "Intl.Segmenter options must be an object");
            }
            const Value options = optionsObject(optionsValue);
            checkLocaleMatcher(options);
            const std::string granularity = stringOption(options, "granularity", "grapheme|word|sentence", "grapheme");
            auto* segmenter = new SegmenterObject();
            segmenter->locale = Core::resolveLocale(Service::Segmenter, requested).dataLocale;
            segmenter->granularity = granularity;
            return Value::object(segmenter);
        });
    // segment(text) is a Segments object: iterable over { segment, index, input }, with containing(index)
    Runtime::retaining(defineMethod(proto, "segment", [objectPrototype](const FunctionCallInfo& info) -> Value {
        auto* segmenter = thisAs<SegmenterObject>(info, "segment");
        const std::string text = stringOf(info.argument(0));
        const bool words = segmenter->granularity == "word";
        const Core::Granularity granularity = words ? Core::Granularity::Word
            : segmenter->granularity == "sentence" ? Core::Granularity::Sentence : Core::Granularity::Grapheme;
        const std::vector<Core::Segment> pieces = Core::segmentText(text, granularity);
        const Value input = makeString(text);
        std::vector<Value> segments;
        segments.reserve(pieces.size());
        for (const Core::Segment& piece : pieces) {
            auto* data = new Object();
            data->set("segment", makeString(text.substr(piece.byteStart, piece.byteEnd - piece.byteStart)));
            data->set("index", Value::number(static_cast<double>(piece.utf16Start)));
            data->set("input", input);
            if (words) data->set("isWordLike", Value::boolean(piece.wordLike));
            segments.push_back(Value::object(data));
        }
        auto* result = new Object();
        result->setPrototype(objectPrototype);
        Runtime::retaining(defineMethod(result, "containing", [pieces, segments](const FunctionCallInfo& call) -> Value {
            double index = call.argument(0).isUndefined() ? 0 : numberOf(call.argument(0));
            index = std::isnan(index) ? 0 : std::trunc(index);
            if (index < 0) return Value::undefined();
            for (size_t i = 0; i < pieces.size(); ++i) {
                if (index < static_cast<double>(pieces[i].utf16End)) return segments[i];
            }
            return Value::undefined();
        }, 1), segments);
        Runtime::retaining(defineMethod(result, Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::Iterator),
            [segments](const FunctionCallInfo&) -> Value {
                return IteratorBuiltin::makeListIterator(segments, ListIteratorKind::Segments);
            }, 0), segments);
        return Value::object(result);
    }, 1), objectPrototype);
    defineMethod(proto, "resolvedOptions", [](const FunctionCallInfo& info) -> Value {
        auto* segmenter = thisAs<SegmenterObject>(info, "resolvedOptions");
        auto* out = new Object();
        out->set("locale", makeString(segmenter->locale));
        out->set("granularity", makeString(segmenter->granularity));
        return Value::object(out);
    }, 0);
}

// The code in its canonical form; RangeError when it is not a code of that type
std::string canonicalDisplayCode(const std::string& type, const std::string& code) {
    auto alpha = [](const std::string& s) {
        return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); });
    };
    auto digits = [](const std::string& s) { return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; }); };
    auto lower = [](std::string s) { for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; };
    auto upper = [](std::string s) { for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c))); return s; };
    bool valid = false;
    std::string canonical = code;
    if (type == "language") {
        Core::LocaleId id;
        valid = Core::parseLocale(code, id) && id.keywords.empty() && id.attributes.empty() && id.otherExtensions.empty();
        if (valid) canonical = id.toString();
    } else if (type == "region") {
        valid = (code.size() == 2 && alpha(code)) || (code.size() == 3 && digits(code));
        canonical = upper(code);
    } else if (type == "script") {
        valid = code.size() == 4 && alpha(code);
        canonical = lower(code);
        if (valid) canonical[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(canonical[0])));
    } else if (type == "currency") {
        valid = code.size() == 3 && alpha(code);
        canonical = upper(code);
    } else if (type == "calendar") {
        valid = isKeywordType(code);
        canonical = lower(code);
    } else if (type == "dateTimeField") {
        valid = isOneOf(code, "era|year|quarter|month|weekOfYear|weekday|day|dayPeriod|hour|minute|second|timeZoneName");
    }
    if (!valid) throw JSError("RangeError", "Invalid code for Intl.DisplayNames.prototype.of: " + code);
    return canonical;
}

void installDisplayNames(Object* intl, Object* objectPrototype) {
    Object* proto = defineService(intl, objectPrototype, "DisplayNames", Service::DisplayNames, 2,
        [](const Value& locales, const Value& optionsValue) {
            const std::vector<std::string> requested = localeList(locales);
            if (!optionsValue.isObject()) throw JSError("TypeError", "Intl.DisplayNames needs an options object with a type");
            const Value options = optionsObject(optionsValue);
            checkLocaleMatcher(options);
            const std::string style = stringOption(options, "style", "narrow|short|long", "long");
            const std::string type = stringOption(options, "type", "language|region|script|currency|calendar|dateTimeField", "");
            if (type.empty()) throw JSError("TypeError", "Intl.DisplayNames needs a type");
            const std::string fallback = stringOption(options, "fallback", "code|none", "code");
            const std::string languageDisplay = stringOption(options, "languageDisplay", "dialect|standard", "dialect");
            auto* names = new DisplayNamesObject();
            names->locale = Core::resolveLocale(Service::DisplayNames, requested).dataLocale;
            names->type = type;
            names->style = style;
            names->fallback = fallback;
            names->languageDisplay = languageDisplay;
            return Value::object(names);
        });
    defineMethod(proto, "of", [](const FunctionCallInfo& info) -> Value {
        auto* names = thisAs<DisplayNamesObject>(info, "of");
        const std::string code = canonicalDisplayCode(names->type, stringOf(info.argument(0)));
        const std::string name = Core::displayName(names->type, names->style, code);
        if (!name.empty()) return makeString(name);
        return names->fallback == "code" ? makeString(code) : Value::undefined();
    }, 1);
    defineMethod(proto, "resolvedOptions", [](const FunctionCallInfo& info) -> Value {
        auto* names = thisAs<DisplayNamesObject>(info, "resolvedOptions");
        auto* out = new Object();
        out->set("locale", makeString(names->locale));
        out->set("style", makeString(names->style));
        out->set("type", makeString(names->type));
        out->set("fallback", makeString(names->fallback));
        if (names->type == "language") out->set("languageDisplay", makeString(names->languageDisplay));
        return Value::object(out);
    }, 0);
}

void installLocale(Object* intl, Object* objectPrototype) {
    Object* proto = defineService(intl, objectPrototype, "Locale", std::nullopt, 1,
        [](const Value& tag, const Value& optionsValue) {
            if (!tag.isString() && !(tag.isObject() && !tag.isBigInt())) {
                throw JSError("TypeError", "First argument to the Intl.Locale constructor must be a string or an object");
            }
            Core::LocaleId id;
            if (tag.isObject() && dynamic_cast<LocaleObject*>(tag.asObject())) {
                id = static_cast<LocaleObject*>(tag.asObject())->id;
            } else if (!Core::parseLocale(stringOf(tag), id)) {
                throw JSError("RangeError", "Incorrect locale information provided");
            }
            const Value options = optionsObject(optionsValue);
            // language, script and region replace the subtags of the tag. Each is
            // checked by parsing it in its place: "en-" + script, "en-Latn-" + region.
            auto subtag = [&options](const char* name, const std::string& prefix, std::string Core::LocaleId::*field,
                                     Core::LocaleId& target) {
                const Value v = member(options, name);
                if (v.isUndefined()) return;
                const std::string text = stringOf(v);
                Core::LocaleId probe;
                const bool valid = text.find('-') == std::string::npos && Core::parseLocale(prefix + text, probe) &&
                                   !(probe.*field).empty() && probe.variants.empty();
                if (!valid) throw JSError("RangeError", std::string("Invalid ") + name + ": " + text);
                target.*field = probe.*field;
            };
            subtag("language", "", &Core::LocaleId::language, id);
            subtag("script", "en-", &Core::LocaleId::script, id);
            subtag("region", "en-Latn-", &Core::LocaleId::region, id);
            // The keyword options replace -u- keywords
            auto keyword = [&options, &id](const char* name, const char* key, const char* allowed) {
                const Value v = member(options, name);
                if (v.isUndefined()) return;
                std::string text = stringOf(v);
                if (allowed ? !isOneOf(text, allowed) : !isKeywordType(text)) {
                    throw JSError("RangeError", std::string("Invalid ") + name + ": " + text);
                }
                std::transform(text.begin(), text.end(), text.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                id.setKeyword(key, text);
            };
            keyword("calendar", "ca", nullptr);
            keyword("collation", "co", nullptr);
            keyword("hourCycle", "hc", "h11|h12|h23|h24");
            keyword("caseFirst", "kf", "upper|lower|false");
            const int numeric = booleanOption(options, "numeric");
            if (numeric >= 0) id.setKeyword("kn", numeric ? "true" : "false");
            keyword("numberingSystem", "nu", nullptr);
            auto* locale = new LocaleObject();
            locale->id = id;
            return Value::object(locale);
        });

    auto textGetter = [proto](const char* name, std::function<std::string(const Core::LocaleId&)> read) {
        defineGetter(proto, name, [name, read](const FunctionCallInfo& info) -> Value {
            const std::string text = read(thisAs<LocaleObject>(info, name)->id);
            return text.empty() ? Value::undefined() : makeString(text);
        });
    };
    auto keywordGetter = [&textGetter](const char* name, const char* key) {
        textGetter(name, [key](const Core::LocaleId& id) {
            const std::string* value = id.keyword(key);
            return value ? *value : std::string();
        });
    };
    defineGetter(proto, "baseName", [](const FunctionCallInfo& info) -> Value {
        return makeString(thisAs<LocaleObject>(info, "baseName")->id.baseName());
    });
    defineGetter(proto, "language", [](const FunctionCallInfo& info) -> Value {
        return makeString(thisAs<LocaleObject>(info, "language")->id.language);
    });
    textGetter("script", [](const Core::LocaleId& id) { return id.script; });
    textGetter("region", [](const Core::LocaleId& id) { return id.region; });
    keywordGetter("calendar", "ca");
    keywordGetter("collation", "co");
    keywordGetter("hourCycle", "hc");
    keywordGetter("caseFirst", "kf");
    keywordGetter("numberingSystem", "nu");
    defineGetter(proto, "numeric", [](const FunctionCallInfo& info) -> Value {
        const std::string* kn = thisAs<LocaleObject>(info, "numeric")->id.keyword("kn");
        return Value::boolean(kn && (kn->empty() || *kn == "true"));
    });
    defineMethod(proto, "toString", [](const FunctionCallInfo& info) -> Value {
        return makeString(thisAs<LocaleObject>(info, "toString")->id.toString());
    }, 0);
    auto derived = [proto](const char* name, Core::LocaleId (*change)(const Core::LocaleId&)) {
        Runtime::retaining(defineMethod(proto, name, [proto, name, change](const FunctionCallInfo& info) -> Value {
            const Core::LocaleId changed = change(thisAs<LocaleObject>(info, name)->id);
            auto* locale = new LocaleObject();
            locale->id = changed;
            locale->setPrototype(proto);
            return Value::object(locale);
        }, 0), proto);
    };
    derived("maximize", &Core::maximizeLocale);
    derived("minimize", &Core::minimizeLocale);
}

} // namespace

Object* createIntlObject(Object* objectPrototype) {
    auto* intl = new Object();
    intl->setPrototype(objectPrototype);
    defineHiddenReadOnly(intl, Runtime::symbolPropertyKey(Runtime::WellKnownSymbols::ToStringTag), makeString("Intl"));

    defineMethod(intl, "getCanonicalLocales", [](const FunctionCallInfo& info) -> Value {
        return makeArray(localeList(info.argument(0)));
    }, 1);
    defineMethod(intl, "supportedValuesOf", [](const FunctionCallInfo& info) -> Value {
        const std::string key = stringOf(info.argument(0));
        if (key == "calendar") return makeArray({"gregory"});
        if (key == "collation") return makeArray({});   // only the default collation, which is not listed
        if (key == "currency") return makeArray(Core::knownCurrencies());
        if (key == "numberingSystem") return makeArray(Core::numberingSystems());
        if (key == "timeZone") return makeArray(Core::timeZoneNames());
        if (key == "unit") return makeArray(Core::sanctionedUnits());
        throw JSError("RangeError", "Invalid key: " + key);
    }, 1);

    installNumberFormat(intl, objectPrototype);
    installDateTimeFormat(intl, objectPrototype);
    installCollator(intl, objectPrototype);
    installPluralRules(intl, objectPrototype);
    installListFormat(intl, objectPrototype);
    installRelativeTimeFormat(intl, objectPrototype);
    installSegmenter(intl, objectPrototype);
    installDisplayNames(intl, objectPrototype);
    installLocale(intl, objectPrototype);
    return intl;
}

std::string requestedLanguage(const Value& locales) {
    const std::vector<std::string> requested = localeList(locales);
    if (requested.empty()) return std::string();
    return requested[0].substr(0, requested[0].find('-'));
}

int compareStringsInLocale(const std::string& a, const std::string& b, const Value& locales, const Value& options) {
    std::string locale;
    if (!options.isUndefined() || !(locales.isUndefined() || locales.isString())) {
        return Core::collate(readCollator(locales, options, locale), a, b);
    }
    // A sort asks for the same collator again and again
    static thread_local std::string cachedFor;
    static thread_local std::optional<Core::CollatorOptions> cached;
    const std::string requested = locales.isString() ? locales.asString()->value() : std::string();
    if (!cached || cachedFor != requested || (requested.empty() && locales.isString())) {
        cached = readCollator(locales, options, locale);
        cachedFor = requested;
    }
    return Core::collate(*cached, a, b);
}

std::string numberToLocaleString(const Value& value, const Value& locales, const Value& options) {
    std::string locale;
    const Core::NumberOptions resolved = readNumberFormat(locales, options, locale);
    return Core::formatNumber(resolved, decimalOf(value));
}

std::string dateToLocaleString(double timeValue, const Value& locales, const Value& options, DateFields fields) {
    if (std::isnan(timeValue)) return "Invalid Date";
    std::string locale;
    const Core::DateTimeFormatter formatter = readDateTimeFormat(locales, options, fields, fields, locale);
    return joinParts(Core::formatDateTimeToParts(formatter, timeValue));
}

} // namespace Zepra::Builtins
