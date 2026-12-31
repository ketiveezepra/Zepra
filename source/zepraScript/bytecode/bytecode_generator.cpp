// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file bytecode_generator.cpp
 * @brief AST to bytecode compiler implementation
 *
 * Frame model: every local is a stack slot of its function's frame, in
 * declaration order. Slot 0 is the receiver, parameters follow, then
 * `arguments` (non-arrow functions), then the function's hoisted `var` and
 * function bindings. Block-scoped bindings and compiler temporaries are
 * pushed where they are declared and popped when their block ends, so at
 * every statement boundary the operand stack holds exactly the locals.
 * The top-level script binds `var`, functions and top-level let/const as
 * globals; its blocks get locals like any function.
 */

#include "utils/native_stack.hpp"
#include "runtime/execution/js_error.hpp"
#include "runtime/builtins_api/bigint_object.hpp"
#include "bytecode/bytecode_generator.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include "runtime/objects/object.hpp"
#include "runtime/objects/function.hpp"
#include <iostream>
#include <iomanip>
#include <cstdio>
#include <cstdlib>
#include "frontend/parser.hpp"
#include "frontend/source_code.hpp"

namespace Zepra::Bytecode {

// BytecodeChunk implementation
void BytecodeChunk::write(uint8_t byte, uint32_t line) {
    if (lineRuns_.empty() || lineRuns_.back().line != line) {
        lineRuns_.push_back({static_cast<uint32_t>(code_.size()), line});
    }
    code_.push_back(byte);
}

void BytecodeChunk::write(Opcode op, uint32_t line) {
    write(static_cast<uint8_t>(op), line);
}

void BytecodeChunk::writeShort(uint16_t value, uint32_t line) {
    write(static_cast<uint8_t>((value >> 8) & 0xFF), line);
    write(static_cast<uint8_t>(value & 0xFF), line);
}

void BytecodeChunk::finish() {
    std::unordered_map<std::string, size_t>().swap(stringConstants_);
    std::unordered_map<uint64_t, size_t>().swap(numberConstants_);
    std::vector<size_t>().swap(simpleConstants_);
    code_.shrink_to_fit();
    constants_.shrink_to_fit();
    lineRuns_.shrink_to_fit();
    debug_.finish();
}

uint32_t BytecodeChunk::debugId() const {
    static std::atomic<uint32_t> last{0};   // workers' threads have chunks of their own
    if (!debugId_) debugId_ = ++last;
    return debugId_;
}

size_t BytecodeChunk::memoryBytes() const {
    size_t bytes = sizeof(*this) + code_.capacity() + constants_.capacity() * sizeof(Runtime::Value) +
                   lineRuns_.capacity() * sizeof(LineRun) + calleeNames_.capacity() * sizeof(calleeNames_[0]) +
                   debug_.memoryBytes();
    for (const auto& entry : calleeNames_) {
        if (entry.second.capacity() > 15) bytes += entry.second.capacity() + 1;   // not in the string itself
    }
    return bytes;
}

size_t BytecodeChunk::addConstant(Runtime::Value value) {
    // Strings and numbers are de-duplicated through indexes; numbers by bit
    // pattern so that 0 and -0 stay distinct. Functions are never shared.
    if (value.isString()) {
        return stringConstant(static_cast<Runtime::String*>(value.asObject())->value(), value);
    }
    if (value.isNumber()) {
        double d = value.asNumber();
        uint64_t bits;
        std::memcpy(&bits, &d, sizeof bits);
        auto it = numberConstants_.find(bits);
        if (it != numberConstants_.end()) return it->second;
        constants_.push_back(value);
        numberConstants_.emplace(bits, constants_.size() - 1);
        return constants_.size() - 1;
    }
    if (value.isBoolean() || value.isNull() || value.isUndefined()) {
        for (size_t index : simpleConstants_) {
            const auto& existing = constants_[index];
            if (existing.type() != value.type()) continue;
            if (!value.isBoolean() || existing.asBoolean() == value.asBoolean()) return index;
        }
        constants_.push_back(value);
        simpleConstants_.push_back(constants_.size() - 1);
        return constants_.size() - 1;
    }
    constants_.push_back(value);
    return constants_.size() - 1;
}

bool BytecodeChunk::findStringConstant(const std::string& text, size_t& index) const {
    auto it = stringConstants_.find(text);
    if (it == stringConstants_.end()) return false;
    index = it->second;
    return true;
}

size_t BytecodeChunk::stringConstant(const std::string& text, Runtime::Value existing) {
    auto it = stringConstants_.find(text);
    if (it != stringConstants_.end()) return it->second;
    constants_.push_back(existing.isString() ? existing
                                             : Runtime::Value::string(new Runtime::String(text)));
    stringConstants_.emplace(text, constants_.size() - 1);
    return constants_.size() - 1;
}

// Jump operands are 32-bit (big-endian), so a function or script of any
// size can jump over its code (YouTube's main module is 10 MB of bytecode)
void BytecodeChunk::patchJump(size_t offset) {
    size_t jump = currentOffset() - offset - 4;
    code_[offset] = (jump >> 24) & 0xFF;
    code_[offset + 1] = (jump >> 16) & 0xFF;
    code_[offset + 2] = (jump >> 8) & 0xFF;
    code_[offset + 3] = jump & 0xFF;
}

uint32_t BytecodeChunk::lineAt(size_t offset) const {
    if (offset >= code_.size() || lineRuns_.empty()) return 0;
    // The last run starting at or before offset
    auto run = std::upper_bound(lineRuns_.begin(), lineRuns_.end(), offset,
                                [](size_t value, const LineRun& r) { return value < r.offset; });
    return run == lineRuns_.begin() ? 0 : std::prev(run)->line;
}

const std::string& BytecodeChunk::sourceName() const {
    static const std::string none;
    return sourceName_ ? *sourceName_ : none;
}

void BytecodeChunk::disassemble(const std::string& name) const {
    std::cout << "== " << name << " ==\n";
    for (size_t offset = 0; offset < code_.size();) {
        offset = disassembleInstruction(offset);
    }
}

size_t BytecodeChunk::disassembleInstruction(size_t offset) const {
    std::cout << std::setw(4) << std::setfill('0') << offset << " ";
    if (offset > 0 && lineAt(offset) == lineAt(offset - 1)) {
        std::cout << "   | ";
    } else {
        std::cout << std::setw(4) << lineAt(offset) << " ";
    }

    Opcode op = static_cast<Opcode>(code_[offset]);
    std::cout << opcodeName(op);
    if (op == Opcode::OP_CLOSURE && offset + 5 < code_.size()) {
        size_t upvalues = (code_[offset + 3] << 8) | code_[offset + 4];
        std::cout << " fn=" << ((code_[offset + 1] << 8) | code_[offset + 2])
                  << " upvalues=" << upvalues << "\n";
        return offset + 5 + upvalues * 3;
    }
    int operandBytes = opcodeOperandCount(op);
    for (int i = 1; i <= operandBytes && offset + i < code_.size(); i++) {
        std::cout << " " << static_cast<int>(code_[offset + i]);
    }
    std::cout << "\n";
    return offset + 1 + operandBytes;
}

namespace {

// Parameters before the first one with a default or rest: the function's
// `length`.
size_t expectedArgumentCount(const std::vector<Frontend::FunctionParam>& params) {
    size_t count = 0;
    for (const auto& param : params) {
        if (param.rest || param.defaultValue) break;
        ++count;
    }
    return count;
}

bool isLoopStatement(const Frontend::Statement* stmt) {
    switch (stmt->type()) {
        case Frontend::NodeType::WhileStatement:
        case Frontend::NodeType::DoWhileStatement:
        case Frontend::NodeType::ForStatement:
        case Frontend::NodeType::ForInStatement:
        case Frontend::NodeType::ForOfStatement:
            return true;
        default:
            return false;
    }
}

const std::string* identifierName(const Frontend::Expression* expr) {
    if (!expr || expr->type() != Frontend::NodeType::Identifier) return nullptr;
    return &static_cast<const Frontend::IdentifierExpr*>(expr)->name();
}

// Name of a non-computed property key: identifier, string or number literal.
bool staticPropertyKey(const Frontend::Expression* key, std::string& out) {
    if (const std::string* name = identifierName(key)) {
        out = *name;
        return true;
    }
    if (key && key->type() == Frontend::NodeType::Literal) {
        const auto& value = static_cast<const Frontend::LiteralExpr*>(key)->value();
        if (std::holds_alternative<std::string>(value)) {
            out = std::get<std::string>(value);
            return true;
        }
        if (std::holds_alternative<double>(value)) {
            out = Runtime::Value::number(std::get<double>(value)).toString();
            return true;
        }
        if (std::holds_alternative<Frontend::BigIntLiteral>(value)) {   // { 1n: x } is "1"
            Runtime::BigInt big;
            Runtime::BigInt::parse(std::get<Frontend::BigIntLiteral>(value).digits, big);
            out = big.toString(10);
            return true;
        }
    }
    return false;
}

// Whether evaluating `expr`, or a closure it makes, may use one of `names`.
// Never false when it does; true for a function too large to look into, by
// its source length alone, so that a lazy compile, which jumps over deferred
// functions, answers as the first compile did.
bool mayUse(const Frontend::Expression* expr, const std::vector<std::string>& names) {
    using Frontend::NodeType;
    if (!expr || names.empty()) return false;
    auto use = [&](const Frontend::Expression* e) { return mayUse(e, names); };
    auto anyUses = [&](const std::vector<Frontend::ExprPtr>& list) {
        return std::any_of(list.begin(), list.end(), [&](const auto& e) { return use(e.get()); });
    };
    auto isSmall = [](const Frontend::SourceText& text) { return text.valid() && text.end - text.start < kSkippableBytes; };
    switch (expr->type()) {
        case NodeType::Literal:
        case NodeType::ThisExpression:
        case NodeType::SuperExpression:
        case NodeType::TaggedTemplateExpression:   // the strings array only
            return false;
        case NodeType::Identifier: {
            const auto& name = static_cast<const Frontend::IdentifierExpr*>(expr)->name();
            return std::find(names.begin(), names.end(), name) != names.end();
        }
        case NodeType::BinaryExpression: {
            const auto* e = static_cast<const Frontend::BinaryExpr*>(expr);
            return use(e->left()) || use(e->right());
        }
        case NodeType::LogicalExpression: {
            const auto* e = static_cast<const Frontend::LogicalExpr*>(expr);
            return use(e->left()) || use(e->right());
        }
        case NodeType::UnaryExpression: return use(static_cast<const Frontend::UnaryExpr*>(expr)->argument());
        case NodeType::UpdateExpression: return use(static_cast<const Frontend::UpdateExpr*>(expr)->argument());
        case NodeType::AwaitExpression: return use(static_cast<const Frontend::AwaitExpr*>(expr)->argument());
        case NodeType::SpreadElement: return use(static_cast<const Frontend::SpreadExpr*>(expr)->argument());
        case NodeType::ConditionalExpression: {
            const auto* e = static_cast<const Frontend::ConditionalExpr*>(expr);
            return use(e->test()) || use(e->consequent()) || use(e->alternate());
        }
        case NodeType::MemberExpression: {
            const auto* e = static_cast<const Frontend::MemberExpr*>(expr);
            return use(e->object()) || (e->isComputed() && use(e->property()));
        }
        case NodeType::CallExpression: {
            const auto* e = static_cast<const Frontend::CallExpr*>(expr);
            return use(e->callee()) || anyUses(e->arguments());
        }
        case NodeType::NewExpression: {
            const auto* e = static_cast<const Frontend::NewExpr*>(expr);
            return use(e->callee()) || anyUses(e->arguments());
        }
        case NodeType::ArrayExpression: return anyUses(static_cast<const Frontend::ArrayExpr*>(expr)->elements());
        case NodeType::TemplateLiteral: return anyUses(static_cast<const Frontend::TemplateLiteralExpr*>(expr)->expressions());
        case NodeType::ObjectExpression: {
            const auto& properties = static_cast<const Frontend::ObjectExpr*>(expr)->properties();
            return std::any_of(properties.begin(), properties.end(), [&](const auto& property) {
                return (property.computed && use(property.key.get())) || use(property.value.get());
            });
        }
        case NodeType::FunctionExpression: {
            const auto* fn = static_cast<const Frontend::FunctionExpr*>(expr);
            return !isSmall(fn->sourceText()) || !fn->params().empty() || !fn->body() || !fn->body()->body().empty();
        }
        case NodeType::ArrowFunction: {
            const auto* fn = static_cast<const Frontend::ArrowFunctionExpr*>(expr);
            if (!isSmall(fn->sourceText())) return true;
            for (const auto& param : fn->params()) {
                if (param.defaultValue || param.pattern->type() != NodeType::Identifier) return true;
            }
            if (fn->hasExpressionBody()) return use(fn->expressionBody());
            return !fn->blockBody() || !fn->blockBody()->body().empty();
        }
        default:   // assignments, classes, yield
            return true;
    }
}

// Whether binding `target` (a name or a pattern) may use one of the names in
// `unbound`, which loses each name as it is bound
bool bindingMayUse(const Frontend::Expression* target, std::vector<std::string>& unbound) {
    using Frontend::NodeType;
    if (!target) return false;
    switch (target->type()) {
        case NodeType::Identifier: {
            const auto& name = static_cast<const Frontend::IdentifierExpr*>(target)->name();
            unbound.erase(std::remove(unbound.begin(), unbound.end(), name), unbound.end());
            return false;
        }
        case NodeType::AssignmentPattern: {
            const auto* p = static_cast<const Frontend::AssignmentPatternExpr*>(target);
            return mayUse(p->right(), unbound) || bindingMayUse(p->left(), unbound);
        }
        case NodeType::RestElement:
            return bindingMayUse(static_cast<const Frontend::RestElem*>(target)->argument(), unbound);
        case NodeType::ObjectPattern: {
            const auto* p = static_cast<const Frontend::ObjectPatternExpr*>(target);
            for (const auto& property : p->properties()) {
                if (property.computed && mayUse(property.key.get(), unbound)) return true;
                if (bindingMayUse(property.value.get(), unbound)) return true;
            }
            return bindingMayUse(p->rest(), unbound);
        }
        case NodeType::ArrayPattern: {
            const auto* p = static_cast<const Frontend::ArrayPatternExpr*>(target);
            for (const auto& element : p->elements()) {
                if (bindingMayUse(element.get(), unbound)) return true;
            }
            return bindingMayUse(p->rest(), unbound);
        }
        default:
            return true;
    }
}

bool hasSpread(const std::vector<Frontend::ExprPtr>& items) {
    for (const auto& item : items) {
        if (item && item->type() == Frontend::NodeType::SpreadElement) return true;
    }
    return false;
}

} // namespace

// BytecodeGenerator implementation
BytecodeGenerator::BytecodeGenerator() {
}

void BytecodeGenerator::setSource(const std::string& name, uint32_t firstLine, bool mutedErrors) {
    mutedErrors_ = mutedErrors;
    sourceName_ = name.empty() ? nullptr : std::make_shared<const std::string>(name);
    lineOffset_ = firstLine > 0 ? firstLine - 1 : 0;
}

// Lazy compilation's check (the end of this file)
static bool lazyVerifyEnabled();
static std::shared_ptr<const LazyFunction::Fingerprint> fingerprintOf(const BytecodeChunk& chunk);

// A directive prologue containing "use strict"
static bool hasUseStrict(const std::vector<Frontend::StmtPtr>& body) {
    for (const auto& stmt : body) {
        if (stmt->type() != Frontend::NodeType::ExpressionStatement) return false;
        const auto* expr = static_cast<const Frontend::ExprStmt*>(stmt.get())->expression();
        if (!expr || expr->type() != Frontend::NodeType::Literal) return false;
        const auto* literal = static_cast<const Frontend::LiteralExpr*>(expr);
        if (!literal->isString()) return false;
        if (literal->asString() == "use strict") return true;
    }
    return false;
}

std::unique_ptr<BytecodeChunk> BytecodeGenerator::compile(const Frontend::Program* program) {
    CompilerState mainState;
    mainState.functionName = "<script>";
    mainState.isScript = true;
    mainState.strict = hasUseStrict(program->body()) || (directEval_ && directEval_->strict);
    // Eval code (ECMA-262 19.2.1.3 EvalDeclarationInstantiation) differs from
    // a script in three ways: its let, const and class names are its own,
    // strict eval code keeps its vars and functions to itself as well, and
    // the vars and functions it does declare globally can be deleted
    const bool evalCode = evalCode_;
    const bool ownVars = evalCode && mainState.strict;
    mainState.chunk.setEvalCode(evalCode);
    mainState.chunk.setStrict(mainState.strict);
    mainState.localVars = ownVars;
    current_ = &mainState;
    // A direct eval's code runs as a function called without arguments, in
    // which the names around the call are captured variables
    if (directEval_) {
        mainState.enclosing = evalCaller_;
        mainState.isEvalCode = true;
        mainState.evalVarMode = ownVars ? 'N' : directEval_->varMode;
        mainState.evalVarScope = directEval_->varScope;
        addLocal(" receiver", true);
    }
    const bool functionVars = mainState.isEvalCode && mainState.evalVarMode == 'F';

    const auto& body = program->body();
    // Its top-level let/const/class names are declared first, in their
    // temporal dead zone until their declaration runs (a name an earlier
    // script declared the same way stops the script before anything runs)
    std::vector<std::string> lexicalNames;
    for (const auto& stmt : body) {
        if (stmt->type() == Frontend::NodeType::VariableDeclaration) {
            const auto* decl = static_cast<const Frontend::VariableDecl*>(stmt.get());
            if (decl->kind() == Frontend::VariableDecl::Kind::Var) continue;
            for (const auto& declarator : decl->declarators()) {
                collectPatternNames(declarator.id.get(), lexicalNames);
            }
        } else if (stmt->type() == Frontend::NodeType::ClassDeclaration) {
            lexicalNames.push_back(static_cast<const Frontend::ClassDecl*>(stmt.get())->name());
        }
    }

    // `var` names and top-level function declarations
    std::vector<std::string> varNames;
    std::vector<std::string> functionNames;
    for (const auto& stmt : body) {
        collectVarNames(stmt.get(), varNames);
        if (stmt->type() == Frontend::NodeType::FunctionDeclaration) {
            functionNames.push_back(static_cast<const Frontend::FunctionDecl*>(stmt.get())->name());
        }
    }
    const auto holds = [](const std::vector<std::string>& names, const std::string& name) {
        return std::find(names.begin(), names.end(), name) != names.end();
    };

    // Annex B.3.3.2 / B.3.3.3: sloppy code's functions in blocks
    std::vector<const Frontend::FunctionDecl*> blockFunctions;
    if (!mainState.strict) {
        std::vector<const Frontend::Statement*> statements;
        statements.reserve(body.size());
        for (const auto& stmt : body) statements.push_back(stmt.get());
        std::vector<std::string> blocked;
        if (directEval_) blocked.assign(directEval_->names.lexical.begin(), directEval_->names.lexical.end());
        collectBlockFunctionsOf(statements, false, blocked, blockFunctions);
        for (const auto* decl : blockFunctions) mainState.blockFunctions.insert(decl);
    }

    if (directEval_ && !ownVars) {
        // EvalDeclarationInstantiation step 3.d: a var may not pass a let,
        // const or class of its name on its way out
        for (const auto* names : {&varNames, &functionNames}) {
            for (const auto& name : *names) {
                if (directEval_->names.lexical.count(name)) error("Identifier '" + name + "' has already been declared");
            }
        }
    }

    if (!evalCode) {
        // 16.1.7 step 3: the let/const/class names first
        for (const auto& name : lexicalNames) emitNameOperand(Opcode::OP_CHECK_GLOBAL_LEXICAL, name);
    }
    if (!ownVars && !functionVars) {
        // Every name is checked before any is declared: a script that cannot
        // declare one of them declares none (16.1.7 steps 3-10). A name both
        // let and var declared in this one script is an early error already.
        std::vector<std::string> checked;
        for (const auto& name : functionNames) {
            if (holds(checked, name)) continue;
            checked.push_back(name);
            emitNameOperand(Opcode::OP_CHECK_GLOBAL_FUNCTION, name);
        }
        for (const auto& name : varNames) {
            if (holds(checked, name)) continue;
            checked.push_back(name);
            emitNameOperand(Opcode::OP_CHECK_GLOBAL_VAR, name);
        }
    }
    if (!evalCode) {
        for (const auto& name : lexicalNames) emitNameOperand(Opcode::OP_DECLARE_LEXICAL, name);
    }
    if (functionVars) {
        for (const auto& name : varNames) declareEvalVar(name);
        for (const auto* decl : blockFunctions) declareEvalVar(decl->name());
    } else if (!ownVars) {
        std::vector<std::string> declared;
        for (const auto* decl : blockFunctions) {
            const std::string& name = decl->name();
            if (holds(varNames, name) || holds(functionNames, name) || holds(declared, name)) continue;
            declared.push_back(name);
            emitNameOperand(Opcode::OP_DECLARE_GLOBAL_BLOCK_FUNCTION, name);
        }
        // A script's `var` names exist (as undefined) before any of it runs
        for (const auto& name : varNames) {
            if (holds(declared, name)) continue;
            declared.push_back(name);
            emitNameOperand(Opcode::OP_DECLARE_GLOBAL, name);
        }
    }

    // The script's result is its completion value: the value of the last
    // expression statement that ran, kept in a slot below everything else
    // (`1; var x;` is 1, `try { 2 } catch {}` is 2)
    emitConstant(Runtime::Value::undefined());
    mainState.completionSlot = addTemporary("completion");

    if (evalCode) {
        // Eval code's own scope: its let/const/class, and strict code's vars
        beginScope();
        mainState.topLevelDepth = mainState.scopeDepth;
        if (ownVars) {
            const auto declareLocal = [&](const std::string& name) {
                if (current_->findLocal(name) >= 0) return;
                emitConstant(Runtime::Value::undefined());
                addLocal(name);
            };
            for (const auto& name : varNames) declareLocal(name);
            for (const auto& name : functionNames) declareLocal(name);
        }
        for (const auto& name : lexicalNames) reserveLexicalSlot(name);
    }
    hoistFunctionDeclarations(body);

    for (const auto& stmt : body) {
        if (stmt->type() == Frontend::NodeType::FunctionDeclaration) continue;  // Hoisted
        compileStatement(stmt.get());
    }
    if (evalCode) endScope();
    emitLocal(Opcode::OP_GET_LOCAL, mainState.completionSlot);
    emit(Opcode::OP_RETURN);

    current_ = nullptr;
    if (hasErrors()) {
        return nullptr;
    }
    stampSource(mainState.chunk);
    finishDebugTable(mainState, mainState.upvalueNames);
    evalUpvalues_ = std::move(mainState.upvalues);
    mainState.chunk.finish();
    return std::make_unique<BytecodeChunk>(std::move(mainState.chunk));
}

std::unique_ptr<BytecodeChunk> BytecodeGenerator::compileModule(const Frontend::Program* program) {
    CompilerState mainState;
    mainState.functionName = "<module>";
    mainState.isScript = true;
    mainState.strict = true;
    mainState.chunk.setStrict(true);
    current_ = &mainState;

    auto* fn = new Runtime::Function("<module>", 3, false, false, false);
    FunctionSource source;
    source.name = "<module>";
    source.moduleBody = &program->body();
    compileFunction(source, fn);  // Leaves the module function
    emit(Opcode::OP_RETURN);

    current_ = nullptr;
    moduleState_ = nullptr;
    moduleImports_.clear();
    if (hasErrors()) return nullptr;
    stampSource(mainState.chunk);
    mainState.chunk.finish();
    return std::make_unique<BytecodeChunk>(std::move(mainState.chunk));
}

BytecodeChunk* BytecodeGenerator::currentChunk() {
    return current_ ? &current_->chunk : nullptr;
}

// Emit helpers
void BytecodeGenerator::emit(uint8_t byte) {
    currentChunk()->write(byte, recordedLine());
}

void BytecodeGenerator::emit(Opcode op) {
    currentChunk()->write(op, recordedLine());
}

void BytecodeGenerator::emitShort(uint16_t value) {
    currentChunk()->writeShort(value, recordedLine());
}

size_t BytecodeGenerator::emitJump(Opcode op) {
    emit(op);
    for (int i = 0; i < 4; i++) emit(static_cast<uint8_t>(0xFF));
    return currentChunk()->currentOffset() - 4;
}

void BytecodeGenerator::patchJump(size_t offset) {
    if (currentChunk()->currentOffset() - offset - 4 > 0x7FFFFFFF) {
        error("Too much code to jump over (more than 2 GB of bytecode)");
        return;
    }
    currentChunk()->patchJump(offset);
}

void BytecodeGenerator::emitLoop(size_t loopStart) {
    emit(Opcode::OP_LOOP);
    size_t offset = currentChunk()->currentOffset() - loopStart + 4;
    if (offset > 0x7FFFFFFF) {
        error("Loop body too large (more than 2 GB of bytecode)");
    }
    emitShort(static_cast<uint16_t>(offset >> 16));
    emitShort(static_cast<uint16_t>(offset & 0xFFFF));
}

void BytecodeGenerator::emitArgCount(size_t count) {
    if (count > 255) {
        error("Too many arguments in one call (max 255)");
        count = 0;
    }
    emit(static_cast<uint8_t>(count));
}

void BytecodeGenerator::emitLocal(Opcode op, int slot) {
    emit(op);
    emitShort(static_cast<uint16_t>(slot));
}

size_t BytecodeGenerator::nameConstant(const std::string& name) {
    BytecodeChunk* chunk = currentChunk();
    size_t index;
    if (chunk->findStringConstant(name, index)) return index;
    return chunk->stringConstant(name, Runtime::Value::string(internedString(name)));
}

Runtime::String* BytecodeGenerator::internedString(const std::string& text) {
    auto [it, inserted] = internedStrings_.try_emplace(text, nullptr);
    if (inserted) it->second = new Runtime::String(text);
    return it->second;
}

void BytecodeGenerator::emitNameOperand(Opcode op, const std::string& name) {
    emitIndexed(op, nameConstant(name));
}

// `op` with a constant-pool index operand: u16, or OP_WIDE op u32 for a
// function with more than 65536 constants (YouTube's 10 MB module body)
void BytecodeGenerator::emitIndexed(Opcode op, size_t index) {
    if (index > 0xFFFF) {
        emit(Opcode::OP_WIDE);
        emit(op);
        emitShort(static_cast<uint16_t>(index >> 16));
        emitShort(static_cast<uint16_t>(index & 0xFFFF));
        return;
    }
    emit(op);
    emitShort(static_cast<uint16_t>(index));
}

void BytecodeGenerator::emitClosureOperands(Runtime::Function* fn, const std::vector<Upvalue>& upvalues) {
    size_t index = makeConstant(Runtime::Value::object(fn));
    emitIndexed(Opcode::OP_CLOSURE, index);
    emitShort(static_cast<uint16_t>(upvalues.size()));
    for (const auto& upvalue : upvalues) {
        emit(upvalue.isLocal ? uint8_t(1) : uint8_t(0));
        emitShort(upvalue.index);
    }
}

size_t BytecodeGenerator::makeConstant(Runtime::Value value) {
    size_t constant = currentChunk()->addConstant(value);
    return constant;
}

void BytecodeGenerator::emitConstant(Runtime::Value value) {
    size_t index = makeConstant(value);
    if (index <= 255) {
        emit(Opcode::OP_CONSTANT);
        emit(static_cast<uint8_t>(index));
    } else {
        emitIndexed(Opcode::OP_CONSTANT_LONG, index);
    }
}

// Scope management
void BytecodeGenerator::beginScope() {
    current_->scopeDepth++;
}

void BytecodeGenerator::endScope() {
    current_->scopeDepth--;

    // Pop locals that are going out of scope
    while (!current_->locals.empty() &&
           current_->locals.back().depth > current_->scopeDepth) {
        if (current_->locals.back().isIterator) {
            emitIteratorClose(current_->locals.back().isAsyncIterator);   // reached by break; a no-op at the end
        } else if (current_->locals.back().isCaptured) {
            emit(Opcode::OP_CLOSE_UPVALUE);
        } else {
            emit(Opcode::OP_POP);
        }
        current_->popLocal();
    }
}

void BytecodeGenerator::addLocal(const std::string& name, bool isConst) {
    if (current_->locals.size() >= 0xFFFF) {
        error("Too many local variables in one function (max 65535)");
    }
    Local local;
    local.name = name;
    local.depth = current_->scopeDepth;
    local.isConst = isConst;
    current_->pushLocal(std::move(local));
}

int BytecodeGenerator::addTemporary(const char* name) {
    addLocal(std::string(" ") + name);
    return static_cast<int>(current_->locals.size()) - 1;
}

int BytecodeGenerator::resolveLocal(const std::string& name) {
    const int slot = current_->findLocal(name);
    if (slot >= 0 && name == "arguments") current_->usesArguments = true;
    return slot;
}

int BytecodeGenerator::resolveUpvalue(const std::string& name) {
    return resolveUpvalueIn(current_, name);
}

// Finds `name` among the locals of the functions enclosing `state`, threading
// the capture through every function in between, and returns its index in
// state's upvalue list.
int BytecodeGenerator::resolveUpvalueIn(CompilerState* state, const std::string& name) {
    CompilerState* enclosing = state->enclosing;
    if (!enclosing) {
        // A lazily compiled function: its captures were settled, by name,
        // when its script compiled
        if (!state->lazyUpvalues) return -1;
        const auto& names = *state->lazyUpvalues;
        for (size_t i = 0; i < names.size(); i++) {
            if (names[i] == name) return static_cast<int>(i);
        }
        return -1;
    }

    const int slot = enclosing->findLocal(name);
    if (slot >= 0) {
        enclosing->locals[slot].isCaptured = true;
        if (name == "arguments") enclosing->usesArguments = true;
        const Local& captured = enclosing->locals[slot];
        const uint8_t immutable = !captured.isConst ? kMutable
                                  : captured.isFunctionName ? kImmutableFunctionName : kImmutableConst;
        return addUpvalue(state, static_cast<uint16_t>(slot), true, name, !captured.initialized, immutable);
    }

    int outer = resolveUpvalueIn(enclosing, name);
    if (outer == -1) return -1;
    return addUpvalue(state, static_cast<uint16_t>(outer), false, name, enclosing->checksUpvalue(outer),
                      enclosing->immutableUpvalue(outer));
}

int BytecodeGenerator::addUpvalue(CompilerState* state, uint16_t index, bool isLocal, const std::string& name,
                                  bool checked, uint8_t immutable) {
    const uint32_t key = static_cast<uint32_t>(index) | (isLocal ? 0x10000u : 0u);
    auto found = state->upvalueSlots.find(key);
    if (found != state->upvalueSlots.end()) return found->second;
    if (state->upvalues.size() >= 0xFFFF) {
        error("Too many captured variables in one function (max 65535)");
        return 0;
    }
    const auto position = static_cast<uint16_t>(state->upvalues.size());
    state->upvalues.push_back({index, isLocal});
    state->upvalueNames.push_back(name);
    if (checked) state->checkedUpvalues.push_back(position);
    if (immutable == kImmutableConst) state->constUpvalues.push_back(position);
    if (immutable == kImmutableFunctionName) state->nameUpvalues.push_back(position);
    state->upvalueSlots.emplace(key, position);
    return position;
}

void BytecodeGenerator::declareVariable(const std::string& name, bool isConst) {
    if (current_->scopeDepth == 0) {
        return;  // Script top level: a global
    }
    // Locals are ordered by depth, so the innermost one with this name is
    // in the current scope exactly when the scope already declares it
    const int existing = current_->findLocal(name);
    if (existing >= 0 && current_->locals[existing].depth >= current_->scopeDepth) {
        error("Identifier '" + name + "' has already been declared");
    }
    addLocal(name, isConst);
    current_->locals.back().lexical = true;
}

// Whether the current scope made `name`'s slot ahead of its declaration
bool BytecodeGenerator::isReserved(const std::string& name) const {
    const int slot = current_->findLocal(name);
    return slot >= 0 && current_->locals[slot].reserved && current_->locals[slot].depth == current_->scopeDepth;
}

int BytecodeGenerator::reserveLexicalSlot(const std::string& name, bool uninitialized) {
    if (current_->isScript && current_->scopeDepth == 0) return -1;
    if (isReserved(name)) return resolveLocal(name);
    if (uninitialized) emit(Opcode::OP_UNINITIALIZED);
    else emitConstant(Runtime::Value::undefined());
    declareVariable(name, false);
    current_->locals.back().reserved = true;
    current_->locals.back().initialized = !uninitialized;
    return static_cast<int>(current_->locals.size()) - 1;
}

// Error handling
void BytecodeGenerator::error(const std::string& message) {
    // The line of the code being compiled, when there is one
    uint32_t line = current_ ? recordedLine() : 0;
    errors_.push_back(line ? std::to_string(line) + ":" + std::to_string(currentColumn_ ? currentColumn_ : 1) + ": " + message
                           : message);
}

void BytecodeGenerator::error(const Frontend::ASTNode* node, const std::string& message) {
    std::string err = message;
    if (node) {
        err = "Line " + std::to_string(node->location().line) + ": " + message;
    }
    errors_.push_back(err);
}

void BytecodeGenerator::markStop(DebugTable::Kind kind, const Frontend::ASTNode* node) {
    if (!node || !node->location().line) return;   // made by the compiler
    currentChunk()->debugTable().addLine(kind, currentChunk()->currentOffset(), node->location().line + lineOffset_);
}

void BytecodeGenerator::finishDebugTable(CompilerState& state, const std::vector<std::string>& upvalueNames) {
    DebugTable& table = state.chunk.debugTable();
    for (const auto& name : upvalueNames) table.addName(DebugTable::Kind::Upvalue, state.chunk.currentOffset(), name);
    if (!breakableLines_) return;
    for (const auto& stop : table.stops()) {
        if (stop.breakable) breakableLines_->push_back(stop.line);
    }
}

// Whether a debugger stops at the statement itself: a block or a try has
// nothing to run, and a while loop marks its test
static bool isDebuggerStop(const Frontend::Statement* stmt) {
    switch (stmt->type()) {
        case Frontend::NodeType::VariableDeclaration: {   // `var a, b;` runs nothing
            const auto* decl = static_cast<const Frontend::VariableDecl*>(stmt);
            return decl->kind() != Frontend::VariableDecl::Kind::Var ||
                   std::any_of(decl->declarators().begin(), decl->declarators().end(),
                               [](const auto& declarator) { return declarator.init != nullptr; });
        }
        case Frontend::NodeType::BlockStatement:
        case Frontend::NodeType::TryStatement:
        case Frontend::NodeType::LabeledStatement:
        case Frontend::NodeType::EmptyStatement:
        case Frontend::NodeType::FunctionDeclaration:
        case Frontend::NodeType::ImportDeclaration:
        case Frontend::NodeType::WhileStatement:
        case Frontend::NodeType::DoWhileStatement:
            return false;
        default:
            return true;
    }
}

// Statement compilation
void BytecodeGenerator::compileStatement(const Frontend::Statement* stmt) {
    if (!stmt) return;

    currentLine_ = stmt->location().line;
    currentColumn_ = stmt->location().column;
    if (isDebuggerStop(stmt)) markStop(DebugTable::Kind::Statement, stmt);

    // These statements complete with undefined when their body leaves no
    // value (`1; if (x) {}` is undefined, not 1), so they start from it
    switch (stmt->type()) {
        case Frontend::NodeType::IfStatement:
        case Frontend::NodeType::WhileStatement:
        case Frontend::NodeType::DoWhileStatement:
        case Frontend::NodeType::ForStatement:
        case Frontend::NodeType::ForInStatement:
        case Frontend::NodeType::ForOfStatement:
        case Frontend::NodeType::SwitchStatement:
        case Frontend::NodeType::TryStatement:
        case Frontend::NodeType::WithStatement:
            resetCompletion();
            break;
        default:
            break;
    }

    switch (stmt->type()) {
        case Frontend::NodeType::ExpressionStatement:
            compileExpressionStatement(static_cast<const Frontend::ExprStmt*>(stmt));
            break;
        case Frontend::NodeType::BlockStatement:
            compileBlockStatement(static_cast<const Frontend::BlockStmt*>(stmt));
            break;
        case Frontend::NodeType::VariableDeclaration:
            compileVariableDeclaration(static_cast<const Frontend::VariableDecl*>(stmt));
            break;
        case Frontend::NodeType::FunctionDeclaration:
            compileFunctionDeclaration(static_cast<const Frontend::FunctionDecl*>(stmt));
            break;
        case Frontend::NodeType::IfStatement:
            compileIfStatement(static_cast<const Frontend::IfStmt*>(stmt));
            break;
        case Frontend::NodeType::WhileStatement:
            compileWhileStatement(static_cast<const Frontend::WhileStmt*>(stmt));
            break;
        case Frontend::NodeType::DoWhileStatement:
            compileDoWhileStatement(static_cast<const Frontend::DoWhileStmt*>(stmt));
            break;
        case Frontend::NodeType::WithStatement:
            compileWithStatement(static_cast<const Frontend::WithStmt*>(stmt));
            break;
        case Frontend::NodeType::ForStatement:
            compileForStatement(static_cast<const Frontend::ForStmt*>(stmt));
            break;
        case Frontend::NodeType::ReturnStatement:
            compileReturnStatement(static_cast<const Frontend::ReturnStmt*>(stmt));
            break;
        case Frontend::NodeType::BreakStatement:
            compileBreakStatement(static_cast<const Frontend::BreakStmt*>(stmt));
            break;
        case Frontend::NodeType::ContinueStatement:
            compileContinueStatement(static_cast<const Frontend::ContinueStmt*>(stmt));
            break;
        case Frontend::NodeType::ThrowStatement:
            compileThrowStatement(static_cast<const Frontend::ThrowStmt*>(stmt));
            break;
        case Frontend::NodeType::TryStatement:
            compileTryStatement(static_cast<const Frontend::TryStmt*>(stmt));
            break;
        case Frontend::NodeType::ImportDeclaration:
            compileImportDeclaration(static_cast<const Frontend::ImportDecl*>(stmt));
            break;
        case Frontend::NodeType::ExportDeclaration:
            compileExportDeclaration(static_cast<const Frontend::ExportDecl*>(stmt));
            break;
        case Frontend::NodeType::ClassDeclaration:
            compileClassDeclaration(static_cast<const Frontend::ClassDecl*>(stmt));
            break;
        case Frontend::NodeType::ForOfStatement:
            compileForOfStatement(static_cast<const Frontend::ForOfStmt*>(stmt));
            break;
        case Frontend::NodeType::SwitchStatement:
            compileSwitchStatement(static_cast<const Frontend::SwitchStmt*>(stmt));
            break;
        case Frontend::NodeType::ForInStatement:
            compileForInStatement(static_cast<const Frontend::ForInStmt*>(stmt));
            break;
        case Frontend::NodeType::LabeledStatement:
            compileLabeledStatement(static_cast<const Frontend::LabeledStmt*>(stmt));
            break;
        case Frontend::NodeType::EmptyStatement:
            break;
        case Frontend::NodeType::DebuggerStatement:
            emit(Opcode::OP_DEBUGGER);
            break;
        default:
            error(stmt, "Unsupported statement");
            break;
    }
}

void BytecodeGenerator::compileStatementList(const std::vector<Frontend::StmtPtr>& statements) {
    // The block's let/const/class slots exist from its start, so a closure
    // compiled before a declaration (a hoisted function, an arrow assigned
    // earlier) captures the binding the declaration later initializes:
    // `let f = () => S.size; let S = new Map; f()`
    if (!(current_->isScript && current_->scopeDepth == 0)) {
        std::vector<std::string> lexicalNames;
        for (const auto& s : statements) {
            if (s->type() == Frontend::NodeType::VariableDeclaration) {
                const auto* decl = static_cast<const Frontend::VariableDecl*>(s.get());
                if (decl->kind() == Frontend::VariableDecl::Kind::Var) continue;
                for (const auto& declarator : decl->declarators()) {
                    collectPatternNames(declarator.id.get(), lexicalNames);
                }
            } else if (s->type() == Frontend::NodeType::ClassDeclaration) {
                // Classes too: Turbopack's export getters (`get: () => i`)
                // come before `class i extends Error {}`
                lexicalNames.push_back(static_cast<const Frontend::ClassDecl*>(s.get())->name());
            }
        }
        for (const auto& name : lexicalNames) reserveLexicalSlot(name);
        // Function declarations of a block are hoisted to its start
        // (ECMA-262 BlockDeclarationInstantiation): all their names exist
        // before any of them is compiled, so one can call a later one.
        // Bing's strict `if (...) { function ot() { st() } function st() {} }`
        for (const auto& s : statements) {
            if (s->type() != Frontend::NodeType::FunctionDeclaration) continue;
            const std::string& name = static_cast<const Frontend::FunctionDecl*>(s.get())->name();
            int slot = resolveLocal(name);
            if (slot >= 0 && current_->locals[slot].depth == current_->scopeDepth) continue;
            reserveLexicalSlot(name, false);
        }
    }
    hoistFunctionDeclarations(statements);
    for (const auto& stmt : statements) {
        if (stmt->type() == Frontend::NodeType::FunctionDeclaration) {
            // Hoisted; where it is written, Annex B's var takes the function
            emitBlockFunctionVar(static_cast<const Frontend::FunctionDecl*>(stmt.get()));
            continue;
        }
        compileStatement(stmt.get());
    }
}

// Annex B.3.3 (Block-Level Function Declarations Web Legacy Compatibility
// Semantics). In sloppy code `{ function f() {} }` declares f in its block
// and, when `var f` in its place would be no early error, as a var of the
// function or script too. That var starts undefined and takes the block's
// function when the declaration is evaluated.
void BytecodeGenerator::collectBlockFunctionsOf(const std::vector<const Frontend::Statement*>& statements,
                                                bool isBlock, std::vector<std::string>& blocked,
                                                std::vector<const Frontend::FunctionDecl*>& found) {
    const size_t mark = blocked.size();
    for (const Frontend::Statement* s : statements) {
        if (s->type() == Frontend::NodeType::VariableDeclaration) {
            const auto* decl = static_cast<const Frontend::VariableDecl*>(s);
            if (decl->kind() == Frontend::VariableDecl::Kind::Var) continue;
            for (const auto& declarator : decl->declarators()) collectPatternNames(declarator.id.get(), blocked);
        } else if (s->type() == Frontend::NodeType::ClassDeclaration) {
            blocked.push_back(static_cast<const Frontend::ClassDecl*>(s)->name());
        }
    }
    if (isBlock) {
        // A block's functions are lexical names for the blocks inside it, not
        // for each other: sloppy code may declare one twice in a block
        std::vector<std::string> own;
        for (const Frontend::Statement* s : statements) {
            if (s->type() != Frontend::NodeType::FunctionDeclaration) continue;
            const auto* decl = static_cast<const Frontend::FunctionDecl*>(s);
            own.push_back(decl->name());
            if (decl->isAsync() || decl->isGenerator()) continue;
            if (std::find(blocked.begin(), blocked.end(), decl->name()) == blocked.end()) found.push_back(decl);
        }
        blocked.insert(blocked.end(), own.begin(), own.end());
    }
    for (const Frontend::Statement* s : statements) collectBlockFunctions(s, blocked, found);
    blocked.resize(mark);
}

void BytecodeGenerator::collectBlockFunctions(const Frontend::Statement* stmt, std::vector<std::string>& blocked,
                                              std::vector<const Frontend::FunctionDecl*>& found) {
    if (!stmt) return;
    const auto list = [](const std::vector<Frontend::StmtPtr>& body) {
        std::vector<const Frontend::Statement*> statements;
        statements.reserve(body.size());
        for (const auto& s : body) statements.push_back(s.get());
        return statements;
    };
    // The let/const names of a loop head are around its body
    const auto loop = [&](const Frontend::ASTNode* head, const Frontend::Statement* body) {
        const size_t mark = blocked.size();
        if (head && head->type() == Frontend::NodeType::VariableDeclaration) {
            const auto* decl = static_cast<const Frontend::VariableDecl*>(head);
            if (decl->kind() != Frontend::VariableDecl::Kind::Var) {
                for (const auto& declarator : decl->declarators()) collectPatternNames(declarator.id.get(), blocked);
            }
        }
        collectBlockFunctions(body, blocked, found);
        blocked.resize(mark);
    };
    switch (stmt->type()) {
        case Frontend::NodeType::BlockStatement:
            collectBlockFunctionsOf(list(static_cast<const Frontend::BlockStmt*>(stmt)->body()), true, blocked, found);
            break;
        case Frontend::NodeType::IfStatement: {
            const auto* s = static_cast<const Frontend::IfStmt*>(stmt);
            for (const Frontend::Statement* branch : {s->consequent(), s->alternate()}) {
                if (!branch) continue;
                if (branch->type() != Frontend::NodeType::FunctionDeclaration) {
                    collectBlockFunctions(branch, blocked, found);
                    continue;
                }
                // B.3.4: as if in a block of its own
                const auto* decl = static_cast<const Frontend::FunctionDecl*>(branch);
                if (decl->isAsync() || decl->isGenerator()) continue;
                if (std::find(blocked.begin(), blocked.end(), decl->name()) == blocked.end()) found.push_back(decl);
            }
            break;
        }
        case Frontend::NodeType::WhileStatement:
            collectBlockFunctions(static_cast<const Frontend::WhileStmt*>(stmt)->body(), blocked, found);
            break;
        case Frontend::NodeType::DoWhileStatement:
            collectBlockFunctions(static_cast<const Frontend::DoWhileStmt*>(stmt)->body(), blocked, found);
            break;
        case Frontend::NodeType::LabeledStatement:
            collectBlockFunctions(static_cast<const Frontend::LabeledStmt*>(stmt)->body(), blocked, found);
            break;
        case Frontend::NodeType::ForStatement: {
            const auto* s = static_cast<const Frontend::ForStmt*>(stmt);
            loop(s->init(), s->body());
            break;
        }
        case Frontend::NodeType::ForInStatement: {
            const auto* s = static_cast<const Frontend::ForInStmt*>(stmt);
            loop(s->left(), s->body());
            break;
        }
        case Frontend::NodeType::ForOfStatement: {
            const auto* s = static_cast<const Frontend::ForOfStmt*>(stmt);
            loop(s->left(), s->body());
            break;
        }
        case Frontend::NodeType::TryStatement: {
            const auto* s = static_cast<const Frontend::TryStmt*>(stmt);
            collectBlockFunctions(s->block(), blocked, found);
            if (const auto* handler = s->handler()) {
                // B.3.4: a var may redeclare a catch parameter that is a plain
                // name, but not the names of a destructuring one
                const size_t mark = blocked.size();
                if (handler->param && handler->param->type() != Frontend::NodeType::Identifier) {
                    collectPatternNames(handler->param.get(), blocked);
                }
                collectBlockFunctions(handler->body.get(), blocked, found);
                blocked.resize(mark);
            }
            collectBlockFunctions(s->finalizer(), blocked, found);
            break;
        }
        case Frontend::NodeType::SwitchStatement: {
            // The clauses of a switch are one block
            std::vector<const Frontend::Statement*> statements;
            for (const auto& clause : static_cast<const Frontend::SwitchStmt*>(stmt)->cases()) {
                for (const auto& s : clause.consequent) statements.push_back(s.get());
            }
            collectBlockFunctionsOf(statements, true, blocked, found);
            break;
        }
        default:
            break;
    }
}

// The declaration of a block's function is evaluated: when it is one of
// Annex B's, the var of the same name takes the block binding's value.
void BytecodeGenerator::emitBlockFunctionVar(const Frontend::FunctionDecl* decl) {
    if (current_->blockFunctions.empty() || !current_->blockFunctions.count(decl)) return;
    const std::string& name = decl->name();
    const int blockSlot = current_->findLocal(name);
    if (blockSlot < 0) return;
    if (current_->isEvalCode && current_->evalVarMode == 'F') {
        emitLocal(Opcode::OP_GET_LOCAL, blockSlot);
        emitEvalVarStore(name);
        return;
    }
    if (current_->isScript) {
        emitLocal(Opcode::OP_GET_LOCAL, blockSlot);
        emitNameOperand(Opcode::OP_SET_GLOBAL_BLOCK_FUNCTION, name);
        return;
    }
    // The var is the function's own slot of that name: the outermost one,
    // made in the body scope (depth 1) when the function was entered
    int varSlot = -1;
    auto slots = current_->localSlots.find(name);
    if (slots != current_->localSlots.end()) {
        for (uint32_t slot : slots->second) {
            if (current_->locals[slot].depth == 1 && !current_->locals[slot].reserved) {
                varSlot = static_cast<int>(slot);
                break;
            }
        }
    }
    if (varSlot < 0 || varSlot == blockSlot) return;
    emitLocal(Opcode::OP_GET_LOCAL, blockSlot);
    emitLocal(Opcode::OP_SET_LOCAL, varSlot);
    emit(Opcode::OP_POP);
}

// A branch of an `if`. A function declaration there (Annex B.3.4, sloppy
// code only) is as if in a block of its own.
void BytecodeGenerator::compileBranch(const Frontend::Statement* stmt) {
    if (!stmt || stmt->type() != Frontend::NodeType::FunctionDeclaration) {
        compileStatement(stmt);
        return;
    }
    const auto* decl = static_cast<const Frontend::FunctionDecl*>(stmt);
    beginScope();
    reserveLexicalSlot(decl->name(), false);
    compileFunctionDeclaration(decl);
    emitBlockFunctionVar(decl);
    endScope();
}

void BytecodeGenerator::hoistFunctionDeclarations(const std::vector<Frontend::StmtPtr>& statements) {
    for (const auto& stmt : statements) {
        if (stmt->type() == Frontend::NodeType::FunctionDeclaration) {
            compileFunctionDeclaration(static_cast<const Frontend::FunctionDecl*>(stmt.get()));
        }
    }
}

// Names a statement declares with `var`, not looking into nested functions.
void BytecodeGenerator::collectVarNames(const Frontend::Statement* stmt, std::vector<std::string>& names) {
    if (!stmt) return;
    switch (stmt->type()) {
        case Frontend::NodeType::VariableDeclaration: {
            const auto* decl = static_cast<const Frontend::VariableDecl*>(stmt);
            if (decl->kind() == Frontend::VariableDecl::Kind::Var) {
                for (const auto& declarator : decl->declarators()) {
                    collectPatternNames(declarator.id.get(), names);
                }
            }
            break;
        }
        case Frontend::NodeType::BlockStatement:
            for (const auto& s : static_cast<const Frontend::BlockStmt*>(stmt)->body()) {
                collectVarNames(s.get(), names);
            }
            break;
        case Frontend::NodeType::IfStatement: {
            const auto* s = static_cast<const Frontend::IfStmt*>(stmt);
            collectVarNames(s->consequent(), names);
            collectVarNames(s->alternate(), names);
            break;
        }
        case Frontend::NodeType::WhileStatement:
            collectVarNames(static_cast<const Frontend::WhileStmt*>(stmt)->body(), names);
            break;
        case Frontend::NodeType::DoWhileStatement:
            collectVarNames(static_cast<const Frontend::DoWhileStmt*>(stmt)->body(), names);
            break;
        case Frontend::NodeType::ForStatement: {
            const auto* s = static_cast<const Frontend::ForStmt*>(stmt);
            if (s->init() && s->init()->type() == Frontend::NodeType::VariableDeclaration) {
                collectVarNames(static_cast<const Frontend::Statement*>(s->init()), names);
            }
            collectVarNames(s->body(), names);
            break;
        }
        case Frontend::NodeType::ForInStatement: {
            const auto* s = static_cast<const Frontend::ForInStmt*>(stmt);
            if (s->left()->type() == Frontend::NodeType::VariableDeclaration) {
                collectVarNames(static_cast<const Frontend::Statement*>(s->left()), names);
            }
            collectVarNames(s->body(), names);
            break;
        }
        case Frontend::NodeType::ForOfStatement: {
            const auto* s = static_cast<const Frontend::ForOfStmt*>(stmt);
            if (s->left()->type() == Frontend::NodeType::VariableDeclaration) {
                collectVarNames(static_cast<const Frontend::Statement*>(s->left()), names);
            }
            collectVarNames(s->body(), names);
            break;
        }
        case Frontend::NodeType::TryStatement: {
            const auto* s = static_cast<const Frontend::TryStmt*>(stmt);
            collectVarNames(s->block(), names);
            if (s->handler()) collectVarNames(s->handler()->body.get(), names);
            collectVarNames(s->finalizer(), names);
            break;
        }
        case Frontend::NodeType::SwitchStatement:
            for (const auto& clause : static_cast<const Frontend::SwitchStmt*>(stmt)->cases()) {
                for (const auto& s : clause.consequent) collectVarNames(s.get(), names);
            }
            break;
        case Frontend::NodeType::LabeledStatement:
            collectVarNames(static_cast<const Frontend::LabeledStmt*>(stmt)->body(), names);
            break;
        case Frontend::NodeType::WithStatement:
            collectVarNames(static_cast<const Frontend::WithStmt*>(stmt)->body(), names);
            break;
        default:
            break;
    }
}

void BytecodeGenerator::collectPatternNames(const Frontend::Expression* pattern, std::vector<std::string>& names) {
    if (!pattern) return;
    switch (pattern->type()) {
        case Frontend::NodeType::Identifier:
            names.push_back(static_cast<const Frontend::IdentifierExpr*>(pattern)->name());
            break;
        case Frontend::NodeType::AssignmentPattern:
            collectPatternNames(static_cast<const Frontend::AssignmentPatternExpr*>(pattern)->left(), names);
            break;
        case Frontend::NodeType::RestElement:
            collectPatternNames(static_cast<const Frontend::RestElem*>(pattern)->argument(), names);
            break;
        case Frontend::NodeType::ObjectPattern: {
            const auto* p = static_cast<const Frontend::ObjectPatternExpr*>(pattern);
            for (const auto& prop : p->properties()) collectPatternNames(prop.value.get(), names);
            collectPatternNames(p->rest(), names);
            break;
        }
        case Frontend::NodeType::ArrayPattern: {
            const auto* p = static_cast<const Frontend::ArrayPatternExpr*>(pattern);
            for (const auto& elem : p->elements()) collectPatternNames(elem.get(), names);
            collectPatternNames(p->rest(), names);
            break;
        }
        default:
            break;
    }
}

void BytecodeGenerator::compileBlockStatement(const Frontend::BlockStmt* stmt) {
    beginScope();
    compileStatementList(stmt->body());
    endScope();
}

void BytecodeGenerator::compileExpressionStatement(const Frontend::ExprStmt* stmt) {
    compileExpression(stmt->expression());
    if (stmt == current_->superStatement) current_->thisInitialized = true;
    if (current_->completionSlot >= 0) {
        emitLocal(Opcode::OP_SET_LOCAL, current_->completionSlot);
    }
    emit(Opcode::OP_POP);
}

void BytecodeGenerator::resetCompletion() {
    if (current_->completionSlot < 0) return;
    emitConstant(Runtime::Value::undefined());
    emitLocal(Opcode::OP_SET_LOCAL, current_->completionSlot);
    emit(Opcode::OP_POP);
}

void BytecodeGenerator::compileVariableDeclaration(const Frontend::VariableDecl* decl) {
    BindingKind kind = BindingKind::Var;
    if (decl->kind() == Frontend::VariableDecl::Kind::Let) kind = BindingKind::Let;
    if (decl->kind() == Frontend::VariableDecl::Kind::Const) kind = BindingKind::Const;

    for (const auto& declarator : decl->declarators()) {
        const Frontend::Expression* target = declarator.id.get();
        // `var x;` only declares, and the binding exists from the start of
        // the function or script
        if (kind == BindingKind::Var && !declarator.init &&
            target->type() == Frontend::NodeType::Identifier) {
            continue;
        }
        if (declarator.init) {
            if (target->type() == Frontend::NodeType::Identifier) {
                compileNamedValue(declarator.init.get(), static_cast<const Frontend::IdentifierExpr*>(target)->name());
            } else {
                compileExpression(declarator.init.get());
            }
        } else {
            emitConstant(Runtime::Value::undefined());
        }
        emitBinding(target, kind);
    }
}

void BytecodeGenerator::compileFunctionDeclaration(const Frontend::FunctionDecl* decl) {
    currentLine_ = decl->location().line;
    auto* fn = new Runtime::Function(decl->name(), expectedArgumentCount(decl->params()),
                                     false, decl->isGenerator(), decl->isAsync());
    FunctionSource source;
    source.name = decl->name();
    source.text = &decl->sourceText();
    source.params = &decl->params();
    source.body = decl->body();
    source.lazyKindSet = true;
    source.lazyKind = LazyFunction::Kind::Declaration;
    source.skipped = decl->skipped();
    compileFunction(source, fn);

    // A global at script level, the hoisted slot at a function's top level,
    // otherwise a binding of the enclosing block
    if (current_->isScript && current_->scopeDepth == current_->topLevelDepth && !current_->localVars) {
        if (current_->isEvalCode && current_->evalVarMode == 'F') {
            emitEvalVarStore(decl->name());
            return;
        }
        emitNameOperand(Opcode::OP_DECLARE_GLOBAL_FUNCTION, decl->name());
        return;
    }
    int slot = resolveLocal(decl->name());
    if (slot >= 0 && current_->locals[slot].depth == current_->scopeDepth) {
        emitLocal(Opcode::OP_SET_LOCAL, slot);
        emit(Opcode::OP_POP);
        return;
    }
    declareVariable(decl->name(), false);
}

void BytecodeGenerator::compileIfStatement(const Frontend::IfStmt* stmt) {
    compileExpression(stmt->test());

    size_t thenJump = emitJump(Opcode::OP_JUMP_IF_FALSE);
    emit(Opcode::OP_POP);  // Condition

    compileBranch(stmt->consequent());

    size_t elseJump = emitJump(Opcode::OP_JUMP);

    patchJump(thenJump);
    emit(Opcode::OP_POP);  // Condition

    if (stmt->alternate()) {
        compileBranch(stmt->alternate());
    }

    patchJump(elseJump);
}

// Control flow contexts
JumpContext& BytecodeGenerator::pushJumpContext(bool isLoop, bool takesPlainBreak) {
    JumpContext ctx;
    ctx.isLoop = isLoop;
    ctx.takesPlainBreak = takesPlainBreak;
    ctx.scopeDepth = current_->scopeDepth;
    ctx.tryDepth = current_->tryDepth;
    if (isLoop) {
        ctx.labels = std::move(current_->pendingLabels);
        current_->pendingLabels.clear();
    }
    current_->jumps.push_back(std::move(ctx));
    return current_->jumps.back();
}

void BytecodeGenerator::popJumpContext() {
    JumpContext ctx = std::move(current_->jumps.back());
    current_->jumps.pop_back();
    for (size_t jump : ctx.breakJumps) {
        patchJump(jump);
    }
}

void BytecodeGenerator::patchContinueJumps() {
    JumpContext& ctx = current_->jumps.back();
    for (size_t jump : ctx.continueJumps) {
        patchJump(jump);
    }
    ctx.continueJumps.clear();
}

// Leaving blocks and try statements early (break/continue): pop the locals
// they declared and the exception handlers they installed.
// Leaving try statements early: pop their exception handlers, running each
// finally block on the way (innermost first), with only the handlers outside
// its try statement installed, so an exception in it propagates outward
void BytecodeGenerator::emitFinallyBlocks(size_t targetTryDepth) {
    size_t depth = current_->tryDepth;
    const auto saved = current_->finallies;
    const size_t savedTryDepth = current_->tryDepth;
    while (!current_->finallies.empty() && current_->finallies.back().outerTryDepth >= targetTryDepth) {
        const CompilerState::Finally f = current_->finallies.back();
        current_->finallies.pop_back();
        for (; depth > f.outerTryDepth; --depth) emit(Opcode::OP_TRY_END);
        current_->tryDepth = f.outerTryDepth;
        compileFinalizerOutside(f.block, f.visibleLocals);
    }
    current_->finallies = saved;
    current_->tryDepth = savedTryDepth;
    for (; depth > targetTryDepth; --depth) emit(Opcode::OP_TRY_END);
}

// A finally block compiled where a return, break or continue leaves the
// try or catch block: the names those blocks declared (`try { const n }`,
// the catch parameter) are not in its scope, so they are hidden while it
// compiles; their slots stay as they are
void BytecodeGenerator::compileFinalizerOutside(const Frontend::BlockStmt* block, size_t visibleLocals) {
    // Out of the name index (findLocal), not out of the slot list
    std::vector<uint32_t> hidden;
    for (size_t i = visibleLocals; i < current_->locals.size(); i++) {
        auto it = current_->localSlots.find(current_->locals[i].name);
        if (it == current_->localSlots.end()) continue;
        auto& slots = it->second;
        auto at = std::find(slots.begin(), slots.end(), static_cast<uint32_t>(i));
        if (at == slots.end()) continue;
        slots.erase(at);
        if (slots.empty()) current_->localSlots.erase(it);
        hidden.push_back(static_cast<uint32_t>(i));
    }
    compileFinalizer(block);
    for (uint32_t index : hidden) {
        auto& slots = current_->localSlots[current_->locals[index].name];
        slots.insert(std::upper_bound(slots.begin(), slots.end(), index), index);
    }
}

void BytecodeGenerator::emitExitScopes(int targetDepth, size_t targetTryDepth) {
    emitFinallyBlocks(targetTryDepth);
    for (int i = static_cast<int>(current_->locals.size()) - 1;
         i >= 0 && current_->locals[i].depth > targetDepth; --i) {
        if (current_->locals[i].isIterator) {
            emitIteratorClose(current_->locals[i].isAsyncIterator);
        } else {
            emit(current_->locals[i].isCaptured ? Opcode::OP_CLOSE_UPVALUE : Opcode::OP_POP);
        }
    }
}

// Each turn of `for (let i ...)` has its own i (ECMA-262 14.7.4.4
// CreatePerIterationEnvironment). Only closures can tell, so nothing is
// emitted while no closure captured one of the loop's variables.
void BytecodeGenerator::emitFreshBindings(size_t firstLocal) {
    for (size_t i = firstLocal; i < current_->locals.size(); i++) {
        if (!current_->locals[i].isCaptured) continue;
        emitLocal(Opcode::OP_FRESH_BINDINGS, static_cast<int>(firstLocal));
        return;
    }
}

JumpContext* BytecodeGenerator::findJumpContext(const std::string& label, bool forContinue) {
    for (auto it = current_->jumps.rbegin(); it != current_->jumps.rend(); ++it) {
        if (forContinue && !it->isLoop) continue;
        if (label.empty()) {
            if (forContinue || it->takesPlainBreak) return &*it;
        } else if (std::find(it->labels.begin(), it->labels.end(), label) != it->labels.end()) {
            return &*it;
        }
    }
    return nullptr;
}

void BytecodeGenerator::compileWhileStatement(const Frontend::WhileStmt* stmt) {
    size_t loopStart = currentChunk()->currentOffset();
    pushJumpContext(true, true).continueTarget = loopStart;

    markStop(DebugTable::Kind::Statement, stmt->test());
    compileExpression(stmt->test());
    size_t exitJump = emitJump(Opcode::OP_JUMP_IF_FALSE);
    emit(Opcode::OP_POP);

    compileStatement(stmt->body());
    emitLoop(loopStart);

    patchJump(exitJump);
    emit(Opcode::OP_POP);
    popJumpContext();
}

// with (object) body: the object, made an object, lives in a hidden local for
// as long as the body runs (leaving the body by break, continue, return or a
// throw drops it with the scope's other locals).
void BytecodeGenerator::compileWithStatement(const Frontend::WithStmt* stmt) {
    compileExpression(stmt->object());
    emit(Opcode::OP_TO_OBJECT);
    beginScope();
    // Unique among the with objects in scope: a function made in the body
    // captures it by this name
    const std::string name = " with" + std::to_string(withDepth_);
    addLocal(name);
    CompilerState::WithScope scope;
    scope.slot = static_cast<int>(current_->locals.size()) - 1;
    scope.name = name;
    current_->withs.push_back(std::move(scope));
    withDepth_++;
    compileStatement(stmt->body());
    withDepth_--;
    current_->withs.pop_back();
    endScope();
}

// The with objects between this use and the scope that declares the name,
// innermost first. Locals are in declaration order, so a with object in a
// lower slot than the name's is outside the name's scope.
std::vector<BytecodeGenerator::WithReference> BytecodeGenerator::withScopesOf(const std::string& name) const {
    std::vector<WithReference> scopes;
    for (CompilerState* state = current_; state; state = state->enclosing) {
        const int bound = state->findLocal(name);
        const bool ownName = bound >= 0 && state->locals[static_cast<size_t>(bound)].isFunctionName;
        for (auto it = state->withs.rbegin(); it != state->withs.rend(); ++it) {
            // What the function declares, its scope object never holds; the
            // name of a function expression is outside that object
            if (bound >= 0 && (it->holdsEvalVars ? !ownName : it->slot < bound)) break;
            scopes.push_back({&*it, state == current_});
        }
        if (bound >= 0) break;
        if (state->evalScope) {
            const auto& outer = state->evalScope->withs;
            const auto count = state->evalScope->withCounts.find(name);
            const size_t asked = count == state->evalScope->withCounts.end() ? outer.size() : std::min(count->second, outer.size());
            for (size_t i = 0; i < asked; i++) scopes.push_back({&outer[i], false});
        }
    }
    return scopes;
}

bool BytecodeGenerator::emitWithBase(const std::string& name) {
    if (withDepth_ == 0 || name.empty()) return false;
    // The parser's own names (new.target, import.meta, import(), private
    // names, hidden locals) are not identifier references
    if (name[0] == ' ' || name[0] == '@' || name.find_first_of(".(") != std::string::npos) return false;

    const std::vector<WithReference> scopes = withScopesOf(name);
    if (scopes.empty()) return false;

    std::vector<size_t> found;
    for (const WithReference& scope : scopes) {
        if (scope.own) {
            emitLocal(Opcode::OP_GET_LOCAL, scope.with->slot);
        } else {
            const int upvalue = resolveUpvalue(scope.with->name);
            if (upvalue < 0) continue;   // cannot happen: the local is alive in an enclosing function
            emitLocal(Opcode::OP_GET_UPVALUE, upvalue);
        }
        emitNameOperand(Opcode::OP_WITH_HAS, name);     // [object, has]
        found.push_back(emitJump(Opcode::OP_JUMP_IF_TRUE));
        emit(Opcode::OP_POP);
        emit(Opcode::OP_POP);
    }
    emitConstant(Runtime::Value::undefined());
    const size_t none = emitJump(Opcode::OP_JUMP);
    for (size_t jump : found) patchJump(jump);
    emit(Opcode::OP_POP);                               // the answer; its object stays
    patchJump(none);
    return true;
}

void BytecodeGenerator::emitWithValue(const std::string& name) {
    emit(Opcode::OP_DUP);                               // [base, base]
    const size_t plain = emitJump(Opcode::OP_JUMP_IF_NIL);
    emitNameOperand(Opcode::OP_GET_PROPERTY, name);     // [base, value]
    const size_t done = emitJump(Opcode::OP_JUMP);
    patchJump(plain);
    emit(Opcode::OP_POP);
    emitLoadVariable(name);
    patchJump(done);
}

void BytecodeGenerator::emitWithStore(const std::string& name, bool wasRead) {
    emit(Opcode::OP_SWAP);                              // [value, base]
    const size_t plain = emitJump(Opcode::OP_JUMP_IF_NIL);
    emit(Opcode::OP_SWAP);                              // [base, value]
    emitNameOperand(Opcode::OP_SET_PROPERTY, name);     // [value]
    const size_t done = emitJump(Opcode::OP_JUMP);
    patchJump(plain);
    emit(Opcode::OP_POP);
    emitStoreVariable(name, wasRead);
    patchJump(done);
}

size_t BytecodeGenerator::emitWithLateStore(const std::string& name) {
    if (!emitWithBase(name)) return SIZE_MAX;           // [value, base]
    const size_t plain = emitJump(Opcode::OP_JUMP_IF_NIL);
    emit(Opcode::OP_SWAP);                              // [base, value]
    emitNameOperand(Opcode::OP_SET_PROPERTY, name);
    emit(Opcode::OP_POP);
    const size_t done = emitJump(Opcode::OP_JUMP);
    patchJump(plain);
    emit(Opcode::OP_POP);                               // [value]
    return done;
}

void BytecodeGenerator::compileDoWhileStatement(const Frontend::DoWhileStmt* stmt) {
    size_t bodyStart = currentChunk()->currentOffset();
    pushJumpContext(true, true);  // continue goes forward, to the test

    compileStatement(stmt->body());

    patchContinueJumps();
    markStop(DebugTable::Kind::Point, stmt->test());
    compileExpression(stmt->test());
    size_t exitJump = emitJump(Opcode::OP_JUMP_IF_FALSE);
    emit(Opcode::OP_POP);
    emitLoop(bodyStart);

    patchJump(exitJump);
    emit(Opcode::OP_POP);
    popJumpContext();
}

void BytecodeGenerator::compileForStatement(const Frontend::ForStmt* stmt) {
    beginScope();  // let/const of the initializer
    const size_t firstLocal = current_->locals.size();

    if (stmt->init()) {
        if (stmt->init()->type() == Frontend::NodeType::VariableDeclaration) {
            // `for (let i = i;;)`, or a closure over a variable declared later
            const auto* decl = static_cast<const Frontend::VariableDecl*>(stmt->init());
            if (decl->kind() != Frontend::VariableDecl::Kind::Var) {
                std::vector<std::string> names;
                for (const auto& declarator : decl->declarators()) collectPatternNames(declarator.id.get(), names);
                std::vector<std::string> unbound = names;
                const bool early = std::any_of(decl->declarators().begin(), decl->declarators().end(), [&](const auto& d) {
                    return mayUse(d.init.get(), unbound) || bindingMayUse(d.id.get(), unbound);
                });
                if (early) for (const auto& name : names) reserveLexicalSlot(name);
            }
            compileVariableDeclaration(static_cast<const Frontend::VariableDecl*>(stmt->init()));
        } else {
            compileExpression(static_cast<const Frontend::Expression*>(stmt->init()));
            emit(Opcode::OP_POP);
        }
    }

    emitFreshBindings(firstLocal);   // a closure in the initializer
    size_t loopStart = currentChunk()->currentOffset();
    size_t exitJump = SIZE_MAX;
    if (stmt->test()) {
        // Without an initializer the loop's own stop is here
        if (stmt->init()) markStop(DebugTable::Kind::Point, stmt->test());
        compileExpression(stmt->test());
        exitJump = emitJump(Opcode::OP_JUMP_IF_FALSE);
        emit(Opcode::OP_POP);
    }

    pushJumpContext(true, true);  // continue goes forward, to the update
    compileStatement(stmt->body());
    patchContinueJumps();
    emitFreshBindings(firstLocal);
    if (stmt->update()) {
        markStop(DebugTable::Kind::Point, stmt->update());
        compileExpression(stmt->update());
        emit(Opcode::OP_POP);
    }
    emitLoop(loopStart);

    if (exitJump != SIZE_MAX) {
        patchJump(exitJump);
        emit(Opcode::OP_POP);
    }
    popJumpContext();
    endScope();
}

// Binds the value on top of the stack to a for-in/for-of head, then compiles
// the body. let/const heads get a fresh binding each iteration.
void BytecodeGenerator::compileLoopBody(const Frontend::ASTNode* left, const Frontend::Statement* body) {
    if (left->type() == Frontend::NodeType::VariableDeclaration) {
        const auto* decl = static_cast<const Frontend::VariableDecl*>(left);
        if (decl->declarators().empty()) {
            error(left, "Missing loop variable");
            emit(Opcode::OP_POP);
            compileStatement(body);
            return;
        }
        const Frontend::Expression* target = decl->declarators()[0].id.get();
        if (decl->kind() == Frontend::VariableDecl::Kind::Var) {
            emitBinding(target, BindingKind::Var);
            compileStatement(body);
            return;
        }
        beginScope();
        emitBinding(target, decl->kind() == Frontend::VariableDecl::Kind::Const
                                ? BindingKind::Const : BindingKind::Let);
        compileStatement(body);
        endScope();
        return;
    }
    emitBinding(static_cast<const Frontend::Expression*>(left), BindingKind::Assign);
    compileStatement(body);
}

// The names of `for (let x of right)` exist while `right` is evaluated, and
// are never initialized there (ECMA-262 14.7.5.12). The body has its own.
void BytecodeGenerator::compileLoopSource(const Frontend::ASTNode* left, const Frontend::Expression* right) {
    if (left->type() == Frontend::NodeType::VariableDeclaration) {
        const auto* decl = static_cast<const Frontend::VariableDecl*>(left);
        if (decl->kind() != Frontend::VariableDecl::Kind::Var) {
            std::vector<std::string> names;
            for (const auto& declarator : decl->declarators()) collectPatternNames(declarator.id.get(), names);
            if (mayUse(right, names)) for (const auto& name : names) reserveLexicalSlot(name);
        }
    }
    compileExpression(right);
}

void BytecodeGenerator::compileForInStatement(const Frontend::ForInStmt* stmt) {
    beginScope();

    compileLoopSource(stmt->left(), stmt->right());
    emit(Opcode::OP_FOR_IN);  // Array of the enumerable keys
    int keysSlot = addTemporary("keys");
    emit(Opcode::OP_ZERO);
    int indexSlot = addTemporary("index");

    size_t loopStart = currentChunk()->currentOffset();
    pushJumpContext(true, true).continueTarget = loopStart;

    markStop(DebugTable::Kind::Point, stmt->left());
    // while (index < keys.length)
    emitLocal(Opcode::OP_GET_LOCAL, indexSlot);
    emitLocal(Opcode::OP_GET_LOCAL, keysSlot);
    emitNameOperand(Opcode::OP_GET_PROPERTY, "length");
    emit(Opcode::OP_LESS);
    size_t exitJump = emitJump(Opcode::OP_JUMP_IF_FALSE);
    emit(Opcode::OP_POP);

    // key = keys[index++]; advancing first lets continue jump to the test
    emitLocal(Opcode::OP_GET_LOCAL, keysSlot);
    emitLocal(Opcode::OP_GET_LOCAL, indexSlot);
    emit(Opcode::OP_GET_ELEMENT);
    emitLocal(Opcode::OP_GET_LOCAL, indexSlot);
    emit(Opcode::OP_ONE);
    emit(Opcode::OP_ADD);
    emitLocal(Opcode::OP_SET_LOCAL, indexSlot);
    emit(Opcode::OP_POP);

    compileLoopBody(stmt->left(), stmt->body());
    emitLoop(loopStart);

    patchJump(exitJump);
    emit(Opcode::OP_POP);
    popJumpContext();
    endScope();
}

void BytecodeGenerator::emitAwait() {
    current_->usesAwait = true;
    emit(Opcode::OP_AWAIT);  // Leaves the settled value
}

void BytecodeGenerator::emitIteratorClose(bool isAsync) {
    if (!isAsync) {
        emit(Opcode::OP_ITERATOR_CLOSE);
        return;
    }
    // AsyncIteratorClose: what return() answers is awaited, and has to be an object
    emit(Opcode::OP_ASYNC_ITERATOR_RETURN);
    size_t none = emitJump(Opcode::OP_JUMP_IF_FALSE);
    emit(Opcode::OP_POP);
    emitAwait();
    emit(Opcode::OP_CHECK_ITERATOR_RESULT);
    emit(Opcode::OP_TRUE);
    patchJump(none);
    emit(Opcode::OP_POP);
    emit(Opcode::OP_POP);
}

void BytecodeGenerator::dropScope() {
    while (!current_->locals.empty() && current_->locals.back().depth >= current_->scopeDepth) {
        current_->popLocal();
    }
    current_->scopeDepth--;
}

// for await (x of source): like for-of, with every result awaited. The VM
// closes the iterators an exception leaves, but cannot await while it
// unwinds, so an exception in the loop is caught here to close this one.
void BytecodeGenerator::compileForAwaitStatement(const Frontend::ForOfStmt* stmt) {
    beginScope();

    compileLoopSource(stmt->left(), stmt->right());
    emit(Opcode::OP_GET_ASYNC_ITERATOR);
    int iteratorSlot = addTemporary("iterator");
    current_->locals.back().isIterator = true;
    current_->locals.back().isAsyncIterator = true;
    current_->locals.back().tryDepth = current_->tryDepth;

    size_t handler = emitJump(Opcode::OP_TRY_BEGIN);
    current_->tryDepth++;

    size_t loopStart = currentChunk()->currentOffset();
    pushJumpContext(true, true).continueTarget = loopStart;

    markStop(DebugTable::Kind::Point, stmt->left());
    emitLocal(Opcode::OP_GET_LOCAL, iteratorSlot);
    emit(Opcode::OP_ASYNC_ITERATOR_NEXT);
    emitAwait();
    emitLocal(Opcode::OP_GET_LOCAL, iteratorSlot);
    size_t exitJump = emitJump(Opcode::OP_ASYNC_ITERATOR_DONE);

    compileLoopBody(stmt->left(), stmt->body());
    emitLoop(loopStart);

    patchJump(exitJump);
    popJumpContext();
    current_->tryDepth--;
    emit(Opcode::OP_TRY_END);
    size_t end = emitJump(Opcode::OP_JUMP);

    // The exception goes on once the iterator is closed; an error of its
    // return() is dropped. One that is done already (next() threw) is left
    patchJump(handler);
    emit(Opcode::OP_CATCH);
    beginScope();
    int errorSlot = addTemporary("error");
    emit(Opcode::OP_CAUGHT_MUTED);
    int mutedSlot = addTemporary("muted");
    size_t closeHandler = emitJump(Opcode::OP_TRY_BEGIN);
    current_->tryDepth++;
    emitLocal(Opcode::OP_GET_LOCAL, iteratorSlot);
    emitIteratorClose(true);
    current_->tryDepth--;
    emit(Opcode::OP_TRY_END);
    size_t rethrow = emitJump(Opcode::OP_JUMP);
    patchJump(closeHandler);
    emit(Opcode::OP_CATCH);
    emit(Opcode::OP_POP);
    patchJump(rethrow);
    emitLocal(Opcode::OP_GET_LOCAL, errorSlot);
    emitLocal(Opcode::OP_GET_LOCAL, mutedSlot);
    emit(Opcode::OP_RETHROW);
    dropScope();

    patchJump(end);
    endScope();
}

void BytecodeGenerator::compileForOfStatement(const Frontend::ForOfStmt* stmt) {
    if (stmt->isAwait()) {
        compileForAwaitStatement(stmt);
        return;
    }
    beginScope();

    compileLoopSource(stmt->left(), stmt->right());
    emit(Opcode::OP_GET_ITERATOR);
    int iteratorSlot = addTemporary("iterator");
    current_->locals.back().isIterator = true;
    current_->locals.back().tryDepth = current_->tryDepth;

    size_t loopStart = currentChunk()->currentOffset();
    pushJumpContext(true, true).continueTarget = loopStart;

    markStop(DebugTable::Kind::Point, stmt->left());
    emitLocal(Opcode::OP_GET_LOCAL, iteratorSlot);
    size_t exitJump = emitJump(Opcode::OP_ITERATOR_NEXT);  // Next value, or jump when done

    compileLoopBody(stmt->left(), stmt->body());
    emitLoop(loopStart);

    patchJump(exitJump);
    popJumpContext();
    endScope();
}

void BytecodeGenerator::compileReturnStatement(const Frontend::ReturnStmt* stmt) {
    if (stmt->argument()) {
        compileExpression(stmt->argument());
    } else {
        emitConstant(Runtime::Value::undefined());
    }
    if (stmt->argument() && current_->isAsyncGenerator) emitAwait();
    emitReturnOfTop();
}

void BytecodeGenerator::emitReturnOfTop() {
    if (current_->derivedConstructor) {
        // A derived constructor returns an object, or undefined once super()
        // has bound `this`
        emitHiddenLoad(" super called");
        emit(Opcode::OP_DERIVED_RETURN);
    }
    std::vector<int> iterators;   // of the for-of loops this leaves, innermost first
    for (size_t i = current_->locals.size(); i-- > 0;) {
        if (current_->locals[i].isIterator) iterators.push_back(static_cast<int>(i));
    }
    if (current_->finallies.empty() && iterators.empty()) {
        emit(Opcode::OP_RETURN);
        return;
    }
    // Inside try/finally or for-of: keep the value in a slot while the
    // finally blocks run and the iterators close, from the inside out. A try
    // around a loop still catches what closing its iterator throws
    beginScope();
    int slot = addTemporary("return value");
    const auto finallies = current_->finallies;
    const size_t tryDepth = current_->tryDepth;
    auto leaveTo = [&](size_t depth) {
        emitFinallyBlocks(depth);
        while (!current_->finallies.empty() && current_->finallies.back().outerTryDepth >= depth) {
            current_->finallies.pop_back();
        }
        current_->tryDepth = depth;
    };
    for (int iterator : iterators) {
        const bool isAsync = current_->locals[iterator].isAsyncIterator;
        leaveTo(std::min(current_->tryDepth, current_->locals[iterator].tryDepth));
        emitLocal(Opcode::OP_GET_LOCAL, iterator);
        emitIteratorClose(isAsync);
    }
    leaveTo(0);
    current_->finallies = finallies;
    current_->tryDepth = tryDepth;
    emitLocal(Opcode::OP_GET_LOCAL, slot);
    emit(Opcode::OP_RETURN);
    dropScope();   // Nothing after the return runs
}

void BytecodeGenerator::compileBreakStatement(const Frontend::BreakStmt* stmt) {
    JumpContext* ctx = findJumpContext(stmt->label(), false);
    if (!ctx) {
        error(stmt, stmt->label().empty() ? "Illegal break statement"
                                          : "Undefined label '" + stmt->label() + "'");
        return;
    }
    emitExitScopes(ctx->scopeDepth, ctx->tryDepth);
    ctx->breakJumps.push_back(emitJump(Opcode::OP_JUMP));
}

void BytecodeGenerator::compileContinueStatement(const Frontend::ContinueStmt* stmt) {
    JumpContext* ctx = findJumpContext(stmt->label(), true);
    if (!ctx) {
        error(stmt, stmt->label().empty() ? "Illegal continue statement"
                                          : "Undefined label '" + stmt->label() + "'");
        return;
    }
    emitExitScopes(ctx->scopeDepth, ctx->tryDepth);
    if (ctx->continueTarget != SIZE_MAX) {
        emitLoop(ctx->continueTarget);
    } else {
        ctx->continueJumps.push_back(emitJump(Opcode::OP_JUMP));
    }
}

void BytecodeGenerator::compileLabeledStatement(const Frontend::LabeledStmt* stmt) {
    // A label may sit on another label: `a: b: for (;;) continue a;` labels
    // the loop with both, so look through the chain for one
    const Frontend::Statement* innermost = stmt->body();
    while (innermost && innermost->type() == Frontend::NodeType::LabeledStatement) {
        innermost = static_cast<const Frontend::LabeledStmt*>(innermost)->body();
    }
    if (innermost && isLoopStatement(innermost)) {
        // The loop's own context takes the labels, so `continue label` works
        current_->pendingLabels.push_back(stmt->label());
        compileStatement(stmt->body());
        return;
    }
    pushJumpContext(false, false).labels.push_back(stmt->label());
    compileStatement(stmt->body());
    popJumpContext();
}

void BytecodeGenerator::compileThrowStatement(const Frontend::ThrowStmt* stmt) {
    compileExpression(stmt->argument());
    emit(Opcode::OP_THROW);
}

void BytecodeGenerator::compileTryStatement(const Frontend::TryStmt* stmt) {
    const Frontend::BlockStmt* finalizer = stmt->finalizer();
    // While the try block (and catch block) compile, a return/break/continue
    // that leaves them runs the finally block first (emitFinallyBlocks)
    const size_t visibleLocals = current_->locals.size();
    if (finalizer) current_->finallies.push_back({finalizer, current_->tryDepth, visibleLocals});

    // TRY_BEGIN's operand is the handler offset, patched like a jump
    size_t handlerJump = emitJump(Opcode::OP_TRY_BEGIN);
    current_->tryDepth++;
    compileBlockStatement(stmt->block());
    current_->tryDepth--;
    emit(Opcode::OP_TRY_END);
    size_t skipHandler = emitJump(Opcode::OP_JUMP);

    // The VM unwinds to the stack height at TRY_BEGIN; CATCH pushes the exception
    patchJump(handlerJump);
    emit(Opcode::OP_CATCH);
    beginScope();
    if (stmt->handler()) {
        const auto* handler = stmt->handler();
        if (!handler->param) {
            emit(Opcode::OP_POP);
        } else {
            // The exception is on the stack: an identifier parameter becomes
            // the local, a pattern is taken apart like any let binding.
            emitBinding(handler->param.get(), BindingKind::Let);
            if (identifierName(handler->param.get())) {
                current_->locals.back().lexical = false;
                current_->locals.back().simpleCatch = true;
            }
        }
        // The catch block's completion replaces the try block's
        resetCompletion();
        if (finalizer) {
            // An exception thrown by the catch block still runs the finally block
            size_t catchHandler = emitJump(Opcode::OP_TRY_BEGIN);
            current_->tryDepth++;
            beginScope();
            compileStatementList(handler->body->body());
            endScope();
            current_->tryDepth--;
            emit(Opcode::OP_TRY_END);
            size_t skipRethrow = emitJump(Opcode::OP_JUMP);
            patchJump(catchHandler);
            emit(Opcode::OP_CATCH);
            current_->finallies.pop_back();
            beginScope();
            int exceptionSlot = addTemporary("exception");
            emit(Opcode::OP_CAUGHT_MUTED);
            int mutedSlot = addTemporary("muted");
            compileFinalizerOutside(finalizer, visibleLocals);   // not the catch parameter
            emitLocal(Opcode::OP_GET_LOCAL, exceptionSlot);
            emitLocal(Opcode::OP_GET_LOCAL, mutedSlot);
            emit(Opcode::OP_RETHROW);
            // unreachable: drop the scope without pops
            while (!current_->locals.empty() && current_->locals.back().depth >= current_->scopeDepth) {
                current_->popLocal();
            }
            current_->scopeDepth--;
            current_->finallies.push_back({finalizer, current_->tryDepth, visibleLocals});
            patchJump(skipRethrow);
        } else {
            compileStatementList(handler->body->body());
        }
    } else {
        // try/finally: run the finally block, then rethrow
        if (finalizer) current_->finallies.pop_back();
        int exceptionSlot = addTemporary("exception");
        emit(Opcode::OP_CAUGHT_MUTED);
        int mutedSlot = addTemporary("muted");
        if (finalizer) compileFinalizer(finalizer);
        emitLocal(Opcode::OP_GET_LOCAL, exceptionSlot);
        emitLocal(Opcode::OP_GET_LOCAL, mutedSlot);
        emit(Opcode::OP_RETHROW);
        if (finalizer) current_->finallies.push_back({finalizer, current_->tryDepth, visibleLocals});
    }
    endScope();
    if (finalizer) current_->finallies.pop_back();

    patchJump(skipHandler);
    if (finalizer) {
        compileFinalizer(finalizer);
    }
}

// A finally block that completes normally leaves the completion value of
// the try statement as it was: `try { 1 } finally { 2 }` is 1
void BytecodeGenerator::compileFinalizer(const Frontend::BlockStmt* block) {
    int saved = current_->completionSlot;
    current_->completionSlot = -1;
    currentChunk()->debugTable().add(DebugTable::Kind::Copy, currentChunk()->currentOffset());
    compileBlockStatement(block);
    current_->completionSlot = saved;
}

void BytecodeGenerator::compileSwitchStatement(const Frontend::SwitchStmt* stmt) {
    const auto& cases = stmt->cases();
    beginScope();

    // Control can enter the clauses at any of them, so every let/const/class
    // slot is created up front instead of where it is declared
    std::vector<std::string> lexicalNames;
    for (const auto& clause : cases) {
        for (const auto& s : clause.consequent) {
            if (s->type() == Frontend::NodeType::VariableDeclaration) {
                const auto* decl = static_cast<const Frontend::VariableDecl*>(s.get());
                if (decl->kind() == Frontend::VariableDecl::Kind::Var) continue;
                for (const auto& declarator : decl->declarators()) {
                    collectPatternNames(declarator.id.get(), lexicalNames);
                }
            } else if (s->type() == Frontend::NodeType::ClassDeclaration) {
                lexicalNames.push_back(static_cast<const Frontend::ClassDecl*>(s.get())->name());
            }
        }
    }
    // The discriminant is outside their scope: evaluated first when it may
    // use one of their names
    int discriminantSlot = -1;
    if (mayUse(stmt->discriminant(), lexicalNames)) {
        compileExpression(stmt->discriminant());
        discriminantSlot = addTemporary("discriminant");
    }
    std::vector<int> lexicalSlots;
    for (const auto& name : lexicalNames) lexicalSlots.push_back(reserveLexicalSlot(name));
    // The clauses' functions: one slot a name (sloppy code may declare a
    // function twice), made before any of them is compiled
    for (const auto& clause : cases) {
        for (const auto& s : clause.consequent) {
            if (s->type() != Frontend::NodeType::FunctionDeclaration) continue;
            const std::string& name = static_cast<const Frontend::FunctionDecl*>(s.get())->name();
            const int slot = current_->findLocal(name);
            if (slot >= 0 && current_->locals[slot].depth == current_->scopeDepth) continue;
            reserveLexicalSlot(name, false);
        }
    }
    for (const auto& clause : cases) {
        hoistFunctionDeclarations(clause.consequent);
    }

    // Dispatch: compare the discriminant with each case in order
    if (discriminantSlot >= 0) emitLocal(Opcode::OP_GET_LOCAL, discriminantSlot);
    else compileExpression(stmt->discriminant());
    std::vector<size_t> clauseJumps(cases.size(), SIZE_MAX);
    for (size_t i = 0; i < cases.size(); i++) {
        if (cases[i].isDefault()) continue;
        emit(Opcode::OP_DUP);
        compileExpression(cases[i].test.get());
        emit(Opcode::OP_STRICT_EQUAL);
        size_t nextCase = emitJump(Opcode::OP_JUMP_IF_FALSE);
        emit(Opcode::OP_POP);  // Comparison
        emit(Opcode::OP_POP);  // Discriminant
        clauseJumps[i] = emitJump(Opcode::OP_JUMP);
        patchJump(nextCase);
        emit(Opcode::OP_POP);  // Comparison
    }
    emit(Opcode::OP_POP);  // Discriminant: no case matched
    size_t noMatch = emitJump(Opcode::OP_JUMP);

    pushJumpContext(false, true);
    bool hasDefault = false;
    for (size_t i = 0; i < cases.size(); i++) {
        if (clauseJumps[i] != SIZE_MAX) patchJump(clauseJumps[i]);
        if (cases[i].isDefault()) {
            patchJump(noMatch);
            hasDefault = true;
        }
        for (const auto& s : cases[i].consequent) {
            if (s->type() == Frontend::NodeType::FunctionDeclaration) {
                emitBlockFunctionVar(static_cast<const Frontend::FunctionDecl*>(s.get()));   // Hoisted
                continue;
            }
            compileStatement(s.get());
        }
        // The next clause can be entered without running this one
        for (int slot : lexicalSlots) current_->locals[static_cast<size_t>(slot)].initialized = false;
    }
    if (!hasDefault) patchJump(noMatch);
    popJumpContext();
    endScope();
}

// =============================================================================
// Functions
// =============================================================================

void BytecodeGenerator::compileFunction(const FunctionSource& source, Runtime::Function* fn) {
    // The lazy function compileLazy asked for: compiled with no enclosing
    // state, capturing by name what its first compile captured
    const LazyFunction* lazyRoot = lazyRoot_;
    lazyRoot_ = nullptr;
    // Its first bytes take the line of the code it is in
    const uint32_t entryLine = currentLine_, entryColumn = currentColumn_;
    // The engine's and the browser's own scripts make built-in functions, which
    // have no source text to show (ECMA-262 §20.2.3.5: NativeFunction)
    const bool builtIn = sourceName_ && sourceName_->compare(0, 7, "<zepra-") == 0;   // no URL starts so
    if (!builtIn && source.text && source.text->valid()) fn->setSourceText(source.text->script, source.text->start, source.text->end);
    if (source.skipped) {
        // The lazy compile of the function around it jumped over its source
        std::shared_ptr<const LazyFunction> record;
        if (lazyChildren_ && source.text) {
            auto found = lazyChildren_->find(source.text->reparseAt.offset);
            if (found != lazyChildren_->end() && found->second->script == source.text->script) record = found->second;
        }
        if (!record) throw std::runtime_error("Lazy compile: no record for a function it skipped");
        compileSkippedFunction(record, fn);
        return;
    }
    CompilerState fnState;
    fnState.enclosing = lazyRoot ? nullptr : current_;
    const bool outerStrict = lazyRoot ? lazyRoot->strict : (current_ && current_->strict);
    fnState.strict = outerStrict || classDepth_ > 0 || source.fieldClass || source.moduleBody ||
                     (source.body && hasUseStrict(source.body->body()));
    fnState.chunk.setStrict(fnState.strict);
    if (lazyRoot) {
        fnState.lazyUpvalues = &lazyRoot->upvalues;
        fnState.checkedUpvalues = lazyRoot->checkedUpvalues;
        fnState.constUpvalues = lazyRoot->constUpvalues;
        fnState.nameUpvalues = lazyRoot->nameUpvalues;
    }
    CompilerState* const outerState = current_;
    fnState.functionName = source.name.empty() ? "<anonymous>" : source.name;
    fnState.isMethod = source.isMethod;
    fnState.isAsyncGenerator = source.namedClass ? outerState && outerState->isAsyncGenerator
                                                 : fn->isAsync() && fn->isGenerator();
    current_ = &fnState;

    static const std::vector<Frontend::FunctionParam> noParams;
    const auto& params = source.params ? *source.params : noParams;

    // Slot 0: the receiver. Arrow functions take `this` from their scope,
    // so their slot has a name no identifier can match.
    addLocal(source.isArrow ? " receiver" : "this", true);

    bool hasRest = false;
    for (const auto& param : params) {
        const std::string* name = identifierName(param.pattern.get());
        addLocal(name ? *name : " parameter");
        if (param.rest) hasRest = true;
    }
    if (source.moduleBody) {
        // A module's parameters: its import, export and import.meta (it has
        // no `arguments`)
        addLocal(" import", true);
        addLocal(" export", true);
        addLocal(" meta", true);
    } else if (!source.isArrow) {
        addLocal("arguments");
    }

    // A sloppy function whose parameters are plain names: `arguments` and
    // the parameters are two views of the same values (ECMA-262 10.4.4)
    if (!fnState.strict && !source.isArrow && !source.moduleBody && !hasRest &&
        !fn->isGenerator() && !fn->isAsync() &&
        std::all_of(params.begin(), params.end(), [](const Frontend::FunctionParam& param) {
            return !param.defaultValue && identifierName(param.pattern.get());
        })) {
        fnState.mappedParameters = static_cast<int>(params.size());
    }

    // Everything below lives in the function's body scope
    fnState.scopeDepth = 1;
    if (source.derivedConstructor) {
        fnState.derivedConstructor = true;
        emit(Opcode::OP_FALSE);
        addLocal(" super called");
        // `super(...);` as a statement of the body itself: what follows it
        // runs with `this` bound, and needs no check
        if (source.body) {
            for (const auto& statement : source.body->body()) {
                if (statement->type() != Frontend::NodeType::ExpressionStatement) continue;
                const Frontend::Expression* expression =
                    static_cast<const Frontend::ExprStmt*>(statement.get())->expression();
                if (expression && expression->type() == Frontend::NodeType::CallExpression &&
                    static_cast<const Frontend::CallExpr*>(expression)->callee()->type() ==
                        Frontend::NodeType::SuperExpression) {
                    fnState.superStatement = statement.get();
                    break;
                }
            }
        }
    }
    const Frontend::SourceText* const ownText = source.ownText ? source.ownText : source.text;
    if (source.usesSuper) {
        emit(Opcode::OP_GET_CALLEE);
        addLocal(" method", true);
    }
    // Arrow functions inside read new.target from here
    if (ownText && ownText->arrowNewTarget && !source.isArrow && !source.moduleBody) {
        emit(Opcode::OP_NEW_TARGET);
        addLocal(" new.target", true);
    }
    // Sloppy code's `this` is made an object where it is read; strict eval
    // code reads it as it is, so here that is done ahead
    if (ownText && ownText->holdsEval && !fnState.strict && !source.isArrow && !source.moduleBody) {
        emitLocal(Opcode::OP_GET_LOCAL, 0);
        emit(Opcode::OP_SLOPPY_THIS);
        emitLocal(Opcode::OP_SET_LOCAL, 0);
        emit(Opcode::OP_POP);
    }
    // eval('var x') in a sloppy function adds x to the function: a property
    // of its scope object, which names it does not declare ask first
    if (ownText && ownText->callsEval && !fnState.strict) {
        emit(Opcode::OP_NEW_SCOPE_OBJECT);
        const std::string name = " with" + std::to_string(withDepth_++);
        addLocal(name, true);
        fnState.evalScopeSlot = static_cast<int>(fnState.locals.size()) - 1;
        fnState.withs.push_back({fnState.evalScopeSlot, name, true});
    }
    fnState.parametersCompiling = &params;
    emitParameterPrologue(params);
    fnState.parametersCompiling = nullptr;
    for (auto& local : fnState.locals) local.lexical = false;
    // Calling a generator evaluates its parameters; only the body waits
    const bool yieldsAfterParameters = fn->isGenerator() &&
        std::any_of(params.begin(), params.end(), [](const Frontend::FunctionParam& param) {
            return param.defaultValue || !identifierName(param.pattern.get());
        });
    if (yieldsAfterParameters) {
        emit(Opcode::OP_INITIAL_YIELD);
        emit(Opcode::OP_POP);
    }

    // Hoisted bindings: var names and the body's function declarations
    std::vector<std::string> hoisted;
    if (source.body) {
        for (const auto& stmt : source.body->body()) {
            collectVarNames(stmt.get(), hoisted);
            if (stmt->type() == Frontend::NodeType::FunctionDeclaration) {
                hoisted.push_back(static_cast<const Frontend::FunctionDecl*>(stmt.get())->name());
            }
        }
    }
    // Annex B.3.3.1: the functions in blocks of a sloppy function are vars of
    // it too, unless the name is a parameter (`arguments` counts as one)
    if (source.body && !fnState.strict) {
        std::vector<const Frontend::Statement*> statements;
        statements.reserve(source.body->body().size());
        for (const auto& stmt : source.body->body()) statements.push_back(stmt.get());
        std::vector<std::string> blocked;
        std::vector<const Frontend::FunctionDecl*> found;
        collectBlockFunctionsOf(statements, false, blocked, found);
        if (!found.empty()) {
            std::vector<std::string> parameterNames;
            for (const auto& param : params) collectPatternNames(param.pattern.get(), parameterNames);
            if (!source.isArrow) parameterNames.push_back("arguments");
            for (const auto* decl : found) {
                if (std::find(parameterNames.begin(), parameterNames.end(), decl->name()) != parameterNames.end()) continue;
                fnState.blockFunctions.insert(decl);
                hoisted.push_back(decl->name());
            }
        }
    }
    for (const auto& name : hoisted) {
        if (resolveLocal(name) != -1) continue;  // Parameter or already hoisted
        emitConstant(Runtime::Value::undefined());
        addLocal(name);
    }

    // A named function expression sees its own name, unless the body declares it
    if (source.bindsOwnName && !source.name.empty() && resolveLocal(source.name) == -1) {
        emit(Opcode::OP_GET_CALLEE);
        addLocal(source.name, true);
        current_->locals.back().isFunctionName = true;
    }

    if (source.implicitSuperCall) {
        // constructor(...args) { super(...args); }
        int argumentsSlot = resolveLocal("arguments");
        emitLocal(Opcode::OP_GET_LOCAL, argumentsSlot);
        emitLocal(Opcode::OP_GET_LOCAL, 0);
        emit(Opcode::OP_GET_CALLEE);
        emit(Opcode::OP_GET_SUPER_BASE);
        emit(static_cast<uint8_t>(SUPER_CONSTRUCTOR));
        emit(Opcode::OP_SUPER_APPLY);
        emit(Opcode::OP_POP);
        emitFieldInitialization(true);
    } else if (source.initializesFields) {
        emitFieldInitialization(true);
    }

    if (source.fieldClass) {
        // Field initializer: this.key = value, in declaration order
        for (const auto& field : source.fieldClass->fields()) {
            if (field.isStatic != source.staticFields) continue;
            markStop(DebugTable::Kind::Statement, field.value.get());
            if (field.isStaticBlock) {
                compileExpression(field.value.get());
                emit(Opcode::OP_POP);
                continue;
            }
            emitLocal(Opcode::OP_GET_LOCAL, 0);
            const auto key = fieldKeys_.find(&field);
            if (key != fieldKeys_.end()) emitHiddenLoad(key->second);
            else emitPropertyKey(field.key.get(), field.computed);
            if (field.value) {
                compileKeyedValue(field.key.get(), field.computed, field.value.get());
            } else {
                emitConstant(Runtime::Value::undefined());
            }
            emit(Opcode::OP_INIT_PROPERTY);
            emit(Opcode::OP_POP);
        }
    }

    if (source.namedClass) {
        // (an anonymous class is here for its computed field names)
        const int slot = source.namedClass->name().empty() ? -1 : reserveLexicalSlot(source.namedClass->name());
        reserveFieldKeys(source.namedClass);
        compileClass(source.namedClass, slot);
        if (slot >= 0) {
            emitLocal(Opcode::OP_SET_LOCAL, slot);
            current_->locals[static_cast<size_t>(slot)].initialized = true;
            current_->locals[static_cast<size_t>(slot)].isConst = true;
        }
        emitStaticFields(source.namedClass);
        emit(Opcode::OP_RETURN);
    } else if (source.expressionBody) {
        markStop(DebugTable::Kind::Statement, source.expressionBody);
        compileExpression(source.expressionBody);
        emit(Opcode::OP_RETURN);
    } else if (source.moduleBody) {
        compileModuleBody(*source.moduleBody);
        emitConstant(Runtime::Value::undefined());
        emit(Opcode::OP_RETURN);
    } else {
        if (source.body) {
            compileStatementList(source.body->body());
        }
        emitConstant(Runtime::Value::undefined());
        if (fnState.derivedConstructor && !fnState.thisInitialized) {
            // Falling off the end returns `this`, which super() must have bound
            emitHiddenLoad(" super called");
            emit(Opcode::OP_DERIVED_RETURN);
        }
        emit(Opcode::OP_RETURN);
    }

    // Top-level await: the module function is async, and its promise is
    // the module's evaluation (the loader waits on it)
    if (source.moduleBody && fnState.usesAwait) fn->setAsync(true);
    // compileClassExpression's arrow does what the function around it does
    if (source.namedClass && fnState.usesYield) fn->setGenerator(true);
    if (source.namedClass && (fnState.usesYield ? fnState.isAsyncGenerator : fnState.usesAwait)) fn->setAsync(true);

    Runtime::Function::FrameLayout layout;
    layout.parameterSlots = static_cast<uint16_t>(source.moduleBody ? 3 : params.size());
    layout.hasRest = hasRest;
    layout.hasArgumentsSlot = !source.isArrow && !source.moduleBody;
    layout.usesArguments = fnState.usesArguments;
    layout.mapsArguments = fnState.usesArguments && fnState.mappedParameters > 0;
    layout.yieldsAfterParameters = yieldsAfterParameters;
    // As its first compile had it: the record's `strict` is that of the code around it
    layout.sloppyArguments = lazyRoot ? lazyRoot->sloppyArguments : !fnState.strict;
    fn->setFrameLayout(layout);

    stampSource(fnState.chunk);
    finishDebugTable(fnState, lazyRoot ? lazyRoot->upvalues : fnState.upvalueNames);
    fnState.chunk.finish();
    current_ = outerState;
    if (fnState.evalScopeSlot >= 0) withDepth_--;

    const bool deferred = !lazyRoot && defersBody(source);
    // One called where it is written keeps the body it runs now, with a
    // record too: it mostly runs once, and is flushed when it is idle
    if (deferred || (!lazyRoot && source.runsSoon && keepsLazyRecords() && canCompileAgain(source))) {
        auto lazy = std::make_shared<LazyFunction>();
        lazy->script = source.text->script;
        lazy->at = source.text->reparseAt;
        lazy->sourceName = sourceName_;
        lazy->mutedErrors = mutedErrors_;
        lazy->upvalues = std::move(fnState.upvalueNames);
        lazy->checkedUpvalues = std::move(fnState.checkedUpvalues);
        lazy->checkedUpvalues.shrink_to_fit();
        lazy->constUpvalues = std::move(fnState.constUpvalues);
        lazy->constUpvalues.shrink_to_fit();
        lazy->nameUpvalues = std::move(fnState.nameUpvalues);
        lazy->nameUpvalues.shrink_to_fit();
        if (source.lazyKind == LazyFunction::Kind::Method) lazy->name = source.name;   // the others parse theirs
        lazy->lineOffset = lineOffset_;
        lazy->entryLine = entryLine;
        lazy->entryColumn = entryColumn;
        lazy->exitLine = currentLine_;
        lazy->exitColumn = currentColumn_;
        lazy->end = source.text->endAt;
        lazy->arity = static_cast<uint16_t>(fn->arity());
        lazy->parameterSlots = layout.parameterSlots;
        lazy->hasRest = layout.hasRest;
        lazy->hasArgumentsSlot = layout.hasArgumentsSlot;
        lazy->usesArguments = layout.usesArguments;
        lazy->sloppyArguments = layout.sloppyArguments;
        lazy->yieldsAfterParameters = layout.yieldsAfterParameters;
        lazy->isAsync = fn->isAsync();
        lazy->usesSuper = source.isArrow ? source.arrowUsesSuper : source.usesSuper;
        lazy->arrowNewTarget = source.isArrow && source.text->arrowNewTarget;
        lazy->children = std::move(fnState.deferredChildren);
        lazy->kind = source.lazyKind;
        lazy->strict = outerStrict;
        if (lazyVerifyEnabled()) lazy->fingerprint = fingerprintOf(fnState.chunk);
        // Its enclosing function, if deferred too, compiles it from this record
        if (deferred && outerState) outerState->deferredChildren.push_back(lazy);
        fn->setLazySource(std::move(lazy));
    }
    // A deferred one was compiled for its early errors and its captures only:
    // the body is dropped with fnState, and compiled again on the first call
    if (!deferred) {
        // The function and its closures own the body and trace its constants: it
        // is no root, or a page's functions would never go (they hold each other)
        auto chunk = std::make_shared<BytecodeChunk>(std::move(fnState.chunk));
        chunk->dropRoot();
        fn->setBytecodeChunk(std::move(chunk));
    }

    // The function itself is compiled into no enclosing code
    if (lazyRoot) return;
    emitClosureOperands(fn, fnState.upvalues);
}

// Default values and destructured parameters, in parameter order.
void BytecodeGenerator::emitParameterPrologue(const std::vector<Frontend::FunctionParam>& params) {
    for (size_t i = 0; i < params.size(); i++) {
        const auto& param = params[i];
        const int slot = static_cast<int>(i) + 1;
        if (param.defaultValue) {
            emitLocal(Opcode::OP_GET_LOCAL, slot);
            // (a function in the default has parameters of its own: saved)
            const auto* const outerParams = uninitializedParams_;
            const size_t outerFirst = firstUninitializedParam_;
            CompilerState* const outerState = uninitializedParamsOf_;
            uninitializedParams_ = &params;
            firstUninitializedParam_ = i;
            uninitializedParamsOf_ = current_;
            emitDefaultValue(param.defaultValue.get(), param.pattern.get());
            uninitializedParams_ = outerParams;
            firstUninitializedParam_ = outerFirst;
            uninitializedParamsOf_ = outerState;
            emitLocal(Opcode::OP_SET_LOCAL, slot);
            emit(Opcode::OP_POP);
        }
        if (!identifierName(param.pattern.get())) {
            emitLocal(Opcode::OP_GET_LOCAL, slot);
            emitBinding(param.pattern.get(), BindingKind::Let);
        }
    }
}

// =============================================================================
// Bindings and destructuring
// =============================================================================

bool BytecodeGenerator::bindsToLocals(BindingKind kind) const {
    return (kind == BindingKind::Let || kind == BindingKind::Const) &&
           !(current_->isScript && current_->scopeDepth == 0);
}

// Replaces an undefined value on top of the stack with a default. When the
// binding it belongs to is a plain name, that name is the default's inferred
// name: `function f(cb = () => {})` and `var [cb = () => {}] = []` both name
// the arrow function `cb`.
void BytecodeGenerator::emitDefaultValue(const Frontend::Expression* defaultValue,
                                         const Frontend::Expression* target) {
    emit(Opcode::OP_DUP);
    emitConstant(Runtime::Value::undefined());
    emit(Opcode::OP_STRICT_EQUAL);
    size_t keep = emitJump(Opcode::OP_JUMP_IF_FALSE);
    emit(Opcode::OP_POP);  // Comparison
    emit(Opcode::OP_POP);  // undefined
    const std::string* inferred = target ? identifierName(target) : nullptr;
    if (inferred) compileNamedValue(defaultValue, *inferred);
    else compileExpression(defaultValue);
    size_t done = emitJump(Opcode::OP_JUMP);
    patchJump(keep);
    emit(Opcode::OP_POP);  // Comparison
    patchJump(done);
}

// Binds the value on top of the stack. Var and Assign bindings consume it;
// Let/Const bindings in a block or function turn it into the new local.
void BytecodeGenerator::emitBinding(const Frontend::Expression* target, BindingKind kind) {
    switch (target->type()) {
        case Frontend::NodeType::Identifier: {
            const std::string& name = static_cast<const Frontend::IdentifierExpr*>(target)->name();
            switch (kind) {
                case BindingKind::Var:
                    emitVarStore(name);
                    break;
                case BindingKind::Let:
                case BindingKind::Const:
                    emitLexicalBinding(name, kind == BindingKind::Const);
                    break;
                case BindingKind::Assign: {
                    const size_t taken = emitWithLateStore(name);
                    emitStoreVariable(name);
                    emit(Opcode::OP_POP);
                    if (taken != SIZE_MAX) patchJump(taken);
                    break;
                }
            }
            return;
        }
        case Frontend::NodeType::AssignmentPattern: {
            const auto* pattern = static_cast<const Frontend::AssignmentPatternExpr*>(target);
            emitDefaultValue(pattern->right(), pattern->left());
            emitBinding(pattern->left(), kind);
            return;
        }
        case Frontend::NodeType::AssignmentExpression: {
            // [a = 1] = ... parses as an array literal holding an assignment
            const auto* assign = static_cast<const Frontend::AssignmentExpr*>(target);
            if (kind == BindingKind::Assign && assign->op() == Frontend::TokenType::Assign) {
                emitDefaultValue(assign->right(), assign->left());
                emitBinding(assign->left(), kind);
                return;
            }
            break;
        }
        case Frontend::NodeType::MemberExpression: {
            if (kind != BindingKind::Assign) break;
            const auto* member = static_cast<const Frontend::MemberExpr*>(target);
            if (member->object()->type() == Frontend::NodeType::SuperExpression) {
                emitSuperReference(member);              // [value, this, base, key]
                emit(Opcode::OP_PICK);
                emit(static_cast<uint8_t>(3));
                emit(Opcode::OP_SUPER_SET);              // [value, value]
                emit(Opcode::OP_POP);
                emit(Opcode::OP_POP);
                return;
            }
            compileExpression(member->object());
            if (member->isComputed()) {
                compileExpression(member->property());   // [value, obj, key]
                emit(Opcode::OP_PICK);
                emit(static_cast<uint8_t>(2));           // [value, obj, key, value]
                emit(Opcode::OP_SET_ELEMENT);            // [value, value]
                emit(Opcode::OP_POP);
            } else {
                emit(Opcode::OP_SWAP);                   // [obj, value]
                emitNameOperand(Opcode::OP_SET_PROPERTY,
                    static_cast<const Frontend::IdentifierExpr*>(member->property())->name());
            }
            emit(Opcode::OP_POP);
            return;
        }
        case Frontend::NodeType::ObjectPattern:
        case Frontend::NodeType::ArrayPattern:
            emitPattern(target, kind);
            return;
        case Frontend::NodeType::ObjectExpression:
        case Frontend::NodeType::ArrayExpression:
            if (kind == BindingKind::Assign) {
                emitPattern(target, kind);
                return;
            }
            break;
        case Frontend::NodeType::CallExpression:   // for (f() of x), in sloppy code
            if (kind != BindingKind::Assign) break;
            emitCallTargetError(target);
            emit(Opcode::OP_POP);
            emit(Opcode::OP_POP);
            return;
        default:
            break;
    }
    error(target, "Invalid destructuring target");
    emit(Opcode::OP_POP);
}

// [] -> [undefined]: a call where a target is due runs, then is an error
void BytecodeGenerator::emitCallTargetError(const Frontend::Expression* call) {
    compileExpression(call);
    emitNameOperand(Opcode::OP_THROW_REFERENCE, "Invalid left-hand side in assignment");
}

void BytecodeGenerator::emitPattern(const Frontend::Expression* pattern, BindingKind kind) {
    if (bindsToLocals(kind)) {
        // New bindings become locals above the source, so the source stays in
        // a hidden slot until the scope ends
        int sourceSlot = addTemporary("pattern");
        // `{a = b, b}`: names used before they are bound need their slots
        // now (a statement's declaration has made them already)
        std::vector<std::string> names;
        collectPatternNames(pattern, names);
        if (!names.empty() && !isReserved(names.front())) {
            std::vector<std::string> unbound = names;
            if (bindingMayUse(pattern, unbound)) for (const auto& name : names) reserveLexicalSlot(name);
        }
        emitPatternElements(pattern, kind, sourceSlot);
        // With slots made ahead there is nothing above it, and it goes now: a
        // switch clause may leave no slot that the other clauses do not have
        if (static_cast<int>(current_->locals.size()) - 1 == sourceSlot) {
            emit(Opcode::OP_POP);
            current_->popLocal();
        }
        return;
    }
    emitPatternElements(pattern, kind, -1);
    emit(Opcode::OP_POP);
}

// Binds one element of an array pattern to the next value of the iterator (in
// iteratorSlot, or on top of the stack when that is -1), or to an array of all
// the values left when `rest`. The object and key of a member target are
// evaluated before the value is taken (ECMA-262 13.15.5.5).
void BytecodeGenerator::emitIteratorElement(const Frontend::Expression* element, BindingKind kind,
                                            int iteratorSlot, bool rest) {
    // Pushes the value; `above` stack values lie over the iterator
    auto emitValue = [&](uint8_t above) {
        if (rest) {
            emit(Opcode::OP_CREATE_ARRAY);
            emitShort(0);
            above++;
        }
        if (iteratorSlot >= 0) {
            emitLocal(Opcode::OP_GET_LOCAL, iteratorSlot);
        } else {
            emit(Opcode::OP_PICK);
            emit(above);
        }
        emit(rest ? Opcode::OP_SPREAD : Opcode::OP_ITERATOR_VALUE);
    };

    const Frontend::Expression* target = element;
    const Frontend::Expression* defaultValue = nullptr;
    if (element->type() == Frontend::NodeType::AssignmentExpression) {
        const auto* assign = static_cast<const Frontend::AssignmentExpr*>(element);
        if (assign->op() == Frontend::TokenType::Assign) {
            target = assign->left();
            defaultValue = assign->right();
        }
    } else if (element->type() == Frontend::NodeType::AssignmentPattern) {
        const auto* pattern = static_cast<const Frontend::AssignmentPatternExpr*>(element);
        target = pattern->left();
        defaultValue = pattern->right();
    }
    if (kind != BindingKind::Assign || target->type() != Frontend::NodeType::MemberExpression) {
        emitValue(0);
        emitBinding(element, kind);
        return;
    }

    const auto* member = static_cast<const Frontend::MemberExpr*>(target);
    if (member->object()->type() == Frontend::NodeType::SuperExpression) {
        emitSuperReference(member);
        emitValue(3);
        if (defaultValue) emitDefaultValue(defaultValue, target);
        emit(Opcode::OP_SUPER_SET);
        emit(Opcode::OP_POP);
        return;
    }
    compileExpression(member->object());
    if (member->isComputed()) compileExpression(member->property());
    emitValue(member->isComputed() ? 2 : 1);
    if (defaultValue) emitDefaultValue(defaultValue, target);
    if (member->isComputed()) {
        emit(Opcode::OP_SET_ELEMENT);
    } else {
        emitNameOperand(Opcode::OP_SET_PROPERTY,
            static_cast<const Frontend::IdentifierExpr*>(member->property())->name());
    }
    emit(Opcode::OP_POP);
}

// Extracts each element of the source (in sourceSlot, or on top of the stack
// when sourceSlot is -1) and binds it. Leaves a value in the source's place:
// the source, or its iterator for an array pattern.
void BytecodeGenerator::emitPatternElements(const Frontend::Expression* pattern, BindingKind kind, int sourceSlot) {
    auto fetchSource = [&]() {
        if (sourceSlot >= 0) {
            emitLocal(Opcode::OP_GET_LOCAL, sourceSlot);
        } else {
            emit(Opcode::OP_DUP);
        }
    };

    const bool isArray = pattern->type() == Frontend::NodeType::ArrayPattern ||
                         pattern->type() == Frontend::NodeType::ArrayExpression;
    if (isArray) {
        std::vector<const Frontend::Expression*> elements;
        const Frontend::Expression* rest = nullptr;
        if (pattern->type() == Frontend::NodeType::ArrayPattern) {
            const auto* p = static_cast<const Frontend::ArrayPatternExpr*>(pattern);
            for (const auto& e : p->elements()) elements.push_back(e.get());
            rest = p->rest();
        } else {
            const auto* p = static_cast<const Frontend::ArrayExpr*>(pattern);
            for (const auto& e : p->elements()) elements.push_back(e.get());
            if (!elements.empty() && elements.back() &&
                elements.back()->type() == Frontend::NodeType::SpreadElement) {
                rest = static_cast<const Frontend::SpreadExpr*>(elements.back())->argument();
                elements.pop_back();
            }
        }
        if (rest && rest->type() == Frontend::NodeType::RestElement) {
            rest = static_cast<const Frontend::RestElem*>(rest)->argument();
        }

        // The source's iterator takes the source's place, and each element
        // takes one value from it: the source may never end. While the
        // elements bind, a return() out of a generator closes it (isIterator),
        // and so does a throw (VM::closeDroppedIterators).
        if (sourceSlot >= 0) {
            emitLocal(Opcode::OP_GET_LOCAL, sourceSlot);
            emit(Opcode::OP_GET_ITERATOR);
            emitLocal(Opcode::OP_SET_LOCAL, sourceSlot);
            emit(Opcode::OP_POP);
            current_->locals[static_cast<size_t>(sourceSlot)].isIterator = true;
            current_->locals[static_cast<size_t>(sourceSlot)].tryDepth = current_->tryDepth;
        } else {
            emit(Opcode::OP_GET_ITERATOR);
        }

        for (const Frontend::Expression* element : elements) {
            if (!element) {  // Hole: takes a value, binds nothing
                fetchSource();
                emit(Opcode::OP_ITERATOR_VALUE);
                emit(Opcode::OP_POP);
                continue;
            }
            if (element->type() == Frontend::NodeType::SpreadElement) {
                error(element, "Rest element must be last");
                continue;
            }
            emitIteratorElement(element, kind, sourceSlot, false);
        }
        if (rest) {
            emitIteratorElement(rest, kind, sourceSlot, true);   // runs it to its end
        } else {
            fetchSource();
            emit(Opcode::OP_ITERATOR_CLOSE);
        }
        if (sourceSlot >= 0) current_->locals[static_cast<size_t>(sourceSlot)].isIterator = false;
        return;
    }

    // Object pattern
    struct Entry {
        const Frontend::Expression* key;
        bool computed;
        const Frontend::Expression* target;
    };
    std::vector<Entry> entries;
    const Frontend::Expression* rest = nullptr;
    if (pattern->type() == Frontend::NodeType::ObjectPattern) {
        const auto* p = static_cast<const Frontend::ObjectPatternExpr*>(pattern);
        for (const auto& prop : p->properties()) {
            entries.push_back({prop.key.get(), prop.computed, prop.value.get()});
        }
        rest = p->rest();
    } else {
        // ({a, ...rest} = source): the spread entry is the rest target
        const auto* p = static_cast<const Frontend::ObjectExpr*>(pattern);
        for (const auto& prop : p->properties()) {
            if (prop.spread) {
                rest = prop.value.get();
                continue;
            }
            entries.push_back({prop.key.get(), prop.computed, prop.value.get()});
        }
    }
    if (rest && rest->type() == Frontend::NodeType::RestElement) {
        rest = static_cast<const Frontend::RestElem*>(rest)->argument();
    }

    if (entries.empty()) {
        // RequireObjectCoercible (ECMA-262 8.6.2, 13.15.5.2): `var {} = null`
        // and `({...r} = undefined)` throw though no property is read
        fetchSource();
        emit(Opcode::OP_REQUIRE_OBJECT);
        emit(Opcode::OP_POP);
    }
    for (const auto& entry : entries) {
        fetchSource();
        std::string key;
        if (entry.computed) {
            compileExpression(entry.key);
            emit(Opcode::OP_GET_ELEMENT);
        } else if (staticPropertyKey(entry.key, key)) {
            emitNameOperand(Opcode::OP_GET_PROPERTY, key);
        } else {
            error(entry.key, "Invalid property name in pattern");
            emit(Opcode::OP_POP);
            continue;
        }
        emitBinding(entry.target, kind);
    }
    if (rest) {
        // {a, ...rest}: a copy of the source without the named keys
        fetchSource();
        size_t keyCount = 0;
        for (const auto& entry : entries) {
            std::string key;
            if (entry.computed) {
                compileExpression(entry.key);
            } else if (staticPropertyKey(entry.key, key)) {
                emitConstant(Runtime::Value::string(new Runtime::String(key)));
            } else {
                continue;
            }
            keyCount++;
        }
        if (keyCount > 255) {
            error(pattern, "Too many properties before a rest element (max 255)");
            keyCount = 0;
        }
        emit(Opcode::OP_OBJECT_REST);
        emit(static_cast<uint8_t>(keyCount));
        emitBinding(rest, kind);
    }
}

// var binding: a global at script level, else the function's hoisted slot.
void BytecodeGenerator::emitVarStore(const std::string& name) {
    // In a with body `var x = v` assigns to the object's x when it has one
    // (the var itself was made, undefined, when the function was entered)
    const size_t taken = emitWithLateStore(name);
    emitPlainVarStore(name);
    if (taken != SIZE_MAX) patchJump(taken);
}

void BytecodeGenerator::emitPlainVarStore(const std::string& name) {
    // `var x = v` assigns to whatever `x` names where it is written: the
    // script's global, but also a catch parameter of that name (B.3.4), or
    // strict eval code's own var
    if (current_->isScript && !current_->isEvalCode && current_->findLocal(name) < 0) {
        emitNameOperand(Opcode::OP_DEFINE_GLOBAL, name);
        return;
    }
    int slot = resolveLocal(name);
    if (slot >= 0) {
        emitLocal(slot >= 1 && slot <= current_->mappedParameters ? Opcode::OP_SET_PARAMETER : Opcode::OP_SET_LOCAL, slot);
        emit(Opcode::OP_POP);
        return;
    }
    emitStoreVariable(name);
    emit(Opcode::OP_POP);
}

// let/const/class binding: at script top level a global that is not a
// property of the global object (declared when the script starts), else a
// new local in the current block (or a slot reserved for it ahead of time).
void BytecodeGenerator::emitLexicalBinding(const std::string& name, bool isConst) {
    if (current_->isScript && current_->scopeDepth == 0) {
        emitNameOperand(isConst ? Opcode::OP_INIT_CONST : Opcode::OP_INIT_LEXICAL, name);
        return;
    }
    if (isReserved(name)) {
        const int slot = resolveLocal(name);
        current_->locals[slot].isConst = isConst;
        current_->locals[slot].initialized = true;
        emitLocal(Opcode::OP_SET_LOCAL, slot);
        emit(Opcode::OP_POP);
        return;
    }
    declareVariable(name, isConst);
}

// Assignment to a name; the value stays on the stack as the expression's value.
void BytecodeGenerator::emitStoreVariable(const std::string& name, bool wasRead) {
    int local = resolveLocal(name);
    if (local != -1) {
        if (current_->locals[local].isConst) {
            // A TypeError when it runs, not an early error (ECMA-262 9.1.1.1.5
            // SetMutableBinding): a script with one in code that never runs
            // is fine. Before the declaration the ReferenceError comes first.
            if (!wasRead && !current_->locals[local].initialized) {
                emitLocal(Opcode::OP_GET_LOCAL_CHECKED, local);
                emit(Opcode::OP_POP);
            }
            // A named function expression's own name: sloppy code's
            // assignment to it does nothing
            if (current_->locals[local].isFunctionName && !current_->strict) return;
            emitNameOperand(Opcode::OP_THROW_CONST_ASSIGN, name);
            return;
        }
        if (local >= 1 && local <= current_->mappedParameters) {
            emitLocal(Opcode::OP_SET_PARAMETER, local);   // its arguments element follows
            return;
        }
        emitLocal(wasRead || current_->locals[local].initialized ? Opcode::OP_SET_LOCAL : Opcode::OP_SET_LOCAL_CHECKED, local);
        return;
    }
    int upvalue = resolveUpvalue(name);
    if (upvalue != -1) {
        if (const uint8_t immutable = current_->immutableUpvalue(upvalue)) {
            // A const of an enclosing function, or the own name of a named
            // function expression around this one
            if (!wasRead && current_->checksUpvalue(upvalue)) {
                emitLocal(Opcode::OP_GET_UPVALUE_CHECKED, upvalue);
                emit(Opcode::OP_POP);
            }
            if (immutable == kImmutableFunctionName && !current_->strict) return;
            emitNameOperand(Opcode::OP_THROW_CONST_ASSIGN, name);
            return;
        }
        emitLocal(wasRead || !current_->checksUpvalue(upvalue) ? Opcode::OP_SET_UPVALUE : Opcode::OP_SET_UPVALUE_CHECKED, upvalue);
        return;
    }
    if (moduleImports_.count(name)) {
        error("Assignment to constant variable '" + name + "' (an import)");
        return;
    }
    emitNameOperand(Opcode::OP_SET_GLOBAL, name);
}

bool BytecodeGenerator::isAssignmentPattern(const Frontend::Expression* expr) const {
    switch (expr->type()) {
        case Frontend::NodeType::ArrayExpression:
        case Frontend::NodeType::ObjectExpression:
        case Frontend::NodeType::ArrayPattern:
        case Frontend::NodeType::ObjectPattern:
            return true;
        default:
            return false;
    }
}

// =============================================================================
// Expressions
// =============================================================================

void BytecodeGenerator::compileExpression(const Frontend::Expression* expr) {
    if (Utils::nativeStackLow()) throw Runtime::JSError("RangeError", "Maximum call stack size exceeded");
    if (!expr) {
        emitConstant(Runtime::Value::undefined());
        return;
    }

    currentLine_ = expr->location().line;
    if (expr->location().line) currentColumn_ = expr->location().column;
    // Set by a member or call compiling its object/callee: this expression
    // continues that optional chain (only the very next expression does)
    const bool chainContinuation = chainContinuation_;
    chainContinuation_ = false;

    switch (expr->type()) {
        case Frontend::NodeType::Literal:
            compileLiteral(static_cast<const Frontend::LiteralExpr*>(expr));
            break;
        case Frontend::NodeType::Identifier:
            compileIdentifier(static_cast<const Frontend::IdentifierExpr*>(expr));
            break;
        case Frontend::NodeType::BinaryExpression:
            compileBinaryExpression(static_cast<const Frontend::BinaryExpr*>(expr));
            break;
        case Frontend::NodeType::UnaryExpression:
            compileUnaryExpression(static_cast<const Frontend::UnaryExpr*>(expr));
            break;
        case Frontend::NodeType::LogicalExpression:
            compileLogicalExpression(static_cast<const Frontend::LogicalExpr*>(expr));
            break;
        case Frontend::NodeType::AssignmentExpression:
            compileAssignmentExpression(static_cast<const Frontend::AssignmentExpr*>(expr));
            break;
        case Frontend::NodeType::CallExpression:
        case Frontend::NodeType::MemberExpression:
            compileChainExpression(expr, chainContinuation);
            break;
        case Frontend::NodeType::ArrayExpression:
            compileArrayExpression(static_cast<const Frontend::ArrayExpr*>(expr));
            break;
        case Frontend::NodeType::ObjectExpression:
            compileObjectExpression(static_cast<const Frontend::ObjectExpr*>(expr));
            break;
        case Frontend::NodeType::ConditionalExpression:
            compileConditionalExpression(static_cast<const Frontend::ConditionalExpr*>(expr));
            break;
        case Frontend::NodeType::ThisExpression:
            compileThisExpression(static_cast<const Frontend::ThisExpr*>(expr));
            break;
        case Frontend::NodeType::ArrowFunction:
            compileArrowFunction(static_cast<const Frontend::ArrowFunctionExpr*>(expr));
            break;
        case Frontend::NodeType::FunctionExpression:
            compileFunctionExpression(static_cast<const Frontend::FunctionExpr*>(expr));
            break;
        case Frontend::NodeType::AwaitExpression:
            compileAwaitExpression(static_cast<const Frontend::AwaitExpr*>(expr));
            break;
        case Frontend::NodeType::YieldExpression:
            compileYieldExpression(static_cast<const Frontend::YieldExpr*>(expr));
            break;
        case Frontend::NodeType::UpdateExpression:
            compileUpdateExpression(static_cast<const Frontend::UpdateExpr*>(expr));
            break;
        case Frontend::NodeType::NewExpression:
            compileNewExpression(static_cast<const Frontend::NewExpr*>(expr));
            break;
        case Frontend::NodeType::TemplateLiteral:
            compileTemplateLiteral(static_cast<const Frontend::TemplateLiteralExpr*>(expr));
            break;
        case Frontend::NodeType::TaggedTemplateExpression: {
            // One strings array per template site, made here and kept in the
            // constant pool, so a tag sees the same array on every call
            // (lit-html and friends cache on it)
            const auto* site = static_cast<const Frontend::TemplateObjectExpr*>(expr);
            std::vector<Runtime::Value> cooked, raw;
            for (const std::string& part : site->cooked()) cooked.push_back(Runtime::Value::string(new Runtime::String(part)));
            for (const std::string& part : site->raw()) raw.push_back(Runtime::Value::string(new Runtime::String(part)));
            // Both arrays are frozen (ECMA-262 13.2.8.4 GetTemplateObject)
            auto* rawArray = new Runtime::Array(std::move(raw));
            rawArray->lockOwnProperties(true);
            auto* strings = new Runtime::Array(std::move(cooked));
            Runtime::PropertyDescriptor rawProperty;
            rawProperty.value = Runtime::Value::object(rawArray);
            rawProperty.attributes = Runtime::PropertyAttribute::None;
            strings->defineProperty("raw", rawProperty);
            strings->lockOwnProperties(true);
            emitConstant(Runtime::Value::object(strings));
            break;
        }
        case Frontend::NodeType::ClassExpression:
            compileClassExpression(static_cast<const Frontend::ClassExpr*>(expr));
            break;
        case Frontend::NodeType::SuperExpression:
            error(expr, "'super' keyword unexpected here");
            emitConstant(Runtime::Value::undefined());
            break;
        case Frontend::NodeType::SpreadElement:
            error(expr, "Unexpected spread element");
            emitConstant(Runtime::Value::undefined());
            break;
        case Frontend::NodeType::RestElement:
        case Frontend::NodeType::ObjectPattern:
        case Frontend::NodeType::ArrayPattern:
        case Frontend::NodeType::AssignmentPattern:
            error(expr, "Pattern used as a value");
            emitConstant(Runtime::Value::undefined());
            break;
        default:
            error(expr, "Unsupported expression");
            emitConstant(Runtime::Value::undefined());
            break;
    }
}

void BytecodeGenerator::compileLiteral(const Frontend::LiteralExpr* expr) {
    const auto& value = expr->value();

    if (std::holds_alternative<double>(value)) {
        emitConstant(Runtime::Value::number(std::get<double>(value)));
    } else if (std::holds_alternative<Frontend::BigIntLiteral>(value)) {
        Runtime::BigInt big;
        Runtime::BigInt::parse(std::get<Frontend::BigIntLiteral>(value).digits, big);
        emitConstant(Runtime::Value::bigint(new Runtime::BigIntObject(std::move(big))));
    } else if (std::holds_alternative<std::string>(value)) {
        size_t index = nameConstant(std::get<std::string>(value));
        if (index <= 255) {
            emit(Opcode::OP_CONSTANT);
            emit(static_cast<uint8_t>(index));
        } else {
            emitIndexed(Opcode::OP_CONSTANT_LONG, index);
        }
    } else if (std::holds_alternative<bool>(value)) {
        emit(std::get<bool>(value) ? Opcode::OP_TRUE : Opcode::OP_FALSE);
    } else {
        emit(Opcode::OP_NIL);  // null
    }
}

void BytecodeGenerator::compileIdentifier(const Frontend::IdentifierExpr* expr) {
    const std::string& name = expr->name();
    if (name == "new.target") {  // the parser's form of the meta property
        if (current_->findLocal("this") >= 0) {
            emit(Opcode::OP_NEW_TARGET);
            return;
        }
        // An arrow function's (and eval code's) is that of the function around
        // it; one without the local is a class field initializer: undefined
        CompilerState* owner = current_;
        while (owner->enclosing && owner->findLocal("this") < 0) owner = owner->enclosing;
        if (owner->findLocal("this") >= 0 && owner->findLocal(" new.target") < 0) emitConstant(Runtime::Value::undefined());
        else emitHiddenLoad(" new.target");
        return;
    }
    if (emitWithBase(name)) {                           // [base]
        const size_t plain = emitJump(Opcode::OP_JUMP_IF_NIL);
        emitNameOperand(Opcode::OP_GET_PROPERTY, name);
        const size_t done = emitJump(Opcode::OP_JUMP);
        patchJump(plain);
        emit(Opcode::OP_POP);
        emitLoadVariable(name);
        patchJump(done);
        return;
    }
    emitLoadVariable(name);
}

void BytecodeGenerator::emitLoadVariable(const std::string& name) {
    int local = resolveLocal(name);
    if (uninitializedParams_ && uninitializedParamsOf_ == current_ && local != -1) {
        // `function f(a = b, b)`, `function f(a = a)`: the default reads a
        // parameter that is not initialized yet, whatever was passed for it
        for (size_t i = firstUninitializedParam_; i < uninitializedParams_->size(); i++) {
            const std::string* parameter = identifierName((*uninitializedParams_)[i].pattern.get());
            if (parameter && *parameter == name && local == static_cast<int>(i) + 1) {
                emitNameOperand(Opcode::OP_THROW_UNINITIALIZED, name);
                break;
            }
        }
    }
    if (local != -1) {
        emitLocal(current_->locals[local].initialized ? Opcode::OP_GET_LOCAL : Opcode::OP_GET_LOCAL_CHECKED, local);
        return;
    }

    int upvalue = resolveUpvalue(name);
    if (upvalue != -1) {
        emitLocal(current_->checksUpvalue(upvalue) ? Opcode::OP_GET_UPVALUE_CHECKED : Opcode::OP_GET_UPVALUE, upvalue);
        return;
    }

    if (emitModuleImport(name)) return;
    if (name == "import.meta") {  // the parser's form of the meta property
        emitHiddenLoad(" meta");
        return;
    }

    if (name == "undefined") {
        emitConstant(Runtime::Value::undefined());
        return;
    }
    emitNameOperand(Opcode::OP_GET_GLOBAL, name);
}

void BytecodeGenerator::compileBinaryExpression(const Frontend::BinaryExpr* expr) {
    // Comma operator: evaluate left, discard, keep right
    if (expr->op() == Frontend::TokenType::Comma) {
        compileExpression(expr->left());
        emit(Opcode::OP_POP);
        compileExpression(expr->right());
        return;
    }

    compileExpression(expr->left());
    compileExpression(expr->right());

    switch (expr->op()) {
        case Frontend::TokenType::Plus: emit(Opcode::OP_ADD); break;
        case Frontend::TokenType::Minus: emit(Opcode::OP_SUBTRACT); break;
        case Frontend::TokenType::Star: emit(Opcode::OP_MULTIPLY); break;
        case Frontend::TokenType::Slash: emit(Opcode::OP_DIVIDE); break;
        case Frontend::TokenType::Percent: emit(Opcode::OP_MODULO); break;
        case Frontend::TokenType::StarStar: emit(Opcode::OP_POWER); break;
        case Frontend::TokenType::Equal: emit(Opcode::OP_EQUAL); break;
        case Frontend::TokenType::StrictEqual: emit(Opcode::OP_STRICT_EQUAL); break;
        case Frontend::TokenType::NotEqual: emit(Opcode::OP_NOT_EQUAL); break;
        case Frontend::TokenType::StrictNotEqual: emit(Opcode::OP_STRICT_NOT_EQUAL); break;
        case Frontend::TokenType::Less: emit(Opcode::OP_LESS); break;
        case Frontend::TokenType::LessEqual: emit(Opcode::OP_LESS_EQUAL); break;
        case Frontend::TokenType::Greater: emit(Opcode::OP_GREATER); break;
        case Frontend::TokenType::GreaterEqual: emit(Opcode::OP_GREATER_EQUAL); break;
        case Frontend::TokenType::Ampersand: emit(Opcode::OP_BITWISE_AND); break;
        case Frontend::TokenType::Pipe: emit(Opcode::OP_BITWISE_OR); break;
        case Frontend::TokenType::Caret: emit(Opcode::OP_BITWISE_XOR); break;
        case Frontend::TokenType::LeftShift: emit(Opcode::OP_LEFT_SHIFT); break;
        case Frontend::TokenType::RightShift: emit(Opcode::OP_RIGHT_SHIFT); break;
        case Frontend::TokenType::UnsignedRightShift: emit(Opcode::OP_UNSIGNED_RIGHT_SHIFT); break;
        case Frontend::TokenType::Instanceof: emit(Opcode::OP_INSTANCEOF); break;
        case Frontend::TokenType::In: emit(Opcode::OP_IN); break;
        default:
            error(expr, "Unknown binary operator");
            break;
    }
}

void BytecodeGenerator::compileUnaryExpression(const Frontend::UnaryExpr* expr) {
    if (expr->op() == Frontend::TokenType::Delete) {
        const Frontend::Expression* target = expr->argument();
        if (target->type() == Frontend::NodeType::MemberExpression) {
            const auto* member = static_cast<const Frontend::MemberExpr*>(target);
            if (member->object()->type() == Frontend::NodeType::SuperExpression) {
                // 13.5.1.2 step 5.b, once the reference is evaluated
                compileThisExpression(nullptr);
                emit(Opcode::OP_POP);
                if (member->isComputed()) {
                    compileExpression(member->property());
                    emit(Opcode::OP_POP);
                }
                emitNameOperand(Opcode::OP_THROW_REFERENCE, "Unsupported reference to 'super'");
                emitConstant(Runtime::Value::undefined());
                return;
            }
            compileExpression(member->object());
            // delete a?.b: a null or undefined `a` short-circuits to true
            // (Nuxt's `delete i.props?.ref` threw "Cannot convert null to object")
            // (an optional link earlier in the chain, `delete a?.b.c`, is
            // treated alike when the object comes out null or undefined)
            bool optionalChain = member->isOptional();
            for (const Frontend::Expression* link = member->object(); link && !optionalChain;) {
                if (link->type() == Frontend::NodeType::MemberExpression) {
                    const auto* m = static_cast<const Frontend::MemberExpr*>(link);
                    optionalChain = m->isOptional();
                    link = m->object();
                } else if (link->type() == Frontend::NodeType::CallExpression) {
                    const auto* c = static_cast<const Frontend::CallExpr*>(link);
                    optionalChain = c->isOptional();
                    link = c->callee();
                } else {
                    break;
                }
            }
            size_t nilJump = optionalChain ? emitJump(Opcode::OP_JUMP_IF_NIL) : SIZE_MAX;
            if (member->isComputed()) {
                compileExpression(member->property());
                emit(Opcode::OP_DELETE_ELEMENT);
            } else {
                emitNameOperand(Opcode::OP_DELETE_PROPERTY,
                    static_cast<const Frontend::IdentifierExpr*>(member->property())->name());
            }
            if (nilJump != SIZE_MAX) {
                size_t doneJump = emitJump(Opcode::OP_JUMP);
                patchJump(nilJump);
                emit(Opcode::OP_POP);
                emit(Opcode::OP_TRUE);
                patchJump(doneJump);
            }
        } else if (target->type() == Frontend::NodeType::Identifier) {
            const std::string& name = static_cast<const Frontend::IdentifierExpr*>(target)->name();
            // A declared variable stays; a property of the global object goes
            // if it may, and a name that is nowhere is gone already
            auto deletePlain = [&]() {
                if (name[0] == '@' || name.find_first_of(".(") != std::string::npos) {
                    emit(Opcode::OP_TRUE);              // new.target: no reference
                } else if (resolveLocal(name) != -1 || resolveUpvalue(name) != -1 || moduleImports_.count(name)) {
                    emit(Opcode::OP_FALSE);
                } else {
                    emitNameOperand(Opcode::OP_DELETE_GLOBAL, name);
                }
            };
            if (emitWithBase(name)) {                   // a with object's property is deleted from it
                const size_t plain = emitJump(Opcode::OP_JUMP_IF_NIL);
                emitNameOperand(Opcode::OP_DELETE_PROPERTY, name);
                const size_t done = emitJump(Opcode::OP_JUMP);
                patchJump(plain);
                emit(Opcode::OP_POP);
                deletePlain();
                patchJump(done);
            } else {
                deletePlain();
            }
        } else {
            compileExpression(target);
            emit(Opcode::OP_POP);
            emit(Opcode::OP_TRUE);
        }
        return;
    }

    // typeof of a name that may not be declared reads it without a ReferenceError
    if (expr->op() == Frontend::TokenType::Typeof &&
        expr->argument()->type() == Frontend::NodeType::Identifier) {
        const std::string& name = static_cast<const Frontend::IdentifierExpr*>(expr->argument())->name();
        const bool undeclared = name != "undefined" && name != "new.target" && resolveLocal(name) == -1 &&
                                resolveUpvalue(name) == -1 && !moduleImports_.count(name);
        if (emitWithBase(name)) {                       // [base]
            const size_t plain = emitJump(Opcode::OP_JUMP_IF_NIL);
            emitNameOperand(Opcode::OP_GET_PROPERTY, name);
            const size_t done = emitJump(Opcode::OP_JUMP);
            patchJump(plain);
            emit(Opcode::OP_POP);
            if (undeclared) emitNameOperand(Opcode::OP_GET_GLOBAL_TYPEOF, name);
            else emitLoadVariable(name);
            patchJump(done);
            emit(Opcode::OP_TYPEOF);
            return;
        }
        if (undeclared) {
            emitNameOperand(Opcode::OP_GET_GLOBAL_TYPEOF, name);
            emit(Opcode::OP_TYPEOF);
            return;
        }
    }

    compileExpression(expr->argument());

    switch (expr->op()) {
        case Frontend::TokenType::Minus: emit(Opcode::OP_NEGATE); break;
        case Frontend::TokenType::Plus: emit(Opcode::OP_TO_NUMBER); break;
        case Frontend::TokenType::Not: emit(Opcode::OP_NOT); break;
        case Frontend::TokenType::Tilde: emit(Opcode::OP_BITWISE_NOT); break;
        case Frontend::TokenType::Typeof: emit(Opcode::OP_TYPEOF); break;
        case Frontend::TokenType::Void:
            emit(Opcode::OP_POP);
            emitConstant(Runtime::Value::undefined());
            break;
        default:
            error(expr, "Unknown unary operator");
            break;
    }
}

void BytecodeGenerator::compileLogicalExpression(const Frontend::LogicalExpr* expr) {
    compileExpression(expr->left());

    if (expr->op() == Frontend::TokenType::And) {
        size_t endJump = emitJump(Opcode::OP_JUMP_IF_FALSE);
        emit(Opcode::OP_POP);
        compileExpression(expr->right());
        patchJump(endJump);
    } else if (expr->op() == Frontend::TokenType::Or) {
        size_t elseJump = emitJump(Opcode::OP_JUMP_IF_FALSE);
        size_t endJump = emitJump(Opcode::OP_JUMP);
        patchJump(elseJump);
        emit(Opcode::OP_POP);
        compileExpression(expr->right());
        patchJump(endJump);
    } else if (expr->op() == Frontend::TokenType::QuestionQuestion) {
        size_t elseJump = emitJump(Opcode::OP_JUMP_IF_NIL);
        size_t endJump = emitJump(Opcode::OP_JUMP);
        patchJump(elseJump);
        emit(Opcode::OP_POP);
        compileExpression(expr->right());
        patchJump(endJump);
    }
}

void BytecodeGenerator::compileConditionalExpression(const Frontend::ConditionalExpr* expr) {
    compileExpression(expr->test());

    size_t thenJump = emitJump(Opcode::OP_JUMP_IF_FALSE);
    emit(Opcode::OP_POP);
    compileExpression(expr->consequent());

    size_t elseJump = emitJump(Opcode::OP_JUMP);
    patchJump(thenJump);
    emit(Opcode::OP_POP);
    compileExpression(expr->alternate());
    patchJump(elseJump);
}

namespace {

// Arithmetic opcode of a compound assignment (+=, ...); OP_NOP for = and the
// logical forms, which short-circuit instead.
Opcode compoundOperator(Frontend::TokenType op) {
    switch (op) {
        case Frontend::TokenType::PlusAssign: return Opcode::OP_ADD;
        case Frontend::TokenType::MinusAssign: return Opcode::OP_SUBTRACT;
        case Frontend::TokenType::StarAssign: return Opcode::OP_MULTIPLY;
        case Frontend::TokenType::SlashAssign: return Opcode::OP_DIVIDE;
        case Frontend::TokenType::PercentAssign: return Opcode::OP_MODULO;
        case Frontend::TokenType::StarStarAssign: return Opcode::OP_POWER;
        case Frontend::TokenType::AmpersandAssign: return Opcode::OP_BITWISE_AND;
        case Frontend::TokenType::PipeAssign: return Opcode::OP_BITWISE_OR;
        case Frontend::TokenType::CaretAssign: return Opcode::OP_BITWISE_XOR;
        case Frontend::TokenType::LeftShiftAssign: return Opcode::OP_LEFT_SHIFT;
        case Frontend::TokenType::RightShiftAssign: return Opcode::OP_RIGHT_SHIFT;
        case Frontend::TokenType::UnsignedRightShiftAssign: return Opcode::OP_UNSIGNED_RIGHT_SHIFT;
        default: return Opcode::OP_NOP;
    }
}

// Short-circuit opcode of a logical assignment (&&=, ||=, ??=); OP_NOP otherwise.
Opcode logicalAssignOperator(Frontend::TokenType op) {
    switch (op) {
        case Frontend::TokenType::AndAssign: return Opcode::OP_AND;
        case Frontend::TokenType::OrAssign: return Opcode::OP_OR;
        case Frontend::TokenType::QuestionQuestionAssign: return Opcode::OP_NULLISH;
        default: return Opcode::OP_NOP;
    }
}

} // namespace

void BytecodeGenerator::compileAssignmentExpression(const Frontend::AssignmentExpr* expr) {
    const Frontend::Expression* left = expr->left();
    const Opcode arithmetic = compoundOperator(expr->op());
    const Opcode logical = logicalAssignOperator(expr->op());

    if (left->type() == Frontend::NodeType::CallExpression) {   // f() = x, in sloppy code
        emitCallTargetError(left);
        return;
    }

    if (isAssignmentPattern(left)) {
        if (expr->op() != Frontend::TokenType::Assign) {
            error(expr, "Invalid left-hand side in assignment");
            return;
        }
        // The value of the assignment is the source itself
        compileExpression(expr->right());
        emit(Opcode::OP_DUP);
        emitPatternElements(left, BindingKind::Assign, -1);
        emit(Opcode::OP_POP);
        return;
    }

    if (left->type() == Frontend::NodeType::MemberExpression &&
        static_cast<const Frontend::MemberExpr*>(left)->object()->type() == Frontend::NodeType::SuperExpression) {
        // super.x = v, super[k] op= v: [this, base, key] then the value
        const auto* member = static_cast<const Frontend::MemberExpr*>(left);
        emitSuperReference(member);                    // [this, base, key]
        if (logical != Opcode::OP_NOP || arithmetic != Opcode::OP_NOP) {
            emit(Opcode::OP_SUPER_ELEMENT);            // [this, base, key, current]
            emit(static_cast<uint8_t>(1));
        }
        if (logical != Opcode::OP_NOP) {
            const size_t skip = emitJump(logical);
            compileExpression(expr->right());
            emit(Opcode::OP_SUPER_SET);
            const size_t done = emitJump(Opcode::OP_JUMP);
            patchJump(skip);
            for (int i = 0; i < 3; i++) {              // the reference, under the current value
                emit(Opcode::OP_SWAP);
                emit(Opcode::OP_POP);
            }
            patchJump(done);
            return;
        }
        compileExpression(expr->right());
        if (arithmetic != Opcode::OP_NOP) emit(arithmetic);
        emit(Opcode::OP_SUPER_SET);                    // [value]
        return;
    }

    if (left->type() == Frontend::NodeType::MemberExpression) {
        const auto* member = static_cast<const Frontend::MemberExpr*>(left);
        const bool computed = member->isComputed();
        const std::string* name = computed ? nullptr
            : &static_cast<const Frontend::IdentifierExpr*>(member->property())->name();

        // Object, then the key, each evaluated once
        compileExpression(member->object());
        if (computed) compileExpression(member->property());

        auto emitRead = [&]() {
            if (computed) {
                emit(Opcode::OP_DUP2_REFERENCE);  // [obj, key, obj, key]
                emit(Opcode::OP_GET_ELEMENT);     // [obj, key, current]
            } else {
                emit(Opcode::OP_DUP);           // [obj, obj]
                emitNameOperand(Opcode::OP_GET_PROPERTY, *name);
            }
        };
        auto emitStore = [&]() {
            if (computed) {
                emit(Opcode::OP_SET_ELEMENT);
            } else {
                emitNameOperand(Opcode::OP_SET_PROPERTY, *name);
            }
        };

        if (logical != Opcode::OP_NOP) {
            emitRead();                         // [obj, (key), current]
            size_t skip = emitJump(logical);    // Keeps current and jumps, or pops it
            compileExpression(expr->right());
            emitStore();                        // [value]
            size_t done = emitJump(Opcode::OP_JUMP);
            patchJump(skip);
            // Short-circuited: drop the object (and key) below the current value
            if (computed) {
                emit(Opcode::OP_DUP_X2);        // [current, obj, key, current]
                emit(Opcode::OP_POP);
                emit(Opcode::OP_POP);
                emit(Opcode::OP_POP);
            } else {
                emit(Opcode::OP_SWAP);          // [current, obj]
                emit(Opcode::OP_POP);
            }
            patchJump(done);
            return;
        }

        if (arithmetic != Opcode::OP_NOP) emitRead();
        compileExpression(expr->right());
        if (arithmetic != Opcode::OP_NOP) emit(arithmetic);
        emitStore();                            // Leaves the stored value
        return;
    }

    const std::string* name = identifierName(left);
    if (!name) {
        error(expr, "Invalid left-hand side in assignment");
        compileExpression(expr->right());
        return;
    }

    // In a with body the name is resolved before the right side runs
    // (ECMA-262 13.15.2 step 1): the object that has it then takes the value
    if (emitWithBase(*name)) {                          // [base]
        if (logical != Opcode::OP_NOP) {
            emitWithValue(*name);                       // [base, current]
            size_t skip = emitJump(logical);
            compileNamedValue(expr->right(), *name);
            emitWithStore(*name, true);                 // [value]
            size_t done = emitJump(Opcode::OP_JUMP);
            patchJump(skip);
            emit(Opcode::OP_SWAP);                      // [current, base]
            emit(Opcode::OP_POP);
            patchJump(done);
            return;
        }
        if (arithmetic != Opcode::OP_NOP) {
            emitWithValue(*name);
            compileExpression(expr->right());
            emit(arithmetic);
        } else {
            compileNamedValue(expr->right(), *name);
        }
        emitWithStore(*name, arithmetic != Opcode::OP_NOP);
        return;
    }

    if (logical != Opcode::OP_NOP) {
        compileIdentifier(static_cast<const Frontend::IdentifierExpr*>(left));
        size_t skip = emitJump(logical);
        // x ||= function () {} names the function x (ECMA-262 13.15.2)
        compileNamedValue(expr->right(), *name);
        emitStoreVariable(*name, true);
        patchJump(skip);
        return;
    }
    if (arithmetic != Opcode::OP_NOP) {
        compileIdentifier(static_cast<const Frontend::IdentifierExpr*>(left));
        compileExpression(expr->right());
    } else {
        compileNamedValue(expr->right(), *name);
    }
    if (arithmetic != Opcode::OP_NOP) emit(arithmetic);
    emitStoreVariable(*name, arithmetic != Opcode::OP_NOP);
}

void BytecodeGenerator::compileUpdateExpression(const Frontend::UpdateExpr* expr) {
    const Frontend::Expression* arg = expr->argument();
    const bool isPrefix = expr->isPrefix();
    const Opcode step = expr->op() == Frontend::TokenType::PlusPlus
        ? Opcode::OP_INCREMENT : Opcode::OP_DECREMENT;

    if (arg->type() == Frontend::NodeType::CallExpression) {
        emitCallTargetError(arg);
        return;
    }

    if (const std::string* name = identifierName(arg)) {
        if (emitWithBase(*name)) {                      // [base]
            emitWithValue(*name);                       // [base, old]
            emit(Opcode::OP_TO_NUMERIC);
            if (!isPrefix) emit(Opcode::OP_DUP_X1);     // [old, base, old]
            emit(step);
            emitWithStore(*name, true);                 // [(old), new]
            if (!isPrefix) emit(Opcode::OP_POP);
            return;
        }
        compileIdentifier(static_cast<const Frontend::IdentifierExpr*>(arg));
        emit(Opcode::OP_TO_NUMERIC);
        if (!isPrefix) emit(Opcode::OP_DUP);   // [old, old]
        emit(step);                             // [(old), new]
        emitStoreVariable(*name, true);
        if (!isPrefix) emit(Opcode::OP_POP);    // [old]
        return;
    }

    if (arg->type() != Frontend::NodeType::MemberExpression) {
        error(expr, "Invalid update expression target");
        emitConstant(Runtime::Value::undefined());
        return;
    }

    // Read the current value, keeping object (and computed key) for the store
    const auto* member = static_cast<const Frontend::MemberExpr*>(arg);
    if (member->object()->type() == Frontend::NodeType::SuperExpression) {
        emitSuperReference(member);
        emit(Opcode::OP_SUPER_UPDATE);
        emit(static_cast<uint8_t>((step == Opcode::OP_DECREMENT ? SUPER_DECREMENT : 0) | (isPrefix ? SUPER_PREFIX : 0)));
        return;
    }
    compileExpression(member->object());
    if (member->isComputed()) {
        compileExpression(member->property());
        emit(Opcode::OP_DUP2_REFERENCE);            // [obj, key, obj, key]
        emit(Opcode::OP_GET_ELEMENT);               // [obj, key, old]
        emit(Opcode::OP_TO_NUMERIC);
        if (!isPrefix) emit(Opcode::OP_DUP_X2);     // [old, obj, key, old]
        emit(step);
        emit(Opcode::OP_SET_ELEMENT);
    } else {
        const std::string& name = static_cast<const Frontend::IdentifierExpr*>(member->property())->name();
        emit(Opcode::OP_DUP);                       // [obj, obj]
        emitNameOperand(Opcode::OP_GET_PROPERTY, name);  // [obj, old]
        emit(Opcode::OP_TO_NUMERIC);
        if (!isPrefix) emit(Opcode::OP_DUP_X1);     // [old, obj, old]
        emit(step);
        emitNameOperand(Opcode::OP_SET_PROPERTY, name);
    }
    // The store leaves the new value; postfix yields the old one saved below it
    if (!isPrefix) emit(Opcode::OP_POP);
}

// Array of call arguments, built at run time when any argument is spread.
void BytecodeGenerator::emitArgumentArray(const std::vector<Frontend::ExprPtr>& args) {
    emit(Opcode::OP_CREATE_ARRAY);
    emitShort(0);
    for (const auto& arg : args) {
        if (arg->type() == Frontend::NodeType::SpreadElement) {
            compileExpression(static_cast<const Frontend::SpreadExpr*>(arg.get())->argument());
            emit(Opcode::OP_SPREAD);
        } else {
            compileExpression(arg.get());
            emit(Opcode::OP_INIT_ELEMENT);
        }
    }
}

// Whether a member/call chain has a ?. link anywhere along its objects and callees
static bool chainHasOptionalLink(const Frontend::Expression* expr) {
    while (expr) {
        if (expr->type() == Frontend::NodeType::MemberExpression) {
            const auto* member = static_cast<const Frontend::MemberExpr*>(expr);
            if (member->isOptional()) return true;
            expr = member->object();
        } else if (expr->type() == Frontend::NodeType::CallExpression) {
            const auto* call = static_cast<const Frontend::CallExpr*>(expr);
            if (call->isOptional()) return true;
            expr = call->callee();
        } else {
            return false;
        }
    }
    return false;
}

// An optional chain short-circuits as a whole (ES2024 §13.3.9): a nullish
// value at any ?. link makes the entire chain undefined, so a?.b.c[0]()
// never reads .c. The outermost member/call of a chain collects the links'
// nil jumps (with how many values each leaves on the stack) and lands them
// all on one `undefined`.
void BytecodeGenerator::compileChainExpression(const Frontend::Expression* expr, bool continuation) {
    auto dispatch = [&]() {
        if (expr->type() == Frontend::NodeType::CallExpression)
            compileCallExpression(static_cast<const Frontend::CallExpr*>(expr));
        else
            compileMemberExpression(static_cast<const Frontend::MemberExpr*>(expr));
    };
    if (continuation && chainNilJumps_) {
        dispatch();
        return;
    }
    std::vector<std::pair<size_t, int>>* saved = chainNilJumps_;
    if (!chainHasOptionalLink(expr)) {
        chainNilJumps_ = nullptr;
        dispatch();
        chainNilJumps_ = saved;
        return;
    }
    std::vector<std::pair<size_t, int>> links;
    chainNilJumps_ = &links;
    dispatch();
    chainNilJumps_ = saved;
    if (links.empty()) return;
    size_t done = emitJump(Opcode::OP_JUMP);
    std::vector<size_t> toUndefined;
    for (const auto& [jump, depth] : links) {
        patchJump(jump);
        for (int i = 0; i < depth; i++) emit(Opcode::OP_POP);
        toUndefined.push_back(emitJump(Opcode::OP_JUMP));
    }
    for (size_t jump : toUndefined) patchJump(jump);
    emitConstant(Runtime::Value::undefined());
    patchJump(done);
}

// A callee as source text for "x is not a function": a.b.c, a[...], this.#x
static std::string calleeText(const Frontend::Expression* expr, int depth = 0) {
    if (!expr || depth > 6) return "(intermediate value)";
    switch (expr->type()) {
        case Frontend::NodeType::Identifier: {
            const std::string& name = static_cast<const Frontend::IdentifierExpr*>(expr)->name();
            if (name.rfind("@@private:", 0) == 0) return "#" + name.substr(name.rfind(':') + 1);
            return name;
        }
        case Frontend::NodeType::ThisExpression: return "this";
        case Frontend::NodeType::SuperExpression: return "super";
        case Frontend::NodeType::MemberExpression: {
            const auto* member = static_cast<const Frontend::MemberExpr*>(expr);
            std::string object = calleeText(member->object(), depth + 1);
            if (member->isComputed()) return object + "[...]";
            return object + (member->isOptional() ? "?." : ".") + calleeText(member->property(), depth + 1);
        }
        case Frontend::NodeType::CallExpression:
            return calleeText(static_cast<const Frontend::CallExpr*>(expr)->callee(), depth + 1) + "(...)";
        default:
            return "(intermediate value)";
    }
}

// Before a call instruction: names what it calls, and gives it the line of
// that name, not of the last argument (stack traces, a debugger's frames)
void BytecodeGenerator::atCall(const Frontend::Expression* callee) {
    const Frontend::Expression* name = callee;
    if (callee->type() == Frontend::NodeType::MemberExpression) {
        name = static_cast<const Frontend::MemberExpr*>(callee)->property();
    }
    currentLine_ = name->location().line;
    currentColumn_ = name->location().column;
    currentChunk()->setCalleeName(currentChunk()->currentOffset(), calleeText(callee));
}

void BytecodeGenerator::compileCallExpression(const Frontend::CallExpr* expr) {
    const Frontend::Expression* callee = expr->callee();
    const auto& args = expr->arguments();
    const bool spread = hasSpread(args);

    if (callee->type() == Frontend::NodeType::SuperExpression) {
        emitSuperCall(expr);
        return;
    }

    // import(specifier): the host's loader, given the specifier and the
    // calling module's import.meta (undefined in a classic script), returns
    // a promise of the module's namespace
    if (callee->type() == Frontend::NodeType::Identifier &&
        static_cast<const Frontend::IdentifierExpr*>(callee)->name() == "import()") {
        emitNameOperand(Opcode::OP_GET_GLOBAL, " import()");
        if (args.empty()) emitConstant(Runtime::Value::undefined());
        else compileExpression(args[0].get());
        emitHiddenLoad(" meta");
        atCall(callee);
            emit(Opcode::OP_CALL);
        emitArgCount(2);
        return;
    }

    if (callee->type() == Frontend::NodeType::MemberExpression &&
        static_cast<const Frontend::MemberExpr*>(callee)->object()->type() ==
            Frontend::NodeType::SuperExpression) {
        // super.m(args): the parent's method, called on this
        compileThisExpression(nullptr);
        emitSuperProperty(static_cast<const Frontend::MemberExpr*>(callee));  // [this, fn]
        if (spread) {
            emitArgumentArray(args);
            atCall(callee);
            emit(Opcode::OP_CALL_SPREAD);
        } else {
            for (const auto& arg : args) compileExpression(arg.get());
            atCall(callee);
            emit(Opcode::OP_CALL_WITH_THIS);
            emitArgCount(args.size());
        }
        return;
    }

    if (callee->type() == Frontend::NodeType::MemberExpression) {
        const auto* member = static_cast<const Frontend::MemberExpr*>(callee);

        if (!member->isComputed() && !member->isOptional() && !expr->isOptional() && !spread) {
            chainContinuation_ = chainNilJumps_ != nullptr;
            compileExpression(member->object());
            for (const auto& arg : args) compileExpression(arg.get());
            atCall(callee);
            emitIndexed(Opcode::OP_CALL_METHOD, nameConstant(
                static_cast<const Frontend::IdentifierExpr*>(member->property())->name()));
            emitArgCount(args.size());
            return;
        }

        // General method call: look the function up, keeping the object as
        // the receiver. a?.b() and a.b?.() give undefined on a nullish link.
        chainContinuation_ = chainNilJumps_ != nullptr;
        compileExpression(member->object());               // [obj]
        size_t objectNil = SIZE_MAX;
        if (member->isOptional()) {
            emit(Opcode::OP_DUP);
            objectNil = emitJump(Opcode::OP_JUMP_IF_NIL);  // [obj, obj]
            if (chainNilJumps_) {
                chainNilJumps_->push_back({objectNil, 2});  // the chain's end makes it undefined
                objectNil = SIZE_MAX;
            }
            emit(Opcode::OP_POP);
        }
        emit(Opcode::OP_DUP);
        if (member->isComputed()) {
            compileExpression(member->property());
            emit(Opcode::OP_GET_ELEMENT);
        } else {
            emitNameOperand(Opcode::OP_GET_PROPERTY,
                static_cast<const Frontend::IdentifierExpr*>(member->property())->name());
        }                                                   // [obj, fn]
        size_t functionNil = SIZE_MAX;
        if (expr->isOptional()) {
            emit(Opcode::OP_DUP);
            functionNil = emitJump(Opcode::OP_JUMP_IF_NIL); // [obj, fn, fn]
            if (chainNilJumps_) {
                chainNilJumps_->push_back({functionNil, 3});
                functionNil = SIZE_MAX;
            }
            emit(Opcode::OP_POP);
        }
        if (spread) {
            emitArgumentArray(args);
            atCall(callee);
            emit(Opcode::OP_CALL_SPREAD);
        } else {
            for (const auto& arg : args) compileExpression(arg.get());
            atCall(callee);
            emit(Opcode::OP_CALL_WITH_THIS);
            emitArgCount(args.size());
        }
        if (objectNil == SIZE_MAX && functionNil == SIZE_MAX) return;

        size_t done = emitJump(Opcode::OP_JUMP);
        if (functionNil != SIZE_MAX) {
            patchJump(functionNil);
            emit(Opcode::OP_POP);  // fn copy
            emit(Opcode::OP_POP);  // fn
            emit(Opcode::OP_POP);  // obj
            emitConstant(Runtime::Value::undefined());
        }
        if (objectNil != SIZE_MAX) {
            size_t skip = functionNil != SIZE_MAX ? emitJump(Opcode::OP_JUMP) : SIZE_MAX;
            patchJump(objectNil);
            emit(Opcode::OP_POP);  // obj copy
            emit(Opcode::OP_POP);  // obj
            emitConstant(Runtime::Value::undefined());
            if (skip != SIZE_MAX) patchJump(skip);
        }
        patchJump(done);
        return;
    }

    if (expr->directEval() && !expr->isOptional()) {
        compileExpression(callee);
        if (spread || args.size() >= kEvalArray) {
            emitArgumentArray(args);
            atCall(callee);
            emitDirectEval(*expr->directEval(), kEvalArray);
        } else {
            for (const auto& arg : args) compileExpression(arg.get());
            atCall(callee);
            emitDirectEval(*expr->directEval(), args.size());
        }
        return;
    }

    // A function found in a with object is called on that object (ECMA-262
    // 13.3.6.1 step 4.b, WithBaseObject)
    if (callee->type() == Frontend::NodeType::Identifier && !expr->isOptional() &&
        emitWithBase(static_cast<const Frontend::IdentifierExpr*>(callee)->name())) {   // [base]
        const std::string& name = static_cast<const Frontend::IdentifierExpr*>(callee)->name();
        const size_t plain = emitJump(Opcode::OP_JUMP_IF_NIL);
        emit(Opcode::OP_DUP);
        emitNameOperand(Opcode::OP_GET_PROPERTY, name);   // [object, fn]
        const auto scopes = withScopesOf(name);
        if (std::any_of(scopes.begin(), scopes.end(), [](const WithReference& scope) { return scope.with->holdsEvalVars; })) {
            emit(Opcode::OP_SWAP);
            emit(Opcode::OP_WITH_RECEIVER);               // undefined for a variable eval declared
            emit(Opcode::OP_SWAP);
        }
        const size_t found = emitJump(Opcode::OP_JUMP);
        patchJump(plain);
        emitLoadVariable(name);                           // [undefined, fn]
        patchJump(found);
        if (spread) {
            emitArgumentArray(args);
            atCall(callee);
            emit(Opcode::OP_CALL_SPREAD);
        } else {
            for (const auto& arg : args) compileExpression(arg.get());
            atCall(callee);
            emit(Opcode::OP_CALL_WITH_THIS);
            emitArgCount(args.size());
        }
        return;
    }

    // Plain call: no receiver
    if (spread) {
        emitConstant(Runtime::Value::undefined());
        chainContinuation_ = chainNilJumps_ != nullptr;
        compileExpression(callee);
        size_t functionNil = SIZE_MAX;
        if (expr->isOptional()) {
            emit(Opcode::OP_DUP);
            functionNil = emitJump(Opcode::OP_JUMP_IF_NIL);
            if (chainNilJumps_) {
                chainNilJumps_->push_back({functionNil, 3});
                functionNil = SIZE_MAX;
            }
            emit(Opcode::OP_POP);
        }
        emitArgumentArray(args);
        atCall(callee);
            emit(Opcode::OP_CALL_SPREAD);
        if (functionNil != SIZE_MAX) {
            size_t done = emitJump(Opcode::OP_JUMP);
            patchJump(functionNil);
            emit(Opcode::OP_POP);
            emit(Opcode::OP_POP);
            emit(Opcode::OP_POP);
            emitConstant(Runtime::Value::undefined());
            patchJump(done);
        }
        return;
    }

    chainContinuation_ = chainNilJumps_ != nullptr;
    compileExpression(callee);
    size_t functionNil = SIZE_MAX;
    if (expr->isOptional()) {
        emit(Opcode::OP_DUP);
        functionNil = emitJump(Opcode::OP_JUMP_IF_NIL);
        if (chainNilJumps_) {
            chainNilJumps_->push_back({functionNil, 2});
            functionNil = SIZE_MAX;
        }
        emit(Opcode::OP_POP);
    }
    for (const auto& arg : args) compileExpression(arg.get());
    atCall(callee);
            emit(Opcode::OP_CALL);
    emitArgCount(args.size());
    if (functionNil != SIZE_MAX) {
        size_t done = emitJump(Opcode::OP_JUMP);
        patchJump(functionNil);
        emit(Opcode::OP_POP);
        emit(Opcode::OP_POP);
        emitConstant(Runtime::Value::undefined());
        patchJump(done);
    }
}

void BytecodeGenerator::compileMemberExpression(const Frontend::MemberExpr* expr) {
    if (expr->object()->type() == Frontend::NodeType::SuperExpression) {
        emitSuperProperty(expr);
        return;
    }
    chainContinuation_ = chainNilJumps_ != nullptr;
    compileExpression(expr->object());

    auto emitAccess = [&]() {
        if (expr->isComputed()) {
            compileExpression(expr->property());
            emit(Opcode::OP_GET_ELEMENT);
        } else {
            emitNameOperand(Opcode::OP_GET_PROPERTY,
                static_cast<const Frontend::IdentifierExpr*>(expr->property())->name());
        }
    };

    if (!expr->isOptional()) {
        emitAccess();
        return;
    }

    // obj?.prop: undefined when obj is null or undefined (the whole chain is)
    if (chainNilJumps_) {
        chainNilJumps_->push_back({emitJump(Opcode::OP_JUMP_IF_NIL), 1});
        emitAccess();
        return;
    }
    size_t nilJump = emitJump(Opcode::OP_JUMP_IF_NIL);
    emitAccess();
    size_t doneJump = emitJump(Opcode::OP_JUMP);
    patchJump(nilJump);
    emit(Opcode::OP_POP);
    emitConstant(Runtime::Value::undefined());
    patchJump(doneJump);
}

void BytecodeGenerator::compileNewExpression(const Frontend::NewExpr* expr) {
    compileExpression(expr->callee());
    if (hasSpread(expr->arguments())) {
        emitArgumentArray(expr->arguments());
        emit(Opcode::OP_NEW_SPREAD);
        return;
    }
    for (const auto& arg : expr->arguments()) {
        compileExpression(arg.get());
    }
    emit(Opcode::OP_NEW);
    emitArgCount(expr->arguments().size());
}

void BytecodeGenerator::compileArrayExpression(const Frontend::ArrayExpr* expr) {
    const auto& elements = expr->elements();
    if (hasSpread(elements)) {
        emit(Opcode::OP_CREATE_ARRAY);
        emitShort(0);
        for (const auto& element : elements) {
            if (!element) {
                emitConstant(Runtime::Value::undefined());  // Hole
                emit(Opcode::OP_INIT_ELEMENT);
            } else if (element->type() == Frontend::NodeType::SpreadElement) {
                compileExpression(static_cast<const Frontend::SpreadExpr*>(element.get())->argument());
                emit(Opcode::OP_SPREAD);
            } else {
                compileExpression(element.get());
                emit(Opcode::OP_INIT_ELEMENT);
            }
        }
        return;
    }

    if (elements.size() > 0xFFFF) {
        error(expr, "Array literal too large (max 65535 elements)");
        return;
    }
    for (const auto& element : elements) {
        if (element) {
            compileExpression(element.get());
        } else {
            emitConstant(Runtime::Value::undefined());  // Hole
        }
    }
    emit(Opcode::OP_CREATE_ARRAY);
    emitShort(static_cast<uint16_t>(elements.size()));
    // An elision is no element: `0 in [, 1]` is false
    for (size_t i = 0; i < elements.size(); ++i) {
        if (elements[i]) continue;
        emit(Opcode::OP_DUP);
        emitConstant(Runtime::Value::number(static_cast<double>(i)));
        emit(Opcode::OP_DELETE_ELEMENT);
        emit(Opcode::OP_POP);
    }
}

void BytecodeGenerator::compileObjectExpression(const Frontend::ObjectExpr* expr) {
    emit(Opcode::OP_CREATE_OBJECT);

    for (const auto& prop : expr->properties()) {
        if (prop.spread) {
            compileExpression(prop.value.get());
            emit(Opcode::OP_OBJECT_SPREAD);
            continue;
        }
        // `__proto__: value` (not computed, not shorthand) sets the prototype,
        // through Object.prototype's __proto__ setter
        std::string literalKey;
        if (!prop.computed && !prop.shorthand && !prop.method && prop.kind == Frontend::ObjectProperty::Kind::Init &&
            staticPropertyKey(prop.key.get(), literalKey) && literalKey == "__proto__") {
            emit(Opcode::OP_DUP);
            compileExpression(prop.value.get());
            emitNameOperand(Opcode::OP_SET_PROPERTY, "__proto__");
            emit(Opcode::OP_POP);
            continue;
        }
        emitPropertyKey(prop.key.get(), prop.computed);
        if (prop.computed && prop.key->type() != Frontend::NodeType::Literal) emit(Opcode::OP_PROPERTY_KEY);
        if (prop.method && prop.value->type() == Frontend::NodeType::FunctionExpression) {
            // Methods, getters and setters know the object as their home
            std::string name;
            if (!prop.computed) staticPropertyKey(prop.key.get(), name);
            // An accessor's name carries how it is reached: `get x`, `set x`
            if (!name.empty()) {
                if (prop.kind == Frontend::ObjectProperty::Kind::Get) name = "get " + name;
                if (prop.kind == Frontend::ObjectProperty::Kind::Set) name = "set " + name;
            }
            compileMethod(static_cast<const Frontend::FunctionExpr*>(prop.value.get()), name);
            uint8_t flags = MEMBER_ON_TARGET | MEMBER_ENUMERABLE;
            if (prop.kind == Frontend::ObjectProperty::Kind::Get) flags |= MEMBER_GETTER;
            if (prop.kind == Frontend::ObjectProperty::Kind::Set) flags |= MEMBER_SETTER;
            emit(Opcode::OP_DEFINE_MEMBER);
            emit(flags);
            continue;
        }
        compileKeyedValue(prop.key.get(), prop.computed, prop.value.get());
        emit(Opcode::OP_INIT_PROPERTY);
    }
}

CompilerState* BytecodeGenerator::derivedConstructorInScope() const {
    // The nearest function with a `this` of its own: arrows have none
    CompilerState* owner = current_;
    while (owner && owner->findLocal("this") < 0 && !(owner->evalScope && owner->derivedConstructor)) owner = owner->enclosing;
    return owner && owner->derivedConstructor ? owner : nullptr;
}

void BytecodeGenerator::emitThisCheck() {
    if (suppressThisCheck_) return;
    const CompilerState* owner = derivedConstructorInScope();
    if (!owner || owner->thisInitialized) return;
    emitHiddenLoad(" super called");
    emit(Opcode::OP_CHECK_THIS);
    emit(static_cast<uint8_t>(0));
}

void BytecodeGenerator::compileThisExpression(const Frontend::ThisExpr*) {
    emitThisCheck();
    int slot = resolveLocal("this");
    int upvalue = slot == -1 ? resolveUpvalue("this") : -1;
    if (slot != -1 || upvalue != -1) {
        // Arrow functions use the `this` of the function they are written in
        if (slot != -1) emitLocal(Opcode::OP_GET_LOCAL, slot);
        else emitLocal(Opcode::OP_GET_UPVALUE, upvalue);
        if (!current_->strict) {
            // Sloppy code (OrdinaryCallBindThis, ECMA-262 10.2.1.2): a call
            // without a receiver (f()) sees the global object, a primitive
            // receiver its wrapper object. Stored back, so the function sees
            // one object however often it reads `this`.
            emit(Opcode::OP_SLOPPY_THIS);
            if (slot != -1) emitLocal(Opcode::OP_SET_LOCAL, slot);
            else emitLocal(Opcode::OP_SET_UPVALUE, upvalue);
        }
        return;
    }
    // Script top level: the global object
    emitNameOperand(Opcode::OP_GET_GLOBAL, "globalThis");
}

// IsAnonymousFunctionDefinition (ECMA-262 8.4.3)
static bool isAnonymousFunction(const Frontend::Expression* value) {
    switch (value->type()) {
        case Frontend::NodeType::FunctionExpression:
            return static_cast<const Frontend::FunctionExpr*>(value)->name().empty();
        case Frontend::NodeType::ArrowFunction:
            return true;
        case Frontend::NodeType::ClassExpression:
            return static_cast<const Frontend::ClassExpr*>(value)->decl()->name().empty();
        default:
            return false;
    }
}

void BytecodeGenerator::compileKeyedValue(const Frontend::Expression* key, bool computed,
                                          const Frontend::Expression* value) {
    std::string name;
    if (!computed && staticPropertyKey(key, name)) {
        if (name.rfind("@@private:", 0) == 0) name = "#" + name.substr(name.find(':', 10) + 1);
        compileNamedValue(value, name);
        return;
    }
    compileExpression(value);
    if (computed && isAnonymousFunction(value)) emit(Opcode::OP_SET_FUNCTION_NAME);
}

void BytecodeGenerator::compileNamedValue(const Frontend::Expression* value, const std::string& name) {
    if (isAnonymousFunction(value)) inferredName_ = name;
    compileExpression(value);
    inferredName_.clear();
}

void BytecodeGenerator::compileFunctionExpression(const Frontend::FunctionExpr* expr) {
    // The binding's name for an anonymous function; only its own name is
    // bound inside it
    std::string displayName = takeInferredName();
    if (!expr->name().empty()) displayName = expr->name();
    auto* fn = new Runtime::Function(displayName, expectedArgumentCount(expr->params()),
                                     false, expr->isGenerator(), expr->isAsync());
    FunctionSource source;
    source.name = expr->name();
    source.text = &expr->sourceText();
    source.params = &expr->params();
    source.body = expr->body();
    source.bindsOwnName = true;
    source.lazyKindSet = true;
    source.runsSoon = expr->runsSoon();
    source.lazyKind = LazyFunction::Kind::Expression;
    source.skipped = expr->skipped();
    compileFunction(source, fn);
}

void BytecodeGenerator::compileArrowFunction(const Frontend::ArrowFunctionExpr* expr) {
    auto* fn = new Runtime::Function(takeInferredName(), expectedArgumentCount(expr->params()),
                                     true, false, expr->isAsync());
    FunctionSource source;
    source.text = &expr->sourceText();
    source.params = &expr->params();
    source.isArrow = true;
    if (expr->hasExpressionBody()) {
        source.expressionBody = expr->expressionBody();
    } else {
        source.body = expr->blockBody();
    }
    source.lazyKindSet = true;
    source.runsSoon = expr->runsSoon();
    source.lazyKind = LazyFunction::Kind::Arrow;
    source.arrowUsesSuper = expr->usesSuper();
    source.skipped = expr->skipped();
    compileFunction(source, fn);
}

void BytecodeGenerator::compileAwaitExpression(const Frontend::AwaitExpr* expr) {
    compileExpression(expr->argument());
    emitAwait();
}

// yield* in an async generator (ECMA-262 15.5.5): [iterable] -> [result].
// The inner iterator is kept in the generator's frame. Every answer of it is
// awaited; what next(), throw() or return() send meanwhile goes to it.
void BytecodeGenerator::compileAsyncDelegate() {
    emit(Opcode::OP_ASYNC_DELEGATE_START);
    size_t loopStart = currentChunk()->currentOffset();
    emit(Opcode::OP_ASYNC_DELEGATE_CALL);
    emitAwait();
    emit(Opcode::OP_ASYNC_DELEGATE_RESULT);
    size_t goesOn = emitJump(Opcode::OP_JUMP_IF_FALSE);
    emit(Opcode::OP_POP);
    // Done: by return(), the generator returns too
    emitLocal(Opcode::OP_RESUMED, static_cast<int>(current_->locals.size()));
    size_t normal = emitJump(Opcode::OP_JUMP_IF_FALSE);
    emit(Opcode::OP_POP);
    emitReturnOfTop();
    patchJump(normal);
    emit(Opcode::OP_POP);
    size_t end = emitJump(Opcode::OP_JUMP);

    patchJump(goesOn);
    emit(Opcode::OP_POP);
    emit(Opcode::OP_YIELD);
    emit(static_cast<uint8_t>(2));
    emitLoop(loopStart);
    patchJump(end);
}

void BytecodeGenerator::compileYieldExpression(const Frontend::YieldExpr* expr) {
    if (expr->argument()) {
        compileExpression(expr->argument());
    } else {
        emitConstant(Runtime::Value::undefined());
    }
    emitYield(expr->delegate());
}

void BytecodeGenerator::emitYield(bool delegate) {
    current_->usesYield = true;
    if (current_->isAsyncGenerator) {
        if (delegate) {
            compileAsyncDelegate();
            return;
        }
        emitAwait();
    }
    emit(Opcode::OP_YIELD);
    emit(static_cast<uint8_t>(delegate ? 1 : 0));
    // The value passed to next() is left on the stack. Resumed by return(),
    // the generator returns from here, through the finally blocks around
    emitLocal(Opcode::OP_RESUMED, static_cast<int>(current_->locals.size()));
    size_t goOn = emitJump(Opcode::OP_JUMP_IF_FALSE);
    emit(Opcode::OP_POP);
    if (current_->isAsyncGenerator) emitAwait();
    emitReturnOfTop();
    patchJump(goOn);
    emit(Opcode::OP_POP);
}

void BytecodeGenerator::compileTemplateLiteral(const Frontend::TemplateLiteralExpr* expr) {
    // `a${x}b` => "a" + x + "b"
    const auto& quasis = expr->quasis();
    const auto& expressions = expr->expressions();

    emitConstant(Runtime::Value::string(new Runtime::String(quasis.empty() ? "" : quasis[0])));
    for (size_t i = 0; i < expressions.size(); ++i) {
        compileExpression(expressions[i].get());
        // ToString of the substitution (ECMA-262 13.2.8.6), not the
        // ToPrimitive of `+`: an object's toString comes before its valueOf
        emit(Opcode::OP_TO_STRING);
        emit(Opcode::OP_ADD);
        if (i + 1 < quasis.size()) {
            emitConstant(Runtime::Value::string(new Runtime::String(quasis[i + 1])));
            emit(Opcode::OP_ADD);
        }
    }
}

// =============================================================================
// Modules and classes
// =============================================================================

void BytecodeGenerator::emitHiddenLoad(const std::string& name) {
    int local = resolveLocal(name);
    if (local != -1) {
        emitLocal(Opcode::OP_GET_LOCAL, local);
        return;
    }
    int upvalue = resolveUpvalue(name);
    if (upvalue != -1) {
        emitLocal(Opcode::OP_GET_UPVALUE, upvalue);
        return;
    }
    emitConstant(Runtime::Value::undefined());
}

bool BytecodeGenerator::emitModuleImport(const std::string& name) {
    if (!moduleState_) return false;
    auto it = moduleImports_.find(name);
    if (it == moduleImports_.end()) return false;
    emitHiddenLoad(it->second.nsLocal);
    if (it->second.imported != "*") emitNameOperand(Opcode::OP_GET_PROPERTY, it->second.imported);
    return true;
}

// A module's body, inside its function (ECMA-262 16.2.1.6.4
// InitializeEnvironment, then ExecuteModule):
//  1. its var and function names, a slot per imported module, and its
//     let/const/class slots (in their dead zone) exist first;
//  2. function declarations are hoisted;
//  3. every export is defined on the namespace as a getter of its binding,
//     before any dependency runs, so an import cycle sees the hoisted
//     functions and, once they are initialized, the other bindings;
//  4. the dependencies are evaluated, in source order;
//  5. the statements run.
// Imported names are not copied: each use reads the exporting module's
// namespace, so the bindings are live.
void BytecodeGenerator::compileModuleBody(const std::vector<Frontend::StmtPtr>& body) {
    moduleState_ = current_;
    moduleImports_.clear();

    // The statement an export wraps, if any
    auto declarationOf = [](const Frontend::Statement* stmt) -> const Frontend::Statement* {
        if (stmt->type() != Frontend::NodeType::ExportDeclaration) return stmt;
        const auto* exportDecl = static_cast<const Frontend::ExportDecl*>(stmt);
        return exportDecl->hasDeclaration() ? exportDecl->declaration() : nullptr;
    };

    // 1. var and function names
    std::vector<std::string> hoisted;
    for (const auto& stmt : body) {
        const Frontend::Statement* decl = declarationOf(stmt.get());
        if (!decl) continue;
        collectVarNames(decl, hoisted);
        if (decl->type() == Frontend::NodeType::FunctionDeclaration) {
            hoisted.push_back(static_cast<const Frontend::FunctionDecl*>(decl)->name());
        }
    }
    for (const auto& name : hoisted) {
        if (resolveLocal(name) != -1) continue;
        emitConstant(Runtime::Value::undefined());
        addLocal(name);
    }

    // The value of `export default <expression>`
    bool hasDefaultExpression = false;
    for (const auto& stmt : body) {
        if (stmt->type() != Frontend::NodeType::ExportDeclaration) continue;
        const auto* exportDecl = static_cast<const Frontend::ExportDecl*>(stmt.get());
        if (exportDecl->isDefault() && exportDecl->hasDeclaration() &&
            exportDecl->declaration()->type() == Frontend::NodeType::ExpressionStatement) {
            hasDefaultExpression = true;
        }
    }
    if (hasDefaultExpression) {
        emit(Opcode::OP_UNINITIALIZED);
        addLocal(" default");
        current_->locals.back().initialized = false;
    }

    // A namespace slot per module named by an import or a re-export
    std::vector<std::pair<std::string, std::string>> requested;  // specifier, slot
    auto namespaceSlot = [&](const std::string& specifier) -> std::string {
        for (const auto& [spec, slot] : requested) {
            if (spec == specifier) return slot;
        }
        std::string slot = " ns" + std::to_string(requested.size());
        emitConstant(Runtime::Value::undefined());
        addLocal(slot);
        requested.emplace_back(specifier, slot);
        return slot;
    };

    struct ExportEntry { std::string exported; std::string binding; };
    std::vector<ExportEntry> exports;
    std::vector<std::string> starSlots;  // export * from
    int reexports = 0;
    for (const auto& stmt : body) {
        if (stmt->type() == Frontend::NodeType::ImportDeclaration) {
            const auto* importDecl = static_cast<const Frontend::ImportDecl*>(stmt.get());
            std::string slot = namespaceSlot(importDecl->source());
            for (const auto& spec : importDecl->specifiers()) {
                moduleImports_[spec.local] = {slot, spec.imported};
            }
            continue;
        }
        if (stmt->type() != Frontend::NodeType::ExportDeclaration) continue;
        const auto* exportDecl = static_cast<const Frontend::ExportDecl*>(stmt.get());
        if (exportDecl->hasSource()) {
            std::string slot = namespaceSlot(exportDecl->source());
            if (exportDecl->exportAll()) starSlots.push_back(slot);
            for (const auto& spec : exportDecl->specifiers()) {
                std::string binding = " reexport" + std::to_string(reexports++);
                moduleImports_[binding] = {slot, spec.local};
                exports.push_back({spec.exported, binding});
            }
            continue;
        }
        if (exportDecl->hasDeclaration()) {
            const Frontend::Statement* decl = exportDecl->declaration();
            std::vector<std::string> names;
            if (decl->type() == Frontend::NodeType::FunctionDeclaration) {
                names.push_back(static_cast<const Frontend::FunctionDecl*>(decl)->name());
            } else if (decl->type() == Frontend::NodeType::ClassDeclaration) {
                names.push_back(static_cast<const Frontend::ClassDecl*>(decl)->name());
            } else if (decl->type() == Frontend::NodeType::VariableDeclaration) {
                for (const auto& declarator : static_cast<const Frontend::VariableDecl*>(decl)->declarators()) {
                    collectPatternNames(declarator.id.get(), names);
                }
            } else if (exportDecl->isDefault()) {
                exports.push_back({"default", " default"});
                continue;
            }
            for (const auto& name : names) exports.push_back({exportDecl->isDefault() ? "default" : name, name});
            continue;
        }
        for (const auto& spec : exportDecl->specifiers()) exports.push_back({spec.exported, spec.local});
    }

    // let/const/class slots, in their dead zone until declared
    for (const auto& stmt : body) {
        const Frontend::Statement* decl = declarationOf(stmt.get());
        if (!decl) continue;
        if (decl->type() == Frontend::NodeType::VariableDeclaration) {
            const auto* varDecl = static_cast<const Frontend::VariableDecl*>(decl);
            if (varDecl->kind() == Frontend::VariableDecl::Kind::Var) continue;
            std::vector<std::string> names;
            for (const auto& declarator : varDecl->declarators()) collectPatternNames(declarator.id.get(), names);
            for (const auto& name : names) reserveLexicalSlot(name);
        } else if (decl->type() == Frontend::NodeType::ClassDeclaration) {
            reserveLexicalSlot(static_cast<const Frontend::ClassDecl*>(decl)->name());
        }
    }

    // 2. hoisted functions
    for (const auto& stmt : body) {
        const Frontend::Statement* decl = declarationOf(stmt.get());
        if (decl && decl->type() == Frontend::NodeType::FunctionDeclaration) {
            compileFunctionDeclaration(static_cast<const Frontend::FunctionDecl*>(decl));
        }
    }

    // 3. export(name, () => binding)
    for (const auto& entry : exports) {
        emitHiddenLoad(" export");
        emitConstant(Runtime::Value::string(new Runtime::String(entry.exported)));
        Frontend::IdentifierExpr binding(entry.binding, {0, 0, 0});   // on no line
        auto* getter = new Runtime::Function("get " + entry.exported, 0, true, false, false);
        FunctionSource getterSource;
        getterSource.isArrow = true;
        getterSource.expressionBody = &binding;
        compileFunction(getterSource, getter);
        emit(Opcode::OP_CALL);
        emitArgCount(2);
        emit(Opcode::OP_POP);
    }

    // 4. the dependencies, each evaluated once
    for (const auto& [specifier, slot] : requested) {
        emitHiddenLoad(" import");
        emitConstant(Runtime::Value::string(new Runtime::String(specifier)));
        emit(Opcode::OP_CALL);
        emitArgCount(1);
        emitLocal(Opcode::OP_SET_LOCAL, resolveLocal(slot));
        emit(Opcode::OP_POP);
    }
    for (const auto& slot : starSlots) {
        emitHiddenLoad(" export");
        emitConstant(Runtime::Value::string(new Runtime::String("*")));
        emitHiddenLoad(slot);
        emit(Opcode::OP_CALL);
        emitArgCount(2);
        emit(Opcode::OP_POP);
    }

    // 5. the statements
    for (const auto& stmt : body) {
        switch (stmt->type()) {
            case Frontend::NodeType::FunctionDeclaration:
            case Frontend::NodeType::ImportDeclaration:
                continue;  // Hoisted, or done above
            case Frontend::NodeType::ExportDeclaration: {
                const auto* exportDecl = static_cast<const Frontend::ExportDecl*>(stmt.get());
                if (!exportDecl->hasDeclaration()) continue;  // Its getters are defined
                const Frontend::Statement* decl = exportDecl->declaration();
                if (decl->type() == Frontend::NodeType::FunctionDeclaration) continue;  // Hoisted
                if (exportDecl->isDefault() && decl->type() == Frontend::NodeType::ExpressionStatement) {
                    markStop(DebugTable::Kind::Statement, static_cast<const Frontend::ExprStmt*>(decl)->expression());
                    compileExpression(static_cast<const Frontend::ExprStmt*>(decl)->expression());
                    emitLocal(Opcode::OP_SET_LOCAL, resolveLocal(" default"));
                    current_->locals[static_cast<size_t>(resolveLocal(" default"))].initialized = true;
                    emit(Opcode::OP_POP);
                    continue;
                }
                compileStatement(decl);
                continue;
            }
            default:
                compileStatement(stmt.get());
        }
    }
}

void BytecodeGenerator::compileImportDeclaration(const Frontend::ImportDecl* decl) {
    emitNameOperand(Opcode::OP_IMPORT, decl->source());  // Pushes the exports object

    if (bindsToLocals(BindingKind::Const)) {
        // The bindings become locals above the exports object, which stays
        // in a hidden slot until the scope ends
        int exportsSlot = addTemporary("exports");
        for (const auto& spec : decl->specifiers()) {
            emitLocal(Opcode::OP_GET_LOCAL, exportsSlot);
            emitNameOperand(Opcode::OP_GET_PROPERTY, spec.imported);
            emitLexicalBinding(spec.local, true);
        }
        return;
    }
    for (const auto& spec : decl->specifiers()) {
        emit(Opcode::OP_DUP);
        emitNameOperand(Opcode::OP_GET_PROPERTY, spec.imported);
        emitLexicalBinding(spec.local, true);  // A global: consumes the value
    }
    emit(Opcode::OP_POP);
}

void BytecodeGenerator::compileExportDeclaration(const Frontend::ExportDecl* decl) {
    auto exportName = [&](const std::string& local, const std::string& exported) {
        Frontend::IdentifierExpr id(local);
        compileIdentifier(&id);
        emitNameOperand(Opcode::OP_EXPORT, exported);
    };

    if (decl->hasDeclaration()) {
        const Frontend::Statement* declaration = decl->declaration();
        compileStatement(declaration);
        if (declaration->type() == Frontend::NodeType::FunctionDeclaration) {
            const auto& name = static_cast<const Frontend::FunctionDecl*>(declaration)->name();
            exportName(name, name);
        } else if (declaration->type() == Frontend::NodeType::ClassDeclaration) {
            const auto& name = static_cast<const Frontend::ClassDecl*>(declaration)->name();
            exportName(name, name);
        } else if (declaration->type() == Frontend::NodeType::VariableDeclaration) {
            std::vector<std::string> names;
            for (const auto& declarator : static_cast<const Frontend::VariableDecl*>(declaration)->declarators()) {
                collectPatternNames(declarator.id.get(), names);
            }
            for (const auto& name : names) exportName(name, name);
        }
    }

    // export { local as exported }
    for (const auto& spec : decl->specifiers()) {
        exportName(spec.local, spec.exported);
    }
}

void BytecodeGenerator::compileClassDeclaration(const Frontend::ClassDecl* decl) {
    const std::string& className = decl->name();

    // Two bindings (ECMA-262 15.7.14 and 15.7.15): the one of the code around
    // the class, which may be assigned to, and a constant one around the
    // class's own code, so that its methods keep the class
    const int outer = reserveLexicalSlot(className);
    beginScope();
    const int slot = reserveLexicalSlot(className);
    reserveFieldKeys(decl);

    compileClass(decl, slot);                       // [ctor]
    emitLocal(Opcode::OP_SET_LOCAL, slot);
    Local& inner = current_->locals[static_cast<size_t>(slot)];
    inner.initialized = inner.isConst = true;
    emitStaticFields(decl);

    if (outer < 0) {
        emitNameOperand(Opcode::OP_INIT_LEXICAL, className);
    } else {
        emitLocal(Opcode::OP_SET_LOCAL, outer);
        emit(Opcode::OP_POP);
        current_->locals[static_cast<size_t>(outer)].initialized = true;
    }
    endScope();
}

bool BytecodeGenerator::hasComputedFields(const Frontend::ClassDecl* decl) {
    return std::any_of(decl->fields().begin(), decl->fields().end(), [](const auto& field) { return field.computed; });
}

void BytecodeGenerator::reserveFieldKeys(const Frontend::ClassDecl* decl) {
    for (const auto& field : decl->fields()) {
        if (!field.computed) continue;
        emitConstant(Runtime::Value::undefined());
        const std::string name = " field key " + std::to_string(fieldKeyCount_++);
        addLocal(name);
        fieldKeys_[&field] = name;
    }
}

void BytecodeGenerator::compileClassExpression(const Frontend::ClassExpr* expr) {
    const Frontend::ClassDecl* decl = expr->decl();
    if (!decl->name().empty() || hasComputedFields(decl)) {
        // `class e { m() { return e; } }`: the name is bound to the class in
        // a scope of its own (ECMA-262 ClassDefinitionEvaluation), shadowing
        // an outer `e` such as webpack's module parameter. The scope is an
        // arrow called at once, so this, arguments and super are unchanged.
        auto* scope = new Runtime::Function("", 0, true, false, false);
        FunctionSource source;
        source.isArrow = true;
        source.namedClass = decl;
        compileFunction(source, scope);
        emit(Opcode::OP_CALL);
        emitArgCount(0);
        // With a yield or await in its heritage or computed names the arrow
        // is a generator or async: this function pauses with it
        if (scope->isGenerator()) emitYield(true);
        else if (scope->isAsync()) emitAwait();
        return;
    }
    compileClass(decl);
    emitStaticFields(decl);
}

// Builds the class and leaves its constructor on the stack
void BytecodeGenerator::compileClass(const Frontend::ClassDecl* decl, int slot) {
    ++classDepth_;
    struct ClassScope { int& d; ~ClassScope() { --d; } } classScope{classDepth_};
    // The constructor, methods and field initializers run only once the class
    // is bound, so their uses of its name need no check. Its heritage and
    // computed keys run before
    auto compileMember = [&](auto&& compile) {
        if (slot < 0) return compile();
        // Inside the class its name is a constant (ECMA-262 15.7.14 step 3.a)
        Local& binding = current_->locals[static_cast<size_t>(slot)];
        binding.initialized = binding.isConst = true;
        compile();
        Local& after = current_->locals[static_cast<size_t>(slot)];
        after.initialized = after.isConst = false;
    };
    const std::string inferred = takeInferredName();
    const std::string& className = decl->name().empty() ? inferred : decl->name();
    bool hasInstanceFields = false;
    for (const auto& field : decl->fields()) hasInstanceFields |= !field.isStatic;

    const Frontend::FunctionExpr* ctor = decl->constructor();
    auto* ctorFn = new Runtime::Function(className, expectedArgumentCount(ctor->params()),
                                         false, false, false);
    ctorFn->setClassConstructor();
    FunctionSource ctorSource;
    ctorSource.name = className;
    ctorSource.text = &decl->sourceText();   // a class's constructor reads as the class
    ctorSource.ownText = &ctor->sourceText();
    ctorSource.isMethod = true;
    ctorSource.params = &ctor->params();
    ctorSource.body = ctor->body();
    ctorSource.usesSuper = ctor->usesSuper();
    // A derived class's fields are initialized when super() returns
    ctorSource.implicitSuperCall = decl->superClass() && decl->hasImplicitConstructor();
    ctorSource.initializesFields = !decl->superClass() && hasInstanceFields;
    ctorSource.derivedConstructor = decl->superClass() && !decl->hasImplicitConstructor();
    compileMember([&] { compileFunction(ctorSource, ctorFn); });   // [ctor]

    if (decl->superClass()) {
        compileExpression(decl->superClass());
        emit(Opcode::OP_INHERIT);                   // Links the prototypes; leaves [ctor]
    }

    // Members and computed field names, in the order they are written
    auto field = decl->fields().begin();
    auto compileFieldKeysBefore = [&](uint32_t order) {
        for (; field != decl->fields().end() && field->order < order; ++field) {
            if (!field->computed) continue;
            compileExpression(field->key.get());
            emit(Opcode::OP_PROPERTY_KEY);
            emitLocal(Opcode::OP_SET_LOCAL, resolveLocal(fieldKeys_.at(&*field)));
            emit(Opcode::OP_POP);
        }
    };
    for (const auto& method : decl->methods()) {
        compileFieldKeysBefore(method.order);
        emitPropertyKey(method.key.get(), method.computed);
        // As in an object literal, an accessor's name says how it is reached
        std::string methodName = method.name;
        if (!methodName.empty()) {
            if (method.isGetter) methodName = "get " + methodName;
            if (method.isSetter) methodName = "set " + methodName;
        }
        compileMember([&] { compileMethod(method.function.get(), methodName); });   // [ctor, key, method]
        uint8_t flags = 0;
        if (method.isGetter) flags |= MEMBER_GETTER;
        if (method.isSetter) flags |= MEMBER_SETTER;
        if (method.isStatic) flags |= MEMBER_ON_TARGET;
        emit(Opcode::OP_DEFINE_MEMBER);
        emit(flags);                                // Leaves [ctor]
    }
    compileFieldKeysBefore(UINT32_MAX);

    if (hasInstanceFields) {
        compileMember([&] { compileFieldInitializer(decl, false); });   // [ctor, initializer]
        emit(Opcode::OP_SET_FIELD_INIT);
    }
    // Static fields: emitStaticFields, once the class is bound
}

// [ctor] -> [ctor]: static fields are set once, with the class as `this`,
// after the class's name is bound so initializers can refer to it
void BytecodeGenerator::emitStaticFields(const Frontend::ClassDecl* decl) {
    bool hasStaticFields = false;
    for (const auto& field : decl->fields()) hasStaticFields |= field.isStatic;
    if (!hasStaticFields) return;
    emit(Opcode::OP_DUP);
    compileFieldInitializer(decl, true);            // [ctor, ctor, initializer]
    if (decl->fieldsUseSuper()) emit(Opcode::OP_SET_STATIC_HOME);
    emit(Opcode::OP_CALL_WITH_THIS);
    emitArgCount(0);
    emit(Opcode::OP_POP);
}

// Method, getter or setter of a class or object literal
void BytecodeGenerator::compileMethod(const Frontend::FunctionExpr* fnExpr, const std::string& name) {
    auto* fn = new Runtime::Function(name, expectedArgumentCount(fnExpr->params()),
                                     false, fnExpr->isGenerator(), fnExpr->isAsync());
    fn->setMethod();
    FunctionSource source;
    source.name = name;
    source.text = &fnExpr->sourceText();
    source.params = &fnExpr->params();
    source.body = fnExpr->body();
    source.isMethod = true;
    source.usesSuper = fnExpr->usesSuper();
    source.lazyKindSet = true;
    source.lazyKind = LazyFunction::Kind::Method;
    source.skipped = fnExpr->skipped();
    compileFunction(source, fn);
}

// A function that defines the class's instance or static fields on `this`
void BytecodeGenerator::compileFieldInitializer(const Frontend::ClassDecl* decl, bool isStatic) {
    auto* fn = new Runtime::Function(decl->name(), 0, false, false, false);
    FunctionSource source;
    source.name = decl->name();
    source.isMethod = true;
    source.fieldClass = decl;
    source.staticFields = isStatic;
    source.usesSuper = decl->fieldsUseSuper();
    compileFunction(source, fn);
}

// =============================================================================
// Direct eval
// =============================================================================

namespace {

// The description of a scope is numbers ("12;") and texts ("3:abc") in a row
void writeNumber(std::string& out, size_t number) { out += std::to_string(number) + ";"; }
void writeText(std::string& out, const std::string& text) { out += std::to_string(text.size()) + ":" + text; }

struct ScopeReader {
    const std::string& text;
    size_t at = 0;
    size_t number() {
        size_t value = 0;
        while (at < text.size() && text[at] >= '0' && text[at] <= '9') value = value * 10 + static_cast<size_t>(text[at++] - '0');
        at++;   // ';' or ':'
        return value;
    }
    std::string string() {
        const size_t length = number();
        if (at > text.size() || length > text.size() - at) throw std::runtime_error("eval: damaged scope description");
        at += length;
        return text.substr(at - length, length);
    }
};

enum : size_t { EVAL_STRICT = 1, EVAL_DERIVED = 2, EVAL_NEW_TARGET = 4, EVAL_SUPER = 8, EVAL_SUPER_CALL = 16, EVAL_NO_ARGUMENTS = 32 };

// Hidden locals that eval code may need
bool evalSeesHidden(const std::string& name) {
    return name == " method" || name == " super called" || name == " meta" || name == " import" ||
           name == " new.target" || name.rfind(" with", 0) == 0;
}

}  // namespace

DirectEvalScope::DirectEvalScope(const std::string& text) {
    ScopeReader in{text};
    const size_t flags = in.number();
    strict = flags & EVAL_STRICT;
    derivedConstructor = flags & EVAL_DERIVED;
    site.newTarget = flags & EVAL_NEW_TARGET;
    site.superProperty = flags & EVAL_SUPER;
    site.superCall = flags & EVAL_SUPER_CALL;
    site.noArguments = flags & EVAL_NO_ARGUMENTS;
    varMode = static_cast<char>(in.number());
    varScope = in.string();
    for (size_t n = in.number(); n-- > 0;) {
        const bool holdsEvalVars = in.number() != 0;
        names.withs.push_back({0, in.string(), holdsEvalVars});
    }
    for (size_t n = in.number(), i = 0; i < n; i++) {
        const size_t index = in.number(), kind = in.number(), withCount = in.number();
        variables.push_back(in.string());
        places.push_back({static_cast<uint16_t>(index), (kind & 1) != 0});
        const auto position = static_cast<uint16_t>(i);
        if (kind & 2) checked.push_back(position);
        if (kind & 4) constants.push_back(position);
        if (kind & 8) functionNames.push_back(position);
        names.withCounts[variables.back()] = withCount;
    }
    for (size_t n = in.number(); n-- > 0;) names.callerVars.insert(in.string());
    for (size_t n = in.number(); n-- > 0;) names.lexical.insert(in.string());
    for (size_t n = in.number(); n-- > 0;) {
        const std::string name = in.string();
        site.privateNames[name] = in.string();
    }
    for (size_t n = in.number(); n-- > 0;) {
        Import import;
        import.name = in.string();
        import.imported = in.string();
        import.nsLocal = in.string();
        imports.push_back(std::move(import));
    }
}

void BytecodeGenerator::emitDirectEval(const Frontend::DirectEvalSite& site, size_t argCount) {
    CompilerState& state = *current_;
    std::string out;
    writeNumber(out, (state.strict ? EVAL_STRICT : 0) | (derivedConstructorInScope() ? EVAL_DERIVED : 0) |
                         (site.newTarget ? EVAL_NEW_TARGET : 0) | (site.superProperty ? EVAL_SUPER : 0) |
                         (site.superCall ? EVAL_SUPER_CALL : 0) | (site.noArguments ? EVAL_NO_ARGUMENTS : 0));

    // Where its vars go, and the names there they meet on the way
    char mode = 'N';
    std::string varScope;
    std::unordered_set<std::string> callerVars, lexical;
    if (!state.strict) {
        if (state.isScript) {
            mode = 'G';
            if (state.isEvalCode) {
                mode = state.evalVarMode;
                varScope = state.evalVarScope;
                callerVars = state.enclosing->evalScope->callerVars;
                lexical = state.enclosing->evalScope->lexical;
            }
        } else if (state.evalScopeSlot >= 0) {
            mode = 'F';
            varScope = state.locals[static_cast<size_t>(state.evalScopeSlot)].name;
        }
        for (const Local& local : state.locals) {
            if (local.name.empty() || local.name[0] == ' ' || local.name == "this") continue;
            if (local.lexical) lexical.insert(local.name);
            else if (!state.isScript && !local.isFunctionName && !local.simpleCatch) callerVars.insert(local.name);
        }
        if (state.parametersCompiling) {
            std::vector<std::string> names;
            for (const auto& param : *state.parametersCompiling) collectPatternNames(param.pattern.get(), names);
            if (state.findLocal("this") >= 0) names.push_back("arguments");
            lexical.insert(names.begin(), names.end());
        }
    }
    writeNumber(out, static_cast<size_t>(mode));
    writeText(out, varScope);

    const std::vector<WithReference> withs = withScopesOf(" none");   // every one
    writeNumber(out, withs.size());
    for (const auto& with : withs) {
        writeNumber(out, with.with->holdsEvalVars ? 1 : 0);
        writeText(out, with.with->name);
    }

    // The variables in sight, nearest first. Any of them may be named in the
    // eval code, so each is captured by the functions in between
    std::string variables;
    size_t count = 0;
    std::unordered_set<std::string> seen;
    const auto add = [&](const std::string& name) {
        constexpr size_t kMostVariables = 30000;
        if (name.empty() || (name[0] == ' ' && !evalSeesHidden(name)) || count >= kMostVariables || !seen.insert(name).second) return;
        size_t index, kind;
        uint8_t immutable;
        const int slot = resolveLocal(name);
        if (slot >= 0) {
            Local& local = state.locals[static_cast<size_t>(slot)];
            local.isCaptured = true;
            index = static_cast<size_t>(slot);
            kind = 1 | (local.initialized ? 0 : 2);
            immutable = !local.isConst ? kMutable : local.isFunctionName ? kImmutableFunctionName : kImmutableConst;
        } else {
            const int upvalue = resolveUpvalue(name);
            if (upvalue < 0) return;
            index = static_cast<size_t>(upvalue);
            kind = state.checksUpvalue(upvalue) ? 2 : 0;
            immutable = state.immutableUpvalue(upvalue);
        }
        if (immutable == kImmutableConst) kind |= 4;
        if (immutable == kImmutableFunctionName) kind |= 8;
        writeNumber(variables, index);
        writeNumber(variables, kind);
        writeNumber(variables, withs.empty() ? 0 : withScopesOf(name).size());
        writeText(variables, name);
        count++;
    };
    for (const CompilerState* from = &state; from; from = from->enclosing) {
        for (size_t i = from->locals.size(); i-- > 0;) add(from->locals[i].name);
        if (!from->enclosing && from->lazyUpvalues) {
            for (const auto& name : *from->lazyUpvalues) add(name);
        }
    }
    std::string imports;
    size_t importCount = 0;
    if (moduleState_) {
        for (const auto& [name, import] : moduleImports_) {
            const std::string local = import.nsLocal;
            const int slot = resolveLocal(local);
            const int upvalue = slot < 0 ? resolveUpvalue(local) : -1;
            if (slot < 0 && upvalue < 0) continue;
            if (seen.insert(local).second) {
                if (slot >= 0) state.locals[static_cast<size_t>(slot)].isCaptured = true;
                writeNumber(variables, static_cast<size_t>(slot >= 0 ? slot : upvalue));
                writeNumber(variables, slot >= 0 ? 1 : 0);
                writeNumber(variables, 0);
                writeText(variables, local);
                count++;
            }
            writeText(imports, name);
            writeText(imports, import.imported);
            writeText(imports, local);
            importCount++;
        }
    }
    writeNumber(out, count);
    out += variables;
    for (const auto* names : {&callerVars, &lexical}) {
        writeNumber(out, names->size());
        for (const auto& name : *names) writeText(out, name);
    }
    writeNumber(out, site.privateNames.size());
    for (const auto& [name, key] : site.privateNames) {
        writeText(out, name);
        writeText(out, key);
    }
    writeNumber(out, importCount);
    out += imports;

    emitNameOperand(Opcode::OP_DIRECT_EVAL, out);
    emit(static_cast<uint8_t>(argCount));
}

Runtime::Function* BytecodeGenerator::compileDirectEval(const Frontend::Program* program, const DirectEvalScope& scope,
                                                        std::vector<Upvalue>& captures) {
    // The code around the call, as far as the eval code can tell: a function
    // with nothing but captured variables
    CompilerState caller;
    caller.functionName = "<eval caller>";
    caller.strict = scope.strict;
    caller.derivedConstructor = scope.derivedConstructor;
    caller.lazyUpvalues = &scope.variables;
    caller.checkedUpvalues = scope.checked;
    caller.constUpvalues = scope.constants;
    caller.nameUpvalues = scope.functionNames;
    caller.evalScope = &scope.names;
    evalCaller_ = &caller;
    directEval_ = &scope;
    evalCode_ = true;
    withDepth_ = static_cast<decltype(withDepth_)>(scope.names.withs.size());
    if (!scope.imports.empty()) {
        moduleState_ = &caller;
        for (const auto& import : scope.imports) moduleImports_[import.name] = {import.nsLocal, import.imported};
    }

    std::unique_ptr<BytecodeChunk> chunk = compile(program);

    evalCaller_ = nullptr;
    directEval_ = nullptr;
    moduleState_ = nullptr;
    moduleImports_.clear();
    if (!chunk) return nullptr;

    captures.clear();
    for (const Upvalue& upvalue : evalUpvalues_) captures.push_back(scope.places[upvalue.index]);
    auto* fn = new Runtime::Function("eval", 0, /*isArrow=*/true, false, false);
    fn->setFrameLayout({});
    std::shared_ptr<BytecodeChunk> body = std::move(chunk);
    fn->setBytecodeChunk(body);
    body->dropRoot();
    return fn;
}

// EvalDeclarationInstantiation step 16: a var the function does not have yet
// becomes a property of its scope object, undefined until assigned
void BytecodeGenerator::declareEvalVar(const std::string& name) {
    if (evalCaller_->evalScope->callerVars.count(name)) return;
    emitHiddenLoad(current_->evalVarScope);                 // [scope]
    emitNameOperand(Opcode::OP_WITH_HAS, name);             // [scope, has]
    const size_t has = emitJump(Opcode::OP_JUMP_IF_TRUE);
    emit(Opcode::OP_POP);
    const size_t key = nameConstant(name);
    if (key <= 255) {
        emit(Opcode::OP_CONSTANT);
        emit(static_cast<uint8_t>(key));
    } else {
        emitIndexed(Opcode::OP_CONSTANT_LONG, key);
    }
    emitConstant(Runtime::Value::undefined());
    emit(Opcode::OP_INIT_PROPERTY);                         // [scope]
    const size_t done = emitJump(Opcode::OP_JUMP);
    patchJump(has);
    emit(Opcode::OP_POP);
    patchJump(done);
    emit(Opcode::OP_POP);
}

void BytecodeGenerator::emitEvalVarStore(const std::string& name) {
    const int upvalue = evalCaller_->evalScope->callerVars.count(name) ? resolveUpvalue(name) : -1;
    if (upvalue >= 0) {
        emitLocal(Opcode::OP_SET_UPVALUE, upvalue);
        emit(Opcode::OP_POP);
        return;
    }
    emitHiddenLoad(current_->evalVarScope);                 // [value, scope]
    emit(Opcode::OP_SWAP);
    emitNameOperand(Opcode::OP_SET_PROPERTY, name);
    emit(Opcode::OP_POP);
}

// Pushes a property key: the computed value, or the static name as a string
void BytecodeGenerator::emitPropertyKey(const Frontend::Expression* key, bool computed) {
    std::string name;
    if (computed) {
        compileExpression(key);
    } else if (staticPropertyKey(key, name)) {
        size_t index = nameConstant(name);
        if (index <= 255) {
            emit(Opcode::OP_CONSTANT);
            emit(static_cast<uint8_t>(index));
        } else {
            emitIndexed(Opcode::OP_CONSTANT_LONG, index);
        }
    } else {
        error(key, "Invalid property name");
        emitConstant(Runtime::Value::undefined());
    }
}

// =============================================================================
// super
// =============================================================================

// The method, constructor or field initializer that super refers to: kept in
// its " method" local, which arrows inside reach as an upvalue
void BytecodeGenerator::emitActiveMethod(const Frontend::Expression* at) {
    int slot = resolveLocal(" method");
    if (slot != -1) {
        emitLocal(Opcode::OP_GET_LOCAL, slot);
        return;
    }
    int upvalue = resolveUpvalue(" method");
    if (upvalue != -1) {
        emitLocal(Opcode::OP_GET_UPVALUE, upvalue);
        return;
    }
    error(at, "'super' keyword unexpected here");
    emitConstant(Runtime::Value::undefined());
}

// Runs the class's instance field initializer on this: in a constructor's
// prologue (the running function is the constructor), or after super()
// returns (the constructor is the active method)
void BytecodeGenerator::emitFieldInitialization(bool inConstructorPrologue) {
    compileThisExpression(nullptr);
    if (inConstructorPrologue) {
        emit(Opcode::OP_GET_CALLEE);
    } else {
        emitActiveMethod(nullptr);
    }
    emit(Opcode::OP_INIT_FIELDS);
    emit(Opcode::OP_POP);
}

// super(args): runs the parent constructor on this
void BytecodeGenerator::emitSuperCall(const Frontend::CallExpr* expr) {
    const auto& args = expr->arguments();
    const bool spread = hasSpread(args);
    if (spread) {
        emitArgumentArray(args);
    } else {
        for (const auto& arg : args) compileExpression(arg.get());
    }
    // super() takes the object being built, which is not `this` yet
    const bool outerSuppress = suppressThisCheck_;
    suppressThisCheck_ = true;
    compileThisExpression(nullptr);
    suppressThisCheck_ = outerSuppress;
    emitActiveMethod(expr);
    emit(Opcode::OP_GET_SUPER_BASE);
    emit(static_cast<uint8_t>(SUPER_CONSTRUCTOR));
    if (spread) {
        emit(Opcode::OP_SUPER_APPLY);
    } else {
        emit(Opcode::OP_SUPER_CALL);
        emitArgCount(args.size());
    }
    if (derivedConstructorInScope()) {
        // The parent constructor has run: `this` is bound now, and binding
        // it a second time is a ReferenceError (ECMA-262 13.3.7.1 step 8)
        emitHiddenLoad(" super called");
        emit(Opcode::OP_CHECK_THIS);
        emit(static_cast<uint8_t>(1));
        emit(Opcode::OP_TRUE);
        const int slot = resolveLocal(" super called");
        if (slot >= 0) {
            emitLocal(Opcode::OP_SET_LOCAL, slot);
        } else {
            emitLocal(Opcode::OP_SET_UPVALUE, resolveUpvalue(" super called"));
        }
        emit(Opcode::OP_POP);
    }
    suppressThisCheck_ = true;
    emitFieldInitialization(false);
    suppressThisCheck_ = outerSuppress;
}

// super.x / super[x]: leaves the value (the property of the home object's
// prototype; a getter on it runs with this)
void BytecodeGenerator::emitSuperProperty(const Frontend::MemberExpr* expr) {
    if (expr->isComputed()) {
        emitSuperReference(expr);
        emit(Opcode::OP_SUPER_ELEMENT);
        emit(static_cast<uint8_t>(0));
        return;
    }
    compileThisExpression(nullptr);
    emitActiveMethod(expr);
    emit(Opcode::OP_GET_SUPER_BASE);
    emit(static_cast<uint8_t>(SUPER_PROPERTY));    // [this, base]
    emitNameOperand(Opcode::OP_SUPER_GET,
        static_cast<const Frontend::IdentifierExpr*>(expr->property())->name());
}

// The parts of super.x / super[x]: `this` first, then the key's expression,
// then the home object's prototype (ECMA-262 13.3.7.1)
void BytecodeGenerator::emitSuperReference(const Frontend::MemberExpr* expr) {
    compileThisExpression(nullptr);
    emitPropertyKey(expr->property(), expr->isComputed());   // [this, key]
    emitActiveMethod(expr);
    emit(Opcode::OP_GET_SUPER_BASE);
    emit(static_cast<uint8_t>(SUPER_PROPERTY));
    emit(Opcode::OP_SWAP);                                    // [this, base, key]
}

// =============================================================================
// Lazy compilation
// =============================================================================

static bool envSwitch(const char* name, bool fallback) {
    const char* value = std::getenv(name);
    if (!value || !*value) return fallback;
    return *value != '0';
}

bool lazyCompilationEnabled() {
    static const bool enabled = envSwitch("ZEPRA_LAZY", true);
    return enabled;
}

static bool lazyVerifyEnabled() {
    static const bool verify = envSwitch("ZEPRA_LAZY_VERIFY", false);
    return verify;
}

// What a chunk compiled to, by value: its code, the line of each byte, and
// each constant's kind and text (a private name's class id left out: each
// parse of a class takes a new one)
static std::shared_ptr<const LazyFunction::Fingerprint> fingerprintOf(const BytecodeChunk& chunk) {
    auto print = std::make_shared<LazyFunction::Fingerprint>();
    print->code = chunk.code();
    print->lines.reserve(chunk.code().size());
    for (size_t i = 0; i < chunk.code().size(); i++) print->lines.push_back(chunk.lineAt(i));
    for (const Runtime::Value& value : chunk.constants()) {
        std::string text;
        if (value.isString()) {
            text = "s:" + value.toString();
            const std::string marker = "@@private:";
            const size_t at = text.find(marker);
            const size_t colon = at == std::string::npos ? at : text.find(':', at + marker.size());
            if (colon != std::string::npos) text.replace(at + marker.size(), colon - at - marker.size(), "#");
        } else if (value.isNumber()) {
            const double number = value.asNumber();
            text = number != number ? "n:NaN" : "n:" + std::to_string(number);
        } else if (value.isObject()) {
            text = "o";
        } else {
            text = "v:" + value.toString();
        }
        print->constants.push_back(std::move(text));
    }
    return print;
}

// A plain function, arrow or object-literal method whose source can be parsed
// again on its own, and not a small one. Not in a class (its private names are
// the class body's) or a module (its imports are bindings of the module's compile).
bool BytecodeGenerator::canCompileAgain(const FunctionSource& source) const {
    if (!source.lazyKindSet || !lazyCompilationEnabled()) return false;
    if (classDepth_ > 0 || moduleState_ || !moduleImports_.empty()) return false;
    // Nor does it see the class around a direct eval
    if (directEval_ && (directEval_->derivedConstructor || !directEval_->site.privateNames.empty())) return false;
    // In a with body its names depend on the with objects around it, which a
    // compile from its source alone does not see
    if (withDepth_ > 0) return false;
    // What a direct eval in it captures is every name in sight here
    if (source.text && source.text->holdsEval) return false;
    if (!source.text ||!source.text->reparsable || !source.text->valid()) return false;
    // A small body takes about the memory its record would: compiling it
    // again on its first call would cost time for nothing
    if (source.text->end - source.text->start < kSkippableBytes) return false;
    return !source.implicitSuperCall && !source.initializesFields && !source.fieldClass &&
           !source.namedClass && !source.moduleBody;
}

// One called where it is written runs at once: compiling it twice would only
// cost time
bool BytecodeGenerator::defersBody(const FunctionSource& source) const {
    return !source.runsSoon && canCompileAgain(source);
}

BytecodeGenerator::FunctionSource BytecodeGenerator::sourceOf(const Frontend::ASTNode* node, LazyFunction::Kind kind,
                                                              const std::string& name) {
    FunctionSource source;
    switch (kind) {
        case LazyFunction::Kind::Declaration: {
            const auto* decl = static_cast<const Frontend::FunctionDecl*>(node);
            source.name = decl->name();
            source.text = &decl->sourceText();
            source.params = &decl->params();
            source.body = decl->body();
            break;
        }
        case LazyFunction::Kind::Expression: {
            const auto* expr = static_cast<const Frontend::FunctionExpr*>(node);
            source.name = expr->name();
            source.text = &expr->sourceText();
            source.params = &expr->params();
            source.body = expr->body();
            source.bindsOwnName = true;
            break;
        }
        case LazyFunction::Kind::Arrow: {
            const auto* arrow = static_cast<const Frontend::ArrowFunctionExpr*>(node);
            source.text = &arrow->sourceText();
            source.params = &arrow->params();
            source.isArrow = true;
            source.arrowUsesSuper = arrow->usesSuper();
            if (arrow->hasExpressionBody()) {
                source.expressionBody = arrow->expressionBody();
            } else {
                source.body = arrow->blockBody();
            }
            break;
        }
        case LazyFunction::Kind::Method: {
            const auto* method = static_cast<const Frontend::FunctionExpr*>(node);
            source.name = name;
            source.text = &method->sourceText();
            source.params = &method->params();
            source.body = method->body();
            source.isMethod = true;
            source.usesSuper = method->usesSuper();
            break;
        }
    }
    return source;
}

// A deferred function inside the one a lazy compile compiles: its closure is
// made as its first compile made it, capturing the same names in the same
// order, and it stays deferred
void BytecodeGenerator::compileSkippedFunction(const std::shared_ptr<const LazyFunction>& lazy, Runtime::Function* fn) {
    CompilerState probe;
    probe.enclosing = current_;
    for (size_t i = 0; i < lazy->upvalues.size(); i++) {
        if (resolveUpvalueIn(&probe, lazy->upvalues[i]) != static_cast<int>(i)) {
            throw std::runtime_error("Lazy compile: '" + lazy->upvalues[i] + "' is not captured as it was");
        }
    }
    Runtime::Function::FrameLayout layout;
    layout.parameterSlots = lazy->parameterSlots;
    layout.hasRest = lazy->hasRest;
    layout.hasArgumentsSlot = lazy->hasArgumentsSlot;
    layout.usesArguments = lazy->usesArguments;
    layout.sloppyArguments = lazy->sloppyArguments;
    layout.yieldsAfterParameters = lazy->yieldsAfterParameters;
    fn->setFrameLayout(layout);
    fn->setLazySource(lazy);
    currentLine_ = lazy->exitLine;
    currentColumn_ = lazy->exitColumn;
    emitClosureOperands(fn, probe.upvalues);
}

static Frontend::Parser::FunctionKind parserKind(LazyFunction::Kind kind) {
    switch (kind) {
        case LazyFunction::Kind::Declaration: return Frontend::Parser::FunctionKind::Declaration;
        case LazyFunction::Kind::Expression: return Frontend::Parser::FunctionKind::Expression;
        case LazyFunction::Kind::Arrow: return Frontend::Parser::FunctionKind::Arrow;
        case LazyFunction::Kind::Method: return Frontend::Parser::FunctionKind::Method;
    }
    return Frontend::Parser::FunctionKind::Expression;
}

Runtime::Function* BytecodeGenerator::compileLazyFrom(const LazyFunction& lazy, const Runtime::Function& like) {
    auto source = Frontend::SourceCode::fromShared(lazy.script);
    Frontend::Parser parser(source.get());
    // The deferred functions inside it: jumped over, made from their records
    Frontend::Parser::SkippableFunctions skippable;
    std::unordered_map<uint32_t, std::shared_ptr<const LazyFunction>> children;
    for (const auto& child : lazy.children) {
        skippable[child->at.offset] = {child->end, child->arity, child->isAsync, child->usesSuper, child->arrowNewTarget};
        children[child->at.offset] = child;
    }
    Frontend::ASTNodePtr node = parser.parseFunctionAt(parserKind(lazy.kind), lazy.at, lazy.strict,
                                                       like.isAsync(), like.isGenerator(), &skippable);

    auto where = [&]() {
        return "'" + like.name() + "' (" + (lazy.sourceName ? *lazy.sourceName : std::string("<script>")) + ":" +
               std::to_string(lazy.at.line + lazy.lineOffset) + ")";
    };
    if (!node) {
        throw std::runtime_error("Lazy compile of " + where() + ": its source no longer parses" +
                                 (parser.hasErrors() ? ": " + parser.errors().front() : std::string()));
    }
    BytecodeGenerator generator;
    generator.sourceName_ = lazy.sourceName;
    generator.mutedErrors_ = lazy.mutedErrors;
    generator.lineOffset_ = lazy.lineOffset;
    generator.currentLine_ = lazy.entryLine;
    generator.currentColumn_ = lazy.entryColumn;
    auto* compiled = new Runtime::Function(like.name(), like.arity(), like.isArrow(), like.isGenerator(), like.isAsync());
    FunctionSource functionSource = sourceOf(node.get(), lazy.kind, lazy.name);
    generator.lazyRoot_ = &lazy;
    generator.lazyChildren_ = &children;
    generator.compileFunction(functionSource, compiled);
    if (generator.hasErrors()) {
        throw std::runtime_error("Lazy compile of " + where() + ": " + generator.errors().front());
    }
    return compiled;
}

// ZEPRA_LAZY_VERIFY: the body must compile to what the script's compile
// made, byte for byte, line for line, constant for constant
static void verifyLazyBody(const LazyFunction& lazy, const Runtime::Function& fn, const BytecodeChunk* chunk) {
    std::string problem;
    if (!chunk) {
        problem = "no body";
    } else {
        const auto now = fingerprintOf(*chunk);
        const auto& then = *lazy.fingerprint;
        if (now->code != then.code) {
            problem = "different code (" + std::to_string(then.code.size()) + " bytes against " +
                      std::to_string(now->code.size()) + ")";
        } else if (now->constants != then.constants) {
            problem = "different constants";
            for (size_t i = 0; i < std::min(now->constants.size(), then.constants.size()); i++) {
                if (now->constants[i] != then.constants[i]) {
                    problem += ": #" + std::to_string(i) + " " + then.constants[i] + " against " + now->constants[i];
                    break;
                }
            }
        } else if (now->lines != then.lines) {
            for (size_t i = 0; i < then.lines.size(); i++) {
                if (now->lines[i] != then.lines[i]) {
                    problem = "line of byte " + std::to_string(i) + ": " + std::to_string(then.lines[i]) +
                              " against " + std::to_string(now->lines[i]);
                    break;
                }
            }
        }
    }
    if (problem.empty()) return;
    std::fprintf(stderr, "ZEPRA_LAZY_VERIFY: '%s' at %s:%u:%u: %s\n", fn.name().c_str(),
                 lazy.sourceName ? lazy.sourceName->c_str() : "<script>", lazy.at.line + lazy.lineOffset, lazy.at.column,
                 problem.c_str());
    std::abort();
}

namespace {
// ZEPRA_BYTECODE_FLUSH_LOG: what compiling on a call costs, first calls and
// calls after a flush
struct LazyCompileTimes {
    size_t first = 0, again = 0;
    double firstMs = 0, againMs = 0;
};
thread_local LazyCompileTimes lazyCompileTimes;
}  // namespace

void compileLazyBody(Runtime::Function* fn) {
    const LazyFunction* lazy = fn ? fn->lazySource() : nullptr;
    if (!lazy) return;
    struct Timed {
        const bool on = flushLogEnabled();
        const bool again;
        const std::chrono::steady_clock::time_point started = on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
        explicit Timed(bool wasFlushed) : again(wasFlushed) {}
        ~Timed() {
            if (!on) return;
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
            (again ? lazyCompileTimes.again : lazyCompileTimes.first)++;
            (again ? lazyCompileTimes.againMs : lazyCompileTimes.firstMs) += ms;
        }
    } timed(fn->wasFlushed());
    Runtime::Function* compiled = BytecodeGenerator::compileLazyFrom(*lazy, *fn);
    // A first call and a call after a flush alike
    if (lazy->fingerprint) verifyLazyBody(*lazy, *fn, compiled->bytecodeChunk());
    fn->adoptCompiledBody(*compiled);   // without flushing the record goes with it
}

// =============================================================================
// Bytecode flushing
// =============================================================================

namespace {
struct FlushSettings {
    bool enabled = envSwitch("ZEPRA_BYTECODE_FLUSH", true);
    bool log = envSwitch("ZEPRA_BYTECODE_FLUSH_LOG", false);
    unsigned age = kBytecodeFlushAge;
    FlushSettings() {
        const char* value = std::getenv("ZEPRA_BYTECODE_FLUSH_AGE");
        if (value && *value) age = static_cast<unsigned>(std::strtoul(value, nullptr, 10));
        age = std::max(age, 2u);
    }
};
FlushSettings& flushSettings() {
    static FlushSettings settings;
    return settings;
}
thread_local size_t flushedOnThread = 0;

void afterMajorCollection() {
    const FlushSettings& settings = flushSettings();
    if (!settings.enabled && !settings.log) return;
    const auto stats = Runtime::Function::ageBodies(settings.age, settings.enabled);
    flushedOnThread += stats.flushed;
    if (!settings.log) return;
    // Bodies not called during at least N major collections, N = 1..8 and more
    std::vector<std::string> parts;
    size_t count = 0, bytes = 0;
    for (unsigned i = Runtime::Function::FlushStats::kAges; i-- > 0;) {
        count += stats.byAge[i];
        bytes += stats.bytesByAge[i];
        parts.push_back(" " + std::to_string(i + 1) + ":" + std::to_string(count) + "/" + std::to_string(bytes / 1024));
    }
    std::string ages;
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) ages += *it;
    std::fprintf(stderr, "[flush] %zu bodies %zu KB; idle>=N majors (bodies/KB):%s; flushed %zu, %zu KB; "
                 "compiled on a call %zu in %.1f ms, again after a flush %zu in %.1f ms\n",
                 stats.bodies, stats.bytes / 1024, ages.c_str(), stats.flushed, stats.flushedBytes / 1024,
                 lazyCompileTimes.first, lazyCompileTimes.firstMs, lazyCompileTimes.again, lazyCompileTimes.againMs);
    std::fprintf(stderr, "[flush-eager] small %zu/%zu KB (idle>=4 %zu/%zu KB); large %zu/%zu KB (idle>=4 %zu/%zu KB); "
                 "constants' cells %zu KB (idle>=4 %zu KB)\n",
                 stats.eager[0], stats.eagerBytes[0] / 1024, stats.eagerIdle4[0], stats.eagerIdle4Bytes[0] / 1024,
                 stats.eager[1], stats.eagerBytes[1] / 1024, stats.eagerIdle4[1], stats.eagerIdle4Bytes[1] / 1024,
                 stats.constantBytes / 1024, stats.constantIdle4Bytes / 1024);
}
}  // namespace

bool flushLogEnabled() { return flushSettings().log; }

bool bytecodeFlushEnabled() { return flushSettings().enabled; }
unsigned bytecodeFlushAge() { return flushSettings().age; }
bool keepsLazyRecords() { return flushSettings().enabled || flushSettings().log; }
size_t flushedBodies() { return flushedOnThread; }

void setBytecodeFlushing(bool enabled, unsigned age) {
    flushSettings().enabled = enabled;
    flushSettings().age = std::max(age, 2u);
}

void watchMajorCollections() {
    Runtime::CellHeap::current().setAfterMajor(&afterMajorCollection);
}

} // namespace Zepra::Bytecode
