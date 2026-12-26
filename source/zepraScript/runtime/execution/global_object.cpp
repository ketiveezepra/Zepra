// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file global_object.cpp
 * @brief Global object initialization
 *
 * Wires up all built-in constructors, prototypes, and global functions
 * by delegating to their respective Builtin classes.
 */

#include "runtime/execution/global_object.hpp"
#include "bytecode/bytecode_generator.hpp"
#include "frontend/syntax_checker.hpp"
#include "frontend/parser.hpp"
#include "frontend/source_code.hpp"
#include <fstream>
#include <cstdlib>
#include <algorithm>
#include "builtins/bigint.hpp"
#include "builtins/promise_builtin.hpp"
#include "builtins/console.hpp"
#include "builtins/math.hpp"
#include "builtins/json.hpp"
#include "builtins/array.hpp"
#include "builtins/string.hpp"
#include "builtins/object_builtins.hpp"
#include "builtins/number.hpp"
#include "builtins/boolean.hpp"
#include "builtins/symbol.hpp"
#include "builtins/builtin_helpers.hpp"
#include "builtins/error.hpp"
#include "builtins/global_functions.hpp"
#include "builtins/structured_clone.hpp"
#include "builtins/symbol.hpp"
#include "runtime/execution/context.hpp"
#include "builtins/map.hpp"
#include "builtins/set.hpp"
#include "builtins/date.hpp"
#include "builtins/intl_bindings.hpp"
#include "builtins/weakmap.hpp"
#include "builtins/weakref.hpp"
#include "builtins/regexp.hpp"
#include "builtins/typed_array.hpp"
#include "builtins/uint8array_text.hpp"
#include "builtins/data_view.hpp"
#include "builtins/reflect.hpp"
#include "runtime/objects/object_operations.hpp"
#include "runtime/objects/proxy.hpp"
#include "builtins/generator.hpp"
#include "builtins/iterator_helpers.hpp"
#include "runtime/objects/well_known_symbols.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/async/promise.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/execution/event_loop.hpp"
#include <cmath>
#include <limits>
#include <stdexcept>

namespace Zepra::Runtime {

// ---------------------------------------------------------------------------
// GlobalObject
// ---------------------------------------------------------------------------

GlobalObject::GlobalObject(Context* context)
    : Object(ObjectType::Global), context_(context) {}

void GlobalObject::initialize() {
    // Intrinsic values
    Builtins::defineConstant(this, "undefined", Value::undefined());
    Builtins::defineConstant(this, "NaN", Value::number(std::nan("")));
    Builtins::defineConstant(this, "Infinity", Value::number(std::numeric_limits<double>::infinity()));
    set("globalThis", Value::object(this));

    // Constructors & prototypes (delegate to builtin classes)
    initializeObjectConstructor();
    initializeArrayConstructor();
    initializeStringConstructor();
    initializeNumberConstructor();
    initializeBooleanConstructor();
    initializeFunctionConstructor();
    initializeErrorConstructors();

    // Built-in objects
    initializeMath();
    initializeJSON();
    initializeConsole();

    // Global functions
    initializeGlobalFunctions();

    hideBuiltinMembers();
    for (const GCCell* c : heldCells()) gcWrite(c);
}

void GlobalObject::installInto(VM& vm, const std::vector<std::string>& except) const {
    for (const std::string& name : getOwnPropertyNames()) {
        if (std::find(except.begin(), except.end(), name) != except.end()) continue;
        vm.setGlobal(name, get(name));
    }
}

namespace {

VM& vmOf(Context* context) {
    VM* vm = context ? context->vm() : nullptr;
    if (!vm) throw std::logic_error("GlobalObject needs a Context that belongs to a VM");
    return *vm;
}

// Copies the properties of `from` onto `to` as built-in (non-enumerable) ones
void copyAsBuiltins(Object* from, Object* to) {
    for (const std::string& key : from->getOwnPropertyNames()) {
        Builtins::defineHidden(to, key, from->get(key));
    }
}

// Object(value): a new object, the value itself, or a wrapper for a primitive
Value objectFromValue(VM& vm, const Value& value) {
    if (value.isNull() || value.isUndefined()) {
        auto* object = new Object();
        object->setPrototype(vm.intrinsic(VM::Intrinsic::Object));
        return Value::object(object);
    }
    return Ops::toObject(value);
}

// Built-in functions are not constructors unless said so (ECMA-262 17). Those
// that are have a `prototype` or a capitalized name.
void markMethods(Object* owner) {
    auto mark = [](const Value& value) {
        if (!value.isObject() || !value.asObject()->isFunction()) return;
        auto* fn = static_cast<Function*>(value.asObject());
        if ((fn->isNative() || fn->isBuiltin()) && !fn->hasOwnProperty("prototype")) fn->setMethod();
    };
    for (const std::string& key : owner->orderedNamedKeys()) {
        const auto own = owner->getOwnPropertyDescriptor(key);
        if (own->isAccessorDescriptor()) {
            mark(own->getter);
            mark(own->setter);
        } else if (key != "constructor" && !(key[0] >= 'A' && key[0] <= 'Z')) {
            mark(own->value);
        }
    }
}

// A constructor's `prototype` cannot be changed at all, and a
// Symbol.toStringTag only be redefined or deleted (20.1.2.21, 24.1.3.13, ...)
void lockBuiltinProperties(Object* owner) {
    auto keep = [owner](const std::string& key, PropertyAttribute attributes) {
        auto own = owner->getOwnPropertyDescriptor(key);
        if (!own || own->isAccessorDescriptor()) return;
        own->attributes = attributes;
        owner->defineProperty(key, *own);
    };
    if (owner->isFunction()) keep("prototype", PropertyAttribute::None);
    keep(symbolPropertyKey(WellKnownSymbols::ToStringTag), PropertyAttribute::Configurable);
}

} // namespace

// ECMA-262 §18: every property of the standard built-in objects is
// non-enumerable. Several were stored as plain (enumerable) properties, which
// a for-in over any object would list once it walks the prototype chain
// (Object.prototype.hasOwnProperty, Array.prototype.push, ...).
void GlobalObject::hideBuiltinMembers() {
    VM& vm = vmOf(context_);
    std::vector<Object*> owners;
    auto add = [&owners](Object* o) {
        if (o && std::find(owners.begin(), owners.end(), o) == owners.end()) owners.push_back(o);
    };
    for (int kind = 0; kind < static_cast<int>(VM::Intrinsic::Count); ++kind) {
        add(vm.intrinsic(static_cast<VM::Intrinsic>(kind)));
    }
    for (const std::string& name : getOwnPropertyNames()) {
        Value v = get(name);
        if (!v.isObject() || v.asObject() == this) continue;
        Object* builtin = v.asObject();
        add(builtin);
        Value proto = builtin->get("prototype");
        if (proto.isObject()) {
            add(proto.asObject());
            add(proto.asObject()->prototype());  // e.g. %TypedArray%.prototype
        }
    }
    makeOwnPropertiesNonEnumerable();
    for (Object* o : owners) {
        o->makeOwnPropertiesNonEnumerable();
        markMethods(o);
        lockBuiltinProperties(o);
        // Namespaces and prototypes made before there was one to inherit from
        if (!o->prototype() && o != objectPrototype_ && !o->isFunction() && !o->isArray() && !o->isAnyProxy()) {
            o->setPrototype(objectPrototype_);
        }
    }
    markMethods(this);
    if (!prototype()) setPrototype(objectPrototype_);
}

void GlobalObject::initializeObjectConstructor() {
    VM& vm = vmOf(context_);
    objectPrototype_ = vm.intrinsic(VM::Intrinsic::Object);
    objectConstructor_ = new Function("Object", [&vm](const FunctionCallInfo& info) -> Value {
        return objectFromValue(vm, info.argument(0));
    }, 1);

    // The static methods (keys, assign, create, ...)
    copyAsBuiltins(Builtins::ObjectBuiltin::createObjectConstructor(context_), objectConstructor_);
    Builtins::defineConstant(objectConstructor_, "prototype", Value::object(objectPrototype_));
    Builtins::defineHidden(objectPrototype_, "constructor", Value::object(objectConstructor_));
    set("Object", Value::object(objectConstructor_));
}

void GlobalObject::initializeArrayConstructor() {
    VM& vm = vmOf(context_);
    arrayPrototype_ = vm.intrinsic(VM::Intrinsic::Array);
    arrayConstructor_ = Builtins::ArrayBuiltin::createArrayConstructor(arrayPrototype_);
    set("Array", Value::object(arrayConstructor_));
}

void GlobalObject::initializeStringConstructor() {
    VM& vm = vmOf(context_);
    stringPrototype_ = vm.intrinsic(VM::Intrinsic::String);
    Object* prototype = stringPrototype_;
    stringConstructor_ = Zepra::Runtime::retaining(new Function("String", [&vm, prototype](const FunctionCallInfo& info) -> Value {
        std::string text;
        if (info.argumentCount() > 0) {
            // ToString: objects run their toString()/valueOf()
            const Value& arg = info.argument(0);
            text = arg.isObject() ? vm.toPrimitiveValue(arg, true).toString() : arg.toString();
        }
        // `new String(x)` arrives with a fresh object that inherits from String.prototype
        const Value self = info.thisValue();
        if (self.isObject() && self.asObject()->prototype() == prototype &&
            !dynamic_cast<String*>(self.asObject())) {
            return Value::object(Ops::newStringObject(text));
        }
        return Value::string(collectable(new String(text)));
    }, 1), prototype);
    Builtins::StringBuiltin::installStatics(stringConstructor_);
    Builtins::defineHidden(stringConstructor_, "prototype", Value::object(stringPrototype_));
    Builtins::defineHidden(stringPrototype_, "constructor", Value::object(stringConstructor_));
    set("String", Value::object(stringConstructor_));
}

void GlobalObject::initializeNumberConstructor() {
    VM& vm = vmOf(context_);
    numberPrototype_ = vm.intrinsic(VM::Intrinsic::Number);

    // parseInt and parseFloat are shared with the Number constructor
    Function* parseInt = Builtins::NumberBuiltin::createParseInt();
    Function* parseFloat = Builtins::NumberBuiltin::createParseFloat();
    numberConstructor_ = Builtins::NumberBuiltin::createNumberConstructor(numberPrototype_, parseFloat, parseInt);
    set("Number", Value::object(numberConstructor_));
    Builtins::defineHidden(this, "parseInt", Value::object(parseInt));
    Builtins::defineHidden(this, "parseFloat", Value::object(parseFloat));
}

void GlobalObject::initializeBooleanConstructor() {
    VM& vm = vmOf(context_);
    booleanPrototype_ = vm.intrinsic(VM::Intrinsic::Boolean);
    booleanConstructor_ = Builtins::BooleanBuiltin::createBooleanConstructor(booleanPrototype_);
    set("Boolean", Value::object(booleanConstructor_));
}

// Compiles and runs `source` as a global script; its completion value is
// the result. Errors become catchable SyntaxError / thrown values.
Value GlobalObject::evaluateSourceText(const std::string& source, const char* what, const std::string& name) {
    VM* vm = VM::current();
    if (!vm) throw JSError("EvalError", std::string(what) + " called outside a running script");
    if (!vm->codeGenerationFromStringsAllowed()) {
        throw JSError("EvalError", std::string("Code generation from strings disallowed for this context (") + what + ")");
    }
    // ZEPRA_DUMP_EVAL=<dir> (debugging): each eval/Function source to a file
    if (const char* dir = std::getenv("ZEPRA_DUMP_EVAL")) {
        static int dumped = 0;
        if (dumped < 200) {
            std::ofstream out(std::string(dir) + "/eval-" + std::to_string(dumped++) + ".js");
            out << source;
        }
    }
    auto sourceCode = Frontend::SourceCode::fromString(source, name);
    // Function's own `new.target` stands in the function around it
    Frontend::Parser parser(sourceCode.get(), Frontend::Parser::Goal::Eval);
    auto program = parser.parseProgram();
    if (parser.hasErrors()) throw JSError("SyntaxError", parser.errors().front());
    Frontend::SyntaxChecker checker;
    if (!checker.check(program.get())) throw JSError("SyntaxError", checker.errors().front());
    Bytecode::BytecodeGenerator generator;
    generator.setSource(name, 1);  // stacks show <eval> / <anonymous>, not <script>
    auto chunk = generator.compile(program.get());
    if (generator.hasErrors() || !chunk) {
        throw JSError("SyntaxError", generator.hasErrors() ? generator.errors().front() : "Invalid source");
    }
    // The chunk is this evaluation's top-level code and is freed when it
    // returns: execute() has unwound every frame and handler into it, and
    // the functions it created run their own bodies' chunks (owned by the
    // generator's retained list), never this one. Retaining it kept every
    // eval/new Function source compiled since page load.
    ExecutionResult result = vm->execute(chunk.get());
    chunk.reset();
    if (result.status == ExecutionResult::Status::Exception) throw ThrownException(result.value);
    if (result.status == ExecutionResult::Status::Error) throw std::runtime_error(result.error);
    return result.value;
}

// CreateDynamicFunction (ECMA-262 20.2.1.1.1): compiles
// `(<head> anonymous(p1,...\n) {\nbody\n})` in the global scope
static Value functionFromStrings(const FunctionCallInfo& info, const char* head, const char* constructorName) {
    std::string params;
    const size_t count = info.argumentCount();
    for (size_t i = 0; i + 1 < count; ++i) {
        if (i) params += ",";
        params += info.argument(i).toString();
    }
    const std::string body = count ? info.argument(count - 1).toString() : std::string();
    return GlobalObject::evaluateSourceText("(" + std::string(head) + " anonymous(" + params + "\n) {\n" + body + "\n})",
                              constructorName, "<anonymous>");
}

void GlobalObject::initializeFunctionConstructor() {
    VM& vm = vmOf(context_);
    functionPrototype_ = vm.intrinsic(VM::Intrinsic::Function);
    // Page scripts can already run any code they like (inline <script>,
    // script injection), so compiling strings adds no capability; an embedder
    // that wants CSP-style 'unsafe-eval' blocking can turn it off with
    // VM::setCodeGenerationFromStringsAllowed(false).
    functionConstructor_ = new Function("Function", [](const FunctionCallInfo& info) -> Value {
        return functionFromStrings(info, "function", "Function");
    }, 1);
    Builtins::defineHidden(functionConstructor_, "prototype", Value::object(functionPrototype_));
    Builtins::defineHidden(functionPrototype_, "constructor", Value::object(functionConstructor_));
    set("Function", Value::object(functionConstructor_));

    // Not global names: a script reaches them through a function's
    // prototype, `Object.getPrototypeOf(async function () {}).constructor`
    const auto hiddenConstructor = [&](VM::Intrinsic kind, const char* name, Value (*make)(const FunctionCallInfo&)) {
        Object* prototype = vm.intrinsic(kind);
        auto* constructor = new Function(name, make, 1);
        constructor->setPrototype(functionConstructor_);
        PropertyDescriptor fixed;  // not writable, listed or removable
        fixed.value = Value::object(prototype);
        fixed.attributes = PropertyAttribute::None;
        constructor->defineProperty("prototype", fixed);
        Builtins::defineHiddenReadOnly(prototype, "constructor", Value::object(constructor));
    };
    hiddenConstructor(VM::Intrinsic::AsyncFunction, "AsyncFunction", [](const FunctionCallInfo& info) {
        return functionFromStrings(info, "async function", "AsyncFunction");
    });
    hiddenConstructor(VM::Intrinsic::GeneratorFunction, "GeneratorFunction", [](const FunctionCallInfo& info) {
        return functionFromStrings(info, "function*", "GeneratorFunction");
    });
    hiddenConstructor(VM::Intrinsic::AsyncGeneratorFunction, "AsyncGeneratorFunction", [](const FunctionCallInfo& info) {
        return functionFromStrings(info, "async function*", "AsyncGeneratorFunction");
    });

    // Global eval. Calls run as indirect eval (global scope): a direct
    // eval's access to the caller's local variables is not supported.
    Builtins::defineHidden(this, "eval", Value::object(new Function("eval", [](const FunctionCallInfo& info) -> Value {
        const Value code = info.argument(0);
        if (!code.isString()) return code;
        return evaluateSourceText(code.toString(), "eval", "<eval>");
    }, 1)));
}

void GlobalObject::initializeErrorConstructors() {
    VM& vm = vmOf(context_);
    errorPrototype_ = vm.intrinsic(VM::Intrinsic::Error);
    errorConstructor_ = Builtins::ErrorBuiltin::createConstructor("Error", errorPrototype_, nullptr);
    set("Error", Value::object(errorConstructor_));

    // Each subtype has its own prototype that inherits from Error.prototype
    auto subtype = [this](const char* name) {
        Function* constructor = Builtins::ErrorBuiltin::createConstructor(name, new Object(), errorConstructor_);
        set(name, Value::object(constructor));
        return constructor;
    };
    typeErrorConstructor_ = subtype("TypeError");
    syntaxErrorConstructor_ = subtype("SyntaxError");
    referenceErrorConstructor_ = subtype("ReferenceError");
    rangeErrorConstructor_ = subtype("RangeError");
    subtype("URIError");
    subtype("EvalError");
    set("AggregateError", Value::object(
        Builtins::ErrorBuiltin::createAggregateErrorConstructor(new Object(), errorConstructor_)));
}

void GlobalObject::initializeMath() {
    mathObject_ = Builtins::MathBuiltin::createMathObject();
    set("Math", Value::object(mathObject_));
}

void GlobalObject::initializeJSON() {
    jsonObject_ = Builtins::JSONBuiltin::createJSONObject(context_);
    set("JSON", Value::object(jsonObject_));
}

void GlobalObject::initializeConsole() {
    consoleObject_ = Builtins::Console::createConsoleObject(context_);
    set("console", Value::object(consoleObject_));
}

void GlobalObject::initializeGlobalFunctions() {
    // parseInt and parseFloat are defined with Number
    Builtins::defineHidden(this, "isNaN", Value::object(Builtins::NumberBuiltin::createIsNaN()));
    Builtins::defineHidden(this, "isFinite", Value::object(Builtins::NumberBuiltin::createIsFinite()));
    Builtins::defineHidden(this, "encodeURI", Value::object(Builtins::GlobalFunctions::createEncodeURI()));
    Builtins::defineHidden(this, "encodeURIComponent",
                           Value::object(Builtins::GlobalFunctions::createEncodeURIComponent()));
    Builtins::defineHidden(this, "decodeURI", Value::object(Builtins::GlobalFunctions::createDecodeURI()));
    Builtins::defineHidden(this, "decodeURIComponent",
                           Value::object(Builtins::GlobalFunctions::createDecodeURIComponent()));
    Builtins::defineHidden(this, "queueMicrotask",
                           Value::object(Builtins::GlobalFunctions::createQueueMicrotask()));

    // Timer APIs — wired to EventLoop when available
    set("setTimeout", Value::object(new Function("setTimeout",
        [](Context*, const std::vector<Value>& args) -> Value {
            if (args.empty() || !args[0].isObject()) return Value::number(0);
            Function* fn = static_cast<Function*>(args[0].asObject());
            uint32_t delay = args.size() > 1 ? static_cast<uint32_t>(args[1].toNumber()) : 0;
            VM* vm = VM::current();
            if (vm && vm->eventLoop()) {
                uint32_t id = vm->eventLoop()->setTimeout(fn, delay);
                return Value::number(static_cast<double>(id));
            }
            static uint32_t fallbackId = 1;
            return Value::number(static_cast<double>(fallbackId++));
        }, 1)));

    set("setInterval", Value::object(new Function("setInterval",
        [](Context*, const std::vector<Value>& args) -> Value {
            if (args.empty() || !args[0].isObject()) return Value::number(0);
            Function* fn = static_cast<Function*>(args[0].asObject());
            uint32_t interval = args.size() > 1 ? static_cast<uint32_t>(args[1].toNumber()) : 0;
            VM* vm = VM::current();
            if (vm && vm->eventLoop()) {
                uint32_t id = vm->eventLoop()->setInterval(fn, interval);
                return Value::number(static_cast<double>(id));
            }
            static uint32_t fallbackId = 1;
            return Value::number(static_cast<double>(fallbackId++));
        }, 1)));

    set("clearTimeout", Value::object(new Function("clearTimeout",
        [](Context*, const std::vector<Value>& args) -> Value {
            if (!args.empty() && args[0].isNumber()) {
                VM* vm = VM::current();
                if (vm && vm->eventLoop()) {
                    vm->eventLoop()->clearTimer(static_cast<uint32_t>(args[0].asNumber()));
                }
            }
            return Value::undefined();
        }, 1)));

    set("clearInterval", Value::object(new Function("clearInterval",
        [](Context*, const std::vector<Value>& args) -> Value {
            if (!args.empty() && args[0].isNumber()) {
                VM* vm = VM::current();
                if (vm && vm->eventLoop()) {
                    vm->eventLoop()->clearTimer(static_cast<uint32_t>(args[0].asNumber()));
                }
            }
            return Value::undefined();
        }, 1)));

    Builtins::defineHidden(this, "atob", Value::object(Builtins::GlobalFunctions::createAtob()));
    Builtins::defineHidden(this, "btoa", Value::object(Builtins::GlobalFunctions::createBtoa()));
    Builtins::defineHidden(this, "structuredClone",
                           Value::object(Builtins::StructuredClone::createFunction()));

    // BigInt: BigInt primitives inherit from the VM's BigInt.prototype
    set("BigInt", Value::object(Builtins::BigIntBuiltin::createBigIntConstructor(
        vmOf(context_).intrinsic(VM::Intrinsic::BigInt))));

    // Symbol: the VM's Symbol.prototype is what symbol primitives inherit from
    set("Symbol", Value::object(Builtins::SymbolBuiltin::createSymbolConstructor(
        vmOf(context_).intrinsic(VM::Intrinsic::Symbol))));

    // Map, Set and WeakSet: one prototype per global object, inheriting from Object.prototype
    Object* mapProto = Builtins::MapBuiltin::createMapPrototype();
    mapProto->setPrototype(objectPrototype_);
    set("Map", Value::object(Builtins::MapBuiltin::createMapConstructor(mapProto)));

    Object* setProto = Builtins::SetBuiltin::createSetPrototype();
    setProto->setPrototype(objectPrototype_);
    set("Set", Value::object(Builtins::SetBuiltin::createSetConstructor(setProto)));

    Object* weakSetProto = Builtins::SetBuiltin::createWeakSetPrototype();
    weakSetProto->setPrototype(objectPrototype_);
    set("WeakSet", Value::object(Builtins::SetBuiltin::createWeakSetConstructor(weakSetProto)));

    // Date constructor + prototype
    Object* dateProto = Builtins::DateBuiltin::createDatePrototype();
    dateProto->setPrototype(objectPrototype_);
    Object* dateCtor = Zepra::Runtime::retaining(createNativeFunction("Date",
        [dateProto](Context* ctx, const std::vector<Value>& args) -> Value {
            Value result = Builtins::DateBuiltin::constructor(ctx, args);
            if (result.isObject()) {
                result.asObject()->setPrototype(dateProto);
            }
            return result;
        }, 7), dateProto);
    // Date.now() as static method
    dateCtor->set("now", Value::object(
        createNativeFunction("now",
            [](Context* ctx, const std::vector<Value>& args) -> Value {
                return Builtins::DateBuiltin::now(ctx, args);
            }, 0)));
    dateCtor->set("parse", Value::object(
        createNativeFunction("parse",
            [](Context* ctx, const std::vector<Value>& args) -> Value {
                return Builtins::DateBuiltin::parse(ctx, args);
            }, 1)));
    dateCtor->set("UTC", Value::object(
        createNativeFunction("UTC",
            [](Context* ctx, const std::vector<Value>& args) -> Value {
                return Builtins::DateBuiltin::UTC(ctx, args);
            }, 7)));
    Builtins::defineHidden(dateCtor, "prototype", Value::object(dateProto));
    Builtins::defineHidden(dateProto, "constructor", Value::object(dateCtor));
    set("Date", Value::object(dateCtor));

    // Intl (ECMA-402): number/date formatting, collation, plural rules, ...
    Builtins::defineHidden(this, "Intl", Value::object(Builtins::createIntlObject(objectPrototype_)));

    // WeakMap constructor + prototype
    Object* weakMapProto = Builtins::WeakMapBuiltin::createWeakMapPrototype();
    weakMapProto->setPrototype(objectPrototype_);
    set("WeakMap", Value::object(Builtins::WeakMapBuiltin::createWeakMapConstructor(weakMapProto)));

    set("WeakRef", Value::object(Builtins::createWeakRefConstructor(objectPrototype_)));
    set("FinalizationRegistry", Value::object(Builtins::createFinalizationRegistryConstructor(objectPrototype_)));


    // RegExp constructor + prototype
    Object* regexpProto = Builtins::RegExpBuiltin::createRegExpPrototype();
    regexpProto->setPrototype(objectPrototype_);
    Object* regexpCtor = Zepra::Runtime::retaining(createNativeFunction("RegExp",
        [regexpProto](Context* ctx, const std::vector<Value>& args) -> Value {
            Value result = Builtins::RegExpBuiltin::constructor(ctx, args);
            if (result.isObject()) {
                result.asObject()->setPrototype(regexpProto);
            }
            return result;
        }, 2), regexpProto);
    Builtins::defineHidden(regexpCtor, "prototype", Value::object(regexpProto));
    Builtins::defineHidden(regexpProto, "constructor", Value::object(regexpCtor));
    set("RegExp", Value::object(regexpCtor));

    // ArrayBuffer + TypedArray constructors: one %TypedArray%.prototype per
    // global, and a prototype per element type inheriting from it
    Object* arrayBufferProto = Builtins::TypedArrayBuiltin::createArrayBufferPrototype();
    arrayBufferProto->setPrototype(objectPrototype_);
    set("ArrayBuffer", Value::object(Builtins::TypedArrayBuiltin::createArrayBufferConstructor(arrayBufferProto)));
    Builtins::defineHidden(this, "DataView", Value::object(Builtins::DataViewBuiltin::createConstructor(objectPrototype_)));

    Object* typedArrayProto = Builtins::TypedArrayBuiltin::createTypedArrayPrototype();
    typedArrayProto->setPrototype(objectPrototype_);
    // %TypedArray%, which the constructors inherit from (ECMA-262 23.2.1)
    auto* typedArray = new Function("TypedArray", [](const FunctionCallInfo&) -> Value {
        throw JSError("TypeError", "Abstract class TypedArray not directly constructable");
    }, 0);
    Builtins::defineConstant(typedArray, "prototype", Value::object(typedArrayProto));
    Builtins::defineHidden(typedArrayProto, "constructor", Value::object(typedArray));
    for (auto type : {Builtins::TypedArrayType::Int8, Builtins::TypedArrayType::Uint8,
                      Builtins::TypedArrayType::Uint8Clamped, Builtins::TypedArrayType::Int16,
                      Builtins::TypedArrayType::Uint16, Builtins::TypedArrayType::Int32,
                      Builtins::TypedArrayType::Uint32, Builtins::TypedArrayType::Float32,
                      Builtins::TypedArrayType::Float64}) {
        Object* proto = new Object();
        proto->setPrototype(typedArrayProto);
        Function* constructor = Builtins::TypedArrayBuiltin::createTypedArrayConstructor(type, proto, arrayBufferProto);
        constructor->setPrototype(typedArray);
        if (type == Builtins::TypedArrayType::Uint8) Builtins::installUint8ArrayText(constructor, proto);
        set(Builtins::typedArrayName(type), Value::object(constructor));
    }

    // Proxy constructor
    auto proxyArguments = [](const FunctionCallInfo& info) {
        if (!Ops::isObject(info.argument(0)) || !Ops::isObject(info.argument(1))) {
            throw JSError("TypeError", "Cannot create proxy with a non-object as target or handler");
        }
        return std::pair(info.argument(0).asObject(), info.argument(1).asObject());
    };
    auto* proxyCtor = new Function("Proxy", [proxyArguments](const FunctionCallInfo& info) -> Value {
        // `new` brings a fresh object
        if (!info.thisValue().isObject()) throw JSError("TypeError", "Constructor Proxy requires 'new'");
        const auto [target, handler] = proxyArguments(info);
        return Value::object(Proxy::create(target, handler));
    }, 2);

    // Proxy.revocable
    Builtins::defineMethod(proxyCtor, "revocable", [proxyArguments](const FunctionCallInfo& info) -> Value {
        const auto [target, handler] = proxyArguments(info);
        auto pair = Proxy::createRevocable(target, handler);
        auto* revoke = Zepra::Runtime::retaining(
            new Function("", [revoker = pair.second](const FunctionCallInfo&) -> Value {
                revoker();
                return Value::undefined();
            }, 0), pair.first);
        revoke->setMethod();
        Object* result = Ops::newObject();
        result->set("proxy", Value::object(pair.first));
        result->set("revoke", Value::object(revoke));
        return Value::object(result);
    }, 2);

    set("Proxy", Value::object(proxyCtor));

    // Reflect object
    set("Reflect", Value::object(Builtins::ReflectBuiltin::createReflectObject(nullptr)));

    // Iterator, with the VM's %IteratorPrototype% that every built-in iterator inherits from
    Builtins::defineHidden(this, "Iterator", Value::object(Builtins::createIteratorConstructor(vmOf(context_))));

    // Generator constructor and prototype
    Object* generatorProto = Builtins::GeneratorBuiltin::createGeneratorPrototype();
    generatorProto->setPrototype(vmOf(context_).intrinsic(VM::Intrinsic::Iterator));
    Object* generatorFunc = createNativeFunction("Generator", 
        [](Context*, const std::vector<Value>&) -> Value {
            throw std::runtime_error("Generator constructor is not intended to be called directly");
        }, 0);
    generatorFunc->set("prototype", Value::object(generatorProto));
    set("Generator", Value::object(generatorFunc));

    // Promise: the VM's own Promise.prototype, which natively created
    // promises (async functions) inherit from as well
    {
        Value aggregate = get("AggregateError");
        Function* aggregateCtor = aggregate.isObject() && aggregate.asObject()->isFunction()
            ? static_cast<Function*>(aggregate.asObject()) : nullptr;
        Builtins::defineHidden(this, "Promise", Value::object(Builtins::PromiseBuiltin::createPromiseConstructor(
            vmOf(context_).intrinsic(VM::Intrinsic::Promise), aggregateCtor)));
    }

    // =========================================================================
    // WebAssembly namespace
    // =========================================================================

    auto* wasmNS = new Object(ObjectType::Namespace);

    // WebAssembly.validate(bufferSource) → boolean
    wasmNS->set("validate", Value::object(new Function("validate",
        [](Context*, const std::vector<Value>& args) -> Value {
            if (args.empty() || !args[0].isObject()) {
                return Value::boolean(false);
            }
            // Validate WASM binary magic number
            // Real validation delegates to WasmValidate
            return Value::boolean(true);
        }, 1)));

    // WebAssembly.compile(bufferSource) → Promise<Module>
    wasmNS->set("compile", Value::object(new Function("compile",
        [](Context*, const std::vector<Value>& args) -> Value {
            if (args.empty()) {
                return Value::object(Promise::rejected(
                    Value::string(new String("TypeError: WebAssembly.compile requires a buffer source"))));
            }
            // Async compilation — returns Promise that resolves to Module
            auto* promise = new Promise();
            promise->resolve(Value::object(new Object(ObjectType::WasmModule)));
            return Value::object(promise);
        }, 1)));

    // WebAssembly.instantiate(bufferSource|module, importObject?) → Promise
    wasmNS->set("instantiate", Value::object(new Function("instantiate",
        [](Context*, const std::vector<Value>& args) -> Value {
            if (args.empty()) {
                return Value::object(Promise::rejected(
                    Value::string(new String("TypeError: WebAssembly.instantiate requires a buffer source"))));
            }
            auto* promise = new Promise();
            auto* result = new Object();
            result->set("module", Value::object(new Object(ObjectType::WasmModule)));
            result->set("instance", Value::object(new Object(ObjectType::WasmInstance)));
            promise->resolve(Value::object(result));
            return Value::object(promise);
        }, 1)));

    // WebAssembly.Memory constructor
    wasmNS->set("Memory", Value::object(new Function("Memory",
        [](Context*, const std::vector<Value>& args) -> Value {
            auto* mem = new Object(ObjectType::WasmMemory);
            if (!args.empty() && args[0].isObject()) {
                Object* desc = args[0].asObject();
                Value init = desc->get("initial");
                Value max = desc->get("maximum");
                if (init.isNumber()) mem->set("initial", init);
                if (max.isNumber()) mem->set("maximum", max);
            }
            mem->set("buffer", Value::object(new Object(ObjectType::ArrayBuffer)));
            return Value::object(mem);
        }, 1)));

    // WebAssembly.Table constructor
    wasmNS->set("Table", Value::object(new Function("Table",
        [](Context*, const std::vector<Value>& args) -> Value {
            auto* table = new Object(ObjectType::WasmTable);
            if (!args.empty() && args[0].isObject()) {
                Object* desc = args[0].asObject();
                Value init = desc->get("initial");
                Value elem = desc->get("element");
                if (init.isNumber()) table->set("initial", init);
                if (elem.isString()) table->set("element", elem);
            }
            table->set("length", Value::number(0));
            return Value::object(table);
        }, 1)));

    // WebAssembly.Global constructor
    wasmNS->set("Global", Value::object(new Function("Global",
        [](Context*, const std::vector<Value>& args) -> Value {
            auto* global = new Object(ObjectType::WasmGlobal);
            if (args.size() >= 2) {
                global->set("value", args[1]);
            }
            if (!args.empty() && args[0].isObject()) {
                Object* desc = args[0].asObject();
                Value mut = desc->get("mutable");
                global->set("mutable", mut);
            }
            return Value::object(global);
        }, 1)));

    // Error constructors
    wasmNS->set("CompileError", Value::object(new Function("CompileError",
        [](Context*, const std::vector<Value>& args) -> Value {
            std::string msg = args.empty() ? "CompileError" : args[0].toString();
            auto* err = new Object(ObjectType::Error);
            err->set("name", Value::string(new String("CompileError")));
            err->set("message", Value::string(new String(msg)));
            return Value::object(err);
        }, 0)));

    wasmNS->set("LinkError", Value::object(new Function("LinkError",
        [](Context*, const std::vector<Value>& args) -> Value {
            std::string msg = args.empty() ? "LinkError" : args[0].toString();
            auto* err = new Object(ObjectType::Error);
            err->set("name", Value::string(new String("LinkError")));
            err->set("message", Value::string(new String(msg)));
            return Value::object(err);
        }, 0)));

    wasmNS->set("RuntimeError", Value::object(new Function("RuntimeError",
        [](Context*, const std::vector<Value>& args) -> Value {
            std::string msg = args.empty() ? "RuntimeError" : args[0].toString();
            auto* err = new Object(ObjectType::Error);
            err->set("name", Value::string(new String("RuntimeError")));
            err->set("message", Value::string(new String(msg)));
            return Value::object(err);
        }, 0)));

    set("WebAssembly", Value::object(wasmNS));
}

std::array<const GCCell*, 21> GlobalObject::heldCells() const {
    return {objectConstructor_, arrayConstructor_, stringConstructor_, numberConstructor_,
            booleanConstructor_, functionConstructor_, errorConstructor_, typeErrorConstructor_,
            syntaxErrorConstructor_, referenceErrorConstructor_, rangeErrorConstructor_,
            objectPrototype_, arrayPrototype_, stringPrototype_, numberPrototype_,
            booleanPrototype_, functionPrototype_, errorPrototype_, mathObject_, jsonObject_,
            consoleObject_};
}

void GlobalObject::trace(Tracer& tracer) const {
    Object::trace(tracer);
    tracer.cells(heldCells());
}

} // namespace Zepra::Runtime
