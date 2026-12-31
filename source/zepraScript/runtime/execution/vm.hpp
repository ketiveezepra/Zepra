#pragma once

/**
 * @file vm.hpp
 * @brief Virtual Machine for bytecode execution
 */

#include "config.hpp"
#include "runtime/objects/value.hpp"
#include "runtime/objects/object.hpp"
#include "environment.hpp"
#include "reserved_stack.hpp"
#include "bytecode/opcode.hpp"
#include <vector>
#include <unordered_set>
#include <map>
#include <memory>
#include <functional>
#include <stack>
#include <deque>
#include <unordered_map>
#include <stdexcept>
#include "jit/jit_profiler.hpp"
#include "jit/baseline_jit.hpp"

namespace Zepra::Builtins { class AsyncGeneratorObject; }

namespace Zepra::Runtime {

// Forward declarations
class Context;
class Object;
class Array;
class Function;
class RuntimeUpvalue;
class ResourceMonitor;
struct SandboxConfig;
class Promise;

}  // namespace Zepra::Runtime

namespace Zepra::GC {
class Heap;
}

namespace Zepra::Bytecode {
class BytecodeChunk;
}

namespace Zepra::Debug {
class Debugger;
}

namespace Zepra::Runtime {

/**
 * @brief Call frame for function execution
 */
struct CallFrame {
    Function* function = nullptr;
    const uint8_t* ip = nullptr;        // Instruction pointer
    size_t stackBase = 0;               // Base of this frame in operand stack
    Environment* environment = nullptr; // Current scope
    Value thisValue;                    // 'this' binding
};

/**
 * @brief Execution result
 */
struct ExecutionResult {
    enum class Status {
        Success,
        Exception,
        Error
    };
    
    Status status = Status::Success;
    Value value;
    std::string error;
    bool muted = false;   ///< an exception of a script whose errors are muted (VM::wasThrownMuted)
};

/**
 * @brief VM call stack frame
 */
struct VMCallFrame {
    Function* function = nullptr;
    size_t returnAddress = 0;
    size_t slotBase = 0;
    Value thisValue;
    const Bytecode::BytecodeChunk* savedChunk = nullptr;  // Caller's chunk for iterative calls
    size_t callerIP = 0;       // Where the caller was in savedChunk (also across a native boundary)
    Object* newTarget = nullptr;  // new.target, null unless 'new' or super() made the call
    uint64_t serial = 0;       // Names this call for its mapped arguments object (0: has none)

    // A constructor: a non-object return yields 'this'
    bool isConstruct() const { return newTarget != nullptr; }
};

/**
 * @brief Exception handler for try/catch blocks
 */
struct ExceptionHandler {
    size_t catchAddress = 0;    // Jump target for catch block
    size_t finallyAddress = 0;  // Jump target for finally block
    size_t stackLevel = 0;      // Stack size when try began
    size_t callStackLevel = 0;  // Call stack size when try began
    const Bytecode::BytecodeChunk* chunk = nullptr;  // Chunk holding the handler
    size_t runDepth = 0;        // run() nesting level that installed it
};

/// The value of `value`'s property `key`, its own or inherited, when it can be
/// had without running script; else undefined. For what is said about an
/// error: a getter of the page's would be handed an error it may not read.
Value dataPropertyOf(const Value& value, const std::string& key);

/**
 * @brief A JavaScript exception crossing native code
 *
 * Thrown out of the interpreter when no handler in the current run() can
 * catch a value; carries it through builtins and callbacks so an enclosing
 * script's try/catch can catch it, or the host can report it.
 */
class ThrownException : public std::runtime_error {
public:
    /// By native code. The same value still on its way out of a script keeps
    /// what is known about it
    explicit ThrownException(Value value);
    ThrownException(Value value, bool muted);
    const Value& value() const { return value_; }
    /// A script whose errors are muted threw it: see VM::wasThrownMuted
    bool muted() const { return muted_; }
    /// A script threw it, so muted() is settled; else the script that called
    /// the native code decides
    bool fromScript() const { return fromScript_; }
private:
    Value value_;
    bool muted_ = false;
    bool fromScript_ = false;
};

/**
 * @brief Generator frame for yield suspension/resumption
 */
struct GeneratorFrame {
    Function* function = nullptr;
    size_t suspendedIP = 0;          // IP when yielded
    std::vector<Value> savedStack;    // Stack state at yield
    size_t stackBase = 0;             // Base slot in stack
    Value thisValue;                  // 'this' binding
    bool isCompleted = false;         // Generator finished
    bool isStarted = false;           // Has been called at least once
    bool isRunning = false;           // Its body is on the stack now

    // An async function's body: `await` suspends it like `yield`
    bool isAsync = false;
    size_t frameDepth = 0;            // Call depth of the body's frame while it runs
    size_t handlerBase = 0;           // Handlers below this index belong to the caller

    // What a suspension keeps besides the stack values: the try/catch
    // handlers the body installed (stack levels relative to its base) and
    // the closures' upvalues over its slots, reopened on the next resume
    struct SavedHandler {
        size_t catchAddress = 0;
        size_t finallyAddress = 0;
        size_t stackOffset = 0;
        const Bytecode::BytecodeChunk* chunk = nullptr;
    };
    std::vector<SavedHandler> savedHandlers;
    std::vector<std::pair<size_t, RuntimeUpvalue*>> savedUpvalues;
    // yield*: the inner iterator that next/throw/return go to meanwhile
    bool delegating = false;
    Value delegate;
    Value delegateNext;

    // Waiting before its body, its parameters evaluated (OP_INITIAL_YIELD)
    bool atInitialYield = false;
    // An async generator (isAsync is set too): paused at an await, not a yield
    bool atAwait = false;
    // Its yield* is bytecode around the await: how it was resumed at the
    // yield there (a VM::Resume), and what it asked the inner iterator for
    enum class DelegateCall : uint8_t { Next, Throw, Return, NoThrow, NoReturn };
    bool atDelegateYield = false;
    uint8_t delegateResume = 0;
    DelegateCall delegateCall = DelegateCall::Next;
    // The cell this frame is a member of (a generator object or an async
    // function's state): a suspension's writes go through its barrier
    const GCCell* owner = nullptr;

    void trace(Tracer& tracer) const;  // in vm.cpp
};

/**
 * @brief Virtual Machine for executing JavaScript bytecode
 */
class VM {
public:
    explicit VM(Context* context);
    ~VM();
    
    /**
     * @brief Execute a bytecode chunk
     */
    ExecutionResult execute(const Bytecode::BytecodeChunk* chunk);
    
    /**
     * @brief Call a function
     */
    Value call(Function* fn, Value thisValue, const std::vector<Value>& args);

    /**
     * @brief Call a function as a task of its own (a timer, an animation
     * frame callback, a posted message)
     *
     * When no script runs on the thread this is a task boundary, and a
     * plain compiled function (not a builtin, async function or generator)
     * may collect at safepoints while it runs. The caller must not hold a
     * JS value outside the VM's roots that it uses after the call, other
     * than through fn, thisValue and args.
     */
    Value callTask(Function* fn, Value thisValue, const std::vector<Value>& args);
    
    enum class Resume { Next, Throw, Return };

    /**
     * @brief Resume a suspended generator: the value becomes the result of
     * the paused yield/await, is thrown there, or is returned from there
     * (the finally blocks around it run).
     */
    Value resumeGenerator(GeneratorFrame* frame, Value yieldVal, const std::vector<Value>& args,
                          Resume kind = Resume::Next);

    /// next(), throw() or return() of an async generator (ECMA-262 27.6.1):
    /// queues the request and answers with its promise
    Value asyncGeneratorRequest(const Value& generator, Resume kind, const Value& value);
    /// next(), throw() or return() of a sync iterator used by for await or an
    /// async yield* (%AsyncFromSyncIteratorPrototype%)
    Value asyncFromSyncStep(const Value& iterator, Resume kind, const std::vector<Value>& args);

    /**
     * @brief Queue a job (promise reaction, queueMicrotask callback) on this
     * VM's microtask queue
     */
    /// Queues a microtask. `retained` lists the cells the job's captures
    /// need: the collector keeps them alive until the job has run.
    void enqueueJob(std::function<void()> job, std::vector<const GCCell*> retained = {}) {
        if (jobsClosed_) return;
        jobs_.push_back({std::move(job), std::move(retained), nextJobSequence()});
        if (!listedWork_) listWork();
    }
    /// The realm's jobs wait while its page may run no script; the other
    /// realms' go on
    void holdJobs(bool hold) { jobsHeld_ = hold; }
    /// The realm's document is gone: its jobs are dropped, and those queued
    /// from now on too
    void closeJobs() {
        jobsClosed_ = true;
        discardJobs();
    }
    /// AddToKeptObjects (ECMA-262 9.10): what a WeakRef was made with or gave
    /// out stays alive until the running job ends
    void keepDuringJob(const Value& value) {
        if (value.isObject()) keptDuringJob_.insert(value.asObject());
    }
    /// The parameter slot that element `index` of a mapped arguments object
    /// stands for, null once the call that made the object is over or the
    /// element left the map (ECMA-262 10.4.4)
    Value* mappedParameter(const Array* arguments, size_t index);
    bool hasPendingJobs() const { return !jobs_.empty(); }
    /// Drops queued jobs and pending rejections (a page being closed or held,
    /// a run that was terminated from outside or ran out of memory)
    void discardJobs() { jobs_.clear(); keptDuringJob_.clear(); pendingRejections_.clear(); }

    /// The run that just ended was stopped because it ran past its time or
    /// instruction limit (not terminated from outside, not out of memory). Like a slow
    /// script the user interrupts in other browsers, that ends the one task:
    /// the jobs it had queued and the page's later tasks still run.
    bool stoppedByRunLimit() const;

    /**
     * @brief Microtask checkpoint: runs queued jobs, and the jobs they queue,
     * until none are left, then reports rejections nobody handled. Does
     * nothing while script code is on the stack or a checkpoint is running.
     *
     * A checkpoint is a run of its own: it is not charged for the task
     * before it (the resource monitor is restarted), and a task that was
     * stopped does not stop it. A job among the first ones that runs past
     * the limit is stopped and reported, and the jobs behind it run under a
     * new limit; a second such stop in one checkpoint, or an endless chain
     * of short jobs, ends the checkpoint and discards the queue
     * (SecurityError).
     *
     * The realms of a thread have one queue between them (HTML 8.1.7.3, the
     * agent's microtask queue): the checkpoint of any of them runs the jobs
     * of all, in the order they were queued, each in its own realm.
     */
    void runMicrotasks();

    /**
     * @brief Where uncaught errors from jobs and unhandled promise rejections
     * are reported ("Uncaught (in promise) ..."); stderr by default
     */
    /// Receives uncaught errors of jobs and unhandled rejections, with the thrown value (undefined when none)
    void setErrorReporter(std::function<void(const std::string&, const Value&)> reporter) { errorReporter_ = std::move(reporter); }
    /// Asked, at the end of a microtask checkpoint, about each rejected
    /// promise that still has no handler, before it is reported: true when
    /// the host dealt with it (a page's unhandledrejection listener canceled
    /// the event). The handler may run script.
    void setRejectionHandler(std::function<bool(Promise*)> handler) { rejectionHandler_ = std::move(handler); }

    /// HTML's "muted errors" (BytecodeChunk::mutedErrors). An error is the
    /// other site's when its script threw it, wherever it is reported: in
    /// that script's own run or later, from a callback. The page's handlers
    /// get "Script error." for it; a page script that catches it has it, as
    /// everywhere. True while `value`, just caught by the host, is such one.
    bool wasThrownMuted(const Value& value) const;
    /// The innermost script that runs now has muted errors. The browser's
    /// own scripts ("<zepra-...>") are passed over: who called them counts
    bool runsMutedScript() const;
    /// Records who threw `value` for wasThrownMuted, until the next throw,
    /// a page's catch or the next job
    void noteThrow(const Value& value, bool muted);
    void reportError(const std::string& message, const Value& thrown = Value::undefined());

    /// HostPromiseRejectionTracker: a promise was rejected unhandled, or got its first handler
    void trackPromiseRejection(Promise* promise, bool handled);
    
    /**
     * @brief Construct an object
     */
    Value construct(Function* fn, const std::vector<Value>& args);
    Value construct(Function* fn, const std::vector<Value>& args, Object* newTarget);
    
    /**
     * @brief Get the current context
     */
    Context* context() const { return context_; }
    
    /**
     * @brief Stack operations
     */
    void push(Value value);
    Value pop();
    Value peek(size_t distance = 0) const;
    void popN(size_t count);
    
    /**
     * @brief Get stack size
     */
    size_t stackSize() const { return stack_.size(); }

    /**
     * @brief Memory the operand stack and the frame array hold now (0 where
     * the platform cannot tell). Their address space is reserved once; pages
     * come with use and go back when a deep call chain is over.
     */
    size_t stackResidentBytes() const { return stack_.residentBytes() + nativeFrames_.residentBytes(); }
    
    /**
     * @brief Get current call depth (for debugger)
     */
    size_t getCallDepth() const { return nativeDepth_ + heapDepth_; }
    
    /**
     * @brief Whether a global of this name is the browser's own
     *
     * What native code and the browser's own scripts ("<zepra-...>") hand
     * each other by a global name starting "__zepra", and what native code
     * keeps by a name starting with a space, which no script can write. They
     * are kept apart from the global object: setGlobal(), getGlobal() and
     * those scripts' bare names reach them, a page's script does not, and a
     * page's own variable of such a name is only the page's.
     */
    static bool isInternalName(const std::string& name) {
        return !name.empty() && (name[0] == ' ' || (name[0] == '_' && name.size() > 7 && name.compare(0, 7, "__zepra") == 0));
    }

    /**
     * @brief Set a global variable
     *
     * With a global object attached (setGlobalObject), the global is that
     * object's property; otherwise it lives in the VM's own table.
     */
    void setGlobal(const std::string& name, Value value) {
        if (isInternalName(name)) {
            internals_[name] = value;
            return;
        }
        if (globalObject_) {
            globalObject_->set(name, value);
            return;
        }
        globals_[name] = value;
    }
    
    /**
     * @brief Get a global variable (undefined when there is none)
     *
     * Reads the stored value: an accessor on the global object is not run.
     */
    Value getGlobal(const std::string& name) const {
        if (isInternalName(name)) {
            auto internal = internals_.find(name);
            return internal != internals_.end() ? internal->second : Value::undefined();
        }
        auto lexical = lexicalGlobals_.find(name);
        if (lexical != lexicalGlobals_.end()) return lexical->second.value;
        auto it = globals_.find(name);
        if (it != globals_.end()) return it->second;
        if (globalObject_) return globalObject_->get(name);
        return Value::undefined();
    }

    /** True when a global of that name exists (declared, or a property of the global object) */
    bool hasGlobal(const std::string& name) const {
        return lexicalGlobals_.count(name) != 0 || globals_.count(name) != 0 ||
               (globalObject_ && globalObject_->has(name));
    }

    /** True when a top-level let/const/class of that name exists */
    bool hasLexicalGlobal(const std::string& name) const { return lexicalGlobals_.count(name) != 0; }

    /**
     * @brief Make `object` the global object (a page's `window`)
     *
     * From then on global variables are its properties, as in a browser:
     * `var x` and function declarations at script level define `window.x`,
     * and `window.x = 1` makes a bare `x` readable. Globals already set on
     * the VM move onto the object, unless it has its own property of that
     * name; those that move are not enumerable, like built-ins.
     */
    void setGlobalObject(Object* object);
    Object* globalObject() const { return globalObject_; }
    /**
     * @brief What scripts get as `this` for the global object
     *
     * The global object itself, unless the embedder hands out a stand-in for
     * it (HTML's WindowProxy; ECMA-262 9.3.3, [[GlobalThisValue]]). Bare
     * names are looked up on the global object either way.
     */
    void setGlobalThis(Object* object) { globalThis_ = object; }
    Object* globalThis() const { return globalThis_ ? globalThis_ : globalObject_; }

    /**
     * @brief Names the global object answers for that are no properties of it
     *
     * A page's elements by id and name (HTML 7.2.2.3, named access on the
     * Window object). Asked last, for a bare name and for window.name and
     * `name in window`: any variable or property of that name hides them,
     * and they do not count as declared.
     */
    using NamedGlobals = std::function<bool(const std::string& name, Value& out)>;
    void setNamedGlobals(NamedGlobals lookup) { namedGlobals_ = std::move(lookup); }

    /** The names of every global variable (unordered) */
    std::vector<std::string> globalNames() const {
        std::vector<std::string> names;
        names.reserve(globals_.size() + lexicalGlobals_.size());
        for (const auto& entry : lexicalGlobals_) names.push_back(entry.first);
        for (const auto& entry : globals_) names.push_back(entry.first);
        if (globalObject_) {
            for (const std::string& name : globalObject_->getOwnPropertyNames()) names.push_back(name);
        }
        return names;
    }
    
    /**
     * @brief Set current module path for import resolution
     */
    void setModulePath(const std::string& path) { currentModulePath_ = path; }
    const std::string& currentModulePath() const { return currentModulePath_; }
    
    /**
     * @brief Set module loader for ES module support
     */
    void setModuleLoader(class ModuleLoader* loader) { moduleLoader_ = loader; }
    class ModuleLoader* moduleLoader() const { return moduleLoader_; }
    
    /**
     * @brief Get current executing VM (for callbacks from builtins)
     */
    static VM* current() { return currentVM_; }

    /**
     * @brief The realm this VM is (ECMA-262 9.3), a number no other VM of the
     * process has or gets
     *
     * Functions and promises keep the number, not the VM: once the VM is
     * gone nothing answers to it, and calling such a function throws. Several
     * realms of one thread (the documents of a page's frames) share a heap
     * and may call each other's functions.
     */
    uint32_t realm() const { return realm_; }
    /// The living VM of this thread with that number, or null (0: none)
    static VM* ofRealm(uint32_t realm) {
        if (currentVM_ && currentVM_->realm_ == realm) return currentVM_;
        return realm ? findRealm(realm) : nullptr;
    }
    /// The realm a function or array made now belongs to: the running VM's, else that
    /// of the innermost HostScope, else none
    static uint32_t realmOfNewFunctions() { return currentVM_ ? currentVM_->realm_ : hostRealm_; }

    /**
     * @brief The host works for `vm` (sets up its globals, starts one of its
     * scripts or tasks), perhaps called by a script of another realm: the
     * functions made meanwhile are this realm's, and its jobs wait for the
     * end of the script outside
     */
    class HostScope {
    public:
        explicit HostScope(VM& vm);
        ~HostScope();
        HostScope(const HostScope&) = delete;
        HostScope& operator=(const HostScope&) = delete;
    private:
        VM* const previous_;
        const uint32_t previousRealm_;
        const bool switched_;
        bool inScript_ = false;
    };
    /// The realm whose script called the native function that runs now: this
    /// one, or the one that called into it (HTML 8.1.3.5.2, "incumbent")
    VM* incumbent() { return calledFrom_ && callDepth() == calledAtDepth_ ? calledFrom_ : this; }
    /// What the embedder runs this VM for (a page's ScriptContext)
    void setEmbedder(void* embedder) { embedder_ = embedder; }
    void* embedder() const { return embedder_; }

    /// Functions and arrays made meanwhile belong to no realm: what a thread's realms share
    class NoRealm {
    public:
        NoRealm() : previous_(currentVM_), previousRealm_(hostRealm_) { currentVM_ = nullptr; hostRealm_ = 0; }
        ~NoRealm() { currentVM_ = previous_; hostRealm_ = previousRealm_; }
        NoRealm(const NoRealm&) = delete;
        NoRealm& operator=(const NoRealm&) = delete;
    private:
        VM* const previous_;
        const uint32_t previousRealm_;
    };

    /**
     * @brief The prototypes the interpreter itself relies on
     *
     * One set per VM, created on first use. The global object's constructors
     * (Object, Array, Number, ...) take these same objects as their
     * `prototype`, so `Array.prototype.x = ...` is seen by every array, and
     * methods on primitives resolve here without a global lookup.
     */
    enum class Intrinsic {
        Object, Function, Array, String, Number, Boolean, Symbol, Error, Iterator, Promise, BigInt, AsyncIterator,
        AsyncGenerator,
        // What async and generator functions inherit from, each with its own constructor
        AsyncFunction, GeneratorFunction, AsyncGeneratorFunction, Count
    };
    Object* intrinsic(Intrinsic kind);

    /**
     * @brief The [[Prototype]] of `object` as scripts see it: arrays and
     * functions answer with their built-in prototype even though they store no
     * link. Null at the end of a chain.
     */
    Object* prototypeOf(Object* object);
    /// The VM of the realm an array was made in: its built-in prototype is that
    /// one's. This VM for an array of no realm, or of one that is gone.
    VM& homeOf(const Object* array) {
        const uint32_t realm = static_cast<const Array*>(array)->realm();
        if (realm == realm_ || realm == 0) [[likely]] return *this;
        VM* home = ofRealm(realm);
        return home ? *home : *this;
    }
    /// Whether an index `object` lacks may be found on its prototype chain
    /// (rare: neither Array.prototype nor Object.prototype has any)
    bool inheritsIndices(Object* object);
    Object* unstoredPrototype(Object* object);
    bool lookupInherited(Object* object, const std::string& name, Value& value, const PropertyDescriptor*& accessor,
                         Object** proxy, bool* readOnly = nullptr);
    Object* primitivePrototypeOf(const Value& value) { return primitivePrototype(value); }

    /**
     * @brief obj.name as script code reads it: accessors run with `target` as
     * their receiver, primitives read through their prototype, and reading
     * from null or undefined is a TypeError. Built-ins use this to honour
     * user-defined properties (an Error subclass's `name`, a custom `length`).
     */
    Value getMember(const Value& target, const std::string& name) { return getProperty(target, name); }
    /// target[index]
    Value getIndexed(const Value& target, uint32_t index) { return getElement(target, Value::number(index)); }
    /// With an explicit receiver for getters (Reflect.get(target, key, receiver))
    Value getMember(const Value& target, const std::string& name, const Value& receiver) {
        return getProperty(target, name, receiver);
    }
    void setMember(const Value& target, const std::string& name, const Value& value) { setProperty(target, name, value); }
    /// [[Set]] for another receiver (Reflect.set, proxies); false when refused
    bool setMember(Object* target, const std::string& name, const Value& value, const Value& receiver);

    /** ToPrimitive: objects run valueOf()/toString() (toString first when `preferString`). */
    Value toPrimitiveValue(const Value& value, bool preferString) { return toPrimitive(value, preferString); }
    /** ToPrimitive (ECMA-262 7.1.1) with its hint: "default", "number" or "string". */
    Value toPrimitiveHinted(const Value& value, const char* hint) { return toPrimitiveWithHint(value, hint); }

    // new Function(...) / eval: allowed unless the embedder turns them off
    // (the equivalent of a CSP without 'unsafe-eval')
    bool codeGenerationFromStringsAllowed() const { return codeGenerationFromStrings_; }
    void setCodeGenerationFromStringsAllowed(bool allowed) { codeGenerationFromStrings_ = allowed; }
    // Keeps a chunk compiled at run time alive for the functions it created
    void retainChunk(std::unique_ptr<Bytecode::BytecodeChunk> chunk);

    /**
     * @brief Calls `each` with every value `iterable` yields (arrays, strings,
     * Map and Set, or any object with [Symbol.iterator]); `each` returns false
     * to stop early. Throws a TypeError when the value is not iterable.
     * Stopping early or throwing from `each` closes the iterator (return()).
     */
    void forOf(const Value& iterable, const std::function<bool(const Value&)>& each);

    /** A new error object of the given type ("TypeError", ...) with its prototype and stack. */
    Value newError(const std::string& type, const std::string& message) { return makeError(type, message); }

    /// The realm's own DOMException class, whatever a page puts in the global
    /// of that name. The host sets it; null in a VM without the web's APIs.
    void setDomException(Object* constructor) { domException_ = constructor; }
    Object* domException() const { return domException_; }
    /// A DOMException named `name` (without the class: an Error of that name)
    Value newDomException(const std::string& name, const std::string& message);
    /// Throws one of the running realm
    [[noreturn]] static void throwDomException(const std::string& name, const std::string& message);

    /** Where a frame of the call stack is: its function and the script line it is on. */
    struct SourcePosition {
        std::string function;   ///< "" for a script's top-level code
        std::string file;       ///< the chunk's source name; "" when the host gave none
        uint32_t line = 0;      ///< 1-based; 0 when unknown
    };

    /**
     * @brief The frames of the current call stack, innermost first. A native
     * function (console.log, forEach) has no frame: the first entry is the
     * script code that called it.
     */
    std::vector<SourcePosition> callStack(size_t maxFrames = 64) const;

    /**
     * @brief The current call stack as "    at function (file:line)" lines,
     * innermost first. Error objects store it as `stack`.
     */
    std::string captureStackTrace() const;
    /// fn.caller: the function whose code made the running call of `fn`, or
    /// null (it is not running, or a script or a strict function called it).
    /// A builtin in between, such as forEach, is not seen.
    Value callerOf(const Function* fn) const;
    void reportLimitStack() const;

    /**
     * @brief Execute a callback function (for array methods like map/filter/reduce)
     */
    Value executeCallback(Function* fn, Value thisValue, const std::vector<Value>& args);
    
    /**
     * @brief Configure sandbox for execution limits and security
     */
    void setSandbox(ResourceMonitor* monitor) { resourceMonitor_ = monitor; }
    ResourceMonitor* resourceMonitor() const { return resourceMonitor_; }
    
    /**
     * @brief Check if execution should be terminated (timeout/limit)
     */
    bool shouldTerminate() const;
    
    /**
     * @brief Request termination of current execution
     */
    void requestTermination() { terminationRequested_ = true; }
    bool isTerminationRequested() const { return terminationRequested_; }
    
    // Frame accessors for console.trace (a paused script's frames: Debug::Debugger)
    std::string getFrameFunctionName(size_t frameIdx) const;
    std::string getFrameSourceFile(size_t frameIdx) const;
    uint32_t getFrameLine(size_t frameIdx) const;

    /// The debugger attached to this VM, or null
    Debug::Debugger* debugger() const { return debugger_; }

    // Runs an expression in the global scope (frameIdx is not used)
    Value evaluateInFrame(size_t frameIdx, const std::string& expression);
    
    // Script loading for workers
    std::string loadBundledScript(const std::string& url);
    void* compile(const std::string& source, const std::string& filename = "");
    void execute(void* compiled);
    
    // Event loop integration (browser-grade timer/microtask processing)
    class EventLoop* eventLoop() const { return eventLoop_; }
    void setEventLoop(class EventLoop* loop) { eventLoop_ = loop; }
    void runEventLoop();
    
    // JIT compilation
    JIT::BaselineJIT* jit() { return &jit_; }
    bool hasJITCode(void* key) const { return jitCache_.count(key) > 0; }
    void* getJITEntry(void* key) const {
        auto it = jitCache_.find(key);
        return it != jitCache_.end() ? it->second->entryPoint() : nullptr;
    }
    
private:
    friend class Debug::Debugger;   // reads the frames, and pauses run()
    Debug::Debugger* debugger_ = nullptr;

    // Thread-local current VM for callback execution
    static thread_local VM* currentVM_;

    // Realms
    const uint32_t realm_;
    static thread_local uint32_t hostRealm_;       // of the innermost HostScope
    static thread_local size_t hostedInScript_;    // HostScopes inside another realm's script
    static VM* findRealm(uint32_t realm);
    bool isForeign(const Function* fn) const;
    Object* functionPrototypeOf(const Function* fn);
    class RealmEntry;
    /// Runs body(home) in the realm of `fn`, which is not this one: with its
    /// VM as the current one, under this run's limits. What it throws
    /// arrives here as the same value
    Value inRealmOf(Function* fn, const std::function<Value(VM&)>& body);
    /// The same for a continuation the host or a job runs; nothing happens
    /// once the realm is gone
    static void inRealm(uint32_t realm, const std::function<void(VM&)>& body);
    bool busy() const { return callDepth() > 0 || drainedBy_; }
    VM* calledFrom_ = nullptr;      // see incumbent(): the realm that called into this one,
    size_t calledAtDepth_ = 0;      // and how deep the call stack was then
    void* embedder_ = nullptr;

    // Intrinsic prototypes, created by intrinsic() on first use
    Object* intrinsics_[static_cast<size_t>(Intrinsic::Count)] = {};
    Object* domException_ = nullptr;
    Object* createFunctionPrototype();
    /// Function.prototype[Symbol.hasInstance], which instanceof need not call
    Function* ordinaryHasInstance_ = nullptr;
    bool isInstance(const Value& instance, Function* constructor);

    // Bytecode execution
    void run();
    void dispatch(Zepra::Bytecode::Opcode op);
    
    // Read helpers
    uint8_t readByte();
    uint32_t readShort();
    uint32_t readJumpOffset();
    Value readConstant();
    
    // Local variable access
    Value getLocal(size_t slot);
    void setLocal(size_t slot, Value value);

    // Calls. invoke/constructValue/superConstruct run native functions at
    // once (pushing the result) and enter compiled ones in this run loop.
    void invoke(Function* fn, Value thisValue, std::vector<Value> args);
    void constructValue(const Value& callee, std::vector<Value> args);
    void superConstruct(const Value& superclass, const Value& thisValue, std::vector<Value> args);
    void rebindConstructedThis(Object* from, Object* to);
    Value superConstructNative(Function* parent, const Value& thisValue, const std::vector<Value>& args);
    Object* newTargetOf(const Value& thisValue, Function* fallback);
    void enterFrame(Function* fn, Value thisValue, const std::vector<Value>& args,
                    Object* newTarget, size_t returnAddress);
    void pushArguments(Function* fn, const std::vector<Value>& args);
    std::vector<Value> takeArguments(size_t count);
    /// OP_DIRECT_EVAL; `scope` is its constant
    void directEval(size_t scope, uint8_t argCount);
    /// ToPropertyKey: a string, number or symbol
    Value toPropertyKey(const Value& key);
    void readReference();                  // OP_DUP2_REFERENCE
    void superElement(bool keep);          // OP_SUPER_ELEMENT
    void superUpdate(uint8_t flags);       // OP_SUPER_UPDATE
    std::vector<Value> arrayElements(const Value& array);
    Function* functionOrThrow(const Value& callee, const std::string& what);
    Value runCompiled(Function* fn, Value thisValue, const std::vector<Value>& args, Object* newTarget,
                      bool safepoints = false);
    Value makeGenerator(Function* fn, Value thisValue, const std::vector<Value>& args);
    Object* defaultGeneratorPrototype(bool isAsync);
    void asyncGeneratorStep(Builtins::AsyncGeneratorObject* generator, Resume kind, const Value& value);
    void asyncGeneratorAwait(Builtins::AsyncGeneratorObject* generator, const Value& value, Resume onFulfilled);
    void asyncGeneratorAnswer(Builtins::AsyncGeneratorObject* generator, bool rejects, const Value& value, bool done);
    void asyncGeneratorDrain(Builtins::AsyncGeneratorObject* generator);
    void asyncGeneratorAwaitReturn(Builtins::AsyncGeneratorObject* generator);
    Value iteratorResult(const Value& value, bool done);
    Value makeAsyncIterator(const Value& iterable);

    // Async functions: the body runs as a resumable frame, the call returns its promise
    struct AsyncFunctionState;
    Value startAsyncFunction(Function* fn, Value thisValue, const std::vector<Value>& args);
    void asyncStep(AsyncFunctionState* state, const Value& value, bool isThrow);
    void suspendGenerator(Value yielded);
    bool startDelegate(GeneratorFrame* frame, const Value& iterable, Value& value);
    bool stepDelegate(GeneratorFrame* frame, Resume& kind, Value& value);
    void closeIterator(const Value& iterator);
    void closeIteratorAfterThrow(const Value& iterator);
    void closeDroppedIterators(size_t stackSize);

    // Properties: one implementation of the semantics for obj.name, obj[key],
    // method calls, accessors and primitives
    const std::string& constantString(size_t index) const;
    Value getProperty(const Value& target, const std::string& name);
    // A getter found on target runs with receiver as `this` (super.x)
    Value getProperty(const Value& target, const std::string& name, const Value& receiver);
    Value getElement(const Value& target, const Value& key);
    bool superSet(const Value& thisValue, const Value& base, const Value& key, const Value& value);
    [[noreturn]] void throwRefusedWrite(const Value& target, const std::string& name);
    [[noreturn]] void throwRefusedDelete(const std::string& name);
    bool setProperty(const Value& target, const std::string& name, const Value& value) {
        return setProperty(target, name, value, target);
    }
    // (a setter runs with `receiver` as this)
    bool setProperty(const Value& target, const std::string& name, const Value& value, const Value& receiver);
    void setPrivateMember(Object* object, const Value& receiver, const std::string& name, const Value& value);
    bool setElement(const Value& target, const Value& key, const Value& value);
    bool deleteProperty(const Value& target, const Value& key);
    bool mayHoldNamedIndex(Object* object);
    void initProperty(Object* object, const Value& key, const Value& value);
    Object* primitivePrototype(const Value& value);
    bool readProperty(Object* holder, const Value& receiver, const std::string& name, Value& out);
    friend class Object;   // storeLazyPrototype()
    Object* ensurePrototypeObject(Function* fn);

    // Iteration (for-of, spread, array destructuring)
    Value makeIterator(const Value& iterable);
    bool iteratorStep(const Value& iterator, Value& value);

    // Conversions that may run script (valueOf/toString)
    Value toPrimitive(const Value& value, bool preferString);
    Value toPrimitiveWithHint(const Value& value, const char* hint);
    void toPrimitiveOperands(Value& a, Value& b);
    void toNumericOperands(Value& a, Value& b);
    void toComparable(Value& a, Value& b);
    [[noreturn]] static void throwSymbolOperand(bool string);

    // Exceptions
    void throwValue(Value exception);
    void noteScriptThrow(const Value& value);
    Value makeError(const std::string& type, const std::string& message);
    void unwindTo(size_t callDepth, size_t stackSize, size_t handlerCount);
    
    Context* context_;
    
    // Current bytecode chunk
    const Bytecode::BytecodeChunk* chunk_ = nullptr;
    size_t ip_ = 0;
    size_t instructionStart_ = 0;   // offset of the instruction being run

    // What run() checks before each instruction, read as one word so that
    // the common case (none set) is a single test
    union {
        __extension__ struct {
            bool isYielding_;             // yield suspends the running generator
            bool terminationRequested_;
            bool safepointDue_;           // a check fell in a deeper run: take it on return
            bool debuggerArmed_;          // the debugger has a breakpoint or a step to look for
        };
        uint32_t attention_ = 0;
    };
    std::string describeCallee(const Value& callee) const;
    uint16_t currentLine_ = 0;
    
    // Operand stack. Its limit is its capacity, reserved as address space
    // only: it never moves (open upvalues point into it), and VM::push
    // raises its soft limit as a call chain deepens
    ValueStack stack_{ZEPRA_MAX_CALL_STACK_DEPTH * 256};
    void growStack();          // push past the soft limit: raise it, or "Stack overflow"
    void releaseIdleStack();   // a run ended: pages above the values in use go back
    
    // ==========================================================================
    // HYBRID TWO-STACK ARCHITECTURE
    // Fast path: Native C stack for 99% of calls (zero allocation)
    // Slow path: Heap stack for deep recursion (grows as needed)
    // ==========================================================================
    
    // Stack configuration constants
    static constexpr size_t NATIVE_STACK_SIZE = 2048;      // Frames on C stack
    static constexpr size_t NATIVE_STACK_THRESHOLD = 1536; // 75% - switch point
    static constexpr size_t HEAP_STACK_PREALLOC = 1024;    // Pre-allocate frames
    static constexpr size_t HEAP_STACK_MAX = 262144;       // Max ~7MB heap stack
    
    // Native stack (FAST PATH - zero allocation). Reserved, not written:
    // a frame's page is first touched when a call chain reaches it
    static_assert(std::is_trivially_copyable<VMCallFrame>::value, "frames live in raw memory");
    ReservedMemory nativeFrames_{NATIVE_STACK_SIZE * sizeof(VMCallFrame)};
    VMCallFrame* const nativeStack_ = static_cast<VMCallFrame*>(nativeFrames_.data());
    size_t nativeDepth_ = 0;
    size_t nestedRuns_ = 0;                  // runCompiled re-entries on the C++ stack
    static constexpr size_t kMaxNestedRuns = 1000;
    // The outermost runCompiled of the thread: the realms share its stack
    static thread_local uintptr_t nativeStackBase_;
    static thread_local size_t threadRuns_;
    static constexpr uintptr_t kMaxNestedNativeStack = 4u << 20;  // of an 8 MB main-thread stack
    
    // Heap stack (SLOW PATH - for deep recursion)
    std::vector<VMCallFrame> heapStack_;
    size_t heapDepth_ = 0;
    
    // Helper: Get current call depth (total)
    size_t callDepth() const { return nativeDepth_ + heapDepth_; }
    
    // Helper: Should use heap stack?
    bool shouldUseHeapStack() const { return nativeDepth_ >= NATIVE_STACK_THRESHOLD; }
    
    // Helper: Get current frame
    VMCallFrame& currentFrame() {
        if (heapDepth_ > 0) return heapStack_[heapDepth_ - 1];
        if (nativeDepth_ > 0) return nativeStack_[nativeDepth_ - 1];
        static VMCallFrame empty;
        return empty;
    }
    
    // Helper: Push call frame (auto-switches)
    void pushCallFrame(const VMCallFrame& frame);
    
    // Helper: Pop call frame (auto-switches)  
    VMCallFrame popCallFrame();
    
    // Helper: Cleanup excess heap after returning to shallow
    void shrinkHeapIfNeeded();
    
    // Global variables (only those set before a global object is attached)
    std::unordered_map<std::string, Value> globals_;
    std::unordered_map<std::string, Value> internals_;   // isInternalName()
    // The global object (a page's window), when the embedder attached one
    Object* globalObject_ = nullptr;
    Object* globalThis_ = nullptr;   // null: globalObject_
    NamedGlobals namedGlobals_;

    // Global variable access for the interpreter (runs accessors)
    bool lookupGlobal(const std::string& name, Value& out);
    /// False when a property of the global object refused the value. Strict
    /// code gets a ReferenceError for a name that exists nowhere
    bool assignGlobal(const std::string& name, const Value& value, bool strict);

    // let/const/class declared at the top level of a script: globals every
    // script sees, but not properties of the global object (ECMA-262's
    // global declarative environment record)
    struct LexicalGlobal {
        Value value;
        bool initialized = false;  // false: in its temporal dead zone
        bool isConst = false;
    };
    std::unordered_map<std::string, LexicalGlobal> lexicalGlobals_;
    void declareLexicalGlobal(const std::string& name);
    // The global object's part of the global environment record (ECMA-262
    // 9.1.1.4.15-18): var and function declarations of scripts and of eval
    // code. `deletable` is true for eval code only.
    uint64_t frameSerial_ = 0;   // VMCallFrame::serial of the last call that mapped its arguments
    // The global environment record's [[VarNames]] (ECMA-262 9.1.1.4): the
    // names var and function declarations made, also those eval code may
    // delete again (a deleted one no longer counts: its property is gone)
    std::unordered_set<std::string> globalVarNames_;
    /// A let/const/class of a script may not take the name (16.1.7 step 3)
    bool globalNameTaken(const std::string& name) const;
    bool canDeclareGlobalVar(const std::string& name) const;
    bool canDeclareGlobalFunction(const std::string& name) const;
    void createGlobalVarBinding(const std::string& name, bool deletable);
    void createGlobalFunctionBinding(const std::string& name, const Value& function, bool deletable);
    /// The running instruction's variable (a local, or a captured one) is
    /// read or set before its declaration ran
    [[noreturn]] void throwUninitialized(size_t slot, bool captured);
    void checkedVariable(Bytecode::Opcode op);
    void initializeLexicalGlobal(const std::string& name, const Value& value, bool isConst);
    
    // Open upvalues by stack slot. A module function with tens of thousands
    // of captured locals made the sorted linked list this replaced cost a
    // walk of the whole list per closure created.
    std::map<Value*, RuntimeUpvalue*> openUpvalues_;
    
    // Exception handling
    std::vector<ExceptionHandler> exceptionHandlers_;
    Value exceptionValue_;
    Value mutedThrow_;             // see noteThrow
    bool hasMutedThrow_ = false;
    bool caughtMuted_ = false;      // who threw what a handler just caught has muted errors
    bool jobOfMutedScript_ = false; // a job without a script of its own, queued by one with muted errors
    friend class Promise;
    bool codeGenerationFromStrings_ = true;
    bool wideOperand_ = false;  // set by OP_WIDE for the next instruction's index
    std::vector<std::unique_ptr<Bytecode::BytecodeChunk>> retainedChunks_;
    bool hasException_ = false;
    size_t runDepth_ = 0;  // Nesting of run(): callbacks and generators run inside builtins
    // The run() depth whose instruction boundaries are GC safepoints: the
    // outermost run of a script the host started at a task boundary (0: none).
    // Deeper runs have a builtin or host frame below them that may hold a
    // JS value the collector cannot see.
    size_t safepointRunDepth_ = 0;
    bool safepointCall_ = false;  // callTask: the next executeCallback may allow safepoints
    String* typeofNames_[8] = {};  // typeof results, made on first use (roots)
    void safepoint();
    
    // Helper to capture/reuse upvalue
    RuntimeUpvalue* captureUpvalue(Value* local);
    void closeUpvalues(Value* last);
    
    // Module loading
    std::string currentModulePath_;
    class ModuleLoader* moduleLoader_ = nullptr;  // Owned externally or by Context
    
    // Generator support
    GeneratorFrame* currentGenerator_ = nullptr;  // Active generator being executed
    std::vector<GeneratorFrame*> runningGenerators_;  // Generator and async bodies running now, innermost last (roots)
    Value yieldedValue_;                          // Value passed to yield
    bool pendingResumeReturn_ = false;            // OP_RESUMED takes the return path
    bool pendingResumeThrow_ = false;             // run() throws this first (throw into a resumed frame)
    Value pendingResumeValue_;

    // Microtask queue
    struct Job {
        std::function<void()> run;
        std::vector<const GCCell*> retained;
        uint64_t sequence = 0;   // its place among the jobs of the thread's realms
    };
    std::deque<Job> jobs_;
    std::unordered_set<const GCCell*> keptDuringJob_;  // see keepDuringJob()
    // The jobs of all realms of a thread run in the order they were queued,
    // in one checkpoint: the VM whose checkpoint runs this one's, or null
    VM* drainedBy_ = nullptr;
    bool jobsHeld_ = false, jobsClosed_ = false;
    bool listedWork_ = false;   // on the thread's list of VMs with jobs or rejections
    void listWork();
    static uint64_t nextJobSequence();
    struct Checkpoint;
    struct ThreadRealms;
    static ThreadRealms& threadRealms();
    std::vector<Promise*> pendingRejections_;     // Rejected with no handler yet
    std::function<void(const std::string&, const Value&)> errorReporter_;
    std::function<bool(Promise*)> rejectionHandler_;
    
    // Sandbox/Security support
    ResourceMonitor* resourceMonitor_ = nullptr;  // Resource limit tracking
    JIT::JITProfiler jitProfiler_;                  // Hot function detection
    JIT::BaselineJIT jit_;                          // Baseline JIT compiler
    std::unordered_map<void*, std::unique_ptr<JIT::CompiledCode>> jitCache_;
    class EventLoop* eventLoop_ = nullptr;          // Event loop (owned by Context)
    uint64_t instructionCounter_ = 0;             // For periodic limit checks
    uint64_t nativeCalls_ = 0;                    // Calls from native code, checked at the same interval
    static constexpr uint64_t LIMIT_CHECK_INTERVAL = 4096;  // Check every N instructions
    void checkExecutionLimit();

    // GC roots: everything this VM keeps between and during tasks
    void traceRoots(Tracer& tracer) const;
    RootTracer gcRoots_{[this](Tracer& tracer) { traceRoots(tracer); }};
};

} // namespace Zepra::Runtime

