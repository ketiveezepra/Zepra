// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file debugger.cpp
 * @brief Pausing a VM's scripts: breakpoints, stepping, the paused stack
 */

#include "debugger/debugger.hpp"

#include "bytecode/bytecode_generator.hpp"
#include "frontend/parser.hpp"
#include "frontend/source_code.hpp"
#include "frontend/syntax_checker.hpp"
#include "heap/heap.hpp"
#include "runtime/execution/Sandbox.h"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/function.hpp"

#include <algorithm>
#include <chrono>
#include <optional>
#include <unordered_set>

namespace Zepra::Debug {

using Bytecode::BytecodeChunk;
using Runtime::VM;
using Runtime::VMCallFrame;

Debugger::Debugger(VM& vm) : vm_(&vm) { vm.debugger_ = this; }

Debugger::~Debugger() { detach(); }

void Debugger::detach() {
    if (!vm_) return;
    vm_->debuggerArmed_ = false;
    vm_->debugger_ = nullptr;
    vm_ = nullptr;
    clearStep();
}

void Debugger::setPauseHandler(PauseHandler handler) {
    handler_ = std::move(handler);
    rearm();
}

void Debugger::rearm() {
    if (!vm_) return;
    vm_->debuggerArmed_ = handler_ && !paused_ && !terminate_ && muted_ == 0 &&
                          (step_ != StepMode::None || !breakpoints_.empty());
}

void Debugger::clearStep() {
    step_ = StepMode::None;
    awaiting_ = nullptr;
    awaitingOwner_ = nullptr;
}

void Debugger::traceRoots(Runtime::Tracer& tracer) const { tracer.cell(awaitingOwner_); }

// =============================================================================
// Breakpoints
// =============================================================================

void Debugger::setBreakpoint(const std::string& file, uint32_t line) {
    breakpoints_[file].insert(line);
    forgetChunks();
    rearm();
}

void Debugger::removeBreakpoint(const std::string& file, uint32_t line) {
    auto it = breakpoints_.find(file);
    if (it == breakpoints_.end()) return;
    it->second.erase(line);
    if (it->second.empty()) breakpoints_.erase(it);
    forgetChunks();
    rearm();
}

void Debugger::clearBreakpoints() {
    breakpoints_.clear();
    forgetChunks();
    rearm();
}

std::vector<uint32_t> Debugger::breakableLines(const std::string& source, uint32_t firstLine, bool module) {
    std::vector<uint32_t> lines;
    auto code = Frontend::SourceCode::fromString(source, "<breakpoints>");
    using Goal = Frontend::Parser::Goal;
    Frontend::Parser parser(code.get(), module ? Goal::Module : Goal::Script);
    auto program = parser.parseProgram();
    if (parser.hasErrors()) return lines;
    Bytecode::BytecodeGenerator generator;
    generator.setSource("", firstLine);
    generator.collectBreakableLines(&lines);
    if (module) generator.compileModule(program.get());
    else generator.compile(program.get());
    if (generator.hasErrors()) return {};
    std::sort(lines.begin(), lines.end());
    lines.erase(std::unique(lines.begin(), lines.end()), lines.end());
    return lines;
}

void Debugger::forgetChunks() {
    chunks_.clear();
    lastChunk_ = 0;
    lastInfo_ = nullptr;
}

const Debugger::ChunkInfo& Debugger::infoFor(const BytecodeChunk& chunk) {
    const uint32_t id = chunk.debugId();
    if (id == lastChunk_) return *lastInfo_;
    auto [it, added] = chunks_.try_emplace(id);
    if (added) {
        it->second.ignored = !ignored_.empty() && chunk.sourceName().rfind(ignored_, 0) == 0;
        // Without a step only chunks of a source with breakpoints matter
        auto lines = breakpoints_.find(chunk.sourceName());
        if (!it->second.ignored && (step_ != StepMode::None || lines != breakpoints_.end())) {
            bool any = false;
            std::vector<uint8_t> flags(chunk.code().size(), 0);
            for (const auto& stop : chunk.debugTable().stops()) {
                if (stop.offset >= flags.size()) continue;
                const bool breaks = stop.breakable && lines != breakpoints_.end() && lines->second.count(stop.line);
                flags[stop.offset] = static_cast<uint8_t>(kStop | (breaks ? kBreak : 0));
                any = any || breaks || step_ != StepMode::None;
            }
            if (any) it->second.flags = std::move(flags);
        }
    }
    lastChunk_ = id;
    lastInfo_ = &it->second;   // map nodes stay where they are
    return it->second;
}

// =============================================================================
// Where to pause
// =============================================================================

void Debugger::onInstruction() {
    if (paused_ || muted_) return;
    const BytecodeChunk& chunk = *vm_->chunk_;
    const size_t at = vm_->ip_;
    const ChunkInfo& info = infoFor(chunk);
    const uint8_t flags = at < info.flags.size() ? info.flags[at] : 0;
    const size_t depth = vm_->callDepth();

    if (awaiting_ && vm_->currentGenerator_ == awaiting_ && depth == awaiting_->frameDepth) {
        // The body a step waited for goes on: so does the step, from this frame
        awaiting_ = nullptr;
        awaitingOwner_ = nullptr;
        stepDepth_ = depth;
    }
    const bool stepping = step_ != StepMode::None && !awaiting_;

    if (flags & kBreak) {
        // Stepping over `list.map(x => x + 1)` does not stop in the arrow
        // for the breakpoint on that very line
        const bool ownLine = stepping && step_ == StepMode::StepOver && depth > stepDepth_ &&
                             chunk.lineAt(at) == stepLine_ && chunk.sourceName() == stepFile_;
        if (!ownLine) return pause(Reason::Breakpoint, at);
    }
    if (!stepping) return;

    if (depth < stepDepth_) {
        // The frame is gone. A caller that catches what it threw goes on in
        // its catch block; one it returned to is in the middle of a statement
        if (static_cast<Bytecode::Opcode>(chunk.at(at)) == Bytecode::Opcode::OP_CATCH) {
            stepDepth_ = depth;
            step_ = StepMode::StepOver;
            return;
        }
        if (info.ignored) {
            // Back in the host's code: on to whatever of the page runs next
            stepDepth_ = depth;
            step_ = StepMode::StepInto;
            return;
        }
        return pause(Reason::Step, flags & kStop ? at : at > 0 ? at - 1 : 0);
    }
    if (!(flags & kStop) || step_ == StepMode::StepOut) return;
    if (step_ == StepMode::StepInto || depth == stepDepth_) pause(Reason::Step, at);
}

void Debugger::onDebuggerStatement() {
    const size_t at = vm_->instructionStart_;
    const bool seen = seenAt_ == at && seenChunk_ == vm_->chunk_->debugId();
    seenAt_ = SIZE_MAX;
    if (seen || paused_ || muted_ || terminate_ || !handler_) return;
    pause(Reason::DebuggerStatement, at);
}

// The stepped frame pauses itself at an await: the step waits with it. (A
// generator's yield is a return to whoever called next().)
void Debugger::onSuspend(Runtime::GeneratorFrame* body) {
    if (step_ == StepMode::None || step_ == StepMode::StepOut || awaiting_) return;
    if (!body->isAsync || !body->owner || body->frameDepth != stepDepth_) return;
    if (vm_->callDepth() != stepDepth_) return;
    step_ = StepMode::StepOver;
    awaiting_ = body;
    awaitingOwner_ = body->owner;
}

// Nothing left to step through: a later task is not part of the step
void Debugger::onRunEnded() {
    seenAt_ = SIZE_MAX;
    if (terminate_) terminate_ = false;
    else if (step_ == StepMode::None || awaiting_) return;
    clearStep();
    forgetChunks();
    rearm();
}

void Debugger::pause(Reason reason, size_t offset) {
    if (!handler_ || terminate_) return;
    clearStep();
    paused_ = true;
    pausedAt_ = offset;
    next_ = StepMode::Continue;
    rearm();

    const BytecodeChunk* const chunk = vm_->chunk_;
    const uint32_t chunkId = chunk->debugId();
    {
        // The event loop goes on inside the handler, with no script of ours
        // running. It may collect if this is a GC safepoint; elsewhere a
        // builtin below may hold a value nobody else does.
        struct Running {
            VM* saved = VM::currentVM_;
            size_t hosted = VM::hostedInScript_;
            Running() { VM::currentVM_ = nullptr; VM::hostedInScript_ = 0; }
            ~Running() { VM::currentVM_ = saved; VM::hostedInScript_ = hosted; }
        } running;
        std::optional<Runtime::CellHeap::Hold> hold;
        if (vm_->runDepth_ != vm_->safepointRunDepth_) hold.emplace();
        const auto since = std::chrono::steady_clock::now();
        handler_(reason);
        if (vm_->resourceMonitor_) vm_->resourceMonitor_->excludeTime(std::chrono::steady_clock::now() - since);
    }
    paused_ = false;
    if (terminate_) {
        rearm();
        vm_->terminationRequested_ = true;
        throw Runtime::SecurityError(Runtime::SecurityError::Type::Timeout, "Stopped by the debugger");
    }
    // A console line run meanwhile left its own mark
    vm_->terminationRequested_ = false;

    if (offset == vm_->ip_) {
        seenAt_ = offset;
        seenChunk_ = chunkId;
    }
    if (next_ == StepMode::StepInto || next_ == StepMode::StepOver || next_ == StepMode::StepOut) {
        step_ = next_;
        stepDepth_ = vm_->callDepth();
        stepFile_ = chunk->sourceName();
        stepLine_ = chunk->lineAt(offset);
        forgetChunks();   // decoded for breakpoints only
    }
    rearm();
}

// =============================================================================
// The paused stack
// =============================================================================

std::vector<Debugger::Position> Debugger::positions(size_t limit) const {
    std::vector<Position> all;
    if (!paused_) return all;
    const BytecodeChunk* chunk = vm_->chunk_;
    size_t offset = pausedAt_;
    size_t stackEnd = vm_->stack_.size();
    auto visit = [&](const VMCallFrame& frame) {
        if (all.size() >= limit) return;
        all.push_back({&frame, chunk, offset, stackEnd});
        chunk = frame.savedChunk;
        offset = frame.callerIP > 0 ? frame.callerIP - 1 : 0;   // in the call that is running
        stackEnd = frame.slotBase;
    };
    for (size_t i = vm_->heapDepth_; i-- > 0;) visit(vm_->heapStack_[i]);
    for (size_t i = vm_->nativeDepth_; i-- > 0;) visit(vm_->nativeStack_[i]);
    return all;
}

std::vector<Debugger::Frame> Debugger::frames(size_t limit) const {
    std::vector<Frame> frames;
    for (const Position& at : positions(limit)) {
        Frame frame;
        if (at.frame->function) {
            frame.function = at.frame->function->name().empty() ? "<anonymous>" : at.frame->function->name();
        }
        if (at.chunk) {
            frame.file = at.chunk->sourceName();
            frame.line = at.chunk->lineAt(at.offset);
        }
        frames.push_back(std::move(frame));
    }
    return frames;
}

std::vector<Debugger::Scope> Debugger::scopes(size_t index) const {
    std::vector<Scope> scopes;
    const auto stack = positions(index + 1);
    if (index >= stack.size()) return scopes;
    const Position& at = stack[index];
    auto variable = [](const std::string& name, const Value& value) {
        return value.isUninitialized() ? Variable{name, Value::undefined(), false} : Variable{name, value};
    };

    if (at.chunk) {
        Scope local{Scope::Kind::Local, {}};
        const auto names = at.chunk->debugTable().localsAt(at.offset);
        // An inner block's variable hides an outer one of the same name
        std::unordered_set<std::string> seen;
        for (size_t slot = names.size(); slot-- > 0;) {
            const size_t place = at.frame->slotBase + slot;
            if (names[slot].empty() || place >= at.stackEnd || !seen.insert(names[slot]).second) continue;
            const Value& value = vm_->stack_[place];
            if (names[slot] == "arguments" && value.isUndefined()) continue;   // made only when it is used
            local.variables.push_back(variable(names[slot], value));
        }
        std::reverse(local.variables.begin(), local.variables.end());
        if (local.variables.size() > kMaxScopeVariables) local.variables.resize(kMaxScopeVariables);
        if (!local.variables.empty()) scopes.push_back(std::move(local));
    }
    if (at.chunk && at.frame->function) {
        Scope closure{Scope::Kind::Closure, {}};
        const auto names = at.chunk->debugTable().upvalueNames();
        for (size_t i = 0; i < names.size() && closure.variables.size() < kMaxScopeVariables; i++) {
            if (names[i].empty() || names[i][0] == ' ') continue;
            if (const auto* upvalue = at.frame->function->upvalue(i)) closure.variables.push_back(variable(names[i], upvalue->get()));
        }
        if (!closure.variables.empty()) scopes.push_back(std::move(closure));
    }
    Scope script{Scope::Kind::Script, {}};
    for (const auto& [name, global] : vm_->lexicalGlobals_) script.variables.push_back({name, global.value, global.initialized});
    std::sort(script.variables.begin(), script.variables.end(),
              [](const Variable& a, const Variable& b) { return a.name < b.name; });
    if (script.variables.size() > kMaxScopeVariables) script.variables.resize(kMaxScopeVariables);
    if (!script.variables.empty()) scopes.push_back(std::move(script));
    return scopes;
}

} // namespace Zepra::Debug
