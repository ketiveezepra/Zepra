// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file parser.cpp
 * @brief JavaScript recursive descent parser implementation
 */

#include "frontend/parser.hpp"
#include "frontend/regexp_syntax.hpp"
#include <algorithm>
#include <unordered_set>
#include "frontend/ast.hpp"
#include "utils/native_stack.hpp"
#include <stdexcept>
#include <atomic>

namespace Zepra::Frontend {

Parser::Parser(const SourceCode* source, Goal goal)
    : lexer_(source, goal != Goal::Module), goal_(goal),
      scriptText_(source ? source->shared() : std::make_shared<const std::string>()) {
    strict_ = goal == Goal::Module;
    context_.async = goal == Goal::Module || goal == Goal::Console;
    currentToken_ = lexer_.nextToken();
}

void Parser::enterDirectEval(const DirectEvalSite& site, bool strict) {
    strict_ = strict;
    context_.newTarget = site.newTarget;
    context_.superCall = site.superCall;
    context_.noArguments = site.noArguments;
    superFlag_ = site.superProperty ? &evalSuperSeen_ : nullptr;
    outerPrivateNames_ = site.privateNames;
}

const Parser::SkippableFunction* Parser::skippableAt(uint32_t offset) const {
    if (!skippable_) return nullptr;
    auto it = skippable_->find(offset);
    return it == skippable_->end() ? nullptr : &it->second;
}

// Goes on after the function whose body the lazy compile knows: the token
// read last is its closing one
void Parser::skipFunctionBody(const SkippableFunction& skip, bool endsOperand) {
    lexer_.resetTo(skip.end, endsOperand);
    previousToken_ = Token{};
    previousToken_.type = TokenType::RightBrace;
    previousToken_.start = skip.end;
    previousToken_.end = skip.end;
    currentToken_ = lexer_.nextToken();
}

std::vector<FunctionParam> Parser::placeholderParams(uint32_t arity) {
    std::vector<FunctionParam> params(arity);
    for (auto& param : params) param.pattern = std::make_unique<IdentifierExpr>(" skipped");
    return params;
}

ASTNodePtr Parser::parseFunctionAt(FunctionKind kind, const SourceLocation& at, bool strict,
                                   bool isAsync, bool isGenerator, const SkippableFunctions* skippable) {
    skippable_ = skippable;
    lexer_.resetTo(at);
    previousToken_ = Token{};
    currentToken_ = lexer_.nextToken();
    strict_ = strict;
    // The first parse checked what the enclosing code allows: `return`,
    // new.target, and `super` in an arrow inside a method
    context_ = CodeContext::function(false, false);
    context_.superCall = true;
    bool superSeen = false;
    superFlag_ = &superSeen;
    ASTNodePtr node;
    try {
        switch (kind) {
            case FunctionKind::Declaration: {
                const SourceLocation start = currentToken_.start;
                const bool async = match(TokenType::Async);
                consume(TokenType::Function, "Expected 'function'");
                const bool generator = match(TokenType::Star);
                node = parseFunctionDeclaration(async, generator, start);
                break;
            }
            case FunctionKind::Expression: {
                const SourceLocation start = currentToken_.start;
                const bool async = match(TokenType::Async);
                consume(TokenType::Function, "Expected 'function'");
                node = parseFunctionExpression(async, start);
                break;
            }
            case FunctionKind::Arrow:
                node = tryParseArrowFunction();
                break;
            case FunctionKind::Method:
                node = parseMethod(isAsync, isGenerator, at.offset, /*allowSuperCall=*/true);
                break;
        }
    } catch (const ParseError&) {
        node = nullptr;
    }
    if (hasErrors()) node = nullptr;
    return node;
}

std::unique_ptr<Program> Parser::parseProgram() {
    std::vector<StmtPtr> body;
    ScopeGuard programScope(*this, /*functionTop=*/true);
    scopes_.back().programTop = true;

    // A script's own "use strict", before anything else is parsed
    try {
        parseDirectivePrologue(body);
    } catch (...) {
        coverError_ = {};
        synchronize();
    }

    while (!isAtEnd() && errors_.size() < kMaxErrors) {
        const uint32_t startOffset = currentToken_.start.offset;
        const TokenType startType = currentToken_.type;
        try {
            auto stmt = parseDeclaration();
            if (stmt) {
                body.push_back(std::move(stmt));
            }
        } catch (...) {
            coverError_ = {};
            synchronize();
        }
        // Every iteration must consume input. A statement parser can return
        // without consuming (e.g. on a lexer error token such as an
        // unterminated string), which would otherwise loop forever.
        if (!isAtEnd() && currentToken_.start.offset == startOffset &&
            currentToken_.type == startType) {
            error(startType == TokenType::Error ? currentToken_.value : "Unexpected token");
            advance();
        }
    }
    
    return std::make_unique<Program>(std::move(body));
}

Parser::BodyNestingGuard::BodyNestingGuard(Parser& p) : parser(p) {
    if (parser.bodyDepth_ >= kMaxBodyDepth || Utils::nativeStackLow()) {
        parser.error("Maximum nesting depth exceeded");
        throw ParseError("Maximum nesting depth exceeded");
    }
    ++parser.bodyDepth_;
}

Parser::NestingGuard::NestingGuard(Parser& p) : parser(p) {
    if (++parser.nestingDepth_ > kMaxNestingDepth) {
        --parser.nestingDepth_;
        parser.error("Maximum nesting depth exceeded");
        throw ParseError("Maximum nesting depth exceeded");
    }
}

Parser::ChainGuard::ChainGuard(Parser& p, ExprPtr& e) : parser(p), expr(e), depth(e ? e->chainDepth : 0) {}

// Called for every pass of the loop, the last one (which adds nothing) included
void Parser::ChainGuard::next() {
    if (depth++ > kMaxChainDepth) {
        parser.error("Expression too long");
        throw ParseError("Expression too long");
    }
}

void Parser::ChainGuard::finish() {
    if (expr) expr->chainDepth = depth;
}

// Token handling
Token& Parser::current() { return currentToken_; }

const Token& Parser::peek() { 
    return lexer_.peek(); 
}

Token Parser::advance() {
    if (isAtEnd()) {
        previousToken_ = currentToken_;
    } else {
        previousToken_ = std::move(currentToken_);
        currentToken_ = lexer_.nextToken();
    }
    return previousToken_;
}

bool Parser::check(TokenType type) {
    return currentToken_.type == type;
}

bool Parser::match(TokenType type) {
    if (!check(type)) return false;
    advance();
    return true;
}

bool Parser::match(std::initializer_list<TokenType> types) {
    for (TokenType type : types) {
        if (check(type)) {
            advance();
            return true;
        }
    }
    return false;
}

// `in` is a binary operator again inside brackets, braces, arguments,
// templates and nested statements ([+In] in the grammar), even within a
// for-statement head: for (f = function () { if (k in o) ... }; ;)
struct AllowIn {
    bool& noIn;
    bool saved;
    explicit AllowIn(bool& flag) : noIn(flag), saved(flag) { noIn = false; }
    ~AllowIn() { noIn = saved; }
};

// Words the lexer makes keywords that are ordinary identifiers outside
// their own constructs: var get, function async(), (of) => ...
static bool isContextualKeyword(TokenType type) {
    switch (type) {
        case TokenType::Get: case TokenType::Set: case TokenType::Of:
        case TokenType::Static: case TokenType::From: case TokenType::As:
        case TokenType::Async:
        // `let` is a keyword only where a declaration may begin; everywhere
        // else sloppy code may use it as a name (`var let = 1`, `let` on its
        // own as the body of a loop). Strict code is refused by
        // checkBindingName and checkIdentifierReference.
        case TokenType::Let:
            return true;
        default:
            return false;
    }
}

bool Parser::isNameToken(TokenType type) const {
    if (type == TokenType::Identifier || isContextualKeyword(type)) return true;
    return (type == TokenType::Await && !awaitReserved()) || (type == TokenType::Yield && !yieldReserved());
}

bool Parser::asyncFunctionAhead() {
    return check(TokenType::Async) && peek().type == TokenType::Function &&
           currentToken_.end.line == peek().start.line;
}

void Parser::consumeSemicolon() {
    if (match(TokenType::Semicolon)) return;
    if (check(TokenType::RightBrace) || isAtEnd() || newlineBeforeCurrent()) return;
    const std::string message = check(TokenType::Error) ? currentToken_.value
        : check(TokenType::Identifier) ? "Unexpected identifier '" + currentToken_.value + "'"
        : "Unexpected token: " + std::string(Token::typeName(currentToken_.type));
    error(message);
    throw ParseError(message);
}

Token Parser::consume(TokenType type, const std::string& message) {
    if (check(type)) return advance();
    if (type == TokenType::Identifier && isNameToken(currentToken_.type)) {
        Token name = advance();
        name.type = TokenType::Identifier;
        return name;
    }
    error(currentToken_, message);
    // Returning without advancing would leave every caller's loop on the
    // same token forever; abandon the statement instead.
    throw ParseError(message);
}

bool Parser::isAtEnd() {
    return currentToken_.type == TokenType::EndOfFile;
}

// Check if current token can be used as property name (identifier OR keyword)
static bool isPropertyName(TokenType type) {
    if (type == TokenType::Identifier) return true;
    // All these keywords are valid as property names after dot
    switch (type) {
        case TokenType::Var: case TokenType::Let: case TokenType::Const:
        case TokenType::Function: case TokenType::Return: case TokenType::If:
        case TokenType::Else: case TokenType::For: case TokenType::While:
        case TokenType::Do: case TokenType::Break: case TokenType::Continue:
        case TokenType::Switch: case TokenType::Case: case TokenType::Default:
        case TokenType::Try: case TokenType::Catch: case TokenType::Finally:
        case TokenType::Throw: case TokenType::New: case TokenType::Delete:
        case TokenType::Typeof: case TokenType::Instanceof: case TokenType::In:
        case TokenType::This: case TokenType::Class: case TokenType::Extends:
        case TokenType::Super: case TokenType::Static: case TokenType::Import:
        case TokenType::Export: case TokenType::From: case TokenType::As:
        case TokenType::Async: case TokenType::Await: case TokenType::Yield:
        case TokenType::Null: case TokenType::Undefined: case TokenType::True:
        case TokenType::False: case TokenType::Void: case TokenType::With:
        case TokenType::Debugger: case TokenType::Of: case TokenType::Get:
        case TokenType::Set:
            return true;
        default:
            return false;
    }
}

void Parser::synchronize() {
    advance();
    
    while (!isAtEnd()) {
        if (previousToken_.type == TokenType::Semicolon) return;
        
        switch (currentToken_.type) {
            case TokenType::Function:
            case TokenType::Var:
            case TokenType::Let:
            case TokenType::Const:
            case TokenType::Class:
            case TokenType::For:
            case TokenType::If:
            case TokenType::While:
            case TokenType::Return:
                return;
            default:
                break;
        }
        
        advance();
    }
}

void Parser::error(const std::string& message) {
    error(currentToken_, message);
}

void Parser::error(const Token& token, const std::string& message) {
    std::string err = std::to_string(token.start.line) + ":" +
                      std::to_string(token.start.column) + ": " + message;
    if (errors_.size() < kMaxErrors) errors_.push_back(err);
}

// =============================================================================
// Early errors
// =============================================================================

// An early error is recorded but does not stop the parse: the rest of the
// input is still read, so one bad construct does not hide the next, and the
// caller refuses the whole script because errors() is not empty.
void Parser::earlyError(const Token& token, const std::string& message) {
    error(token, message);
}

void Parser::earlyError(const SourceLocation& loc, const std::string& message) {
    std::string err = std::to_string(loc.line) + ":" + std::to_string(loc.column) + ": " + message;
    if (errors_.size() < kMaxErrors) errors_.push_back(err);
}

// Words that only strict code reserves. `let`, `static` and `yield` have
// their own token types, so they are checked where those are accepted.
bool Parser::isStrictReservedWord(const std::string& name) {
    return name == "implements" || name == "interface" || name == "package" ||
           name == "private" || name == "protected" || name == "public";
}

// A name in a binding position: a declaration, a parameter, a catch
// parameter, or a function or class name.
// A word that is reserved in every context, as against `let` or `async`,
// which are ordinary names in sloppy code.
static bool isAlwaysReservedWord(const std::string& name) {
    static const std::unordered_set<std::string> reserved = {
        "break", "case", "catch", "class", "const", "continue", "debugger",
        "default", "delete", "do", "else", "enum", "export", "extends",
        "false", "finally", "for", "function", "if", "import", "in",
        "instanceof", "new", "null", "return", "super", "switch", "this",
        "throw", "true", "try", "typeof", "var", "void", "while", "with",
    };
    return reserved.count(name) > 0;
}

// `v\u0061r` is the reserved word `var`, not a name: a reserved word may not
// be spelled with escapes where an identifier is wanted. After a dot or as a
// property key any IdentifierName will do, and those paths do not come here.
// `await` and `yield` are names or not by the code around them, so an escaped
// one is judged like a plain one.
void Parser::checkReservedWord(const Token& token) {
    const std::string& name = token.value;
    // Nearly every name ends here: an unescaped `await`, `let` or the like
    // has a token type of its own, and sloppy code reserves nothing more
    // but `enum`
    if (!token.hasEscapes &&
        (name.size() < 3 || (!strict_ && token.type == TokenType::Identifier && name[0] != 'e'))) {
        return;
    }
    if (token.hasEscapes && isAlwaysReservedWord(name)) {
        earlyError(token, "Keyword '" + name + "' must not contain escaped characters");
    } else if (name == "enum") {
        earlyError(token, "'enum' is a reserved word");
    } else if (name == "await") {
        if (awaitReserved()) earlyError(token, "'await' is a reserved word here");
    } else if (name == "yield") {
        if (yieldReserved()) {
            earlyError(token, strict_ ? "'yield' is a reserved word in strict mode"
                                      : "'yield' is a reserved word in a generator");
        }
    } else if (strict_ && (name == "let" || name == "static" || isStrictReservedWord(name))) {
        earlyError(token, "'" + name + "' is a reserved word in strict mode");
    }
}

void Parser::checkBindingName(const Token& token) {
    checkReservedWord(token);
    if (strict_ && (token.value == "eval" || token.value == "arguments")) {
        earlyError(token, "Cannot bind '" + token.value + "' in strict mode");
    }
}

// A name read in sloppy code that a "use strict" after it makes strict
void Parser::checkStrictBindingName(const std::string& name, const SourceLocation& where) {
    // Strict code may not bind these, however the name is spelled
    if (name == "eval" || name == "arguments") {
        earlyError(where, "Cannot bind '" + name + "' in strict mode");
    } else if (isStrictReservedWord(name) || name == "let" || name == "static" || name == "yield") {
        earlyError(where, "'" + name + "' is a reserved word in strict mode");
    }
}

Token Parser::bindingIdentifier(const char* message) {
    Token name = consume(TokenType::Identifier, message);
    checkBindingName(name);
    return name;
}

// A name being read or written. Strict code reserves more words than sloppy
// code, and a reserved word is not an identifier at all.
// Annex B's legacy octal literals and escapes: `010`, `08`, "\\101", "\\8".
// Sloppy code may hold them; strict code may not.
// A getter takes nothing and a setter takes one plain parameter, so
// `get x(a) {}`, `set x() {}` and `set x(...a) {}` are all errors.
void Parser::checkAccessorParameters(const std::vector<FunctionParam>& params, bool isGetter,
                                     bool isSetter, const SourceLocation& where) {
    if (isGetter && !params.empty()) {
        earlyError(where, "A getter takes no parameters");
    } else if (isSetter) {
        if (params.size() != 1) {
            earlyError(where, "A setter takes exactly one parameter");
        } else if (params[0].rest) {
            earlyError(where, "A setter's parameter cannot be a rest parameter");
        }
    }
}

void Parser::checkLegacyOctal(const Token& token) {
    if (!strict_ || !token.legacyOctal) return;
    if (token.type == TokenType::String) {
        earlyError(token.start, "Octal escape sequences are not allowed in strict mode");
        return;
    }
    // `08` and `09` are decimal, not octal: they are forbidden for their
    // leading zero, so say so
    const bool nonOctalDecimal = token.value.find_first_of("89") != std::string::npos;
    earlyError(token.start, nonOctalDecimal
                   ? "Decimals with leading zeros are not allowed in strict mode"
                   : "Octal literals are not allowed in strict mode");
}

void Parser::checkIdentifierReference(const Token& token) {
    checkReservedWord(token);
    if (context_.noArguments && token.value == "arguments") {
        earlyError(token, "'arguments' is not allowed in class field initializer or static initialization block");
    }
}

// `a?.b.c`: the whole of it is one optional chain, which `(a?.b).c` is not
static bool isOptionalChain(const Expression* expr) {
    while (expr) {
        if (expr->type() == NodeType::MemberExpression) {
            const auto* member = static_cast<const MemberExpr*>(expr);
            if (member->isOptional()) return true;
            expr = member->object();
        } else if (expr->type() == NodeType::CallExpression) {
            const auto* call = static_cast<const CallExpr*>(expr);
            if (call->isOptional()) return true;
            expr = call->callee();
        } else {
            return false;
        }
        if (expr && expr->parenthesized) return false;
    }
    return false;
}

static bool isObjectOrArrayLiteral(const Expression* expr) {
    return !expr->parenthesized &&
           (expr->type() == NodeType::ObjectExpression || expr->type() == NodeType::ArrayExpression);
}

bool Parser::isCallTarget(const Expression* target) const {
    return !strict_ && target && target->type() == NodeType::CallExpression && !isOptionalChain(target) &&
           !static_cast<const CallExpr*>(target)->isTaggedTemplate();
}

// Whether `target` may be assigned to, incremented or bound by a for-in/of
// head. `operation` names what is being done, for the message.
void Parser::checkAssignmentTarget(const Expression* target, const char* operation, bool allowPattern) {
    if (!target) return;
    auto invalid = [&]() {
        earlyError(target->location(), std::string("Invalid left-hand side in ") + operation);
    };
    switch (target->type()) {
        case NodeType::Identifier: {
            const std::string& name = static_cast<const IdentifierExpr*>(target)->name();
            // Strict code may not assign to these two names
            if (strict_ && (name == "eval" || name == "arguments")) {
                earlyError(target->location(), "Cannot assign to '" + name + "' in strict mode");
            } else if (name == "new.target" || name == "import.meta" || name == "import()") {
                invalid();   // no names, though the tree holds them as such
            }
            return;
        }
        case NodeType::MemberExpression:
            if (isOptionalChain(target)) invalid();
            return;
        case NodeType::ObjectExpression: {
            if (!allowPattern || target->parenthesized) return invalid();
            const auto& properties = static_cast<const ObjectExpr*>(target)->properties();
            for (const auto& prop : properties) {
                if (prop.spread) {
                    if (&prop != &properties.back() || prop.commaAfter) {
                        earlyError(prop.value->location(), "A rest element must be the last one of a pattern");
                    }
                    checkAssignmentTarget(prop.value.get(), operation);
                } else if (prop.method || prop.kind != ObjectProperty::Kind::Init) {
                    earlyError(prop.key->location(), "Invalid destructuring assignment target");
                } else {
                    checkPatternElement(prop.value.get(), operation);
                }
            }
            return;
        }
        case NodeType::ArrayExpression: {
            if (!allowPattern || target->parenthesized) return invalid();
            const auto& elements = static_cast<const ArrayExpr*>(target)->elements();
            for (const auto& element : elements) {
                if (!element) continue;
                if (element->type() != NodeType::SpreadElement) {
                    checkPatternElement(element.get(), operation);
                    continue;
                }
                const auto* rest = static_cast<const SpreadExpr*>(element.get());
                if (&element != &elements.back() || rest->commaAfter) {
                    earlyError(rest->location(), "A rest element must be the last one of a pattern");
                }
                checkAssignmentTarget(rest->argument(), operation, true);
            }
            return;
        }
        default:
            invalid();
            return;
    }
}

// One element of a pattern: a target, or a target with a default (whose
// target was checked when the assignment it was read as was)
void Parser::checkPatternElement(const Expression* element, const char* operation) {
    if (element->type() == NodeType::AssignmentExpression && !element->parenthesized &&
        static_cast<const AssignmentExpr*>(element)->op() == TokenType::Assign) {
        return;
    }
    checkAssignmentTarget(element, operation, true);
}

Parser::ScopeGuard::ScopeGuard(Parser& p, bool functionTop) : parser(p) {
    DeclScope scope;
    scope.functionTop = functionTop;
    parser.scopes_.push_back(std::move(scope));
}

namespace {

bool holds(const std::vector<std::string>& names, const std::string& name) {
    return std::find(names.begin(), names.end(), name) != names.end();
}

} // namespace

// A name being declared. A lexical name must be the only declaration of that
// name in its scope; a var may not pass a lexical name of its own name on the
// way up to the function it belongs to.
void Parser::declareName(const std::string& name, const SourceLocation& where, DeclKind kind) {
    if (name.empty() || scopes_.empty()) return;
    const std::string already = "Identifier '" + name + "' has already been declared";

    if (kind == DeclKind::Var) {
        for (size_t i = scopes_.size(); i-- > 0;) {
            DeclScope& level = scopes_[i];
            // `catch (e) { var e; }` is allowed, `catch ({ e }) { var e; }` is not
            const bool excused = level.isCatch && level.simpleCatch;
            if (!excused && holds(level.lexical, name)) {
                earlyError(where, already);
                return;
            }
            if (!holds(level.vars, name)) level.vars.push_back(name);
            if (level.functionTop) break;
        }
        return;
    }

    DeclScope& scope = scopes_.back();
    if (holds(scope.vars, name) || holds(scope.params, name)) {
        earlyError(where, already);
        return;
    }
    if (holds(scope.lexical, name)) {
        // Annex B: sloppy code may declare the same function twice in one
        // block. Anything else is a redeclaration.
        if (strict_ || kind != DeclKind::BlockFunction || !holds(scope.functions, name)) {
            earlyError(where, already);
        }
        return;
    }
    // A catch parameter and its block are one scope as far as this rule goes
    if (scopes_.size() >= 2) {
        const DeclScope& parent = scopes_[scopes_.size() - 2];
        if (parent.isCatch && holds(parent.lexical, name)) {
            earlyError(where, already);
            return;
        }
    }
    scope.lexical.push_back(name);
    if (kind == DeclKind::BlockFunction) scope.functions.push_back(name);
}

void Parser::declareBoundNames(const Expression* pattern, DeclKind kind) {
    std::vector<std::pair<std::string, SourceLocation>> names;
    collectBoundNames(pattern, names);
    for (const auto& [name, where] : names) declareName(name, where, kind);
}

// `let let = 1`, `const let = 1` and `for (let let of x)` are errors in
// sloppy code as well as strict, where `var let = 1` and `catch (let)` are
// not: the rule belongs to let and const declarations alone.
void Parser::checkNotLet(const Expression* pattern) {
    std::vector<std::pair<std::string, SourceLocation>> names;
    collectBoundNames(pattern, names);
    for (const auto& [name, where] : names) {
        if (name == "let") earlyError(where, "'let' cannot be declared by let or const");
    }
}

// The names a binding pattern introduces, with where each was written.
void Parser::collectBoundNames(const Expression* pattern,
                               std::vector<std::pair<std::string, SourceLocation>>& out) const {
    if (!pattern) return;
    switch (pattern->type()) {
        case NodeType::Identifier:
            out.emplace_back(static_cast<const IdentifierExpr*>(pattern)->name(),
                             pattern->location());
            break;
        case NodeType::AssignmentPattern:
            collectBoundNames(static_cast<const AssignmentPatternExpr*>(pattern)->left(), out);
            break;
        case NodeType::RestElement:
            collectBoundNames(static_cast<const RestElem*>(pattern)->argument(), out);
            break;
        case NodeType::ObjectPattern: {
            const auto* p = static_cast<const ObjectPatternExpr*>(pattern);
            for (const auto& prop : p->properties()) collectBoundNames(prop.value.get(), out);
            collectBoundNames(p->rest(), out);
            break;
        }
        case NodeType::ArrayPattern: {
            const auto* p = static_cast<const ArrayPatternExpr*>(pattern);
            for (const auto& element : p->elements()) collectBoundNames(element.get(), out);
            collectBoundNames(p->rest(), out);
            break;
        }
        default:
            break;
    }
}

// Checked once the body has been read, because a "use strict" directive in
// the body decides how strict the parameters must be.
void Parser::checkFunctionParameters(const std::vector<FunctionParam>& params,
                                     bool hadUseStrict, bool uniqueNamesRequired) {
    bool simple = true;
    for (const auto& param : params) {
        if (param.rest || param.defaultValue ||
            !param.pattern || param.pattern->type() != NodeType::Identifier) {
            simple = false;
            break;
        }
    }

    std::vector<std::pair<std::string, SourceLocation>> names;
    for (const auto& param : params) collectBoundNames(param.pattern.get(), names);

    const bool strict = strict_ || hadUseStrict;
    if (hadUseStrict && !simple) {
        // `function f(a = 1) { "use strict"; }`: the directive cannot say how
        // to read parameters that have already been read
        earlyError(names.empty() ? previousToken_.start : names.front().second,
                   "Illegal 'use strict' directive in a function with non-simple parameters");
    }

    // Duplicates are allowed only in a sloppy function whose parameters are
    // all plain names: `function f(a, a) {}`
    const bool allowDuplicates = !strict && simple && !uniqueNamesRequired;
    for (size_t i = 0; i < names.size(); i++) {
        // Names in code that was strict already were checked as they were read
        if (hadUseStrict && !strict_) {
            checkStrictBindingName(names[i].first, names[i].second);
        }
        if (allowDuplicates) continue;
        for (size_t j = 0; j < i; j++) {
            if (names[j].first == names[i].first) {
                earlyError(names[i].second, "Duplicate parameter name '" + names[i].first + "'");
                break;
            }
        }
    }
}

#ifndef NDEBUG
void Parser::assertProgress() {
    size_t current = lexer_.offset();
    if (current == lastTokenOffset_) {
        noProgressCount_++;
        if (noProgressCount_ > 5) {
            // Fatal: Parser loop detected - helps debug future issues
            error("FATAL: Parser made no progress - possible infinite loop at " + 
                  std::to_string(currentToken_.start.line) + ":" +
                  std::to_string(currentToken_.start.column));
            throw std::runtime_error("Parser infinite loop detected");
        }
    } else {
        noProgressCount_ = 0;
        lastTokenOffset_ = current;
    }
}
#endif

// Declaration parsing
// `let` begins a declaration only when a name or a pattern follows it.
// Anywhere else it is an ordinary name in sloppy code: `let;`, `let = 1`,
// `let instanceof x`.
bool Parser::letStartsDeclaration() {
    if (!check(TokenType::Let)) return false;
    const TokenType next = peek().type;
    // `await` and `yield` are names a declaration may bind outside an async
    // or generator function, and where they are not, the declaration itself
    // is what reports it
    return next == TokenType::Identifier || next == TokenType::LeftBracket ||
           next == TokenType::LeftBrace || next == TokenType::Await ||
           next == TokenType::Yield || isContextualKeyword(next);
}

StmtPtr Parser::parseDeclaration() {
    const SourceLocation at = currentToken_.start;
    StmtPtr statement = parseDeclarationHere();
    if (statement) statement->locate(at);
    return statement;
}

StmtPtr Parser::parseDeclarationHere() {
    if (match(TokenType::Var) || match(TokenType::Const)) {
        return parseVariableDeclaration();
    }
    if (letStartsDeclaration()) {
        advance();
        return parseVariableDeclaration();
    }
    // Handle function* generators
    if (match(TokenType::Function)) {
        const SourceLocation start = previousToken_.start;
        bool isGenerator = match(TokenType::Star);
        return parseFunctionDeclaration(false, isGenerator, start);
    }
    // 'async function' declarations. Any other `async` (an async arrow, or
    // an identifier) starts an expression statement.
    if (asyncFunctionAhead()) {
        const SourceLocation start = currentToken_.start;
        advance();
        advance();
        bool isGenerator = match(TokenType::Star);  // async function*
        return parseFunctionDeclaration(true, isGenerator, start);
    }
    if (match(TokenType::Class)) {
        return parseClassDeclaration();
    }
    // import(...) and import.meta start expression statements
    if (check(TokenType::Import) && peek().type != TokenType::LeftParen && peek().type != TokenType::Dot) {
        advance();
        if (goal_ != Goal::Module || !atProgramTop()) {
            earlyError(previousToken_, "'import' may only stand at the top level of a module");
        }
        return parseImportDeclaration();
    }
    if (match(TokenType::Export)) {
        if (goal_ != Goal::Module || !atProgramTop()) {
            earlyError(previousToken_, "'export' may only stand at the top level of a module");
        }
        return parseExportDeclaration();
    }
    return parseStatement();
}

StmtPtr Parser::parseVariableDeclaration() {
    VariableDecl::Kind kind;
    if (previousToken_.type == TokenType::Var) {
        kind = VariableDecl::Kind::Var;
    } else if (previousToken_.type == TokenType::Let) {
        kind = VariableDecl::Kind::Let;
    } else {
        kind = VariableDecl::Kind::Const;
    }
    
    std::vector<VariableDeclarator> declarators;
    
    do {
        ExprPtr id;

        // Destructuring pattern or identifier
        if (check(TokenType::LeftBrace) || check(TokenType::LeftBracket)) {
            id = parseBindingPattern();
        } else {
            Token name = bindingIdentifier("Expected variable name or destructuring pattern");
            id = std::make_unique<IdentifierExpr>(name.value, name.start);
        }

        ExprPtr init = nullptr;
        if (match(TokenType::Assign)) {
            init = parseAssignmentExpression();
        } else if (kind == VariableDecl::Kind::Const || id->type() != NodeType::Identifier) {
            earlyError(currentToken_, kind == VariableDecl::Kind::Const
                                          ? "Missing initializer in const declaration"
                                          : "Missing initializer in destructuring declaration");
        }

        if (kind != VariableDecl::Kind::Var) checkNotLet(id.get());
        declareBoundNames(id.get(), kind == VariableDecl::Kind::Var
                                        ? DeclKind::Var : DeclKind::Lexical);
        declarators.push_back({std::move(id), std::move(init)});
    } while (match(TokenType::Comma));
    
    consumeSemicolon();
    
    return std::make_unique<VariableDecl>(kind, std::move(declarators));
}

StmtPtr Parser::parseFunctionDeclaration(bool isAsync, bool isGenerator, SourceLocation start) {
    const Token name = bindingIdentifier("Expected function name");
    // A module's own functions are lexical names, a script's are not
    const bool asVar = atFunctionTop() && !(goal_ == Goal::Module && atProgramTop());
    declareName(name.value, name.start,
                asVar ? DeclKind::Var : isAsync || isGenerator ? DeclKind::Lexical : DeclKind::BlockFunction);
    if (const SkippableFunction* skip = skippableAt(start.offset)) {
        skipFunctionBody(*skip, false);
        auto decl = std::make_unique<FunctionDecl>(name.value, placeholderParams(skip->arity),
                                                   std::make_unique<BlockStmt>(std::vector<StmtPtr>()),
                                                   isAsync, isGenerator);
        decl->setSourceText(textFrom(start.offset, &start));
        decl->setSkipped();
        return decl;
    }

    ContextGuard contextGuard(*this);
    context_ = CodeContext::function(isAsync, isGenerator);
    superFlag_ = nullptr;
    std::vector<FunctionParam> params;
    auto body = parseParametersAndBody(params, false, &name);

    auto decl = std::make_unique<FunctionDecl>(name.value, std::move(params), std::move(body), isAsync, isGenerator);
    decl->setSourceText(textFrom(start.offset, &start));
    return decl;
}

std::unique_ptr<BlockStmt> Parser::parseParametersAndBody(std::vector<FunctionParam>& params,
                                                          bool uniqueNamesRequired, const Token* name) {
    consume(TokenType::LeftParen, "Expected '(' before the parameters");
    context_.parameters = true;
    params = parseParameters();
    context_.parameters = false;
    consume(TokenType::RightParen, "Expected ')' after parameters");
    consume(TokenType::LeftBrace, "Expected '{' before function body");
    bool hadUseStrict = false;
    auto body = parseFunctionBody(&params, &hadUseStrict);
    checkFunctionParameters(params, hadUseStrict, uniqueNamesRequired);
    if (name && hadUseStrict && !strict_) checkStrictBindingName(name->value, name->start);
    return body;
}

// The body of a function or a static block, after its '{'; the caller has set
// context_ and superFlag_ for it. hadUseStrict, when given, reports whether
// the body opened with a "use strict" directive, which the caller needs to
// judge its parameters.
std::unique_ptr<BlockStmt> Parser::parseFunctionBody(const std::vector<FunctionParam>* params, bool* hadUseStrict) {
    BodyNestingGuard nesting(*this);
    const bool savedStrict = strict_;
    // A function is a fresh label scope: `l: function f() { break l; }` is an
    // error
    std::vector<Label> savedLabels;
    savedLabels.swap(labels_);
    // `while (x) { function f() { break; } }`: the loop outside is not this
    // function's to break out of
    const bool savedInLoop = inLoop_;
    const bool savedInSwitch = inSwitch_;
    inLoop_ = false;
    inSwitch_ = false;

    ScopeGuard bodyScope(*this, /*functionTop=*/true);
    if (params && !params->empty()) {
        std::vector<std::pair<std::string, SourceLocation>> names;
        for (const auto& param : *params) collectBoundNames(param.pattern.get(), names);
        for (auto& bound : names) scopes_.back().params.push_back(std::move(bound.first));
    }
    std::unique_ptr<BlockStmt> body;
    auto restore = [&]() {
        strict_ = savedStrict;
        labels_.swap(savedLabels);
        inLoop_ = savedInLoop;
        inSwitch_ = savedInSwitch;
    };
    try {
        std::vector<StmtPtr> statements;
        const bool useStrict = parseDirectivePrologue(statements);
        if (hadUseStrict) *hadUseStrict = useStrict;
        parseStatementList(statements, TokenType::RightBrace);
        consume(TokenType::RightBrace, "Expected '}' after function body");
        body = std::make_unique<BlockStmt>(std::move(statements));
    } catch (...) {
        restore();
        throw;
    }
    restore();
    return body;
}

// `(params) { body }` of a method, getter, setter or constructor
std::unique_ptr<FunctionExpr> Parser::parseMethod(bool isAsync, bool isGenerator, uint32_t start,
                                                  bool allowSuperCall) {
    const SourceLocation parameters = currentToken_.start;  // where a lazy compile parses it again
    if (const SkippableFunction* skip = skippableAt(parameters.offset)) {
        skipFunctionBody(*skip, true);
        auto method = std::make_unique<FunctionExpr>("", placeholderParams(skip->arity),
                                                     std::make_unique<BlockStmt>(std::vector<StmtPtr>()),
                                                     isAsync, isGenerator);
        method->setUsesSuper(skip->usesSuper);
        method->setSourceText(textFrom(start, &parameters));
        method->setSkipped();
        return method;
    }
    ContextGuard contextGuard(*this);
    context_ = CodeContext::function(isAsync, isGenerator);
    context_.superCall = allowSuperCall;
    bool usesSuper = false;
    superFlag_ = &usesSuper;
    std::vector<FunctionParam> params;
    auto body = parseParametersAndBody(params, true, nullptr);
    auto method = std::make_unique<FunctionExpr>("", std::move(params), std::move(body),
                                                 isAsync, isGenerator);
    method->setUsesSuper(usesSuper);
    method->setSourceText(textFrom(start, &parameters));
    return method;
}

// Tokens that can begin a property name, so that `get`, `set`, `async` and
// `static` followed by one are modifiers rather than names themselves
bool Parser::startsPropertyKey(TokenType type) const {
    return isPropertyName(type) || type == TokenType::String || type == TokenType::Number ||
           type == TokenType::LeftBracket || type == TokenType::PrivateName;
}

std::string Parser::privateKey(uint32_t scopeId, const std::string& name) {
    return "@@private:" + std::to_string(scopeId) + ":" + name.substr(1);
}

// `#x` as a class element name: declares it in the innermost class
ExprPtr Parser::privateNameDeclaration(const Token& token, PrivateScope::Kind kind) {
    if (privateScopes_.empty()) {
        error(token, "Private field '" + token.value + "' must be declared in an enclosing class");
        throw ParseError("Unexpected private name");
    }
    PrivateScope& scope = privateScopes_.back();
    if (token.value == "#constructor") {
        earlyError(token, "Classes may not have a private element named '#constructor'");
    }
    const auto [found, added] = scope.declared.emplace(token.value, kind);
    if (!added) {
        const auto pairs = [&](PrivateScope::Kind a, PrivateScope::Kind b) {
            return (found->second == a && kind == b) || (found->second == b && kind == a);
        };
        if (!pairs(PrivateScope::Getter, PrivateScope::Setter) &&
            !pairs(PrivateScope::StaticGetter, PrivateScope::StaticSetter)) {
            earlyError(token, "Identifier '" + token.value + "' has already been declared");
        }
        found->second = PrivateScope::Whole;
    }
    return std::make_unique<IdentifierExpr>(privateKey(scope.id, token.value), token.start);
}

ExprPtr Parser::privateNameReference(const Token& token) {
    if (privateScopes_.empty()) {
        if (const auto outer = outerPrivateNames_.find(token.value); outer != outerPrivateNames_.end()) {
            return std::make_unique<IdentifierExpr>(outer->second, token.start);
        }
        error(token, "Private field '" + token.value + "' must be declared in an enclosing class");
        throw ParseError("Unexpected private name");
    }
    auto ident = std::make_unique<IdentifierExpr>(token.value, token.start);
    privateScopes_.back().identRefs.emplace_back(token.value, ident.get());
    return ident;
}

ExprPtr Parser::privateNameInOperand(const Token& token) {
    if (privateScopes_.empty() && check(TokenType::In)) {
        if (const auto outer = outerPrivateNames_.find(token.value); outer != outerPrivateNames_.end()) {
            return std::make_unique<LiteralExpr>(outer->second, token.start);
        }
    }
    if (privateScopes_.empty() || !check(TokenType::In)) {
        error(token, "Unexpected private name " + token.value);
        throw ParseError("Unexpected private name");
    }
    auto literal = std::make_unique<LiteralExpr>(token.value, token.start);
    privateScopes_.back().literalRefs.emplace_back(token.value, literal.get());
    return literal;
}

void Parser::rejectPrivateName(const std::string& name) {
    error("Private field '" + name + "' must be declared in an enclosing class");
    throw ParseError("Undeclared private name");
}

// At the end of a class body: binds references to names it declares and
// hands the rest to the enclosing class
void Parser::resolvePrivateScope() {
    PrivateScope scope = std::move(privateScopes_.back());
    privateScopes_.pop_back();
    PrivateScope* outer = privateScopes_.empty() ? nullptr : &privateScopes_.back();
    for (auto& [name, ident] : scope.identRefs) {
        if (scope.declared.count(name)) ident->setName(privateKey(scope.id, name));
        else if (outer) outer->identRefs.emplace_back(name, ident);
        else if (const auto known = outerPrivateNames_.find(name); known != outerPrivateNames_.end()) ident->setName(known->second);
        else rejectPrivateName(name);
    }
    for (auto& [name, literal] : scope.literalRefs) {
        if (scope.declared.count(name)) literal->setValue(privateKey(scope.id, name));
        else if (outer) outer->literalRefs.emplace_back(name, literal);
        else if (const auto known = outerPrivateNames_.find(name); known != outerPrivateNames_.end()) literal->setValue(known->second);
        else rejectPrivateName(name);
    }
    for (DirectEvalSite* site : scope.evalSites) {
        for (const auto& [name, kind] : scope.declared) site->privateNames.emplace(name, privateKey(scope.id, name));
        if (outer) outer->evalSites.push_back(site);
        else for (const auto& [name, key] : outerPrivateNames_) site->privateNames.emplace(name, key);
    }
}

// Identifier or keyword, string, number, or [computed]
ExprPtr Parser::parsePropertyKey(bool& computed) {
    computed = false;
    if (match(TokenType::LeftBracket)) {
        computed = true;
        AllowIn allowIn(noIn_);
        ExprPtr key = parseAssignmentExpression();
        consume(TokenType::RightBracket, "Expected ']' after computed property name");
        return key;
    }
    if (match(TokenType::String)) {
        checkLegacyOctal(previousToken_);
        return std::make_unique<LiteralExpr>(previousToken_.value, previousToken_.start);
    }
    if (match(TokenType::Number)) {
        checkLegacyOctal(previousToken_);
        if (previousToken_.isBigInt) {
            return std::make_unique<LiteralExpr>(BigIntLiteral{previousToken_.value}, previousToken_.start);
        }
        return std::make_unique<LiteralExpr>(previousToken_.numericValue, previousToken_.start);
    }
    if (isPropertyName(currentToken_.type)) {
        Token name = advance();
        return std::make_unique<IdentifierExpr>(name.value, name.start);
    }
    error("Expected property name");
    throw ParseError("Expected property name");
}

StmtPtr Parser::parseClassDeclaration() {
    // The name is read inside parseClass, where the body's strict mode is
    // already on; a class binds its name lexically wherever it is written
    const Token nameToken = currentToken_;
    auto decl = parseClass(true);
    if (decl) declareName(decl->name(), nameToken.start, DeclKind::Lexical);
    return decl;
}

// After `class`: [Name] [extends Expr] { members }
std::unique_ptr<ClassDecl> Parser::parseClass(bool requireName) {
    BodyNestingGuard nesting(*this);
    const uint32_t classStart = previousToken_.start.offset;   // `class`
    // A class body is always strict code, heritage and all, and so is every
    // method and field initializer in it
    const bool savedStrict = strict_;
    strict_ = true;
    struct StrictExit {
        bool& strict;
        bool saved;
        ~StrictExit() { strict = saved; }
    } strictExit{strict_, savedStrict};

    std::string className;
    if (requireName || isNameToken(currentToken_.type)) {
        className = bindingIdentifier("Expected class name").value;
    }

    ExprPtr superClass = nullptr;
    if (match(TokenType::Extends)) {
        superClass = parseLeftHandSideExpression();
    }

    consume(TokenType::LeftBrace, "Expected '{' before class body");
    AllowIn allowIn(noIn_);

    static std::atomic<uint32_t> nextPrivateScopeId{1};
    privateScopes_.push_back(PrivateScope{nextPrivateScopeId++, {}, {}, {}, {}});
    struct PrivateScopeExit {  // pops the scope when the class body throws
        std::vector<PrivateScope>& scopes;
        size_t depth;
        bool resolved = false;
        ~PrivateScopeExit() { if (!resolved && scopes.size() == depth) scopes.pop_back(); }
    } privateScopeExit{privateScopes_, privateScopes_.size()};

    std::unique_ptr<FunctionExpr> constructor = nullptr;
    std::vector<ClassDecl::MethodDef> methods;
    std::vector<ClassDecl::FieldDef> fields;
    bool fieldsUseSuper = false;

    while (!check(TokenType::RightBrace) && !isAtEnd()) {
        if (match(TokenType::Semicolon)) continue;

        // Class static block: `static { statements }`, run once with the
        // class as `this`, in order with the static fields
        if (check(TokenType::Static) && peek().type == TokenType::LeftBrace) {
            SourceLocation loc = currentToken_.start;
            advance();  // static
            advance();  // {
            bool usesSuper = false;
            ContextGuard contextGuard(*this);
            context_ = {};
            context_.staticBlock = context_.noArguments = context_.newTarget = true;
            superFlag_ = &usesSuper;
            auto body = parseFunctionBody();
            if (usesSuper) fieldsUseSuper = true;
            auto arrow = std::make_unique<ArrowFunctionExpr>(std::vector<FunctionParam>(),
                                                             std::move(body), false, loc);
            ClassDecl::FieldDef block;
            block.isStatic = true;
            block.isStaticBlock = true;
            block.value = std::make_unique<CallExpr>(std::move(arrow), std::vector<ExprPtr>());
            block.order = static_cast<uint32_t>(methods.size() + fields.size());
            fields.push_back(std::move(block));
            continue;
        }

        // A modifier only when a member name follows it: `static(){}`,
        // `get = 1` and `async;` name members called static, get and async
        bool isStatic = false;
        if (check(TokenType::Static) && (startsPropertyKey(peek().type) ||
                                         peek().type == TokenType::Star)) {
            advance();
            isStatic = true;
        }
        const uint32_t memberStart = currentToken_.start.offset;   // a method's text starts after `static`
        bool isGetter = false, isSetter = false, isAsync = false;
        if ((check(TokenType::Get) || check(TokenType::Set)) && startsPropertyKey(peek().type)) {
            isGetter = check(TokenType::Get);
            isSetter = !isGetter;
            advance();
        } else if (check(TokenType::Async) && currentToken_.end.line == peek().start.line &&
                   (startsPropertyKey(peek().type) || peek().type == TokenType::Star)) {
            advance();
            isAsync = true;
        }
        bool isGenerator = !isGetter && !isSetter && match(TokenType::Star);

        bool computed = false;
        const Token keyToken = currentToken_;
        ExprPtr key = check(TokenType::PrivateName)
            ? privateNameDeclaration(advance(),
                                     isGetter ? (isStatic ? PrivateScope::StaticGetter : PrivateScope::Getter)
                                     : isSetter ? (isStatic ? PrivateScope::StaticSetter : PrivateScope::Setter)
                                                : PrivateScope::Whole)
            : parsePropertyKey(computed);
        std::string name;
        if (!computed) {
            if (key->type() == NodeType::Identifier) {
                name = static_cast<IdentifierExpr*>(key.get())->name();
            } else if (static_cast<LiteralExpr*>(key.get())->isString()) {
                name = static_cast<LiteralExpr*>(key.get())->asString();
            }
        }

        if (!check(TokenType::LeftParen) && !isGetter && !isSetter && !isAsync && !isGenerator) {
            // Field: `name;` or `name = value;`
            if (name == "constructor" || (isStatic && name == "prototype")) {
                earlyError(keyToken, "Classes may not have a field named '" + name + "'");
            }
            ClassDecl::FieldDef field;
            field.key = std::move(key);
            field.computed = computed;
            field.isStatic = isStatic;
            field.order = static_cast<uint32_t>(methods.size() + fields.size());
            if (match(TokenType::Assign)) {
                bool usesSuper = false;
                {
                    ContextGuard contextGuard(*this);
                    context_ = {};
                    context_.noArguments = context_.newTarget = true;
                    superFlag_ = &usesSuper;
                    field.value = parseAssignmentExpression();
                }
                if (usesSuper) fieldsUseSuper = true;
            }
            consumeSemicolon();
            fields.push_back(std::move(field));
            continue;
        }

        const bool isConstructor = !isStatic && name == "constructor";
        if (isConstructor && (isGetter || isSetter || isAsync || isGenerator)) {
            earlyError(keyToken, "Class constructor may not be an accessor, a generator or async");
        } else if (isConstructor && constructor) {
            earlyError(keyToken, "A class may only have one constructor");
        } else if (isStatic && name == "prototype") {
            earlyError(keyToken, "Classes may not have a static method named 'prototype'");
        }
        auto methodFunc = parseMethod(isAsync, isGenerator, memberStart, isConstructor && superClass);
        checkAccessorParameters(methodFunc->params(), isGetter, isSetter, keyToken.start);

        if (isConstructor && !isGetter && !isSetter) {
            constructor = std::move(methodFunc);
        } else {
            ClassDecl::MethodDef method;
            method.order = static_cast<uint32_t>(methods.size() + fields.size());
            method.name = name;
            method.key = std::move(key);
            method.computed = computed;
            method.function = std::move(methodFunc);
            method.isStatic = isStatic;
            method.isGetter = isGetter;
            method.isSetter = isSetter;
            methods.push_back(std::move(method));
        }
    }

    consume(TokenType::RightBrace, "Expected '}' after class body");
    privateScopeExit.resolved = true;
    resolvePrivateScope();

    const bool implicitConstructor = !constructor;
    if (!constructor) {
        constructor = std::make_unique<FunctionExpr>("", std::vector<FunctionParam>(), std::make_unique<BlockStmt>(std::vector<StmtPtr>()));
    }

    auto decl = std::make_unique<ClassDecl>(className, std::move(superClass), std::move(constructor), std::move(methods));
    decl->setSourceText(textFrom(classStart));   // after the closing '}'
    decl->setImplicitConstructor(implicitConstructor);
    decl->setFields(std::move(fields), fieldsUseSuper);
    return decl;
}

std::vector<FunctionParam> Parser::parseParameters() {
    AllowIn allowIn(noIn_);
    std::vector<FunctionParam> params;
    
    if (!check(TokenType::RightParen)) {
        do {
            bool rest = match(TokenType::DotDotDot);

            FunctionParam param;
            param.rest = rest;

            if (check(TokenType::LeftBrace) || check(TokenType::LeftBracket)) {
                // Destructured parameter: function f({a, b}, [x, y]) {}
                param.pattern = parseBindingPattern();
            } else {
                Token name = bindingIdentifier("Expected parameter name");
                param.pattern = std::make_unique<IdentifierExpr>(name.value, name.start);
            }

            if (match(TokenType::Assign)) {
                if (rest) earlyError(previousToken_, "A rest parameter may not have a default");
                param.defaultValue = parseAssignmentExpression();
            }

            params.push_back(std::move(param));

            if (rest) break;
            // A trailing comma: function f(a, b,) {} and (a, b,) => a
            // (not after a rest parameter, which ends the list above)
            if (match(TokenType::Comma)) {
                if (check(TokenType::RightParen)) break;
                continue;
            }
            break;
        } while (true);
    }
    
    return params;
}

// Statement parsing
StmtPtr Parser::parseStatement(Position position) {
    const SourceLocation at = currentToken_.start;
    StmtPtr statement = parseStatementHere(position);
    if (statement) statement->locate(at);
    return statement;
}

StmtPtr Parser::parseStatementHere(Position position) {
    AllowIn allowIn(noIn_);
    NestingGuard nesting(*this);
#ifndef NDEBUG
    assertProgress();
#endif
    if (match(TokenType::LeftBrace)) {
        return parseBlockStatement();
    }
    if (match(TokenType::If)) {
        return parseIfStatement();
    }
    if (match(TokenType::While)) {
        return parseWhileStatement();
    }
    if (match(TokenType::Do)) {
        return parseDoWhileStatement();
    }
    if (match(TokenType::With)) {
        return parseWithStatement();
    }
    if (match(TokenType::For)) {
        return parseForStatement();
    }
    if (match(TokenType::Return)) {
        return parseReturnStatement();
    }
    if (match(TokenType::Break)) {
        return parseBreakStatement();
    }
    if (match(TokenType::Continue)) {
        return parseContinueStatement();
    }
    if (match(TokenType::Throw)) {
        return parseThrowStatement();
    }
    if (match(TokenType::Try)) {
        return parseTryStatement();
    }
    if (match(TokenType::Switch)) {
        return parseSwitchStatement();
    }
    if (match(TokenType::Semicolon)) {
        return std::make_unique<EmptyStmt>();
    }
    if (match(TokenType::Debugger)) {
        const SourceLocation at = previousToken_.start;
        consumeSemicolon();
        return std::make_unique<DebuggerStmt>(at);
    }
    // A declaration where a Statement is expected: `if (x) var a = 1;`,
    // `label: var a;`, `if (x) function f() {}` (Annex B). Only the
    // top-level and block parsers route through parseDeclaration, so a
    // declaration keyword that reaches here is in a single-statement
    // context, where the grammar allows far less.
    if (check(TokenType::Var)) {
        return parseDeclaration();
    }
    if (check(TokenType::Const) || check(TokenType::Class)) {
        earlyError(currentToken_, std::string(check(TokenType::Const) ? "A lexical declaration"
                                                                     : "A class declaration") +
                                      " cannot be the body of a statement");
        return parseDeclaration();
    }
    if (check(TokenType::Function) || asyncFunctionAhead()) {
        // Annex B allows a plain function in sloppy code, as the body of an
        // `if` or after a label (but not a label that is a loop's body)
        const bool plain = check(TokenType::Function) && peek().type != TokenType::Star;
        if (strict_ || !plain || (position != Position::IfBody && position != Position::Labelled)) {
            earlyError(currentToken_,
                       "A function declaration cannot be the body of a statement");
        }
        if (position != Position::IfBody) return parseDeclaration();
        // In an `if` the declaration is as if in a block of its own, so the
        // name is not one of the enclosing block's:
        // `{ let f = 1; if (true) function f() {} }` is not a redeclaration
        ScopeGuard annexBScope(*this);
        return parseDeclaration();
    }
    // A `let` declaration is no more allowed here than a `const` one. Where
    // no declaration follows the word, it is an ordinary name: in
    // `for (;;) let` + newline + `y = 1;` the `let` is the loop's body,
    // which automatic semicolon insertion then ends.
    if (letStartsDeclaration()) {
        // Unless a line terminator follows the word, in which case the `let`
        // is the whole body and a semicolon is inserted after it
        // (no expression statement starts with `let [`, on one line or two)
        if (currentToken_.end.line < peek().start.line && peek().type != TokenType::LeftBracket) {
            return parseExpressionStatement();
        }
        earlyError(currentToken_, "A lexical declaration cannot be the body of a statement");
        return parseDeclaration();
    }
    
    // Labeled statement: identifier followed by colon
    // e.g., outer: for (;;) { break outer; }
    if (isNameToken(currentToken_.type) && peek().type == TokenType::Colon) {
        checkReservedWord(currentToken_);
        std::string label = currentToken_.value;
        advance(); // consume identifier
        advance(); // consume colon
        return parseLabeledStatement(label, position);
    }
    
    return parseExpressionStatement();
}

// A statement parser that returns without consuming input would leave its
// caller's loop on the same token forever.
void Parser::requireProgress(uint32_t startOffset) {
    if (!isAtEnd() && currentToken_.start.offset == startOffset) {
        std::string message = currentToken_.type == TokenType::Error ? currentToken_.value
                                                                     : "Unexpected token";
        error(message);
        throw ParseError(message);
    }
}

void Parser::parseStatementList(std::vector<StmtPtr>& out, TokenType terminator) {
    while (!check(terminator) && !isAtEnd()) {
        const uint32_t startOffset = currentToken_.start.offset;
        auto stmt = parseDeclaration();
        if (stmt) {
            out.push_back(std::move(stmt));
        }
        requireProgress(startOffset);
    }
}

StmtPtr Parser::parseBlockStatement() {
    ScopeGuard blockScope(*this);
    std::vector<StmtPtr> statements;
    parseStatementList(statements, TokenType::RightBrace);
    consume(TokenType::RightBrace, "Expected '}' after block");
    return std::make_unique<BlockStmt>(std::move(statements));
}

namespace {

// Whether a token can continue an expression that has a string on its left,
// which is what tells `"use strict";` (a directive) from `"use strict" + x`
// or `"use strict".length` (ordinary expressions that are not directives).
bool continuesExpression(TokenType type) {
    switch (type) {
        case TokenType::Dot:
        case TokenType::QuestionDot:
        case TokenType::LeftBracket:
        case TokenType::LeftParen:
        case TokenType::Template:
        case TokenType::TemplateHead:
        case TokenType::Comma:
        case TokenType::Question:
        case TokenType::Colon:
        case TokenType::Plus:
        case TokenType::Minus:
        case TokenType::Star:
        case TokenType::Slash:
        case TokenType::Percent:
        case TokenType::StarStar:
        case TokenType::Equal:
        case TokenType::StrictEqual:
        case TokenType::NotEqual:
        case TokenType::StrictNotEqual:
        case TokenType::Less:
        case TokenType::LessEqual:
        case TokenType::Greater:
        case TokenType::GreaterEqual:
        case TokenType::And:
        case TokenType::Or:
        case TokenType::QuestionQuestion:
        case TokenType::Ampersand:
        case TokenType::Pipe:
        case TokenType::Caret:
        case TokenType::LeftShift:
        case TokenType::RightShift:
        case TokenType::UnsignedRightShift:
        case TokenType::Instanceof:
        case TokenType::In:
            return true;
        default:
            return false;
    }
}

} // namespace

// The leading string-literal statements of a script or function body. A
// directive is read before the statements after it, so that "use strict" is
// in force while they are parsed, which is what decides several of the
// grammar's early errors.
bool Parser::parseDirectivePrologue(std::vector<StmtPtr>& out) {
    bool useStrict = false;
    // A directive before the "use strict" one is strict code too, so an octal
    // escape in any of them is an error: `function f() { "\\01"; "use strict"; }`.
    // They are kept until the prologue ends, since the directive that decides
    // it may come last.
    std::vector<Token> octalDirectives;
    while (check(TokenType::String)) {
        if (continuesExpression(peek().type)) break;  // an expression, not a directive
        Token token = advance();
        // "use strict" written with an escape (`"use strict"`) is not the
        // directive; the lexer flags a string that had any escape in it
        if (token.value == "use strict" && !token.hasEscapes) {
            useStrict = true;
            strict_ = true;
        }
        if (token.legacyOctal) octalDirectives.push_back(token);
        auto literal = std::make_unique<LiteralExpr>(token.value, token.start);
        consumeSemicolon();
        out.push_back(std::make_unique<ExprStmt>(std::move(literal)));
    }
    for (const Token& token : octalDirectives) checkLegacyOctal(token);
    return useStrict;
}

StmtPtr Parser::parseIfStatement() {
    consume(TokenType::LeftParen, "Expected '(' after 'if'");
    ExprPtr condition = parseExpression();
    consume(TokenType::RightParen, "Expected ')' after condition");
    
    StmtPtr consequent = parseStatement(Position::IfBody);
    StmtPtr alternate = nullptr;
    
    if (match(TokenType::Else)) {
        alternate = parseStatement(Position::IfBody);
    }
    
    return std::make_unique<IfStmt>(std::move(condition), std::move(consequent), std::move(alternate));
}

StmtPtr Parser::parseWhileStatement() {
    consume(TokenType::LeftParen, "Expected '(' after 'while'");
    ExprPtr condition = parseExpression();
    consume(TokenType::RightParen, "Expected ')' after condition");
    
    bool prevInLoop = inLoop_;
    inLoop_ = true;
    StmtPtr body = parseStatement(Position::Body);
    inLoop_ = prevInLoop;
    
    return std::make_unique<WhileStmt>(std::move(condition), std::move(body));
}

// with (object) statement. Strict mode code has none (ECMA-262 14.11.1), and
// its body is a Statement: no declaration, no function (not even Annex B's).
StmtPtr Parser::parseWithStatement() {
    if (strict_) earlyError(previousToken_, "Strict mode code may not include a with statement");
    consume(TokenType::LeftParen, "Expected '(' after 'with'");
    ExprPtr object = parseExpression();
    consume(TokenType::RightParen, "Expected ')' after the object of 'with'");
    StmtPtr body = parseStatement(Position::Body);
    return std::make_unique<WithStmt>(std::move(object), std::move(body));
}

StmtPtr Parser::parseDoWhileStatement() {
    bool prevInLoop = inLoop_;
    inLoop_ = true;
    StmtPtr body = parseStatement(Position::Body);
    inLoop_ = prevInLoop;
    
    consume(TokenType::While, "Expected 'while' after do body");
    consume(TokenType::LeftParen, "Expected '(' after 'while'");
    ExprPtr condition = parseExpression();
    consume(TokenType::RightParen, "Expected ')' after condition");
    match(TokenType::Semicolon);
    
    return std::make_unique<DoWhileStmt>(std::move(body), std::move(condition));
}

StmtPtr Parser::parseForStatement() {
    // The head's bindings are a scope of their own, which the body sits
    // inside: `for (let x;;) var x;` is a redeclaration, while
    // `for (let x;;) { let x; }` is not
    ScopeGuard headScope(*this);
    // for await (...of...) — detect await before '('
    bool isAwait = match(TokenType::Await);
    const Token awaitToken = previousToken_;
    if (isAwait && !context_.async) {
        earlyError(awaitToken, "'for await' is only valid in async functions and modules");
    }
    consume(TokenType::LeftParen, "Expected '(' after 'for'");
    const SourceLocation head = currentToken_.start;
    
    // Check for for...of or for...in patterns
    // for (let/const/var x of iterable) or for (x of iterable)
    // Also supports destructuring: for (const {a, b} of iterable)
    
    ASTNodePtr init = nullptr;
    
    if (match(TokenType::Semicolon)) {
        // No initializer - regular for loop
    } else if (check(TokenType::Var) || check(TokenType::Const) || letStartsDeclaration()) {
        advance();
        TokenType declType = previousToken_.type;

        // Check for destructuring pattern in for loop
        ExprPtr loopVarId;
        if (check(TokenType::LeftBrace) || check(TokenType::LeftBracket)) {
            loopVarId = parseBindingPattern();
        } else {
            Token varName = bindingIdentifier("Expected variable name or pattern");
            loopVarId = std::make_unique<IdentifierExpr>(varName.value, varName.start);
        }
        const DeclKind headKind =
            declType == TokenType::Var ? DeclKind::Var : DeclKind::Lexical;
        if (headKind != DeclKind::Var) checkNotLet(loopVarId.get());
        declareBoundNames(loopVarId.get(), headKind);
        
        // Check if this is for...of or for...in
        if (match(TokenType::Of) || match(TokenType::In)) {
            bool isIn = (previousToken_.type == TokenType::In);
            
            // for-in: `for (k in a = b, obj)` takes an Expression (comma
            // operator allowed; minifiers emit this). for-of: AssignmentExpression.
            ExprPtr iterable = isIn ? parseExpression() : parseAssignmentExpression();
            consume(TokenType::RightParen, isIn ? "Expected ')' after for...in" : "Expected ')' after for...of");
            
            bool prevInLoop = inLoop_;
            inLoop_ = true;
            StmtPtr body = parseStatement(Position::Body);
            inLoop_ = prevInLoop;
            
            VariableDecl::Kind kind;
            if (declType == TokenType::Var) kind = VariableDecl::Kind::Var;
            else if (declType == TokenType::Let) kind = VariableDecl::Kind::Let;
            else kind = VariableDecl::Kind::Const;
            
            if (isIn && isAwait) earlyError(awaitToken, "'for await' takes 'of', not 'in'");

            std::vector<VariableDeclarator> declarators;
            declarators.push_back({std::move(loopVarId), nullptr});
            auto varDecl = std::make_unique<VariableDecl>(kind, std::move(declarators), head);
            
            if (isIn) {
                return std::make_unique<ForInStmt>(std::move(varDecl), std::move(iterable), std::move(body));
            }
            return std::make_unique<ForOfStmt>(std::move(varDecl), std::move(iterable), std::move(body), isAwait);
        }
        
        // Regular for loop with initializer
        const auto missingInitializer = [&](const Expression* target) {
            if (declType == TokenType::Const || target->type() != NodeType::Identifier) {
                earlyError(currentToken_, "Missing initializer in declaration");
            }
        };
        ExprPtr initValue = nullptr;
        if (match(TokenType::Assign)) {
            const bool savedNoIn = noIn_;
            noIn_ = true;
            initValue = parseAssignmentExpression();
            noIn_ = savedNoIn;
            // Annex B: `for (var a = 1 in o)` runs as `var a = 1; for (var a in o)`
            if (check(TokenType::In) && declType == TokenType::Var && !strict_ && !isAwait &&
                loopVarId->type() == NodeType::Identifier) {
                advance();
                const auto* name = static_cast<const IdentifierExpr*>(loopVarId.get());
                std::vector<VariableDeclarator> each;
                each.push_back({std::make_unique<IdentifierExpr>(name->name(), name->location()), nullptr});
                std::vector<VariableDeclarator> first;
                first.push_back({std::move(loopVarId), std::move(initValue)});
                ExprPtr object = parseExpression();
                consume(TokenType::RightParen, "Expected ')' after for...in");
                const bool prevInLoop = inLoop_;
                inLoop_ = true;
                StmtPtr body = parseStatement(Position::Body);
                inLoop_ = prevInLoop;
                std::vector<StmtPtr> both;
                both.push_back(std::make_unique<VariableDecl>(VariableDecl::Kind::Var, std::move(first), head));
                both.push_back(std::make_unique<ForInStmt>(
                    std::make_unique<VariableDecl>(VariableDecl::Kind::Var, std::move(each), head),
                    std::move(object), std::move(body), head));
                return std::make_unique<BlockStmt>(std::move(both));
            }
        } else {
            missingInitializer(loopVarId.get());
        }
        ExprPtr id = std::move(loopVarId);
        
        std::vector<VariableDeclarator> declarators;
        declarators.push_back({std::move(id), std::move(initValue)});
        
        // Handle multiple declarators
        while (match(TokenType::Comma)) {
            // A name or a pattern: `for (let i = 0, {length: n} = a; ...)`
            ExprPtr varId;
            if (check(TokenType::LeftBrace) || check(TokenType::LeftBracket)) {
                varId = parseBindingPattern();
            } else {
                Token name = bindingIdentifier("Expected variable name");
                varId = std::make_unique<IdentifierExpr>(name.value, name.start);
            }
            if (headKind != DeclKind::Var) checkNotLet(varId.get());
            declareBoundNames(varId.get(), headKind);
            ExprPtr varInit = nullptr;
            if (match(TokenType::Assign)) {
                const bool savedNoIn = noIn_;
                noIn_ = true;
                varInit = parseAssignmentExpression();
                noIn_ = savedNoIn;
            } else {
                missingInitializer(varId.get());
            }
            declarators.push_back({std::move(varId), std::move(varInit)});
        }
        
        VariableDecl::Kind kind;
        if (declType == TokenType::Var) kind = VariableDecl::Kind::Var;
        else if (declType == TokenType::Let) kind = VariableDecl::Kind::Let;
        else kind = VariableDecl::Kind::Const;
        
        init = std::make_unique<VariableDecl>(kind, std::move(declarators), head);
        consume(TokenType::Semicolon, "Expected ';' after for initializer");
    } else {
        // Expression or identifier that might be for...of / for...in
        // Suppress 'in' as binary operator so for(x in obj) works
        bool savedNoIn = noIn_;
        noIn_ = true;
        const TokenType firstType = currentToken_.type;
        ExprPtr expr = parseAssignmentElement();
        if (!check(TokenType::Of) && !check(TokenType::In)) {
            if (coverError_.message) earlyError(coverError_.where, coverError_.message);
            while (match(TokenType::Comma)) {
                expr = std::make_unique<BinaryExpr>(TokenType::Comma, std::move(expr), parseAssignmentExpression());
            }
        }
        coverError_ = {};   // of a pattern: `for ({a = 1} of b)`
        noIn_ = savedNoIn;
        
        // Check if this is for...of or for...in with an existing identifier
        if (match(TokenType::Of) || match(TokenType::In)) {
            bool isIn = (previousToken_.type == TokenType::In);
            if (isIn && isAwait) earlyError(awaitToken, "'for await' takes 'of', not 'in'");
            // `for (let.x of y)` and `for (async of y)` are kept out: they
            // could be read as a declaration and as an arrow function
            if (!isIn && (firstType == TokenType::Let ||
                          (firstType == TokenType::Async && !isAwait && expr->type() == NodeType::Identifier))) {
                earlyError(expr->location(), firstType == TokenType::Let ? "A for-of head may not start with 'let'"
                                                                         : "A for-of head may not be 'async'");
            }
            // The head is assigned to on every iteration, so it has to be
            // something that can be: `for (f() in o)` is an error in strict code
            if (!isCallTarget(expr.get())) checkAssignmentTarget(expr.get(), isIn ? "for-in" : "for-of", true);
            
            // for-in: `for (k in a = b, obj)` takes an Expression (comma
            // operator allowed; minifiers emit this). for-of: AssignmentExpression.
            ExprPtr iterable = isIn ? parseExpression() : parseAssignmentExpression();
            consume(TokenType::RightParen, isIn ? "Expected ')' after for...in" : "Expected ')' after for...of");
            
            bool prevInLoop = inLoop_;
            inLoop_ = true;
            StmtPtr body = parseStatement(Position::Body);
            inLoop_ = prevInLoop;
            
            if (isIn) {
                return std::make_unique<ForInStmt>(std::move(expr), std::move(iterable), std::move(body));
            }
            return std::make_unique<ForOfStmt>(std::move(expr), std::move(iterable), std::move(body), isAwait);
        }
        
        init = std::move(expr);
        consume(TokenType::Semicolon, "Expected ';' after for initializer");
    }
    
    // Regular for loop
    if (isAwait) earlyError(awaitToken, "'for await' needs 'of'");
    ExprPtr condition = nullptr;
    if (!check(TokenType::Semicolon)) {
        condition = parseExpression();
    }
    consume(TokenType::Semicolon, "Expected ';' after for condition");
    
    ExprPtr update = nullptr;
    if (!check(TokenType::RightParen)) {
        update = parseExpression();
    }
    consume(TokenType::RightParen, "Expected ')' after for clauses");
    
    bool prevInLoop = inLoop_;
    inLoop_ = true;
    StmtPtr body = parseStatement(Position::Body);
    inLoop_ = prevInLoop;
    
    return std::make_unique<ForStmt>(std::move(init), std::move(condition), 
                                      std::move(update), std::move(body));
}


StmtPtr Parser::parseSwitchStatement() {
    consume(TokenType::LeftParen, "Expected '(' after 'switch'");
    ExprPtr discriminant = parseExpression();
    consume(TokenType::RightParen, "Expected ')' after switch expression");

    consume(TokenType::LeftBrace, "Expected '{' before switch cases");
    // The whole case block is one scope: `case 1: var f; default: let f` is
    // a redeclaration even though the two sit in different cases
    ScopeGuard caseBlockScope(*this);

    // A plain `break` is legal in the cases, a plain `continue` is not
    const bool prevInSwitch = inSwitch_;
    inSwitch_ = true;
    struct SwitchExit {
        bool& flag;
        bool saved;
        ~SwitchExit() { flag = saved; }
    } switchExit{inSwitch_, prevInSwitch};
    
    std::vector<SwitchCase> cases;
    bool hasDefault = false;
    
    while (!check(TokenType::RightBrace) && !isAtEnd()) {
        SwitchCase switchCase;
        switchCase.location = currentToken_.start;
        
        if (match(TokenType::Case)) {
            // case expression:
            switchCase.test = parseExpression();
            consume(TokenType::Colon, "Expected ':' after case expression");
        } else if (match(TokenType::Default)) {
            // default:
            if (hasDefault) earlyError(previousToken_, "More than one default clause in switch statement");
            hasDefault = true;
            switchCase.test = nullptr;  // nullptr indicates default case
            consume(TokenType::Colon, "Expected ':' after 'default'");
        } else {
            error("Expected 'case' or 'default' in switch statement");
            throw ParseError("Expected 'case' or 'default' in switch statement");
        }
        
        // Parse consequent statements until next case/default/closing brace
        while (!check(TokenType::Case) && !check(TokenType::Default) && 
               !check(TokenType::RightBrace) && !isAtEnd()) {
            const uint32_t startOffset = currentToken_.start.offset;
            auto stmt = parseDeclaration();
            if (stmt) {
                switchCase.consequent.push_back(std::move(stmt));
            }
            requireProgress(startOffset);
        }
        
        cases.push_back(std::move(switchCase));
    }
    
    consume(TokenType::RightBrace, "Expected '}' after switch cases");
    
    return std::make_unique<SwitchStmt>(std::move(discriminant), std::move(cases));
}

StmtPtr Parser::parseTryStatement() {
    consume(TokenType::LeftBrace, "Expected '{' after 'try'");
    auto block = std::unique_ptr<BlockStmt>(
        static_cast<BlockStmt*>(parseBlockStatement().release())
    );
    
    std::unique_ptr<CatchClause> handler = nullptr;
    std::unique_ptr<BlockStmt> finalizer = nullptr;
    
    if (match(TokenType::Catch)) {
        handler = std::make_unique<CatchClause>();
        
        ScopeGuard catchScope(*this);
        scopes_.back().isCatch = true;
        if (match(TokenType::LeftParen)) {
            handler->param = parseBindingPattern();
            scopes_.back().simpleCatch =
                handler->param->type() == NodeType::Identifier;
            // A catch parameter may not bind the same name twice, in strict
            // code or sloppy: `catch ([a, a])` is an error either way.
            std::vector<std::pair<std::string, SourceLocation>> names;
            collectBoundNames(handler->param.get(), names);
            for (size_t i = 0; i < names.size(); ++i) {
                for (size_t j = 0; j < i; ++j) {
                    if (names[j].first == names[i].first) {
                        earlyError(names[i].second,
                                   "Duplicate binding '" + names[i].first +
                                   "' in catch parameter");
                        break;
                    }
                }
            }
            declareBoundNames(handler->param.get(), DeclKind::Lexical);
            consume(TokenType::RightParen, "Expected ')' after catch parameter");
        }
        
        consume(TokenType::LeftBrace, "Expected '{' after catch");
        handler->body = std::unique_ptr<BlockStmt>(
            static_cast<BlockStmt*>(parseBlockStatement().release())
        );
    }
    
    if (match(TokenType::Finally)) {
        consume(TokenType::LeftBrace, "Expected '{' after finally");
        finalizer = std::unique_ptr<BlockStmt>(
            static_cast<BlockStmt*>(parseBlockStatement().release())
        );
    }
    
    if (!handler && !finalizer) {
        error("Missing catch or finally after try");
        throw ParseError("Missing catch or finally after try");
    }
    return std::make_unique<TryStmt>(std::move(block), std::move(handler), std::move(finalizer));
}

StmtPtr Parser::parseThrowStatement() {
    if (newlineBeforeCurrent()) {
        error(currentToken_, "Illegal newline after throw");
        throw ParseError("Illegal newline after throw");
    }
    ExprPtr argument = parseExpression();
    consumeSemicolon();
    return std::make_unique<ThrowStmt>(std::move(argument));
}

StmtPtr Parser::parseReturnStatement() {
    if (!context_.returns) {
        earlyError(previousToken_, "Illegal 'return' outside a function");
    }
    ExprPtr argument = nullptr;
    
    // Restricted production: `return` LineTerminator inserts a semicolon
    if (!check(TokenType::Semicolon) && !check(TokenType::RightBrace) && !isAtEnd() &&
        !newlineBeforeCurrent()) {
        argument = parseExpression();
    }
    
    consumeSemicolon();
    return std::make_unique<ReturnStmt>(std::move(argument));
}

StmtPtr Parser::parseBreakStatement() {
    const Token keyword = previousToken_;
    std::string label;
    if (isNameToken(currentToken_.type) && !newlineBeforeCurrent()) {
        label = advance().value;
    }
    if (label.empty()) {
        // Only a loop or a switch can be left without naming it
        if (!inLoop_ && !inSwitch_) {
            earlyError(keyword, "Illegal 'break' outside a loop or switch");
        }
    } else if (!hasLabel(label, false)) {
        earlyError(keyword, "Undefined label '" + label + "'");
    }
    consumeSemicolon();
    return std::make_unique<BreakStmt>(label);
}

StmtPtr Parser::parseContinueStatement() {
    const Token keyword = previousToken_;
    std::string label;
    if (isNameToken(currentToken_.type) && !newlineBeforeCurrent()) {
        label = advance().value;
    }
    if (label.empty()) {
        if (!inLoop_) {
            earlyError(keyword, "Illegal 'continue' outside a loop");
        }
    } else if (!hasLabel(label, true)) {
        // A label on anything but a loop cannot be continued
        earlyError(keyword, "Undefined label '" + label + "'");
    }
    consumeSemicolon();
    return std::make_unique<ContinueStmt>(label);
}

StmtPtr Parser::parseExpressionStatement() {
    ExprPtr expr = parseExpression();
    consumeSemicolon();
    return std::make_unique<ExprStmt>(std::move(expr));
}

StmtPtr Parser::parseLabeledStatement(const std::string& label, Position position) {
    if (hasLabel(label, false)) {
        earlyError(previousToken_, "Label '" + label + "' has already been declared");
    }
    // `continue` may only name a label whose statement is a loop, so the
    // label has to know what it is on before the body is parsed
    const bool onIteration = check(TokenType::While) || check(TokenType::Do) ||
                             check(TokenType::For) ||
                             // `a: b: for (;;) continue a;` — a chain of labels
                             // all belong to the loop at its end
                             (isNameToken(currentToken_.type) && peek().type == TokenType::Colon);
    labels_.push_back(Label{label, onIteration});
    StmtPtr body;
    try {
        body = parseStatement(position == Position::List || position == Position::Labelled
                                  ? Position::Labelled : Position::LabelledInBody);
    } catch (...) {
        labels_.pop_back();
        throw;
    }
    labels_.pop_back();
    return std::make_unique<LabeledStmt>(label, std::move(body));
}

// Whether `name` labels an enclosing statement; with iterationOnly, one whose
// statement is a loop.
bool Parser::hasLabel(const std::string& name, bool iterationOnly) const {
    for (const auto& label : labels_) {
        if (label.name == name && (!iterationOnly || label.iteration)) return true;
    }
    return false;
}

// Expression parsing - uses precedence climbing
ExprPtr Parser::parseExpression() {
#ifndef NDEBUG
    assertProgress();
#endif
    ExprPtr expr = parseAssignmentExpression();
    
    // Comma operator: (a, b, c) evaluates all, returns last
    ChainGuard chain(*this, expr);
    while (match(TokenType::Comma)) {
        chain.next();
        ExprPtr right = parseAssignmentExpression();
        expr = std::make_unique<BinaryExpr>(TokenType::Comma, std::move(expr), std::move(right));
    }
    
    chain.finish();
    return expr;
}

// An arrow function starting at the current token: `x =>`, `(params) =>`,
// or either after `async`. Returns null, having consumed nothing, when the
// tokens ahead are not an arrow's parameter list.
ExprPtr Parser::tryParseArrowFunction() {
    const bool startsArrow =
        check(TokenType::LeftParen) ||
        (isNameToken(currentToken_.type) && peek().type == TokenType::Arrow) ||
        (check(TokenType::Async) && (peek().type == TokenType::LeftParen || isNameToken(peek().type)) &&
         currentToken_.end.line == peek().start.line);
    if (!startsArrow) return nullptr;
    // A failed attempt re-parses its tokens as an expression, which tries
    // again at every nested '(': remembering the misses keeps nested
    // parentheses linear instead of exponential
    const uint32_t startOffset = currentToken_.start.offset;
    if (notArrowAt_.count(startOffset)) return nullptr;

    const auto savedLexerState = lexer_.checkpoint();
    const Token savedToken = currentToken_;
    const Token savedPrevious = previousToken_;
    const size_t savedErrorCount = errors_.size();
    const CoverError savedCoverError = coverError_;
    // References to nodes the attempt made, which die with it
    const size_t savedIdentRefs = privateScopes_.empty() ? 0 : privateScopes_.back().identRefs.size();
    const size_t savedLiteralRefs = privateScopes_.empty() ? 0 : privateScopes_.back().literalRefs.size();
    const size_t savedEvalSites = privateScopes_.empty() ? 0 : privateScopes_.back().evalSites.size();
#ifndef NDEBUG
    const size_t savedLastOffset = lastTokenOffset_;
    const int savedNoProgress = noProgressCount_;
#endif
    auto backtrack = [&]() -> ExprPtr {
        lexer_.restore(savedLexerState);
        currentToken_ = savedToken;
        previousToken_ = savedPrevious;
        errors_.resize(savedErrorCount);
        coverError_ = savedCoverError;
        if (!privateScopes_.empty()) {
            auto& scope = privateScopes_.back();
            scope.identRefs.erase(scope.identRefs.begin() + static_cast<std::ptrdiff_t>(savedIdentRefs), scope.identRefs.end());
            scope.literalRefs.erase(scope.literalRefs.begin() + static_cast<std::ptrdiff_t>(savedLiteralRefs), scope.literalRefs.end());
            scope.evalSites.resize(savedEvalSites);
        }
#ifndef NDEBUG
        lastTokenOffset_ = savedLastOffset;
        noProgressCount_ = savedNoProgress;
#endif
        notArrowAt_.insert(startOffset);
        return nullptr;
    };

    const SourceLocation loc = currentToken_.start;
    if (const SkippableFunction* skip = skippableAt(startOffset)) {
        skipFunctionBody(*skip, true);
        auto arrow = std::make_unique<ArrowFunctionExpr>(placeholderParams(skip->arity),
                                                         std::make_unique<BlockStmt>(std::vector<StmtPtr>()),
                                                         skip->isAsync, loc);
        if (skip->usesSuper && superFlag_) *superFlag_ = true;
        if (skip->arrowNewTarget) arrowNewTarget_ = true;
        arrow->setUsesSuper(skip->usesSuper);
        arrow->setSourceText(textFrom(startOffset, &loc));
        arrow->setSkipped();
        return arrow;
    }
    bool isAsync = false;
    if (check(TokenType::Async) && peek().type != TokenType::Arrow) {
        advance();
        isAsync = true;
    }

    // Its parameters are read as part of the code around it, in which neither
    // `await` nor `yield` may be an operator; an async arrow's never holds
    // `await` as a name either
    ContextGuard contextGuard(*this);
    context_.parameters = true;
    context_.arrow = true;
    if (isAsync) context_.async = true;

    std::vector<FunctionParam> params;
    if (!check(TokenType::LeftParen)) {
        if (!isNameToken(currentToken_.type) || peek().type != TokenType::Arrow) return backtrack();
        Token name = bindingIdentifier("Expected parameter name");
        FunctionParam param;
        param.pattern = std::make_unique<IdentifierExpr>(name.value, name.start);
        params.push_back(std::move(param));
    } else {
        // `(a, b = 1, {c}, ...rest)`: anything parseParameters rejects is a
        // parenthesised expression or a call such as async(x)
        consume(TokenType::LeftParen, "Expected '('");
        try {
            params = parseParameters();
        } catch (const ParseError&) {
            return backtrack();
        }
        if (!match(TokenType::RightParen)) return backtrack();
    }
    if (newlineBeforeCurrent() || !match(TokenType::Arrow)) return backtrack();
    context_.parameters = false;
    context_.async = isAsync;
    context_.generator = false;
    context_.staticBlock = false;   // `static { () => { await } }` is a name again

    std::variant<std::unique_ptr<BlockStmt>, ExprPtr> body;
    bool hadUseStrict = false;
    // It keeps the enclosing method's `super`; whether it uses it is noted
    // for itself too (a lazy compile that jumps over it needs to know)
    bool* const enclosingSuper = superFlag_;
    bool usesSuper = false;
    if (enclosingSuper) superFlag_ = &usesSuper;
    if (match(TokenType::LeftBrace)) {
        // An arrow is a function: `return` belongs to it, labels and loops
        // outside it do not, and it may have its own "use strict"
        context_.returns = true;
        body = parseFunctionBody(&params, &hadUseStrict);
    } else {
        body = parseAssignmentExpression();
    }
    if (usesSuper && enclosingSuper) *enclosingSuper = true;
    // An arrow never allows a duplicate parameter name, strict or not
    checkFunctionParameters(params, hadUseStrict, true);
    auto arrow = std::make_unique<ArrowFunctionExpr>(std::move(params), std::move(body), isAsync, loc);
    arrow->setUsesSuper(usesSuper);
    arrow->setSourceText(textFrom(startOffset, &loc));
    return arrow;
}

ExprPtr Parser::parseAssignmentExpression() {
    const CoverError outer = coverError_;
    coverError_ = {};
    ExprPtr expr = parseAssignmentElement();
    if (coverError_.message) earlyError(coverError_.where, coverError_.message);
    coverError_ = outer;
    return expr;
}

// An AssignmentExpression that may still become part of a pattern: an object
// or array literal keeps the error it is while it is none in coverError_, for
// the caller to report or drop
ExprPtr Parser::parseAssignmentElement() {
    NestingGuard nesting(*this);
    if (check(TokenType::Yield) && context_.generator) return parseYieldExpression();
    if (ExprPtr arrow = tryParseArrowFunction()) {
        return arrow;
    }

    const CoverError outer = coverError_;
    coverError_ = {};

    // Normal assignment expression
    ExprPtr left = parseConditionalExpression();
    
    if (match({TokenType::Assign, TokenType::PlusAssign, TokenType::MinusAssign,
               TokenType::StarAssign, TokenType::SlashAssign, TokenType::PercentAssign,
               TokenType::StarStarAssign,
               TokenType::AmpersandAssign, TokenType::PipeAssign, TokenType::CaretAssign,
               TokenType::LeftShiftAssign, TokenType::RightShiftAssign,
               TokenType::UnsignedRightShiftAssign,
               TokenType::AndAssign, TokenType::OrAssign,
               TokenType::QuestionQuestionAssign})) {
        TokenType op = previousToken_.type;
        if (!isCallTarget(left.get()) || op == TokenType::AndAssign || op == TokenType::OrAssign ||
            op == TokenType::QuestionQuestionAssign) {
            checkAssignmentTarget(left.get(), "assignment", op == TokenType::Assign);
        }
        if (coverError_.message && !(op == TokenType::Assign && left && isObjectOrArrayLiteral(left.get()))) {
            earlyError(coverError_.where, coverError_.message);
        }
        coverError_ = outer;
        ExprPtr right = parseAssignmentExpression();
        return std::make_unique<AssignmentExpr>(op, std::move(left), std::move(right));
    }

    if (coverError_.message && !(left && isObjectOrArrayLiteral(left.get()))) {
        earlyError(coverError_.where, coverError_.message);
        coverError_ = {};
    }
    if (outer.message) coverError_ = outer;
    return left;
}

ExprPtr Parser::parseYieldExpression() {
    const Token keyword = advance();
    if (context_.parameters) {
        earlyError(keyword, "'yield' is not allowed in a parameter list");
    }
    bool delegate = false;
    ExprPtr argument = nullptr;
    if (!newlineBeforeCurrent()) {
        delegate = match(TokenType::Star);  // yield*
        // yield can have an optional argument
        const bool ends = check(TokenType::Semicolon) || check(TokenType::RightBrace) ||
                          check(TokenType::RightParen) || check(TokenType::RightBracket) ||
                          check(TokenType::Comma) || check(TokenType::Colon) || check(TokenType::In) || isAtEnd();
        if (delegate || !ends) argument = parseAssignmentExpression();
    }
    auto expr = std::make_unique<YieldExpr>(std::move(argument), delegate);
    expr->locate(keyword.start);
    return expr;
}

ExprPtr Parser::parseConditionalExpression() {
    ExprPtr condition = parseLogicalOrExpression();
    
    if (match(TokenType::Question)) {
        ExprPtr consequent;
        {
            AllowIn allowIn(noIn_);
            consequent = parseAssignmentExpression();
        }
        consume(TokenType::Colon, "Expected ':' in conditional expression");
        ExprPtr alternate = parseAssignmentExpression();
        return std::make_unique<ConditionalExpr>(std::move(condition), 
                                                  std::move(consequent), 
                                                  std::move(alternate));
    }
    
    return condition;
}

ExprPtr Parser::parseLogicalOrExpression() {
    ExprPtr left = parseLogicalAndExpression();

    // `a ?? b || c` has no meaning the grammar would settle: one of the two
    // has to be in parentheses
    const auto mixes = [](const Expression* operand, TokenType op) {
        if (!operand || operand->parenthesized || operand->type() != NodeType::LogicalExpression) return false;
        const bool nullish = static_cast<const LogicalExpr*>(operand)->op() == TokenType::QuestionQuestion;
        return nullish != (op == TokenType::QuestionQuestion);
    };

    ChainGuard chain(*this, left);
    while (match({TokenType::Or, TokenType::QuestionQuestion})) {
        chain.next();
        const TokenType op = previousToken_.type;
        const SourceLocation at = previousToken_.start;
        ExprPtr right = parseLogicalAndExpression();
        if (mixes(left.get(), op) || (op == TokenType::QuestionQuestion && mixes(right.get(), op))) {
            earlyError(at, "The ?? operator cannot be mixed with && or || without parentheses");
        }
        left = std::make_unique<LogicalExpr>(op, std::move(left), std::move(right));
    }
    
    chain.finish();
    return left;
}

ExprPtr Parser::parseLogicalAndExpression() {
    ExprPtr left = parseBitwiseOrExpression();
    
    ChainGuard chain(*this, left);
    while (match(TokenType::And)) {
        chain.next();
        ExprPtr right = parseBitwiseOrExpression();
        left = std::make_unique<LogicalExpr>(TokenType::And, std::move(left), std::move(right));
    }
    
    chain.finish();
    return left;
}

ExprPtr Parser::parseBitwiseOrExpression() {
    ExprPtr left = parseBitwiseXorExpression();
    
    ChainGuard chain(*this, left);
    while (match(TokenType::Pipe)) {
        chain.next();
        ExprPtr right = parseBitwiseXorExpression();
        left = std::make_unique<BinaryExpr>(TokenType::Pipe, std::move(left), std::move(right));
    }
    
    chain.finish();
    return left;
}

ExprPtr Parser::parseBitwiseXorExpression() {
    ExprPtr left = parseBitwiseAndExpression();
    
    ChainGuard chain(*this, left);
    while (match(TokenType::Caret)) {
        chain.next();
        ExprPtr right = parseBitwiseAndExpression();
        left = std::make_unique<BinaryExpr>(TokenType::Caret, std::move(left), std::move(right));
    }
    
    chain.finish();
    return left;
}

ExprPtr Parser::parseBitwiseAndExpression() {
    ExprPtr left = parseEqualityExpression();
    
    ChainGuard chain(*this, left);
    while (match(TokenType::Ampersand)) {
        chain.next();
        ExprPtr right = parseEqualityExpression();
        left = std::make_unique<BinaryExpr>(TokenType::Ampersand, std::move(left), std::move(right));
    }
    
    chain.finish();
    return left;
}

ExprPtr Parser::parseEqualityExpression() {
    ExprPtr left = parseRelationalExpression();
    
    ChainGuard chain(*this, left);
    while (match({TokenType::Equal, TokenType::NotEqual, 
                  TokenType::StrictEqual, TokenType::StrictNotEqual})) {
        chain.next();
        TokenType op = previousToken_.type;
        ExprPtr right = parseRelationalExpression();
        left = std::make_unique<BinaryExpr>(op, std::move(left), std::move(right));
    }
    
    chain.finish();
    return left;
}

ExprPtr Parser::parseRelationalExpression() {
    // `#x in obj` (ergonomic brand check)
    ExprPtr left = check(TokenType::PrivateName) && !noIn_ ? privateNameInOperand(advance())
                                                           : parseShiftExpression();
    
    // When noIn_ is set (for-loop init context), exclude 'in' from
    // relational operators per ES spec [In] grammar parameter.
    // This prevents for(x in obj) from consuming 'in' as binary op.
    ChainGuard chain(*this, left);
    for (;;) {
        chain.next();
        if (match({TokenType::Less, TokenType::LessEqual,
                   TokenType::Greater, TokenType::GreaterEqual,
                   TokenType::Instanceof})) {
            TokenType op = previousToken_.type;
            ExprPtr right = parseShiftExpression();
            left = std::make_unique<BinaryExpr>(op, std::move(left), std::move(right));
            continue;
        }
        if (!noIn_ && match(TokenType::In)) {
            ExprPtr right = parseShiftExpression();
            left = std::make_unique<BinaryExpr>(TokenType::In, std::move(left), std::move(right));
            continue;
        }
        break;
    }
    
    chain.finish();
    return left;
}

ExprPtr Parser::parseShiftExpression() {
    ExprPtr left = parseAdditiveExpression();
    
    ChainGuard chain(*this, left);
    while (match({TokenType::LeftShift, TokenType::RightShift, TokenType::UnsignedRightShift})) {
        chain.next();
        TokenType op = previousToken_.type;
        ExprPtr right = parseAdditiveExpression();
        left = std::make_unique<BinaryExpr>(op, std::move(left), std::move(right));
    }
    
    chain.finish();
    return left;
}

ExprPtr Parser::parseAdditiveExpression() {
    ExprPtr left = parseMultiplicativeExpression();
    
    ChainGuard chain(*this, left);
    while (match({TokenType::Plus, TokenType::Minus})) {
        chain.next();
        TokenType op = previousToken_.type;
        ExprPtr right = parseMultiplicativeExpression();
        left = std::make_unique<BinaryExpr>(op, std::move(left), std::move(right));
    }
    
    chain.finish();
    return left;
}

ExprPtr Parser::parseMultiplicativeExpression() {
    ExprPtr left = parseExponentiationExpression();
    
    ChainGuard chain(*this, left);
    while (match({TokenType::Star, TokenType::Slash, TokenType::Percent})) {
        chain.next();
        TokenType op = previousToken_.type;
        ExprPtr right = parseExponentiationExpression();
        left = std::make_unique<BinaryExpr>(op, std::move(left), std::move(right));
    }
    
    chain.finish();
    return left;
}

ExprPtr Parser::parseExponentiationExpression() {
    ExprPtr left = parseUnaryExpression();
    
    if (match(TokenType::StarStar)) {
        if (left && !left->parenthesized &&
            (left->type() == NodeType::UnaryExpression || left->type() == NodeType::AwaitExpression)) {
            earlyError(previousToken_, "A unary expression on the left of '**' must be in parentheses");
        }
        ExprPtr right = parseExponentiationExpression(); // Right associative
        return std::make_unique<BinaryExpr>(TokenType::StarStar, std::move(left), std::move(right));
    }
    
    return left;
}

ExprPtr Parser::parseUnaryExpression() {
    const SourceLocation at = currentToken_.start;
    ExprPtr expr = parseUnaryHere();
    if (expr) expr->locate(at);
    return expr;
}

ExprPtr Parser::parseUnaryHere() {
    NestingGuard nesting(*this);
    // Handle await expression
    if (check(TokenType::Await) && context_.async) {
        advance();
        if (context_.parameters) earlyError(previousToken_, "'await' is not allowed in a parameter list");
        ExprPtr argument = parseUnaryExpression();
        return std::make_unique<AwaitExpr>(std::move(argument));
    }
    
    if (match({TokenType::Not, TokenType::Minus, TokenType::Plus, 
               TokenType::Tilde, TokenType::Typeof, TokenType::Void, 
               TokenType::Delete})) {
        TokenType op = previousToken_.type;
        const Token opToken = previousToken_;
        ExprPtr argument = parseUnaryExpression();
        // Strict code cannot delete a binding, only a property
        if (op == TokenType::Delete && strict_ && argument &&
            argument->type() == NodeType::Identifier) {
            earlyError(opToken, "Cannot delete a variable in strict mode");
        }
        if (op == TokenType::Delete && argument && argument->type() == NodeType::MemberExpression) {
            const auto* member = static_cast<const MemberExpr*>(argument.get());
            // `#x` as yet: resolvePrivateScope names it at the end of the class
            if (!member->isComputed() &&
                static_cast<const IdentifierExpr*>(member->property())->name().front() == '#') {
                earlyError(opToken, "Private fields can not be deleted");
            }
        }
        return std::make_unique<UnaryExpr>(op, std::move(argument), true);
    }
    
    return parseUpdateExpression();
}

ExprPtr Parser::parseUpdateExpression() {
    // Prefix increment/decrement
    if (match({TokenType::PlusPlus, TokenType::MinusMinus})) {
        TokenType op = previousToken_.type;
        ExprPtr argument = parseLeftHandSideExpression();
        if (!isCallTarget(argument.get())) checkAssignmentTarget(argument.get(), op == TokenType::PlusPlus ? "increment" : "decrement");
        return std::make_unique<UpdateExpr>(op, std::move(argument), true);
    }
    
    ExprPtr expr = parseLeftHandSideExpression();
    
    // Postfix increment/decrement (no line terminator between: `a\n++b` is `a; ++b`)
    if ((check(TokenType::PlusPlus) || check(TokenType::MinusMinus)) && !newlineBeforeCurrent()) {
        advance();
        TokenType op = previousToken_.type;
        if (!isCallTarget(expr.get())) checkAssignmentTarget(expr.get(), op == TokenType::PlusPlus ? "increment" : "decrement");
        return std::make_unique<UpdateExpr>(op, std::move(expr), false);
    }
    
    return expr;
}

ExprPtr Parser::parseLeftHandSideExpression() {
    ExprPtr expr;
    
    if (match(TokenType::New)) {
        expr = parseNewExpression();
    } else {
        expr = parseMemberExpression();
    }
    
    // Call expressions
    ChainGuard chain(*this, expr);
    while (true) {
        chain.next();
        if (match(TokenType::LeftParen)) {
            expr = parseCallExpression(std::move(expr));
        } else if (match(TokenType::Dot)) {
            if (check(TokenType::PrivateName)) {
                if (expr && expr->type() == NodeType::SuperExpression) {
                    earlyError(currentToken_, "Private fields cannot be accessed on super");
                }
                expr = std::make_unique<MemberExpr>(std::move(expr), privateNameReference(advance()), false);
                continue;
            }
            // Allow keywords as property names (e.g., Array.from, obj.class)
            if (!isPropertyName(currentToken_.type)) {
                error(currentToken_, "Expected property name");
            }
            Token property = advance();
            expr = std::make_unique<MemberExpr>(
                std::move(expr),
                std::make_unique<IdentifierExpr>(property.value, property.start),
                false
            );
        } else if (match(TokenType::LeftBracket)) {
            AllowIn allowIn(noIn_);
            ExprPtr property = parseExpression();
            consume(TokenType::RightBracket, "Expected ']'");
            expr = std::make_unique<MemberExpr>(std::move(expr), std::move(property), true);
        } else if (match(TokenType::QuestionDot)) {
            if (match(TokenType::LeftParen)) {
                // Optional call: obj?.(args)
                std::vector<ExprPtr> args = parseArguments();
                consume(TokenType::RightParen, "Expected ')' after arguments");
                expr = std::make_unique<CallExpr>(std::move(expr), std::move(args), true);
            } else if (match(TokenType::LeftBracket)) {
                // Optional computed access: obj?.[expr]
                AllowIn allowIn(noIn_);
                ExprPtr property = parseExpression();
                consume(TokenType::RightBracket, "Expected ']' after computed property");
                expr = std::make_unique<MemberExpr>(std::move(expr), std::move(property), true, true);
            } else {
                // Optional property access: obj?.prop
                if (check(TokenType::PrivateName)) {
                    expr = std::make_unique<MemberExpr>(std::move(expr), privateNameReference(advance()),
                                                        false, true);
                    continue;
                }
                if (!isPropertyName(currentToken_.type)) {
                    error(currentToken_, "Expected property name");
                }
                Token property = advance();
                expr = std::make_unique<MemberExpr>(
                    std::move(expr),
                    std::make_unique<IdentifierExpr>(property.value, property.start),
                    false, true
                );
            }
        } else if (check(TokenType::Template)) {
            // Tagged template: tag`a${x}b` calls tag(["a", "b"] with .raw, x)
            if (expr && !expr->parenthesized && isOptionalChain(expr.get())) {
                earlyError(currentToken_, "A template may not follow an optional chain");
            }
            advance(); // consume template token
            std::vector<std::string> cooked;
            std::vector<ExprPtr> args;
            args.push_back(nullptr);  // The strings array, below
            parseTemplateParts(cooked, args, true);
            std::vector<std::string> raw = previousToken_.templateText->raw;
            raw.resize(cooked.size());
            args[0] = std::make_unique<TemplateObjectExpr>(std::move(cooked), std::move(raw),
                                                           previousToken_.start);
            expr = std::make_unique<CallExpr>(std::move(expr), std::move(args));
        } else {
            break;
        }
    }
    
    chain.finish();
    return expr;
}

// A function expression or arrow that runs as soon as it is evaluated: one
// in parentheses, or one called where it is written
void Parser::markRunsSoon(Expression* expr) {
    if (!expr) return;
    if (expr->type() == NodeType::FunctionExpression) static_cast<FunctionExpr*>(expr)->setRunsSoon();
    if (expr->type() == NodeType::ArrowFunction) static_cast<ArrowFunctionExpr*>(expr)->setRunsSoon();
}

ExprPtr Parser::parseCallExpression(ExprPtr callee) {
    markRunsSoon(callee.get());
    // eval(...) by that name: a direct eval, if it turns out to be the original
    // when it runs (ECMA-262 13.3.6.1 step 6)
    const bool directEval = callee && callee->type() == NodeType::Identifier && !callee->parenthesized &&
                            static_cast<const IdentifierExpr*>(callee.get())->name() == "eval";
    std::vector<ExprPtr> args = parseArguments();
    consume(TokenType::RightParen, "Expected ')' after arguments");
    auto call = std::make_unique<CallExpr>(std::move(callee), std::move(args));
    if (directEval) {
        auto site = std::make_unique<DirectEvalSite>();
        site->newTarget = context_.newTarget;
        site->superProperty = superFlag_ != nullptr;
        site->superCall = superFlag_ && context_.superCall;
        site->noArguments = context_.noArguments;
        if (!privateScopes_.empty()) privateScopes_.back().evalSites.push_back(site.get());
        else site->privateNames = outerPrivateNames_;
        if (superFlag_) *superFlag_ = true;   // the code may use it
        if (context_.newTarget) arrowNewTarget_ = true;   // eval code reads it as an arrow does
        callsEval_ = holdsEval_ = true;
        call->setDirectEval(std::move(site));
    }
    return call;
}

std::vector<ExprPtr> Parser::parseArguments() {
    AllowIn allowIn(noIn_);
    std::vector<ExprPtr> args;
    
    if (!check(TokenType::RightParen)) {
        do {
            if (match(TokenType::DotDotDot)) {
                // Spread argument: f(...args)
                SourceLocation loc = previousToken_.start;
                args.push_back(std::make_unique<SpreadExpr>(parseAssignmentExpression(), loc));
            } else {
                args.push_back(parseAssignmentExpression());
            }
            // A trailing comma: f(a, b,) and new C(a,) (Prettier writes these)
        } while (match(TokenType::Comma) && !check(TokenType::RightParen));
    }
    
    return args;
}

ExprPtr Parser::parseMemberExpression() {
    ExprPtr expr = match(TokenType::New) ? parseNewExpression() : parsePrimaryExpression();
    
    ChainGuard chain(*this, expr);
    while (true) {
        chain.next();
        if (match(TokenType::Dot)) {
            if (check(TokenType::PrivateName)) {
                if (expr && expr->type() == NodeType::SuperExpression) {
                    earlyError(currentToken_, "Private fields cannot be accessed on super");
                }
                expr = std::make_unique<MemberExpr>(std::move(expr), privateNameReference(advance()), false);
                continue;
            }
            // Allow keywords as property names
            if (!isPropertyName(currentToken_.type)) {
                error(currentToken_, "Expected property name");
            }
            Token property = advance();
            expr = std::make_unique<MemberExpr>(
                std::move(expr),
                std::make_unique<IdentifierExpr>(property.value, property.start),
                false
            );
        } else if (match(TokenType::LeftBracket)) {
            AllowIn allowIn(noIn_);
            ExprPtr property = parseExpression();
            consume(TokenType::RightBracket, "Expected ']'");
            expr = std::make_unique<MemberExpr>(std::move(expr), std::move(property), true);
        } else {
            break;
        }
    }
    
    chain.finish();
    return expr;
}

ExprPtr Parser::parseNewExpression() {
    NestingGuard nesting(*this);
    // new.target: the function `new` was applied to, inside it
    if (check(TokenType::Dot)) {
        SourceLocation loc = previousToken_.start;
        advance();
        Token name = advance();
        if (name.value != "target" || name.hasEscapes) {
            error(name, "Unexpected token after new.");
            throw ParseError("Expected new.target");
        }
        if (!context_.newTarget) earlyError(loc, "'new.target' is only valid in functions and class initializers");
        if (context_.arrow) arrowNewTarget_ = true;
        return std::make_unique<IdentifierExpr>("new.target", loc);
    }
    if (check(TokenType::Import) && peek().type != TokenType::Dot) {
        earlyError(currentToken_, "Cannot use new with import");
    }
    ExprPtr callee = parseMemberExpression();
    
    std::vector<ExprPtr> args;
    if (match(TokenType::LeftParen)) {
        args = parseArguments();
        consume(TokenType::RightParen, "Expected ')' after arguments");
    } else if (check(TokenType::QuestionDot)) {
        earlyError(currentToken_, "Invalid optional chain from new expression");
    }
    
    return std::make_unique<NewExpr>(std::move(callee), std::move(args));
}

ExprPtr Parser::parsePrimaryExpression() {
    // A `/` where an operand starts is a regex the lexer took for division
    if (check(TokenType::Slash) || check(TokenType::SlashAssign)) {
        currentToken_ = lexer_.rescanAsRegExp(currentToken_);
    }
    if (check(TokenType::PrivateName)) {   // parseRelationalExpression has read `#x in obj`
        error("Unexpected private name " + currentToken_.value);
        throw ParseError("Unexpected private name");
    }
    // Literals
    if (match(TokenType::Number)) {
        checkLegacyOctal(previousToken_);
        if (previousToken_.isBigInt) {
            return std::make_unique<LiteralExpr>(BigIntLiteral{previousToken_.value}, previousToken_.start);
        }
        return std::make_unique<LiteralExpr>(previousToken_.numericValue, previousToken_.start);
    }
    if (match(TokenType::String)) {
        checkLegacyOctal(previousToken_);
        return std::make_unique<LiteralExpr>(previousToken_.value, previousToken_.start);
    }
    if (match(TokenType::True)) {
        return std::make_unique<LiteralExpr>(true, previousToken_.start);
    }
    if (match(TokenType::False)) {
        return std::make_unique<LiteralExpr>(false, previousToken_.start);
    }
    if (match(TokenType::Null)) {
        return std::make_unique<LiteralExpr>(nullptr, previousToken_.start);
    }
    if (match(TokenType::Undefined)) {
        // An identifier, not a literal: it can be shadowed. (LiteralValue has
        // no undefined alternative; a default one would be the number 0.)
        return std::make_unique<IdentifierExpr>("undefined", previousToken_.start);
    }
    
    // Regex literal: /pattern/flags → new RegExp("pattern", "flags")
    if (match(TokenType::RegExp)) {
        std::string raw = previousToken_.value;  // "pattern/flags"
        size_t sep = raw.rfind('/');
        std::string pattern = (sep != std::string::npos) ? raw.substr(0, sep) : raw;
        std::string flags = (sep != std::string::npos) ? raw.substr(sep + 1) : "";
        const std::string invalid = regExpSyntaxError(pattern, flags);
        if (!invalid.empty()) error(previousToken_, invalid);
        
        auto regexpId = std::make_unique<IdentifierExpr>("RegExp", previousToken_.start);
        std::vector<ExprPtr> args;
        args.push_back(std::make_unique<LiteralExpr>(pattern, previousToken_.start));
        if (!flags.empty()) {
            args.push_back(std::make_unique<LiteralExpr>(flags, previousToken_.start));
        }
        return std::make_unique<NewExpr>(std::move(regexpId), std::move(args));
    }
    
    // this
    if (match(TokenType::This)) {
        return std::make_unique<ThisExpr>(previousToken_.start);
    }

    // super(...), super.x and super[x]; the compiler checks which is allowed
    if (match(TokenType::Super)) {
        if (!superFlag_) {
            error(previousToken_, "'super' keyword unexpected here");
            throw ParseError("'super' keyword unexpected here");
        }
        *superFlag_ = true;
        if (!check(TokenType::LeftParen) && !check(TokenType::Dot) &&
            !check(TokenType::LeftBracket)) {
            error("'super' must be followed by an argument list or member access");
            throw ParseError("'super' must be followed by an argument list or member access");
        }
        if (check(TokenType::LeftParen) && !context_.superCall) {
            earlyError(previousToken_, "'super' call is only valid in the constructor of a derived class");
        }
        return std::make_unique<SuperExpr>(previousToken_.start);
    }

    // async function expression, or `async` used as a name
    if (check(TokenType::Async)) {
        const bool isFunction = asyncFunctionAhead();
        const SourceLocation start = advance().start;
        if (isFunction) {
            advance();
            return parseFunctionExpression(true, start);
        }
        return std::make_unique<IdentifierExpr>("async", previousToken_.start);
    }

    // Class expression
    if (match(TokenType::Class)) {
        return parseClassExpression();
    }

    // import.meta and import(specifier): the callee "import()" is called by
    // the call that follows (the generator turns it into a dynamic import)
    if (match(TokenType::Import)) {
        SourceLocation loc = previousToken_.start;
        if (match(TokenType::Dot)) {
            Token name = advance();
            if (name.value != "meta" || name.hasEscapes) {
                error(name, "Unexpected token after import.");
                throw ParseError("Expected import.meta");
            }
            if (goal_ != Goal::Module) earlyError(loc, "Cannot use 'import.meta' outside a module");
            return std::make_unique<IdentifierExpr>("import.meta", loc);
        }
        if (!check(TokenType::LeftParen)) {
            error(currentToken_, "Expected '(' or '.' after import");
            throw ParseError("Expected import call");
        }
        return std::make_unique<IdentifierExpr>("import()", loc);
    }

    // Identifier, including contextual keywords used as names
    if (isNameToken(currentToken_.type)) {
        advance();
        checkIdentifierReference(previousToken_);
        return std::make_unique<IdentifierExpr>(previousToken_.value, previousToken_.start);
    }
    
    // Parenthesized expression or arrow function
    if (match(TokenType::LeftParen)) {
        AllowIn allowIn(noIn_);
        ExprPtr expr = parseExpression();
        consume(TokenType::RightParen, "Expected ')'");
        if (expr) expr->parenthesized = true;
        markRunsSoon(expr.get());   // `(function () {...})`: how bundles mark what runs at load
        return expr;
    }
    
    // Array literal
    if (match(TokenType::LeftBracket)) {
        return parseArrayLiteral();
    }
    
    // Object literal
    if (match(TokenType::LeftBrace)) {
        return parseObjectLiteral();
    }
    
    // Template literal
    if (match(TokenType::Template)) {
        return parseTemplateLiteral();
    }
    
    // Function expression
    if (match(TokenType::Function)) {
        return parseFunctionExpression(false, previousToken_.start);
    }
    
    // Nothing can start an expression here: abandon the statement, as
    // consume() does, rather than return without consuming input. An error
    // token carries what the lexer could not read, which says far more than
    // its type name does.
    std::string message = currentToken_.type == TokenType::Error
        ? currentToken_.value
        : "Unexpected token: " + std::string(Token::typeName(currentToken_.type));
    error(message);
    throw ParseError(message);
}

ExprPtr Parser::parseArrayLiteral() {
    AllowIn allowIn(noIn_);
    std::vector<ExprPtr> elements;
    
    while (!check(TokenType::RightBracket) && !isAtEnd()) {
        if (match(TokenType::Comma)) {
            // Elision - empty slot
            elements.push_back(nullptr);
            continue;
        }
        
        if (match(TokenType::DotDotDot)) {
            // Spread element: [...arr]
            SourceLocation loc = previousToken_.start;
            auto spread = std::make_unique<SpreadExpr>(parseAssignmentElement(), loc);
            spread->commaAfter = check(TokenType::Comma);
            elements.push_back(std::move(spread));
        } else {
            elements.push_back(parseAssignmentElement());
        }
        
        if (!check(TokenType::RightBracket)) {
            if (!match(TokenType::Comma)) {
                break;
            }
        }
    }
    
    consume(TokenType::RightBracket, "Expected ']' after array");
    return std::make_unique<ArrayExpr>(std::move(elements));
}

ExprPtr Parser::parseObjectLiteral() {
    AllowIn allowIn(noIn_);
    std::vector<ObjectProperty> properties;
    bool hasProto = false;
    
    while (!check(TokenType::RightBrace) && !isAtEnd()) {
        ObjectProperty prop;

        // Spread: { ...source }
        if (match(TokenType::DotDotDot)) {
            prop.spread = true;
            prop.value = parseAssignmentElement();
            prop.commaAfter = check(TokenType::Comma);
            properties.push_back(std::move(prop));
            if (!check(TokenType::RightBrace)) {
                consume(TokenType::Comma, "Expected ',' between properties");
            }
            continue;
        }

        // get/set/async are modifiers only when a property name follows:
        // { get: 1 }, { get() {} } and { get } are properties named get
        const uint32_t memberStart = currentToken_.start.offset;
        bool isAsync = false;
        if ((check(TokenType::Get) || check(TokenType::Set)) && startsPropertyKey(peek().type)) {
            prop.kind = check(TokenType::Get) ? ObjectProperty::Kind::Get : ObjectProperty::Kind::Set;
            advance();
        } else if (check(TokenType::Async) && currentToken_.end.line == peek().start.line &&
                   (startsPropertyKey(peek().type) || peek().type == TokenType::Star)) {
            advance();
            isAsync = true;
        }
        const bool isGenerator = prop.kind == ObjectProperty::Kind::Init && match(TokenType::Star);

        const TokenType keyType = currentToken_.type;
        const Token keyToken = currentToken_;
        prop.key = parsePropertyKey(prop.computed);

        // Shorthand: { x } is { x: x }
        if (prop.kind == ObjectProperty::Kind::Init && !isAsync && !isGenerator && !prop.computed &&
            !check(TokenType::Colon) && !check(TokenType::LeftParen)) {
            if (!isNameToken(keyType)) {
                error(keyToken, "Expected ':' after property key");
                throw ParseError("Expected ':' after property key");
            }
            // `{ x }` reads x, so the name has to be one strict code allows
            checkIdentifierReference(keyToken);
            prop.value = std::make_unique<IdentifierExpr>(keyToken.value, keyToken.start);
            prop.shorthand = true;
            if (check(TokenType::Assign)) {
                // `{ x = 1 }`: a pattern's default, or an error
                if (!coverError_.message) coverError_ = {currentToken_.start, "Invalid shorthand property initializer"};
                advance();
                checkAssignmentTarget(prop.value.get(), "assignment");
                prop.value = std::make_unique<AssignmentExpr>(TokenType::Assign, std::move(prop.value),
                                                              parseAssignmentExpression());
            }
            properties.push_back(std::move(prop));

            if (!check(TokenType::RightBrace)) {
                consume(TokenType::Comma, "Expected ',' between properties");
            }
            continue;
        }

        // Methods, getters and setters: { foo() {} }, { get x() {} }
        if (prop.kind != ObjectProperty::Kind::Init || isAsync || isGenerator ||
            check(TokenType::LeftParen)) {
            prop.value = parseMethod(isAsync, isGenerator, memberStart);
            checkAccessorParameters(static_cast<const FunctionExpr*>(prop.value.get())->params(),
                                    prop.kind == ObjectProperty::Kind::Get,
                                    prop.kind == ObjectProperty::Kind::Set, keyToken.start);
            prop.method = true;
        } else {
            consume(TokenType::Colon, "Expected ':' after property key");
            if (!prop.computed && keyToken.value == "__proto__" && keyType != TokenType::Number) {
                if (hasProto && !coverError_.message) {
                    coverError_ = {keyToken.start, "Duplicate __proto__ fields are not allowed in object literals"};
                }
                hasProto = true;
            }
            prop.value = parseAssignmentElement();
        }
        
        properties.push_back(std::move(prop));
        
        if (!check(TokenType::RightBrace)) {
            consume(TokenType::Comma, "Expected ',' between properties");
        }
    }
    
    consume(TokenType::RightBrace, "Expected '}' after object");
    return std::make_unique<ObjectExpr>(std::move(properties));
}

ExprPtr Parser::parseFunctionExpression(bool isAsync, SourceLocation start) {
    const bool isGenerator = match(TokenType::Star);  // function*
    ContextGuard contextGuard(*this);
    context_ = CodeContext::function(isAsync, isGenerator);
    superFlag_ = nullptr;
    // Its name is its own: `async function await() {}` is an error, while
    // the name in a declaration is one of the code around it
    Token nameToken;
    const bool named = isNameToken(currentToken_.type);
    if (named) nameToken = bindingIdentifier("Expected function name");
    std::string name = nameToken.value;
    if (const SkippableFunction* skip = skippableAt(start.offset)) {
        skipFunctionBody(*skip, true);
        auto fn = std::make_unique<FunctionExpr>(std::move(name), placeholderParams(skip->arity),
                                                 std::make_unique<BlockStmt>(std::vector<StmtPtr>()),
                                                 isAsync, isGenerator);
        fn->setSourceText(textFrom(start.offset, &start));
        fn->setSkipped();
        return fn;
    }

    std::vector<FunctionParam> params;
    auto body = parseParametersAndBody(params, false, named ? &nameToken : nullptr);

    auto fn = std::make_unique<FunctionExpr>(std::move(name), std::move(params), std::move(body),
                                             isAsync, isGenerator);
    fn->setSourceText(textFrom(start.offset, &start));
    return fn;
}

// The cooked string parts of the template token just read, and its
// substitutions, parsed (appended to `expressions`); one more string part
// than substitutions
void Parser::parseTemplateParts(std::vector<std::string>& cooked, std::vector<ExprPtr>& expressions, bool tagged) {
    if (previousToken_.templateText->invalidEscape && !tagged) {
        earlyError(previousToken_, "Invalid escape sequence in template literal");
    }
    const std::vector<std::string>& parts = previousToken_.templateText->parts;
    for (size_t i = 0; i < parts.size(); i++) {
        if (i % 2 == 0) {
            cooked.push_back(parts[i]);
            continue;
        }
        auto exprSource = SourceCode::fromString(parts[i], "<template expression>");
        Parser exprParser(exprSource.get(), goal_);
        exprParser.superFlag_ = superFlag_;  // `${super.x}` inside a method
        exprParser.context_ = context_;
        exprParser.nestingDepth_ = nestingDepth_;
        exprParser.bodyDepth_ = bodyDepth_;
        // Strict code stays strict in a substitution; a function in it is
        // parsed again in the same mode when compiled lazily
        exprParser.strict_ = strict_;
        // `${this.#x}` inside a class: the sub-parser collects its private
        // name references, which the enclosing class body resolves
        if (!privateScopes_.empty()) exprParser.privateScopes_.push_back(PrivateScope{privateScopes_.back().id, {}, {}, {}, {}});
        else exprParser.outerPrivateNames_ = outerPrivateNames_;
        ExprPtr expr;
        try {
            expr = exprParser.parseExpression();
            if (!exprParser.isAtEnd()) exprParser.error("Unexpected token after an expression");
        } catch (const ParseError&) {
            expr = nullptr;
        }
        if (!expr || exprParser.hasErrors()) {
            const std::string message = "Invalid expression in template literal" +
                (exprParser.hasErrors() ? ": " + exprParser.errors().front() : std::string());
            error(message);
            throw ParseError(message);
        }
        if (!privateScopes_.empty() && !exprParser.privateScopes_.empty()) {
            PrivateScope& collected = exprParser.privateScopes_.front();
            for (auto& ref : collected.identRefs) privateScopes_.back().identRefs.push_back(ref);
            for (auto& ref : collected.literalRefs) privateScopes_.back().literalRefs.push_back(ref);
            for (auto* site : collected.evalSites) privateScopes_.back().evalSites.push_back(site);
        }
        callsEval_ = callsEval_ || exprParser.callsEval_;
        holdsEval_ = holdsEval_ || exprParser.holdsEval_;
        arrowNewTarget_ = arrowNewTarget_ || exprParser.arrowNewTarget_;
        expressions.push_back(std::move(expr));
    }
}

ExprPtr Parser::parseTemplateLiteral() {
    AllowIn allowIn(noIn_);
    // `Hello ${name}!`: a string, its parts joined with the substitutions
    // converted to strings (`${1}${2}` is "12", not 3)
    const SourceLocation loc = previousToken_.start;
    std::vector<std::string> cooked;
    std::vector<ExprPtr> expressions;
    parseTemplateParts(cooked, expressions, false);
    if (expressions.empty()) {
        return std::make_unique<LiteralExpr>(cooked.empty() ? std::string() : cooked[0], loc);
    }
    return std::make_unique<TemplateLiteralExpr>(std::move(cooked), std::move(expressions), loc);
}

ExprPtr Parser::parseClassExpression() {
    const SourceLocation loc = previousToken_.start;
    return std::make_unique<ClassExpr>(parseClass(false), loc);
}

// Free function helpers
std::unique_ptr<Program> parse(const SourceCode* source) {
    Parser parser(source);
    return parser.parseProgram();
}

std::unique_ptr<Program> parse(std::string_view code, std::string_view filename, Parser::Goal goal) {
    auto source = SourceCode::fromString(std::string(code), std::string(filename));
    Parser parser(source.get(), goal);
    return parser.parseProgram();
}

// Module import/export parsing
// An import/export name: an identifier, a reserved word (`default`,
// `{ x as if }`) or a string ("a-b")
std::string Parser::parseModuleExportName() {
    if (check(TokenType::String)) return advance().value;
    if (!isPropertyName(currentToken_.type)) {
        error(currentToken_, "Expected a name");
        throw ParseError("Expected a name");
    }
    return advance().value;
}

// `from "m"`, then any import attributes (`with { type: "json" }`) and ;
std::string Parser::parseModuleSource() {
    std::string source = consume(TokenType::String, "Expected module specifier string").value;
    if (check(TokenType::With) || (check(TokenType::Identifier) && currentToken_.value == "assert")) {
        advance();
        consume(TokenType::LeftBrace, "Expected '{' after 'with'");
        while (!check(TokenType::RightBrace) && !isAtEnd()) advance();
        consume(TokenType::RightBrace, "Expected '}' after import attributes");
    }
    consumeSemicolon();
    return source;
}

StmtPtr Parser::parseImportDeclaration() {
    SourceLocation loc = currentToken_.start;
    std::vector<ImportSpecifier> specifiers;

    // import "m" (for its effects)
    if (check(TokenType::String)) {
        std::string source = parseModuleSource();
        return std::make_unique<ImportDecl>(std::move(specifiers), std::move(source), loc);
    }

    // import d from "m" / import d, { a } from "m" / import d, * as ns from "m"
    bool needsMore = true;
    const auto localName = [this]() {
        const Token name = bindingIdentifier("Expected a local name for the import");
        declareName(name.value, name.start, DeclKind::Lexical);
        return name.value;
    };
    if (isNameToken(currentToken_.type)) {
        ImportSpecifier spec;
        spec.local = localName();
        spec.imported = "default";
        spec.isDefault = true;
        specifiers.push_back(spec);
        needsMore = match(TokenType::Comma);
    }

    if (needsMore) {
        if (match(TokenType::Star)) {
            // import * as ns from "m"
            consume(TokenType::As, "Expected 'as' after '*'");
            ImportSpecifier spec;
            spec.imported = "*";
            spec.local = localName();
            specifiers.push_back(spec);
        } else if (match(TokenType::LeftBrace)) {
            // import { a, b as c, default as d, "x-y" as e } from "m"
            while (!check(TokenType::RightBrace)) {
                ImportSpecifier spec;
                const Token nameToken = currentToken_;
                spec.imported = parseModuleExportName();
                if (match(TokenType::As)) {
                    spec.local = localName();
                } else {
                    if (!isNameToken(nameToken.type)) error(nameToken, "This import name needs 'as'");
                    checkBindingName(nameToken);
                    declareName(nameToken.value, nameToken.start, DeclKind::Lexical);
                    spec.local = spec.imported;
                }
                spec.isDefault = spec.imported == "default";
                specifiers.push_back(spec);
                if (!match(TokenType::Comma)) break;
            }
            consume(TokenType::RightBrace, "Expected '}' after import specifiers");
        } else {
            error(currentToken_, "Expected import specifiers");
            throw ParseError("Expected import specifiers");
        }
    }

    consume(TokenType::From, "Expected 'from' after import specifiers");
    std::string source = parseModuleSource();
    return std::make_unique<ImportDecl>(std::move(specifiers), std::move(source), loc);
}

StmtPtr Parser::parseExportDeclaration() {
    SourceLocation loc = currentToken_.start;

    // export default ...
    if (match(TokenType::Default)) {
        // A named function or class declaration binds its name in the module
        // (`export default function App() {}`); anything else is an
        // expression whose value is the default export
        if (check(TokenType::Function) && peek().type == TokenType::Identifier) {
            const SourceLocation start = currentToken_.start;
            advance();
            return std::make_unique<ExportDecl>(parseFunctionDeclaration(false, false, start), true, loc);
        }
        if (check(TokenType::Class) && peek().type == TokenType::Identifier) {
            advance();
            StmtPtr declaration = parseClassDeclaration();
            declaration->locate(loc);
            return std::make_unique<ExportDecl>(std::move(declaration), true, loc);
        }
        // An unnamed function or class is a declaration still: the statement
        // ends with it, whatever follows
        const bool declares = check(TokenType::Function) || check(TokenType::Class) || asyncFunctionAhead();
        auto expr = declares ? parsePrimaryExpression() : parseAssignmentExpression();
        if (!declares) consumeSemicolon();
        else match(TokenType::Semicolon);
        auto exprStmt = std::make_unique<ExprStmt>(std::move(expr));
        return std::make_unique<ExportDecl>(std::move(exprStmt), true, loc);
    }

    // export * from "m" / export * as ns from "m"
    if (match(TokenType::Star)) {
        std::vector<ExportSpecifier> specifiers;
        bool all = true;
        if (match(TokenType::As)) {
            ExportSpecifier spec;
            spec.local = "*";
            spec.exported = parseModuleExportName();
            specifiers.push_back(spec);
            all = false;
        }
        consume(TokenType::From, "Expected 'from' after 'export *'");
        auto decl = std::make_unique<ExportDecl>(std::move(specifiers), loc);
        decl->setSource(parseModuleSource());
        decl->setExportAll(all);
        return decl;
    }

    // export { a, b as c, d as default } [from "m"]
    if (match(TokenType::LeftBrace)) {
        std::vector<ExportSpecifier> specifiers;
        while (!check(TokenType::RightBrace)) {
            ExportSpecifier spec;
            spec.local = parseModuleExportName();
            spec.exported = match(TokenType::As) ? parseModuleExportName() : spec.local;
            specifiers.push_back(spec);
            if (!match(TokenType::Comma)) break;
        }
        consume(TokenType::RightBrace, "Expected '}' after export specifiers");
        auto decl = std::make_unique<ExportDecl>(std::move(specifiers), loc);
        if (match(TokenType::From)) {
            decl->setSource(parseModuleSource());
        } else {
            consumeSemicolon();
        }
        return decl;
    }

    // export var/let/const, function, function*, async function, class
    if (check(TokenType::Var) || check(TokenType::Let) || check(TokenType::Const) ||
        check(TokenType::Function) || check(TokenType::Class) ||
        (check(TokenType::Async) && peek().type == TokenType::Function)) {
        return std::make_unique<ExportDecl>(parseDeclaration(), false, loc);
    }

    error(currentToken_, "Expected export declaration");
    throw ParseError("Expected export declaration");
}

} // namespace Zepra::Frontend

// =============================================================================
// Destructuring pattern parsing
// =============================================================================

namespace Zepra::Frontend {

ExprPtr Parser::parseBindingPattern() {
    NestingGuard nesting(*this);
    AllowIn allowIn(noIn_);
    if (match(TokenType::LeftBrace)) {
        return parseObjectPattern();
    }
    if (match(TokenType::LeftBracket)) {
        return parseArrayPattern();
    }
    // Single identifier (fallback)
    Token name = bindingIdentifier("Expected identifier or pattern");
    return std::make_unique<IdentifierExpr>(name.value, name.start);
}

ExprPtr Parser::parseObjectPattern() {
    // Already consumed '{'
    std::vector<PatternProperty> properties;
    ExprPtr rest = nullptr;

    while (!check(TokenType::RightBrace) && !isAtEnd()) {
        // Rest element: {...rest}
        if (match(TokenType::DotDotDot)) {
            Token name = bindingIdentifier("Expected identifier after '...'");
            rest = std::make_unique<IdentifierExpr>(name.value, name.start);
            break;
        }

        PatternProperty prop;

        // Computed key: {[expr]: value}
        if (match(TokenType::LeftBracket)) {
            prop.key = parseAssignmentExpression();
            consume(TokenType::RightBracket, "Expected ']'");
            prop.computed = true;
            consume(TokenType::Colon, "Expected ':' after computed key");
            // Value: identifier, nested pattern, or pattern with default
            if (check(TokenType::LeftBrace) || check(TokenType::LeftBracket)) {
                prop.value = parseBindingPattern();
            } else {
                Token valName = bindingIdentifier("Expected identifier");
                prop.value = std::make_unique<IdentifierExpr>(valName.value, valName.start);
            }
            if (match(TokenType::Assign)) {
                ExprPtr def = parseAssignmentExpression();
                prop.value = std::make_unique<AssignmentPatternExpr>(std::move(prop.value), std::move(def));
            }
        } else {
            // Regular key: identifier, keyword, string or number. Only an
            // identifier can stand alone as shorthand.
            const Token keyToken = currentToken_;
            bool computed = false;
            prop.key = parsePropertyKey(computed);

            if (!isNameToken(keyToken.type) && !check(TokenType::Colon)) {
                consume(TokenType::Colon, "Expected ':' after property name in pattern");
            }

            if (match(TokenType::Colon)) {
                // {key: target}
                prop.shorthand = false;
                if (check(TokenType::LeftBrace) || check(TokenType::LeftBracket)) {
                    prop.value = parseBindingPattern();
                } else {
                    Token valName = bindingIdentifier("Expected identifier");
                    prop.value = std::make_unique<IdentifierExpr>(valName.value, valName.start);
                }
                if (match(TokenType::Assign)) {
                    ExprPtr def = parseAssignmentExpression();
                    prop.value = std::make_unique<AssignmentPatternExpr>(std::move(prop.value), std::move(def));
                }
            } else {
                // Shorthand: {key} or {key = default}
                prop.shorthand = true;
                checkBindingName(keyToken);
                prop.value = std::make_unique<IdentifierExpr>(keyToken.value, keyToken.start);
                if (match(TokenType::Assign)) {
                    ExprPtr def = parseAssignmentExpression();
                    prop.value = std::make_unique<AssignmentPatternExpr>(std::move(prop.value), std::move(def));
                }
            }
        }

        properties.push_back(std::move(prop));

        if (!check(TokenType::RightBrace)) {
            if (!match(TokenType::Comma)) break;
        }
    }

    consume(TokenType::RightBrace, "Expected '}' after object pattern");
    return std::make_unique<ObjectPatternExpr>(std::move(properties), std::move(rest));
}

ExprPtr Parser::parseArrayPattern() {
    // Already consumed '['
    std::vector<ExprPtr> elements;
    ExprPtr rest = nullptr;

    while (!check(TokenType::RightBracket) && !isAtEnd()) {
        // Elision: [, , x]
        if (match(TokenType::Comma)) {
            elements.push_back(nullptr);
            continue;
        }

        // Rest element: [...rest]
        if (match(TokenType::DotDotDot)) {
            if (check(TokenType::LeftBrace) || check(TokenType::LeftBracket)) {
                rest = parseBindingPattern();
            } else {
                Token name = bindingIdentifier("Expected identifier after '...'");
                rest = std::make_unique<IdentifierExpr>(name.value, name.start);
            }
            break;
        }

        // Element: identifier, nested pattern, or pattern with default
        ExprPtr elem;
        if (check(TokenType::LeftBrace) || check(TokenType::LeftBracket)) {
            elem = parseBindingPattern();
        } else {
            Token name = bindingIdentifier("Expected identifier or pattern");
            elem = std::make_unique<IdentifierExpr>(name.value, name.start);
        }

        if (match(TokenType::Assign)) {
            ExprPtr def = parseAssignmentExpression();
            elem = std::make_unique<AssignmentPatternExpr>(std::move(elem), std::move(def));
        }

        elements.push_back(std::move(elem));

        if (!check(TokenType::RightBracket)) {
            if (!match(TokenType::Comma)) break;
        }
    }

    consume(TokenType::RightBracket, "Expected ']' after array pattern");
    return std::make_unique<ArrayPatternExpr>(std::move(elements), std::move(rest));
}

} // namespace Zepra::Frontend
