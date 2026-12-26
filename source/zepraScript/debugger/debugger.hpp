#pragma once

// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file debugger.hpp
 * @brief Pausing a VM's scripts: breakpoints, stepping, the paused stack
 *
 * A pause happens between two instructions, inside VM::run(): the debugger
 * calls its pause handler there and the script goes on when the handler
 * returns. The host's handler runs a nested event loop until the user says
 * how to go on (the browser), or answers at once (tests).
 *
 * A VM without a debugger, or whose debugger has nothing to look for, pays
 * nothing per instruction: VM::run() tests one word that also carries its
 * other rare conditions.
 */

#include "bytecode/debug_table.hpp"
#include "heap/roots.hpp"
#include "runtime/objects/value.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace Zepra::Bytecode { class BytecodeChunk; }
namespace Zepra::Runtime {
class VM;
struct VMCallFrame;
struct GeneratorFrame;
}

namespace Zepra::Debug {

using Runtime::Value;

/// How a paused script goes on
enum class StepMode {
    None,
    StepInto,   ///< to the next statement, in a function it calls too
    StepOver,   ///< to the next statement of this function (past an await too), or its caller
    StepOut,    ///< until this function returned
    Continue    ///< to the next breakpoint
};

class Debugger final : private Runtime::RootSource {
public:
    enum class Reason { DebuggerStatement, Breakpoint, Step };

    /// One frame of the paused stack, innermost first
    struct Frame {
        std::string function;   ///< "" for a script's top-level code
        std::string file;
        uint32_t line = 0;
    };
    struct Variable {
        std::string name;
        Value value;
        bool initialized = true;   ///< false: a let/const/class before its declaration ran
    };
    struct Scope {
        enum class Kind {
            Local,     ///< the function's this, parameters and variables in scope there
            Closure,   ///< the variables it captured from the functions around it
            Script,    ///< top-level let, const and class of the page's scripts
        };
        Kind kind;
        std::vector<Variable> variables;
    };

    /// Attaches to `vm`, which must have no other debugger; detaches when destroyed
    explicit Debugger(Runtime::VM& vm);
    ~Debugger();
    Debugger(const Debugger&) = delete;
    Debugger& operator=(const Debugger&) = delete;

    /// Called when a script pauses; the script goes on when it returns, as
    /// resume() (or terminate()) said, else to the next breakpoint. It must
    /// not throw. Without a handler nothing pauses.
    using PauseHandler = std::function<void(Reason)>;
    void setPauseHandler(PauseHandler handler);

    // ---- Breakpoints: by source name (BytecodeChunk::sourceName) and line ----

    /// Stops at the first statement on `line`, in each function that has one there
    void setBreakpoint(const std::string& file, uint32_t line);
    void removeBreakpoint(const std::string& file, uint32_t line);
    void clearBreakpoints();
    /// The lines of `source` a breakpoint can stop on, ascending; none when
    /// it does not parse. Compiles it, without running anything.
    static std::vector<uint32_t> breakableLines(const std::string& source, uint32_t firstLine = 1,
                                                bool module = false);

    /// Sources whose name starts with `prefix` are the host's own: no
    /// breakpoint or step stops in them, a step goes on to the page's code
    void ignoreSources(std::string prefix) { ignored_ = std::move(prefix); forgetChunks(); }

    // ---- While paused ----

    bool paused() const { return paused_; }
    /// How the script goes on once the handler returns
    void resume(StepMode mode) { next_ = mode; }
    /// Ends the script instead of going on (its page is closing): it unwinds
    /// with an error no script can catch, and nothing pauses until it did
    void terminate() { terminate_ = true; }
    bool terminating() const { return terminate_; }

    std::vector<Frame> frames(size_t limit = 256) const;
    /// What frame `index` of frames() can see. Values are live: read them
    /// before the script goes on, and hold them in no C++ after that.
    std::vector<Scope> scopes(size_t index) const;
    static constexpr size_t kMaxScopeVariables = 500;   ///< of one scope

    /// Pauses nothing while one lives (a console line run by a paused page)
    class Mute {
    public:
        explicit Mute(Debugger* debugger) : debugger_(debugger) { if (debugger_) { ++debugger_->muted_; debugger_->rearm(); } }
        ~Mute() { if (debugger_) { --debugger_->muted_; debugger_->rearm(); } }
        Mute(const Mute&) = delete;
        Mute& operator=(const Mute&) = delete;
    private:
        Debugger* debugger_;
    };

private:
    friend class Runtime::VM;
    // Called by the VM
    void onInstruction();                          // before one, while armed
    void onDebuggerStatement();                    // running one
    void onSuspend(Runtime::GeneratorFrame* body); // an await or yield, while armed
    void onRunEnded();                             // no script is on the stack
    void detach();                                 // the VM is going

    void traceRoots(Runtime::Tracer& tracer) const override;

    /// A frame with where it is: chunk and the offset of the instruction it is at
    struct Position {
        const Runtime::VMCallFrame* frame;
        const Bytecode::BytecodeChunk* chunk;
        size_t offset;
        size_t stackEnd;   ///< the first slot past its own
    };
    std::vector<Position> positions(size_t limit) const;

    enum StopFlag : uint8_t { kStop = 1, kBreak = 2 };
    struct ChunkInfo {
        std::vector<uint8_t> flags;   // by code offset; empty: nothing to stop at
        bool ignored = false;         // the host's own code (ignoreSources)
    };
    const ChunkInfo& infoFor(const Bytecode::BytecodeChunk& chunk);
    void forgetChunks();
    void rearm();
    void clearStep();
    void pause(Reason reason, size_t offset);

    Runtime::VM* vm_;
    PauseHandler handler_;
    std::string ignored_;
    std::map<std::string, std::set<uint32_t>> breakpoints_;
    std::unordered_map<uint32_t, ChunkInfo> chunks_;   // by BytecodeChunk::debugId
    uint32_t lastChunk_ = 0;
    const ChunkInfo* lastInfo_ = nullptr;

    bool paused_ = false;
    bool terminate_ = false;
    unsigned muted_ = 0;
    size_t pausedAt_ = 0;     // offset in the innermost chunk
    StepMode next_ = StepMode::Continue;

    // The step under way
    StepMode step_ = StepMode::None;
    size_t stepDepth_ = 0;    // call depth of the frame it started in
    std::string stepFile_;
    uint32_t stepLine_ = 0;
    // A step over an await: goes on when this body does. Its owner is a root.
    Runtime::GeneratorFrame* awaiting_ = nullptr;
    const Runtime::GCCell* awaitingOwner_ = nullptr;
    // The statement a pause was at, until its first instruction ran: a
    // `debugger` stepped onto does not pause twice
    size_t seenAt_ = SIZE_MAX;
    uint32_t seenChunk_ = 0;
};

} // namespace Zepra::Debug
