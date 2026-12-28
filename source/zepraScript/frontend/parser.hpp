#pragma once

/**
 * @file parser.hpp
 * @brief JavaScript recursive descent parser
 */

#include "lexer.hpp"
#include "ast.hpp"
#include <memory>
#include <vector>
#include <stdexcept>
#include <string>
#include <functional>
#include <unordered_set>
#include <unordered_map>

namespace Zepra::Frontend {

/**
 * @brief JavaScript parser
 * 
 * Parses JavaScript source code into an AST using
 * recursive descent parsing.
 */
/// Thrown when a construct cannot be parsed; parseProgram catches it,
/// records the error and resynchronises at the next statement.
class ParseError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class Parser {
public:
    /// What the source is. A module is strict, may import, export and await,
    /// and has no HTML-like comments; a console line is a script whose top
    /// level may await; eval code is a script that may stand in a function,
    /// so whether it may read new.target is not known here
    enum class Goal : uint8_t { Script, Module, Console, Eval };

    /**
     * @brief Create a parser for the given source
     */
    explicit Parser(const SourceCode* source, Goal goal = Goal::Script);
    
    /**
     * @brief Before parseProgram() of a direct eval's code: what the code
     * around the call allows, and whether that is strict
     */
    void enterDirectEval(const DirectEvalSite& site, bool strict);

    /**
     * @brief Parse a complete program
     */
    std::unique_ptr<Program> parseProgram();
    
    /**
     * @brief Parse a single expression
     */
    ExprPtr parseExpression();

    /// The kinds of function a lazy compile parses again
    enum class FunctionKind : uint8_t { Declaration, Expression, Arrow, Method };
    /**
     * @brief One function of a script parsed before, for its lazy compile:
     * from its SourceText::reparseAt, in code that is strict when `strict`.
     * isAsync and isGenerator are a method's (the others read their own).
     * Null when it fails to parse, which its first parse rules out.
     */
    /// A function inside it that the lazy compile knows already, by the
    /// offset of its SourceText::reparseAt: the parser jumps to its end and
    /// leaves a placeholder (FunctionDecl::skipped)
    struct SkippableFunction {
        SourceLocation end;      // SourceText::endAt
        uint32_t arity = 0;      // its length, for the placeholder parameters
        bool isAsync = false;    // an arrow's (the others read their own)
        bool usesSuper = false;  // an arrow's or a method's
        bool arrowNewTarget = false;  // an arrow's (SourceText::arrowNewTarget)
    };
    using SkippableFunctions = std::unordered_map<uint32_t, SkippableFunction>;
    ASTNodePtr parseFunctionAt(FunctionKind kind, const SourceLocation& at, bool strict,
                               bool isAsync, bool isGenerator, const SkippableFunctions* skippable = nullptr);
    
    /**
     * @brief Get all parse errors
     */
    const std::vector<std::string>& errors() const { return errors_; }
    
    /**
     * @brief Check if any errors occurred
     */
    bool hasErrors() const { return !errors_.empty(); }
    
private:
    // Token handling
    Token& current();
    const Token& peek();
    Token advance();
    bool check(TokenType type);
    bool match(TokenType type);
    bool match(std::initializer_list<TokenType> types);
    Token consume(TokenType type, const std::string& message);
    // The end of a statement: a `;`, or where automatic semicolon insertion
    // puts one (before a `}`, at the end of the input, after a new line)
    void consumeSemicolon();
    bool isAtEnd();
    
    // Synchronization for error recovery
    void synchronize();
    void requireProgress(uint32_t startOffset);  // Throws ParseError if no token was consumed
    
    // Error handling
    void error(const std::string& message);
    void error(const Token& token, const std::string& message);
    
    // Statement parsing
    // These note where the statement starts; ...Here parses it
    // Where a Statement stands, for the declarations it may be instead: a
    // sloppy function in an `if` or after a label in a statement list
    enum class Position : uint8_t { List, Body, IfBody, Labelled, LabelledInBody };
    StmtPtr parseStatement(Position position = Position::List);
    StmtPtr parseStatementHere(Position position);
    StmtPtr parseDeclaration();
    StmtPtr parseDeclarationHere();
    StmtPtr parseVariableDeclaration();
    StmtPtr parseFunctionDeclaration(bool isAsync, bool isGenerator, SourceLocation start);
    StmtPtr parseClassDeclaration();
    std::unique_ptr<ClassDecl> parseClass(bool requireName);
    StmtPtr parseBlockStatement();
    StmtPtr parseIfStatement();
    StmtPtr parseWhileStatement();
    StmtPtr parseDoWhileStatement();
    StmtPtr parseWithStatement();
    StmtPtr parseForStatement();
    StmtPtr parseSwitchStatement();
    StmtPtr parseTryStatement();
    StmtPtr parseThrowStatement();
    StmtPtr parseReturnStatement();
    StmtPtr parseBreakStatement();
    StmtPtr parseContinueStatement();
    StmtPtr parseExpressionStatement();
    StmtPtr parseImportDeclaration();
    std::string parseModuleExportName();
    std::string parseModuleSource();
    StmtPtr parseExportDeclaration();
    
    // Expression parsing (precedence climbing)
    ExprPtr parseAssignmentExpression();
    ExprPtr parseAssignmentElement();
    ExprPtr parseYieldExpression();
    ExprPtr parseConditionalExpression();
    ExprPtr parseLogicalOrExpression();
    ExprPtr parseLogicalAndExpression();
    ExprPtr parseBitwiseOrExpression();
    ExprPtr parseBitwiseXorExpression();
    ExprPtr parseBitwiseAndExpression();
    ExprPtr parseEqualityExpression();
    ExprPtr parseRelationalExpression();
    ExprPtr parseShiftExpression();
    ExprPtr parseAdditiveExpression();
    ExprPtr parseMultiplicativeExpression();
    ExprPtr parseExponentiationExpression();
    ExprPtr parseUnaryExpression();
    ExprPtr parseUnaryHere();
    ExprPtr parseUpdateExpression();
    ExprPtr parseLeftHandSideExpression();
    ExprPtr parseCallExpression(ExprPtr callee);
    ExprPtr parseMemberExpression();
    ExprPtr parseNewExpression();
    ExprPtr parsePrimaryExpression();
    
    // Literal/specific parsing
    ExprPtr parseArrayLiteral();
    ExprPtr parseObjectLiteral();
    ExprPtr parseFunctionExpression(bool isAsync, SourceLocation start);
    ExprPtr tryParseArrowFunction();
    void markRunsSoon(Expression* expr);
    // Lazy compiles: the functions to jump over (parseFunctionAt)
    const SkippableFunctions* skippable_ = nullptr;
    const SkippableFunction* skippableAt(uint32_t offset) const;
    void skipFunctionBody(const SkippableFunction& skip, bool endsOperand);
    static std::vector<FunctionParam> placeholderParams(uint32_t arity);
    ExprPtr parseClassExpression();
    ExprPtr parseTemplateLiteral();
    void parseTemplateParts(std::vector<std::string>& cooked, std::vector<ExprPtr>& expressions, bool tagged);

    // Property keys and methods shared by object literals and class bodies
    ExprPtr parsePropertyKey(bool& computed);
    bool startsPropertyKey(TokenType type) const;
    std::unique_ptr<FunctionExpr> parseMethod(bool isAsync, bool isGenerator, uint32_t start,
                                              bool allowSuperCall = false);
    // `(params) { body }`. `name`, when given, is the function's own, which a
    // "use strict" in the body has a say about
    std::unique_ptr<BlockStmt> parseParametersAndBody(std::vector<FunctionParam>& params,
                                                      bool uniqueNamesRequired, const Token* name);
    std::unique_ptr<BlockStmt> parseFunctionBody(const std::vector<FunctionParam>* params = nullptr,
                                                 bool* hadUseStrict = nullptr);
    // Whether `async` here begins a function: `async` + newline does not
    bool asyncFunctionAhead();

    // Early errors: the grammar's static rules, which the parser reports
    // itself so that every caller gets them (the SyntaxChecker is optional
    // and the repl, modules and workers never run it)
    void earlyError(const Token& token, const std::string& message);
    void earlyError(const SourceLocation& loc, const std::string& message);
    static bool isStrictReservedWord(const std::string& name);
    // Whether the token may be a name here: an identifier, or a word that is
    // a keyword elsewhere only (`of`, `get`, `await` outside async code)
    bool isNameToken(TokenType type) const;
    bool awaitReserved() const { return context_.async || context_.staticBlock || goal_ == Goal::Module; }
    bool yieldReserved() const { return context_.generator || strict_; }
    Token bindingIdentifier(const char* message);       // reads and checks a name being declared
    void checkReservedWord(const Token& token);         // what no name may be here, escaped or not
    void checkStrictBindingName(const std::string& name, const SourceLocation& where);
    void checkBindingName(const Token& token);          // a name being declared
    void checkAccessorParameters(const std::vector<FunctionParam>& params, bool isGetter,
                                 bool isSetter, const SourceLocation& where);
    void checkLegacyOctal(const Token& token);
    void checkIdentifierReference(const Token& token);  // a name being read
    // `f() = x`: in sloppy code an error only when it runs (Annex B, web compatibility)
    bool isCallTarget(const Expression* target) const;
    void checkAssignmentTarget(const Expression* target, const char* operation, bool allowPattern = false);
    void checkPatternElement(const Expression* element, const char* operation);
    void collectBoundNames(const Expression* pattern,
                           std::vector<std::pair<std::string, SourceLocation>>& out) const;
    // uniqueNamesRequired: methods and arrows reject a duplicate parameter
    // name even in sloppy code
    void checkFunctionParameters(const std::vector<FunctionParam>& params, bool hadUseStrict,
                                 bool uniqueNamesRequired = false);
    // The leading string-literal statements of a script or function body;
    // sets strict_ when one of them is "use strict". Returns true if it was.
    bool parseDirectivePrologue(std::vector<StmtPtr>& out);

    // Declared names, so that a redeclaration is refused before anything
    // runs. One scope per part of the grammar that declares its own names:
    // the script, a function body, a block, a switch's case block, a for
    // statement's head and a catch clause.
    struct DeclScope {
        bool functionTop = false;   // `var` declarations reach no further
        bool programTop = false;    // the script's or module's own
        bool isCatch = false;
        bool simpleCatch = false;   // `catch (e)`: Annex B lets `var e` through
        std::vector<std::string> lexical;    // let, const, class, block function
        std::vector<std::string> functions;  // those of them that are functions
        std::vector<std::string> vars;       // var, and a function at the top
        std::vector<std::string> params;     // of the function whose body this is
    };
    enum class DeclKind { Var, Lexical, BlockFunction };
    void declareName(const std::string& name, const SourceLocation& where, DeclKind kind);
    void declareBoundNames(const Expression* pattern, DeclKind kind);
    void checkNotLet(const Expression* pattern);
    bool atFunctionTop() const { return scopes_.empty() || scopes_.back().functionTop; }
    bool atProgramTop() const { return !scopes_.empty() && scopes_.back().programTop; }
    struct ScopeGuard {
        Parser& parser;
        ScopeGuard(Parser& p, bool functionTop = false);
        ~ScopeGuard() { parser.scopes_.pop_back(); }
    };
    std::vector<DeclScope> scopes_;
    void parseStatementList(std::vector<StmtPtr>& out, TokenType terminator);
    bool letStartsDeclaration();

    // Destructuring patterns
    ExprPtr parseBindingPattern();
    ExprPtr parseObjectPattern();
    ExprPtr parseArrayPattern();

    
    // Helpers
    std::vector<FunctionParam> parseParameters();
    std::vector<ExprPtr> parseArguments();
    
    Lexer lexer_;
    Token currentToken_;
    Token previousToken_;
    std::vector<std::string> errors_;
    static constexpr size_t kMaxErrors = 100;  // stop parsing hopeless input

    // Nested expressions and statements parse recursively; past this depth the
    // input is a SyntaxError instead of a stack overflow that kills the browser
    // (`x = [[[[...` or `((((...` a hundred thousand levels deep did)
public:
    static constexpr int kMaxNestingDepth = 400;

    // a+b+c+... and a.b.c... are parsed by a loop, but give a tree as deep as
    // the chain is long, and the compiler and the tree's destructors recurse
    // through it. Far more than real code has, and less than the stack holds
    static constexpr uint32_t kMaxChainDepth = 10000;
    struct ChainGuard {
        Parser& parser;
        ExprPtr& expr;    // the chain so far; its own depth counts, for (a+b)+c
        uint32_t depth;
        ChainGuard(Parser& p, ExprPtr& e);
        void next();
        void finish();
    };
private:
    int nestingDepth_ = 0;
    struct NestingGuard {
        Parser& parser;
        explicit NestingGuard(Parser& p);
        ~NestingGuard() { --parser.nestingDepth_; }
    };
    // Functions and classes inside each other: their own count, as each level
    // may hold deep expressions
    static constexpr int kMaxBodyDepth = 1000;
    int bodyDepth_ = 0;
    struct BodyNestingGuard {
        Parser& parser;
        explicit BodyNestingGuard(Parser& p);
        ~BodyNestingGuard() { --parser.bodyDepth_; }
    };
    
    // Parser state
    bool inLoop_ = false;
    bool inSwitch_ = false;
    // Strict mode: a "use strict" directive, a class body or a module turns
    // it on, and a nested function inherits it. Several of the grammar's
    // early errors only apply in strict code.
    bool strict_ = false;
    Goal goal_ = Goal::Script;
    // What the function (or field initializer, or static block) around the
    // code being read lets it hold. An arrow function takes most of it over.
    struct CodeContext {
        bool async = false;          // `await` is an operator
        bool generator = false;      // `yield` is an operator
        bool parameters = false;     // but not in a parameter list
        bool staticBlock = false;    // `await` is no name in one, nor an operator
        bool noArguments = false;    // in field initializers and static blocks
        bool newTarget = false;
        bool arrow = false;          // in an arrow function, whose new.target is that of the code around it
        bool superCall = false;      // the constructor of a class with a heritage
        bool returns = false;
        static CodeContext function(bool async, bool generator) {
            CodeContext context;
            context.async = async;
            context.generator = generator;
            context.newTarget = context.returns = true;
            return context;
        }
    };
    CodeContext context_;
    struct ContextGuard {
        Parser& parser;
        CodeContext context;
        bool* superFlag;
        bool callsEval, holdsEval, arrowNewTarget;
        explicit ContextGuard(Parser& p) : parser(p), context(p.context_), superFlag(p.superFlag_),
                                           callsEval(p.callsEval_), holdsEval(p.holdsEval_), arrowNewTarget(p.arrowNewTarget_) {
            parser.callsEval_ = parser.holdsEval_ = parser.arrowNewTarget_ = false;
        }
        ~ContextGuard() {
            parser.arrowNewTarget_ = arrowNewTarget || (parser.context_.arrow && parser.arrowNewTarget_);
            parser.context_ = context;
            parser.superFlag_ = superFlag;
            parser.callsEval_ = callsEval;
            parser.holdsEval_ = parser.holdsEval_ || holdsEval;
        }
    };
    // SourceText::callsEval and holdsEval of the function being read
    bool callsEval_ = false;
    bool holdsEval_ = false;
    bool arrowNewTarget_ = false;
    // An error in what was read as an object literal that goes away when it
    // turns out to be a pattern: `{a = 1}`, two `__proto__`
    struct CoverError {
        SourceLocation where;
        const char* message = nullptr;
    };
    CoverError coverError_;
    // Labels of the enclosing labelled statements, innermost last.
    // `iteration` marks a label on a loop: the only kind `continue` may name.
    struct Label {
        std::string name;
        bool iteration;
    };
    std::vector<Label> labels_;
    bool hasLabel(const std::string& name, bool iterationOnly) const;
    bool noIn_ = false;  // Suppress 'in' as binary operator (for-loop init context)
    // Set inside a method, constructor or field initializer (arrows keep the
    // enclosing one): parsing `super` marks it. Null where super is a syntax error.
    bool* superFlag_ = nullptr;
    bool evalSuperSeen_ = false;   // what it points to at the top of a direct eval's code
    // Token offsets where an arrow function was tried and ruled out
    std::unordered_set<uint32_t> notArrowAt_;

    // Class private names (#x). Each class body gets a scope with a unique id;
    // `#x` declared in it becomes the reserved property key
    // "@@private:<id>:x" (hidden from enumeration, unreachable from source
    // text). References are patched when the class body ends, so methods can
    // use names declared later and nested classes can use outer names.
    struct PrivateScope {
        uint32_t id;
        // A getter and a setter of one name may stand together
        enum Kind : uint8_t { Getter, Setter, StaticGetter, StaticSetter, Whole };
        std::unordered_map<std::string, Kind> declared;
        std::vector<std::pair<std::string, IdentifierExpr*>> identRefs;
        std::vector<std::pair<std::string, LiteralExpr*>> literalRefs;
        std::vector<DirectEvalSite*> evalSites;   // direct evals in the class body, which see its names
    };
    // The names a direct eval's code sees from the classes around the call
    std::unordered_map<std::string, std::string> outerPrivateNames_;
    void rejectPrivateName(const std::string& name);
    std::vector<PrivateScope> privateScopes_;
    static std::string privateKey(uint32_t scopeId, const std::string& name);
    ExprPtr privateNameDeclaration(const Token& token, PrivateScope::Kind kind);
    ExprPtr privateNameReference(const Token& token);  // obj.#x
    ExprPtr privateNameInOperand(const Token& token);  // #x in obj
    void resolvePrivateScope();
    // The script's text, shared by its functions for toString; and the
    // text from `start` to the end of the last token read
    std::shared_ptr<const std::string> scriptText_;
    // text from `start` to the end of the last token read; `reparseAt` is
    // where a lazy compile starts parsing the function again
    SourceText textFrom(uint32_t start, const SourceLocation* reparseAt = nullptr) const {
        SourceText text{scriptText_, start, previousToken_.end.offset};
        if (reparseAt) {
            text.reparseAt = *reparseAt;
            text.endAt = previousToken_.end;
            text.reparsable = true;
            text.callsEval = callsEval_;
            text.holdsEval = holdsEval_;
            text.arrowNewTarget = arrowNewTarget_;
        }
        return text;
    }
    // True when a line terminator separates the previous and the current token
    bool newlineBeforeCurrent() const { return previousToken_.end.line < currentToken_.start.line; }

    // Labeled statement: `label: statement`
    StmtPtr parseLabeledStatement(const std::string& label, Position position);
    
#ifndef NDEBUG
    // Debug: Infinite loop detection
    size_t lastTokenOffset_ = 0;
    int noProgressCount_ = 0;
    void assertProgress();
#endif
};

/**
 * @brief Parse JavaScript source code
 * @param source The source code
 * @return Program AST or nullptr if parsing failed
 */
std::unique_ptr<Program> parse(const SourceCode* source);

/**
 * @brief Parse JavaScript source code from string
 * @param code The JavaScript code
 * @param filename Optional filename for error messages
 * @return Program AST or nullptr if parsing failed
 */
std::unique_ptr<Program> parse(std::string_view code, 
                               std::string_view filename = "<eval>",
                               Parser::Goal goal = Parser::Goal::Script);

} // namespace Zepra::Frontend
