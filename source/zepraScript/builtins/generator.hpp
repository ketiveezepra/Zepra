#pragma once

/**
 * @file generator.hpp
 * @brief ES6 Generator Object implementation
 */

#include "../config.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"
#include <deque>

namespace Zepra::Builtins {

/**
 * @brief JavaScript Generator Object
 * 
 * Represents the iterator object returned by calling a generator function.
 * Wraps the VM's GeneratorFrame which tracks execution state.
 */
class GeneratorObject : public Runtime::Object {
public:
    GeneratorObject(Runtime::Function* function, Runtime::Value thisBinding, const std::vector<Runtime::Value>& args);
    ~GeneratorObject() override = default;

    // The internal VM state for this generator
    Runtime::GeneratorFrame frame;
    // Initial arguments passed to the generator function
    std::vector<Runtime::Value> initialArgs;

    // Every cell and value this object holds (the GC traces through it)
    void trace(Runtime::Tracer& tracer) const override {
        Runtime::Object::trace(tracer);
        frame.trace(tracer);
        tracer.values(initialArgs);
    }
};

/**
 * @brief What calling an async generator function returns (ECMA-262 27.6)
 *
 * Each next(), throw() and return() is a request with a promise. The body
 * answers them in order, one per yield; VM::asyncGeneratorStep runs it.
 */
class AsyncGeneratorObject : public Runtime::Object {
public:
    enum class State { SuspendedStart, SuspendedYield, Executing, AwaitingReturn, Completed };
    struct Request {
        Runtime::VM::Resume kind;
        Runtime::Value value;
        Runtime::Promise* promise;
    };

    AsyncGeneratorObject(Runtime::Function* function, Runtime::Value thisBinding, const std::vector<Runtime::Value>& args);

    void add(const Request& request);

    Runtime::GeneratorFrame frame;
    std::vector<Runtime::Value> initialArgs;
    std::deque<Request> requests;
    State state = State::SuspendedStart;

    void trace(Runtime::Tracer& tracer) const override;
};

/**
 * @brief Generator builtin methods (Generator.prototype)
 */
class GeneratorBuiltin {
public:
    // Generator.prototype.next(value)
    static Runtime::Value next(const Runtime::FunctionCallInfo& info);
    
    // Generator.prototype.return(value)
    static Runtime::Value return_(const Runtime::FunctionCallInfo& info);
    
    // Generator.prototype.throw(exception)
    static Runtime::Value throw_(const Runtime::FunctionCallInfo& info);
    
    // Create the Generator.prototype object
    static Runtime::Object* createGeneratorPrototype();

    // %AsyncIteratorPrototype% and %AsyncGeneratorPrototype%
    static Runtime::Object* createAsyncIteratorPrototype();
    static Runtime::Object* createAsyncGeneratorPrototype();
};

} // namespace Zepra::Builtins
