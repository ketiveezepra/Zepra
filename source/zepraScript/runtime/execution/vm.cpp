// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file vm.cpp
 * @brief JavaScript Virtual Machine implementation
 */

#include "utils/native_stack.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/execution/js_error.hpp"
#include <unordered_map>
#include <fstream>
#include <cstdlib>
#include <cstdio>
#include "runtime/objects/object.hpp"
#include "runtime/objects/function.hpp"
#include "runtime/objects/object_operations.hpp"
#include "runtime/objects/proxy.hpp"
#include "runtime/async/async_function.hpp"
#include "runtime/execution/global_object.hpp"
#include "builtins/builtin_helpers.hpp"
#include "builtins/console.hpp"
#include "builtins/math.hpp"
#include "builtins/generator.hpp"
#include "builtins/bigint.hpp"
#include "runtime/builtins_api/bigint_object.hpp"
#include "runtime/handles/module_loader.hpp"
#include "bytecode/bytecode_generator.hpp"
#include "debugger/debugger.hpp"
#include "frontend/source_code.hpp"
#include "frontend/lexer.hpp"
#include "frontend/parser.hpp"
#include "frontend/syntax_checker.hpp"
#include "runtime/execution/Sandbox.h"
#include "builtins/string.hpp"
#include "builtins/number.hpp"
#include "builtins/boolean.hpp"
#include "builtins/error.hpp"
#include "builtins/list_iterator.hpp"
#include "builtins/symbol.hpp"
#include "builtins/array.hpp"
#include "runtime/async/promise.hpp"
#include "runtime/objects/well_known_symbols.hpp"
#include "runtime/objects/symbol.hpp"
#include "builtins/map.hpp"
#include "builtins/set.hpp"
#include "builtins/object_builtins.hpp"
#include "builtins/date.hpp"
#include "builtins/promise_builtin.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <unordered_set>
#include "runtime/execution/event_loop.hpp"

namespace Zepra::Runtime {

using Zepra::Bytecode::Opcode;
using Zepra::Bytecode::BytecodeChunk;

// Thread-local current VM for callback execution
thread_local VM* VM::currentVM_ = nullptr;

// =============================================================================
// Realms
// =============================================================================

thread_local uint32_t VM::hostRealm_ = 0;
thread_local size_t VM::hostedInScript_ = 0;
thread_local uintptr_t VM::nativeStackBase_ = 0;
thread_local size_t VM::threadRuns_ = 0;

// The living VMs of a thread. It exists while there are any, so a VM that a
// static object destroys late finds it too.
struct VM::ThreadRealms {
    std::unordered_map<uint32_t, VM*> vms;
    std::vector<VM*> withWork;   // jobs queued, or rejections to report
    uint64_t jobSequence = 0;
    static thread_local ThreadRealms* own;
};
thread_local VM::ThreadRealms* VM::ThreadRealms::own = nullptr;

VM::ThreadRealms& VM::threadRealms() {
    if (!ThreadRealms::own) ThreadRealms::own = new ThreadRealms();
    return *ThreadRealms::own;
}

static uint32_t nextRealm() {
    static std::atomic<uint32_t> last{0};
    return ++last;
}

VM* VM::findRealm(uint32_t realm) {
    if (!ThreadRealms::own) return nullptr;
    const auto& vms = ThreadRealms::own->vms;
    auto found = vms.find(realm);
    return found == vms.end() ? nullptr : found->second;
}

uint64_t VM::nextJobSequence() { return ++threadRealms().jobSequence; }

void VM::listWork() {
    listedWork_ = true;
    threadRealms().withWork.push_back(this);
}

VM::HostScope::HostScope(VM& vm)
    : previous_(currentVM_), previousRealm_(hostRealm_), switched_(previous_ && previous_ != &vm) {
    hostRealm_ = vm.realm_;
    if (!switched_) return;
    inScript_ = previous_->busy();
    if (inScript_) ++hostedInScript_;
    currentVM_ = &vm;
}

VM::HostScope::~HostScope() {
    hostRealm_ = previousRealm_;
    if (!switched_) return;
    if (inScript_) --hostedInScript_;
    currentVM_ = previous_;
}

inline bool VM::isForeign(const Function* fn) const { return fn->realm() != realm_ && fn->realm() != 0; }

// `home` runs something for `caller` (null: for the host), within the
// caller's limits
class VM::RealmEntry {
public:
    RealmEntry(VM* caller, VM& home)
        : caller_(caller), home_(home), previous_(currentVM_), monitor_(home.resourceMonitor_),
          idle_(home.callDepth() == 0 && home.runDepth_ == 0), calledFrom_(home.calledFrom_),
          calledAtDepth_(home.calledAtDepth_) {
        home.calledFrom_ = caller;
        home.calledAtDepth_ = home.callDepth();
        if (idle_) home.terminationRequested_ = false;
        if (caller && caller->resourceMonitor_) home.resourceMonitor_ = caller->resourceMonitor_;
        currentVM_ = &home;
    }
    ~RealmEntry() {
        currentVM_ = previous_;
        home_.calledFrom_ = calledFrom_;
        home_.calledAtDepth_ = calledAtDepth_;
        home_.resourceMonitor_ = monitor_;
        if (!caller_) return;
        if (home_.terminationRequested_) {
            // The limit was the caller's: its script ends too
            caller_->terminationRequested_ = true;
            if (idle_) home_.terminationRequested_ = false;
        }
        if (idle_ && !home_.keptDuringJob_.empty()) {
            caller_->keptDuringJob_.merge(home_.keptDuringJob_);
            home_.keptDuringJob_.clear();
        }
    }
    RealmEntry(const RealmEntry&) = delete;
    RealmEntry& operator=(const RealmEntry&) = delete;

private:
    VM* const caller_;
    VM& home_;
    VM* const previous_;
    ResourceMonitor* const monitor_;
    const bool idle_;
    VM* const calledFrom_;
    const size_t calledAtDepth_;
};

[[gnu::noinline]] Value VM::inRealmOf(Function* fn, const std::function<Value(VM&)>& body) {
    VM* home = ofRealm(fn->realm());
    if (!home) throw JSError("TypeError", "Cannot call '" + fn->name() + "': its page is gone");
    RealmEntry entry(this, *home);
    Value result, thrown;
    // An error the engine detects is one of the function's own realm
    if (!catchAsValue(home, [&] { result = body(*home); }, thrown)) {
        noteThrow(thrown, home->wasThrownMuted(thrown));
        throw ThrownException(thrown);
    }
    return result;
}

void VM::inRealm(uint32_t realm, const std::function<void(VM&)>& body) {
    VM* home = ofRealm(realm);
    if (!home) return;
    if (home == currentVM_) {
        body(*home);
        return;
    }
    RealmEntry entry(currentVM_, *home);
    body(*home);
}

Value dataPropertyOf(const Value& value, const std::string& key) {
    if (!value.isObject() || value.isBigInt()) return Value::undefined();
    for (const Object* object = value.asObject(); object; object = object->prototype()) {
        if (object->isAnyProxy()) return Value::undefined();   // its traps are the page's too
        if (const auto own = object->describeOwnProperty(key)) return own->isDataDescriptor() ? own->value : Value::undefined();
    }
    return Value::undefined();
}

ThrownException::ThrownException(Value value)
    : std::runtime_error([&value] {
          // "Name: message" for error objects, the value itself otherwise
          if (value.isObject()) {
              Value name = dataPropertyOf(value, "name");
              Value message = dataPropertyOf(value, "message");
              if (name.isString() || message.isString()) {
                  std::string text;
                  if (name.isString()) {
                      text = name.toString();
                  } else {
                      // An error class that sets no `name`, as test262's own
                      // Test262Error does, is still known by what made it
                      Value constructor = dataPropertyOf(value, "constructor");
                      if (constructor.isObject() && constructor.asObject()->isFunction()) {
                          const std::string& made =
                              static_cast<Function*>(constructor.asObject())->name();
                          if (!made.empty() && made != "Object") text = made;
                      }
                      if (text.empty()) text = "Error";
                  }
                  if (message.isString() && !message.toString().empty()) {
                      text += ": " + message.toString();
                  }
                  return text;
              }
          }
          return value.toString();
      }())
    , value_(value) {
    if (const VM* vm = VM::current()) muted_ = vm->wasThrownMuted(value);
}

ThrownException::ThrownException(Value value, bool muted) : ThrownException(value) {
    muted_ = muted;
    fromScript_ = true;
}

namespace {

// An element key that is an array index: an integral number, or a canonical
// numeric string such as "3" (for-in yields strings), below 2^32 - 1.
bool stringToArrayIndex(const std::string& s, uint32_t& index) {
    if (s.empty() || s.size() > 10 || (s.size() > 1 && s[0] == '0')) return false;
    uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<uint64_t>(c - '0');
    }
    if (v > 4294967294ULL) return false;
    index = static_cast<uint32_t>(v);
    return true;
}

[[gnu::always_inline]] inline bool toArrayIndex(const Value& key, uint32_t& index) {
    if (key.isNumber()) {
        double d = key.asNumber();
        if (!(d >= 0.0) || d > 4294967294.0 || d != std::floor(d)) return false;
        index = static_cast<uint32_t>(d);
        return true;
    }
    return key.isString() && stringToArrayIndex(static_cast<String*>(key.asObject())->value(), index);
}

bool isNullish(const Value& value) {
    return value.isNull() || value.isUndefined();
}

// Property name of a key that is not an array index
std::string propertyKeyName(const Value& key) {
    if (key.isString()) return static_cast<String*>(key.asObject())->value();
    if (key.isSymbol()) return symbolPropertyKey(key.asSymbol());
    // ToPropertyKey: an object goes through ToPrimitive(string) first, so a
    // Symbol wrapper names its symbol (ECMA-262 §7.1.19)
    if (key.isObject() && !key.isBigInt()) {
        if (VM* vm = VM::current()) {
            const Value primitive = vm->toPrimitiveValue(key, true);
            if (primitive.isSymbol()) return symbolPropertyKey(primitive.asSymbol());
            return primitive.toString();
        }
    }
    return key.toString();
}

// How a value is named in a TypeError message
std::string describeForError(const Value& value) {
    if (value.isUndefined()) return "undefined";
    if (value.isNull()) return "null";
    if (value.isObject()) return value.asObject()->isFunction() ? "function" : "object";
    std::string text = value.toString();
    if (value.isString()) text = "\"" + text + "\"";
    return text.size() > 40 ? text.substr(0, 40) + "..." : text;
}

// Bytes in the UTF-8 sequence that starts with `lead`
size_t utf8SequenceLength(unsigned char lead) {
    if (lead < 0x80) return 1;
    if ((lead >> 5) == 0x6) return 2;
    if ((lead >> 4) == 0xE) return 3;
    if ((lead >> 3) == 0x1E) return 4;
    return 1;  // Stray continuation byte: step over it
}

VM& runningVM() {
    VM* vm = VM::current();
    if (!vm) throw std::runtime_error("No script is running");
    return *vm;
}

Function* thisFunction(const FunctionCallInfo& info, const char* method) {
    Value fn = info.thisValue();
    if (!fn.isObject() || !fn.asObject()->isFunction()) {
        throw std::runtime_error(std::string("Function.prototype.") + method +
                                 " called on a value that is not a function");
    }
    return static_cast<Function*>(fn.asObject());
}

// A function's name; one stored under a symbol is called "[Symbol.iterator]"
// (SetFunctionName), not by the reserved key
std::string functionName(const Function* fn) {
    static const std::string prefix = "@@symbol:";
    static const std::string privatePrefix = "@@private:";
    std::string name = fn->name();
    // A private method is called "#m" ("get #m" for an accessor): the
    // description of its Private Name, not the key it is stored under
    const size_t privateAt = name.find(privatePrefix);
    if (privateAt != std::string::npos && (privateAt == 0 || name[privateAt - 1] == ' ')) {
        const size_t colon = name.find(':', privateAt + privatePrefix.size());
        if (colon != std::string::npos) name.replace(privateAt, colon + 1 - privateAt, "#");
        return name;
    }
    if (name.compare(0, prefix.size(), prefix) != 0) return name;
    const auto id = static_cast<uint32_t>(std::strtoul(name.c_str() + prefix.size(), nullptr, 10));
    const auto description = symbolDescription(id);
    return description ? "[" + *description + "]" : "";
}

// SetFunctionName (10.2.9) for a method whose key was computed at run time
void nameMember(Function* fn, const Value& key, std::string name, uint8_t flags) {
    if (key.isSymbol()) {
        const auto description = symbolDescription(key.asSymbol());
        name = description ? "[" + *description + "]" : "";
    }
    if (flags & Zepra::Bytecode::MEMBER_GETTER) name = "get " + name;
    if (flags & Zepra::Bytecode::MEMBER_SETTER) name = "set " + name;
    if (name.empty() || fn->hasOwnProperty("name")) return;
    PropertyDescriptor own;
    own.value = Value::string(new String(name));
    own.attributes = PropertyAttribute::Configurable;
    fn->defineProperty("name", own);
}

// The length and name of a bound function come from the target's properties
// (20.2.3.2), which its code answers unless they were changed
void describeBoundFunction(Function* bound, Function* target, size_t boundCount) {
    if (!target->ownsStoredNameAndLength() && !target->isCallableProxy() && !target->hasNullPrototype() &&
        !target->hasOwnProperty("length") && !target->hasOwnProperty("name")) {
        bound->setPrototype(target->prototype());
        return;
    }
    VM& vm = runningVM();
    double length = 0;
    if (Ops::getOwnProperty(target, "length")) {
        const Value value = vm.getMember(Value::object(target), "length");
        if (value.isNumber() && !std::isnan(value.asNumber())) {
            length = std::max(0.0, std::trunc(value.asNumber()) - static_cast<double>(boundCount));
        }
    }
    const Value name = vm.getMember(Value::object(target), "name");
    PropertyDescriptor own;
    own.attributes = PropertyAttribute::Configurable;
    own.value = Value::number(length);
    bound->defineProperty("length", own);
    own.value = Value::string(new String("bound " + (name.isString() ? name.toString() : std::string())));
    bound->defineProperty("name", own);
    if (Object* prototype = vm.prototypeOf(target)) bound->setPrototype(prototype);
    else bound->setNullPrototype();
}

// Adds call, apply, bind and toString to a Function.prototype, which every
// function inherits when it does not define the property itself
/// A function written with `function` in sloppy code, not async or a
/// generator: the only kind that has a `caller` and `arguments`
static bool isPlainSloppyFunction(const Function* fn) {
    const Function::FrameLayout* layout = fn->isConstructor() && !fn->isBound() ? fn->frameLayout() : nullptr;
    return layout && layout->sloppyArguments;
}

void populateFunctionPrototype(Object* p) {
    auto method = [p](const char* name, size_t arity, BuiltinFn fn) {
        PropertyDescriptor desc;
        desc.value = Value::object(new Function(name, std::move(fn), arity));
        desc.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable;
        p->defineProperty(name, desc);
    };
    method("call", 1, [](const FunctionCallInfo& info) -> Value {
        Function* fn = thisFunction(info, "call");
        const auto& all = info.arguments();
        std::vector<Value> args(all.size() > 1 ? all.begin() + 1 : all.end(), all.end());
        return runningVM().executeCallback(fn, info.argument(0), args);
    });
    method("apply", 2, [](const FunctionCallInfo& info) -> Value {
        Function* fn = thisFunction(info, "apply");
        return runningVM().executeCallback(fn, info.argument(0), info.argument(1).isNullOrUndefined()
            ? std::vector<Value>() : Ops::listFromArrayLike(info.argument(1)));
    });
    method("bind", 1, [](const FunctionCallInfo& info) -> Value {
        Function* fn = thisFunction(info, "bind");
        const auto& all = info.arguments();
        std::vector<Value> bound(all.size() > 1 ? all.begin() + 1 : all.end(), all.end());
        Function* result = fn->bind(info.argument(0), bound);
        describeBoundFunction(result, fn, bound.size());
        return Value::object(result);
    });
    method("toString", 0, [](const FunctionCallInfo& info) -> Value {
        Function* fn = thisFunction(info, "toString");
        // A function written in JavaScript is its source text (ECMA-262
        // §20.2.3.5); MediaWiki stores modules as declarator.toString() and
        // evaluates them on the next visit. Builtins and bound functions
        // read as native code.
        std::string text = fn->isBound() ? std::string() : fn->sourceText();
        if (!text.empty()) return Value::string(collectable(new String(text)));
        // NativeFunction (20.2.3.5) allows a property name, after get or set.
        // A name that is not one ("get $&" of RegExp, "bound f") is left out.
        std::string name = functionName(fn);
        const size_t start = name.compare(0, 4, "get ") == 0 || name.compare(0, 4, "set ") == 0 ? 4 : 0;
        bool printable = start < name.size() && !std::isdigit(static_cast<unsigned char>(name[start]));
        if (printable && name[start] != '[') {
            printable = std::all_of(name.begin() + static_cast<std::ptrdiff_t>(start), name.end(), [](unsigned char c) {
                return std::isalnum(c) || c == '_' || c == '$' || c >= 0x80;
            });
        }
        if (!printable) name.clear();
        return Value::string(collectable(new String("function " + name + "() { [native code] }")));
    });
    // fn.caller and fn.arguments (10.2.4 AddRestrictedFunctionProperties): a
    // TypeError, but for a sloppy function its caller, and null, as browsers
    for (const char* name : {"caller", "arguments"}) {
        const bool caller = name[0] == 'c';
        auto* restricted = new Function("", [caller](const FunctionCallInfo& info) -> Value {
            const Value self = info.thisValue();
            if (self.isObject() && self.asObject()->isFunction()) {
                const auto* fn = static_cast<Function*>(self.asObject());
                if (isPlainSloppyFunction(fn)) return caller ? runningVM().callerOf(fn) : Value::null();
            }
            throw JSError("TypeError", "'caller', 'callee', and 'arguments' properties may not be accessed on "
                                       "strict mode functions or the arguments objects for calls to them");
        }, 0);
        restricted->setMethod();
        PropertyDescriptor desc;
        desc.getter = desc.setter = Value::object(restricted);
        desc.attributes = PropertyAttribute::Configurable;
        p->defineProperty(name, desc);
    }
}

// State of a for-of loop, spread or array destructuring. Arrays and other
// indexed objects are read live, strings by code point, Map and Set from a
// snapshot, everything else through its [Symbol.iterator]() object. The
// values it holds are also stored as properties so a collector sees them.
class IteratorState : public Object {
public:
    enum class Kind { Indexed, String, Protocol, Async };   // Async: of a for await, stepped by its opcodes

    IteratorState(Kind kind, Value source) : kind_(kind), source_(source) {
        set(" source", source);
    }

    void setNextMethod(Value next) {
        nextMethod_ = next;
        set(" next", next);
    }

    void setSnapshot(Array* snapshot) {
        snapshot_ = snapshot;
        set(" snapshot", Value::object(snapshot));
    }

    // A Map or Set is walked through its own iterator, which reads the
    // collection as it is at each step
    void setLive(Builtins::ListIterator* live) {
        live_ = live;
        gcWrite(live);
    }

    Kind kind_;
    Value source_;
    Value nextMethod_;
    Array* snapshot_ = nullptr;
    Builtins::ListIterator* live_ = nullptr;
    size_t position_ = 0;
    bool done_ = false;

    // Every cell and value this object holds (the GC traces through it)
    void trace(Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.value(source_);
        tracer.value(nextMethod_);
        tracer.cell(snapshot_);
        tracer.cell(live_);
    }
};

// A sync iterator as for await and an async yield* use it: its methods answer
// with promises of the awaited values (ECMA-262 27.1.6). Scripts never see it.
class AsyncFromSyncIterator : public Object {
public:
    explicit AsyncFromSyncIterator(IteratorState* iterator) : iterator_(iterator) {}

    IteratorState* const iterator_;

    void trace(Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.cell(iterator_);
    }
};

} // namespace

VM::VM(Context* context) : realm_(nextRealm()), context_(context), jit_(this) {
    threadRealms().vms.emplace(realm_, this);
    // Register JS spec globals so they're always available
    setGlobal("undefined", Value::undefined());
    setGlobal("NaN", Value::number(std::nan("")));
    setGlobal("Infinity", Value::number(std::numeric_limits<double>::infinity()));
}

VM::~VM() {
    if (debugger_) debugger_->detach();
    globals_.clear();
    if (ThreadRealms* realms = ThreadRealms::own) {
        realms->vms.erase(realm_);
        realms->withWork.erase(std::remove(realms->withWork.begin(), realms->withWork.end(), this),
                               realms->withWork.end());
        if (realms->vms.empty()) {
            ThreadRealms::own = nullptr;
            delete realms;
        }
    }
    // Its objects stay until the host's next collectClosedRealms()
    CellHeap::current().realmClosed();
}

ExecutionResult VM::execute(const Bytecode::BytecodeChunk* chunk) {
    ExecutionResult result;
    
    if (!chunk) {
        result.status = ExecutionResult::Status::Error;
        result.error = "No bytecode to execute";
        return result;
    }
    
    terminationRequested_ = false;

    // A new script with no other on the thread: a task boundary. (Not at the
    // end: the caller still has to read the result.)
    // The collection's time does not count against the script's limit.
    const bool atBoundary = !currentVM_ && callDepth() == 0;
    if (atBoundary) {
        auto paused = std::chrono::steady_clock::now();
        CellHeap::current().taskBoundary();
        if (resourceMonitor_) resourceMonitor_->excludeTime(std::chrono::steady_clock::now() - paused);
    }
    // Started at a boundary, the script's own run may collect between its
    // instructions; a nested one (eval from a builtin, a host call made by
    // a running script) may not
    const size_t savedSafepointDepth = safepointRunDepth_;
    safepointRunDepth_ = atBoundary && CellHeap::current().safepointsEnabled() ? runDepth_ + 1 : 0;
    safepointDue_ = false;
    struct RestoreSafepoint {
        VM& vm;
        size_t saved;
        ~RestoreSafepoint() {
            vm.safepointRunDepth_ = saved;
            vm.safepointDue_ = false;
        }
    } restoreSafepoint{*this, savedSafepointDepth};

    // Set current VM for callbacks
    VM* previousVM = currentVM_;
    currentVM_ = this;

    // The script runs in a frame of its own, like a function, so its block
    // locals are addressed relative to where it started on the stack
    const Bytecode::BytecodeChunk* savedChunk = chunk_;
    const size_t savedIP = ip_;
    const size_t savedDepth = callDepth();
    const size_t savedStack = stack_.size();
    const size_t savedHandlers = exceptionHandlers_.size();

    VMCallFrame frame;
    frame.returnAddress = SIZE_MAX;  // OP_RETURN leaves run() here
    frame.slotBase = savedStack;
    frame.savedChunk = savedChunk;
    pushCallFrame(frame);
    chunk_ = chunk;
    ip_ = 0;

    try {
        run();
        result.status = ExecutionResult::Status::Success;
        result.value = pop();
    } catch (const ThrownException& e) {
        result.status = ExecutionResult::Status::Exception;
        result.value = e.value();
        result.error = std::string("Uncaught ") + e.what();
        result.muted = e.muted();
        unwindTo(savedDepth, savedStack, savedHandlers);
    } catch (const std::exception& e) {
        result.status = ExecutionResult::Status::Error;
        result.error = e.what();
        unwindTo(savedDepth, savedStack, savedHandlers);
    }
    chunk_ = savedChunk;
    ip_ = savedIP;
    // Jobs run next, from a std::function that holds their cells: no
    // safepoints in them
    safepointRunDepth_ = savedSafepointDepth;
    safepointDue_ = false;

    // The outermost script is done, normally or by a throw: run the jobs it
    // queued (promise reactions, queueMicrotask). A nested run leaves them to
    // its caller. A script stopped by its time limit ended this one task
    // only: what it had queued before still runs, in a checkpoint with a
    // limit of its own (HTML 8.1.7.3: the checkpoint follows the script
    // whether it completed or not). A run terminated from outside, or one
    // that ran out of memory, takes its queue with it.
    // The script is done: restore the previous VM first, so an outermost
    // drain sees no script running on the thread (its job boundaries collect)
    currentVM_ = previousVM;
    const bool timedOut = stoppedByRunLimit();
    if (terminationRequested_ && !timedOut) {
        discardJobs();
    } else {
        try {
            ValueRoot keepResult(result.value);  // collections may run between jobs
            runMicrotasks();
        } catch (const std::exception& e) {
            // The stopped script's own error is the one to report
            if (!timedOut) {
                result.status = ExecutionResult::Status::Error;
                result.error = e.what();
            }
        }
    }

    // Restore previous VM
    currentVM_ = previousVM;

    releaseIdleStack();
    return result;
}

// Drops everything a failed run left behind: frames, stack values (closing
// any upvalues over them) and exception handlers.
void VM::unwindTo(size_t depth, size_t stackSize, size_t handlerCount) {
    if (!isYielding_ && !terminationRequested_) closeDroppedIterators(stackSize);
    while (callDepth() > depth) popCallFrame();
    if (stack_.size() > stackSize) {
        closeUpvalues(stack_.data() + stackSize);
        stack_.erase(stack_.begin() + static_cast<std::ptrdiff_t>(stackSize), stack_.end());
    }
    if (exceptionHandlers_.size() > handlerCount) exceptionHandlers_.resize(handlerCount);
    isYielding_ = false;
}

void VM::run() {
    instructionCounter_ = 0;
    ++runDepth_;
    struct RunDepthGuard {
        size_t& depth;
        Debug::Debugger* const& debugger;
        ~RunDepthGuard() { if (--depth == 0 && debugger) debugger->onRunEnded(); }
    } runDepthGuard{runDepth_, debugger_};

    // A resumed generator or async function continues by throwing
    if (pendingResumeThrow_) {
        pendingResumeThrow_ = false;
        noteScriptThrow(pendingResumeValue_);
        throwValue(pendingResumeValue_);
    }

    // Calls switch chunk_, so the end is checked against the current chunk
    while (__builtin_expect(ip_ < chunk_->code().size(), 1)) {
        if (__builtin_expect(attention_ != 0, 0)) {
            if (isYielding_ || terminationRequested_) break;
            if (safepointDue_ && runDepth_ == safepointRunDepth_) {
                safepointDue_ = false;
                safepoint();
            }
            if (debuggerArmed_) debugger_->onInstruction();
        }
        
        instructionCounter_++;
        if (__builtin_expect(instructionCounter_ >= LIMIT_CHECK_INTERVAL, 0)) {
            instructionCounter_ = 0;
            
            checkExecutionLimit();
            
            // Between two instructions of the outermost run: every value is on
            // the VM stack or in a root. Long loops and call chains pass here.
            if (runDepth_ == safepointRunDepth_) safepoint();
            else if (safepointRunDepth_ != 0 && runDepth_ > safepointRunDepth_) safepointDue_ = true;
        }
        
        instructionStart_ = ip_;
        Opcode op = static_cast<Opcode>(readByte());
        try {
            dispatch(op);
        } catch (const SecurityError&) {
            throw;  // Execution limits end the script; page code cannot catch them
        } catch (const ThrownException& e) {
            // From a builtin or callback: catchable here
            if (e.muted() || e.fromScript()) noteThrow(e.value(), e.muted());
            else noteScriptThrow(e.value());
            throwValue(e.value());
        } catch (const JSError& e) {
            const Value error = makeError(e.type(), e.what());
            noteScriptThrow(error);
            throwValue(error);
        } catch (const std::runtime_error& e) {
            // Errors the engine detects become catchable JavaScript errors
            const std::string message = e.what();
            const bool tooDeep = message.find("tack overflow") != std::string::npos ||
                                 message.find("call stack") != std::string::npos;
            const Value error = makeError(tooDeep ? "RangeError" : "TypeError", message);
            noteScriptThrow(error);
            throwValue(error);
        }
    }
}

// After LIMIT_CHECK_INTERVAL more instructions or native calls: stops the
// script when it is past one of its limits
void VM::checkExecutionLimit() {
    if (!resourceMonitor_) return;
    resourceMonitor_->addInstructions(LIMIT_CHECK_INTERVAL);
    if (resourceMonitor_->checkLimits()) return;
    terminationRequested_ = true;
    reportLimitStack();
    throw SecurityError(SecurityError::Type::Timeout, "Execution limit exceeded");
}

// A GC safepoint inside a long task: finishes a slice of an earlier
// collection's destructors and collects if one is due, outside the
// script's time limit
void VM::safepoint() {
    auto paused = std::chrono::steady_clock::now();
    CellHeap::current().safepoint();
    if (resourceMonitor_) resourceMonitor_->excludeTime(std::chrono::steady_clock::now() - paused);
}

namespace {

bool isOwnScript(const Bytecode::BytecodeChunk* chunk) {
    return chunk && chunk->sourceName().compare(0, 7, "<zepra-") == 0;   // no URL starts so
}

} // namespace

bool VM::runsMutedScript() const {
    size_t depth = callDepth();
    if (depth == 0) return jobOfMutedScript_;
    const Bytecode::BytecodeChunk* chunk = chunk_;
    while (isOwnScript(chunk) && depth > 0) {
        --depth;
        chunk = (depth < nativeDepth_ ? nativeStack_[depth] : heapStack_[depth - nativeDepth_]).savedChunk;
    }
    return chunk && chunk->mutedErrors();
}

bool VM::wasThrownMuted(const Value& value) const {
    if (!hasMutedThrow_) return false;
    if (value.isNumber() && mutedThrow_.isNumber() && std::isnan(value.toNumber())) return std::isnan(mutedThrow_.toNumber());
    return mutedThrow_.strictEquals(value);
}

void VM::noteThrow(const Value& value, bool muted) {
    if (!muted && !hasMutedThrow_) return;
    hasMutedThrow_ = muted;
    mutedThrow_ = muted ? value : Value::undefined();
}

// The script that runs now throws `value`. One of the browser's own passes
// on what it caught (a callback's error, through a `finally`)
void VM::noteScriptThrow(const Value& value) {
    noteThrow(value, runsMutedScript() || (hasMutedThrow_ && isOwnScript(chunk_) && wasThrownMuted(value)));
}

void VM::throwValue(Value exception) {
    // Handlers left by frames that are gone (generator suspension, unwound
    // callbacks) cannot catch anything
    while (!exceptionHandlers_.empty() &&
           exceptionHandlers_.back().callStackLevel > callDepth()) {
        exceptionHandlers_.pop_back();
    }
    // Only a handler installed by this run() can catch here: one from an
    // outer run() is on the far side of native code, which must unwind first
    if (exceptionHandlers_.empty() || exceptionHandlers_.back().runDepth != runDepth_) {
        throw ThrownException(exception, wasThrownMuted(exception));
    }
    ExceptionHandler handler = exceptionHandlers_.back();
    exceptionHandlers_.pop_back();
    // A script has it now; what it does with it is its own doing, but for a
    // `finally`, which passes it on (OP_RETHROW). One of the browser's
    // scripts that catches it goes on to report it
    const bool muted = wasThrownMuted(exception);
    if (hasMutedThrow_ && !isOwnScript(handler.chunk)) noteThrow(Value::undefined(), false);

    // ZEPRA_JS_CAUGHT=1 (debugging): every exception a script catches, with
    // its stack, on stderr. Bundles that wrap each module in try/catch
    // otherwise hide the first failure.
    static const bool traceCaught = std::getenv("ZEPRA_JS_CAUGHT") != nullptr;
    if (traceCaught) {
        std::string text = exception.isObject() ? getProperty(exception, "stack").toString() : exception.toString();
        if (text == "undefined") text = exception.toString();
        std::fprintf(stderr, "[JS caught] %s\n", text.substr(0, 1500).c_str());
    }

    closeDroppedIterators(handler.stackLevel);
    while (callDepth() > handler.callStackLevel) popCallFrame();
    if (stack_.size() > handler.stackLevel) {
        closeUpvalues(stack_.data() + handler.stackLevel);
        stack_.erase(stack_.begin() + static_cast<std::ptrdiff_t>(handler.stackLevel), stack_.end());
    }
    chunk_ = handler.chunk;
    ip_ = handler.catchAddress;
    exceptionValue_ = exception;
    hasException_ = true;
    caughtMuted_ = muted;   // (closing iterators above may have thrown and caught others)
}

// ToPrimitive: an object's valueOf()/toString() result, in hint order. An
// array without usable methods joins its elements, as Array.prototype.toString
// does; other objects fall back to their default string form.
Value VM::toPrimitive(const Value& value, bool preferString) {
    return toPrimitiveWithHint(value, preferString ? "string" : "number");
}

// ToPrimitive with an explicit hint ("string", "number" or "default", the
// last for `+` and `==`): an object's [Symbol.toPrimitive](hint) when it has
// one; otherwise valueOf/toString, where a Date treats "default" as "string"
Value VM::toPrimitiveWithHint(const Value& value, const char* hint) {
    if (!value.isObject() || value.isBigInt()) return value;   // a BigInt is a primitive
    Value exotic = getProperty(value, symbolPropertyKey(WellKnownSymbols::ToPrimitive));
    if (exotic.isObject() && exotic.asObject()->isFunction()) {
        Value result = executeCallback(static_cast<Function*>(exotic.asObject()), value,
                                       {Value::string(collectable(new String(hint)))});
        if (Ops::isObject(result)) throw std::runtime_error("Cannot convert object to primitive value");
        return result;
    }
    // GetMethod (7.3.11): only undefined and null mean "no such method"
    if (!exotic.isUndefined() && !exotic.isNull()) {
        throw ThrownException(makeError("TypeError", "Symbol.toPrimitive is not a function"));
    }
    bool preferString = hint[0] == 's' ||
                        (hint[0] == 'd' && dynamic_cast<Builtins::DateObject*>(value.asObject()));
    const char* first = preferString ? "toString" : "valueOf";
    const char* second = preferString ? "valueOf" : "toString";
    bool hasEither = false;
    for (const char* name : {first, second}) {
        Value method = getProperty(value, name);
        hasEither |= !method.isUndefined();
        if (method.isObject() && method.asObject()->isFunction()) {
            Value result = executeCallback(static_cast<Function*>(method.asObject()), value, {});
            if (!Ops::isObject(result)) return result;
        }
    }
    // OrdinaryToPrimitive (7.1.1.1) ends in a TypeError when neither method is
    // callable: also when both are there and set to undefined. Only an object
    // that has neither property at all (a host object made without a
    // prototype) keeps a default form.
    if (!hasEither) {
        Object* bare = value.asObject();
        hasEither = bare->hasNullPrototype() || Ops::hasProperty(bare, "toString") || Ops::hasProperty(bare, "valueOf");
    }
    if (hasEither) throw std::runtime_error("Cannot convert object to primitive value");
    if (auto* array = dynamic_cast<Array*>(value.asObject())) {
        std::string joined;
        const auto& elements = array->elements();
        for (size_t i = 0; i < elements.size(); i++) {
            if (i > 0) joined += ",";
            if (!isNullish(elements[i])) joined += toPrimitive(elements[i], true).toString();
        }
        return Value::string(collectable(new String(joined)));
    }
    // A String wrapper without its prototype is its text; the rest use the
    // default form (Value::toString would call back into this function)
    Object* object = value.asObject();
    if (auto* text = dynamic_cast<String*>(object)) return Value::string(collectable(new String(text->value())));
    return Value::string(collectable(new String(object->isFunction() ? "[object Function]" : "[object Object]")));
}

void VM::toPrimitiveOperands(Value& a, Value& b) {
    if (a.isObject() && !a.isBigInt()) a = toPrimitive(a, false);
    if (b.isObject() && !b.isBigInt()) b = toPrimitive(b, false);
}

// ToNumeric of an arithmetic operator's operands: the left one is a number
// before the right one's valueOf runs (ECMA-262 13.15.3)
void VM::toNumericOperands(Value& a, Value& b) {
    if (a.isNumber() && b.isNumber()) return;
    if (a.isObject() && !a.isBigInt()) a = toPrimitive(a, false);
    if (a.isSymbol()) throwSymbolOperand(false);
    if (b.isObject() && !b.isBigInt()) b = toPrimitive(b, false);
}

// a == b with an object among them: compared with a primitive (other than
// null and undefined) it is compared as its primitive value (7.2.13)
[[gnu::noinline]] void VM::toComparable(Value& a, Value& b) {
    const bool first = a.isObject() && !a.isBigInt(), second = b.isObject() && !b.isBigInt();
    if (first == second || isNullish(a) || isNullish(b)) return;
    if (first) a = toPrimitiveWithHint(a, "default");
    else b = toPrimitiveWithHint(b, "default");
}

[[gnu::noinline]] void VM::throwSymbolOperand(bool string) {
    throw JSError("TypeError", string ? "Cannot convert a Symbol value to a string" : "Cannot convert a Symbol value to a number");
}

void VM::setGlobalObject(Object* object) {
    globalObject_ = object;
    globalThis_ = nullptr;
    if (!object) return;
    for (const auto& entry : globals_) {
        if (object->hasOwnProperty(entry.first)) continue;
        PropertyDescriptor desc;
        desc.value = entry.second;
        desc.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable;
        object->defineProperty(entry.first, desc);
    }
    globals_.clear();
}

bool VM::lookupGlobal(const std::string& name, Value& out) {
    // (the compiler asks for " import()" by name, for any script's import(...))
    if (isInternalName(name) && (name[0] == ' ' || isOwnScript(chunk_))) {
        auto internal = internals_.find(name);
        if (internal == internals_.end()) return false;
        out = internal->second;
        return true;
    }
    auto lexical = lexicalGlobals_.find(name);
    if (lexical != lexicalGlobals_.end()) {
        if (!lexical->second.initialized) {
            throw ThrownException(makeError("ReferenceError",
                "Cannot access '" + name + "' before initialization"));
        }
        out = lexical->second.value;
        return true;
    }
    auto it = globals_.find(name);
    if (it != globals_.end()) {
        out = it->second;
        return true;
    }
    if (globalObject_ && globalObject_->has(name)) {
        out = getProperty(Value::object(globalObject_), name, Value::object(globalThis()));
        return true;
    }
    return globalObject_ && namedGlobals_ && namedGlobals_(name, out);
}

bool VM::assignGlobal(const std::string& name, const Value& value, bool strict) {
    if (isInternalName(name) && isOwnScript(chunk_)) {
        internals_[name] = value;
        return true;
    }
    auto lexical = lexicalGlobals_.find(name);
    if (lexical != lexicalGlobals_.end()) {
        if (!lexical->second.initialized) {
            throw ThrownException(makeError("ReferenceError",
                "Cannot access '" + name + "' before initialization"));
        }
        if (lexical->second.isConst) {
            throw ThrownException(makeError("TypeError", "Assignment to constant variable."));
        }
        lexical->second.value = value;
        return true;
    }
    auto it = globals_.find(name);
    if (it != globals_.end()) {
        it->second = value;
        return true;
    }
    if (globalObject_) {
        Value named;
        if (strict && !globalObject_->has(name) && !(namedGlobals_ && namedGlobals_(name, named))) {
            throw JSError("ReferenceError", name + " is not defined");
        }
        return setProperty(Value::object(globalObject_), name, value, Value::object(globalThis()));
    }
    if (strict) throw JSError("ReferenceError", name + " is not defined");
    globals_[name] = value;
    return true;
}

void VM::declareLexicalGlobal(const std::string& name) {
    // Each script's top-level names are new: a second `let x` in a later
    // script is a SyntaxError. A global property of that name that can be
    // removed (window.name, a built-in) is shadowed, as in browsers
    if (globalNameTaken(name)) {
        throw ThrownException(makeError("SyntaxError", "Identifier '" + name + "' has already been declared"));
    }
    lexicalGlobals_[name] = LexicalGlobal{};
}

// GlobalDeclarationInstantiation step 3 (ECMA-262 16.1.7): HasLexicalDeclaration,
// HasVarDeclaration and HasRestrictedGlobalProperty (9.1.1.4.12-14)
bool VM::globalNameTaken(const std::string& name) const {
    if (lexicalGlobals_.count(name)) return true;
    if (!globalObject_) return false;
    const auto existing = globalObject_->getOwnPropertyDescriptor(name);
    if (!existing) return false;
    return !existing->isConfigurable() || globalVarNames_.count(name) != 0;
}

// CanDeclareGlobalVar (ECMA-262 9.1.1.4.15). A name the global object answers
// for in any way (a property of its prototype chain, a host object's named
// item) counts as present, as it did before for `var`: the declaration then
// leaves it alone.
bool VM::canDeclareGlobalVar(const std::string& name) const {
    if (!globalObject_) return true;
    return globalObject_->has(name) || globalObject_->isExtensible();
}

// CanDeclareGlobalFunction (ECMA-262 9.1.1.4.16)
bool VM::canDeclareGlobalFunction(const std::string& name) const {
    if (!globalObject_) return true;
    const auto existing = globalObject_->getOwnPropertyDescriptor(name);
    if (!existing) return globalObject_->isExtensible();
    if (existing->isConfigurable()) return true;
    return existing->isDataDescriptor() && existing->isWritable() && existing->isEnumerable();
}

// CreateGlobalVarBinding (ECMA-262 9.1.1.4.17): a new var is an enumerable,
// writable property, which only eval code may delete again
void VM::createGlobalVarBinding(const std::string& name, bool deletable) {
    if (!globalObject_) {
        if (lexicalGlobals_.count(name)) return;
        globals_.emplace(name, Value::undefined());
        if (!deletable) globalVarNames_.insert(name);
        return;
    }
    if (globalObject_->has(name) || !globalObject_->isExtensible()) {
        if (globalObject_->hasOwnProperty(name)) globalVarNames_.insert(name);
        return;
    }
    globalVarNames_.insert(name);
    PropertyDescriptor desc;
    desc.value = Value::undefined();
    desc.attributes = PropertyAttribute::Writable | PropertyAttribute::Enumerable;
    if (deletable) desc.attributes = desc.attributes | PropertyAttribute::Configurable;
    globalObject_->defineProperty(name, desc);
}

// CreateGlobalFunctionBinding (ECMA-262 9.1.1.4.18). The caller keeps
// `function` rooted (it is on the stack).
void VM::createGlobalFunctionBinding(const std::string& name, const Value& function, bool deletable) {
    if (!globalObject_) {
        globals_[name] = function;
        return;
    }
    globalVarNames_.insert(name);
    const auto existing = globalObject_->getOwnPropertyDescriptor(name);
    if (!existing || existing->isConfigurable()) {
        PropertyDescriptor desc;
        desc.value = function;
        desc.attributes = PropertyAttribute::Writable | PropertyAttribute::Enumerable;
        if (deletable) desc.attributes = desc.attributes | PropertyAttribute::Configurable;
        if (globalObject_->defineProperty(name, desc)) return;
    }
    // A property that cannot be redefined keeps its attributes and takes the value
    setProperty(Value::object(globalObject_), name, function);
}

[[gnu::noinline]] void VM::throwUninitialized(size_t slot, bool captured) {
    // The names are in the chunk's debug table; ip_ is past the instruction
    const auto names = captured ? chunk_->debugTable().upvalueNames() : chunk_->debugTable().localsAt(ip_ - 1);
    std::string name = slot < names.size() ? names[slot] : std::string();
    if (!name.empty() && name[0] == ' ') name.erase(0, 1);   // a module's default export
    throw ThrownException(makeError("ReferenceError", "Cannot access '" + name + "' before initialization"));
}

void VM::initializeLexicalGlobal(const std::string& name, const Value& value, bool isConst) {
    LexicalGlobal& binding = lexicalGlobals_[name];
    binding.value = value;
    binding.initialized = true;
    binding.isConst = isConst;
}

// The legacy code of a DOMException name (Web IDL, "DOMException names"); 0: a newer name has none, -1: no such name
static int domExceptionCode(const std::string& name) {
    static const std::unordered_map<std::string, int> codes = {
        {"IndexSizeError", 1}, {"HierarchyRequestError", 3}, {"WrongDocumentError", 4}, {"InvalidCharacterError", 5},
        {"NoModificationAllowedError", 7}, {"NotFoundError", 8}, {"NotSupportedError", 9}, {"InUseAttributeError", 10},
        {"InvalidStateError", 11}, {"InvalidModificationError", 13}, {"NamespaceError", 14}, {"InvalidAccessError", 15},
        {"TypeMismatchError", 17}, {"SecurityError", 18}, {"NetworkError", 19}, {"AbortError", 20},
        {"URLMismatchError", 21}, {"QuotaExceededError", 22}, {"TimeoutError", 23}, {"InvalidNodeTypeError", 24},
        {"DataCloneError", 25}, {"EncodingError", 0}, {"NotReadableError", 0}, {"UnknownError", 0}, {"ConstraintError", 0},
        {"DataError", 0}, {"TransactionInactiveError", 0}, {"ReadOnlyError", 0}, {"VersionError", 0},
        {"OperationError", 0}, {"NotAllowedError", 0}, {"OptOutError", 0}};
    auto it = codes.find(name);
    return it == codes.end() ? -1 : it->second;
}

Value VM::makeError(const std::string& type, const std::string& message) {
    auto* error = new Error(message, type);
    Object* prototype = nullptr;
    const int domCode = domException_ ? domExceptionCode(type) : -1;
    if (domCode >= 0) {
        const Value proto = domException_->get("prototype");
        if (proto.isObject()) prototype = proto.asObject();
        PropertyDescriptor code;
        code.value = Value::number(domCode);
        code.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable;
        error->defineProperty("code", code);
    } else if (Value ctor = getGlobal(type); ctor.isObject()) {
        const Value proto = ctor.asObject()->get("prototype");
        if (proto.isObject()) prototype = proto.asObject();
    }
    if (!prototype || domCode >= 0) {
        // No global constructor of that type: the base Error prototype, with
        // the type named on the object itself
        if (!prototype) prototype = intrinsic(Intrinsic::Error);
        PropertyDescriptor name;
        name.value = Value::string(collectable(new String(type)));
        name.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable;
        error->defineProperty("name", name);
    }
    error->setPrototype(prototype);

    PropertyDescriptor stack;
    stack.value = Value::string(collectable(new String(type + (message.empty() ? "" : ": " + message) + "\n" +
                                           captureStackTrace())));
    stack.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable;
    error->defineProperty("stack", stack);
    return Value::object(error);
}

Value VM::newDomException(const std::string& name, const std::string& message) {
    if (domException_ && domException_->isFunction()) {
        return construct(static_cast<Function*>(domException_), {Value::string(collectable(new String(message))),
                                                                 Value::string(collectable(new String(name)))});
    }
    Value error = makeError("Error", message);
    error.asObject()->set("name", Value::string(collectable(new String(name))));
    return error;
}

void VM::throwDomException(const std::string& name, const std::string& message) {
    VM* vm = current();
    if (!vm) throw JSError(name, message);
    throw ThrownException(vm->newDomException(name, message));
}

bool VM::shouldTerminate() const {
    if (terminationRequested_) return true;
    if (resourceMonitor_ && !resourceMonitor_->checkLimits()) return true;
    return false;
}

// OP_*_CHECKED. Not inlined into dispatch(): as cases of it they made every
// other instruction 2-6 % slower (the compiler's choice of registers)
[[gnu::noinline]] void VM::checkedVariable(Opcode op) {
    const size_t slot = readShort();
    const bool captured = op == Opcode::OP_GET_UPVALUE_CHECKED || op == Opcode::OP_SET_UPVALUE_CHECKED;
    RuntimeUpvalue* upvalue = captured && currentFrame().function ? currentFrame().function->upvalue(slot) : nullptr;
    const Value value = !captured ? getLocal(slot) : upvalue ? upvalue->get() : Value::undefined();
    if (value.isUninitialized()) [[unlikely]] throwUninitialized(slot, captured);
    if (op == Opcode::OP_GET_LOCAL_CHECKED || op == Opcode::OP_GET_UPVALUE_CHECKED) push(value);
    else if (!captured) setLocal(slot, peek());
    else if (upvalue) upvalue->set(peek());
}

// Not inlined into dispatch(): its text buffer would make the frame that
// every instruction sets up larger
[[gnu::noinline]] static String* indexString(size_t index) { return new String(std::to_string(index)); }

void VM::dispatch(Opcode op) {
    // Direct switch dispatch — GCC/Clang generate a jump table for dense
    // switch on uint8_t, so this is equivalent to computed goto without
    // the indirection overhead of the previous broken label→switch_entry path.
    switch (op) {
        case Opcode::OP_NOP:
            break;
            
        case Opcode::OP_CONSTANT: {
            uint8_t constant = readByte();
            push(chunk_->constant(constant));
            break;
        }
        
        case Opcode::OP_CONSTANT_LONG: {
            uint32_t constant = readShort();
            push(chunk_->constant(constant));
            break;
        }
        
        case Opcode::OP_NIL:
            push(Value::null());
            break;
            
        case Opcode::OP_TRUE:
            push(Value::boolean(true));
            break;
            
        case Opcode::OP_FALSE:
            push(Value::boolean(false));
            break;
            
        case Opcode::OP_POP:
            pop();
            break;
            
        case Opcode::OP_DUP:
            push(peek());
            break;
            
        case Opcode::OP_GET_LOCAL: {
            uint32_t slot = readShort();
            push(getLocal(slot));
            break;
        }

        case Opcode::OP_SET_LOCAL: {
            uint32_t slot = readShort();
            setLocal(slot, peek());
            break;
        }

        case Opcode::OP_SET_PARAMETER: {
            // A parameter of a sloppy function with simple parameters: the
            // element of its own mapped arguments object follows (10.4.4)
            uint32_t slot = readShort();
            const Value value = peek();
            setLocal(slot, value);
            const VMCallFrame& frame = currentFrame();
            const Function::FrameLayout* layout = frame.function ? frame.function->frameLayout() : nullptr;
            if (frame.serial && layout && slot >= 1) {
                const size_t held = frame.slotBase + 1 + layout->parameterSlots;
                const Value arguments = held < stack_.size() ? stack_[held] : Value::undefined();
                if (Ops::isObject(arguments) && arguments.asObject()->isArguments() &&
                    static_cast<Array*>(arguments.asObject())->mappedArgumentFrame(slot - 1) == frame.serial) {
                    arguments.asObject()->set(static_cast<uint32_t>(slot - 1), value);
                }
            }
            break;
        }

        case Opcode::OP_SLOPPY_THIS: {
            // OrdinaryCallBindThis (ECMA-262 10.2.1.2) for sloppy code
            const Value receiver = pop();
            if (receiver.isNull() || receiver.isUndefined()) {
                Value global;
                if (globalObject_) global = Value::object(globalThis());
                else if (!lookupGlobal("globalThis", global)) global = Value::undefined();
                push(global);
            } else if (!Ops::isObject(receiver)) {
                push(Ops::toObject(receiver));
            } else {
                push(receiver);
            }
            break;
        }

        case Opcode::OP_NEW_SCOPE_OBJECT: {
            // The var scope a direct eval adds names to: no prototype, so
            // only the names declared there are found in it
            Object* scope = collectable(new Object());
            scope->setPrototype(nullptr);
            scope->markVarScope();
            push(Value::object(scope));
            break;
        }

        case Opcode::OP_DIRECT_EVAL: {
            const uint32_t scope = readShort();
            directEval(scope, readByte());
            break;
        }

        case Opcode::OP_WITH_RECEIVER:
            if (peek().isObject() && peek().asObject()->isVarScope()) {
                pop();
                push(Value::undefined());
            }
            break;

        case Opcode::OP_PROPERTY_KEY: {
            if (peek().isString() || peek().isSymbol() || peek().isNumber()) break;
            const Value key = toPropertyKey(peek());
            pop();
            push(key);
            break;
        }

        case Opcode::OP_DUP2_REFERENCE:
            readReference();
            break;

        case Opcode::OP_SUPER_ELEMENT:
            superElement(readByte() != 0);
            break;

        case Opcode::OP_SUPER_UPDATE:
            superUpdate(readByte());
            break;

        case Opcode::OP_SET_FUNCTION_NAME: {
            const Value fn = peek(0);
            if (fn.isObject() && fn.asObject()->isFunction() && static_cast<Function*>(fn.asObject())->name().empty()) {
                nameMember(static_cast<Function*>(fn.asObject()), peek(1), propertyKeyName(peek(1)), 0);
            }
            break;
        }

        case Opcode::OP_SET_STATIC_HOME:
            static_cast<Function*>(peek(0).asObject())->setHomeObject(peek(1).asObject());
            break;

        case Opcode::OP_DELETE_GLOBAL: {
            // let, const and class are no properties: they stay
            const std::string& name = constantString(readShort());
            bool deleted = !lexicalGlobals_.count(name);
            if (deleted && globalObject_) deleted = globalObject_->deleteProperty(name);
            else if (deleted && (deleted = !globalVarNames_.count(name))) globals_.erase(name);
            push(Value::boolean(deleted));
            break;
        }

        case Opcode::OP_THROW_REFERENCE:
            throw JSError("ReferenceError", constantString(readShort()));

        case Opcode::OP_GET_GLOBAL: {
            const std::string& name = constantString(readShort());
            Value value;
            if (!lookupGlobal(name, value)) {
                throw ThrownException(makeError("ReferenceError", name + " is not defined"));
            }
            push(value);
            break;
        }

        case Opcode::OP_GET_GLOBAL_TYPEOF: {
            // typeof x: an undeclared name is undefined, not an error
            Value value;
            push(lookupGlobal(constantString(readShort()), value) ? value : Value::undefined());
            break;
        }

        case Opcode::OP_SET_GLOBAL: {
            const std::string& name = constantString(readShort());
            const bool strict = chunk_->isStrict();
            if (!assignGlobal(name, peek(), strict) && strict) throwRefusedWrite(Value::object(globalObject_), name);
            break;
        }

        case Opcode::OP_DEFINE_GLOBAL: {
            const std::string& name = constantString(readShort());
            Value value = pop();
            assignGlobal(name, value, false);
            break;
        }

        case Opcode::OP_DECLARE_GLOBAL: {
            // A script's hoisted `var x`: undefined until assigned, an existing
            // global keeps its value
            const std::string& name = constantString(readShort());
            if (lexicalGlobals_.count(name)) {
                throw ThrownException(makeError("SyntaxError", "redeclaration of let " + name));
            }
            createGlobalVarBinding(name, chunk_->isEvalCode());
            break;
        }

        case Opcode::OP_CHECK_GLOBAL_VAR:
        case Opcode::OP_CHECK_GLOBAL_FUNCTION: {
            // GlobalDeclarationInstantiation steps 3-10 (ECMA-262 16.1.7), the
            // same in EvalDeclarationInstantiation over the global scope
            const std::string& name = constantString(readShort());
            if (lexicalGlobals_.count(name)) {
                throw ThrownException(makeError("SyntaxError", "Identifier '" + name + "' has already been declared"));
            }
            const bool allowed = op == Opcode::OP_CHECK_GLOBAL_VAR ? canDeclareGlobalVar(name)
                                                                    : canDeclareGlobalFunction(name);
            if (!allowed) {
                throw ThrownException(makeError("TypeError", "Cannot declare global " +
                    std::string(op == Opcode::OP_CHECK_GLOBAL_VAR ? "variable '" : "function '") + name + "'"));
            }
            break;
        }

        case Opcode::OP_CHECK_GLOBAL_LEXICAL: {
            const std::string& name = constantString(readShort());
            if (globalNameTaken(name)) {
                throw ThrownException(makeError("SyntaxError", "Identifier '" + name + "' has already been declared"));
            }
            break;
        }

        case Opcode::OP_DECLARE_GLOBAL_FUNCTION: {
            // The function stays on the stack (a root) while it is bound
            const std::string& name = constantString(readShort());
            createGlobalFunctionBinding(name, peek(), chunk_->isEvalCode());
            pop();
            break;
        }

        case Opcode::OP_DECLARE_GLOBAL_BLOCK_FUNCTION: {
            // Annex B.3.3.2 / B.3.3.3: no var where a let/const/class has
            // the name, or where the var could not be made
            const std::string& name = constantString(readShort());
            if (!lexicalGlobals_.count(name) && canDeclareGlobalVar(name)) {
                createGlobalVarBinding(name, chunk_->isEvalCode());
            }
            break;
        }

        case Opcode::OP_SET_GLOBAL_BLOCK_FUNCTION: {
            // The declaration is evaluated: the var made for it above takes
            // the block's function. Without that var nothing is assigned.
            const std::string& name = constantString(readShort());
            if (!lexicalGlobals_.count(name) &&
                (globals_.count(name) || (globalObject_ && globalObject_->has(name)))) {
                assignGlobal(name, peek(), false);
            }
            pop();
            break;
        }

        case Opcode::OP_DECLARE_LEXICAL:
            declareLexicalGlobal(constantString(readShort()));
            break;

        case Opcode::OP_INIT_LEXICAL:
        case Opcode::OP_INIT_CONST: {
            const std::string& name = constantString(readShort());
            initializeLexicalGlobal(name, pop(), op == Opcode::OP_INIT_CONST);
            break;
        }

        case Opcode::OP_GET_UPVALUE: {
            uint32_t slot = readShort();
            RuntimeUpvalue* upvalue = currentFrame().function
                ? currentFrame().function->upvalue(slot) : nullptr;
            push(upvalue ? upvalue->get() : Value::undefined());
            break;
        }

        case Opcode::OP_SET_UPVALUE: {
            uint32_t slot = readShort();
            RuntimeUpvalue* upvalue = currentFrame().function
                ? currentFrame().function->upvalue(slot) : nullptr;
            if (upvalue) upvalue->set(peek());
            break;
        }

        case Opcode::OP_UNINITIALIZED:
            push(Value::uninitialized());
            break;

        case Opcode::OP_GET_LOCAL_CHECKED:
        case Opcode::OP_SET_LOCAL_CHECKED:
        case Opcode::OP_GET_UPVALUE_CHECKED:
        case Opcode::OP_SET_UPVALUE_CHECKED:
            checkedVariable(op);
            break;

        case Opcode::OP_GET_PROPERTY: {
            const std::string& name = constantString(readShort());
            Value target = pop();
            push(getProperty(target, name));
            break;
        }

        case Opcode::OP_SET_PROPERTY: {
            const std::string& name = constantString(readShort());
            Value value = pop();
            Value target = pop();
            if (!setProperty(target, name, value) && chunk_->isStrict()) throwRefusedWrite(target, name);
            push(value);
            break;
        }

        case Opcode::OP_GET_ELEMENT: {
            Value key = pop();
            Value target = pop();
            push(getElement(target, key));
            break;
        }

        case Opcode::OP_SET_ELEMENT: {
            Value value = pop();
            Value key = pop();
            Value target = pop();
            if (!setElement(target, key, value) && chunk_->isStrict()) throwRefusedWrite(target, propertyKeyName(key));
            push(value);
            break;
        }

        // Arithmetic
        case Opcode::OP_ADD: {
            Value b = pop();
            Value a = pop();
            if (a.isObject()) a = toPrimitiveWithHint(a, "default");
            if (b.isObject()) b = toPrimitiveWithHint(b, "default");
            if (a.isSymbol() || b.isSymbol()) throwSymbolOperand(a.isString() || b.isString());
            Value sum = Value::add(a, b);
            // A string made by the concatenation (not one of the operands)
            if (sum.isString() && !(a.isString() && a.asString() == sum.asString()) &&
                !(b.isString() && b.asString() == sum.asString())) {
                collectable(sum.asString());
            }
            push(sum);
            break;
        }

        case Opcode::OP_SUBTRACT: {
            Value b = pop();
            Value a = pop();
            toNumericOperands(a, b);
            push(Value::subtract(a, b));
            break;
        }

        case Opcode::OP_MULTIPLY: {
            Value b = pop();
            Value a = pop();
            toNumericOperands(a, b);
            push(Value::multiply(a, b));
            break;
        }

        case Opcode::OP_DIVIDE: {
            Value b = pop();
            Value a = pop();
            toNumericOperands(a, b);
            push(Value::divide(a, b));
            break;
        }

        case Opcode::OP_MODULO: {
            Value b = pop();
            Value a = pop();
            toNumericOperands(a, b);
            push(Value::modulo(a, b));
            break;
        }

        case Opcode::OP_POWER: {
            Value b = pop();
            Value a = pop();
            toNumericOperands(a, b);
            push(Value::power(a, b));
            break;
        }

        case Opcode::OP_NEGATE: {
            push(Value::negate(toPrimitive(pop(), false)));
            break;
        }

        // Comparison
        case Opcode::OP_EQUAL: {
            Value b = pop();
            Value a = pop();
            if (a.isObject() || b.isObject()) toComparable(a, b);
            push(Value::boolean(a.equals(b)));
            break;
        }

        case Opcode::OP_STRICT_EQUAL: {
            Value b = pop();
            Value a = pop();
            push(Value::boolean(a.strictEquals(b)));
            break;
        }
        
        case Opcode::OP_NOT_EQUAL: {
            Value b = pop();
            Value a = pop();
            if (a.isObject() || b.isObject()) toComparable(a, b);
            push(Value::boolean(!a.equals(b)));
            break;
        }

        case Opcode::OP_STRICT_NOT_EQUAL: {
            Value b = pop();
            Value a = pop();
            push(Value::boolean(!a.strictEquals(b)));
            break;
        }
        
        case Opcode::OP_LESS: {
            Value b = pop();
            Value a = pop();
            toPrimitiveOperands(a, b);
            push(Value::lessThan(a, b));
            break;
        }

        case Opcode::OP_LESS_EQUAL: {
            Value b = pop();
            Value a = pop();
            toPrimitiveOperands(a, b);
            push(Value::lessEqual(a, b));
            break;
        }

        case Opcode::OP_GREATER: {
            Value b = pop();
            Value a = pop();
            toPrimitiveOperands(a, b);
            push(Value::greaterThan(a, b));
            break;
        }

        case Opcode::OP_GREATER_EQUAL: {
            Value b = pop();
            Value a = pop();
            toPrimitiveOperands(a, b);
            push(Value::greaterEqual(a, b));
            break;
        }

        // Logical
        case Opcode::OP_NOT: {
            Value a = pop();
            push(Value::boolean(a.isFalsy()));
            break;
        }
        
        // Bitwise
        case Opcode::OP_BITWISE_AND: {
            Value b = pop();
            Value a = pop();
            toNumericOperands(a, b);
            push(Value::bitwiseAnd(a, b));
            break;
        }

        case Opcode::OP_BITWISE_OR: {
            Value b = pop();
            Value a = pop();
            toNumericOperands(a, b);
            push(Value::bitwiseOr(a, b));
            break;
        }

        case Opcode::OP_BITWISE_XOR: {
            Value b = pop();
            Value a = pop();
            toNumericOperands(a, b);
            push(Value::bitwiseXor(a, b));
            break;
        }

        case Opcode::OP_BITWISE_NOT: {
            push(Value::bitwiseNot(toPrimitive(pop(), false)));
            break;
        }

        case Opcode::OP_LEFT_SHIFT: {
            Value b = pop();
            Value a = pop();
            toNumericOperands(a, b);
            push(Value::leftShift(a, b));
            break;
        }

        case Opcode::OP_RIGHT_SHIFT: {
            Value b = pop();
            Value a = pop();
            toNumericOperands(a, b);
            push(Value::rightShift(a, b));
            break;
        }

        case Opcode::OP_UNSIGNED_RIGHT_SHIFT: {
            Value b = pop();
            Value a = pop();
            toNumericOperands(a, b);
            push(Value::unsignedRightShift(a, b));
            break;
        }

        // Jumps
        case Opcode::OP_WIDE:
            wideOperand_ = true;
            break;

        case Opcode::OP_JUMP: {
            uint32_t offset = readJumpOffset();
            ip_ += offset;
            break;
        }
        
        case Opcode::OP_JUMP_IF_FALSE: {
            uint32_t offset = readJumpOffset();
            if (peek().isFalsy()) {
                ip_ += offset;
            }
            break;
        }
        
        case Opcode::OP_JUMP_IF_NIL: {
            uint32_t offset = readJumpOffset();
            if (peek().isNull() || peek().isUndefined()) {
                ip_ += offset;
            }
            break;
        }
        
        case Opcode::OP_LOOP: {
            uint32_t offset = readJumpOffset();
            ip_ -= offset;
            break;
        }
        
        // Functions
        case Opcode::OP_CALL: {
            uint8_t argCount = readByte();
            std::vector<Value> args = takeArguments(argCount);
            Value callee = pop();
            invoke(functionOrThrow(callee, describeCallee(callee)), Value::undefined(), std::move(args));
            break;
        }

        case Opcode::OP_RETURN: {
            Value result = pop();

            if (callDepth() == 0) {
                // A chunk run without a frame: just stop
                push(result);
                ip_ = chunk_->code().size();
                break;
            }

            VMCallFrame frame = popCallFrame();
            // Close upvalues over this frame's locals before dropping them
            if (stack_.size() > frame.slotBase) {
                closeUpvalues(stack_.data() + frame.slotBase);
                stack_.erase(stack_.begin() + static_cast<std::ptrdiff_t>(frame.slotBase), stack_.end());
            }
            // Handlers installed by the returning function go with it
            while (!exceptionHandlers_.empty() &&
                   exceptionHandlers_.back().callStackLevel > callDepth()) {
                exceptionHandlers_.pop_back();
            }

            // 'new' and super(): a non-object result means the new object
            if (frame.isConstruct() && !result.isObject()) {
                result = frame.thisValue;
            } else if (frame.isConstruct() && frame.thisValue.isObject() &&
                       result.asObject() != frame.thisValue.asObject()) {
                // A parent constructor that returns an object makes it the
                // derived constructor's this (ECMA-262 §13.3.7.1 super()):
                // the custom elements ES5 adapter's HTMLElement returns
                // Reflect.construct(HTMLElement, [], this.constructor)
                rebindConstructedThis(frame.thisValue.asObject(), result.asObject());
            }
            push(result);

            if (frame.returnAddress == SIZE_MAX) {
                // Boundary of a script, callback or generator: leave this run()
                ip_ = chunk_->code().size();
            } else {
                chunk_ = frame.savedChunk;
                ip_ = frame.returnAddress;
            }
            break;
        }

        case Opcode::OP_CALL_METHOD: {
            // [receiver, args...]; operands: method name (u16), arg count (u8)
            const std::string& methodName = constantString(readShort());
            uint8_t argCount = readByte();
            std::vector<Value> args = takeArguments(argCount);
            Value receiver = pop();

            Value method = getProperty(receiver, methodName);
            if (!method.isObject() || !method.asObject()->isFunction()) {
                const std::string* name = chunk_->calleeNameAt(instructionStart_);
                throw std::runtime_error((name ? *name : describeForError(receiver) + "." + methodName) +
                                         " is not a function");
            }
            invoke(static_cast<Function*>(method.asObject()), receiver, std::move(args));
            break;
        }

        case Opcode::OP_CLOSURE: {
            // Each evaluation makes a new closure with its own upvalues
            uint32_t funcIdx = readShort();
            uint32_t upvalueCount = readShort();
            auto* fnTemplate = static_cast<Function*>(chunk_->constant(funcIdx).asObject());
            Function* closure = collectable(fnTemplate->instantiateClosure());
            if (closure->isAsync() || closure->isGenerator()) {
                closure->setPrototype(intrinsic(!closure->isGenerator() ? Intrinsic::AsyncFunction
                    : closure->isAsync() ? Intrinsic::AsyncGeneratorFunction : Intrinsic::GeneratorFunction));
            }

            VMCallFrame& frame = currentFrame();
            for (uint16_t i = 0; i < upvalueCount; i++) {
                uint8_t isLocal = readByte();
                uint32_t index = readShort();
                RuntimeUpvalue* upvalue = nullptr;
                if (isLocal) {
                    upvalue = captureUpvalue(&stack_[frame.slotBase + index]);
                } else if (frame.function) {
                    upvalue = frame.function->upvalue(index);
                }
                closure->addUpvalue(upvalue);
            }
            push(Value::object(closure));
            break;
        }

        case Opcode::OP_CLOSE_UPVALUE: {
            // Close upvalue at top of stack
            if (!stack_.empty()) {
                closeUpvalues(&stack_.back());
            }
            pop();
            break;
        }
        
        case Opcode::OP_AWAIT: {
            // await expression - unwrap Promise/thenable
            Value awaited = pop();

            // In an async function's own frame: suspend until the value
            // settles (asyncStep resumes the frame with its result)
            if (currentGenerator_ && currentGenerator_->isAsync &&
                callDepth() == currentGenerator_->frameDepth) {
                currentGenerator_->atAwait = true;
                suspendGenerator(awaited);
                break;
            }

            // Elsewhere (no async function to suspend): use a settled value
            // as is; a pending one cannot be waited for
            // Convert to Promise if needed
            Promise* promise = AwaitHandler::toPromise(awaited);
            
            if (promise->state() == PromiseState::Fulfilled) {
                // Already resolved - push result and continue
                push(promise->result());
            } else if (promise->state() == PromiseState::Rejected) {
                throw ThrownException(promise->result());
            } else {
                push(Value::undefined());
            }
            break;
        }
        
        case Opcode::OP_YIELD: {
            // yield expression in generator - suspend execution
            Value yielded = pop();
            uint8_t delegate = readByte();  // 1 = yield*, 0 = yield, 2 = one inside an async yield*
            
            if (currentGenerator_) {
                if (delegate == 2) {
                    currentGenerator_->atDelegateYield = true;
                } else if (delegate) {
                    // yield*: the inner iterator's values pass through until
                    // it is done; its result is the expression's value
                    Value first;
                    if (!startDelegate(currentGenerator_, yielded, first)) {
                        push(first);
                        break;
                    }
                    yielded = first;
                }
                // Exit run loop (will be resumed by next() call)
                suspendGenerator(yielded);
            } else {
                // Not in generator context - just push value back (fallback)
                push(yielded);
            }
            break;
        }
            
        // Object creation
        case Opcode::OP_CREATE_ARRAY: {
            uint32_t count = readShort();
            push(Value::object(collectable(new Array(takeArguments(count)))));
            break;
        }

        case Opcode::OP_CREATE_OBJECT: {
            Object* obj = collectable(new Object());
            obj->setPrototype(intrinsic(Intrinsic::Object));
            push(Value::object(obj));
            break;
        }

        case Opcode::OP_INIT_PROPERTY: {
            // Object literal entry: defines an own property, no setters run
            Value value = pop();
            Value key = pop();
            Value obj = peek();
            if (obj.isObject()) initProperty(obj.asObject(), key, value);
            break;
        }

        case Opcode::OP_GET_ITERATOR: {
            Value iterable = pop();
            push(makeIterator(iterable));
            break;
        }

        case Opcode::OP_INITIAL_YIELD: {
            currentGenerator_->atInitialYield = true;
            suspendGenerator(Value::undefined());
            break;
        }

        case Opcode::OP_GET_ASYNC_ITERATOR: {
            Value iterable = pop();
            push(makeAsyncIterator(iterable));
            break;
        }

        case Opcode::OP_ASYNC_ITERATOR_NEXT: {
            auto* state = static_cast<IteratorState*>(pop().asObject());
            // Done until its result says otherwise: one whose next() throws
            // or rejects is not closed
            state->done_ = true;
            push(executeCallback(functionOrThrow(state->nextMethod_, "iterator.next"), state->source_, {}));
            break;
        }

        case Opcode::OP_ASYNC_ITERATOR_DONE: {
            const uint32_t exitOffset = readJumpOffset();
            auto* state = static_cast<IteratorState*>(pop().asObject());
            Value result = pop();
            if (!result.isObject()) {
                throw std::runtime_error("Iterator result " + describeForError(result) + " is not an object");
            }
            if (getProperty(result, "done").toBoolean()) {
                ip_ += exitOffset;
                break;
            }
            Value value = getProperty(result, "value");
            state->done_ = false;
            push(value);
            break;
        }

        case Opcode::OP_ASYNC_ITERATOR_RETURN: {
            auto* state = static_cast<IteratorState*>(pop().asObject());
            Value result;
            bool called = false;
            if (!state->done_) {
                state->done_ = true;
                Value method = getProperty(state->source_, "return");
                if (!isNullish(method)) {
                    result = executeCallback(functionOrThrow(method, "iterator.return"), state->source_, {});
                    called = true;
                }
            }
            push(result);
            push(Value::boolean(called));
            break;
        }

        case Opcode::OP_CHECK_ITERATOR_RESULT: {
            if (!peek().isObject()) {
                throw std::runtime_error("Iterator result " + describeForError(peek()) + " is not an object");
            }
            break;
        }

        case Opcode::OP_REQUIRE_OBJECT: {
            // RequireObjectCoercible (ECMA-262 7.2.1): `var {} = null`
            if (peek().isNull() || peek().isUndefined()) {
                throw JSError("TypeError", "Cannot destructure " + describeForError(peek()));
            }
            break;
        }

        case Opcode::OP_THROW_UNINITIALIZED: {
            const std::string& name = constantString(readShort());
            throw JSError("ReferenceError", "Cannot access '" + name + "' before initialization");
        }

        case Opcode::OP_CHECK_THIS: {
            const uint8_t mode = readByte();
            const bool called = pop().isTruthy();
            if (mode == 0 && !called) {
                throw JSError("ReferenceError", "Must call super constructor in derived class before accessing "
                                                "'this' or returning from derived constructor");
            }
            if (mode == 1 && called) throw JSError("ReferenceError", "Super constructor may only be called once");
            break;
        }

        case Opcode::OP_DERIVED_RETURN: {
            const bool called = pop().isTruthy();
            if (Ops::isObject(peek())) break;
            if (!peek().isUndefined()) {
                throw JSError("TypeError", "Derived constructors may only return object or undefined");
            }
            if (!called) {
                throw JSError("ReferenceError", "Must call super constructor in derived class before accessing "
                                                "'this' or returning from derived constructor");
            }
            break;
        }

        case Opcode::OP_TO_OBJECT: {
            // with (x): the scope object is ToObject(x)
            Value value = pop();
            push(Ops::toObject(value));
            break;
        }

        case Opcode::OP_WITH_HAS: {
            // Object Environment Record HasBinding (ECMA-262 9.1.1.2.1). The
            // scope object stays on the stack, under the answer.
            const std::string& name = constantString(readShort());
            const Value scope = peek();
            bool found = Ops::isObject(scope) && Ops::hasProperty(scope.asObject(), name);
            if (found) {
                static const std::string unscopablesKey = symbolPropertyKey(WellKnownSymbols::Unscopables);
                push(getProperty(scope, unscopablesKey));   // on the stack while its property is read
                if (Ops::isObject(peek()) && getProperty(peek(), name).toBoolean()) found = false;
                pop();
            }
            push(Value::boolean(found));
            break;
        }

        case Opcode::OP_ASYNC_DELEGATE_START: {
            GeneratorFrame* frame = currentGenerator_;
            Value iterable = pop();
            auto* state = static_cast<IteratorState*>(makeAsyncIterator(iterable).asObject());
            frame->delegate = state->source_;
            frame->delegateNext = state->nextMethod_;
            frame->delegateResume = static_cast<uint8_t>(Resume::Next);
            if (frame->owner) {
                frame->owner->gcWrite(frame->delegate);
                frame->owner->gcWrite(frame->delegateNext);
            }
            push(Value::undefined());
            break;
        }

        case Opcode::OP_ASYNC_DELEGATE_CALL: {
            using Call = GeneratorFrame::DelegateCall;
            GeneratorFrame* frame = currentGenerator_;
            const Value inner = frame->delegate;
            const Value received = pop();
            const auto kind = static_cast<Resume>(frame->delegateResume);
            if (kind == Resume::Next) {
                frame->delegateCall = Call::Next;
                push(executeCallback(functionOrThrow(frame->delegateNext, "iterator.next"), inner, {received}));
                break;
            }
            const char* name = kind == Resume::Throw ? "throw" : "return";
            Value method = getProperty(inner, name);
            if (!isNullish(method)) {
                frame->delegateCall = kind == Resume::Throw ? Call::Throw : Call::Return;
                push(executeCallback(functionOrThrow(method, std::string("iterator.") + name), inner, {received}));
                break;
            }
            if (kind == Resume::Return) {
                frame->delegateCall = Call::NoReturn;
                push(received);
                break;
            }
            // Without a throw() the inner iterator is closed, and that is an error
            Value close = getProperty(inner, "return");
            if (isNullish(close)) throw JSError("TypeError", "The iterator does not provide a 'throw' method");
            frame->delegateCall = Call::NoThrow;
            push(executeCallback(functionOrThrow(close, "iterator.return"), inner, {}));
            break;
        }

        case Opcode::OP_ASYNC_DELEGATE_RESULT: {
            using Call = GeneratorFrame::DelegateCall;
            GeneratorFrame* frame = currentGenerator_;
            Value result = pop();
            const Call call = frame->delegateCall;
            bool done = true;
            Value value = result;
            if (call != Call::NoReturn) {
                if (!result.isObject()) {
                    throw std::runtime_error("Iterator result " + describeForError(result) + " is not an object");
                }
                if (call == Call::NoThrow) throw JSError("TypeError", "The iterator does not provide a 'throw' method");
                done = getProperty(result, "done").toBoolean();
                value = getProperty(result, "value");
            }
            if (done) {
                frame->delegate = Value::undefined();
                frame->delegateNext = Value::undefined();
                pendingResumeReturn_ = call == Call::Return || call == Call::NoReturn;   // for the OP_RESUMED that follows
            }
            push(value);
            push(Value::boolean(done));
            break;
        }

        case Opcode::OP_ITERATOR_CLOSE: {
            Value iterator = pop();
            closeIterator(iterator);
            break;
        }

        case Opcode::OP_FRESH_BINDINGS: {
            const uint16_t slot = readShort();
            if (!openUpvalues_.empty()) closeUpvalues(stack_.data() + currentFrame().slotBase + slot);
            break;
        }

        case Opcode::OP_RESUMED: {
            const uint16_t locals = readShort();
            const bool returning = pendingResumeReturn_;
            pendingResumeReturn_ = false;
            if (returning) {
                Value value = pop();
                // Iterators among the temporaries (`[a = yield] = source`)
                // are left early here
                const size_t end = currentFrame().slotBase + locals;
                for (size_t i = stack_.size(); i-- > end;) {
                    const Value temporary = stack_[i];
                    closeIterator(temporary);
                }
                stack_.resize(end);
                push(value);
            }
            push(Value::boolean(returning));
            break;
        }

        case Opcode::OP_ITERATOR_NEXT: {
            uint32_t exitOffset = readJumpOffset();
            Value iterator = pop();
            Value value;
            if (iteratorStep(iterator, value)) {
                push(value);
            } else {
                ip_ += exitOffset;
            }
            break;
        }

        case Opcode::OP_ITERATOR_VALUE: {
            Value iterator = pop();
            Value value;
            push(iteratorStep(iterator, value) ? value : Value::undefined());
            break;
        }

        case Opcode::OP_SPREAD: {
            // [array, iterable] -> [array]: appends every item
            Value iterable = pop();
            auto* target = dynamic_cast<Array*>(peek().asObject());
            // The rest element of an array pattern goes on with the iterator
            // the elements before it used
            const bool started = iterable.isObject() && dynamic_cast<IteratorState*>(iterable.asObject());
            Value iterator = started ? iterable : makeIterator(iterable);
            Value value;
            while (iteratorStep(iterator, value)) {
                if (target) target->push(value);
            }
            break;
        }

        case Opcode::OP_NEW: {
            uint8_t argCount = readByte();
            std::vector<Value> args = takeArguments(argCount);
            Value callee = pop();
            constructValue(callee, std::move(args));
            break;
        }

        // Type operations
        case Opcode::OP_TYPEOF: {
            Value a = pop();
            // One string per type name, made once: typeof in a hot loop
            // made a new string each time (most of BBC's young cells)
            static constexpr const char* kNames[] = {"undefined", "object", "boolean", "number",
                                                     "string", "symbol", "bigint", "function"};
            size_t type;
            if (a.isUndefined()) type = 0;
            else if (a.isObject() && a.asObject()->isHTMLDDA()) type = 0;
            else if (a.isNull()) type = 1;
            else if (a.isBoolean()) type = 2;
            else if (a.isNumber()) type = 3;
            else if (a.isString()) type = 4;
            else if (a.isSymbol()) type = 5;
            else if (a.isBigInt()) type = 6;
            else if (a.isObject() && dynamic_cast<Function*>(a.asObject())) type = 7;
            else type = 1;
            // A root (traceRoots), and never changed (a string has no
            // own properties a script could add)
            if (!typeofNames_[type]) typeofNames_[type] = new String(kNames[type]);
            push(Value::string(typeofNames_[type]));
            break;
        }
        
        case Opcode::OP_INSTANCEOF: {
            Value constructorVal = pop();
            Value instance = pop();

            if (!constructorVal.isObject()) {
                throw std::runtime_error("Right-hand side of 'instanceof' is not an object");
            }
            // InstanceofOperator (ECMA-262 13.10.2): a [Symbol.hasInstance]
            // method decides first (instanceof checks against plain objects
            // and classes with a static [Symbol.hasInstance])
            Value hasInstance = getProperty(constructorVal, symbolPropertyKey(WellKnownSymbols::HasInstance));
            if (hasInstance.isObject() && hasInstance.asObject()->isFunction() &&
                hasInstance.asObject() != ordinaryHasInstance_) {
                Value result = executeCallback(static_cast<Function*>(hasInstance.asObject()), constructorVal,
                                               {instance});
                push(Value::boolean(result.toBoolean()));
                break;
            }
            if (!hasInstance.isObject() && !hasInstance.isUndefined() && !hasInstance.isNull()) {
                throw std::runtime_error("Symbol.hasInstance is not a function");
            }
            if (!constructorVal.asObject()->isFunction()) {
                throw std::runtime_error("Right-hand side of 'instanceof' is not callable");
            }
            push(Value::boolean(isInstance(instance, static_cast<Function*>(constructorVal.asObject()))));
            break;
        }

        // Exceptions
        case Opcode::OP_THROW:
        case Opcode::OP_RETHROW: {
            const bool rethrown = op == Opcode::OP_RETHROW;
            const bool muted = rethrown && pop().toBoolean();
            // Pop the exception value
            exceptionValue_ = pop();
            hasException_ = true;
            
            // Error objects record their stack when they are created; one
            // that was built without it gets the stack of the throw
            if (exceptionValue_.isObject() && exceptionValue_.asObject()->objectType() == ObjectType::Error) {
                Object* errObj = exceptionValue_.asObject();
                if (!errObj->getOwnPropertyDescriptor("stack")) {
                    Value nameVal = dataPropertyOf(exceptionValue_, "name");
                    Value msgVal = dataPropertyOf(exceptionValue_, "message");
                    std::string header = nameVal.isString() ? nameVal.toString() : "Error";
                    if (msgVal.isString() && !msgVal.toString().empty()) header += ": " + msgVal.toString();
                    PropertyDescriptor stack;
                    stack.value = Value::string(collectable(new String(header + "\n" + captureStackTrace())));
                    stack.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable;
                    errObj->defineProperty("stack", stack);
                }
            }

            if (rethrown) noteThrow(exceptionValue_, muted);
            else noteScriptThrow(exceptionValue_);
            throwValue(exceptionValue_);
            break;
        }
            
        case Opcode::OP_TRY_BEGIN: {
            uint32_t catchOffset = readJumpOffset();
            ExceptionHandler handler;
            handler.catchAddress = ip_ + catchOffset;
            handler.stackLevel = stack_.size();
            handler.callStackLevel = callDepth();
            handler.chunk = chunk_;
            handler.runDepth = runDepth_;
            exceptionHandlers_.push_back(handler);
            break;
        }

        case Opcode::OP_TRY_END:
            // End of try block without exception - pop handler
            if (!exceptionHandlers_.empty()) {
                exceptionHandlers_.pop_back();
            }
            break;
            
        case Opcode::OP_CATCH:
            // Push exception value onto stack for catch block
            push(exceptionValue_);
            hasException_ = false;
            exceptionValue_ = Value::undefined();
            break;

        case Opcode::OP_CAUGHT_MUTED:
            push(Value::boolean(caughtMuted_));
            break;
            
        case Opcode::OP_FINALLY:
            // Finally block - just continues execution
            // Exception state preserved if re-throwing
            break;
        
        case Opcode::OP_IMPORT: {
            // Read module path constant index
            uint32_t pathIdx = readShort();
            Value pathValue = chunk_->constant(pathIdx);
            if (!pathValue.isString()) {
                throw std::runtime_error("Invalid module path");
            }
            std::string modulePath = static_cast<String*>(pathValue.asObject())->value();
            
            // Use ModuleLoader if available
            if (moduleLoader_) {
                Value exports = moduleLoader_->loadModule(modulePath, currentModulePath_);
                push(exports);
            } else {
                // Fallback: create empty exports object
                Object* exports = new Object();
                push(Value::object(exports));
            }
            break;
        }
        
        case Opcode::OP_EXPORT: {
            // Read export name constant index
            uint32_t nameIdx = readShort();
            Value nameValue = chunk_->constant(nameIdx);
            Value exportValue = pop();
            
            // Store export value in global scope (module exports are accessible as globals)
            if (nameValue.isString()) {
                std::string name = static_cast<String*>(nameValue.asObject())->value();
                setGlobal(name, exportValue);
            }
            break;
        }
        
        case Opcode::OP_IMPORT_BINDING: {
            // Read binding name constant index  
            readShort(); // consume binding name operand
            break;
        }
        case Opcode::OP_DEBUGGER: {
            if (debugger_) debugger_->onDebuggerStatement();
            break;
        }
        // Class operations
        case Opcode::OP_INHERIT: {
            // [subclass, superclass] -> [subclass]
            // ClassDefinitionEvaluation, the ClassHeritage steps (ECMA-262 15.7.14).
            // Both stay on the stack (rooted) until the end: reading the
            // parent's `prototype` may run a getter
            Value superclass = peek(0);
            Value subclass = peek(1);
            auto* sub = static_cast<Function*>(subclass.asObject());
            Object* subProto = ensurePrototypeObject(sub);
            if (superclass.isNull()) {
                // class C extends null: its instances inherit nothing, and C
                // itself stays a child of Function.prototype
                if (subProto) subProto->setNullPrototype();
                pop();
                break;
            }
            if (!Ops::isCallable(superclass) || !static_cast<Function*>(superclass.asObject())->isConstructor()) {
                throw JSError("TypeError", "Class extends value " + describeForError(superclass) +
                                           " is not a constructor or null");
            }
            auto* super = static_cast<Function*>(superclass.asObject());
            // Instances inherit from whatever the parent's `prototype` holds
            // (an object or null); the class inherits the parent's statics
            const Value protoParent = getProperty(superclass, "prototype");
            if (protoParent.isNull()) {
                if (subProto) subProto->setNullPrototype();
            } else if (Ops::isObject(protoParent)) {
                if (subProto) subProto->setPrototype(protoParent.asObject());
            } else if (super->isCompiled() || super->isBound() || !protoParent.isUndefined()) {
                // (a host constructor that keeps no prototype object is let through)
                throw JSError("TypeError", "Class extends value does not have valid prototype property " +
                                           describeForError(protoParent));
            }
            sub->setPrototype(super);
            pop();
            break;
        }

        case Opcode::OP_DEFINE_METHOD:
        case Opcode::OP_DEFINE_STATIC:
        case Opcode::OP_DEFINE_GETTER:
        case Opcode::OP_DEFINE_SETTER: {
            uint32_t nameIdx = readShort();
            Value methodName = chunk_->constant(nameIdx);
            Value methodFunc = pop();
            Value classConstructor = peek(0);
            
            if (!methodName.isString() || !methodFunc.isObject() || !classConstructor.isObject()) {
                throw std::runtime_error("Invalid operands for define method/getter/setter");
            }
            
            String* nameStr = static_cast<String*>(methodName.asObject());
            Object* targetObj = classConstructor.asObject();
            
            if (op != Opcode::OP_DEFINE_STATIC && targetObj->isFunction()) {
                // Add to prototype instead of constructor directly
                if (Object* proto = ensurePrototypeObject(static_cast<Function*>(targetObj))) {
                    targetObj = proto;
                }
            }
            
            if (op == Opcode::OP_DEFINE_GETTER) {
                PropertyDescriptor desc;
                desc.getter = methodFunc;
                desc.attributes = PropertyAttribute::Configurable | PropertyAttribute::Enumerable;
                targetObj->defineProperty(nameStr->value(), desc);
            } else if (op == Opcode::OP_DEFINE_SETTER) {
                PropertyDescriptor desc;
                desc.setter = methodFunc;
                desc.attributes = PropertyAttribute::Configurable | PropertyAttribute::Enumerable;
                targetObj->defineProperty(nameStr->value(), desc);
            } else {
                targetObj->set(nameStr->value(), methodFunc);
            }
            break;
        }
        case Opcode::OP_SUPER_CALL: {
            // [args..., this, superclass]
            uint8_t argCount = readByte();
            Value superclass = pop();
            Value thisValue = pop();
            superConstruct(superclass, thisValue, takeArguments(argCount));
            break;
        }

        case Opcode::OP_FOR_IN: {
            // EnumerateObjectProperties (ECMA-262 §14.7.5.9): the object's
            // enumerable string keys, then those of each prototype in turn;
            // a name seen lower in the chain (enumerable or not) shadows the
            // same name further up. A string primitive enumerates its indices.
            Value obj = pop();
            std::vector<Value> keysVal;
            if (obj.isString()) {
                size_t length = static_cast<size_t>(getProperty(obj, "length").toNumber());
                keysVal.reserve(length);
                for (size_t i = 0; i < length; ++i) keysVal.push_back(Value::string(collectable(indexString(i))));
            } else if (obj.isObject()) {
                std::unordered_set<std::string> seen;
                int depth = 0;
                for (Object* o = obj.asObject(); o && depth < 10000; o = prototypeOf(o), ++depth) {
                    std::vector<std::string> enumerable = o->keys();
                    std::unordered_set<std::string> enumerableSet(enumerable.begin(), enumerable.end());
                    for (const auto& k : enumerable) {
                        if (seen.insert(k).second) keysVal.push_back(Value::string(collectable(new String(k))));
                    }
                    // Non-enumerable own names still hide inherited ones
                    if (o->objectType() != ObjectType::Proxy) {
                        for (const auto& k : o->getOwnPropertyNames()) {
                            if (!enumerableSet.count(k)) seen.insert(k);
                        }
                    }
                }
            }
            push(Value::object(collectable(new Array(keysVal))));
            break;
        }

        // Stack manipulation
        case Opcode::OP_SWAP: {
            Value a = pop();
            Value b = pop();
            push(a);
            push(b);
            break;
        }

        case Opcode::OP_DUP2: {         // [a, b] -> [a, b, a, b]
            Value b = peek(0);
            Value a = peek(1);
            push(a);
            push(b);
            break;
        }

        case Opcode::OP_DUP_X1: {       // [a, b] -> [b, a, b]
            Value b = pop();
            Value a = pop();
            push(b);
            push(a);
            push(b);
            break;
        }

        case Opcode::OP_DUP_X2: {       // [a, b, c] -> [c, a, b, c]
            Value c = pop();
            Value b = pop();
            Value a = pop();
            push(c);
            push(a);
            push(b);
            push(c);
            break;
        }

        case Opcode::OP_PICK: {
            uint8_t depth = readByte();
            push(peek(depth));
            break;
        }

        case Opcode::OP_TO_NUMBER:
            push(Value::number(toPrimitive(pop(), false).toNumber()));
            break;

        case Opcode::OP_TO_NUMERIC: {
            Value primitive = toPrimitive(pop(), false);
            push(primitive.isBigInt() ? primitive : Value::number(primitive.toNumber()));
            break;
        }

        case Opcode::OP_TO_STRING: {
            // ToString (ECMA-262 7.1.17) of a template literal's substitution:
            // ToPrimitive with hint "string", and no string for a Symbol
            if (peek().isString()) break;
            Value primitive = toPrimitive(peek(), true);
            if (primitive.isSymbol()) {
                throw JSError("TypeError", "Cannot convert a Symbol value to a string");
            }
            pop();
            push(primitive.isString() ? primitive : Value::string(new String(primitive.toString())));
            break;
        }

        case Opcode::OP_THROW_CONST_ASSIGN: {
            // SetMutableBinding of an immutable binding (ECMA-262 9.1.1.1.5)
            const std::string& name = constantString(readShort());
            throw JSError("TypeError", "Assignment to constant variable '" + name + "'.");
        }

        case Opcode::OP_DELETE_ELEMENT: {
            Value key = pop();
            Value target = pop();
            const bool deleted = deleteProperty(target, key);
            if (!deleted && chunk_->isStrict()) throwRefusedDelete(propertyKeyName(key));
            push(Value::boolean(deleted));
            break;
        }

        case Opcode::OP_CALL_WITH_THIS: {
            // [this, fn, args...]
            uint8_t argCount = readByte();
            std::vector<Value> args = takeArguments(argCount);
            Value callee = pop();
            Value thisValue = pop();
            invoke(functionOrThrow(callee, describeCallee(callee)), thisValue, std::move(args));
            break;
        }

        case Opcode::OP_CALL_SPREAD: {
            // [this, fn, argsArray]
            Value argsArray = pop();
            Value callee = pop();
            Value thisValue = pop();
            invoke(functionOrThrow(callee, describeCallee(callee)), thisValue, arrayElements(argsArray));
            break;
        }

        case Opcode::OP_NEW_SPREAD: {
            // [ctor, argsArray]
            Value argsArray = pop();
            Value callee = pop();
            constructValue(callee, arrayElements(argsArray));
            break;
        }

        case Opcode::OP_SUPER_APPLY: {
            // [argsArray, this, superclass]
            Value superclass = pop();
            Value thisValue = pop();
            Value argsArray = pop();
            superConstruct(superclass, thisValue, arrayElements(argsArray));
            break;
        }

        case Opcode::OP_OBJECT_REST: {
            // [source, key1..keyn] -> [copy of source's own enumerable
            // properties without those keys]
            uint8_t keyCount = readByte();
            std::vector<Value> keys = takeArguments(keyCount);
            Value source = pop();
            if (source.isNull() || source.isUndefined()) {
                throw std::runtime_error("Cannot destructure " + describeForError(source));
            }
            Object* rest = collectable(new Object());
            rest->setPrototype(intrinsic(Intrinsic::Object));
            if (source.isString()) {
                std::unordered_set<std::string> excluded;
                for (const auto& key : keys) excluded.insert(propertyKeyName(key));
                auto* text = static_cast<String*>(source.asObject());
                for (uint32_t i = 0; i < text->length(); i++) {
                    if (!excluded.count(std::to_string(i))) initProperty(rest, Value::number(i), text->charAt(i));
                }
            } else if (source.isObject()) {
                std::unordered_set<std::string> excluded;
                for (const auto& key : keys) excluded.insert(propertyKeyName(key));
                if (source.asObject()->isAnyProxy()) {
                    Ops::copyOwnProperties(rest, source, excluded);
                    push(Value::object(rest));
                    break;
                }
                for (const auto& name : source.asObject()->keys()) {
                    if (excluded.count(name)) continue;
                    Value key = Value::string(collectable(new String(name)));
                    initProperty(rest, key, getElement(source, key));
                }
                for (uint32_t id : source.asObject()->enumerableSymbolKeys()) {
                    if (excluded.count(symbolPropertyKey(id))) continue;
                    initProperty(rest, Value::symbol(id), getElement(source, Value::symbol(id)));
                }
            }
            push(Value::object(rest));
            break;
        }

        case Opcode::OP_NEW_TARGET: {
            const VMCallFrame& frame = currentFrame();
            push(frame.newTarget ? Value::object(frame.newTarget) : Value::undefined());
            break;
        }

        case Opcode::OP_GET_CALLEE: {
            Function* callee = currentFrame().function;
            push(callee ? Value::object(callee) : Value::undefined());
            break;
        }

        case Opcode::OP_DEFINE_MEMBER: {
            // [target, key, fn] -> [target]. A class's prototype members go
            // on its prototype; statics and object literal members on the
            // target itself.
            namespace BC = Zepra::Bytecode;
            const uint8_t flags = readByte();
            Value fn = pop();
            Value key = pop();
            Value target = peek();
            if (!target.isObject()) {
                throw std::runtime_error("Invalid target for member definition");
            }
            Object* home = target.asObject();
            if (!(flags & BC::MEMBER_ON_TARGET) && home->isFunction()) {
                if (Object* proto = ensurePrototypeObject(static_cast<Function*>(home))) {
                    home = proto;
                }
            }
            if (fn.isObject() && fn.asObject()->isFunction()) {
                static_cast<Function*>(fn.asObject())->setHomeObject(home);
            }

            const std::string name = propertyKeyName(key);
            // A computed one: a written `static prototype` is an early error
            if (name == "prototype" && home == target.asObject() && home->isFunction() &&
                static_cast<Function*>(home)->isClassConstructor()) {
                throw JSError("TypeError", "Classes may not have a static property named 'prototype'");
            }
            PropertyAttribute attributes = PropertyAttribute::Configurable;
            if (flags & BC::MEMBER_ENUMERABLE) attributes = attributes | PropertyAttribute::Enumerable;
            PropertyDescriptor desc;
            if (flags & (BC::MEMBER_GETTER | BC::MEMBER_SETTER)) {
                // A getter and a setter of one name share the property
                auto existing = home->getOwnPropertyDescriptor(name);
                if (existing && existing->isAccessorDescriptor()) desc = *existing;
                desc.value = Value::undefined();
                if (flags & BC::MEMBER_GETTER) desc.getter = fn;
                else desc.setter = fn;
            } else {
                desc.value = fn;
                // A private method cannot be assigned to (PrivateSet)
                if (name.compare(0, 10, "@@private:") != 0) attributes = attributes | PropertyAttribute::Writable;
            }
            desc.attributes = attributes;
            home->defineProperty(name, desc);
            if (fn.isObject() && fn.asObject()->isFunction() && static_cast<Function*>(fn.asObject())->name().empty()) {
                nameMember(static_cast<Function*>(fn.asObject()), key, name, flags);
            }
            break;
        }

        case Opcode::OP_GET_SUPER_BASE: {
            // [method] -> super(...)'s parent class, or super.x's base
            const uint8_t mode = readByte();
            Value methodValue = pop();
            if (!methodValue.isObject() || !methodValue.asObject()->isFunction()) {
                throw std::runtime_error("'super' keyword unexpected here");
            }
            auto* method = static_cast<Function*>(methodValue.asObject());
            if (mode == Zepra::Bytecode::SUPER_CONSTRUCTOR) {
                Object* parent = method->prototype();
                push(parent ? Value::object(parent) : Value::null());
                break;
            }
            // A class constructor's home object is its prototype
            Object* home = method->homeObject();
            if (!home) home = ensurePrototypeObject(method);
            Object* base = home ? prototypeOf(home) : nullptr;   // (Function.prototype for a class's statics)
            push(base ? Value::object(base) : Value::null());
            break;
        }

        case Opcode::OP_SUPER_SET: {
            // super[key] = value; the work is out of line so dispatch()'s
            // frame, which every nested call repeats, stays small
            Value value = pop();
            Value key = pop();
            Value base = pop();
            Value thisValue = pop();
            if (!superSet(thisValue, base, key, value) && chunk_->isStrict()) throwRefusedWrite(thisValue, propertyKeyName(key));
            push(value);
            break;
        }

        case Opcode::OP_SUPER_GET: {
            // [this, base] -> [base.name], getters running on this
            const std::string& name = constantString(readShort());
            Value base = pop();
            Value thisValue = pop();
            push(getProperty(base, name, thisValue));
            break;
        }

        case Opcode::OP_OBJECT_SPREAD: {
            // [obj, source] -> [obj]: { ...source } copies its own enumerable
            // properties; null and undefined copy nothing
            Value source = pop();
            Value target = peek();
            if (source.isString()) {
                auto* str = static_cast<String*>(source.asObject());
                for (uint32_t i = 0; i < str->length(); i++) {
                    initProperty(target.asObject(), Value::number(i), str->charAt(i));
                }
            } else if (source.isObject() && source.asObject()->isAnyProxy()) {
                Ops::copyOwnProperties(target.asObject(), source, {});
            } else if (source.isObject()) {
                Object* from = source.asObject();
                for (const auto& name : from->keys()) {
                    Value key = Value::string(collectable(new String(name)));
                    initProperty(target.asObject(), key, getElement(source, key));
                }
                for (uint32_t id : from->enumerableSymbolKeys()) {
                    initProperty(target.asObject(), Value::symbol(id), getElement(source, Value::symbol(id)));
                }
            }
            break;
        }

        case Opcode::OP_SET_FIELD_INIT: {
            // [ctor, initializer] -> [ctor]
            Value initializer = pop();
            Value ctor = peek();
            if (ctor.isObject() && ctor.asObject()->isFunction() &&
                initializer.isObject() && initializer.asObject()->isFunction()) {
                auto* ctorFn = static_cast<Function*>(ctor.asObject());
                auto* initFn = static_cast<Function*>(initializer.asObject());
                ctorFn->setFieldInitializer(initFn);
                initFn->setHomeObject(ensurePrototypeObject(ctorFn));
            }
            break;
        }

        case Opcode::OP_INIT_FIELDS: {
            // [this, ctor] -> [result]: the class's field initializer runs on
            // the new object; a class without fields pushes undefined
            Value ctor = pop();
            Value thisValue = pop();
            Function* initializer = nullptr;
            if (ctor.isObject() && ctor.asObject()->isFunction()) {
                initializer = static_cast<Function*>(ctor.asObject())->fieldInitializer();
            }
            if (initializer) {
                invoke(initializer, thisValue, {});
            } else {
                push(Value::undefined());
            }
            break;
        }

        // Arithmetic increment/decrement
        case Opcode::OP_INCREMENT: {
            Value val = pop();
            if (val.isBigInt()) {
                push(Value::add(val, Value::bigint(collectable(new BigIntObject(int64_t(1))))));
                break;
            }
            if (!val.isNumber()) {
                throw std::runtime_error("Cannot increment non-number value");
            }
            push(Value::number(val.asNumber() + 1.0));
            break;
        }
        case Opcode::OP_DECREMENT: {
            Value val = pop();
            if (val.isBigInt()) {
                push(Value::subtract(val, Value::bigint(collectable(new BigIntObject(int64_t(1))))));
                break;
            }
            if (!val.isNumber()) {
                throw std::runtime_error("Cannot decrement non-number value");
            }
            push(Value::number(val.asNumber() - 1.0));
            break;
        }

        // Conditional jump (truthy)
        case Opcode::OP_JUMP_IF_TRUE: {
            uint32_t offset = readJumpOffset();
            if (peek().isTruthy()) {
                ip_ += offset;
            }
            break;
        }

        // Property existence: `key in object`
        case Opcode::OP_IN: {
            Value obj = pop();
            Value key = pop();
            if (!obj.isObject()) {
                throw std::runtime_error("Cannot use 'in' operator to search for '" +
                                         key.toString() + "' in " + describeForError(obj));
            }
            Object* target = obj.asObject();
            uint32_t index;
            bool found;
            if (toArrayIndex(key, index)) {
                found = target->has(index);
                if (!found && inheritsIndices(target)) found = prototypeOf(target)->has(std::to_string(index));
            } else {
                const std::string name = propertyKeyName(key);
                Value named;
                found = Ops::hasProperty(target, name) ||
                        ((target == globalObject_ || target == globalThis_) && namedGlobals_ && namedGlobals_(name, named));
            }
            push(Value::boolean(found));
            break;
        }

        // Property deletion: `delete obj.prop`
        case Opcode::OP_DELETE_PROPERTY: {
            const std::string& name = constantString(readShort());
            Value target = pop();
            const bool deleted = deleteProperty(target, Value::string(collectable(new String(name))));
            if (!deleted && chunk_->isStrict()) throwRefusedDelete(name);
            push(Value::boolean(deleted));
            break;
        }

        // Array initializer element
        case Opcode::OP_INIT_ELEMENT: {
            Value element = pop();
            Value arrayVal = peek(0);
            if (arrayVal.isObject()) {
                if (auto* arr = dynamic_cast<Array*>(arrayVal.asObject())) {
                    arr->push(element);
                }
            }
            break;
        }

        // for-of iterator creation
        case Opcode::OP_FOR_OF: {
            Value iterable = pop();
            if (iterable.isObject()) {
                Object* obj = iterable.asObject();
                if (auto* arr = dynamic_cast<Array*>(obj)) {
                    // Array: create a copy of values for iteration
                    std::vector<Value> elements;
                    elements.reserve(arr->length());
                    for (size_t i = 0; i < arr->length(); i++) {
                        elements.push_back(arr->get(i));
                    }
                    push(Value::object(collectable(new Array(elements))));
                } else {
                    // Generic iterable: collect own enumerable values
                    std::vector<std::string> keyNames = obj->keys();
                    std::vector<Value> values;
                    values.reserve(keyNames.size());
                    for (const auto& k : keyNames) {
                        values.push_back(obj->get(k));
                    }
                    push(Value::object(collectable(new Array(values))));
                }
            } else if (iterable.isString()) {
                // String: iterate code points
                std::string s = iterable.toString();
                std::vector<Value> chars;
                chars.reserve(s.size());
                for (size_t i = 0; i < s.size();) {
                    size_t bytes = std::min(utf8SequenceLength(static_cast<unsigned char>(s[i])), s.size() - i);
                    chars.push_back(Value::string(collectable(new String(s.substr(i, bytes)))));
                    i += bytes;
                }
                push(Value::object(collectable(new Array(chars))));
            } else {
                throw std::runtime_error("Value is not iterable");
            }
            break;
        }

        // Switch statement dispatch
        case Opcode::OP_SWITCH: {
            // OP_SWITCH is a marker; actual dispatch uses OP_CASE comparisons
            // The switch discriminant is already on the stack
            break;
        }
        case Opcode::OP_CASE: {
            // Compare TOS-1 (discriminant) with TOS (case value)
            // If equal, pop case value and jump; otherwise pop case value and continue
            uint32_t offset = readJumpOffset();
            Value caseValue = pop();
            Value discriminant = peek(0);
            if (discriminant.strictEquals(caseValue)) {
                pop(); // Pop discriminant — match found
                ip_ += offset;
            }
            break;
        }

        // Fast-path constant opcodes
        case Opcode::OP_ZERO:
            push(Value::number(0));
            break;

        case Opcode::OP_ONE:
            push(Value::number(1));
            break;

        // Short-circuit logical operators
        case Opcode::OP_AND: {
            uint32_t offset = readJumpOffset();
            Value lhs = peek(0);
            if (lhs.isFalsy()) {
                // LHS is falsy — short-circuit, skip RHS
                ip_ += offset;
            } else {
                // LHS is truthy — discard it, evaluate RHS
                pop();
            }
            break;
        }

        case Opcode::OP_OR: {
            uint32_t offset = readJumpOffset();
            Value lhs = peek(0);
            if (!lhs.isFalsy()) {
                // LHS is truthy — short-circuit, skip RHS
                ip_ += offset;
            } else {
                // LHS is falsy — discard it, evaluate RHS
                pop();
            }
            break;
        }

        case Opcode::OP_NULLISH: {
            uint32_t offset = readJumpOffset();
            Value lhs = peek(0);
            if (!lhs.isNull() && !lhs.isUndefined()) {
                // LHS is not nullish — short-circuit, skip RHS
                ip_ += offset;
            } else {
                // LHS is null/undefined — discard it, evaluate RHS
                pop();
            }
            break;
        }

        // Debug line tracking
        case Opcode::OP_LINE: {
            uint32_t line = readShort();
            currentLine_ = line;
            break;
        }

        // End of bytecode
        case Opcode::OP_END: {
            // Halt execution — sentinel opcode
            ip_ = chunk_->code().size();
            break;
        }

        default:
            throw std::runtime_error(
                "Unknown opcode: 0x" + 
                std::string(1, "0123456789ABCDEF"[static_cast<uint8_t>(op) >> 4]) +
                std::string(1, "0123456789ABCDEF"[static_cast<uint8_t>(op) & 0xF])
            );
            break;
    }
}

// Stack operations
void VM::push(Value value) {
    if (__builtin_expect(stack_.size() >= stack_.softLimit(), 0)) growStack();
    stack_.push_back(value);
}

// The stack reached its soft limit: allow twice as much (the memory is
// reserved; the pages come as they are written), up to the hard limit of
// ZEPRA_MAX_CALL_STACK_DEPTH * 256 values, where recursion ends
void VM::growStack() {
    if (!stack_.ensure(stack_.size() + 1)) throw std::runtime_error("Stack overflow");
}

// Called where a run ends. After a deep call chain the stack's pages above
// the values still in use go back to the system, and so do the frame
// array's; an ordinary run never grew the stack and returns at once.
void VM::releaseIdleStack() {
    if (__builtin_expect(!stack_.grown(), 1)) return;
    stack_.shrink();
    nativeFrames_.release(nativeDepth_ * sizeof(VMCallFrame), nativeFrames_.size());
}

Value VM::pop() {
    if (__builtin_expect(stack_.empty(), 0)) {
        return Value::undefined();
    }
    Value v = stack_.back();
    stack_.pop_back();
    return v;
}

Value VM::peek(size_t distance) const {
    if (__builtin_expect(distance >= stack_.size(), 0)) {
        return Value::undefined();
    }
    return stack_[stack_.size() - 1 - distance];
}

void VM::popN(size_t count) {
    while (count-- > 0 && !stack_.empty()) {
        stack_.pop_back();
    }
}

// Helper read methods — use direct vector access
uint8_t VM::readByte() {
    return chunk_->code()[ip_++];
}

uint32_t VM::readJumpOffset() {
    const auto& code = chunk_->code();
    uint32_t value = (static_cast<uint32_t>(code[ip_]) << 24) | (static_cast<uint32_t>(code[ip_ + 1]) << 16) |
                     (static_cast<uint32_t>(code[ip_ + 2]) << 8) | code[ip_ + 3];
    ip_ += 4;
    return value;
}

// A u16 operand, or a u32 one right after an OP_WIDE prefix
uint32_t VM::readShort() {
    const auto& code = chunk_->code();
    if (wideOperand_) {
        wideOperand_ = false;
        return readJumpOffset();
    }
    uint8_t high = code[ip_++];
    uint8_t low = code[ip_++];
    return (high << 8) | low;
}

Value VM::readConstant() {
    return chunk_->constant(readByte());
}

// Local variable access
Value VM::getLocal(size_t slot) {
    if (callDepth() > 0) {  // HYBRID
        size_t base = currentFrame().slotBase;
        return stack_[base + slot];
    }
    return slot < stack_.size() ? stack_[slot] : Value::undefined();
}

void VM::setLocal(size_t slot, Value value) {
    if (callDepth() > 0) {  // HYBRID
        size_t base = currentFrame().slotBase;
        if (base + slot < stack_.size()) {
            stack_[base + slot] = value;
        }
    } else if (slot < stack_.size()) {
        stack_[slot] = value;
    }
}

// Function calls
Value VM::call(Function* function, Value thisValue, const std::vector<Value>& args) {
    if (!function) {
        return Value::undefined();
    }
    // A host call from outside any script (timer, animation frame) starts a
    // fresh run, like execute(): a previous run's termination does not apply
    if (callDepth() == 0) terminationRequested_ = false;

    return executeCallback(function, thisValue, args);
}

Value VM::callTask(Function* function, Value thisValue, const std::vector<Value>& args) {
    if (!function) return Value::undefined();
    struct Clear {
        bool& flag;
        ~Clear() { flag = false; }
    } clear{safepointCall_};
    if (callDepth() == 0 && !currentVM_ && CellHeap::current().safepointsEnabled()) {
        // A task boundary, like a new script's
        RootTracer held([&](Tracer& tracer) {  // the caller may hold them in C++ only
            tracer.cell(function);
            tracer.value(thisValue);
            tracer.values(args);
        });
        keptDuringJob_.clear();
        auto paused = std::chrono::steady_clock::now();
        CellHeap::current().taskBoundary();
        if (resourceMonitor_) resourceMonitor_->excludeTime(std::chrono::steady_clock::now() - paused);
        safepointCall_ = true;
    }
    return call(function, thisValue, args);
}

// Runs fn to completion and returns its result, for builtins (array
// callbacks, accessors, the iterator protocol) and the host. Compiled
// functions run in a nested run(); an exception reaches the caller with the
// VM state restored.
// [[Call]] of a class constructor (ECMA-262 10.2.1 step 2): only `new`,
// super() and Reflect.construct run it, and they do not come this way
[[noreturn]] static void throwClassCall(const Function* fn) {
    throw JSError("TypeError", "Class constructor " + fn->name() + " cannot be invoked without 'new'");
}

Value VM::executeCallback(Function* fn, Value thisValue, const std::vector<Value>& args) {
    // Only the callTask that asked, never a callback of a builtin it reaches
    const bool safepoints = std::exchange(safepointCall_, false);
    if (!fn) {
        return Value::undefined();
    }
    // A native loop (an endless iterator's next(), say) may never get to
    // run()'s own check: a builtin runs no instructions, a short callback too
    // few. Not for the host's own call: its task may not have started the clock
    if (++nativeCalls_ % LIMIT_CHECK_INTERVAL == 0 && callDepth() > 0) [[unlikely]] checkExecutionLimit();

    std::vector<Value> callArgs = args;
    while (fn->isBound() && fn->boundTarget()) {
        std::vector<Value> combined = fn->boundArgs();
        combined.insert(combined.end(), callArgs.begin(), callArgs.end());
        callArgs = std::move(combined);
        thisValue = fn->boundThis();
        fn = fn->boundTarget();
    }
    // A builtin that ends up calling itself (through a getter or toString)
    // never reaches runCompiled's check
    if (Utils::nativeStackLow()) throw JSError("RangeError", "Maximum call stack size exceeded");
    if (isForeign(fn)) [[unlikely]] {
        return inRealmOf(fn, [&](VM& home) { return home.executeCallback(fn, thisValue, callArgs); });
    }
    if (fn->isBuiltin()) {
        FunctionCallInfo info(context_, thisValue, callArgs);
        return fn->builtinFunction()(info);
    }
    if (fn->isNative()) {
        return fn->nativeFunction()(context_, callArgs);
    }
    if (!fn->isCompiled()) {
        throw std::runtime_error("Function '" + fn->name() + "' has no compiled body");
    }
    if (fn->isClassConstructor()) [[unlikely]] throwClassCall(fn);
    if (fn->isAsync() && !fn->isGenerator()) {
        return startAsyncFunction(fn, thisValue, callArgs);
    }
    if (fn->isGenerator()) {
        return makeGenerator(fn, thisValue, callArgs);
    }

    return runCompiled(fn, thisValue, callArgs, nullptr, safepoints);
}

// Runs a compiled function to completion in a nested run(). As a
// constructor (it has a `newTarget`) a non-object result yields `this`, which
// super() into a built-in parent may have replaced.
Value VM::runCompiled(Function* fn, Value thisValue, const std::vector<Value>& callArgs, Object* newTarget,
                      bool safepoints) {
    // Each nested run (a getter, a callback from a builtin or the DOM) is a
    // C++ re-entry of the interpreter; unbounded JS recursion through them
    // would overflow the native stack. Throw a catchable RangeError instead.
    // The count alone assumes small frames: a sanitizer build's frames are
    // several times larger, so the native stack used is bounded too
    const auto here = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
    if (threadRuns_ == 0) nativeStackBase_ = here;
    const bool deepStack = nativeStackBase_ > here && nativeStackBase_ - here > kMaxNestedNativeStack;
    if (nestedRuns_ >= kMaxNestedRuns || deepStack) {
        throw std::runtime_error("Maximum call stack size exceeded");
    }
    struct NestedRun {
        size_t& n;
        explicit NestedRun(size_t& count) : n(count) { ++n; }
        ~NestedRun() { --n; }
    } nestedRun(nestedRuns_), threadRun(threadRuns_);
    VM* previousVM = currentVM_;
    currentVM_ = this;
    const Bytecode::BytecodeChunk* savedChunk = chunk_;
    const size_t savedIP = ip_;
    const size_t savedDepth = callDepth();
    const size_t savedStack = stack_.size();
    const size_t savedHandlers = exceptionHandlers_.size();
    // A task's own run (callTask): its instruction boundaries are safepoints
    const size_t savedSafepointDepth = safepointRunDepth_;
    if (safepoints && nestedRuns_ == 1) {
        safepointRunDepth_ = runDepth_ + 1;
        safepointDue_ = false;
    }
    struct RestoreSafepoint {
        VM& vm;
        size_t saved;
        bool own;
        ~RestoreSafepoint() {
            if (!own) return;
            vm.safepointRunDepth_ = saved;
            vm.safepointDue_ = false;
        }
    } restoreSafepoint{*this, savedSafepointDepth, safepoints && nestedRuns_ == 1};

    Value result;
    try {
        enterFrame(fn, thisValue, callArgs, newTarget, SIZE_MAX);
        run();
        if (callDepth() > savedDepth) {
            throw std::runtime_error("Script execution was terminated");
        }
        result = pop();
    } catch (...) {
        unwindTo(savedDepth, savedStack, savedHandlers);
        chunk_ = savedChunk;
        ip_ = savedIP;
        currentVM_ = previousVM;
        if (nestedRuns_ == 1) releaseIdleStack();
        throw;
    }
    chunk_ = savedChunk;
    ip_ = savedIP;
    currentVM_ = previousVM;
    if (nestedRuns_ == 1) releaseIdleStack();   // the outermost call from native code is over
    return result;
}

Value VM::construct(Function* constructor, const std::vector<Value>& args) {
    return construct(constructor, args, nullptr);
}

// The language's own constructors make an object of their kind when `this` is
// a fresh object inheriting from their prototype, which is how `new` calls
// them. For a derived class or another newTarget they are called the same way
// and the result gets its prototype afterwards. (DOM interfaces are not among
// them: they look at the prototype of `this` to find the custom element.)
static bool makesItsOwnObject(const Function* constructor) {
    if (!constructor->isBuiltin()) return false;
    static const std::unordered_set<std::string> names = {
        "Array", "ArrayBuffer", "AggregateError", "BigInt64Array", "BigUint64Array", "Boolean", "DataView", "Date",
        "Error", "EvalError", "FinalizationRegistry", "Float16Array", "Float32Array", "Float64Array", "Int16Array", "Int32Array",
        "Int8Array", "Map", "Number", "Object", "Promise", "RangeError", "ReferenceError", "RegExp", "Set",
        "SharedArrayBuffer", "String", "SuppressedError", "SyntaxError", "TypeError", "URIError", "Uint16Array", "Uint32Array",
        "Uint8Array", "Uint8ClampedArray", "WeakMap", "WeakRef", "WeakSet"};
    return names.count(constructor->name()) != 0;
}

// Reflect.construct(target, args, newTarget): the instance inherits from
// newTarget.prototype (custom-elements ES5 adapters construct HTMLElement
// this way, with the subclass as newTarget)
Value VM::construct(Function* constructor, const std::vector<Value>& args, Object* newTarget) {
    if (!constructor) {
        return Value::undefined();
    }
    std::vector<Value> callArgs = args;
    while (constructor->isBound() && constructor->boundTarget()) {
        std::vector<Value> combined = constructor->boundArgs();
        combined.insert(combined.end(), callArgs.begin(), callArgs.end());
        callArgs = std::move(combined);
        if (newTarget == constructor) newTarget = constructor->boundTarget();
        constructor = constructor->boundTarget();
    }
    if (!constructor->isConstructor()) {
        throw std::runtime_error(constructor->name() + " is not a constructor");
    }
    if (isForeign(constructor)) [[unlikely]] {
        return inRealmOf(constructor, [&](VM& home) { return home.construct(constructor, callArgs, newTarget); });
    }
    if (constructor->isCallableProxy()) {
        return Proxy::from(constructor)->constructThrough(callArgs, newTarget ? newTarget : constructor);
    }

    auto* instance = new Object();
    Object* proto = nullptr;
    if (newTarget && newTarget != constructor) {
        Value p = getProperty(Value::object(newTarget), "prototype");
        if (p.isObject()) proto = p.asObject();
    }
    if (!proto) proto = ensurePrototypeObject(constructor);
    instance->setPrototype(proto ? proto : intrinsic(Intrinsic::Object));

    if (constructor->isCompiled() && !constructor->isBuiltin() && !constructor->isNative()) {
        return runCompiled(constructor, Value::object(instance), callArgs, newTarget ? newTarget : constructor);
    }
    Object* own = proto && makesItsOwnObject(constructor) ? ensurePrototypeObject(constructor) : nullptr;
    if (own) instance->setPrototype(own);
    Value result = executeCallback(constructor, Value::object(instance), callArgs);
    if (!result.isObject()) result = Value::object(instance);
    // Made here for another newTarget (a native constructor never saw it)
    if (newTarget && newTarget != constructor && proto && (own || constructor->isNative())) {
        result.asObject()->setPrototype(proto);
    }
    return result;
}

// Calls fn from the interpreter loop: native and builtin functions run now
// and push their result; a compiled function gets a frame, and the loop
// continues in its bytecode.
void VM::invoke(Function* fn, Value thisValue, std::vector<Value> args) {
    while (fn->isBound() && fn->boundTarget()) {
        std::vector<Value> combined = fn->boundArgs();
        combined.insert(combined.end(), args.begin(), args.end());
        args = std::move(combined);
        thisValue = fn->boundThis();
        fn = fn->boundTarget();
    }
    if (isForeign(fn)) [[unlikely]] {
        if (Utils::nativeStackLow()) throw JSError("RangeError", "Maximum call stack size exceeded");
        push(inRealmOf(fn, [&](VM& home) { return home.executeCallback(fn, thisValue, args); }));
        return;
    }
    if (fn->isBuiltin()) {
        FunctionCallInfo info(context_, thisValue, args);
        push(fn->builtinFunction()(info));
        return;
    }
    if (fn->isNative()) {
        push(fn->nativeFunction()(context_, args));
        return;
    }
    if (!fn->isCompiled()) {
        throw std::runtime_error("Function '" + fn->name() + "' has no compiled body");
    }
    if (fn->isClassConstructor()) [[unlikely]] throwClassCall(fn);
    if (fn->isAsync() && !fn->isGenerator()) {
        push(startAsyncFunction(fn, thisValue, args));
        return;
    }
    if (fn->isGenerator()) {
        push(makeGenerator(fn, thisValue, args));
        return;
    }
    jitProfiler_.recordCall(reinterpret_cast<uintptr_t>(fn));
    enterFrame(fn, thisValue, args, nullptr, ip_);
}

void VM::constructValue(const Value& callee, std::vector<Value> args) {
    if (!callee.isObject() || !callee.asObject()->isFunction()) {
        throw std::runtime_error(describeForError(callee) + " is not a constructor");
    }
    auto* ctor = static_cast<Function*>(callee.asObject());
    while (ctor->isBound() && ctor->boundTarget()) {
        std::vector<Value> combined = ctor->boundArgs();
        combined.insert(combined.end(), args.begin(), args.end());
        args = std::move(combined);
        ctor = ctor->boundTarget();
    }
    if (!ctor->isConstructor()) {
        throw std::runtime_error((ctor->name().empty() ? "function" : ctor->name()) +
                                 " is not a constructor");
    }
    if (isForeign(ctor)) [[unlikely]] {
        if (Utils::nativeStackLow()) throw JSError("RangeError", "Maximum call stack size exceeded");
        push(inRealmOf(ctor, [&](VM& home) { return home.construct(ctor, args, nullptr); }));
        return;
    }
    if (ctor->isCallableProxy()) {
        push(Proxy::from(ctor)->constructThrough(args, ctor));
        return;
    }

    auto* instance = new Object();
    Object* proto = ensurePrototypeObject(ctor);
    instance->setPrototype(proto ? proto : intrinsic(Intrinsic::Object));

    if (ctor->isBuiltin()) {
        FunctionCallInfo info(context_, Value::object(instance), args);
        Value result = ctor->builtinFunction()(info);
        push(result.isObject() ? result : Value::object(instance));
        return;
    }
    if (ctor->isNative()) {
        Value result = ctor->nativeFunction()(context_, args);
        push(result.isObject() ? result : Value::object(instance));
        return;
    }
    if (!ctor->isCompiled()) {
        throw std::runtime_error("Function '" + ctor->name() + "' has no compiled body");
    }
    enterFrame(ctor, Value::object(instance), args, ctor, ip_);
}

// super(...) in a class constructor: runs the parent constructor on the
// object being built.
void VM::superConstruct(const Value& superclass, const Value& thisValue, std::vector<Value> args) {
    if (!superclass.isObject() || !superclass.asObject()->isFunction()) {
        throw std::runtime_error("Super constructor " + describeForError(superclass) +
                                 " is not a constructor");
    }
    auto* parent = static_cast<Function*>(superclass.asObject());
    while (parent->isBound() && parent->boundTarget()) {
        std::vector<Value> combined = parent->boundArgs();
        combined.insert(combined.end(), args.begin(), args.end());
        args = std::move(combined);
        parent = parent->boundTarget();
    }
    // class C extends null { constructor() { super(); } }: the parent is
    // Function.prototype, which constructs nothing (ECMA-262 13.3.7.1 step 4)
    if (!parent->isConstructor()) {
        throw JSError("TypeError", "Super constructor " + describeForError(superclass) + " is not a constructor");
    }
    if (isForeign(parent)) [[unlikely]] {
        if (Utils::nativeStackLow()) throw JSError("RangeError", "Maximum call stack size exceeded");
        Object* const newTarget = newTargetOf(thisValue, parent);
        const bool native = parent->isNative() && !parent->isCallableProxy();
        const Value result = inRealmOf(parent, [&](VM& home) {
            if (parent->isCallableProxy()) return Proxy::from(parent)->constructThrough(args, newTarget);
            if (native) return home.superConstructNative(parent, thisValue, args);
            return home.runCompiled(parent, thisValue, args, newTarget);
        });
        if (result.isObject() && thisValue.isObject() && result.asObject() != thisValue.asObject()) {
            if (native) result.asObject()->setPrototype(thisValue.asObject()->prototype());
            rebindConstructedThis(thisValue.asObject(), result.asObject());
        }
        push(result);
        return;
    }
    if (parent->isBuiltin() || parent->isNative()) {
        if (parent->isCallableProxy()) {
            // Made for the derived class; what a trap returns is used as it is
            Value result = Proxy::from(parent)->constructThrough(args, newTargetOf(thisValue, parent));
            if (thisValue.isObject()) rebindConstructedThis(thisValue.asObject(), result.asObject());
            push(result);
            return;
        }
        const Value result = superConstructNative(parent, thisValue, args);
        // A built-in parent (Error, Array, Map...) makes its own object:
        // that object becomes this, with the derived class's prototype
        if (result.isObject() && thisValue.isObject() && result.asObject() != thisValue.asObject()) {
            result.asObject()->setPrototype(thisValue.asObject()->prototype());
            rebindConstructedThis(thisValue.asObject(), result.asObject());
        }
        push(result);
        return;
    }
    if (!parent->isCompiled()) {
        throw std::runtime_error("Function '" + parent->name() + "' has no compiled body");
    }
    enterFrame(parent, thisValue, args, newTargetOf(thisValue, parent), ip_);
}

// The built-in or native parent constructor called for super(...)
Value VM::superConstructNative(Function* parent, const Value& thisValue, const std::vector<Value>& args) {
    if (!parent->isBuiltin()) return parent->nativeFunction()(context_, args);
    Value self = thisValue;
    if (makesItsOwnObject(parent) && thisValue.isObject()) {
        auto* fresh = new Object();
        fresh->setPrototype(ensurePrototypeObject(parent));
        self = Value::object(fresh);
    }
    FunctionCallInfo info(context_, self, args);
    const Value result = parent->builtinFunction()(info);
    return result.isObject() ? result : self;
}

// The new.target of the constructors building `thisValue`: super(...) hands on
// that of its caller, which may be an arrow function inside the constructor
Object* VM::newTargetOf(const Value& thisValue, Function* fallback) {
    if (Object* running = currentFrame().newTarget) return running;
    auto builds = [&](const VMCallFrame& frame) {
        return frame.newTarget && thisValue.isObject() && frame.thisValue.isObject() &&
               frame.thisValue.asObject() == thisValue.asObject();
    };
    for (size_t i = heapDepth_; i-- > 0;) if (builds(heapStack_[i])) return heapStack_[i].newTarget;
    for (size_t i = nativeDepth_; i-- > 0;) if (builds(nativeStack_[i])) return nativeStack_[i].newTarget;
    return fallback;
}

// The constructor frames building `from` (one per class in a derived chain)
// now build `to`: their `this` slot, which arrows inside see through
// upvalues, and the value `new` returns
void VM::rebindConstructedThis(Object* from, Object* to) {
    auto rebind = [&](VMCallFrame& frame) {
        if (!frame.isConstruct() || !frame.thisValue.isObject() || frame.thisValue.asObject() != from) {
            return;
        }
        frame.thisValue = Value::object(to);
        if (frame.slotBase < stack_.size()) stack_[frame.slotBase] = Value::object(to);
    };
    for (size_t i = 0; i < heapDepth_; i++) rebind(heapStack_[i]);
    for (size_t i = 0; i < nativeDepth_; i++) rebind(nativeStack_[i]);
}

void VM::enterFrame(Function* fn, Value thisValue, const std::vector<Value>& args,
                    Object* newTarget, size_t returnAddress) {
    Bytecode::compileLazy(fn);   // its first call: before the frame, in case it throws
    VMCallFrame frame;
    frame.function = fn;
    frame.returnAddress = returnAddress;
    frame.slotBase = stack_.size();
    frame.thisValue = thisValue;
    frame.newTarget = newTarget;
    frame.savedChunk = chunk_;
    pushCallFrame(frame);

    push(thisValue);  // Slot 0
    pushArguments(fn, args);
    // A sloppy function with a simple parameter list: its arguments object
    // and its parameters change together while this call runs (10.4.4)
    if (const Function::FrameLayout* layout = fn->frameLayout();
        layout && layout->mapsArguments && !args.empty() && layout->parameterSlots > 0) {
        VMCallFrame& entered = currentFrame();
        const Value arguments = stack_[entered.slotBase + 1 + layout->parameterSlots];
        if (Ops::isObject(arguments) && arguments.asObject()->isArguments()) {
            entered.serial = ++frameSerial_;
            static_cast<Array*>(arguments.asObject())->mapArguments(
                entered.serial, std::min<size_t>(args.size(), layout->parameterSlots));
        }
    }
    chunk_ = fn->bytecodeChunk();
    ip_ = 0;
}

Value* VM::mappedParameter(const Array* arguments, size_t index) {
    const uint64_t serial = arguments->mappedArgumentFrame(index);
    if (!serial) return nullptr;
    const auto slotOf = [&](const VMCallFrame& frame) -> Value* {
        const size_t slot = frame.slotBase + 1 + index;
        return slot < stack_.size() ? &stack_[slot] : nullptr;
    };
    for (size_t i = heapDepth_; i-- > 0;) if (heapStack_[i].serial == serial) return slotOf(heapStack_[i]);
    for (size_t i = nativeDepth_; i-- > 0;) if (nativeStack_[i].serial == serial) return slotOf(nativeStack_[i]);
    return nullptr;   // the call is over
}

void Array::writeMappedParameter(size_t index, const Value& value) const {
    VM* vm = VM::current();
    if (!vm) return;
    if (Value* parameter = vm->mappedParameter(this, index)) *parameter = value;
}

// Lays the arguments out in the callee's parameter slots: missing ones are
// undefined, extras are dropped (they stay reachable through `arguments`),
// and a rest parameter gets an array of the remainder.
void VM::pushArguments(Function* fn, const std::vector<Value>& args) {
    const Function::FrameLayout* layout = fn->frameLayout();
    if (!layout) {
        for (const auto& arg : args) push(arg);
        return;
    }
    const size_t fixed = layout->parameterSlots - (layout->hasRest ? 1 : 0);
    for (size_t i = 0; i < fixed; i++) {
        push(i < args.size() ? args[i] : Value::undefined());
    }
    if (layout->hasRest) {
        std::vector<Value> rest;
        if (args.size() > fixed) rest.assign(args.begin() + static_cast<std::ptrdiff_t>(fixed), args.end());
        push(Value::object(collectable(new Array(std::move(rest)))));
    }
    if (layout->hasArgumentsSlot) {
        Array* arguments = nullptr;
        if (layout->usesArguments) {
            arguments = layout->mapsArguments ? collectable<Array>(new MappedArguments(args)) : collectable(new Array(args));
        }
        if (arguments) arguments->markArguments();
        push(arguments ? Value::object(arguments) : Value::undefined());
        // Sloppy code: arguments.callee is the function (ECMA-262 10.4.4.7).
        // The object is on the stack by now, the function in its frame.
        if (arguments && layout->sloppyArguments) {
            Builtins::defineHidden(arguments, "callee", Value::object(fn));
        }
    }
}

// Removes the top `count` values, returned in stack order.
std::vector<Value> VM::takeArguments(size_t count) {
    count = std::min(count, stack_.size());
    std::vector<Value> args(stack_.end() - static_cast<std::ptrdiff_t>(count), stack_.end());
    stack_.erase(stack_.end() - static_cast<std::ptrdiff_t>(count), stack_.end());
    return args;
}

std::vector<Value> VM::arrayElements(const Value& array) {
    if (array.isObject()) {
        if (auto* arr = dynamic_cast<Array*>(array.asObject())) {
            return arr->elements();
        }
    }
    return {};
}

// The callee of the call being run as its source text when the compiler
// recorded it ("e.define"), else a description of the value
std::string VM::describeCallee(const Value& callee) const {
    if (chunk_) {
        if (const std::string* name = chunk_->calleeNameAt(instructionStart_)) return *name;
    }
    return describeForError(callee);
}

Function* VM::functionOrThrow(const Value& callee, const std::string& what) {
    if (callee.isObject() && callee.asObject()->isFunction()) {
        return static_cast<Function*>(callee.asObject());
    }
    throw std::runtime_error(what + " is not a function");
}

// %GeneratorPrototype%: where next/return/throw live. It inherits from
// %IteratorPrototype%, and through it from Object.prototype
Object* VM::defaultGeneratorPrototype(bool isAsync) {
    if (isAsync) return intrinsic(Intrinsic::AsyncGenerator);
    // %GeneratorFunction.prototype%.prototype, which the global object sets
    // and a script cannot assign
    const Value value = intrinsic(Intrinsic::GeneratorFunction)->get("prototype");
    // One per thread: each thread collects its own cells. Never destroyed
    static thread_local GCRoot<Object>* fallback = nullptr;
    if (!value.isObject() && !fallback) {
        NoRealm shared;
        fallback = new GCRoot<Object>(Builtins::GeneratorBuiltin::createGeneratorPrototype());
    }
    Object* proto = value.isObject() ? value.asObject() : fallback->get();
    if (!proto->prototype() && proto != intrinsic(Intrinsic::Object)) proto->setPrototype(intrinsic(Intrinsic::Iterator));
    return proto;
}

// A generator object inherits from its function's current `prototype`
// (so `g() instanceof g`), or %GeneratorPrototype% when that is not an
// object (ECMA-262 OrdinaryCreateFromConstructor in EvaluateBody)
Value VM::makeGenerator(Function* fn, Value thisValue, const std::vector<Value>& args) {
    Bytecode::compileLazy(fn);
    Object* generator;
    GeneratorFrame* frame;
    if (fn->isAsync()) {
        auto* object = collectable(new Builtins::AsyncGeneratorObject(fn, thisValue, args));
        frame = &object->frame;
        generator = object;
    } else {
        auto* object = collectable(new Builtins::GeneratorObject(fn, thisValue, args));
        frame = &object->frame;
        generator = object;
    }
    // Default values and patterns run now, and what they throw reaches the caller
    const Function::FrameLayout* layout = fn->frameLayout();
    if (layout && layout->yieldsAfterParameters) resumeGenerator(frame, Value::undefined(), args);
    ensurePrototypeObject(fn);
    Value proto = fn->get("prototype");
    generator->setPrototype(proto.isObject() ? proto.asObject() : defaultGeneratorPrototype(fn->isAsync()));
    return Value::object(generator);
}

// =============================================================================
// Properties
// =============================================================================

const std::string& VM::constantString(size_t index) const {
    static const std::string empty;
    Value value = chunk_->constant(index);
    return value.isString() ? static_cast<String*>(value.asObject())->value() : empty;
}

Object* VM::primitivePrototype(const Value& value) {
    if (value.isString()) return intrinsic(Intrinsic::String);
    if (value.isNumber()) return intrinsic(Intrinsic::Number);
    if (value.isBoolean()) return intrinsic(Intrinsic::Boolean);
    if (value.isSymbol()) return intrinsic(Intrinsic::Symbol);
    if (value.isBigInt()) return intrinsic(Intrinsic::BigInt);
    return nullptr;
}

Object* VM::intrinsic(Intrinsic kind) {
    Object*& slot = intrinsics_[static_cast<size_t>(kind)];
    if (slot) return slot;

    // Its functions are this realm's, whoever asks first
    struct Current {
        VM* const previous = currentVM_;
        ~Current() { currentVM_ = previous; }
    } current;
    currentVM_ = this;
    switch (kind) {
        case Intrinsic::Object:
            slot = Builtins::ObjectBuiltin::createObjectPrototype(nullptr);
            slot->makeOwnPropertiesNonEnumerable();  // built-in members (§18)
            return slot;
        case Intrinsic::Function:
            slot = createFunctionPrototype();
            slot->makeOwnPropertiesNonEnumerable();
            return slot;
        case Intrinsic::Array:
            slot = Builtins::ArrayBuiltin::createArrayPrototype(nullptr);
            break;
        case Intrinsic::String:
            slot = Builtins::StringBuiltin::createStringPrototype(nullptr);
            break;
        case Intrinsic::Number:
            slot = Builtins::NumberBuiltin::createNumberPrototype();
            break;
        case Intrinsic::Boolean:
            slot = Builtins::BooleanBuiltin::createBooleanPrototype();
            break;
        case Intrinsic::Symbol:
            slot = Builtins::SymbolBuiltin::createSymbolPrototype();
            break;
        case Intrinsic::Error:
            slot = Builtins::ErrorBuiltin::createErrorPrototype();
            break;
        case Intrinsic::Iterator:
            slot = Builtins::IteratorBuiltin::createIteratorPrototype();
            break;
        case Intrinsic::BigInt:
            slot = Builtins::BigIntBuiltin::createBigIntPrototype();
            break;
        case Intrinsic::Promise:
            slot = Builtins::PromiseBuiltin::createPromisePrototype();
            break;
        case Intrinsic::AsyncIterator:
            slot = Builtins::GeneratorBuiltin::createAsyncIteratorPrototype();
            break;
        case Intrinsic::AsyncGenerator:
            slot = Builtins::GeneratorBuiltin::createAsyncGeneratorPrototype();
            slot->setPrototype(intrinsic(Intrinsic::AsyncIterator));
            slot->makeOwnPropertiesNonEnumerable();
            return slot;
        case Intrinsic::AsyncFunction:
        case Intrinsic::GeneratorFunction:
        case Intrinsic::AsyncGeneratorFunction:   // GlobalObject adds the constructors
            slot = new Object();
            slot->setPrototype(intrinsic(Intrinsic::Function));
            Builtins::defineHiddenReadOnly(slot, symbolPropertyKey(WellKnownSymbols::ToStringTag),
                Value::string(new String(kind == Intrinsic::AsyncFunction ? "AsyncFunction"
                    : kind == Intrinsic::GeneratorFunction ? "GeneratorFunction" : "AsyncGeneratorFunction")));
            return slot;
        case Intrinsic::Count:
            return nullptr;
    }
    // Everything but Object.prototype itself inherits from it
    slot->setPrototype(intrinsic(Intrinsic::Object));
    slot->makeOwnPropertiesNonEnumerable();  // built-in members (§18)
    return slot;
}

Object* VM::prototypeOf(Object* object) {
    if (!object) return nullptr;
    if (object->isAnyProxy()) {
        if (Proxy* proxy = Proxy::from(object)) return proxy->getPrototype();
    }
    if (object->prototype()) return object->prototype();
    if (object->hasNullPrototype()) return nullptr;
    // Arrays and functions inherit from their realm's built-in prototype without storing a link
    // (an arguments object is kept as an array and inherits from Object.prototype)
    if (object->isArray()) return homeOf(object).intrinsic(object->isArguments() ? Intrinsic::Object : Intrinsic::Array);
    if (object->isFunction()) return functionPrototypeOf(static_cast<const Function*>(object));
    return nullptr;
}

// A function inherits from its own realm's Function.prototype
Object* VM::functionPrototypeOf(const Function* fn) {
    VM* home = isForeign(fn) ? ofRealm(fn->realm()) : this;
    return (home ? home : this)->intrinsic(Intrinsic::Function);
}

// OrdinaryHasInstance (ECMA-262 7.3.21)
bool VM::isInstance(const Value& instance, Function* constructor) {
    while (constructor->isBound() && constructor->boundTarget()) constructor = constructor->boundTarget();
    // A primitive is answered before the prototype is read (`"x" instanceof f`
    // is false even when f has no prototype object)
    if (!instance.isObject()) return false;
    Object* prototype = ensurePrototypeObject(constructor);
    if (!prototype) {
        Value name = constructor->get("name");
        std::string label = name.isString() && !name.toString().empty() ? name.toString() : "anonymous";
        throw std::runtime_error("Function has non-object prototype in instanceof check (" + label + ")");
    }
    for (Object* obj = prototypeOf(instance.asObject()); obj; obj = prototypeOf(obj)) {
        if (obj == prototype) return true;
    }
    return false;
}

Object* VM::createFunctionPrototype() {
    // %Function.prototype% is itself a function: it takes any arguments and
    // returns undefined, its name is "" and its length 0 (ECMA-262 20.2.3).
    // Scripts use it as their do-nothing function.
    auto* proto = new Function("", [](const FunctionCallInfo&) { return Value::undefined(); }, 0);
    proto->setMethod();   // not a constructor
    proto->setPrototype(intrinsic(Intrinsic::Object));
    ordinaryHasInstance_ = new Function("[Symbol.hasInstance]", [](const FunctionCallInfo& info) {
        const Value self = info.thisValue();
        return Value::boolean(Ops::isCallable(self) &&
                              runningVM().isInstance(info.argument(0), static_cast<Function*>(self.asObject())));
    }, 1);
    ordinaryHasInstance_->setMethod();
    PropertyDescriptor hasInstance;
    hasInstance.value = Value::object(ordinaryHasInstance_);
    hasInstance.attributes = PropertyAttribute::None;
    proto->defineProperty(symbolPropertyKey(WellKnownSymbols::HasInstance), hasInstance);
    populateFunctionPrototype(proto);
    return proto;
}

std::vector<VM::SourcePosition> VM::callStack(size_t maxFrames) const {
    std::vector<SourcePosition> frames;
    // The innermost frame runs at (chunk_, ip_); each frame remembers where
    // its caller was, so walking outwards hands every frame its position
    const Bytecode::BytecodeChunk* chunk = chunk_;
    size_t ip = ip_;
    auto visit = [&](const VMCallFrame& frame) {
        if (frames.size() >= maxFrames) return;
        SourcePosition pos;
        if (frame.function) pos.function = frame.function->name().empty() ? "<anonymous>" : frame.function->name();
        if (chunk) {
            pos.file = chunk->sourceName();
            pos.line = chunk->lineAt(ip > 0 ? ip - 1 : 0);   // the instruction before the return point
        }
        frames.push_back(std::move(pos));
        chunk = frame.savedChunk;
        ip = frame.callerIP;
    };
    for (size_t i = heapDepth_; i-- > 0;) visit(heapStack_[i]);
    for (size_t i = nativeDepth_; i-- > 0;) visit(nativeStack_[i]);
    return frames;
}

// ZEPRA_JS_STACKS=1: where a run was when the execution limits stopped it
void VM::reportLimitStack() const {
    static const bool enabled = std::getenv("ZEPRA_JS_STACKS") != nullptr;
    if (enabled) std::fprintf(stderr, "[JS limit] stopped at:\n%s\n", captureStackTrace().c_str());
}

Value VM::callerOf(const Function* fn) const {
    auto functionAt = [this](size_t i) {
        return i < nativeDepth_ ? nativeStack_[i].function : heapStack_[i - nativeDepth_].function;
    };
    for (size_t i = callDepth(); i-- > 0;) {
        if (functionAt(i) != fn) continue;
        Function* caller = i > 0 ? functionAt(i - 1) : nullptr;
        return caller && isPlainSloppyFunction(caller) ? Value::object(caller) : Value::null();
    }
    return Value::null();
}

std::string VM::captureStackTrace() const {
    std::string trace;
    for (const SourcePosition& pos : callStack()) {
        trace += "    at " + (pos.function.empty() ? std::string("<global>") : pos.function) + " (";
        trace += pos.file.empty() ? std::string("<script>") : pos.file;
        if (pos.line) trace += ":" + std::to_string(pos.line);
        trace += ")\n";
    }
    return trace;
}

// A function's `prototype` object, created on first use: most functions are
// never constructors, so building one per closure would waste an object.
Object* VM::ensurePrototypeObject(Function* fn) {
    if (isForeign(fn)) [[unlikely]] {
        if (VM* home = ofRealm(fn->realm())) return home->ensurePrototypeObject(fn);
    }
    if (!fn->isCompiled()) {
        // Built-in constructors bring their own prototype
        Value existing = fn->get("prototype");
        return existing.isObject() ? existing.asObject() : nullptr;
    }
    if (fn->getOwnPropertyDescriptor("prototype")) {
        Value existing = fn->get("prototype");
        return existing.isObject() ? existing.asObject() : nullptr;
    }
    if (fn->isGenerator()) {
        // A generator function's prototype inherits from %GeneratorPrototype%
        // and has no constructor (ECMA-262 15.5.3 InstantiateGeneratorFunctionObject)
        Object* proto = collectable(new Object());
        proto->setPrototype(defaultGeneratorPrototype(fn->isAsync()));
        PropertyDescriptor protoDesc;
        protoDesc.value = Value::object(proto);
        protoDesc.attributes = PropertyAttribute::Writable;
        fn->defineProperty("prototype", protoDesc);
        return proto;
    }
    if (!fn->isCompiled() || !fn->isConstructor()) return nullptr;
    // Kept by its function, which a script made (a builtin's is made with it)
    Object* proto = collectable(new Object());
    proto->setPrototype(intrinsic(Intrinsic::Object));
    // prototype.constructor and the function's own prototype are not
    // enumerable (ECMA-262 MakeConstructor / MakeClassConstructor)
    PropertyDescriptor ctorDesc;
    ctorDesc.value = Value::object(fn);
    ctorDesc.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable;
    proto->defineProperty("constructor", ctorDesc);
    PropertyDescriptor protoDesc;
    protoDesc.value = Value::object(proto);
    // (a class's is read-only: 15.7.14 step 14.d)
    protoDesc.attributes = fn->isClassConstructor() ? PropertyAttribute::None : PropertyAttribute::Writable;
    fn->defineProperty("prototype", protoDesc);
    return proto;
}

void Object::storeLazyNameAndLength() const {
    if (arguments_ && !nameAndLengthStored_) {
        const std::string iteratorKey = symbolPropertyKey(WellKnownSymbols::Iterator);
        const auto own = describeOwnProperty(iteratorKey);
        nameAndLengthStored_ = true;
        auto* self = const_cast<Object*>(this);
        if (!own || self->properties_.find(iteratorKey)) return;
        self->properties_.add(iteratorKey, static_cast<uint8_t>(own->attributes), own->value);
        self->gcWrite(own->value);
        return;
    }
    if (!isFunction() || nameAndLengthStored_ || callableProxy_) return;
    nameAndLengthStored_ = true;
    auto* fn = static_cast<Function*>(const_cast<Object*>(this));
    PropertyTable& table = fn->properties_;
    constexpr auto attributes = static_cast<uint8_t>(PropertyAttribute::Configurable);
    if (!table.find("length")) table.add("length", attributes, Value::number(static_cast<double>(fn->arity())));
    if (!table.find("name")) {
        const Value name = Value::string(new String(functionName(fn)));
        table.add("name", attributes, name);
        fn->gcWrite(name);
    }
}

void Object::storeLazyPrototype() const {
    if (!isFunction()) return;
    auto* fn = static_cast<Function*>(const_cast<Object*>(this));
    if (fn->isCompiled()) runningVM().ensurePrototypeObject(fn);
}

// obj.name: getters run with obj as `this`, primitives read through their
// prototype, and reading from null or undefined is a TypeError.
// Class private names (#x) are stored under "@@private:<class>:x"
// (see Parser::privateKey); reading one an object lacks is a TypeError
static bool isPrivateKey(const std::string& name) {
    return name.size() > 10 && name[0] == '@' && name.compare(0, 10, "@@private:") == 0;
}

[[noreturn]] static void throwPrivateBrandError(const std::string& name) {
    size_t colon = name.find(':', 10);
    throw std::runtime_error("Cannot read private member #" + name.substr(colon + 1) +
                             " from an object whose class did not declare it");
}

// What every function has of its own, stored or not
static bool isFunctionPart(const std::string& name) {
    return name == "name" || name == "length" || name == "prototype";
}

Value VM::getProperty(const Value& target, const std::string& name) {
    return getProperty(target, name, target);
}

Value VM::getProperty(const Value& target, const std::string& name, const Value& receiver) {
    if (target.isBigInt()) {
        // A primitive: its methods come from BigInt.prototype
        Value value;
        return readProperty(intrinsic(Intrinsic::BigInt), receiver, name, value) ? value : Value::undefined();
    }
    if (target.isObject()) {
        Object* obj = target.asObject();
        if (obj->isAnyProxy()) return Proxy::getThrough(obj, name, receiver);
        if (obj->isArray() && name == "length") {
            return Value::number(static_cast<double>(obj->length()));
        }

        // A function's own parts that are not stored yet, before those of a
        // class it extends
        if (obj->isFunction() && isFunctionPart(name) && !obj->hasOwnProperty(name)) {
            auto* fn = static_cast<Function*>(obj);
            if (name == "prototype") {
                if (Object* proto = ensurePrototypeObject(fn)) return Value::object(proto);
            } else if (!fn->ownsStoredNameAndLength()) {
                if (name == "length") return Value::number(static_cast<double>(fn->arity()));
                return Value::string(collectable(new String(functionName(fn))));
            }
        }

        // Own properties and the object's prototype chain
        Value value;
        if (readProperty(obj, receiver, name, value)) return value;

        // Not stored: the prototype arrays and functions end up with
        // An object whose chain passes through an array or function
        // (Object.create([]): selector-set, used by GitHub, keeps its index
        // list that way) inherits from it what the array itself has: its
        // length and, past the end of the stored links, its built-in prototype
        if (name == "length") {
            for (Object* p = obj->prototype(); p && p->objectType() != ObjectType::Proxy; p = p->prototype()) {
                if (p->isArray()) return Value::number(static_cast<double>(p->length()));
            }
        }
        Object* builtin = unstoredPrototype(obj);
        if (builtin && readProperty(builtin, receiver, name, value)) return value;
        if (isPrivateKey(name)) throwPrivateBrandError(name);
        if (obj->isArguments()) {
            // Its own Symbol.iterator, which is not stored for each call
            const auto own = obj->describeOwnProperty(name);
            return own ? own->value : Value::undefined();
        }
        if (obj == globalObject_ && namedGlobals_ && namedGlobals_(name, value)) return value;
        if (obj->namedProperty(name, value)) return value;
        return Value::undefined();
    }

    if (target.isString()) {
        auto* str = static_cast<String*>(target.asObject());
        if (name == "length") {
            return Value::number(static_cast<double>(str->length()));
        }
        uint32_t index;
        if (!name.empty() && name[0] >= '0' && name[0] <= '9' &&
            toArrayIndex(Value::string(collectable(new String(name))), index)) {
            return index < str->length() ? str->charAt(index) : Value::undefined();
        }
    }

    if (target.isNull() || target.isUndefined()) {
        throw std::runtime_error("Cannot read properties of " + describeForError(target) +
                                 " (reading '" + name + "')");
    }
    if (isPrivateKey(name)) throwPrivateBrandError(name);
    Object* proto = primitivePrototype(target);
    Value value;
    return proto && readProperty(proto, target, name, value) ? value : Value::undefined();
}

// The built-in prototype that goes on where the stored links of `object` end:
// arrays and functions store no link to theirs. Null when they end otherwise.
Object* VM::unstoredPrototype(Object* object) {
    Object* end = object;
    while (Object* next = end->prototype()) {
        if (next->objectType() == ObjectType::Proxy) break;
        end = next;
    }
    if (end->hasNullPrototype()) return nullptr;
    if (end->isArray()) return homeOf(end).intrinsic(end->isArguments() ? Intrinsic::Object : Intrinsic::Array);
    return end->isFunction() ? functionPrototypeOf(static_cast<const Function*>(end)) : nullptr;
}

// lookupProperty() for a write: what the unstored prototype has counts too
// (the setter of __proto__), except for a name the object itself answers for.
// Stores a function's name and length, which may be about to change.
bool VM::lookupInherited(Object* object, const std::string& name, Value& value, const PropertyDescriptor*& accessor,
                         Object** proxy, bool* readOnly) {
    if (object->isFunction() && isFunctionPart(name)) {
        if (name == "prototype") object->storeLazyPrototype();
        else object->storeLazyNameAndLength();
    }
    if (object->lookupProperty(name, value, accessor, proxy, readOnly)) return true;
    if (*proxy || (object->isArray() && name == "length")) return false;
    Object* builtin = unstoredPrototype(object);
    return builtin && builtin->lookupProperty(name, value, accessor, proxy, readOnly);
}

// A property key as a message shows it: a private name as #x, a symbol by its
// description
static std::string shownKey(const std::string& name) {
    if (isPrivateKey(name)) return "#" + name.substr(name.find(':', 10) + 1);
    if (name.compare(0, 9, "@@symbol:") != 0) return name;
    const auto description = symbolDescription(static_cast<uint32_t>(std::strtoul(name.c_str() + 9, nullptr, 10)));
    return "Symbol(" + description.value_or("") + ")";
}

// What strict code gets for a write that sloppy code drops (ECMA-262 6.2.5.6
// PutValue step 5.d): out of line, only a failed write comes here
[[noreturn, gnu::noinline, gnu::cold]] void VM::throwRefusedWrite(const Value& target, const std::string& name) {
    const std::string shown = shownKey(name);
    if (!target.isObject() || target.isString() || target.isBigInt()) {
        throw JSError("TypeError", "Cannot create property '" + shown + "' on " + describeForError(target));
    }
    Value existing;
    const PropertyDescriptor* accessor = nullptr;
    Object* proxy = nullptr;
    const std::string kind = describeForError(target);
    if (lookupInherited(target.asObject(), name, existing, accessor, &proxy, nullptr)) {
        if (accessor) throw JSError("TypeError", "Cannot set property " + shown + " of " + kind + " which has only a getter");
        throw JSError("TypeError", "Cannot assign to read only property '" + shown + "' of " + kind);
    }
    if (proxy || target.asObject()->isAnyProxy()) {
        throw JSError("TypeError", "'set' on proxy: trap returned falsish for property '" + shown + "'");
    }
    throw JSError("TypeError", "Cannot add property " + shown + ", object is not extensible");
}

[[noreturn, gnu::noinline, gnu::cold]] void VM::throwRefusedDelete(const std::string& name) {
    throw JSError("TypeError", "Cannot delete property '" + shownKey(name) + "'");
}

// Reads `name` from `holder` and its prototype chain as `receiver`: a getter
// runs with the receiver as `this`. False when nothing on the chain has it.
bool VM::readProperty(Object* holder, const Value& receiver, const std::string& name, Value& out) {
    const PropertyDescriptor* accessor = nullptr;
    Object* proxy = nullptr;
    if (!holder->lookupProperty(name, out, accessor, &proxy)) {
        if (!proxy) return false;
        out = Proxy::getThrough(proxy, name, receiver);
        return true;
    }
    if (!accessor) return true;
    if (accessor->getter.isObject() && accessor->getter.asObject()->isFunction()) {
        out = executeCallback(static_cast<Function*>(accessor->getter.asObject()), receiver, {});
        return true;
    }
    // this.#x where the class has only `set #x` (ECMA-262 7.3.30 PrivateGet)
    if (name.size() > 10 && name.compare(0, 10, "@@private:") == 0) {
        throw JSError("TypeError", "'#" + name.substr(name.find(':', 10) + 1) + "' was defined without a getter");
    }
    out = Value::undefined();
    return true;
}

// CreateDataPropertyOrThrow for an object literal's entry or a class field.
// Out of line: dispatch()'s frame stays small
[[gnu::noinline]] void VM::initProperty(Object* object, const Value& key, const Value& value) {
    uint32_t index;
    if (toArrayIndex(key, index)) {
        if (object->isAnyProxy() || !object->set(index, value)) {
            Ops::definePropertyOrThrow(object, std::to_string(index), Ops::DescriptorFields::data(value));
        }
        return;
    }
    const std::string name = propertyKeyName(key);
    // An accessor or a read-only property (a class's `name`) gives way
    if ((object->isAnyProxy() && !isPrivateKey(name)) || !object->set(name, value)) {
        Ops::definePropertyOrThrow(object, name, Ops::DescriptorFields::data(value));
    }
}

// A typed array's key that is a number but no index ("1.5", "-0"): it has no
// such property, whatever its prototypes say (ECMA-262 10.4.5)
static bool isNoTypedElement(const Value& target, const Value& key) {
    if (!target.isObject() || target.asObject()->objectType() != ObjectType::TypedArray) return false;
    double number;
    return key.isNumber() || (key.isString() && Ops::isNumericKey(static_cast<String*>(key.asObject())->value(), number));
}

// Whether an index property of the object or its prototypes may be kept by
// name, so that it can be an accessor or read-only
bool VM::mayHoldNamedIndex(Object* object) {
    for (Object* o = object; o && !o->isAnyProxy(); o = prototypeOf(o)) {
        if (o->hasKeyedIndices() || o->objectType() == ObjectType::String) return true;
    }
    return false;
}

bool VM::inheritsIndices(Object* object) {
    for (Object* p = prototypeOf(object); p; p = prototypeOf(p)) {
        if (p->hasIndices() || p->isAnyProxy()) return true;
    }
    return false;
}

// obj[key]: array indices read the element storage, other keys are names.
Value VM::getElement(const Value& target, const Value& key) {
    uint32_t index;
    if (toArrayIndex(key, index)) {
        if (target.isObject() && target.asObject()->objectType() != ObjectType::Proxy) {
            Object* object = target.asObject();
            Value value = object->get(index);
            // A gap: an accessor kept by name, or an element a prototype has
            if (!value.isUndefined() || object->objectType() == ObjectType::TypedArray ||
                !(object->hasKeyedIndices() || inheritsIndices(object)) || object->hasElement(index)) return value;
            return getProperty(target, std::to_string(index));
        }
        if (target.isString()) {
            auto* str = static_cast<String*>(target.asObject());
            return index < str->length() ? str->charAt(index) : Value::undefined();
        }
    }
    if (isNoTypedElement(target, key)) return Value::undefined();
    if (key.isObject() && isNullish(target)) {   // before the key's toString runs (13.3.3)
        throw JSError("TypeError", "Cannot read properties of " + describeForError(target));
    }
    return getProperty(target, propertyKeyName(key));
}

[[gnu::noinline]] Value VM::toPropertyKey(const Value& key) {
    if (key.isString() || key.isNumber() || key.isSymbol()) return key;
    const Value primitive = key.isObject() ? toPrimitive(key, true) : key;
    if (primitive.isString() || primitive.isNumber() || primitive.isSymbol()) return primitive;
    return Value::string(collectable(new String(primitive.toString())));
}

// [base, x] -> [base, key, base, key], for obj[x] op= y and obj[x]++: the key
// is made once, after the check that base can have properties (13.15.2, 6.2.5.5)
[[gnu::noinline]] void VM::readReference() {
    const Value base = peek(1);
    Value key = peek(0);
    if (!key.isString() && !key.isNumber() && !key.isSymbol()) {
        if (base.isUndefined() || base.isNull()) {
            throw JSError("TypeError", "Cannot read properties of " + describeForError(base));
        }
        key = toPropertyKey(key);
        pop();
        push(key);
    }
    push(base);
    push(key);
}

[[gnu::noinline]] void VM::superElement(bool keep) {
    const Value key = toPropertyKey(peek(0));
    pop();
    push(key);
    const Value value = getProperty(peek(1), propertyKeyName(key), peek(2));
    if (!keep) for (int i = 0; i < 3; i++) pop();
    push(value);
}

[[gnu::noinline]] void VM::superUpdate(uint8_t flags) {
    superElement(true);                                  // [this, base, key, value]
    Value old = pop();
    if (old.isObject() && !old.isBigInt()) old = toPrimitive(old, false);
    if (!old.isBigInt()) old = Value::number(old.toNumber());
    push(old);
    const bool down = flags & Zepra::Bytecode::SUPER_DECREMENT;
    Value now;
    if (old.isBigInt()) {
        const Value one = Value::bigint(collectable(new BigIntObject(int64_t(1))));
        now = down ? Value::subtract(old, one) : Value::add(old, one);
    } else {
        now = Value::number(old.asNumber() + (down ? -1.0 : 1.0));
    }
    push(now);                                           // [this, base, key, old, new]
    if (!superSet(peek(4), peek(3), peek(2), now) && chunk_->isStrict()) throwRefusedWrite(peek(4), propertyKeyName(peek(2)));
    const Value result = flags & Zepra::Bytecode::SUPER_PREFIX ? now : old;
    for (int i = 0; i < 5; i++) pop();
    push(result);
}

// eval(...) by that name (ECMA-262 13.3.6.1, 19.2.1.1 PerformEval with direct
// = true): with %eval%, the code runs in this frame's scope, as a function
// that captured the variables around the call
[[gnu::noinline]] void VM::directEval(size_t scope, uint8_t argCount) {
    std::vector<Value> args = argCount == 255 ? arrayElements(pop()) : takeArguments(argCount);
    const Value callee = pop();
    Function* target = functionOrThrow(callee, describeCallee(callee));
    if (!target->isIntrinsicEval() || isForeign(target)) {   // another realm's eval is an indirect one
        invoke(target, Value::undefined(), std::move(args));
        return;
    }
    if (args.empty() || !args[0].isString()) {
        push(args.empty() ? Value::undefined() : args[0]);
        return;
    }
    std::vector<Zepra::Bytecode::Upvalue> captures;
    Function* fn = GlobalObject::compileDirectEval(args[0].toString(), constantString(scope), captures);
    push(Value::object(fn));   // rooted while it captures
    collectable(fn);
    const size_t slotBase = currentFrame().slotBase;
    for (const auto& capture : captures) {
        Function* running = currentFrame().function;
        fn->addUpvalue(capture.isLocal ? captureUpvalue(&stack_[slotBase + capture.index])
                                       : running ? running->upvalue(capture.index) : nullptr);
    }
    pop();
    enterFrame(fn, Value::undefined(), {}, nullptr, ip_);
}

// obj.name = value: a setter on the object or its prototype chain takes the
// assignment; assigning to a primitive's property does nothing.
// super[key] = value: OrdinarySet on the home object's prototype with this
// as the receiver (a setter there runs on this; otherwise this gets the property)
[[gnu::noinline]] bool VM::superSet(const Value& thisValue, const Value& base, const Value& key, const Value& value) {
    const std::string name = propertyKeyName(key);
    if (!base.isObject()) {
        throw JSError("TypeError", "Cannot set properties of " + describeForError(base) + " (setting '" + shownKey(name) + "')");
    }
    return setMember(base.asObject(), name, value, thisValue);
}

// OrdinarySet(target, name, value, receiver): what is found on `target` decides
// (a proxy, a setter, a read-only property), the receiver gets the value
bool VM::setMember(Object* target, const std::string& name, const Value& value, const Value& receiver) {
    if (target->isAnyProxy()) return Proxy::setThrough(target, name, value, receiver);
    double number;
    if (target->objectType() == ObjectType::TypedArray && receiver.isObject() && receiver.asObject() == target &&
        Ops::isNumericKey(name, number)) {
        // TypedArray [[Set]] (10.4.5.5): its elements only, never a prototype's
        uint32_t element;
        return stringToArrayIndex(name, element) ? target->set(element, value) : true;
    }
    Value existing;
    const PropertyDescriptor* accessor = nullptr;
    Object* proxy = nullptr;
    if (lookupInherited(target, name, existing, accessor, &proxy)) {
        if (accessor) {
            if (!accessor->setter.isObject() || !accessor->setter.asObject()->isFunction()) return false;
            executeCallback(static_cast<Function*>(accessor->setter.asObject()), receiver, {value});
            return true;
        }
        for (Object* o = target; o; o = prototypeOf(o)) {
            auto own = o->describeOwnProperty(name);
            if (own && !own->isWritable()) return false;
            if (own) break;
        }
    } else if (proxy) {
        return Proxy::setThrough(proxy, name, value, receiver);
    }
    if (!receiver.isObject()) return false;
    // A proxy as the receiver defines the property on what it stands for
    Object* destination = receiver.asObject();
    while (destination->isAnyProxy()) {
        Proxy* standIn = Proxy::from(destination);
        if (!standIn) return destination->set(name, value);
        static const std::string kReads = "getOwnPropertyDescriptor", kDefines = "defineProperty";
        if (standIn->hasTrap(kReads) || standIn->hasTrap(kDefines)) {
            // OrdinarySetWithOwnDescriptor (10.1.9.2), as the traps see it
            const auto own = Ops::getOwnProperty(destination, name);
            if (!own) return Ops::createDataProperty(destination, name, value);
            if (own->isAccessorDescriptor() || !own->isWritable()) return false;
            Ops::DescriptorFields fields;
            fields.hasValue = true;
            fields.value = value;
            return Ops::defineOwnProperty(destination, name, fields);
        }
        destination = standIn->target();
        if (!destination) return false;
    }
    if (destination->isArray() && name == "length") {
        const bool readOnly = destination->isLengthReadOnly();
        setProperty(Value::object(destination), name, value);
        return !readOnly;
    }
    if (destination->isFunction() && (name == "name" || name == "length")) destination->storeLazyNameAndLength();
    auto own = destination->getOwnPropertyDescriptor(name);
    if (own && own->isAccessorDescriptor()) return false;
    uint32_t index;
    if (!name.empty() && name[0] >= '0' && name[0] <= '9' &&
        toArrayIndex(Value::string(collectable(new String(name))), index)) {
        return destination->set(index, value);
    }
    return destination->set(name, value);
}

// o.#x = v (ECMA-262 7.3.31 PrivateSet): the object must have the member. A
// field takes the value, an accessor's setter runs, and a method or an
// accessor without a setter is a TypeError. Nothing is ever created here: a
// class's fields are defined by its initializer (initProperty). Private
// members never pass through a proxy's traps.
void VM::setPrivateMember(Object* object, const Value& receiver, const std::string& name, const Value& value) {
    const std::string shown = "#" + name.substr(name.find(':', 10) + 1);
    // Fields are own properties; methods and accessors live on the class's
    // prototype (statics on the class), where an instance finds them
    for (Object* holder = object; holder; holder = holder->prototype()) {
        const auto found = holder->getOwnPropertyDescriptor(name);
        if (!found) continue;
        if (found->isAccessorDescriptor()) {
            if (!Ops::isCallable(found->setter)) {
                throw JSError("TypeError", "'" + shown + "' was defined without a setter");
            }
            executeCallback(static_cast<Function*>(found->setter.asObject()), receiver, {value});
            return;
        }
        if (!found->isWritable()) {
            throw JSError("TypeError", "Private method '" + shown + "' is not writable");
        }
        holder->set(name, value);
        return;
    }
    throw JSError("TypeError", "Cannot write private member " + shown +
                               " to an object whose class did not declare it");
}

// False when the write is refused (a read-only property, an accessor without a
// setter, a non-extensible object, a primitive), which strict code reports
bool VM::setProperty(const Value& target, const std::string& name, const Value& value, const Value& receiver) {
    if (!target.isObject() || target.isBigInt()) {
        if (target.isNull() || target.isUndefined()) {
            throw std::runtime_error("Cannot set properties of " + describeForError(target) +
                                     " (setting '" + name + "')");
        }
        if (isPrivateKey(name)) {
            setPrivateMember(nullptr, target, name, value);
            return true;
        }
        // A setter that the primitive's prototype has still runs on it
        Object* prototype = primitivePrototype(target);
        return prototype && setMember(prototype, name, value, target);
    }
    Object* obj = target.asObject();
    if (isPrivateKey(name)) {
        setPrivateMember(obj, target, name, value);
        return true;
    }
    if (!obj->isAnyProxy()) {
        Value existing;
        const PropertyDescriptor* accessor = nullptr;
        Object* proxy = nullptr;
        bool readOnly = false;
        const bool found = lookupInherited(obj, name, existing, accessor, &proxy, &readOnly);
        if (proxy && !(obj->isArray() && name == "length")) {
            return Proxy::setThrough(proxy, name, value, receiver);
        }
        if (found && accessor) {
            if (!accessor->setter.isObject() || !accessor->setter.asObject()->isFunction()) return false;
            executeCallback(static_cast<Function*>(accessor->setter.asObject()), receiver, {value});
            return true;
        }
        // Read-only, here or on a prototype (OrdinarySet, 10.1.9.2 step 2.a)
        if (readOnly) return false;
        if (obj->isArray() && name == "length") {
            const double length = value.toNumber();
            if (!(length >= 0) || length > 4294967295.0 || length != std::floor(length)) {
                throw ThrownException(makeError("RangeError", "Invalid array length"));
            }
            if (obj->isLengthReadOnly()) return false;
            obj->setLength(static_cast<size_t>(length));
            return obj->length() == static_cast<size_t>(length);
        }
    }
    return obj->set(name, value);
}

bool VM::setElement(const Value& target, const Value& key, const Value& value) {
    uint32_t index;
    if (target.isObject() && target.asObject()->objectType() != ObjectType::Proxy &&
        toArrayIndex(key, index)) {
        Object* obj = target.asObject();
        if (Object::proxyPrototypesInUse()) {
            Value existing;
            const PropertyDescriptor* accessor = nullptr;
            Object* proxy = nullptr;
            const std::string name = std::to_string(index);
            obj->lookupProperty(name, existing, accessor, &proxy);
            if (proxy) {
                return Proxy::setThrough(proxy, name, value, target);
            }
        }
        if (Object::specialIndicesInUse() && !obj->hasElement(index) &&
            obj->objectType() != ObjectType::TypedArray && mayHoldNamedIndex(obj)) {
            // A setter or a read-only property on the chain decides
            return setMember(obj, std::to_string(index), value, target);
        }
        if (obj->isArguments()) {
            // A mapped element: its parameter takes the value too (10.4.4.4)
            if (Value* parameter = mappedParameter(static_cast<Array*>(obj), index)) *parameter = value;
        }
        return obj->set(index, value);
    }
    if (isNoTypedElement(target, key)) return true;
    return setProperty(target, propertyKeyName(key), value);
}

bool VM::deleteProperty(const Value& target, const Value& key) {
    if (target.isNull() || target.isUndefined()) {
        throw std::runtime_error("Cannot convert " + describeForError(target) + " to object");
    }
    if (!target.isObject() && !target.isString()) return true;
    uint32_t index;
    if (toArrayIndex(key, index)) {
        return target.asObject()->deleteProperty(index);
    }
    return target.asObject()->deleteProperty(propertyKeyName(key));
}

// =============================================================================
// Iteration
// =============================================================================

Value VM::makeIterator(const Value& iterable) {
    using Kind = IteratorState::Kind;
    if (iterable.isString()) {
        return Value::object(collectable(new IteratorState(Kind::String, iterable)));
    }
    if (!iterable.isObject()) {
        throw std::runtime_error(describeForError(iterable) + " is not iterable");
    }
    Object* obj = iterable.asObject();
    if (obj->isArray()) {
        // GetIterator (ECMA-262 7.4.3) reads the array's @@iterator. The array
        // is read by index only while that is its realm's original
        // Array.prototype.values; a script's own method runs below, and with
        // none the array is not iterable.
        static const std::string iteratorKey = symbolPropertyKey(WellKnownSymbols::Iterator);
        static const std::string originalSlot = "values";
        const Value method = getProperty(iterable, iteratorKey);
        const Value original = homeOf(obj).intrinsic(Intrinsic::Array)->internalSlot(originalSlot);
        if (!original.isObject() || (method.isObject() && method.asObject() == original.asObject())) {
            return Value::object(collectable(new IteratorState(Kind::Indexed, iterable)));
        }
    }
    // A Map or Set is read as it is at each step (ECMA-262 24.1.5.1,
    // 24.2.6.1): an entry added during the loop is visited, a deleted one is not
    if (auto* map = dynamic_cast<Builtins::MapObject*>(obj)) {
        const Value live = Builtins::MapBuiltin::makeIterator(map, Builtins::MapBuiltin::IterationKind::Entries);
        auto* state = collectable(new IteratorState(Kind::Indexed, iterable));
        state->setLive(static_cast<Builtins::ListIterator*>(live.asObject()));
        return Value::object(state);
    }
    if (auto* set = dynamic_cast<Builtins::SetObject*>(obj)) {
        const Value live = Builtins::SetBuiltin::makeIterator(set);
        auto* state = collectable(new IteratorState(Kind::Indexed, iterable));
        state->setLive(static_cast<Builtins::ListIterator*>(live.asObject()));
        return Value::object(state);
    }

    Value factory = getProperty(iterable, symbolPropertyKey(WellKnownSymbols::Iterator));
    if (factory.isObject() && factory.asObject()->isFunction()) {
        Value iterator = executeCallback(static_cast<Function*>(factory.asObject()), iterable, {});
        if (!iterator.isObject()) {
            throw std::runtime_error("Result of the Symbol.iterator method is not an object");
        }
        auto* state = collectable(new IteratorState(Kind::Protocol, iterator));
        state->setNextMethod(getProperty(iterator, "next"));
        return Value::object(state);
    }
    // Array-likes (a length and indices), such as DOM collections. An array
    // whose @@iterator is gone is not one of them.
    if (!obj->isArray() && getProperty(iterable, "length").isNumber()) {
        return Value::object(collectable(new IteratorState(Kind::Indexed, iterable)));
    }
    throw std::runtime_error(describeForError(iterable) + " is not iterable");
}

void VM::forOf(const Value& iterable, const std::function<bool(const Value&)>& each) {
    const Value iterator = makeIterator(iterable);
    Value value;
    while (iteratorStep(iterator, value)) {
        bool more = false;
        try {
            more = each(value);
        } catch (const SecurityError&) {
            throw;  // The script is being stopped: none of its code runs
        } catch (const std::exception&) {
            closeIteratorAfterThrow(iterator);
            throw;
        }
        if (!more) {
            closeIterator(iterator);
            return;
        }
    }
}

bool VM::iteratorStep(const Value& iterator, Value& value) {
    auto* state = iterator.isObject() ? dynamic_cast<IteratorState*>(iterator.asObject()) : nullptr;
    if (!state) {
        throw std::runtime_error("Value is not an iterator");
    }
    if (state->done_) return false;

    switch (state->kind_) {
        case IteratorState::Kind::Indexed: {
            if (state->live_) {
                if (state->live_->next(value)) return true;
                break;
            }
            if (state->snapshot_) {
                if (state->position_ < state->snapshot_->length()) {
                    value = state->snapshot_->get(static_cast<uint32_t>(state->position_++));
                    return true;
                }
                break;
            }
            Object* source = state->source_.asObject();
            // An array-like may say it is endless, and a sparse array nearly
            // is; reading them calls nothing
            if ((!source->isArray() || source->hasKeyedIndices()) && state->position_ % LIMIT_CHECK_INTERVAL == LIMIT_CHECK_INTERVAL - 1) {
                checkExecutionLimit();
            }
            const double length = source->isArray()
                ? static_cast<double>(source->length())
                : getProperty(state->source_, "length").toNumber();
            if (static_cast<double>(state->position_) < length) {
                value = getElement(state->source_, Value::number(static_cast<double>(state->position_++)));
                return true;
            }
            break;
        }
        case IteratorState::Kind::String: {
            const std::string& text = static_cast<String*>(state->source_.asObject())->value();
            if (state->position_ < text.size()) {
                size_t bytes = std::min(utf8SequenceLength(static_cast<unsigned char>(text[state->position_])),
                                        text.size() - state->position_);
                value = Value::string(collectable(new String(text.substr(state->position_, bytes))));
                state->position_ += bytes;
                return true;
            }
            break;
        }
        case IteratorState::Kind::Protocol: {
            // Done if next() throws: such an iterator is not closed
            state->done_ = true;
            const Value& next = state->nextMethod_;
            if (!next.isObject() || !next.asObject()->isFunction()) {
                throw std::runtime_error("Iterator has no next() method");
            }
            Value result = executeCallback(static_cast<Function*>(next.asObject()), state->source_, {});
            if (!result.isObject()) {
                throw std::runtime_error("Iterator result " + describeForError(result) + " is not an object");
            }
            if (getProperty(result, "done").isTruthy()) break;
            value = getProperty(result, "value");
            state->done_ = false;
            return true;
        }
        case IteratorState::Kind::Async:
            break;   // never stepped here
    }
    state->done_ = true;
    return false;
}

// Upvalue management
RuntimeUpvalue* VM::captureUpvalue(Value* local) {
    // One upvalue per stack slot, shared by every closure over it
    auto [it, inserted] = openUpvalues_.try_emplace(local, nullptr);
    if (inserted) it->second = collectable(new RuntimeUpvalue(local));
    return it->second;
}

void VM::closeUpvalues(Value* last) {
    while (!openUpvalues_.empty()) {
        auto top = std::prev(openUpvalues_.end());
        if (top->first < last) break;
        top->second->close();
        openUpvalues_.erase(top);
    }
}

// =============================================================================
// HYBRID TWO-STACK IMPLEMENTATION
// =============================================================================

void VM::pushCallFrame(const VMCallFrame& frame) {
    if (!shouldUseHeapStack()) {
        // FAST PATH: Use native C stack (zero allocation)
        if (nativeDepth_ < NATIVE_STACK_SIZE) {
            nativeStack_[nativeDepth_] = frame;
            nativeStack_[nativeDepth_++].callerIP = ip_;   // callers push before switching chunk_/ip_
            return;
        }
    }
    
    // SLOW PATH: Switch to heap stack for deep recursion
    if (heapDepth_ >= HEAP_STACK_MAX) {
        throw std::runtime_error("Maximum call stack size exceeded (65536 frames)");
    }
    
    if (heapDepth_ >= heapStack_.size()) {
        heapStack_.push_back(frame);
    } else {
        heapStack_[heapDepth_] = frame;
    }
    heapStack_[heapDepth_++].callerIP = ip_;
}

VMCallFrame VM::popCallFrame() {
    // Pop from heap stack first (LIFO)
    if (heapDepth_ > 0) {
        VMCallFrame frame = heapStack_[--heapDepth_];
        shrinkHeapIfNeeded();
        return frame;
    }
    
    // Pop from native stack
    if (nativeDepth_ > 0) {
        return nativeStack_[--nativeDepth_];
    }
    
    // Empty - return default frame
    return VMCallFrame{};
}

void VM::shrinkHeapIfNeeded() {
    // Auto-cleanup excess heap memory when returning to shallow depth
    // Only shrink if heap is significantly oversized and we're back to native
    if (heapDepth_ == 0 && heapStack_.size() > HEAP_STACK_PREALLOC * 2) {
        heapStack_.resize(HEAP_STACK_PREALLOC);
        heapStack_.shrink_to_fit();
    }
}

// IteratorClose: an iterator left before its end gets its return() called
void VM::closeIterator(const Value& iterator) {
    auto* state = iterator.isObject() ? dynamic_cast<IteratorState*>(iterator.asObject()) : nullptr;
    if (!state || state->done_ || state->kind_ != IteratorState::Kind::Protocol) return;
    state->done_ = true;
    Value method = getProperty(state->source_, "return");
    if (isNullish(method)) return;
    if (!method.isObject() || !method.asObject()->isFunction()) {
        throw std::runtime_error("iterator.return is not a function");
    }
    Value result = executeCallback(static_cast<Function*>(method.asObject()), state->source_, {});
    if (!result.isObject()) throw std::runtime_error("Result of iterator.return() is not an object");
}

// An exception leaves the stack values from `stackSize` on behind: closes
// the iterators of the loops among them. The exception itself goes on, so
// errors of their return() methods are dropped.
void VM::closeDroppedIterators(size_t stackSize) {
    std::vector<Value> open;
    for (size_t i = stack_.size(); i-- > stackSize;) {
        if (!stack_[i].isObject() || stack_[i].asObject()->objectType() != ObjectType::Ordinary) continue;
        auto* state = dynamic_cast<IteratorState*>(stack_[i].asObject());
        if (state && !state->done_ && state->kind_ == IteratorState::Kind::Protocol) open.push_back(stack_[i]);
    }
    for (const Value& iterator : open) closeIteratorAfterThrow(iterator);
}

// Closes an iterator left by an exception, which goes on: an error of the
// iterator's return() is dropped
void VM::closeIteratorAfterThrow(const Value& iterator) {
    try {
        closeIterator(iterator);
    } catch (const SecurityError&) {
        throw;
    } catch (const std::exception&) {
    }
}

// A result object of a delegate's method
static Object* delegateResult(const Value& result) {
    if (!result.isObject()) throw std::runtime_error("Iterator result " + describeForError(result) + " is not an object");
    return result.asObject();
}

// Begins yield*: true with the first value to yield, false with the result
// when the inner iterator was done at once
bool VM::startDelegate(GeneratorFrame* frame, const Value& iterable, Value& value) {
    if (isNullish(iterable)) throw std::runtime_error(describeForError(iterable) + " is not iterable");
    Value factory = getProperty(iterable, symbolPropertyKey(WellKnownSymbols::Iterator));
    if (!factory.isObject() || !factory.asObject()->isFunction()) {
        throw std::runtime_error(describeForError(iterable) + " is not iterable");
    }
    Value iterator = executeCallback(static_cast<Function*>(factory.asObject()), iterable, {});
    if (!iterator.isObject()) throw std::runtime_error("Result of the Symbol.iterator method is not an object");
    frame->delegate = iterator;
    frame->delegateNext = getProperty(iterator, "next");
    frame->delegating = true;
    if (frame->owner) {
        frame->owner->gcWrite(frame->delegate);
        frame->owner->gcWrite(frame->delegateNext);
    }
    Resume kind = Resume::Next;
    if (stepDelegate(frame, kind, value)) return true;
    if (kind == Resume::Throw) throw ThrownException(value);
    return false;
}

// Passes a resumption of a generator paused in yield* to the inner iterator
// (ECMA-262 15.5.5). True: `value` is what it yields next. False: the
// generator itself resumes with `kind` and `value`.
bool VM::stepDelegate(GeneratorFrame* frame, Resume& kind, Value& value) {
    const Value inner = frame->delegate;
    auto finish = [&] {
        frame->delegating = false;
        frame->delegate = Value::undefined();
        frame->delegateNext = Value::undefined();
    };
    try {
        Value method = kind == Resume::Next ? frame->delegateNext
                       : getProperty(inner, kind == Resume::Throw ? "throw" : "return");
        if (kind != Resume::Next && isNullish(method)) {
            if (kind == Resume::Return) {
                finish();
                return false;
            }
            Value close = getProperty(inner, "return");
            if (close.isObject() && close.asObject()->isFunction()) {
                executeCallback(static_cast<Function*>(close.asObject()), inner, {});
            }
            throw std::runtime_error("The iterator does not provide a 'throw' method");
        }
        if (!method.isObject() || !method.asObject()->isFunction()) {
            throw std::runtime_error("Iterator method is not a function");
        }
        Value result = Value::object(delegateResult(
            executeCallback(static_cast<Function*>(method.asObject()), inner, {value})));
        const bool done = getProperty(result, "done").toBoolean();
        value = getProperty(result, "value");
        if (!done) return true;
        finish();
        if (kind == Resume::Throw) kind = Resume::Next;   // caught inside
        return false;
    } catch (const SecurityError&) {
        throw;
    } catch (const ThrownException& e) {
        value = e.value();
    } catch (const JSError& e) {
        value = makeError(e.type(), e.what());
    } catch (const std::runtime_error& e) {
        value = makeError("TypeError", e.what());
    }
    finish();
    kind = Resume::Throw;
    return false;
}

Value VM::resumeGenerator(GeneratorFrame* frame, Value yieldVal, const std::vector<Value>& args,
                          Resume kind) {
    if (frame && frame->function && isForeign(frame->function)) [[unlikely]] {
        return inRealmOf(frame->function, [&](VM& home) { return home.resumeGenerator(frame, yieldVal, args, kind); });
    }
    // Its own body (or something it called) resumes it: the frame is in use
    if (frame && frame->isRunning) throw JSError("TypeError", "Generator is already running");
    if (!frame || frame->isCompleted) {
        if (kind == Resume::Throw) throw ThrownException(yieldVal);
        return kind == Resume::Return ? yieldVal : Value::undefined();
    }
    if (kind != Resume::Next && (!frame->isStarted || frame->atInitialYield)) {
        // Ended before it ever ran: the body never starts
        frame->isCompleted = true;
        if (kind == Resume::Return) return yieldVal;
        throw ThrownException(yieldVal);
    }

    frame->atInitialYield = false;
    frame->atAwait = false;
    if (frame->atDelegateYield) {
        // An async yield* passes every kind on to the inner iterator itself
        frame->atDelegateYield = false;
        frame->delegateResume = static_cast<uint8_t>(kind);
        kind = Resume::Next;
    }

    frame->isRunning = true;
    struct Running {
        GeneratorFrame& frame;
        ~Running() { frame.isRunning = false; }
    } running{*frame};

    if (frame->delegating && stepDelegate(frame, kind, yieldVal)) return yieldVal;

    VM* previousVM = currentVM_;
    currentVM_ = this;
    GeneratorFrame* savedGen = currentGenerator_;
    const Bytecode::BytecodeChunk* savedChunk = chunk_;
    const size_t savedIP = ip_;
    const size_t savedDepth = callDepth();
    const size_t base = stack_.size();
    const size_t savedHandlers = exceptionHandlers_.size();

    // The body runs in a frame whose return ends this run()
    VMCallFrame callFrame;
    callFrame.function = frame->function;
    callFrame.returnAddress = SIZE_MAX;
    callFrame.slotBase = base;
    callFrame.thisValue = frame->thisValue;
    callFrame.savedChunk = savedChunk;
    pushCallFrame(callFrame);
    frame->stackBase = base;
    frame->frameDepth = callDepth();
    frame->handlerBase = savedHandlers;

    if (!frame->isStarted) {
        frame->isStarted = true;
        push(frame->thisValue);  // Slot 0
        pushArguments(frame->function, args);
        ip_ = 0;
    } else {
        for (const auto& value : frame->savedStack) {
            push(value);
        }
        // Closures made before the suspension share the frame's variables
        // again; one may have changed a value meanwhile
        Value* bottom = stack_.data() + base;
        for (auto it = frame->savedUpvalues.rbegin(); it != frame->savedUpvalues.rend(); ++it) {
            Value* slot = bottom + it->first;
            *slot = it->second->get();
            it->second->reopen(slot);
            openUpvalues_[slot] = it->second;
        }
        frame->savedUpvalues.clear();
        // The try blocks the body was inside when it paused, for the run() below
        for (const auto& saved : frame->savedHandlers) {
            ExceptionHandler handler;
            handler.catchAddress = saved.catchAddress;
            handler.finallyAddress = saved.finallyAddress;
            handler.stackLevel = base + saved.stackOffset;
            handler.callStackLevel = frame->frameDepth;
            handler.chunk = saved.chunk;
            handler.runDepth = runDepth_ + 1;
            exceptionHandlers_.push_back(handler);
        }
        frame->savedHandlers.clear();
        pendingResumeReturn_ = kind == Resume::Return;
        if (kind == Resume::Throw) {
            pendingResumeThrow_ = true;
            pendingResumeValue_ = yieldVal;
        } else {
            push(yieldVal);  // Value of the paused yield/await expression
        }
        ip_ = frame->suspendedIP;
    }
    Bytecode::compileLazy(frame->function);   // compiled already when it was made
    chunk_ = frame->function->bytecodeChunk();
    currentGenerator_ = frame;
    runningGenerators_.push_back(frame);
    isYielding_ = false;

    Value result;
    try {
        run();
    } catch (...) {
        pendingResumeThrow_ = false;
        pendingResumeReturn_ = false;
        frame->isCompleted = true;
        frame->savedStack.clear();
        unwindTo(savedDepth, base, savedHandlers);
        runningGenerators_.pop_back();
        currentGenerator_ = savedGen;
        chunk_ = savedChunk;
        ip_ = savedIP;
        currentVM_ = previousVM;
        throw;
    }

    bool terminated = false;
    if (isYielding_) {
        // suspendGenerator saved the frame; drop the live values and the frame
        result = yieldedValue_;
        unwindTo(savedDepth, base, savedHandlers);
    } else if (callDepth() > savedDepth) {
        // run() stopped before the body returned: the script was terminated
        frame->isCompleted = true;
        frame->savedStack.clear();
        unwindTo(savedDepth, base, savedHandlers);
        terminated = true;
    } else {
        frame->isCompleted = true;
        frame->savedStack.clear();
        result = pop();  // Left by OP_RETURN
    }

    runningGenerators_.pop_back();
    currentGenerator_ = savedGen;
    chunk_ = savedChunk;
    ip_ = savedIP;
    currentVM_ = previousVM;
    if (terminated) throw std::runtime_error("Script execution was terminated");
    return result;
}

// Pauses the running generator or async body at a yield/await: keeps its
// position, stack values, try handlers and the upvalues over its slots,
// then leaves run(). resumeGenerator puts them back.
void VM::suspendGenerator(Value yielded) {
    GeneratorFrame* gen = currentGenerator_;
    const size_t base = gen->stackBase;
    gen->suspendedIP = ip_;
    gen->savedStack.assign(stack_.begin() + static_cast<std::ptrdiff_t>(base), stack_.end());

    gen->savedHandlers.clear();
    for (size_t i = gen->handlerBase; i < exceptionHandlers_.size(); i++) {
        const ExceptionHandler& handler = exceptionHandlers_[i];
        if (handler.callStackLevel != gen->frameDepth) continue;
        GeneratorFrame::SavedHandler saved;
        saved.catchAddress = handler.catchAddress;
        saved.finallyAddress = handler.finallyAddress;
        saved.stackOffset = handler.stackLevel - base;
        saved.chunk = handler.chunk;
        gen->savedHandlers.push_back(saved);
    }

    gen->savedUpvalues.clear();
    Value* bottom = stack_.data() + base;
    // Highest slot first, as the list this replaced was ordered
    for (auto it = openUpvalues_.rbegin(); it != openUpvalues_.rend() && it->first >= bottom; ++it) {
        gen->savedUpvalues.emplace_back(static_cast<size_t>(it->first - bottom), it->second);
    }
    if (gen->owner) {
        for (const Value& v : gen->savedStack) gen->owner->gcWrite(v);
        for (const auto& u : gen->savedUpvalues) gen->owner->gcWrite(u.second);
    }

    if (debuggerArmed_) debugger_->onSuspend(gen);
    yieldedValue_ = yielded;
    isYielding_ = true;
    ip_ = chunk_->code().size();  // Force exit from run()
}

// =============================================================================
// Async functions
// =============================================================================

// A cell: while the body awaits, only the awaited promise's reaction holds
// it, and while it runs the VM's list of running generator frames. When the
// body ends it drops what it held and the collector frees it.
struct VM::AsyncFunctionState : GCCell {
    GeneratorFrame frame;
    std::vector<Value> args;
    Promise* promise = nullptr;

    void trace(Tracer& tracer) const override {
        frame.trace(tracer);
        tracer.values(args);
        tracer.cell(promise);
    }

    // The body ended: keep nothing it used alive
    void finish() {
        frame.savedStack.clear();
        frame.savedUpvalues.clear();
        frame.savedHandlers.clear();
        args.clear();
    }
};

// Calling an async function: its promise is created first, then the body
// runs synchronously up to its first await (or its end)
Value VM::startAsyncFunction(Function* fn, Value thisValue, const std::vector<Value>& args) {
    VM* previousVM = currentVM_;
    currentVM_ = this;
    auto* state = collectable(new AsyncFunctionState());
    state->frame.function = fn;
    state->frame.thisValue = thisValue;
    state->frame.owner = state;
    state->frame.isAsync = true;
    state->args = args;
    state->promise = collectable(new Promise());
    Promise* promise = state->promise;
    try {
        asyncStep(state, Value::undefined(), false);
    } catch (...) {
        currentVM_ = previousVM;
        throw;
    }
    currentVM_ = previousVM;
    return Value::object(promise);
}

// Runs the body from where it paused until the next await or its end. An
// await subscribes to the awaited value (PromiseResolve + then) and the
// body continues from that reaction; the end settles the function's promise.
void VM::asyncStep(AsyncFunctionState* state, const Value& value, bool isThrow) {
    Promise* promise = state->promise;
    Value result;
    Value thrown;
    if (!catchAsValue(this, [&] { result = resumeGenerator(&state->frame, value, state->args, isThrow ? Resume::Throw : Resume::Next); }, thrown)) {
        state->finish();
        promise->rejectThrown(thrown);
        return;
    }
    if (state->frame.isCompleted) {
        state->finish();
        promise->resolve(result);
        return;
    }
    Promise* awaited = nullptr;
    if (!catchAsValue(this, [&] { awaited = Promise::promiseResolve(result); }, thrown)) {
        asyncStep(state, thrown, true);
        return;
    }
    awaited->addNativeReactions(
        [realm = realm_, state](const Value& settled) {
            inRealm(realm, [&](VM& vm) { vm.asyncStep(state, settled, false); });
        },
        [realm = realm_, state](const Value& reason) {
            inRealm(realm, [&](VM& vm) { vm.asyncStep(state, reason, true); });
        },
        {state});
}

// =============================================================================
// Async generators and async iteration
// =============================================================================

Value VM::iteratorResult(const Value& value, bool done) {
    Object* result = collectable(new Object());
    result->setPrototype(intrinsic(Intrinsic::Object));
    result->set("value", value);
    result->set("done", Value::boolean(done));
    return Value::object(result);
}

Value VM::asyncGeneratorRequest(const Value& target, Resume kind, const Value& value) {
    using State = Builtins::AsyncGeneratorObject::State;
    auto* promise = collectable(new Promise());
    auto* generator = target.isObject() ? dynamic_cast<Builtins::AsyncGeneratorObject*>(target.asObject()) : nullptr;
    if (!generator) {
        promise->reject(makeError("TypeError", "Receiver is not an async generator"));
        return Value::object(promise);
    }
    if (kind == Resume::Throw && generator->state == State::SuspendedStart) generator->state = State::Completed;
    if (generator->state == State::Completed && kind != Resume::Return) {
        if (kind == Resume::Throw) promise->reject(value);
        else promise->resolve(iteratorResult(Value::undefined(), true));
        return Value::object(promise);
    }
    generator->add({kind, value, promise});
    if (kind == Resume::Return && (generator->state == State::SuspendedStart || generator->state == State::Completed)) {
        asyncGeneratorAwaitReturn(generator);
    } else if (generator->state == State::SuspendedStart || generator->state == State::SuspendedYield) {
        asyncGeneratorStep(generator, kind, value);
    }
    return Value::object(promise);   // else the body, or what it awaits, gets to it
}

// Runs the body until it awaits, or has no request left to answer
void VM::asyncGeneratorStep(Builtins::AsyncGeneratorObject* generator, Resume kind, const Value& first) {
    using State = Builtins::AsyncGeneratorObject::State;
    GeneratorFrame& frame = generator->frame;
    Value value = first;
    for (;;) {
        const bool passesReturn = kind == Resume::Return && frame.atDelegateYield && generator->state != State::Executing;
        generator->state = State::Executing;
        if (passesReturn) {
            // The value return() was given is awaited before yield* passes it on
            asyncGeneratorAwait(generator, value, Resume::Return);
            return;
        }
        Value result, thrown;
        if (!catchAsValue(this, [&] { result = resumeGenerator(&frame, value, generator->initialArgs, kind); }, thrown)) {
            asyncGeneratorAnswer(generator, true, thrown, true);
            asyncGeneratorDrain(generator);
            return;
        }
        if (frame.isCompleted) {
            asyncGeneratorAnswer(generator, false, result, true);
            asyncGeneratorDrain(generator);
            return;
        }
        if (frame.atAwait) {
            asyncGeneratorAwait(generator, result, Resume::Next);
            return;
        }
        asyncGeneratorAnswer(generator, false, result, false);
        if (generator->requests.empty()) {
            generator->state = State::SuspendedYield;
            return;
        }
        generator->state = State::SuspendedYield;
        kind = generator->requests.front().kind;
        value = generator->requests.front().value;
    }
}

// The body goes on once `value` settles: with it, or with its rejection thrown
void VM::asyncGeneratorAwait(Builtins::AsyncGeneratorObject* generator, const Value& value, Resume onFulfilled) {
    Promise* awaited = nullptr;
    Value thrown;
    if (!catchAsValue(this, [&] { awaited = Promise::promiseResolve(value); }, thrown)) {
        asyncGeneratorStep(generator, Resume::Throw, thrown);
        return;
    }
    awaited->addNativeReactions(
        [realm = realm_, generator, onFulfilled](const Value& settled) {
            inRealm(realm, [&](VM& vm) { vm.asyncGeneratorStep(generator, onFulfilled, settled); });
        },
        [realm = realm_, generator](const Value& reason) {
            inRealm(realm, [&](VM& vm) { vm.asyncGeneratorStep(generator, Resume::Throw, reason); });
        },
        {generator});
}

// Settles the oldest request's promise
void VM::asyncGeneratorAnswer(Builtins::AsyncGeneratorObject* generator, bool rejects, const Value& value, bool done) {
    Promise* promise = generator->requests.front().promise;
    // Off the queue only once settled: until then the queue keeps it alive
    if (rejects) promise->rejectThrown(value);
    else promise->resolve(iteratorResult(value, done));
    generator->requests.pop_front();
}

// The body is over: the requests left get their answers without it
void VM::asyncGeneratorDrain(Builtins::AsyncGeneratorObject* generator) {
    while (!generator->requests.empty()) {
        const auto& next = generator->requests.front();
        if (next.kind == Resume::Return) {
            asyncGeneratorAwaitReturn(generator);
            return;
        }
        const bool throws = next.kind == Resume::Throw;
        asyncGeneratorAnswer(generator, throws, throws ? next.value : Value::undefined(), true);
    }
    generator->state = Builtins::AsyncGeneratorObject::State::Completed;
}

// return() with no body to run: its promise takes the awaited value
void VM::asyncGeneratorAwaitReturn(Builtins::AsyncGeneratorObject* generator) {
    generator->state = Builtins::AsyncGeneratorObject::State::AwaitingReturn;
    Promise* awaited = nullptr;
    Value thrown;
    if (!catchAsValue(this, [&] { awaited = Promise::promiseResolve(generator->requests.front().value); }, thrown)) {
        asyncGeneratorAnswer(generator, true, thrown, true);
        asyncGeneratorDrain(generator);
        return;
    }
    auto finish = [this, generator](bool rejects) {
        return [realm = realm_, generator, rejects](const Value& settled) {
            inRealm(realm, [&](VM& vm) {
                vm.asyncGeneratorAnswer(generator, rejects, settled, true);
                vm.asyncGeneratorDrain(generator);
            });
        };
    };
    awaited->addNativeReactions(finish(false), finish(true), {generator});
}

// GetIterator(iterable, async): its [Symbol.asyncIterator](), or its sync
// iterator with every value awaited
Value VM::makeAsyncIterator(const Value& iterable) {
    Value factory = isNullish(iterable) ? Value::undefined()
                    : getProperty(iterable, symbolPropertyKey(WellKnownSymbols::AsyncIterator));
    Value iterator;
    if (isNullish(factory)) {
        auto* sync = static_cast<IteratorState*>(makeIterator(iterable).asObject());
        auto* wrapper = collectable(new AsyncFromSyncIterator(sync));
        // Called by the engine alone, so made once per thread and never destroyed
        static thread_local GCRoot<Object>* methods = nullptr;
        if (!methods) {
            NoRealm shared;
            auto method = [](Resume kind) {
                return [kind](const FunctionCallInfo& info) -> Value {
                    std::vector<Value> args;
                    if (info.argumentCount() > 0) args.push_back(info.argument(0));
                    return VM::current()->asyncFromSyncStep(info.thisValue(), kind, args);
                };
            };
            auto* proto = new Object();
            proto->set("next", Value::object(new Function("next", method(Resume::Next), 1)));
            proto->set("throw", Value::object(new Function("throw", method(Resume::Throw), 1)));
            proto->set("return", Value::object(new Function("return", method(Resume::Return), 1)));
            methods = new GCRoot<Object>(proto);
        }
        wrapper->setPrototype(methods->get());
        iterator = Value::object(wrapper);
    } else {
        iterator = executeCallback(functionOrThrow(factory, "Symbol.asyncIterator"), iterable, {});
        if (!iterator.isObject()) {
            throw std::runtime_error("Result of the Symbol.asyncIterator method is not an object");
        }
    }
    auto* state = collectable(new IteratorState(IteratorState::Kind::Async, iterator));
    state->setNextMethod(getProperty(iterator, "next"));
    return Value::object(state);
}

Value VM::asyncFromSyncStep(const Value& target, Resume kind, const std::vector<Value>& args) {
    IteratorState* sync = static_cast<AsyncFromSyncIterator*>(target.asObject())->iterator_;
    const Value syncValue = Value::object(sync);
    auto* promise = collectable(new Promise());
    const Value sent = args.empty() ? Value::undefined() : args[0];
    Value value, thrown;
    bool done = false;
    bool answered = false;
    const bool ok = catchAsValue(this, [&] {
        const bool protocol = sync->kind_ == IteratorState::Kind::Protocol;
        if (!protocol && kind == Resume::Next) {
            done = !iteratorStep(syncValue, value);
            if (done) value = Value::undefined();
            return;
        }
        Value method;
        if (kind == Resume::Next) method = sync->nextMethod_;
        else if (protocol) method = getProperty(sync->source_, kind == Resume::Throw ? "throw" : "return");
        if (kind == Resume::Return && isNullish(method)) {
            promise->resolve(iteratorResult(sent, true));
            answered = true;
            return;
        }
        if (kind == Resume::Throw && isNullish(method)) {
            closeIterator(syncValue);
            throw JSError("TypeError", "The iterator does not provide a 'throw' method");
        }
        Value result = executeCallback(functionOrThrow(method, "Iterator method"), sync->source_, args);
        if (!result.isObject()) {
            throw std::runtime_error("Iterator result " + describeForError(result) + " is not an object");
        }
        done = getProperty(result, "done").toBoolean();
        value = getProperty(result, "value");
    }, thrown);
    if (!ok) promise->rejectThrown(thrown);
    if (!ok || answered) return Value::object(promise);

    // A value that rejects ends the loop, so the sync iterator is closed
    const bool closes = !done && kind != Resume::Return;
    Promise* awaited = nullptr;
    if (!catchAsValue(this, [&] { awaited = Promise::promiseResolve(value); }, thrown)) {
        if (closes) closeIteratorAfterThrow(syncValue);
        promise->reject(thrown);
        return Value::object(promise);
    }
    awaited->addNativeReactions(
        [realm = realm_, promise, done](const Value& settled) {
            inRealm(realm, [&](VM& vm) { promise->resolve(vm.iteratorResult(settled, done)); });
        },
        [realm = realm_, promise, closes, syncValue](const Value& reason) {
            inRealm(realm, [&](VM& vm) {
                if (closes) vm.closeIteratorAfterThrow(syncValue);
                promise->reject(reason);
            });
        },
        {promise, sync});
    return Value::object(promise);
}

// =============================================================================
// GC roots
// =============================================================================

// Everything the VM holds: the operand stack, call frames, globals,
// intrinsics, open upvalues, the running generator, queued jobs and
// unhandled rejections. Compiled chunks root their own constants.
void GeneratorFrame::trace(Tracer& tracer) const {
    tracer.cell(function);
    // A body that may resume keeps its code: suspendedIP and the saved
    // handlers point into it (bytecode flushing)
    if (function && !isCompleted) function->noteFrame();
    tracer.values(savedStack);
    tracer.value(thisValue);
    tracer.value(delegate);
    tracer.value(delegateNext);
    for (const auto& u : savedUpvalues) tracer.cell(u.second);
}

void VM::traceRoots(Tracer& tracer) const {
    tracer.values(stack_);
    // Every active frame, on the fixed native array and past it on the heap
    // stack: at a safepoint a running function may be held by nothing else
    for (size_t i = 0; i < nativeDepth_; ++i) {
        tracer.cell(nativeStack_[i].function);
        tracer.cell(nativeStack_[i].newTarget);
        if (nativeStack_[i].function) nativeStack_[i].function->noteFrame();   // not flushed while it runs
        tracer.value(nativeStack_[i].thisValue);
    }
    for (size_t i = 0; i < heapDepth_; ++i) {
        tracer.cell(heapStack_[i].function);
        tracer.cell(heapStack_[i].newTarget);
        if (heapStack_[i].function) heapStack_[i].function->noteFrame();
        tracer.value(heapStack_[i].thisValue);
    }
    for (const String* name : typeofNames_) tracer.cell(name);
    tracer.mapValues(globals_);
    tracer.mapValues(internals_);
    for (const auto& [_, lexical] : lexicalGlobals_) tracer.value(lexical.value);
    tracer.cell(globalObject_);
    tracer.cell(globalThis_);
    for (const Object* intrinsic : intrinsics_) tracer.cell(intrinsic);
    tracer.cell(domException_);
    for (const auto& [_, upvalue] : openUpvalues_) tracer.cell(upvalue);
    tracer.value(exceptionValue_);
    tracer.value(mutedThrow_);
    tracer.value(yieldedValue_);
    tracer.value(pendingResumeValue_);
    if (currentGenerator_) currentGenerator_->trace(tracer);
    // Every generator or async body running now, with the cell it belongs
    // to: at a safepoint an outer one may be held only by a C++ local
    for (const GeneratorFrame* frame : runningGenerators_) {
        frame->trace(tracer);
        tracer.cell(frame->owner);
    }
    for (const Job& job : jobs_) tracer.cells(job.retained);
    for (const GCCell* kept : keptDuringJob_) tracer.cell(kept);
    tracer.cells(pendingRejections_);
}

// =============================================================================
// Microtasks
// =============================================================================

bool VM::stoppedByRunLimit() const {
    return terminationRequested_ && resourceMonitor_ &&
           (!resourceMonitor_->checkTimeout() || !resourceMonitor_->checkInstructionLimit());
}

// One microtask checkpoint, run by `host` for every realm of its thread that
// has jobs and no script on the stack
struct VM::Checkpoint {
    // Each job may be short, so the run loop's own limit checks would never
    // fire for an endless chain of them: the drain checks the limits itself
    static constexpr size_t LIMIT_CHECK_JOBS = 256;

    VM& host;
    VM* const previous;   // the VM running when the checkpoint began
    struct Guest {
        uint32_t realm;
        ResourceMonitor* monitor;   // its own one: its jobs run under the host's
    };
    std::vector<Guest> guests;
    size_t ran = 0;
    // A job stopped by its limit ends like a stopped task: the jobs behind
    // it still run, under a limit that starts again. Once per checkpoint,
    // and only for a job among the first ones: a second stop, or a stop
    // after hundreds of jobs, is a queue that does not end.
    bool jobStopped = false;

    explicit Checkpoint(VM& vm) : host(vm), previous(currentVM_) {
        host.drainedBy_ = &host;
        currentVM_ = &host;
    }
    ~Checkpoint() {
        for (const Guest& guest : guests) {
            VM* vm = findRealm(guest.realm);
            if (!vm) continue;
            vm->drainedBy_ = nullptr;
            vm->resourceMonitor_ = guest.monitor;
            vm->keptDuringJob_.clear();
            vm->releaseIdleStack();
        }
        host.drainedBy_ = nullptr;
        currentVM_ = previous;
        host.releaseIdleStack();   // a job (an async body) may have gone deep
        // Off the list: every VM with nothing left to do
        auto& listed = threadRealms().withWork;
        listed.erase(std::remove_if(listed.begin(), listed.end(), [](VM* vm) {
            vm->listedWork_ = !vm->jobs_.empty() || !vm->pendingRejections_.empty();
            return !vm->listedWork_;
        }), listed.end());
    }

    // A VM stopped in the debugger, or in the middle of a script below the
    // host's call, keeps its jobs
    bool takes(VM* vm) const { return !vm->jobsHeld_ && (vm->drainedBy_ == &host || !vm->busy()); }

    void join(VM* vm) {
        if (vm->drainedBy_ == &host) return;
        guests.push_back({vm->realm_, vm->resourceMonitor_});
        vm->drainedBy_ = &host;
        vm->terminationRequested_ = false;
        if (host.resourceMonitor_) vm->resourceMonitor_ = host.resourceMonitor_;
    }

    bool hasWork() const {
        for (VM* vm : threadRealms().withWork) {
            if ((!vm->jobs_.empty() || !vm->pendingRejections_.empty()) && takes(vm)) return true;
        }
        return false;
    }

    // The VM whose first job was queued before every other's
    VM* next() const {
        VM* first = nullptr;
        for (VM* vm : threadRealms().withWork) {
            if (vm->jobs_.empty() || !takes(vm)) continue;
            if (!first || vm->jobs_.front().sequence < first->jobs_.front().sequence) first = vm;
        }
        return first;
    }

    bool continueAfterStop(VM& vm) {
        if (jobStopped || ran >= LIMIT_CHECK_JOBS || !vm.stoppedByRunLimit()) return false;
        jobStopped = true;
        vm.terminationRequested_ = false;
        vm.resourceMonitor_->restart();
        vm.reportError("Uncaught Execution limit exceeded: a promise job ran too long and was stopped");
        return true;
    }

    void drain() {
        while (VM* found = next()) {
            join(found);
            VM& vm = *found;
            host.keptDuringJob_.clear();  // the script or job before this one is done
            vm.keptDuringJob_.clear();
            // Between jobs of the outermost drain no script runs on the thread
            if (!previous && vm.callDepth() == 0) {
                auto paused = std::chrono::steady_clock::now();
                CellHeap::current().taskBoundary();
                if (vm.resourceMonitor_) vm.resourceMonitor_->excludeTime(std::chrono::steady_clock::now() - paused);
            }
            std::function<void()> job = std::move(vm.jobs_.front().run);
            vm.jobs_.pop_front();
            currentVM_ = &vm;
            vm.noteThrow(Value::undefined(), false);
            if (++ran % LIMIT_CHECK_JOBS == 0 && vm.resourceMonitor_ && !vm.resourceMonitor_->checkLimits()) {
                vm.terminationRequested_ = true;
                std::fprintf(stderr, "[JS limit] stopped after %zu microtasks in one drain\n", ran);
                throw SecurityError(SecurityError::Type::Timeout, "Execution limit exceeded");
            }
            try {
                job();
            } catch (const SecurityError&) {
                if (!continueAfterStop(vm)) throw;
            } catch (const ThrownException& e) {
                vm.noteThrow(e.value(), e.muted());
                vm.reportError(std::string("Uncaught ") + e.what(), e.value());
            } catch (const JSError& e) {
                vm.reportError("Uncaught " + e.type() + ": " + e.what());
            } catch (const std::exception& e) {
                if (vm.terminationRequested_) {
                    if (!continueAfterStop(vm)) throw;
                } else {
                    vm.reportError(std::string("Uncaught ") + e.what());
                }
            }
            currentVM_ = &host;
        }
    }

    // A stopped checkpoint takes the queued work with it
    void abandon() {
        for (VM* vm : threadRealms().withWork) {
            if (!takes(vm)) continue;
            if (vm != &host && vm->terminationRequested_) {
                host.terminationRequested_ = true;
                vm->terminationRequested_ = false;
            }
            vm->discardJobs();
        }
        host.keptDuringJob_.clear();
    }

    // Reports the promises still rejected with no handler; false when there were none
    bool reportRejections() {
        std::vector<std::pair<VM*, std::vector<Promise*>>> rejected;
        for (VM* vm : threadRealms().withWork) {
            if (!vm->pendingRejections_.empty() && takes(vm)) rejected.emplace_back(vm, std::move(vm->pendingRejections_));
        }
        if (rejected.empty()) return false;
        // The host's handler may run script (unhandledrejection listeners),
        // and nothing else may hold these promises
        RootTracer held([&](Tracer& tracer) {
            for (const auto& entry : rejected) tracer.cells(entry.second);
        });
        for (auto& [vm, promises] : rejected) {
            vm->pendingRejections_.clear();
            join(vm);
            currentVM_ = vm;
            for (Promise* promise : promises) {
                if (promise->isHandled()) continue;
                // One of a script with muted errors fires no event (HTML
                // 8.1.6.3, HostPromiseRejectionTracker step 2)
                if (!promise->isMuted() && vm->rejectionHandler_ && vm->rejectionHandler_(promise)) continue;
                vm->reportError(std::string("Uncaught (in promise) ") + ThrownException(promise->result()).what(),
                                promise->result());
            }
        }
        currentVM_ = &host;
        return true;
    }
};

void VM::runMicrotasks() {
    if (busy()) return;
    // The script that called the host, or the checkpoint that runs, has the
    // jobs of every realm run when it is done
    if (hostedInScript_ > 0 || (currentVM_ && currentVM_ != this && currentVM_->busy())) return;
    // A run of its own: the task before it is over, stopped or not, and its
    // time is not this checkpoint's
    terminationRequested_ = false;
    Checkpoint checkpoint(*this);
    // The jobs that unhandledrejection listeners queue belong to this
    // checkpoint: one more round (not more: a listener that rejects again
    // waits for the next one)
    for (int round = 0; round < 2 && checkpoint.hasWork(); ++round) {
        if (resourceMonitor_) resourceMonitor_->restart();
        checkpoint.ran = 0;
        checkpoint.jobStopped = false;
        try {
            checkpoint.drain();
        } catch (...) {
            checkpoint.abandon();
            throw;
        }
        keptDuringJob_.clear();
        if (!checkpoint.reportRejections() || !checkpoint.next()) break;
    }
    keptDuringJob_.clear();
}

void VM::reportError(const std::string& message, const Value& thrown) {
    if (errorReporter_) {
        errorReporter_(message, thrown);
    } else {
        std::cerr << message << std::endl;
    }
}

void VM::trackPromiseRejection(Promise* promise, bool handled) {
    if (!handled) {
        if (jobsClosed_) return;
        pendingRejections_.push_back(promise);
        if (!listedWork_) listWork();
    } else {
        pendingRejections_.erase(std::remove(pendingRejections_.begin(), pendingRejections_.end(), promise),
                                 pendingRejections_.end());
    }
}

} // namespace Zepra::Runtime

// Frame accessor implementations (in separate TU block to avoid recompiling all of vm.cpp)
namespace Zepra::Runtime {

const VMCallFrame* VM_getFrame(const VM* vm, size_t idx,
    const VMCallFrame* nativeStack, size_t nativeDepth,
    const std::vector<VMCallFrame>& heapStack, size_t heapDepth) {
    if (idx < nativeDepth) return &nativeStack[nativeDepth - 1 - idx];
    idx -= nativeDepth;
    if (idx < heapDepth) return &heapStack[heapDepth - 1 - idx];
    return nullptr;
}

std::string VM::getFrameFunctionName(size_t frameIdx) const {
    auto* f = VM_getFrame(this, frameIdx, nativeStack_, nativeDepth_, heapStack_, heapDepth_);
    if (f && f->function) return f->function->name();
    return "<anonymous>";
}

std::string VM::getFrameSourceFile(size_t frameIdx) const {
    auto* f = VM_getFrame(this, frameIdx, nativeStack_, nativeDepth_, heapStack_, heapDepth_);
    if (f && f->function) return {};   // functions do not keep their file's name
    return "<unknown>";
}

uint32_t VM::getFrameLine(size_t frameIdx) const {
    auto* f = VM_getFrame(this, frameIdx, nativeStack_, nativeDepth_, heapStack_, heapDepth_);
    if (f && f->function && f->function->isCompiled() && f->function->bytecodeChunk()) {
        size_t ip = (frameIdx == 0) ? ip_ : f->returnAddress;
        if (ip > 0) ip--; // point to the call instruction, not the return address
        return f->function->bytecodeChunk()->lineAt(ip);
    }
    return 0;
}

Value VM::evaluateInFrame(size_t frameIdx, const std::string& expression) {
    (void)frameIdx;
    if (!context_ || expression.empty()) return Value::undefined();

    // Compile expression in isolated scope and execute
    auto sourceCode = Frontend::SourceCode::fromString(expression, "<eval>");
    Frontend::Parser parser(sourceCode.get());
    auto ast = parser.parseProgram();
    if (parser.hasErrors()) return Value::undefined();

    Frontend::SyntaxChecker checker;
    if (!checker.check(ast.get())) return Value::undefined();

    Bytecode::BytecodeGenerator generator;
    auto chunk = generator.compile(ast.get());
    if (generator.hasErrors() || !chunk) return Value::undefined();

    auto result = execute(chunk.get());
    return (result.status == ExecutionResult::Status::Success) ? result.value : Value::undefined();
}

void VM::retainChunk(std::unique_ptr<Bytecode::BytecodeChunk> chunk) {
    retainedChunks_.push_back(std::move(chunk));
}

// Compiled chunk storage — keeps unique_ptrs alive for execute(void*) callers
static std::vector<std::unique_ptr<Bytecode::BytecodeChunk>> compiledChunks_;

void* VM::compile(const std::string& source, const std::string& filename) {
    auto sourceCode = Frontend::SourceCode::fromString(source, filename.empty() ? "<worker>" : filename);
    Frontend::Parser parser(sourceCode.get());
    auto ast = parser.parseProgram();
    if (parser.hasErrors()) return nullptr;

    Frontend::SyntaxChecker checker;
    if (!checker.check(ast.get())) return nullptr;

    Bytecode::BytecodeGenerator generator;
    auto chunk = generator.compile(ast.get());
    if (generator.hasErrors() || !chunk) return nullptr;

    auto* raw = chunk.get();
    compiledChunks_.push_back(std::move(chunk));
    return static_cast<void*>(const_cast<Bytecode::BytecodeChunk*>(raw));
}

void VM::execute(void* compiled) {
    if (!compiled) return;
    auto* chunk = static_cast<const Bytecode::BytecodeChunk*>(compiled);
    execute(chunk);
}

std::string VM::loadBundledScript(const std::string& url) {
    // File-system-based script loading for workers
    // Try url as a path relative to current module
    std::string path = url;
    if (!currentModulePath_.empty() && url[0] != '/') {
        size_t lastSlash = currentModulePath_.rfind('/');
        if (lastSlash != std::string::npos) {
            path = currentModulePath_.substr(0, lastSlash + 1) + url;
        }
    }
    std::ifstream file(path);
    if (!file.is_open()) return "";
    return std::string(std::istreambuf_iterator<char>(file),
                       std::istreambuf_iterator<char>());
}

void VM::runEventLoop() {
    if (eventLoop_) {
        eventLoop_->run();
    }
}

} // namespace Zepra::Runtime
