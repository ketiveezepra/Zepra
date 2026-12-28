#pragma once

/**
 * @file function.hpp
 * @brief JavaScript function objects
 */

#include "config.hpp"
#include <algorithm>
#include "object.hpp"
#include "value.hpp"
#include "frontend/ast.hpp"
#include <functional>
#include <vector>
#include <memory>
#include <string>

namespace Zepra::Bytecode {
class BytecodeChunk;
struct LazyFunction;
}

namespace Zepra::Runtime {

// Forward declarations
class VM;
class Environment;
class Context;

/**
 * @brief Runtime upvalue for capturing variables in closures
 * 
 * An upvalue is either "open" (pointing to a stack slot) or 
 * "closed" (containing the captured value directly).
 */
class RuntimeUpvalue : public GCCell {
public:
    explicit RuntimeUpvalue(Value* location) 
        : location_(location), closed_(Value::undefined()), isClosed_(false) {}
    
    Value* location() const { return location_; }
    
    Value get() const {
        return isClosed_ ? closed_ : *location_;
    }
    
    void set(Value value) {
        if (isClosed_) {
            closed_ = value;
            gcWrite(value);
        } else {
            *location_ = value;
        }
    }
    
    // Close the upvalue (copy value from stack to this object)
    void close() {
        if (!isClosed_) {
            closed_ = *location_;
            isClosed_ = true;
            gcWrite(closed_);
        }
    }
    
    // Point a closed upvalue at a stack slot again (a generator or async
    // function resuming); the caller has copied the closed value there
    void reopen(Value* location) {
        location_ = location;
        isClosed_ = false;
    }

    bool isClosed() const { return isClosed_; }
    
    // Linked list for open upvalues
    RuntimeUpvalue* next = nullptr;

    // An open upvalue's slot is on a VM stack, which is traced as a root
    void trace(Tracer& tracer) const override {
        if (isClosed_) tracer.value(closed_);
    }
    
private:
    Value* location_;   // Points to stack slot when open
    Value closed_;      // Holds value when closed
    bool isClosed_;
};

/**
 * @brief Information about a function call, used by native builtins
 */
class FunctionCallInfo {
public:
    FunctionCallInfo(Context* ctx, Value thisValue, const std::vector<Value>& args)
        : ctx_(ctx), thisValue_(thisValue), args_(args) {}
    
    /// Get the context
    Context* context() const { return ctx_; }
    
    /// Get the 'this' value
    Value thisValue() const { return thisValue_; }
    
    /// Get argument count
    size_t argumentCount() const { return args_.size(); }
    
    /// Get argument at index (returns undefined if out of bounds)
    Value argument(size_t index) const {
        if (index >= args_.size()) {
            return Value::undefined();
        }
        return args_[index];
    }
    
    /// Get all arguments
    const std::vector<Value>& arguments() const { return args_; }
    
private:
    Context* ctx_;
    Value thisValue_;
    const std::vector<Value>& args_;
};

/**
 * @brief Native function callback type (simple form)
 */
using NativeFn = std::function<Value(Context*, const std::vector<Value>&)>;

/**
 * @brief Native builtin function callback type (with FunctionCallInfo)
 */
using BuiltinFn = std::function<Value(const FunctionCallInfo&)>;

/**
 * @brief JavaScript function object
 */
class Function : public Object {
public:
    /**
     * @brief Create a JavaScript function from AST
     */
    Function(const Frontend::FunctionDecl* decl, Environment* closure);
    Function(const Frontend::FunctionExpr* expr, Environment* closure);
    Function(const Frontend::ArrowFunctionExpr* arrow, Environment* closure);
    
    /**
     * @brief Create a native function
     */
    Function(std::string name, NativeFn native, size_t arity);
    
    /**
     * @brief Create a builtin function (with FunctionCallInfo)
     */
    Function(std::string name, BuiltinFn builtin, size_t arity);
    
    /**
     * @brief Create a bound function
     */
    Function(Function* target, Value boundThis, std::vector<Value> boundArgs);

    /**
     * @brief Create a bytecode function; the compiler then sets its chunk and
     * frame layout. arity is the expected argument count (fn.length).
     */
    Function(std::string name, size_t arity, bool isArrow, bool isGenerator, bool isAsync);

    /**
     * @brief Frame layout of a bytecode function, set by the compiler
     *
     * Parameter slots follow the receiver in slot 0; a rest parameter takes
     * the last of them. Non-arrow functions reserve the slot after the
     * parameters for `arguments`, which is filled only when the body reads it.
     */
    struct FrameLayout {
        uint16_t parameterSlots = 0;
        bool hasRest = false;
        bool hasArgumentsSlot = false;
        bool usesArguments = false;
        bool mapsArguments = false;           // sloppy, simple parameters: `arguments` follows them (ECMA-262 10.4.4)
        bool yieldsAfterParameters = false;   // a generator that begins with OP_INITIAL_YIELD
        // Sloppy code: its `arguments` has an own `callee`, the function
        // itself (ECMA-262 10.4.4.7 CreateMappedArgumentsObject)
        bool sloppyArguments = false;
    };
    void setFrameLayout(const FrameLayout& layout) { Code& code = own(); code.layout = layout; code.hasLayout = true; }
    const FrameLayout* frameLayout() const { return code_->hasLayout ? &code_->layout : nullptr; }

    /**
     * @brief A new closure of this compiled function, made each time its
     * function expression is evaluated: shares the bytecode and metadata,
     * starts with no upvalues and no own properties.
     */
    Function* instantiateClosure() const;
    
    ~Function() override = default;
    
    // Function info
    const std::string& name() const { return code_->name; }
    size_t arity() const { return code_->arity; }
    bool isNative() const { return code_->native != nullptr || code_->builtin != nullptr; }
    bool isBuiltin() const { return code_->builtin != nullptr; }
    bool isBound() const { return objectType_ == ObjectType::BoundFunction; }
    bool isArrow() const { return code_->isArrow; }
    bool isAsync() const { return code_->isAsync; }
    /// A module with top-level await is compiled as an async function
    void setAsync(bool async) { own().isAsync = async; }
    bool isGenerator() const { return code_->isGenerator; }
    void setGenerator(bool generator) { own().isGenerator = generator; }
    /// A method, getter or setter of a class or object literal, or a
    /// built-in function that is not a constructor
    void setMethod() { own().isMethod = true; }
    /// A class's constructor: [[Call]] throws a TypeError, only `new`,
    /// super() and Reflect.construct run it (ECMA-262 10.2.1 step 2)
    void setClassConstructor() { own().isClassConstructor = true; }
    bool isClassConstructor() const { return code_->isClassConstructor; }
    /// %eval%: a call of it by the name `eval` is a direct eval
    void setIntrinsicEval() { own().isIntrinsicEval = true; }
    bool isIntrinsicEval() const { return code_->isIntrinsicEval; }
    /// Has [[Construct]]: not arrows, methods, async functions or generators;
    /// a bound function when its target has
    bool isConstructor() const {
        if (isBound() && boundTarget()) return boundTarget()->isConstructor();
        return !code_->isArrow && !code_->isMethod && !code_->isAsync && !code_->isGenerator;
    }
    
    /// The realm (VM::realm()) it was made in: it runs there, with that realm's
    /// globals and intrinsics, whichever VM calls it (ECMA-262 10.2, [[Realm]]).
    /// 0: made outside any realm, it runs in its caller's
    uint32_t realm() const { return realm_; }
    void setRealm(uint32_t realm) { realm_ = realm; }

    // Closure access
    Environment* closure() const { return rare_ ? rare_->environment : nullptr; }
    
    // AST access (for interpreted execution)
    const Frontend::FunctionDecl* functionDecl() const { return code_->functionDecl; }
    const Frontend::FunctionExpr* functionExpr() const { return code_->functionExpr; }
    const Frontend::ArrowFunctionExpr* arrowExpr() const { return code_->arrowExpr; }
    
    // Native function access
    const NativeFn& nativeFunction() const { return code_->native; }
    const BuiltinFn& builtinFunction() const { return code_->builtin; }
    
    // Bytecode access (for compiled functions)
    const Bytecode::BytecodeChunk* bytecodeChunk() const { return code_->chunk.get(); }
    /// The compiled body, shared by the function in its script's constants
    /// and every closure made from it: it is freed with the last of them
    void setBytecodeChunk(std::shared_ptr<const Bytecode::BytecodeChunk> chunk);
    /// A script function: compiled, or compiled on its first call
    bool isCompiled() const { return code_->chunk != nullptr || code_->lazy != nullptr; }

    /// Lazy compilation: most of a page's functions never run, so a function
    /// keeps where its source is, and its body is compiled when first called
    /// (Bytecode::compileLazy). Its frame layout is set from the start.
    const Bytecode::LazyFunction* lazySource() const { return code_->chunk ? nullptr : code_->lazy.get(); }
    void setLazySource(std::shared_ptr<const Bytecode::LazyFunction> lazy) { own().lazy = std::move(lazy); }

    /// Bytecode flushing: a body compiled on its first call that no call
    /// has used for a few major collections is dropped, and its next call
    /// compiles it again from its record (Bytecode::compileLazy).
    /// A call: its body is in use. False when it has no body yet.
    bool noteCall() {
        Code& code = *code_;
        code.idleMajors = 0;
        return code.chunk != nullptr;
    }
    /// A frame holds it (a running call, a suspended generator or async
    /// body): every collection says so as it traces the frame, so a body
    /// with a frame never grows old
    void noteFrame() const { code_->idleMajors = 0; }
    /// The record is kept with a compiled body, so that it can be flushed
    bool isFlushable() const { return code_->chunk != nullptr && code_->lazy != nullptr; }
    /// Its body was flushed at least once
    bool wasFlushed() const { return code_->flushedBefore; }

    struct FlushStats {
        static constexpr unsigned kAges = 9;   // idle for 1..8 majors, and for more
        // Sizes are counted only with ZEPRA_BYTECODE_FLUSH_LOG
        size_t bodies = 0, bytes = 0;          // flushable bodies before this call
        size_t byAge[kAges] = {}, bytesByAge[kAges] = {};
        size_t flushed = 0, flushedBytes = 0;
        // With ZEPRA_BYTECODE_FLUSH_LOG: the bodies compiled with their
        // script, which have no record to go back to ([1]: 128 bytes of
        // source or more), and the cells (strings, nested functions) that
        // every body's constants hold, all bodies and those idle for 4 majors
        size_t eager[2] = {}, eagerBytes[2] = {}, eagerIdle4[2] = {}, eagerIdle4Bytes[2] = {};
        size_t constantBytes = 0, constantIdle4Bytes = 0;
    };
    /// After a major collection: every flushable body on this thread is one
    /// collection older, and (with `flush`) those idle for `limit` of them
    /// go back to their records. `limit` is at least 2: a frame made since
    /// the collection before this one was traced by this one.
    static FlushStats ageBodies(unsigned limit, bool flush);
    /// Takes the body and debug names `compiled` was given, for this function
    /// and every closure that shares its code
    void adoptCompiledBody(const Function& compiled);
    
    // Bound function access
    Function* boundTarget() const { return rare_ ? rare_->boundTarget : nullptr; }
    const Value& boundThis() const { return rare().boundThis; }
    const std::vector<Value>& boundArgs() const { return rare().boundArgs; }
    
    // Upvalue access
    void addUpvalue(RuntimeUpvalue* upvalue) { upvalues_.push_back(upvalue); gcWrite(upvalue); }
    RuntimeUpvalue* upvalue(size_t index) const { 
        return index < upvalues_.size() ? upvalues_[index] : nullptr; 
    }
    size_t upvalueCount() const { return upvalues_.size(); }

    // The object a method was defined on (a class prototype, a class, or an
    // object literal): super.x reads from its prototype
    Object* homeObject() const { return homeObject_; }
    void setHomeObject(Object* home) { homeObject_ = home; gcWrite(home); }

    // A class constructor's instance field initializers, run on each new
    // object (base classes on entry, derived ones after super())
    Function* fieldInitializer() const { return rare_ ? rare_->fieldInitializer : nullptr; }
    void setFieldInitializer(Function* initializer) { if (initializer || rare_) ownRare().fieldInitializer = initializer; gcWrite(initializer); }

    // Its text in the script it came from (Function.prototype.toString);
    // empty for builtins, bound functions and functions compiled without it
    void setSourceText(std::shared_ptr<const std::string> script, uint32_t start, uint32_t end) {
        Code& code = own();
        code.sourceScript = std::move(script);
        code.sourceStart = start;
        code.sourceEnd = end;
    }
    std::string sourceText() const {
        const Code& c = *code_;
        if (!c.sourceScript || c.sourceEnd <= c.sourceStart || c.sourceEnd > c.sourceScript->size()) return {};
        return c.sourceScript->substr(c.sourceStart, c.sourceEnd - c.sourceStart);
    }

    // Source metadata for debugging
    const std::string& sourceFile() const { return code_->sourceFile; }
    uint32_t sourceLine() const { return code_->sourceLine; }
    void setSourceFile(const std::string& file) { own().sourceFile = file; }
    void setSourceLine(uint32_t line) { own().sourceLine = line; }
    
    // Closure environment access for debugger
    Environment* getClosureEnvironment() const { return rare_ ? rare_->environment : nullptr; }

    // Call support
    Value call(Context* ctx, Value thisValue, const std::vector<Value>& args);
    Value construct(Context* ctx, const std::vector<Value>& args);
    
    // Function.prototype methods
    Function* bind(Value thisArg, const std::vector<Value>& args);
    Value apply(Context* ctx, Value thisArg, const std::vector<Value>& args);
    
private:
    struct Code;
    /// A flushable body's place in its thread's list. A copy of the code
    /// starts outside the list.
    struct FlushLink {
        Code* prev = nullptr;
        Code* next = nullptr;
        bool listed = false;
        FlushLink() = default;
        FlushLink(const FlushLink&) {}
        FlushLink& operator=(const FlushLink&) { return *this; }
    };
    /// What the closures of one compiled function have in common, or a native
    /// function's code: made once, held by each of them
    struct Code {
        std::string name;
        size_t arity = 0;
        bool isArrow = false;
        bool isAsync = false;
        bool isGenerator = false;
        bool isMethod = false;
        bool isClassConstructor = false;
        bool isIntrinsicEval = false;
        bool hasLayout = false;
        FrameLayout layout;
        std::shared_ptr<const Bytecode::BytecodeChunk> chunk;   // compiled functions
        std::shared_ptr<const Bytecode::LazyFunction> lazy;     // until the first call compiles it
        NativeFn native;
        BuiltinFn builtin;
        // Its text, and where it is, for toString and the debugger
        std::shared_ptr<const std::string> sourceScript;   // shared by the script's functions
        uint32_t sourceStart = 0, sourceEnd = 0;
        std::string sourceFile;
        uint32_t sourceLine = 0;
        const Frontend::FunctionDecl* functionDecl = nullptr;
        const Frontend::FunctionExpr* functionExpr = nullptr;
        const Frontend::ArrowFunctionExpr* arrowExpr = nullptr;
        // Bytecode flushing: major collections since its last call
        mutable uint8_t idleMajors = 0;
        bool flushedBefore = false;
        FlushLink flushLink;

        Code() = default;
        Code(const Code&) = default;
        ~Code() { if (flushLink.listed) unlistFlushable(this); }
    };
    static Code*& flushableHead();
    static void listFlushable(Code* code);
    static void unlistFlushable(Code* code);
    Code& ownCopy();
    /// What few functions have
    struct Rare {
        Function* boundTarget = nullptr;
        Value boundThis;
        std::vector<Value> boundArgs;
        Function* fieldInitializer = nullptr;
        Environment* environment = nullptr;
        std::vector<const GCCell*> retained;  // cells native or builtin code captured
    };

    /// The code to change: a copy if other closures hold it too
    Code& own() {
        if (code_.use_count() > 1) return ownCopy();
        return *code_;
    }
    Rare& ownRare() {
        if (!rare_) rare_ = std::make_unique<Rare>();
        return *rare_;
    }
    const Rare& rare() const {
        static const Rare none;
        return rare_ ? *rare_ : none;
    }

    explicit Function(std::shared_ptr<Code> code);

    uint32_t realm_ = realmOfNewFunctions();   // first: it fits in the padding at the end of Object
    std::shared_ptr<Code> code_;
    std::vector<RuntimeUpvalue*> upvalues_;   // captured variables
    Object* homeObject_ = nullptr;
    std::unique_ptr<Rare> rare_;
    static uint32_t realmOfNewFunctions();   // VM::realmOfNewFunctions()

public:
    // Every cell and value this object holds (the GC traces through it)
    void trace(Tracer& tracer) const override;  // in function.cpp (needs the bytecode chunk)

    /// A cell this native function's C++ code captured: kept alive with it
    void retain(const GCCell* cell) { if (cell) { ownRare().retained.push_back(cell); gcWrite(cell); } }
    void retain(const Value& value) { retain(cellOf(value)); }
    void retain(const std::vector<Value>& values) { for (const Value& v : values) retain(v); }
};

/**
 * @brief Create a native function
 */
/// `fn`, after it retains the cells its native code captured:
/// retaining(new Function("f", [proto](...) {...}), proto)
template<typename F, typename... Captured>
inline F* retaining(F* fn, const Captured&... captured) {
    (fn->retain(captured), ...);
    return fn;
}

inline Function* createNativeFunction(const std::string& name, 
                                       NativeFn fn, 
                                       size_t arity = 0) {
    return new Function(name, std::move(fn), arity);
}

} // namespace Zepra::Runtime
