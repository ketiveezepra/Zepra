// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file error.cpp
 * @brief Error and its subtypes: constructors, prototypes, toString, stack
 */

#include "builtins/error.hpp"
#include "builtins/builtin_helpers.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/object_operations.hpp"

namespace Zepra::Builtins {

using Runtime::Error;
using Runtime::FunctionCallInfo;
using Runtime::JSError;
using Runtime::VM;

namespace {

// obj.name as script sees it (accessors and the prototype chain included)
Value member(const Value& object, const std::string& name) {
    if (VM* vm = VM::current()) return vm->getMember(object, name);
    return object.asObject()->get(name);
}

// ToString (ECMA-262 7.1.17): an object through its own toString/valueOf, and
// a Symbol is a TypeError
std::string textOf(const Value& value) {
    Value primitive = value;
    if (Runtime::Ops::isObject(value)) {
        if (VM* vm = VM::current()) primitive = vm->toPrimitiveValue(value, true);
    }
    if (primitive.isSymbol()) throw JSError("TypeError", "Cannot convert a Symbol value to a string");
    return primitive.toString();
}

// (without running script: a getter of the page's on Error.prototype would be
// handed the errors of another site's scripts as they are made)
std::string stackHeader(const Value& error) {
    const Value name = Runtime::dataPropertyOf(error, "name");
    const Value message = Runtime::dataPropertyOf(error, "message");
    std::string header = name.isUndefined() || Runtime::Ops::isObject(name) ? "Error" : name.toString();
    const std::string text = message.isUndefined() || Runtime::Ops::isObject(message) ? "" : message.toString();
    if (header.empty()) return text;
    return text.empty() ? header : header + ": " + text;
}

std::string currentStackTrace() {
    VM* vm = VM::current();
    return vm ? vm->captureStackTrace() : std::string();
}

// The error to initialise: `this` when a subclass constructor calls super(),
// otherwise a new Error object
Object* errorTarget(const Value& self, Object* prototype, const std::string& name) {
    if (self.isObject() && self.asObject()->prototype() != prototype &&
        inheritsFrom(self.asObject(), prototype)) {
        return self.asObject();
    }
    auto* error = new Error("", name);
    // `name` and `message` come from the prototype unless the caller gives a message
    error->deleteProperty("name");
    error->deleteProperty("message");
    error->setPrototype(prototype);
    return error;
}

void initialiseError(Object* target, const Value& message, const Value& options) {
    if (!message.isUndefined()) defineHidden(target, "message", makeString(textOf(message)));
    // InstallErrorCause (20.5.8.1): HasProperty, then Get (it may be a getter)
    if (Runtime::Ops::isObject(options) && Runtime::Ops::hasProperty(options.asObject(), "cause")) {
        defineHidden(target, "cause", member(options, "cause"));
    }
    defineHidden(target, "stack",
                 makeString(stackHeader(Value::object(target)) + "\n" + currentStackTrace()));
}

} // namespace

Object* ErrorBuiltin::createErrorPrototype() {
    auto* prototype = new Object();
    defineHidden(prototype, "name", makeString("Error"));
    defineHidden(prototype, "message", makeString(""));

    defineMethod(prototype, "toString", [](const FunctionCallInfo& info) -> Value {
        const Value self = info.thisValue();
        if (!self.isObject()) {
            throw JSError("TypeError", "Error.prototype.toString requires that 'this' be an Object");
        }
        // 20.5.3.4: name is read and converted before message is read
        const Value name = member(self, "name");
        const std::string nameText = name.isUndefined() ? "Error" : textOf(name);
        const Value message = member(self, "message");
        const std::string messageText = message.isUndefined() ? "" : textOf(message);
        if (nameText.empty()) return makeString(messageText);
        if (messageText.empty()) return makeString(nameText);
        return makeString(nameText + ": " + messageText);
    }, 0);
    return prototype;
}

Function* ErrorBuiltin::createConstructor(const std::string& name, Object* prototype, Function* parent) {
    auto* constructor = Zepra::Runtime::retaining(new Function(name, [name, prototype](const FunctionCallInfo& info) -> Value {
        Object* target = errorTarget(info.thisValue(), prototype, name);
        initialiseError(target, info.argument(0), info.argument(1));
        return Value::object(target);
    }, 1), prototype);

    defineHidden(constructor, "prototype", Value::object(prototype));
    defineHidden(prototype, "constructor", Value::object(constructor));
    if (parent) {
        // TypeError.prototype -> Error.prototype, and TypeError -> Error for statics
        prototype->setPrototype(parent->get("prototype").asObject());
        constructor->setPrototype(parent);
        defineHidden(prototype, "name", makeString(name));
        defineHidden(prototype, "message", makeString(""));
    } else {
        // Error.isError(value) (20.5.2.1): whether it is an Error object, by
        // what it is and not by its prototype chain
        defineMethod(constructor, "isError", [](const FunctionCallInfo& info) -> Value {
            const Value value = info.argument(0);
            return Value::boolean(Runtime::Ops::isObject(value) && dynamic_cast<Error*>(value.asObject()) != nullptr);
        }, 1);
        defineMethod(constructor, "captureStackTrace", [](const FunctionCallInfo& info) -> Value {
            if (!info.argument(0).isObject()) {
                throw JSError("TypeError", "Error.captureStackTrace requires an object");
            }
            Object* target = info.argument(0).asObject();
            defineHidden(target, "stack",
                         makeString(stackHeader(info.argument(0)) + "\n" + currentStackTrace()));
            return Value::undefined();
        }, 2);
    }
    return constructor;
}

Function* ErrorBuiltin::createAggregateErrorConstructor(Object* prototype, Function* parent) {
    auto* constructor = Zepra::Runtime::retaining(new Function("AggregateError", [prototype](const FunctionCallInfo& info) -> Value {
        Object* target = errorTarget(info.thisValue(), prototype, "AggregateError");
        initialiseError(target, info.argument(1), info.argument(2));

        // 20.5.7.1.1 step 5: IterableToList(errors), after the message and
        // the cause; a value that is not iterable is a TypeError
        std::vector<Value> errors;
        const Value list = info.argument(0);
        if (VM* vm = VM::current()) {
            vm->forOf(list, [&](const Value& error) {
                errors.push_back(error);
                return true;
            });
        } else if (list.isObject()) {
            Object* source = list.asObject();
            const double length = source->get("length").toNumber();
            for (uint32_t i = 0; i < length && i < (1u << 24); ++i) errors.push_back(source->get(i));
        }
        defineHidden(target, "errors", Value::object(Runtime::collectable(new Runtime::Array(std::move(errors)))));
        return Value::object(target);
    }, 2), prototype);

    defineHidden(constructor, "prototype", Value::object(prototype));
    defineHidden(prototype, "constructor", Value::object(constructor));
    prototype->setPrototype(parent->get("prototype").asObject());
    constructor->setPrototype(parent);
    defineHidden(prototype, "name", makeString("AggregateError"));
    defineHidden(prototype, "message", makeString(""));
    return constructor;
}

Function* ErrorBuiltin::createSuppressedErrorConstructor(Object* prototype, Function* parent) {
    // SuppressedError(error, suppressed, message)
    auto* constructor = Zepra::Runtime::retaining(new Function("SuppressedError", [prototype](const FunctionCallInfo& info) -> Value {
        Object* target = errorTarget(info.thisValue(), prototype, "SuppressedError");
        initialiseError(target, info.argument(2), Value::undefined());
        defineHidden(target, "error", info.argument(0));
        defineHidden(target, "suppressed", info.argument(1));
        return Value::object(target);
    }, 3), prototype);

    defineConstant(constructor, "prototype", Value::object(prototype));
    defineHidden(prototype, "constructor", Value::object(constructor));
    prototype->setPrototype(parent->get("prototype").asObject());
    constructor->setPrototype(parent);
    defineHidden(prototype, "name", makeString("SuppressedError"));
    defineHidden(prototype, "message", makeString(""));
    return constructor;
}

} // namespace Zepra::Builtins
