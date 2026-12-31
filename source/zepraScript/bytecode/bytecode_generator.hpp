#pragma once

/**
 * @file bytecode_generator.hpp
 * @brief AST to bytecode compiler
 */

#include "../config.hpp"
#include "../frontend/ast.hpp"
#include "opcode.hpp"
#include "debug_table.hpp"
#include "runtime/objects/value.hpp"
#include "heap/heap.hpp"
#include "runtime/objects/function.hpp"
#include <algorithm>
#include <cstdint>
#include <vector>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <memory>

namespace Zepra::Runtime {
class Function;
}

namespace Zepra::Bytecode {

/**
 * @brief A chunk of bytecode with constants pool
 *
 * A GC root for as long as it lives: its constants (strings, function
 * templates) are used by the code that runs it.
 */
class BytecodeChunk : public Runtime::RootSource {
public:
    BytecodeChunk() = default;

    void traceRoots(Runtime::Tracer& tracer) const override { tracer.values(constants_); }
    /// For a function's body: the functions that own it trace its constants
    void dropRoot() { unregisterRoot(); }
    
    // Bytecode manipulation
    void write(uint8_t byte, uint32_t line = 0);
    void write(Opcode op, uint32_t line = 0);
    void writeShort(uint16_t value, uint32_t line = 0);
    
    size_t addConstant(Runtime::Value value);
    // Index of a string constant, adding it if new; `existing` is reused as
    // the value when it already holds that string
    size_t stringConstant(const std::string& text, Runtime::Value existing);
    bool findStringConstant(const std::string& text, size_t& index) const;
    
    // Patching for jumps
    size_t currentOffset() const { return code_.size(); }
    void patchJump(size_t offset);
    
    // Access
    const std::vector<uint8_t>& code() const { return code_; }
    const std::vector<Runtime::Value>& constants() const { return constants_; }
    
    uint8_t at(size_t offset) const { return code_[offset]; }
    Runtime::Value constant(size_t index) const { return constants_[index]; }
    uint32_t lineAt(size_t offset) const;

    // The script this chunk was compiled from (its URL or "<console>"), shared
    // by every chunk of one compile; "" when the host gave none
    const std::string& sourceName() const;
    void setSourceName(std::shared_ptr<const std::string> name) { sourceName_ = std::move(name); }
    /// HTML's "muted errors": the code is another site's, and that site did
    /// not agree to this page reading it. What its errors say is not for the
    /// page's error handlers (VM::wasThrownMuted)
    bool mutedErrors() const { return mutedErrors_; }
    void setMutedErrors(bool on) { mutedErrors_ = on; }
    
    // Compiling is done: drop the constant de-duplication tables (they copy
    // every string constant) and spare vector capacity
    void finish();
    /// The memory it holds, without its constants' cells
    size_t memoryBytes() const;

    /// What a call instruction calls, as source text ("e.define", "this.#x"):
    /// the VM names it when the callee is not a function
    void setCalleeName(size_t offset, std::string name) { calleeNames_.emplace_back(static_cast<uint32_t>(offset), std::move(name)); }
    const std::string* calleeNameAt(size_t offset) const {
        auto it = std::lower_bound(calleeNames_.begin(), calleeNames_.end(), offset,
                                   [](const auto& entry, size_t at) { return entry.first < at; });
        return it != calleeNames_.end() && it->first == offset ? &it->second : nullptr;
    }

    /// Statement starts and local names, for a debugger
    const DebugTable& debugTable() const { return debug_; }
    DebugTable& debugTable() { return debug_; }
    /// A number no other chunk has, given on first use: a debugger keeps what
    /// it decoded by it, since a flushed chunk's address may be used again
    uint32_t debugId() const;

    /// Top-level code of an eval: the vars and functions it declares can be
    /// deleted again (EvalDeclarationInstantiation), a script's cannot
    bool isEvalCode() const { return evalCode_; }
    void setEvalCode(bool on) { evalCode_ = on; }

    /// Strict mode code: a refused write or delete is a TypeError
    bool isStrict() const { return strict_; }
    void setStrict(bool on) { strict_ = on; }

    // Debug
    void disassemble(const std::string& name) const;
    size_t disassembleInstruction(size_t offset) const;
    
private:
    std::vector<uint8_t> code_;
    std::vector<Runtime::Value> constants_;
    // Source position table, run-length encoded: (first code offset, line)
    // for each run of bytes with the same line. A position per code byte
    // took four times the memory of the bytecode itself.
    struct LineRun {
        uint32_t offset;
        uint32_t line;
    };
    std::vector<LineRun> lineRuns_;
    std::shared_ptr<const std::string> sourceName_;
    std::vector<std::pair<uint32_t, std::string>> calleeNames_;   // by code offset, ascending
    DebugTable debug_;
    mutable uint32_t debugId_ = 0;
    bool evalCode_ = false;
    bool strict_ = false;
    bool mutedErrors_ = false;

    // Constant de-duplication, while compiling: a page holds tens of
    // thousands of finished chunks
    struct ConstantIndex {
        std::unordered_map<std::string, size_t> strings;
        std::unordered_map<uint64_t, size_t> numbers;
        std::vector<size_t> simple;  // true, false, null, undefined
    };
    std::unique_ptr<ConstantIndex> index_;
    ConstantIndex& index() {
        if (!index_) index_ = std::make_unique<ConstantIndex>();
        return *index_;
    }
};

/**
 * @brief Local variable info
 *
 * Every local is a slot in the function's frame, in declaration order: the
 * slot index of locals[i] is i. Compiler temporaries use names starting with
 * a space, which no identifier can match.
 */
struct Local {
    std::string name;
    int depth = 0;       // Scope depth
    bool isCaptured = false;
    bool isConst = false;
    bool isIterator = false;  // An iterator in use (for-of, array pattern): leaving early closes it
    bool isAsyncIterator = false;  // That of a for await: what its return() answers is awaited
    size_t tryDepth = 0;      // An iterator: the try blocks open where its loop is
    bool reserved = false;  // Created before its declaration runs (let, const, classes)
    bool initialized = true;  // Its declaration ran before any code compiled from here on
                              // (false: uses are checked, OP_GET_LOCAL_CHECKED)
    bool isFunctionName = false;  // With isConst: a named function expression's own name. An
                                  // assignment to it does nothing in sloppy code and is a
                                  // TypeError in strict code (ECMA-262 9.1.1.1.5)
    bool lexical = false;     // let, const, class or a block's function: a direct eval may not `var` it
    bool simpleCatch = false; // The e of `catch (e)`, which `var e` may repeat (Annex B.3.4)
};

/// What an assignment to a captured variable does (CompilerState::immutableUpvalue)
inline constexpr uint8_t kMutable = 0;
inline constexpr uint8_t kImmutableConst = 1;          // a const: a TypeError
inline constexpr uint8_t kImmutableFunctionName = 2;   // Local::isFunctionName

/**
 * @brief Upvalue info (captured variable)
 */
struct Upvalue {
    uint16_t index;   // Enclosing function's local slot, or its upvalue index
    bool isLocal;
};

/// Source length from which a function is deferred (a smaller one is
/// compiled with its script)
inline constexpr uint32_t kSkippableBytes = 128;

/**
 * @brief Where a lazily compiled function's source is, and what it captures
 *
 * Its script compiles it once when loaded, which reports its early errors
 * and settles what it captures, and keeps this in place of the body: most
 * of a page's functions never run. Its first call parses it again and
 * compiles it (compileLazy) with the same captures, by name.
 */
struct LazyFunction {
    enum class Kind : uint8_t { Declaration, Expression, Arrow, Method };
    std::shared_ptr<const std::string> script;   // shared by the script's functions
    Frontend::SourceLocation at;                 // Frontend::SourceText::reparseAt
    Frontend::SourceLocation end;                // Frontend::SourceText::endAt
    std::shared_ptr<const std::string> sourceName;
    std::vector<std::string> upvalues;           // the closure's upvalues, by name, in order
    std::vector<uint16_t> checkedUpvalues;       // CompilerState::checkedUpvalues
    std::vector<uint16_t> constUpvalues;         // CompilerState::constUpvalues
    std::vector<uint16_t> nameUpvalues;          // CompilerState::nameUpvalues
    std::string name;                            // a method's name; a function's own
    uint32_t lineOffset = 0;
    uint32_t entryLine = 0, entryColumn = 0;     // the compiler's position as it began it
    uint32_t exitLine = 0, exitColumn = 0;       // and as it finished
    uint16_t arity = 0;
    uint16_t parameterSlots = 0;                 // its frame layout
    bool hasRest = false, hasArgumentsSlot = false, usesArguments = false, yieldsAfterParameters = false;
    bool sloppyArguments = false;                // FrameLayout::sloppyArguments
    Kind kind = Kind::Expression;
    bool strict = false;                         // the code around it is strict
    bool mutedErrors = false;                    // BytecodeChunk::mutedErrors
    bool isAsync = false;
    bool usesSuper = false;                      // a method's or an arrow's
    bool arrowNewTarget = false;                 // Frontend::SourceText::arrowNewTarget
    // The functions directly inside it that were deferred too (the larger
    // ones): its compile jumps over their source and makes their closures
    // from these, so nested code is not parsed and compiled once per level
    std::vector<std::shared_ptr<const LazyFunction>> children;
    // ZEPRA_LAZY_VERIFY: what its first compile made, which the first call's
    // compile must make again
    struct Fingerprint {
        std::vector<uint8_t> code;
        std::vector<uint32_t> lines;
        std::vector<std::string> constants;
    };
    std::shared_ptr<const Fingerprint> fingerprint;
};

/// Compiles a lazy function's body for it and every closure sharing its
/// code; nothing for a function compiled already. Throws when it fails,
/// which its first compile rules out.
void compileLazyBody(Runtime::Function* fn);
/// Before a function runs: marks its body used, and compiles it if it has none
inline void compileLazy(Runtime::Function* fn) {
    if (fn && !fn->noteCall()) compileLazyBody(fn);
}

/// Bytecode flushing: a body compiled on its first call that was not called
/// during `bytecodeFlushAge()` major collections, and that no frame holds,
/// is dropped; its next call compiles it again. On unless
/// ZEPRA_BYTECODE_FLUSH=0; ZEPRA_BYTECODE_FLUSH_AGE sets the age (default
/// kBytecodeFlushAge, at least 2). ZEPRA_BYTECODE_FLUSH_LOG=1 prints, after
/// each major collection, the bodies by age and what was flushed.
bool bytecodeFlushEnabled();
unsigned bytecodeFlushAge();
static constexpr unsigned kBytecodeFlushAge = 4;
/// For tests: switches flushing and sets the age
void setBytecodeFlushing(bool enabled, unsigned age = kBytecodeFlushAge);
/// A compiled function keeps its record (flushing or its log is on)
bool keepsLazyRecords();
bool flushLogEnabled();
/// Has this thread's heap call the flusher after each major collection
void watchMajorCollections();
/// Bodies flushed on this thread so far
size_t flushedBodies();

/// Functions compile lazily unless ZEPRA_LAZY=0. With ZEPRA_LAZY_VERIFY=1 a
/// function's first call aborts when its compile differs from the first one.
bool lazyCompilationEnabled();

/**
 * @brief A loop, switch or labeled statement that break/continue can target
 */
struct JumpContext {
    std::vector<std::string> labels;   // Every label on this statement; empty when unlabeled
    bool isLoop = false;               // Accepts continue
    bool takesPlainBreak = false;      // Loops and switch take an unlabeled break
    int scopeDepth = 0;                // Locals deeper than this are popped on exit
    size_t tryDepth = 0;               // Try blocks already open outside this statement
    std::vector<size_t> breakJumps;
    std::vector<size_t> continueJumps; // Forward continues, patched to the continue target
    size_t continueTarget = SIZE_MAX;  // Backward continue target when already emitted
};

/**
 * @brief Compiler state for a function (or the top-level script)
 */
struct CompilerState {
    CompilerState* enclosing = nullptr;
    bool usesAwait = false;   // an await in this function's own body
    bool usesYield = false;   // the same for yield
    bool isAsyncGenerator = false;
    BytecodeChunk chunk;
    // Locals in slot order. Push and pop them only through pushLocal() and
    // popLocal(), which keep localSlots in step.
    std::vector<Local> locals;
    std::vector<Upvalue> upvalues;
    std::vector<std::string> upvalueNames;   // the name each upvalue captures
    // The upvalues, ascending, whose let, const or class declaration may not
    // have run when this function does: it is written before the declaration.
    // Settled when the upvalue is added, and the same for all of its uses
    std::vector<uint16_t> checkedUpvalues;
    bool checksUpvalue(int index) const {
        return std::binary_search(checkedUpvalues.begin(), checkedUpvalues.end(), static_cast<uint16_t>(index));
    }
    // The upvalues, ascending, that capture a const, and those that capture
    // a named function expression's own name: what an assignment to one does
    std::vector<uint16_t> constUpvalues;
    std::vector<uint16_t> nameUpvalues;
    uint8_t immutableUpvalue(int index) const {
        const auto position = static_cast<uint16_t>(index);
        if (std::binary_search(constUpvalues.begin(), constUpvalues.end(), position)) return kImmutableConst;
        if (std::binary_search(nameUpvalues.begin(), nameUpvalues.end(), position)) return kImmutableFunctionName;
        return kMutable;
    }
    std::vector<std::shared_ptr<const LazyFunction>> deferredChildren;   // LazyFunction::children
    // A lazily compiled function's own state: what it captures, by name, in
    // its upvalue order (it has no enclosing state)
    const std::vector<std::string>* lazyUpvalues = nullptr;

    // Name -> the slots holding that name, innermost (highest) last. Module
    // bundles put tens of thousands of locals in one function, where a
    // linear scan per identifier made compiling quadratic.
    std::unordered_map<std::string, std::vector<uint32_t>> localSlots;
    // (index, isLocal) -> position in upvalues
    std::unordered_map<uint32_t, uint16_t> upvalueSlots;

    void pushLocal(Local local) {
        localSlots[local.name].push_back(static_cast<uint32_t>(locals.size()));
        const size_t at = chunk.currentOffset();
        if (local.name.empty() || local.name[0] == ' ') chunk.debugTable().add(DebugTable::Kind::Hidden, at);
        else chunk.debugTable().addName(DebugTable::Kind::Local, at, local.name);
        locals.push_back(std::move(local));
    }
    void popLocal() {
        auto it = localSlots.find(locals.back().name);
        if (it != localSlots.end()) {
            it->second.pop_back();
            if (it->second.empty()) localSlots.erase(it);
        }
        locals.pop_back();
        chunk.debugTable().add(DebugTable::Kind::Pop, chunk.currentOffset());
    }
    // The innermost slot named `name`, or -1
    int findLocal(const std::string& name) const {
        auto it = localSlots.find(name);
        return it == localSlots.end() ? -1 : static_cast<int>(it->second.back());
    }
    int scopeDepth = 0;
    std::string functionName;
    bool isMethod = false;
    bool isScript = false;           // Top level: var and function bindings are globals
    int topLevelDepth = 0;           // Script: the scope depth of its top-level statements (1 in eval code)
    bool localVars = false;          // Script: strict eval code, whose vars and functions are its own locals
    bool usesArguments = false;      // The body reads `arguments`
    int mappedParameters = 0;        // Sloppy function, simple parameter list: how many parameters its
                                     // arguments object follows (slots 1..n; ECMA-262 10.4.4)
    std::vector<JumpContext> jumps;  // break/continue targets; never cross a function
    size_t tryDepth = 0;             // Try blocks open at the current point
    // finally blocks of the try statements being compiled, outermost first:
    // return/break/continue that leave one run it on the way out
    struct Finally {
        const Frontend::BlockStmt* block = nullptr;
        size_t outerTryDepth = 0;    // tryDepth outside the try statement
        size_t visibleLocals = 0;    // locals in scope at the try statement: the finally block sees only these
    };
    std::vector<Finally> finallies;
    // Labels of the loop being compiled next: `a: b: for (;;)` gives it both
    std::vector<std::string> pendingLabels;
    int completionSlot = -1;         // Script only: slot holding the completion value so far
    bool strict = false;             // Strict mode code ("use strict", class bodies)
    // The constructor a derived class declares: its `this` is not bound until
    // super() returns. The hidden local " super called" says whether it has;
    // arrow functions in the constructor reach it as an upvalue.
    bool derivedConstructor = false;
    // Code compiled from here on runs after super() returned: the statement
    // `super(...);` of the constructor's own statement list was compiled
    bool thisInitialized = false;
    const Frontend::Statement* superStatement = nullptr;   // that statement
    // Annex B.3.3: the function declarations in blocks of this sloppy function
    // or script that are a var of it as well. Evaluating one copies the
    // block's function to that var.
    std::unordered_set<const Frontend::FunctionDecl*> blockFunctions;
    // The with statements open at the current point, outermost first: the
    // hidden local holding each one's scope object
    struct WithScope {
        int slot = 0;
        std::string name;
        bool holdsEvalVars = false;   // the function's scope object, not a with statement's
    };
    std::vector<WithScope> withs;

    // Direct eval (ECMA-262 19.2.1.1). A sloppy function that calls eval by
    // name keeps a scope object in a hidden local, registered in `withs`
    // like a with object: the vars eval code adds to the function are its
    // properties, and names the function does not declare ask it first.
    int evalScopeSlot = -1;          // The scope object's slot, when the function has one
    // While the parameter list compiles: eval there may not redeclare a parameter
    const std::vector<Frontend::FunctionParam>* parametersCompiling = nullptr;
    // The code of a direct eval, compiled as a function of its own whose
    // enclosing state stands for the code around the call
    bool isEvalCode = false;
    char evalVarMode = 'N';          // Where its vars go: 'G' global, 'F' the scope object evalVarScope, 'N' its own locals
    std::string evalVarScope;
    // That stand-in state: the with and scope objects around the call,
    // innermost first, and for each variable there how many of them are
    // inside its declaration (names it does not list ask all of them)
    struct EvalScope {
        std::vector<WithScope> withs;
        std::unordered_map<std::string, size_t> withCounts;
        std::unordered_set<std::string> callerVars;   // names the calling function binds itself (var, parameter)
        std::unordered_set<std::string> lexical;      // names a var of the eval code may not redeclare
    };
    const EvalScope* evalScope = nullptr;
};

/// What the code of a direct eval sees around the call: the constant
/// OP_DIRECT_EVAL names, read back (emitDirectEval writes it)
struct DirectEvalScope {
    explicit DirectEvalScope(const std::string& text);
    Frontend::DirectEvalSite site;
    bool strict = false;
    bool derivedConstructor = false;   // `this` is that of a derived class's constructor
    char varMode = 'N';                // CompilerState::evalVarMode
    std::string varScope;
    CompilerState::EvalScope names;
    // The variables: their names, what an assignment to each does, and where
    // the calling function has them
    std::vector<std::string> variables;
    std::vector<Upvalue> places;
    std::vector<uint16_t> checked, constants, functionNames;
    struct Import { std::string name, imported, nsLocal; };
    std::vector<Import> imports;       // of the module around the call
};

/**
 * @brief Compiles AST to bytecode
 */
class BytecodeGenerator {
public:
    BytecodeGenerator();
    
    /**
     * @brief Compile a program to bytecode
     */
    std::unique_ptr<BytecodeChunk> compile(const Frontend::Program* program);
    /// An ES module: the chunk returns the module function, which takes
    /// (import, export, meta). import(specifier) returns the namespace of
    /// another module, evaluated; export(name, getter) defines an export
    /// (export("*", namespace) re-exports a namespace's names); meta is
    /// import.meta. The function's body is the module's code, strict.
    std::unique_ptr<BytecodeChunk> compileModule(const Frontend::Program* program);

    /// The code of a direct eval, as a function the caller makes a closure
    /// of and calls. `captures` gets what the closure captures, as OP_CLOSURE
    /// would read it in the calling function. Null with errors().
    Runtime::Function* compileDirectEval(const Frontend::Program* program, const DirectEvalScope& scope,
                                         std::vector<Upvalue>& captures);
    
    /**
     * @brief Get compilation errors
     */
    const std::vector<std::string>& errors() const { return errors_; }
    bool hasErrors() const { return !errors_.empty(); }
    /// Whether the compiled script may run in several realms: none of its
    /// constants is an object that scripts see (a tagged template's strings)
    bool sharable() const { return sharable_; }

    /**
     * @brief Names the source every chunk of the next compile comes from, and
     *        where its first line sits in that source (an inline script's
     *        line in its document): lines are recorded as firstLine + n - 1
     */
    /// `mutedErrors`: see BytecodeChunk::mutedErrors
    void setSource(const std::string& name, uint32_t firstLine = 1, bool mutedErrors = false);

    /// The next compile() is of eval code, not of a script: its let, const
    /// and class names are its own, strict code keeps its vars and functions
    /// to itself too, and what it declares globally can be deleted
    void setEvalCode(bool on) { evalCode_ = on; }

    /// Collects the lines a breakpoint can stop on, of every function the
    /// next compile meets (a function deferred to its first call too)
    void collectBreakableLines(std::vector<uint32_t>* lines) { breakableLines_ = lines; }
    
private:
    // Where a debugger can stop: a statement, or a part of one that runs again
    void markStop(DebugTable::Kind kind, const Frontend::ASTNode* node);
    void finishDebugTable(CompilerState& state, const std::vector<std::string>& upvalueNames);
    std::vector<uint32_t>* breakableLines_ = nullptr;

    // Statement compilation
    void compileStatement(const Frontend::Statement* stmt);
    void compileBlockStatement(const Frontend::BlockStmt* stmt);
    void compileExpressionStatement(const Frontend::ExprStmt* stmt);
    void resetCompletion();
    void compileVariableDeclaration(const Frontend::VariableDecl* decl);
    void compileFunctionDeclaration(const Frontend::FunctionDecl* decl);
    void compileIfStatement(const Frontend::IfStmt* stmt);
    void compileWhileStatement(const Frontend::WhileStmt* stmt);
    void compileDoWhileStatement(const Frontend::DoWhileStmt* stmt);
    void compileWithStatement(const Frontend::WithStmt* stmt);
    void compileForStatement(const Frontend::ForStmt* stmt);
    void compileReturnStatement(const Frontend::ReturnStmt* stmt);
    void compileBreakStatement(const Frontend::BreakStmt* stmt);
    void compileContinueStatement(const Frontend::ContinueStmt* stmt);
    void compileThrowStatement(const Frontend::ThrowStmt* stmt);
    void compileTryStatement(const Frontend::TryStmt* stmt);
    void compileFinalizer(const Frontend::BlockStmt* block);
    void compileImportDeclaration(const Frontend::ImportDecl* decl);
    void compileExportDeclaration(const Frontend::ExportDecl* decl);
    void compileClassDeclaration(const Frontend::ClassDecl* decl);
    void compileForOfStatement(const Frontend::ForOfStmt* stmt);
    void compileForAwaitStatement(const Frontend::ForOfStmt* stmt);
    void emitAwait();
    /// Drops the iterator on top of the stack; one left early is closed
    void emitIteratorClose(bool isAsync);
    /// Ends a scope whose end is never reached: no code for its locals
    void dropScope();
    void compileAsyncDelegate();
    /// [value] -> [what next() sends]: yield, or yield* of an iterable
    void emitYield(bool delegate);
    void compileForInStatement(const Frontend::ForInStmt* stmt);
    void compileTemplateLiteral(const Frontend::TemplateLiteralExpr* expr);
    void compileSwitchStatement(const Frontend::SwitchStmt* stmt);
    void compileLabeledStatement(const Frontend::LabeledStmt* stmt);
    
    // Expression compilation
    void compileExpression(const Frontend::Expression* expr);
    void compileLiteral(const Frontend::LiteralExpr* expr);
    void compileIdentifier(const Frontend::IdentifierExpr* expr);
    /// Reads a name as declared bindings give it, asking no with object
    void emitLoadVariable(const std::string& name);

    // with (object) { ... } (ECMA-262 14.11, 9.1.1.2). The scope object is a
    // hidden local. A name used in the body, or in a function made there,
    // asks each with object entered since the name's own declaration,
    // innermost first, before it is taken as a variable.
    int withDepth_ = 0;   // with statements open here, counting those around the function being compiled
    /// [] -> [base]: the innermost with object that has `name`, undefined when
    /// none does. False, and nothing emitted, where no with object can.
    bool emitWithBase(const std::string& name);
    struct WithReference {
        const CompilerState::WithScope* with;
        bool own;   // a local of the function being compiled
    };
    /// The with and scope objects to ask for `name` here, innermost first
    std::vector<WithReference> withScopesOf(const std::string& name) const;
    /// [base] -> [base, value]: the property of the base, or the variable
    void emitWithValue(const std::string& name);
    /// [base, value] -> [value]: stored to the base's property, or to the variable
    void emitWithStore(const std::string& name, bool wasRead);
    /// [value] -> [value], or [] past the jump it returns when a with object
    /// took the value (SIZE_MAX, and nothing emitted, where none can): the
    /// caller's own store follows, then the jump is patched
    size_t emitWithLateStore(const std::string& name);

    // A derived constructor's `this` (CompilerState::derivedConstructor).
    // The constructor whose `this` the code being compiled sees, or null
    CompilerState* derivedConstructorInScope() const;
    /// Before a use of `this`: a ReferenceError unless super() has returned
    void emitThisCheck();
    bool suppressThisCheck_ = false;   // while super(...) itself takes the object being built

    // The parameters a default value may not read yet: its own and those
    // after it (ECMA-262 10.2.11: parameters are initialized left to right)
    const std::vector<Frontend::FunctionParam>* uninitializedParams_ = nullptr;
    size_t firstUninitializedParam_ = 0;
    CompilerState* uninitializedParamsOf_ = nullptr;
    void compileArrayExpression(const Frontend::ArrayExpr* expr);
    void compileObjectExpression(const Frontend::ObjectExpr* expr);
    void compileBinaryExpression(const Frontend::BinaryExpr* expr);
    void compileUnaryExpression(const Frontend::UnaryExpr* expr);
    void compileUpdateExpression(const Frontend::UpdateExpr* expr);
    void compileLogicalExpression(const Frontend::LogicalExpr* expr);
    void compileConditionalExpression(const Frontend::ConditionalExpr* expr);
    void compileAssignmentExpression(const Frontend::AssignmentExpr* expr);
    void compileMemberExpression(const Frontend::MemberExpr* expr);
    void compileCallExpression(const Frontend::CallExpr* expr);
    void atCall(const Frontend::Expression* callee);
    void compileChainExpression(const Frontend::Expression* expr, bool continuation);
    void compileNewExpression(const Frontend::NewExpr* expr);
    void compileFunctionExpression(const Frontend::FunctionExpr* expr);
    // NamedEvaluation (ECMA-262 §8.4.5): an anonymous function or class
    // given straight to a binding, assignment or property takes its name
    // (`var f = function () {}` is named f)
    void compileNamedValue(const Frontend::Expression* value, const std::string& name);
    std::string takeInferredName() { std::string n = std::move(inferredName_); inferredName_.clear(); return n; }
    std::string inferredName_;
    void compileArrowFunction(const Frontend::ArrowFunctionExpr* expr);
    void compileThisExpression(const Frontend::ThisExpr* expr);
    void compileAwaitExpression(const Frontend::AwaitExpr* expr);
    void compileYieldExpression(const Frontend::YieldExpr* expr);
    void emitReturnOfTop();   // `return` of the value on top of the stack
    void emitFreshBindings(size_t firstLocal);
    void compileSpreadElement(const Frontend::SpreadExpr* expr);
    void compileRestElement(const Frontend::RestElem* expr);

    // Functions. Every function form (declaration, expression, arrow, class
    // member) is compiled here: slot 0 holds the receiver, parameters follow
    // from slot 1, then `arguments` (non-arrow functions), then hoisted vars.
    // Emits OP_CLOSURE in the enclosing function, leaving the closure on the
    // stack.
    struct FunctionSource {
        std::string name;
        // Its text in the script, for Function.prototype.toString
        const Frontend::SourceText* text = nullptr;
        const std::vector<Frontend::FunctionParam>* params = nullptr;
        const Frontend::BlockStmt* body = nullptr;            // Statement body
        const Frontend::Expression* expressionBody = nullptr; // Concise arrow body
        bool isArrow = false;
        bool isMethod = false;
        // Named function expression: its name is bound inside it
        bool bindsOwnName = false;
        // Constructor a derived class did not declare: calls the parent
        // constructor with its own arguments
        bool implicitSuperCall = false;
        // Base class constructor of a class with instance fields: runs the
        // field initializer before the body
        bool initializesFields = false;
        // The body refers to super: the running function is kept in a hidden
        // local, " method", which arrows inside reach as an upvalue
        bool usesSuper = false;
        // Field initializer: the body defines fieldClass's instance (or,
        // with staticFields, static) fields on `this`
        const Frontend::ClassDecl* fieldClass = nullptr;
        bool staticFields = false;
        // The scope of a named class expression: binds the class's name to
        // the class, which the body returns
        const Frontend::ClassDecl* namedClass = nullptr;
        // An ES module's top-level statements (compileModule)
        const std::vector<Frontend::StmtPtr>* moduleBody = nullptr;
        // How its body can be compiled on its first call instead (not
        // with any of the class, field or module bodies above)
        bool lazyKindSet = false;
        bool runsSoon = false;   // in parentheses or called where it is written
        LazyFunction::Kind lazyKind = LazyFunction::Kind::Expression;
        bool arrowUsesSuper = false;
        bool skipped = false;   // a placeholder: compiled from its record (lazyChildren_)
        // The constructor a derived class declares (CompilerState::derivedConstructor)
        bool derivedConstructor = false;
        // Its own text, where `text` is that of its class
        const Frontend::SourceText* ownText = nullptr;
    };
    static FunctionSource sourceOf(const Frontend::ASTNode* node, LazyFunction::Kind kind, const std::string& name);
    bool canCompileAgain(const FunctionSource& source) const;
    bool defersBody(const FunctionSource& source) const;

    // The lazy function the next compileFunction compiles (compileLazy), and
    // the deferred functions inside it, by source offset
    const LazyFunction* lazyRoot_ = nullptr;
    const std::unordered_map<uint32_t, std::shared_ptr<const LazyFunction>>* lazyChildren_ = nullptr;
    void compileSkippedFunction(const std::shared_ptr<const LazyFunction>& lazy, Runtime::Function* fn);
    // Parses and compiles a lazy function into a new function like `like`
    static Runtime::Function* compileLazyFrom(const LazyFunction& lazy, const Runtime::Function& like);
    friend void compileLazyBody(Runtime::Function* fn);
    void compileFunction(const FunctionSource& source, Runtime::Function* fn);
    void compileFinalizerOutside(const Frontend::BlockStmt* block, size_t visibleLocals);
    // ES modules: the module function's state while its body compiles, and
    // each imported name's namespace local (a hidden local of the module
    // function) and export name ("*" for the namespace itself). Re-exports
    // add hidden names of the same kind for their getters.
    struct ModuleImport { std::string nsLocal; std::string imported; };
    CompilerState* moduleState_ = nullptr;
    std::unordered_map<std::string, ModuleImport> moduleImports_;
    void compileModuleBody(const std::vector<Frontend::StmtPtr>& body);
    /// Loads a module import binding's current value; false if `name` is none
    bool emitModuleImport(const std::string& name);
    /// Loads a hidden local of the module function (or undefined outside one)
    void emitHiddenLoad(const std::string& name);
    int classDepth_ = 0;  // > 0 while compiling a class: its code is strict
    bool evalCode_ = false;  // setEvalCode()
    // compileDirectEval: the state standing for the code around the call, and
    // what the eval code captured of it
    CompilerState* evalCaller_ = nullptr;
    const DirectEvalScope* directEval_ = nullptr;
    std::vector<Upvalue> evalUpvalues_;
    /// [callee, args...] -> [result]: OP_DIRECT_EVAL with the description of
    /// the variables in scope here. kEvalArray: the arguments are one array
    static constexpr size_t kEvalArray = 255;
    void emitDirectEval(const Frontend::DirectEvalSite& site, size_t argCount);
    /// Direct eval's code only. [value] -> []: stored in the var `name` of
    /// the function around the call
    void emitEvalVarStore(const std::string& name);
    void declareEvalVar(const std::string& name);
    // Leaves the constructor. `slot` is the local the class's name is bound
    // to afterwards, if any
    void compileClass(const Frontend::ClassDecl* decl, int slot = -1);
    // Computed field names are evaluated once, with the class (ECMA-262
    // 15.7.14): hidden locals around the class hold them for its initializers
    std::unordered_map<const Frontend::ClassDecl::FieldDef*, std::string> fieldKeys_;
    size_t fieldKeyCount_ = 0;
    static bool hasComputedFields(const Frontend::ClassDecl* decl);
    void reserveFieldKeys(const Frontend::ClassDecl* decl);
    void emitCallTargetError(const Frontend::Expression* call);
    // The value of a property or field: an anonymous function takes its name
    void compileKeyedValue(const Frontend::Expression* key, bool computed, const Frontend::Expression* value);
    void compileClassExpression(const Frontend::ClassExpr* expr);
    void emitStaticFields(const Frontend::ClassDecl* decl);
    void compileMethod(const Frontend::FunctionExpr* fnExpr, const std::string& name);
    void compileFieldInitializer(const Frontend::ClassDecl* decl, bool isStatic);
    void emitPropertyKey(const Frontend::Expression* key, bool computed);

    // super: the running method, found through " method"
    void emitActiveMethod(const Frontend::Expression* at);
    void emitSuperCall(const Frontend::CallExpr* expr);
    void emitSuperReference(const Frontend::MemberExpr* expr);  // [this, base, key]
    void emitSuperProperty(const Frontend::MemberExpr* expr);   // [value]
    void emitFieldInitialization(bool inConstructorPrologue);
    void emitParameterPrologue(const std::vector<Frontend::FunctionParam>& params);

    // Statement lists hoist their function declarations: closures are
    // created and bound before the first statement runs.
    void compileStatementList(const std::vector<Frontend::StmtPtr>& statements);
    void hoistFunctionDeclarations(const std::vector<Frontend::StmtPtr>& statements);
    void collectVarNames(const Frontend::Statement* stmt, std::vector<std::string>& names);
    void collectPatternNames(const Frontend::Expression* pattern, std::vector<std::string>& names);
    // Annex B.3.3: finds the function declarations in blocks, `if` branches
    // and switch clauses that `var name` could replace without an early
    // error. `blocked` holds the let/const/class/function names of the
    // scopes around the statement being looked at.
    void collectBlockFunctions(const Frontend::Statement* stmt, std::vector<std::string>& blocked,
                               std::vector<const Frontend::FunctionDecl*>& found);
    void collectBlockFunctionsOf(const std::vector<const Frontend::Statement*>& statements, bool isBlock,
                                 std::vector<std::string>& blocked,
                                 std::vector<const Frontend::FunctionDecl*>& found);
    void emitBlockFunctionVar(const Frontend::FunctionDecl* decl);
    // `if (x) function f() {}` (Annex B.3.4): the declaration in a block of its own
    void compileBranch(const Frontend::Statement* stmt);

    // Bindings. The value to bind is on top of the stack.
    enum class BindingKind { Var, Let, Const, Assign };
    void emitBinding(const Frontend::Expression* target, BindingKind kind);
    void emitPattern(const Frontend::Expression* pattern, BindingKind kind);
    void emitPatternElements(const Frontend::Expression* pattern, BindingKind kind, int sourceSlot);
    void emitIteratorElement(const Frontend::Expression* element, BindingKind kind, int iteratorSlot, bool rest);
    void emitDefaultValue(const Frontend::Expression* defaultValue,
                          const Frontend::Expression* target = nullptr);
    void emitVarStore(const std::string& name);
    void emitPlainVarStore(const std::string& name);
    void emitLexicalBinding(const std::string& name, bool isConst);
    // Leaves the value on the stack. `wasRead`: the code just read the
    // variable (x += 1), which checked that it is initialized
    void emitStoreVariable(const std::string& name, bool wasRead = false);
    bool bindsToLocals(BindingKind kind) const;
    // A slot for a name whose declaration comes later; `uninitialized`: uses
    // of it until then throw (not a function's, which is hoisted)
    int reserveLexicalSlot(const std::string& name, bool uninitialized = true);
    bool isReserved(const std::string& name) const;

    // Destructuring assignment: [a, b] = ... and ({a} = ...) parse as array and
    // object literals and are bound as patterns.
    bool isAssignmentPattern(const Frontend::Expression* expr) const;

    // Control flow
    JumpContext& pushJumpContext(bool isLoop, bool takesPlainBreak);
    void popJumpContext();
    void patchContinueJumps();
    void emitFinallyBlocks(size_t targetTryDepth);
    void emitExitScopes(int targetDepth, size_t targetTryDepth);
    JumpContext* findJumpContext(const std::string& label, bool forContinue);
    void compileLoopBody(const Frontend::ASTNode* left, const Frontend::Statement* body);
    void compileLoopSource(const Frontend::ASTNode* left, const Frontend::Expression* right);
    void emitArgumentArray(const std::vector<Frontend::ExprPtr>& args);

    // Helpers
    void emit(uint8_t byte);
    void emit(Opcode op);
    void emitShort(uint16_t value);
    size_t emitJump(Opcode op);
    void patchJump(size_t offset);
    void emitLoop(size_t loopStart);
    void emitArgCount(size_t count);
    void emitLocal(Opcode op, int slot);   // Local and upvalue opcodes: 16-bit slot
    void emitClosureOperands(Runtime::Function* fn, const std::vector<Upvalue>& upvalues);
    void emitIndexed(Opcode op, size_t index);
    void emitNameOperand(Opcode op, const std::string& name);
    size_t nameConstant(const std::string& name);
    // One String per distinct constant text in this compile, shared by all
    // its chunks: a bundle repeats the same names in thousands of functions
    Runtime::String* internedString(const std::string& text);
    std::unordered_map<std::string, Runtime::String*> internedStrings_;

    size_t makeConstant(Runtime::Value value);
    void emitConstant(Runtime::Value value);

    // Scope management
    void beginScope();
    void endScope();
    int resolveLocal(const std::string& name);
    int resolveUpvalue(const std::string& name);
    int resolveUpvalueIn(CompilerState* state, const std::string& name);
    int addUpvalue(CompilerState* state, uint16_t index, bool isLocal, const std::string& name, bool checked,
                   uint8_t immutable);
    void addLocal(const std::string& name, bool isConst = false);
    int addTemporary(const char* name);
    void declareVariable(const std::string& name, bool isConst = false);

    // Error handling
    void error(const std::string& message);
    void error(const Frontend::ASTNode* node, const std::string& message);

    // Current state
    BytecodeChunk* currentChunk();

    CompilerState* current_ = nullptr;
    std::vector<std::string> errors_;
    bool sharable_ = true;
    uint32_t currentLine_ = 0;
    // The optional chain being compiled: its ?. links' nil jumps and how
    // many values each leaves on the stack (null outside a chain)
    std::vector<std::pair<size_t, int>>* chainNilJumps_ = nullptr;
    bool chainContinuation_ = false;
    uint32_t lineOffset_ = 0;                        // firstLine - 1
    std::shared_ptr<const std::string> sourceName_;
    bool mutedErrors_ = false;

    uint32_t currentColumn_ = 0;   // of the statement or expression being compiled (errors)
    uint32_t recordedLine() const { return currentLine_ ? currentLine_ + lineOffset_ : 0; }
    void stampSource(BytecodeChunk& chunk) const {
        if (sourceName_) chunk.setSourceName(sourceName_);
        chunk.setMutedErrors(mutedErrors_);
    }
};

} // namespace Zepra::Bytecode
