// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file function.cpp
 * @brief JavaScript function object implementation
 * 
 * Implements function calling, construction, and binding semantics
 * as specified in ECMAScript. Supports native, builtin, bytecode-compiled,
 * and bound function types.
 */

#include "runtime/objects/function.hpp"
#include <algorithm>
#include <stdexcept>
#include "runtime/execution/environment.hpp"
#include "runtime/execution/vm.hpp"
#include "bytecode/bytecode_generator.hpp"

namespace Zepra::Runtime {

// =============================================================================
// Constructors
// =============================================================================

Function::Function(const Frontend::FunctionDecl* decl, Environment* closure)
    : Object(ObjectType::Function), code_(std::make_shared<Code>()) {
    if (closure) ownRare().environment = closure;
    code_->functionDecl = decl;
    if (decl) {
        code_->name = decl->name();
        code_->arity = decl->params().size();
        code_->isGenerator = decl->isGenerator();
    }
}

Function::Function(const Frontend::FunctionExpr* expr, Environment* closure)
    : Object(ObjectType::Function), code_(std::make_shared<Code>()) {
    if (closure) ownRare().environment = closure;
    code_->functionExpr = expr;
    if (expr) {
        code_->name = expr->name();
        code_->arity = expr->params().size();
        code_->isGenerator = expr->isGenerator();
    }
}

Function::Function(const Frontend::ArrowFunctionExpr* arrow, Environment* closure)
    : Object(ObjectType::Function), code_(std::make_shared<Code>()) {
    if (closure) ownRare().environment = closure;
    code_->arrowExpr = arrow;
    code_->isArrow = true;
    if (arrow) code_->arity = arrow->params().size();
}

Function::Function(std::string name, NativeFn native, size_t arity)
    : Object(ObjectType::Function), code_(std::make_shared<Code>()) {
    code_->name = std::move(name);
    code_->arity = arity;
    code_->native = std::move(native);
}

Function::Function(std::string name, BuiltinFn builtin, size_t arity)
    : Object(ObjectType::Function), code_(std::make_shared<Code>()) {
    code_->name = std::move(name);
    code_->arity = arity;
    code_->builtin = std::move(builtin);
}

Function::Function(Function* target, Value boundThis, std::vector<Value> boundArgs)
    : Object(ObjectType::BoundFunction), code_(std::make_shared<Code>()) {
    Rare& rare = ownRare();
    rare.boundTarget = target;
    rare.boundThis = boundThis;
    rare.boundArgs = std::move(boundArgs);
    if (target) {
        code_->name = "bound " + target->name();
        // Adjust arity: max(0, target.arity - boundArgs.length)
        size_t targetArity = target->arity();
        size_t boundCount = rare.boundArgs.size();
        code_->arity = targetArity > boundCount ? targetArity - boundCount : 0;
    }
}

Function::Function(std::string name, size_t arity, bool isArrow, bool isGenerator, bool isAsync)
    : Object(ObjectType::Function), code_(std::make_shared<Code>()) {
    code_->name = std::move(name);
    code_->arity = arity;
    code_->isArrow = isArrow;
    code_->isAsync = isAsync;
    code_->isGenerator = isGenerator;
}

Function::Function(std::shared_ptr<Code> code) : Object(ObjectType::Function), code_(std::move(code)) {}

Function* Function::instantiateClosure() const {
    auto* closure = new Function(code_);
    closure->setPrototype(prototype());
    return closure;
}

const std::vector<std::string>& Function::localNames() const {
    static const std::vector<std::string> none;
    return code_->debugNames ? code_->debugNames->locals : none;
}

const std::vector<std::string>& Function::paramNames() const {
    static const std::vector<std::string> none;
    return code_->debugNames ? code_->debugNames->params : none;
}

void Function::adoptCompiledBody(const Function& compiled) {
    // Written to the shared code, not own(): the closures made before the
    // first call share it, and each would otherwise compile its own copy
    Code& code = *code_;
    code.chunk = compiled.code_->chunk;
    code.debugNames = compiled.code_->debugNames;
    unlistFlushable(compiled.code_.get());   // the log would count the body twice
    code.idleMajors = 0;
    // With flushing the record stays: the body may go back to it
    if (code.chunk && Bytecode::keepsLazyRecords()) {
        listFlushable(&code);
    } else {
        code.lazy.reset();
    }
    // Old closures of it now hold the body's new constants, through code
    // they share: the next collection keeps them (and makes them old)
    if (code.chunk) CellHeap::current().keepUntilOld(code.chunk->constants());
}

Function::Code& Function::ownCopy() {
    code_ = std::make_shared<Code>(*code_);
    if (code_->chunk && code_->lazy && Bytecode::keepsLazyRecords()) listFlushable(code_.get());
    return *code_;
}

// The flushable bodies of this thread (each thread has its own heap and
// its own functions). A plain pointer: nothing to destroy at thread exit,
// when functions may outlive it.
Function::Code*& Function::flushableHead() {
    static thread_local Code* head = nullptr;
    return head;
}

void Function::listFlushable(Code* code) {
    if (code->flushLink.listed) return;
    Code*& head = flushableHead();
    code->flushLink.prev = nullptr;
    code->flushLink.next = head;
    if (head) head->flushLink.prev = code;
    head = code;
    code->flushLink.listed = true;
    Bytecode::watchMajorCollections();
}

void Function::unlistFlushable(Code* code) {
    FlushLink& link = code->flushLink;
    if (!link.listed) return;
    if (link.prev) link.prev->flushLink.next = link.next;
    else if (flushableHead() == code) flushableHead() = link.next;
    if (link.next) link.next->flushLink.prev = link.prev;
    link.prev = link.next = nullptr;
    link.listed = false;
}

Function::FlushStats Function::ageBodies(unsigned limit, bool flush) {
    limit = std::max(limit, 2u);
    FlushStats stats;
    const bool log = Bytecode::flushLogEnabled();
    if (log) CellHeap::current().finalizeAll();   // count no body whose function is dead
    for (Code* code = flushableHead(); code;) {
        Code* next = code->flushLink.next;
        size_t bytes = log ? code->chunk->memoryBytes() : 0;   // only the log shows sizes
        if (log && code->debugNames) {
            bytes += sizeof(DebugNames) + (code->debugNames->params.capacity() + code->debugNames->locals.capacity()) * sizeof(std::string);
        }
        if (log) {
            size_t held = 0;
            for (const Value& value : code->chunk->constants()) {
                if (value.isString()) held += sizeof(String) + static_cast<String*>(value.asObject())->value().capacity();
                else if (value.isObject()) held += sizeof(Function) + sizeof(Code);
            }
            stats.constantBytes += held;
            if (code->idleMajors >= 3) stats.constantIdle4Bytes += held;   // 4 with this one
        }
        if (!code->lazy) {
            const int large = code->sourceEnd - code->sourceStart >= 128;
            if (code->idleMajors < UINT8_MAX) ++code->idleMajors;
            ++stats.eager[large];
            stats.eagerBytes[large] += bytes;
            if (code->idleMajors >= 4) {
                ++stats.eagerIdle4[large];
                stats.eagerIdle4Bytes[large] += bytes;
            }
            code = next;
            continue;
        }
        ++stats.bodies;
        stats.bytes += bytes;
        if (code->idleMajors < UINT8_MAX) ++code->idleMajors;
        const unsigned age = std::min<unsigned>(code->idleMajors, FlushStats::kAges) - 1;
        ++stats.byAge[age];
        stats.bytesByAge[age] += bytes;
        if (flush && code->idleMajors >= limit) {
            // No frame runs it (noteFrame). Its constants are freed by the
            // next major collection; closures made from them keep their own code
            unlistFlushable(code);
            code->chunk.reset();
            code->debugNames.reset();
            code->flushedBefore = true;
            ++stats.flushed;
            stats.flushedBytes += bytes;
        }
        code = next;
    }
    return stats;
}

void Function::setBytecodeChunk(std::shared_ptr<const Bytecode::BytecodeChunk> chunk) {
    Code& code = own();
    code.chunk = std::move(chunk);
    // Without a record it is listed only to be counted
    if (code.chunk && (code.lazy ? Bytecode::keepsLazyRecords() : Bytecode::flushLogEnabled())) listFlushable(&code);
}

void Function::setDebugNames(std::vector<std::string> params, std::vector<std::string> locals) {
    own().debugNames = std::make_shared<const DebugNames>(DebugNames{std::move(params), std::move(locals)});
}

// =============================================================================
// Function::call - Execute the function
// =============================================================================

Value Function::call(Context* ctx, Value thisValue, const std::vector<Value>& args) {
    // Handle bound functions - unwrap and prepend bound arguments
    if (isBound() && boundTarget()) {
        // Combine bound args with call args
        std::vector<Value> combinedArgs;
        combinedArgs.reserve(boundArgs().size() + args.size());
        combinedArgs.insert(combinedArgs.end(), boundArgs().begin(), boundArgs().end());
        combinedArgs.insert(combinedArgs.end(), args.begin(), args.end());
        
        // Use bound 'this' value (ignore passed thisValue)
        return boundTarget()->call(ctx, boundThis(), combinedArgs);
    }
    
    // Handle builtin functions (with FunctionCallInfo)
    if (code_->builtin) {
        FunctionCallInfo info(ctx, thisValue, args);
        return code_->builtin(info);
    }
    
    // Handle native functions (simple signature)
    if (code_->native) {
        return code_->native(ctx, args);
    }
    
    // Bytecode functions run on the VM executing the caller, with the same
    // globals and frame layout as a call from script
    if (isCompiled()) {
        VM* vm = VM::current();
        if (!vm) {
            throw std::runtime_error("Cannot call '" + name() + "' outside a running script");
        }
        return vm->executeCallback(this, thisValue, args);
    }

    throw std::runtime_error("Function '" + name() + "' has no compiled body");
}

// =============================================================================
// Function::construct - Call function as constructor (new)
// =============================================================================

Value Function::construct(Context* ctx, const std::vector<Value>& args) {
    // Arrow functions cannot be constructors
    if (code_->isArrow) {
        // In a full implementation, this would throw TypeError:
        // "ArrowFunctionName is not a constructor"
        return Value::undefined();
    }
    
    // Bound functions delegate to the target
    if (isBound() && boundTarget()) {
        // Combine bound args with construct args
        std::vector<Value> combinedArgs;
        combinedArgs.reserve(boundArgs().size() + args.size());
        combinedArgs.insert(combinedArgs.end(), boundArgs().begin(), boundArgs().end());
        combinedArgs.insert(combinedArgs.end(), args.begin(), args.end());
        
        return boundTarget()->construct(ctx, combinedArgs);
    }
    
    // Create new instance object
    Object* instance = new Object();
    
    // Set prototype chain: instance.[[Prototype]] = F.prototype
    Value protoValue = get("prototype");
    if (protoValue.isObject()) {
        instance->setPrototype(protoValue.asObject());
    } else {
        // Use Object.prototype as fallback
        // In full implementation, this comes from the realm
    }
    
    // Call the function with 'this' set to the new instance
    Value result = call(ctx, Value::object(instance), args);
    
    // If the constructor returns an object, use that instead
    // Otherwise, return the newly created instance
    if (result.isObject()) {
        return result;
    }
    
    return Value::object(instance);
}

// =============================================================================
// Function.prototype methods
// =============================================================================

Function* Function::bind(Value thisArg, const std::vector<Value>& args) {
    // Create a new bound function wrapping this function
    return new Function(this, thisArg, args);
}

Value Function::apply(Context* ctx, Value thisArg, const std::vector<Value>& args) {
    // apply() is just call() with an array of arguments
    return call(ctx, thisArg, args);
}

void Function::trace(Tracer& tracer) const {
    Object::trace(tracer);
    tracer.cells(upvalues_);
    tracer.cell(homeObject_);
    // The compiled code's constants (strings, nested functions)
    if (code_->chunk) tracer.values(code_->chunk->constants());
    if (!rare_) return;
    tracer.cell(rare_->boundTarget);
    tracer.value(rare_->boundThis);
    tracer.values(rare_->boundArgs);
    tracer.cell(rare_->fieldInitializer);
    // A native function's captures are opaque: retain() lists the cells they need
    tracer.cells(rare_->retained);
}

} // namespace Zepra::Runtime
